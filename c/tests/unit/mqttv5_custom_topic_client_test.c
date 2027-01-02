// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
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
#include "azure/iot/mqttv5/az_iot_custom_topic_client.h"

#include "internal/topic_template.h"
#include "support/connection_test_harness.h"
#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define DEVICE_ID "ut-device"

typedef struct fixture
{
  az_iot_connection_client connection;
  az_iot_mqttv5_custom_topic_client custom;
  az_iot_mock_mqtt_client* mock;
  void* workspace; /**< Owned; NULL: the harness lends one. */
} fixture;

typedef struct send_record
{
  int calls;
  az_iot_result status;
  int32_t reason_code;
  char reason[64]; /* Copied: the result is valid only during the callback. */
  int reason_len; /* -1: NULL. */
} send_record;

static void on_send(const az_iot_publish_result* result, void* user_ctx)
{
  send_record* record = (send_record*)user_ctx;
  record->calls++;
  record->status = result->status;
  record->reason_code = result->reason_code;
  record->reason_len = -1;
  if (result->reason_string != NULL)
  {
    size_t n = result->reason_string_len < sizeof(record->reason) - 1 ? result->reason_string_len
                                                                      : sizeof(record->reason) - 1;
    memcpy(record->reason, result->reason_string, n);
    record->reason[n] = '\0';
    record->reason_len = (int)result->reason_string_len;
  }
}

static int setup_profile(
    void** state,
    az_iot_connection_profile profile,
    az_iot_mqtt_version version)
{
  fixture* test = (fixture*)calloc(1, sizeof(*test));
  assert_non_null(test);

  az_iot_connection_client_options options = { 0 };
  options.iothub_hostname = "broker.example";
  options.port = 8883;
  options.device_id = DEVICE_ID;
  options.connection_profile = profile;
  options.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(version);
  assert_int_equal(az_iot_test_connection_client_init(&test->connection, &options), AZ_IOT_OK);

  *state = test;
  return 0;
}

static int setup(void** state)
{
  return setup_profile(state, AZ_IOT_CONNECTION_PROFILE_MQTT_V5, AZ_IOT_MQTT_VERSION_5);
}

static int setup_mqtt_v3(void** state)
{
  return setup_profile(state, AZ_IOT_CONNECTION_PROFILE_MQTT_V3, AZ_IOT_MQTT_VERSION_3_1_1);
}

static int teardown(void** state)
{
  fixture* test = (fixture*)*state;
  if (test)
  {
    az_iot_mqttv5_custom_topic_client_deinit(&test->custom);
    az_iot_test_connection_client_deinit(&test->connection);
    free(test->workspace);
    free(test);
  }
  return 0;
}

static const az_iot_mock_call* find_publish(fixture* test, const char* topic)
{
  size_t count = az_iot_mock_mqtt_client_call_count(test->mock);
  for (size_t i = count; i > 0; --i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(test->mock, i - 1);
    if (call->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(call->topic, topic) == 0)
    {
      return call;
    }
  }
  return NULL;
}

static void start_open(fixture* test)
{
  assert_int_equal(az_iot_connection_client_open(&test->connection), AZ_IOT_OK);
  test->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(test->mock);
}

static void open_mqtt_v3(fixture* test)
{
  start_open(test);
  assert_true(az_iot_mock_mqtt_client_inject_connected(test->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);
}

/* Drives an mqttv5 session through CONNACK, SUBACKs and the birth handshake to CONNECTED. */
static void open_v5(fixture* test)
{
  start_open(test);

  az_iot_mqtt_event connected = { 0 };
  connected.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connected.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(test->mock, &connected));
  assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);

  uint16_t packet_ids[16];
  size_t packet_id_count = 0;
  size_t call_count = az_iot_mock_mqtt_client_call_count(test->mock);
  for (size_t i = 0; i < call_count && packet_id_count < ARRAY_SIZE(packet_ids); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(test->mock, i);
    if (call->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE)
    {
      packet_ids[packet_id_count++] = call->packet_id;
    }
  }
  for (size_t i = 0; i < packet_id_count; ++i)
  {
    az_iot_mqtt_event suback = { 0 };
    suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
    suback.status = AZ_IOT_OK;
    suback.packet_id = packet_ids[i];
    assert_true(az_iot_mock_mqtt_client_inject_event(test->mock, &suback));
    assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);
  }

  const az_iot_mock_call* birth = find_publish(test, "ih/" DEVICE_ID "/srv");
  assert_non_null(birth);
  assert_int_equal(birth->correlation_data_len, 16);

  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  az_iot_mqtt_user_property type = { "type", "birth-ack:1" };
  az_iot_mqtt_message message = { 0 };
  message.topic = "ih/" DEVICE_ID "/dev/presence";
  message.correlation_data = nonce;
  message.correlation_data_len = sizeof(nonce);
  message.user_properties = az_iot_mqtt_user_properties_from_array(&type, 1);
  az_iot_mqtt_event ack = { 0 };
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &message;
  assert_true(az_iot_mock_mqtt_client_inject_event(test->mock, &ack));
  assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(&test->connection, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

static void connect_and_init(fixture* test)
{
  open_v5(test);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&test->custom, &test->connection, NULL), AZ_IOT_OK);
  az_iot_mock_mqtt_client_clear_calls(test->mock);
}

static az_iot_result publish_topic(fixture* test, const char* topic)
{
  az_iot_mqttv5_custom_topic_message message = { .topic = topic };
  send_record record = { 0 };
  return az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record);
}

static void init_contract(void** state)
{
  fixture* test = (fixture*)*state;
  az_iot_connection_client* dummy = (az_iot_connection_client*)(uintptr_t)1;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(NULL, dummy, NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&test->custom, NULL, NULL), AZ_IOT_ERR_INVALID_ARG);
  az_iot_mqttv5_custom_topic_client_deinit(NULL);

  /* Records the generation it needs, so it succeeds before open(). */
  memset(&test->custom, 0xEE, sizeof(test->custom));
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&test->custom, &test->connection, NULL), AZ_IOT_OK);
  assert_ptr_equal(test->custom._internal.conn, &test->connection);
  az_iot_mqttv5_custom_topic_client_deinit(&test->custom);
  az_iot_mqttv5_custom_topic_client_deinit(&test->custom);
  assert_null(test->custom._internal.conn);
}

static void init_rejects_mqtt_v3_profile(void** state)
{
  fixture* test = (fixture*)*state;
  open_mqtt_v3(test);

  memset(&test->custom, 0xEE, sizeof(test->custom));
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&test->custom, &test->connection, NULL),
      AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
  assert_null(test->custom._internal.conn);
}

static void an_uninitialized_client_is_not_supported(void** state)
{
  (void)state;
  az_iot_mqttv5_custom_topic_client client;
  memset(&client, 0, sizeof(client));
  az_iot_mqttv5_custom_topic_message message = { .topic = "a/b" };
  send_record record = { 0 };
  char out[32];
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&client, &message, on_send, &record),
      AZ_IOT_ERR_NOT_SUPPORTED);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(&client, "a", out, sizeof(out), NULL),
      AZ_IOT_ERR_NOT_SUPPORTED);
  assert_int_equal(record.calls, 0);
}

static void publish_sends_the_message_as_given(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  static const uint8_t payload[] = "21.5";
  const az_iot_mqtt_user_property properties[] = { { "site", "plant-3" }, { "unit", "" } };
  az_iot_mqttv5_custom_topic_message message = {
    .topic = "contoso/" DEVICE_ID "/telemetry/temp",
    .payload = payload,
    .payload_len = sizeof(payload) - 1,
    .qos = AZ_IOT_MQTT_QOS_1,
    .content_type = "text/plain",
    .user_properties = properties,
    .user_properties_count = ARRAY_SIZE(properties),
    .message_expiry_seconds = 30,
  };
  send_record record = { 0 };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_OK);

  assert_int_equal(az_iot_mock_mqtt_client_call_count(test->mock), 1);
  const az_iot_mock_call* publish = az_iot_mock_mqtt_client_call_at(test->mock, 0);
  assert_int_equal(publish->kind, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_string_equal(publish->topic, "contoso/" DEVICE_ID "/telemetry/temp");
  assert_int_equal(publish->payload_len, sizeof(payload) - 1);
  assert_memory_equal(publish->payload, payload, sizeof(payload) - 1);
  assert_int_equal(publish->qos, AZ_IOT_MQTT_QOS_1);
  assert_false(publish->retain);
  assert_string_equal(publish->content_type, "text/plain");
  assert_int_equal(publish->message_expiry_seconds, 30);
  /* No properties of the SDK's own: the message is plain MQTT. */
  assert_int_equal(publish->user_properties_count, 2);
  assert_string_equal(az_iot_mock_call_user_property(publish, "site"), "plant-3");
  assert_string_equal(az_iot_mock_call_user_property(publish, "unit"), "");
  assert_string_equal(publish->user_type, "");
  assert_int_equal(record.calls, 0);

  assert_true(az_iot_mock_mqtt_client_inject_puback(test->mock, publish->packet_id, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);
  assert_int_equal(record.calls, 1);
  assert_int_equal(record.status, AZ_IOT_OK);
}

static void qos_0_completes_before_publish_returns(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  az_iot_mqttv5_custom_topic_message message = { .topic = "contoso/alerts" };
  send_record record = { 0 };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_OK);
  assert_int_equal(record.calls, 1);
  assert_int_equal(record.status, AZ_IOT_OK);

  const az_iot_mock_call* publish = az_iot_mock_mqtt_client_call_at(test->mock, 0);
  assert_int_equal(publish->qos, AZ_IOT_MQTT_QOS_0);
  assert_string_equal(publish->content_type, "");
  assert_int_equal(publish->user_properties_count, 0);
  assert_int_equal(publish->message_expiry_seconds, 0);
}

static void publish_rejects_invalid_arguments(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  send_record record = { 0 };
  az_iot_mqttv5_custom_topic_message message = { .topic = "a/b" };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(NULL, &message, on_send, &record),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, NULL, on_send, &record),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, NULL, NULL),
      AZ_IOT_ERR_INVALID_ARG);

  message.payload_len = 1;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_ERR_INVALID_ARG);
  message.payload_len = 0;

  message.user_properties_count = 1;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_ERR_INVALID_ARG);

  const az_iot_mqtt_user_property bad_properties[][1] = {
    { { NULL, "v" } },
    { { "", "v" } },
    { { "k", NULL } },
  };
  for (size_t i = 0; i < ARRAY_SIZE(bad_properties); ++i)
  {
    message.user_properties = bad_properties[i];
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
        AZ_IOT_ERR_INVALID_ARG);
  }
  message.user_properties = NULL;
  message.user_properties_count = 0;

  message.qos = AZ_IOT_MQTT_QOS_2;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_ERR_INVALID_ARG);
  message.qos = (az_iot_mqtt_qos)7;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_ERR_INVALID_ARG);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(test->mock, AZ_IOT_MOCK_CALL_PUBLISH), 0);
  assert_int_equal(record.calls, 0);
}

static void topics_the_hub_would_refuse_are_rejected_locally(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  static const char* const invalid[] = {
    NULL,
    "",
    "a/+/b",
    "a/#",
    "+",
    "#",
    "ih",
    "ih/" DEVICE_ID "/srv/telemetry",
    "ih/x",
    "a\xC3", /* truncated sequence */
    "a\xC0\xAF", /* overlong '/' */
    "a\xED\xA0\x80", /* surrogate */
    "a\xF4\x90\x80\x80", /* above U+10FFFF */
    "a\xFF",
    "a/\x80",
  };
  for (size_t i = 0; i < ARRAY_SIZE(invalid); ++i)
  {
    assert_int_equal(publish_topic(test, invalid[i]), AZ_IOT_ERR_INVALID_ARG);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(test->mock, AZ_IOT_MOCK_CALL_PUBLISH), 0);
}

static void topics_outside_the_reserved_space_are_accepted(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  static const char* const valid[] = {
    "contoso/telemetry",
    "IH/x", /* the reserved level is matched case-sensitively, as on the hub */
    "ihub/x",
    "x/ih/y",
    "/leading/separator",
    "a//b",
    "a$b",
    "$custom/telemetry", /* the hub accepts `$` templates */
    "$SYS/x",
    "caf\xC3\xA9/\xE2\x82\xAC/\xF0\x9F\x98\x80",
  };
  for (size_t i = 0; i < ARRAY_SIZE(valid); ++i)
  {
    assert_int_equal(publish_topic(test, valid[i]), AZ_IOT_OK);
  }
  assert_int_equal(
      az_iot_mock_mqtt_client_count_of(test->mock, AZ_IOT_MOCK_CALL_PUBLISH), ARRAY_SIZE(valid));
}

static void topic_length_and_levels_are_bounded(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  char topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 2];
  memset(topic, 'a', AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN);
  topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN] = '\0';
  assert_int_equal(publish_topic(test, topic), AZ_IOT_OK);
  topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN] = 'a';
  topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1] = '\0';
  assert_int_equal(publish_topic(test, topic), AZ_IOT_ERR_INVALID_ARG);

  /* The limit is in bytes, so a multi-byte character counts in full. */
  memset(topic, 'a', AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN - 1);
  memcpy(&topic[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN - 1], "\xC3\xA9", 3);
  assert_int_equal(publish_topic(test, topic), AZ_IOT_ERR_INVALID_ARG);

  char levels[2 * (AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEVELS + 1)];
  size_t n = 0;
  for (size_t i = 0; i < AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEVELS; ++i)
  {
    if (i > 0)
    {
      levels[n++] = '/';
    }
    levels[n++] = 'l';
  }
  levels[n] = '\0';
  assert_int_equal(publish_topic(test, levels), AZ_IOT_OK);
  levels[n++] = '/';
  levels[n] = '\0';
  assert_int_equal(publish_topic(test, levels), AZ_IOT_ERR_INVALID_ARG);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(test->mock, AZ_IOT_MOCK_CALL_PUBLISH), 2);
}

/* Every PUBACK outcome reaches the callback as the adapter classified it. */
static void a_failed_puback_reaches_the_callback_unchanged(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  static const az_iot_result statuses[]
      = { AZ_IOT_ERR_PUBLISH_REFUSED, AZ_IOT_ERR_BUSY, AZ_IOT_ERR_MQTT, AZ_IOT_ERR_MQTT };
  static const int32_t codes[] = { 0x87, 0x97, 0x80, 0 }; /* 0: not reported by the adapter. */
  static const char* const reasons[] = { "no template allows this topic", NULL, "", NULL };
  for (size_t i = 0; i < ARRAY_SIZE(statuses); ++i)
  {
    az_iot_mock_mqtt_client_clear_calls(test->mock);
    az_iot_mqttv5_custom_topic_message message = { .topic = "x/y", .qos = AZ_IOT_MQTT_QOS_1 };
    send_record record = { 0 };
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
        AZ_IOT_OK);
    const az_iot_mock_call* publish = az_iot_mock_mqtt_client_call_at(test->mock, 0);
    az_iot_mqtt_event ack = { 0 };
    ack.kind = AZ_IOT_MQTT_EVT_PUBLISH_ACK;
    ack.packet_id = publish->packet_id;
    ack.status = statuses[i];
    ack.protocol_code = codes[i];
    ack.reason_string = reasons[i];
    ack.reason_string_len = reasons[i] ? strlen(reasons[i]) : 0;
    assert_true(az_iot_mock_mqtt_client_inject_event(test->mock, &ack));
    assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);
    assert_int_equal(record.calls, 1);
    assert_int_equal(record.status, statuses[i]);
    assert_int_equal(record.reason_code, codes[i]);
    if (reasons[i] == NULL)
    {
      assert_int_equal(record.reason_len, -1);
    }
    else
    {
      assert_int_equal(record.reason_len, (int)strlen(reasons[i]));
      assert_string_equal(record.reason, reasons[i]);
    }
  }
}

static void a_disconnect_completes_the_pending_publish(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  az_iot_mqttv5_custom_topic_message message = { .topic = "x/y", .qos = AZ_IOT_MQTT_QOS_1 };
  send_record record = { 0 };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(test->mock));
  assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);
  assert_int_equal(record.calls, 1);
  assert_int_equal(record.status, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(record.reason_code, 0);
  assert_int_equal(record.reason_len, -1);
}

static void publish_before_connect_is_not_connected(void** state)
{
  fixture* test = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&test->custom, &test->connection, NULL), AZ_IOT_OK);
  az_iot_mqttv5_custom_topic_message message = { .topic = "x/y", .qos = AZ_IOT_MQTT_QOS_1 };
  send_record record = { 0 };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &record),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(record.calls, 0);
}

static void a_full_puback_table_sends_nothing(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  az_iot_mqttv5_custom_topic_message message = { .topic = "x/y", .qos = AZ_IOT_MQTT_QOS_1 };
  send_record records[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES];
  memset(records, 0, sizeof(records));
  for (size_t i = 0; i < ARRAY_SIZE(records); ++i)
  {
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &records[i]),
        AZ_IOT_OK);
  }

  size_t before = az_iot_mock_mqtt_client_call_count(test->mock);
  send_record overflow = { 0 };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &overflow),
      AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mock_mqtt_client_call_count(test->mock), before);
  assert_int_equal(overflow.calls, 0);

  /* QoS 0 needs no slot. */
  message.qos = AZ_IOT_MQTT_QOS_0;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&test->custom, &message, on_send, &overflow),
      AZ_IOT_OK);
  assert_int_equal(overflow.calls, 1);
}

static void format_topic_expands_every_device_id(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  static const struct
  {
    const char* template_;
    const char* expected;
  } cases[] = {
    { "contoso/telemetry", "contoso/telemetry" },
    { "contoso/{deviceId}/telemetry", "contoso/" DEVICE_ID "/telemetry" },
    { "{deviceId}", DEVICE_ID },
    { "{deviceId}/{deviceId}", DEVICE_ID "/" DEVICE_ID },
    { "a{deviceId}b", "a" DEVICE_ID "b" },
    { "", "" },
  };
  for (size_t i = 0; i < ARRAY_SIZE(cases); ++i)
  {
    char out[64];
    size_t out_len = 999;
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_format_topic(
            &test->custom, cases[i].template_, out, sizeof(out), &out_len),
        AZ_IOT_OK);
    assert_string_equal(out, cases[i].expected);
    assert_int_equal(out_len, strlen(cases[i].expected));
  }

  char out[64];
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &test->custom, "{deviceId}/x", out, sizeof(out), NULL),
      AZ_IOT_OK);
  assert_string_equal(out, DEVICE_ID "/x");
}

static void format_topic_rejects_other_variables(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  static const char* const invalid[] = {
    "contoso/{DeviceId}", "contoso/{deviceid}",
    "contoso/{moduleId}", "contoso/${client.authenticationName}",
    "contoso/{}",         "contoso/{deviceId",
    "contoso/deviceId}",  "contoso/{deviceId}/{other}",
  };
  for (size_t i = 0; i < ARRAY_SIZE(invalid); ++i)
  {
    char out[64];
    memset(out, 'x', sizeof(out));
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_format_topic(
            &test->custom, invalid[i], out, sizeof(out), NULL),
        AZ_IOT_ERR_INVALID_ARG);
    assert_string_equal(out, "");
  }
}

static void format_topic_reports_a_short_buffer(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  const char* template_ = "c/{deviceId}";
  const size_t needed = strlen("c/" DEVICE_ID) + 1;
  char out[64];
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &test->custom, template_, out, needed - 1, NULL),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(&test->custom, template_, out, needed, NULL),
      AZ_IOT_OK);
  assert_string_equal(out, "c/" DEVICE_ID);

  /* A literal run longer than the buffer fails before it is appended, before or after a variable.
   */
  static const char* const too_long[]
      = { "0123456789abcdef/{deviceId}", "{deviceId}/0123456789abcdef" };
  for (size_t i = 0; i < ARRAY_SIZE(too_long); ++i)
  {
    char small[16];
    memset(small, 'x', sizeof(small));
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_format_topic(
            &test->custom, too_long[i], small, sizeof(small), NULL),
        AZ_IOT_ERR_NOT_ENOUGH_SPACE);
    assert_string_equal(small, "");
  }
}

static void format_topic_rejects_invalid_arguments(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  char out[16];
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(NULL, "a", out, sizeof(out), NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(&test->custom, NULL, out, sizeof(out), NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(&test->custom, "a", NULL, sizeof(out), NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(&test->custom, "a", out, 0, NULL),
      AZ_IOT_ERR_INVALID_ARG);
}

/* Until connected, a DPS assignment may still change the device id. */
static void format_topic_needs_a_connection(void** state)
{
  fixture* test = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&test->custom, &test->connection, NULL), AZ_IOT_OK);
  char out[64];
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &test->custom, "c/{deviceId}", out, sizeof(out), NULL),
      AZ_IOT_ERR_NOT_CONNECTED);

  open_v5(test);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &test->custom, "c/{deviceId}", out, sizeof(out), NULL),
      AZ_IOT_OK);
  assert_string_equal(out, "c/" DEVICE_ID);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(test->mock));
  assert_int_equal(az_iot_connection_client_do_work(&test->connection, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &test->custom, "c/{deviceId}", out, sizeof(out), NULL),
      AZ_IOT_ERR_NOT_CONNECTED);
}

/* Too long to elapse during a test: the test fires the retry with
 * az_iot_test_make_retry_due_now(). */
#define REPROVISION_DELAY_MS 10000u

/** @brief A DPS connection whose assignments land on an mqttv5 hub. */
typedef struct dps_fixture
{
  az_iot_connection_client connection;
  az_iot_mqttv5_custom_topic_client custom;
} dps_fixture;

static int setup_dps(void** state)
{
  dps_fixture* fx = (dps_fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options options = { 0 };
  options.device_id = "registration";
  options.dps.id_scope = "0ne00000000";
  options.dps.registration_id = "registration";
  options.reconnection_policy.initial_delay_ms = REPROVISION_DELAY_MS;
  options.reconnection_policy.max_delay_ms = REPROVISION_DELAY_MS;
  options.reconnection_policy.max_attempts = 3;
  /* MQTT 3.1.1 for DPS, MQTT 5 for the hub. */
  options.mqtt_adapter = az_iot_mock_mqtt_get_adapter();
  assert_int_equal(az_iot_test_connection_client_init(&fx->connection, &options), AZ_IOT_OK);

  *state = fx;
  return 0;
}

static int teardown_dps(void** state)
{
  dps_fixture* fx = (dps_fixture*)*state;
  if (fx)
  {
    az_iot_mqttv5_custom_topic_client_deinit(&fx->custom);
    az_iot_test_connection_client_deinit(&fx->connection);
    free(fx);
  }
  return 0;
}

/** @brief Drives the newest DPS session to an mqttv5 assignment of @p device_id. */
static void dps_assign(dps_fixture* fx, const char* device_id)
{
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->connection, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->connection, 0);

  char body[256];
  int n = snprintf(
      body,
      sizeof(body),
      "{\"operationId\":\"op\",\"status\":\"assigned\",\"registrationState\":{"
      "\"registrationId\":\"registration\",\"assignedHub\":\"hub.example\","
      "\"connectionProfile\":\"mqttV5\",\"deviceId\":\"%s\"}}",
      device_id);
  assert_true(n > 0 && (size_t)n < sizeof(body));
  assert_true(az_iot_mock_mqtt_client_inject_message(
      dps,
      "$dps/registrations/res/200/?$rid=1",
      (const uint8_t*)body,
      (size_t)n,
      AZ_IOT_MQTT_QOS_1));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(&fx->connection, 0);
  }
}

/** @brief Drives the newest hub session for @p device_id through the birth handshake. */
static void dps_hub_connect(dps_fixture* fx, const char* device_id)
{
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->connection, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(hub, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->connection, 0);

  char topic[64];
  (void)snprintf(topic, sizeof(topic), "ih/%s/srv", device_id);
  const az_iot_mock_call* birth = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(birth);
  assert_string_equal(birth->topic, topic);
  assert_int_equal(birth->correlation_data_len, 16);

  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  (void)snprintf(topic, sizeof(topic), "ih/%s/dev/presence", device_id);
  az_iot_mqtt_user_property type = { "type", "birth-ack:1" };
  az_iot_mqtt_message message = { 0 };
  message.topic = topic;
  message.correlation_data = nonce;
  message.correlation_data_len = sizeof(nonce);
  message.user_properties = az_iot_mqtt_user_properties_from_array(&type, 1);
  az_iot_mqtt_event ack = { 0 };
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &message;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &ack));
  (void)az_iot_connection_client_do_work(&fx->connection, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->connection, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

/* A re-provision that assigns another device id changes what format_topic() builds; a topic
 * built before it keeps the old id, and publish() sends it as given. */
static void format_topic_follows_a_reprovisioned_device_id(void** state)
{
  dps_fixture* fx = (dps_fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&fx->custom, &fx->connection, NULL), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&fx->connection), AZ_IOT_OK);
  dps_assign(fx, "device-a");
  dps_hub_connect(fx, "device-a");

  char before[64];
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &fx->custom, "c/{deviceId}/t", before, sizeof(before), NULL),
      AZ_IOT_OK);
  assert_string_equal(before, "c/device-a/t");

  az_iot_mock_mqtt_client* first_hub = az_iot_mock_mqtt_adapter_last_client();
  assert_int_equal(az_iot_connection_client_request_reprovision(&fx->connection), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(first_hub));
  (void)az_iot_connection_client_do_work(&fx->connection, 0);

  char out[64];
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &fx->custom, "c/{deviceId}/t", out, sizeof(out), NULL),
      AZ_IOT_ERR_NOT_CONNECTED);

  az_iot_test_make_retry_due_now(&fx->connection);
  (void)az_iot_connection_client_do_work(&fx->connection, 0);
  /* The retry goes to DPS, not to the hub it had. */
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->connection, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_CONNECTING);
  dps_assign(fx, "device-b");
  dps_hub_connect(fx, "device-b");

  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_format_topic(
          &fx->custom, "c/{deviceId}/t", out, sizeof(out), NULL),
      AZ_IOT_OK);
  assert_string_equal(out, "c/device-b/t");

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  az_iot_mqttv5_custom_topic_message message = { .topic = before };
  send_record record = { 0 };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_publish(&fx->custom, &message, on_send, &record),
      AZ_IOT_OK);
  const az_iot_mock_call* sent = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(sent);
  assert_string_equal(sent->topic, "c/device-a/t");
}

/* publish() does not expand `{deviceId}`: a template passed as a topic is sent verbatim. */
static void publish_does_not_expand_the_device_id_variable(void** state)
{
  fixture* test = (fixture*)*state;
  connect_and_init(test);

  assert_int_equal(publish_topic(test, "c/{deviceId}/t"), AZ_IOT_OK);
  assert_non_null(find_publish(test, "c/{deviceId}/t"));
}

/* ---- Subscribe and receive ---------------------------------------------- */

#define FILTER "c/{deviceId}/cmd/#"
#define FILTER_EXPANDED "c/" DEVICE_ID "/cmd/#"

typedef struct receive_record
{
  int messages;
  char topic[128];
  char payload[64];
  bool payload_null;
  az_iot_mqtt_qos qos;
  bool retain;
  char response_topic[64];
  bool response_topic_null;
  uint8_t correlation_data[16];
  size_t correlation_data_len;
  char user_property[64]; /* "key=value" of the first, "" if none */
  char content_type[64];
  uint8_t payload_format_indicator;
  uint32_t message_expiry_seconds;

  int results;
  az_iot_subscription_operation operation;
  char filter[300];
  az_iot_result status;
  int32_t reason_code;
  char reason[64];
} receive_record;

static receive_record g_received;
static receive_record g_other; /* A second subscription's messages. */

static void copy_or_flag(char* out, size_t out_size, const char* in, bool* was_null)
{
  if (was_null)
  {
    *was_null = in == NULL;
  }
  (void)snprintf(out, out_size, "%s", in ? in : "");
}

static void on_message(const az_iot_mqttv5_custom_topic_received_message* message, void* user_ctx)
{
  receive_record* r = (receive_record*)user_ctx;
  r->messages++;
  copy_or_flag(r->topic, sizeof(r->topic), message->topic, NULL);
  r->payload_null = message->payload == NULL;
  (void)snprintf(
      r->payload,
      sizeof(r->payload),
      "%.*s",
      (int)message->payload_len,
      message->payload != NULL ? (const char*)message->payload : "");
  r->qos = message->qos;
  r->retain = message->retain;
  copy_or_flag(
      r->response_topic,
      sizeof(r->response_topic),
      message->response_topic,
      &r->response_topic_null);
  r->correlation_data_len = message->correlation_data_len;
  if (message->correlation_data != NULL
      && message->correlation_data_len <= sizeof(r->correlation_data))
  {
    memcpy(r->correlation_data, message->correlation_data, message->correlation_data_len);
  }
  size_t cursor = 0;
  az_iot_mqtt_user_property_view property;
  r->user_property[0] = '\0';
  if (az_iot_mqtt_user_properties_next(&message->user_properties, &cursor, &property) == AZ_IOT_OK)
  {
    (void)snprintf(
        r->user_property,
        sizeof(r->user_property),
        "%.*s=%.*s",
        (int)property.key_len,
        property.key,
        (int)property.value_len,
        property.value);
  }
  copy_or_flag(r->content_type, sizeof(r->content_type), message->content_type, NULL);
  r->payload_format_indicator = message->payload_format_indicator;
  r->message_expiry_seconds = message->message_expiry_seconds;
}

static void on_subscription(
    const az_iot_mqttv5_custom_topic_subscription_result* result,
    void* user_ctx)
{
  receive_record* r = (receive_record*)user_ctx;
  r->results++;
  r->operation = result->operation;
  (void)snprintf(r->filter, sizeof(r->filter), "%s", result->topic_filter);
  r->status = result->status;
  r->reason_code = result->reason_code;
  (void)snprintf(
      r->reason,
      sizeof(r->reason),
      "%.*s",
      result->reason_string ? (int)result->reason_string_len : 0,
      result->reason_string ? result->reason_string : "");
}

static az_iot_mqttv5_custom_topic_client_options receive_options(void)
{
  az_iot_mqttv5_custom_topic_client_options options
      = az_iot_mqttv5_custom_topic_client_options_default();
  options.on_subscription = on_subscription;
  options.user_ctx = &g_received;
  return options;
}

/* Subscribes test->custom to @p filter, its messages recorded in g_received. */
static az_iot_result subscribe_to(fixture* test, const char* filter, az_iot_mqtt_qos qos)
{
  return az_iot_mqttv5_custom_topic_client_subscribe(
      &test->custom, filter, qos, on_message, &g_received);
}

static int setup_receive(void** state)
{
  memset(&g_received, 0, sizeof(g_received));
  memset(&g_other, 0, sizeof(g_other));
  fixture* test = (fixture*)calloc(1, sizeof(*test));
  assert_non_null(test);

  az_iot_connection_client_options options = { 0 };
  options.iothub_hostname = "broker.example";
  options.port = 8883;
  options.device_id = DEVICE_ID;
  options.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  options.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  options.reconnection_policy.initial_delay_ms = 1000;
  options.reconnection_policy.max_delay_ms = 1000;
  options.limits.max_persistent_subscriptions = 60;
  options.workspace_size = az_iot_connection_client_get_workspace_size(&options.limits);
  test->workspace = malloc(options.workspace_size);
  assert_non_null(test->workspace);
  options.workspace = (uint8_t*)test->workspace;
  assert_int_equal(az_iot_test_connection_client_init(&test->connection, &options), AZ_IOT_OK);
  const az_iot_mqttv5_custom_topic_client_options receiving = receive_options();
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&test->custom, &test->connection, &receiving),
      AZ_IOT_OK);
  *state = test;
  return 0;
}

static void pump(fixture* test) { (void)az_iot_connection_client_do_work(&test->connection, 0); }

static uint16_t last_packet_id(fixture* test, az_iot_mock_call_kind kind, const char* topic)
{
  size_t count = az_iot_mock_mqtt_client_call_count(test->mock);
  for (size_t i = count; i > 0; --i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(test->mock, i - 1);
    if (call->kind == kind && strcmp(call->topic, topic) == 0)
    {
      return call->packet_id;
    }
  }
  return 0;
}

static void ack(
    fixture* test,
    az_iot_mqtt_event_kind kind,
    const char* topic,
    az_iot_result status,
    int32_t reason_code,
    const char* reason)
{
  uint16_t packet_id = last_packet_id(
      test,
      kind == AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK ? AZ_IOT_MOCK_CALL_SUBSCRIBE
                                            : AZ_IOT_MOCK_CALL_UNSUBSCRIBE,
      topic);
  assert_int_not_equal(packet_id, 0);
  az_iot_mqtt_event event = { 0 };
  event.kind = kind;
  event.packet_id = packet_id;
  event.status = status;
  event.protocol_code = reason_code;
  event.reason_string = reason;
  event.reason_string_len = reason ? strlen(reason) : 0;
  assert_true(az_iot_mock_mqtt_client_inject_event(test->mock, &event));
  pump(test);
}

static void inject_message(fixture* test, const az_iot_mqtt_message* message)
{
  az_iot_mqtt_event event = { 0 };
  event.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  event.message = message;
  assert_true(az_iot_mock_mqtt_client_inject_event(test->mock, &event));
  pump(test);
}

static void inject_on(fixture* test, const char* topic)
{
  az_iot_mqtt_message message = { 0 };
  message.topic = topic;
  inject_message(test, &message);
}

static size_t calls_on(fixture* test, az_iot_mock_call_kind kind, const char* topic)
{
  size_t n = 0;
  for (size_t i = 0; i < az_iot_mock_mqtt_client_call_count(test->mock); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(test->mock, i);
    n += call->kind == kind && strcmp(call->topic, topic) == 0 ? 1u : 0u;
  }
  return n;
}

static void subscribe_granted(fixture* test, const char* filter, const char* expanded)
{
  assert_int_equal(subscribe_to(test, filter, AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  ack(test, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, expanded, AZ_IOT_OK, 1, NULL);
}

/* The Subscription Identifier of the last SUBSCRIBE of @p topic. */
static uint32_t identifier_of(fixture* test, const char* topic)
{
  const az_iot_mock_call* found = NULL;
  for (size_t i = az_iot_mock_mqtt_client_call_count(test->mock); i > 0 && found == NULL; --i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(test->mock, i - 1);
    if (call->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE && strcmp(call->topic, topic) == 0)
    {
      found = call;
    }
  }
  if (found == NULL)
  {
    fail_msg("no SUBSCRIBE of '%s'", topic);
  }
  return found->subscription_identifier;
}

static void inject_with_identifiers(
    fixture* test,
    const char* topic,
    const uint32_t* identifiers,
    size_t count)
{
  az_iot_mqtt_message message = { 0 };
  message.topic = topic;
  assert_true(count <= AZ_IOT_MQTT_MAX_SUBSCRIPTION_IDENTIFIERS);
  memcpy(message.subscription_identifiers, identifiers, count * sizeof(uint32_t));
  message.subscription_identifier_count = count;
  inject_message(test, &message);
}

/* Drops the session and delivers the next one's CONNACK, with @p session_present. */
static void drop_and_deliver_connack(fixture* test, bool session_present)
{
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(test->mock));
  pump(test);
  az_iot_test_make_retry_due_now(&test->connection);
  pump(test);
  test->mock = az_iot_mock_mqtt_adapter_last_client();

  az_iot_mqtt_event connected = { 0 };
  connected.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connected.status = AZ_IOT_OK;
  connected.session_present = session_present;
  assert_true(az_iot_mock_mqtt_client_inject_event(test->mock, &connected));
  pump(test);
}

/* Grants the presence filter and answers the birth, so the registry sends what it owes. */
static void finish_presence(fixture* test)
{
  ack(test, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, "ih/" DEVICE_ID "/dev/#", AZ_IOT_OK, 1, NULL);

  const az_iot_mock_call* birth = find_publish(test, "ih/" DEVICE_ID "/srv");
  assert_non_null(birth);
  az_iot_mqtt_user_property type = { "type", "birth-ack:1" };
  az_iot_mqtt_message message = { 0 };
  message.topic = "ih/" DEVICE_ID "/dev/presence";
  message.correlation_data = birth->correlation_data;
  message.correlation_data_len = birth->correlation_data_len;
  message.user_properties = az_iot_mqtt_user_properties_from_array(&type, 1);
  inject_message(test, &message);
  assert_int_equal(
      az_iot_connection_client_get_state(&test->connection, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

/* Drops the session and completes the next one's CONNACK, with @p session_present, and birth. */
static void reconnect(fixture* test, bool session_present)
{
  drop_and_deliver_connack(test, session_present);
  finish_presence(test);
}

/* The filter is sent with the device id when connected, and the grant is reported as given. */
static void subscribe_sends_the_filter_and_reports_the_grant(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);

  assert_int_equal(subscribe_to(test, FILTER, AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  const az_iot_mock_call* sent
      = az_iot_mock_mqtt_client_last_of(test->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sent);
  assert_string_equal(sent->topic, FILTER_EXPANDED);
  assert_int_equal(sent->qos, AZ_IOT_MQTT_QOS_1);
  assert_int_equal(g_received.results, 0);

  ack(test, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, FILTER_EXPANDED, AZ_IOT_OK, 0, NULL);
  assert_int_equal(g_received.results, 1);
  assert_string_equal(g_received.filter, FILTER);
  assert_int_equal(g_received.operation, AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE);
  assert_int_equal(g_received.status, AZ_IOT_OK);
  assert_int_equal(g_received.reason_code, 0); /* granted at QoS 0 */

  /* The same filter again at the same QoS sends nothing; another QoS is sent again. */
  az_iot_mock_mqtt_client_clear_calls(test->mock);
  assert_int_equal(subscribe_to(test, FILTER, AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 0);
  assert_int_equal(subscribe_to(test, FILTER, AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 1);
}

/* A filter subscribed before open() is sent once the session is up, after the birth. */
static void subscribe_before_open_is_sent_when_the_session_is_up(void** state)
{
  fixture* test = (fixture*)*state;
  assert_int_equal(subscribe_to(test, FILTER, AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  open_v5(test);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 1);
  ack(test, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, FILTER_EXPANDED, AZ_IOT_OK, 1, NULL);
  assert_int_equal(g_received.results, 1);
}

/* A refusal is reported with its reason; the connection stays up, the filter is dropped and is not
 * sent on the next session, while a granted one is. */
static void a_refused_subscription_is_reported_and_not_restored(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, "granted/#", "granted/#");
  assert_int_equal(subscribe_to(test, "refused/#", AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  ack(test,
      AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK,
      "refused/#",
      AZ_IOT_ERR_SUBSCRIPTION_REFUSED,
      0x87,
      "not authorized");

  assert_int_equal(g_received.results, 2);
  assert_string_equal(g_received.filter, "refused/#");
  assert_int_equal(g_received.status, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(g_received.reason_code, 0x87);
  assert_string_equal(g_received.reason, "not authorized");
  assert_int_equal(
      az_iot_connection_client_get_state(&test->connection, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, "refused/#"),
      AZ_IOT_ERR_NOT_FOUND);

  reconnect(test, false);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, "granted/#"), 1);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, "refused/#"), 0);
  /* The restored filter's grant is reported again. */
  ack(test, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, "granted/#", AZ_IOT_OK, 1, NULL);
  assert_int_equal(g_received.results, 3);
  assert_string_equal(g_received.filter, "granted/#");
}

/* A SUBSCRIBE that failed without a refusal stays pending; subscribing again sends it again at the
 * next do_work().
 */
static void subscribing_again_after_a_failure_sends_the_subscribe_again(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  assert_int_equal(subscribe_to(test, FILTER, AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  ack(test, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, FILTER_EXPANDED, AZ_IOT_ERR_MQTT, 0, NULL);
  assert_int_equal(g_received.status, AZ_IOT_ERR_MQTT);

  az_iot_mock_mqtt_client_clear_calls(test->mock);
  assert_int_equal(subscribe_to(test, FILTER, AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 0);
  pump(test);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 1);
  ack(test, AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK, FILTER_EXPANDED, AZ_IOT_OK, 1, NULL);
  assert_int_equal(g_received.status, AZ_IOT_OK);
}

/* A restoring SUBSCRIBE the adapter cannot write is reported with no reason code and dropped;
 * subscribing again restores it. */
static void a_subscription_the_sdk_cannot_send_is_reported_and_dropped(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);

  drop_and_deliver_connack(test, false);
  az_iot_mock_mqtt_client_set_next_result(test->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
  finish_presence(test);

  assert_int_equal(g_received.results, 2);
  assert_int_equal(g_received.status, AZ_IOT_ERR_MQTT);
  assert_int_equal(g_received.reason_code, 0);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, FILTER), AZ_IOT_ERR_NOT_FOUND);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);
  assert_int_equal(g_received.status, AZ_IOT_OK);
}

/* A session the broker kept still holds the filter: nothing is sent again. */
static void a_kept_session_is_not_subscribed_again(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);

  reconnect(test, true);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 0);
  assert_int_equal(g_received.results, 1);
}

/* Every field and property of a message on a subscribed filter reaches the app. */
static void a_message_reaches_the_app_with_its_properties(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);

  static const uint8_t correlation[] = { 1, 2, 3 };
  az_iot_mqtt_user_property property = { "k", "v" };
  az_iot_mqtt_message message = { 0 };
  message.topic = "c/" DEVICE_ID "/cmd/reboot";
  message.payload = (const uint8_t*)"now";
  message.payload_len = 3;
  message.qos = AZ_IOT_MQTT_QOS_1;
  message.retain = true;
  message.response_topic = "c/" DEVICE_ID "/reply";
  message.correlation_data = correlation;
  message.correlation_data_len = sizeof(correlation);
  message.user_properties = az_iot_mqtt_user_properties_from_array(&property, 1);
  message.content_type = "text/plain";
  message.payload_format_indicator = 1;
  message.message_expiry_seconds = 30;
  inject_message(test, &message);

  assert_int_equal(g_received.messages, 1);
  assert_string_equal(g_received.topic, "c/" DEVICE_ID "/cmd/reboot");
  assert_string_equal(g_received.payload, "now");
  assert_int_equal(g_received.qos, AZ_IOT_MQTT_QOS_1);
  assert_true(g_received.retain);
  assert_string_equal(g_received.response_topic, "c/" DEVICE_ID "/reply");
  assert_int_equal(g_received.correlation_data_len, sizeof(correlation));
  assert_memory_equal(g_received.correlation_data, correlation, sizeof(correlation));
  assert_string_equal(g_received.user_property, "k=v");
  assert_string_equal(g_received.content_type, "text/plain");
  assert_int_equal(g_received.payload_format_indicator, 1);
  assert_int_equal(g_received.message_expiry_seconds, 30);

  /* Absent properties stay absent. */
  inject_on(test, "c/" DEVICE_ID "/cmd/x");
  assert_int_equal(g_received.messages, 2);
  assert_false(g_received.retain);
  assert_true(g_received.payload_null);
  assert_true(g_received.response_topic_null);
  assert_int_equal(g_received.correlation_data_len, 0);
  assert_string_equal(g_received.user_property, "");
}

/* Only topics a live filter matches are delivered; never the SDK's own, even when named by an app
 * subscription's identifier. Without identifiers, each matching filter gets the message. */
static void only_messages_on_live_filters_are_delivered(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, "#", "#");
  subscribe_granted(test, "$share/workers/jobs/+", "$share/workers/jobs/+");

  inject_on(test, "ih/" DEVICE_ID "/dev/unknown");
  inject_with_identifiers(
      test, "ih/" DEVICE_ID "/dev/unknown", (const uint32_t[]){ identifier_of(test, "#") }, 1);
  inject_on(test, "$other/x");
  assert_int_equal(g_received.messages, 0);
  inject_on(test, "jobs/1");
  assert_int_equal(g_received.messages, 2);
  assert_string_equal(g_received.topic, "jobs/1");

  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, "#"), AZ_IOT_OK);
  inject_on(test, "other/x");
  assert_int_equal(g_received.messages, 2);
  inject_on(test, "jobs/2");
  assert_int_equal(g_received.messages, 3);
}

/* unsubscribe() sends UNSUBSCRIBE with the device id; deinit() does it for every filter. */
static void unsubscribe_and_deinit_withdraw_filters(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);
  subscribe_granted(test, "other/+", "other/+");
  uint32_t const other = identifier_of(test, "other/+");

  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, FILTER), AZ_IOT_OK);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, FILTER_EXPANDED), 1);
  inject_on(test, "c/" DEVICE_ID "/cmd/x");
  assert_int_equal(g_received.messages, 0);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, FILTER), AZ_IOT_ERR_NOT_FOUND);

  az_iot_mqttv5_custom_topic_client_deinit(&test->custom);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, "other/+"), 1);
  inject_on(test, "other/x");
  inject_with_identifiers(test, "other/x", (const uint32_t[]){ other }, 1);
  assert_int_equal(g_received.messages, 0);
}

static void invalid_filters_are_rejected(void** state)
{
  fixture* test = (fixture*)*state;
  char too_long[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 2];
  memset(too_long, 'a', sizeof(too_long) - 1);
  too_long[sizeof(too_long) - 1] = '\0';
  static const char* const invalid[] = {
    "",
    "ih/x",
    "ih/#",
    "ih",
    "$SYS/x",
    "a/b#",
    "a/#/b",
    "a+/b",
    "a/+b",
    "$share//x",
    "$share/g",
    "$share/g/",
    "$share/g+/x",
    "$share/g/ih/x",
    "$share/\xC0\xAF/a",
    "{deviceid}/x",
    "a/{x}",
    "\xC0\xAF/x",
    "1/2/3/4/5/6/7/8/9/10/11/12/13/14/15/16",
  };
  for (size_t i = 0; i < ARRAY_SIZE(invalid); ++i)
  {
    assert_int_equal(subscribe_to(test, invalid[i], AZ_IOT_MQTT_QOS_0), AZ_IOT_ERR_INVALID_ARG);
  }
  assert_int_equal(subscribe_to(test, too_long, AZ_IOT_MQTT_QOS_0), AZ_IOT_ERR_INVALID_ARG);
  too_long[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN] = '\0';
  assert_int_equal(subscribe_to(test, too_long, AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
  assert_int_equal(subscribe_to(test, "a", (az_iot_mqtt_qos)2), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          NULL, "a", AZ_IOT_MQTT_QOS_0, on_message, &g_received),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(subscribe_to(test, NULL, AZ_IOT_MQTT_QOS_0), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &test->custom, "a", AZ_IOT_MQTT_QOS_0, NULL, &g_received),
      AZ_IOT_ERR_INVALID_ARG);

  static const char* const valid[] = {
    "#",
    "+",
    "+/x/#",
    "a/+/b/#",
    "$share/g/a/#",
    "{deviceId}/#",
    "1/2/3/4/5/6/7/8/9/10/11/12/13/14/15",
  };
  for (size_t i = 0; i < ARRAY_SIZE(valid); ++i)
  {
    assert_int_equal(subscribe_to(test, valid[i], AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
  }
}

/* Another client on the same connection receives on its own subscriptions. */
static void several_clients_receive_on_one_connection(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, "a/#", "a/#");
  az_iot_mqttv5_custom_topic_client second;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&second, &test->connection, NULL), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &second, "b/#", AZ_IOT_MQTT_QOS_1, on_message, &g_other),
      AZ_IOT_OK);

  inject_on(test, "b/1");
  assert_int_equal(g_received.messages, 0);
  assert_int_equal(g_other.messages, 1);
  inject_on(test, "a/1");
  assert_int_equal(g_received.messages, 1);
  assert_int_equal(g_other.messages, 1);

  az_iot_mqttv5_custom_topic_client_deinit(&second);
  inject_on(test, "b/2");
  assert_int_equal(g_other.messages, 1);
}

/* The SUBSCRIBE carries the identifier of its subscription; the SDK's own filters carry none. */
static void each_subscription_is_sent_with_its_own_identifier(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  const az_iot_mock_call* presence
      = az_iot_mock_mqtt_client_last_of(test->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(presence);
  assert_string_equal(presence->topic, "ih/" DEVICE_ID "/dev/#");
  assert_int_equal(presence->subscription_identifier, 0);

  subscribe_granted(test, "a/#", "a/#");
  subscribe_granted(test, "a/+", "a/+");
  uint32_t const hash = identifier_of(test, "a/#");
  uint32_t const plus = identifier_of(test, "a/+");
  assert_int_not_equal(hash, 0);
  assert_int_not_equal(plus, 0);
  assert_int_not_equal(hash, plus);

  /* A new session sends the same one again. */
  reconnect(test, false);
  assert_int_equal(identifier_of(test, "a/#"), hash);
  assert_int_equal(identifier_of(test, "a/+"), plus);
}

/* Overlapping filters each get the copies the broker sent for them, named by identifier. */
static void overlapping_subscriptions_each_get_their_own_copy(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, "a/#", "a/#");
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &test->custom, "a/+", AZ_IOT_MQTT_QOS_1, on_message, &g_other),
      AZ_IOT_OK);
  uint32_t const hash = identifier_of(test, "a/#");
  uint32_t const plus = identifier_of(test, "a/+");

  inject_with_identifiers(test, "a/x", (const uint32_t[]){ hash }, 1);
  assert_int_equal(g_received.messages, 1);
  assert_int_equal(g_other.messages, 0);
  inject_with_identifiers(test, "a/x", (const uint32_t[]){ plus }, 1);
  assert_int_equal(g_received.messages, 1);
  assert_int_equal(g_other.messages, 1);

  /* One copy for both (a broker may merge them): each once, even if named twice. */
  inject_with_identifiers(test, "a/x", (const uint32_t[]){ plus, hash, plus }, 3);
  assert_int_equal(g_received.messages, 2);
  assert_int_equal(g_other.messages, 2);

  /* Named but not matching the topic: dropped. */
  inject_with_identifiers(test, "a/x/y", (const uint32_t[]){ plus }, 1);
  assert_int_equal(g_other.messages, 2);

  /* No identifiers (a broker without them): every matching subscription. */
  inject_on(test, "a/x");
  assert_int_equal(g_received.messages, 3);
  assert_int_equal(g_other.messages, 3);
}

/* One handler per filter on the wire: another client, or another spelling, is refused. */
static void a_filter_with_a_handler_is_not_taken_twice(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);
  az_iot_mqttv5_custom_topic_client second;
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_init(&second, &test->connection, NULL), AZ_IOT_OK);
  az_iot_mock_mqtt_client_clear_calls(test->mock);

  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &second, FILTER, AZ_IOT_MQTT_QOS_1, on_message, &g_other),
      AZ_IOT_ERR_ALREADY_INITIALIZED);
  assert_int_equal(
      subscribe_to(test, FILTER_EXPANDED, AZ_IOT_MQTT_QOS_1), AZ_IOT_ERR_ALREADY_INITIALIZED);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 0);

  /* Once withdrawn, the filter is free for another handler. */
  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, FILTER), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &second, FILTER_EXPANDED, AZ_IOT_MQTT_QOS_1, on_message, &g_other),
      AZ_IOT_OK);
  inject_with_identifiers(
      test, "c/" DEVICE_ID "/cmd/x", (const uint32_t[]){ identifier_of(test, FILTER_EXPANDED) }, 1);
  assert_int_equal(g_received.messages, 0);
  assert_int_equal(g_other.messages, 1);
  az_iot_mqttv5_custom_topic_client_deinit(&second);
}

/* Subscribing again replaces the handler; at the same QoS nothing is sent. */
static void subscribing_again_replaces_the_handler(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);
  uint32_t const id = identifier_of(test, FILTER_EXPANDED);
  az_iot_mock_mqtt_client_clear_calls(test->mock);

  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &test->custom, FILTER, AZ_IOT_MQTT_QOS_1, on_message, &g_other),
      AZ_IOT_OK);
  assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_SUBSCRIBE, FILTER_EXPANDED), 0);
  inject_with_identifiers(test, "c/" DEVICE_ID "/cmd/x", (const uint32_t[]){ id }, 1);
  assert_int_equal(g_received.messages, 0);
  assert_int_equal(g_other.messages, 1);
}

/* A copy the broker sent before an UNSUBSCRIBE is dropped, and so is one whose identifier now
 * names a slot holding a filter that does not match. */
static void late_and_stale_copies_are_dropped(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, "x/#", "x/#");
  uint32_t const id = identifier_of(test, "x/#");
  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, "x/#"), AZ_IOT_OK);
  inject_with_identifiers(test, "x/1", (const uint32_t[]){ id }, 1);
  assert_int_equal(g_received.messages, 0);

  /* The slot is freed and taken by another filter, which gets the same identifier. */
  ack(test, AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK, "x/#", AZ_IOT_OK, 0, NULL);
  subscribe_granted(test, "y/#", "y/#");
  assert_int_equal(identifier_of(test, "y/#"), id);
  inject_with_identifiers(test, "x/2", (const uint32_t[]){ id }, 1);
  assert_int_equal(g_received.messages, 0);
  inject_with_identifiers(test, "y/1", (const uint32_t[]){ id }, 1);
  assert_int_equal(g_received.messages, 1);

  /* An identifier no slot has. */
  inject_with_identifiers(test, "y/2", (const uint32_t[]){ 1000 }, 1);
  assert_int_equal(g_received.messages, 1);
}

typedef struct unsubscribing_handler
{
  fixture* test;
  int calls;
} unsubscribing_handler;

/* Unsubscribes both "a/#" and "a/+" at the first message. */
static void unsubscribe_both(const az_iot_mqttv5_custom_topic_received_message* message, void* ctx)
{
  (void)message;
  unsubscribing_handler* handler = (unsubscribing_handler*)ctx;
  if (handler->calls++ == 0)
  {
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_unsubscribe(&handler->test->custom, "a/#"), AZ_IOT_OK);
    assert_int_equal(
        az_iot_mqttv5_custom_topic_client_unsubscribe(&handler->test->custom, "a/+"), AZ_IOT_OK);
  }
}

/* A handler may unsubscribe during delivery: a subscription withdrawn by then gets nothing. */
static void a_handler_may_unsubscribe_during_delivery(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  unsubscribing_handler first = { test, 0 };
  unsubscribing_handler second = { test, 0 };
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &test->custom, "a/#", AZ_IOT_MQTT_QOS_1, unsubscribe_both, &first),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_custom_topic_client_subscribe(
          &test->custom, "a/+", AZ_IOT_MQTT_QOS_1, unsubscribe_both, &second),
      AZ_IOT_OK);
  uint32_t const hash = identifier_of(test, "a/#");
  uint32_t const plus = identifier_of(test, "a/+");

  inject_with_identifiers(test, "a/x", (const uint32_t[]){ hash, plus }, 2);
  assert_int_equal(first.calls, 1);
  assert_int_equal(second.calls, 0);
  inject_on(test, "a/x");
  assert_int_equal(first.calls + second.calls, 1);
}

/* The broker's per-session limits: 49 filters, 10 of them shared. Re-subscribing one already held
 * does not count twice; an unsubscribed one frees its place. */
static void subscriptions_are_limited_as_the_broker_does(void** state)
{
  fixture* test = (fixture*)*state;
  char filter[32];
  for (int i = 0; i < AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SHARED_SUBSCRIPTIONS; ++i)
  {
    (void)snprintf(filter, sizeof(filter), "$share/g/s%d", i);
    assert_int_equal(subscribe_to(test, filter, AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
  }
  assert_int_equal(
      subscribe_to(test, "$share/g/over", AZ_IOT_MQTT_QOS_0), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(subscribe_to(test, "$share/g/s0", AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);

  for (int i = AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SHARED_SUBSCRIPTIONS;
       i < AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS;
       ++i)
  {
    (void)snprintf(filter, sizeof(filter), "t%d", i);
    assert_int_equal(subscribe_to(test, filter, AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
  }
  assert_int_equal(subscribe_to(test, "over", AZ_IOT_MQTT_QOS_0), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(subscribe_to(test, "t20", AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, "t20"), AZ_IOT_OK);
  assert_int_equal(subscribe_to(test, "over", AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
}

/* A filter whose UNSUBSCRIBE the broker has not acknowledged may still be held, so it counts
 * against the broker's limit until its UNSUBACK. */
static void an_unacknowledged_unsubscribe_still_counts_against_the_limit(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  char filter[32];
  for (int i = 0; i < AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS; ++i)
  {
    (void)snprintf(filter, sizeof(filter), "t%d", i);
    assert_int_equal(subscribe_to(test, filter, AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
  }
  az_iot_mock_mqtt_client_set_next_result(
      test->mock, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, "t0"), AZ_IOT_OK);

  assert_int_equal(subscribe_to(test, "other", AZ_IOT_MQTT_QOS_0), AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  pump(test);
  ack(test, AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK, "t0", AZ_IOT_OK, 0, NULL);
  assert_int_equal(subscribe_to(test, "other", AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
}

/* A filter withdrawn but not yet UNSUBACKed is reclaimed by registering it again, `{deviceId}`
 * expanded or not: no other broker filter is needed, so it fits at the limit. */
static void reclaiming_a_withdrawn_filter_by_its_expansion_fits_at_the_limit(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);
  char filter[32];
  for (int i = 1; i < AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS; ++i)
  {
    (void)snprintf(filter, sizeof(filter), "t%d", i);
    assert_int_equal(subscribe_to(test, filter, AZ_IOT_MQTT_QOS_0), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, FILTER), AZ_IOT_OK);

  assert_int_equal(subscribe_to(test, FILTER_EXPANDED, AZ_IOT_MQTT_QOS_1), AZ_IOT_OK);
  assert_int_equal(subscribe_to(test, "other", AZ_IOT_MQTT_QOS_0), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

/* An UNSUBSCRIBE the broker keeps refusing is given up: the app is told, and the filter no longer
 * counts. */
static void an_unsubscribe_given_up_is_reported_to_the_app(void** state)
{
  fixture* test = (fixture*)*state;
  open_v5(test);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);
  assert_int_equal(az_iot_mqttv5_custom_topic_client_unsubscribe(&test->custom, FILTER), AZ_IOT_OK);

  for (int i = 1; i <= AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES; ++i)
  {
    pump(test);
    assert_int_equal(calls_on(test, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, FILTER_EXPANDED), i);
    assert_int_equal(g_received.results, 1);
    ack(test,
        AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK,
        FILTER_EXPANDED,
        AZ_IOT_ERR_SUBSCRIPTION_REFUSED,
        0x87,
        "denied");
  }

  assert_int_equal(g_received.results, 2);
  assert_int_equal(g_received.operation, AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE);
  assert_string_equal(g_received.filter, FILTER);
  assert_int_equal(g_received.status, AZ_IOT_ERR_SUBSCRIPTION_REFUSED);
  assert_int_equal(g_received.reason_code, 0x87);
  assert_string_equal(g_received.reason, "denied");
  pump(test);
  assert_int_equal(
      calls_on(test, AZ_IOT_MOCK_CALL_UNSUBSCRIBE, FILTER_EXPANDED),
      AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES);
  inject_on(test, "c/" DEVICE_ID "/cmd/x");
  assert_int_equal(g_received.messages, 0);
  subscribe_granted(test, FILTER, FILTER_EXPANDED);
  assert_int_equal(g_received.operation, AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE);
}

static void topic_filters_match_as_mqtt_defines(void** state)
{
  (void)state;
  static const struct
  {
    const char* filter;
    const char* topic;
    bool matches;
  } cases[] = {
    { "a/b", "a/b", true },
    { "a/b", "a/bc", false },
    { "a/b", "a", false },
    { "a/+", "a/b", true },
    { "a/+", "a/", true },
    { "a/+", "a/b/c", false },
    { "+/+", "a/b", true },
    { "a/#", "a", true },
    { "a/#", "a/b/c", true },
    { "a/#", "ab", false },
    { "#", "a/b", true },
    { "#", "$SYS/x", false },
    { "+/x", "$SYS/x", false },
    { "$share/g/a/+", "a/b", true },
    { "$share/g/a/+", "$share/g/a/b", false },
    { "$share/g", "g", false },
  };
  for (size_t i = 0; i < ARRAY_SIZE(cases); ++i)
  {
    if (az_iot_topic_filter__matches(cases[i].filter, cases[i].topic) != cases[i].matches)
    {
      fail_msg("'%s' on '%s'", cases[i].filter, cases[i].topic);
    }
  }
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_setup_teardown(init_contract, setup, teardown),
    cmocka_unit_test_setup_teardown(init_rejects_mqtt_v3_profile, setup_mqtt_v3, teardown),
    cmocka_unit_test_setup_teardown(an_uninitialized_client_is_not_supported, setup, teardown),
    cmocka_unit_test_setup_teardown(publish_sends_the_message_as_given, setup, teardown),
    cmocka_unit_test_setup_teardown(qos_0_completes_before_publish_returns, setup, teardown),
    cmocka_unit_test_setup_teardown(publish_rejects_invalid_arguments, setup, teardown),
    cmocka_unit_test_setup_teardown(
        topics_the_hub_would_refuse_are_rejected_locally, setup, teardown),
    cmocka_unit_test_setup_teardown(
        topics_outside_the_reserved_space_are_accepted, setup, teardown),
    cmocka_unit_test_setup_teardown(topic_length_and_levels_are_bounded, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_puback_reaches_the_callback_unchanged, setup, teardown),
    cmocka_unit_test_setup_teardown(a_disconnect_completes_the_pending_publish, setup, teardown),
    cmocka_unit_test_setup_teardown(publish_before_connect_is_not_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(a_full_puback_table_sends_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(format_topic_expands_every_device_id, setup, teardown),
    cmocka_unit_test_setup_teardown(format_topic_rejects_other_variables, setup, teardown),
    cmocka_unit_test_setup_teardown(format_topic_reports_a_short_buffer, setup, teardown),
    cmocka_unit_test_setup_teardown(format_topic_rejects_invalid_arguments, setup, teardown),
    cmocka_unit_test_setup_teardown(format_topic_needs_a_connection, setup, teardown),
    cmocka_unit_test_setup_teardown(
        format_topic_follows_a_reprovisioned_device_id, setup_dps, teardown_dps),
    cmocka_unit_test_setup_teardown(
        publish_does_not_expand_the_device_id_variable, setup, teardown),
    cmocka_unit_test_setup_teardown(
        subscribe_sends_the_filter_and_reports_the_grant, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        subscribe_before_open_is_sent_when_the_session_is_up, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_subscription_is_reported_and_not_restored, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        subscribing_again_after_a_failure_sends_the_subscribe_again, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        a_subscription_the_sdk_cannot_send_is_reported_and_dropped, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        a_kept_session_is_not_subscribed_again, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        a_message_reaches_the_app_with_its_properties, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        only_messages_on_live_filters_are_delivered, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        unsubscribe_and_deinit_withdraw_filters, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(invalid_filters_are_rejected, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        several_clients_receive_on_one_connection, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        each_subscription_is_sent_with_its_own_identifier, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        overlapping_subscriptions_each_get_their_own_copy, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        a_filter_with_a_handler_is_not_taken_twice, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        subscribing_again_replaces_the_handler, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(late_and_stale_copies_are_dropped, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        a_handler_may_unsubscribe_during_delivery, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        subscriptions_are_limited_as_the_broker_does, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        an_unacknowledged_unsubscribe_still_counts_against_the_limit, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        reclaiming_a_withdrawn_filter_by_its_expansion_fits_at_the_limit, setup_receive, teardown),
    cmocka_unit_test_setup_teardown(
        an_unsubscribe_given_up_is_reported_to_the_app, setup_receive, teardown),
    cmocka_unit_test(topic_filters_match_as_mqtt_defines),
  };
  return cmocka_run_group_tests_name("mqttv5_custom_topic_client", tests, NULL, NULL);
}
