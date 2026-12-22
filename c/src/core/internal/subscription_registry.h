// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/** @file subscription_registry.h
 * @brief The connection client's persistent subscriptions: which filters its owners want, what the
 *        broker may hold, and which SUBSCRIBE or UNSUBSCRIBE each session still has to write.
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

  /** @brief What the connection's current session lets the registry do, built for each call. */
  typedef struct az_iot_subscription_registry_session
  {
    /** Replaces `{deviceId}` in filters; "" when the connection has no device id yet. */
    const char* device_id;
    /** Carries SUBSCRIBE and UNSUBSCRIBE; NULL while no session can (none, ending or closing). */
    az_iot_mqtt_client* mqtt_client;
    /** How long a FAILS_SESSION filter's SUBACK may take, from its first write attempt. */
    uint32_t suback_timeout_seconds;
    /** Counted up while an owner's on_result runs, so the connection refuses unsafe re-entry. */
    uint32_t* callback_depth;
  } az_iot_subscription_registry_session;

  /** @brief What a SUBACK meant to the registry. */
  typedef enum az_iot_subscription_registry_ack_outcome
  {
    /** No entry awaits this packet id: an ack from an ended session, or not ours. */
    AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_UNTRACKED,
    /** Settled; the connection is not affected. */
    AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_SETTLED,
    /** A FAILS_SESSION filter was refused: the connection fails the session. */
    AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_REQUIRED_REFUSED,
  } az_iot_subscription_registry_ack_outcome;

  /** @brief Empty @p registry over @p capacity caller-owned, cleared @p entries. */
  void az_iot_subscription_registry__init(
      az_iot_subscription_registry* registry,
      az_iot_connection_persistent_subscription* entries,
      size_t capacity);

  /**
   * @brief Register @p topic_filter for @p owner; written at once when @p session can carry it.
   *
   * See az_iot_connection_client__add_subscription_on_connect() for the contract.
   *
   * @return AZ_IOT_ERR_INVALID_ARG for an empty or too long filter; AZ_IOT_ERR_NOT_ENOUGH_SPACE
   *         when every entry is taken; AZ_IOT_ERR_BUSY for a QoS change while the SUBSCRIBE is in
   *         flight; the adapter's error when the SUBSCRIBE could not be written (nothing
   *         registered); AZ_IOT_OK otherwise.
   */
  az_iot_result az_iot_subscription_registry__add(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const char* topic_filter,
      az_iot_mqtt_qos qos,
      const void* owner,
      az_iot_connection_profile profile,
      az_iot_subscription_failure_scope failure_scope,
      az_iot_subscription_result_callback on_result);

  /**
   * @brief Withdraw @p owner's entry for @p topic_filter. Any UNSUBSCRIBE it needs is written by
   *        the next az_iot_subscription_registry__write_owed().
   * @return AZ_IOT_OK; AZ_IOT_ERR_NOT_FOUND when @p owner does not hold @p topic_filter.
   */
  az_iot_result az_iot_subscription_registry__remove(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const void* owner,
      const char* topic_filter);

  /** @brief Withdraw every entry of @p owner, as az_iot_subscription_registry__remove() does.
   *  @return The number withdrawn. */
  size_t az_iot_subscription_registry__remove_owner(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const void* owner);

  /**
   * @brief Write every SUBSCRIBE and UNSUBSCRIBE owed, while @p session can carry them.
   *
   * A busy adapter stops the pass and marks it for a retry (az_iot_subscription_registry__has_
   * write_retry()). A FAILS_SELF filter that cannot be written is reported to its owner and
   * dropped.
   *
   * @return AZ_IOT_OK; else the error of a FAILS_SESSION filter that could not be written, and the
   *         connection fails the session with it.
   */
  az_iot_result az_iot_subscription_registry__write_owed(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session);

  /** @brief Whether a write pass stopped on a busy adapter or left a write owed. */
  bool az_iot_subscription_registry__has_write_retry(const az_iot_subscription_registry* registry);

  /**
   * @brief Apply a successful CONNACK's Session Present.
   * @param resumed_session_keeps_grants Whether a resumed broker session still holds the filters
   *        granted on it (mqttv5). An mqttv3 session subscribes them again anyway.
   */
  void az_iot_subscription_registry__apply_connack(
      az_iot_subscription_registry* registry,
      bool session_present,
      bool resumed_session_keeps_grants);

  /** @brief Start writing to the session whose CONNACK was applied. The caller then writes what is
   *  owed. */
  void az_iot_subscription_registry__begin_session(az_iot_subscription_registry* registry);

  /** @brief Stop writing to the current session: it is failing, and its writes would be lost. */
  void az_iot_subscription_registry__stop_session(az_iot_subscription_registry* registry);

  /** @brief The session ended: every SUBSCRIBE and UNSUBSCRIBE in flight is owed again. */
  void az_iot_subscription_registry__end_session(az_iot_subscription_registry* registry);

  /** @brief Whether the session is being written to and every FAILS_SESSION filter is granted. */
  bool az_iot_subscription_registry__required_granted(const az_iot_subscription_registry* registry);

  /** @brief Whether a FAILS_SESSION filter of the session being written to is past its SUBACK
   *  deadline. */
  bool az_iot_subscription_registry__required_ack_overdue(
      const az_iot_subscription_registry* registry);

  /**
   * @brief Settle a SUBACK. A FAILS_SELF owner is told the outcome; a refused FAILS_SELF filter is
   *        dropped, and an UNSUBSCRIBE it owes is marked for the next write pass.
   */
  az_iot_subscription_registry_ack_outcome az_iot_subscription_registry__settle_subscribe_ack(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      const az_iot_mqtt_event* ack);

  /** @brief Settle an UNSUBACK. @return Whether an entry awaited it. */
  bool az_iot_subscription_registry__settle_unsubscribe_ack(
      az_iot_subscription_registry* registry,
      const az_iot_mqtt_event* ack);

  /** @brief The broker holds none of the filters: its session is fresh or of another identity. */
  void az_iot_subscription_registry__forget_broker_held(az_iot_subscription_registry* registry);

  /** @brief Drop every entry registered for a profile other than @p profile; a FAILS_SELF owner is
   *  told AZ_IOT_ERR_NOT_SUPPORTED. */
  void az_iot_subscription_registry__drop_other_profiles(
      az_iot_subscription_registry* registry,
      const az_iot_subscription_registry_session* session,
      az_iot_connection_profile profile);

  /** @brief Test seam: every SUBACK deadline running passes now. */
  void az_iot_subscription_registry__expire_suback_deadlines(
      az_iot_subscription_registry* registry);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_SUBSCRIPTION_REGISTRY_INTERNAL_H */
