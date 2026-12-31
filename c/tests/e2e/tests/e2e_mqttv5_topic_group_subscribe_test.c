// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* End-to-end: subscribe and receive with az_iot_mqttv5_custom_topic_client on an mqttv5 hub whose
 * topic groups let devices subscribe.
 *
 * AZ_IOT_E2E_PUBSUB_TOPIC_TEMPLATE (required) names a topic template the device may both publish
 * and subscribe to, e.g. `alerts/{deviceId}`: the device receives its own messages on it. The
 * device connects as in e2e_device.h; no service side is used.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <cmocka.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "azure/iot/az_iot.h"

#include "e2e_connect_clock.h"
#include "e2e_device.h"
#include "e2e_log.h"
#include "support/test_env.h"
#include "support/test_shard.h"

#define E2E_ACK_TIMEOUT_S 30
#define E2E_DELIVERY_TIMEOUT_S 30
/* How long a message that must not arrive is waited for. */
#define E2E_SILENCE_S 10
#define E2E_CONNECT_TIMEOUT_S 60
#define E2E_PUMP_MS 20
#define E2E_MESSAGE_EXPIRY_S 600
#define E2E_PAYLOAD_MAX 192

typedef struct
{
  int done;
  az_iot_result status;
  int32_t reason_code;
} publish_record;

#define E2E_MAX_PUBLISHES 16

/** @brief The first message received with the expected payload, copied. */
typedef struct
{
  int count;
  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  az_iot_mqtt_qos qos;
  bool retain;
  char content_type[64];
  char user_property_e2e[64];
  uint32_t message_expiry_seconds;
} received_record;

typedef struct
{
  e2e_device dev;
  az_iot_mqttv5_custom_topic_client custom;
  bool custom_ok;
  char* pubsub_template;
  /* pubsub_template as a shared subscription, $share/<group>/<template>; the group is per device
   * and run, so concurrent runs cannot take each other's messages. */
  char shared_filter[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  /* Callback contexts live as long as the connection: a late PUBACK may still complete one. */
  publish_record records[E2E_MAX_PUBLISHES];
  size_t records_used;
  int hub_drops;
  bool hub_connected;
  /* The newest subscription answer. */
  int subscription_results;
  char subscription_filter[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  az_iot_result subscription_status;
  int32_t subscription_reason_code;
  /* Messages whose payload is expected_payload. */
  char expected_payload[E2E_PAYLOAD_MAX];
  received_record received;
  /* What on_other_message received: a second subscription's handler. */
  received_record received_other;
} fixture;

static fixture g_fx;

static void copy_text(char* out, size_t out_size, const char* text, size_t text_len)
{
  const size_t n = text_len < out_size - 1 ? text_len : out_size - 1;
  if (n > 0)
  {
    memcpy(out, text, n);
  }
  out[n] = '\0';
}

static void on_publish(const az_iot_publish_result* result, void* user_ctx)
{
  publish_record* record = (publish_record*)user_ctx;
  record->status = result->status;
  record->reason_code = result->reason_code;
  record->done = 1;
}

/** @brief Copies the first message with fx->expected_payload into @p r; counts every one. */
static void record_message(
    fixture* fx,
    received_record* r,
    const az_iot_mqttv5_custom_topic_received_message* message)
{
  const size_t expected_len = strlen(fx->expected_payload);
  if (expected_len == 0 || message->payload_len != expected_len
      || memcmp(message->payload, fx->expected_payload, expected_len) != 0)
  {
    printf("[e2e] unexpected message on '%s'\n", message->topic);
    return;
  }
  if (r->count++ > 0)
  {
    printf("[e2e] duplicate on '%s'\n", message->topic);
    return;
  }
  copy_text(r->topic, sizeof(r->topic), message->topic, strlen(message->topic));
  r->qos = message->qos;
  r->retain = message->retain;
  if (message->content_type != NULL)
  {
    copy_text(
        r->content_type,
        sizeof(r->content_type),
        message->content_type,
        strlen(message->content_type));
  }
  az_iot_mqtt_user_property_view property;
  if (az_iot_mqtt_user_properties_find(&message->user_properties, "e2e", &property) == AZ_IOT_OK)
  {
    copy_text(
        r->user_property_e2e, sizeof(r->user_property_e2e), property.value, property.value_len);
  }
  r->message_expiry_seconds = message->message_expiry_seconds;
  printf(
      "[e2e] message on '%s': qos %d, retain %d, expiry %u s\n",
      message->topic,
      (int)message->qos,
      (int)message->retain,
      (unsigned)message->message_expiry_seconds);
}

static void on_message(const az_iot_mqttv5_custom_topic_received_message* message, void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  record_message(fx, &fx->received, message);
}

static void on_other_message(
    const az_iot_mqttv5_custom_topic_received_message* message,
    void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  record_message(fx, &fx->received_other, message);
}

static void on_subscription(
    const az_iot_mqttv5_custom_topic_subscription_result* result,
    void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  fx->subscription_results++;
  copy_text(
      fx->subscription_filter,
      sizeof(fx->subscription_filter),
      result->topic_filter,
      strlen(result->topic_filter));
  fx->subscription_status = result->status;
  fx->subscription_reason_code = result->reason_code;
  printf(
      "[e2e] %s '%s': status %s, reason code 0x%02x\n",
      result->operation == AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE ? "subscribe" : "unsubscribe",
      result->topic_filter,
      az_iot_result_to_string(result->status),
      (unsigned)result->reason_code);
}

static void on_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  if (event->scope != AZ_IOT_CONN_SCOPE_HUB)
  {
    return;
  }
  const bool connected = event->state == AZ_IOT_CONN_STATE_CONNECTED;
  if (fx->hub_connected && !connected)
  {
    fx->hub_drops++;
  }
  fx->hub_connected = connected;
}

static void pump(fixture* fx) { e2e_device_do_work(&fx->dev, E2E_PUMP_MS); }

static bool wait_connected(fixture* fx)
{
  e2e_connect_clock clock;
  e2e_connect_clock_start(&clock);
  while (fx->dev.conn_state != AZ_IOT_CONN_STATE_CONNECTED
         && e2e_connect_clock_running(&clock, &fx->dev.conn, E2E_CONNECT_TIMEOUT_S))
  {
    pump(fx);
  }
  return fx->dev.conn_state == AZ_IOT_CONN_STATE_CONNECTED;
}

static void format_topic(fixture* fx, const char* topic_template, char* out, size_t out_size)
{
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &fx->custom, topic_template, out, out_size, NULL),
      AZ_IOT_OK);
}

/**
 * @brief Subscribes to @p filter with @p on_message_handler and waits for the broker's answer;
 *        asserts it is a grant.
 */
static void subscribe_with_handler_and_assert_granted(
    fixture* fx,
    const char* filter,
    az_iot_mqtt_qos qos,
    az_iot_mqttv5_custom_topic_message_callback on_message_handler)
{
  const int results = fx->subscription_results;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(&fx->custom, filter, qos, on_message_handler, fx),
      AZ_IOT_OK);
  for (time_t start = time(NULL);
       fx->subscription_results == results && (time(NULL) - start) < E2E_ACK_TIMEOUT_S;)
  {
    pump(fx);
  }
  assert_int_equal(fx->subscription_results, results + 1);
  assert_string_equal(fx->subscription_filter, filter);
  assert_int_equal(fx->subscription_status, AZ_IOT_OK);
  assert_int_equal(fx->subscription_reason_code, (int32_t)qos);
}

/** @brief subscribe_with_handler_and_assert_granted() with on_message. */
static void subscribe_and_assert_granted(fixture* fx, const char* filter, az_iot_mqtt_qos qos)
{
  subscribe_with_handler_and_assert_granted(fx, filter, qos, on_message);
}

/**
 * @brief Publishes a uniquely marked message to @p topic at @p qos, then pumps until it comes
 *        back or @p wait_s passes. Returns the PUBACK record; fx->received holds what arrived.
 */
static publish_record* publish_and_receive(
    fixture* fx,
    const char* topic,
    az_iot_mqtt_qos qos,
    int wait_s)
{
  static unsigned counter = 0;
  assert_true(wait_connected(fx));
  assert_true(fx->records_used < E2E_MAX_PUBLISHES);
  publish_record* record = &fx->records[fx->records_used++];

  memset(&fx->received, 0, sizeof(fx->received));
  memset(&fx->received_other, 0, sizeof(fx->received_other));
  snprintf(
      fx->expected_payload,
      sizeof(fx->expected_payload),
      "{\"marker\":\"%s-%08lx%03x\"}",
      fx->dev.device_id,
      (unsigned long)time(NULL),
      (counter++) & 0xfffu);
  const az_iot_mqtt_user_property properties[] = { { "e2e", "topic-group-subscribe" } };
  az_iot_mqttv5_custom_topic_message message = { 0 };
  message.topic = topic;
  message.payload = (const uint8_t*)fx->expected_payload;
  message.payload_len = strlen(fx->expected_payload);
  message.qos = qos;
  message.content_type = "application/json";
  message.user_properties = properties;
  message.user_properties_count = sizeof(properties) / sizeof(properties[0]);
  message.message_expiry_seconds = E2E_MESSAGE_EXPIRY_S;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&fx->custom, &message, on_publish, record),
      AZ_IOT_OK);

  for (time_t start = time(NULL);
       (fx->received.count == 0 || !record->done) && (time(NULL) - start) < wait_s;)
  {
    pump(fx);
  }
  printf(
      "[e2e] '%s' qos %d: completion %s (reason code 0x%02x), received %d\n",
      topic,
      (int)qos,
      record->done ? az_iot_result_to_string(record->status) : "(none)",
      (unsigned)record->reason_code,
      fx->received.count);
  return record;
}

static void assert_published(const publish_record* record)
{
  assert_true(record->done);
  assert_int_equal(record->status, AZ_IOT_OK);
}

static void assert_session_kept(fixture* fx, int drops)
{
  assert_int_equal(fx->hub_drops, drops);
  assert_int_equal(fx->dev.conn_state, AZ_IOT_CONN_STATE_CONNECTED);
}

/** @brief FNV-1a hash of @p text: an alphanumeric stand-in for it in a share group name. */
static uint32_t share_group_hash(const char* text)
{
  uint32_t hash = 2166136261u;
  for (const char* c = text; *c != '\0'; ++c)
  {
    hash = (hash ^ (uint8_t)*c) * 16777619u;
  }
  return hash;
}

static int group_setup(void** state)
{
  memset(&g_fx, 0, sizeof(g_fx));
  e2e_install_log_sink();
  g_fx.pubsub_template = az_iot_test_env_dup("AZ_IOT_E2E_PUBSUB_TOPIC_TEMPLATE");
  if (g_fx.pubsub_template == NULL)
  {
    fprintf(stderr, "[e2e] AZ_IOT_E2E_PUBSUB_TOPIC_TEMPLATE is required\n");
    return -1;
  }
  /* A new session on every connect: a reopen must send the subscriptions again. */
  e2e_device_connect_options connect_options = { 0 };
  connect_options.session_continuity = AZ_IOT_SESSION_CONTINUITY_CLEAN;
  if (e2e_device_connect_with(&g_fx.dev, &connect_options) != 0)
  {
    return -1;
  }
  snprintf(
      g_fx.shared_filter,
      sizeof(g_fx.shared_filter),
      "$share/e2e%08lx%08lx/%s",
      (unsigned long)share_group_hash(g_fx.dev.device_id),
      (unsigned long)time(NULL) & 0xfffffffful,
      g_fx.pubsub_template);
  az_iot_hub_profile profile;
  if (az_iot_connection_client_get_hub_profile(&g_fx.dev.conn, &profile) != AZ_IOT_OK
      || profile.connection_profile != AZ_IOT_CONNECTION_PROFILE_MQTT_V5)
  {
    fprintf(stderr, "[e2e] the device is not on an mqttv5 hub\n");
    return -1;
  }
  g_fx.hub_connected = true;
  if (az_iot_connection_client_add_state_observer(&g_fx.dev.conn, on_state, &g_fx) != AZ_IOT_OK)
  {
    fprintf(stderr, "[e2e] state observer registration failed\n");
    return -1;
  }
  const az_iot_mqttv5_custom_topic_client_options options = { on_subscription, &g_fx };
  if (az_iot_mqttv5_custom_topic_client_init(&g_fx.custom, &g_fx.dev.conn, &options) != AZ_IOT_OK)
  {
    fprintf(stderr, "[e2e] custom topic client init failed\n");
    return -1;
  }
  g_fx.custom_ok = true;
  *state = &g_fx;
  return 0;
}

static int group_teardown(void** state)
{
  fixture* fx = *state != NULL ? (fixture*)*state : &g_fx;
  if (fx->custom_ok)
  {
    az_iot_mqttv5_custom_topic_client_deinit(&fx->custom);
  }
  if (fx->dev.conn_ok)
  {
    (void)az_iot_connection_client_remove_state_observer(&fx->dev.conn, on_state, fx);
  }
  e2e_device_disconnect(&fx->dev);
  free(fx->pubsub_template);
  return 0;
}

/* Undo a test's subscriptions even when it failed, so the next test starts with none. */
static int unsubscribe_all(void** state)
{
  fixture* fx = (fixture*)*state;
  const char* filters[2];
  filters[0] = fx->pubsub_template;
  filters[1] = fx->shared_filter;
  for (size_t i = 0; i < sizeof(filters) / sizeof(filters[0]); ++i)
  {
    /* NOT_FOUND: the test did not hold it. */
    const az_iot_result rc = az_iot_mqttv5_custom_topic_client_unsubscribe(&fx->custom, filters[i]);
    if (rc != AZ_IOT_OK && rc != AZ_IOT_ERR_NOT_FOUND)
    {
      printf("[e2e] unsubscribe from %s: %s\n", filters[i], az_iot_result_to_string(rc));
    }
  }
  for (int i = 0; i < 50; ++i)
  {
    pump(fx);
  }
  fx->expected_payload[0] = '\0';
  return 0;
}

/*
 * A granted QoS 1 subscription receives the device's own QoS 1 message (the broker has no No
 * Local here) on the concrete topic, with its properties, not retained.
 */
static void a_granted_subscription_receives_the_devices_own_message(void** state)
{
  fixture* fx = (fixture*)*state;
  const int drops = fx->hub_drops;
  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  format_topic(fx, fx->pubsub_template, topic, sizeof(topic));

  subscribe_and_assert_granted(fx, fx->pubsub_template, AZ_IOT_MQTT_QOS_1);
  const publish_record* record
      = publish_and_receive(fx, topic, AZ_IOT_MQTT_QOS_1, E2E_DELIVERY_TIMEOUT_S);

  assert_published(record);
  assert_true(fx->received.count >= 1);
  assert_string_equal(fx->received.topic, topic);
  assert_int_equal(fx->received.qos, AZ_IOT_MQTT_QOS_1);
  assert_false(fx->received.retain);
  assert_string_equal(fx->received.content_type, "application/json");
  assert_string_equal(fx->received.user_property_e2e, "topic-group-subscribe");
  assert_true(fx->received.message_expiry_seconds > 0);
  assert_true(fx->received.message_expiry_seconds <= E2E_MESSAGE_EXPIRY_S);
  assert_session_kept(fx, drops);
}

/* Subscribing again at QoS 0 changes the grant; a QoS 1 message then arrives at QoS 0. */
static void a_qos0_subscription_receives_at_qos0(void** state)
{
  fixture* fx = (fixture*)*state;
  const int drops = fx->hub_drops;
  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  format_topic(fx, fx->pubsub_template, topic, sizeof(topic));

  subscribe_and_assert_granted(fx, fx->pubsub_template, AZ_IOT_MQTT_QOS_1);
  subscribe_and_assert_granted(fx, fx->pubsub_template, AZ_IOT_MQTT_QOS_0);
  const publish_record* record
      = publish_and_receive(fx, topic, AZ_IOT_MQTT_QOS_1, E2E_DELIVERY_TIMEOUT_S);

  assert_published(record);
  assert_true(fx->received.count >= 1);
  assert_int_equal(fx->received.qos, AZ_IOT_MQTT_QOS_0);
  assert_session_kept(fx, drops);
}

/* After unsubscribe, the device's own messages on the topic no longer come back, and no
 * result reports its UNSUBSCRIBE given up (a successful one reports nothing). */
static void an_unsubscribed_filter_receives_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  const int drops = fx->hub_drops;
  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  format_topic(fx, fx->pubsub_template, topic, sizeof(topic));

  subscribe_and_assert_granted(fx, fx->pubsub_template, AZ_IOT_MQTT_QOS_1);
  const int results = fx->subscription_results;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_unsubscribe(&fx->custom, fx->pubsub_template), AZ_IOT_OK);
  const publish_record* record = publish_and_receive(fx, topic, AZ_IOT_MQTT_QOS_1, E2E_SILENCE_S);

  assert_published(record);
  assert_int_equal(fx->received.count, 0);
  assert_int_equal(fx->subscription_results, results);
  assert_session_kept(fx, drops);
}

/*
 * A shared subscription ($share/<group>/<filter>) is granted, and its messages arrive on their
 * real topic.
 */
static void a_shared_subscription_receives_on_the_real_topic(void** state)
{
  fixture* fx = (fixture*)*state;
  const int drops = fx->hub_drops;
  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  format_topic(fx, fx->pubsub_template, topic, sizeof(topic));

  subscribe_and_assert_granted(fx, fx->shared_filter, AZ_IOT_MQTT_QOS_1);
  const publish_record* record
      = publish_and_receive(fx, topic, AZ_IOT_MQTT_QOS_1, E2E_DELIVERY_TIMEOUT_S);

  assert_published(record);
  assert_true(fx->received.count >= 1);
  assert_string_equal(fx->received.topic, topic);
  assert_session_kept(fx, drops);
}

/*
 * Two subscriptions that match the same topic, the filter and its shared form, each with its own
 * handler: the broker sends one copy per subscription, named by its Subscription Identifier, and
 * each handler gets only its own. Without identifiers each handler would get both copies.
 */
static void overlapping_subscriptions_each_get_their_own_copy(void** state)
{
  fixture* fx = (fixture*)*state;
  const int drops = fx->hub_drops;
  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  format_topic(fx, fx->pubsub_template, topic, sizeof(topic));

  subscribe_and_assert_granted(fx, fx->pubsub_template, AZ_IOT_MQTT_QOS_1);
  subscribe_with_handler_and_assert_granted(
      fx, fx->shared_filter, AZ_IOT_MQTT_QOS_1, on_other_message);
  const publish_record* record
      = publish_and_receive(fx, topic, AZ_IOT_MQTT_QOS_1, E2E_DELIVERY_TIMEOUT_S);
  for (time_t start = time(NULL); (time(NULL) - start) < E2E_SILENCE_S;)
  {
    pump(fx);
  }
  printf(
      "[e2e] copies: %d to the filter, %d to the shared filter\n",
      fx->received.count,
      fx->received_other.count);

  assert_published(record);
  assert_int_equal(fx->received.count, 1);
  assert_int_equal(fx->received_other.count, 1);
  assert_string_equal(fx->received.topic, topic);
  assert_string_equal(fx->received_other.topic, topic);
  assert_session_kept(fx, drops);
}

/*
 * A new session (clean start) does not have the subscription: the SDK sends it again, reports the
 * new grant, and messages arrive.
 */
static void a_subscription_is_sent_again_on_a_new_session(void** state)
{
  fixture* fx = (fixture*)*state;
  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  format_topic(fx, fx->pubsub_template, topic, sizeof(topic));
  subscribe_and_assert_granted(fx, fx->pubsub_template, AZ_IOT_MQTT_QOS_1);
  const int results = fx->subscription_results;

  az_iot_connection_client_close(&fx->dev.conn);
  for (time_t start = time(NULL);
       fx->dev.conn_state != AZ_IOT_CONN_STATE_IDLE && (time(NULL) - start) < E2E_ACK_TIMEOUT_S;)
  {
    pump(fx);
  }
  assert_int_equal(fx->dev.conn_state, AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(az_iot_connection_client_open(&fx->dev.conn), AZ_IOT_OK);
  assert_true(wait_connected(fx));
  for (time_t start = time(NULL);
       fx->subscription_results == results && (time(NULL) - start) < E2E_ACK_TIMEOUT_S;)
  {
    pump(fx);
  }
  assert_int_equal(fx->subscription_results, results + 1);
  assert_string_equal(fx->subscription_filter, fx->pubsub_template);
  assert_int_equal(fx->subscription_status, AZ_IOT_OK);
  assert_int_equal(fx->subscription_reason_code, AZ_IOT_MQTT_QOS_1);

  const int drops = fx->hub_drops;
  const publish_record* record
      = publish_and_receive(fx, topic, AZ_IOT_MQTT_QOS_1, E2E_DELIVERY_TIMEOUT_S);
  assert_published(record);
  assert_true(fx->received.count >= 1);
  assert_session_kept(fx, drops);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_teardown(
        a_granted_subscription_receives_the_devices_own_message, unsubscribe_all),
    cmocka_unit_test_teardown(a_qos0_subscription_receives_at_qos0, unsubscribe_all),
    cmocka_unit_test_teardown(an_unsubscribed_filter_receives_nothing, unsubscribe_all),
    cmocka_unit_test_teardown(a_shared_subscription_receives_on_the_real_topic, unsubscribe_all),
    cmocka_unit_test_teardown(overlapping_subscriptions_each_get_their_own_copy, unsubscribe_all),
    cmocka_unit_test_teardown(a_subscription_is_sent_again_on_a_new_session, unsubscribe_all),
  };
  return az_iot_test_shard_run_group_tests_name(
      "e2e_mqttv5_topic_group_subscribe", tests, group_setup, group_teardown);
}
