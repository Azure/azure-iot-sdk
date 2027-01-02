// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/** @file subscription_registry.c
 * @brief Persistent subscriptions of the connection client; see subscription_registry.h.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"

#include "internal/log_internal.h"
#include "internal/mono_time.h"
#include "internal/subscription_registry.h"
#include "internal/topic_template.h"

/** @brief Whether @p session can carry a SUBSCRIBE or UNSUBSCRIBE now. */
static bool session_is_writable(
    const az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session)
{
  return r->writable && session->mqtt_client != NULL && session->mqtt_client->iface != NULL;
}

/** @brief Whether the owner of @p s still wants it subscribed. */
static bool subscription_is_live(const az_iot_connection_persistent_subscription* s)
{
  return s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING
      || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING
      || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED;
}

/** @brief Whether @p s was withdrawn and still owes or awaits its UNSUBSCRIBE. */
static bool subscription_is_withdrawing(const az_iot_connection_persistent_subscription* s)
{
  return s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING
      || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBING;
}

/** @brief Whether filters @p a and @p b, as registered, are the same filter on the wire. */
static bool subscription_filters_match(
    const az_iot_subscription_registry_session* session,
    const char* a,
    const char* b)
{
  return az_iot_topic_template__expansions_equal(a, b, session->device_id);
}

/** @brief Whether @p s is live and its messages go to an application handler. */
static bool subscription_takes_messages(const az_iot_connection_persistent_subscription* s)
{
  return subscription_is_live(s) && s->deliver_message != NULL;
}

/** @brief Whether the filter of @p s, `{deviceId}` replaced by @p device_id, matches @p topic. */
static bool subscription_matches_topic(
    const az_iot_connection_persistent_subscription* s,
    const char* device_id,
    const char* topic)
{
  char filter[AZ_IOT_PERSISTENT_SUB_TOPIC_MAX + AZ_IOT_DPS_DEVICE_ID_BUF];
  return az_iot_topic_template__expand(s->topic_filter, device_id, filter, sizeof(filter), NULL)
      == AZ_IOT_OK
      && az_iot_topic_filter__matches(filter, topic);
}

/**
 * @brief Take slot @p index away from its owner, who withdrew the filter or had it refused.
 *
 * @param keep_owner Keep the owner and callback on a slot left withdrawing, so the owner is told
 *        if its UNSUBSCRIBE is given up. Only for an owner that withdrew this one filter; one that
 *        withdrew all of them (its deinit) or had it refused is never called again.
 *
 * When another
 * owner still wants the same filter on the wire, that entry takes over the broker's hold, so only
 * it sends an UNSUBSCRIBE when it is withdrawn too. Otherwise the slot is freed when the broker
 * holds nothing, and else waits in UNSUBSCRIBE_PENDING for the next write pass, on either protocol:
 * a resumed mqttv3 session holds its filters too.
 */
static void release_subscription(
    az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    size_t index,
    bool keep_owner)
{
  az_iot_connection_persistent_subscription* s = &r->entries[index];
  for (size_t i = 0; i < r->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* other = &r->entries[i];
    if (i != index && subscription_is_live(other)
        && subscription_filters_match(session, other->topic_filter, s->topic_filter))
    {
      /* The hold predates any SUBSCRIBE the other entry has in flight, so a refusal of that
       * SUBSCRIBE does not undo it. */
      if (s->broker_hold != AZ_IOT_CONNECTION_BROKER_HOLDS_NOTHING)
      {
        other->broker_hold = AZ_IOT_CONNECTION_BROKER_MAY_HOLD_FROM_EARLIER_GRANT;
      }
      memset(s, 0, sizeof(*s));
      return;
    }
  }
  if (s->broker_hold == AZ_IOT_CONNECTION_BROKER_HOLDS_NOTHING)
  {
    memset(s, 0, sizeof(*s));
    return;
  }
  /* A SUBSCRIBE still in flight is no longer tracked, so its possible grant counts as earlier: a
   * later registration that reclaims this slot and is refused still unsubscribes it. */
  s->broker_hold = AZ_IOT_CONNECTION_BROKER_MAY_HOLD_FROM_EARLIER_GRANT;
  s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING;
  s->unsubscribe_failures = 0;
  s->deliver_message = NULL;
  s->message_handler = (az_iot_subscription_message_handler){ 0 };
  if (!keep_owner)
  {
    s->owner = NULL;
    s->on_result = NULL;
  }
}

/** @brief How many FAILS_SESSION filters are not granted yet. CONNECTED is announced at 0. */
static size_t required_subscriptions_not_granted(const az_iot_subscription_registry* r)
{
  size_t awaited = 0;
  for (size_t i = 0; i < r->capacity; ++i)
  {
    const az_iot_connection_persistent_subscription* s = &r->entries[i];
    if (s->failure_scope == AZ_IOT_SUBSCRIPTION_FAILS_SESSION
        && (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING
            || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING))
    {
      ++awaited;
    }
  }
  return awaited;
}

/**
 * @brief Tell the owner of a FAILS_SELF filter how its SUBSCRIBE ended, or that its UNSUBSCRIBE
 *        was given up.
 * @param entry A copy of the slot: the callback may withdraw or re-register the filter, and a
 *        slot released before it runs is already cleared.
 */
static void notify_subscription_result(
    const az_iot_subscription_registry_session* session,
    az_iot_subscription_operation operation,
    const az_iot_connection_persistent_subscription* entry,
    az_iot_result result,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len)
{
  if (entry->on_result)
  {
    (*session->callback_depth)++;
    entry->on_result(
        operation,
        entry->topic_filter,
        result,
        protocol_code,
        reason_string,
        reason_string_len,
        entry->owner);
    (*session->callback_depth)--;
  }
}

/** @brief Log a FAILS_SELF filter that did not come up; the connection stays up. */
static void log_failed_self_subscription(
    const char* topic_filter,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const char* outcome)
{
  int const logged_reason_length
      = reason_string != NULL && reason_string_len <= INT32_MAX ? (int)reason_string_len : 0;
  AZ_IOT_LOG_WARNF(
      AZ_IOT_LOG_COMPONENT_CONNECTION,
      "subscription '%s' failed (reason_code=%d reason='%.*s'); %s, connection stays up",
      topic_filter,
      (int)protocol_code,
      logged_reason_length,
      logged_reason_length > 0 ? reason_string : "",
      outcome);
}

/**
 * @brief Drop the FAILS_SELF filter in slot @p index, which the broker refused or which cannot be
 *        written, and tell its owner @p reason.
 *
 * Dropped so a reconnect does not send it again unasked. Dropped before the owner's callback runs,
 * so the callback can register the filter again into the freed slot. The failed SUBSCRIBE granted
 * nothing, so the broker holds the filter only if an earlier SUBSCRIBE was granted: then another
 * owner of the filter takes over that hold, or an UNSUBSCRIBE is sent by the next write pass.
 */
static void drop_failed_self_subscription(
    az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    size_t index,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len)
{
  az_iot_connection_persistent_subscription* s = &r->entries[index];
  az_iot_connection_persistent_subscription const entry = *s;
  log_failed_self_subscription(
      entry.topic_filter, protocol_code, reason_string, reason_string_len, "dropping it");
  if (s->broker_hold == AZ_IOT_CONNECTION_BROKER_MAY_HOLD_FROM_SUBSCRIBE_IN_FLIGHT)
  {
    s->broker_hold = AZ_IOT_CONNECTION_BROKER_HOLDS_NOTHING;
  }
  release_subscription(r, session, index, false);
  if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING)
  {
    r->write_pass_pending = true;
  }
  notify_subscription_result(
      session,
      AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE,
      &entry,
      reason,
      protocol_code,
      reason_string,
      reason_string_len);
}

/**
 * @brief Give up the UNSUBSCRIBE of the withdrawn filter in slot @p index: free the slot and tell
 *        its owner @p reason.
 *
 * The broker may still hold the filter, and deliver its messages, until a session starts clean.
 * Freed before the owner's callback runs, so the callback can register the filter again.
 */
static void give_up_unsubscribe(
    az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    size_t index,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len)
{
  az_iot_connection_persistent_subscription* s = &r->entries[index];
  az_iot_connection_persistent_subscription const entry = *s;
  AZ_IOT_LOG_WARNF(
      AZ_IOT_LOG_COMPONENT_CONNECTION,
      "giving up unsubscribe '%s' (%d, reason_code=%d); the broker may hold it until a clean "
      "session",
      entry.topic_filter,
      (int)reason,
      (int)protocol_code);
  memset(s, 0, sizeof(*s));
  notify_subscription_result(
      session,
      AZ_IOT_SUBSCRIPTION_OPERATION_UNSUBSCRIBE,
      &entry,
      reason,
      protocol_code,
      reason_string,
      reason_string_len);
}

/**
 * @brief Count a failed UNSUBSCRIBE of the withdrawn filter in slot @p index: pending again for
 *        the next do_work() below AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES, given up at it.
 * @return Whether it was given up, which ran the owner's callback.
 */
static bool count_unsubscribe_failure(
    az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    size_t index,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len)
{
  az_iot_connection_persistent_subscription* s = &r->entries[index];
  s->unsubscribe_failures++;
  if (s->unsubscribe_failures < AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_CONNECTION,
        "unsubscribe '%s' failed (%d, reason_code=%d); pending again",
        s->topic_filter,
        (int)reason,
        (int)protocol_code);
    s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING;
    r->write_pass_pending = true;
    return false;
  }
  give_up_unsubscribe(r, session, index, reason, protocol_code, reason_string, reason_string_len);
  return true;
}

/** @brief Start the SUBACK deadline of @p s, unless this session already started it. */
static void start_suback_deadline(
    az_iot_connection_persistent_subscription* s,
    const az_iot_subscription_registry_session* session)
{
  if (s->suback_deadline_ms == 0)
  {
    s->suback_deadline_ms
        = az_iot_time_mono_ms() + (uint64_t)session->suback_timeout_seconds * 1000u;
  }
}

/**
 * @brief Send the SUBSCRIBE or UNSUBSCRIBE pending on slot @p index, with `{deviceId}` replaced by
 *        the session's device id.
 *
 * @return The adapter's result; AZ_IOT_ERR_NOT_SUPPORTED for an adapter without unsubscribe().
 */
static az_iot_result write_subscription(
    az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    size_t index)
{
  az_iot_connection_persistent_subscription* s = &r->entries[index];
  az_iot_mqtt_client* mqtt = session->mqtt_client;
  /* Bounded after expansion too: the limit applies to the filter on the wire. */
  char filter[AZ_IOT_PERSISTENT_SUB_TOPIC_MAX];
  az_iot_result result = az_iot_topic_template__expand(
      s->topic_filter, session->device_id, filter, sizeof(filter), NULL);
  if (result != AZ_IOT_OK)
  {
    return result;
  }
  uint16_t pid = 0;
  if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING)
  {
    if (!mqtt->iface->unsubscribe)
    {
      return AZ_IOT_ERR_NOT_SUPPORTED;
    }
    result = mqtt->iface->unsubscribe(mqtt, filter, &pid);
    if (result == AZ_IOT_OK)
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBING;
      s->packet_id = pid;
    }
    return result;
  }
  /* Not moved by a retry, so an adapter that stays busy still times out. */
  start_suback_deadline(s, session);
  /* The identifier routes the subscription's messages to its handler; the slot never moves, so
   * each restore sends the same one. */
  uint32_t const subscription_identifier = s->deliver_message != NULL ? (uint32_t)index + 1u : 0u;
  result = mqtt->iface->subscribe(mqtt, filter, s->qos, subscription_identifier, &pid);
  if (result == AZ_IOT_OK)
  {
    s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING;
    s->packet_id = pid;
    if (s->broker_hold == AZ_IOT_CONNECTION_BROKER_HOLDS_NOTHING)
    {
      s->broker_hold = AZ_IOT_CONNECTION_BROKER_MAY_HOLD_FROM_SUBSCRIBE_IN_FLIGHT;
    }
  }
  return result;
}

/** @brief The slot @p owner holds @p topic_filter in, or the capacity when none. */
static size_t find_live_subscription(
    const az_iot_subscription_registry* r,
    const void* owner,
    const char* topic_filter)
{
  for (size_t i = 0; i < r->capacity; ++i)
  {
    if (subscription_is_live(&r->entries[i]) && r->entries[i].owner == owner
        && strcmp(r->entries[i].topic_filter, topic_filter) == 0)
    {
      return i;
    }
  }
  return r->capacity;
}

/**
 * @brief The slot a new registration of @p topic_filter takes, or the capacity when none is left.
 *
 * A slot still withdrawing the same filter on the wire is taken back, which cancels its pending
 * UNSUBSCRIBE. Else the first free slot. A slot withdrawing another filter stays taken until its
 * UNSUBACK arrives.
 */
static size_t find_subscription_slot(
    const az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    const char* topic_filter)
{
  size_t free_slot = r->capacity;
  for (size_t i = 0; i < r->capacity; ++i)
  {
    const az_iot_connection_persistent_subscription* s = &r->entries[i];
    if (subscription_is_withdrawing(s)
        && subscription_filters_match(session, s->topic_filter, topic_filter))
    {
      return i;
    }
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_FREE && free_slot == r->capacity)
    {
      free_slot = i;
    }
  }
  return free_slot;
}

void az_iot_subscription_registry__init(
    az_iot_subscription_registry* registry,
    az_iot_connection_persistent_subscription* entries,
    size_t capacity)
{
  memset(registry, 0, sizeof(*registry));
  registry->entries = entries;
  registry->capacity = capacity;
}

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
    az_iot_subscription_message_handler message_handler)
{
  size_t n = strlen(topic_filter);
  if (n == 0 || n + 1 > AZ_IOT_PERSISTENT_SUB_TOPIC_MAX)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  size_t const count = registry->capacity;
  size_t slot = find_live_subscription(registry, owner, topic_filter);
  if (deliver_message != NULL)
  {
    /* The broker keeps one subscription per filter, with the latest identifier, so a second
     * handler on the same wire filter could never be told apart from the first. */
    for (size_t i = 0; i < count; ++i)
    {
      if (i != slot && subscription_takes_messages(&registry->entries[i])
          && subscription_filters_match(session, registry->entries[i].topic_filter, topic_filter))
      {
        AZ_IOT_LOG_ERRORF(
            AZ_IOT_LOG_COMPONENT_CONNECTION,
            "cannot register '%s': '%s' already has a message handler",
            topic_filter,
            registry->entries[i].topic_filter);
        return AZ_IOT_ERR_ALREADY_INITIALIZED;
      }
    }
  }
  if (slot != count && registry->entries[slot].qos == qos)
  {
    registry->entries[slot].deliver_message = deliver_message;
    registry->entries[slot].message_handler = message_handler;
    /* Registered again after its SUBSCRIBE failed without a refusal: the next do_work() sends it
     * again, rather than waiting for the next session. */
    if (registry->entries[slot].state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING
        && session_is_writable(registry, session))
    {
      registry->write_pass_pending = true;
    }
    return AZ_IOT_OK;
  }
  if (slot != count && registry->entries[slot].state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING)
  {
    /* A new SUBSCRIBE would replace the packet id whose answer the owner awaits. */
    return AZ_IOT_ERR_BUSY;
  }
  if (slot == count)
  {
    slot = find_subscription_slot(registry, session, topic_filter);
  }
  if (slot == count)
  {
    /* A fixed array -- c/src does not allocate -- so running out is a capacity
     * failure, not an unsupported operation. NOT_SUPPORTED was too vague to act
     * on: it is also what this SDK returns for "that hub flavor cannot do this
     * at all", which no amount of extra registry space would fix.
     *
     * Logged as well as returned, because whoever registers last is the one
     * that fails. The filter named here says more about ordering than about
     * which feature is at fault, so the caller needs to see it to work out that
     * the registry -- not that feature -- is what ran out. */
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_CONNECTION,
        "cannot register '%s': all %d persistent subscription slots are in use or await their "
        "UNSUBACK (raise limits.max_persistent_subscriptions)",
        topic_filter,
        (int)count);
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }

  az_iot_connection_persistent_subscription* s = &registry->entries[slot];
  az_iot_connection_persistent_subscription const before = *s;
  memcpy(s->topic_filter, topic_filter, n + 1);
  s->qos = qos;
  s->owner = owner;
  s->profile = profile;
  s->failure_scope = failure_scope;
  s->on_result = on_result;
  s->deliver_message = deliver_message;
  s->message_handler = message_handler;
  s->suback_deadline_ms = 0;
  s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING;

  /* Sent now when the session is writable: the connection is up, or its subscription restore is
   * running and this filter joins it. Feature clients rebuilt from the CONNECTED callback take this
   * path, so their SUBACK is matched like any other. Otherwise the next session sends it. */
  if (session_is_writable(registry, session))
  {
    az_iot_result r = write_subscription(registry, session, slot);
    if (r != AZ_IOT_OK)
    {
      /* Nothing reached the wire, so the registration is rolled back and the caller can unwind. A
       * busy adapter too: a caller may publish next and rely on the filter being written first. */
      *s = before;
      AZ_IOT_LOG_ERRORF(AZ_IOT_LOG_COMPONENT_CONNECTION, "could not subscribe '%s'", topic_filter);
      return r;
    }
  }
  return AZ_IOT_OK;
}

az_iot_result az_iot_subscription_registry__remove(
    az_iot_subscription_registry* registry,
    const az_iot_subscription_registry_session* session,
    const void* owner,
    const char* topic_filter)
{
  size_t const slot = find_live_subscription(registry, owner, topic_filter);
  if (slot == registry->capacity)
  {
    return AZ_IOT_ERR_NOT_FOUND;
  }
  release_subscription(registry, session, slot, true);
  return AZ_IOT_OK;
}

size_t az_iot_subscription_registry__remove_owner(
    az_iot_subscription_registry* registry,
    const az_iot_subscription_registry_session* session,
    const void* owner)
{
  size_t removed = 0;
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->owner != owner)
    {
      continue;
    }
    if (subscription_is_live(s))
    {
      release_subscription(registry, session, i, false);
      ++removed;
    }
    else
    {
      /* Withdrawn earlier: the owner is going away, so it is not told if this UNSUBSCRIBE is
       * given up. */
      s->owner = NULL;
      s->on_result = NULL;
    }
  }
  return removed;
}

size_t az_iot_subscription_registry__count_in_use(
    const az_iot_subscription_registry* registry,
    az_iot_connection_profile profile,
    const char* filter_prefix,
    const char* excluded_filter,
    const char* device_id)
{
  size_t const prefix_len = filter_prefix != NULL ? strlen(filter_prefix) : 0;
  size_t count = 0;
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    const az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state != AZ_IOT_CONNECTION_SUBSCRIPTION_FREE && s->profile == profile
        && (prefix_len == 0 || strncmp(s->topic_filter, filter_prefix, prefix_len) == 0)
        && (excluded_filter == NULL
            || !az_iot_topic_template__expansions_equal(
                s->topic_filter, excluded_filter, device_id != NULL ? device_id : "")))
    {
      ++count;
    }
  }
  return count;
}

/**
 * @brief Deliver @p message to the handler of slot @p index if, at this call, the slot takes
 *        messages and its filter matches the topic.
 * @return Whether it was delivered.
 */
static bool deliver_to_subscription(
    const az_iot_subscription_registry* registry,
    const char* device_id,
    size_t index,
    const az_iot_mqtt_message* message)
{
  const az_iot_connection_persistent_subscription* s = &registry->entries[index];
  if (!subscription_takes_messages(s) || !subscription_matches_topic(s, device_id, message->topic))
  {
    return false;
  }
  /* Copied first: the handler may withdraw or replace this very entry. */
  az_iot_subscription_deliver_message_callback const deliver = s->deliver_message;
  az_iot_subscription_message_handler const handler = s->message_handler;
  deliver(message, handler);
  return true;
}

size_t az_iot_subscription_registry__deliver_message(
    const az_iot_subscription_registry* registry,
    const char* device_id,
    const az_iot_mqtt_message* message)
{
  const char* const id = device_id != NULL ? device_id : "";
  if (message == NULL || message->topic == NULL)
  {
    return 0;
  }
  /* Copied first: a handler may run do_work(), and the message is the adapter's. */
  uint32_t identifiers[AZ_IOT_MQTT_MAX_SUBSCRIPTION_IDENTIFIERS];
  size_t const identifier_count
      = message->subscription_identifier_count < AZ_IOT_MQTT_MAX_SUBSCRIPTION_IDENTIFIERS
      ? message->subscription_identifier_count
      : AZ_IOT_MQTT_MAX_SUBSCRIPTION_IDENTIFIERS;
  memcpy(identifiers, message->subscription_identifiers, identifier_count * sizeof(uint32_t));

  size_t delivered = 0;
  if (identifier_count == 0)
  {
    /* The broker sent no identifier (none were sent, or it does not support them): every
     * matching subscription gets the message. */
    for (size_t i = 0; i < registry->capacity; ++i)
    {
      delivered += deliver_to_subscription(registry, id, i, message) ? 1u : 0u;
    }
    return delivered;
  }
  for (size_t i = 0; i < identifier_count; ++i)
  {
    bool repeated = false;
    for (size_t j = 0; j < i; ++j)
    {
      repeated = repeated || identifiers[j] == identifiers[i];
    }
    /* An identifier of no slot, or of one whose filter no longer matches, is from a withdrawn
     * subscription or an earlier process. */
    if (!repeated && identifiers[i] >= 1u && identifiers[i] <= registry->capacity)
    {
      delivered += deliver_to_subscription(registry, id, identifiers[i] - 1u, message) ? 1u : 0u;
    }
  }
  return delivered;
}

/* A filter that cannot be sent costs what its refusal would: a FAILS_SESSION one fails the
 * session, a FAILS_SELF one is reported and dropped. An UNSUBSCRIBE is sent again by the next
 * do_work(), and given up when the adapter can never send it or has failed
 * AZ_IOT_SUBSCRIPTION_MAX_UNSUBSCRIBE_FAILURES times. */
az_iot_result az_iot_subscription_registry__write_pending(
    az_iot_subscription_registry* registry,
    const az_iot_subscription_registry_session* session)
{
  if (!session_is_writable(registry, session))
  {
    return AZ_IOT_OK;
  }
  registry->write_pass_pending = false;
  /* Every SUBSCRIBE this pass owes starts its deadline now, so one queued behind a filter the
   * adapter is busy for still times out. */
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    if (registry->entries[i].state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING)
    {
      start_suback_deadline(&registry->entries[i], session);
    }
  }
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state != AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING
        && s->state != AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING)
    {
      continue;
    }
    az_iot_result r = write_subscription(registry, session, i);
    if (r == AZ_IOT_OK)
    {
      continue;
    }
    if (r == AZ_IOT_ERR_BUSY)
    {
      registry->write_pass_pending = true;
      return AZ_IOT_OK;
    }
    if (r == AZ_IOT_ERR_NOT_CONNECTED)
    {
      /* The session is ending; the next one writes it. */
      return AZ_IOT_OK;
    }
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING)
    {
      bool given_up = true;
      if (r == AZ_IOT_ERR_NOT_SUPPORTED || r == AZ_IOT_ERR_INVALID_ARG)
      {
        /* The adapter can never send it. */
        give_up_unsubscribe(registry, session, i, r, 0, NULL, 0);
      }
      else
      {
        given_up = count_unsubscribe_failure(registry, session, i, r, 0, NULL, 0);
      }
      if (given_up)
      {
        /* The owner's callback ran: see below. */
        registry->write_pass_pending = true;
        return AZ_IOT_OK;
      }
      continue;
    }
    if (s->failure_scope != AZ_IOT_SUBSCRIPTION_FAILS_SESSION)
    {
      drop_failed_self_subscription(registry, session, i, r, 0, NULL, 0);
      /* The owner's callback may have changed the registry or ended the session, which @p session
       * cannot show: the rest of the pass waits for the next do_work(). */
      registry->write_pass_pending = true;
      return AZ_IOT_OK;
    }
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_CONNECTION, "could not subscribe '%s' on connect", s->topic_filter);
    return r;
  }
  return AZ_IOT_OK;
}

bool az_iot_subscription_registry__write_pass_pending(const az_iot_subscription_registry* registry)
{
  return registry->write_pass_pending;
}

/* Without Session Present the broker holds no filter. With it, an mqttv5 session keeps its granted
 * filters; an mqttv3 one subscribes them again anyway, as it always has, and only its withdrawn
 * ones still need an UNSUBSCRIBE. */
void az_iot_subscription_registry__apply_connack(
    az_iot_subscription_registry* registry,
    bool session_present,
    bool resumed_session_keeps_grants)
{
  registry->connack_applied = true;
  if (!session_present)
  {
    az_iot_subscription_registry__forget_broker_held(registry);
    return;
  }
  if (resumed_session_keeps_grants)
  {
    return;
  }
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED)
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING;
    }
  }
}

void az_iot_subscription_registry__begin_session(az_iot_subscription_registry* registry)
{
  registry->write_pass_pending = false;
  registry->writable = true;
}

void az_iot_subscription_registry__stop_session(az_iot_subscription_registry* registry)
{
  registry->writable = false;
  registry->write_pass_pending = false;
}

/* A SUBSCRIBE or UNSUBSCRIBE without its ack may not have reached the broker, so it is pending
 * again. If the session's CONNACK never updated the registry (it was refused, ignored after
 * close(), or never came), what the broker holds is unknown, so granted filters are subscribed
 * again too. */
void az_iot_subscription_registry__end_session(az_iot_subscription_registry* registry)
{
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING)
    {
      /* The SUBSCRIBE may have been granted: if the broker session resumes, it may hold it. */
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING;
      s->broker_hold = AZ_IOT_CONNECTION_BROKER_MAY_HOLD_FROM_EARLIER_GRANT;
    }
    else if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED && !registry->connack_applied)
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING;
    }
    else if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBING)
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING;
    }
    s->suback_deadline_ms = 0;
  }
  registry->connack_applied = false;
  registry->writable = false;
  registry->write_pass_pending = false;
}

bool az_iot_subscription_registry__required_granted(const az_iot_subscription_registry* registry)
{
  return registry->writable && required_subscriptions_not_granted(registry) == 0;
}

bool az_iot_subscription_registry__required_ack_overdue(
    const az_iot_subscription_registry* registry)
{
  if (!registry->writable)
  {
    return false;
  }
  uint64_t const now = az_iot_time_mono_ms();
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    const az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->failure_scope == AZ_IOT_SUBSCRIPTION_FAILS_SESSION
        && (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING
            || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING)
        && s->suback_deadline_ms != 0 && now >= s->suback_deadline_ms)
    {
      return true;
    }
  }
  return false;
}

az_iot_subscription_registry_ack_outcome az_iot_subscription_registry__settle_subscribe_ack(
    az_iot_subscription_registry* registry,
    const az_iot_subscription_registry_session* session,
    const az_iot_mqtt_event* ack)
{
  size_t i = 0;
  while (i < registry->capacity
         && (registry->entries[i].state != AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING
             || registry->entries[i].packet_id != ack->packet_id))
  {
    ++i;
  }
  if (i == registry->capacity)
  {
    return AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_UNTRACKED;
  }
  az_iot_connection_persistent_subscription* s = &registry->entries[i];
  const bool gated = s->failure_scope == AZ_IOT_SUBSCRIPTION_FAILS_SESSION;
  size_t const reason_string_len = ack->reason_string != NULL ? ack->reason_string_len : 0;
  s->suback_deadline_ms = 0;

  if (ack->status == AZ_IOT_OK)
  {
    s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED;
    s->broker_hold = AZ_IOT_CONNECTION_BROKER_MAY_HOLD_FROM_EARLIER_GRANT;
    if (!gated)
    {
      az_iot_connection_persistent_subscription const entry = *s;
      notify_subscription_result(
          session,
          AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE,
          &entry,
          AZ_IOT_OK,
          ack->protocol_code,
          ack->reason_string,
          reason_string_len);
    }
    return AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_SETTLED;
  }

  if (!gated && ack->status == AZ_IOT_ERR_SUBSCRIPTION_REFUSED)
  {
    drop_failed_self_subscription(
        registry,
        session,
        i,
        ack->status,
        ack->protocol_code,
        ack->reason_string,
        reason_string_len);
    return AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_SETTLED;
  }
  if (!gated)
  {
    /* Not the broker's verdict on the filter (Paho reports a local failure this way), so it is
     * kept for the next write pass, which its owner registering it again starts, or the next
     * session does. No pass is started for it here: a broker that keeps failing it would be asked
     * forever. */
    az_iot_connection_persistent_subscription const entry = *s;
    log_failed_self_subscription(
        entry.topic_filter,
        ack->protocol_code,
        ack->reason_string,
        reason_string_len,
        "kept for the next write pass");
    s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING;
    s->broker_hold = AZ_IOT_CONNECTION_BROKER_MAY_HOLD_FROM_EARLIER_GRANT;
    notify_subscription_result(
        session,
        AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE,
        &entry,
        ack->status,
        ack->protocol_code,
        ack->reason_string,
        reason_string_len);
    return AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_SETTLED;
  }
  AZ_IOT_LOG_ERRORF(
      AZ_IOT_LOG_COMPONENT_CONNECTION,
      "broker refused '%s' on connect (reason_code=%d)",
      s->topic_filter,
      (int)ack->protocol_code);
  return AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_REQUIRED_REFUSED;
}

/* A granted UNSUBSCRIBE frees the slot. One the broker refused (AZ_IOT_ERR_SUBSCRIPTION_REFUSED,
 * whatever protocol_code says) counts towards giving it up. Any other failure is local (Paho
 * reports one this way, as the session ends): pending again, uncounted, for the next write pass. */
bool az_iot_subscription_registry__settle_unsubscribe_ack(
    az_iot_subscription_registry* registry,
    const az_iot_subscription_registry_session* session,
    const az_iot_mqtt_event* ack)
{
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state != AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBING || s->packet_id != ack->packet_id)
    {
      continue;
    }
    if (ack->status == AZ_IOT_OK)
    {
      memset(s, 0, sizeof(*s));
    }
    else if (ack->status == AZ_IOT_ERR_SUBSCRIPTION_REFUSED)
    {
      (void)count_unsubscribe_failure(
          registry,
          session,
          i,
          ack->status,
          ack->protocol_code,
          ack->reason_string,
          ack->reason_string != NULL ? ack->reason_string_len : 0);
    }
    else
    {
      AZ_IOT_LOG_WARNF(
          AZ_IOT_LOG_COMPONENT_CONNECTION,
          "unsubscribe '%s' failed locally (%d); pending again",
          s->topic_filter,
          (int)ack->status);
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBE_PENDING;
    }
    return true;
  }
  return false;
}

/* Every granted filter must be subscribed again, and every withdrawal is moot. */
void az_iot_subscription_registry__forget_broker_held(az_iot_subscription_registry* registry)
{
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (subscription_is_withdrawing(s))
    {
      memset(s, 0, sizeof(*s));
      continue;
    }
    s->broker_hold = AZ_IOT_CONNECTION_BROKER_HOLDS_NOTHING;
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED)
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBE_PENDING;
    }
  }
}

/* Without this, a device reassigned from mqttv3 to mqttv5 would re-issue its $iothub/... filters at
 * the new hub, which does not grant them -- and once CONNECTED is gated on those SUBACKs, the
 * session could never come up and the application would never get the callback that would have
 * removed them. See docs/eng/connection-c.md section 5.3. */
void az_iot_subscription_registry__drop_other_profiles(
    az_iot_subscription_registry* registry,
    const az_iot_subscription_registry_session* session,
    az_iot_connection_profile profile)
{
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_FREE || s->profile == profile)
    {
      continue;
    }
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_CONNECTION,
        "dropping '%s' -- registered for a different hub generation than the one now "
        "assigned",
        s->topic_filter);
    az_iot_connection_persistent_subscription entry = *s;
    if (!subscription_is_live(s))
    {
      entry.on_result = NULL;
    }
    memset(s, 0, sizeof(*s));
    notify_subscription_result(
        session,
        AZ_IOT_SUBSCRIPTION_OPERATION_SUBSCRIBE,
        &entry,
        AZ_IOT_ERR_NOT_SUPPORTED,
        0,
        NULL,
        0);
  }
}

void az_iot_subscription_registry__expire_suback_deadlines(az_iot_subscription_registry* registry)
{
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    if (registry->entries[i].suback_deadline_ms != 0)
    {
      registry->entries[i].suback_deadline_ms = 1;
    }
  }
}
