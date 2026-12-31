// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/** @file subscription_registry.h
 * @brief The connection client's persistent subscriptions: which filters their owners want, which
 *        ones the broker may hold, and which SUBSCRIBE or UNSUBSCRIBE packets are still to be sent.
 *
 * The registry decides and the connection client acts. Every call that may write to the wire takes
 * an az_iot_subscription_registry_session the client builds for that call. The registry never
 * changes the connection state: a FAILS_SESSION filter that cannot be written or is refused is
 * returned to the client, which fails the session. Types live in az_iot_connection_client.h so the
 * client can embed the registry. Storage is the caller's; nothing is allocated.
 */
#ifndef AZ_IOT_SUBSCRIPTION_REGISTRY_INTERNAL_H
#define AZ_IOT_SUBSCRIPTION_REGISTRY_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_mqtt_iface.h"

#ifdef __cplusplus
extern "C"
{
#endif

  /** @brief What the connection's current session lets the registry do. The connection client
   *  builds one for each call, so the registry never reads the connection's state. */
  typedef struct az_iot_subscription_registry_session
  {
    /** Replaces `{deviceId}` in filters; "" while the connection has no device id. */
    const char* device_id;
    /** Sends SUBSCRIBE and UNSUBSCRIBE packets; NULL while no session can (there is none, or it is
     *  ending or being closed). */
    az_iot_mqtt_client* mqtt_client;
    /** How long a FAILS_SESSION filter's SUBACK may take, counted from the first attempt to send
     *  its SUBSCRIBE in the session. */
    uint32_t suback_timeout_seconds;
    /** The connection's count of running application callbacks, raised while an owner's on_result
     *  runs so the connection refuses close() and deinit() from inside it. */
    uint32_t* callback_depth;
  } az_iot_subscription_registry_session;

  /** @brief What a SUBACK means for the connection. */
  typedef enum az_iot_subscription_registry_ack_outcome
  {
    /** No filter awaits this packet id: an ack for a session that has ended, or not a registry
     *  SUBSCRIBE. */
    AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_UNTRACKED,
    /** The filter's state is updated and any owner told; the connection is not affected. */
    AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_SETTLED,
    /** The broker refused a FAILS_SESSION filter: the connection must fail the session. */
    AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_REQUIRED_REFUSED,
  } az_iot_subscription_registry_ack_outcome;

  /** @brief Make @p registry empty, over @p capacity zeroed slots in @p entries, which the
   *  caller owns. */
  void az_iot_subscription_registry__init(
      az_iot_subscription_registry* registry,
      az_iot_connection_persistent_subscription* entries,
      size_t capacity);

  /**
   * @brief Register @p topic_filter for @p owner, and send its SUBSCRIBE at once when the session
   *        is writable.
   *
   * See az_iot_connection_client__add_subscription_on_connect() for the contract, and
   * az_iot_connection_client__add_application_subscription() for @p deliver_message.
   *
   * @return AZ_IOT_ERR_INVALID_ARG for an empty or too long filter; AZ_IOT_ERR_NOT_ENOUGH_SPACE
   *         when every slot is taken; AZ_IOT_ERR_ALREADY_INITIALIZED when @p deliver_message is
   *         set and another live entry with a handler has the same filter on the wire;
   *         AZ_IOT_ERR_BUSY for a QoS change while the SUBSCRIBE is in flight; the adapter's error
   *         when the SUBSCRIBE could not be sent (then nothing is registered); AZ_IOT_OK
   *         otherwise.
   */
  az_iot_result az_iot_subscription_registry__add(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const char* topic_filter,
      az_iot_mqtt_qos qos,
      const void* owner,
      az_iot_connection_profile profile,
      az_iot_subscription_failure_scope failure_scope,
      az_iot_subscription_result_callback on_result,
      az_iot_subscription_deliver_message_callback deliver_message,
      az_iot_subscription_message_handler message_handler);

  /**
   * @brief Withdraw @p owner's @p topic_filter. Sends nothing: an UNSUBSCRIBE it needs is sent by
   *        the next az_iot_subscription_registry__write_pending(). The owner is told if that
   *        UNSUBSCRIBE is given up.
   * @return AZ_IOT_OK; AZ_IOT_ERR_NOT_FOUND when @p owner does not hold @p topic_filter.
   */
  az_iot_result az_iot_subscription_registry__remove(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const void* owner,
      const char* topic_filter);

  /** @brief Withdraw every filter of @p owner, as az_iot_subscription_registry__remove() does, but
   *  never call the owner again, for these filters or ones it withdrew earlier.
   *  @return The number withdrawn. */
  size_t az_iot_subscription_registry__remove_owner(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const void* owner);

  /**
   * @brief Count the filters of @p profile the broker may hold or will be sent: live ones, and
   *        withdrawn ones until their UNSUBSCRIBE is acknowledged or made moot.
   *
   * @param filter_prefix Count only filters starting with it; NULL for all.
   * @param excluded_filter A filter not to count, so re-registering it is not counted twice; may
   *        be NULL. Compared on the wire, as a new registration reclaims a slot: `{deviceId}`
   *        expanded with @p device_id.
   * @param device_id The device id `{deviceId}` expands to; NULL when none is known yet.
   */
  size_t az_iot_subscription_registry__count_in_use(
      const az_iot_subscription_registry* registry,
      az_iot_connection_profile profile,
      const char* filter_prefix,
      const char* excluded_filter,
      const char* device_id);

  /**
   * @brief Hand @p message to the handlers of the application subscriptions it is for.
   *
   * With Subscription Identifiers: to each slot they name (identifier - 1, each once) that is live,
   * has a handler and whose filter, `{deviceId}` replaced by @p device_id, matches the topic.
   * Without: to every such slot, in slot order. Liveness is checked at each call, so a handler may
   * change the registry.
   *
   * @param device_id NULL when none is known yet.
   * @return The number of handlers called; 0 means the message is for no subscription.
   */
  size_t az_iot_subscription_registry__deliver_message(
      const az_iot_subscription_registry* registry,
      const char* device_id,
      const az_iot_mqtt_message* message);

  /**
   * @brief Write pass: send every pending SUBSCRIBE and UNSUBSCRIBE while the session is writable.
   *
   * Stops early, and sets az_iot_subscription_registry__write_pass_pending(), when the adapter is
   * busy, or after an owner was told that its FAILS_SELF filter could not be sent and was dropped,
   * or that its UNSUBSCRIBE was given up (the callback may have changed the registry). do_work()
   * then runs the rest. An UNSUBSCRIBE the adapter failed to send also sets it, so do_work() sends
   * it again, until AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES.
   *
   * @return AZ_IOT_OK; else the error of a FAILS_SESSION filter that could not be sent, with which
   *         the connection fails the session.
   */
  az_iot_result az_iot_subscription_registry__write_pending(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session);

  /** @brief Whether do_work() should run another write pass: the last one stopped early, a refused
   *  filter or UNSUBSCRIBE left an UNSUBSCRIBE pending, or a SUBSCRIBE was registered again. */
  bool az_iot_subscription_registry__write_pass_pending(
      const az_iot_subscription_registry* registry);

  /**
   * @brief Record a successful CONNACK's Session Present: whether the broker kept the filters
   *        granted in its previous session.
   * @param resumed_session_keeps_grants Whether this kind of session relies on a resumed broker
   *        session's grants (mqttv5). An mqttv3 session subscribes its filters again anyway.
   */
  void az_iot_subscription_registry__apply_connack(
      az_iot_subscription_registry* registry,
      bool session_present,
      bool resumed_session_keeps_grants);

  /** @brief Make the session writable, once its CONNACK is applied. The caller then runs a write
   *  pass. */
  void az_iot_subscription_registry__begin_session(az_iot_subscription_registry* registry);

  /** @brief Stop sending on the current session: it is failing, and what it sends would be lost.
   */
  void az_iot_subscription_registry__stop_session(az_iot_subscription_registry* registry);

  /** @brief The session ended: every SUBSCRIBE and UNSUBSCRIBE still awaiting its ack is pending
   *  again for the next session. Call once per session whose CONNECT was sent: a call without one
   *  would take its grants for unconfirmed. */
  void az_iot_subscription_registry__end_session(az_iot_subscription_registry* registry);

  /** @brief Whether the session is writable and every FAILS_SESSION filter is granted, so the
   *  connection can announce CONNECTED. */
  bool az_iot_subscription_registry__required_granted(const az_iot_subscription_registry* registry);

  /** @brief Whether a FAILS_SESSION filter of the writable session is past its SUBACK deadline, so
   *  the connection must fail the session. */
  bool az_iot_subscription_registry__required_ack_overdue(
      const az_iot_subscription_registry* registry);

  /**
   * @brief Apply a SUBACK to the filter awaiting it.
   *
   * A FAILS_SELF owner is told the outcome. A refused FAILS_SELF filter is dropped; any other
   * failure of one keeps it pending for the next write pass.
   */
  az_iot_subscription_registry_ack_outcome az_iot_subscription_registry__settle_subscribe_ack(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const az_iot_mqtt_event* ack);

  /**
   * @brief Apply an UNSUBACK to the withdrawn filter awaiting it.
   *
   * A refusal (reason code 0x80 or above) is sent again by the next do_work(), and given up, with
   * the owner told, at AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES. A local failure is pending
   * again for the next write pass, uncounted.
   *
   * @return Whether a filter awaited it.
   */
  bool az_iot_subscription_registry__settle_unsubscribe_ack(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const az_iot_mqtt_event* ack);

  /** @brief The broker holds none of the filters, because its session is new or belongs to
   *  another identity: granted filters are pending again and withdrawn ones are freed. */
  void az_iot_subscription_registry__forget_broker_held(az_iot_subscription_registry* registry);

  /** @brief Drop every filter registered for a hub generation other than @p profile, after DPS
   *  assigned a hub of that generation. A FAILS_SELF owner is told AZ_IOT_ERR_NOT_SUPPORTED. */
  void az_iot_subscription_registry__drop_other_profiles(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      az_iot_connection_profile profile);

  /** @brief Test seam: make every running SUBACK deadline pass now. */
  void az_iot_subscription_registry__expire_suback_deadlines(
      az_iot_subscription_registry* registry);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_SUBSCRIPTION_REGISTRY_INTERNAL_H */
