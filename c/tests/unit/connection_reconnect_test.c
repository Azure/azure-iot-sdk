// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* ConnectionClient reconnection unit tests: what schedules a retry, how the
 * backoff deadline gates it, how the attempt counter behaves across outages,
 * and what the core does with persistent subscriptions and in-flight QoS-1
 * acknowledgements when a session is replaced.
 *
 * The backoff MATH lives in retry_policy_test.c; this suite is about the
 * state machine that consumes it. */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/iot/az_iot_connection_client.h"
#include "support/test_provider.h"
#include "azure/iot/az_iot_log.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"

#include "internal/connection_client_internal.h"

#include "support/connection_test_harness.h"

/* Backoff too long to elapse during a test, so pumping cannot fire a retry
 * before the test has observed RETRY_PENDING; tests fire it with
 * az_iot_test_make_retry_due_now(). No jitter: timing must be exact. */
#define RETRY_DELAY_MS 60000u

static az_iot_connection_client_options reconnect_options(uint32_t max_attempts)
{
  az_iot_connection_client_options opts = az_iot_test_mqtt_v3_options();
  opts.reconnection_policy.initial_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.max_attempts = max_attempts;
  opts.reconnection_policy.jitter_pct = 0;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  return opts;
}

static int setup_with_policy(void** state, uint32_t max_attempts)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = reconnect_options(max_attempts);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);
  az_iot_connection_client__seed_rng(fx->client, 0xC0FFEEFEEDFACEull);

  *state = fx;
  return 0;
}

/* max_attempts = 0 means "retry forever". */
static int setup_infinite(void** state) { return setup_with_policy(state, 0); }
static int setup_two_attempts(void** state) { return setup_with_policy(state, 2); }

/* As setup_two_attempts, but with the shortest gate deadline the seconds-scaled
 * option can express, so the never-acked path can be exercised on the wall clock
 * instead of only through the test seam. */
static int setup_short_gate_deadline(void** state)
{
  int rc = setup_with_policy(state, 2);
  if (rc == 0)
  {
    az_iot_test_conn* fx = (az_iot_test_conn*)*state;
    fx->client->opts.subscription_ack_timeout_seconds = 1;
  }
  return rc;
}

static int setup_no_reconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = az_iot_test_mqtt_v3_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);

  *state = fx;
  return 0;
}

static int teardown(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  if (fx)
  {
    az_iot_test_connection_client_deinit(&fx->client_storage);
    free(fx);
  }
  return 0;
}

static az_iot_mock_mqtt_client* open_to_connected(az_iot_test_conn* fx)
{
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
  return m;
}

/* Let the backoff pass and pump until the retry CONNECT has been issued;
 * returns the adapter instance created for the new attempt. */
static az_iot_mock_mqtt_client* advance_to_retry(az_iot_test_conn* fx)
{
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  return m;
}

/* ------------------------------------------------------------------------- */
/* what schedules a retry                                                    */
/* ------------------------------------------------------------------------- */

static void adapter_error_event_schedules_a_retry(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  /* An ERROR event is the adapter reporting a socket/TLS/library failure
   * without a clean DISCONNECT. It must retry like a peer disconnect. */
  assert_true(az_iot_mock_mqtt_client_inject_error(m, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_MQTT);
}

static void adapter_error_event_faults_without_a_policy(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_true(az_iot_mock_mqtt_client_inject_error(m, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
}

/* A keep-alive violation reaches the core as a plain DISCONNECTED from the
 * adapter -- there is no distinct event kind for it. */
static void keep_alive_drop_is_retried_like_any_disconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  /* A DISCONNECTED carrying no status is reported as NOT_CONNECTED, not OK:
   * "the link went away" is a failure reason even when the frame was clean. */
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_NOT_CONNECTED);
}

static void user_close_disconnect_goes_idle_not_reconnecting(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_IDLE);
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING));
}

/* ------------------------------------------------------------------------- */
/* the backoff deadline actually gates the retry                             */
/* ------------------------------------------------------------------------- */

static void retry_waits_for_the_backoff_deadline(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);

  /* Pumping before the deadline must not produce a new adapter/CONNECT. */
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_mock_mqtt_client* retry = advance_to_retry(fx);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(retry, AZ_IOT_MOCK_CALL_CONNECT), 1);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTING);
}

static void retry_destroys_the_old_adapter_and_builds_a_new_one(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* first = open_to_connected(fx);
  assert_true(az_iot_mock_mqtt_client_count_of(first, AZ_IOT_MOCK_CALL_CONNECT) == 1);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(first));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  /* The old adapter is destroyed as soon as the retry is scheduled -- the
   * client does not hold a dead session open across the backoff window. */
  assert_null(az_iot_mock_mqtt_adapter_last_client());

  /* The replacement starts from a clean slate: exactly the retry's CONNECT and
   * nothing inherited from the previous session. (Pointer identity proves
   * nothing here -- the allocator may hand back the same address.) */
  az_iot_mock_mqtt_client* second = advance_to_retry(fx);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(second, AZ_IOT_MOCK_CALL_CONNECT), 1);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(second, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(second, AZ_IOT_MOCK_CALL_DESTROY), 0);
}

/* ------------------------------------------------------------------------- */
/* attempt accounting                                                        */
/* ------------------------------------------------------------------------- */

static void successful_reconnect_resets_the_attempt_counter(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  /* Outage 1: burn the single retry allowed before FAULTED (max_attempts = 2),
   * then succeed. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  m = advance_to_retry(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));

  /* Outage 2: if the counter had NOT been reset, this second outage would
   * exhaust max_attempts immediately and FAULT. It must retry instead. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

/* max_attempts = 0 is documented as "infinite". Drive more consecutive
 * failures than any finite cap in the fixture would allow. */
static void zero_max_attempts_never_gives_up(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  for (int attempt = 0; attempt < 6; ++attempt)
  {
    m = advance_to_retry(fx);
    assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_MQTT));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    (void)az_iot_connection_client_do_work(fx->client, 0);
    assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  }
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

static void full_outage_recovers_to_connected(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_true(az_iot_mock_mqtt_client_inject_error(m, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  m = advance_to_retry(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_count_state(&fx->log, AZ_IOT_CONN_STATE_CONNECTED), 2);
}

/* ------------------------------------------------------------------------- */
/* persistent subscriptions                                                  */
/* ------------------------------------------------------------------------- */

static void persistent_subscription_is_issued_on_connect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "devices/ut-device/messages/devicebound/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_string_equal(sub->topic, "devices/ut-device/messages/devicebound/#");
  assert_int_equal(sub->qos, AZ_IOT_MQTT_QOS_1);
}

static void persistent_subscriptions_are_reissued_after_a_reconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "devices/ut-device/messages/devicebound/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "$iothub/methods/POST/#",
          AZ_IOT_MQTT_QOS_0,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE), 2);

  /* Drop and come back: the new session must re-issue BOTH filters, because
   * the broker-side subscription died with the old session. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  m = advance_to_retry(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE), 2);
}

/* ---- persistent subscription registry exhaustion ------------------------- */

typedef struct log_capture
{
  int count;
  char last[AZ_IOT_LOG_MESSAGE_MAX];
} log_capture;

static void capture_error(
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
  if (level != AZ_IOT_LOG_LEVEL_ERROR || msg == NULL)
  {
    return;
  }
  c->count++;
  snprintf(c->last, sizeof(c->last), "%s", msg);
}

static void install_error_capture(log_capture* c)
{
  memset(c, 0, sizeof(*c));
  az_iot_log_sink sink;
  sink.sink = capture_error;
  sink.user_ctx = c;
  sink.min_level = AZ_IOT_LOG_LEVEL_ERROR;
  az_iot_log_set_global_sink(&sink);
}

/* Every line at INFO and above as "<component>: <msg>", newline-separated. */
typedef struct line_capture
{
  char text[4096];
  size_t len;
} line_capture;

static void capture_lines(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  line_capture* c = (line_capture*)user_ctx;
  (void)level;
  (void)file;
  (void)line;
  int n = snprintf(c->text + c->len, sizeof(c->text) - c->len, "%s: %s\n", component, msg);
  if (n > 0 && (size_t)n < sizeof(c->text) - c->len)
  {
    c->len += (size_t)n;
  }
}

/* What support reads first: the configuration on open(), every state change,
 * and each scheduled retry. */
static void lifecycle_is_logged_at_info(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  line_capture cap;
  az_iot_log_sink sink;
  memset(&cap, 0, sizeof(cap));
  sink.sink = capture_lines;
  sink.user_ctx = &cap;
  sink.min_level = AZ_IOT_LOG_LEVEL_INFO;
  az_iot_log_set_global_sink(&sink);

  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  assert_true(az_iot_mock_mqtt_client_inject_error(m, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_log_set_global_sink(NULL);

  assert_non_null(strstr(cap.text, "connection: open: sdk="));
  assert_non_null(strstr(cap.text, " route=hub "));
  assert_non_null(strstr(cap.text, "connection: hub state=AZ_IOT_CONN_STATE_CONNECTING\n"));
  assert_non_null(strstr(cap.text, "connection: hub state=AZ_IOT_CONN_STATE_CONNECTED\n"));
  assert_non_null(strstr(
      cap.text, "connection: hub state=AZ_IOT_CONN_STATE_RETRY_PENDING reason=AZ_IOT_ERR_MQTT"));
  assert_non_null(strstr(cap.text, "connection: hub retry 1 in "));
}

static void persistent_subscription_registry_full_is_rejected(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  char filter[32];
  log_capture cap;
  install_error_capture(&cap);

  for (unsigned i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PERSISTENT_SUBSCRIPTIONS; ++i)
  {
    filter[0] = 'f';
    filter[1] = (char)('0' + (int)i);
    filter[2] = '\0';
    assert_int_equal(
        az_iot_connection_client__add_subscription_on_connect(
            fx->client,
            filter,
            AZ_IOT_MQTT_QOS_0,
            fx,
            AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
            AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
            NULL),
        AZ_IOT_OK);
  }
  assert_int_equal(cap.count, 0);

  /* A capacity failure rather than NOT_SUPPORTED: a larger registry would take
   * this filter, whereas nothing about a larger array makes a genuinely
   * unsupported operation work. The two need to be told apart by a caller
   * deciding whether to raise AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PERSISTENT_SUBSCRIPTIONS. */
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "one-too-many",
          AZ_IOT_MQTT_QOS_0,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  az_iot_log_set_global_sink(NULL);

  /* Named, because the filter that gets refused is whichever one asked last --
   * which need not be the feature that consumed the slots. */
  assert_int_equal(cap.count, 1);
  assert_non_null(strstr(cap.last, "one-too-many"));
}

static void persistent_subscription_added_while_connected_subscribes_now(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  az_iot_mock_mqtt_client_clear_calls(m);

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "late/filter/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_string_equal(sub->topic, "late/filter/#");
}

/* ------------------------------------------------------------------------- */
/* withdrawing persistent subscriptions                                      */
/* ------------------------------------------------------------------------- */

/* Two feature clients share a connection; retiring one must not disturb the
 * other. Without an owner on the registry entry there is no way to tell them
 * apart, which is why removal is keyed by owner rather than by filter string. */
static void removing_one_owner_leaves_the_other_owners_filters(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  int owner_a = 0;
  int owner_b = 0;

  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "$iothub/twin/res/#",
          AZ_IOT_MQTT_QOS_1,
          &owner_a,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "$iothub/methods/POST/#",
          AZ_IOT_MQTT_QOS_0,
          &owner_b,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(fx->client, &owner_a), 1);

  /* Only owner_a's filter is withdrawn on the wire ... */
  const az_iot_mock_call* uns = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE);
  assert_non_null(uns);
  assert_string_equal(uns->topic, "$iothub/twin/res/#");
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 1);

  /* ... and only owner_b's is restored on the next connect. */
  az_iot_mock_mqtt_client_clear_calls(m);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(m2, AZ_IOT_MOCK_CALL_SUBSCRIBE), 1);
  const az_iot_mock_call* resub = az_iot_mock_mqtt_client_last_of(m2, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(resub);
  assert_string_equal(resub->topic, "$iothub/methods/POST/#");
}

/* The defect this closes: deinit() used to leave the filter registered, so it
 * came back on the next reconnect and kept consuming a registry slot forever. */
static void a_withdrawn_filter_is_not_restored_on_reconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  int owner = 0;

  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "$iothub/twin/res/#",
          AZ_IOT_MQTT_QOS_1,
          &owner,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(fx->client, &owner), 1);

  az_iot_mock_mqtt_client_clear_calls(m);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(m2, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
}

/* Removing while disconnected still has to clear the registry, or the entry
 * would be resurrected by a reconnect the application never asked for. */
static void removing_while_disconnected_still_clears_the_registry(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  int owner = 0;

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "$iothub/twin/res/#",
          AZ_IOT_MQTT_QOS_1,
          &owner,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(fx->client, &owner), 1);

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
}

/* Withdrawing an owner that never registered anything is not an error -- a
 * feature client whose init failed part-way still runs its deinit(). */
static void removing_an_unknown_owner_removes_nothing(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  int registered = 0;
  int never_registered = 0;

  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "$iothub/twin/res/#",
          AZ_IOT_MQTT_QOS_1,
          &registered,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);

  assert_int_equal(
      az_iot_connection_client__remove_subscriptions_for(fx->client, &never_registered), 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);
}

/* --- what a refused subscription costs, by scope and by reason ------------ */

typedef struct sub_failure_probe
{
  int calls;
  az_iot_result reason;
  int32_t protocol_code;
  char topic[64];
  /* The Reason String, copied; -1: NULL. */
  char reason_string[64];
  int reason_string_length;
} sub_failure_probe;

static void on_sub_failed(
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  sub_failure_probe* p = (sub_failure_probe*)owner;
  p->calls++;
  p->reason = reason;
  p->protocol_code = protocol_code;
  snprintf(p->topic, sizeof(p->topic), "%s", topic_filter ? topic_filter : "");
  p->reason_string_length = reason_string != NULL ? (int)reason_string_len : -1;
  snprintf(
      p->reason_string,
      sizeof(p->reason_string),
      "%.*s",
      reason_string != NULL ? (int)reason_string_len : 0,
      reason_string != NULL ? reason_string : "");
}

/* Register one session-scoped filter and drive the connection to the point
 * where its SUBSCRIBE has been written and the ack is outstanding. */
static az_iot_mock_mqtt_client* open_to_pending_gate(az_iot_test_conn* fx, const char* filter)
{
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          filter,
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  return m;
}

/* The whole point of the gate: an application rebuilding feature clients from
 * the CONNECTED callback must not be told the session is live while the filter
 * carrying those clients' responses is still unacknowledged. */
static void connected_waits_for_the_suback(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_false(az_iot_connection_client__is_connected(fx->client));

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* A filter the broker will refuse every time cannot be repaired by reconnecting:
 * the same SUBSCRIBE would be re-issued and refused again, so a device with a
 * policy configured would cycle forever without ever saying why. Terminal, and
 * deliberately so even though this fixture has reconnect enabled. */
static void a_refused_session_filter_faults_terminally(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(
      az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_ERR_SUBSCRIPTION_REFUSED));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
}

/* A refused gated SUBACK drained after a server DISCONNECT in the same process_loop belongs to the
 * ending session: the DISCONNECT's transition, code and Reason String stand. */
static void a_refused_session_filter_after_a_server_disconnect_is_ignored(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  static const char reason[] = "quota exceeded";
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(m, 0x97, reason));
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(m, sub->packet_id, 0x87));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Not FAULTED by the refusal: the DISCONNECT is retried under the policy. */
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  size_t const i = fx->log.count - 1u;
  assert_true(fx->log.error_present[i]);
  assert_int_equal(fx->log.error_sources[i], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[i], 0x97);
  assert_string_equal(fx->log.error_message[i], reason);
}

/* Quota exceeded or an unspecified error is how a passing service-side fault
 * presents, so the session retries rather than abandoning a filter the broker
 * may well grant on the next attempt. */
static void a_transient_suback_failure_reconnects(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
}

/* A SUBSCRIBE that could not even be written never reached a broker, so it
 * carries no verdict about the filter: transient, and retried. */
static void a_failed_subscribe_call_reconnects(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "restored/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  /* No adapter event names the failure, so the detail is the step. */
  size_t i = fx->log.count - 1u;
  assert_true(fx->log.error_present[i]);
  assert_int_equal(fx->log.error_sources[i], AZ_IOT_CONN_ERR_SRC_LOCAL);
  assert_int_equal(fx->log.error_codes[i], (int32_t)AZ_IOT_ERR_MQTT);
  assert_string_equal(fx->log.error_message[i], "re-subscribe() failed on connect");
}

/* A filter whose failure is scoped to itself still FAILS: its owner is told and
 * the entry is dropped, so a reconnect cannot silently re-issue it. What it must
 * not do is take telemetry and every other feature down with it. */
static void a_refused_self_scoped_filter_keeps_the_connection(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  sub_failure_probe probe = { 0 };

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "custom/topic/#",
          AZ_IOT_MQTT_QOS_1,
          &probe,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_sub_failed),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Nothing gated is registered, so CONNECTED does not wait on this one. */
  assert_true(az_iot_connection_client__is_connected(fx->client));

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(
      az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_ERR_SUBSCRIPTION_REFUSED));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(probe.calls, 1);
  assert_int_equal(probe.reason, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_string_equal(probe.topic, "custom/topic/#");
  /* The SUBACK carried no Reason String. */
  assert_int_equal(probe.reason_string_length, -1);

  /* Dropped from the registry, so the reconnect does not resurrect it. */
  az_iot_mock_mqtt_client_clear_calls(m);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m2, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
}

typedef struct sub_failure_lifecycle_calls
{
  az_iot_connection_client* client;
  int calls;
  az_iot_result close_result;
  az_iot_result open_result;
  az_iot_result deinit_result;
} sub_failure_lifecycle_calls;

static void close_open_and_deinit_on_sub_failed(
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  (void)topic_filter;
  (void)reason;
  (void)protocol_code;
  (void)reason_string;
  (void)reason_string_len;
  sub_failure_lifecycle_calls* r = (sub_failure_lifecycle_calls*)(uintptr_t)owner;
  r->calls++;
  r->close_result = az_iot_connection_client_close(r->client);
  r->open_result = az_iot_connection_client_open(r->client);
  r->deinit_result = az_iot_connection_client_deinit(r->client);
}

/* close(), open() and deinit() from a self-scoped filter's failure callback, run on a synchronous
 * SUBSCRIBE failure at CONNECTED, are refused; the session reaches CONNECTED. */
static void close_open_and_deinit_from_a_subscription_failure_callback_are_refused(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  sub_failure_lifecycle_calls r = { fx->client, 0, AZ_IOT_OK, AZ_IOT_OK, AZ_IOT_OK };
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "custom/topic/#",
          AZ_IOT_MQTT_QOS_1,
          &r,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          close_open_and_deinit_on_sub_failed),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(r.calls, 1);
  assert_int_equal(r.close_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(r.open_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(r.deinit_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTED);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* A self-scoped refusal drained after a server DISCONNECT is still reported and dropped, so the
 * reconnect does not reissue it; the DISCONNECT's transition and detail stand. */
static void a_refused_self_scoped_filter_after_a_server_disconnect_is_reported(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  sub_failure_probe probe = { 0 };

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "custom/topic/#",
          AZ_IOT_MQTT_QOS_1,
          &probe,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_sub_failed),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  static const char reason[] = "quota exceeded";
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(m, 0x97, reason));
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(m, sub->packet_id, 0x87));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(probe.calls, 1);
  assert_int_equal(probe.reason, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  size_t const i = fx->log.count - 1u;
  assert_int_equal(fx->log.error_codes[i], 0x97);
  assert_string_equal(fx->log.error_message[i], reason);

  /* Dropped from the registry, so the reconnect does not reissue it. */
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m2, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
}

/* A broker that accepts the connection and then never answers the SUBSCRIBE
 * cannot be caught by keep-alive, because the link is alive. Silence is not a
 * refusal, so the deadline retries rather than faulting terminally. */
static void a_gate_that_is_never_acked_times_out(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_pending_gate(fx, "restored/#");
  assert_false(az_iot_connection_client__is_connected(fx->client));

  az_iot_connection_client__expire_suback_deadlines(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_TIMEOUT);
}

/* Packet id of the SUBSCRIBE issued for `topic`, or 0 when there was none. */
static uint16_t subscribe_pid_for(const az_iot_mock_mqtt_client* m, const char* topic)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(m, i);
    if (call && call->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE && strcmp(call->topic, topic) == 0)
    {
      return call->packet_id;
    }
  }
  return 0;
}

/** @brief A refused filter's owner that registers a replacement filter from its callback. */
typedef struct
{
  sub_failure_probe probe; /* First: on_sub_failed() records into it. */
  az_iot_connection_client* client;
  az_iot_result reregister_result;
} sub_failed_actor;

static void on_sub_failed_then_reregister(
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  on_sub_failed(topic_filter, reason, protocol_code, reason_string, reason_string_len, owner);
  sub_failed_actor* actor = (sub_failed_actor*)(uintptr_t)owner;
  actor->reregister_result = az_iot_connection_client__add_subscription_on_connect(
      actor->client,
      "replacement/#",
      AZ_IOT_MQTT_QOS_1,
      actor,
      AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
      AZ_IOT_SUBSCRIPTION_FAILS_SELF,
      on_sub_failed);
}

/**
 * @brief Connect with one FAILS_SELF filter owned by @p actor, then drain a server DISCONNECT and
 * that filter's refusal in one process_loop(). Returns the ended session's mock client.
 */
static az_iot_mock_mqtt_client* refuse_self_scoped_filter_after_disconnect(
    az_iot_test_conn* fx,
    sub_failed_actor* actor,
    uint8_t disconnect_code)
{
  actor->client = fx->client;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "custom/topic/#",
          AZ_IOT_MQTT_QOS_1,
          actor,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_sub_failed_then_reregister),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(m, disconnect_code, NULL));
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(m, sub->packet_id, 0x87));
  return m;
}

/* A filter registered from the refusal callback while the session is ending is not issued on that
 * session; it stays registered and is subscribed on the next one. */
static void a_filter_registered_after_a_server_disconnect_waits_for_the_next_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  sub_failed_actor actor;
  memset(&actor, 0, sizeof(actor));
  az_iot_mock_mqtt_client* m = refuse_self_scoped_filter_after_disconnect(fx, &actor, 0x97);
  /* The ended session would refuse it, and a refused SUBSCRIBE rolls the registration back. The
   * session is destroyed by the drain: m is not used after do_work(). */
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_NOT_CONNECTED);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(actor.probe.calls, 1);
  assert_int_equal(actor.reregister_result, AZ_IOT_OK);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_not_equal(subscribe_pid_for(m2, "replacement/#"), 0);
}

/* The callback contract promises the verbatim wire code, not just a result.
 * Asserting only the result would still pass if every owner were handed 0. */
static void a_refused_self_scoped_filter_reports_the_wire_code(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  sub_failure_probe probe = { 0 };

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "custom/topic/#",
          AZ_IOT_MQTT_QOS_1,
          &probe,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_sub_failed),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* 0x87 Not authorized, as an MQTTv5 topic-space refusal would arrive, with the broker's Reason
   * String. */
  static const char reason[] = "no topic space allows this filter";
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  ack.packet_id = subscribe_pid_for(m, "custom/topic/#");
  ack.status = AZ_IOT_ERR_SUBSCRIPTION_REFUSED;
  ack.protocol_code = 0x87;
  ack.reason_string = reason;
  ack.reason_string_len = sizeof(reason) - 1;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(probe.calls, 1);
  assert_int_equal(probe.protocol_code, 0x87);
  assert_int_equal(probe.reason_string_length, (int)sizeof(reason) - 1);
  assert_string_equal(probe.reason_string, reason);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* A gated filter's refusal ends the session; the SUBACK's Reason String says why, as the error
 * message of the state event reporting it. */
static void a_refused_session_filter_reports_the_reason_string(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  static const char reason[] = "no topic space allows this filter";
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  ack.packet_id = sub->packet_id;
  ack.status = AZ_IOT_ERR_SUBSCRIPTION_REFUSED;
  ack.protocol_code = 0x87;
  ack.reason_string = reason;
  ack.reason_string_len = sizeof(reason) - 1;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  size_t const i = fx->log.count - 1u;
  assert_true(fx->log.error_present[i]);
  assert_int_equal(fx->log.error_sources[i], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[i], 0x87);
  assert_string_equal(fx->log.error_message[i], reason);
}

/* CONNECTED waits for EVERY gated filter, not merely the first to answer. */
static void connected_waits_for_all_gated_subacks(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "first/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "second/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, subscribe_pid_for(m, "first/#"), AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_false(az_iot_connection_client__is_connected(fx->client));

  assert_true(
      az_iot_mock_mqtt_client_inject_suback(m, subscribe_pid_for(m, "second/#"), AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* A self-scoped refusal must not release a gate a session-scoped filter is
 * still holding: the two scopes are tracked in one batch and must not bleed. */
static void a_self_scoped_refusal_does_not_release_the_gate(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  sub_failure_probe probe = { 0 };

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "gated/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "custom/#",
          AZ_IOT_MQTT_QOS_1,
          &probe,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_sub_failed),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_mock_mqtt_client_inject_suback(
      m, subscribe_pid_for(m, "custom/#"), AZ_IOT_ERR_SUBSCRIPTION_REFUSED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(probe.calls, 1);
  assert_false(az_iot_connection_client__is_connected(fx->client));

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, subscribe_pid_for(m, "gated/#"), AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* Withdrawing a gated filter while its ack is outstanding has to release the
 * gate: nothing is waiting on it any more, and the ack that would have
 * announced CONNECTED is never coming. */
static void withdrawing_a_gated_filter_releases_the_gate(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_pending_gate(fx, "restored/#");
  assert_false(az_iot_connection_client__is_connected(fx->client));

  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(fx->client, fx), 1);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* And the ack that arrives afterwards must not be applied to whatever claimed
 * the freed registry slot -- a pending record holds an index, and an index can
 * be reused. Before this was handled, the refusal below faulted the session on
 * behalf of a filter nobody had asked for any more. */
static void a_late_ack_for_a_withdrawn_filter_is_ignored(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");
  const uint16_t stale_pid = subscribe_pid_for(m, "restored/#");

  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(fx->client, fx), 1);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, stale_pid, AZ_IOT_ERR_SUBSCRIPTION_REFUSED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* A filter registered while the session is up is subscribed immediately and its
 * ack correlated, so a refusal is not swallowed. This is the path P2's
 * rebuild-on-CONNECTED pattern uses, so a dead filter here would be invisible. */
static void a_filter_registered_while_connected_is_correlated(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  int owner = 0;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "late/#",
          AZ_IOT_MQTT_QOS_1,
          &owner,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_suback(
      m, subscribe_pid_for(m, "late/#"), AZ_IOT_ERR_SUBSCRIPTION_REFUSED));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
}

/* A SUBSCRIBE that cannot be written leaves nothing registered: reporting a
 * subscription the device does not have is worse than the error the caller
 * already gets back. */
static void a_failed_immediate_subscribe_registers_nothing(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  int owner = 0;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "late/#",
          AZ_IOT_MQTT_QOS_1,
          &owner,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_ERR_MQTT);

  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(fx->client, &owner), 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* A deadline must never act on a client the application has closed. close()
 * moves to DISCONNECTING but tears down only when the peer's DISCONNECT lands,
 * so the gate is still armed in between -- firing there would fault a
 * connection that was shutting down cleanly. */
static void a_gate_deadline_does_not_fault_a_closing_client(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_pending_gate(fx, "restored/#");
  assert_false(az_iot_connection_client__is_connected(fx->client));

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  az_iot_connection_client__expire_suback_deadlines(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_not_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_not_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
}

/* The seam-driven test above proves the branch; this one proves the clock is
 * actually consulted. Nothing forces the deadline here -- it is configured to a
 * second and then allowed to pass. The intermediate assertion matters as much as
 * the final one: a deadline that fired immediately would satisfy the second
 * check on its own. */
static void a_gate_deadline_expires_on_the_clock(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_pending_gate(fx, "restored/#");
  assert_false(az_iot_connection_client__is_connected(fx->client));

  az_iot_test_wait_ms(250u);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTING);

  az_iot_test_wait_ms(900u);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_TIMEOUT);
}

/* The gate belongs to the session. When that session dies its packet ids die
 * with it, so a deadline left armed could reconnect -- or fault -- a client on
 * behalf of acks that can never arrive. */
static void a_dropped_session_clears_the_gate(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");
  assert_false(az_iot_connection_client__is_connected(fx->client));

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Nothing to expire: the gate went with the session. */
  az_iot_connection_client__expire_suback_deadlines(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_not_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(
      az_iot_mock_mqtt_client_inject_suback(m2, subscribe_pid_for(m2, "restored/#"), AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* A SUBACK deadline belongs to the session that wrote the SUBSCRIBE: the next session gives the
 * same filter a full timeout of its own instead of inheriting one already running down. */
static void a_new_session_gives_the_subscribe_a_full_deadline(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");

  az_iot_test_wait_ms(700u);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Past the first session's deadline, within the second's. */
  az_iot_test_wait_ms(500u);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTING);

  assert_true(
      az_iot_mock_mqtt_client_inject_suback(m2, subscribe_pid_for(m2, "restored/#"), AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* Each filter waits its own timeout for its SUBACK: one registered while another is awaited does
 * not inherit the deadline already running. */
static void a_filter_registered_later_gets_its_own_suback_deadline(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_pending_gate(fx, "restored/#");

  az_iot_test_wait_ms(700u);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "later/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_true(
      az_iot_mock_mqtt_client_inject_suback(m, subscribe_pid_for(m, "restored/#"), AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Past the first filter's deadline, within the second's. */
  az_iot_test_wait_ms(500u);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTING);

  az_iot_test_wait_ms(700u);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_TIMEOUT);
}

/* A SUBSCRIBE the adapter never accepts is as stuck as one the broker never answers: the deadline
 * starts at the first attempt and a retry does not move it. */
static void an_adapter_that_stays_busy_still_times_out(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "restored/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  az_iot_mock_mqtt_client_set_result(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_BUSY);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTING);

  az_iot_test_wait_ms(1200u);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE) >= 2);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_TIMEOUT);
}

/* ------------------------------------------------------------------------- */
/* in-flight QoS-1 acknowledgements across a session change                   */
/* ------------------------------------------------------------------------- */

typedef struct puback_probe
{
  int calls;
  az_iot_result last_status;
} puback_probe;

static void on_puback(az_iot_result status, void* user_ctx)
{
  puback_probe* p = (puback_probe*)user_ctx;
  p->calls++;
  p->last_status = status;
}

static uint16_t publish_qos1(az_iot_test_conn* fx, az_iot_mock_mqtt_client* m, puback_probe* probe)
{
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "devices/ut-device/messages/events/";
  msg.payload = (const uint8_t*)"x";
  msg.payload_len = 1;
  msg.qos = AZ_IOT_MQTT_QOS_1;
  assert_int_equal(
      az_iot_connection_client__publish(fx->client, NULL, &msg, on_puback, probe), AZ_IOT_OK);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  return pub->packet_id;
}

static void matching_puback_invokes_the_callback(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe probe = { 0 };
  uint16_t pid = publish_qos1(fx, m, &probe);

  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(probe.calls, 1);
  assert_int_equal(probe.last_status, AZ_IOT_OK);
}

/** @brief Closes the client from a publish callback; records the result and the session's
 * DISCONNECT calls. */
/**
 * @brief Drain, in one process_loop(): a gated filter's refusal with @p suback_protocol_code (none
 * when 0), then a server DISCONNECT 0x8B and a local DISCONNECTED (no codes if @p clean_local_end,
 * else a transport code), the server's first if @p server_first. IDLE reports the server's code and
 * Reason String.
 */
static void assert_the_server_disconnect_detail_survives_a_local_end(
    az_iot_test_conn* fx,
    bool server_first,
    int32_t suback_protocol_code,
    bool clean_local_end)
{
  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  if (suback_protocol_code != 0)
  {
    assert_int_equal(
        az_iot_connection_client__add_subscription_on_connect(
            fx->client,
            "gated/#",
            AZ_IOT_MQTT_QOS_1,
            fx,
            AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
            AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
            NULL),
        AZ_IOT_OK);
    assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(
        m, subscribe_pid_for(m, "gated/#"), suback_protocol_code));
  }
  az_iot_mqtt_event local_end;
  memset(&local_end, 0, sizeof(local_end));
  local_end.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  local_end.status = AZ_IOT_ERR_MQTT;
  local_end.transport_code = clean_local_end ? 0 : -3;
  if (server_first)
  {
    assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(m, 0x8B, "server shutting down"));
  }
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &local_end));
  if (!server_first)
  {
    assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(m, 0x8B, "server shutting down"));
  }
  (void)az_iot_connection_client_do_work(fx->client, 0);

  size_t const last = fx->log.count - 1;
  assert_int_equal(fx->log.states[last], AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(fx->log.error_sources[last], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[last], 0x8B);
  assert_string_equal(fx->log.error_message[last], "server shutting down");
}

/* A local end after the server DISCONNECT is redundant: it does not replace the server's code. */
static void a_local_end_after_a_server_disconnect_keeps_its_detail(void** state)
{
  assert_the_server_disconnect_detail_survives_a_local_end(
      (az_iot_test_conn*)*state, true, 0, false);
}

/* An adapter ERROR after the server DISCONNECT in the same process_loop() is redundant: the
 * DISCONNECT's transition and code stand, not the ERROR's fault and transport code. */
static void an_adapter_error_after_a_server_disconnect_keeps_its_detail(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(m, 0x8B, NULL));
  az_iot_mqtt_event error;
  memset(&error, 0, sizeof(error));
  error.kind = AZ_IOT_MQTT_EVT_ERROR;
  error.status = AZ_IOT_ERR_MQTT;
  error.transport_code = -3;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &error));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  size_t const last = fx->log.count - 1;
  assert_int_equal(fx->log.states[last], AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(fx->log.error_sources[last], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[last], 0x8B);
}

/* A server DISCONNECT after a local end is not redundant: its code is reported. */
static void a_server_disconnect_after_a_local_end_is_reported(void** state)
{
  assert_the_server_disconnect_detail_survives_a_local_end(
      (az_iot_test_conn*)*state, false, 0, false);
}

/* A coded SUBACK refusal and a code-less local end before the server DISCONNECT: the refusal's
 * staged wire code does not count as the server's end, so the server's code is reported. */
static void a_server_disconnect_after_a_coded_refusal_and_a_clean_local_end_is_reported(
    void** state)
{
  assert_the_server_disconnect_detail_survives_a_local_end(
      (az_iot_test_conn*)*state, false, 0x87, true);
}

/* An identity refusal without codes after a local end is acted on, though codes cannot tell it
 * from a local end: with retries disabled it faults. */
static void an_identity_refusal_after_a_local_end_faults(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  az_iot_mqtt_event end;
  memset(&end, 0, sizeof(end));
  end.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  end.status = AZ_IOT_ERR_MQTT;
  end.transport_code = -3;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &end));
  end.status = AZ_IOT_ERR_AUTH;
  end.transport_code = 0;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &end));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_AUTH);
  /* The local end's transport code is not the refusal's cause. */
  assert_false(fx->log.error_present[fx->log.count - 1]);
}

/**
 * @brief A code-less identity refusal of @p kind, then a server DISCONNECT 0x8B in one drain: the
 * client still faults with the refusal.
 */
static void assert_a_server_disconnect_keeps_the_identity_refusal_fault(
    az_iot_test_conn* fx,
    az_iot_mqtt_event_kind kind)
{
  az_iot_mock_mqtt_client* m = open_to_connected(fx);
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  az_iot_mqtt_event refusal;
  memset(&refusal, 0, sizeof(refusal));
  refusal.kind = kind;
  refusal.status = AZ_IOT_ERR_AUTH;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &refusal));
  assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(m, 0x8B, NULL));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_AUTH);
}

/* A server DISCONNECT after a code-less identity refusal does not replace it. */
static void a_server_disconnect_after_an_identity_refusal_keeps_the_fault(void** state)
{
  assert_a_server_disconnect_keeps_the_identity_refusal_fault(
      (az_iot_test_conn*)*state, AZ_IOT_MQTT_EVT_DISCONNECTED);
}

/* As above when the adapter reports the refusal as an ERROR. */
static void a_server_disconnect_after_an_identity_refusal_error_keeps_the_fault(void** state)
{
  assert_a_server_disconnect_keeps_the_identity_refusal_fault(
      (az_iot_test_conn*)*state, AZ_IOT_MQTT_EVT_ERROR);
}

/* While close() disconnects the session, a gated SUBACK does not announce CONNECTED and a new
 * filter is kept for the next session without a SUBSCRIBE on the closing one. */
static void close_while_the_subscription_gate_is_open_ignores_the_closing_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "gated/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  uint16_t const subscribe_id = subscribe_pid_for(m, "gated/#");
  assert_int_not_equal(subscribe_id, 0);
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, subscribe_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_DISCONNECTING);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "late/#",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(subscribe_pid_for(m, "late/#"), 0);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_IDLE);
}

static void unmatched_puback_is_ignored(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe probe = { 0 };
  uint16_t pid = publish_qos1(fx, m, &probe);

  assert_true(az_iot_mock_mqtt_client_inject_puback(m, (uint16_t)(pid + 1), AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(probe.calls, 0);
}

/* Without a callback nobody else can report a rejected publish, so it is
 * logged; an accepted one stays quiet. */
static void untracked_publish_failure_is_logged(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  az_iot_mqtt_message msg = { 0 };
  msg.topic = "devices/ut-device/messages/events/";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  assert_int_equal(
      az_iot_connection_client__publish(fx->client, NULL, &msg, NULL, NULL), AZ_IOT_OK);
  uint16_t ok_pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_int_equal(
      az_iot_connection_client__publish(fx->client, NULL, &msg, NULL, NULL), AZ_IOT_OK);
  uint16_t bad_pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;

  log_capture cap;
  install_error_capture(&cap);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, ok_pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(cap.count, 0);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, bad_pid, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_log_set_global_sink(NULL);

  assert_int_equal(cap.count, 1);
  assert_non_null(strstr(cap.last, "no completion callback"));
}

/* A publish that was in flight when the session died can never be
 * acknowledged. Completing the callback with an error is what lets the caller
 * decide to resend; dropping it silently would leave the app tracking a
 * publish that can no longer finish either way. */
static void pending_pubacks_are_completed_with_an_error_on_disconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe probe = { 0 };
  uint16_t pid = publish_qos1(fx, m, &probe);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(probe.calls, 1);
  assert_int_equal(probe.last_status, AZ_IOT_ERR_NOT_CONNECTED);

  /* The slot is genuinely released, so a late ack from the dead session on a
   * recycled packet id cannot fire the callback a second time. */
  m = advance_to_retry(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(probe.calls, 1);
}

/* Every outstanding publish must be reported, not just the first. */
static void all_pending_pubacks_are_completed_on_disconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe a = { 0 };
  puback_probe b = { 0 };
  puback_probe c = { 0 };
  (void)publish_qos1(fx, m, &a);
  (void)publish_qos1(fx, m, &b);
  (void)publish_qos1(fx, m, &c);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(a.calls, 1);
  assert_int_equal(b.calls, 1);
  assert_int_equal(c.calls, 1);
  assert_int_equal(a.last_status, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(b.last_status, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(c.last_status, AZ_IOT_ERR_NOT_CONNECTED);
}

static az_iot_result try_publish(az_iot_test_conn* fx, az_iot_mqtt_qos qos, puback_probe* probe)
{
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "devices/ut-device/messages/events/";
  msg.payload = (const uint8_t*)"x";
  msg.payload_len = 1;
  msg.qos = qos;
  return az_iot_connection_client__publish(fx->client, NULL, &msg, probe ? on_puback : NULL, probe);
}

/* A full ack table must refuse before anything reaches the wire, so a caller
 * that retries on the error does not send a duplicate. */
static void full_puback_table_publishes_nothing(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe probes[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES] = { 0 };
  uint16_t first_pid = 0;
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES; ++i)
  {
    uint16_t pid = publish_qos1(fx, m, &probes[i]);
    if (i == 0)
    {
      first_pid = pid;
    }
  }

  size_t published = az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  puback_probe overflow = { 0 };
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_1, &overflow), AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), published);
  assert_int_equal(overflow.calls, 0);

  /* Publishes that need no slot are unaffected. */
  puback_probe qos0 = { 0 };
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_0, &qos0), AZ_IOT_OK);
  assert_int_equal(qos0.calls, 1);
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_1, NULL), AZ_IOT_OK);

  /* An ack frees a slot and the retry goes through. */
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, first_pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(probes[0].calls, 1);
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_1, &overflow), AZ_IOT_OK);
  assert_int_equal(overflow.calls, 0);
}

/* A publish the adapter refuses must give back the slot it reserved. */
static void failed_publish_releases_its_slot(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe probes[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES] = { 0 };
  for (size_t i = 0; i + 1 < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES; ++i)
  {
    (void)publish_qos1(fx, m, &probes[i]);
  }

  puback_probe failed = { 0 };
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_1, &failed), AZ_IOT_ERR_MQTT);
  uint16_t failed_pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;

  /* The last slot is still free, and an ack for the refused publish's packet
   * id reaches nobody. */
  (void)publish_qos1(fx, m, &probes[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES - 1]);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, failed_pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(failed.calls, 0);

  puback_probe overflow = { 0 };
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_1, &overflow), AZ_IOT_ERR_BUSY);
}

static az_iot_result try_publish_as(az_iot_test_conn* fx, const void* owner, puback_probe* probe)
{
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "devices/ut-device/messages/events/";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  return az_iot_connection_client__publish(fx->client, owner, &msg, on_puback, probe);
}

/* A reservation is a separate pool: neither side can use the other's slots,
 * and an ack frees a slot only in the pool it was taken from. */
static void reserved_and_shared_pools_do_not_borrow(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  static const int owner = 0;
  static const int no_reservation = 0;
  assert_int_equal(az_iot_connection_client__reserve_pubacks(fx->client, &owner, 4), AZ_IOT_OK);

  puback_probe probes[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES] = { 0 };
  size_t shared = 0;
  while (try_publish(fx, AZ_IOT_MQTT_QOS_1, &probes[shared]) == AZ_IOT_OK)
  {
    ++shared;
  }
  assert_int_equal(shared, AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES - 4);
  assert_false(az_iot_connection_client__can_track_publish(fx->client, NULL));
  /* An owner with no reservation draws from the shared pool. */
  assert_int_equal(try_publish_as(fx, &no_reservation, &probes[0]), AZ_IOT_ERR_BUSY);

  puback_probe reserved[4] = { 0 };
  uint16_t first_reserved_pid = 0;
  for (size_t i = 0; i < 4; ++i)
  {
    assert_true(az_iot_connection_client__can_track_publish(fx->client, &owner));
    assert_int_equal(try_publish_as(fx, &owner, &reserved[i]), AZ_IOT_OK);
    if (i == 0)
    {
      first_reserved_pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
    }
  }
  size_t published = az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  puback_probe overflow = { 0 };
  assert_int_equal(try_publish_as(fx, &owner, &overflow), AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), published);

  assert_true(az_iot_mock_mqtt_client_inject_puback(m, first_reserved_pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(reserved[0].calls, 1);
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_1, &overflow), AZ_IOT_ERR_BUSY);
  assert_int_equal(try_publish_as(fx, &owner, &overflow), AZ_IOT_OK);
}

static void reservations_cannot_exceed_the_table(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_connected(fx);

  static const int a = 0;
  static const int b = 0;
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(fx->client, NULL, 1), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(
          fx->client, &a, (uint16_t)(AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES + 1)),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(
          fx->client, &a, (uint16_t)AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES),
      AZ_IOT_OK);
  assert_false(az_iot_connection_client__can_track_publish(fx->client, NULL));
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(fx->client, &b, 1), AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  /* Re-reserving replaces the owner's count rather than adding to it. */
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(
          fx->client, &a, (uint16_t)(AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES - 1)),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client__reserve_pubacks(fx->client, &b, 1), AZ_IOT_OK);

  /* 0 withdraws. */
  assert_int_equal(az_iot_connection_client__reserve_pubacks(fx->client, &a, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(
          fx->client, &a, (uint16_t)(AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES - 1)),
      AZ_IOT_OK);
}

static void reservation_holders_are_bounded(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_connected(fx);

  static const char owners[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PUBLISH_RESERVATIONS + 1] = { 0 };
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PUBLISH_RESERVATIONS; ++i)
  {
    assert_int_equal(
        az_iot_connection_client__reserve_pubacks(fx->client, &owners[i], 1), AZ_IOT_OK);
  }
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(
          fx->client, &owners[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PUBLISH_RESERVATIONS], 1),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  az_iot_connection_client__release_pubacks(fx->client, &owners[0]);
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(
          fx->client, &owners[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PUBLISH_RESERVATIONS], 1),
      AZ_IOT_OK);
}

/* A reservation is granted only when it is usable at once: shared publishes in
 * flight that occupy its slots make it AZ_IOT_ERR_BUSY until acknowledged. */
static void reservation_waits_for_shared_publishes_in_flight(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe probes[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES] = { 0 };
  uint16_t pids[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES] = { 0 };
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES; ++i)
  {
    pids[i] = publish_qos1(fx, m, &probes[i]);
  }

  static const int owner = 0;
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(fx->client, &owner, 2), AZ_IOT_ERR_BUSY);
  assert_false(az_iot_connection_client__can_track_publish(fx->client, &owner));

  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pids[0], AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(fx->client, &owner, 2), AZ_IOT_ERR_BUSY);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pids[1], AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_connection_client__reserve_pubacks(fx->client, &owner, 2), AZ_IOT_OK);

  puback_probe reserved[2] = { 0 };
  assert_int_equal(try_publish_as(fx, &owner, &reserved[0]), AZ_IOT_OK);
  assert_int_equal(try_publish_as(fx, &owner, &reserved[1]), AZ_IOT_OK);
}

/* An owner cannot shrink its reservation below what it has in flight. */
static void reservation_cannot_shrink_below_its_publishes_in_flight(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_connected(fx);

  static const int owner = 0;
  assert_int_equal(az_iot_connection_client__reserve_pubacks(fx->client, &owner, 4), AZ_IOT_OK);
  puback_probe reserved[3] = { 0 };
  for (size_t i = 0; i < 3; ++i)
  {
    assert_int_equal(try_publish_as(fx, &owner, &reserved[i]), AZ_IOT_OK);
  }
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(fx->client, &owner, 2), AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_connection_client__reserve_pubacks(fx->client, &owner, 3), AZ_IOT_OK);
  assert_int_equal(try_publish_as(fx, &owner, &reserved[0]), AZ_IOT_ERR_BUSY);
}

/* Counts are checked before they are stored, so one that would not fit a
 * uint16_t is refused rather than wrapped. */
static void an_oversized_reservation_is_refused_not_wrapped(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)open_to_connected(fx);

  static const int owner = 0;
  assert_int_equal(
      az_iot_connection_client__reserve_pubacks(fx->client, &owner, (size_t)UINT16_MAX + 1),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_true(az_iot_connection_client__can_track_publish(fx->client, NULL));
}

/* Releasing does not drop in-flight publishes: they finish normally and count
 * against the shared pool until they do. */
static void released_reservation_in_flight_publishes_complete_from_the_shared_pool(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  static const int owner = 0;
  assert_int_equal(az_iot_connection_client__reserve_pubacks(fx->client, &owner, 2), AZ_IOT_OK);
  puback_probe reserved = { 0 };
  assert_int_equal(try_publish_as(fx, &owner, &reserved), AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  az_iot_connection_client__release_pubacks(fx->client, &owner);

  puback_probe probes[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES] = { 0 };
  size_t shared = 0;
  while (try_publish(fx, AZ_IOT_MQTT_QOS_1, &probes[shared]) == AZ_IOT_OK)
  {
    ++shared;
  }
  assert_int_equal(shared, AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES - 1);

  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(reserved.calls, 1);
  assert_int_equal(try_publish(fx, AZ_IOT_MQTT_QOS_1, &probes[0]), AZ_IOT_OK);
}

/* Destroying inside the backoff window is the awkward case: there is no
 * adapter to tear down (it was destroyed when the retry was scheduled) but a
 * deadline is still armed. Nothing must be left pointing at freed memory, and
 * no retry may fire afterwards. */
static void deinit_while_reconnect_is_scheduled(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_null(az_iot_mock_mqtt_adapter_last_client());

  size_t transitions = fx->log.count;
  az_iot_test_connection_client_deinit(fx->client);
  assert_int_equal(fx->log.count, transitions);

  /* Neutralize the fixture teardown's deinit(): already destroyed. */
  memset(&fx->client_storage, 0, sizeof(fx->client_storage));
}

/* deinit() is the one teardown that must stay silent: the application is
 * tearing the client down, so the context a publish callback closes over may
 * already be gone and calling into it would be a use-after-free. */
static void deinit_does_not_complete_pending_pubacks(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = open_to_connected(fx);

  puback_probe probe = { 0 };
  (void)publish_qos1(fx, m, &probe);

  az_iot_test_connection_client_deinit(fx->client);
  assert_int_equal(probe.calls, 0);

  /* Neutralize the fixture teardown's deinit(): already destroyed. */
  memset(&fx->client_storage, 0, sizeof(fx->client_storage));
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    /* what schedules a retry */
    cmocka_unit_test_setup_teardown(
        adapter_error_event_schedules_a_retry, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(lifecycle_is_logged_at_info, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        adapter_error_event_faults_without_a_policy, setup_no_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        keep_alive_drop_is_retried_like_any_disconnect, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        user_close_disconnect_goes_idle_not_reconnecting, setup_two_attempts, teardown),
    /* backoff deadline */
    cmocka_unit_test_setup_teardown(
        retry_waits_for_the_backoff_deadline, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        retry_destroys_the_old_adapter_and_builds_a_new_one, setup_two_attempts, teardown),
    /* attempt accounting */
    cmocka_unit_test_setup_teardown(
        successful_reconnect_resets_the_attempt_counter, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(zero_max_attempts_never_gives_up, setup_infinite, teardown),
    cmocka_unit_test_setup_teardown(
        full_outage_recovers_to_connected, setup_two_attempts, teardown),
    /* persistent subscriptions */
    cmocka_unit_test_setup_teardown(
        persistent_subscription_is_issued_on_connect, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        persistent_subscriptions_are_reissued_after_a_reconnect, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        persistent_subscription_registry_full_is_rejected, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        persistent_subscription_added_while_connected_subscribes_now, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        removing_one_owner_leaves_the_other_owners_filters, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_withdrawn_filter_is_not_restored_on_reconnect, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        removing_while_disconnected_still_clears_the_registry, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        removing_an_unknown_owner_removes_nothing, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(connected_waits_for_the_suback, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_session_filter_faults_terminally, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_session_filter_after_a_server_disconnect_is_ignored,
        setup_two_attempts,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_transient_suback_failure_reconnects, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_subscribe_call_reconnects, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_self_scoped_filter_keeps_the_connection, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_a_subscription_failure_callback_are_refused,
        setup_two_attempts,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_self_scoped_filter_after_a_server_disconnect_is_reported,
        setup_two_attempts,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_local_end_after_a_server_disconnect_keeps_its_detail, setup_no_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_adapter_error_after_a_server_disconnect_keeps_its_detail, setup_no_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_server_disconnect_after_a_local_end_is_reported, setup_no_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_server_disconnect_after_a_coded_refusal_and_a_clean_local_end_is_reported,
        setup_no_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        an_identity_refusal_after_a_local_end_faults, setup_no_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_server_disconnect_after_an_identity_refusal_keeps_the_fault,
        setup_no_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_server_disconnect_after_an_identity_refusal_error_keeps_the_fault,
        setup_no_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        close_while_the_subscription_gate_is_open_ignores_the_closing_session,
        setup_no_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_registered_after_a_server_disconnect_waits_for_the_next_session,
        setup_two_attempts,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_gate_that_is_never_acked_times_out, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_self_scoped_filter_reports_the_wire_code, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_session_filter_reports_the_reason_string, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        connected_waits_for_all_gated_subacks, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_self_scoped_refusal_does_not_release_the_gate, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        withdrawing_a_gated_filter_releases_the_gate, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_late_ack_for_a_withdrawn_filter_is_ignored, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_registered_while_connected_is_correlated, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_immediate_subscribe_registers_nothing, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_dropped_session_clears_the_gate, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_new_session_gives_the_subscribe_a_full_deadline, setup_short_gate_deadline, teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_registered_later_gets_its_own_suback_deadline,
        setup_short_gate_deadline,
        teardown),
    cmocka_unit_test_setup_teardown(
        an_adapter_that_stays_busy_still_times_out, setup_short_gate_deadline, teardown),
    cmocka_unit_test_setup_teardown(
        a_gate_deadline_does_not_fault_a_closing_client, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        a_gate_deadline_expires_on_the_clock, setup_short_gate_deadline, teardown),
    /* QoS-1 acknowledgements */
    cmocka_unit_test_setup_teardown(
        matching_puback_invokes_the_callback, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(unmatched_puback_is_ignored, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        untracked_publish_failure_is_logged, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        full_puback_table_publishes_nothing, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(failed_publish_releases_its_slot, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        reserved_and_shared_pools_do_not_borrow, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        reservations_cannot_exceed_the_table, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(reservation_holders_are_bounded, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        reservation_waits_for_shared_publishes_in_flight, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        reservation_cannot_shrink_below_its_publishes_in_flight, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        an_oversized_reservation_is_refused_not_wrapped, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        released_reservation_in_flight_publishes_complete_from_the_shared_pool,
        setup_two_attempts,
        teardown),
    cmocka_unit_test_setup_teardown(
        pending_pubacks_are_completed_with_an_error_on_disconnect, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        all_pending_pubacks_are_completed_on_disconnect, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        deinit_does_not_complete_pending_pubacks, setup_two_attempts, teardown),
    cmocka_unit_test_setup_teardown(
        deinit_while_reconnect_is_scheduled, setup_two_attempts, teardown),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
