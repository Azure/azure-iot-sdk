// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* Phase 2.4 - ConnectionClient unit tests, driven through the public API and
 * the in-memory mock_mqtt_iface. */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"
#include "azure/iot/az_iot_version.h"

#include "internal/cert_util.h"
#include "internal/connection_client_internal.h"
#include "internal/deadline.h"
#include "internal/mono_time.h"
#include "internal/retry_policy.h"

#include "support/connection_test_harness.h"
#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"

/* ------------------------------------------------------------------------- */
/* fixtures                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct state_record
{
  az_iot_connection_state states[16];
  az_iot_result reasons[16];
  /* event->error, copied; code 0 and "" when absent. */
  int32_t error_codes[16];
  char error_messages[16][AZ_IOT_CONN_ERROR_MESSAGE_MAX + 1];
  size_t count;
} state_record;

static void on_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  az_iot_connection_state state = event->state;
  az_iot_result reason = event->reason;
  state_record* r = (state_record*)user_ctx;
  if (r->count < (sizeof(r->states) / sizeof(r->states[0])))
  {
    r->states[r->count] = state;
    r->reasons[r->count] = reason;
    r->error_codes[r->count] = event->error != NULL ? event->error->code : 0;
    r->error_messages[r->count][0] = '\0';
    if (event->error != NULL && az_span_size(event->error->message) > 0)
    {
      size_t n = (size_t)az_span_size(event->error->message);
      if (n > AZ_IOT_CONN_ERROR_MESSAGE_MAX)
      {
        n = AZ_IOT_CONN_ERROR_MESSAGE_MAX;
      }
      memcpy(r->error_messages[r->count], az_span_ptr(event->error->message), n);
      r->error_messages[r->count][n] = '\0';
    }
    r->count++;
  }
}

typedef struct fixture
{
  az_iot_connection_client client_storage;
  az_iot_connection_client* client;
  state_record rec;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
} fixture;

static uint8_t g_connection_workspace[AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE];
static uint8_t g_mqtt_workspace[AZ_IOT_MOCK_MQTT_WORKSPACE_SIZE];

/** @brief A direct MQTT 3.1.1 client whose MQTT clients @p mqtt_adapter builds. */
static int setup_direct(void** state, const az_iot_mqtt_adapter* mqtt_adapter)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.csr_payload_buffer = az_span_create(fx->csr_buf, sizeof(fx->csr_buf));
  opts.mqtt_adapter = mqtt_adapter;
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, on_state, &fx->rec), AZ_IOT_OK);

  *state = fx;
  return 0;
}

static int setup(void** state)
{
  return setup_direct(state, az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1));
}

static int teardown(void** state)
{
  fixture* fx = (fixture*)*state;
  if (fx)
  {
    az_iot_test_connection_client_deinit(&fx->client_storage);
    free(fx);
  }
  return 0;
}

/* Reconnect backoff too long to elapse during a test, so pumping cannot fire a
 * retry before the test has observed RETRY_PENDING; tests fire it with
 * az_iot_test_make_retry_due_now(). */
#define RETRY_DELAY_MS 60000u

/* Setup variant with reconnect enabled (RETRY_DELAY_MS). No jitter so timing is
 * deterministic; max_attempts 2 so we can drive the give-up branch. */
static int setup_with_reconnect(void** state)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.reconnection_policy.initial_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.max_attempts = 2;
  opts.reconnection_policy.jitter_pct = 0;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, on_state, &fx->rec), AZ_IOT_OK);
  az_iot_connection_client__seed_rng(fx->client, 0xC0FFEEFEEDFACEull);

  *state = fx;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* tests                                                                     */
/* ------------------------------------------------------------------------- */

/* A direct-hub client reports the caller's client_id alongside its host. */
static void get_device_id_returns_the_direct_client_id(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_string_equal(az_iot_connection_client_get_device_id(fx->client), "ut-device");
  assert_string_equal(az_iot_connection_client_get_iothub_address(fx->client), "broker.example");
}

static int setup_with_a_v5_only_adapter(void** state)
{
  return setup_direct(state, az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5));
}

/* The MQTT 3.1.1 session needs a client the MQTT 5 only adapter cannot build. */
static void open_when_the_adapter_lacks_the_mqtt_version_returns_not_supported(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_NOT_SUPPORTED);
  /* The attempt is reported although it failed before anything was sent. */
  assert_int_equal(fx->rec.count, 2);
  assert_int_equal(fx->rec.states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_int_equal(fx->rec.states[1], AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(fx->rec.reasons[1], AZ_IOT_ERR_NOT_SUPPORTED);
}

static void open_invokes_connect_and_transitions_to_connecting(void** state)
{
  fixture* fx = (fixture*)*state;

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  /* Fired twice: IDLE -> SETTING_UP -> CONNECTING. */
  assert_int_equal(fx->rec.count, 2);
  assert_int_equal(fx->rec.states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_int_equal(fx->rec.states[1], AZ_IOT_CONN_STATE_CONNECTING);

  /* The adapter built exactly one client and connect() was issued on it. */
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_int_equal(az_iot_mock_mqtt_client_call_count(m), 1);
  const az_iot_mock_call* c0 = az_iot_mock_mqtt_client_call_at(m, 0);
  assert_int_equal(c0->kind, AZ_IOT_MOCK_CALL_CONNECT);
  assert_string_equal(c0->topic, "broker.example");
}

static void connected_event_transitions_to_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));

  assert_int_equal(az_iot_connection_client_do_work(fx->client, 0), AZ_IOT_OK);

  /* SETTING_UP and CONNECTING (from open), then CONNECTED (from event). */
  assert_int_equal(fx->rec.count, 3);
  assert_int_equal(fx->rec.states[1], AZ_IOT_CONN_STATE_CONNECTING);
  assert_int_equal(fx->rec.states[2], AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(fx->rec.reasons[2], AZ_IOT_OK);
}

static void connack_failure_transitions_to_faulted(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_AUTH));
  assert_int_equal(az_iot_connection_client_do_work(fx->client, 0), AZ_IOT_OK);

  /* SETTING_UP, CONNECTING, then FAULTED with the reason from the CONNACK. */
  assert_int_equal(fx->rec.count, 3);
  assert_int_equal(fx->rec.states[2], AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(fx->rec.reasons[2], AZ_IOT_ERR_AUTH);

  /* Active adapter was torn down (last_client cache cleared by mock_destroy). */
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

static void close_disconnect_returns_to_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(fx->client, 0), AZ_IOT_OK);

  /* Initiate close; expect DISCONNECTING transition + disconnect call. */
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_DISCONNECTING);

  /* Inject DISCONNECTED and pump - should transition to IDLE and tear down adapter. */
  az_iot_mqtt_event evt = { 0 };
  evt.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  evt.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &evt));
  assert_int_equal(az_iot_connection_client_do_work(fx->client, 0), AZ_IOT_OK);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_IDLE);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

static void close_when_idle_is_noop(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(fx->rec.count, 0);
}

static void open_twice_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_ALREADY_INITIALIZED);
}

/* ------------------------------------------------------------------------- */
/* reconnect (Phase 2.2) tests                                               */
/* ------------------------------------------------------------------------- */

static size_t count_states(const state_record* r, az_iot_connection_state s)
{
  size_t n = 0;
  for (size_t i = 0; i < r->count; ++i)
  {
    if (r->states[i] == s)
    {
      ++n;
    }
  }
  return n;
}

static void connack_fail_with_reconnect_schedules_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_AUTH));
  /* First do_work delivers the failed CONNACK; deferred apply schedules a
   * reconnect (state -> RETRY_PENDING) and tears down the active adapter. */
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_null(az_iot_mock_mqtt_adapter_last_client());

  /* After the reconnect delay elapses, the next do_work fires another connect. */
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  /* m2 may legally alias m's old address (the heap reuses freed slots);
   * what matters is that a fresh client exists and CONNECT was issued on it. */
  assert_int_equal(az_iot_mock_mqtt_client_call_count(m2), 1);
  assert_int_equal(az_iot_mock_mqtt_client_call_at(m2, 0)->kind, AZ_IOT_MOCK_CALL_CONNECT);

  /* Now succeed on the retry. */
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);
}

static void max_attempts_exhausted_transitions_to_faulted(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  /* max_attempts == 2 means we tolerate up to 2 reconnect attempts; the
   * third unsuccessful attempt-end transitions us to FAULTED. */
  for (int i = 0; i < 3; ++i)
  {
    az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(m);
    assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_AUTH));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    if (i < 2)
    {
      assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);
      az_iot_test_make_retry_due_now(fx->client);
      (void)az_iot_connection_client_do_work(fx->client, 0);
      assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
    }
  }

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(fx->rec.reasons[fx->rec.count - 1], AZ_IOT_ERR_AUTH);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

static void peer_disconnect_with_reconnect_drives_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);

  /* Peer-initiated drop. */
  az_iot_mqtt_event evt = { 0 };
  evt.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  evt.status = AZ_IOT_ERR_NOT_CONNECTED;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &evt));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
}

static void close_during_reconnecting_goes_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_AUTH));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);

  /* User-initiated close while waiting to reconnect: cancels the schedule. */
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_IDLE);

  /* Subsequent do_work must not start any retries. */
  assert_int_equal(fx->client->reconnect_due_ms, 0);
  size_t before = fx->rec.count;
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.count, before);
  assert_int_equal(
      count_states(&fx->rec, AZ_IOT_CONN_STATE_CONNECTING), 1); /* only the initial open */
}

static void user_close_after_connected_does_not_reconnect(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_DISCONNECTING);

  /* Adapter delivers DISCONNECTED -> we must end up IDLE, NOT RETRY_PENDING. */
  az_iot_mqtt_event evt = { 0 };
  evt.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  evt.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &evt));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(count_states(&fx->rec, AZ_IOT_CONN_STATE_RETRY_PENDING), 0);
}

/* ------------------------------------------------------------------------- */
/* do_work() wait with no MQTT session                                       */
/* ------------------------------------------------------------------------- */

#define SESSIONLESS_WAIT_MS 50u

/** @brief Milliseconds one do_work(@p timeout_ms) takes. */
static uint64_t measure_do_work_ms(az_iot_connection_client* client, uint32_t timeout_ms)
{
  uint64_t const start = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(client, timeout_ms);
  return az_iot_time_mono_ms() - start;
}

/* Never opened: do_work() waits its timeout rather than returning at once. */
static void do_work_when_idle_waits_for_the_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  /* Truncated millisecond clock: up to 1 ms short. */
  assert_true(measure_do_work_ms(fx->client, SESSIONLESS_WAIT_MS) >= SESSIONLESS_WAIT_MS - 1u);
  assert_true(measure_do_work_ms(fx->client, 0) < SESSIONLESS_WAIT_MS);
  assert_int_equal(fx->rec.count, 0);
}

/* FAULTED: no session and no retry, so do_work() waits its timeout. */
static void do_work_when_faulted_waits_for_the_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_connected(
      az_iot_mock_mqtt_adapter_last_client(), AZ_IOT_ERR_AUTH));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);

  assert_true(measure_do_work_ms(fx->client, SESSIONLESS_WAIT_MS) >= SESSIONLESS_WAIT_MS - 1u);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);
}

/* RETRY_PENDING: do_work() waits its timeout when the retry is further away. */
static void do_work_when_retry_pending_waits_for_the_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_connected(
      az_iot_mock_mqtt_adapter_last_client(), AZ_IOT_ERR_AUTH));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);

  size_t const before = fx->rec.count;
  assert_true(measure_do_work_ms(fx->client, SESSIONLESS_WAIT_MS) >= SESSIONLESS_WAIT_MS - 1u);
  assert_int_equal(fx->rec.count, before);
}

/* RETRY_PENDING: the wait ends by the retry, which the next do_work() fires. */
static void do_work_when_retry_pending_waits_until_the_retry_is_due(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_connected(
      az_iot_mock_mqtt_adapter_last_client(), AZ_IOT_ERR_AUTH));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);

  fx->client->reconnect_due_ms = az_iot_time_mono_ms() + SESSIONLESS_WAIT_MS;
  uint64_t const waited_ms = measure_do_work_ms(fx->client, 60000u);
  assert_true(waited_ms >= SESSIONLESS_WAIT_MS / 2u);
  /* Well under the 60 s timeout, with room for a loaded runner. */
  assert_true(waited_ms < 30000u);

  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
}

static void lower_remaining_to_sessionless_wait(
    const az_iot_connection_feature_event* event,
    void* user_ctx)
{
  (void)user_ctx;
  if (event->kind == AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE
      && *event->remaining_ms > SESSIONLESS_WAIT_MS)
  {
    *event->remaining_ms = SESSIONLESS_WAIT_MS;
  }
}

/* IDLE: a NEXT_DEADLINE observer ends the wait by its deadline. */
static void do_work_when_idle_waits_until_a_feature_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client,
          AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE,
          lower_remaining_to_sessionless_wait,
          NULL),
      AZ_IOT_OK);
  uint64_t const waited_ms = measure_do_work_ms(fx->client, 60000u);
  assert_true(waited_ms >= SESSIONLESS_WAIT_MS - 1u);
  assert_true(waited_ms < 30000u);
  az_iot_connection_client__remove_feature_observer(
      fx->client, lower_remaining_to_sessionless_wait, NULL);
}

/* FAULTED: a passed pacing deadline of a wanted provisioning session, which the fault keeps from
 * being used, does not end the wait. */
static void do_work_when_faulted_ignores_a_blocked_provisioning_session_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_connected(
      az_iot_mock_mqtt_adapter_last_client(), AZ_IOT_ERR_AUTH));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);

  fx->client->dps_session_wanted = true;
  fx->client->dps_user_retry._internal.due_ms = 1u;
  assert_true(measure_do_work_ms(fx->client, SESSIONLESS_WAIT_MS) >= SESSIONLESS_WAIT_MS - 1u);
  fx->client->dps_session_wanted = false;
  fx->client->dps_user_retry._internal.due_ms = 0u;
}

/* ------------------------------------------------------------------------- */
/* dispatch + profile (Phase 2.3) integration                                */
/* ------------------------------------------------------------------------- */

typedef struct inbound_record
{
  size_t hits;
  char last_topic[128];
} inbound_record;

static void inbound_record_cb(void* user_ctx, const az_iot_mqtt_message* msg)
{
  inbound_record* r = (inbound_record*)user_ctx;
  r->hits++;
  if (msg && msg->topic)
  {
    size_t n = strlen(msg->topic);
    if (n >= sizeof(r->last_topic))
    {
      n = sizeof(r->last_topic) - 1;
    }
    memcpy(r->last_topic, msg->topic, n);
    r->last_topic[n] = '\0';
  }
}

static void inbound_message_routes_through_dispatch(void** state)
{
  fixture* fx = (fixture*)*state;

  /* The twin response prefix is the MQTTv3 wire contract, stated literally so
   * this test pins the routing rather than mirroring a table. */
  inbound_record twin_rec = { 0 };
  assert_int_equal(
      az_iot_connection_client__register_inbound_handler(
          fx->client, "$iothub/twin/res/", inbound_record_cb, &twin_rec),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_mock_mqtt_client_inject_message(
      m, "$iothub/twin/res/200/?$rid=42", (const uint8_t*)"{}", 2, AZ_IOT_MQTT_QOS_0));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(twin_rec.hits, 1);
  assert_string_equal(twin_rec.last_topic, "$iothub/twin/res/200/?$rid=42");

  /* Unmatched topics drop silently and don't disturb state. */
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m, "some/other/topic", (const uint8_t*)"x", 1, AZ_IOT_MQTT_QOS_0));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(twin_rec.hits, 1);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);
}

/* ------------------------------------------------------------------------- */
/* MQTTv5 presence (birth) handshake                                          */
/* ------------------------------------------------------------------------- */

/* Fixture variant: a direct HUB_MQTT_V5 (MQTTv5, MQTT v5) connection. session_role
 * becomes HUB_MQTT_V5 from opts.connection_profile, so open() drives the birth handshake
 * after CONNACK instead of announcing CONNECTED immediately. */
static int setup_mqtt_v5_ex(
    void** state,
    bool push_desired,
    bool push_reported,
    const az_iot_crypto* crypto)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.twin_push.push_desired = push_desired;
  opts.twin_push.push_reported = push_reported;
  opts.crypto = crypto;
  opts.csr_payload_buffer = az_span_create(fx->csr_buf, sizeof(fx->csr_buf));
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, on_state, &fx->rec), AZ_IOT_OK);

  *state = fx;
  return 0;
}

static int setup_mqtt_v5(void** state) { return setup_mqtt_v5_ex(state, false, false, NULL); }

/* Fixture variant: HUB_MQTT_V5 with both twin push bits configured by the
 * application, to verify the birth advertises what was asked for. */
static int setup_mqtt_v5_twin_push(void** state)
{
  return setup_mqtt_v5_ex(state, true, true, NULL);
}

/** @brief Fake crypto backend whose random_bytes writes 0, 1, 2, ... or fails. */
typedef struct counting_random_crypto
{
  az_iot_crypto base; /**< Must be first: callbacks cast @c self back. */
  size_t calls; /**< random_bytes calls so far. */
  bool fail; /**< random_bytes returns AZ_IOT_ERR_INTERNAL when set. */
} counting_random_crypto;

static az_iot_result unused_sha256_init(const az_iot_crypto* self, az_iot_sha256_ctx* ctx)
{
  (void)self;
  (void)ctx;
  return AZ_IOT_ERR_INTERNAL;
}

static az_iot_result unused_sha256_update(
    const az_iot_crypto* self,
    az_iot_sha256_ctx* ctx,
    const uint8_t* data,
    size_t len)
{
  (void)self;
  (void)ctx;
  (void)data;
  (void)len;
  return AZ_IOT_ERR_INTERNAL;
}

static az_iot_result unused_sha256_final(
    const az_iot_crypto* self,
    az_iot_sha256_ctx* ctx,
    uint8_t out[AZ_IOT_SHA256_SIZE])
{
  (void)self;
  (void)ctx;
  (void)out;
  return AZ_IOT_ERR_INTERNAL;
}

static az_iot_result counting_random_bytes(const az_iot_crypto* self, uint8_t* out, size_t len)
{
  counting_random_crypto* crypto = (counting_random_crypto*)(uintptr_t)self;
  crypto->calls++;
  if (crypto->fail)
  {
    /* Scribble, so a caller that skips the fallback is caught. */
    memset(out, 0xAA, len);
    return AZ_IOT_ERR_INTERNAL;
  }
  for (size_t i = 0; i < len; ++i)
  {
    out[i] = (uint8_t)i;
  }
  return AZ_IOT_OK;
}

static counting_random_crypto g_random_crypto;

/** @brief setup_mqtt_v5() with g_random_crypto as the crypto backend. */
static int setup_mqtt_v5_with_random_crypto(void** state)
{
  g_random_crypto = (counting_random_crypto){
    .base = {
      .version = AZ_IOT_CRYPTO_VERSION,
      .sha256_init = unused_sha256_init,
      .sha256_update = unused_sha256_update,
      .sha256_final = unused_sha256_final,
      .random_bytes = counting_random_bytes,
    },
  };
  return setup_mqtt_v5_ex(state, false, false, &g_random_crypto.base);
}

/* Most recent recorded call of `kind`, or NULL if none. */
static const az_iot_mock_call* last_call_of_kind(
    az_iot_mock_mqtt_client* m,
    az_iot_mock_call_kind kind)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(m, i - 1);
    if (call->kind == kind)
    {
      return call;
    }
  }
  return NULL;
}

/* Drive open -> CONNACK -> dev/presence SUBACK and return the recorded birth
 * PUBLISH. Leaves the client in CONNECTING with presence phase BIRTH. */
static const az_iot_mock_call* drive_to_birth_published(
    fixture* fx,
    bool session_present,
    az_iot_mock_mqtt_client** out_m)
{
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);

  /* CONNACK must NOT announce CONNECTED; it subscribes to dev/presence. */
  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  connack.session_present = session_present;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &connack));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_string_equal(sub->topic, "ih/ut-device/dev/#");

  /* SUBACK -> publish the birth message. */
  az_iot_mqtt_event suback;
  memset(&suback, 0, sizeof(suback));
  suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  suback.status = AZ_IOT_OK;
  suback.packet_id = sub->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &suback));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
  const az_iot_mock_call* birth = last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(birth);
  if (out_m)
  {
    *out_m = m;
  }
  return birth;
}

/* Full happy path: birth is published with the right shape, and CONNECTED is
 * announced only when a matching birth-ack echoes the nonce back. */
static void hub_mqtt_v5_births_then_connects_on_birth_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);

  assert_string_equal(birth->topic, "ih/ut-device/srv/presence");
  assert_int_equal(birth->qos, AZ_IOT_MQTT_QOS_0);
  assert_string_equal(birth->user_type, "birth:1");
  assert_int_equal(birth->correlation_data_len, 16);
  /* proto3 Birth: session_present=false and both push bits default to false,
   * so every field is at its default and the payload is empty. */
  assert_int_equal(birth->payload_len, 0);

  /* Echo the nonce back as a birth-ack -> CONNECTED. nonce + ack_type must
   * outlive the delivering do_work below. */
  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = nonce;
  ack_msg.correlation_data_len = sizeof(nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(fx->rec.reasons[fx->rec.count - 1], AZ_IOT_OK);
}

/* MQTTv5 requires a non-empty CONNECT username (WebhookAuthUserNameMissing
 * otherwise). It must carry the connection nonce as correlationId plus the
 * clientVersion, and the same nonce must be reused as the birth Correlation
 * Data so the service can correlate the CONNECT with the birth. */
static void hub_mqtt_v5_connect_username_carries_correlation_nonce(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);

  /* CONNECT is the first recorded call on the adapter. */
  const az_iot_mock_call* conn = az_iot_mock_mqtt_client_call_at(m, 0);
  assert_non_null(conn);
  assert_int_equal(conn->kind, AZ_IOT_MOCK_CALL_CONNECT);

  /* username = correlationId=<32 hex>&clientVersion=c%2F<version> */
  assert_memory_equal(conn->username, "correlationId=", 14);
  assert_non_null(strstr(conn->username, "&clientVersion=c%2F"));

  /* correlationId must equal the lowercase hex of the birth's 16-byte
   * Correlation Data (same nonce on the CONNECT and the birth). */
  assert_int_equal(birth->correlation_data_len, 16);
  static const char hexd[] = "0123456789abcdef";
  char expect_hex[33];
  for (size_t i = 0; i < 16; ++i)
  {
    expect_hex[i * 2] = hexd[(birth->correlation_data[i] >> 4) & 0x0F];
    expect_hex[i * 2 + 1] = hexd[birth->correlation_data[i] & 0x0F];
  }
  expect_hex[32] = '\0';

  const char* cid = conn->username + strlen("correlationId=");
  assert_memory_equal(cid, expect_hex, 32);
  /* SemVer characters are all URL-unreserved, so the encoded version is the
   * version string itself. */
  assert_string_equal(cid + 32, "&clientVersion=c%2F" AZ_IOT_VERSION_STRING);
}

/* A birth-ack whose correlation data doesn't match our nonce is discarded; the
 * client stays in CONNECTING waiting for the real one. */
static void hub_mqtt_v5_ignores_mismatched_birth_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  (void)drive_to_birth_published(fx, false, &m);

  uint8_t wrong[16];
  memset(wrong, 0xAB, sizeof(wrong));
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = wrong;
  ack_msg.correlation_data_len = sizeof(wrong);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
}

/* On the MQTTv5 path it is the birth-ack, not the CONNACK, that completes
 * the connection. Suppressing only the late CONNACK would therefore leave this
 * route able to announce CONNECTED for an attempt the application has already
 * abandoned: the broker's birth-ack was on the wire before close() reached it
 * and lands in a later process_loop batch. */
static void hub_mqtt_v5_birth_ack_after_close_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);

  /* Capture the nonce before closing: it must outlive the delivering do_work. */
  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));

  /* The application gives up while the birth is still in flight. */
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);

  /* A birth-ack that matches the nonce now arrives anyway. */
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = nonce;
  ack_msg.correlation_data_len = sizeof(nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* CONNECTED must never be announced, at any point in the sequence. */
  for (size_t i = 0; i < fx->rec.count; ++i)
  {
    assert_int_not_equal(fx->rec.states[i], AZ_IOT_CONN_STATE_CONNECTED);
  }
}

/* CONNACK with Session Present = 1 is reflected in the birth payload (proto3
 * field 1). The push bits stay absent at their default. */
static void hub_mqtt_v5_birth_reports_session_present(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, true, &m);

  const uint8_t expect_body[] = { 0x08, 0x01 };
  assert_int_equal(birth->payload_len, sizeof(expect_body));
  assert_memory_equal(birth->payload, expect_body, sizeof(expect_body));
}

/* The birth advertises which twin traffic the application asked for, so the
 * service only dispatches what this client can consume. With both bits set the
 * payload carries proto3 fields 12 and 13. */
static void hub_mqtt_v5_birth_advertises_configured_twin_push(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);

  const uint8_t expect_body[] = { 0x60, 0x01, 0x68, 0x01 };
  assert_int_equal(birth->payload_len, sizeof(expect_body));
  assert_memory_equal(birth->payload, expect_body, sizeof(expect_body));
}

/* Twin push is opt-in: by default the birth requests no desired or reported push. */
static void options_default_leaves_twin_push_off(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = az_iot_connection_client_options_default();
  assert_false(opts.twin_push.push_desired);
  assert_false(opts.twin_push.push_reported);
}

/* The connection nonce must be a well-formed RFC 4122 version 4 UUID: the
 * service treats it as a UUID, and the .NET client produces one via
 * Guid.NewGuid(). */
static void hub_mqtt_v5_connect_nonce_is_uuid_v4(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);

  assert_int_equal(birth->correlation_data_len, 16);
  assert_int_equal(birth->correlation_data[6] & 0xF0, 0x40); /* version 4   */
  assert_int_equal(birth->correlation_data[8] & 0xC0, 0x80); /* variant 10xx */
}

/* The connection nonce comes from the crypto backend's CSPRNG, so it cannot be
 * predicted or repeat after a reboot; only the UUID version and variant bits
 * are stamped over it. */
static void hub_mqtt_v5_connect_nonce_comes_from_crypto_random_bytes(void** state)
{
  fixture* fx = (fixture*)*state;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, NULL);

  assert_int_equal(g_random_crypto.calls, 1);
  assert_int_equal(birth->correlation_data_len, 16);
  for (size_t i = 0; i < 16u; ++i)
  {
    uint8_t expected = (uint8_t)i;
    if (i == 6u)
    {
      expected = (uint8_t)((i & 0x0Fu) | 0x40u);
    }
    else if (i == 8u)
    {
      expected = (uint8_t)((i & 0x3Fu) | 0x80u);
    }
    assert_int_equal(birth->correlation_data[i], expected);
  }

  /* Request correlation ids come from the same source. */
  uint8_t id[AZ_IOT_CORRELATION_UUID_LEN];
  az_iot_connection_client__gen_uuid(fx->client, id);
  assert_int_equal(g_random_crypto.calls, 2);
  assert_memory_equal(id, birth->correlation_data, sizeof(id));
}

/* A backend whose random_bytes fails does not stop the connect: the nonce falls
 * back to the clock-seeded generator and is still a version 4 UUID. */
static void hub_mqtt_v5_connect_nonce_falls_back_when_random_bytes_fails(void** state)
{
  fixture* fx = (fixture*)*state;
  g_random_crypto.fail = true;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, NULL);

  assert_int_equal(g_random_crypto.calls, 1);
  assert_int_equal(birth->correlation_data_len, 16);
  assert_int_equal(birth->correlation_data[6] & 0xF0, 0x40);
  assert_int_equal(birth->correlation_data[8] & 0xC0, 0x80);
  uint8_t scribbled[16];
  memset(scribbled, 0xAA, sizeof(scribbled));
  scribbled[6] = 0x4A;
  assert_memory_not_equal(birth->correlation_data, scribbled, sizeof(scribbled));

  uint8_t next[16];
  az_iot_connection_client__gen_uuid(fx->client, next);
  assert_int_equal(g_random_crypto.calls, 2);
  assert_memory_not_equal(next, birth->correlation_data, sizeof(next));
}

/**
 * @brief Draws empty and partial-block lengths through az_iot_connection_client__random_bytes()
 * from the fallback: each fills exactly its range, overwriting the 0xAA a failed backend leaves.
 */
static void assert_fallback_random_bytes_stay_in_bounds(az_iot_connection_client* client)
{
  static const size_t lengths[] = { 0u, 1u, 7u, 8u, 9u };
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i)
  {
    size_t const len = lengths[i];
    uint8_t guarded[1u + 9u + 1u];
    memset(guarded, 0x5C, sizeof(guarded));
    memset(guarded + 1, 0xAA, len);
    az_iot_connection_client__random_bytes(client, guarded + 1, len);

    assert_int_equal(guarded[0], 0x5C);
    for (size_t b = 1u + len; b < sizeof(guarded); ++b)
    {
      assert_int_equal(guarded[b], 0x5C);
    }
    uint8_t scribbled[9];
    memset(scribbled, 0xAA, sizeof(scribbled));
    /* One byte can be 0xAA by chance; seven or more cannot, in practice. */
    if (len >= 7u)
    {
      assert_memory_not_equal(guarded + 1, scribbled, len);
    }
  }
}

static void random_bytes_without_a_backend_fill_only_the_requested_length(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_fallback_random_bytes_stay_in_bounds(fx->client);
}

static void random_bytes_after_a_backend_failure_fill_only_the_requested_length(void** state)
{
  fixture* fx = (fixture*)*state;
  g_random_crypto.fail = true;
  assert_fallback_random_bytes_stay_in_bounds(fx->client);
  assert_int_equal(g_random_crypto.calls, 5);
}

/* A failed dev/presence SUBACK drained after a server DISCONNECT in the same process_loop belongs
 * to the ending session: the DISCONNECT's transition, code and Reason String stand. */
static void hub_mqtt_v5_suback_failure_after_a_server_disconnect_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();

  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &connack));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  static const char reason[] = "quota exceeded";
  az_iot_mqtt_event disconnect;
  memset(&disconnect, 0, sizeof(disconnect));
  disconnect.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  disconnect.status = az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x97);
  disconnect.protocol_code = 0x97;
  disconnect.reason_string = reason;
  disconnect.reason_string_len = sizeof(reason) - 1;
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &disconnect));
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(m, sub->packet_id, 0x87));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* No policy: the DISCONNECT settles at IDLE; the refusal would have FAULTED it. */
  size_t const last = fx->rec.count - 1u;
  assert_int_equal(fx->rec.states[last], AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(fx->rec.reasons[last], disconnect.status);
  assert_int_equal(fx->rec.error_codes[last], 0x97);
  assert_string_equal(fx->rec.error_messages[last], reason);
}

/* A dev/presence SUBACK that fails (e.g. the broker refused the subscription)
 * must fault the handshake instead of publishing the birth. */
static void hub_mqtt_v5_suback_failure_faults(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();

  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &connack));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  az_iot_mqtt_event suback;
  memset(&suback, 0, sizeof(suback));
  suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  suback.status = AZ_IOT_ERR_MQTT;
  suback.packet_id = sub->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &suback));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* No reconnect policy -> the subscribe failure faults the connection. The
   * adapter is torn down, so don't touch `m` past this point. */
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(fx->rec.reasons[fx->rec.count - 1], AZ_IOT_ERR_MQTT);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

/* A message on dev/presence that echoes our nonce but is NOT a birth-ack (wrong
 * type) is ignored; the handshake keeps waiting (stays CONNECTING). */
static void hub_mqtt_v5_ignores_wrong_type_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);

  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  az_iot_mqtt_user_property wrong_type = { "type", "twin-push:1" };
  az_iot_mqtt_message msg;
  memset(&msg, 0, sizeof(msg));
  msg.topic = "ih/ut-device/dev/presence";
  msg.correlation_data = nonce;
  msg.correlation_data_len = sizeof(nonce);
  msg.user_properties = az_iot_mqtt_user_properties_from_array(&wrong_type, 1);
  az_iot_mqtt_event evt;
  memset(&evt, 0, sizeof(evt));
  evt.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  evt.message = &msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &evt));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
}

/* Inject a presence message echoing the nonce, with `type` set to @p type_value
 * after 20 other User Properties. */
static void inject_presence_type_late(fixture* fx, const char* type_value)
{
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);
  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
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
  msg.topic = "ih/ut-device/dev/presence";
  msg.correlation_data = nonce;
  msg.correlation_data_len = sizeof(nonce);
  msg.user_properties = az_iot_mqtt_user_properties_from_array(props, 21);
  az_iot_mqtt_event evt;
  memset(&evt, 0, sizeof(evt));
  evt.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  evt.message = &msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &evt));
  (void)az_iot_connection_client_do_work(fx->client, 0);
}

/* `type` = "birth-ack", with no schema version, is found after 20 other
 * properties and completes the handshake. */
static void hub_mqtt_v5_birth_ack_type_found_past_other_properties(void** state)
{
  fixture* fx = (fixture*)*state;
  inject_presence_type_late(fx, "birth-ack");
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);
}

/* "birth-acked" only starts with "birth-ack": not a birth-ack. */
static void hub_mqtt_v5_birth_ack_type_is_matched_whole(void** state)
{
  fixture* fx = (fixture*)*state;
  inject_presence_type_late(fx, "birth-acked:1");
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
}

/* MQTTv3 (v3.1.1) connections must NOT run the birth handshake: CONNACK goes
 * straight to CONNECTED and no presence publish happens. */
static void mqtt_v3_connect_skips_birth_handshake(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);
  /* No SUBSCRIBE to a presence topic and no birth PUBLISH were issued. */
  assert_null(last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH));
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_null(sub);
}

/* ------------------------------------------------------------------------- */
/* session options per role                                                  */
/* ------------------------------------------------------------------------- */

static const uint8_t k_will_body[] = { 'g', 'o', 'n', 'e' };

/* Fixture variants that configure a Last Will, so the tests can assert the
 * core forwards it on the hub connect (and never on the DPS one). */
static int setup_mqtt_v3_with_will(void** state)
{
  int rc = setup(state);
  fixture* fx = (fixture*)*state;
  fx->client->opts.lwt.topic = "app/ut-device/gone";
  fx->client->opts.lwt.payload = k_will_body;
  fx->client->opts.lwt.payload_len = sizeof(k_will_body);
  fx->client->opts.lwt.qos = AZ_IOT_MQTT_QOS_1;
  fx->client->opts.lwt.retain = true;
  fx->client->opts.lwt.will_delay_seconds = 30;
  return rc;
}

static int setup_mqtt_v5_with_will(void** state)
{
  int rc = setup_mqtt_v5(state);
  fixture* fx = (fixture*)*state;
  fx->client->opts.lwt.topic = "app/ut-device/gone";
  fx->client->opts.lwt.payload = k_will_body;
  fx->client->opts.lwt.payload_len = sizeof(k_will_body);
  fx->client->opts.lwt.qos = AZ_IOT_MQTT_QOS_1;
  fx->client->opts.lwt.retain = true;
  fx->client->opts.lwt.will_delay_seconds = 30;
  return rc;
}

/* Open and return the CONNECT the core issued. */
static const az_iot_mock_call* connect_options_of_first_attempt(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  const az_iot_mock_call* connect = last_call_of_kind(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(connect);
  return connect;
}

/* MQTTv3 keeps a PERSISTENT session: the hub holds this device's
 * subscriptions and its queued cloud-to-device messages only while the session
 * is not clean, so connecting clean would drop whatever arrived during an
 * outage. */
static void mqtt_v3_connect_asks_to_resume_the_session(void** state)
{
  fixture* fx = (fixture*)*state;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_false(connect->connect.clean_start);
  /* v3.1.1 has no property field to carry either of these. */
  assert_int_equal(connect->connect.session_expiry_seconds, 0);
  assert_int_equal(connect->connect.disconnect_reason_code, 0);
  assert_string_equal(connect->connect.lwt_topic, "");
}

/* MQTTv5 resumes its session and asks for an expiry long enough that there is
 * something left to resume. Both halves matter: a session that expires the
 * instant the connection closes is gone before any reconnect could resume it.
 * This is a transport-efficiency choice -- the presence handshake is what
 * establishes readiness on this generation either way. */
static void hub_mqtt_v5_connect_resumes_the_session_with_an_expiry(void** state)
{
  fixture* fx = (fixture*)*state;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_false(connect->connect.clean_start);
  assert_int_equal(connect->connect.session_expiry_seconds, AZ_IOT_DEFAULT_SESSION_EXPIRY_SECONDS);
  /* No Will configured, so nothing to announce on an orderly close. */
  assert_int_equal(connect->connect.disconnect_reason_code, 0);
  assert_string_equal(connect->connect.lwt_topic, "");
}

/* The caller can override session continuity on a hub session, and asking for a
 * clean one must actually reach the wire. The expiry still rides along: it
 * governs what happens to THIS session once it ends, which is independent of
 * whether the previous one was discarded at CONNECT. */
static void hub_mqtt_v5_honors_a_caller_requested_clean_session(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client->opts.session_continuity = AZ_IOT_SESSION_CONTINUITY_CLEAN;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_true(connect->connect.clean_start);
  assert_int_equal(connect->connect.session_expiry_seconds, AZ_IOT_DEFAULT_SESSION_EXPIRY_SECONDS);
}

/* A caller-supplied expiry wins over the default. */
static void hub_mqtt_v5_honors_a_caller_requested_session_expiry(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client->opts.session_expiry_seconds = 900;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_int_equal(connect->connect.session_expiry_seconds, 900);
  assert_false(connect->connect.clean_start);
}

/* MQTTv3 honours the same override, but Session Expiry is an MQTT 5 property
 * and must never be sent to a v3.1.1 broker even when one was configured. */
static void mqtt_v3_honors_continuity_but_sends_no_expiry_property(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client->opts.session_continuity = AZ_IOT_SESSION_CONTINUITY_CLEAN;
  fx->client->opts.session_expiry_seconds = 900;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_true(connect->connect.clean_start);
  assert_int_equal(connect->connect.session_expiry_seconds, 0);
}

/* A Will configured by the application rides the MQTTv3 CONNECT, but the
 * v5-only parts of it do not: v3.1.1 has no Will Delay Interval and no
 * DISCONNECT reason codes. */
static void a_will_rides_the_mqtt_v3_connect_without_v5_fields(void** state)
{
  fixture* fx = (fixture*)*state;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_string_equal(connect->connect.lwt_topic, "app/ut-device/gone");
  assert_int_equal(connect->connect.lwt_payload_len, sizeof(k_will_body));
  assert_memory_equal(connect->connect.lwt_payload, k_will_body, sizeof(k_will_body));
  assert_int_equal(connect->connect.lwt_qos, AZ_IOT_MQTT_QOS_1);
  assert_true(connect->connect.lwt_retain);
  assert_int_equal(connect->connect.lwt_will_delay_seconds, 0);
  assert_int_equal(connect->connect.session_expiry_seconds, 0);
  assert_int_equal(connect->connect.disconnect_reason_code, 0);
  assert_false(connect->connect.clean_start);
}

/* On MQTTv5 the Will carries its delay, the session is held open long enough
 * for that delay to mean anything, and the close announces the departure
 * instead of discarding the Will. */
static void a_will_rides_the_hub_mqtt_v5_connect_with_delay_and_reason(void** state)
{
  fixture* fx = (fixture*)*state;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_string_equal(connect->connect.lwt_topic, "app/ut-device/gone");
  assert_int_equal(connect->connect.lwt_payload_len, sizeof(k_will_body));
  assert_memory_equal(connect->connect.lwt_payload, k_will_body, sizeof(k_will_body));
  assert_int_equal(connect->connect.lwt_qos, AZ_IOT_MQTT_QOS_1);
  assert_true(connect->connect.lwt_retain);
  assert_int_equal(connect->connect.lwt_will_delay_seconds, 30);
  /* The will delay is shorter than the session expiry, so the expiry is left
   * where the role put it -- MQTT 5 ends the delay at whichever comes first,
   * and the delay is already the earlier of the two. */
  assert_int_equal(connect->connect.session_expiry_seconds, AZ_IOT_DEFAULT_SESSION_EXPIRY_SECONDS);
  assert_int_equal(connect->connect.disconnect_reason_code, 0x04);
  assert_false(connect->connect.clean_start);
}

/* A will delay longer than the session expiry would otherwise be silently
 * truncated, because MQTT 5 ends the delay when the session ends. The expiry is
 * raised to cover it rather than accepting the option and ignoring it. */
static void a_will_delay_past_the_session_expiry_extends_it(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client->opts.session_expiry_seconds = 60;
  fx->client->opts.lwt.will_delay_seconds = 300;
  const az_iot_mock_call* connect = connect_options_of_first_attempt(fx);

  assert_int_equal(connect->connect.lwt_will_delay_seconds, 300);
  assert_int_equal(connect->connect.session_expiry_seconds, 300);
}

/* The session options are a property of the ROLE, not of what the broker
 * answered: a resumed session must not change what the next CONNECT asks for. */
static void hub_mqtt_v5_session_options_do_not_depend_on_session_present(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  (void)drive_to_birth_published(fx, true, &m);

  const az_iot_mock_call* connect = last_call_of_kind(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(connect);
  assert_false(connect->connect.clean_start);
  assert_int_equal(connect->connect.session_expiry_seconds, AZ_IOT_DEFAULT_SESSION_EXPIRY_SECONDS);
}

/* A presence timeout ends the session with one DISCONNECT; report its completion. */
static void complete_planned_disconnect(fixture* fx)
{
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  assert_int_equal(fx->client->state[AZ_IOT_CONN_SCOPE_HUB], AZ_IOT_CONN_STATE_CONNECTING);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
}

/* With no reconnection policy, a birth-ack that never arrives faults the client
 * once the handshake deadline passes. */
static void hub_mqtt_v5_birth_ack_timeout_faults(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();

  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &connack));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);

  /* Force the handshake deadline to expire, then pump: DISCONNECT, then FAULTED
   * with TIMEOUT. */
  az_iot_connection_client__presence_force_timeout(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  complete_planned_disconnect(fx);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(fx->rec.reasons[fx->rec.count - 1], AZ_IOT_ERR_TIMEOUT);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

/* Publish the birth and deliver `payload` as its birth-ack body. */
static void deliver_birth_ack_body(fixture* fx, const uint8_t* payload, size_t payload_len)
{
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);

  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = nonce;
  ack_msg.correlation_data_len = sizeof(nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  ack_msg.payload = payload;
  ack_msg.payload_len = payload_len;
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
  (void)az_iot_connection_client_do_work(fx->client, 0);
}

/* Drive the handshake to CONNECTED with `payload` as the birth-ack body. */
static void drive_to_connected_with_birth_ack(
    fixture* fx,
    const uint8_t* payload,
    size_t payload_len)
{
  deliver_birth_ack_body(fx, payload, payload_len);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);
}

/* A malformed birth-ack is ignored: no CONNECTED, the birth stays unacknowledged. */
static void assert_birth_ack_ignored(fixture* fx, const uint8_t* payload, size_t payload_len)
{
  deliver_birth_ack_body(fx, payload, payload_len);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTING);
  assert_int_equal(fx->client->presence.phase, AZ_IOT_PRESENCE_PHASE_BIRTH);
}

/* The birth-ack carries the authoritative twin versions as of birth admission.
 * The twin client needs them as the if_match anchor for its next reported
 * patch, so they must be decoded and retained, not discarded with the ack. */
static void hub_mqtt_v5_birth_ack_records_twin_versions(void** state)
{
  fixture* fx = (fixture*)*state;
  /* proto3 BirthAck: desired_version(10)=7, reported_version(11)=300. */
  const uint8_t ack_body[] = { 0x50, 0x07, 0x58, 0xAC, 0x02 };
  drive_to_connected_with_birth_ack(fx, ack_body, sizeof(ack_body));

  uint64_t desired = 0, reported = 0;
  assert_int_equal(
      az_iot_connection_client__presence_twin_versions(fx->client, &desired, &reported), AZ_IOT_OK);
  assert_int_equal(desired, 7);
  assert_int_equal(reported, 300);
}

/* proto3 omits default-valued fields, so an empty birth-ack body is legal and
 * means both versions are 0. */
static void hub_mqtt_v5_birth_ack_without_versions_yields_zero(void** state)
{
  fixture* fx = (fixture*)*state;
  drive_to_connected_with_birth_ack(fx, NULL, 0);

  uint64_t desired = 1, reported = 1;
  assert_int_equal(
      az_iot_connection_client__presence_twin_versions(fx->client, &desired, &reported), AZ_IOT_OK);
  assert_int_equal(desired, 0);
  assert_int_equal(reported, 0);
}

/* Fields the SDK does not know (a later schema revision adding per-feature
 * recovery state) must be skipped rather than aborting the decode, so the
 * versions that follow them are still read. */
static void hub_mqtt_v5_birth_ack_skips_unknown_fields(void** state)
{
  fixture* fx = (fixture*)*state;
  const uint8_t ack_body[] = {
    0x12, 0x03, 0x61, 0x62, 0x63, /* f2  length-delimited "abc"  */
    0x50, 0x07, /* f10 desired_version  = 7    */
    0x2D, 0x01, 0x02, 0x03, 0x04, /* f5  32-bit                  */
    0x58, 0xAC, 0x02, /* f11 reported_version = 300  */
    0x41, 0,    0,    0,    0,    0, 0, 0, 0, /* f8  64-bit                  */
  };
  drive_to_connected_with_birth_ack(fx, ack_body, sizeof(ack_body));

  uint64_t desired = 0, reported = 0;
  assert_int_equal(
      az_iot_connection_client__presence_twin_versions(fx->client, &desired, &reported), AZ_IOT_OK);
  assert_int_equal(desired, 7);
  assert_int_equal(reported, 300);
}

/* A twin version is a uint64, and proto3 spends 10 bytes on any value with bit
 * 63 set — the widest legal varint. The 10th byte contributes only bit 63, so
 * the shift bound has to admit shift == 63 and stop after it. Getting that
 * boundary wrong would not fail loudly: the decode would abort mid-message and
 * silently drop every field after the version, leaving the device to patch
 * against a stale if_match. */
static void hub_mqtt_v5_birth_ack_decodes_ten_byte_versions(void** state)
{
  fixture* fx = (fixture*)*state;
  const uint8_t ack_body[] = {
    /* f10 desired_version = UINT64_MAX */
    0x50,
    0xFF,
    0xFF,
    0xFF,
    0xFF,
    0xFF,
    0xFF,
    0xFF,
    0xFF,
    0xFF,
    0x01,
    /* f11 reported_version = 2^63 */
    0x58,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x01,
  };
  drive_to_connected_with_birth_ack(fx, ack_body, sizeof(ack_body));

  uint64_t desired = 0, reported = 0;
  assert_int_equal(
      az_iot_connection_client__presence_twin_versions(fx->client, &desired, &reported), AZ_IOT_OK);
  assert_true(desired == UINT64_MAX);
  assert_true(reported == (uint64_t)1 << 63);
}

/* A known field on the wrong wire type is malformed: the ack is ignored. */
static void hub_mqtt_v5_birth_ack_with_a_mistyped_version_is_ignored(void** state)
{
  const uint8_t ack_body[] = { 0x52, 0x00 }; /* f10 desired_version as length-delimited */
  assert_birth_ack_ignored((fixture*)*state, ack_body, sizeof(ack_body));
}

/* Eleven bytes cannot encode a uint64, so the value is corrupt and everything
 * after it is unparseable: the ack is ignored rather than partly trusted. */
static void hub_mqtt_v5_birth_ack_rejects_over_long_varint(void** state)
{
  fixture* fx = (fixture*)*state;
  const uint8_t ack_body[] = {
    0x50, 0x07, /* f10 desired_version = 7 */
    0x58, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, /* f11, 11-byte varint     */
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01,
  };
  assert_birth_ack_ignored(fx, ack_body, sizeof(ack_body));
}

/* A ten-byte varint whose last byte carries more than bit 63 encodes a value
 * uint64_t cannot hold. The surplus bits shift out, so accepting it would turn
 * a corrupt version into a plausible wrapped one and the device would anchor
 * its next reported patch on it. Stop the decode instead. */
static void hub_mqtt_v5_birth_ack_rejects_tenth_byte_overflow(void** state)
{
  fixture* fx = (fixture*)*state;
  const uint8_t ack_body[] = {
    0x50,
    0x07, /* f10 desired_version = 7 */
    /* f11, 10 bytes but the last carries 0x03: bit 63 plus a bit 64 that does
     * not fit. Shifting drops the surplus and leaves a plausible 2^63, which
     * is exactly the wrapped value that must not be accepted. */
    0x58,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x80,
    0x03,
  };
  assert_birth_ack_ignored(fx, ack_body, sizeof(ack_body));
}

/* A truncated body (varint with the continuation bit set at the end) is malformed: the decode
 * stops without reading past the buffer and the ack is ignored. */
static void hub_mqtt_v5_birth_ack_truncated_payload_is_safe(void** state)
{
  fixture* fx = (fixture*)*state;
  const uint8_t ack_body[] = { 0x50, 0x07, 0x58, 0xAC }; /* f11 varint cut short */
  assert_birth_ack_ignored(fx, ack_body, sizeof(ack_body));
}

/* D2: request_operational_certificate requires a certificate_provider whose
 * vtable exposes get_csr (ABI version >= 2). open() must reject otherwise. */
static void open_rejects_operational_cert_without_csr_provider(void** state)
{
  (void)state;

  az_iot_connection_client_options opts = { 0 };
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  opts.dps.request_operational_certificate = true;
  opts.workspace = g_connection_workspace;
  opts.workspace_size = sizeof(g_connection_workspace);
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  opts.mqtt_limits = az_iot_mock_mqtt_limits;
  opts.mqtt_workspace = g_mqtt_workspace;
  opts.mqtt_workspace_size = sizeof(g_mqtt_workspace);

  /* Case 1: no certificate_provider at all: refused as missing, before the CSR
   * capability is considered. */
  az_iot_connection_client c1;
  assert_int_equal(az_iot_connection_client_init(&c1, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c1), AZ_IOT_ERR_CREDENTIAL_INCOMPLETE);
  az_iot_test_connection_client_deinit(&c1);

  /* Case 2: a v2 provider that does not implement get_csr (all hooks NULL;
   * open() rejects before any hook is invoked). */
  static const az_iot_certificate_provider_vtable no_csr_vtable = {
    .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
  };
  az_iot_certificate_provider prov = { .vtable = &no_csr_vtable };
  opts.certificate_provider = &prov;

  az_iot_connection_client c2;
  assert_int_equal(az_iot_test_connection_client_init(&c2, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c2), AZ_IOT_ERR_NOT_SUPPORTED);
  az_iot_test_connection_client_deinit(&c2);
}

/* ---- DPS CSR issuance flow (increment 3) ---- */

typedef struct fake_csr_provider
{
  az_iot_certificate_provider base;
  int get_csr_calls;
  int store_calls;
  size_t stored_count;
  char stored_leaf[256];
  az_iot_cert_role last_load_role;
  az_iot_result get_csr_rc; /* returned by get_csr() when not AZ_IOT_OK */
  az_iot_result store_rc; /* returned by store_issued_certificate() */
  int release_csr_calls;
  char csr_subject[64];
  const char* csr_override; /* get_csr() returns this CSR when set */
  bool csr_null; /* get_csr() returns AZ_IOT_OK with no CSR */
} fake_csr_provider;

static az_iot_result fake_csr_load(
    az_iot_certificate_provider* s,
    az_iot_cert_role role,
    uint8_t index,
    az_iot_certificate_material* out)
{
  if (index != 0)
  {
    return AZ_IOT_ERR_NOT_FOUND;
  }
  fake_csr_provider* f = (fake_csr_provider*)s;
  f->last_load_role = role;
  memset(out, 0, sizeof(*out));
  out->client_cert_pem = "cert";
  out->client_key_pem = "key";
  return AZ_IOT_OK;
}
static void fake_csr_release(az_iot_certificate_provider* s, az_iot_certificate_material* m)
{
  (void)s;
  (void)m;
}
static void fake_csr_destroy(az_iot_certificate_provider* s) { (void)s; }
static az_iot_result fake_get_csr(
    az_iot_certificate_provider* s,
    const char* cn,
    az_iot_certificate_signing_request* out)
{
  fake_csr_provider* f = (fake_csr_provider*)s;
  f->get_csr_calls++;
  size_t n = cn ? strlen(cn) : 0;
  n = n < sizeof(f->csr_subject) - 1 ? n : sizeof(f->csr_subject) - 1;
  memcpy(f->csr_subject, cn ? cn : "", n);
  f->csr_subject[n] = '\0';
  if (f->get_csr_rc != AZ_IOT_OK)
  {
    return f->get_csr_rc;
  }
  out->csr_base64 = f->csr_null ? NULL : (f->csr_override ? f->csr_override : "TESTCSRBASE64==");
  return AZ_IOT_OK;
}
static void fake_release_csr(
    az_iot_certificate_provider* s,
    az_iot_certificate_signing_request* csr)
{
  ((fake_csr_provider*)s)->release_csr_calls++;
  csr->csr_base64 = NULL;
}
static az_iot_result fake_store(
    az_iot_certificate_provider* s,
    const az_iot_issued_certificate* issued)
{
  fake_csr_provider* f = (fake_csr_provider*)s;
  f->store_calls++;
  f->stored_count = issued->count;
  if (issued->count > 0)
  {
    az_span leaf = issued->certificates[0];
    size_t n = (size_t)az_span_size(leaf);
    if (n >= sizeof(f->stored_leaf))
    {
      n = sizeof(f->stored_leaf) - 1;
    }
    memcpy(f->stored_leaf, az_span_ptr(leaf), n);
    f->stored_leaf[n] = '\0';
  }
  return f->store_rc;
}
static const az_iot_certificate_provider_vtable k_fake_csr_vtable = {
  .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
  .load = fake_csr_load,
  .release = fake_csr_release,
  .deinit = fake_csr_destroy,
  .get_csr = fake_get_csr,
  .release_csr = fake_release_csr,
  .store_issued_certificate = fake_store,
};

static int g_dps_op_cert_count = 0;
static size_t g_dps_op_cert_chain = 0;
static az_iot_result g_dps_op_cert_store_result = AZ_IOT_OK;
static int g_dps_store_calls_at_cb = -1;
static void on_dps_op_cert(
    const az_iot_issued_certificate* issued,
    az_iot_result store_result,
    void* uc)
{
  const fake_csr_provider* prov = (const fake_csr_provider*)uc;
  g_dps_op_cert_count++;
  g_dps_op_cert_chain = issued->count;
  g_dps_op_cert_store_result = store_result;
  g_dps_store_calls_at_cb = prov ? prov->store_calls : -1;
}

/* The ASSIGNED response drive_dps_csr_assignment() injects. */
static const char k_dps_assigned_with_chain[]
    = "{\"operationId\":\"op1\",\"status\":\"assigned\","
      "\"registrationState\":{\"registrationId\":\"ut-device\","
      "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"ut-device\","
      "\"issuedCertificateChain\":[\"TEEF\",\"SU5U\"]}}";

/* Optional state observer drive_dps_csr_assignment() registers before open(). */
static az_iot_connection_state_callback g_dps_drive_observer;
static void* g_dps_drive_observer_ctx;

/* Open a DPS client with CSR enrollment over @p prov, answer its registration
 * with @p assigned, and drive the flow to completion. */
static void drive_dps_csr_assignment(
    az_iot_connection_client* client,
    uint8_t* csr_buf,
    size_t csr_buf_size,
    fake_csr_provider* prov,
    const char* assigned)
{
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = NULL; /* DPS mode */
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  opts.dps.request_operational_certificate = true;
  opts.certificate_provider = &prov->base;
  opts.csr_payload_buffer = az_span_create(csr_buf, (int32_t)csr_buf_size);
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(client, &opts), AZ_IOT_OK);

  g_dps_op_cert_count = 0;
  g_dps_op_cert_chain = 0;
  g_dps_op_cert_store_result = AZ_IOT_OK;
  g_dps_store_calls_at_cb = -1;
  assert_int_equal(
      az_iot_connection_client_set_operational_cert_callback(client, on_dps_op_cert, prov),
      AZ_IOT_OK);
  if (g_dps_drive_observer != NULL)
  {
    assert_int_equal(
        az_iot_connection_client_add_state_observer(
            client, g_dps_drive_observer, g_dps_drive_observer_ctx),
        AZ_IOT_OK);
  }
  assert_int_equal(az_iot_connection_client_open(client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(client, 0);
  az_iot_mqtt_event suback;
  memset(&suback, 0, sizeof(suback));
  suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  suback.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(dps, &suback));
  (void)az_iot_connection_client_do_work(client, 0);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      dps,
      "$dps/registrations/res/200/?$rid=1",
      (const uint8_t*)assigned,
      strlen(assigned),
      AZ_IOT_MQTT_QOS_1));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(client, 0);
  }
}

/* An assignment the client will reject is not adopted, so its issued chain is
 * not stored: the provider keeps the certificate that goes with the assignment
 * the application already holds. */
static void a_rejected_assignment_does_not_store_its_issued_chain(void** state)
{
  (void)state;
  static const char k_unknown_profile_with_chain[]
      = "{\"operationId\":\"op1\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"ut-device\","
        "\"connectionProfile\":\"mqttV9-quantum\","
        "\"issuedCertificateChain\":[\"TEEF\",\"SU5U\"]}}";
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, k_unknown_profile_with_chain);

  assert_int_equal(prov.store_calls, 0);
  assert_int_equal(g_dps_op_cert_count, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  az_iot_test_connection_client_deinit(&client);
}

/* Changes a profile pin while an assignment is pending. */
typedef struct pin_change_ctx
{
  az_iot_connection_client* client;
  bool pin_on_connecting; /* require mqttv5 when DPS first connects */
  bool pin_on_teardown; /* require mqttv5 at DPS DISCONNECTING */
  bool release_on_teardown; /* release the pin at DPS DISCONNECTING */
  az_iot_result pin_result;
  bool done_connecting;
  bool done_teardown;
} pin_change_ctx;

static void change_pin(const az_iot_connection_state_event* event, void* user_ctx)
{
  pin_change_ctx* ctx = (pin_change_ctx*)user_ctx;
  if (event->scope != AZ_IOT_CONN_SCOPE_DPS)
  {
    return;
  }
  if (event->state == AZ_IOT_CONN_STATE_CONNECTING && ctx->pin_on_connecting
      && !ctx->done_connecting)
  {
    ctx->done_connecting = true;
    ctx->pin_result
        = az_iot_connection_client__require_profile(ctx->client, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
  }
  if (event->state == AZ_IOT_CONN_STATE_DISCONNECTING && !ctx->done_teardown)
  {
    ctx->done_teardown = true;
    if (ctx->pin_on_teardown)
    {
      ctx->pin_result = az_iot_connection_client__require_profile(
          ctx->client, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
    }
    if (ctx->release_on_teardown)
    {
      az_iot_connection_client__release_profile(ctx->client);
    }
  }
}

/* Once the chain is stored, the other generation cannot be required before the
 * assignment is adopted, so the stored chain and the adopted assignment match. */
static void a_stored_chain_blocks_the_other_generation_until_adoption(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  pin_change_ctx ctx = { 0 };
  ctx.client = &client;
  ctx.pin_on_teardown = true;
  g_dps_drive_observer = change_pin;
  g_dps_drive_observer_ctx = &ctx;
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, k_dps_assigned_with_chain);
  g_dps_drive_observer = NULL;

  assert_true(ctx.done_teardown);
  assert_int_equal(ctx.pin_result, AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
  assert_int_equal(prov.store_calls, 1);
  assert_string_equal(
      az_iot_connection_client_get_iothub_address(&client), "myhub.azure-devices.net");
  az_iot_test_connection_client_deinit(&client);
}

/* A chain withheld for an assignment that was to be rejected is not adopted
 * even if the pin that caused the rejection is released before adoption. */
static void a_withheld_chain_is_not_adopted_after_the_pin_is_released(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  pin_change_ctx ctx = { 0 };
  ctx.client = &client;
  ctx.pin_on_connecting = true;
  ctx.release_on_teardown = true;
  g_dps_drive_observer = change_pin;
  g_dps_drive_observer_ctx = &ctx;
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, k_dps_assigned_with_chain);
  g_dps_drive_observer = NULL;

  assert_true(ctx.done_connecting);
  assert_int_equal(ctx.pin_result, AZ_IOT_OK);
  assert_true(ctx.done_teardown);
  assert_int_equal(prov.store_calls, 0);
  assert_null(az_iot_connection_client_get_iothub_address(&client));
  assert_int_equal(
      az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  az_iot_test_connection_client_deinit(&client);
}

/* Requires mqttv5 from the operational-certificate callback. */
static void require_v5_from_op_cert(
    const az_iot_issued_certificate* issued,
    az_iot_result store_result,
    void* user_ctx)
{
  (void)issued;
  (void)store_result;
  pin_change_ctx* ctx = (pin_change_ctx*)user_ctx;
  ctx->done_teardown = true;
  ctx->pin_result
      = az_iot_connection_client__require_profile(ctx->client, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
}

/* Installs require_v5_from_op_cert() once DPS starts connecting. */
static void install_op_cert_pin(const az_iot_connection_state_event* event, void* user_ctx)
{
  pin_change_ctx* ctx = (pin_change_ctx*)user_ctx;
  if (event->scope == AZ_IOT_CONN_SCOPE_DPS && event->state == AZ_IOT_CONN_STATE_CONNECTING
      && !ctx->done_connecting)
  {
    ctx->done_connecting = true;
    (void)az_iot_connection_client_set_operational_cert_callback(
        ctx->client, require_v5_from_op_cert, ctx);
  }
}

/* The operational-certificate callback runs after the chain is stored, so it
 * cannot require the other generation either. */
static void the_op_cert_callback_cannot_require_the_other_generation(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  pin_change_ctx ctx = { 0 };
  ctx.client = &client;
  g_dps_drive_observer = install_op_cert_pin;
  g_dps_drive_observer_ctx = &ctx;
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, k_dps_assigned_with_chain);
  g_dps_drive_observer = NULL;

  assert_true(ctx.done_teardown);
  assert_int_equal(ctx.pin_result, AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
  assert_int_equal(prov.store_calls, 1);
  assert_string_equal(
      az_iot_connection_client_get_iothub_address(&client), "myhub.azure-devices.net");
  az_iot_test_connection_client_deinit(&client);
}

/* With CSR enrollment, an assignment without a device id withholds its chain
 * and faults with the validation error, not a profile mismatch. */
static void a_withheld_chain_without_a_device_id_faults_as_invalid(void** state)
{
  (void)state;
  static const char k_no_device_id_with_chain[]
      = "{\"operationId\":\"op1\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"\","
        "\"issuedCertificateChain\":[\"TEEF\",\"SU5U\"]}}";
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  az_iot_test_state_log log = { 0 };
  g_dps_drive_observer = az_iot_test_on_state;
  g_dps_drive_observer_ctx = &log;
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, k_no_device_id_with_chain);
  g_dps_drive_observer = NULL;

  assert_int_equal(prov.store_calls, 0);
  assert_int_equal(az_iot_test_reason_for(&log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_INVALID_ARG);
  assert_null(az_iot_connection_client_get_iothub_address(&client));
  az_iot_test_connection_client_deinit(&client);
}

/* A failed store must not hide the chain from the app: the callback still fires,
 * carrying the provider's error, and the registration fails. */
static void dps_store_failure_still_delivers_the_chain_with_the_error(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  prov.store_rc = AZ_IOT_ERR_INTERNAL;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, k_dps_assigned_with_chain);

  assert_int_equal(prov.store_calls, 1);
  assert_int_equal(g_dps_op_cert_count, 1);
  assert_int_equal((int)g_dps_op_cert_chain, 2);
  assert_int_equal(g_dps_op_cert_store_result, AZ_IOT_ERR_INTERNAL);
  assert_int_equal(
      az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_null(az_iot_connection_client_get_iothub_address(&client));
  az_iot_test_connection_client_deinit(&client);
}

/* get_csr() returning AZ_IOT_OK without a CSR fails the registration, and
 * what it returned is still released. */
static void dps_a_successful_get_csr_without_a_csr_is_released(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  prov.csr_null = true;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  az_iot_connection_client_options opts = { 0 };
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  opts.dps.request_operational_certificate = true;
  opts.device_id = "ut-device";
  opts.certificate_provider = &prov.base;
  opts.csr_payload_buffer = az_span_create(csr_buf, (int32_t)sizeof(csr_buf));
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  az_iot_connection_client client;
  assert_int_equal(az_iot_test_connection_client_init(&client, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&client, 0);
  az_iot_mqtt_event suback;
  memset(&suback, 0, sizeof(suback));
  suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  suback.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(dps, &suback));
  (void)az_iot_connection_client_do_work(&client, 0);

  assert_int_equal(prov.get_csr_calls, 1);
  assert_int_equal(prov.release_csr_calls, 1);
  assert_int_equal(prov.store_calls, 0);
  assert_null(az_iot_connection_client_get_iothub_address(&client));
  az_iot_test_connection_client_deinit(&client);
}

/* A truncated ASSIGNED payload never reaches the provider; the registration
 * fails. */
static void dps_a_truncated_assignment_is_not_stored(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  const char truncated[] = "{\"operationId\":\"op1\",\"status\":\"assigned\","
                           "\"registrationState\":{\"registrationId\":\"ut-device\","
                           "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"ut-device\","
                           "\"issuedCertificateChain\":[\"TEEF\",\"SU5U\"]";
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, truncated);

  assert_int_equal(prov.store_calls, 0);
  assert_int_equal(g_dps_op_cert_count, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_null(az_iot_connection_client_get_iothub_address(&client));
  az_iot_test_connection_client_deinit(&client);
}

/* A rejected payload caches nothing from the assignment: its connection
 * profile must not outlive it into the next registration. */
static void dps_a_rejected_assignment_leaves_the_profile_alone(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  const char trailing[] = "{\"operationId\":\"op1\",\"status\":\"assigned\","
                          "\"registrationState\":{\"registrationId\":\"ut-device\","
                          "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"ut-device\","
                          "\"connectionProfile\":\"mqttV5\","
                          "\"issuedCertificateChain\":[\"TEEF\",\"SU5U\"]}}x";
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, trailing);

  assert_int_equal(prov.store_calls, 0);
  assert_int_equal(client.connection_profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V3);
  assert_null(az_iot_connection_client_get_iothub_address(&client));
  az_iot_test_connection_client_deinit(&client);
}

/* A failed store fails the registration after the profile was read. The
 * failed assignment's profile is not kept, and the next assignment, with no
 * profile, gets the default. */
static void dps_a_failed_store_does_not_leak_its_profile_into_the_next_assignment(void** state)
{
  (void)state;
  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;
  prov.store_rc = AZ_IOT_ERR_INTERNAL;
  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  const char v5[] = "{\"operationId\":\"op1\",\"status\":\"assigned\","
                    "\"registrationState\":{\"registrationId\":\"ut-device\","
                    "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"ut-device\","
                    "\"connectionProfile\":\"mqttV5\","
                    "\"issuedCertificateChain\":[\"TEEF\",\"SU5U\"]}}";
  drive_dps_csr_assignment(&client, csr_buf, sizeof(csr_buf), &prov, v5);
  assert_int_equal(prov.store_calls, 1);
  assert_int_equal(client.connection_profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V3);

  size_t built = az_iot_mock_mqtt_adapter_get_stats().built;
  assert_int_equal(az_iot_connection_client_close(&client), AZ_IOT_OK);
  prov.store_rc = AZ_IOT_OK;
  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps);
  /* A new client for the new session. */
  assert_int_equal(az_iot_mock_mqtt_adapter_get_stats().built, built + 1u);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&client, 0);
  az_iot_mqtt_event suback;
  memset(&suback, 0, sizeof(suback));
  suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  suback.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(dps, &suback));
  (void)az_iot_connection_client_do_work(&client, 0);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      dps,
      "$dps/registrations/res/200/?$rid=1",
      (const uint8_t*)k_dps_assigned_with_chain,
      strlen(k_dps_assigned_with_chain),
      AZ_IOT_MQTT_QOS_1));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(&client, 0);
  }
  assert_int_equal(prov.store_calls, 2);
  assert_int_equal(client.connection_profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V3);
  assert_string_equal(
      az_iot_connection_client_get_iothub_address(&client), "myhub.azure-devices.net");
  az_iot_test_connection_client_deinit(&client);
}

/* DPS enrollment needs a provider that also releases the CSR and stores the
 * issued chain: the client never keeps the chain itself. */
static void open_rejects_operational_cert_without_release_or_store(void** state)
{
  (void)state;
  static const az_iot_certificate_provider_vtable no_store = {
    .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
    .load = fake_csr_load,
    .release = fake_csr_release,
    .deinit = fake_csr_destroy,
    .get_csr = fake_get_csr,
    .release_csr = fake_release_csr,
  };
  static const az_iot_certificate_provider_vtable no_release = {
    .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
    .load = fake_csr_load,
    .release = fake_csr_release,
    .deinit = fake_csr_destroy,
    .get_csr = fake_get_csr,
    .store_issued_certificate = fake_store,
  };
  const az_iot_certificate_provider_vtable* vtables[] = { &no_store, &no_release };
  for (size_t i = 0; i < sizeof(vtables) / sizeof(vtables[0]); ++i)
  {
    fake_csr_provider prov = { 0 };
    prov.base.vtable = vtables[i];
    uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
    az_iot_connection_client_options opts = { 0 };
    opts.device_id = "ut-device";
    opts.dps.id_scope = "0ne00000000";
    opts.dps.registration_id = "ut-device";
    opts.dps.request_operational_certificate = true;
    opts.certificate_provider = &prov.base;
    opts.csr_payload_buffer = az_span_create(csr_buf, sizeof(csr_buf));
    opts.workspace = g_connection_workspace;
    opts.workspace_size = sizeof(g_connection_workspace);
    opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
    az_iot_connection_client client;
    assert_int_equal(az_iot_test_connection_client_init(&client, &opts), AZ_IOT_OK);
    assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_ERR_NOT_SUPPORTED);
    assert_null(az_iot_mock_mqtt_adapter_last_client());
    assert_int_equal(prov.get_csr_calls, 0);
    az_iot_test_connection_client_deinit(&client);
  }
}

static void dps_csr_flow_sends_csr_and_stores_issued_chain(void** state)
{
  (void)state;

  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;

  az_iot_connection_client client;
  uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = NULL; /* DPS mode */
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  opts.dps.request_operational_certificate = true;
  opts.certificate_provider = &prov.base;
  opts.csr_payload_buffer = az_span_create(csr_buf, sizeof(csr_buf));
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&client, &opts), AZ_IOT_OK);

  g_dps_op_cert_count = 0;
  g_dps_op_cert_chain = 0;
  assert_int_equal(
      az_iot_connection_client_set_operational_cert_callback(&client, on_dps_op_cert, &prov),
      AZ_IOT_OK);

  /* open() -> dps_start creates the DPS mock client and connects. */
  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps);
  const az_iot_mock_call* connect = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(connect);
  assert_string_equal(
      connect->username, "0ne00000000/registrations/ut-device/api-version=2026-11-02-preview");

  /* CONNECTED -> subscribe. */
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&client, 0);

  /* SUBSCRIBE_ACK -> register publish carrying the CSR. */
  az_iot_mqtt_event suback;
  memset(&suback, 0, sizeof(suback));
  suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  suback.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(dps, &suback));
  (void)az_iot_connection_client_do_work(&client, 0);

  assert_true(prov.get_csr_calls >= 1);
  bool found_csr_publish = false;
  for (size_t i = 0; i < az_iot_mock_mqtt_client_call_count(dps); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(dps, i);
    if (call->kind == AZ_IOT_MOCK_CALL_PUBLISH && call->payload_len >= 8)
    {
      assert_memory_equal(call->payload, "{\"csr\":\"", 8);
      found_csr_publish = true;
    }
  }
  assert_true(found_csr_publish);

  /* ASSIGNED response carrying a two-cert issued chain. */
  const char* resp = "{\"operationId\":\"op1\",\"status\":\"assigned\","
                     "\"registrationState\":{\"registrationId\":\"ut-device\","
                     "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"ut-device\","
                     "\"issuedCertificateChain\":[\"TEEF\",\"SU5U\"]}}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      dps,
      "$dps/registrations/res/200/?$rid=1",
      (const uint8_t*)resp,
      strlen(resp),
      AZ_IOT_MQTT_QOS_1));

  /* Drive the flow to completion (message -> store -> deferred finalize ->
   * hub connect). Several do_work iterations cover the deferred steps. */
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(&client, 0);
  }

  /* Provider received the PEM-wrapped issued chain. */
  assert_int_equal(prov.store_calls, 1);
  assert_int_equal((int)prov.stored_count, 2);
  /* The stored leaf is the wire base64 DER (providers PEM-wrap when persisting). */
  assert_string_equal(prov.stored_leaf, "TEEF");

  /* Hub connect selected the OPERATIONAL identity. */
  assert_int_equal(prov.last_load_role, AZ_IOT_CRED_OPERATIONAL);

  /* The app operational-cert callback (D4) fired after the store, with its result. */
  assert_int_equal(g_dps_op_cert_count, 1);
  assert_int_equal((int)g_dps_op_cert_chain, 2);
  assert_int_equal(g_dps_store_calls_at_cb, 1);
  assert_int_equal(g_dps_op_cert_store_result, AZ_IOT_OK);

  az_iot_test_connection_client_deinit(&client);
}

/* ---- Runtime Hub-side CSR renewal (increment 4) ---- */

typedef struct csr_test_ctx
{
  int accepted, issued, failed;
  size_t issued_count;
  char issued_leaf[128];
  int32_t service_code;
  uint32_t retry_after_s;
  char credential_error[64];
  char credential_message[256];
  char tracking_id[128];
  az_iot_result last_status;
  az_iot_result store_status;
  int store_calls_at_cb;
} csr_test_ctx;

/* Provider of the renewal fixture (setup_csr): makes CSRs and stores chains. */
static fake_csr_provider g_csr_prov;

static int setup_csr(void** state)
{
  memset(&g_csr_prov, 0, sizeof(g_csr_prov));
  g_csr_prov.base.vtable = &k_fake_csr_vtable;
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.certificate_provider = &g_csr_prov.base;
  opts.csr_payload_buffer = az_span_create(fx->csr_buf, sizeof(fx->csr_buf));
  opts.workspace = g_connection_workspace;
  opts.workspace_size = sizeof(g_connection_workspace);
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, on_state, &fx->rec), AZ_IOT_OK);
  *state = fx;
  return 0;
}

static void ignore_puback(az_iot_result status, void* user_ctx)
{
  (void)status;
  (void)user_ctx;
}

static void copy_csr_string(char* dst, size_t dst_size, const char* src)
{
  assert_non_null(src);
  assert_true(strlen(src) < dst_size);
  memcpy(dst, src, strlen(src) + 1);
}

static void on_csr_evt(const az_iot_csr_event* evt, void* uc)
{
  csr_test_ctx* t = (csr_test_ctx*)uc;
  /* Never NULL, on every event. */
  assert_non_null(evt->credential_error);
  assert_non_null(evt->credential_message);
  assert_non_null(evt->tracking_id);
  switch (evt->kind)
  {
    case AZ_IOT_CSR_ACCEPTED:
      t->accepted++;
      break;
    case AZ_IOT_CSR_ISSUED:
      t->issued++;
      t->store_status = evt->store_status;
      t->store_calls_at_cb = g_csr_prov.store_calls;
      if (evt->issued)
      {
        t->issued_count = evt->issued->count;
        if (evt->issued->count > 0)
        {
          az_span leaf = evt->issued->certificates[0];
          size_t n = (size_t)az_span_size(leaf);
          if (n >= sizeof(t->issued_leaf))
          {
            n = sizeof(t->issued_leaf) - 1;
          }
          memcpy(t->issued_leaf, az_span_ptr(leaf), n);
          t->issued_leaf[n] = '\0';
        }
      }
      break;
    case AZ_IOT_CSR_FAILED:
      t->failed++;
      t->last_status = evt->status;
      t->service_code = evt->service_code;
      t->retry_after_s = evt->retry_after_s;
      copy_csr_string(t->credential_error, sizeof(t->credential_error), evt->credential_error);
      copy_csr_string(
          t->credential_message, sizeof(t->credential_message), evt->credential_message);
      copy_csr_string(t->tracking_id, sizeof(t->tracking_id), evt->tracking_id);
      break;
  }
}

/* Drive the fixture client to CONNECTED and return its mock client. */
static az_iot_mock_mqtt_client* connect_fixture(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  return m;
}

/* ------------------------------------------------------------------------- */
/* open() and close() from callbacks                                          */
/* ------------------------------------------------------------------------- */

typedef struct lifecycle_call_record
{
  az_iot_connection_client* client;
  int calls;
  az_iot_result close_result;
  az_iot_result open_result;
  az_iot_result deinit_result;
} lifecycle_call_record;

/** @brief Calls close(), open() and deinit() from inside a callback and records their results. */
static void call_close_open_and_deinit(lifecycle_call_record* r)
{
  r->calls++;
  r->close_result = az_iot_connection_client_close(r->client);
  r->open_result = az_iot_connection_client_open(r->client);
  r->deinit_result = az_iot_connection_client_deinit(r->client);
}

static void close_open_and_deinit_on_hub_connected(
    const az_iot_connection_state_event* event,
    void* user_ctx)
{
  if (event->scope == AZ_IOT_CONN_SCOPE_HUB && event->state == AZ_IOT_CONN_STATE_CONNECTED)
  {
    call_close_open_and_deinit((lifecycle_call_record*)user_ctx);
  }
}

static void close_open_and_deinit_on_message(void* user_ctx, const az_iot_mqtt_message* msg)
{
  (void)msg;
  call_close_open_and_deinit((lifecycle_call_record*)user_ctx);
}

static void close_open_and_deinit_on_puback(az_iot_result status, void* user_ctx)
{
  (void)status;
  call_close_open_and_deinit((lifecycle_call_record*)user_ctx);
}

static void close_open_and_deinit_on_feature_event(
    const az_iot_connection_feature_event* event,
    void* user_ctx)
{
  (void)event;
  call_close_open_and_deinit((lifecycle_call_record*)user_ctx);
}

/** @brief All three calls were refused, the session is untouched, and close() works once the
 * callback has returned. */
static void assert_refused_from_the_callback(fixture* fx, const lifecycle_call_record* r)
{
  assert_true(r->calls >= 1);
  assert_int_equal(r->close_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(r->open_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(r->deinit_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(fx->client->callback_depth, 0);
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_DISCONNECTING);
}

static void close_open_and_deinit_from_a_state_callback_are_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  lifecycle_call_record r = { fx->client, 0, AZ_IOT_OK, AZ_IOT_OK, AZ_IOT_OK };
  assert_int_equal(
      az_iot_connection_client_add_state_observer(
          fx->client, close_open_and_deinit_on_hub_connected, &r),
      AZ_IOT_OK);
  (void)connect_fixture(fx);
  assert_int_equal(r.calls, 1);
  assert_refused_from_the_callback(fx, &r);
}

static void close_open_and_deinit_from_an_inbound_message_handler_are_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  lifecycle_call_record r = { fx->client, 0, AZ_IOT_OK, AZ_IOT_OK, AZ_IOT_OK };
  assert_int_equal(
      az_iot_connection_client__register_inbound_handler(
          fx->client, "inbound/", close_open_and_deinit_on_message, &r),
      AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m, "inbound/1", (const uint8_t*)"x", 1, AZ_IOT_MQTT_QOS_0));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(r.calls, 1);
  assert_refused_from_the_callback(fx, &r);
}

static void close_open_and_deinit_from_a_puback_callback_are_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  lifecycle_call_record r = { fx->client, 0, AZ_IOT_OK, AZ_IOT_OK, AZ_IOT_OK };
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "telemetry";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  assert_int_equal(
      az_iot_connection_client__publish(
          fx->client, NULL, &msg, close_open_and_deinit_on_puback, &r),
      AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(r.calls, 1);
  assert_refused_from_the_callback(fx, &r);
}

static void close_open_and_deinit_from_a_feature_observer_are_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  lifecycle_call_record r = { fx->client, 0, AZ_IOT_OK, AZ_IOT_OK, AZ_IOT_OK };
  (void)connect_fixture(fx);
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client,
          AZ_IOT_CONNECTION_FEATURE_EVENT_TICK,
          close_open_and_deinit_on_feature_event,
          &r),
      AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_connection_client__remove_feature_observer(
      fx->client, close_open_and_deinit_on_feature_event, &r);
  assert_refused_from_the_callback(fx, &r);
}

/* request_operational_certificate also requires opts.csr_payload_buffer (the SDK
 * declares no payload buffer of its own). open() must reject when it is empty. */
static void open_rejects_operational_cert_without_payload_buffer(void** state)
{
  (void)state;

  fake_csr_provider prov = { 0 };
  prov.base.vtable = &k_fake_csr_vtable;

  az_iot_connection_client client;
  az_iot_connection_client_options opts = { 0 };
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  opts.dps.request_operational_certificate = true;
  opts.certificate_provider = &prov.base;
  /* csr_payload_buffer intentionally left empty (AZ_SPAN_EMPTY). */
  assert_int_equal(az_iot_test_connection_client_init(&client, &opts), AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  az_iot_test_connection_client_deinit(&client);
}

static void send_csr_two_phase_delivers_issued_chain(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-1234", NULL, on_csr_evt, &tc), AZ_IOT_OK);

  /* The request must be published to the issueCertificate topic with an
   * {"id":...,"csr":...} body carrying the connected device id. */
  bool found = false;
  for (size_t i = 0; i < az_iot_mock_mqtt_client_call_count(m); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(m, i);
    if (call->kind == AZ_IOT_MOCK_CALL_PUBLISH
        && strstr(call->topic, "issueCertificate/?$rid=req-1234"))
    {
      char pbuf[512];
      size_t plen = call->payload_len < sizeof(pbuf) - 1 ? call->payload_len : sizeof(pbuf) - 1;
      memcpy(pbuf, call->payload, plen);
      pbuf[plen] = '\0';
      assert_non_null(strstr(pbuf, "\"id\":\"ut-device\""));
      assert_non_null(strstr(pbuf, "\"csr\":\"TESTCSRBASE64==\""));
      found = true;
    }
  }
  assert_true(found);

  /* 202 Accepted. */
  const char* r202 = "{\"correlationId\":\"x\"}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/202/?$rid=req-1234",
      (const uint8_t*)r202,
      strlen(r202),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.accepted, 1);
  assert_int_equal(tc.issued, 0);

  /* 200 Issued with a two-cert chain. */
  const char* r200 = "{\"correlationId\":\"x\",\"certificates\":[\"TEEF\",\"SU5U\"]}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/200/?$rid=req-1234",
      (const uint8_t*)r200,
      strlen(r200),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.issued, 1);
  assert_int_equal((int)tc.issued_count, 2);
  /* The delivered leaf is the wire base64 DER (apps/providers wrap if needed). */
  assert_string_equal(tc.issued_leaf, "TEEF");

  /* The CSR came from the provider (subject = device id) and was released; the
   * chain was stored before the callback. */
  assert_int_equal(g_csr_prov.get_csr_calls, 1);
  assert_string_equal(g_csr_prov.csr_subject, "ut-device");
  assert_int_equal(g_csr_prov.release_csr_calls, 1);
  assert_int_equal(g_csr_prov.store_calls, 1);
  assert_string_equal(g_csr_prov.stored_leaf, "TEEF");
  assert_int_equal(tc.store_calls_at_cb, 1);
  assert_int_equal(tc.store_status, AZ_IOT_OK);
}

static const az_iot_mock_call* last_csr_publish(az_iot_mock_mqtt_client* m);

/* Staying connected comes first: a failed store is reported and the session is
 * kept; the provider keeps serving the previous credential. */
static void send_csr_failed_store_keeps_the_session(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  g_csr_prov.store_rc = AZ_IOT_ERR_INTERNAL;

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-st", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  const char* r200 = "{\"certificates\":[\"TEEF\"]}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/200/?$rid=req-st",
      (const uint8_t*)r200,
      strlen(r200),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.issued, 1);
  assert_int_equal(tc.store_status, AZ_IOT_ERR_INTERNAL);
  assert_int_equal(g_csr_prov.store_calls, 1);
  assert_null(az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_DISCONNECT));
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

/* Without a provider that makes CSRs and stores chains there is no CSR to send:
 * refused before anything is published. */
static void send_csr_without_a_csr_capable_provider_is_not_supported(void** state)
{
  fixture* fx = *state; /* setup(): the test provider only loads */
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, NULL, NULL, on_csr_evt, &tc),
      AZ_IOT_ERR_NOT_SUPPORTED);
  assert_null(last_csr_publish(m));
  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_ERR_NOT_FOUND);
}

/* The provider's get_csr() error is returned as is, and a success without a CSR
 * is released and fails; nothing is published and the renewal slot stays free. */
static void send_csr_returns_the_get_csr_error(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  g_csr_prov.get_csr_rc = AZ_IOT_ERR_BUSY;

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, NULL, NULL, on_csr_evt, &tc), AZ_IOT_ERR_BUSY);
  assert_null(last_csr_publish(m));
  assert_int_equal(g_csr_prov.release_csr_calls, 0);

  /* AZ_IOT_OK without a CSR: released, then reported as an internal error. */
  g_csr_prov.get_csr_rc = AZ_IOT_OK;
  g_csr_prov.csr_null = true;
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, NULL, NULL, on_csr_evt, &tc),
      AZ_IOT_ERR_INTERNAL);
  assert_null(last_csr_publish(m));
  assert_int_equal(g_csr_prov.release_csr_calls, 1);

  g_csr_prov.csr_null = false;
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, NULL, NULL, on_csr_evt, &tc), AZ_IOT_OK);
}

/* A truncated, unbalanced, trailing-text, two-value or empty 200 is a failed
 * renewal: nothing reaches the provider and the session is kept. */
static void a_malformed_credentials_response_is_not_stored(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  static const char* const k_bad[] = {
    "{\"certificates\":[\"TEEF\"",
    "{\"certificates\":[\"TEEF\"]",
    "{\"certificates\":[\"TEEF\"]}x",
    "{\"certificates\":[\"TEEF\"]}{}",
    NULL, /* an empty message */
  };

  csr_test_ctx tc = { 0 };
  for (size_t i = 0; i < sizeof(k_bad) / sizeof(k_bad[0]); ++i)
  {
    assert_int_equal(
        az_iot_connection_client_send_csr(fx->client, "req-bad", NULL, on_csr_evt, &tc), AZ_IOT_OK);
    assert_true(az_iot_mock_mqtt_client_inject_message(
        m,
        "$iothub/credentials/res/200/?$rid=req-bad",
        (const uint8_t*)k_bad[i],
        k_bad[i] ? strlen(k_bad[i]) : 0,
        AZ_IOT_MQTT_QOS_1));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    assert_int_equal(tc.failed, (int)i + 1);
    assert_int_equal(tc.last_status, AZ_IOT_ERR_PROTOCOL);
  }
  assert_int_equal(tc.issued, 0);
  assert_int_equal(g_csr_prov.store_calls, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

static void send_csr_error_reports_service_code(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-err", "*", on_csr_evt, &tc), AZ_IOT_OK);

  const char* err = "{\"errorCode\":409005,\"message\":\"conflict\",\"retryAfter\":5}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/409/?$rid=req-err",
      (const uint8_t*)err,
      strlen(err),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.service_code, 409005);
  assert_int_equal((int)tc.retry_after_s, 5);

  /* An error with no body fails the renewal without a service code. */
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-empty", "*", on_csr_evt, &tc), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m, "$iothub/credentials/res/400/?$rid=req-empty", NULL, 0, AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.failed, 2);
  assert_int_equal(tc.service_code, 0);
  assert_string_equal(tc.credential_error, "");
  assert_string_equal(tc.credential_message, "");
  assert_string_equal(tc.tracking_id, "");
}

static void send_csr_cancel_frees_slot(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };

  /* Nothing in flight: cancel reports NOT_FOUND. */
  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_ERR_NOT_FOUND);

  /* One in flight; a second is rejected BUSY. */
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-a", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-b", NULL, on_csr_evt, &tc),
      AZ_IOT_ERR_BUSY);

  /* Cancel frees the operation and its PUBACK slot without firing a callback;
   * a new send then succeeds, tracked. The cancelled request's late PUBACK,
   * even a rejection, does not touch the new operation. */
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_OK);
  assert_int_equal(tc.accepted + tc.issued + tc.failed, 0);
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-c", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  assert_int_not_equal(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id, pid);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.accepted + tc.issued + tc.failed, 0);
  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_OK);
}

/* A terminal response can beat the request's PUBACK. It ends the operation and
 * frees the slot, so a renewal started from the callback goes out at once. */
typedef struct
{
  az_iot_connection_client* client;
  csr_test_ctx tc;
  az_iot_result resend;
} csr_resend_ctx;

static void on_csr_resend(const az_iot_csr_event* evt, void* uc)
{
  csr_resend_ctx* r = (csr_resend_ctx*)uc;
  on_csr_evt(evt, &r->tc);
  if (evt->kind == AZ_IOT_CSR_FAILED)
  {
    r->resend = az_iot_connection_client_send_csr(r->client, "req-2", NULL, on_csr_evt, &r->tc);
  }
}

static void send_csr_response_before_puback_frees_the_slot(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_resend_ctx r = { .client = fx->client, .resend = AZ_IOT_ERR_INTERNAL };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-1", NULL, on_csr_resend, &r), AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;

  const char* err = "{\"errorCode\":409005}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/409/?$rid=req-1",
      (const uint8_t*)err,
      strlen(err),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(r.tc.failed, 1);
  assert_int_equal(r.resend, AZ_IOT_OK);

  /* The first request's late PUBACK does not touch the second. */
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(r.tc.failed, 1);
  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_OK);
}

/* A renewal that times out before its PUBACK frees its slot, so the next
 * renewal is not blocked waiting for an acknowledgement that may never come. */
static void send_csr_timeout_before_puback_frees_the_slot(void** state)
{
  fixture* fx = *state;
  (void)connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-slow", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  fx->client->csr_op.deadline_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.last_status, AZ_IOT_ERR_TIMEOUT);

  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-next", NULL, on_csr_evt, &tc), AZ_IOT_OK);
}

static void close_open_and_deinit_on_csr_event(const az_iot_csr_event* evt, void* user_ctx)
{
  (void)evt;
  call_close_open_and_deinit((lifecycle_call_record*)user_ctx);
}

/* close(), open() and deinit() from the CSR callback of a timed-out renewal are refused. */
static void close_open_and_deinit_from_a_csr_timeout_callback_are_refused(void** state)
{
  fixture* fx = *state;
  (void)connect_fixture(fx);
  lifecycle_call_record r = { fx->client, 0, AZ_IOT_OK, AZ_IOT_OK, AZ_IOT_OK };
  assert_int_equal(
      az_iot_connection_client_send_csr(
          fx->client, "req-slow", NULL, close_open_and_deinit_on_csr_event, &r),
      AZ_IOT_OK);
  fx->client->csr_op.deadline_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(r.calls, 1);
  assert_refused_from_the_callback(fx, &r);
}

/* A renewal request the broker rejects completes the operation at once, with
 * the PUBACK status, instead of waiting out the response timeout. */
static void send_csr_rejected_puback_fails_the_operation(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-rej", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.last_status, AZ_IOT_ERR_MQTT);
  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_ERR_NOT_FOUND);
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-rej", NULL, on_csr_evt, &tc), AZ_IOT_OK);
}

/* An accepted PUBACK changes nothing: the operation waits for its response. */
static void send_csr_accepted_puback_keeps_the_operation_open(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-ok", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.accepted + tc.issued + tc.failed, 0);
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-2", NULL, on_csr_evt, &tc),
      AZ_IOT_ERR_BUSY);
}

/* A session that ends before the renewal's PUBACK fails it once with NOT_CONNECTED and frees
 * the slot. */
static void send_csr_open_at_session_end_fails_not_connected(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-drop", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.last_status, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_ERR_NOT_FOUND);
}

/* Same after a 202: the issued chain would have come on the session that ended. */
static void send_csr_accepted_at_session_end_fails_not_connected(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-drop", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  const char* r202 = "{}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/202/?$rid=req-drop",
      (const uint8_t*)r202,
      strlen(r202),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.accepted, 1);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.last_status, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(tc.issued, 0);
}

/* close() ends the session, so an open renewal fails with NOT_CONNECTED. */
static void send_csr_open_at_close_fails_not_connected(void** state)
{
  fixture* fx = *state;
  (void)connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-close", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  (void)az_iot_connection_client_close(fx->client);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(az_iot_mock_mqtt_adapter_last_client()));
  for (int i = 0; i < 3 && tc.failed == 0; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.last_status, AZ_IOT_ERR_NOT_CONNECTED);
}

/* deinit() calls no renewal callback: the application is tearing the client down. */
static void send_csr_open_at_deinit_calls_no_callback(void** state)
{
  fixture* fx = *state;
  (void)connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-deinit", NULL, on_csr_evt, &tc),
      AZ_IOT_OK);
  az_iot_connection_client_deinit(fx->client);
  assert_int_equal(tc.accepted + tc.issued + tc.failed, 0);
}

/* opts.csr_response_timeout_ms bounds the wait; 0 and the defaults give
 * AZ_IOT_DEFAULT_CSR_RESPONSE_TIMEOUT_MS. */
static void send_csr_waits_csr_response_timeout_ms(void** state)
{
  fixture* fx = *state;
  assert_int_equal(
      fx->client->opts.csr_response_timeout_ms, AZ_IOT_DEFAULT_CSR_RESPONSE_TIMEOUT_MS);
  assert_int_equal(
      az_iot_connection_client_options_default().csr_response_timeout_ms,
      AZ_IOT_DEFAULT_CSR_RESPONSE_TIMEOUT_MS);

  az_iot_connection_client_options opts = fx->client->opts;
  az_iot_connection_client_deinit(fx->client);
  opts.csr_response_timeout_ms = 5000u;
  opts.limits = (az_iot_connection_client_limits){ 0 };
  assert_int_equal(az_iot_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  (void)connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  uint64_t const before = az_iot_time_mono_ms();
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-short", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  uint64_t const after = az_iot_time_mono_ms();
  assert_true(fx->client->csr_op.deadline_ms >= before + 5000u);
  assert_true(fx->client->csr_op.deadline_ms <= after + 5000u);

  /* A long do_work() wait ends by the renewal's deadline. */
  (void)az_iot_connection_client_do_work(fx->client, 60000u);
  uint32_t const waited = az_iot_mock_mqtt_client_last_of(
                              az_iot_mock_mqtt_adapter_last_client(), AZ_IOT_MOCK_CALL_PROCESS_LOOP)
                              ->timeout_ms;
  assert_true(waited <= 5000u && waited >= 4000u);

  /* A 202 restarts the wait with the configured value, and the renewal stays open. */
  fx->client->csr_op.deadline_ms = az_iot_time_mono_ms() + 100u;
  const char* r202 = "{}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      az_iot_mock_mqtt_adapter_last_client(),
      "$iothub/credentials/res/202/?$rid=req-short",
      (const uint8_t*)r202,
      strlen(r202),
      AZ_IOT_MQTT_QOS_1));
  uint64_t const before_202 = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(fx->client, 0);
  uint64_t const after_202 = az_iot_time_mono_ms();
  assert_int_equal(tc.accepted, 1);
  assert_int_equal(tc.failed, 0);
  assert_true(fx->client->csr_op.in_use);
  assert_true(fx->client->csr_op.deadline_ms >= before_202 + 5000u);
  assert_true(fx->client->csr_op.deadline_ms <= after_202 + 5000u);
}

/* The renewal's slot is reserved at init, so shared publishes filling the
 * table cannot push a renewal out of tracking. */
static void send_csr_is_tracked_when_the_shared_pool_is_full(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  az_iot_mqtt_message filler = { 0 };
  filler.topic = "filler";
  filler.qos = AZ_IOT_MQTT_QOS_1;
  size_t shared = 0;
  while (az_iot_connection_client__publish(fx->client, NULL, &filler, ignore_puback, NULL)
         == AZ_IOT_OK)
  {
    ++shared;
  }
  assert_int_equal(shared, AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES - 1);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-full", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.failed, 1);
}

typedef struct tick_counter
{
  int calls;
  az_iot_connection_client* client;
  struct tick_counter* also_remove;
} tick_counter;

static void count_tick(const az_iot_connection_feature_event* event, void* user_ctx)
{
  assert_int_equal(event->kind, AZ_IOT_CONNECTION_FEATURE_EVENT_TICK);
  assert_null(event->state);
  tick_counter* counter = (tick_counter*)user_ctx;
  ++counter->calls;
  if (counter->client != NULL)
  {
    az_iot_connection_client__remove_feature_observer(counter->client, count_tick, counter);
    if (counter->also_remove != NULL)
    {
      az_iot_connection_client__remove_feature_observer(
          counter->client, count_tick, counter->also_remove);
    }
  }
}

/** @brief Adds @p counter as a TICK observer. */
static az_iot_result add_tick(az_iot_connection_client* client, tick_counter* counter)
{
  return az_iot_connection_client__add_feature_observer(
      client, AZ_IOT_CONNECTION_FEATURE_EVENT_TICK, count_tick, counter);
}

/* Each observer runs once per do_work(), whether or not a session is open. */
static void tick_observers_run_once_per_do_work(void** state)
{
  fixture* fx = *state;
  tick_counter a = { 0 };
  tick_counter b = { 0 };
  assert_int_equal(add_tick(fx->client, &a), AZ_IOT_OK);
  assert_int_equal(add_tick(fx->client, &b), AZ_IOT_OK);

  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(a.calls, 1);
  assert_int_equal(b.calls, 1);

  (void)connect_fixture(fx);
  int before = a.calls;
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(a.calls, before + 1);
  assert_int_equal(b.calls, before + 1);

  az_iot_connection_client__remove_feature_observer(fx->client, count_tick, &a);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(a.calls, before + 1);
  assert_int_equal(b.calls, before + 2);
}

/* An observer may withdraw itself and a later one from its callback. */
static void a_tick_observer_may_withdraw_observers(void** state)
{
  fixture* fx = *state;
  tick_counter later = { 0 };
  tick_counter first = { 0, fx->client, &later };
  assert_int_equal(add_tick(fx->client, &first), AZ_IOT_OK);
  assert_int_equal(add_tick(fx->client, &later), AZ_IOT_OK);

  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(first.calls, 1);
  assert_int_equal(later.calls, 0);
}

/* NULL arguments and no events are refused; a full table refuses until an entry is withdrawn;
 * adding the same pair again replaces its events instead of taking an entry. */
static void feature_observer_registration_is_bounded(void** state)
{
  fixture* fx = *state;
  tick_counter counters[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS + 1] = { 0 };
  assert_int_equal(add_tick(NULL, &counters[0]), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client, AZ_IOT_CONNECTION_FEATURE_EVENT_TICK, NULL, &counters[0]),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(fx->client, 0u, count_tick, &counters[0]),
      AZ_IOT_ERR_INVALID_ARG);
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS; ++i)
  {
    assert_int_equal(add_tick(fx->client, &counters[i]), AZ_IOT_OK);
  }
  assert_int_equal(add_tick(fx->client, &counters[0]), AZ_IOT_OK);
  tick_counter* extra = &counters[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS];
  assert_int_equal(add_tick(fx->client, extra), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  az_iot_connection_client__remove_feature_observer(fx->client, count_tick, &counters[0]);
  assert_int_equal(add_tick(fx->client, extra), AZ_IOT_OK);
  assert_true(az_iot_connection_client__has_feature_observer(fx->client, count_tick, extra));
  az_iot_connection_client__remove_feature_observer(NULL, count_tick, extra);
  assert_false(az_iot_connection_client__has_feature_observer(NULL, count_tick, extra));
}

typedef struct feature_event_log
{
  int state;
  int session_end;
  az_iot_connection_session_end_reason session_end_reason;
  int publish_completed;
  int tick;
  int next_deadline;
} feature_event_log;

static void log_feature_event(const az_iot_connection_feature_event* event, void* user_ctx)
{
  feature_event_log* log = (feature_event_log*)user_ctx;
  switch (event->kind)
  {
    case AZ_IOT_CONNECTION_FEATURE_EVENT_STATE:
      assert_non_null(event->state);
      ++log->state;
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END:
      assert_null(event->state);
      ++log->session_end;
      log->session_end_reason = event->session_end_reason;
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_PUBLISH_COMPLETED:
      assert_null(event->state);
      ++log->publish_completed;
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_TICK:
      assert_null(event->remaining_ms);
      ++log->tick;
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED:
      fail_msg("unexpected IDENTITY_CHANGED");
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE:
      assert_non_null(event->remaining_ms);
      ++log->next_deadline;
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_UNSETTLED_QUERY:
      assert_non_null(event->unsettled);
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_TWIN_VERSIONS_QUERY:
      assert_non_null(event->twin_versions);
      break;
  }
}

/* An observer gets only the kinds it asked for; re-adding the pair replaces them. */
static void a_feature_observer_gets_only_its_events(void** state)
{
  fixture* fx = *state;
  feature_event_log log = { 0 };
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client,
          AZ_IOT_CONNECTION_FEATURE_EVENT_STATE | AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END
              | AZ_IOT_CONNECTION_FEATURE_EVENT_PUBLISH_COMPLETED,
          log_feature_event,
          &log),
      AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  assert_true(log.state > 0);

  az_iot_mqtt_message msg = { 0 };
  msg.topic = "t";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  assert_int_equal(
      az_iot_connection_client__publish(fx->client, NULL, &msg, ignore_puback, NULL), AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(log.publish_completed, 1);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(log.session_end, 1);
  assert_int_equal(log.session_end_reason, AZ_IOT_CONNECTION_SESSION_END_LOST);
  assert_int_equal(log.tick, 0);

  /* Now TICK only. */
  int const states = log.state;
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client, AZ_IOT_CONNECTION_FEATURE_EVENT_TICK, log_feature_event, &log),
      AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(log.tick, 1);
  assert_int_equal(log.state, states);
  assert_int_equal(log.next_deadline, 0);
  az_iot_connection_client__remove_feature_observer(fx->client, log_feature_event, &log);
}

/* A session ended by close() is reported as planned. */
static void a_session_closed_by_the_application_ends_as_planned(void** state)
{
  fixture* fx = *state;
  feature_event_log log = { 0 };
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client, AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END, log_feature_event, &log),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(log.session_end, 1);
  assert_int_equal(log.session_end_reason, AZ_IOT_CONNECTION_SESSION_END_PLANNED);
  az_iot_connection_client__remove_feature_observer(fx->client, log_feature_event, &log);
}

static void lower_remaining_to_1234(const az_iot_connection_feature_event* event, void* user_ctx)
{
  (void)user_ctx;
  if (event->kind == AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE && *event->remaining_ms > 1234u)
  {
    *event->remaining_ms = 1234u;
  }
}

/* A NEXT_DEADLINE observer bounds the adapter wait of each do_work(). */
static void a_next_deadline_observer_bounds_the_wait(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client, AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE, lower_remaining_to_1234, NULL),
      AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(fx->client, UINT32_MAX);
  assert_int_equal(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms, 1234u);
  az_iot_connection_client__remove_feature_observer(fx->client, lower_remaining_to_1234, NULL);
}

static void count_publish_result(const az_iot_publish_result* result, void* user_ctx)
{
  (void)result;
  ++*(int*)user_ctx;
}

/* A tracked publish gets a handle; QoS 0 and a refused publish do not. */
static void a_tracked_publish_has_a_handle(void** state)
{
  fixture* fx = *state;
  (void)connect_fixture(fx);
  int completions = 0;
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "t";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  az_iot_publish_handle handle = { 0 };
  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, &msg, count_publish_result, &completions, &handle),
      AZ_IOT_OK);
  assert_int_not_equal(handle.id, 0);
  assert_true(handle.slot < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES);

  msg.qos = AZ_IOT_MQTT_QOS_0;
  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, &msg, count_publish_result, &completions, &handle),
      AZ_IOT_OK);
  assert_int_equal(handle.id, 0);

  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, NULL, count_publish_result, &completions, &handle),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(handle.id, 0);
}

/* A forgotten publish frees its slot and its late PUBACK calls nothing. */
static void a_forgotten_publish_is_not_completed(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  int completions = 0;
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "t";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  az_iot_publish_handle handle = { 0 };
  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, &msg, count_publish_result, &completions, &handle),
      AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;

  az_iot_connection_client__forget_publish(fx->client, handle);
  assert_false(fx->client->pending_pubacks[handle.slot].in_use);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(completions, 0);
}

/* A handle is stale once its publish completes: forgetting it leaves the
 * publish that reused the slot alone. */
static void a_stale_handle_does_not_forget_a_reused_slot(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  int first = 0;
  int second = 0;
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "t";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  az_iot_publish_handle stale = { 0 };
  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, &msg, count_publish_result, &first, &stale),
      AZ_IOT_OK);
  uint16_t pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(first, 1);

  az_iot_publish_handle current = { 0 };
  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, &msg, count_publish_result, &second, &current),
      AZ_IOT_OK);
  assert_int_equal(current.slot, stale.slot);
  assert_int_not_equal(current.id, stale.id);
  pid = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;

  az_iot_connection_client__forget_publish(fx->client, stale);
  assert_true(az_iot_mock_mqtt_client_inject_puback(m, pid, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(second, 1);
  assert_int_equal(first, 1);

  /* Out-of-range and empty handles are ignored. */
  az_iot_publish_handle bogus = { AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES, 1u };
  az_iot_connection_client__forget_publish(fx->client, bogus);
  az_iot_connection_client__forget_publish(NULL, current);
}

/* The 64-bit publish id wraps to 1, never to 0 (no tracked publish). */
static void the_publish_id_skips_zero_when_it_wraps(void** state)
{
  fixture* fx = *state;
  (void)connect_fixture(fx);
  int completions = 0;
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "t";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  fx->client->next_publish_id = UINT64_MAX;
  az_iot_publish_handle last = { 0 };
  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, &msg, count_publish_result, &completions, &last),
      AZ_IOT_OK);
  assert_true(last.id == UINT64_MAX);
  az_iot_publish_handle wrapped = { 0 };
  assert_int_equal(
      az_iot_connection_client__publish_with_result(
          fx->client, NULL, &msg, count_publish_result, &completions, &wrapped),
      AZ_IOT_OK);
  assert_true(wrapped.id == 1u);
}

/* MQTTv5 requires MQTT v5. With an adapter that only builds v3.1.1 clients there
 * is no client that can speak the protocol, and open() must say so rather than
 * silently downgrading to an MQTTv3 session. */
static void hub_mqtt_v5_without_v5_clients_is_not_supported(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_NOT_SUPPORTED);
  az_iot_test_connection_client_deinit(&c);
}

/* If the birth PUBLISH itself cannot be handed to the adapter the handshake
 * can never complete, so the attempt must end rather than sit in CONNECTING
 * waiting for an ack that was never solicited. */
/* A presence SUBSCRIBE or birth PUBLISH the adapter refuses synchronously
 * comes with no adapter event, so the failure carries the step as LOCAL
 * detail. */
static void hub_mqtt_v5_refused_presence_calls_report_the_step(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_test_state_log log = { 0 };
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &log),
      AZ_IOT_OK);

  const char* k_step[] = { "presence subscribe() failed", "presence birth publish() failed" };
  for (size_t k = 0; k < 2; ++k)
  {
    log.count = 0;
    assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
    az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(m);
    if (k == 0)
    {
      az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
    }
    assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    if (k == 1)
    {
      const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
      assert_non_null(sub);
      az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
      assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
      (void)az_iot_connection_client_do_work(fx->client, 0);
    }
    (void)az_iot_connection_client_do_work(fx->client, 0);

    size_t i = log.count - 1u;
    assert_int_equal(log.states[i], AZ_IOT_CONN_STATE_FAULTED);
    assert_int_equal(log.reasons[i], AZ_IOT_ERR_MQTT);
    assert_true(log.error_present[i]);
    assert_int_equal(log.error_sources[i], AZ_IOT_CONN_ERR_SRC_LOCAL);
    assert_int_equal(log.error_codes[i], (int32_t)AZ_IOT_ERR_MQTT);
    assert_string_equal(log.error_message[i], k_step[k]);
    assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  }
  assert_int_equal(
      az_iot_connection_client_remove_state_observer(fx->client, az_iot_test_on_state, &log),
      AZ_IOT_OK);
}

static void hub_mqtt_v5_birth_publish_failure_faults(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);
}

/* Presence traffic that arrives before the subscription is confirmed cannot be
 * an ack for a birth we have not published yet. Accepting it would announce
 * CONNECTED without ever completing the handshake. */
static void hub_mqtt_v5_birth_ack_before_suback_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* No birth has been published, so no nonce exists to match. */
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m, "ih/ut-device/dev/presence", (const uint8_t*)"", 0, AZ_IOT_MQTT_QOS_0));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTING);
  assert_false(az_iot_connection_client__is_connected(fx->client));
}

/* Fixture variant: HUB_MQTT_V5 with a reconnection policy, so a stalled handshake
 * retries instead of faulting. */
static int setup_mqtt_v5_with_reconnect(void** state)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.reconnection_policy.initial_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.max_attempts = 3;
  opts.reconnection_policy.jitter_pct = 0;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, on_state, &fx->rec), AZ_IOT_OK);
  az_iot_connection_client__seed_rng(fx->client, 0xC0FFEEFEEDFACEull);

  *state = fx;
  return 0;
}

/* The nonce identifies one connection attempt. If a retry reused it, a
 * birth-ack left over from the abandoned attempt would satisfy the new
 * handshake and the client would announce CONNECTED on a session the service
 * never acknowledged. */
static void hub_mqtt_v5_birth_timeout_retries_with_a_new_nonce(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* first_birth = drive_to_birth_published(fx, false, &m);

  uint8_t first_nonce[64];
  size_t first_len = first_birth->correlation_data_len;
  assert_true(first_len > 0);
  memcpy(first_nonce, first_birth->correlation_data, first_len);

  /* Abandon the handshake; the policy turns it into a retry. */
  az_iot_connection_client__presence_force_timeout(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  complete_planned_disconnect(fx);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* m2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub2 = last_call_of_kind(m2, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub2);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m2, sub2->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* second_birth = last_call_of_kind(m2, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(second_birth);
  assert_int_equal(second_birth->correlation_data_len, first_len);
  assert_memory_not_equal(second_birth->correlation_data, first_nonce, first_len);
}

/* Deliver a birth-ack echoing the 16-byte `nonce` and pump it (the mock keeps
 * a pointer to the message, so it must be processed before this returns). */
static void deliver_birth_ack(fixture* fx, az_iot_mock_mqtt_client* m, const uint8_t* nonce)
{
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = nonce;
  ack_msg.correlation_data_len = 16u;
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
  (void)az_iot_connection_client_do_work(fx->client, 0);
}

/* Defensive-timeout random source returning a fixed value. */
static uint64_t fixed_random_source(void* context) { return *(const uint64_t*)context; }

static const uint64_t k_fixed_jitter = 12345u;

/* CONNACK + presence SUBACK on `m`; returns the birth PUBLISH. */
static const az_iot_mock_call* connack_and_suback(fixture* fx, az_iot_mock_mqtt_client* m)
{
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* birth = last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(birth);
  assert_int_equal(fx->client->presence.phase, AZ_IOT_PRESENCE_PHASE_BIRTH);
  return birth;
}

/* The armed birth-ack deadline is `expected_ms` from now (to within the time
 * the test itself took). */
static void assert_birth_ack_timeout(fixture* fx, uint32_t expected_ms)
{
  uint64_t now = az_iot_time_mono_ms();
  assert_int_equal(fx->client->presence.birth_ack_timeout_ms, expected_ms);
  uint64_t remaining = az_iot_deadline__remaining_ms(&fx->client->presence.deadline, now);
  assert_true(remaining <= expected_ms);
  assert_true(remaining + 1000u >= expected_ms);
}

/* Expire the pending presence step: the session is ended with a DISCONNECT and
 * a retry scheduled. */
static void expire_presence_step(fixture* fx)
{
  fx->rec.count = 0;
  az_iot_connection_client__presence_force_timeout(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  complete_planned_disconnect(fx);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(fx->rec.reasons[fx->rec.count - 1], AZ_IOT_ERR_TIMEOUT);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

/* Let the retry backoff pass and return the new session's mock client. */
static az_iot_mock_mqtt_client* reconnect(fixture* fx)
{
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  return m;
}

/* Each missed birth-ack disconnects, reconnects and escalates the next birth's
 * timeout: 5, 6, 8, then 10 min bases, plus the jitter. */
static void hub_mqtt_v5_birth_ack_timeout_escalates_per_attempt(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t jitter = k_fixed_jitter;
  az_iot_connection_client__set_defensive_timeout_random_source(
      fx->client, fixed_random_source, &jitter);

  (void)drive_to_birth_published(fx, false, NULL);
  assert_birth_ack_timeout(fx, 300000u + (uint32_t)k_fixed_jitter);

  const uint32_t next_base_ms[] = { 360000u, 480000u, 600000u, 600000u };
  for (size_t i = 0; i < sizeof(next_base_ms) / sizeof(next_base_ms[0]); ++i)
  {
    expire_presence_step(fx);
    assert_int_equal(fx->client->presence.consecutive_birth_ack_timeouts, i + 1u);
    (void)connack_and_suback(fx, reconnect(fx));
    assert_birth_ack_timeout(fx, next_base_ms[i] + (uint32_t)k_fixed_jitter);
  }
}

/* The jitter spans [0, 5 min]: the extremes of the source give the extremes of
 * the range. */
static void hub_mqtt_v5_birth_ack_timeout_jitter_spans_five_minutes(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t value = 0;
  az_iot_connection_client__set_defensive_timeout_random_source(
      fx->client, fixed_random_source, &value);
  assert_int_equal(az_iot_connection_client__defensive_timeout_ms(fx->client, 1), 300000u);
  value = 300000u;
  assert_int_equal(az_iot_connection_client__defensive_timeout_ms(fx->client, 1), 600000u);
  assert_int_equal(az_iot_connection_client__defensive_timeout_ms(fx->client, 4), 900000u);

  /* The default source stays in range and does vary. */
  az_iot_connection_client__set_defensive_timeout_random_source(fx->client, NULL, NULL);
  az_iot_connection_client__seed_rng(fx->client, 0x1234567u);
  const uint32_t base_ms[] = { 300000u, 360000u, 480000u, 600000u, 600000u };
  for (uint32_t attempt = 1; attempt <= 5u; ++attempt)
  {
    uint32_t first = az_iot_connection_client__defensive_timeout_ms(fx->client, attempt);
    bool varied = false;
    for (int i = 0; i < 64; ++i)
    {
      uint32_t t = az_iot_connection_client__defensive_timeout_ms(fx->client, attempt);
      assert_true(t >= base_ms[attempt - 1u]);
      assert_true(t <= base_ms[attempt - 1u] + 300000u);
      varied = varied || t != first;
    }
    assert_true(varied);
  }
}

/* A birth-ack that arrives in time starts the schedule over for the next
 * connection. */
static void hub_mqtt_v5_birth_ack_in_time_resets_the_schedule(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t jitter = k_fixed_jitter;
  az_iot_connection_client__set_defensive_timeout_random_source(
      fx->client, fixed_random_source, &jitter);

  (void)drive_to_birth_published(fx, false, NULL);
  expire_presence_step(fx);
  az_iot_mock_mqtt_client* m = reconnect(fx);
  const az_iot_mock_call* birth = connack_and_suback(fx, m);
  assert_birth_ack_timeout(fx, 360000u + (uint32_t)k_fixed_jitter);

  uint8_t nonce[16];
  assert_int_equal(birth->correlation_data_len, sizeof(nonce));
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  deliver_birth_ack(fx, m, nonce);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(fx->client->presence.consecutive_birth_ack_timeouts, 0);

  /* The link drops; the next birth is attempt 1 again. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)connack_and_suback(fx, reconnect(fx));
  assert_birth_ack_timeout(fx, 300000u + (uint32_t)k_fixed_jitter);
}

/* max_unconfirmed_delivery_timeout_ms: options_default() sets the default, init() resolves 0 to
 * it and keeps a set value. */
static void max_unconfirmed_delivery_timeout_defaults_and_resolves_zero(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client_options_default().max_unconfirmed_delivery_timeout_ms,
      AZ_IOT_DEFAULT_MAX_UNCONFIRMED_DELIVERY_TIMEOUT_MS);
  /* The fixture initialized with 0. */
  assert_int_equal(
      fx->client->opts.max_unconfirmed_delivery_timeout_ms,
      AZ_IOT_DEFAULT_MAX_UNCONFIRMED_DELIVERY_TIMEOUT_MS);

  az_iot_test_connection_client_deinit(&fx->client_storage);
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.device_id = "ut-device";
  opts.max_unconfirmed_delivery_timeout_ms = 1u;
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  assert_int_equal(fx->client->opts.max_unconfirmed_delivery_timeout_ms, 1u);
}

/* A replaced schedule arms the birth-ack with its own bases (the last repeats)
 * and jitter; NULL restores the spec's schedule at the same attempt. */
static void hub_mqtt_v5_birth_ack_timeout_follows_a_replaced_schedule(void** state)
{
  fixture* fx = (fixture*)*state;
  static const uint32_t base_ms[] = { 5000u, 6000u };
  uint64_t random_value = 5000u + 1u + 123u; /* modulo (jitter_max + 1) = 123 */
  az_iot_connection_client__set_defensive_timeout_random_source(
      fx->client, fixed_random_source, &random_value);
  assert_int_equal(
      az_iot_connection_client__set_defensive_timeout_schedule(fx->client, base_ms, 2u, 5000u),
      AZ_IOT_OK);

  (void)drive_to_birth_published(fx, false, NULL);
  assert_birth_ack_timeout(fx, 5123u);
  expire_presence_step(fx);
  (void)connack_and_suback(fx, reconnect(fx));
  assert_birth_ack_timeout(fx, 6123u);
  expire_presence_step(fx);
  (void)connack_and_suback(fx, reconnect(fx));
  assert_birth_ack_timeout(fx, 6123u);

  assert_int_equal(
      az_iot_connection_client__set_defensive_timeout_schedule(fx->client, NULL, 0u, 0u),
      AZ_IOT_OK);
  expire_presence_step(fx);
  (void)connack_and_suback(fx, reconnect(fx));
  assert_birth_ack_timeout(fx, 600000u + (uint32_t)(random_value % 300001u));
}

/* The schedule needs both a table and a count, or neither. */
static void set_defensive_timeout_schedule_rejects_bad_arguments(void** state)
{
  fixture* fx = (fixture*)*state;
  static const uint32_t base_ms[] = { 5000u };
  assert_int_equal(
      az_iot_connection_client__set_defensive_timeout_schedule(NULL, base_ms, 1u, 0u),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__set_defensive_timeout_schedule(fx->client, base_ms, 0u, 0u),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__set_defensive_timeout_schedule(fx->client, NULL, 1u, 0u),
      AZ_IOT_ERR_INVALID_ARG);
  assert_null(fx->client->defensive_timeout_base_ms_by_attempt);
  assert_true(az_iot_connection_client__defensive_timeout_ms(fx->client, 1) >= 300000u);
}

/* A birth-ack drained after the deadline passed is a miss: the client
 * reconnects and escalates rather than announcing CONNECTED. */
static void hub_mqtt_v5_late_birth_ack_is_a_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = NULL;
  const az_iot_mock_call* birth = drive_to_birth_published(fx, false, &m);
  uint8_t nonce[16];
  assert_int_equal(birth->correlation_data_len, sizeof(nonce));
  memcpy(nonce, birth->correlation_data, sizeof(nonce));

  az_iot_connection_client__presence_force_timeout(fx->client);
  fx->rec.count = 0;
  deliver_birth_ack(fx, m, nonce);
  complete_planned_disconnect(fx);

  for (size_t i = 0; i < fx->rec.count; ++i)
  {
    assert_int_not_equal(fx->rec.states[i], AZ_IOT_CONN_STATE_CONNECTED);
  }
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(fx->rec.reasons[fx->rec.count - 1], AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->client->presence.consecutive_birth_ack_timeouts, 1);
}

/* A DISCONNECTED processed after the birth-ack deadline tears down before the
 * timeout check runs; the miss still counts. One before the deadline does not. */
static void hub_mqtt_v5_disconnect_after_birth_deadline_counts_a_miss(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t jitter = k_fixed_jitter;
  az_iot_connection_client__set_defensive_timeout_random_source(
      fx->client, fixed_random_source, &jitter);
  az_iot_mock_mqtt_client* m = NULL;
  (void)drive_to_birth_published(fx, false, &m);

  /* Before the deadline: a transport drop is not a birth-ack miss. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->client->presence.consecutive_birth_ack_timeouts, 0);
  m = reconnect(fx);
  (void)connack_and_suback(fx, m);
  assert_birth_ack_timeout(fx, 300000u + (uint32_t)k_fixed_jitter);

  /* Past the deadline: the drop is drained first, and the miss counts. */
  az_iot_connection_client__presence_force_timeout(fx->client);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->client->presence.consecutive_birth_ack_timeouts, 1);
  (void)connack_and_suback(fx, reconnect(fx));
  assert_birth_ack_timeout(fx, 360000u + (uint32_t)k_fixed_jitter);
}

/* open() is a fresh connect cycle: the schedule starts over. */
static void hub_mqtt_v5_open_resets_the_birth_ack_schedule(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t jitter = k_fixed_jitter;
  az_iot_connection_client__set_defensive_timeout_random_source(
      fx->client, fixed_random_source, &jitter);

  (void)drive_to_birth_published(fx, false, NULL);
  expire_presence_step(fx);
  (void)connack_and_suback(fx, reconnect(fx));
  expire_presence_step(fx);
  assert_int_equal(fx->client->presence.consecutive_birth_ack_timeouts, 2);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_IDLE);

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  (void)connack_and_suback(fx, m);
  assert_birth_ack_timeout(fx, 300000u + (uint32_t)k_fixed_jitter);
}

/* Before the birth is published only the SUBACK is awaited: it gets the SUBACK
 * window, and missing it does not escalate the birth-ack schedule. */
static void hub_mqtt_v5_presence_suback_timeout_does_not_escalate(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t jitter = k_fixed_jitter;
  az_iot_connection_client__set_defensive_timeout_random_source(
      fx->client, fixed_random_source, &jitter);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->client->presence.phase, AZ_IOT_PRESENCE_PHASE_SUBSCRIBING);
  uint64_t now = az_iot_time_mono_ms();
  uint64_t suback_window_ms = (uint64_t)AZ_IOT_DEFAULT_SUBSCRIPTION_ACK_TIMEOUT_SECONDS * 1000u;
  uint64_t remaining = az_iot_deadline__remaining_ms(&fx->client->presence.deadline, now);
  assert_true(remaining <= suback_window_ms);
  assert_true(remaining + 1000u >= suback_window_ms);

  expire_presence_step(fx);
  assert_int_equal(fx->client->presence.consecutive_birth_ack_timeouts, 0);
  (void)connack_and_suback(fx, reconnect(fx));
  assert_birth_ack_timeout(fx, 300000u + (uint32_t)k_fixed_jitter);
}

/* close() before the dev/# SUBACK: the closing session publishes no birth and settles at IDLE on
 * its DISCONNECTED. */
static void hub_mqtt_v5_close_before_the_presence_suback_publishes_no_birth(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  uint16_t const presence_id = sub->packet_id;
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, presence_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH));

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_IDLE);
}

/* Most recent PUBLISH to the issueCertificate topic, or NULL. */
static const az_iot_mock_call* last_csr_publish(az_iot_mock_mqtt_client* m)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i - 1);
    if (c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strstr(c->topic, "issueCertificate"))
    {
      return c;
    }
  }
  return NULL;
}

/* NUL-terminated copy of a recorded payload, so string searches are safe. */
static void copy_payload(const az_iot_mock_call* c, char* out, size_t cap)
{
  size_t n = c->payload_len < cap - 1 ? c->payload_len : cap - 1;
  memcpy(out, c->payload, n);
  out[n] = '\0';
}

/* The response filter has to be in place before the request goes out, or the
 * answer to a renewal arrives on a topic nobody is listening to. */
static void send_csr_subscribes_the_credentials_response_filter(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-sub", NULL, on_csr_evt, &tc), AZ_IOT_OK);

  bool subscribed = false;
  bool published = false;
  size_t publish_at = 0;
  size_t subscribe_at = 0;
  for (size_t i = 0; i < az_iot_mock_mqtt_client_call_count(m); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(m, i);
    if (!subscribed && call->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE
        && strcmp(call->topic, "$iothub/credentials/res/#") == 0)
    {
      subscribed = true;
      subscribe_at = i;
    }
    if (!published && call->kind == AZ_IOT_MOCK_CALL_PUBLISH
        && strstr(call->topic, "issueCertificate"))
    {
      published = true;
      publish_at = i;
    }
  }
  /* The FIRST of each: keeping the last publish would let an earlier,
   * unsubscribed request slip through as long as a later one followed. */
  assert_true(subscribed);
  assert_true(published);
  assert_true(subscribe_at < publish_at);
}

/* "replace" tells the service to supersede an existing request. Emitting it
 * unconditionally would turn every first-time enrollment into a replacement. */
static void send_csr_emits_the_replace_field_only_when_supplied(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-norep", NULL, on_csr_evt, &tc), AZ_IOT_OK);
  const az_iot_mock_call* first = last_csr_publish(m);
  assert_non_null(first);
  char body[512];
  copy_payload(first, body, sizeof(body));
  assert_null(strstr(body, "replace"));

  assert_int_equal(az_iot_connection_client_cancel_csr(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client_clear_calls(m);

  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-rep", "*", on_csr_evt, &tc), AZ_IOT_OK);
  const az_iot_mock_call* second = last_csr_publish(m);
  assert_non_null(second);
  copy_payload(second, body, sizeof(body));
  assert_non_null(strstr(body, "\"replace\":\"*\""));
}

/* Only one renewal is open at a time, so a response carrying someone else's
 * rid is either stale or misrouted; completing on it would hand the caller a
 * chain that was never requested. */
static void a_credentials_response_for_a_different_rid_is_ignored(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-mine", NULL, on_csr_evt, &tc), AZ_IOT_OK);

  const char* r200 = "{\"certificates\":[\"TEEF\"]}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/200/?$rid=req-someone-else",
      (const uint8_t*)r200,
      strlen(r200),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.accepted + tc.issued + tc.failed, 0);
}

/* Only "<3-digit status>/?" followed by $rid as a property is a response to
 * this request; any other shape is ignored, so nothing is stored. */
static void a_credentials_response_with_a_malformed_topic_is_ignored(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-t", NULL, on_csr_evt, &tc), AZ_IOT_OK);

  static const char* const k_bad_topics[] = {
    "$iothub/credentials/res/200x/?$rid=req-t", "$iothub/credentials/res/2000/?$rid=req-t",
    "$iothub/credentials/res//?$rid=req-t",     "$iothub/credentials/res/200?$rid=req-t",
    "$iothub/credentials/res/200/?x$rid=req-t", "$iothub/credentials/res/200/?a=1&&b=2",
  };
  const char* r200 = "{\"certificates\":[\"TEEF\"]}";
  for (size_t i = 0; i < sizeof(k_bad_topics) / sizeof(k_bad_topics[0]); ++i)
  {
    assert_true(az_iot_mock_mqtt_client_inject_message(
        m, k_bad_topics[i], (const uint8_t*)r200, strlen(r200), AZ_IOT_MQTT_QOS_1));
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(tc.accepted + tc.issued + tc.failed, 0);
  assert_int_equal(g_csr_prov.store_calls, 0);

  /* $rid after other, possibly empty, properties is still found. */
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/200/?a=1&&$rid=req-t",
      (const uint8_t*)r200,
      strlen(r200),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(tc.issued, 1);
  assert_int_equal(g_csr_prov.store_calls, 1);
}

static void a_400_reports_the_service_code(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-400", NULL, on_csr_evt, &tc), AZ_IOT_OK);

  const char* err = "{\"errorCode\":400001,\"message\":\"invalid request payload\"}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/400/?$rid=req-400",
      (const uint8_t*)err,
      strlen(err),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.service_code, 400001);
}

/* 412 is "no matching request to replace": distinguishable from a malformed
 * request so a caller can retry without the replace field. */
static void a_412_reports_the_service_code(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-412", "*", on_csr_evt, &tc), AZ_IOT_OK);

  const char* err = "{\"errorCode\":412001,\"message\":\"precondition failed\"}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/412/?$rid=req-412",
      (const uint8_t*)err,
      strlen(err),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.service_code, 412001);
}

/* Throttling carries a wait hint. Losing it turns a recoverable delay into a
 * retry storm against a service that already said it was overloaded. */
static void a_429_surfaces_the_retry_after_hint(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-429", NULL, on_csr_evt, &tc), AZ_IOT_OK);

  const char* err = "{\"errorCode\":429001,\"message\":\"throttled\",\"retryAfter\":30}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/429/?$rid=req-429",
      (const uint8_t*)err,
      strlen(err),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.service_code, 429001);
  assert_int_equal((int)tc.retry_after_s, 30);
}

/* Inject @p body as a 400 response to a fresh renewal and pump it. */
static void csr_fail_with_body(
    fixture* fx,
    az_iot_mock_mqtt_client* m,
    csr_test_ctx* tc,
    const char* body)
{
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-info", NULL, on_csr_evt, tc), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/400/?$rid=req-info",
      (const uint8_t*)body,
      strlen(body),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);
}

/* The hub's credential error details and trackingId reach the application:
 * errorCode alone does not say which CSR check failed, nor which request to
 * quote to support. */
static void a_renewal_error_reports_the_credential_error_and_tracking_id(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  csr_test_ctx tc = { 0 };

  csr_fail_with_body(
      fx,
      m,
      &tc,
      "{\"errorCode\":400040,\"message\":\"CSR invalid\","
      "\"trackingId\":\"0f1e2d3c4b5a69788796a5b4c3d2e1f0-G:3-TimeStamp:10/13/2026 07:01:16\","
      "\"timestampUtc\":\"2026-10-13T07:01:16Z\","
      "\"info\":{\"correlationId\":\"c-1\",\"credentialError\":\"InvalidCsrSignature\","
      "\"nested\":{\"credentialError\":\"wrong\"},"
      "\"credentialMessage\":\"The \\\"csr\\\" signature does not verify.\","
      "\"requestId\":\"req-info\",\"operationExpires\":null},"
      "\"retryAfter\":7}");

  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.last_status, AZ_IOT_ERR_MQTT);
  assert_int_equal(tc.service_code, 400040);
  assert_int_equal((int)tc.retry_after_s, 7);
  assert_string_equal(tc.credential_error, "InvalidCsrSignature");
  assert_string_equal(tc.credential_message, "The \"csr\" signature does not verify.");
  assert_string_equal(
      tc.tracking_id, "0f1e2d3c4b5a69788796a5b4c3d2e1f0-G:3-TimeStamp:10/13/2026 07:01:16");

  /* A UTF-16 escape az_core cannot decode is kept as received, not dropped;
   * the other escapes in the same value are still decoded. */
  csr_fail_with_body(
      fx,
      m,
      &tc,
      "{\"errorCode\":400040,\"info\":{\"credentialMessage\":"
      "\"line\\n\\u0027\\\"quoted\\\"\\t\\\\ \\/\"}}");
  assert_int_equal(tc.failed, 2);
  assert_string_equal(tc.credential_message, "line\n\\u0027\"quoted\"\t\\ /");
  assert_string_equal(tc.credential_error, "");
  assert_string_equal(tc.tracking_id, "");
}

/* Malformed or oversized fields are reported empty, never truncated, and do
 * not cost the fields around them. */
static void a_renewal_error_reports_empty_details_when_absent_or_too_long(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);
  csr_test_ctx tc = { 0 };

  char body[512];
  const char* head = "{\"trackingId\":\"";
  const char* tail = "\",\"info\":{\"credentialError\":5,"
                     "\"credentialMessage\":{\"text\":\"x\"}},\"errorCode\":400040}";
  size_t at = 0;
  memcpy(body + at, head, strlen(head));
  at += strlen(head);
  memset(body + at, 'a', 200); /* longer than the 127 characters tracking_id holds */
  at += 200;
  memcpy(body + at, tail, strlen(tail) + 1);
  assert_true(at + strlen(tail) < sizeof(body));
  csr_fail_with_body(fx, m, &tc, body);
  assert_int_equal(tc.failed, 1);
  assert_int_equal(tc.service_code, 400040);
  assert_string_equal(tc.tracking_id, "");
  assert_string_equal(tc.credential_error, "");
  assert_string_equal(tc.credential_message, "");

  /* 127 characters fit tracking_id; 128 do not. */
  const char* id_tail = "\"}";
  at = strlen(head);
  memset(body + at, 'b', 127);
  at += 127;
  memcpy(body + at, id_tail, strlen(id_tail) + 1);
  csr_fail_with_body(fx, m, &tc, body);
  assert_int_equal((int)strlen(tc.tracking_id), 127);
  body[at] = 'b';
  memcpy(body + at + 1, id_tail, strlen(id_tail) + 1);
  csr_fail_with_body(fx, m, &tc, body);
  assert_string_equal(tc.tracking_id, "");
  assert_int_equal(tc.failed, 3);

  /* Non-string trackingId and non-object info are skipped whole. */
  csr_fail_with_body(
      fx,
      m,
      &tc,
      "{\"trackingId\":{\"errorCode\":1},\"info\":[\"credentialError\"],"
      "\"errorCode\":409005,\"credentialError\":\"top-level is not info\"}");
  assert_int_equal(tc.failed, 4);
  assert_int_equal(tc.service_code, 409005);
  assert_string_equal(tc.tracking_id, "");
  assert_string_equal(tc.credential_error, "");

  /* A body cut inside info keeps what was read before the cut. */
  csr_fail_with_body(
      fx,
      m,
      &tc,
      "{\"errorCode\":400040,\"trackingId\":\"t-1\",\"info\":{\"credentialError\":\"E\"");
  assert_int_equal(tc.failed, 5);
  assert_int_equal(tc.service_code, 400040);
  assert_string_equal(tc.tracking_id, "t-1");
  assert_string_equal(tc.credential_error, "E");
  assert_string_equal(tc.credential_message, "");
}

/* A 200 whose body has no certificates array is a broken success. Reporting it
 * as issued would hand the provider an empty chain to persist over a working
 * identity. */
static void a_200_without_a_certificates_array_reports_a_failure(void** state)
{
  fixture* fx = *state;
  az_iot_mock_mqtt_client* m = connect_fixture(fx);

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-bad", NULL, on_csr_evt, &tc), AZ_IOT_OK);

  const char* r200 = "{\"correlationId\":\"x\"}";
  assert_true(az_iot_mock_mqtt_client_inject_message(
      m,
      "$iothub/credentials/res/200/?$rid=req-bad",
      (const uint8_t*)r200,
      strlen(r200),
      AZ_IOT_MQTT_QOS_1));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(tc.issued, 0);
  assert_int_equal(tc.failed, 1);
}

/* There is no session to carry the request, so refusing up front is better
 * than opening a renewal slot that can never complete. */
static void send_csr_while_disconnected_is_refused(void** state)
{
  fixture* fx = *state;

  csr_test_ctx tc = { 0 };
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-off", NULL, on_csr_evt, &tc),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(tc.accepted + tc.issued + tc.failed, 0);

  /* The slot was never taken, so a renewal still works once connected. */
  (void)connect_fixture(fx);
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-on", NULL, on_csr_evt, &tc), AZ_IOT_OK);
}

/* The service caps a CSR at 8 KB. Publishing a larger one would be rejected on
 * the wire after burning a renewal slot for the full timeout. */
static void a_csr_larger_than_the_service_cap_is_refused(void** state)
{
  fixture* fx = *state;
  (void)connect_fixture(fx);

  /* Valid base64 (length a multiple of 4, alphabet only) one quantum past the
   * cap, so it is the size that is rejected rather than the encoding. */
  size_t oversized_len = 8196;
  char* big = (char*)malloc(oversized_len + 1);
  assert_non_null(big);
  memset(big, 'A', oversized_len);
  big[oversized_len] = '\0';

  csr_test_ctx tc = { 0 };
  g_csr_prov.csr_override = big;
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-big", NULL, on_csr_evt, &tc),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(g_csr_prov.release_csr_calls, 1);
  g_csr_prov.csr_override = NULL;
  free(big);

  /* A refused request must not consume the single renewal slot. */
  assert_int_equal(
      az_iot_connection_client_send_csr(fx->client, "req-ok", NULL, on_csr_evt, &tc), AZ_IOT_OK);
}

/* A chain array that never closes is a protocol error, not a short chain. */
static void cert_util_an_unclosed_chain_array_is_a_protocol_error(void** state)
{
  (void)state;
  static const char k_unclosed[] = "[\"TEEF\",\"SU5U\"";
  az_json_reader jr;
  assert_true(az_result_succeeded(
      az_json_reader_init(&jr, az_span_create_from_str((char*)(uintptr_t)k_unclosed), NULL)));
  assert_true(az_result_succeeded(az_json_reader_next_token(&jr)));
  assert_int_equal(jr.token.kind, AZ_JSON_TOKEN_BEGIN_ARRAY);
  az_span certs[4];
  size_t count = 0;
  assert_int_equal(
      az_iot_cert_util_collect_chain_spans(&jr, certs, 4, &count), AZ_IOT_ERR_PROTOCOL);
}

/* Exactly one complete JSON object or array, optionally followed by whitespace.
 * An empty or NULL span is refused before az_core sees it. */
static void cert_util_json_is_complete_accepts_one_value_only(void** state)
{
  (void)state;
  static const char* const k_good[] = { "{}", "{\"a\":[1,2]} \r\n\t", "[]" };
  static const char* const k_bad[] = {
    "", "   ", "{", "{\"a\":[1}", "{}x", "{}{}", "{} {}", "[] []", "1", "\"x\"",
  };
  for (size_t i = 0; i < sizeof(k_good) / sizeof(k_good[0]); ++i)
  {
    assert_true(
        az_iot_cert_util_json_is_complete(az_span_create_from_str((char*)(uintptr_t)k_good[i])));
  }
  for (size_t i = 0; i < sizeof(k_bad) / sizeof(k_bad[0]); ++i)
  {
    assert_false(
        az_iot_cert_util_json_is_complete(az_span_create_from_str((char*)(uintptr_t)k_bad[i])));
  }
  assert_false(az_iot_cert_util_json_is_complete(AZ_SPAN_EMPTY));
}

/* send_csr() generates a request id when the caller does not supply one. It has
 * to be fresh every time: repeating one would make the service treat a new
 * renewal as a duplicate of the previous request. */
static void cert_util_generates_a_distinct_request_id(void** state)
{
  (void)state;
  uint64_t rng = 0;
  char a[32] = { 0 };
  char b[32] = { 0 };
  az_iot_cert_util_gen_request_id(&rng, a, sizeof(a));
  az_iot_cert_util_gen_request_id(&rng, b, sizeof(b));

  /* 8 hex digits, a separator, 8 more. */
  assert_int_equal(strlen(a), 17);
  assert_int_equal(a[8], '-');
  for (size_t i = 0; i < strlen(a); ++i)
  {
    if (i == 8)
    {
      continue;
    }
    assert_non_null(strchr("0123456789abcdefABCDEF", a[i]));
  }
  assert_string_not_equal(a, b);
}

/* ---- TLS is required: no plaintext fallback ---- */

/* load() answers with a configurable result per role. */
typedef struct tls_provider
{
  az_iot_certificate_provider base;
  az_iot_result bootstrap_rc;
  az_iot_result operational_rc;
  int load_calls;
  const char* key_path; /* NULL: "key.pem" */
} tls_provider;

static az_iot_result tls_load(
    az_iot_certificate_provider* s,
    az_iot_cert_role role,
    uint8_t index,
    az_iot_certificate_material* out)
{
  if (index != 0)
  {
    return AZ_IOT_ERR_NOT_FOUND;
  }
  tls_provider* p = (tls_provider*)s;
  p->load_calls++;
  memset(out, 0, sizeof(*out));
  az_iot_result rc = (role == AZ_IOT_CRED_OPERATIONAL) ? p->operational_rc : p->bootstrap_rc;
  if (rc == AZ_IOT_OK)
  {
    out->client_cert_path = "cert.pem";
    out->client_key_path = p->key_path ? p->key_path : "key.pem";
  }
  return rc;
}

static const az_iot_certificate_provider_vtable k_tls_vtable = {
  .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
  .load = tls_load,
  .release = fake_csr_release,
  .deinit = fake_csr_destroy,
};

/* Real init (no plaintext hook), over the mock v3.1.1 adapter. */
static void tls_client_init(
    az_iot_connection_client* client,
    tls_provider* prov,
    bool dps,
    bool reconnect)
{
  az_iot_connection_client_options opts = az_iot_connection_client_options_default();
  if (!reconnect)
  {
    opts.reconnection_policy = az_iot_connection_client_get_disabled_retry_policy();
  }
  else
  {
    opts.reconnection_policy.initial_delay_ms = RETRY_DELAY_MS;
    opts.reconnection_policy.max_delay_ms = RETRY_DELAY_MS;
    opts.reconnection_policy.jitter_pct = 0;
  }
  if (dps)
  {
    opts.dps.id_scope = "0ne00000000";
    opts.dps.registration_id = "ut-device";
  }
  else
  {
    opts.iothub_hostname = "broker.example";
  }
  opts.device_id = "ut-device";
  opts.certificate_provider = prov ? &prov->base : NULL;
  opts.workspace = g_connection_workspace;
  opts.workspace_size = sizeof(g_connection_workspace);
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  opts.mqtt_limits = az_iot_mock_mqtt_limits;
  opts.mqtt_workspace = g_mqtt_workspace;
  opts.mqtt_workspace_size = sizeof(g_mqtt_workspace);
  assert_int_equal(az_iot_connection_client_init(client, &opts), AZ_IOT_OK);
}

static void open_without_a_certificate_provider_is_refused(void** state)
{
  (void)state;
  for (int dps = 0; dps < 2; ++dps)
  {
    az_iot_connection_client client;
    tls_client_init(&client, NULL, dps != 0, false);
    assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_ERR_CREDENTIAL_INCOMPLETE);
    assert_null(az_iot_mock_mqtt_adapter_last_client());
    assert_int_equal(
        az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_HUB), AZ_IOT_CONN_STATE_IDLE);
    az_iot_test_connection_client_deinit(&client);
  }
}

/* A provisioning session a feature client opens, without open(), is refused
 * too rather than connecting in plaintext. */
static void a_dps_session_without_a_certificate_provider_is_refused(void** state)
{
  (void)state;
  az_iot_connection_client client;
  tls_client_init(&client, NULL, true, false);
  assert_int_equal(
      az_iot_connection_client__dps_session_ensure(&client), AZ_IOT_ERR_CREDENTIAL_INCOMPLETE);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  az_iot_connection_client__dps_session_release(&client);
  az_iot_test_connection_client_deinit(&client);
}

/* A provisioning session a feature client starts without open() only connects;
 * it never registers, so no CSR is made. open() would then register on it, and
 * is refused first without the release_csr and store hooks. */
static void a_dps_session_rejects_operational_cert_without_release_or_store(void** state)
{
  (void)state;
  static const az_iot_certificate_provider_vtable no_store = {
    .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
    .load = fake_csr_load,
    .release = fake_csr_release,
    .deinit = fake_csr_destroy,
    .get_csr = fake_get_csr,
    .release_csr = fake_release_csr,
  };
  static const az_iot_certificate_provider_vtable no_release = {
    .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
    .load = fake_csr_load,
    .release = fake_csr_release,
    .deinit = fake_csr_destroy,
    .get_csr = fake_get_csr,
    .store_issued_certificate = fake_store,
  };
  const az_iot_certificate_provider_vtable* vtables[] = { &no_store, &no_release };
  for (size_t i = 0; i < sizeof(vtables) / sizeof(vtables[0]); ++i)
  {
    fake_csr_provider prov = { 0 };
    prov.base.vtable = vtables[i];
    uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
    az_iot_connection_client_options opts = { 0 };
    opts.device_id = "ut-device";
    opts.dps.id_scope = "0ne00000000";
    opts.dps.registration_id = "ut-device";
    opts.dps.request_operational_certificate = true;
    opts.certificate_provider = &prov.base;
    opts.csr_payload_buffer = az_span_create(csr_buf, sizeof(csr_buf));
    opts.workspace = g_connection_workspace;
    opts.workspace_size = sizeof(g_connection_workspace);
    opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
    az_iot_connection_client client;
    assert_int_equal(az_iot_test_connection_client_init(&client, &opts), AZ_IOT_OK);
    assert_int_equal(az_iot_connection_client__dps_session_ensure(&client), AZ_IOT_ERR_BUSY);
    az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(dps);
    assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
    (void)az_iot_connection_client_do_work(&client, 0);
    az_iot_mqtt_event suback;
    memset(&suback, 0, sizeof(suback));
    suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
    suback.status = AZ_IOT_OK;
    assert_true(az_iot_mock_mqtt_client_inject_event(dps, &suback));
    (void)az_iot_connection_client_do_work(&client, 0);
    assert_int_equal(
        az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_DPS),
        AZ_IOT_CONN_STATE_CONNECTED);
    /* open() would register on this session: refused first. */
    assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_ERR_NOT_SUPPORTED);
    (void)az_iot_connection_client_do_work(&client, 0);
    assert_int_equal(prov.get_csr_calls, 0);
    assert_int_equal(az_iot_mock_mqtt_client_count_of(dps, AZ_IOT_MOCK_CALL_PUBLISH), 0);
    az_iot_connection_client__dps_session_release(&client);
    az_iot_test_connection_client_deinit(&client);
  }
}

/* A provider that cannot load an identity fails the attempt: previously the
 * client connected without TLS. */
static void a_failed_load_fails_the_connect_instead_of_going_plaintext(void** state)
{
  (void)state;
  for (int dps = 0; dps < 2; ++dps)
  {
    tls_provider prov = { .base.vtable = &k_tls_vtable,
                          .bootstrap_rc = AZ_IOT_ERR_INTERNAL,
                          .operational_rc = AZ_IOT_ERR_NOT_FOUND };
    az_iot_connection_client client;
    tls_client_init(&client, &prov, dps != 0, false);
    assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_ERR_INTERNAL);
    assert_true(prov.load_calls > 0);
    assert_null(az_iot_mock_mqtt_adapter_last_client());
    az_iot_test_connection_client_deinit(&client);
  }
}

/* A key changed while the client is closed is used on the next open(): load()
 * runs on every connect and nothing from the previous session is kept. */
static void a_key_changed_while_closed_is_used_on_the_next_open(void** state)
{
  (void)state;
  tls_provider prov = { .base.vtable = &k_tls_vtable, .key_path = "key-a.pem" };
  az_iot_connection_client client;
  tls_client_init(&client, &prov, false, false);
  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&client, 0);
  const az_iot_mock_call* connect = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(connect);
  assert_string_equal(connect->connect.client_key_path, "key-a.pem");

  assert_int_equal(az_iot_connection_client_close(&client), AZ_IOT_OK);
  (void)az_iot_mock_mqtt_client_inject_disconnected(m);
  (void)az_iot_connection_client_do_work(&client, 0);
  prov.key_path = "key-b.pem";
  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_OK);
  m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  connect = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(connect);
  assert_string_equal(connect->connect.client_key_path, "key-b.pem");
  az_iot_test_connection_client_deinit(&client);
}

/* A provider that stops loading between attempts fails the reconnect, which
 * is retried under the policy -- it never reconnects in plaintext. */
static void a_provider_that_stops_loading_fails_the_reconnect(void** state)
{
  (void)state;
  tls_provider prov = { .base.vtable = &k_tls_vtable, .operational_rc = AZ_IOT_ERR_NOT_FOUND };
  az_iot_connection_client client;
  tls_client_init(&client, &prov, false, true);
  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  const az_iot_mock_call* connect = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(connect);
  assert_true(connect->connect.use_tls);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&client, 0);

  prov.bootstrap_rc = AZ_IOT_ERR_INTERNAL;
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(&client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_test_make_retry_due_now(&client);
  int loads_before = prov.load_calls;
  (void)az_iot_connection_client_do_work(&client, 0);
  assert_true(prov.load_calls > loads_before);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  assert_int_equal(
      az_iot_connection_client_get_state(&client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  az_iot_test_connection_client_deinit(&client);
}

/* ---- every failed attempt is reported ---- */

/* Connected once, then dropped: HUB is RETRY_PENDING, retrying for ever. */
static void hub_retrying_for_ever(
    az_iot_connection_client* client,
    tls_provider* prov,
    az_iot_test_state_log* log)
{
  tls_client_init(client, prov, false, true);
  client->opts.reconnection_policy.max_attempts = 0;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(client, az_iot_test_on_state, log), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(client, 0);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
}

/* Fire the pending retry; return the log index of its RETRY_PENDING. */
static size_t fire_retry(az_iot_connection_client* client, az_iot_test_state_log* log)
{
  log->count = 0;
  az_iot_test_make_retry_due_now(client);
  (void)az_iot_connection_client_do_work(client, 0);
  assert_int_equal(log->scopes[0], AZ_IOT_CONN_SCOPE_HUB);
  assert_int_equal(log->states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_false(log->error_present[0]);
  size_t i = az_iot_test_index_of(log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(i, SIZE_MAX);
  assert_int_equal(i, log->count - 1u);
  return i;
}

static void assert_local_failure(
    const az_iot_test_state_log* log,
    size_t i,
    az_iot_result reason,
    const char* step)
{
  assert_int_equal(log->reasons[i], reason);
  assert_true(log->error_present[i]);
  assert_int_equal(log->error_sources[i], AZ_IOT_CONN_ERR_SRC_LOCAL);
  assert_int_equal(log->error_codes[i], (int32_t)reason);
  assert_string_equal(log->error_message[i], step);
}

/* With retries for ever, a retry that failed before anything was sent used to
 * be invisible: HUB was already waiting to retry and the repeat was dropped. */
static void every_failed_hub_setup_is_reported_with_its_step(void** state)
{
  (void)state;
  tls_provider prov = { .base.vtable = &k_tls_vtable, .operational_rc = AZ_IOT_ERR_NOT_FOUND };
  az_iot_test_state_log log = { 0 };
  az_iot_connection_client client;
  hub_retrying_for_ever(&client, &prov, &log);

  /* The dropped session authenticated with X.509; a retry selects none yet. */
  assert_int_equal(client.auth[AZ_IOT_CONN_SCOPE_HUB].source, AZ_IOT_AUTH_SOURCE_X509);
  prov.bootstrap_rc = AZ_IOT_ERR_INTERNAL;
  for (int attempt = 0; attempt < 3; ++attempt)
  {
    size_t i = fire_retry(&client, &log);
    assert_int_equal(log.count, 2);
    assert_local_failure(&log, i, AZ_IOT_ERR_INTERNAL, "certificate provider load() failed");
    assert_true(log.is_retriable[i]);
    assert_int_equal(log.auth_sources[0], AZ_IOT_AUTH_SOURCE_NONE);
    assert_int_equal(log.auth_sources[i], AZ_IOT_AUTH_SOURCE_NONE);
  }

  /* A different cause is reported as such. */
  client.opts.certificate_provider = NULL;
  size_t i = fire_retry(&client, &log);
  assert_local_failure(
      &log,
      i,
      AZ_IOT_ERR_CREDENTIAL_INCOMPLETE,
      "no certificate provider and no SAS key or token callback");
  assert_false(log.is_retriable[i]);

  /* Recovery starts clean: CONNECTED carries no stale detail. */
  client.opts.certificate_provider = &prov.base;
  prov.bootstrap_rc = AZ_IOT_OK;
  log.count = 0;
  az_iot_test_make_retry_due_now(&client);
  (void)az_iot_connection_client_do_work(&client, 0);
  assert_int_equal(log.states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_int_equal(log.states[1], AZ_IOT_CONN_STATE_CONNECTING);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&client, 0);
  assert_int_equal(
      az_iot_test_last_state_for(&log, AZ_IOT_CONN_SCOPE_HUB), AZ_IOT_CONN_STATE_CONNECTED);
  assert_false(log.error_present[log.count - 1u]);
  az_iot_test_connection_client_deinit(&client);
}

/* A synchronous adapter connect() failure is reported after CONNECTING. */
static void a_refused_adapter_connect_is_reported_with_its_step(void** state)
{
  (void)state;
  tls_provider prov = { .base.vtable = &k_tls_vtable, .operational_rc = AZ_IOT_ERR_NOT_FOUND };
  az_iot_test_state_log log = { 0 };
  az_iot_connection_client client;
  hub_retrying_for_ever(&client, &prov, &log);

  for (int attempt = 0; attempt < 2; ++attempt)
  {
    az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_TLS);
    size_t i = fire_retry(&client, &log);
    assert_int_equal(log.count, 3);
    assert_int_equal(log.states[1], AZ_IOT_CONN_STATE_CONNECTING);
    assert_local_failure(&log, i, AZ_IOT_ERR_TLS, "MQTT adapter connect() failed");
  }
  az_iot_test_connection_client_deinit(&client);
}

/* open()'s own setup failure is reported, settled at IDLE and returned. */
static void open_setup_failure_settles_idle_with_its_step(void** state)
{
  (void)state;
  tls_provider prov = { .base.vtable = &k_tls_vtable,
                        .operational_rc = AZ_IOT_ERR_NOT_FOUND,
                        .bootstrap_rc = AZ_IOT_ERR_INTERNAL };
  az_iot_test_state_log log = { 0 };
  az_iot_connection_client client;
  tls_client_init(&client, &prov, false, true);
  assert_int_equal(
      az_iot_connection_client_add_state_observer(&client, az_iot_test_on_state, &log), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&client), AZ_IOT_ERR_INTERNAL);
  assert_int_equal(log.count, 2);
  assert_int_equal(log.states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_int_equal(log.states[1], AZ_IOT_CONN_STATE_IDLE);
  assert_local_failure(&log, 1, AZ_IOT_ERR_INTERNAL, "certificate provider load() failed");
  az_iot_test_connection_client_deinit(&client);
}

typedef struct closing_observer
{
  az_iot_connection_client* client;
  az_iot_connection_state on;
  bool armed;
} closing_observer;

/* A presence SUBACK drained after its timeout started the session's end publishes no birth. */
static void hub_mqtt_v5_late_presence_suback_publishes_no_birth(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  uint16_t sub_packet_id = sub->packet_id;

  az_iot_connection_client__presence_force_timeout(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub_packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH));

  complete_planned_disconnect(fx);
  assert_int_equal(fx->rec.states[fx->rec.count - 1], AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(fx->rec.reasons[fx->rec.count - 1], AZ_IOT_ERR_TIMEOUT);
}

/* A presence SUBACK drained in the batch where its timeout expired publishes no birth; the timeout
 * ends the session. */
static void hub_mqtt_v5_expired_presence_suback_publishes_no_birth(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  uint16_t sub_packet_id = sub->packet_id;

  az_iot_connection_client__presence_force_timeout(fx->client);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub_packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
}

/* The adapter wait ends by the presence SUBACK and birth-ack deadlines, so an ack that arrives
 * in time is dispatched in time. */
static void hub_mqtt_v5_the_wait_is_bounded_by_the_presence_deadlines(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  uint16_t sub_packet_id = sub->packet_id;

  (void)az_iot_connection_client_do_work(fx->client, UINT32_MAX);
  assert_true(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms
      <= AZ_IOT_DEFAULT_SUBSCRIPTION_ACK_TIMEOUT_SECONDS * 1000u);

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub_packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_non_null(last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH));
  (void)az_iot_connection_client_do_work(fx->client, UINT32_MAX);
  assert_true(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms
      <= fx->client->presence.birth_ack_timeout_ms);
}

/* After a presence timeout starts a planned end, the expired presence deadline no longer bounds
 * the wait: it is bounded by the planned end's disconnect bound instead of spinning at zero. */
static void hub_mqtt_v5_a_presence_timeout_does_not_spin_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_connection_client__presence_force_timeout(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  (void)az_iot_connection_client_do_work(fx->client, UINT32_MAX);
  assert_true(az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms > 0u);
}

typedef struct
{
  az_iot_connection_client* client;
  uint16_t sub_packet_id;
} suback_after_deadline_ctx;

/* Lets the presence SUBACK deadline pass during the wait, then queues the SUBACK. */
static void queue_suback_after_the_deadline(az_iot_mock_mqtt_client* m, void* user_ctx)
{
  suback_after_deadline_ctx* ctx = (suback_after_deadline_ctx*)user_ctx;
  az_iot_mock_mqtt_client_set_process_loop_hook(m, NULL, NULL);
  while (!az_iot_deadline__has_passed(&ctx->client->presence.deadline, az_iot_time_mono_ms()))
  {
    /* busy-wait: at most the 1 s SUBACK timeout */
  }
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, ctx->sub_packet_id, AZ_IOT_OK));
}

/* A presence SUBACK that arrives during a wait begun before its deadline, but is dispatched after
 * it (e.g. behind a DPS wait), is in time: the birth is published. */
static void hub_mqtt_v5_a_suback_dispatched_late_in_its_pass_is_in_time(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client->opts.subscription_ack_timeout_seconds = 1;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = last_call_of_kind(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  suback_after_deadline_ctx ctx = { fx->client, sub->packet_id };
  az_iot_mock_mqtt_client_set_process_loop_hook(m, queue_suback_after_the_deadline, &ctx);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_non_null(last_call_of_kind(m, AZ_IOT_MOCK_CALL_PUBLISH));
}

static int s_late_binds;

static az_iot_result count_late_bind(void* owner, az_iot_connection_client* client)
{
  (void)owner;
  (void)client;
  s_late_binds++;
  return AZ_IOT_OK;
}

/* Opens and leaves the hub CONNECTING; registers a feature bind; returns how often it ran. */
static int binds_run_when_attached_while_connecting(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTING);
  s_late_binds = 0;
  static int owner;
  assert_int_equal(
      az_iot_connection_client__register_feature_client_bind(fx->client, &owner, count_late_bind),
      AZ_IOT_OK);
  az_iot_connection_client__unregister_feature_client_bind(fx->client, &owner);
  return s_late_binds;
}

/* An mqttv5 session connecting binds a late feature client at once (it only routes). */
static void hub_mqtt_v5_a_client_attached_while_connecting_binds_at_once(void** state)
{
  assert_int_equal(binds_run_when_attached_while_connecting((fixture*)*state), 1);
}

/* An mqttv3 session connecting does not: its binds subscribe, and a client withdrawn before
 * CONNECTED would not unsubscribe. */
static void an_mqttv3_client_attached_while_connecting_is_not_bound(void** state)
{
  assert_int_equal(binds_run_when_attached_while_connecting((fixture*)*state), 0);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_late_presence_suback_publishes_no_birth, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_expired_presence_suback_publishes_no_birth, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_the_wait_is_bounded_by_the_presence_deadlines, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_a_presence_timeout_does_not_spin_the_wait, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_a_suback_dispatched_late_in_its_pass_is_in_time, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_a_client_attached_while_connecting_binds_at_once, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        an_mqttv3_client_attached_while_connecting_is_not_bound, setup, teardown),
    cmocka_unit_test_setup_teardown(get_device_id_returns_the_direct_client_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        open_when_the_adapter_lacks_the_mqtt_version_returns_not_supported,
        setup_with_a_v5_only_adapter,
        teardown),
    cmocka_unit_test_setup_teardown(
        open_invokes_connect_and_transitions_to_connecting, setup, teardown),
    cmocka_unit_test_setup_teardown(connected_event_transitions_to_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(connack_failure_transitions_to_faulted, setup, teardown),
    cmocka_unit_test_setup_teardown(close_disconnect_returns_to_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(close_when_idle_is_noop, setup, teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_a_state_callback_are_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_an_inbound_message_handler_are_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_a_puback_callback_are_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_a_feature_observer_are_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(open_twice_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        connack_fail_with_reconnect_schedules_retry, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        max_attempts_exhausted_transitions_to_faulted, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        peer_disconnect_with_reconnect_drives_retry, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        close_during_reconnecting_goes_idle, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        user_close_after_connected_does_not_reconnect, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(do_work_when_idle_waits_for_the_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(do_work_when_faulted_waits_for_the_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(
        do_work_when_retry_pending_waits_for_the_timeout, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        do_work_when_retry_pending_waits_until_the_retry_is_due, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        do_work_when_idle_waits_until_a_feature_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(
        do_work_when_faulted_ignores_a_blocked_provisioning_session_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(inbound_message_routes_through_dispatch, setup, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_births_then_connects_on_birth_ack, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_connect_username_carries_correlation_nonce, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_reports_session_present, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_advertises_configured_twin_push, setup_mqtt_v5_twin_push, teardown),
    cmocka_unit_test(options_default_leaves_twin_push_off),
    cmocka_unit_test_setup_teardown(hub_mqtt_v5_connect_nonce_is_uuid_v4, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_connect_nonce_comes_from_crypto_random_bytes,
        setup_mqtt_v5_with_random_crypto,
        teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_connect_nonce_falls_back_when_random_bytes_fails,
        setup_mqtt_v5_with_random_crypto,
        teardown),
    cmocka_unit_test_setup_teardown(
        random_bytes_without_a_backend_fill_only_the_requested_length, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        random_bytes_after_a_backend_failure_fill_only_the_requested_length,
        setup_mqtt_v5_with_random_crypto,
        teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_records_twin_versions, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_without_versions_yields_zero, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_skips_unknown_fields, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_decodes_ten_byte_versions, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_rejects_over_long_varint, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_with_a_mistyped_version_is_ignored, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_rejects_tenth_byte_overflow, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_truncated_payload_is_safe, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_ignores_mismatched_birth_ack, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_after_close_is_ignored, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(hub_mqtt_v5_ignores_wrong_type_ack, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_type_found_past_other_properties, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_type_is_matched_whole, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(hub_mqtt_v5_suback_failure_faults, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_suback_failure_after_a_server_disconnect_is_ignored, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(hub_mqtt_v5_birth_ack_timeout_faults, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(mqtt_v3_connect_skips_birth_handshake, setup, teardown),
    cmocka_unit_test_setup_teardown(mqtt_v3_connect_asks_to_resume_the_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_connect_resumes_the_session_with_an_expiry, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_honors_a_caller_requested_clean_session, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_honors_a_caller_requested_session_expiry, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        mqtt_v3_honors_continuity_but_sends_no_expiry_property, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_will_delay_past_the_session_expiry_extends_it, setup_mqtt_v5_with_will, teardown),
    cmocka_unit_test_setup_teardown(
        a_will_rides_the_mqtt_v3_connect_without_v5_fields, setup_mqtt_v3_with_will, teardown),
    cmocka_unit_test_setup_teardown(
        a_will_rides_the_hub_mqtt_v5_connect_with_delay_and_reason,
        setup_mqtt_v5_with_will,
        teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_session_options_do_not_depend_on_session_present, setup_mqtt_v5, teardown),
    cmocka_unit_test(hub_mqtt_v5_without_v5_clients_is_not_supported),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_publish_failure_faults, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_refused_presence_calls_report_the_step, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_before_suback_is_ignored, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_timeout_retries_with_a_new_nonce, setup_mqtt_v5_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_timeout_escalates_per_attempt,
        setup_mqtt_v5_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_timeout_jitter_spans_five_minutes, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_in_time_resets_the_schedule, setup_mqtt_v5_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        max_unconfirmed_delivery_timeout_defaults_and_resolves_zero, setup, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_birth_ack_timeout_follows_a_replaced_schedule,
        setup_mqtt_v5_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        set_defensive_timeout_schedule_rejects_bad_arguments, setup_mqtt_v5, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_late_birth_ack_is_a_timeout, setup_mqtt_v5_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_disconnect_after_birth_deadline_counts_a_miss,
        setup_mqtt_v5_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_open_resets_the_birth_ack_schedule, setup_mqtt_v5_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_presence_suback_timeout_does_not_escalate,
        setup_mqtt_v5_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        hub_mqtt_v5_close_before_the_presence_suback_publishes_no_birth,
        setup_mqtt_v5_with_reconnect,
        teardown),
    cmocka_unit_test(open_rejects_operational_cert_without_csr_provider),
    cmocka_unit_test(dps_csr_flow_sends_csr_and_stores_issued_chain),
    cmocka_unit_test(a_rejected_assignment_does_not_store_its_issued_chain),
    cmocka_unit_test(a_stored_chain_blocks_the_other_generation_until_adoption),
    cmocka_unit_test(a_withheld_chain_is_not_adopted_after_the_pin_is_released),
    cmocka_unit_test(the_op_cert_callback_cannot_require_the_other_generation),
    cmocka_unit_test(a_withheld_chain_without_a_device_id_faults_as_invalid),
    cmocka_unit_test(dps_store_failure_still_delivers_the_chain_with_the_error),
    cmocka_unit_test(dps_a_successful_get_csr_without_a_csr_is_released),
    cmocka_unit_test(dps_a_truncated_assignment_is_not_stored),
    cmocka_unit_test(dps_a_rejected_assignment_leaves_the_profile_alone),
    cmocka_unit_test(dps_a_failed_store_does_not_leak_its_profile_into_the_next_assignment),
    cmocka_unit_test(open_rejects_operational_cert_without_release_or_store),
    cmocka_unit_test(open_rejects_operational_cert_without_payload_buffer),
    cmocka_unit_test_setup_teardown(send_csr_two_phase_delivers_issued_chain, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(send_csr_failed_store_keeps_the_session, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_without_a_csr_capable_provider_is_not_supported, setup, teardown),
    cmocka_unit_test_setup_teardown(send_csr_returns_the_get_csr_error, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_malformed_credentials_response_is_not_stored, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(send_csr_error_reports_service_code, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(send_csr_cancel_frees_slot, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_timeout_before_puback_frees_the_slot, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_a_csr_timeout_callback_are_refused, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_response_before_puback_frees_the_slot, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_rejected_puback_fails_the_operation, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_accepted_puback_keeps_the_operation_open, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_open_at_session_end_fails_not_connected, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_accepted_at_session_end_fails_not_connected, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_open_at_close_fails_not_connected, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(send_csr_open_at_deinit_calls_no_callback, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(send_csr_waits_csr_response_timeout_ms, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_is_tracked_when_the_shared_pool_is_full, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(tick_observers_run_once_per_do_work, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(a_tick_observer_may_withdraw_observers, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(feature_observer_registration_is_bounded, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(a_feature_observer_gets_only_its_events, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_closed_by_the_application_ends_as_planned, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(a_next_deadline_observer_bounds_the_wait, setup, teardown),
    cmocka_unit_test_setup_teardown(a_tracked_publish_has_a_handle, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(a_forgotten_publish_is_not_completed, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_stale_handle_does_not_forget_a_reused_slot, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(the_publish_id_skips_zero_when_it_wraps, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_subscribes_the_credentials_response_filter, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        send_csr_emits_the_replace_field_only_when_supplied, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_credentials_response_for_a_different_rid_is_ignored, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_credentials_response_with_a_malformed_topic_is_ignored, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(a_400_reports_the_service_code, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(a_412_reports_the_service_code, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(a_429_surfaces_the_retry_after_hint, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_renewal_error_reports_the_credential_error_and_tracking_id, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_renewal_error_reports_empty_details_when_absent_or_too_long, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_200_without_a_certificates_array_reports_a_failure, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(send_csr_while_disconnected_is_refused, setup_csr, teardown),
    cmocka_unit_test_setup_teardown(
        a_csr_larger_than_the_service_cap_is_refused, setup_csr, teardown),
    cmocka_unit_test(cert_util_json_is_complete_accepts_one_value_only),
    cmocka_unit_test(cert_util_generates_a_distinct_request_id),
    cmocka_unit_test(cert_util_an_unclosed_chain_array_is_a_protocol_error),
    cmocka_unit_test(open_without_a_certificate_provider_is_refused),
    cmocka_unit_test(a_dps_session_without_a_certificate_provider_is_refused),
    cmocka_unit_test(a_dps_session_rejects_operational_cert_without_release_or_store),
    cmocka_unit_test(a_failed_load_fails_the_connect_instead_of_going_plaintext),
    cmocka_unit_test(a_provider_that_stops_loading_fails_the_reconnect),
    cmocka_unit_test(a_key_changed_while_closed_is_used_on_the_next_open),
    cmocka_unit_test(every_failed_hub_setup_is_reported_with_its_step),
    cmocka_unit_test(a_refused_adapter_connect_is_reported_with_its_step),
    cmocka_unit_test(open_setup_failure_settles_idle_with_its_step),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
