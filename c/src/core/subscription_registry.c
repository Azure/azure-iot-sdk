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
static bool can_write(
    const az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session)
{
  return r->open && session->mqtt_client != NULL && session->mqtt_client->iface != NULL;
}

/** @brief Whether the owner of @p s still wants it subscribed. */
static bool subscription_is_live(const az_iot_connection_persistent_subscription* s)
{
  return s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE
      || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING
      || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED;
}

/** @brief Whether @p s was withdrawn and still owes or awaits its UNSUBSCRIBE. */
static bool subscription_is_withdrawing(const az_iot_connection_persistent_subscription* s)
{
  return s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE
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

/* Release slot @p index; its owner and callback are forgotten at once. Another live entry with the
 * same wire filter inherits what the broker may hold, so it alone owes any later UNSUBSCRIBE.
 * Otherwise the broker is told when it may hold the filter; an mqttv3 entry is not kept between
 * sessions to tell it, as before. */
static void release_subscription(
    az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    size_t index)
{
  az_iot_connection_persistent_subscription* s = &r->entries[index];
  for (size_t i = 0; i < r->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* other = &r->entries[i];
    if (i != index && subscription_is_live(other)
        && subscription_filters_match(session, other->topic_filter, s->topic_filter))
    {
      /* The hold predates any SUBSCRIBE the other entry has in flight. */
      other->broker_may_hold = other->broker_may_hold || s->broker_may_hold;
      other->broker_held_before_subscribe
          = other->broker_held_before_subscribe || s->broker_may_hold;
      memset(s, 0, sizeof(*s));
      return;
    }
  }
  if (!s->broker_may_hold || (!r->open && s->profile == AZ_IOT_CONNECTION_PROFILE_MQTT_V3))
  {
    memset(s, 0, sizeof(*s));
    return;
  }
  s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE;
  s->owner = NULL;
  s->on_result = NULL;
}

/** @brief FAILS_SESSION filters not yet granted: CONNECTED waits for them. */
static size_t gated_subscriptions_awaited(const az_iot_subscription_registry* r)
{
  size_t awaited = 0;
  for (size_t i = 0; i < r->capacity; ++i)
  {
    const az_iot_connection_persistent_subscription* s = &r->entries[i];
    if (s->failure_scope == AZ_IOT_SUBSCRIPTION_FAILS_SESSION
        && (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE
            || s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING))
    {
      ++awaited;
    }
  }
  return awaited;
}

/**
 * @brief Tell the owner of a FAILS_SELF filter how its SUBSCRIBE ended.
 * @param entry A copy of the slot: the callback may withdraw or re-register the filter, and a
 *        slot released before it runs is already cleared.
 */
static void notify_subscription_result(
    const az_iot_subscription_registry_session* session,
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
        entry->topic_filter, result, protocol_code, reason_string, reason_string_len, entry->owner);
    (*session->callback_depth)--;
  }
}

/* A FAILS_SELF filter did not come up. Its owner is told; the connection stays up. A refusal
 * (@p dropped) releases the entry, so a reconnect cannot silently re-issue it; it is released
 * before the callback runs, so a callback that re-registers can claim the slot. The refused
 * SUBSCRIBE granted nothing, so only an earlier grant is still held: another owner of the filter
 * inherits it, else an UNSUBSCRIBE follows on the next write pass. Anything else keeps the entry
 * for the next session. */
static void settle_failed_self_subscription(
    az_iot_subscription_registry* r,
    const az_iot_subscription_registry_session* session,
    size_t index,
    bool dropped,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len)
{
  az_iot_connection_persistent_subscription* s = &r->entries[index];
  az_iot_connection_persistent_subscription const entry = *s;

  int const logged_reason_length
      = reason_string != NULL && reason_string_len <= INT32_MAX ? (int)reason_string_len : 0;
  AZ_IOT_LOG_WARNF(
      AZ_IOT_LOG_COMPONENT_CONNECTION,
      "subscription '%s' failed (reason_code=%d reason='%.*s'); %s, connection stays up",
      entry.topic_filter,
      (int)protocol_code,
      logged_reason_length,
      logged_reason_length > 0 ? reason_string : "",
      dropped ? "dropping it" : "kept for the next session");
  if (!dropped)
  {
    s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE;
  }
  else
  {
    s->broker_may_hold = s->broker_held_before_subscribe;
    release_subscription(r, session, index);
  }
  if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE)
  {
    r->write_retry = true;
  }
  notify_subscription_result(
      session, &entry, reason, protocol_code, reason_string, reason_string_len);
}

/**
 * @brief Write the SUBSCRIBE or UNSUBSCRIBE slot @p index owes, with `{deviceId}` expanded.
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
  if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE)
  {
    s->broker_held_before_subscribe = s->broker_may_hold;
  }
  char filter[AZ_IOT_PERSISTENT_SUB_TOPIC_MAX + AZ_IOT_DPS_DEVICE_ID_BUF];
  az_iot_result result = az_iot_topic_template__expand(
      s->topic_filter, session->device_id, filter, sizeof(filter), NULL);
  if (result != AZ_IOT_OK)
  {
    return result;
  }
  uint16_t pid = 0;
  if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE)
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
  if (s->suback_deadline_ms == 0)
  {
    /* Not moved by a retry, so an adapter that stays busy still times out. */
    s->suback_deadline_ms
        = az_iot_time_mono_ms() + (uint64_t)session->suback_timeout_seconds * 1000u;
  }
  result = mqtt->iface->subscribe(mqtt, filter, s->qos, &pid);
  if (result == AZ_IOT_OK)
  {
    s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING;
    s->packet_id = pid;
    s->broker_may_hold = true;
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

/* The slot a new registration of @p topic_filter takes: one withdrawing the same wire filter (taken
 * back), else a free one. A withdrawal of another filter keeps its slot until it is settled. The
 * capacity when none. */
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
    az_iot_subscription_result_callback on_result)
{
  size_t n = strlen(topic_filter);
  if (n == 0 || n + 1 > AZ_IOT_PERSISTENT_SUB_TOPIC_MAX)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  size_t const count = registry->capacity;
  size_t slot = find_live_subscription(registry, owner, topic_filter);
  if (slot != count && registry->entries[slot].qos == qos)
  {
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
  s->suback_deadline_ms = 0;
  s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE;

  /* Written now when the session can carry it -- the connection is up, or its restore is still in
   * flight and this filter can join it. Feature clients rebuilt from the CONNECTED callback take
   * this path, so the ack is correlated like any other. Otherwise the next session writes it. */
  if (can_write(registry, session))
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
  release_subscription(registry, session, slot);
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
    if (subscription_is_live(&registry->entries[i]) && registry->entries[i].owner == owner)
    {
      release_subscription(registry, session, i);
      ++removed;
    }
  }
  return removed;
}

/* A filter that cannot be written is scoped as its refusal would be: a FAILS_SESSION one fails the
 * session, a FAILS_SELF one is reported and dropped. A withdrawal stays owed for a later pass
 * unless the adapter can never write it. */
az_iot_result az_iot_subscription_registry__write_owed(
    az_iot_subscription_registry* registry,
    const az_iot_subscription_registry_session* session)
{
  if (!can_write(registry, session))
  {
    return AZ_IOT_OK;
  }
  registry->write_retry = false;
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state != AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE
        && s->state != AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE)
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
      registry->write_retry = true;
      return AZ_IOT_OK;
    }
    if (r == AZ_IOT_ERR_NOT_CONNECTED)
    {
      /* The session is ending; the next one writes it. */
      return AZ_IOT_OK;
    }
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE)
    {
      bool const never_writable = r == AZ_IOT_ERR_NOT_SUPPORTED || r == AZ_IOT_ERR_INVALID_ARG;
      AZ_IOT_LOG_WARNF(
          AZ_IOT_LOG_COMPONENT_CONNECTION,
          "could not unsubscribe '%s' (%d); %s",
          s->topic_filter,
          (int)r,
          never_writable ? "forgetting it" : "owed again");
      if (never_writable)
      {
        memset(s, 0, sizeof(*s));
      }
      continue;
    }
    if (s->failure_scope != AZ_IOT_SUBSCRIPTION_FAILS_SESSION)
    {
      settle_failed_self_subscription(registry, session, i, true, r, 0, NULL, 0);
      /* The owner's callback may have changed the registry or ended the session, which @p session
       * cannot show: the rest of the pass waits for the next do_work(). */
      registry->write_retry = true;
      return AZ_IOT_OK;
    }
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_CONNECTION, "could not subscribe '%s' on connect", s->topic_filter);
    return r;
  }
  return AZ_IOT_OK;
}

bool az_iot_subscription_registry__has_write_retry(const az_iot_subscription_registry* registry)
{
  return registry->write_retry;
}

/* Without Session Present the broker holds no filter. With it, an mqttv5 session keeps its granted
 * entries; an mqttv3 one re-subscribes them anyway, as it always has, and only its withdrawn ones
 * still owe an UNSUBSCRIBE. */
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
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE;
    }
  }
}

void az_iot_subscription_registry__begin_session(az_iot_subscription_registry* registry)
{
  registry->write_retry = false;
  registry->open = true;
}

void az_iot_subscription_registry__stop_session(az_iot_subscription_registry* registry)
{
  registry->open = false;
  registry->write_retry = false;
}

/* If its CONNACK never updated the registry (it was refused, ignored after close(), or never came),
 * what the broker holds is unknown, so granted entries are subscribed again too. */
void az_iot_subscription_registry__end_session(az_iot_subscription_registry* registry)
{
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING
        || (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED && !registry->connack_applied))
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE;
    }
    else if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_UNSUBSCRIBING)
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE;
    }
    s->suback_deadline_ms = 0;
  }
  registry->connack_applied = false;
  registry->open = false;
  registry->write_retry = false;
}

bool az_iot_subscription_registry__required_granted(const az_iot_subscription_registry* registry)
{
  return registry->open && gated_subscriptions_awaited(registry) == 0;
}

bool az_iot_subscription_registry__required_ack_overdue(
    const az_iot_subscription_registry* registry)
{
  if (!registry->open)
  {
    return false;
  }
  uint64_t const now = az_iot_time_mono_ms();
  for (size_t i = 0; i < registry->capacity; ++i)
  {
    const az_iot_connection_persistent_subscription* s = &registry->entries[i];
    if (s->failure_scope == AZ_IOT_SUBSCRIPTION_FAILS_SESSION
        && (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE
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
    if (!gated)
    {
      az_iot_connection_persistent_subscription const entry = *s;
      notify_subscription_result(
          session, &entry, AZ_IOT_OK, ack->protocol_code, ack->reason_string, reason_string_len);
    }
    return AZ_IOT_SUBSCRIPTION_REGISTRY_ACK_SETTLED;
  }

  if (!gated)
  {
    /* Only a refusal is the broker's verdict on the filter; anything else (a SUBSCRIBE that ended
     * without a SUBACK, say) is retried on the next session. */
    settle_failed_self_subscription(
        registry,
        session,
        i,
        ack->status == AZ_IOT_ERR_SUBSCRIPTION_REFUSED,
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

/* The entry is freed; an UNSUBSCRIBE that failed is owed again on a session that resumes this
 * broker session. */
bool az_iot_subscription_registry__settle_unsubscribe_ack(
    az_iot_subscription_registry* registry,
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
    else
    {
      AZ_IOT_LOG_WARNF(
          AZ_IOT_LOG_COMPONENT_CONNECTION,
          "unsubscribe '%s' failed (reason_code=%d); owed again",
          s->topic_filter,
          (int)ack->protocol_code);
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_UNSUBSCRIBE;
    }
    return true;
  }
  return false;
}

/* Every granted entry is owed again and every withdrawal is moot. */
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
    s->broker_may_hold = false;
    s->broker_held_before_subscribe = false;
    if (s->state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBED)
    {
      s->state = AZ_IOT_CONNECTION_SUBSCRIPTION_TO_SUBSCRIBE;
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
    notify_subscription_result(session, &entry, AZ_IOT_ERR_NOT_SUPPORTED, 0, NULL, 0);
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
