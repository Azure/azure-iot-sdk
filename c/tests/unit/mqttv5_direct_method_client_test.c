// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* mqttv5 direct method client unit tests, driven through the public API and the in-memory
 * mock_mqtt_iface.
 *
 * The protocol is one request and at most one result: method-request:1 arrives on
 * ih/{device}/dev/methods, method-result:1 leaves on ih/{device}/srv, both QoS 0 with the request
 * id in MQTT v5 Correlation Data and a protobuf payload (iothub.methods.v2).
 *
 * The MethodRequest frames are hand-built and the MethodResult frames hand-parsed here rather
 * than run through the SDK's own codec, so these tests fail if the two disagree instead of
 * agreeing with each other by construction.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <time.h>
#endif

#include <cmocka.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_log.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"
#include "azure/iot/mqttv5/az_iot_direct_method_client.h"

#include "internal/connection_client_internal.h"
#include "internal/mono_time.h"
#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"
#include "support/subscription_ack.h"

/* The suite runs at the default limit (0 in the options), or at the run-time limit the _tuned
 * target sets with TEST_MAX_CONCURRENT_INVOCATIONS. */
#ifdef TEST_MAX_CONCURRENT_INVOCATIONS
#define CONCURRENT_LIMIT_UNDER_TEST TEST_MAX_CONCURRENT_INVOCATIONS
#define CONCURRENT_CAPACITY TEST_MAX_CONCURRENT_INVOCATIONS
#else
#define CONCURRENT_LIMIT_UNDER_TEST 0
#define CONCURRENT_CAPACITY AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS
#endif
#define METHODS_CAPACITY AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS
#define RESULT_BODY_CAPACITY AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE
#define TEST_WORKSPACE_SIZE                          \
  AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE( \
      CONCURRENT_CAPACITY, METHODS_CAPACITY, RESULT_BODY_CAPACITY)

/* Tests holding two invocations at once need a limit of at least 2. */
#define DM_TEST_HOLDS_TWO_AT_ONCE (CONCURRENT_CAPACITY >= 2)

#define DEV_TOPIC "ih/ut-device/dev/methods"
#define SRV_TOPIC "ih/ut-device/srv"
#define RESULT_TYPE "method-result:1"
#define REQUEST_TYPE "method-request:1"

/* MethodResult.Outcome values, from iothub.methods.v2. */
#define OUTCOME_UNSPECIFIED 0
#define OUTCOME_EXECUTED 1
#define OUTCOME_METHOD_NOT_FOUND 2
#define OUTCOME_INSUFFICIENT_TIME 3
#define OUTCOME_DEVICE_BUSY 4

static void sleep_milliseconds(uint32_t milliseconds)
{
#if defined(_WIN32)
  Sleep(milliseconds);
#else
  struct timespec remaining;
  remaining.tv_sec = (time_t)(milliseconds / 1000u);
  remaining.tv_nsec = (long)(milliseconds % 1000u) * 1000000L;
  /* nanosleep() returns early when a signal arrives, which would cut the wait short and fail the
   * assertion for the wrong reason. */
  while (nanosleep(&remaining, &remaining) == -1 && errno == EINTR)
  {
  }
#endif
}

/* A response timeout is whole seconds off a monotonic clock with no test seam behind it. Anything
 * under a second would be measuring timer granularity instead of the behaviour. */
static void sleep_past_one_second(void) { sleep_milliseconds(1200u); }

/* ------------------------------------------------------------------------- */
/* protobuf frames, hand-built                                               */
/* ------------------------------------------------------------------------- */

static size_t put_varint(uint8_t* out, uint64_t value)
{
  size_t n = 0;
  while (value >= 0x80u)
  {
    out[n++] = (uint8_t)(value | 0x80u);
    value >>= 7;
  }
  out[n++] = (uint8_t)value;
  return n;
}

/* MethodRequest { method_name = 1, payload = 2, response_timeout_seconds = 3 }. A NULL
 * @p method_name or a 0 timeout leaves the field out, as proto3 does for defaults. */
static size_t build_request_n(
    uint8_t* out,
    const char* method_name,
    size_t method_name_len,
    const uint8_t* payload,
    size_t payload_len,
    uint32_t timeout_seconds)
{
  size_t n = 0;
  if (method_name != NULL)
  {
    out[n++] = 0x0A;
    n += put_varint(out + n, method_name_len);
    memcpy(out + n, method_name, method_name_len);
    n += method_name_len;
  }
  if (payload_len > 0)
  {
    out[n++] = 0x12;
    n += put_varint(out + n, payload_len);
    memcpy(out + n, payload, payload_len);
    n += payload_len;
  }
  if (timeout_seconds != 0)
  {
    out[n++] = 0x18;
    n += put_varint(out + n, timeout_seconds);
  }
  return n;
}

static size_t build_request(
    uint8_t* out,
    const char* method_name,
    const char* payload,
    uint32_t timeout_seconds)
{
  return build_request_n(
      out,
      method_name,
      method_name != NULL ? strlen(method_name) : 0,
      (const uint8_t*)payload,
      payload != NULL ? strlen(payload) : 0,
      timeout_seconds);
}

typedef struct parsed_result
{
  bool has_outcome;
  uint64_t outcome;
  int64_t status;
  const uint8_t* payload;
  size_t payload_len;
} parsed_result;

static uint64_t take_varint(const uint8_t* in, size_t len, size_t* pos)
{
  uint64_t value = 0;
  unsigned shift = 0;
  uint8_t b;
  do
  {
    assert_true(shift < 64); /* at most 10 bytes */
    assert_true(*pos < len);
    b = in[(*pos)++];
    value |= (uint64_t)(b & 0x7Fu) << shift;
    shift += 7;
  } while ((b & 0x80u) != 0);
  return value;
}

/* MethodResult { outcome = 1, status = 2, payload = 3 }, from a recorded PUBLISH. */
static parsed_result parse_result(const az_iot_mock_call* c)
{
  assert_non_null(c);
  parsed_result r;
  memset(&r, 0, sizeof(r));
  size_t pos = 0;
  while (pos < c->payload_len)
  {
    uint8_t tag = c->payload[pos++];
    if (tag == 0x08)
    {
      r.has_outcome = true;
      r.outcome = take_varint(c->payload, c->payload_len, &pos);
    }
    else if (tag == 0x10)
    {
      r.status = (int64_t)take_varint(c->payload, c->payload_len, &pos);
    }
    else if (tag == 0x1A)
    {
      r.payload_len = (size_t)take_varint(c->payload, c->payload_len, &pos);
      assert_true(pos + r.payload_len <= c->payload_len);
      r.payload = c->payload + pos;
      pos += r.payload_len;
    }
    else
    {
      fail_msg("unexpected MethodResult tag 0x%02x", tag);
    }
  }
  return r;
}

/* ------------------------------------------------------------------------- */
/* fixtures                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct invocation_record
{
  bool fired;
  int fire_count;
  char method_name[AZ_IOT_DM_METHOD_NAME_MAX];
  char payload[64];
  size_t payload_len;
  /* By value: still meaningful after the pool reuses the slot. */
  az_iot_direct_method_request request;
} invocation_record;

typedef struct fixture
{
  az_iot_connection_client conn;
  az_iot_mqttv5_direct_method_client dm;
  az_iot_mock_mqtt_client* mock;
  /* Where the registered handler records what it was given. */
  invocation_record* rec;
  uint8_t workspace[TEST_WORKSPACE_SIZE];
  az_iot_mqttv5_direct_method_client_options options;
} fixture;

/** @brief Options at the suite's limits, with @p workspace of TEST_WORKSPACE_SIZE bytes. */
static az_iot_mqttv5_direct_method_client_options options_with(uint8_t* workspace)
{
  az_iot_mqttv5_direct_method_client_options options
      = az_iot_mqttv5_direct_method_client_options_default();
  options.limits.max_concurrent_invocations = CONCURRENT_LIMIT_UNDER_TEST;
  options.workspace = workspace;
  options.workspace_size = TEST_WORKSPACE_SIZE;
  return options;
}

static void on_method(
    az_iot_direct_method_request request,
    const char* method_name,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  if (fx->rec == NULL)
  {
    return;
  }
  invocation_record* r = fx->rec;
  r->fired = true;
  r->fire_count++;
  snprintf(r->method_name, sizeof(r->method_name), "%s", method_name);
  r->payload[0] = '\0';
  r->payload_len = payload_len;
  if (payload && payload_len > 0 && payload_len < sizeof(r->payload))
  {
    memcpy(r->payload, payload, payload_len);
    r->payload[payload_len] = '\0';
  }
  r->request = request;
}

/* A second, unrelated handler that answers at once. Routing is only observable if two methods can
 * land somewhere different. */
typedef struct alt_record
{
  int fire_count;
  char method_name[64];
  az_iot_mqttv5_direct_method_client* dm;
  az_iot_result respond_result;
} alt_record;

static void on_method_alt(
    az_iot_direct_method_request request,
    const char* method_name,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  (void)payload;
  (void)payload_len;
  alt_record* a = (alt_record*)user_ctx;
  a->fire_count++;
  snprintf(a->method_name, sizeof(a->method_name), "%s", method_name);
  a->respond_result
      = az_iot_mqttv5_direct_method_respond(a->dm, request, 201, (const uint8_t*)"alt", 3);
}

static int setup(void** state)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  assert_int_equal(az_iot_test_connection_client_init(&fx->conn, &opts), AZ_IOT_OK);

  fx->options = options_with(fx->workspace);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);

  static const char* const registered[] = { "reboot", "ping", "dump", "slow" };
  for (size_t i = 0; i < sizeof(registered) / sizeof(registered[0]); ++i)
  {
    assert_int_equal(
        az_iot_mqttv5_direct_method_client_register_method(
            &fx->dm, registered[i], 0, on_method, fx),
        AZ_IOT_OK);
  }

  *state = fx;
  return 0;
}

static int teardown(void** state)
{
  fixture* fx = (fixture*)*state;
  if (fx)
  {
    az_iot_mqttv5_direct_method_client_deinit(&fx->dm);
    az_iot_test_connection_client_deinit(&fx->conn);
    free(fx);
  }
  return 0;
}

/* Most recent recorded call of `kind` whose topic equals `topic`, or NULL. */
static const az_iot_mock_call* find_call(
    az_iot_mock_mqtt_client* m,
    az_iot_mock_call_kind kind,
    const char* topic)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i - 1);
    if (c->kind == kind && strcmp(c->topic, topic) == 0)
    {
      return c;
    }
  }
  return NULL;
}

/* Most recent method-result:1 PUBLISH on @p topic, or NULL. */
static const az_iot_mock_call* find_result_on(az_iot_mock_mqtt_client* m, const char* topic)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i - 1);
    if (c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->topic, topic) == 0
        && strcmp(c->user_type, RESULT_TYPE) == 0)
    {
      return c;
    }
  }
  return NULL;
}

static const az_iot_mock_call* find_result(az_iot_mock_mqtt_client* m)
{
  return find_result_on(m, SRV_TOPIC);
}

/* Every method-result:1 PUBLISH, on any topic. */
static size_t count_results(az_iot_mock_mqtt_client* m)
{
  size_t count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i);
    if (c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->user_type, RESULT_TYPE) == 0)
    {
      count++;
    }
  }
  return count;
}

/* The most recent result answers @p request_id with @p outcome and nothing else. */
static void assert_last_result_is_outcome(
    fixture* fx,
    const uint8_t request_id[16],
    uint64_t outcome)
{
  const az_iot_mock_call* c = find_result(fx->mock);
  assert_non_null(c);
  assert_int_equal(c->correlation_data_len, 16);
  assert_memory_equal(c->correlation_data, request_id, 16);
  parsed_result r = parse_result(c);
  assert_int_equal(r.has_outcome, outcome != OUTCOME_UNSPECIFIED);
  assert_int_equal(r.outcome, outcome);
  assert_int_equal(r.status, 0);
  assert_int_equal(r.payload_len, 0);
}

/* Open and deliver CONNACK: the session is CONNECTING with only the presence filter subscribed. */
static void open_conn(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->mock);

  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &connack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

/* Ack every filter the session issued; the presence SUBACK publishes the birth. */
static void ack_presence_subscription(fixture* fx)
{
  /* Collect the packet ids first: injecting appends to the same history the iteration walks. */
  uint16_t ids[16];
  size_t id_count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = 0; i < n && id_count < (sizeof(ids) / sizeof(ids[0])); ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i);
    if (c->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE)
    {
      ids[id_count++] = c->packet_id;
    }
  }
  assert_true(id_count > 0);

  for (size_t i = 0; i < id_count; ++i)
  {
    az_iot_mqtt_event suback;
    memset(&suback, 0, sizeof(suback));
    suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
    suback.status = AZ_IOT_OK;
    suback.packet_id = ids[i];
    assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &suback));
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }
}

/* Echo the birth nonce of @p device_id back as a birth-ack so the session reaches CONNECTED. */
static void send_birth_ack_for(fixture* fx, const char* device_id)
{
  char srv[64];
  char presence[64];
  snprintf(srv, sizeof(srv), "ih/%s/srv", device_id);
  snprintf(presence, sizeof(presence), "ih/%s/dev/presence", device_id);
  const az_iot_mock_call* birth = find_call(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, srv);
  assert_non_null(birth);
  assert_int_equal(birth->correlation_data_len, 16);

  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = presence;
  ack_msg.correlation_data = nonce;
  ack_msg.correlation_data_len = sizeof(nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &ack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

static void finish_birth(fixture* fx)
{
  ack_presence_subscription(fx);
  send_birth_ack_for(fx, "ut-device");
}

/* Drive the session all the way to CONNECTED. */
static void open_to_connected(fixture* fx)
{
  open_conn(fx);
  finish_birth(fx);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
}

/* Close the session and open a new one up to CONNACK: CONNECTING, birth-ack still to come. */
static void reconnect_to_connack(fixture* fx)
{
  (void)az_iot_connection_client_close(&fx->conn);
  az_iot_mqtt_event evt;
  memset(&evt, 0, sizeof(evt));
  evt.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  evt.status = AZ_IOT_OK;
  (void)az_iot_mock_mqtt_client_inject_event(fx->mock, &evt);
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  open_conn(fx);
}

/* Deliver one service-to-device message on @p topic, with @p type_value (NULL: no `type`). */
static void inject_dm(
    fixture* fx,
    const char* topic,
    const char* type_value,
    const uint8_t* corr,
    size_t corr_len,
    const uint8_t* payload,
    size_t payload_len)
{
  /* `type` comes after 20 other properties, past any fixed array an adapter used to hold, so
   * every case here also proves it is found there. */
  az_iot_mqtt_user_property props[21];
  for (size_t i = 0; i < 20; ++i)
  {
    props[i].key = "filler";
    props[i].value = "x";
  }
  props[20].key = "type";
  props[20].value = type_value;
  az_iot_mqtt_message msg;
  memset(&msg, 0, sizeof(msg));
  msg.topic = topic;
  msg.payload = payload;
  msg.payload_len = payload_len;
  msg.correlation_data = corr;
  msg.correlation_data_len = corr_len;
  msg.qos = AZ_IOT_MQTT_QOS_0;
  msg.content_type = "application/protobuf";
  msg.user_properties = az_iot_mqtt_user_properties_from_array(props, type_value != NULL ? 21 : 20);
  az_iot_mqtt_event evt;
  memset(&evt, 0, sizeof(evt));
  evt.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  evt.message = &msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &evt));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

/* A request id: 16 bytes, all `seed`, so each request is distinguishable. */
static void make_request_id(uint8_t out[16], uint8_t seed) { memset(out, seed, 16); }

/* Send a method-request:1 for @p method_name on the methods topic. */
static void send_request(
    fixture* fx,
    uint8_t seed,
    const char* method_name,
    const char* payload,
    uint32_t timeout_seconds)
{
  uint8_t request_id[16];
  make_request_id(request_id, seed);
  uint8_t frame[512];
  size_t frame_len = build_request(frame, method_name, payload, timeout_seconds);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 16, frame, frame_len);
}

/* Run one invocation of "dump" up to where the application holds a request it has not answered. */
static void run_one_invocation_with_timeout(
    fixture* fx,
    invocation_record* rec,
    uint8_t seed,
    uint32_t timeout_seconds)
{
  rec->fired = false;
  fx->rec = rec;
  send_request(fx, seed, "dump", NULL, timeout_seconds);
  assert_true(rec->fired);
}

static void run_one_invocation(fixture* fx, invocation_record* rec, uint8_t seed)
{
  run_one_invocation_with_timeout(fx, rec, seed, 300);
}

/* Several failures are reportable only as a log line, so the text is asserted like a contract. */
typedef struct log_capture
{
  int count;
  az_iot_log_level last_level;
  char last[AZ_IOT_LOG_MESSAGE_MAX];
  char all[AZ_IOT_LOG_MESSAGE_MAX * 4];
} log_capture;

static void capture_log(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  (void)component;
  (void)file;
  (void)line;
  log_capture* c = (log_capture*)user_ctx;
  if (msg == NULL)
  {
    return;
  }
  c->count++;
  c->last_level = level;
  snprintf(c->last, sizeof(c->last), "%s", msg);
  size_t used = strlen(c->all);
  if (used + 1 < sizeof(c->all))
  {
    snprintf(c->all + used, sizeof(c->all) - used, "%s\n", msg);
  }
}

static void install_capture(log_capture* c, az_iot_log_level min_level)
{
  memset(c, 0, sizeof(*c));
  az_iot_log_sink sink;
  sink.sink = capture_log;
  sink.user_ctx = c;
  sink.min_level = min_level;
  az_iot_log_set_global_sink(&sink);
}

/* ------------------------------------------------------------------------- */
/* init, limits and workspace                                                */
/* ------------------------------------------------------------------------- */

static void init_rejects_a_null_client(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(NULL, &fx->conn, &fx->options),
      AZ_IOT_ERR_INVALID_ARG);
}

static void init_rejects_a_null_connection(void** state)
{
  (void)state;
  static uint8_t workspace[TEST_WORKSPACE_SIZE];
  const az_iot_mqttv5_direct_method_client_options options = options_with(workspace);
  az_iot_mqttv5_direct_method_client dm;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&dm, NULL, &options), AZ_IOT_ERR_INVALID_ARG);
}

static void init_against_an_mqtt_v3_connection_is_rejected(void** state)
{
  (void)state;
  az_iot_connection_client conn;
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V3;
  assert_int_equal(az_iot_test_connection_client_init(&conn, &opts), AZ_IOT_OK);

  static uint8_t workspace[TEST_WORKSPACE_SIZE];
  const az_iot_mqttv5_direct_method_client_options options = options_with(workspace);
  az_iot_mqttv5_direct_method_client dm;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&dm, &conn, &options),
      AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);

  az_iot_test_connection_client_deinit(&conn);
}

static void a_device_id_too_long_for_the_topics_says_so(void** state)
{
  (void)state;
  char long_id[AZ_IOT_MQTTV5_DM_TOPIC_MAX + 8];
  memset(long_id, 'd', sizeof(long_id) - 1);
  long_id[sizeof(long_id) - 1] = '\0';

  az_iot_connection_client conn;
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = long_id;
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  assert_int_equal(az_iot_test_connection_client_init(&conn, &opts), AZ_IOT_OK);

  static uint8_t workspace[TEST_WORKSPACE_SIZE];
  const az_iot_mqttv5_direct_method_client_options options = options_with(workspace);
  az_iot_mqttv5_direct_method_client dm;
  assert_int_equal(az_iot_mqttv5_direct_method_client_init(&dm, &conn, &options), AZ_IOT_OK);

  /* A truncated topic would listen on another device's name, so the connect attempt fails and
   * names the limit. */
  log_capture cap;
  install_capture(&cap, AZ_IOT_LOG_LEVEL_ERROR);
  az_iot_result opened = az_iot_connection_client_open(&conn);
  az_iot_log_set_global_sink(NULL);

  assert_int_not_equal(opened, AZ_IOT_OK);
  assert_true(cap.count >= 1);
  assert_non_null(strstr(cap.all, "AZ_IOT_MQTTV5_DM_TOPIC_MAX"));

  az_iot_mqttv5_direct_method_client_deinit(&dm);
  az_iot_test_connection_client_deinit(&conn);
}

static void init_does_not_subscribe_a_redundant_methods_filter(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  /* ih/ut-device/dev/# already covers ih/ut-device/dev/methods. */
  assert_non_null(find_call(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE, "ih/ut-device/dev/#"));
  assert_null(find_call(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE, DEV_TOPIC));
}

/* Nothing of @p dm is left on @p conn after a failed init. */
static void assert_nothing_left_registered(
    const az_iot_connection_client* conn,
    const az_iot_mqttv5_direct_method_client* dm)
{
  assert_int_equal(conn->required_profile_refs, 0);
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PUBLISH_RESERVATIONS; ++i)
  {
    assert_ptr_not_equal(conn->puback_reservations[i].owner, dm);
  }
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_CLIENTS; ++i)
  {
    assert_ptr_not_equal(conn->feature_client_binds[i].owner, dm);
  }
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_INBOUND_HANDLERS; ++i)
  {
    assert_false(conn->dispatch.entries[i].in_use && conn->dispatch.entries[i].user_ctx == dm);
  }
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS; ++i)
  {
    assert_ptr_not_equal(conn->feature_observers[i].user_ctx, dm);
  }
}

static void ignore_feature_event(const az_iot_connection_feature_event* event, void* user_ctx)
{
  (void)event;
  (void)user_ctx;
}

/* The connection then delivers a whole invocation to a client initialized afresh. */
static void assert_a_new_init_serves_invocations(fixture* fx, bool already_open)
{
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "dump", 0, on_method, fx),
      AZ_IOT_OK);
  if (already_open)
  {
    finish_birth(fx);
  }
  else
  {
    open_to_connected(fx);
  }
  run_one_invocation(fx, &rec, 0x61);
  assert_int_equal(rec.fire_count, 1);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  assert_non_null(find_result(fx->mock));
}

/* The client takes one feature observer and no publish reservation: init fails cleanly without
 * the observer, and succeeds with exactly one free. */
static void init_takes_one_feature_observer_and_cleans_up_without_it(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);

  static int owners[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS];
  size_t taken = 0;
  while (
      taken < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS
      && az_iot_connection_client__add_feature_observer(
             &fx->conn, AZ_IOT_CONNECTION_FEATURE_EVENT_STATE, ignore_feature_event, &owners[taken])
          == AZ_IOT_OK)
  {
    taken++;
  }
  assert_true(taken > 0);

  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &fx->options),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_nothing_left_registered(&fx->conn, &fx->dm);

  az_iot_connection_client__remove_feature_observer(&fx->conn, ignore_feature_event, &owners[0]);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PUBLISH_RESERVATIONS; ++i)
  {
    assert_ptr_not_equal(fx->conn.puback_reservations[i].owner, &fx->dm);
  }
  assert_a_new_init_serves_invocations(fx, false);

  for (size_t i = 1; i < taken; ++i)
  {
    az_iot_connection_client__remove_feature_observer(&fx->conn, ignore_feature_event, &owners[i]);
  }
}

typedef struct init_from_callback
{
  fixture* fx;
  bool tried;
  az_iot_result result;
} init_from_callback;

static void init_on_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  (void)event;
  init_from_callback* c = (init_from_callback*)user_ctx;
  if (!c->tried)
  {
    c->tried = true;
    c->result = az_iot_mqttv5_direct_method_client_init(&c->fx->dm, &c->fx->conn, &c->fx->options);
  }
}

/* The client observes no connection state, so init from inside a state callback is allowed and
 * binds to the session being opened. */
static void init_from_a_state_callback_serves_invocations(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);

  init_from_callback c = { fx, false, AZ_IOT_ERR_BUSY };
  assert_int_equal(
      az_iot_connection_client_add_state_observer(&fx->conn, init_on_state, &c), AZ_IOT_OK);
  open_conn(fx);
  assert_true(c.tried);
  assert_int_equal(c.result, AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_remove_state_observer(&fx->conn, init_on_state, &c), AZ_IOT_OK);
  assert_a_new_init_serves_invocations(fx, true);
}

/* The size query and the constant-expression macro agree, 0 fields select the defaults, and a NULL
 * or out-of-range limit has no size. */
static void the_workspace_size_matches_the_macro(void** state)
{
  (void)state;
  const az_iot_mqttv5_direct_method_client_options defaults
      = az_iot_mqttv5_direct_method_client_options_default();
  assert_null(defaults.workspace);
  assert_int_equal(defaults.workspace_size, 0);
  az_iot_mqttv5_direct_method_client_limits limits = defaults.limits;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_WORKSPACE_SIZE);
  limits = (az_iot_mqttv5_direct_method_client_limits){ 1, 1, 1 };
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(1, 1, 1));
  const az_iot_mqttv5_direct_method_client_limits largest
      = { AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT,
          AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_METHODS_LIMIT,
          AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT };
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_get_workspace_size(&largest),
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(
          AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT,
          AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_METHODS_LIMIT,
          AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT));
  for (size_t field = 0; field < 3; ++field)
  {
    limits = largest;
    size_t* const value[]
        = { &limits.max_concurrent_invocations, &limits.max_methods, &limits.max_result_body_size };
    ++*value[field];
    assert_int_equal(az_iot_mqttv5_direct_method_client_get_workspace_size(&limits), 0);
  }
  assert_int_equal(az_iot_mqttv5_direct_method_client_get_workspace_size(NULL), 0);
}

static az_iot_result init_capturing_errors(
    fixture* fx,
    const az_iot_mqttv5_direct_method_client_options* options,
    log_capture* cap)
{
  install_capture(cap, AZ_IOT_LOG_LEVEL_ERROR);
  az_iot_mqttv5_direct_method_client dm;
  az_iot_result result = az_iot_mqttv5_direct_method_client_init(&dm, &fx->conn, options);
  az_iot_log_set_global_sink(NULL);
  return result;
}

/* Any limit above its maximum, NULL options, and a NULL or too-small workspace are refused with an
 * ERROR log, before anything is attached to the connection. */
static void init_rejects_invalid_limits_and_workspaces(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);
  log_capture cap;

  for (size_t field = 0; field < 3; ++field)
  {
    az_iot_mqttv5_direct_method_client_options options = fx->options;
    size_t* const value[] = { &options.limits.max_concurrent_invocations,
                              &options.limits.max_methods,
                              &options.limits.max_result_body_size };
    static const size_t largest[] = {
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT,
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_METHODS_LIMIT,
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT,
    };
    *value[field] = largest[field] + 1u;
    assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_INVALID_ARG);
    assert_int_equal(cap.count, 1);
    assert_non_null(strstr(cap.last, "maximum"));
  }

  assert_int_equal(init_capturing_errors(fx, NULL, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.count, 1);

  az_iot_mqttv5_direct_method_client_options options = fx->options;
  options.workspace = NULL;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.count, 1);
  assert_non_null(strstr(cap.last, "needed"));

  options = fx->options;
  options.workspace_size = TEST_WORKSPACE_SIZE - 1u;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(cap.count, 1);
  assert_non_null(strstr(cap.last, "needed"));

  assert_int_equal(fx->conn.required_profile_refs, 0);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* Smallest limits, in a workspace of exactly that size at an odd address: one method can be
 * registered and a second cannot; a second request is DEVICE_BUSY; a result body of 16 bytes is
 * sent and one of 17 refused. */
static void the_smallest_limits_hold_one_method_and_a_small_result(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);
  static uint8_t unaligned[AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(1, 1, 16) + 1u];
  az_iot_mqttv5_direct_method_client_options options = { 0 };
  options.limits = (az_iot_mqttv5_direct_method_client_limits){ 1, 1, 16 };
  options.workspace = unaligned + 1;
  options.workspace_size = AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(1, 1, 16);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "dump", 0, on_method, fx),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "ping", 0, on_method, fx),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  open_to_connected(fx);

  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xC1);

  uint8_t busy_id[16];
  make_request_id(busy_id, 0xC2);
  send_request(fx, 0xC2, "dump", NULL, 300);
  assert_int_equal(rec.fire_count, 1);
  assert_last_result_is_outcome(fx, busy_id, OUTCOME_DEVICE_BUSY);

  static const uint8_t body[17] = { 0 };
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, body, sizeof(body)),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_null(find_result(fx->mock));
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, body, sizeof(body) - 1u),
      AZ_IOT_OK);
  assert_int_equal(parse_result(find_result(fx->mock)).payload_len, 16);
}

#define LARGEST_CONCURRENCY AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT

/* At the largest concurrency limit, on a connection at its default limits: every request runs,
 * the next is DEVICE_BUSY, and the first is still answered. QoS 0 results take no PUBACK slot. */
static void the_largest_concurrency_limit_holds_every_invocation(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);

  static uint8_t workspace[AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(
      LARGEST_CONCURRENCY,
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS,
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE)];
  az_iot_mqttv5_direct_method_client_options options
      = az_iot_mqttv5_direct_method_client_options_default();
  options.limits.max_concurrent_invocations = LARGEST_CONCURRENCY;
  options.workspace = workspace;
  options.workspace_size = sizeof(workspace);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "reboot", 0, on_method, fx),
      AZ_IOT_OK);
  open_to_connected(fx);

  invocation_record first = { 0 };
  fx->rec = &first;
  send_request(fx, 0, "reboot", NULL, 300);
  assert_true(first.fired);
  invocation_record rest = { 0 };
  fx->rec = &rest;
  for (int i = 1; i < LARGEST_CONCURRENCY; ++i)
  {
    send_request(fx, (uint8_t)i, "reboot", NULL, 300);
  }
  assert_int_equal(rest.fire_count, LARGEST_CONCURRENCY - 1);
  assert_int_equal(count_results(fx->mock), 0);

  uint8_t overflow_id[16];
  make_request_id(overflow_id, (uint8_t)LARGEST_CONCURRENCY);
  send_request(fx, (uint8_t)LARGEST_CONCURRENCY, "reboot", NULL, 300);
  assert_int_equal(rest.fire_count, LARGEST_CONCURRENCY - 1);
  assert_last_result_is_outcome(fx, overflow_id, OUTCOME_DEVICE_BUSY);

  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, first.request, 200, NULL, 0), AZ_IOT_OK);
}

/* deinit wipes the workspace: it held method names, request ids and results. */
static void deinit_wipes_the_workspace(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);
  for (size_t i = 0; i < sizeof(fx->workspace); ++i)
  {
    assert_int_equal(fx->workspace[i], 0);
  }
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

static void deinit_tolerates_null(void** state)
{
  (void)state;
  az_iot_mqttv5_direct_method_client_deinit(NULL);
}

/* deinit zeroes the client; a new init must not hand out the {slot, seq} a request from the
 * previous lifetime still names. */
static void a_request_from_a_previous_init_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record old = { 0 };
  run_one_invocation(fx, &old, 0x71);

  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);
  /* Sequences are seeded from the millisecond clock at init: wait until it is past the old
   * request's, however coarse the clock (about 16 ms on Windows). */
  for (int i = 0; i < 1000 && (uint32_t)az_iot_time_mono_ms() <= old.request._internal.seq; ++i)
  {
    sleep_milliseconds(1u);
  }
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "dump", 0, on_method, fx),
      AZ_IOT_OK);
  reconnect_to_connack(fx);
  finish_birth(fx);
  invocation_record fresh = { 0 };
  run_one_invocation(fx, &fresh, 0x72);
  assert_int_equal(fresh.request._internal.slot, old.request._internal.slot);
  assert_int_not_equal(fresh.request._internal.seq, old.request._internal.seq);

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, old.request, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  assert_null(find_result(fx->mock));
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, fresh.request, 200, NULL, 0), AZ_IOT_OK);
}

/* ------------------------------------------------------------------------- */
/* registration                                                              */
/* ------------------------------------------------------------------------- */

static void register_method_validates_its_arguments(void** state)
{
  fixture* fx = (fixture*)*state;
  char too_long[AZ_IOT_DM_METHOD_NAME_MAX + 1];
  memset(too_long, 'n', AZ_IOT_DM_METHOD_NAME_MAX);
  too_long[AZ_IOT_DM_METHOD_NAME_MAX] = '\0';

  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(NULL, "m", 0, on_method, fx),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, NULL, 0, on_method, fx),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "", 0, on_method, fx),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "m", 0, NULL, fx),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, too_long, 0, on_method, fx),
      AZ_IOT_ERR_INVALID_ARG);
  too_long[AZ_IOT_DM_METHOD_NAME_MAX - 1] = '\0';
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, too_long, 0, on_method, fx),
      AZ_IOT_OK);
  /* No request waits longer than the maximum response timeout, so no method may need more. */
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(
          &fx->dm, "m", AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS + 1u, on_method, fx),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(
          &fx->dm, "m", AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS, on_method, fx),
      AZ_IOT_OK);
}

static void unregister_method_validates_its_arguments(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_unregister_method(NULL, "reboot"), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_unregister_method(&fx->dm, NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_unregister_method(&fx->dm, "never"), AZ_IOT_ERR_NOT_FOUND);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_unregister_method(&fx->dm, "reboot"), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_unregister_method(&fx->dm, "reboot"),
      AZ_IOT_ERR_NOT_FOUND);
}

static void the_method_list_reports_when_it_is_full(void** state)
{
  fixture* fx = (fixture*)*state;
  /* setup() registered four. */
  for (size_t i = 4; i < METHODS_CAPACITY; ++i)
  {
    char name[16];
    snprintf(name, sizeof(name), "m%u", (unsigned)i);
    assert_int_equal(
        az_iot_mqttv5_direct_method_client_register_method(&fx->dm, name, 0, on_method, fx),
        AZ_IOT_OK);
  }
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "one-more", 0, on_method, fx),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  /* Re-registering an existing name needs no new entry. */
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "reboot", 5, on_method, fx),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_unregister_method(&fx->dm, "ping"), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "one-more", 0, on_method, fx),
      AZ_IOT_OK);
}

/* Registering a name again replaces its handler and minimum. */
static void registering_a_method_twice_updates_it(void** state)
{
  fixture* fx = (fixture*)*state;
  alt_record alt = { 0 };
  alt.dm = &fx->dm;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "reboot", 0, on_method_alt, &alt),
      AZ_IOT_OK);
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  send_request(fx, 0x11, "reboot", NULL, 30);
  assert_false(rec.fired);
  assert_int_equal(alt.fire_count, 1);

  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(
          &fx->dm, "reboot", 60, on_method_alt, &alt),
      AZ_IOT_OK);
  uint8_t request_id[16];
  make_request_id(request_id, 0x12);
  send_request(fx, 0x12, "reboot", NULL, 30);
  assert_int_equal(alt.fire_count, 1);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_INSUFFICIENT_TIME);
}

/* Unregistering a method leaves an invocation of it that is already running answerable. */
static void unregistering_a_method_leaves_its_live_invocation_alone(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0x21);
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_unregister_method(&fx->dm, "dump"), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  assert_non_null(find_result(fx->mock));

  uint8_t request_id[16];
  make_request_id(request_id, 0x22);
  send_request(fx, 0x22, "dump", NULL, 300);
  assert_int_equal(rec.fire_count, 1);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
}

/* ------------------------------------------------------------------------- */
/* EXECUTED                                                                  */
/* ------------------------------------------------------------------------- */

static void a_registered_method_runs_and_its_result_is_published(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t request_id[16];
  for (size_t i = 0; i < 16; ++i)
  {
    request_id[i] = (uint8_t)(0xE0 + i);
  }
  uint8_t frame[64];
  size_t frame_len = build_request(frame, "reboot", "{\"delay\":5}", 30);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 16, frame, frame_len);

  assert_int_equal(rec.fire_count, 1);
  assert_string_equal(rec.method_name, "reboot");
  assert_string_equal(rec.payload, "{\"delay\":5}");
  assert_int_equal(count_results(fx->mock), 0);

  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(
          &fx->dm, rec.request, 200, (const uint8_t*)"{\"ok\":true}", 11),
      AZ_IOT_OK);

  const az_iot_mock_call* c = find_result(fx->mock);
  assert_non_null(c);
  assert_int_equal(c->qos, AZ_IOT_MQTT_QOS_0);
  assert_false(c->retain);
  assert_string_equal(c->content_type, "application/protobuf");
  assert_int_equal(c->message_expiry_seconds, 0);
  assert_int_equal(c->correlation_data_len, 16);
  assert_memory_equal(c->correlation_data, request_id, 16);
  assert_string_equal(az_iot_mock_call_user_property(c, "type"), RESULT_TYPE);
  assert_int_equal(c->user_properties_count, 1);
  /* 0x08 0x01 | 0x10 0xC8 0x01 | 0x1A 0x0B {"ok":true} */
  static const uint8_t expected[] = { 0x08, 0x01, 0x10, 0xC8, 0x01, 0x1A, 0x0B, '{', '"',
                                      'o',  'k',  '"',  ':',  't',  'r',  'u',  'e', '}' };
  assert_int_equal(c->payload_len, sizeof(expected));
  assert_memory_equal(c->payload, expected, sizeof(expected));
  assert_int_equal(count_results(fx->mock), 1);
}

static void a_zero_status_and_an_empty_body_are_left_out(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0x31);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 0, NULL, 0), AZ_IOT_OK);
  const az_iot_mock_call* c = find_result(fx->mock);
  assert_non_null(c);
  assert_int_equal(c->payload_len, 2);
  assert_int_equal(c->payload[0], 0x08);
  assert_int_equal(c->payload[1], OUTCOME_EXECUTED);
}

static void a_negative_status_reaches_the_wire(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0x32);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, -42, NULL, 0), AZ_IOT_OK);
  parsed_result r = parse_result(find_result(fx->mock));
  assert_int_equal(r.outcome, OUTCOME_EXECUTED);
  assert_int_equal((int32_t)r.status, -42);
}

static void each_registered_method_runs_its_own_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  alt_record alt = { 0 };
  alt.dm = &fx->dm;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "alt", 0, on_method_alt, &alt),
      AZ_IOT_OK);
  open_to_connected(fx);

  invocation_record rec = { 0 };
  fx->rec = &rec;
  send_request(fx, 0x41, "alt", NULL, 30);
  assert_int_equal(alt.fire_count, 1);
  assert_string_equal(alt.method_name, "alt");
  assert_false(rec.fired);
  /* The handler answered from inside the dispatch. */
  assert_int_equal(alt.respond_result, AZ_IOT_OK);
  parsed_result r = parse_result(find_result(fx->mock));
  assert_int_equal(r.outcome, OUTCOME_EXECUTED);
  assert_int_equal(r.status, 201);
  assert_int_equal(r.payload_len, 3);

  send_request(fx, 0x42, "ping", NULL, 30);
  assert_int_equal(alt.fire_count, 1);
  assert_true(rec.fired);
  assert_string_equal(rec.method_name, "ping");
}

/* A timeout the service never sends (absent, 0 or above 300) makes the request invalid: an empty
 * MethodResult answers it, the handler does not run and no invocation is held. */
static void a_timeout_outside_1_to_300_is_answered_with_an_empty_result(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t request_id[16];
  make_request_id(request_id, 0x51);
  send_request(fx, 0x51, "dump", NULL, 0);
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_UNSPECIFIED);
  make_request_id(request_id, 0x52);
  send_request(fx, 0x52, "dump", NULL, AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS + 1u);
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_UNSPECIFIED);

  invocation_record held[CONCURRENT_CAPACITY];
  memset(held, 0, sizeof(held));
  for (size_t i = 0; i < CONCURRENT_CAPACITY; ++i)
  {
    run_one_invocation(fx, &held[i], (uint8_t)(0x80 + i));
  }
}

/* The deadline is the receipt time plus the full response timeout, in milliseconds. */
static void the_deadline_is_receipt_plus_the_response_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  uint64_t const before = az_iot_time_mono_ms();
  run_one_invocation_with_timeout(fx, &rec, 0x53, 45);
  uint64_t const after = az_iot_time_mono_ms();
  uint64_t const deadline = fx->dm._internal.invocations[rec.request._internal.slot].deadline_ms;
  assert_true(deadline >= before + 45000u);
  assert_true(deadline <= after + 45000u);
}

/* A payload past the 128 KiB the service sends is still handed over whole: the client imposes no
 * limit of its own on what it receives. */
static void a_request_payload_past_128_kib_reaches_the_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  size_t const payload_len = 128u * 1024u + 1u;
  uint8_t* payload = (uint8_t*)malloc(payload_len);
  uint8_t* frame = (uint8_t*)malloc(payload_len + 32u);
  assert_non_null(payload);
  assert_non_null(frame);
  memset(payload, 'p', payload_len);
  size_t frame_len = build_request_n(frame, "dump", 4, payload, payload_len, 30);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t request_id[16];
  make_request_id(request_id, 0x54);
  /* Past the mock's queued-payload buffer, so it goes straight to the subscription's handler. */
  az_iot_mqtt_user_property type = { "type", REQUEST_TYPE };
  az_iot_mqtt_message msg;
  memset(&msg, 0, sizeof(msg));
  msg.topic = DEV_TOPIC;
  msg.payload = frame;
  msg.payload_len = frame_len;
  msg.correlation_data = request_id;
  msg.correlation_data_len = sizeof(request_id);
  msg.content_type = "application/protobuf";
  msg.user_properties = az_iot_mqtt_user_properties_from_array(&type, 1);
  assert_true(az_iot_dispatch_route(&fx->conn.dispatch, &msg));
  free(frame);
  free(payload);
  assert_true(rec.fired);
  assert_int_equal(rec.payload_len, payload_len);
}

static void unknown_request_fields_are_skipped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  /* f15 varint, then the request, then f16 bytes. */
  uint8_t frame[64] = { 0x78, 0x2A };
  size_t frame_len = 2;
  frame_len += build_request(frame + frame_len, "ping", "x", 30);
  frame[frame_len++] = 0x82;
  frame[frame_len++] = 0x01;
  frame[frame_len++] = 0x01;
  frame[frame_len++] = 'y';
  uint8_t request_id[16];
  make_request_id(request_id, 0x55);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 16, frame, frame_len);
  assert_true(rec.fired);
  assert_string_equal(rec.method_name, "ping");
  assert_string_equal(rec.payload, "x");
}

#if DM_TEST_HOLDS_TWO_AT_ONCE
/* The service never resends a request, so a repeated request id is a new request: no store of
 * completed ids is kept. Each gets its own invocation and its own result. */
static void a_repeated_request_id_is_a_new_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record first = { 0 };
  run_one_invocation(fx, &first, 0x56);
  invocation_record second = { 0 };
  run_one_invocation(fx, &second, 0x56);
  assert_int_not_equal(first.request._internal.seq, second.request._internal.seq);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, first.request, 200, NULL, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, second.request, 201, NULL, 0), AZ_IOT_OK);
  assert_int_equal(count_results(fx->mock), 2);
}
#endif

/* ------------------------------------------------------------------------- */
/* rejections                                                                */
/* ------------------------------------------------------------------------- */

static void an_unregistered_method_is_answered_method_not_found(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t request_id[16];
  make_request_id(request_id, 0x61);
  send_request(fx, 0x61, "never-registered", "{}", 30);
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
  const az_iot_mock_call* c = find_result(fx->mock);
  assert_int_equal(c->qos, AZ_IOT_MQTT_QOS_0);
  assert_string_equal(c->content_type, "application/protobuf");
  assert_int_equal(c->message_expiry_seconds, 0);
  assert_int_equal(count_results(fx->mock), 1);
}

static void method_names_match_case_sensitively(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t request_id[16];
  make_request_id(request_id, 0x62);
  send_request(fx, 0x62, "Reboot", NULL, 30);
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
}

static void an_empty_or_missing_method_name_is_method_not_found(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t request_id[16];
  make_request_id(request_id, 0x63);
  send_request(fx, 0x63, "", NULL, 30);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
  make_request_id(request_id, 0x64);
  send_request(fx, 0x64, NULL, NULL, 30);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
  assert_false(rec.fired);
}

/* A name longer than any registration can hold is never truncated into a match. */
static void a_method_name_past_the_bound_is_method_not_found_not_truncated(void** state)
{
  fixture* fx = (fixture*)*state;
  char longest[AZ_IOT_DM_METHOD_NAME_MAX];
  memset(longest, 'n', sizeof(longest) - 1);
  longest[sizeof(longest) - 1] = '\0';
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, longest, 0, on_method, fx),
      AZ_IOT_OK);
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;

  char longer[AZ_IOT_DM_METHOD_NAME_MAX + 1];
  memset(longer, 'n', sizeof(longer) - 1);
  longer[sizeof(longer) - 1] = '\0';
  uint8_t request_id[16];
  make_request_id(request_id, 0x65);
  send_request(fx, 0x65, longer, NULL, 30);
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);

  send_request(fx, 0x66, longest, NULL, 30);
  assert_true(rec.fired);
  assert_string_equal(rec.method_name, longest);
}

/* "reboot\0x" must not match "reboot". */
static void a_method_name_with_an_embedded_nul_is_method_not_found(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t frame[64];
  size_t frame_len = build_request_n(frame, "reboot\0x", 8, NULL, 0, 30);
  uint8_t request_id[16];
  make_request_id(request_id, 0x67);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 16, frame, frame_len);
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
}

/* A timeout under the handler's minimum is INSUFFICIENT_TIME; one equal to it runs. */
static void a_timeout_under_the_minimum_is_insufficient_time(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "slow", 10, on_method, fx),
      AZ_IOT_OK);
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t request_id[16];
  make_request_id(request_id, 0x71);
  send_request(fx, 0x71, "slow", NULL, 9);
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_INSUFFICIENT_TIME);

  send_request(fx, 0x72, "slow", NULL, 10);
  assert_true(rec.fired);
}

/* Every invocation is held unanswered: the next request is DEVICE_BUSY without running its
 * handler, and answering one frees room for the next. */
static void a_request_past_the_concurrency_limit_is_device_busy(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record held[CONCURRENT_CAPACITY];
  memset(held, 0, sizeof(held));
  for (size_t i = 0; i < CONCURRENT_CAPACITY; ++i)
  {
    run_one_invocation(fx, &held[i], (uint8_t)(0x80 + i));
  }
  assert_int_equal(count_results(fx->mock), 0);

  invocation_record busy = { 0 };
  fx->rec = &busy;
  uint8_t request_id[16];
  make_request_id(request_id, 0x7F);
  send_request(fx, 0x7F, "dump", NULL, 300);
  assert_false(busy.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_DEVICE_BUSY);

  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, held[0].request, 200, NULL, 0), AZ_IOT_OK);
  send_request(fx, 0x7E, "dump", NULL, 300);
  assert_true(busy.fired);
}

/* The rules apply in order: an unknown name and a short timeout are reported as such even when
 * every invocation is in use, and a rejection holds no invocation. */
static void rejections_are_checked_in_order_and_hold_no_capacity(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(&fx->dm, "slow", 10, on_method, fx),
      AZ_IOT_OK);
  open_to_connected(fx);

  invocation_record rec = { 0 };
  fx->rec = &rec;
  for (uint8_t i = 0; i < 2u * CONCURRENT_CAPACITY; ++i)
  {
    send_request(fx, i, "never-registered", NULL, 30);
  }
  assert_false(rec.fired);

  invocation_record held[CONCURRENT_CAPACITY];
  memset(held, 0, sizeof(held));
  for (size_t i = 0; i < CONCURRENT_CAPACITY; ++i)
  {
    run_one_invocation(fx, &held[i], (uint8_t)(0x80 + i));
  }

  uint8_t request_id[16];
  make_request_id(request_id, 0xA1);
  send_request(fx, 0xA1, "never-registered", NULL, 30);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
  make_request_id(request_id, 0xA2);
  send_request(fx, 0xA2, "slow", NULL, 5);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_INSUFFICIENT_TIME);
  make_request_id(request_id, 0xA3);
  send_request(fx, 0xA3, "slow", NULL, 30);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_DEVICE_BUSY);
}

/* A payload that is not a MethodRequest still has a request id to answer: an empty MethodResult
 * (OUTCOME_UNSPECIFIED) ends the caller's wait at once. */
static void an_undecodable_request_is_answered_with_an_empty_result(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  static const uint8_t garbage[] = { 0x0A, 0x40, 'r' };
  uint8_t request_id[16];
  make_request_id(request_id, 0xB1);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 16, garbage, sizeof(garbage));
  assert_false(rec.fired);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_UNSPECIFIED);
  assert_int_equal(find_result(fx->mock)->payload_len, 0);
}

/* Without a 16-byte request id there is nothing to answer under: the request is dropped. */
static void a_request_without_a_16_byte_request_id_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t frame[64];
  size_t frame_len = build_request(frame, "reboot", NULL, 30);
  uint8_t request_id[17];
  memset(request_id, 0xB2, sizeof(request_id));
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, NULL, 0, frame, frame_len);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 15, frame, frame_len);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 17, frame, frame_len);
  inject_dm(fx, DEV_TOPIC, REQUEST_TYPE, request_id, 15, (const uint8_t*)"\x0A\x40", 2);
  assert_false(rec.fired);
  assert_int_equal(count_results(fx->mock), 0);
}

/* Only method-request:1 is a request: no `type`, another version, and the device's own result
 * type are ignored. */
static void a_message_of_another_type_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t frame[64];
  size_t frame_len = build_request(frame, "reboot", NULL, 30);
  uint8_t request_id[16];
  make_request_id(request_id, 0xB3);
  static const char* const types[]
      = { NULL, "method-request:2", "method-request", RESULT_TYPE, "probe:1", "exec:1" };
  for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
  {
    inject_dm(fx, DEV_TOPIC, types[i], request_id, 16, frame, frame_len);
  }
  assert_false(rec.fired);
  assert_int_equal(count_results(fx->mock), 0);
}

/* Only the exact methods topic is part of the protocol. */
static void a_message_below_the_methods_topic_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->rec = &rec;
  uint8_t frame[64];
  size_t frame_len = build_request(frame, "reboot", NULL, 30);
  uint8_t request_id[16];
  make_request_id(request_id, 0xB4);
  inject_dm(fx, DEV_TOPIC "/reboot", REQUEST_TYPE, request_id, 16, frame, frame_len);
  inject_dm(fx, "ih/ut-device/dev/methodsx", REQUEST_TYPE, request_id, 16, frame, frame_len);
  assert_false(rec.fired);
  assert_int_equal(count_results(fx->mock), 0);
}

/* A rejection that cannot be sent is logged; nothing is kept to resend. */
static void a_rejection_that_cannot_be_sent_is_logged_and_not_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  log_capture cap;
  install_capture(&cap, AZ_IOT_LOG_LEVEL_ERROR);
  send_request(fx, 0xB5, "never-registered", NULL, 30);
  az_iot_log_set_global_sink(NULL);
  assert_non_null(strstr(cap.all, "could not send the method result"));
  assert_int_equal(count_results(fx->mock), 1);
  send_request(fx, 0xB6, "never-registered", NULL, 30);
  assert_int_equal(count_results(fx->mock), 2);
  uint8_t request_id[16];
  make_request_id(request_id, 0xB6);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
}

/* ------------------------------------------------------------------------- */
/* respond                                                                   */
/* ------------------------------------------------------------------------- */

static void respond_names_the_argument_it_was_given_wrong(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xB9);

  log_capture cap;
  install_capture(&cap, AZ_IOT_LOG_LEVEL_ERROR);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 4),
      AZ_IOT_ERR_INVALID_ARG);
  az_iot_log_set_global_sink(NULL);
  assert_int_equal(cap.count, 1);
  assert_non_null(strstr(cap.last, "payload_len"));

  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(NULL, rec.request, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);

  /* Neither attempt consumed the request. */
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
}

static void responding_twice_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xC1);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 500, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(count_results(fx->mock), 1);
}

/* Once a slot is reused, the old request names a newer invocation's slot and must not answer it
 * under that invocation's request id. */
static void a_reused_slot_refuses_the_old_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record old = { 0 };
  run_one_invocation(fx, &old, 0xC2);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, old.request, 200, NULL, 0), AZ_IOT_OK);
  invocation_record current = { 0 };
  for (size_t i = 0; i < CONCURRENT_CAPACITY; ++i)
  {
    run_one_invocation(fx, &current, (uint8_t)(0xD0 + i));
  }
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, old.request, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  assert_null(find_result(fx->mock));
}

static void respond_rejects_a_request_this_client_never_handed_out(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xC3);

  az_iot_direct_method_request other_owner = rec.request;
  other_owner._internal.owner = &other_owner;
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, other_owner, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  az_iot_direct_method_request out_of_range = rec.request;
  out_of_range._internal.slot = CONCURRENT_CAPACITY;
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, out_of_range, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  az_iot_direct_method_request mqttv3 = rec.request;
  mqttv3._internal.profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V3;
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, mqttv3, 200, NULL, 0),
      AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
  assert_int_equal(count_results(fx->mock), 0);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
}

static void the_sequence_counter_skips_zero_on_wrap(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  fx->dm._internal.next_seq = 0xFFFFFFFFu;
  run_one_invocation(fx, &rec, 0xC4);
  assert_int_equal(rec.request._internal.seq, 1u);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
}

/* The service has stopped waiting: no result is sent, and the request stays refused as TIMEOUT. */
static void respond_after_the_response_timeout_sends_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation_with_timeout(fx, &rec, 0xC5, 1);
  sleep_past_one_second();
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(count_results(fx->mock), 0);
}

/* An invocation past its deadline is reclaimed by the next request, which then runs instead of
 * being DEVICE_BUSY; the reclaimed request answers TIMEOUT. */
static void an_overdue_invocation_is_reclaimed_by_the_next_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record held[CONCURRENT_CAPACITY];
  memset(held, 0, sizeof(held));
  for (size_t i = 0; i < CONCURRENT_CAPACITY; ++i)
  {
    run_one_invocation_with_timeout(fx, &held[i], (uint8_t)(0x80 + i), 1);
  }
  sleep_past_one_second();

  log_capture cap;
  install_capture(&cap, AZ_IOT_LOG_LEVEL_WARN);
  invocation_record next = { 0 };
  run_one_invocation(fx, &next, 0xC6);
  az_iot_log_set_global_sink(NULL);
  assert_non_null(strstr(cap.all, "'dump' was not answered within its response timeout"));
  assert_int_equal(count_results(fx->mock), 0);
  for (size_t i = 0; i < CONCURRENT_CAPACITY; ++i)
  {
    assert_int_equal(
        az_iot_mqttv5_direct_method_respond(&fx->dm, held[i].request, 200, NULL, 0),
        AZ_IOT_ERR_TIMEOUT);
  }
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, next.request, 200, NULL, 0), AZ_IOT_OK);
}

static void an_invocation_inside_its_timeout_is_not_reclaimed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record held[CONCURRENT_CAPACITY];
  memset(held, 0, sizeof(held));
  for (size_t i = 0; i < CONCURRENT_CAPACITY; ++i)
  {
    run_one_invocation_with_timeout(fx, &held[i], (uint8_t)(0x80 + i), 5);
  }
  sleep_past_one_second();
  uint8_t request_id[16];
  make_request_id(request_id, 0xC7);
  send_request(fx, 0xC7, "dump", NULL, 30);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_DEVICE_BUSY);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, held[0].request, 200, NULL, 0), AZ_IOT_OK);
}

static void respond_keeps_the_request_when_the_body_does_not_fit(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xC8);
  static uint8_t body[RESULT_BODY_CAPACITY + 1];
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, body, sizeof(body)),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(count_results(fx->mock), 0);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, body, sizeof(body) - 1u),
      AZ_IOT_OK);
  assert_int_equal(parse_result(find_result(fx->mock)).payload_len, RESULT_BODY_CAPACITY);
}

/* Not connected: nothing was sent, so the request stays live and can be answered once the
 * connection is back, within its timeout. */
static void respond_while_not_connected_keeps_the_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xC9);
  reconnect_to_connack(fx);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_NOT_CONNECTED);
  finish_birth(fx);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  assert_int_equal(count_results(fx->mock), 1);
}

/* An adapter that sends nothing for now (busy, or no room in its buffer) leaves the request live;
 * any other publish failure ends it. */
static void a_retryable_publish_failure_keeps_the_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xCA);
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_BUSY);
  az_iot_mock_mqtt_client_set_next_result(
      fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);

  invocation_record failed = { 0 };
  run_one_invocation(fx, &failed, 0xCB);
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_INTERNAL);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, failed.request, 200, NULL, 0),
      AZ_IOT_ERR_INTERNAL);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, failed.request, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
}

/* A reconnect to the same hub and id keeps unanswered invocations. */
static void an_invocation_survives_a_reconnect_to_the_same_identity(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xCC);
  reconnect_to_connack(fx);
  finish_birth(fx);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  assert_int_equal(count_results(fx->mock), 1);
}

/* What DPS does on an assignment to another hub or device id: count it, then tell the
 * IDENTITY_CHANGED observers. */
static void announce_identity_change(az_iot_connection_client* conn)
{
  ++conn->identity_changes;
  az_iot_connection_feature_event const event = { AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED,
                                                  NULL,
                                                  AZ_IOT_CONNECTION_SESSION_END_LOST,
                                                  NULL,
                                                  NULL,
                                                  NULL };
  for (size_t i = 0; i < conn->opts.limits.max_feature_observers; ++i)
  {
    const az_iot_connection_feature_observer* observer = &conn->feature_observers[i];
    if (observer->cb != NULL
        && (observer->events & AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED))
    {
      observer->cb(&event, observer->user_ctx);
    }
  }
}

/* Close, move the connection to @p new_hub or @p new_device_id (NULL keeps each), announce the
 * change as DPS does, and reconnect to CONNECTED. */
static void reassign_and_reconnect(fixture* fx, const char* new_hub, const char* new_device_id)
{
  (void)az_iot_connection_client_close(&fx->conn);
  az_iot_mqtt_event evt;
  memset(&evt, 0, sizeof(evt));
  evt.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  (void)az_iot_mock_mqtt_client_inject_event(fx->mock, &evt);
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  if (new_hub != NULL)
  {
    assert_int_equal(az_iot_connection_client__set_iothub_hostname(&fx->conn, new_hub), AZ_IOT_OK);
  }
  if (new_device_id != NULL)
  {
    assert_int_equal(az_iot_connection_client__set_device_id(&fx->conn, new_device_id), AZ_IOT_OK);
  }
  announce_identity_change(&fx->conn);
  open_conn(fx);
  ack_presence_subscription(fx);
  send_birth_ack_for(fx, new_device_id != NULL ? new_device_id : "ut-device");
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
}

/* An invocation of the previous identity is not answered under the new one; the new identity's
 * topics serve new requests. */
static void assert_invocations_end_on_reassignment(
    fixture* fx,
    const char* new_hub,
    const char* new_device_id)
{
  open_to_connected(fx);
  invocation_record rec = { 0 };
  run_one_invocation(fx, &rec, 0xD8);

  reassign_and_reconnect(fx, new_hub, new_device_id);

  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(count_results(fx->mock), 0);

  const char* device_id = new_device_id != NULL ? new_device_id : "ut-device";
  char dev_topic[64];
  char srv_topic[64];
  snprintf(dev_topic, sizeof(dev_topic), "ih/%s/dev/methods", device_id);
  snprintf(srv_topic, sizeof(srv_topic), "ih/%s/srv", device_id);
  invocation_record next = { 0 };
  fx->rec = &next;
  uint8_t frame[64];
  size_t frame_len = build_request(frame, "dump", NULL, 30);
  uint8_t request_id[16];
  make_request_id(request_id, 0xD9);
  inject_dm(fx, dev_topic, REQUEST_TYPE, request_id, 16, frame, frame_len);
  assert_true(next.fired);
  assert_int_equal(
      az_iot_mqttv5_direct_method_respond(&fx->dm, next.request, 200, NULL, 0), AZ_IOT_OK);
  assert_non_null(find_result_on(fx->mock, srv_topic));
}

static void invocations_of_a_previous_device_id_end(void** state)
{
  assert_invocations_end_on_reassignment((fixture*)*state, NULL, "ut-device-2");
}

/* DPS can move the device to another hub keeping its id: the topics are the same, but the
 * invocations belong to the old hub. */
static void invocations_of_a_previous_hub_end(void** state)
{
  assert_invocations_end_on_reassignment((fixture*)*state, "otherhub.example", NULL);
}

/* ------------------------------------------------------------------------- */
/* handlers that act on the client                                           */
/* ------------------------------------------------------------------------- */

/* The handler tears the client down and its storage is reused. Nothing may touch that storage
 * after the handler returns. */
static void on_method_deinit_and_reuse(
    az_iot_direct_method_request request,
    const char* method_name,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  (void)request;
  (void)method_name;
  (void)payload;
  (void)payload_len;
  fixture* fx = (fixture*)user_ctx;
  az_iot_mqttv5_direct_method_client_deinit(&fx->dm);
  memset(&fx->dm, 0xA5, sizeof(fx->dm));
}

static void a_handler_that_deinitializes_the_client_is_left_alone(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(
          &fx->dm, "teardown", 0, on_method_deinit_and_reuse, fx),
      AZ_IOT_OK);
  open_to_connected(fx);
  send_request(fx, 0xE1, "teardown", NULL, 30);

  const uint8_t* bytes = (const uint8_t*)&fx->dm;
  for (size_t i = 0; i < sizeof(fx->dm); ++i)
  {
    assert_int_equal(bytes[i], 0xA5);
  }
  assert_int_equal(count_results(fx->mock), 0);
  /* The teardown deinitializes it again. */
  memset(&fx->dm, 0, sizeof(fx->dm));
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

typedef struct unregister_record
{
  az_iot_mqttv5_direct_method_client* dm;
  char method_name[AZ_IOT_DM_METHOD_NAME_MAX];
  az_iot_result unregister_result;
  az_iot_result respond_result;
} unregister_record;

/* Unregisters its own method, which wipes the registration, then reads the name and answers. */
static void on_method_unregister_self(
    az_iot_direct_method_request request,
    const char* method_name,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  (void)payload;
  (void)payload_len;
  unregister_record* r = (unregister_record*)user_ctx;
  r->unregister_result = az_iot_mqttv5_direct_method_client_unregister_method(r->dm, method_name);
  snprintf(r->method_name, sizeof(r->method_name), "%s", method_name);
  r->respond_result = az_iot_mqttv5_direct_method_respond(r->dm, request, 200, NULL, 0);
}

static void a_handler_that_unregisters_its_method_can_still_answer(void** state)
{
  fixture* fx = (fixture*)*state;
  unregister_record r = { 0 };
  r.dm = &fx->dm;
  assert_int_equal(
      az_iot_mqttv5_direct_method_client_register_method(
          &fx->dm, "once", 0, on_method_unregister_self, &r),
      AZ_IOT_OK);
  open_to_connected(fx);
  send_request(fx, 0xE2, "once", NULL, 30);
  assert_int_equal(r.unregister_result, AZ_IOT_OK);
  assert_string_equal(r.method_name, "once");
  assert_int_equal(r.respond_result, AZ_IOT_OK);
  assert_int_equal(parse_result(find_result(fx->mock)).outcome, OUTCOME_EXECUTED);

  uint8_t request_id[16];
  make_request_id(request_id, 0xE3);
  send_request(fx, 0xE3, "once", NULL, 30);
  assert_last_result_is_outcome(fx, request_id, OUTCOME_METHOD_NOT_FOUND);
}

int main(void)
{
#define T(name) cmocka_unit_test_setup_teardown(name, setup, teardown)
  const struct CMUnitTest tests[] = {
    T(init_rejects_a_null_client),
    cmocka_unit_test(init_rejects_a_null_connection),
    cmocka_unit_test(init_against_an_mqtt_v3_connection_is_rejected),
    cmocka_unit_test(a_device_id_too_long_for_the_topics_says_so),
    T(init_does_not_subscribe_a_redundant_methods_filter),
    T(init_takes_one_feature_observer_and_cleans_up_without_it),
    T(init_from_a_state_callback_serves_invocations),
    cmocka_unit_test(the_workspace_size_matches_the_macro),
    T(init_rejects_invalid_limits_and_workspaces),
    T(the_smallest_limits_hold_one_method_and_a_small_result),
    T(the_largest_concurrency_limit_holds_every_invocation),
    T(deinit_wipes_the_workspace),
    cmocka_unit_test(deinit_tolerates_null),
    T(a_request_from_a_previous_init_is_refused),
    T(register_method_validates_its_arguments),
    T(unregister_method_validates_its_arguments),
    T(the_method_list_reports_when_it_is_full),
    T(registering_a_method_twice_updates_it),
    T(unregistering_a_method_leaves_its_live_invocation_alone),
    T(a_registered_method_runs_and_its_result_is_published),
    T(a_zero_status_and_an_empty_body_are_left_out),
    T(a_negative_status_reaches_the_wire),
    T(each_registered_method_runs_its_own_handler),
    T(a_timeout_outside_1_to_300_is_answered_with_an_empty_result),
    T(the_deadline_is_receipt_plus_the_response_timeout),
    T(a_request_payload_past_128_kib_reaches_the_handler),
    T(unknown_request_fields_are_skipped),
#if DM_TEST_HOLDS_TWO_AT_ONCE
    T(a_repeated_request_id_is_a_new_request),
#endif
    T(an_unregistered_method_is_answered_method_not_found),
    T(method_names_match_case_sensitively),
    T(an_empty_or_missing_method_name_is_method_not_found),
    T(a_method_name_past_the_bound_is_method_not_found_not_truncated),
    T(a_method_name_with_an_embedded_nul_is_method_not_found),
    T(a_timeout_under_the_minimum_is_insufficient_time),
    T(a_request_past_the_concurrency_limit_is_device_busy),
    T(rejections_are_checked_in_order_and_hold_no_capacity),
    T(an_undecodable_request_is_answered_with_an_empty_result),
    T(a_request_without_a_16_byte_request_id_is_dropped),
    T(a_message_of_another_type_is_ignored),
    T(a_message_below_the_methods_topic_is_ignored),
    T(a_rejection_that_cannot_be_sent_is_logged_and_not_kept),
    T(respond_names_the_argument_it_was_given_wrong),
    T(responding_twice_is_rejected),
    T(a_reused_slot_refuses_the_old_request),
    T(respond_rejects_a_request_this_client_never_handed_out),
    T(the_sequence_counter_skips_zero_on_wrap),
    T(respond_after_the_response_timeout_sends_nothing),
    T(an_overdue_invocation_is_reclaimed_by_the_next_request),
    T(an_invocation_inside_its_timeout_is_not_reclaimed),
    T(respond_keeps_the_request_when_the_body_does_not_fit),
    T(respond_while_not_connected_keeps_the_request),
    T(a_retryable_publish_failure_keeps_the_request),
    T(an_invocation_survives_a_reconnect_to_the_same_identity),
    T(invocations_of_a_previous_device_id_end),
    T(invocations_of_a_previous_hub_end),
    T(a_handler_that_deinitializes_the_client_is_left_alone),
    T(a_handler_that_unregisters_its_method_can_still_answer),
  };
#undef T
  return cmocka_run_group_tests(tests, NULL, NULL);
}
