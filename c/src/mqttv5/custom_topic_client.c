// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "azure/iot/mqttv5/az_iot_custom_topic_client.h"

#include "internal/connection_client_internal.h"
#include "internal/log_internal.h"
#include "internal/span_writer.h"
#include "internal/topic_template.h"

/** @brief First topic level the SDK's own mqttv5 traffic uses; never a custom topic. */
#define RESERVED_FIRST_LEVEL "ih"

/** @brief Inbound prefix of every custom topic: the SDK's own prefixes are longer, so they win. */
#define ANY_TOPIC_PREFIX ""

/**
 * @brief Length of the well-formed UTF-8 sequence at @p s, or 0 if it is malformed.
 *
 * Rejects overlong forms, surrogates and code points above U+10FFFF.
 */
static size_t utf8_sequence_length(const uint8_t* s);

/** @brief Whether the first level of @p topic is the SDK's own. */
static bool is_reserved_topic(const char* topic);

/**
 * @brief Whether @p name can be published to (@p is_filter false) or subscribed to (true: `+` and
 * `#` allowed as whole levels, `#` last).
 *
 * Catches locally what the hub would refuse anyway, some of it by closing the connection.
 */
static bool is_valid_name(const char* name, bool is_filter);

/** @brief Whether @p topic_filter is valid for az_iot_mqttv5_custom_topic_client_subscribe(). */
static bool is_valid_topic_filter(const char* topic_filter);

/** @brief An az_iot_inbound_handler_callback: hands a message on a live filter to the app. */
static void deliver_message(void* user_ctx, const az_iot_mqtt_message* message);

/** @brief An az_iot_subscription_result_callback: hands a subscription result to the app. */
static void report_subscription_result(
    az_iot_subscription_operation operation,
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner);

AZ_NODISCARD az_iot_mqttv5_custom_topic_client_options
az_iot_mqttv5_custom_topic_client_options_default(void)
{
  az_iot_mqttv5_custom_topic_client_options options = { 0 };
  return options;
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_init(
    az_iot_mqttv5_custom_topic_client* client,
    az_iot_connection_client* conn,
    const az_iot_mqttv5_custom_topic_client_options* options)
{
  if (client == NULL || conn == NULL)
  {
    AZ_IOT_LOG_ERROR(AZ_IOT_LOG_COMPONENT_MQTTV5_CUSTOM_TOPIC, "init: invalid arguments");
    return AZ_IOT_ERR_INVALID_ARG;
  }

  memset(client, 0, sizeof(*client));
  az_iot_result result
      = az_iot_connection_client__require_profile(conn, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
  if (result != AZ_IOT_OK)
  {
    return result;
  }
  if (options != NULL && options->on_message != NULL)
  {
    result = az_iot_connection_client__register_inbound_handler(
        conn, ANY_TOPIC_PREFIX, deliver_message, client);
    if (result != AZ_IOT_OK)
    {
      AZ_IOT_LOG_ERROR(
          AZ_IOT_LOG_COMPONENT_MQTTV5_CUSTOM_TOPIC,
          "init: cannot receive: another client on this connection does, or every inbound handler "
          "is taken");
      az_iot_connection_client__release_profile(conn);
      return result;
    }
    client->_internal.options = *options;
  }

  client->_internal.conn = conn;
  return AZ_IOT_OK;
}

void az_iot_mqttv5_custom_topic_client_deinit(az_iot_mqttv5_custom_topic_client* client)
{
  if (client)
  {
    if (client->_internal.conn != NULL)
    {
      (void)az_iot_connection_client__remove_subscriptions_for(client->_internal.conn, client);
      (void)az_iot_connection_client__unregister_inbound_handlers(client->_internal.conn, client);
    }
    az_iot_connection_client__release_profile(client->_internal.conn);
    memset(client, 0, sizeof(*client));
  }
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_subscribe(
    az_iot_mqttv5_custom_topic_client* client,
    const char* topic_filter,
    az_iot_mqtt_qos qos)
{
  if (client == NULL || topic_filter == NULL
      || (qos != AZ_IOT_MQTT_QOS_0 && qos != AZ_IOT_MQTT_QOS_1))
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (client->_internal.conn == NULL || client->_internal.options.on_message == NULL)
  {
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  if (!is_valid_topic_filter(topic_filter))
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_CUSTOM_TOPIC,
        "subscribe: invalid topic filter; see az_iot_mqttv5_custom_topic_client_subscribe()");
    return AZ_IOT_ERR_INVALID_ARG;
  }

  /* The broker's limits are per session, so every custom topic client on the connection counts,
   * and so does a withdrawn filter the broker may still hold until its UNSUBACK. */
  bool const shared = az_iot_topic_filter__skip_share(topic_filter) != topic_filter;
  if (az_iot_connection_client__count_subscriptions_in_use(
          client->_internal.conn, AZ_IOT_CONNECTION_PROFILE_MQTT_V5, NULL, topic_filter)
          >= AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS
      || (shared
          && az_iot_connection_client__count_subscriptions_in_use(
                 client->_internal.conn,
                 AZ_IOT_CONNECTION_PROFILE_MQTT_V5,
                 AZ_IOT_TOPIC_FILTER_SHARE_PREFIX,
                 topic_filter)
              >= AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SHARED_SUBSCRIPTIONS))
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_CUSTOM_TOPIC,
        "subscribe: '%s' is over the broker's limit of %d subscriptions (%d shared)",
        topic_filter,
        AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS,
        AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SHARED_SUBSCRIPTIONS);
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }

  return az_iot_connection_client__add_subscription_on_connect(
      client->_internal.conn,
      topic_filter,
      qos,
      client,
      AZ_IOT_SUBSCRIPTION_FAILS_SELF,
      report_subscription_result);
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_unsubscribe(
    az_iot_mqttv5_custom_topic_client* client,
    const char* topic_filter)
{
  if (client == NULL || topic_filter == NULL)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (client->_internal.conn == NULL)
  {
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  return az_iot_connection_client__remove_subscription(
      client->_internal.conn, client, topic_filter);
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_format_topic(
    const az_iot_mqttv5_custom_topic_client* client,
    const char* topic_template,
    char* out,
    size_t out_size,
    size_t* out_len)
{
  if (client == NULL || topic_template == NULL || out == NULL || out_size == 0
      || out_size > INT32_MAX)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (client->_internal.conn == NULL)
  {
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  /* On a DPS connection the device id is settled only once assigned. */
  if (!az_iot_connection_client__is_connected(client->_internal.conn))
  {
    return AZ_IOT_ERR_NOT_CONNECTED;
  }
  const char* device_id = az_iot_connection_client__device_id(client->_internal.conn);
  if (!is_nonempty_cstr(device_id))
  {
    return AZ_IOT_ERR_NOT_CONNECTED;
  }

  return az_iot_topic_template__expand(topic_template, device_id, out, out_size, out_len);
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_publish(
    az_iot_mqttv5_custom_topic_client* client,
    const az_iot_mqttv5_custom_topic_message* message,
    az_iot_mqttv5_custom_topic_publish_callback callback,
    void* user_ctx)
{
  if (client == NULL || message == NULL || callback == NULL
      || (message->payload_len > 0 && message->payload == NULL)
      || (message->user_properties_count > 0 && message->user_properties == NULL)
      || (message->qos != AZ_IOT_MQTT_QOS_0 && message->qos != AZ_IOT_MQTT_QOS_1))
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (client->_internal.conn == NULL)
  {
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  if (!is_valid_name(message->topic, false))
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_CUSTOM_TOPIC,
        "publish: invalid topic; see az_iot_mqttv5_custom_topic_message::topic");
    return AZ_IOT_ERR_INVALID_ARG;
  }
  for (size_t i = 0; i < message->user_properties_count; ++i)
  {
    if (!is_nonempty_cstr(message->user_properties[i].key)
        || message->user_properties[i].value == NULL)
    {
      return AZ_IOT_ERR_INVALID_ARG;
    }
  }

  az_iot_mqtt_message mqtt_message = { 0 };
  mqtt_message.topic = message->topic;
  mqtt_message.payload = message->payload;
  mqtt_message.payload_len = message->payload_len;
  mqtt_message.qos = message->qos;
  mqtt_message.content_type = message->content_type;
  mqtt_message.user_properties = az_iot_mqtt_user_properties_from_array(
      message->user_properties, message->user_properties_count);
  mqtt_message.message_expiry_seconds = message->message_expiry_seconds;
  return az_iot_connection_client__publish_with_result(
      client->_internal.conn, client, &mqtt_message, callback, user_ctx, NULL);
}

static void deliver_message(void* user_ctx, const az_iot_mqtt_message* message)
{
  az_iot_mqttv5_custom_topic_client* client = (az_iot_mqttv5_custom_topic_client*)user_ctx;
  /* Unsubscribed filters can still have messages on the way; the SDK's own topics that no feature
   * client handles land here too. */
  if (is_reserved_topic(message->topic)
      || !az_iot_connection_client__subscription_matches_topic(
          client->_internal.conn, client, message->topic))
  {
    AZ_IOT_LOG_DEBUGF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_CUSTOM_TOPIC,
        "dropping a message on '%s': no subscription of this client matches it",
        message->topic);
    return;
  }

  az_iot_mqttv5_custom_topic_received_message received = { 0 };
  received.topic = message->topic;
  received.payload = message->payload_len > 0 ? message->payload : NULL;
  received.payload_len = message->payload_len;
  received.qos = message->qos;
  received.retain = message->retain;
  received.response_topic = message->response_topic;
  received.correlation_data = message->correlation_data;
  received.correlation_data_len
      = message->correlation_data != NULL ? message->correlation_data_len : 0;
  received.user_properties = message->user_properties;
  received.content_type = message->content_type;
  received.payload_format_indicator = message->payload_format_indicator;
  received.message_expiry_seconds = message->message_expiry_seconds;
  client->_internal.options.on_message(&received, client->_internal.options.user_ctx);
}

static void report_subscription_result(
    az_iot_subscription_operation operation,
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  const az_iot_mqttv5_custom_topic_client* client = (const az_iot_mqttv5_custom_topic_client*)owner;
  if (client->_internal.options.on_subscription == NULL)
  {
    return;
  }
  az_iot_mqttv5_custom_topic_subscription_result result = { 0 };
  result.operation = operation;
  result.topic_filter = topic_filter;
  result.status = reason;
  result.reason_code = protocol_code;
  result.reason_string = reason_string;
  result.reason_string_len = reason_string_len;
  client->_internal.options.on_subscription(&result, client->_internal.options.user_ctx);
}

static size_t utf8_sequence_length(const uint8_t* s)
{
  if (s[0] < 0x80)
  {
    return 1;
  }
  size_t len;
  uint32_t code_point;
  uint32_t minimum;
  if ((s[0] & 0xE0) == 0xC0)
  {
    len = 2;
    code_point = s[0] & 0x1Fu;
    minimum = 0x80;
  }
  else if ((s[0] & 0xF0) == 0xE0)
  {
    len = 3;
    code_point = s[0] & 0x0Fu;
    minimum = 0x800;
  }
  else if ((s[0] & 0xF8) == 0xF0)
  {
    len = 4;
    code_point = s[0] & 0x07u;
    minimum = 0x10000;
  }
  else
  {
    return 0;
  }
  for (size_t i = 1; i < len; ++i)
  {
    if ((s[i] & 0xC0) != 0x80)
    {
      return 0;
    }
    code_point = (code_point << 6) | (s[i] & 0x3Fu);
  }
  if (code_point < minimum || code_point > 0x10FFFF
      || (code_point >= 0xD800 && code_point <= 0xDFFF))
  {
    return 0;
  }
  return len;
}

static bool is_reserved_topic(const char* topic)
{
  const size_t first_level_len = strcspn(topic, "/");
  return first_level_len == sizeof(RESERVED_FIRST_LEVEL) - 1
      && memcmp(topic, RESERVED_FIRST_LEVEL, first_level_len) == 0;
}

static bool is_valid_name(const char* name, bool is_filter)
{
  if (!is_nonempty_cstr(name) || is_reserved_topic(name))
  {
    return false;
  }

  size_t length = 0;
  size_t levels = 1;
  const uint8_t* cursor = (const uint8_t*)name;
  while (*cursor != '\0')
  {
    if (*cursor == '+' || *cursor == '#')
    {
      bool const level_starts = cursor == (const uint8_t*)name || cursor[-1] == '/';
      bool const level_ends = cursor[1] == '\0' || (*cursor == '+' && cursor[1] == '/');
      if (!is_filter || !level_starts || !level_ends)
      {
        return false;
      }
    }
    if (*cursor == '/')
    {
      ++levels;
    }
    const size_t sequence = utf8_sequence_length(cursor);
    if (sequence == 0)
    {
      return false;
    }
    length += sequence;
    cursor += sequence;
    if (length > AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN)
    {
      return false;
    }
  }
  return levels <= AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEVELS;
}

/** @brief Whether @p s is well-formed UTF-8 throughout. */
static bool is_valid_utf8(const char* s)
{
  const uint8_t* cursor = (const uint8_t*)s;
  while (*cursor != '\0')
  {
    const size_t sequence = utf8_sequence_length(cursor);
    if (sequence == 0)
    {
      return false;
    }
    cursor += sequence;
  }
  return true;
}

static bool is_valid_topic_filter(const char* topic_filter)
{
  /* `{deviceId}` is checked with a stand-in; the hub checks the length with the real id. */
  char expanded[AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN + 1];
  if (strlen(topic_filter) > AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN
      || az_iot_topic_template__expand(topic_filter, "d", expanded, sizeof(expanded), NULL)
          != AZ_IOT_OK)
  {
    return false;
  }
  /* The whole filter, so a `$share/<group>/` group is checked too. */
  if (!is_valid_utf8(expanded))
  {
    return false;
  }
  const char* filter = az_iot_topic_filter__skip_share(expanded);
  return filter != NULL && filter[0] != '$' && is_valid_name(filter, true);
}
