// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* MQTTv3 (MQTTv3 hub, MQTT v3.1.1) direct method client unit tests, driven
 * through the public API and the in-memory mock_mqtt_iface.
 *
 *   Subscribe  "$iothub/methods/POST/#"
 *   Inbound    "$iothub/methods/POST/{methodName}/?$rid={rid}"
 *   Respond    "$iothub/methods/res/{status}/?$rid={rid}"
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
#include "azure/iot/mqttv3/az_iot_direct_method_client.h"

#include "internal/connection_client_internal.h"

#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"
#include "support/subscription_ack.h"

/* The reclaim timeout is whole seconds off a monotonic clock with no test seam
 * behind it, so the shortest observable timeout is one second. Anything under
 * it would be measuring timer granularity instead of the behaviour. */
static void sleep_past_one_second(void)
{
#if defined(_WIN32)
  Sleep(1200);
#else
  struct timespec remaining;
  remaining.tv_sec = 1;
  remaining.tv_nsec = 200000000L;
  /* nanosleep() returns early when a signal arrives, which would leave the
   * timeout unexpired and fail the assertion for the wrong reason. */
  while (nanosleep(&remaining, &remaining) == -1 && errno == EINTR)
  {
  }
#endif
}

/* ------------------------------------------------------------------------- */
/* fixtures                                                                  */
/* ------------------------------------------------------------------------- */

/* The suite runs at the default limit (0 in the options), or at the run-time limit the _tuned
 * target sets with TEST_MAX_IN_FLIGHT_INVOCATIONS. */
#ifdef TEST_MAX_IN_FLIGHT_INVOCATIONS
#define LIMIT_UNDER_TEST TEST_MAX_IN_FLIGHT_INVOCATIONS
#define IN_FLIGHT_CAPACITY TEST_MAX_IN_FLIGHT_INVOCATIONS
#else
#define LIMIT_UNDER_TEST 0
#define IN_FLIGHT_CAPACITY AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_DEFAULT_MAX_IN_FLIGHT_INVOCATIONS
#endif

#define TEST_WORKSPACE_SIZE AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(IN_FLIGHT_CAPACITY)

/** @brief Options at the suite's limit, with @p workspace of TEST_WORKSPACE_SIZE bytes. */
static az_iot_mqttv3_direct_method_client_options options_with(uint8_t* workspace)
{
  az_iot_mqttv3_direct_method_client_options options
      = az_iot_mqttv3_direct_method_client_options_default();
  options.limits.max_in_flight_invocations = LIMIT_UNDER_TEST;
  options.workspace = workspace;
  options.workspace_size = TEST_WORKSPACE_SIZE;
  return options;
}

typedef struct invocation_record
{
  bool fired;
  char method_name[64];
  char payload[64];
  size_t payload_len;
  /* By value: still meaningful after the pool reuses the slot, which is the
   * whole point of the handle change. */
  az_iot_direct_method_request request;
} invocation_record;

static void on_method(
    az_iot_direct_method_request request,
    const char* method_name,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  invocation_record* r = (invocation_record*)user_ctx;
  r->fired = true;
  snprintf(r->method_name, sizeof(r->method_name), "%s", method_name);
  if (payload && payload_len > 0 && payload_len < sizeof(r->payload))
  {
    memcpy(r->payload, payload, payload_len);
    r->payload[payload_len] = '\0';
    r->payload_len = payload_len;
  }
  r->request = request;
}

typedef struct fixture
{
  az_iot_connection_client conn;
  az_iot_mqttv3_direct_method_client dm;
  az_iot_mock_mqtt_client* mock;
  uint8_t workspace[TEST_WORKSPACE_SIZE];
  az_iot_mqttv3_direct_method_client_options options;
} fixture;

static int setup(void** state)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->conn, &opts), AZ_IOT_OK);

  fx->options = options_with(fx->workspace);
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);

  *state = fx;
  return 0;
}

static int teardown(void** state)
{
  fixture* fx = (fixture*)*state;
  if (fx)
  {
    az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
    az_iot_test_connection_client_deinit(&fx->conn);
    free(fx);
  }
  return 0;
}

static void open_to_connected(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->mock);
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
}

/* ------------------------------------------------------------------------- */
/* tests                                                                     */
/* ------------------------------------------------------------------------- */

static void create_subscribes_methods_topic_on_connect(void** state)
{
  fixture* fx = (fixture*)*state;
  /* The client was already created in setup(); now connect and verify a
   * SUBSCRIBE for the methods filter is issued automatically. */
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->mock);
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);

  /* Walk the call history looking for a SUBSCRIBE on the methods filter. */
  bool found = false;
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i);
    if (c->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE && strcmp(c->topic, "$iothub/methods/POST/#") == 0)
    {
      found = true;
      break;
    }
  }
  assert_true(found);
}

static void inbound_invocation_dispatched_to_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  /* Inject a method invocation. */
  static const uint8_t payload[] = "{\"x\":1}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock,
      "$iothub/methods/POST/reboot/?$rid=42",
      payload,
      sizeof(payload) - 1,
      AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  assert_true(rec.fired);
  assert_string_equal(rec.method_name, "reboot");
  assert_int_equal(rec.payload_len, sizeof(payload) - 1);
  assert_string_equal(rec.payload, "{\"x\":1}");
  assert_true(rec.fired);

  /* Respond. The publish must land on the response topic with the same rid. */
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  static const uint8_t resp[] = "{\"ok\":true}";
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, resp, sizeof(resp) - 1),
      AZ_IOT_OK);

  assert_int_equal(az_iot_mock_mqtt_client_call_count(fx->mock), 1);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, 0);
  assert_int_equal(c->kind, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_string_equal(c->topic, "$iothub/methods/res/200/?$rid=42");
  assert_int_equal(c->qos, AZ_IOT_MQTT_QOS_0);
  assert_int_equal(c->payload_len, sizeof(resp) - 1);
  assert_memory_equal(c->payload, resp, sizeof(resp) - 1);
}

static void malformed_topic_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  /* Missing rid query string. */
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/foo/", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(rec.fired);
}

static void respond_rejects_a_null_client(void** state)
{
  (void)state;
  az_iot_direct_method_request request;
  memset(&request, 0, sizeof(request));
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(NULL, request, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
}

/* ---- in-flight request pool ---------------------------------------------- */

/* Deliver one invocation named "m<n>" with rid <n>. */
static void inject_invocation(fixture* fx, int n)
{
  char topic[64];
  snprintf(topic, sizeof(topic), "$iothub/methods/POST/m%d/?$rid=%d", n, n);
  assert_true(az_iot_mock_mqtt_client_inject_message(fx->mock, topic, NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

/* A zeroed request names slot 0 with sequence 0. Sequence numbers start at 1
 * precisely so this cannot resolve to a live invocation. */
static void respond_rejects_a_zeroed_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 0);
  assert_true(rec.fired);

  az_iot_direct_method_request zeroed;
  memset(&zeroed, 0, sizeof(zeroed));
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, zeroed, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
}

/* A request names a slot in one client's pool. Two clients on separate
 * connections both allocate slot 0 first, and both seed their sequence from the
 * same millisecond clock, so the first request either issues can carry an
 * identical {slot, seq}. The sequences are pinned equal here so the collision is
 * the test rather than a coincidence: only the owner distinguishes them, and
 * without it client A's request resolves B's live slot and publishes under B's
 * rid. */
static void a_request_from_another_client_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* A second client with its own connection, MQTT workspace and mock. */
  az_iot_connection_client conn2;
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device-2";
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&conn2, &opts), AZ_IOT_OK);

  az_iot_mqttv3_direct_method_client dm2;
  static uint8_t workspace2[TEST_WORKSPACE_SIZE];
  const az_iot_mqttv3_direct_method_client_options options2 = options_with(workspace2);
  assert_int_equal(az_iot_mqttv3_direct_method_client_init(&dm2, &conn2, &options2), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&conn2), AZ_IOT_OK);
  az_iot_mock_mqtt_client* mock2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(mock2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(mock2, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&conn2, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&conn2, mock2);

  /* Same starting sequence on both, so the two requests are identical apart
   * from their owner. */
  fx->dm._internal.next_seq = 1000u;
  dm2._internal.next_seq = 1000u;

  invocation_record rec1 = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec1), AZ_IOT_OK);
  inject_invocation(fx, 0);
  assert_true(rec1.fired);

  invocation_record rec2 = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&dm2, on_method, &rec2), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      mock2, "$iothub/methods/POST/m9/?$rid=9", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&conn2, 0), AZ_IOT_OK);
  assert_true(rec2.fired);

  /* The collision the owner check exists to catch. */
  assert_int_equal(rec1.request._internal.slot, rec2.request._internal.slot);
  assert_int_equal(rec1.request._internal.seq, rec2.request._internal.seq);

  az_iot_mock_mqtt_client_clear_calls(mock2);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&dm2, rec1.request, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  assert_null(az_iot_mock_mqtt_client_last_of(mock2, AZ_IOT_MOCK_CALL_PUBLISH));

  /* Each client can still answer its own. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&dm2, rec2.request, 200, NULL, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec1.request, 200, NULL, 0), AZ_IOT_OK);

  az_iot_mqttv3_direct_method_client_deinit(&dm2);
  az_iot_test_connection_client_deinit(&conn2);
}

/* A request outliving its client's teardown finds the pool zeroed, so the slot
 * it names is not in use and the answer is refused. This is the guarantee that
 * holds; see the header for the destroy-then-reinit case, which does not. */
static void a_request_that_outlived_deinit_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 0);
  assert_true(rec.fired);
  az_iot_direct_method_request before = rec.request;

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);

  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, before, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
  assert_null(az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH));

  /* Re-init so teardown has a consistent client to tear down. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* The slot index subscripts the invocations in the workspace, so it has to be bounds-checked
 * first. */
static void respond_rejects_a_request_naming_a_slot_out_of_range(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 0);
  assert_true(rec.fired);

  az_iot_direct_method_request forged = rec.request;
  forged._internal.slot = IN_FLIGHT_CAPACITY + 7u;

  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, forged, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
}

static void the_pool_holds_the_documented_number_of_concurrent_requests(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  /* Requests may legitimately outlive the handler, so holding this many at
   * once has to work. */
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
  }
}

static void an_invocation_past_the_pool_capacity_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    inject_invocation(fx, i);
  }

  /* Nothing has been answered, so every slot is still taken and the extra
   * invocation cannot be delivered. That it is not dropped in silence is
   * asserted separately, by a_dropped_invocation_says_why. */
  rec.fired = false;
  inject_invocation(fx, IN_FLIGHT_CAPACITY);
  assert_false(rec.fired);
}

static void responding_frees_the_slot_for_the_next_invocation(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    inject_invocation(fx, i);
  }
  assert_true(rec.fired);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);

  rec.fired = false;
  inject_invocation(fx, 99);
  assert_true(rec.fired);
}

static void responding_twice_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 7);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_call_count(fx->mock), 1);

  /* The slot is back in the pool and may already belong to another
   * invocation, so a second answer would carry that invocation's rid and
   * reply to the wrong call. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_mock_mqtt_client_call_count(fx->mock), 1);
}

/* The alias this handle shape exists to close, and the reason a request is a
 * value rather than a pointer into the pool.
 *
 * Answer an invocation, then keep injecting until the pool cycles all the way
 * back and another invocation is living in that same slot. With a pointer
 * handle the second answer found in_use set and a live owner, and published
 * under the *newer* invocation's rid -- answering a call the application had
 * never seen. The sequence number in the request is what now tells them apart.
 */
static void answering_after_the_slot_was_reused_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  inject_invocation(fx, 0);
  assert_true(rec.fired);
  az_iot_direct_method_request first = rec.request;
  assert_int_equal(az_iot_mqttv3_direct_method_respond(&fx->dm, first, 200, NULL, 0), AZ_IOT_OK);

  /* Cycle the pool right back around to the slot `first` named. */
  for (int i = 1; i <= IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
  }
  az_iot_direct_method_request occupant = rec.request;

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, first, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
  assert_null(az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH));

  /* And the invocation that legitimately holds that slot is still answerable:
   * the refusal must not have consumed someone else's request. */
  assert_int_equal(az_iot_mqttv3_direct_method_respond(&fx->dm, occupant, 200, NULL, 0), AZ_IOT_OK);
}

/* A reclaimed-then-reused slot is the same alias reached the other way: no
 * answer at all, the timeout frees the slot, and a later invocation takes it. */
static void answering_after_a_reclaimed_slot_was_reused_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 1), AZ_IOT_OK);

  inject_invocation(fx, 0);
  assert_true(rec.fired);
  az_iot_direct_method_request abandoned = rec.request;

  sleep_past_one_second();

  for (int i = 1; i <= IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
  }

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, abandoned, 200, NULL, 0),
      AZ_IOT_ERR_INVALID_ARG);
  assert_null(az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH));
}

static void respond_carries_a_non_success_status(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 5);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 501, NULL, 0), AZ_IOT_OK);

  const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, 0);
  assert_int_equal(c->kind, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_string_equal(c->topic, "$iothub/methods/res/501/?$rid=5");
  assert_int_equal(c->payload_len, 0);
}

static void respond_rejects_a_null_payload_with_a_length(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 3);
  assert_true(rec.fired);

  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 4),
      AZ_IOT_ERR_INVALID_ARG);
  /* Rejecting the arguments must not consume the request: the application can
   * still answer it properly. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
}

/* ---- diagnostics ---------------------------------------------------------- */

typedef struct log_capture
{
  int warn_count;
  char last_warning[AZ_IOT_LOG_MESSAGE_MAX];
} log_capture;

static void capture_warnings(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  (void)component;
  log_capture* c = (log_capture*)user_ctx;
  (void)file;
  (void)line;
  if (level != AZ_IOT_LOG_LEVEL_WARN || msg == NULL)
  {
    return;
  }
  c->warn_count++;
  snprintf(c->last_warning, sizeof(c->last_warning), "%s", msg);
}

static void install_warning_capture(log_capture* c)
{
  memset(c, 0, sizeof(*c));
  az_iot_log_sink sink;
  sink.sink = capture_warnings;
  sink.user_ctx = c;
  sink.min_level = AZ_IOT_LOG_LEVEL_WARN;
  az_iot_log_set_global_sink(&sink);
}

static void a_dropped_invocation_says_why(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    inject_invocation(fx, i);
  }

  /* Dropping in silence looked exactly like the service having stopped
   * delivering, with nothing to point at the application's own missing
   * respond() call. Assert the text, not just that something was logged. */
  log_capture cap;
  install_warning_capture(&cap);
  inject_invocation(fx, IN_FLIGHT_CAPACITY);
  az_iot_log_set_global_sink(NULL);

  assert_int_equal(cap.warn_count, 1);
  assert_non_null(strstr(cap.last_warning, "in-flight"));
  assert_non_null(strstr(cap.last_warning, "respond"));
}

/* ---- reclaiming an unanswered invocation ---------------------------------- */

/* An application that never answers used to hold its slot for the life of the
 * client; once IN_FLIGHT_CAPACITY had leaked the device stopped accepting
 * direct methods entirely, and the only clue was a warning. */
static void an_unanswered_invocation_frees_its_slot_after_the_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 1), AZ_IOT_OK);

  /* Fill every slot and answer none of them. */
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    inject_invocation(fx, i);
  }
  rec.fired = false;
  inject_invocation(fx, IN_FLIGHT_CAPACITY);
  assert_false(rec.fired); /* full: the pool is genuinely exhausted */

  sleep_past_one_second();

  rec.fired = false;
  inject_invocation(fx, IN_FLIGHT_CAPACITY + 1);
  assert_true(rec.fired);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
}

/* The negative control for the test above: without it, a reclaim that fired
 * immediately would pass that test just as well. */
static void an_invocation_inside_its_timeout_keeps_its_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 600), AZ_IOT_OK);

  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    inject_invocation(fx, i);
  }
  rec.fired = false;
  inject_invocation(fx, IN_FLIGHT_CAPACITY);
  assert_false(rec.fired);
}

static void a_reclaimed_slot_names_the_method(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 1), AZ_IOT_OK);
  inject_invocation(fx, 0);

  sleep_past_one_second();

  /* The sweep runs on the next inbound message, so this one both triggers the
   * reclaim and takes the freed slot. */
  log_capture cap;
  install_warning_capture(&cap);
  inject_invocation(fx, 1);
  az_iot_log_set_global_sink(NULL);

  assert_int_equal(cap.warn_count, 1);
  assert_non_null(strstr(cap.last_warning, "reclaiming"));
  assert_non_null(strstr(cap.last_warning, "'m0'"));
}

/* A slot reclaimed out from under the application must not let a late answer
 * publish on it -- the rid it holds may since have been handed to another
 * invocation. */
static void answering_after_the_timeout_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 1), AZ_IOT_OK);
  inject_invocation(fx, 0);
  az_iot_direct_method_request stale = rec.request;

  sleep_past_one_second();
  inject_invocation(fx, 1); /* drives the sweep, reclaiming the slot above */

  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, stale, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
}

/* The sweep only runs when a method message arrives. On a device that is not
 * being invoked, the slot is still marked in use when the timeout passes, so
 * respond() has to enforce the timeout itself or the refusal is only true for
 * a busy device. */
static void answering_after_the_timeout_on_an_idle_device_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 1), AZ_IOT_OK);
  inject_invocation(fx, 0);
  assert_true(rec.fired);

  sleep_past_one_second();

  /* No further invocation: nothing has swept the pool. */
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_TIMEOUT);
  assert_null(az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH));
}

static void the_response_timeout_setter_validates_its_arguments(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_response_timeout(NULL, 30), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 30), AZ_IOT_OK);
  /* 0 restores the default rather than reclaiming every slot immediately. */
  assert_int_equal(az_iot_mqttv3_direct_method_client_set_response_timeout(&fx->dm, 0), AZ_IOT_OK);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
  }
  /* Every slot is still held: a 0 s timeout would have reclaimed one for this. */
  rec.fired = false;
  inject_invocation(fx, IN_FLIGHT_CAPACITY);
  assert_false(rec.fired);
}

static void an_unparsable_topic_says_why(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  log_capture cap;
  install_warning_capture(&cap);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/foo/", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_log_set_global_sink(NULL);

  assert_false(rec.fired);
  assert_int_equal(cap.warn_count, 1);
  assert_non_null(strstr(cap.last_warning, "$iothub/methods/POST/foo/"));
}

/* ------------------------------------------------------------------------- */
/* argument validation and lifecycle                                          */
/* ------------------------------------------------------------------------- */

static void init_rejects_a_null_client(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(NULL, &fx->conn, &fx->options),
      AZ_IOT_ERR_INVALID_ARG);
}

static void init_rejects_a_null_connection(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv3_direct_method_client dm;
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&dm, NULL, &fx->options), AZ_IOT_ERR_INVALID_ARG);
}

static void init_against_an_mqtt_v5_connection_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;

  /* A direct connection declares its generation up front, so the pin can be
   * answered at init rather than deferred to connect. */
  az_iot_connection_client conn;
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  assert_int_equal(az_iot_test_connection_client_init(&conn, &opts), AZ_IOT_OK);

  az_iot_mqttv3_direct_method_client dm;
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&dm, &conn, &fx->options),
      AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);

  az_iot_test_connection_client_deinit(&conn);
}

static void the_subscription_uses_qos_0(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* The filter is asserted elsewhere; the QoS is the part that was never
   * checked. Method invocations are idempotent from the service's point of
   * view and it does not resend them, so QoS 1 would buy a PUBACK round trip
   * for nothing. */
  const az_iot_mock_call* sub
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  if (sub == NULL)
  {
    /* The subscribe happened during connect, before calls were cleared. */
    az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
    assert_int_equal(
        az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
    sub = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  }
  assert_non_null(sub);
  assert_int_equal(sub->qos, AZ_IOT_MQTT_QOS_0);
}

static void deinit_tolerates_null(void** state)
{
  (void)state;
  az_iot_mqttv3_direct_method_client_deinit(NULL);
}

/* ---- session end ------------------------------------------------------------ */

/* IoT Hub fails a pending call when the device disconnects: the session end frees every slot,
 * and answering such an invocation says NOT_CONNECTED and sends nothing. */
static void a_session_end_ends_unanswered_invocations(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
  }

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  for (size_t i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    assert_false(fx->dm._internal.invocations[i].slot._internal.in_use);
  }

  /* The session end destroyed the adapter: nothing can be published, and nothing is tried. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_NOT_CONNECTED);
}

/* An adapter TIMEOUT is returned as BUSY, since respond()'s TIMEOUT means the slot was freed;
 * the request stays answerable and the next answer is sent. */
static void an_answer_timed_out_by_the_adapter_is_refused_busy_and_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 8);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_BUSY);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  const az_iot_mock_call* answer
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(answer);
  assert_string_equal(answer->topic, "$iothub/methods/res/200/?$rid=8");
}

/* An adapter BUSY while connected keeps the request answerable: the next answer is sent. */
static void an_answer_refused_busy_by_the_adapter_can_be_sent_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 3);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_BUSY);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  const az_iot_mock_call* answer
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(answer);
  assert_string_equal(answer->topic, "$iothub/methods/res/200/?$rid=3");
}

/* A payload too large for the adapter keeps the request: a smaller answer is sent, and an
 * unanswered one is ended by the session end. */
static void an_answer_too_large_for_the_adapter_can_be_sent_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 5);
  assert_true(rec.fired);
  az_iot_direct_method_request const retried = rec.request;

  static const uint8_t large[] = "{\"large\":true}";
  az_iot_mock_mqtt_client_set_next_result(
      fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, retried, 200, large, sizeof(large) - 1u),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(az_iot_mqttv3_direct_method_respond(&fx->dm, retried, 200, NULL, 0), AZ_IOT_OK);
  const az_iot_mock_call* answer
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(answer);
  assert_string_equal(answer->topic, "$iothub/methods/res/200/?$rid=5");

  rec.fired = false;
  inject_invocation(fx, 6);
  assert_true(rec.fired);
  az_iot_direct_method_request const unanswered = rec.request;
  az_iot_mock_mqtt_client_set_next_result(
      fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, unanswered, 200, large, sizeof(large) - 1u),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, unanswered, 200, NULL, 0),
      AZ_IOT_ERR_NOT_CONNECTED);
}

/* A send error from a link that dropped before do_work() saw it (Paho answers AZ_IOT_ERR_MQTT)
 * keeps the request, so the session end that follows makes it NOT_CONNECTED. */
static void an_answer_failing_as_the_link_drops_is_ended_by_the_session_end(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 4);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_MQTT);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_NOT_CONNECTED);
}

/* A request from another client naming the same slot and sequence is still refused as foreign. */
static void a_session_end_does_not_vouch_for_a_foreign_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 1);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);

  az_iot_direct_method_request foreign = rec.request;
  foreign._internal.owner = &rec;
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, foreign, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
}

static void ignore_feature_event(const az_iot_connection_feature_event* event, void* user_ctx)
{
  (void)event;
  (void)user_ctx;
}

/* With no feature observer free, init fails and leaves nothing behind; deinit withdraws the
 * observer it took. */
static void init_needs_a_feature_observer_and_deinit_returns_it(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);

  static int owners[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS];
  size_t taken = 0;
  while (taken < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS
         && az_iot_connection_client__add_feature_observer(
                &fx->conn,
                AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END,
                ignore_feature_event,
                &owners[taken])
             == AZ_IOT_OK)
  {
    taken++;
  }
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(fx->conn.required_profile_refs, 0);
  az_iot_connection_client__remove_feature_observer(&fx->conn, ignore_feature_event, &owners[0]);

  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          &fx->conn, AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END, ignore_feature_event, &owners[0]),
      AZ_IOT_OK);
  for (size_t i = 0; i < taken; ++i)
  {
    az_iot_connection_client__remove_feature_observer(&fx->conn, ignore_feature_event, &owners[i]);
  }
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* A planned close ends the session too: every unanswered request is freed and answered with
 * NOT_CONNECTED, nothing reaches the replacement adapter, and a new invocation is answered. */
static void a_close_and_reopen_ends_unanswered_invocations(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  az_iot_direct_method_request held[IN_FLIGHT_CAPACITY];
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
    held[i] = rec.request;
  }

  (void)az_iot_connection_client_close(&fx->conn);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  for (size_t i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    assert_false(fx->dm._internal.invocations[i].slot._internal.in_use);
  }

  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);

  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    assert_int_equal(
        az_iot_mqttv3_direct_method_respond(&fx->dm, held[i], 200, NULL, 0),
        AZ_IOT_ERR_NOT_CONNECTED);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH), 0);

  rec.fired = false;
  inject_invocation(fx, 7);
  assert_true(rec.fired);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  const az_iot_mock_call* answer
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(answer);
  assert_string_equal(answer->topic, "$iothub/methods/res/200/?$rid=7");

  /* Reusing and answering a slot keeps its ended request's NOT_CONNECTED. */
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    assert_int_equal(
        az_iot_mqttv3_direct_method_respond(&fx->dm, held[i], 200, NULL, 0),
        AZ_IOT_ERR_NOT_CONNECTED);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH), 1);
}

/* A method dispatched before every SUBACK is answered BUSY, stays answerable once connected,
 * and leaves every slot's earlier ended request at NOT_CONNECTED. */
static void an_answer_while_connecting_is_refused_busy_and_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  az_iot_direct_method_request ended[IN_FLIGHT_CAPACITY];
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, 10 + i);
    assert_true(rec.fired);
    ended[i] = rec.request;
  }

  (void)az_iot_connection_client_close(&fx->conn);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTING);

  rec.fired = false;
  inject_invocation(fx, 2);
  assert_true(rec.fired);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH), 0);
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    assert_int_equal(
        az_iot_mqttv3_direct_method_respond(&fx->dm, ended[i], 200, NULL, 0),
        AZ_IOT_ERR_NOT_CONNECTED);
  }

  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  const az_iot_mock_call* answer
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(answer);
  assert_string_equal(answer->topic, "$iothub/methods/res/200/?$rid=2");
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    assert_int_equal(
        az_iot_mqttv3_direct_method_respond(&fx->dm, ended[i], 200, NULL, 0),
        AZ_IOT_ERR_NOT_CONNECTED);
  }
}

/* An init that fails for want of a feature observer, while connected, sends no SUBSCRIBE. */
static void an_init_without_a_feature_observer_subscribes_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);

  static int owners[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS];
  size_t taken = 0;
  while (taken < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS
         && az_iot_connection_client__add_feature_observer(
                &fx->conn,
                AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END,
                ignore_feature_event,
                &owners[taken])
             == AZ_IOT_OK)
  {
    taken++;
  }
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
  for (size_t i = 0; i < taken; ++i)
  {
    az_iot_connection_client__remove_feature_observer(&fx->conn, ignore_feature_event, &owners[i]);
  }
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* Close, then reopen up to CONNECTED on a new adapter. */
static void close_and_reopen(fixture* fx)
{
  (void)az_iot_connection_client_close(&fx->conn);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
}

/* Answered while closing, before the session end: refused NOT_CONNECTED, and still so after it. */
static void a_response_while_closing_stays_not_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 1);
  assert_true(rec.fired);

  (void)az_iot_connection_client_close(&fx->conn);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_NOT_CONNECTED);
}

/* One ended request is kept per slot: once its slot ends another invocation, the older request is
 * refused as stale, and the newer one says NOT_CONNECTED. */
static void a_later_session_end_on_the_same_slot_replaces_the_ended_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 1);
  az_iot_direct_method_request const first = rec.request;
  close_and_reopen(fx);

  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    inject_invocation(fx, 10 + i);
  }
  assert_int_equal(rec.request._internal.slot, first._internal.slot);
  az_iot_direct_method_request const second = rec.request;
  close_and_reopen(fx);

  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, first, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, second, 200, NULL, 0), AZ_IOT_ERR_NOT_CONNECTED);
}

/* Init failing after it took its feature observer (no subscription left) gives the observer back.
 */
static void an_init_failing_after_its_observer_returns_it(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);

  /* One more than the table holds, so the last registration is the one refused. */
  enum
  {
    FILLERS = AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PERSISTENT_SUBSCRIPTIONS + 1
  };
  assert_true(fx->conn.opts.limits.max_persistent_subscriptions < (size_t)FILLERS);
  static int owners[FILLERS];
  static char filters[FILLERS][32];
  size_t taken = 0;
  while (taken < (size_t)FILLERS)
  {
    snprintf(filters[taken], sizeof(filters[taken]), "filler/%u", (unsigned)taken);
    if (az_iot_connection_client__add_subscription_on_connect(
            &fx->conn,
            filters[taken],
            AZ_IOT_MQTT_QOS_0,
            &owners[taken],
            AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
            AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
            NULL)
        != AZ_IOT_OK)
    {
      break;
    }
    taken++;
  }
  assert_true(taken < (size_t)FILLERS);
  assert_int_not_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
  for (size_t i = 0; i < fx->conn.opts.limits.max_feature_observers; ++i)
  {
    assert_ptr_not_equal(fx->conn.feature_observers[i].user_ctx, &fx->dm);
  }
  for (size_t i = 0; i < taken; ++i)
  {
    (void)az_iot_connection_client__remove_subscriptions_for(&fx->conn, &owners[i]);
  }
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}
static void deinit_zeroes_the_client(void** state)
{
  fixture* fx = (fixture*)*state;

  /* Uses the fixture's own client rather than a second one: a connection admits
   * exactly one direct-method client, so initialising another against the same
   * connection is refused with ALREADY_INITIALIZED. */
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);

  /* Zeroed rather than merely flagged: a stale connection pointer left behind
   * is what a later respond() would follow. */
  const unsigned char* raw = (const unsigned char*)&fx->dm;
  for (size_t i = 0; i < sizeof(fx->dm); ++i)
  {
    assert_int_equal(raw[i], 0);
  }

  /* Re-init so teardown has a consistent struct to destroy. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

static void a_second_client_on_the_same_connection_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv3_direct_method_client second;
  static uint8_t second_workspace[TEST_WORKSPACE_SIZE];
  const az_iot_mqttv3_direct_method_client_options second_options = options_with(second_workspace);

  /* The methods topic prefix can only be owned once, so the second client is
   * refused rather than silently stealing the dispatch registration from the
   * first -- which would leave the application holding a client that never
   * fires again. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&second, &fx->conn, &second_options),
      AZ_IOT_ERR_ALREADY_INITIALIZED);
}

static void deinit_is_idempotent(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
  /* The second call runs against a zeroed struct, so it must not follow the
   * now-NULL connection pointer into unregister. */
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);

  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

static void an_invocation_after_deinit_reaches_nobody(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);

  /* Destroy unregisters the inbound handler, so the dispatch table must no
   * longer own this prefix. If it did, the invocation would land in a callback
   * whose user context has been freed by the application. */
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/reboot/?$rid=1", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(rec.fired);

  /* Re-init so teardown's destroy has a consistent struct to work on. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* ---- run-time limits and workspace -------------------------------------- */

/* The size query and the constant-expression macro agree, 0 selects the default, and a NULL or
 * out-of-range limit has no size. */
static void the_workspace_size_matches_the_macro(void** state)
{
  (void)state;
  const az_iot_mqttv3_direct_method_client_options defaults
      = az_iot_mqttv3_direct_method_client_options_default();
  assert_null(defaults.workspace);
  assert_int_equal(defaults.workspace_size, 0);
  az_iot_mqttv3_direct_method_client_limits limits = defaults.limits;
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_DEFAULT_WORKSPACE_SIZE);
  limits.max_in_flight_invocations = 1;
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(1));
  limits.max_in_flight_invocations
      = AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_MAX_IN_FLIGHT_INVOCATIONS_LIMIT;
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(
          AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_MAX_IN_FLIGHT_INVOCATIONS_LIMIT));
  limits.max_in_flight_invocations
      = AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_MAX_IN_FLIGHT_INVOCATIONS_LIMIT + 1u;
  assert_int_equal(az_iot_mqttv3_direct_method_client_get_workspace_size(&limits), 0);
  assert_int_equal(az_iot_mqttv3_direct_method_client_get_workspace_size(NULL), 0);
}

typedef struct error_capture
{
  int error_count;
  char last_error[AZ_IOT_LOG_MESSAGE_MAX];
} error_capture;

static void capture_errors(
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
  error_capture* c = (error_capture*)user_ctx;
  if (level == AZ_IOT_LOG_LEVEL_ERROR && msg != NULL)
  {
    c->error_count++;
    snprintf(c->last_error, sizeof(c->last_error), "%s", msg);
  }
}

/** @brief Runs init with @p options on a fresh client, capturing ERROR logs in @p c. */
static az_iot_result init_capturing_errors(
    fixture* fx,
    const az_iot_mqttv3_direct_method_client_options* options,
    error_capture* c)
{
  memset(c, 0, sizeof(*c));
  az_iot_log_sink sink = { 0 };
  sink.sink = capture_errors;
  sink.user_ctx = c;
  sink.min_level = AZ_IOT_LOG_LEVEL_ERROR;
  az_iot_log_set_global_sink(&sink);
  az_iot_mqttv3_direct_method_client dm;
  az_iot_result result = az_iot_mqttv3_direct_method_client_init(&dm, &fx->conn, options);
  az_iot_log_set_global_sink(NULL);
  return result;
}

/* A limit above its maximum, NULL options, and a NULL or too-small workspace are refused with an
 * ERROR log, before anything is attached to the connection. */
static void init_rejects_invalid_limits_and_workspaces(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
  error_capture cap;

  az_iot_mqttv3_direct_method_client_options options = fx->options;
  options.limits.max_in_flight_invocations
      = AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_MAX_IN_FLIGHT_INVOCATIONS_LIMIT + 1u;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.error_count, 1);
  assert_non_null(strstr(cap.last_error, "max_in_flight_invocations"));

  assert_int_equal(init_capturing_errors(fx, NULL, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.error_count, 1);

  options = fx->options;
  options.workspace = NULL;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.error_count, 1);
  assert_non_null(strstr(cap.last_error, "needed"));

  options = fx->options;
  options.workspace_size = TEST_WORKSPACE_SIZE - 1u;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(cap.error_count, 1);
  assert_non_null(strstr(cap.last_error, "needed"));

  /* Nothing was attached: the client can still be initialized. */
  assert_int_equal(fx->conn.required_profile_refs, 0);
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* A workspace of exactly the size needed works at any alignment, and holds the limit. */
static void a_workspace_of_the_exact_size_at_any_alignment_holds_the_limit(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
  static uint8_t unaligned[TEST_WORKSPACE_SIZE + 1u];
  az_iot_mqttv3_direct_method_client_options options = options_with(unaligned + 1);
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &options), AZ_IOT_OK);
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  for (int i = 0; i < IN_FLIGHT_CAPACITY; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
  }
  rec.fired = false;
  inject_invocation(fx, IN_FLIGHT_CAPACITY);
  assert_false(rec.fired);
}

#define LARGEST_LIMIT AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_MAX_IN_FLIGHT_INVOCATIONS_LIMIT

/* At the largest limit, in a workspace of exactly its size: every invocation is held, the next is
 * dropped, and the last can be answered and its slot reused. */
static void the_largest_limit_holds_every_invocation(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
  static uint8_t workspace[AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(LARGEST_LIMIT)];
  az_iot_mqttv3_direct_method_client_options options
      = az_iot_mqttv3_direct_method_client_options_default();
  options.limits.max_in_flight_invocations = LARGEST_LIMIT;
  options.workspace = workspace;
  options.workspace_size = sizeof(workspace);
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &options), AZ_IOT_OK);
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  for (int i = 0; i < LARGEST_LIMIT; ++i)
  {
    rec.fired = false;
    inject_invocation(fx, i);
    assert_true(rec.fired);
  }
  const az_iot_direct_method_request last = rec.request;
  assert_int_equal(last._internal.slot, LARGEST_LIMIT - 1);

  rec.fired = false;
  inject_invocation(fx, LARGEST_LIMIT);
  assert_false(rec.fired);

  assert_int_equal(az_iot_mqttv3_direct_method_respond(&fx->dm, last, 200, NULL, 0), AZ_IOT_OK);
  rec.fired = false;
  inject_invocation(fx, LARGEST_LIMIT + 1);
  assert_true(rec.fired);
  assert_int_equal(rec.request._internal.slot, LARGEST_LIMIT - 1);
}

/* deinit wipes the workspace: it held method names and request ids. */
static void deinit_wipes_the_workspace(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 0);
  assert_true(rec.fired);

  az_iot_mqttv3_direct_method_client_deinit(&fx->dm);
  for (size_t i = 0; i < sizeof(fx->workspace); ++i)
  {
    assert_int_equal(fx->workspace[i], 0);
  }
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_init(&fx->dm, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* ------------------------------------------------------------------------- */
/* handler registration                                                       */
/* ------------------------------------------------------------------------- */

static void set_handler_rejects_a_null_client(void** state)
{
  (void)state;
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(NULL, on_method, &rec),
      AZ_IOT_ERR_INVALID_ARG);
}

static void a_later_set_handler_replaces_the_earlier_one(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record first = { 0 };
  invocation_record second = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &first), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &second), AZ_IOT_OK);

  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/reboot/?$rid=7", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  /* One handler, not a list: the second registration replaces the first
   * rather than adding to it. */
  assert_false(first.fired);
  assert_true(second.fired);
}

static void an_invocation_with_no_handler_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* No set_handler call at all. The invocation must be discarded outright --
   * in particular it must not consume a pool slot, or a device that attaches
   * its handler late would find the pool already exhausted. */
  for (unsigned i = 0; i < IN_FLIGHT_CAPACITY + 2; ++i)
  {
    char topic[64];
    snprintf(topic, sizeof(topic), "$iothub/methods/POST/noop/?$rid=%u", i);
    assert_true(
        az_iot_mock_mqtt_client_inject_message(fx->mock, topic, NULL, 0, AZ_IOT_MQTT_QOS_0));
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/reboot/?$rid=99", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(rec.fired);
}

/* ------------------------------------------------------------------------- */
/* topic parsing                                                              */
/* ------------------------------------------------------------------------- */

/* Inject `topic` and assert the handler was not called. */
static void assert_topic_dropped(fixture* fx, const char* topic)
{
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(fx->mock, topic, NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(rec.fired);
}

/* "Not delivered" has two very different causes -- the dispatch never routed it,
 * or the client parsed it and refused -- and they are indistinguishable from the
 * handler alone. Only the second logs, so the log is what separates them.
 * Returns true when the client itself rejected the topic. */
static bool topic_reached_the_parser(fixture* fx, const char* topic)
{
  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  log_capture cap;
  install_warning_capture(&cap);
  assert_true(az_iot_mock_mqtt_client_inject_message(fx->mock, topic, NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_log_set_global_sink(NULL);

  assert_false(rec.fired);
  return cap.warn_count > 0 && strstr(cap.last_warning, "unparsable request topic") != NULL;
}

static void a_topic_with_an_empty_rid_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  /* "?$rid=" with nothing after it. Responding would publish to a topic the
   * service cannot correlate, so the invocation is not worth delivering. */
  assert_topic_dropped(fx, "$iothub/methods/POST/reboot/?$rid=");
}

static void a_topic_with_an_empty_method_name_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_topic_dropped(fx, "$iothub/methods/POST//?$rid=1");
}

/* The dispatch table is what rejects this: it routes on the registered
 * "$iothub/methods/POST/" prefix, so a topic under a different segment never
 * reaches the client at all. The client therefore logs nothing -- which is the
 * assertion, because the parser's own prefix check is unreachable from the
 * public path for exactly this reason. */
static void a_topic_with_the_wrong_prefix_is_never_routed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_false(topic_reached_the_parser(fx, "$iothub/methods/RES/reboot/?$rid=1"));
}

/* A topic that IS routed but that the parser refuses: dispatch is
 * longest-prefix, so anything under the registered prefix reaches the client
 * and has to be rejected here rather than by routing. */
static void a_routed_topic_the_parser_refuses_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_true(topic_reached_the_parser(fx, "$iothub/methods/POST/reboot"));
}

/* A request built by the mqttv5 client must not be answerable here: the two
 * generations answer on different correlation schemes, so publishing this one
 * on a $rid topic would address nothing. */
static void respond_rejects_a_request_from_the_other_generation(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  inject_invocation(fx, 0);
  assert_true(rec.fired);

  az_iot_direct_method_request foreign = rec.request;
  foreign._internal.profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, foreign, 200, NULL, 0),
      AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
  assert_null(az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH));

  /* The refusal must not have consumed the invocation. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
}

/* The sequence counter must never hand out 0, because a zeroed request has to
 * stay un-matchable. Driven by winding the counter to its wrap point. */
static void the_sequence_counter_skips_zero_on_wrap(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  fx->dm._internal.next_seq = 0xFFFFFFFFu;
  inject_invocation(fx, 0);
  assert_true(rec.fired);

  assert_int_not_equal(rec.request._internal.seq, 0u);
  assert_int_equal(fx->dm._internal.next_seq, 1u);

  /* And the request it produced still works. */
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);

  /* A zeroed request is still refused after the wrap. */
  az_iot_direct_method_request zeroed;
  memset(&zeroed, 0, sizeof(zeroed));
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, zeroed, 200, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
}

/* AZ_IOT_DM_RID_MAX bounds the rid the parser will accept, and the response
 * topic is built from that rid. A rid at the bound is the worst case, so it is
 * the one that has to survive the round trip: if the response buffer were too
 * small, exactly these invocations would be accepted and then could not be
 * answered, while shorter rids are fine. */
static void a_rid_at_the_configured_bound_still_answers(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  char rid[AZ_IOT_DM_RID_MAX];
  memset(rid, 'r', sizeof(rid) - 1);
  rid[sizeof(rid) - 1] = '\0';

  char topic[64 + AZ_IOT_DM_RID_MAX];
  snprintf(topic, sizeof(topic), "$iothub/methods/POST/reboot/?$rid=%s", rid);
  assert_true(az_iot_mock_mqtt_client_inject_message(fx->mock, topic, NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  char expected[64 + AZ_IOT_DM_RID_MAX];
  snprintf(expected, sizeof(expected), "$iothub/methods/res/200/?$rid=%s", rid);
  assert_string_equal(pub->topic, expected);
}

static void a_method_name_past_the_bound_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  char topic[64 + AZ_IOT_DM_METHOD_NAME_MAX + 16];
  char name[AZ_IOT_DM_METHOD_NAME_MAX + 8];
  memset(name, 'm', sizeof(name) - 1);
  name[sizeof(name) - 1] = '\0';
  snprintf(topic, sizeof(topic), "$iothub/methods/POST/%s/?$rid=1", name);

  /* The name is copied into a fixed field; dropping is the only safe answer
   * because truncating would invoke the wrong method. */
  assert_topic_dropped(fx, topic);
}

static void a_rid_past_the_bound_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  char topic[64 + AZ_IOT_DM_RID_MAX + 16];
  char rid[AZ_IOT_DM_RID_MAX + 8];
  memset(rid, '9', sizeof(rid) - 1);
  rid[sizeof(rid) - 1] = '\0';
  snprintf(topic, sizeof(topic), "$iothub/methods/POST/reboot/?$rid=%s", rid);

  /* A truncated rid would be answered on a topic the service never asked
   * about, which is worse than not answering. */
  assert_topic_dropped(fx, topic);
}

static void a_non_numeric_rid_is_accepted(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  /* The service defines $rid as any valid message property value, not an
   * integer. Treating it as a number would drop legitimate invocations, so it
   * is carried through opaquely and echoed back verbatim. */
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/reboot/?$rid=abc-123", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0), AZ_IOT_OK);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(c);
  assert_string_equal(c->topic, "$iothub/methods/res/200/?$rid=abc-123");
}

static void an_invocation_with_an_empty_body_is_delivered(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);

  /* The service sends either valid JSON or an empty body; an empty body is a
   * method taking no arguments, not a malformed message. */
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/ping/?$rid=5", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  assert_true(rec.fired);
  assert_string_equal(rec.method_name, "ping");
  assert_int_equal(rec.payload_len, 0);
}

/* ------------------------------------------------------------------------- */
/* respond                                                                    */
/* ------------------------------------------------------------------------- */

static void respond_with_an_empty_payload_publishes_an_empty_body(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/ping/?$rid=8", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(rec.fired);

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 204, NULL, 0), AZ_IOT_OK);

  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(c);
  assert_string_equal(c->topic, "$iothub/methods/res/204/?$rid=8");
  assert_int_equal(c->payload_len, 0);
}

static void respond_after_the_handler_returned_still_publishes(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/slow/?$rid=11", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(rec.fired);

  /* The handler has already returned, and several do_work pumps have run. The
   * request must still be answerable: a method that takes longer than one pump
   * is the ordinary case, not an edge case, and the whole point of handing the
   * application a request handle is that it outlives the callback. */
  for (int i = 0; i < 5; ++i)
  {
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }

  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  static const uint8_t body[] = "{\"done\":true}";
  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, body, sizeof(body) - 1),
      AZ_IOT_OK);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(c);
  assert_string_equal(c->topic, "$iothub/methods/res/200/?$rid=11");
}

static void respond_while_disconnected_reports_not_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  invocation_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv3_direct_method_client_set_handler(&fx->dm, on_method, &rec), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, "$iothub/methods/POST/reboot/?$rid=3", NULL, 0, AZ_IOT_MQTT_QOS_0));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(rec.fired);

  /* The session drops before the application answers. The answer cannot be
   * delivered, and saying so is better than reporting a success the service
   * will never see. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  assert_int_equal(
      az_iot_mqttv3_direct_method_respond(&fx->dm, rec.request, 200, NULL, 0),
      AZ_IOT_ERR_NOT_CONNECTED);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_setup_teardown(create_subscribes_methods_topic_on_connect, setup, teardown),
    cmocka_unit_test_setup_teardown(inbound_invocation_dispatched_to_handler, setup, teardown),
    cmocka_unit_test_setup_teardown(malformed_topic_dropped, setup, teardown),
    cmocka_unit_test(respond_rejects_a_null_client),
    cmocka_unit_test_setup_teardown(respond_rejects_a_zeroed_request, setup, teardown),
    cmocka_unit_test_setup_teardown(a_request_from_another_client_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(a_request_that_outlived_deinit_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        respond_rejects_a_request_naming_a_slot_out_of_range, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_pool_holds_the_documented_number_of_concurrent_requests, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_invocation_past_the_pool_capacity_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        responding_frees_the_slot_for_the_next_invocation, setup, teardown),
    cmocka_unit_test_setup_teardown(responding_twice_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        answering_after_the_slot_was_reused_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        answering_after_a_reclaimed_slot_was_reused_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(respond_carries_a_non_success_status, setup, teardown),
    cmocka_unit_test_setup_teardown(respond_rejects_a_null_payload_with_a_length, setup, teardown),
    cmocka_unit_test_setup_teardown(a_dropped_invocation_says_why, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_invocation_frees_its_slot_after_the_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_invocation_inside_its_timeout_keeps_its_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(a_reclaimed_slot_names_the_method, setup, teardown),
    cmocka_unit_test_setup_teardown(answering_after_the_timeout_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        answering_after_the_timeout_on_an_idle_device_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_response_timeout_setter_validates_its_arguments, setup, teardown),
    cmocka_unit_test_setup_teardown(an_unparsable_topic_says_why, setup, teardown),
    cmocka_unit_test_setup_teardown(init_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(init_rejects_a_null_connection, setup, teardown),
    cmocka_unit_test_setup_teardown(
        init_against_an_mqtt_v5_connection_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(the_subscription_uses_qos_0, setup, teardown),
    cmocka_unit_test(deinit_tolerates_null),
    cmocka_unit_test_setup_teardown(a_session_end_ends_unanswered_invocations, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_answer_refused_busy_by_the_adapter_can_be_sent_again, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_answer_timed_out_by_the_adapter_is_refused_busy_and_kept, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_answer_too_large_for_the_adapter_can_be_sent_again, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_answer_failing_as_the_link_drops_is_ended_by_the_session_end, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_end_does_not_vouch_for_a_foreign_request, setup, teardown),
    cmocka_unit_test_setup_teardown(
        init_needs_a_feature_observer_and_deinit_returns_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_close_and_reopen_ends_unanswered_invocations, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_answer_while_connecting_is_refused_busy_and_kept, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_init_without_a_feature_observer_subscribes_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(a_response_while_closing_stays_not_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_later_session_end_on_the_same_slot_replaces_the_ended_request, setup, teardown),
    cmocka_unit_test_setup_teardown(an_init_failing_after_its_observer_returns_it, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_zeroes_the_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_second_client_on_the_same_connection_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_is_idempotent, setup, teardown),
    cmocka_unit_test_setup_teardown(an_invocation_after_deinit_reaches_nobody, setup, teardown),
    cmocka_unit_test(the_workspace_size_matches_the_macro),
    cmocka_unit_test_setup_teardown(init_rejects_invalid_limits_and_workspaces, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_workspace_of_the_exact_size_at_any_alignment_holds_the_limit, setup, teardown),
    cmocka_unit_test_setup_teardown(the_largest_limit_holds_every_invocation, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_wipes_the_workspace, setup, teardown),
    cmocka_unit_test(set_handler_rejects_a_null_client),
    cmocka_unit_test_setup_teardown(a_later_set_handler_replaces_the_earlier_one, setup, teardown),
    cmocka_unit_test_setup_teardown(an_invocation_with_no_handler_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(a_topic_with_an_empty_rid_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(a_topic_with_an_empty_method_name_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(a_topic_with_the_wrong_prefix_is_never_routed, setup, teardown),
    cmocka_unit_test_setup_teardown(a_routed_topic_the_parser_refuses_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        respond_rejects_a_request_from_the_other_generation, setup, teardown),
    cmocka_unit_test_setup_teardown(the_sequence_counter_skips_zero_on_wrap, setup, teardown),
    cmocka_unit_test_setup_teardown(a_rid_at_the_configured_bound_still_answers, setup, teardown),
    cmocka_unit_test_setup_teardown(a_method_name_past_the_bound_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(a_rid_past_the_bound_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(a_non_numeric_rid_is_accepted, setup, teardown),
    cmocka_unit_test_setup_teardown(an_invocation_with_an_empty_body_is_delivered, setup, teardown),
    cmocka_unit_test_setup_teardown(
        respond_with_an_empty_payload_publishes_an_empty_body, setup, teardown),
    cmocka_unit_test_setup_teardown(
        respond_after_the_handler_returned_still_publishes, setup, teardown),
    cmocka_unit_test_setup_teardown(
        respond_while_disconnected_reports_not_connected, setup, teardown),
  };
  return cmocka_run_group_tests_name("mqttv3_direct_method_client", tests, NULL, NULL);
}
