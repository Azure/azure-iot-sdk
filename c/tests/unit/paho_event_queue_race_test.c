// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* Data-race suite for the Paho adapter's event queue.
 *
 * WHAT THIS EXISTS FOR
 *
 * The adapter is the one place in this SDK where two threads meet. Paho runs
 * its callbacks on its own threads; the application calls process_loop() on
 * its own; and the adapter's FIFO is what joins them. That is its documented
 * contract -- "Producer = Paho callback threads. Consumer = process_loop() on
 * the user thread" -- so it is a contract that has to be tested, not assumed.
 *
 * It had not been. The project's dynamic analysis was memcheck on Linux and
 * AddressSanitizer on Windows, and NEITHER detects a data race: both look at
 * what memory is touched, not at which thread touched it or under which lock.
 * A race that happens to be benign on the CI machine's scheduling is invisible
 * to them, and that is exactly how this one survived:
 *
 *   paho_msg_arrived() pushed the queued event, and THEN filled in its v5
 *   User Properties by walking back to the queue tail. Between those two
 *   steps the node was already visible to the consumer, which is free to pop
 *   it, hand it to the application and free() it. The producer then wrote
 *   into freed memory, and the application could see a message whose property
 *   array was still being built.
 *
 * That window is small, and every existing test passed straight through it.
 * These cases are written so that a tool that understands happens-before --
 * helgrind, DRD, or ThreadSanitizer -- reports it, and so that a sufficiently
 * unlucky schedule fails the assertions even without one. They are ordinary
 * cmocka tests: they run in the normal suite, and CI additionally runs this
 * one binary under helgrind (see the race-detector job in ci-c.yml).
 *
 * HOW
 *
 * az_iot_mqtt_paho.c is compiled against tests/support/mock_paho_async.c, so
 * the test IS the Paho thread: it calls the callbacks the adapter registered,
 * from threads it starts itself, while another thread drains process_loop().
 * No broker, no sockets and no Paho threads are involved, which keeps the only
 * concurrency in the picture the concurrency under test.
 *
 * WHAT IS DELIBERATELY NOT TESTED HERE
 *
 * destroy() racing against a producer. The adapter's contract is that the
 * application stops the client before destroying it -- destroy() tears the
 * mutex down -- so a test that drove them concurrently would be asserting a
 * guarantee the adapter never made, and would fail for a reason that is not a
 * defect. Producer/consumer concurrency is the part that IS promised.
 *
 * A NOTE ON THE HARNESS
 *
 * The fixture below shares nothing between threads that is not either fixed
 * before the first thread starts or ordered by a join. That is not fastidious-
 * ness: the first version of this file ended the run with a "producers are
 * done" flag the main thread set after joining the producers, which orders the
 * main thread against the PRODUCERS and says nothing about the consumer, still
 * running and reading it. helgrind reported it, correctly, and DRD did not.
 * A harness that contributes races of its own cannot be trusted to report the
 * adapter's, and two detectors are run for exactly that reason.
 */

#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "azure/iot/adapters/az_iot_adapter_paho.h"
#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_mqtt_iface.h"

#include "mock_paho_async.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <cmocka.h>

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
typedef HANDLE race_thread;
typedef DWORD(WINAPI* race_thread_fn)(LPVOID);
#else
#include <pthread.h>
#include <time.h>
typedef pthread_t race_thread;
typedef void* (*race_thread_fn)(void*);
#endif

/* Iterations per producer. Large enough that the schedule varies across the
 * run, small enough that the binary stays quick under a race detector, which
 * slows execution by roughly an order of magnitude. */
#define RACE_ITERATIONS 400
#define RACE_PRODUCERS 2

static void race_thread_start(race_thread* t, race_thread_fn fn, void* arg)
{
#if defined(_WIN32)
  *t = CreateThread(NULL, 0, fn, arg, 0, NULL);
  assert_non_null(*t);
#else
  assert_int_equal(pthread_create(t, NULL, fn, arg), 0);
#endif
}

static void race_thread_join(race_thread t)
{
#if defined(_WIN32)
  assert_int_equal(WaitForSingleObject(t, INFINITE), WAIT_OBJECT_0);
  CloseHandle(t);
#else
  assert_int_equal(pthread_join(t, NULL), 0);
#endif
}

static void race_yield(void)
{
#if defined(_WIN32)
  Sleep(0);
#else
  struct timespec ts = { 0, 1000L };
  nanosleep(&ts, NULL);
#endif
}

/* ------------------------------------------------------------------------- */
/* fixture                                                                    */
/* ------------------------------------------------------------------------- */

/* The properties every injected message carries. Static storage with static
 * lifetime: the mock keeps pointers to these rather than copying them, and
 * every producer thread reads the same table without writing to it.
 *
 * "" is in here on purpose. A zero-length value is legal MQTT 5.0, and the
 * consumer below asserts it arrives as an empty string rather than as NULL --
 * the other half of the defect this file was written for. */
static const char* const k_props[] = { "type", "telemetry:1", "empty", "" };
#define K_PROPS_COUNT ((int)(sizeof(k_props) / sizeof(k_props[0]) / 2))

typedef struct race_fixture
{
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  az_iot_mqtt_client* client;
  /* Consumer-thread state. Only the consumer thread touches these while the
   * producers run; the main thread reads them after joining it, and the join
   * is what makes that safe. */
  size_t messages_seen;
  size_t events_seen;
  size_t malformed;
  /* How many events the producers will generate in total. Written before any
   * thread is created and never again, so the consumer can decide for itself
   * when it is finished.
   *
   * This used to be a "producers are done" flag the main thread set after
   * joining them. That was itself a data race -- the join orders the main
   * thread against the PRODUCERS, and says nothing about the consumer, which
   * is still running and reading the flag. helgrind was right to report it.
   * A total that is fixed before the first thread starts needs no
   * synchronization at all, which is the only way to be sure the harness is
   * not contributing the very thing these cases exist to detect. */
  size_t expected_events;
} race_fixture;

/* The consumer's inbound callback. Runs on the consumer thread, inside
 * process_loop(), with the event still owned by the adapter.
 *
 * Every assertion is about SELF-CONSISTENCY, which is what a half-published
 * node fails: a message whose property count says two must have two usable
 * pairs, right now, on this thread. Counted rather than asserted inline
 * because cmocka's failure path longjmps, and doing that out of a non-main
 * thread would abandon the producers mid-flight and report the wrong thing. */
static void on_event(const az_iot_mqtt_event* evt, void* ctx)
{
  race_fixture* f = (race_fixture*)ctx;
  f->events_seen++;
  if (evt->kind != AZ_IOT_MQTT_EVT_MESSAGE)
  {
    return;
  }
  f->messages_seen++;

  const az_iot_mqtt_message* msg = evt->message;
  if (msg == NULL || msg->topic == NULL || strcmp(msg->topic, "race/topic") != 0)
  {
    f->malformed++;
    return;
  }
  size_t cursor = 0;
  az_iot_mqtt_user_property_view prop;
  for (size_t i = 0; i < (size_t)K_PROPS_COUNT; ++i)
  {
    if (az_iot_mqtt_user_properties_next(&msg->user_properties, &cursor, &prop) != AZ_IOT_OK
        || prop.key_len != strlen(k_props[2 * i]) || prop.value_len != strlen(k_props[2 * i + 1])
        || memcmp(prop.key, k_props[2 * i], prop.key_len) != 0
        || memcmp(prop.value, k_props[2 * i + 1], prop.value_len) != 0)
    {
      f->malformed++;
      return;
    }
  }
  if (az_iot_mqtt_user_properties_next(&msg->user_properties, &cursor, &prop)
      != AZ_IOT_ERR_NOT_FOUND)
  {
    f->malformed++;
  }
}

/* Bring up a connected v5 client whose callbacks the test can then drive. */
static void fixture_setup(race_fixture* f)
{
  memset(f, 0, sizeof(*f));
  mock_paho_reset();
  mock_paho_set_inbound_user_properties(k_props, K_PROPS_COUNT);

  /* Paho sizes its own buffers: the limits only have to be valid. */
  static const az_iot_mqtt_limits limits = { 1024, 1024, 4, 0, 0 };
  assert_int_equal(
      az_iot_paho_get_adapter()->init(
          AZ_IOT_MQTT_VERSION_5, &limits, f->workspace, sizeof(f->workspace), &f->client),
      AZ_IOT_OK);

  f->client->iface->set_inbound_cb(f->client, on_event, f);

  az_iot_mqtt_connect_options copts = { 0 };
  copts.host = "localhost";
  copts.port = 1883;
  copts.client_id = "race-client";
  copts.keep_alive_seconds = 30;
  assert_int_equal(f->client->iface->connect(f->client, &copts), AZ_IOT_OK);

  /* connect() is what registers them; without it there is nothing to drive and
   * the test would pass by doing nothing at all. */
  assert_non_null(mock_paho_message_arrived());
  assert_non_null(mock_paho_connection_lost());
  assert_ptr_equal(mock_paho_callback_context(), f->client);
}

static void fixture_teardown(race_fixture* f) { f->client->iface->destroy(f->client); }

/* Drain until every event the producers will send has been delivered.
 *
 * Bounded by a deadline so a lost event fails the counts in the test body
 * rather than hanging the suite -- a race detector run that never terminates
 * reports nothing at all. */
#if defined(_WIN32)
static DWORD WINAPI consumer_main(LPVOID arg)
#else
static void* consumer_main(void* arg)
#endif
{
  race_fixture* f = (race_fixture*)arg;
  time_t deadline = time(NULL) + 60;
  while (f->events_seen < f->expected_events && time(NULL) < deadline)
  {
    (void)f->client->iface->process_loop(f->client, 0);
    race_yield();
  }
#if defined(_WIN32)
  return 0;
#else
  return NULL;
#endif
}

/* ------------------------------------------------------------------------- */
/* cases                                                                      */
/* ------------------------------------------------------------------------- */

/* Deliver one PUBLISH exactly as Paho does: a heap message the callback takes
 * ownership of, and a topic passed with an explicit length.
 *
 * The properties are the mock's scripted table. The adapter keeps the message
 * and reads them in place, so it is on the heap: the mock's
 * MQTTAsync_freeMessage() frees it once the event is delivered or dropped. */
static void deliver_one_message(void)
{
  static const char topic[] = "race/topic";
  static const uint8_t payload[] = { 'r', 'a', 'c', 'e' };
  static const MQTTAsync_message initializer = MQTTAsync_message_initializer;

  MQTTAsync_message* msg = (MQTTAsync_message*)malloc(sizeof(*msg));
  if (msg == NULL)
  {
    return;
  }
  *msg = initializer;
  msg->payload = (void*)(uintptr_t)payload;
  msg->payloadlen = (int)sizeof(payload);
  msg->qos = 0;
  msg->retained = 0;
  msg->properties = mock_paho_inbound_properties();

  MQTTAsync_messageArrived* arrived = mock_paho_message_arrived();
  (void)arrived(mock_paho_callback_context(), (char*)(uintptr_t)topic, (int)strlen(topic), msg);
}

#if defined(_WIN32)
static DWORD WINAPI message_producer_main(LPVOID arg)
#else
static void* message_producer_main(void* arg)
#endif
{
  (void)arg;
  for (int i = 0; i < RACE_ITERATIONS; ++i)
  {
    deliver_one_message();
    race_yield();
  }
#if defined(_WIN32)
  return 0;
#else
  return NULL;
#endif
}

/* The regression case.
 *
 * Producers deliver messages carrying v5 properties while the consumer drains
 * the queue. Against the defect described at the top of this file, a detector
 * reports the write to the queued node after it was published, and the
 * consumer can observe a property array that is still being filled in.
 *
 * Two producers rather than one because the adapter's own comment says
 * "Paho callback threads", plural: the queue has to be correct for concurrent
 * producers as well as for a producer against the consumer. */
static void inbound_messages_do_not_race_with_process_loop(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);
  f.expected_events = (size_t)(RACE_ITERATIONS * RACE_PRODUCERS);

  race_thread consumer;
  race_thread producers[RACE_PRODUCERS];
  race_thread_start(&consumer, consumer_main, &f);
  for (int i = 0; i < RACE_PRODUCERS; ++i)
  {
    race_thread_start(&producers[i], message_producer_main, &f);
  }
  for (int i = 0; i < RACE_PRODUCERS; ++i)
  {
    race_thread_join(producers[i]);
  }
  race_thread_join(consumer);

  /* Nothing may be lost and nothing may arrive half-built. The counts are the
   * weaker half of this: the property assertions inside on_event() are what
   * catch a node that was published before it was finished. */
  assert_int_equal(f.messages_seen, (size_t)(RACE_ITERATIONS * RACE_PRODUCERS));
  assert_int_equal(f.malformed, 0);

  fixture_teardown(&f);
}

/* Status events take a different route into the same queue (enqueue_status
 * rather than enqueue_message) and carry no heap payload, so they would not
 * exercise the publication order above. What they do exercise is the queue
 * itself under a producer mix -- and a status event interleaved between a
 * message and its properties is how the original defect reordered in
 * practice. */
#if defined(_WIN32)
static DWORD WINAPI status_producer_main(LPVOID arg)
#else
static void* status_producer_main(void* arg)
#endif
{
  (void)arg;
  MQTTAsync_connectionLost* lost = mock_paho_connection_lost();
  for (int i = 0; i < RACE_ITERATIONS; ++i)
  {
    lost(mock_paho_callback_context(), NULL);
    race_yield();
  }
#if defined(_WIN32)
  return 0;
#else
  return NULL;
#endif
}

static void mixed_producers_do_not_race_with_process_loop(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);
  f.expected_events = (size_t)(RACE_ITERATIONS * 2);

  race_thread consumer;
  race_thread message_producer;
  race_thread status_producer;
  race_thread_start(&consumer, consumer_main, &f);
  race_thread_start(&message_producer, message_producer_main, &f);
  race_thread_start(&status_producer, status_producer_main, &f);
  race_thread_join(message_producer);
  race_thread_join(status_producer);
  race_thread_join(consumer);

  assert_int_equal(f.messages_seen, (size_t)RACE_ITERATIONS);
  assert_int_equal(f.events_seen, (size_t)(RACE_ITERATIONS * 2));
  assert_int_equal(f.malformed, 0);

  fixture_teardown(&f);
}

/* Events still queued when the client is destroyed must be freed, not leaked.
 *
 * Single-threaded on purpose -- see the note at the top of this file about
 * destroy() -- but it belongs with these cases because q_drain_all() is the
 * queue path nothing else reaches, and memcheck over this binary is what
 * proves the property copies inside those events are freed too. */
static void events_left_queued_at_destroy_are_freed(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);

  for (int i = 0; i < 16; ++i)
  {
    deliver_one_message();
  }
  /* No process_loop(): every event is still on the queue. */
  assert_int_equal(f.events_seen, 0);

  fixture_teardown(&f);
}

/* Collects the User Properties of the message delivered. */
typedef struct props_seen
{
  size_t count;
  size_t payload_len;
  char payload[8];
  az_iot_result end;
  char keys[32][8];
} props_seen;

static void on_event_count_props(const az_iot_mqtt_event* evt, void* ctx)
{
  props_seen* s = (props_seen*)ctx;
  if (evt->kind != AZ_IOT_MQTT_EVT_MESSAGE)
  {
    return;
  }
  s->payload_len = evt->message->payload_len;
  if (s->payload_len > 0 && s->payload_len < sizeof(s->payload))
  {
    memcpy(s->payload, evt->message->payload, s->payload_len);
  }
  size_t cursor = 0;
  az_iot_mqtt_user_property_view prop;
  while ((s->end = az_iot_mqtt_user_properties_next(&evt->message->user_properties, &cursor, &prop))
         == AZ_IOT_OK)
  {
    if (s->count < 32 && prop.key_len < sizeof(s->keys[0]))
    {
      memcpy(s->keys[s->count], prop.key, prop.key_len);
      s->keys[s->count][prop.key_len] = '\0';
    }
    s->count++;
  }
}

/* Every inbound User Property reaches the application, read in place from the
 * message the adapter kept: 24, more than any former fixed array held. */
static void inbound_user_properties_are_not_capped(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);

  static const char* const many[] = {
    "k00", "v", "k01", "v", "k02", "v", "k03", "v", "k04", "v", "k05", "v", "k06", "v", "k07", "v",
    "k08", "v", "k09", "v", "k10", "v", "k11", "v", "k12", "v", "k13", "v", "k14", "v", "k15", "v",
    "k16", "v", "k17", "v", "k18", "v", "k19", "v", "k20", "v", "k21", "v", "k22", "v", "k23", "",
  };
  mock_paho_set_inbound_user_properties(many, 24);
  props_seen seen = { 0 };
  f.client->iface->set_inbound_cb(f.client, on_event_count_props, &seen);

  deliver_one_message();
  assert_int_equal(f.client->iface->process_loop(f.client, 0), AZ_IOT_OK);

  assert_int_equal(seen.count, 24);
  /* The payload is read in place from the kept message. */
  assert_int_equal(seen.payload_len, 4);
  assert_memory_equal(seen.payload, "race", 4);
  assert_int_equal(seen.end, AZ_IOT_ERR_NOT_FOUND);
  assert_string_equal(seen.keys[0], "k00");
  assert_string_equal(seen.keys[23], "k23");

  fixture_teardown(&f);
  mock_paho_set_inbound_user_properties(k_props, K_PROPS_COUNT);
}

/* Messages the wait hook delivers as process_loop() starts waiting, and how often it ran. */
static int g_messages_to_deliver_on_wait;
static int g_wait_hook_calls;
/* When set, the wait hook starts this producer thread, so it runs only once the wait began. */
static race_thread* g_producer_to_start_on_wait;
static race_thread_fn g_producer_main;

void az_iot_test_paho_wait_hook(uint32_t timeout_ms);
void az_iot_test_paho_wait_hook(uint32_t timeout_ms)
{
  (void)timeout_ms;
  g_wait_hook_calls++;
  if (g_producer_to_start_on_wait != NULL)
  {
    race_thread_start(g_producer_to_start_on_wait, g_producer_main, NULL);
    g_producer_to_start_on_wait = NULL;
  }
  for (; g_messages_to_deliver_on_wait > 0; --g_messages_to_deliver_on_wait)
  {
    deliver_one_message();
  }
}

/* An event that arrives while process_loop() waits is dispatched before it returns, so the
 * caller's deadline checks after it see the event. */
static void an_event_arriving_during_the_wait_is_dispatched_before_return(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);
  g_wait_hook_calls = 0;
  g_messages_to_deliver_on_wait = 1;

  assert_int_equal(f.client->iface->process_loop(f.client, 1000), AZ_IOT_OK);

  assert_int_equal(g_wait_hook_calls, 1);
  assert_int_equal(f.messages_seen, 1);
  assert_int_equal(f.malformed, 0);
  fixture_teardown(&f);
}

static uint64_t monotonic_ms(void)
{
#if defined(_WIN32)
  return (uint64_t)GetTickCount64();
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

#if defined(_WIN32)
static DWORD WINAPI delayed_message_producer_main(LPVOID arg)
#else
static void* delayed_message_producer_main(void* arg)
#endif
{
  (void)arg;
#if defined(_WIN32)
  Sleep(20);
#else
  struct timespec ts = { 0, 20L * 1000000L };
  nanosleep(&ts, NULL);
#endif
  deliver_one_message();
#if defined(_WIN32)
  return 0;
#else
  return NULL;
#endif
}

/* An event queued by another thread, started as the wait begins and delayed 20 ms, wakes
 * process_loop() at once instead of after its whole timeout. */
static void an_event_wakes_the_wait_before_its_timeout(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);
  g_messages_to_deliver_on_wait = 0;

  race_thread producer;
  g_producer_main = delayed_message_producer_main;
  g_producer_to_start_on_wait = &producer;
  uint64_t start = monotonic_ms();
  while (f.messages_seen == 0 && monotonic_ms() - start < 30000u)
  {
    assert_int_equal(f.client->iface->process_loop(f.client, 30000), AZ_IOT_OK);
  }
  uint64_t elapsed = monotonic_ms() - start;
  race_thread_join(producer);

  assert_int_equal(f.messages_seen, 1);
  assert_true(elapsed < 10000u);
  fixture_teardown(&f);
}

/* A property set claiming entries it does not have is reported, not read as empty. */
static void malformed_inbound_properties_are_reported(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);
  props_seen seen = { 0 };
  f.client->iface->set_inbound_cb(f.client, on_event_count_props, &seen);

  static const MQTTAsync_message initializer = MQTTAsync_message_initializer;
  MQTTAsync_message* msg = (MQTTAsync_message*)malloc(sizeof(*msg));
  assert_non_null(msg);
  *msg = initializer;
  msg->properties = mock_paho_inbound_properties(); /* the mock reports user properties */
  msg->properties.array = NULL;
  MQTTAsync_messageArrived* arrived = mock_paho_message_arrived();
  (void)arrived(mock_paho_callback_context(), (char*)(uintptr_t) "race/topic", 10, msg);
  assert_int_equal(f.client->iface->process_loop(f.client, 0), AZ_IOT_OK);

  assert_int_equal(seen.count, 0);
  assert_int_equal(seen.end, AZ_IOT_ERR_PROTOCOL);

  /* More entries than the array holds: refused too, not read past. */
  memset(&seen, 0, sizeof(seen));
  msg = (MQTTAsync_message*)malloc(sizeof(*msg));
  assert_non_null(msg);
  *msg = initializer;
  msg->properties = mock_paho_inbound_properties();
  msg->properties.count = msg->properties.max_count + 1;
  (void)arrived(mock_paho_callback_context(), (char*)(uintptr_t) "race/topic", 10, msg);
  assert_int_equal(f.client->iface->process_loop(f.client, 0), AZ_IOT_OK);
  assert_int_equal(seen.count, 0);
  assert_int_equal(seen.end, AZ_IOT_ERR_PROTOCOL);
  fixture_teardown(&f);
}

/* A failed MQTTProperties_add() fails the publish and sends nothing, whichever property it was. */
static void a_failed_property_add_fails_the_publish(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);

  static const az_iot_mqtt_user_property props[] = { { "a", "1" }, { "b", "2" } };
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "t";
  msg.content_type = "text/plain";
  msg.response_topic = "reply/to";
  msg.payload_format_indicator = 1;
  msg.user_properties = az_iot_mqtt_user_properties_from_array(props, 2);

  /* 0: Content Type; 1: Response Topic; 2: Payload Format Indicator; 3, 4: the User Properties. */
  for (int fail_at = 0; fail_at < 5; ++fail_at)
  {
    mock_paho_set_properties_add_fail_at(fail_at);
    int const sent = mock_paho_send_calls();
    assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_ERR_OUT_OF_MEMORY);
    assert_int_equal(mock_paho_send_calls(), sent);
  }
  mock_paho_set_properties_add_fail_at(-1);
  int const sent = mock_paho_send_calls();
  assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_OK);
  assert_int_equal(mock_paho_send_calls(), sent + 1);

  /* Over the 2-byte MQTT length: refused, not truncated. Never read. */
  static const uint8_t corr[1] = { 0 };
  msg.correlation_data = corr;
  msg.correlation_data_len = 65536;
  assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(mock_paho_send_calls(), sent + 1);

  fixture_teardown(&f);
}

/** @brief The v5 message fields an inbound message carried, copied while it is delivered. */
typedef struct
{
  int messages;
  bool retain;
  uint8_t payload_format_indicator;
  char response_topic[16];
  char content_type[16];
} message_fields_seen;

static void copy_optional_text(char* dst, size_t size, const char* src)
{
  dst[0] = '\0';
  if (src != NULL && strlen(src) < size)
  {
    memcpy(dst, src, strlen(src) + 1);
  }
}

static void on_event_record_message_fields(const az_iot_mqtt_event* evt, void* ctx)
{
  message_fields_seen* s = (message_fields_seen*)ctx;
  if (evt->kind != AZ_IOT_MQTT_EVT_MESSAGE)
  {
    return;
  }
  s->messages++;
  s->retain = evt->message->retain;
  s->payload_format_indicator = evt->message->payload_format_indicator;
  copy_optional_text(s->response_topic, sizeof(s->response_topic), evt->message->response_topic);
  copy_optional_text(s->content_type, sizeof(s->content_type), evt->message->content_type);
}

/* An inbound message's Retain flag, Response Topic and Payload Format Indicator reach the
 * application, the strings copied: the delivered message outlives Paho's. */
static void inbound_retain_response_topic_and_payload_format_are_delivered(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);
  message_fields_seen seen = { 0 };
  f.client->iface->set_inbound_cb(f.client, on_event_record_message_fields, &seen);

  char response_topic[] = "reply/to";
  char content_type[] = "text/plain";
  MQTTProperty props[3];
  memset(props, 0, sizeof(props));
  props[0].identifier = MQTTPROPERTY_CODE_RESPONSE_TOPIC;
  props[0].value.data.data = response_topic;
  props[0].value.data.len = 5; /* Length-delimited: "reply", not NUL-terminated. */
  props[1].identifier = MQTTPROPERTY_CODE_PAYLOAD_FORMAT_INDICATOR;
  props[1].value.byte = 1;
  props[2].identifier = MQTTPROPERTY_CODE_CONTENT_TYPE;
  props[2].value.data.data = content_type;
  props[2].value.data.len = (int)strlen(content_type);

  static const MQTTAsync_message initializer = MQTTAsync_message_initializer;
  MQTTAsync_message* msg = (MQTTAsync_message*)malloc(sizeof(*msg));
  assert_non_null(msg);
  *msg = initializer;
  msg->retained = 1;
  msg->properties.count = 3;
  msg->properties.max_count = 3;
  msg->properties.array = props;
  MQTTAsync_messageArrived* arrived = mock_paho_message_arrived();
  (void)arrived(mock_paho_callback_context(), (char*)(uintptr_t) "race/topic", 10, msg);
  memset(response_topic, 'x', sizeof(response_topic) - 1); /* Paho's copy is gone. */
  assert_int_equal(f.client->iface->process_loop(f.client, 0), AZ_IOT_OK);

  assert_int_equal(seen.messages, 1);
  assert_true(seen.retain);
  assert_int_equal(seen.payload_format_indicator, 1);
  assert_string_equal(seen.response_topic, "reply");
  assert_string_equal(seen.content_type, "text/plain");

  /* Absent: no Response Topic, indicator 0, Retain clear. */
  memset(&seen, 0, sizeof(seen));
  msg = (MQTTAsync_message*)malloc(sizeof(*msg));
  assert_non_null(msg);
  *msg = initializer;
  (void)arrived(mock_paho_callback_context(), (char*)(uintptr_t) "race/topic", 10, msg);
  assert_int_equal(f.client->iface->process_loop(f.client, 0), AZ_IOT_OK);
  assert_int_equal(seen.messages, 1);
  assert_false(seen.retain);
  assert_int_equal(seen.payload_format_indicator, 0);
  assert_string_equal(seen.response_topic, "");
  fixture_teardown(&f);
}

/* A publish carries its Response Topic and Payload Format Indicator; an indicator other than 0 or
 * 1, or a Response Topic that is empty or has a wildcard, is refused before anything is sent. */
static void publish_sends_response_topic_and_payload_format(void** state)
{
  (void)state;
  race_fixture f;
  fixture_setup(&f);

  az_iot_mqtt_message msg = { 0 };
  msg.topic = "t";
  msg.response_topic = "reply/to";
  msg.payload_format_indicator = 1;
  mock_paho_clear_added_properties();
  assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_OK);
  const MQTTProperty* rt = mock_paho_added_property(MQTTPROPERTY_CODE_RESPONSE_TOPIC);
  assert_non_null(rt);
  assert_int_equal(rt->value.data.len, 8);
  assert_memory_equal(rt->value.data.data, "reply/to", 8);
  const MQTTProperty* pf = mock_paho_added_property(MQTTPROPERTY_CODE_PAYLOAD_FORMAT_INDICATOR);
  assert_non_null(pf);
  assert_int_equal(pf->value.byte, 1);

  /* Indicator 0 (unspecified) is not sent. */
  msg.payload_format_indicator = 0;
  mock_paho_clear_added_properties();
  assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_OK);
  assert_null(mock_paho_added_property(MQTTPROPERTY_CODE_PAYLOAD_FORMAT_INDICATOR));

  int const sent = mock_paho_send_calls();
  msg.payload_format_indicator = 2;
  assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(mock_paho_send_calls(), sent);
  msg.payload_format_indicator = 0;
  msg.response_topic = "reply/+";
  assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(mock_paho_send_calls(), sent);
  msg.response_topic = "";
  assert_int_equal(f.client->iface->publish(f.client, &msg, NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(mock_paho_send_calls(), sent);
  fixture_teardown(&f);
}

/** @brief The DISCONNECTED event's Reason String, copied; length -1: NULL. */
typedef struct
{
  int disconnects;
  int32_t protocol_code;
  int reason_string_length;
  char reason_string[160];
} disconnect_record;

static void on_event_record_disconnect(const az_iot_mqtt_event* evt, void* ctx)
{
  disconnect_record* r = (disconnect_record*)ctx;
  if (evt->kind != AZ_IOT_MQTT_EVT_DISCONNECTED)
  {
    return;
  }
  r->disconnects++;
  r->protocol_code = evt->protocol_code;
  r->reason_string_length = -1;
  if (evt->reason_string != NULL && evt->reason_string_len <= sizeof(r->reason_string))
  {
    memcpy(r->reason_string, evt->reason_string, evt->reason_string_len);
    r->reason_string_length = (int)evt->reason_string_len;
  }
}

/** @brief A server DISCONNECT with a Reason String of @p length bytes reaches the application with
 * its first AZ_IOT_MQTT_SESSION_REASON_STRING_MAX bytes. */
static void assert_disconnect_reason_string_is_kept(int length)
{
  race_fixture f;
  fixture_setup(&f);
  disconnect_record record = { 0 };
  f.client->iface->set_inbound_cb(f.client, on_event_record_disconnect, &record);
  MQTTAsync_disconnected* disconnected = mock_paho_disconnected();
  assert_non_null(disconnected);

  char reason[150];
  assert_true(length <= (int)sizeof(reason));
  for (int i = 0; i < length; ++i)
  {
    reason[i] = (char)('a' + (i % 26));
  }
  MQTTProperty property;
  memset(&property, 0, sizeof(property));
  property.identifier = MQTTPROPERTY_CODE_REASON_STRING;
  property.value.data.data = reason;
  property.value.data.len = length;
  MQTTProperties properties = MQTTProperties_initializer;
  properties.count = 1;
  properties.max_count = 1;
  properties.array = &property;
  disconnected(mock_paho_disconnected_context(), &properties, MQTTREASONCODE_QUOTA_EXCEEDED);
  /* Paho frees the properties when the callback returns: the event must carry a copy. */
  char expected[sizeof(reason)];
  memcpy(expected, reason, sizeof(reason));
  memset(reason, 'Z', sizeof(reason));
  memset(&property, 0, sizeof(property));

  assert_int_equal(f.client->iface->process_loop(f.client, 0), AZ_IOT_OK);
  assert_int_equal(record.disconnects, 1);
  assert_int_equal(record.protocol_code, MQTTREASONCODE_QUOTA_EXCEEDED);
  int const kept = length < AZ_IOT_MQTT_SESSION_REASON_STRING_MAX
      ? length
      : AZ_IOT_MQTT_SESSION_REASON_STRING_MAX;
  assert_int_equal(record.reason_string_length, kept);
  assert_memory_equal(record.reason_string, expected, (size_t)kept);

  f.client->iface->set_inbound_cb(f.client, NULL, NULL);
  fixture_teardown(&f);
}

static void a_disconnect_reason_string_is_kept_up_to_its_bound(void** state)
{
  (void)state;
  assert_disconnect_reason_string_is_kept(AZ_IOT_MQTT_SESSION_REASON_STRING_MAX);
  assert_disconnect_reason_string_is_kept(AZ_IOT_MQTT_SESSION_REASON_STRING_MAX + 1);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(inbound_messages_do_not_race_with_process_loop),
    cmocka_unit_test(mixed_producers_do_not_race_with_process_loop),
    cmocka_unit_test(events_left_queued_at_destroy_are_freed),
    cmocka_unit_test(inbound_user_properties_are_not_capped),
    cmocka_unit_test(malformed_inbound_properties_are_reported),
    cmocka_unit_test(a_failed_property_add_fails_the_publish),
    cmocka_unit_test(inbound_retain_response_topic_and_payload_format_are_delivered),
    cmocka_unit_test(publish_sends_response_topic_and_payload_format),
    cmocka_unit_test(an_event_arriving_during_the_wait_is_dispatched_before_return),
    cmocka_unit_test(an_event_wakes_the_wait_before_its_timeout),
    cmocka_unit_test(a_disconnect_reason_string_is_kept_up_to_its_bound),
  };
  return cmocka_run_group_tests_name("paho_event_queue_race_tests", tests, NULL, NULL);
}
