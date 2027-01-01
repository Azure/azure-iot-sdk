// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief MQTT v5 twin client, hub protocol 2.0 (twin spec sections 3-4).
 *
 * Device -> service on `ih/{id}/srv`, service -> device on `ih/{id}/dev/twin`,
 * protobuf bodies (common/Protos/twin.proto) at QoS 0, message kind in the `type`
 * user property. GET and reported patch correlate on a per-send UUID;
 * desired-patch carries none.
 *
 * At most one GET and one reported patch are on the wire, each in its own
 * delivery tracker entry. The twin owns every resend: on its twin spec 4.6
 * timeout, after a retryable answer, and (patch only) on the next CONNECTED.
 * Application GETs wait in the workspace and share the wire GET with the
 * client's own needs (the reported version for a patch, a desired resync).
 * Desired patches that arrive during a resync wait in the borrowed desired
 * patch buffer until the GET answers.
 *
 * Tracker callbacks and nested API calls only change state; the work they
 * cause (sending, application callbacks) runs in one pass, run_passes().
 */
#include <stdbool.h>
#include <string.h>

#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/mqttv5/az_iot_twin_client.h"

#include "internal/connection_client_internal.h"
#include "internal/deadline.h"
#include "internal/defensive_timeout.h"
#include "internal/delivery_tracker.h"
#include "internal/log_internal.h"
#include "internal/mono_time.h"
#include "internal/proto3.h"
#include "internal/span_writer.h"
#include "internal/workspace.h"

#define TWIN_TOPIC_ROOT "ih/"
#define TWIN_INBOUND_SUFFIX "/dev/twin"
#define TWIN_OUTBOUND_SUFFIX AZ_IOT_SERVICE_BOUND_TOPIC_SUFFIX

/* Outbound `type` values carry the schema version; inbound ones are matched as
 * "<name>:" TWIN_SCHEMA_VERSION. */
#define TWIN_TYPE_KEY "type"
#define TWIN_SCHEMA_VERSION "1"
#define TWIN_CONTENT_TYPE "application/protobuf"
#define TWIN_TYPE_GET "twin-get:1"
#define TWIN_TYPE_REPORTED_PATCH "twin-reported-patch:1"
#define TWIN_TYPE_GET_RESPONSE "twin-get-response"
#define TWIN_TYPE_PATCH_RESPONSE "twin-reported-patch-response"
#define TWIN_TYPE_DESIRED_PATCH "desired-patch"

/* twin.proto field numbers. */
#define TWIN_F_GET_SECTIONS 1u
#define TWIN_F_GET_IF_NOT_MATCH_DESIRED 2u
#define TWIN_F_GET_IF_NOT_MATCH_REPORTED 3u
#define TWIN_F_PATCH_VERSION 1u
#define TWIN_F_PATCH_PAYLOAD 2u
#define TWIN_F_GET_RESP_DESIRED_VERSION 1u
#define TWIN_F_GET_RESP_REPORTED_VERSION 2u
#define TWIN_F_GET_RESP_DESIRED_PAYLOAD 3u
#define TWIN_F_GET_RESP_REPORTED_PAYLOAD 4u
#define TWIN_F_REPORTED_IF_MATCH 1u
#define TWIN_F_REPORTED_PAYLOAD 2u
#define TWIN_F_PATCH_RESP_RESULT 1u
#define TWIN_F_PATCH_RESP_VERSION 2u

/* Largest TwinGet body: three varint fields, each a one-byte key (field <= 15)
 * and a value of at most AZ_IOT_PROTO3_VARINT_MAX_BYTES. */
#define TWIN_GET_BODY_MAX (3u * (1u + AZ_IOT_PROTO3_VARINT_MAX_BYTES))

/* Room kept after a framed patch payload for field 1 (if_match), appended at each send. */
#define TWIN_PATCH_IF_MATCH_FIELD_MAX (1u + AZ_IOT_PROTO3_VARINT_MAX_BYTES)

/* Tracker entries: fixed, one per wire request. */
#define TWIN_GET_ENTRY 0u
#define TWIN_PATCH_ENTRY 1u

/* A buffered desired patch: its version, its payload length, then the payload. */
#define TWIN_DESIRED_RECORD_HEADER (sizeof(uint64_t) + sizeof(uint32_t))

/* A need joins the wire GET only this long after it was sent: the service answers a GET only up
 * to 2 minutes old (twin spec section 9.1). */
#define TWIN_GET_ATTACH_WINDOW_MS 120000u

#define TI(t) ((t)->_internal)

/* The public arrays are sized by the public constants but filled and compared
 * with the core's; fail the build if they diverge. */
typedef char az_iot_twin_correlation_id_len_agrees
    [(AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN == AZ_IOT_CORRELATION_UUID_LEN) ? 1 : -1];
typedef char
    az_iot_twin_get_body_fits[(TWIN_GET_BODY_MAX <= AZ_IOT_MQTTV5_TWIN_GET_BODY_MAX) ? 1 : -1];
/* Field 2 of the largest patch (tag, 3-byte length) plus field 1 fit the documented overhead. */
typedef char az_iot_twin_patch_framing_fits
    [(4u + TWIN_PATCH_IF_MATCH_FIELD_MAX <= AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD) ? 1 : -1];
typedef char az_iot_twin_desired_record_overhead_agrees
    [(TWIN_DESIRED_RECORD_HEADER == AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_RECORD_OVERHEAD) ? 1 : -1];

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

/** @brief True when the `type` user property is exactly "<want>:1". */
static bool type_is(const az_iot_mqtt_message* msg, const char* want)
{
  az_iot_mqtt_user_property_view type;
  if (az_iot_mqtt_user_properties_find(&msg->user_properties, TWIN_TYPE_KEY, &type) != AZ_IOT_OK)
  {
    return false;
  }
  size_t const n = strlen(want);
  size_t const v = strlen(TWIN_SCHEMA_VERSION);
  return type.value_len == n + 1 + v && memcmp(type.value, want, n) == 0 && type.value[n] == ':'
      && memcmp(type.value + n + 1, TWIN_SCHEMA_VERSION, v) == 0;
}

/** @brief True when @p topic is exactly `ih/{id}/dev/twin` (dispatch matches by prefix). */
static bool topic_is_inbound(const az_iot_mqttv5_twin_client* t, const char* topic)
{
  return TI(t).inbound_topic_len > 0 && strlen(topic) == TI(t).inbound_topic_len;
}

/** @brief True when @p msg answers @p wire: it is on the wire and @p msg carries its id. */
static bool message_answers(
    const az_iot_mqtt_message* msg,
    const az_iot_mqttv5_twin_wire_request* wire)
{
  return wire->live && msg->correlation_data
      && msg->correlation_data_len == AZ_IOT_CORRELATION_UUID_LEN
      && memcmp(msg->correlation_data, wire->correlation_id, AZ_IOT_CORRELATION_UUID_LEN) == 0;
}

/** @brief The wire request tracker entry @p entry_index holds. */
static az_iot_mqttv5_twin_wire_request* wire_request_of_entry(
    az_iot_mqttv5_twin_client* t,
    size_t entry_index)
{
  return entry_index == TWIN_GET_ENTRY ? &TI(t).get : &TI(t).patch;
}

/** @brief Withdraw @p wire from the tracker; an answer to it is then dropped. */
static void cancel_wire_request(az_iot_mqttv5_twin_client* t, az_iot_mqttv5_twin_wire_request* wire)
{
  if (wire->live)
  {
    wire->live = false;
    az_iot_delivery_tracker__cancel(
        &TI(t).tracker, wire == &TI(t).get ? TWIN_GET_ENTRY : TWIN_PATCH_ENTRY);
  }
}

/** @brief Arm @p wire's resend deadline at its twin spec 4.6 timeout from now. */
static void arm_wire_request_resend(
    az_iot_mqttv5_twin_client* t,
    az_iot_mqttv5_twin_wire_request* wire)
{
  az_iot_deadline__arm_after_ms(
      &wire->resend_deadline,
      az_iot_time_mono_ms(),
      az_iot_connection_client__defensive_timeout_ms(
          TI(t).conn, az_iot_defensive_timeout__next_attempt(wire->consecutive_timeouts)));
}

/** @brief @p wire was answered: the next timeout is attempt 1 again (twin spec 4.6). */
static void note_wire_request_answered(
    az_iot_mqttv5_twin_client* t,
    az_iot_mqttv5_twin_wire_request* wire)
{
  cancel_wire_request(t, wire);
  wire->consecutive_timeouts = 0;
  az_iot_deadline__clear(&wire->resend_deadline);
}

/** @brief Whether @p deadline is armed and has passed. */
static bool deadline_passed(const az_iot_deadline* deadline)
{
  return az_iot_deadline__is_set(deadline)
      && az_iot_deadline__has_passed(deadline, az_iot_time_mono_ms());
}

/** @brief A new reported version, or a new need for one: GET answers sent before it are stale. */
static void set_reported_version(az_iot_mqttv5_twin_client* t, uint64_t version)
{
  TI(t).reported_version = version;
  TI(t).reported_generation++;
}

/* ------------------------------------------------------------------------- */
/* needs: what the wire GET must ask for                                     */
/* ------------------------------------------------------------------------- */

/** @brief Whether @p waiter still waits for an answer. */
static bool waiter_is_waiting(const az_iot_mqttv5_twin_get_waiter* waiter)
{
  return waiter->in_use && waiter->failure == AZ_IOT_OK;
}

/** @brief The client's own need for the reported version, if any, in @p out. */
static bool get_reported_version_need(
    const az_iot_mqttv5_twin_client* t,
    az_iot_mqttv5_twin_get_options* out)
{
  if (!TI(t).patch_active || TI(t).patch_completed || !TI(t).patch_needs_reported_version)
  {
    return false;
  }
  memset(out, 0, sizeof(*out));
  /* Learning if_match needs only the version, which every answer carries (twin spec 5 rules 13,
   * 14); a version that contradicts the patch asks for a reported GET (twin spec 4.5 rule 6). */
  out->sections = TI(t).patch_if_match == 0u ? AZ_IOT_MQTTV5_TWIN_SECTIONS_UNSPECIFIED
                                             : AZ_IOT_MQTTV5_TWIN_SECTIONS_REPORTED;
  return true;
}

/** @brief Whether desired updates run: enabled in the options and a handler set (twin spec 4.1). */
static bool desired_updates_active(const az_iot_mqttv5_twin_client* t)
{
  return TI(t).desired_updates && TI(t).desired_handler != NULL;
}

/** @brief The desired GET of a resync (twin spec 4.2, 4.3), if any, in @p out. */
static bool get_desired_need(
    const az_iot_mqttv5_twin_client* t,
    az_iot_mqttv5_twin_get_options* out)
{
  if (!desired_updates_active(t) || !TI(t).desired_resyncing)
  {
    return false;
  }
  memset(out, 0, sizeof(*out));
  out->sections = AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED;
  out->if_not_match_desired = TI(t).desired_version;
  return true;
}

/**
 * @brief Add @p need to @p merged: the sections' union; per section the filter both agree on,
 *        else none.
 */
static void merge_get_need(
    az_iot_mqttv5_twin_get_options* merged,
    const az_iot_mqttv5_twin_get_options* need)
{
  unsigned const both = (unsigned)merged->sections & (unsigned)need->sections;
  if ((unsigned)need->sections & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED)
  {
    merged->if_not_match_desired = ((both & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED) == 0u
                                    || merged->if_not_match_desired == need->if_not_match_desired)
        ? need->if_not_match_desired
        : 0u;
  }
  if ((unsigned)need->sections & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_REPORTED)
  {
    merged->if_not_match_reported
        = ((both & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_REPORTED) == 0u
           || merged->if_not_match_reported == need->if_not_match_reported)
        ? need->if_not_match_reported
        : 0u;
  }
  merged->sections
      = (az_iot_mqttv5_twin_sections)((unsigned)merged->sections | (unsigned)need->sections);
}

/** @brief Whether a GET for @p get answers @p need: every section, with no other filter. */
static bool get_answers_need(
    const az_iot_mqttv5_twin_get_options* get,
    const az_iot_mqttv5_twin_get_options* need)
{
  unsigned const sections = (unsigned)need->sections;
  return (sections & ~(unsigned)get->sections) == 0u
      && ((sections & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED) == 0u
          || get->if_not_match_desired == 0u
          || get->if_not_match_desired == need->if_not_match_desired)
      && ((sections & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_REPORTED) == 0u
          || get->if_not_match_reported == 0u
          || get->if_not_match_reported == need->if_not_match_reported);
}

/** @brief Waiters on the wire GET wait for the next one instead. */
static void detach_waiters(az_iot_mqttv5_twin_client* t)
{
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    TI(t).waiters[i].attached = false;
  }
}

/** @brief Waiters on the wire GET complete with @p failure on the next pass. */
static void fail_attached_waiters(az_iot_mqttv5_twin_client* t, az_iot_result failure)
{
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    az_iot_mqttv5_twin_get_waiter* waiter = &TI(t).waiters[i];
    if (waiter_is_waiting(waiter) && waiter->attached)
    {
      waiter->failure = failure;
    }
  }
}

/** @brief Stop the wire GET: its answer is dropped and every need waits for the next one. */
static void drop_wire_get(az_iot_mqttv5_twin_client* t)
{
  cancel_wire_request(t, &TI(t).get);
  detach_waiters(t);
  TI(t).get_answers_desired_need = false;
  TI(t).get_answers_reported_need = false;
}

/* ------------------------------------------------------------------------- */
/* publishing                                                                */
/* ------------------------------------------------------------------------- */

/** @brief Build `ih/{device_id}<suffix>`. */
static az_iot_result build_topic(
    az_iot_connection_client* conn,
    const char* suffix,
    char (*topic)[AZ_IOT_MQTTV5_TWIN_TOPIC_MAX],
    size_t* out_len)
{
  const char* device_id = az_iot_connection_client__device_id(conn);
  if (!device_id)
  {
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "the device id is not assigned yet");
    return AZ_IOT_ERR_NOT_CONNECTED;
  }
  const char* parts[] = { TWIN_TOPIC_ROOT, device_id, suffix };
  if (az_iot_span_writer_build_str(AZ_SPAN_FROM_BUFFER(*topic), out_len, parts, 3) != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "the '%s' topic did not fit AZ_IOT_MQTTV5_TWIN_TOPIC_MAX bytes",
        suffix);
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  return AZ_IOT_OK;
}

/** @brief Encode TwinGet from @p opts; proto3 omits zero fields. */
static bool encode_get_body(
    const az_iot_mqttv5_twin_get_options* opts,
    uint8_t* body,
    size_t cap,
    size_t* out_len)
{
  *out_len = 0;
  return (!opts->sections
          || az_iot_proto3_write_varint_field(
              body, cap, out_len, TWIN_F_GET_SECTIONS, (uint64_t)opts->sections))
      && (!opts->if_not_match_desired
          || az_iot_proto3_write_varint_field(
              body, cap, out_len, TWIN_F_GET_IF_NOT_MATCH_DESIRED, opts->if_not_match_desired))
      && (!opts->if_not_match_reported
          || az_iot_proto3_write_varint_field(
              body, cap, out_len, TWIN_F_GET_IF_NOT_MATCH_REPORTED, opts->if_not_match_reported));
}

/**
 * @brief Tracker encode(): the wire request of @p entry_index, built at each send. The patch's
 *        if_match (field 1) is appended after its framed payload (field 2).
 * @return AZ_IOT_OK; any other error discards the request.
 */
static az_iot_result encode_wire_request(void* owner, size_t entry_index, az_iot_mqtt_message* out)
{
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)owner;
  az_iot_result r = build_topic(TI(t).conn, TWIN_OUTBOUND_SUFFIX, &TI(t).outbound_topic, NULL);
  if (r != AZ_IOT_OK)
  {
    return r;
  }

  const uint8_t* body = TI(t).get_body;
  size_t body_len = 0;
  if (entry_index == TWIN_PATCH_ENTRY)
  {
    uint8_t* buffer = az_span_ptr(TI(t).encode_buffer);
    body_len = TI(t).patch_framed_length;
    if (!az_iot_proto3_write_varint_field(
            buffer,
            (size_t)az_span_size(TI(t).encode_buffer),
            &body_len,
            TWIN_F_REPORTED_IF_MATCH,
            TI(t).patch_if_match))
    {
      return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
    }
    body = buffer;
    TI(t).outbound_type.value = TWIN_TYPE_REPORTED_PATCH;
  }
  else
  {
    if (!encode_get_body(&TI(t).get_options, TI(t).get_body, sizeof(TI(t).get_body), &body_len))
    {
      return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
    }
    TI(t).outbound_type.value = TWIN_TYPE_GET;
  }
  TI(t).outbound_type.key = TWIN_TYPE_KEY;

  memset(out, 0, sizeof(*out));
  out->topic = TI(t).outbound_topic;
  out->payload = body;
  out->payload_len = body_len;
  out->qos = AZ_IOT_MQTT_QOS_0; /* answered by a response message, not a PUBACK */
  out->content_type = TWIN_CONTENT_TYPE;
  out->user_properties = az_iot_mqtt_user_properties_from_array(&TI(t).outbound_type, 1);
  out->correlation_data = wire_request_of_entry(t, entry_index)->correlation_id;
  out->correlation_data_len = AZ_IOT_CORRELATION_UUID_LEN;
  return AZ_IOT_OK;
}

/** @brief Tracker on_sent(): the service may now apply the patch. */
static void note_wire_request_sent(void* owner, size_t entry_index)
{
  if (entry_index == TWIN_PATCH_ENTRY)
  {
    TI((az_iot_mqttv5_twin_client*)owner).patch_ever_sent = true;
  }
}

static void reset_for_identity_change(az_iot_mqttv5_twin_client* t);
static void complete_patch(
    az_iot_mqttv5_twin_client* t,
    az_iot_result status,
    az_iot_mqttv5_twin_patch_status patch_status,
    uint64_t version);

/**
 * @brief Tracker on_complete(): a wire request ended without its answer. Only state changes
 *        here; the next pass acts. A cancelled request reports nothing.
 *
 * A discard by an identity change resets the client. Any other discard cannot be sent at all:
 * its GET waiters or the patch fail with AZ_IOT_ERR_NOT_ENOUGH_SPACE, and a patch sent before
 * makes the reported version unknown. A lost session drops the
 * GET; the patch is sent again on CONNECTED.
 */
static void record_wire_request_outcome(
    void* owner,
    size_t entry_index,
    az_iot_delivery_tracker_outcome outcome,
    const az_iot_publish_result* detail)
{
  (void)detail;
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)owner;
  az_iot_mqttv5_twin_wire_request* wire = wire_request_of_entry(t, entry_index);
  if (!wire->live)
  {
    return;
  }
  wire->live = false;
  TI(t).work_pending = true;
  if (outcome == AZ_IOT_DELIVERY_TRACKER_OUTCOME_DISCARDED
      && TI(t).conn->identity_changes != TI(t).identity_changes_seen)
  {
    reset_for_identity_change(t);
    return;
  }
  bool const discarded = outcome == AZ_IOT_DELIVERY_TRACKER_OUTCOME_DISCARDED;
  if (entry_index == TWIN_GET_ENTRY)
  {
    if (discarded)
    {
      AZ_IOT_LOG_ERROR(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "a GET could not be sent");
      fail_attached_waiters(t, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
      /* The client's own needs wait for the GET's timeout instead of failing again now. */
      arm_wire_request_resend(t, &TI(t).get);
    }
    else
    {
      az_iot_deadline__clear(&TI(t).get.resend_deadline);
    }
    drop_wire_get(t);
  }
  else if (discarded)
  {
    AZ_IOT_LOG_ERROR(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "a reported patch could not be sent");
    if (TI(t).patch_ever_sent)
    {
      /* An earlier copy may have been applied: the next patch reads the version first. */
      set_reported_version(t, 0u);
    }
    complete_patch(t, AZ_IOT_ERR_NOT_ENOUGH_SPACE, AZ_IOT_MQTTV5_TWIN_PATCH_UNSPECIFIED, 0u);
  }
}

static const az_iot_delivery_tracker_profile k_twin_get_profile = {
  .type = TWIN_TYPE_GET,
  .confirmation = AZ_IOT_DELIVERY_TRACKER_CONFIRM_BY_RESPONSE,
  .on_session_loss = AZ_IOT_DELIVERY_TRACKER_ON_SESSION_LOSS_FAIL, /* The twin resends. */
  .priority = 0,
  .send_untracked_without_slot = true, /* QoS 0: never needs a PUBACK slot. */
  .encode = encode_wire_request,
  .on_complete = record_wire_request_outcome,
  .on_sent = note_wire_request_sent,
};

static const az_iot_delivery_tracker_profile k_twin_reported_patch_profile = {
  .type = TWIN_TYPE_REPORTED_PATCH,
  .confirmation = AZ_IOT_DELIVERY_TRACKER_CONFIRM_BY_RESPONSE,
  .on_session_loss = AZ_IOT_DELIVERY_TRACKER_ON_SESSION_LOSS_FAIL, /* The twin resends. */
  .priority = 0,
  .send_untracked_without_slot = true, /* QoS 0: never needs a PUBACK slot. */
  .encode = encode_wire_request,
  .on_complete = record_wire_request_outcome,
  .on_sent = note_wire_request_sent,
};

/**
 * @brief Put @p wire on the wire under a new correlation id, with its resend deadline armed.
 *        A discard during the call is recorded by record_wire_request_outcome().
 */
static void send_wire_request(az_iot_mqttv5_twin_client* t, az_iot_mqttv5_twin_wire_request* wire)
{
  bool const is_get = wire == &TI(t).get;
  az_iot_connection_client__gen_uuid(TI(t).conn, wire->correlation_id);
  arm_wire_request_resend(t, wire);
  wire->live = true;
  /* The twin resends on its own schedule, so the tracker never expires the entry. */
  az_iot_result const r = az_iot_delivery_tracker__submit_at(
      &TI(t).tracker,
      is_get ? TWIN_GET_ENTRY : TWIN_PATCH_ENTRY,
      is_get ? &k_twin_get_profile : &k_twin_reported_patch_profile,
      wire->correlation_id,
      sizeof(wire->correlation_id),
      UINT64_MAX);
  if (r != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "could not submit a twin request (%s); sent again at its timeout",
        az_iot_result_to_string(r));
    wire->live = false;
  }
}

/* ------------------------------------------------------------------------- */
/* reported patch                                                            */
/* ------------------------------------------------------------------------- */

/** @brief The patch's outcome is known: its callback runs on the next pass. */
static void complete_patch(
    az_iot_mqttv5_twin_client* t,
    az_iot_result status,
    az_iot_mqttv5_twin_patch_status patch_status,
    uint64_t version)
{
  cancel_wire_request(t, &TI(t).patch);
  az_iot_deadline__clear(&TI(t).patch.resend_deadline);
  TI(t).patch_completed = true;
  TI(t).patch_completion_status = status;
  TI(t).patch_completion_result.status = patch_status;
  TI(t).patch_completion_result.version = version;
  TI(t).work_pending = true;
}

/** @brief The patch is applied at reported version @p version (twin spec 4.5 rule 5). */
static void complete_patch_applied(az_iot_mqttv5_twin_client* t, uint64_t version)
{
  set_reported_version(t, version);
  complete_patch(t, AZ_IOT_OK, AZ_IOT_MQTTV5_TWIN_PATCH_OK, version);
}

/** @brief Whether the patch is waiting for its outcome. */
static bool patch_is_unacknowledged(const az_iot_mqttv5_twin_client* t)
{
  return TI(t).patch_active && !TI(t).patch_completed;
}

/**
 * @brief A GET answered with reported version @p version (twin spec 4.4 rule 5, 4.5 rule 6).
 *        @p current: no patch was made and the reported version did not change since the GET
 *        was sent, so the answer speaks for the patch.
 */
static void apply_reported_version_from_get(
    az_iot_mqttv5_twin_client* t,
    uint64_t version,
    bool current)
{
  if (!patch_is_unacknowledged(t))
  {
    if (version > TI(t).reported_version)
    {
      set_reported_version(t, version);
    }
    return;
  }
  uint64_t const if_match = TI(t).patch_if_match;
  bool const applied = TI(t).patch_ever_sent && if_match != 0u && version == if_match + 1u;
  if (version == 0u || (!current && !applied))
  {
    if (current && TI(t).patch_needs_reported_version)
    {
      arm_wire_request_resend(t, &TI(t).get); /* Asked again at the GET's timeout. */
    }
    return;
  }
  if (applied)
  {
    complete_patch_applied(t, version);
  }
  else if (if_match == 0u)
  {
    /* Made before the version was known (twin spec 4.5 rule 3). */
    TI(t).patch_if_match = version;
    TI(t).patch_needs_reported_version = false;
    set_reported_version(t, version);
  }
  else if (version == if_match)
  {
    /* Not applied: sent again now unless it is on the wire. */
    TI(t).patch_needs_reported_version = false;
    if (!TI(t).patch.live)
    {
      az_iot_deadline__clear(&TI(t).patch.resend_deadline);
    }
  }
  else
  {
    set_reported_version(t, version);
    complete_patch(t, AZ_IOT_OK, AZ_IOT_MQTTV5_TWIN_PATCH_VERSION_MISMATCH, version);
  }
}

/** @brief Decode ReportedPatchResponse { 1 result, 2 version }. */
static bool decode_patch_response(
    const az_iot_mqtt_message* msg,
    az_iot_mqttv5_twin_patch_result* result)
{
  memset(result, 0, sizeof(*result));
  const uint8_t* buf = msg->payload;
  size_t len = msg->payload_len;
  size_t pos = 0;
  bool ok = type_is(msg, TWIN_TYPE_PATCH_RESPONSE);
  while (ok && buf && pos < len)
  {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!az_iot_proto3_read_tag(buf, len, &pos, &field, &wire))
    {
      ok = false;
    }
    else if (field == TWIN_F_PATCH_RESP_RESULT && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      uint64_t v = 0;
      ok = az_iot_proto3_read_varint(buf, len, &pos, &v);
      result->status = v <= (uint64_t)AZ_IOT_MQTTV5_TWIN_PATCH_THROTTLED
          ? (az_iot_mqttv5_twin_patch_status)v
          : AZ_IOT_MQTTV5_TWIN_PATCH_UNSPECIFIED;
    }
    else if (field == TWIN_F_PATCH_RESP_VERSION && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      ok = az_iot_proto3_read_varint(buf, len, &pos, &result->version);
    }
    else
    {
      ok = az_iot_proto3_skip_field(buf, len, &pos, wire);
    }
  }
  return ok;
}

/** @brief twin-reported-patch-response to the patch on the wire (twin spec 4.5 rules 5-11). */
static void on_patch_response(az_iot_mqttv5_twin_client* t, const az_iot_mqtt_message* msg)
{
  note_wire_request_answered(t, &TI(t).patch);
  TI(t).work_pending = true;
  az_iot_mqttv5_twin_patch_result result;
  if (!decode_patch_response(msg, &result))
  {
    AZ_IOT_LOG_WARN(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "unreadable reported-patch-response; the patch is sent again at its timeout");
    arm_wire_request_resend(t, &TI(t).patch);
    return;
  }
  uint64_t const if_match = TI(t).patch_if_match;
  switch (result.status)
  {
    case AZ_IOT_MQTTV5_TWIN_PATCH_OK:
      complete_patch_applied(t, result.version);
      break;
    case AZ_IOT_MQTTV5_TWIN_PATCH_VERSION_MISMATCH:
      if (result.version != 0u && result.version == if_match)
      {
        /* Contradicts itself: one resend now, then only at the timeout. */
        if (TI(t).patch_immediate_resend_used)
        {
          arm_wire_request_resend(t, &TI(t).patch);
        }
        TI(t).patch_immediate_resend_used = true;
      }
      else if (result.version != 0u && result.version == if_match + 1u)
      {
        complete_patch_applied(t, result.version);
      }
      else
      {
        /* A GET tells (twin spec 4.5 rules 6, 7). */
        TI(t).patch_needs_reported_version = true;
        TI(t).reported_generation++;
      }
      break;
    case AZ_IOT_MQTTV5_TWIN_PATCH_PAYLOAD_INVALID:
    case AZ_IOT_MQTTV5_TWIN_PATCH_PAYLOAD_TOO_LARGE:
      if (result.version != 0u)
      {
        set_reported_version(t, result.version);
      }
      complete_patch(t, AZ_IOT_OK, result.status, result.version);
      break;
    case AZ_IOT_MQTTV5_TWIN_PATCH_INTERNAL_ERROR:
    case AZ_IOT_MQTTV5_TWIN_PATCH_THROTTLED:
    case AZ_IOT_MQTTV5_TWIN_PATCH_UNSPECIFIED:
    default:
      AZ_IOT_LOG_WARN(
          AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
          "the reported patch's outcome is unknown; sent again at its timeout");
      arm_wire_request_resend(t, &TI(t).patch);
      break;
  }
}

/**
 * @brief Whether requests can be sent: connected, with `dev/#` granted. After a re-SUBSCRIBE they
 *        wait for its SUBACK (connection spec section 2, rule 3).
 */
static bool requests_can_be_sent(const az_iot_mqttv5_twin_client* t)
{
  return az_iot_connection_client__is_connected(TI(t).conn)
      && az_iot_connection_client__device_bound_subscription_granted(TI(t).conn);
}

/** @brief Send the patch when it is due: sendable, if_match known, no resend timer running. */
static void send_patch_if_due(az_iot_mqttv5_twin_client* t)
{
  if (patch_is_unacknowledged(t) && !TI(t).patch.live && TI(t).patch_if_match != 0u
      && !TI(t).patch_needs_reported_version
      && !az_iot_deadline__is_set(&TI(t).patch.resend_deadline) && requests_can_be_sent(t))
  {
    send_wire_request(t, &TI(t).patch);
  }
}

/* ------------------------------------------------------------------------- */
/* GET                                                                       */
/* ------------------------------------------------------------------------- */

/** @brief Send a GET for every need now, replacing the one on the wire. */
static void send_wire_get(az_iot_mqttv5_twin_client* t)
{
  drop_wire_get(t);
  az_iot_mqttv5_twin_get_options merged;
  memset(&merged, 0, sizeof(merged));
  az_iot_mqttv5_twin_get_options need;
  TI(t).get_answers_reported_need = get_reported_version_need(t, &need);
  if (TI(t).get_answers_reported_need)
  {
    merge_get_need(&merged, &need);
  }
  TI(t).get_answers_desired_need = get_desired_need(t, &need);
  if (TI(t).get_answers_desired_need)
  {
    merge_get_need(&merged, &need);
  }
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    az_iot_mqttv5_twin_get_waiter* waiter = &TI(t).waiters[i];
    if (waiter_is_waiting(waiter))
    {
      merge_get_need(&merged, &waiter->options);
      waiter->attached = true;
    }
  }
  TI(t).get_options = merged;
  TI(t).get_reported_generation = TI(t).reported_generation;
  az_iot_deadline__arm_after_ms(
      &TI(t).get_attach_deadline, az_iot_time_mono_ms(), TWIN_GET_ATTACH_WINDOW_MS);
  send_wire_request(t, &TI(t).get);
}

/**
 * @brief Whether the wire GET answers every need: each was in it when sent, or it covers the
 *        need and is young enough to join (twin spec 9.1). If so, the needs join it.
 */
static bool wire_get_answers_all_needs(az_iot_mqttv5_twin_client* t)
{
  bool const can_join = !deadline_passed(&TI(t).get_attach_deadline);
  az_iot_mqttv5_twin_get_options need;
  bool const reported_need = get_reported_version_need(t, &need);
  if (reported_need
      && (TI(t).get_reported_generation != TI(t).reported_generation
          || (!TI(t).get_answers_reported_need
              && !(can_join && get_answers_need(&TI(t).get_options, &need)))))
  {
    return false;
  }
  bool const desired_need = get_desired_need(t, &need);
  if (desired_need && !TI(t).get_answers_desired_need
      && !(can_join && get_answers_need(&TI(t).get_options, &need)))
  {
    return false;
  }
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    az_iot_mqttv5_twin_get_waiter const* waiter = &TI(t).waiters[i];
    if (waiter_is_waiting(waiter) && !waiter->attached
        && !(can_join && get_answers_need(&TI(t).get_options, &waiter->options)))
    {
      return false;
    }
  }
  TI(t).get_answers_reported_need = TI(t).get_answers_reported_need || reported_need;
  TI(t).get_answers_desired_need = TI(t).get_answers_desired_need || desired_need;
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    if (waiter_is_waiting(&TI(t).waiters[i]))
    {
      TI(t).waiters[i].attached = true;
    }
  }
  return true;
}

/** @brief Keep one GET on the wire that answers every need (twin spec 4.4 rule 2), or none. */
static void reconcile_wire_get(az_iot_mqttv5_twin_client* t)
{
  if (!requests_can_be_sent(t))
  {
    return;
  }
  az_iot_mqttv5_twin_get_options need;
  bool waiter_needs = false;
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    waiter_needs = waiter_needs || waiter_is_waiting(&TI(t).waiters[i]);
  }
  bool const own_needs = get_reported_version_need(t, &need) || get_desired_need(t, &need);
  if (!waiter_needs && !own_needs)
  {
    drop_wire_get(t);
    az_iot_deadline__clear(&TI(t).get.resend_deadline);
    return;
  }
  if (TI(t).get.live)
  {
    if (!wire_get_answers_all_needs(t))
    {
      send_wire_get(t);
    }
  }
  /* A deferred GET (resend deadline armed while none is on the wire) waits for application GETs
   * only. */
  else if (waiter_needs || !az_iot_deadline__is_set(&TI(t).get.resend_deadline))
  {
    send_wire_get(t);
  }
}

/** @brief Decode TwinGetResponse { 1 desired_version, 2 reported_version, 3/4 payloads }. */
static bool decode_get_response(const az_iot_mqtt_message* msg, az_iot_mqttv5_twin_state* twin)
{
  memset(twin, 0, sizeof(*twin));
  if (!type_is(msg, TWIN_TYPE_GET_RESPONSE))
  {
    return false;
  }
  const uint8_t* buf = msg->payload;
  size_t len = msg->payload_len;
  size_t pos = 0;
  while (buf && pos < len)
  {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!az_iot_proto3_read_tag(buf, len, &pos, &field, &wire))
    {
      return false;
    }
    bool ok;
    if (field == TWIN_F_GET_RESP_DESIRED_VERSION && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      ok = az_iot_proto3_read_varint(buf, len, &pos, &twin->desired.version);
    }
    else if (field == TWIN_F_GET_RESP_REPORTED_VERSION && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      ok = az_iot_proto3_read_varint(buf, len, &pos, &twin->reported.version);
    }
    else if (field == TWIN_F_GET_RESP_DESIRED_PAYLOAD && wire == AZ_IOT_PROTO3_WIRE_LEN)
    {
      ok = az_iot_proto3_read_bytes(
          buf, len, &pos, &twin->desired.payload, &twin->desired.payload_len);
    }
    else if (field == TWIN_F_GET_RESP_REPORTED_PAYLOAD && wire == AZ_IOT_PROTO3_WIRE_LEN)
    {
      ok = az_iot_proto3_read_bytes(
          buf, len, &pos, &twin->reported.payload, &twin->reported.payload_len);
    }
    else
    {
      ok = az_iot_proto3_skip_field(buf, len, &pos, wire);
    }
    if (!ok)
    {
      return false;
    }
  }
  return true;
}

/** @brief Drop @p section's payload unless @p waiter asked for it and it differs from its
 *         if-not-match value. */
static void filter_section_for_waiter(
    az_iot_mqttv5_twin_section* section,
    bool requested,
    uint64_t if_not_match)
{
  if (!requested || (if_not_match != 0u && section->version == if_not_match))
  {
    section->payload = NULL;
    section->payload_len = 0;
  }
}

/* ------------------------------------------------------------------------- */
/* desired (twin spec 4.2-4.4)                                               */
/* ------------------------------------------------------------------------- */

/**
 * @brief Call the desired handler with @p kind at @p version, after setting the applied
 *        version. @return false when the handler deinitialized the client.
 */
static bool deliver_desired(
    az_iot_mqttv5_twin_client* t,
    az_iot_mqttv5_twin_desired_kind kind,
    uint64_t version,
    const uint8_t* payload,
    size_t payload_len)
{
  TI(t).desired_version = version;
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(t).tracker);
  TI(t).desired_handler(kind, version, payload, payload_len, TI(t).desired_handler_ctx);
  return az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound);
}

/** @brief Raise P_max to @p version (twin spec 4.3 rule 1). */
static void raise_desired_announced_version(az_iot_mqttv5_twin_client* t, uint64_t version)
{
  if (version > TI(t).desired_highest_announced_version)
  {
    TI(t).desired_highest_announced_version = version;
  }
}

/** @brief Read the version and payload length of the buffered patch at @p record. */
static void read_buffered_desired_patch(const uint8_t* record, uint64_t* version, uint32_t* length)
{
  memcpy(version, record, sizeof(*version));
  memcpy(length, record + sizeof(*version), sizeof(*length));
}

/** @brief Empty the desired patch buffer. */
static void clear_desired_patch_buffer(az_iot_mqttv5_twin_client* t)
{
  TI(t).desired_patch_buffer_used = 0;
  TI(t).desired_buffered_patch_count = 0;
}

/** @brief Back to idle (twin spec 4.3 rule 9, 4.7): no buffer, no announced version. */
static void end_desired_resync(az_iot_mqttv5_twin_client* t)
{
  TI(t).desired_resyncing = false;
  TI(t).desired_highest_announced_version = 0;
  clear_desired_patch_buffer(t);
}

/**
 * @brief Buffer a desired patch (twin spec 4.3 rule 1). When it does not fit, the buffer is
 *        emptied and P_max raised to every version dropped, so the GET on the wire still
 *        finishes and a later one catches up (twin spec 4.3 rules 2, 8).
 */
static void buffer_desired_patch(
    az_iot_mqttv5_twin_client* t,
    uint64_t version,
    const uint8_t* payload,
    size_t payload_len)
{
  uint8_t* const buffer = az_span_ptr(TI(t).desired_patch_buffer);
  size_t const room
      = (size_t)az_span_size(TI(t).desired_patch_buffer) - TI(t).desired_patch_buffer_used;
  if (TI(t).desired_buffered_patch_count < AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_MAX_PATCHES
      && room >= TWIN_DESIRED_RECORD_HEADER && payload_len <= room - TWIN_DESIRED_RECORD_HEADER)
  {
    uint8_t* const record = buffer + TI(t).desired_patch_buffer_used;
    uint32_t const length = (uint32_t)payload_len;
    memcpy(record, &version, sizeof(version));
    memcpy(record + sizeof(version), &length, sizeof(length));
    if (payload_len > 0u)
    {
      memcpy(record + TWIN_DESIRED_RECORD_HEADER, payload, payload_len);
    }
    TI(t).desired_patch_buffer_used += TWIN_DESIRED_RECORD_HEADER + payload_len;
    TI(t).desired_buffered_patch_count++;
    return;
  }
  AZ_IOT_LOG_WARN(
      AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
      "the desired patch buffer is full; dropping it and fetching the desired state again");
  raise_desired_announced_version(t, version);
  for (size_t offset = 0; offset < TI(t).desired_patch_buffer_used;)
  {
    uint64_t dropped = 0;
    uint32_t length = 0;
    read_buffered_desired_patch(buffer + offset, &dropped, &length);
    raise_desired_announced_version(t, dropped);
    offset += TWIN_DESIRED_RECORD_HEADER + length;
  }
  clear_desired_patch_buffer(t);
}

/**
 * @brief Drop buffered patches at or below the applied version; find the one right after it.
 * @return Its record, or NULL.
 */
static const uint8_t* compact_desired_patch_buffer(az_iot_mqttv5_twin_client* t)
{
  uint8_t* const buffer = az_span_ptr(TI(t).desired_patch_buffer);
  uint64_t const applied = TI(t).desired_version;
  size_t kept = 0;
  size_t kept_count = 0;
  size_t next = SIZE_MAX;
  for (size_t offset = 0; offset < TI(t).desired_patch_buffer_used;)
  {
    uint64_t version = 0;
    uint32_t length = 0;
    read_buffered_desired_patch(buffer + offset, &version, &length);
    size_t const record_length = TWIN_DESIRED_RECORD_HEADER + length;
    if (version > applied)
    {
      memmove(buffer + kept, buffer + offset, record_length);
      next = (applied != UINT64_MAX && version == applied + 1u && next == SIZE_MAX) ? kept : next;
      kept += record_length;
      kept_count++;
    }
    offset += record_length;
  }
  TI(t).desired_patch_buffer_used = kept;
  TI(t).desired_buffered_patch_count = kept_count;
  return next == SIZE_MAX ? NULL : buffer + next;
}

/**
 * @brief Apply buffered patches in version order while each is the next version (twin spec 4.3
 *        rule 6). A handler changed by a callback empties the buffer, which ends the loop.
 * @return false when the handler deinitialized the client.
 */
static bool apply_buffered_desired_patches(az_iot_mqttv5_twin_client* t)
{
  const uint8_t* record = compact_desired_patch_buffer(t);
  while (record != NULL)
  {
    uint64_t version = 0;
    uint32_t length = 0;
    read_buffered_desired_patch(record, &version, &length);
    if (!deliver_desired(
            t,
            AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH,
            version,
            record + TWIN_DESIRED_RECORD_HEADER,
            length))
    {
      return false;
    }
    record = compact_desired_patch_buffer(t);
  }
  return true;
}

/**
 * @brief The desired section of a GET answer: in a resync twin spec 4.3 rules 4-9, else 4.4
 *        rule 4. @return false when the handler deinitialized the client.
 */
static bool apply_desired_from_get(
    az_iot_mqttv5_twin_client* t,
    const az_iot_mqttv5_twin_section* desired)
{
  if (!desired_updates_active(t)
      || ((unsigned)TI(t).get_options.sections & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED)
          == 0u)
  {
    return true; /* Twin spec 4.3 rule 5. */
  }
  uint32_t const generation = TI(t).desired_handler_generation;
  bool const resyncing = TI(t).desired_resyncing;
  if (desired->version > TI(t).desired_version
      || (resyncing && desired->version == TI(t).desired_version))
  {
    if (desired->payload)
    {
      if (!deliver_desired(
              t,
              AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT,
              desired->version,
              desired->payload,
              desired->payload_len))
      {
        return false;
      }
    }
    else if (resyncing)
    {
      TI(t).desired_version = desired->version; /* Its if_not_match matched. */
    }
  }
  if (resyncing && generation == TI(t).desired_handler_generation)
  {
    if (!apply_buffered_desired_patches(t))
    {
      return false;
    }
    /* Otherwise still resyncing: its need sends the next desired GET (twin spec 4.3 rules 7, 8). */
    if (generation == TI(t).desired_handler_generation && TI(t).desired_buffered_patch_count == 0u
        && TI(t).desired_version >= TI(t).desired_highest_announced_version)
    {
      end_desired_resync(t);
    }
  }
  return true;
}

/**
 * @brief twin-get-response to the wire GET: reported version, desired state, then each attached
 *        waiter its own view. @return false when a callback deinitialized the client.
 */
static bool on_get_response(az_iot_mqttv5_twin_client* t, const az_iot_mqtt_message* msg)
{
  note_wire_request_answered(t, &TI(t).get);
  TI(t).work_pending = true;
  TI(t).get_answers_desired_need = false;
  TI(t).get_answers_reported_need = false;
  az_iot_mqttv5_twin_state twin;
  if (!decode_get_response(msg, &twin))
  {
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "unreadable get-response");
    fail_attached_waiters(t, AZ_IOT_ERR_PROTOCOL);
    detach_waiters(t);
    arm_wire_request_resend(t, &TI(t).get); /* The client's own needs wait for the timeout. */
    return true;
  }

  apply_reported_version_from_get(
      t, twin.reported.version, TI(t).get_reported_generation == TI(t).reported_generation);
  if (!apply_desired_from_get(t, &twin.desired))
  {
    return false;
  }

  /* Waiters a callback adds are not attached: they wait for the next GET. */
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    az_iot_mqttv5_twin_get_waiter* slot = &TI(t).waiters[i];
    if (!waiter_is_waiting(slot) || !slot->attached)
    {
      continue;
    }
    az_iot_mqttv5_twin_get_waiter const waiter = *slot;
    memset(slot, 0, sizeof(*slot));
    if (waiter.callback)
    {
      az_iot_mqttv5_twin_state view = twin;
      unsigned const sections = (unsigned)waiter.options.sections;
      filter_section_for_waiter(
          &view.desired,
          (sections & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED) != 0u,
          waiter.options.if_not_match_desired);
      filter_section_for_waiter(
          &view.reported,
          (sections & (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_REPORTED) != 0u,
          waiter.options.if_not_match_reported);
      az_iot_delivery_tracker_binding const bound
          = az_iot_delivery_tracker__binding(&TI(t).tracker);
      waiter.callback(AZ_IOT_OK, &view, waiter.user_ctx);
      if (!az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound))
      {
        return false;
      }
    }
  }
  return true;
}

/* ------------------------------------------------------------------------- */
/* passes                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * @brief @p wire's resend deadline passed. Unanswered on the wire: a twin spec 4.6 timeout,
 *        checked against a skipped SUBSCRIBE first (connection spec section 2, rule 3).
 *        The caller sends it again. @return false when a callback deinitialized the client.
 */
static bool handle_wire_request_resend_deadline(
    az_iot_mqttv5_twin_client* t,
    az_iot_mqttv5_twin_wire_request* wire)
{
  if (!deadline_passed(&wire->resend_deadline))
  {
    return true;
  }
  az_iot_deadline__clear(&wire->resend_deadline);
  if (!wire->live)
  {
    return true;
  }
  AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "a twin request went unanswered");
  az_iot_defensive_timeout__count_miss(&wire->consecutive_timeouts);
  /* A failed SUBSCRIBE ends the session, whose observers may deinitialize this client. */
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(t).tracker);
  (void)az_iot_connection_client__recheck_device_bound_subscription(TI(t).conn);
  if (!az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound))
  {
    return false;
  }
  if (wire == &TI(t).get)
  {
    drop_wire_get(t);
  }
  else
  {
    cancel_wire_request(t, wire);
  }
  return true;
}

/**
 * @brief Report the patch outcome and every finished GET waiter, then send what is due.
 * @return false when a callback deinitialized the client.
 */
static bool run_pass(az_iot_mqttv5_twin_client* t)
{
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(t).tracker);
  if (TI(t).patch_completed && !TI(t).patch_call_in_progress)
  {
    az_iot_mqttv5_twin_patch_ack_callback const callback = TI(t).patch_callback;
    void* const user_ctx = TI(t).patch_user_ctx;
    az_iot_result const status = TI(t).patch_completion_status;
    az_iot_mqttv5_twin_patch_result const result = TI(t).patch_completion_result;
    TI(t).patch_active = false;
    TI(t).patch_completed = false;
    if (callback)
    {
      callback(status, status == AZ_IOT_OK ? &result : NULL, user_ctx);
      if (!az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound))
      {
        return false;
      }
    }
  }

  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    az_iot_mqttv5_twin_get_waiter* slot = &TI(t).waiters[i];
    if (!slot->in_use || (slot->failure == AZ_IOT_OK && !deadline_passed(&slot->deadline)))
    {
      continue;
    }
    az_iot_mqttv5_twin_get_waiter const waiter = *slot;
    memset(slot, 0, sizeof(*slot));
    if (waiter.callback)
    {
      waiter.callback(
          waiter.failure != AZ_IOT_OK ? waiter.failure : AZ_IOT_ERR_TIMEOUT, NULL, waiter.user_ctx);
      if (!az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound))
      {
        return false;
      }
    }
  }

  if (!handle_wire_request_resend_deadline(t, &TI(t).get)
      || !handle_wire_request_resend_deadline(t, &TI(t).patch))
  {
    return false;
  }
  send_patch_if_due(t);
  reconcile_wire_get(t);
  return true;
}

/** @brief Start a pass, or, from inside one, ask it for another. @return Whether to run it. */
static bool begin_processing(az_iot_mqttv5_twin_client* t)
{
  if (TI(t).processing)
  {
    TI(t).work_pending = true;
    return false;
  }
  TI(t).processing = true;
  return true;
}

/** @brief Run passes until none is pending, then end processing. */
static void run_passes(az_iot_mqttv5_twin_client* t)
{
  do
  {
    TI(t).work_pending = false;
    if (!run_pass(t))
    {
      return; /* Deinitialized: nothing of the client may be touched. */
    }
  } while (TI(t).work_pending);
  TI(t).processing = false;
}

/** @brief Act on the current state now, or after the pass running. */
static void process(az_iot_mqttv5_twin_client* t)
{
  if (begin_processing(t))
  {
    run_passes(t);
  }
}

/* ------------------------------------------------------------------------- */
/* desired-patch (twin spec 4.3)                                             */
/* ------------------------------------------------------------------------- */

/**
 * @brief desired-patch: DesiredPatch { 1 version, 2 optional payload }. Ignored unless desired
 *        updates run (twin spec 4.1).
 * @return false when the handler deinitialized the client.
 */
static bool on_desired_patch(az_iot_mqttv5_twin_client* t, const az_iot_mqtt_message* msg)
{
  uint64_t version = 0;
  const uint8_t* patch = NULL;
  size_t patch_len = 0;
  bool has_payload = false;

  const uint8_t* buf = msg->payload;
  size_t len = msg->payload_len;
  size_t pos = 0;
  bool ok = true;
  while (ok && buf && pos < len)
  {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!az_iot_proto3_read_tag(buf, len, &pos, &field, &wire))
    {
      ok = false;
    }
    else if (field == TWIN_F_PATCH_VERSION && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      ok = az_iot_proto3_read_varint(buf, len, &pos, &version);
    }
    else if (field == TWIN_F_PATCH_PAYLOAD && wire == AZ_IOT_PROTO3_WIRE_LEN)
    {
      ok = has_payload = az_iot_proto3_read_bytes(buf, len, &pos, &patch, &patch_len);
    }
    else
    {
      ok = az_iot_proto3_skip_field(buf, len, &pos, wire);
    }
  }
  if (!ok)
  {
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "dropping a malformed desired-patch");
    return true;
  }

  if (!desired_updates_active(t))
  {
    return true;
  }
  if (!TI(t).desired_resyncing)
  {
    uint64_t const applied = TI(t).desired_version;
    if (version <= applied)
    {
      return true;
    }
    if (has_payload && version == applied + 1u)
    {
      return deliver_desired(t, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH, version, patch, patch_len);
    }
    TI(t).desired_resyncing = true;
  }
  if (has_payload)
  {
    buffer_desired_patch(t, version, patch, patch_len);
  }
  else
  {
    raise_desired_announced_version(t, version);
  }
  TI(t).work_pending = true;
  return true;
}

/* ------------------------------------------------------------------------- */
/* connection events                                                         */
/* ------------------------------------------------------------------------- */

/** @brief Single handler for `ih/{id}/dev/twin`: desired-patch by `type`, answers by id. */
static void on_twin_inbound(void* user_ctx, const az_iot_mqtt_message* msg)
{
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)user_ctx;
  if (!t || !msg || !msg->topic || !topic_is_inbound(t, msg->topic))
  {
    return;
  }
  bool const outer = begin_processing(t);
  bool alive = true;
  if (type_is(msg, TWIN_TYPE_DESIRED_PATCH))
  {
    alive = on_desired_patch(t, msg);
  }
  else if (message_answers(msg, &TI(t).get))
  {
    alive = on_get_response(t, msg);
  }
  else if (message_answers(msg, &TI(t).patch))
  {
    on_patch_response(t, msg);
  }
  /* Otherwise an answer to a request no longer on the wire (twin spec 4.4 rule 3, 4.5 rule 10). */
  if (alive && outer)
  {
    run_passes(t);
  }
}

/**
 * @brief The session ended or the hub left CONNECTED: the wire GET and the desired resync are
 *        dropped; the patch stays and is sent again on CONNECTED (twin spec 4.7). Queued
 *        entries are withdrawn too, so the tracker never sends them on the next session.
 */
static void on_hub_disconnected(az_iot_mqttv5_twin_client* t)
{
  drop_wire_get(t);
  az_iot_deadline__clear(&TI(t).get.resend_deadline);
  cancel_wire_request(t, &TI(t).patch);
  az_iot_deadline__clear(&TI(t).patch.resend_deadline);
  end_desired_resync(t);
}

/** @brief Hub CONNECTED: a desired resync (twin spec 4.2), the patch again, GETs. */
static void on_hub_connected(az_iot_mqttv5_twin_client* t)
{
  TI(t).desired_resyncing = desired_updates_active(t);
  az_iot_deadline__clear(&TI(t).patch.resend_deadline);
  process(t);
}

/**
 * @brief Identity change: versions belong to the previous twin. The patch and the GETs fail
 *        with AZ_IOT_ERR_NOT_CONNECTED.
 */
static void reset_for_identity_change(az_iot_mqttv5_twin_client* t)
{
  TI(t).identity_changes_seen = TI(t).conn->identity_changes;
  set_reported_version(t, 0u);
  TI(t).desired_version = 0;
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    if (waiter_is_waiting(&TI(t).waiters[i]))
    {
      TI(t).waiters[i].failure = AZ_IOT_ERR_NOT_CONNECTED;
    }
  }
  on_hub_disconnected(t);
  if (patch_is_unacknowledged(t))
  {
    complete_patch(t, AZ_IOT_ERR_NOT_CONNECTED, AZ_IOT_MQTTV5_TWIN_PATCH_UNSPECIFIED, 0u);
  }
  TI(t).work_pending = true;
}

/** @brief Lower @p remaining_ms to the time until @p deadline, if armed. */
static void lower_to_deadline(uint64_t* remaining_ms, const az_iot_deadline* deadline)
{
  if (az_iot_deadline__is_set(deadline))
  {
    uint64_t const left = az_iot_deadline__remaining_ms(deadline, az_iot_time_mono_ms());
    *remaining_ms = left < *remaining_ms ? left : *remaining_ms;
  }
}

/** @brief NEXT_DEADLINE: the earliest of the GET timeouts, the resends and pending work. */
static void lower_wait_to_next_deadline(const az_iot_mqttv5_twin_client* t, uint64_t* remaining_ms)
{
  if (TI(t).work_pending && !TI(t).processing)
  {
    *remaining_ms = 0;
    return;
  }
  for (size_t i = 0; i < TI(t).max_pending_requests; ++i)
  {
    if (TI(t).waiters[i].in_use)
    {
      lower_to_deadline(remaining_ms, &TI(t).waiters[i].deadline);
    }
  }
  lower_to_deadline(remaining_ms, &TI(t).get.resend_deadline);
  lower_to_deadline(remaining_ms, &TI(t).patch.resend_deadline);
}

/** @brief Feature observer: hub state, the session end, identity, deadlines and TICK. */
static void on_connection_event(const az_iot_connection_feature_event* event, void* user_ctx)
{
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)user_ctx;
  switch (event->kind)
  {
    case AZ_IOT_CONNECTION_FEATURE_EVENT_STATE:
      if (event->state && event->state->scope == AZ_IOT_CONN_SCOPE_HUB)
      {
        if (event->state->state == AZ_IOT_CONN_STATE_CONNECTED)
        {
          on_hub_connected(t);
        }
        else
        {
          on_hub_disconnected(t);
        }
      }
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END:
      on_hub_disconnected(t);
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED:
      if (TI(t).conn->identity_changes != TI(t).identity_changes_seen)
      {
        reset_for_identity_change(t);
        process(t);
      }
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE:
      lower_wait_to_next_deadline(t, event->remaining_ms);
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_TICK:
      process(t);
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_PUBLISH_COMPLETED:
    case AZ_IOT_CONNECTION_FEATURE_EVENT_UNSETTLED_QUERY:
    default:
      break;
  }
}

/* ------------------------------------------------------------------------- */
/* binding                                                                   */
/* ------------------------------------------------------------------------- */

static az_iot_result bind_topics(void* owner, az_iot_connection_client* conn)
{
  az_iot_mqttv5_twin_client* client = (az_iot_mqttv5_twin_client*)owner;

  char topic[AZ_IOT_MQTTV5_TWIN_TOPIC_MAX];
  size_t topic_len = 0;
  az_iot_result r = build_topic(conn, TWIN_INBOUND_SUFFIX, &topic, &topic_len);
  if (r != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "cannot bind topics -- the inbound topic could not be built");
    return (r == AZ_IOT_ERR_NOT_CONNECTED) ? AZ_IOT_ERR_NOT_INITIALIZED : AZ_IOT_ERR_INTERNAL;
  }
  TI(client).inbound_topic_len = topic_len;

  r = az_iot_connection_client__register_inbound_handler(conn, topic, on_twin_inbound, client);
  if (r != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "could not register delivery for the twin topic (%s)",
        az_iot_result_to_string(r));
  }
  return r;
}

/** @brief Withdraw everything init registered; shared by the init unwind and deinit. */
static void withdraw_registrations(
    az_iot_connection_client* conn,
    az_iot_mqttv5_twin_client* client)
{
  az_iot_delivery_tracker__unbind(&TI(client).tracker);
  az_iot_connection_client__remove_feature_observer(conn, on_connection_event, client);
  az_iot_connection_client__unregister_feature_client_bind(conn, client);
  (void)az_iot_connection_client__remove_subscriptions_for(conn, client);
  (void)az_iot_connection_client__unregister_inbound_handlers(conn, client);
}

/* ------------------------------------------------------------------------- */
/* public API                                                                 */
/* ------------------------------------------------------------------------- */

/**
 * @brief Writes @p limits' max_pending_requests, with 0 replaced by the default, to @p out.
 * @return false when it is above its maximum.
 */
static bool limits_resolve_max_pending_requests(
    const az_iot_twin_client_limits* limits,
    size_t* out)
{
  *out = limits->max_pending_requests == 0u
      ? (size_t)AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS
      : limits->max_pending_requests;
  return *out <= AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT;
}

AZ_NODISCARD az_iot_mqttv5_twin_client_options az_iot_mqttv5_twin_client_options_default(void)
{
  az_iot_mqttv5_twin_client_options options = { 0 };
  return options;
}

AZ_NODISCARD size_t
az_iot_mqttv5_twin_client_get_workspace_size(const az_iot_twin_client_limits* limits)
{
  size_t max_pending_requests = 0;
  return limits != NULL && limits_resolve_max_pending_requests(limits, &max_pending_requests)
      ? AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(max_pending_requests)
      : 0u;
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_init(
    az_iot_mqttv5_twin_client* client,
    az_iot_connection_client* conn,
    const az_iot_mqttv5_twin_client_options* options)
{
  if (client == NULL || conn == NULL || options == NULL)
  {
    AZ_IOT_LOG_ERROR(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "init: invalid arguments");
    return AZ_IOT_ERR_INVALID_ARG;
  }
  size_t max_pending_requests = 0;
  if (!limits_resolve_max_pending_requests(&options->limits, &max_pending_requests))
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "init: limits.max_pending_requests is above its maximum");
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (az_span_size(options->desired_patch_buffer) < 0
      || (az_span_size(options->desired_patch_buffer) > 0
          && az_span_ptr(options->desired_patch_buffer) == NULL))
  {
    AZ_IOT_LOG_ERROR(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "init: malformed desired_patch_buffer");
    return AZ_IOT_ERR_INVALID_ARG;
  }
  const size_t workspace_size = AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(max_pending_requests);
  az_iot_result result
      = az_iot_workspace__check(options->workspace, options->workspace_size, workspace_size);
  if (result != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "init: the workspace is NULL or has %lu bytes; %lu needed",
        (unsigned long)options->workspace_size,
        (unsigned long)workspace_size);
    return result;
  }

  memset(client, 0, sizeof(*client));
  result = az_iot_connection_client__require_profile(conn, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
  if (result != AZ_IOT_OK)
  {
    return result;
  }

  TI(client).conn = conn;
  TI(client).identity_changes_seen = conn->identity_changes;
  memset(options->workspace, 0, workspace_size);
  uint8_t* cursor = az_iot_workspace__start(options->workspace);
  TI(client).waiters = az_iot_workspace__take(
      &cursor, max_pending_requests, sizeof(az_iot_mqttv5_twin_get_waiter));
  TI(client).max_pending_requests = max_pending_requests;
  TI(client).workspace = options->workspace;
  TI(client).workspace_size = options->workspace_size;
  TI(client).request_timeout_ms = AZ_IOT_MQTTV5_TWIN_REQUEST_TIMEOUT_MS_DEFAULT;
  TI(client).desired_updates = options->desired_updates;
  TI(client).desired_patch_buffer = options->desired_patch_buffer;

  result = az_iot_connection_client__register_feature_client_bind(conn, client, bind_topics);
  if (result == AZ_IOT_OK)
  {
    result = az_iot_connection_client__add_feature_observer(
        conn,
        AZ_IOT_CONNECTION_FEATURE_EVENT_STATE | AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END
            | AZ_IOT_CONNECTION_FEATURE_EVENT_TICK
            | AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED
            | AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE,
        on_connection_event,
        client);
  }
  if (result == AZ_IOT_OK)
  {
    result = az_iot_delivery_tracker__init(
        &TI(client).tracker,
        TI(client).tracker_entries,
        sizeof(TI(client).tracker_entries) / sizeof(TI(client).tracker_entries[0]),
        0,
        NULL,
        0,
        client);
  }
  if (result == AZ_IOT_OK)
  {
    result = az_iot_delivery_tracker__bind(&TI(client).tracker, conn);
  }

  if (result != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "init failed (%s); withdrawing partial registrations",
        az_iot_result_to_string(result));
    withdraw_registrations(conn, client);
    az_iot_connection_client__release_profile(conn);
    memset(client, 0, sizeof(*client));
    return result;
  }

  /* Observers are not told about a session already up; catch up on it. */
  if (az_iot_connection_client__is_connected(conn))
  {
    on_hub_connected(client);
  }
  return AZ_IOT_OK;
}

void az_iot_mqttv5_twin_client_deinit(az_iot_mqttv5_twin_client* client)
{
  if (!client || !TI(client).conn)
  {
    return;
  }
  withdraw_registrations(TI(client).conn, client);
  az_iot_connection_client__release_profile(TI(client).conn);
  memset(TI(client).workspace, 0, TI(client).workspace_size);
  memset(client, 0, sizeof(*client));
}

AZ_NODISCARD az_iot_mqttv5_twin_get_options az_iot_mqttv5_twin_get_options_default(void)
{
  az_iot_mqttv5_twin_get_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.sections = AZ_IOT_MQTTV5_TWIN_SECTIONS_BOTH;
  return opts;
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_get(
    az_iot_mqttv5_twin_client* twin,
    az_iot_mqttv5_twin_get_callback cb,
    void* user_ctx)
{
  az_iot_mqttv5_twin_get_options opts = az_iot_mqttv5_twin_get_options_default();
  return az_iot_mqttv5_twin_client_get_with_options(twin, &opts, cb, user_ctx);
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_get_with_options(
    az_iot_mqttv5_twin_client* twin,
    const az_iot_mqttv5_twin_get_options* opts,
    az_iot_mqttv5_twin_get_callback cb,
    void* user_ctx)
{
  if (!twin || !TI(twin).conn || !opts
      || (unsigned)opts->sections < (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED
      || (unsigned)opts->sections > (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_BOTH)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (!az_iot_connection_client__device_id(TI(twin).conn))
  {
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "the device id is not assigned yet");
    return AZ_IOT_ERR_NOT_CONNECTED;
  }
  az_iot_mqttv5_twin_get_waiter* waiter = NULL;
  for (size_t i = 0; i < TI(twin).max_pending_requests && waiter == NULL; ++i)
  {
    waiter = TI(twin).waiters[i].in_use ? NULL : &TI(twin).waiters[i];
  }
  if (waiter == NULL)
  {
    AZ_IOT_LOG_WARN(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "refusing a GET -- limits.max_pending_requests GETs are waiting");
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  memset(waiter, 0, sizeof(*waiter));
  waiter->options = *opts;
  waiter->callback = cb;
  waiter->user_ctx = user_ctx;
  waiter->in_use = true;
  az_iot_deadline__arm_after_ms(
      &waiter->deadline, az_iot_time_mono_ms(), TI(twin).request_timeout_ms);
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(twin).tracker);
  process(twin);
  return az_iot_delivery_tracker__has_binding(&TI(twin).tracker, bound)
      ? AZ_IOT_OK
      : AZ_IOT_ERR_NOT_INITIALIZED;
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_patch_reported(
    az_iot_mqttv5_twin_client* twin,
    const uint8_t* patch,
    size_t patch_len,
    az_iot_mqttv5_twin_patch_ack_callback cb,
    void* user_ctx)
{
  if (!twin || !TI(twin).conn || (patch_len > 0 && patch == NULL)
      || patch_len > AZ_IOT_MQTTV5_TWIN_REPORTED_PATCH_MAX)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (TI(twin).patch_active)
  {
    return AZ_IOT_ERR_BUSY;
  }
  uint8_t* buffer = az_span_ptr(TI(twin).encode_buffer);
  size_t const capacity = (size_t)az_span_size(TI(twin).encode_buffer);
  size_t framed_length = 0;
  if (capacity == 0)
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "refusing a patch -- no encode buffer; call "
        "az_iot_mqttv5_twin_client_set_encode_buffer()");
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }
  if (!az_iot_proto3_write_bytes_field(
          buffer, capacity, &framed_length, TWIN_F_REPORTED_PAYLOAD, patch, patch_len)
      || capacity - framed_length < TWIN_PATCH_IF_MATCH_FIELD_MAX)
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "the framed patch did not fit the encode buffer");
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }
  if (!az_iot_connection_client__device_id(TI(twin).conn))
  {
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "the device id is not assigned yet");
    return AZ_IOT_ERR_NOT_CONNECTED;
  }

  TI(twin).patch_active = true;
  TI(twin).patch_completed = false;
  TI(twin).patch_callback = cb;
  TI(twin).patch_user_ctx = user_ctx;
  TI(twin).patch_framed_length = framed_length;
  TI(twin).patch_if_match = TI(twin).reported_version;
  TI(twin).patch_needs_reported_version = TI(twin).reported_version == 0u;
  TI(twin).patch_ever_sent = false;
  TI(twin).patch_immediate_resend_used = false;
  TI(twin).patch.consecutive_timeouts = 0;
  az_iot_deadline__clear(&TI(twin).patch.resend_deadline);
  TI(twin).reported_generation++;

  /* A discard while sending is returned here, without the callback. */
  TI(twin).patch_call_in_progress = true;
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(twin).tracker);
  process(twin);
  if (!az_iot_delivery_tracker__has_binding(&TI(twin).tracker, bound))
  {
    return AZ_IOT_ERR_NOT_INITIALIZED;
  }
  TI(twin).patch_call_in_progress = false;
  if (TI(twin).patch_completed && TI(twin).patch_completion_status != AZ_IOT_OK)
  {
    TI(twin).patch_active = false;
    TI(twin).patch_completed = false;
    return TI(twin).patch_completion_status;
  }
  if (TI(twin).patch_completed)
  {
    process(twin);
  }
  return AZ_IOT_OK;
}

az_iot_result az_iot_mqttv5_twin_client_set_desired_handler(
    az_iot_mqttv5_twin_client* twin,
    az_iot_mqttv5_twin_desired_callback cb,
    void* user_ctx)
{
  if (!twin)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  TI(twin).desired_handler = cb;
  TI(twin).desired_handler_ctx = user_ctx;
  TI(twin).desired_handler_generation++;
  /* A new or resumed handler holds nothing yet: it resyncs now if connected, else on connect. */
  TI(twin).desired_version = 0;
  end_desired_resync(twin);
  TI(twin).get_answers_desired_need = false;
  if (TI(twin).conn)
  {
    TI(twin).desired_resyncing
        = desired_updates_active(twin) && az_iot_connection_client__is_connected(TI(twin).conn);
    process(twin);
  }
  return AZ_IOT_OK;
}

az_iot_result az_iot_mqttv5_twin_client_set_encode_buffer(
    az_iot_mqttv5_twin_client* twin,
    az_span buffer)
{
  if (!twin)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  /* The unacknowledged patch is framed in it and sent from it again. */
  if (TI(twin).patch_active)
  {
    return AZ_IOT_ERR_BUSY;
  }
  int32_t size = az_span_size(buffer);
  if (size < 0 || (size > 0 && !az_span_ptr(buffer)))
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  /* Exactly the overhead is the valid minimum: it frames an empty patch. */
  if (size > 0 && size < AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD)
  {
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }
  TI(twin).encode_buffer = buffer;
  return AZ_IOT_OK;
}

az_iot_result az_iot_mqttv5_twin_client_set_request_timeout(
    az_iot_mqttv5_twin_client* twin,
    uint32_t timeout_ms)
{
  if (!twin)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  TI(twin).request_timeout_ms
      = timeout_ms ? timeout_ms : AZ_IOT_MQTTV5_TWIN_REQUEST_TIMEOUT_MS_DEFAULT;
  return AZ_IOT_OK;
}

az_iot_result az_iot_mqttv5_twin_client_do_work(az_iot_mqttv5_twin_client* twin)
{
  if (!twin || !TI(twin).conn)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  process(twin);
  return AZ_IOT_OK;
}
