// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief Publish, subscribe and receive on the custom topics (topic groups) of an mqttv5 IoT hub.
 *
 * The hub's topic groups decide which topics a device may publish to and subscribe to; the
 * device uses concrete topics, with its own device id where a template has `{deviceId}`.
 *
 * Delivery, as the hub's Event Grid broker does it:
 * - A message arrives at the lower of its publish QoS and the subscription's QoS. At QoS 1 it may
 *   arrive twice: make handlers idempotent.
 * - A device gets its own messages back on topics it also subscribes to.
 * - A new subscription gets the topic's retained message, with `retain` set.
 * - With a kept session, QoS 1 messages wait while the device is offline: up to 100 messages or
 *   1 MB, after which the broker ends the session.
 * - When the hub takes the Subscribe permission away, the broker disconnects the device at the
 *   next message on that topic and its session is lost.
 */
#ifndef AZ_IOT_MQTTV5_CUSTOM_TOPIC_CLIENT_H
#define AZ_IOT_MQTTV5_CUSTOM_TOPIC_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief Longest topic accepted, in bytes, excluding the terminator. The hub's limit. */
#define AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN 256

/** @brief Most `/`-separated levels a topic may have. The hub's limit. */
#define AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEVELS 15

/** @brief The template variable az_iot_mqttv5_custom_topic_client_format_topic() expands. */
#define AZ_IOT_MQTTV5_CUSTOM_TOPIC_DEVICE_ID_VARIABLE "{deviceId}"

/** @brief Most subscriptions a device may hold: the broker's 50 per session, less the SDK's own. */
#define AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS 49

/** @brief Most of AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS that may be `$share/` filters. */
#define AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SHARED_SUBSCRIPTIONS 10

  /**
   * @brief A message for a custom topic. Zero-initialize, then set what you need.
   *
   * Sent as given: the client adds no user properties of its own.
   */
  typedef struct az_iot_mqttv5_custom_topic_message
  {
    /** Concrete topic: UTF-8, no `+` or `#`, first level not `ih`. Sent as given: `{deviceId}` is
     * not expanded here; see az_iot_mqttv5_custom_topic_client_format_topic(). */
    const char* topic;
    const uint8_t* payload; /**< May be NULL when @p payload_len is 0. */
    size_t payload_len;
    az_iot_mqtt_qos qos; /**< AZ_IOT_MQTT_QOS_0 (default) or AZ_IOT_MQTT_QOS_1. Refusals are
                              reported at QoS 1 only. */
    const char* content_type; /**< MQTT v5 Content Type. NULL: none. */
    /** Sent verbatim. Keys must be non-empty; values non-NULL. */
    const az_iot_mqtt_user_property* user_properties;
    size_t user_properties_count;
    uint32_t message_expiry_seconds; /**< 0: none. */
  } az_iot_mqttv5_custom_topic_message;

  /**
   * @brief Completion of az_iot_mqttv5_custom_topic_client_publish().
   *
   * @param result   Outcome, with the hub's reason code and Reason String when it refused the
   *                 message; see az_iot_mqttv5_custom_topic_client_publish(). Valid only during
   *                 the call.
   * @param user_ctx Context passed to az_iot_mqttv5_custom_topic_client_publish().
   */
  typedef void (*az_iot_mqttv5_custom_topic_publish_callback)(
      const az_iot_publish_result* result,
      void* user_ctx);

  /**
   * @brief A message received on a subscribed custom topic. Valid only during the callback.
   *
   * Strings are NUL-terminated UTF-8 unless noted.
   */
  typedef struct az_iot_mqttv5_custom_topic_received_message
  {
    const char* topic; /**< The topic it was published to (never `$share/...`). */
    const uint8_t* payload; /**< NULL when @p payload_len is 0. */
    size_t payload_len;
    az_iot_mqtt_qos qos; /**< As delivered: the lower of the publish and subscription QoS. */
    /** Set when this is the topic's retained message, sent because of a new subscription. */
    bool retain;
    const char* response_topic; /**< MQTT v5 Response Topic. NULL: none. */
    const uint8_t* correlation_data; /**< MQTT v5 Correlation Data. NULL: none. */
    size_t correlation_data_len;
    /** MQTT v5 User Properties; read with az_iot_mqtt_user_properties_next(). */
    az_iot_mqtt_user_properties user_properties;
    const char* content_type; /**< MQTT v5 Content Type. NULL: none. */
    /** MQTT v5 Payload Format Indicator: 1 when the payload is UTF-8, else 0. */
    uint8_t payload_format_indicator;
    /** MQTT v5 Message Expiry Interval left when the broker sent it, in seconds. 0: none. */
    uint32_t message_expiry_seconds;
  } az_iot_mqttv5_custom_topic_received_message;

  /**
   * @brief A message arrived on the subscription this was given for.
   *
   * @param message  Valid only during the call. The MQTT adapter acknowledges a QoS 1 message,
   *                 possibly before this is called (both bundled adapters do), so a message lost
   *                 while the app processes it is not delivered again.
   * @param user_ctx The context passed with this callback to
   *                 az_iot_mqttv5_custom_topic_client_subscribe().
   */
  typedef void (*az_iot_mqttv5_custom_topic_message_callback)(
      const az_iot_mqttv5_custom_topic_received_message* message,
      void* user_ctx);

  /**
   * @brief The outcome of one SUBSCRIBE (the broker's answer, or the SDK's failure to send it), or
   *        of an UNSUBSCRIBE the SDK gave up. Valid only during the callback.
   */
  typedef struct az_iot_mqttv5_custom_topic_subscription_result
  {
    /**
     * - AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE: the SUBSCRIBE was answered, or could not be sent.
     * - AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE: the SDK gave up the UNSUBSCRIBE of a filter
     *   passed to az_iot_mqttv5_custom_topic_client_unsubscribe(): the adapter cannot send it, or
     *   the broker refused it AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES times. The broker may
     *   still deliver on the filter until a session starts clean; the SDK drops those messages.
     *   The filter no longer counts against the limits and may be subscribed to again.
     */
    az_iot_subscription_operation operation;
    /** The filter as passed to az_iot_mqttv5_custom_topic_client_subscribe(). */
    const char* topic_filter;
    /**
     * For AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE, the last failure:
     * AZ_IOT_ERR_SUBSCRIPTION_REFUSED with the UNSUBACK code in @p reason_code, or the adapter's
     * error with @p reason_code 0.
     *
     * For AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE:
     * - AZ_IOT_OK: granted, at @p reason_code's QoS.
     * - AZ_IOT_ERR_SUBSCRIPTION_REFUSED: refused (e.g. 0x87, not authorized). The subscription is
     *   dropped: it is not sent again.
     * - AZ_IOT_ERR_NOT_SUPPORTED: dropped, as the device was provisioned to an mqttv3 hub.
     * - Any other error (e.g. AZ_IOT_ERR_MQTT for 0x80 or 0x97): kept, and sent again on a later
     *   session or subscribe; except when the SDK could not send a queued or restored SUBSCRIBE
     *   (the adapter's error, @p reason_code 0), which drops it. Subscribing again restores the
     *   subscription in both cases.
     */
    az_iot_result status;
    /** The SUBACK or UNSUBACK reason code (for a grant, the granted QoS: 0 or 1). 0 when none. */
    int32_t reason_code;
    /** The SUBACK or UNSUBACK Reason String: UTF-8, not NUL-terminated. NULL: none. For
     * diagnostics. */
    const char* reason_string;
    size_t reason_string_len; /**< Bytes at @p reason_string. */
  } az_iot_mqttv5_custom_topic_subscription_result;

  /**
   * @brief A subscription's SUBSCRIBE was answered, or could not be sent: once per SUBSCRIBE, so
   *        again each time a new session restores it. Also once when the SDK gives up an
   *        UNSUBSCRIBE.
   *
   * @param result   Valid only during the call.
   * @param user_ctx az_iot_mqttv5_custom_topic_client_options::user_ctx.
   */
  typedef void (*az_iot_mqttv5_custom_topic_subscription_callback)(
      const az_iot_mqttv5_custom_topic_subscription_result* result,
      void* user_ctx);

  /** @brief Options for az_iot_mqttv5_custom_topic_client_init(). Start from
   *         az_iot_mqttv5_custom_topic_client_options_default(). */
  typedef struct az_iot_mqttv5_custom_topic_client_options
  {
    /** Optional. Without it, refusals are only logged. */
    az_iot_mqttv5_custom_topic_subscription_callback on_subscription;
    void* user_ctx; /**< Passed to on_subscription. */
  } az_iot_mqttv5_custom_topic_client_options;

  /**
   * @brief Returns options with no callback and no user context.
   *
   * @return The options.
   */
  AZ_NODISCARD az_iot_mqttv5_custom_topic_client_options
  az_iot_mqttv5_custom_topic_client_options_default(void);

  /** @brief Custom topic client. Caller-allocated; opaque. */
  typedef struct az_iot_mqttv5_custom_topic_client
  {
    struct
    {
      az_iot_connection_client* conn;
      az_iot_mqttv5_custom_topic_client_options options;
    } _internal;
  } az_iot_mqttv5_custom_topic_client;

  /**
   * @brief Attach to @p conn, which need not be open yet.
   *
   * @param client Not initialized, or deinitialized: initializing a live instance again leaks its
   *               hold on the mqttv5 profile.
   * @param conn   Must outlive @p client.
   * @param options NULL for none. Copied.
   *
   * @return AZ_IOT_OK on success.
   * @retval AZ_IOT_ERR_INVALID_ARG @p client or @p conn is NULL.
   * @retval AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH @p conn is already known to be mqttv3, or an
   *         mqttv3 client is attached to it. Otherwise a conflict fails the connection when its
   *         profile resolves.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_init(
      az_iot_mqttv5_custom_topic_client* client,
      az_iot_connection_client* conn,
      const az_iot_mqttv5_custom_topic_client_options* options);

  /**
   * @brief Detach, unsubscribing from every filter of @p client. NULL and repeated calls are
   *        ignored.
   *
   * A kept session would otherwise go on queueing their messages, and the broker ends a session
   * that queues more than 100 messages or 1 MB while the device is offline.
   */
  void az_iot_mqttv5_custom_topic_client_deinit(az_iot_mqttv5_custom_topic_client* client);

  /**
   * @brief Build a topic from @p topic_template, replacing each `{deviceId}` with this device's id.
   *
   * The variable is case-sensitive, as on the hub. The device id can change when the device is
   * provisioned again, so build the topic for each publish rather than once: a topic built earlier
   * keeps the old id, and az_iot_mqttv5_custom_topic_client_publish() sends it unchanged. A device
   * id with `+` or `#` yields a topic that publish() rejects: MQTT forbids them in topic names.
   *
   * @param[out] out_len Optional. Length written, excluding the terminator.
   *
   * @return AZ_IOT_OK on success; @p out holds a NUL-terminated topic.
   * @retval AZ_IOT_ERR_INVALID_ARG A NULL argument, or a `{` or `}` that is not part of
   *         `{deviceId}`.
   * @retval AZ_IOT_ERR_NOT_CONNECTED The connection is not connected, so the device id is not
   *         final.
   * @retval AZ_IOT_ERR_NOT_ENOUGH_SPACE @p out_size is too small.
   * @retval AZ_IOT_ERR_NOT_SUPPORTED @p client is not initialized.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_format_topic(
      const az_iot_mqttv5_custom_topic_client* client,
      const char* topic_template,
      char* out,
      size_t out_size,
      size_t* out_len);

  /**
   * @brief Publish @p message.
   *
   * @param callback Required. Called once, only if this returns AZ_IOT_OK; result->status is:
   *                 - QoS 0: AZ_IOT_OK, before this returns. The hub does not acknowledge QoS 0,
   *                   so a message it refuses (for example, a topic no template allows) is
   *                   dropped without any error reaching the device. Use QoS 1 to learn of
   *                   refusals.
   *                 - QoS 1: the hub's verdict. AZ_IOT_OK: accepted.
   *                   AZ_IOT_ERR_PUBLISH_REFUSED: refused, for example a topic no template allows;
   *                   it will be again if resent unchanged. AZ_IOT_ERR_BUSY: over the hub's quota.
   *                   AZ_IOT_ERR_MQTT: failed for another reason. AZ_IOT_ERR_NOT_CONNECTED: the
   *                   session ended first; the message may not have arrived. On a refusal,
   *                   result->reason_code and result->reason_string say why.
   *                 Not called after az_iot_connection_client_deinit().
   *
   * @return AZ_IOT_OK if handed to the transport.
   * @retval AZ_IOT_ERR_INVALID_ARG A NULL argument, an invalid topic (see
   *         az_iot_mqttv5_custom_topic_message::topic, AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN,
   *         AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEVELS), a QoS other than 0 or 1, a count without
   *         its array, or a user property with an empty key or NULL value. Nothing was sent.
   * @retval AZ_IOT_ERR_NOT_SUPPORTED @p client is not initialized.
   * @retval AZ_IOT_ERR_NOT_CONNECTED The connection is not connected, or its session is being ended
   *         on purpose and its DISCONNECT is sent.
   * @retval AZ_IOT_ERR_BUSY QoS 1, and every pending-acknowledgement slot it may use is taken, or a
   *         SAS renewal or a pause for a provisioning session is letting the session's deliveries
   *         settle before its DISCONNECT (QoS 0 is still sent; docs/connecting.md); nothing was
   *         sent, retry later.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_publish(
      az_iot_mqttv5_custom_topic_client* client,
      const az_iot_mqttv5_custom_topic_message* message,
      az_iot_mqttv5_custom_topic_publish_callback callback,
      void* user_ctx);

  /**
   * @brief Subscribe to @p topic_filter until az_iot_mqttv5_custom_topic_client_unsubscribe() or
   *        deinit.
   *
   * Works online or offline: the SUBSCRIBE is sent now when the session is up, else when it next
   * comes up. Each new session sends it again, unless the broker kept the session (CONNACK Session
   * Present). Each broker answer, and each failure to send it later, reaches
   * az_iot_mqttv5_custom_topic_client_options::on_subscription; a refusal does not end the
   * connection. Subscribing to a filter the client already holds replaces its @p on_message and
   * @p user_ctx, and sends it again only if @p qos differs. The SDK never subscribes to a custom
   * topic by itself.
   *
   * Each message goes to the @p on_message of the subscription the broker sent it for, named by
   * the MQTT v5 Subscription Identifier the SDK puts on each SUBSCRIBE. When filters overlap (e.g.
   * `a/#` and `a/+`, or a filter and its `$share/` form), the broker sends a copy for each, and
   * each copy goes to its own subscription's @p on_message. If the broker does not support
   * Subscription Identifiers, every subscription whose filter matches gets every copy, so
   * overlapping filters each see the message more than once. A message is never delivered after
   * its subscription is unsubscribed, refused or deinitialized, even if the broker had already
   * sent it.
   *
   * @param topic_filter UTF-8 MQTT filter, copied: `+` and `#` only as whole levels, `#` last;
   *        first level not `ih` and not starting with `$`, except a shared subscription
   *        `$share/<group>/<filter>` (each message goes to one subscriber of the group, on its real
   *        topic). At most AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEN bytes, and
   *        AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_LEVELS levels after `$share/<group>/`. Each
   *        `{deviceId}` is replaced with the device id each time it is sent; a device id with `+`
   *        or `#` makes it a wider filter.
   * @param qos AZ_IOT_MQTT_QOS_0 or AZ_IOT_MQTT_QOS_1.
   * @param on_message Required. Called with each message on this subscription; it may subscribe,
   *        unsubscribe or deinit @p client.
   * @param user_ctx Passed to @p on_message.
   *
   * @return AZ_IOT_OK when registered; the broker's answer comes through on_subscription.
   * @retval AZ_IOT_ERR_INVALID_ARG A NULL argument other than @p user_ctx, an invalid filter, or
   *         another QoS.
   * @retval AZ_IOT_ERR_NOT_SUPPORTED @p client is not initialized.
   * @retval AZ_IOT_ERR_ALREADY_INITIALIZED Another subscription on the connection, of this or
   *         another custom topic client, has the same filter once `{deviceId}` is replaced: the
   *         broker keeps one subscription per filter, so its messages could not be told apart.
   * @retval AZ_IOT_ERR_NOT_ENOUGH_SPACE The device would hold more than
   *         AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SUBSCRIPTIONS filters, or more than
   *         AZ_IOT_MQTTV5_CUSTOM_TOPIC_MAX_SHARED_SUBSCRIPTIONS shared ones (an unsubscribed filter
   *         counts until its UNSUBACK, a fresh session, or the SDK gives its UNSUBSCRIBE up), or
   * the connection's az_iot_connection_client_limits::max_persistent_subscriptions (default 8) are
   * in use.
   * @retval AZ_IOT_ERR_BUSY Another QoS for a filter whose SUBSCRIBE still awaits its answer: retry
   *         after on_subscription reports it; nothing changed. Also the adapter being busy; nothing
   *         was registered.
   * @retval Other The adapter's error writing the SUBSCRIBE; nothing was registered.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_subscribe(
      az_iot_mqttv5_custom_topic_client* client,
      const char* topic_filter,
      az_iot_mqtt_qos qos,
      az_iot_mqttv5_custom_topic_message_callback on_message,
      void* user_ctx);

  /**
   * @brief Stop receiving on @p topic_filter, as given to
   *        az_iot_mqttv5_custom_topic_client_subscribe().
   *
   * Takes effect at once: no message or SUBSCRIBE result for it is delivered afterwards. The
   * UNSUBSCRIBE is sent now when the session is up, else when a session that the broker kept comes
   * up. A refused or unsent UNSUBSCRIBE is sent again; if the SDK gives it up, on_subscription
   * reports it (AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE), and only a session started clean then
   * removes the filter at the broker, dropping that session's queued messages.
   *
   * @return AZ_IOT_OK.
   * @retval AZ_IOT_ERR_INVALID_ARG A NULL argument.
   * @retval AZ_IOT_ERR_NOT_SUPPORTED @p client is not initialized.
   * @retval AZ_IOT_ERR_NOT_FOUND @p client does not hold @p topic_filter.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_custom_topic_client_unsubscribe(
      az_iot_mqttv5_custom_topic_client* client,
      const char* topic_filter);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_MQTTV5_CUSTOM_TOPIC_CLIENT_H */
