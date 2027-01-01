// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief MQTT v5 twin client.
 *
 * Device -> service on `ih/{id}/srv`, service -> device on `ih/{id}/dev/twin`,
 * protobuf bodies (common/Protos/twin.proto) at QoS 0, message kind in the `type`
 * user property. GET and reported patch correlate on a per-request UUID;
 * desired-patch carries none.
 *
 * Desired state is level-triggered: the client tracks the service's desired
 * version and the version last delivered to the handler. An in-order patch is
 * delivered; on hub CONNECTED, and whenever the device is otherwise behind, one
 * desired snapshot GET is issued. Nothing is buffered or replayed.
 */
#include <stdbool.h>
#include <string.h>

#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/mqttv5/az_iot_twin_client.h"

#include "internal/connection_client_internal.h"
#include "internal/deadline.h"
#include "internal/delivery_tracker.h"
#include "internal/log_internal.h"
#include "internal/proto3.h"
#include "internal/mono_time.h"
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

#define TWIN_PENDING_NONE 0
#define TWIN_PENDING_GET 1
#define TWIN_PENDING_PATCH 2
#define TWIN_PENDING_SNAPSHOT 3 /* The client's own desired-snapshot GET. */

#define TI(t) ((t)->_internal)

/* The public arrays are sized by the public constant but filled and compared
 * with the core's; fail the build if they diverge. */
typedef char az_iot_twin_correlation_id_len_agrees
    [(AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN == AZ_IOT_CORRELATION_UUID_LEN) ? 1 : -1];
typedef char
    az_iot_twin_get_body_fits[(TWIN_GET_BODY_MAX <= AZ_IOT_MQTTV5_TWIN_GET_BODY_MAX) ? 1 : -1];

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

/** @brief Number of application requests (GET and reported patch) in flight. */
static size_t count_application_requests(const az_iot_mqttv5_twin_client* t)
{
  size_t count = 0;
  for (size_t i = 0; i < TI(t).tracked_message_count; ++i)
  {
    int const kind = TI(t).requests[i].kind;
    count += (kind == TWIN_PENDING_GET || kind == TWIN_PENDING_PATCH) ? 1u : 0u;
  }
  return count;
}

/** @brief Whether the client's own desired-snapshot GET is in flight. */
static bool snapshot_in_flight(const az_iot_mqttv5_twin_client* t)
{
  for (size_t i = 0; i < TI(t).tracked_message_count; ++i)
  {
    if (TI(t).requests[i].kind == TWIN_PENDING_SNAPSHOT)
    {
      return true;
    }
  }
  return false;
}

/** @brief The request tracker entry @p entry_index holds, or NULL. */
static az_iot_mqttv5_twin_request* request_of_entry(
    az_iot_mqttv5_twin_client* t,
    size_t entry_index)
{
  if (entry_index >= TI(t).tracked_message_count
      || TI(t).requests[entry_index].kind == TWIN_PENDING_NONE)
  {
    return NULL;
  }
  return &TI(t).requests[entry_index];
}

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

/** @brief True when @p msg carries @p id as its Correlation Data. */
static bool correlation_is(const az_iot_mqtt_message* msg, const uint8_t* id)
{
  return msg->correlation_data && msg->correlation_data_len == AZ_IOT_CORRELATION_UUID_LEN
      && memcmp(msg->correlation_data, id, AZ_IOT_CORRELATION_UUID_LEN) == 0;
}

/** @brief Tracker entry of the request @p msg answers, or -1. */
static int find_request_by_correlation_id(
    const az_iot_mqttv5_twin_client* t,
    const az_iot_mqtt_message* msg)
{
  for (size_t i = 0; i < TI(t).tracked_message_count; ++i)
  {
    if (TI(t).requests[i].kind != TWIN_PENDING_NONE
        && correlation_is(msg, TI(t).requests[i].correlation_id))
    {
      return (int)i;
    }
  }
  return -1;
}

/** @brief Raise the tracked service desired version; versions only move forward. */
static void note_desired_service_version(az_iot_mqttv5_twin_client* t, uint64_t version)
{
  if (version > TI(t).desired_properties_service_version)
  {
    TI(t).desired_properties_service_version = version;
  }
}

/** @brief Track the service reported version, the default `if_match`. */
static void note_reported_service_version(az_iot_mqttv5_twin_client* t, uint64_t version)
{
  TI(t).reported_properties_service_version = version;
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

/** @brief Encode TwinGet from @p opts. */
static bool encode_get_body(
    const az_iot_mqttv5_twin_get_options* opts,
    uint8_t* body,
    size_t cap,
    size_t* out_len)
{
  *out_len = 0;
  return az_iot_proto3_write_varint_field(
             body, cap, out_len, TWIN_F_GET_SECTIONS, (uint64_t)opts->sections)
      && (!opts->if_not_match_desired
          || az_iot_proto3_write_varint_field(
              body, cap, out_len, TWIN_F_GET_IF_NOT_MATCH_DESIRED, opts->if_not_match_desired))
      && (!opts->if_not_match_reported
          || az_iot_proto3_write_varint_field(
              body, cap, out_len, TWIN_F_GET_IF_NOT_MATCH_REPORTED, opts->if_not_match_reported));
}

/** @brief The desired-snapshot GET as of now: `if_not_match` is the delivered version, so a
 *         handler already current gets no payload back. */
static az_iot_mqttv5_twin_get_options snapshot_get_options(const az_iot_mqttv5_twin_client* t)
{
  az_iot_mqttv5_twin_get_options opts = az_iot_mqttv5_twin_get_options_default();
  opts.sections = AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED;
  opts.if_not_match_desired
      = TI(t).desired_snapshot_required ? 0u : TI(t).desired_properties_device_version;
  return opts;
}

/**
 * @brief Tracker encode(): the request tracker entry @p entry_index holds, built at each send.
 * @return AZ_IOT_OK; any other error discards the request.
 */
static az_iot_result encode_twin_request(void* owner, size_t entry_index, az_iot_mqtt_message* out)
{
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)owner;
  const az_iot_mqttv5_twin_request* request = request_of_entry(t, entry_index);
  if (request == NULL)
  {
    return AZ_IOT_ERR_INTERNAL;
  }
  az_iot_result r = build_topic(TI(t).conn, TWIN_OUTBOUND_SUFFIX, &TI(t).outbound_topic, NULL);
  if (r != AZ_IOT_OK)
  {
    return r;
  }

  const uint8_t* body = TI(t).get_body;
  size_t body_len = 0;
  if (request->kind == TWIN_PENDING_PATCH)
  {
    /* The encode buffer is the caller's only during the patch call. */
    if (!TI(t).submit_in_progress || entry_index != TI(t).submitting_entry)
    {
      return AZ_IOT_ERR_INTERNAL;
    }
    body = az_span_ptr(TI(t).encode_buffer);
    body_len = request->patch_length;
    TI(t).outbound_type.value = TWIN_TYPE_REPORTED_PATCH;
  }
  else
  {
    az_iot_mqttv5_twin_get_options const opts
        = request->kind == TWIN_PENDING_SNAPSHOT ? snapshot_get_options(t) : request->get_options;
    if (!encode_get_body(&opts, TI(t).get_body, sizeof(TI(t).get_body), &body_len))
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
  out->correlation_data = request->correlation_id;
  out->correlation_data_len = AZ_IOT_CORRELATION_UUID_LEN;
  return AZ_IOT_OK;
}

/** @brief Tracker on_sent(): a reported patch must be sent within its call. */
static void note_twin_request_sent(void* owner, size_t entry_index)
{
  az_iot_mqttv5_twin_request* request
      = request_of_entry((az_iot_mqttv5_twin_client*)owner, entry_index);
  if (request != NULL)
  {
    request->sent = true;
  }
}

/** @brief Report @p request's end to its callback; the request is already released. */
static void report_twin_request(
    const az_iot_mqttv5_twin_request* request,
    az_iot_result status,
    const az_iot_mqttv5_twin_state* twin,
    const az_iot_mqttv5_twin_patch_result* result)
{
  if (request->kind == TWIN_PENDING_GET && request->cb.get_cb)
  {
    request->cb.get_cb(status, twin, request->user_ctx);
  }
  else if (request->kind == TWIN_PENDING_PATCH && request->cb.patch_cb)
  {
    request->cb.patch_cb(status, result, request->user_ctx);
  }
}

/**
 * @brief Tracker on_complete(): the request ended unanswered. Expired is AZ_IOT_ERR_TIMEOUT;
 *        a lost session or a request that cannot be sent is AZ_IOT_ERR_NOT_CONNECTED. The one
 *        being submitted is reported by the submitting call instead.
 */
static void complete_twin_request(
    void* owner,
    size_t entry_index,
    az_iot_delivery_tracker_outcome outcome,
    const az_iot_publish_result* detail)
{
  (void)detail;
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)owner;
  az_iot_mqttv5_twin_request* held = request_of_entry(t, entry_index);
  if (held == NULL)
  {
    return;
  }
  az_iot_mqttv5_twin_request const request = *held;
  memset(held, 0, sizeof(*held));
  /* Unanswered on a session whose SUBSCRIBE was skipped: the broker may have lost the
   * subscription that carries the response (connection spec section 2, rule 3). */
  bool const resubscribed = outcome == AZ_IOT_DELIVERY_TRACKER_OUTCOME_EXPIRED
      && az_iot_connection_client__recheck_device_bound_subscription(TI(t).conn);
  if (TI(t).submit_in_progress && entry_index == TI(t).submitting_entry)
  {
    TI(t).submit_failure = outcome == AZ_IOT_DELIVERY_TRACKER_OUTCOME_EXPIRED
        ? AZ_IOT_ERR_TIMEOUT
        : AZ_IOT_ERR_NOT_ENOUGH_SPACE;
    return;
  }
  /* Desired patches may have been lost with the subscription: whichever request found it, the
   * snapshot is fetched again once it is granted again (request_pending_snapshot()). */
  if (resubscribed && TI(t).desired_handler)
  {
    TI(t).desired_catch_up_pending = true;
  }
  if (request.kind == TWIN_PENDING_SNAPSHOT)
  {
    /* Without a re-SUBSCRIBE (now or by an earlier request), re-requested on the next desired event
     * or reconnect. */
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "the desired-snapshot GET went unanswered");
    return;
  }
  report_twin_request(
      &request,
      outcome == AZ_IOT_DELIVERY_TRACKER_OUTCOME_EXPIRED ? AZ_IOT_ERR_TIMEOUT
                                                         : AZ_IOT_ERR_NOT_CONNECTED,
      NULL,
      NULL);
}

static const az_iot_delivery_tracker_profile k_twin_get_profile = {
  .type = TWIN_TYPE_GET,
  .confirmation = AZ_IOT_DELIVERY_TRACKER_CONFIRM_BY_RESPONSE,
  .on_session_loss = AZ_IOT_DELIVERY_TRACKER_ON_SESSION_LOSS_RESEND,
  .priority = 0,
  .send_untracked_without_slot = true, /* QoS 0: never needs a PUBACK slot. */
  .encode = encode_twin_request,
  .on_complete = complete_twin_request,
  .on_sent = note_twin_request_sent,
};

/* Not resent: the service may have applied it. */
static const az_iot_delivery_tracker_profile k_twin_reported_patch_profile = {
  .type = TWIN_TYPE_REPORTED_PATCH,
  .confirmation = AZ_IOT_DELIVERY_TRACKER_CONFIRM_BY_RESPONSE,
  .on_session_loss = AZ_IOT_DELIVERY_TRACKER_ON_SESSION_LOSS_FAIL,
  .priority = 0,
  .send_untracked_without_slot = true, /* QoS 0: never needs a PUBACK slot. */
  .encode = encode_twin_request,
  .on_complete = complete_twin_request,
  .on_sent = note_twin_request_sent,
};

/**
 * @brief Track @p request under a fresh correlation id. A reported patch must be sent now: one
 *        still queued is withdrawn.
 * @return AZ_IOT_OK; AZ_IOT_ERR_BUSY from a callback of another submission;
 *         AZ_IOT_ERR_NOT_ENOUGH_SPACE when it cannot be sent at all; AZ_IOT_ERR_TIMEOUT when its
 *         time limit passed before it was sent; for a reported patch,
 *         AZ_IOT_ERR_NOT_CONNECTED or AZ_IOT_ERR_BUSY when it could not be sent now.
 */
static az_iot_result submit_twin_request(
    az_iot_mqttv5_twin_client* t,
    const az_iot_mqttv5_twin_request* request)
{
  if (TI(t).submit_in_progress)
  {
    return AZ_IOT_ERR_BUSY;
  }
  size_t entry = 0;
  while (entry < TI(t).tracked_message_count && TI(t).requests[entry].kind != TWIN_PENDING_NONE)
  {
    ++entry;
  }
  if (entry == TI(t).tracked_message_count)
  {
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  az_iot_mqttv5_twin_request* held = &TI(t).requests[entry];
  *held = *request;
  az_iot_connection_client__gen_uuid(TI(t).conn, held->correlation_id);
  TI(t).submitting_entry = entry;
  TI(t).submit_failure = AZ_IOT_OK;
  TI(t).submit_in_progress = true;
  int const kind = request->kind;
  az_iot_connection_client* const conn = TI(t).conn;
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(t).tracker);
  az_iot_result const r = az_iot_delivery_tracker__submit_at(
      &TI(t).tracker,
      entry,
      kind == TWIN_PENDING_PATCH ? &k_twin_reported_patch_profile : &k_twin_get_profile,
      held->correlation_id,
      sizeof(held->correlation_id),
      TI(t).request_timeout_ms);
  /* A callback of an older request may have deinitialized (or freed) this client. */
  if (!az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound))
  {
    return AZ_IOT_ERR_NOT_INITIALIZED;
  }
  TI(t).submit_in_progress = false;
  if (r != AZ_IOT_OK)
  {
    memset(held, 0, sizeof(*held));
    return r;
  }
  if (TI(t).submit_failure != AZ_IOT_OK)
  {
    return TI(t).submit_failure; /* Already released. */
  }
  if (kind == TWIN_PENDING_PATCH && !held->sent)
  {
    memset(held, 0, sizeof(*held));
    az_iot_delivery_tracker__cancel(&TI(t).tracker, entry);
    return az_iot_connection_client__is_connected(conn) ? AZ_IOT_ERR_BUSY
                                                        : AZ_IOT_ERR_NOT_CONNECTED;
  }
  return AZ_IOT_OK;
}

/**
 * @brief Whether the application may make a request: a free slot, and a device id to address
 *        it to. @p type names it in the log.
 */
static az_iot_result check_application_request_allowed(
    const az_iot_mqttv5_twin_client* t,
    const char* type)
{
  if (count_application_requests(t) >= TI(t).max_pending_requests)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "refusing a '%s' -- limits.max_pending_requests requests are in flight",
        type);
    return AZ_IOT_ERR_NOT_SUPPORTED;
  }
  if (!az_iot_connection_client__device_id(TI(t).conn))
  {
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "the device id is not assigned yet");
    return AZ_IOT_ERR_NOT_CONNECTED;
  }
  return AZ_IOT_OK;
}

/**
 * @brief Issue the SDK's desired-snapshot GET, unless there is no handler or one is in flight.
 *
 * Built at each send from the delivered version, so a handler already current gets no payload.
 */
static void request_snapshot(az_iot_mqttv5_twin_client* t)
{
  if (!TI(t).desired_handler || snapshot_in_flight(t))
  {
    return;
  }
  if (!az_iot_connection_client__is_connected(TI(t).conn))
  {
    TI(t).desired_catch_up_pending = true; /* issued on hub CONNECTED */
    return;
  }

  az_iot_mqttv5_twin_request request;
  memset(&request, 0, sizeof(request));
  request.kind = TWIN_PENDING_SNAPSHOT;
  az_iot_result const r = submit_twin_request(t, &request);
  if (r == AZ_IOT_ERR_NOT_INITIALIZED)
  {
    return; /* A callback deinitialized the client. */
  }
  /* BUSY: from a callback of another request call; issued on a later TICK. Other failures are
   * re-evaluated on the next desired event. */
  TI(t).desired_catch_up_pending = r == AZ_IOT_ERR_BUSY;
}

/** @brief Issue the SDK's desired-snapshot GET when the handler is behind. */
static void request_snapshot_if_behind(az_iot_mqttv5_twin_client* t)
{
  if (TI(t).desired_snapshot_required
      || TI(t).desired_properties_service_version > TI(t).desired_properties_device_version)
  {
    request_snapshot(t);
  }
}

/** @brief TICK: issue a snapshot an earlier call could not, once `dev/#` is granted (again after
 *         a recheck: connection spec section 2, rule 3). @return Whether the client is still
 *         initialized: a callback the submission runs may deinitialize it. */
static bool request_pending_snapshot(az_iot_mqttv5_twin_client* t)
{
  if (!TI(t).desired_catch_up_pending || !az_iot_connection_client__is_connected(TI(t).conn)
      || !az_iot_connection_client__device_bound_subscription_granted(TI(t).conn))
  {
    return true;
  }
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(t).tracker);
  request_snapshot(t);
  return az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound);
}

/* ------------------------------------------------------------------------- */
/* desired delivery                                                          */
/* ------------------------------------------------------------------------- */

/** @brief Deliver @p section as a snapshot if it is newer than what the handler has. */
static void deliver_snapshot(
    az_iot_mqttv5_twin_client* t,
    const az_iot_mqttv5_twin_section* section)
{
  note_desired_service_version(t, section->version);
  if (!TI(t).desired_handler || !section->payload
      || (!TI(t).desired_snapshot_required
          && section->version <= TI(t).desired_properties_device_version))
  {
    return;
  }
  TI(t).desired_properties_device_version = section->version;
  TI(t).desired_snapshot_required = false;
  TI(t).desired_handler(
      AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT,
      section->version,
      section->payload,
      section->payload_len,
      TI(t).desired_handler_ctx);
}

/* ------------------------------------------------------------------------- */
/* decoding                                                                  */
/* ------------------------------------------------------------------------- */

/** @brief Decode TwinGetResponse { 1 desired_version, 2 reported_version, 3/4 payloads }. */
static bool decode_get_response(const az_iot_mqtt_message* msg, az_iot_mqttv5_twin_state* twin)
{
  memset(twin, 0, sizeof(*twin));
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

/* ------------------------------------------------------------------------- */
/* inbound handlers                                                          */
/* ------------------------------------------------------------------------- */

/**
 * @brief desired-patch: DesiredPatch { 1 version, 2 optional payload }.
 *
 * Delivered only when it is the next version. A payload-less patch is a probe
 * that only reports the service version.
 */
static void on_desired_patch(az_iot_mqttv5_twin_client* t, const az_iot_mqtt_message* msg)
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
    return;
  }

  note_desired_service_version(t, version);
  if (TI(t).desired_handler && has_payload && !TI(t).desired_snapshot_required
      && version > TI(t).desired_properties_device_version
      && version - TI(t).desired_properties_device_version == 1u)
  {
    TI(t).desired_properties_device_version = version;
    TI(t).desired_handler(
        AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH, version, patch, patch_len, TI(t).desired_handler_ctx);
  }
  /* Still behind after an in-order patch if an earlier fetch was lost. */
  request_snapshot_if_behind(t);
}

/** @brief Response to the SDK's own snapshot GET. */
static void on_snapshot_response(az_iot_mqttv5_twin_client* t, const az_iot_mqtt_message* msg)
{
  az_iot_mqttv5_twin_state twin;
  if (!type_is(msg, TWIN_TYPE_GET_RESPONSE) || !decode_get_response(msg, &twin))
  {
    AZ_IOT_LOG_WARN(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "dropping an unusable desired-snapshot response");
    return;
  }
  note_reported_service_version(t, twin.reported.version);
  deliver_snapshot(t, &twin.desired);
  /* Still behind if the service moved on while the GET was in flight. */
  request_snapshot_if_behind(t);
}

/** @brief Response to an application GET. Desired state is not delivered from it. */
static void on_get_response(
    az_iot_mqttv5_twin_client* t,
    const az_iot_mqttv5_twin_request* request,
    const az_iot_mqtt_message* msg)
{
  az_iot_mqttv5_twin_state twin;
  if (!decode_get_response(msg, &twin))
  {
    AZ_IOT_LOG_WARN(AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "dropping a malformed get-response");
    report_twin_request(request, AZ_IOT_ERR_PROTOCOL, NULL, NULL);
    return;
  }
  note_reported_service_version(t, twin.reported.version);
  note_desired_service_version(t, twin.desired.version);
  report_twin_request(request, AZ_IOT_OK, &twin, NULL);
  request_snapshot_if_behind(t);
}

/** @brief reported-patch-response: ReportedPatchResponse { 1 result, 2 version }. */
static void on_patch_response(
    az_iot_mqttv5_twin_client* t,
    const az_iot_mqttv5_twin_request* request,
    const az_iot_mqtt_message* msg)
{
  az_iot_mqttv5_twin_patch_result result;
  memset(&result, 0, sizeof(result));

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
    else if (field == TWIN_F_PATCH_RESP_RESULT && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      uint64_t v = 0;
      ok = az_iot_proto3_read_varint(buf, len, &pos, &v);
      result.status = (az_iot_mqttv5_twin_patch_status)v;
    }
    else if (field == TWIN_F_PATCH_RESP_VERSION && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      ok = az_iot_proto3_read_varint(buf, len, &pos, &result.version);
    }
    else
    {
      ok = az_iot_proto3_skip_field(buf, len, &pos, wire);
    }
  }
  if (!ok)
  {
    AZ_IOT_LOG_WARN(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "dropping a malformed reported-patch-response");
    report_twin_request(request, AZ_IOT_ERR_PROTOCOL, NULL, NULL);
    return;
  }

  note_reported_service_version(t, result.version);
  report_twin_request(request, AZ_IOT_OK, NULL, &result);
}

/** @brief Single handler for `ih/{id}/dev/twin`, routed on `type`. */
static void on_twin_inbound(void* user_ctx, const az_iot_mqtt_message* msg)
{
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)user_ctx;
  if (!t || !msg || !msg->topic || !topic_is_inbound(t, msg->topic))
  {
    return;
  }
  if (type_is(msg, TWIN_TYPE_DESIRED_PATCH))
  {
    on_desired_patch(t, msg);
    return;
  }

  int idx = find_request_by_correlation_id(t, msg);
  if (idx < 0)
  {
    return; /* stale or unknown */
  }
  /* Answered: released before its callback, so the callback may make a new request. */
  az_iot_mqttv5_twin_request const request = TI(t).requests[idx];
  memset(&TI(t).requests[idx], 0, sizeof(TI(t).requests[idx]));
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(t).tracker);
  az_iot_delivery_tracker__cancel(&TI(t).tracker, (size_t)idx);
  /* The cancel sends what the freed entry lets go; a callback there may deinitialize this client.
   */
  if (!az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound))
  {
    return;
  }

  if (request.kind == TWIN_PENDING_SNAPSHOT)
  {
    on_snapshot_response(t, msg);
  }
  else if (type_is(msg, TWIN_TYPE_GET_RESPONSE) && request.kind == TWIN_PENDING_GET)
  {
    on_get_response(t, &request, msg);
  }
  else if (type_is(msg, TWIN_TYPE_PATCH_RESPONSE) && request.kind == TWIN_PENDING_PATCH)
  {
    on_patch_response(t, &request, msg);
  }
  else
  {
    /* Ours, but unreadable. The service sends one answer; do not wait for another. */
    AZ_IOT_LOG_WARN(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "releasing a pending request whose response was not usable");
    report_twin_request(&request, AZ_IOT_ERR_PROTOCOL, NULL, NULL);
  }
}

/**
 * @brief Hub CONNECTED: requests can now be published, so catch up.
 *
 * Nothing says what changed while disconnected, so the desired snapshot is fetched; its
 * `if_not_match` keeps the payload out when the handler is current.
 */
static void on_hub_connected(az_iot_mqttv5_twin_client* t)
{
  /* A snapshot overdue from the previous session would otherwise block this catch-up, then
   * expire with no replacement. Expiring may run callbacks that deinitialize the client. */
  az_iot_delivery_tracker_binding const bound = az_iot_delivery_tracker__binding(&TI(t).tracker);
  az_iot_delivery_tracker__expire_overdue(&TI(t).tracker);
  if (!az_iot_delivery_tracker__has_binding(&TI(t).tracker, bound))
  {
    return;
  }
  request_snapshot(t);
}

static void on_connection_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  az_iot_mqttv5_twin_client* t = (az_iot_mqttv5_twin_client*)user_ctx;
  if (!t || !event || event->scope != AZ_IOT_CONN_SCOPE_HUB)
  {
    return;
  }
  if (event->state == AZ_IOT_CONN_STATE_CONNECTED)
  {
    on_hub_connected(t);
  }
}

/**
 * @brief Identity change: what the handler holds belongs to the previous twin, so deliver the
 * new twin's desired state as a snapshot.
 */
static void forget_held_versions(az_iot_mqttv5_twin_client* t)
{
  if (TI(t).desired_properties_device_version != 0)
  {
    TI(t).desired_snapshot_required = true;
  }
}

/** @brief Feature observer: state transitions and TICK; requests are the tracker's. */
static void on_connection_event(const az_iot_connection_feature_event* event, void* user_ctx)
{
  switch (event->kind)
  {
    case AZ_IOT_CONNECTION_FEATURE_EVENT_TICK:
      (void)request_pending_snapshot((az_iot_mqttv5_twin_client*)user_ctx);
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_STATE:
      on_connection_state(event->state, user_ctx);
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED:
      forget_held_versions((az_iot_mqttv5_twin_client*)user_ctx);
      break;
    case AZ_IOT_CONNECTION_FEATURE_EVENT_SESSION_END:
    case AZ_IOT_CONNECTION_FEATURE_EVENT_NEXT_DEADLINE:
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
  /* One more than the application's: the client's own snapshot GET. */
  const size_t tracked_message_count = max_pending_requests + 1u;
  memset(options->workspace, 0, workspace_size);
  uint8_t* cursor = az_iot_workspace__start(options->workspace);
  TI(client).requests
      = az_iot_workspace__take(&cursor, tracked_message_count, sizeof(az_iot_mqttv5_twin_request));
  az_iot_delivery_tracker_entry* tracker_entries = az_iot_workspace__take(
      &cursor, tracked_message_count, sizeof(az_iot_delivery_tracker_entry));
  TI(client).max_pending_requests = max_pending_requests;
  TI(client).tracked_message_count = tracked_message_count;
  TI(client).workspace = options->workspace;
  TI(client).workspace_size = options->workspace_size;
  TI(client).request_timeout_ms = AZ_IOT_MQTTV5_TWIN_REQUEST_TIMEOUT_MS_DEFAULT;

  result = az_iot_connection_client__register_feature_client_bind(conn, client, bind_topics);
  if (result == AZ_IOT_OK)
  {
    result = az_iot_connection_client__add_feature_observer(
        conn,
        AZ_IOT_CONNECTION_FEATURE_EVENT_STATE | AZ_IOT_CONNECTION_FEATURE_EVENT_TICK
            | AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED,
        on_connection_event,
        client);
  }
  if (result == AZ_IOT_OK)
  {
    result = az_iot_delivery_tracker__init(
        &TI(client).tracker, tracker_entries, tracked_message_count, 0, NULL, 0, client);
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
  if (!twin || !opts || (unsigned)opts->sections < (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED
      || (unsigned)opts->sections > (unsigned)AZ_IOT_MQTTV5_TWIN_SECTIONS_BOTH)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }

  uint8_t body[TWIN_GET_BODY_MAX];
  size_t body_len = 0;
  if (!encode_get_body(opts, body, sizeof(body), &body_len))
  {
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }

  az_iot_result const allowed = check_application_request_allowed(twin, TWIN_TYPE_GET);
  if (allowed != AZ_IOT_OK)
  {
    return allowed;
  }
  az_iot_mqttv5_twin_request request;
  memset(&request, 0, sizeof(request));
  request.kind = TWIN_PENDING_GET;
  request.get_options = *opts;
  request.cb.get_cb = cb;
  request.user_ctx = user_ctx;
  return submit_twin_request(twin, &request);
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_patch_reported(
    az_iot_mqttv5_twin_client* twin,
    const uint8_t* patch,
    size_t patch_len,
    az_iot_mqttv5_twin_patch_ack_callback cb,
    void* user_ctx)
{
  if (!twin)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  return az_iot_mqttv5_twin_client_patch_reported_if_match(
      twin, TI(twin).reported_properties_service_version, patch, patch_len, cb, user_ctx);
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_patch_reported_if_match(
    az_iot_mqttv5_twin_client* twin,
    uint64_t if_match,
    const uint8_t* patch,
    size_t patch_len,
    az_iot_mqttv5_twin_patch_ack_callback cb,
    void* user_ctx)
{
  if (!twin || (patch_len > 0 && patch == NULL))
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  /* From a callback run by another request call: the encode buffer may hold its patch. */
  if (TI(twin).submit_in_progress)
  {
    return AZ_IOT_ERR_BUSY;
  }
  uint8_t* buf = az_span_ptr(TI(twin).encode_buffer);
  size_t cap = (size_t)az_span_size(TI(twin).encode_buffer);
  if (cap == 0)
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN,
        "refusing a patch -- no encode buffer; call "
        "az_iot_mqttv5_twin_client_set_encode_buffer()");
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }

  /* ReportedPatch { 1 if_match, 2 payload }; proto3 omits a zero if_match. */
  size_t pos = 0;
  if ((if_match
       && !az_iot_proto3_write_varint_field(buf, cap, &pos, TWIN_F_REPORTED_IF_MATCH, if_match))
      || !az_iot_proto3_write_bytes_field(
          buf, cap, &pos, TWIN_F_REPORTED_PAYLOAD, patch, patch_len))
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_TWIN, "the framed patch did not fit the encode buffer");
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }

  az_iot_result const allowed = check_application_request_allowed(twin, TWIN_TYPE_REPORTED_PATCH);
  if (allowed != AZ_IOT_OK)
  {
    return allowed;
  }
  az_iot_mqttv5_twin_request request;
  memset(&request, 0, sizeof(request));
  request.kind = TWIN_PENDING_PATCH;
  request.patch_length = pos;
  request.cb.patch_cb = cb;
  request.user_ctx = user_ctx;
  return submit_twin_request(twin, &request);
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
  /* A new or resumed handler holds nothing yet: fetch the snapshot (now if connected). */
  TI(twin).desired_properties_device_version = 0;
  TI(twin).desired_snapshot_required = false;
  request_snapshot(twin);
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
  /* From a callback run by another request call: that call may still read the buffer. */
  if (TI(twin).submit_in_progress)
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

  az_iot_delivery_tracker__expire_overdue(&TI(twin).tracker);
  return AZ_IOT_OK;
}
