// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */

/* The persistent-subscription registry: what each slot owes the broker across Session Present,
 * drops, withdrawals and acks (docs/eng/connection-c.md section 5.3). */

#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "internal/connection_client_internal.h"

#include "support/connection_test_harness.h"
#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"

#define DEVICE_ID "ut-device"
#define APP_FILTER "app/{deviceId}/cmd/#"
#define APP_FILTER_EXPANDED "app/" DEVICE_ID "/cmd/#"
#define OTHER_FILTER "fleet/+/alerts"
#define DEVICE_BOUND_FILTER "ih/" DEVICE_ID "/dev/#"

/* Long enough never to elapse in a test; retries are made due explicitly. */
#define RETRY_DELAY_MS 60000u
#define LONG_DEVICE_ID                                               \
  "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd" \
  "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"

/** @brief What a FAILS_SELF owner was told; the owner pointer is the probe. */
typedef struct result_probe
{
  int calls;
  az_iot_subscription_operation operation;
  az_iot_result result;
  int32_t protocol_code;
  char topic[AZ_IOT_PERSISTENT_SUB_TOPIC_MAX];
} result_probe;

typedef struct registry_fixture
{
  az_iot_connection_client conn;
  az_iot_test_state_log log;
  az_iot_connection_profile profile;
  result_probe app;
  result_probe other;
} registry_fixture;

static void on_result(
    az_iot_subscription_operation operation,
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  (void)reason_string;
  (void)reason_string_len;
  result_probe* probe = (result_probe*)(uintptr_t)owner;
  probe->calls++;
  probe->operation = operation;
  probe->result = reason;
  probe->protocol_code = protocol_code;
  (void)snprintf(probe->topic, sizeof(probe->topic), "%s", topic_filter);
}

static int setup_profile_for_device(
    void** state,
    az_iot_connection_profile profile,
    size_t max_subscriptions,
    const char* device_id)
{
  registry_fixture* fx = (registry_fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);
  fx->profile = profile;

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = device_id;
  opts.connection_profile = profile;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(
      profile == AZ_IOT_CONNECTION_PROFILE_MQTT_V5 ? AZ_IOT_MQTT_VERSION_5
                                                   : AZ_IOT_MQTT_VERSION_3_1_1);
  opts.reconnection_policy.initial_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = RETRY_DELAY_MS;
  opts.reconnection_policy.jitter_pct = 0;
  opts.limits.max_persistent_subscriptions = max_subscriptions;
  assert_int_equal(az_iot_test_connection_client_init(&fx->conn, &opts), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_add_state_observer(&fx->conn, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);
  *state = fx;
  return 0;
}

static int setup_profile(void** state, az_iot_connection_profile profile, size_t max_subscriptions)
{
  return setup_profile_for_device(state, profile, max_subscriptions, DEVICE_ID);
}

static int setup_v5(void** state)
{
  return setup_profile(state, AZ_IOT_CONNECTION_PROFILE_MQTT_V5, 0);
}

static int setup_v5_one_slot(void** state)
{
  return setup_profile(state, AZ_IOT_CONNECTION_PROFILE_MQTT_V5, 1);
}

static int setup_v3(void** state)
{
  return setup_profile(state, AZ_IOT_CONNECTION_PROFILE_MQTT_V3, 0);
}

/* mqttv3, so no ih/{deviceId}/dev/# filter needs the device id. */
static int setup_v3_long_device_id(void** state)
{
  return setup_profile_for_device(state, AZ_IOT_CONNECTION_PROFILE_MQTT_V3, 0, LONG_DEVICE_ID);
}

static int teardown(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  if (fx)
  {
    (void)az_iot_test_connection_client_deinit(&fx->conn);
    free(fx);
  }
  return 0;
}

static void pump(registry_fixture* fx) { (void)az_iot_connection_client_do_work(&fx->conn, 0); }

static az_iot_mock_mqtt_client* session_mock(void)
{
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  return m;
}

/** @brief Calls of @p kind on @p topic in @p m's history. */
static size_t count_calls(
    const az_iot_mock_mqtt_client* m,
    az_iot_mock_call_kind kind,
    const char* topic)
{
  size_t n = 0;
  for (size_t i = 0; i < az_iot_mock_mqtt_client_call_count(m); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(m, i);
    n += call->kind == kind && strcmp(call->topic, topic) == 0 ? 1u : 0u;
  }
  return n;
}

/** @brief Packet id of the newest call of @p kind on @p topic. */
static uint16_t packet_id_of(
    const az_iot_mock_mqtt_client* m,
    az_iot_mock_call_kind kind,
    const char* topic)
{
  uint16_t packet_id = 0;
  for (size_t i = az_iot_mock_mqtt_client_call_count(m); i > 0 && packet_id == 0; --i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(m, i - 1);
    if (call->kind == kind && strcmp(call->topic, topic) == 0)
    {
      packet_id = call->packet_id;
    }
  }
  if (packet_id == 0)
  {
    fail_msg("no call of kind %d on '%s'", (int)kind, topic);
  }
  return packet_id;
}

static void inject_ack(
    az_iot_mock_mqtt_client* m,
    az_iot_mqtt_event_kind kind,
    uint16_t packet_id,
    az_iot_result status,
    int32_t protocol_code)
{
  az_iot_mqtt_event ack = { 0 };
  ack.kind = kind;
  ack.packet_id = packet_id;
  ack.status = status;
  ack.protocol_code = protocol_code;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &ack));
}

/** @brief Grants the newest SUBSCRIBE of @p topic at QoS 1. */
static void grant(registry_fixture* fx, const char* topic)
{
  az_iot_mock_mqtt_client* m = session_mock();
  inject_ack(
      m,
      AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK,
      packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, topic),
      AZ_IOT_OK,
      1);
  pump(fx);
}

/** @brief Acknowledges the newest UNSUBSCRIBE of @p topic with @p status. */
static void unsuback(registry_fixture* fx, const char* topic, az_iot_result status)
{
  az_iot_mock_mqtt_client* m = session_mock();
  inject_ack(
      m,
      AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK,
      packet_id_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, topic),
      status,
      status == AZ_IOT_OK ? 0 : 0x80);
  pump(fx);
}

/** @brief Delivers the newest session's CONNACK with @p session_present. */
static void deliver_connack(registry_fixture* fx, bool session_present)
{
  az_iot_mqtt_event connected = { 0 };
  connected.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connected.status = AZ_IOT_OK;
  connected.session_present = session_present;
  assert_true(az_iot_mock_mqtt_client_inject_event(session_mock(), &connected));
  pump(fx);
}

/** @brief On mqttv5, grants the ih/{deviceId}/dev/# SUBSCRIBE the CONNACK sent, if it sent one
 *  (a resumed session that holds the filter skips it). */
static void grant_device_bound_filter(registry_fixture* fx)
{
  if (fx->profile == AZ_IOT_CONNECTION_PROFILE_MQTT_V5
      && count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, DEVICE_BOUND_FILTER) > 0)
  {
    grant(fx, DEVICE_BOUND_FILTER);
  }
}

/** @brief Connects the newest session with @p session_present, its ih/{deviceId}/dev/# SUBACK
 *  included. */
static void connect_with(registry_fixture* fx, bool session_present)
{
  deliver_connack(fx, session_present);
  grant_device_bound_filter(fx);
}

static void open_with(registry_fixture* fx, bool session_present)
{
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  connect_with(fx, session_present);
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
}

/** @brief Drops the session and builds the next one's adapter client, not yet connected. */
static void drop_and_retry(registry_fixture* fx)
{
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(session_mock()));
  pump(fx);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  az_iot_test_make_retry_due_now(&fx->conn);
  pump(fx);
}

static void add_app(
    registry_fixture* fx,
    const char* filter,
    result_probe* owner,
    az_iot_mqtt_qos qos)
{
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn, filter, qos, owner, AZ_IOT_SUBSCRIPTION_FAILS_SELF, on_result),
      AZ_IOT_OK);
}

/** @brief Opens with APP_FILTER registered before open() and granted. */
static void open_with_granted_app_filter(registry_fixture* fx)
{
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  open_with(fx, false);
  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(fx->app.calls, 1);
  assert_int_equal(fx->app.result, AZ_IOT_OK);
}

/** @brief The registry entry for @p filter, or NULL. */
static const az_iot_connection_persistent_subscription* entry_of(
    const registry_fixture* fx,
    const char* filter)
{
  for (size_t i = 0; i < fx->conn.subscriptions.capacity; ++i)
  {
    const az_iot_connection_persistent_subscription* s = &fx->conn.subscriptions.entries[i];
    if (s->state != AZ_IOT_CONNECTION_SUBSCRIPTION_FREE && strcmp(s->topic_filter, filter) == 0)
    {
      return s;
    }
  }
  return NULL;
}

/* ------------------------------------------------------------------------- */
/* grant and refusal                                                         */
/* ------------------------------------------------------------------------- */

/* {deviceId} is expanded on the wire, the owner learns the granted QoS, and the connection does
 * not wait for a FAILS_SELF filter. */
static void a_granted_filter_is_reported_with_its_qos(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);

  assert_int_equal(fx->app.protocol_code, 1);
  assert_string_equal(fx->app.topic, APP_FILTER);
  assert_int_equal(entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED);
}

/* One refused filter is the broker's verdict on that filter alone: the entry goes, the session and
 * the other grants stay. */
static void a_refused_filter_leaves_the_session_and_other_grants(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  add_app(fx, OTHER_FILTER, &fx->other, AZ_IOT_MQTT_QOS_0);
  open_with(fx, false);

  az_iot_mock_mqtt_client* m = session_mock();
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(
      m, packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 0x87));
  pump(fx);
  grant(fx, OTHER_FILTER);

  assert_int_equal(fx->app.result, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(fx->app.protocol_code, 0x87);
  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(fx->other.result, AZ_IOT_OK);
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);
}

/* A SUBACK that carries no verdict -- a local adapter failure -- is retried on the next session
 * rather than taken as a refusal. */
static void a_suback_error_that_is_not_a_refusal_keeps_the_filter(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  open_with(fx, false);
  az_iot_mock_mqtt_client* m = session_mock();
  inject_ack(
      m,
      AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK,
      packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED),
      AZ_IOT_ERR_MQTT,
      0);
  pump(fx);
  assert_int_equal(fx->app.result, AZ_IOT_ERR_MQTT);
  assert_int_equal(
      entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING);

  drop_and_retry(fx);
  connect_with(fx, true);
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* Refusing a re-SUBSCRIBE does not withdraw the earlier grant the broker still holds, so the SDK
 * withdraws it: the owner was told the filter is gone. */
static void refusing_a_filter_the_broker_held_unsubscribes_it(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);

  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_0);
  az_iot_mock_mqtt_client* m = session_mock();
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 2);
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(
      m, packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 0x87));
  pump(fx);

  assert_int_equal(fx->app.result, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_OK);
  assert_null(entry_of(fx, APP_FILTER));
}

/* ------------------------------------------------------------------------- */
/* Session Present                                                           */
/* ------------------------------------------------------------------------- */

/* A kept mqttv5 session still holds its grants: re-subscribing would only replay retained
 * messages. */
static void a_kept_mqttv5_session_does_not_resubscribe_granted_filters(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);

  drop_and_retry(fx);
  connect_with(fx, true);

  assert_true(az_iot_connection_client__is_connected(&fx->conn));
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 0);
  assert_int_equal(entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED);
}

static void a_fresh_session_resubscribes_granted_filters(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);

  drop_and_retry(fx);
  connect_with(fx, false);

  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(fx->app.calls, 2);
}

/* mqttv3 re-subscribes whatever the CONNACK says, as it always has. */
static void a_kept_mqttv3_session_still_resubscribes(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);

  drop_and_retry(fx);
  connect_with(fx, true);

  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* The broker never answered: whether it applied the SUBSCRIBE is unknown, so it is sent again even
 * on a kept session. */
static void a_subscribe_in_flight_at_a_drop_is_sent_again(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  open_with(fx, false);
  assert_int_equal(entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING);

  drop_and_retry(fx);
  assert_int_equal(
      entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING);
  connect_with(fx, true);

  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* A SUBSCRIBE with no SUBACK before the drop may have been granted, and the resumed broker session
 * may still hold it: dropping the filter when its rewrite fails still unsubscribes it. */
static void a_filter_unanswered_at_a_drop_and_then_dropped_is_unsubscribed(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  open_with(fx, false);
  drop_and_retry(fx);
  az_iot_mock_mqtt_client_set_next_result(
      session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
  deliver_connack(fx, true);

  assert_int_equal(fx->app.calls, 1);
  assert_int_equal(fx->app.result, AZ_IOT_ERR_MQTT);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* A session whose CONNACK was never applied may have been a fresh broker session that lost every
 * grant; a later Session Present then vouches only for that empty session. */
static void a_session_with_no_applied_connack_forgets_the_grants(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);

  drop_and_retry(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(session_mock(), AZ_IOT_ERR_MQTT));
  pump(fx);
  az_iot_test_make_retry_due_now(&fx->conn);
  pump(fx);
  connect_with(fx, true);

  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* close() from FAULTED tears the session down again with no CONNECT in between: the grants the
 * last CONNACK confirmed still stand, so a resumed session does not subscribe them again. */
static void a_second_teardown_without_a_connect_keeps_the_grants(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  fx->conn.opts.reconnection_policy.initial_delay_ms = 0;
  open_with_granted_app_filter(fx);

  assert_true(az_iot_mock_mqtt_client_inject_error(session_mock(), AZ_IOT_ERR_MQTT));
  pump(fx);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(az_iot_connection_client_close(&fx->conn), AZ_IOT_OK);
  assert_int_equal(entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED);

  open_with(fx, true);
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 0);
}

/* ------------------------------------------------------------------------- */
/* withdrawal                                                                */
/* ------------------------------------------------------------------------- */

static void a_withdrawal_while_offline_is_sent_on_a_kept_session(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(session_mock()));
  pump(fx);

  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(
      entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING);

  az_iot_test_make_retry_due_now(&fx->conn);
  pump(fx);
  connect_with(fx, true);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_OK);
  assert_null(entry_of(fx, APP_FILTER));
}

static void a_withdrawal_while_offline_is_forgotten_on_a_fresh_session(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(session_mock()));
  pump(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);

  az_iot_test_make_retry_due_now(&fx->conn);
  pump(fx);
  connect_with(fx, false);

  assert_int_equal(
      az_iot_mock_mqtt_client_count_of(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);
  assert_null(entry_of(fx, APP_FILTER));
}

/* The broker processes packets in order, so the UNSUBSCRIBE goes out at once; the stale SUBACK
 * reaches nobody. */
static void withdrawing_a_filter_whose_subscribe_is_in_flight(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with(fx, false);
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  az_iot_mock_mqtt_client* m = session_mock();
  uint16_t const subscribe_pid = packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED);

  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);

  inject_ack(m, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, subscribe_pid, AZ_IOT_OK, 1);
  pump(fx);
  assert_int_equal(fx->app.calls, 0);
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_OK);
  assert_null(entry_of(fx, APP_FILTER));
}

/* Sent again by the next do_work(), without waiting for an unrelated write pass or a reconnect. */
static void a_refused_unsubscribe_is_sent_again_at_once(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 2);
  assert_int_equal(fx->app.calls, 1);

  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_OK);
  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(fx->app.calls, 1);
}

/* A broker that keeps refusing is not asked forever: the filter is given up, and its owner told,
 * so it can start a clean session if it must stop the messages. */
static void an_unsubscribe_refused_too_often_is_given_up_and_reported(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  for (int i = 1; i < AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES; ++i)
  {
    unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
    assert_int_equal(fx->app.calls, 1);
  }
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);

  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(fx->app.calls, 2);
  assert_int_equal(fx->app.operation, AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE);
  assert_int_equal(fx->app.result, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(fx->app.protocol_code, 0x80);
  assert_string_equal(fx->app.topic, APP_FILTER);
  pump(fx);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED),
      AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES);
}

/* No reason code: Paho failed it locally, as the session ends. Not the broker's verdict, so it
 * neither counts nor is sent again until the next write pass. */
static void an_unsubscribe_failed_locally_is_not_counted(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = session_mock();
  inject_ack(
      m,
      AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK,
      packet_id_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED),
      AZ_IOT_ERR_MQTT,
      0);
  pump(fx);
  pump(fx);
  const az_iot_connection_persistent_subscription* s = entry_of(fx, APP_FILTER);
  assert_int_equal(s->state, AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING);
  assert_int_equal(s->unsubscribe_failures, 0);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);

  drop_and_retry(fx);
  connect_with(fx, true);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);
  assert_int_equal(fx->app.calls, 1);
}

/* An UNSUBSCRIBE would end the other owner's subscription too. */
/* A broker refusal is told by status: an adapter need not report its reason code. */
static void an_unsubscribe_refused_without_a_reason_code_is_counted(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = session_mock();
  inject_ack(
      m,
      AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK,
      packet_id_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED),
      AZ_IOT_ERR_SUBSCRIPTION_REFUSED,
      0);
  pump(fx);
  assert_int_equal(entry_of(fx, APP_FILTER)->unsubscribe_failures, 1);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 2);
}

static void a_filter_another_owner_holds_is_not_unsubscribed(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  add_app(fx, APP_FILTER, &fx->other, AZ_IOT_MQTT_QOS_1);
  open_with(fx, false);

  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mock_mqtt_client_count_of(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER),
      AZ_IOT_ERR_NOT_FOUND);
}

/* Registering a filter again before its UNSUBSCRIBE went out takes the slot back. */
static void registering_a_withdrawn_filter_again_takes_its_slot_back(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(session_mock()));
  pump(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);

  az_iot_test_make_retry_due_now(&fx->conn);
  pump(fx);
  connect_with(fx, true);
  az_iot_mock_mqtt_client* m = session_mock();
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* With every slot taken, a withdrawal awaiting its UNSUBACK keeps its slot, so a failed UNSUBACK
 * is still owed again; the registration fails until the slot is settled. */
static void a_full_registry_keeps_a_withdrawal_awaiting_its_unsuback(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          OTHER_FILTER,
          AZ_IOT_MQTT_QOS_1,
          &fx->other,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBING);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          OTHER_FILTER,
          AZ_IOT_MQTT_QOS_1,
          &fx->other,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_OK);
  add_app(fx, OTHER_FILTER, &fx->other, AZ_IOT_MQTT_QOS_1);
  grant(fx, OTHER_FILTER);
  assert_int_equal(fx->other.result, AZ_IOT_OK);
}

/* Application filters filling every slot leave ih/{deviceId}/dev/# its own. */
static void application_filters_do_not_take_the_device_bound_slot(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);

  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, DEVICE_BOUND_FILTER), 1);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          OTHER_FILTER,
          AZ_IOT_MQTT_QOS_1,
          &fx->other,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

/* The client's own filters (the mqttv3 CSR one) do not include ih/{deviceId}/dev/#. */
static void withdrawing_the_client_s_own_filters_keeps_the_device_bound_one(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with(fx, false);

  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(&fx->conn, &fx->conn), 0);
  pump(fx);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, DEVICE_BOUND_FILTER), 0);
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
}

/* An UNSUBSCRIBE the adapter could not write stays owed for a resumed session. */
static void a_withdrawal_the_adapter_could_not_write_is_owed_again(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  az_iot_mock_mqtt_client_set_next_result(
      session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, AZ_IOT_ERR_MQTT);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(
      entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING);

  drop_and_retry(fx);
  connect_with(fx, true);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* A SUBSCRIBE in flight when its filter is withdrawn may still be granted, so a registration that
 * takes the slot back and is refused still unsubscribes the filter. */
static void a_refused_filter_whose_withdrawn_subscribe_was_unanswered_is_unsubscribed(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with(fx, false);
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  az_iot_mock_mqtt_client* m = session_mock();
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(
      entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING);

  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 2);
  size_t const unsubscribes = count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED);
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(
      m, packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 0x87));
  pump(fx);

  assert_int_equal(fx->app.result, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(
      count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), unsubscribes + 1);
}

/* The filter limit holds on the wire: a template within it can expand past it. */
static void a_filter_too_long_once_expanded_is_never_sent(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  char filter[AZ_IOT_PERSISTENT_SUB_TOPIC_MAX];
  memset(filter, 'f', sizeof(filter) - 1);
  filter[sizeof(filter) - 1] = '\0';
  memcpy(filter, "{deviceId}/", strlen("{deviceId}/"));
  add_app(fx, filter, &fx->app, AZ_IOT_MQTT_QOS_1);

  open_with(fx, false);

  assert_int_equal(fx->app.calls, 1);
  assert_int_equal(fx->app.result, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
  assert_null(entry_of(fx, filter));
}

/* Refusing one owner's QoS change leaves the grant the other owner relies on: no UNSUBSCRIBE until
 * that owner withdraws too. */
static void a_refused_qos_change_keeps_the_filter_another_owner_holds(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  add_app(fx, APP_FILTER, &fx->other, AZ_IOT_MQTT_QOS_1);
  grant(fx, APP_FILTER_EXPANDED);

  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_0);
  az_iot_mock_mqtt_client* m = session_mock();
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(
      m, packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 0x87));
  pump(fx);
  assert_int_equal(fx->app.result, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);

  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->other, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* An owner registered while offline inherits the grant of an owner that withdraws, so the last
 * withdrawal still tells a resumed session. */
static void the_last_owner_to_withdraw_unsubscribes_a_grant_it_inherited(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(session_mock()));
  pump(fx);
  add_app(fx, APP_FILTER, &fx->other, AZ_IOT_MQTT_QOS_1);

  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->other, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(
      entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING);

  az_iot_test_make_retry_due_now(&fx->conn);
  pump(fx);
  connect_with(fx, true);
  assert_int_equal(
      count_calls(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* `{deviceId}` and the device id it stands for are one filter on the wire: owners share it, and
 * registering one takes back a withdrawal of the other. */
static void a_template_and_its_expansion_are_one_filter(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  add_app(fx, APP_FILTER_EXPANDED, &fx->other, AZ_IOT_MQTT_QOS_1);
  grant(fx, APP_FILTER_EXPANDED);

  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = session_mock();
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  pump(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->other, APP_FILTER_EXPANDED),
      AZ_IOT_OK);
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  az_iot_test_make_retry_due_now(&fx->conn);
  pump(fx);
  connect_with(fx, true);
  assert_int_equal(
      az_iot_mock_mqtt_client_count_of(session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
}

/* ------------------------------------------------------------------------- */
/* adapter back-pressure                                                     */
/* ------------------------------------------------------------------------- */

static void a_busy_adapter_during_restore_is_retried_by_do_work(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  az_iot_mock_mqtt_client_set_next_result(
      session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_BUSY);
  connect_with(fx, false);

  /* The busy write is kept and written again, not dropped. */
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 2);
  assert_int_equal(entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING);
  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(fx->app.result, AZ_IOT_OK);
}

/* The write pass stops after telling an owner its filter could not be sent, since the callback may
 * change the registry; do_work() sends the rest. */
static void a_filter_that_cannot_be_sent_does_not_hold_back_the_others(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  add_app(fx, OTHER_FILTER, &fx->other, AZ_IOT_MQTT_QOS_0);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  az_iot_mock_mqtt_client_set_next_result(
      session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
  deliver_connack(fx, false);

  assert_int_equal(fx->app.result, AZ_IOT_ERR_MQTT);
  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, OTHER_FILTER), 1);
  grant(fx, OTHER_FILTER);
  assert_int_equal(fx->other.result, AZ_IOT_OK);
}

static void a_busy_adapter_rolls_the_registration_back(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with(fx, false);
  az_iot_mock_mqtt_client_set_next_result(
      session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          APP_FILTER,
          AZ_IOT_MQTT_QOS_1,
          &fx->app,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result),
      AZ_IOT_ERR_BUSY);
  assert_null(entry_of(fx, APP_FILTER));
  pump(fx);
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);

  /* A QoS change the adapter is too busy for keeps the granted entry as it was. */
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  grant(fx, APP_FILTER_EXPANDED);
  az_iot_mock_mqtt_client_set_next_result(
      session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          APP_FILTER,
          AZ_IOT_MQTT_QOS_0,
          &fx->app,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result),
      AZ_IOT_ERR_BUSY);
  assert_int_equal(entry_of(fx, APP_FILTER)->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED);
  assert_int_equal(entry_of(fx, APP_FILTER)->qos, AZ_IOT_MQTT_QOS_1);
}

static void a_qos_change_waits_for_the_subscribe_in_flight(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with(fx, false);
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          APP_FILTER,
          AZ_IOT_MQTT_QOS_0,
          &fx->app,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result),
      AZ_IOT_ERR_BUSY);
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);

  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(fx->app.calls, 1);
  assert_int_equal(fx->app.result, AZ_IOT_OK);
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_0);
  assert_int_equal(count_calls(session_mock(), AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 2);
}

static registry_fixture* g_withdrawing_fixture;

/* Withdraws its own filter, then records what it was told. */
static void on_result_withdrawing(
    az_iot_subscription_operation operation,
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  assert_int_equal(
      az_iot_connection_client__remove_subscription(
          &g_withdrawing_fixture->conn, owner, APP_FILTER),
      AZ_IOT_OK);
  on_result(
      operation, topic_filter, reason, protocol_code, reason_string, reason_string_len, owner);
}

static void a_grant_callback_that_withdraws_still_sees_its_filter(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  g_withdrawing_fixture = fx;
  open_with(fx, false);
  add_app(fx, APP_FILTER, &fx->other, AZ_IOT_MQTT_QOS_1);
  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          APP_FILTER,
          AZ_IOT_MQTT_QOS_0,
          &fx->app,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result_withdrawing),
      AZ_IOT_OK);

  /* Another owner still holds the filter, so the withdrawal clears the slot at once. */
  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(fx->app.calls, 1);
  assert_string_equal(fx->app.topic, APP_FILTER);
  assert_non_null(entry_of(fx, APP_FILTER));
}

/* Failures of an earlier withdrawal do not count against the next one of the same filter. */
static void withdrawing_a_filter_again_starts_its_unsubscribe_failures_over(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  for (int i = 1; i < AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES; ++i)
  {
    unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  }
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(fx->app.calls, 2);

  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(fx->app.calls, 2);
  assert_non_null(entry_of(fx, APP_FILTER));
}

/* Each failed write counts, and do_work() writes it again, so a broken adapter is not retried
 * forever. */
static void an_unsubscribe_the_adapter_keeps_failing_is_given_up_and_reported(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  az_iot_mock_mqtt_client* m = session_mock();
  az_iot_mock_mqtt_client_set_result(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, AZ_IOT_ERR_MQTT);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  for (int i = 1; i < AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES; ++i)
  {
    assert_int_equal(fx->app.calls, 1);
    pump(fx);
  }

  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(fx->app.calls, 2);
  assert_int_equal(fx->app.operation, AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE);
  assert_int_equal(fx->app.result, AZ_IOT_ERR_MQTT);
  assert_int_equal(fx->app.protocol_code, 0);
  pump(fx);
  assert_int_equal(
      count_calls(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, APP_FILTER_EXPANDED),
      AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES);
}

/* An adapter without unsubscribe() can never send it: given up on the first attempt. */
static void an_unsubscribe_the_adapter_cannot_send_is_given_up_at_once(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  az_iot_mock_mqtt_client_set_next_result(
      session_mock(), AZ_IOT_MOCK_CALL_UNSUBSCRIBE, AZ_IOT_ERR_NOT_SUPPORTED);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);

  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(fx->app.calls, 2);
  assert_int_equal(fx->app.operation, AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE);
  assert_int_equal(fx->app.result, AZ_IOT_ERR_NOT_SUPPORTED);
}

/* A busy adapter is not a failure: however long it stays busy, the UNSUBSCRIBE is not given up. */
static void a_busy_adapter_does_not_count_against_an_unsubscribe(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  az_iot_mock_mqtt_client* m = session_mock();
  az_iot_mock_mqtt_client_set_result(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  for (int i = 0; i < AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES; ++i)
  {
    pump(fx);
  }
  assert_int_equal(entry_of(fx, APP_FILTER)->unsubscribe_failures, 0);

  az_iot_mock_mqtt_client_set_result(m, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, AZ_IOT_OK);
  pump(fx);
  unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_OK);
  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(fx->app.calls, 1);
}

/* After its deinit, an owner is never called back, also for filters it withdrew before. */
static void an_owner_gone_is_not_told_its_unsubscribe_was_given_up(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with_granted_app_filter(fx);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(&fx->conn, &fx->app), 0);
  for (int i = 0; i < AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES; ++i)
  {
    unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  }

  assert_null(entry_of(fx, APP_FILTER));
  assert_int_equal(fx->app.calls, 1);
}

/* A SUBSCRIBE that failed without a refusal is not sent again by itself, but registering the filter
 * again sends it at the next do_work(), not only on the next session. */
static void registering_a_failed_filter_again_sends_its_subscribe_again(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  open_with(fx, false);
  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  az_iot_mock_mqtt_client* m = session_mock();
  inject_ack(
      m,
      AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK,
      packet_id_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED),
      AZ_IOT_ERR_MQTT,
      0);
  pump(fx);
  pump(fx);
  assert_int_equal(fx->app.calls, 1);
  assert_int_equal(fx->app.operation, AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);

  add_app(fx, APP_FILTER, &fx->app, AZ_IOT_MQTT_QOS_1);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 1);
  pump(fx);
  assert_int_equal(count_calls(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, APP_FILTER_EXPANDED), 2);
}

/* Registers the filter again when told its UNSUBSCRIBE was given up, then records what it was
 * told. */
static void on_result_registering_again(
    az_iot_subscription_operation operation,
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  if (operation == AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE)
  {
    assert_int_equal(
        az_iot_connection_client__add_subscription_on_connect(
            &g_withdrawing_fixture->conn,
            APP_FILTER,
            AZ_IOT_MQTT_QOS_1,
            owner,
            AZ_IOT_SUBSCRIPTION_FAILS_SELF,
            on_result),
        AZ_IOT_OK);
  }
  on_result(
      operation, topic_filter, reason, protocol_code, reason_string, reason_string_len, owner);
}

/* The slot is freed before the owner is told, so even a full registry takes the filter back. */
static void a_given_up_unsubscribe_frees_its_slot_before_the_owner_is_told(void** state)
{
  registry_fixture* fx = (registry_fixture*)*state;
  g_withdrawing_fixture = fx;
  open_with(fx, false);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          APP_FILTER,
          AZ_IOT_MQTT_QOS_1,
          &fx->app,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          on_result_registering_again),
      AZ_IOT_OK);
  grant(fx, APP_FILTER_EXPANDED);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(&fx->conn, &fx->app, APP_FILTER), AZ_IOT_OK);
  for (int i = 0; i < AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES; ++i)
  {
    unsuback(fx, APP_FILTER_EXPANDED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  }

  assert_int_equal(fx->app.calls, 2);
  assert_int_equal(fx->app.operation, AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE);
  const az_iot_connection_persistent_subscription* s = entry_of(fx, APP_FILTER);
  assert_non_null(s);
  assert_int_equal(s->state, AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_setup_teardown(
        withdrawing_a_filter_again_starts_its_unsubscribe_failures_over, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        an_unsubscribe_refused_too_often_is_given_up_and_reported, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        an_unsubscribe_failed_locally_is_not_counted, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        an_unsubscribe_refused_without_a_reason_code_is_counted, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        an_unsubscribe_the_adapter_keeps_failing_is_given_up_and_reported, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        an_unsubscribe_the_adapter_cannot_send_is_given_up_at_once, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_busy_adapter_does_not_count_against_an_unsubscribe, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        an_owner_gone_is_not_told_its_unsubscribe_was_given_up, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        registering_a_failed_filter_again_sends_its_subscribe_again, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_given_up_unsubscribe_frees_its_slot_before_the_owner_is_told,
        setup_v5_one_slot,
        teardown),
    cmocka_unit_test_setup_teardown(a_granted_filter_is_reported_with_its_qos, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_filter_leaves_the_session_and_other_grants, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_suback_error_that_is_not_a_refusal_keeps_the_filter, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        refusing_a_filter_the_broker_held_unsubscribes_it, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_kept_mqttv5_session_does_not_resubscribe_granted_filters, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_fresh_session_resubscribes_granted_filters, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(a_kept_mqttv3_session_still_resubscribes, setup_v3, teardown),
    cmocka_unit_test_setup_teardown(
        a_subscribe_in_flight_at_a_drop_is_sent_again, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_unanswered_at_a_drop_and_then_dropped_is_unsubscribed, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_with_no_applied_connack_forgets_the_grants, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_second_teardown_without_a_connect_keeps_the_grants, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_withdrawal_while_offline_is_sent_on_a_kept_session, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_withdrawal_while_offline_is_sent_on_a_kept_session, setup_v3, teardown),
    cmocka_unit_test_setup_teardown(
        a_withdrawal_while_offline_is_forgotten_on_a_fresh_session, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_withdrawal_while_offline_is_forgotten_on_a_fresh_session, setup_v3, teardown),
    cmocka_unit_test_setup_teardown(
        withdrawing_a_filter_whose_subscribe_is_in_flight, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_unsubscribe_is_sent_again_at_once, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_another_owner_holds_is_not_unsubscribed, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        registering_a_withdrawn_filter_again_takes_its_slot_back, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_full_registry_keeps_a_withdrawal_awaiting_its_unsuback, setup_v5_one_slot, teardown),
    cmocka_unit_test_setup_teardown(
        application_filters_do_not_take_the_device_bound_slot, setup_v5_one_slot, teardown),
    cmocka_unit_test_setup_teardown(
        withdrawing_the_client_s_own_filters_keeps_the_device_bound_one, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_withdrawal_the_adapter_could_not_write_is_owed_again, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_qos_change_keeps_the_filter_another_owner_holds, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        the_last_owner_to_withdraw_unsubscribes_a_grant_it_inherited, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_template_and_its_expansion_are_one_filter, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_busy_adapter_during_restore_is_retried_by_do_work, setup_v3, teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_that_cannot_be_sent_does_not_hold_back_the_others, setup_v3, teardown),
    cmocka_unit_test_setup_teardown(a_busy_adapter_rolls_the_registration_back, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_qos_change_waits_for_the_subscribe_in_flight, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_grant_callback_that_withdraws_still_sees_its_filter, setup_v5, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_filter_whose_withdrawn_subscribe_was_unanswered_is_unsubscribed,
        setup_v5,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_too_long_once_expanded_is_never_sent, setup_v3_long_device_id, teardown),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
