// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief mqttv5 direct methods: method-request:1 in, method-result:1 out, both QoS 0.
 *
 *   method-request:1  service -> device  ih/{device_id}/dev/methods  MethodRequest
 *   method-result:1   device -> service  ih/{device_id}/srv          MethodResult
 *
 * Each request gets at most one result: a rejection (METHOD_NOT_FOUND, INSUFFICIENT_TIME,
 * DEVICE_BUSY, or OUTCOME_UNSPECIFIED for an undecodable request) published while it is
 * dispatched, or EXECUTED from az_iot_mqttv5_direct_method_respond(). Nothing is held or resent.
 */
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/mqttv5/az_iot_direct_method_client.h"

#include "internal/connection_client_internal.h"
#include "internal/direct_method_codec.h"
#include "internal/log_internal.h"
#include "internal/mono_time.h"
#include "internal/span_writer.h"
#include "internal/workspace.h"

#define DI(d) ((d)->_internal)
#define RI(r) ((r)->_internal)

/* Both method topics are built from three parts: the "ih/" root, the device id
 * and the direction-specific tail. */
#define DM_TOPIC_PART_COUNT 3

#define DM_CONTENT_TYPE "application/protobuf"
#define DM_TYPE_METHOD_REQUEST "method-request:1"
#define DM_TYPE_METHOD_RESULT "method-result:1"
#define DM_MS_PER_SECOND 1000u

/* The public header sizes the result buffer without seeing the codec's internal header, so it
 * carries its own copy of the framing overhead. A mismatch would undersize the buffer. */
typedef char az_iot_dm_result_overhead_agrees
    [(AZ_IOT_MQTTV5_DM_RESULT_FRAME_OVERHEAD == AZ_IOT_DM_PROTO_METHOD_RESULT_OVERHEAD) ? 1 : -1];

/* Static: the adapter reads the message only during publish(), but keeping the property out of
 * the stack costs nothing. */
static const az_iot_mqtt_user_property k_method_result_type = { "type", DM_TYPE_METHOD_RESULT };

/* ------------------------------------------------------------------------- */
/* registered methods                                                        */
/* ------------------------------------------------------------------------- */

static az_iot_mqttv5_direct_method_registration* method_find(
    az_iot_mqttv5_direct_method_client* dm,
    const char* method_name)
{
  for (size_t i = 0; i < DI(dm).limits.max_methods; ++i)
  {
    az_iot_mqttv5_direct_method_registration* entry = &DI(dm).methods[i];
    if (RI(entry).in_use && strcmp(RI(entry).name, method_name) == 0)
    {
      return entry;
    }
  }
  return NULL;
}

/* ------------------------------------------------------------------------- */
/* invocations                                                               */
/* ------------------------------------------------------------------------- */

/** @brief Next value of the sequence counter; never 0, so a zeroed request never matches. */
static uint32_t next_sequence(az_iot_mqttv5_direct_method_client* dm)
{
  DI(dm).next_seq++;
  if (DI(dm).next_seq == 0u)
  {
    DI(dm).next_seq = 1u;
  }
  return DI(dm).next_seq;
}

/**
 * @brief Take a free invocation and fill @p out_request with the handle that names it.
 * @return The invocation, or NULL when limits.max_concurrent_invocations are in use.
 */
static az_iot_mqttv5_direct_method_invocation* invocation_acquire(
    az_iot_mqttv5_direct_method_client* dm,
    az_iot_direct_method_request* out_request)
{
  size_t const count = DI(dm).limits.max_concurrent_invocations;
  for (size_t n = 0; n < count; ++n)
  {
    size_t i = (DI(dm).next_slot + n) % count;
    az_iot_mqttv5_direct_method_invocation* invocation = &DI(dm).invocations[i];
    if (!RI(&invocation->slot).in_use)
    {
      /* Kept across reuse: a request reclaimed here still answers AZ_IOT_ERR_TIMEOUT. */
      uint32_t const expired_request_seq = invocation->expired_request_seq;
      memset(invocation, 0, sizeof(*invocation));
      invocation->expired_request_seq = expired_request_seq;
      RI(&invocation->slot).seq = next_sequence(dm);
      RI(&invocation->slot).in_use = true;
      DI(dm).next_slot = (i + 1u) % count;

      memset(out_request, 0, sizeof(*out_request));
      out_request->_internal.owner = dm;
      out_request->_internal.slot = (uint32_t)i;
      out_request->_internal.seq = RI(&invocation->slot).seq;
      out_request->_internal.profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
      return invocation;
    }
  }
  return NULL;
}

/** @brief End @p invocation at its deadline: respond() on it returns AZ_IOT_ERR_TIMEOUT. */
static void invocation_expire(az_iot_mqttv5_direct_method_invocation* invocation)
{
  invocation->expired_request_seq = RI(&invocation->slot).seq;
  RI(&invocation->slot).in_use = false;
}

/* Resolve a request to the invocation it names, or NULL when it no longer names a live one.
 * A slot reused by another invocation carries a newer seq, so the stale request stops matching. */
static az_iot_mqttv5_direct_method_invocation* invocation_resolve(
    az_iot_mqttv5_direct_method_client* dm,
    az_iot_direct_method_request request)
{
  size_t i = (size_t)request._internal.slot;
  if (request._internal.owner != dm || i >= DI(dm).limits.max_concurrent_invocations
      || request._internal.seq == 0u)
  {
    return NULL;
  }
  az_iot_mqttv5_direct_method_invocation* invocation = &DI(dm).invocations[i];
  if (!RI(&invocation->slot).in_use || RI(&invocation->slot).seq != request._internal.seq)
  {
    return NULL;
  }
  return invocation;
}

/** @brief True when @p request names an invocation that ended at its deadline. */
static bool request_expired(
    const az_iot_mqttv5_direct_method_client* dm,
    az_iot_direct_method_request request)
{
  return request._internal.owner == dm
      && request._internal.slot < DI(dm).limits.max_concurrent_invocations
      && request._internal.seq != 0u
      && DI(dm).invocations[request._internal.slot].expired_request_seq == request._internal.seq;
}

/* End every unanswered invocation whose deadline has passed. Runs before a request is admitted,
 * which is when the capacity it frees is needed; respond() checks the deadline itself. */
static void invocations_expire_overdue(az_iot_mqttv5_direct_method_client* dm, uint64_t now_ms)
{
  for (size_t i = 0; i < DI(dm).limits.max_concurrent_invocations; ++i)
  {
    az_iot_mqttv5_direct_method_invocation* invocation = &DI(dm).invocations[i];
    if (RI(&invocation->slot).in_use && now_ms >= invocation->deadline_ms)
    {
      AZ_IOT_LOG_WARNF(
          AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
          "'%s' was not answered within its response timeout; ending it",
          RI(&invocation->slot).method_name);
      invocation_expire(invocation);
    }
  }
}

/* ------------------------------------------------------------------------- */
/* results                                                                   */
/* ------------------------------------------------------------------------- */

/** @brief Publish an encoded MethodResult for @p request_id at QoS 0. */
static az_iot_result method_result_publish(
    az_iot_mqttv5_direct_method_client* dm,
    const uint8_t* request_id,
    const uint8_t* frame,
    size_t frame_len)
{
  if (DI(dm).outbound_topic[0] == '\0')
  {
    return AZ_IOT_ERR_NOT_CONNECTED;
  }
  az_iot_mqtt_message msg;
  memset(&msg, 0, sizeof(msg));
  msg.topic = DI(dm).outbound_topic;
  msg.payload = frame;
  msg.payload_len = frame_len;
  msg.qos = AZ_IOT_MQTT_QOS_0;
  msg.user_properties = az_iot_mqtt_user_properties_from_array(&k_method_result_type, 1);
  msg.correlation_data = request_id;
  msg.correlation_data_len = AZ_IOT_MQTTV5_DM_REQUEST_ID_LEN;
  msg.content_type = DM_CONTENT_TYPE;
  return az_iot_connection_client__publish(DI(dm).conn, dm, &msg, NULL, NULL);
}

/** @brief Answer @p request_id with a MethodResult carrying only @p outcome. */
static void method_result_send_outcome(
    az_iot_mqttv5_direct_method_client* dm,
    const uint8_t* request_id,
    az_iot_dm_proto_outcome outcome)
{
  uint8_t frame[AZ_IOT_DM_PROTO_METHOD_RESULT_OUTCOME_ONLY_MAX];
  size_t frame_len = 0;
  az_iot_result result
      = az_iot_dm_proto_encode_method_result(frame, sizeof(frame), outcome, 0, NULL, 0, &frame_len);
  if (result == AZ_IOT_OK)
  {
    result = method_result_publish(dm, request_id, frame, frame_len);
  }
  if (result != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "could not send the method result with outcome %d (%s); the caller will time out",
        (int)outcome,
        az_iot_result_to_string(result));
  }
}

/* ------------------------------------------------------------------------- */
/* inbound dispatch                                                          */
/* ------------------------------------------------------------------------- */

/** @brief True when @p msg has a `type` user property equal to @p expected. */
static bool message_type_is(const az_iot_mqtt_message* msg, const char* expected)
{
  az_iot_mqtt_user_property_view type;
  size_t const expected_len = strlen(expected);
  return az_iot_mqtt_user_properties_find(&msg->user_properties, "type", &type) == AZ_IOT_OK
      && type.value_len == expected_len && memcmp(type.value, expected, expected_len) == 0;
}

/**
 * @brief Apply the device rules to a decoded request and run its handler, or answer it.
 *
 * Nothing here touches the client after the handler returns: the handler may deinit it.
 */
static void method_request_dispatch(
    az_iot_mqttv5_direct_method_client* dm,
    const uint8_t* request_id,
    const az_iot_dm_proto_method_request* request,
    uint64_t received_at_ms)
{
  char method_name[AZ_IOT_DM_METHOD_NAME_MAX];
  const az_iot_mqttv5_direct_method_registration* entry = NULL;
  /* A name too long to be registered, or one with an embedded NUL, cannot match any
   * registration: comparing a prefix could run a method that was not asked for. */
  if (request->method_name_len > 0u && request->method_name_len < sizeof(method_name)
      && memchr(request->method_name, '\0', request->method_name_len) == NULL)
  {
    memcpy(method_name, request->method_name, request->method_name_len);
    method_name[request->method_name_len] = '\0';
    entry = method_find(dm, method_name);
  }
  if (entry == NULL)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "no handler for a %lu-byte method name; answering METHOD_NOT_FOUND",
        (unsigned long)request->method_name_len);
    method_result_send_outcome(dm, request_id, AZ_IOT_DM_PROTO_OUTCOME_METHOD_NOT_FOUND);
    return;
  }

  if (request->response_timeout_seconds < RI(entry).minimum_execution_seconds)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "'%s' needs at least %u s and the caller waits %u s; answering INSUFFICIENT_TIME",
        method_name,
        (unsigned)RI(entry).minimum_execution_seconds,
        (unsigned)request->response_timeout_seconds);
    method_result_send_outcome(dm, request_id, AZ_IOT_DM_PROTO_OUTCOME_INSUFFICIENT_TIME);
    return;
  }

  az_iot_direct_method_request handle;
  az_iot_mqttv5_direct_method_invocation* invocation = invocation_acquire(dm, &handle);
  if (invocation == NULL)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "all %lu invocations are unanswered; answering DEVICE_BUSY to '%s'. Raise "
        "limits.max_concurrent_invocations to hold more at once",
        (unsigned long)DI(dm).limits.max_concurrent_invocations,
        method_name);
    method_result_send_outcome(dm, request_id, AZ_IOT_DM_PROTO_OUTCOME_DEVICE_BUSY);
    return;
  }

  memcpy(RI(&invocation->slot).method_name, method_name, request->method_name_len + 1u);
  memcpy(RI(&invocation->slot).correlation_data, request_id, AZ_IOT_MQTTV5_DM_REQUEST_ID_LEN);
  RI(&invocation->slot).correlation_data_len = AZ_IOT_MQTTV5_DM_REQUEST_ID_LEN;
  invocation->deadline_ms
      = received_at_ms + (uint64_t)request->response_timeout_seconds * DM_MS_PER_SECOND;

  /* The local name copy outlives a deinit() from inside the handler, which wipes the slot. */
  RI(entry).handler(
      handle, method_name, request->payload, request->payload_len, RI(entry).handler_ctx);
}

static void on_method_message(void* user_ctx, const az_iot_mqtt_message* msg)
{
  az_iot_mqttv5_direct_method_client* dm = (az_iot_mqttv5_direct_method_client*)user_ctx;
  /* Handlers are registered by prefix; only the exact methods topic is part of the protocol. */
  if (dm == NULL || msg == NULL || msg->topic == NULL
      || strcmp(msg->topic, DI(dm).inbound_topic) != 0)
  {
    return;
  }

  if (!message_type_is(msg, DM_TYPE_METHOD_REQUEST))
  {
    AZ_IOT_LOG_WARN(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "ignoring a method message whose `type` is not " DM_TYPE_METHOD_REQUEST);
    return;
  }
  if (msg->correlation_data == NULL || msg->correlation_data_len != AZ_IOT_MQTTV5_DM_REQUEST_ID_LEN)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "dropping a method request whose correlation data is not a %u-byte request id",
        (unsigned)AZ_IOT_MQTTV5_DM_REQUEST_ID_LEN);
    return;
  }

  uint64_t const now_ms = az_iot_time_mono_ms();
  invocations_expire_overdue(dm, now_ms);

  az_iot_dm_proto_method_request request;
  if (az_iot_dm_proto_decode_method_request(msg->payload, msg->payload_len, &request) != AZ_IOT_OK)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "a method request's payload is not a valid MethodRequest (malformed, or a response "
        "timeout outside %u-%u s); answering OUTCOME_UNSPECIFIED",
        (unsigned)AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MIN_SECONDS,
        (unsigned)AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS);
    method_result_send_outcome(dm, msg->correlation_data, AZ_IOT_DM_PROTO_OUTCOME_UNSPECIFIED);
    return;
  }
  method_request_dispatch(dm, msg->correlation_data, &request, now_ms);
}

/* ------------------------------------------------------------------------- */
/* lifecycle                                                                 */
/* ------------------------------------------------------------------------- */

/**
 * @brief End every invocation of the identity the client was bound to: a result under the new
 *        hub or device id would answer nothing. respond() refuses their requests afterwards.
 */
static void discard_previous_identity_state(az_iot_mqttv5_direct_method_client* dm)
{
  size_t dropped = 0;
  for (size_t i = 0; i < DI(dm).limits.max_concurrent_invocations; ++i)
  {
    if (RI(&DI(dm).invocations[i].slot).in_use)
    {
      dropped++;
      RI(&DI(dm).invocations[i].slot).in_use = false;
    }
  }
  if (dropped > 0u)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "the hub or device id changed; ending %u unanswered invocation(s) of the previous identity",
        (unsigned)dropped);
  }
}

/** @brief Feature observer: an identity change ends every invocation. */
static void on_connection_event(const az_iot_connection_feature_event* event, void* user_ctx)
{
  if (event->kind == AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED)
  {
    discard_previous_identity_state((az_iot_mqttv5_direct_method_client*)user_ctx);
  }
}

static az_iot_result bind_topics(void* owner, az_iot_connection_client* conn)
{
  az_iot_mqttv5_direct_method_client* client = (az_iot_mqttv5_direct_method_client*)owner;

  const char* device_id = az_iot_connection_client__device_id(conn);
  if (!device_id)
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "the connection has no device id to build the method topics from");
    return AZ_IOT_ERR_NOT_INITIALIZED;
  }

  const char* inbound_parts[] = { "ih/", device_id, "/dev/methods" };
  const char* outbound_parts[] = { "ih/", device_id, AZ_IOT_SERVICE_BOUND_TOPIC_SUFFIX };
  if (az_iot_span_writer_build_str(
          AZ_SPAN_FROM_BUFFER(DI(client).inbound_topic), NULL, inbound_parts, DM_TOPIC_PART_COUNT)
          != AZ_IOT_OK
      || az_iot_span_writer_build_str(
             AZ_SPAN_FROM_BUFFER(DI(client).outbound_topic),
             NULL,
             outbound_parts,
             DM_TOPIC_PART_COUNT)
          != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "device id '%s' does not fit the fixed %u byte method topic buffers "
        "(AZ_IOT_MQTTV5_DM_TOPIC_MAX); use a shorter device id",
        device_id,
        (unsigned)AZ_IOT_MQTTV5_DM_TOPIC_MAX);
    DI(client).inbound_topic[0] = '\0';
    DI(client).outbound_topic[0] = '\0';
    discard_previous_identity_state(client);
    return AZ_IOT_ERR_INTERNAL;
  }

  /* No SUBSCRIBE: the connection's ih/{device_id}/dev/# already covers this. */
  return az_iot_connection_client__register_inbound_handler(
      conn, DI(client).inbound_topic, on_method_message, client);
}

/**
 * @brief Writes @p limits with every 0 replaced by its default to @p out.
 * @return false when a value is above its maximum.
 */
static bool limits_resolve(
    const az_iot_mqttv5_direct_method_client_limits* limits,
    az_iot_mqttv5_direct_method_client_limits* out)
{
  *out = *limits;
  if (out->max_concurrent_invocations == 0u)
  {
    out->max_concurrent_invocations
        = AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS;
  }
  if (out->max_methods == 0u)
  {
    out->max_methods = AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS;
  }
  if (out->max_result_body_size == 0u)
  {
    out->max_result_body_size = AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE;
  }
  return out->max_concurrent_invocations
      <= AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT
      && out->max_methods <= AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_METHODS_LIMIT
      && out->max_result_body_size <= AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT;
}

/** @brief Workspace bytes for resolved @p l. */
static size_t workspace_size_of(const az_iot_mqttv5_direct_method_client_limits* l)
{
  return AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(
      l->max_concurrent_invocations, l->max_methods, l->max_result_body_size);
}

AZ_NODISCARD az_iot_mqttv5_direct_method_client_options
az_iot_mqttv5_direct_method_client_options_default(void)
{
  az_iot_mqttv5_direct_method_client_options options = { 0 };
  return options;
}

AZ_NODISCARD size_t az_iot_mqttv5_direct_method_client_get_workspace_size(
    const az_iot_mqttv5_direct_method_client_limits* limits)
{
  az_iot_mqttv5_direct_method_client_limits resolved;
  return limits != NULL && limits_resolve(limits, &resolved) ? workspace_size_of(&resolved) : 0u;
}

/** @brief Points @p client's entries into its cleared @p workspace, laid out as
 *         workspace_size_of(). */
static void workspace_assign(az_iot_mqttv5_direct_method_client* client, uint8_t* workspace)
{
  const az_iot_mqttv5_direct_method_client_limits* l = &DI(client).limits;
  uint8_t* cursor = az_iot_workspace__start(workspace);
  DI(client).invocations = az_iot_workspace__take(
      &cursor, l->max_concurrent_invocations, sizeof(az_iot_mqttv5_direct_method_invocation));
  DI(client).methods = az_iot_workspace__take(
      &cursor, l->max_methods, sizeof(az_iot_mqttv5_direct_method_registration));
  DI(client).result_buffer = az_iot_workspace__take(
      &cursor, 1u, l->max_result_body_size + AZ_IOT_MQTTV5_DM_RESULT_FRAME_OVERHEAD);
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_direct_method_client_init(
    az_iot_mqttv5_direct_method_client* client,
    az_iot_connection_client* conn,
    const az_iot_mqttv5_direct_method_client_options* options)
{
  if (client == NULL || conn == NULL || options == NULL)
  {
    AZ_IOT_LOG_ERROR(AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD, "init: invalid arguments");
    return AZ_IOT_ERR_INVALID_ARG;
  }
  az_iot_mqttv5_direct_method_client_limits limits;
  if (!limits_resolve(&options->limits, &limits))
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD, "init: a limit is above its maximum");
    return AZ_IOT_ERR_INVALID_ARG;
  }
  const size_t workspace_size = workspace_size_of(&limits);
  az_iot_result result
      = az_iot_workspace__check(options->workspace, options->workspace_size, workspace_size);
  if (result != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "init: the workspace is NULL or has %lu bytes; %lu needed",
        (unsigned long)options->workspace_size,
        (unsigned long)workspace_size);
    return result;
  }

  result = az_iot_connection_client__require_profile(conn, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
  if (result != AZ_IOT_OK)
  {
    memset(client, 0, sizeof(*client));
    return result;
  }

  memset(client, 0, sizeof(*client));
  DI(client).conn = conn;
  DI(client).limits = limits;
  DI(client).workspace = options->workspace;
  DI(client).workspace_size = options->workspace_size;
  memset(options->workspace, 0, workspace_size);
  workspace_assign(client, options->workspace);
  /* Seeded rather than started from zero: deinit() zeroes the client, so a
   * fresh init would otherwise reissue the same {slot, seq} a request from the
   * previous lifetime still names. */
  DI(client).next_seq = (uint32_t)az_iot_time_mono_ms();

  result = az_iot_connection_client__register_feature_client_bind(conn, client, bind_topics);
  if (result == AZ_IOT_OK)
  {
    result = az_iot_connection_client__add_feature_observer(
        conn, AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED, on_connection_event, client);
  }
  if (result != AZ_IOT_OK)
  {
    az_iot_connection_client__remove_feature_observer(conn, on_connection_event, client);
    az_iot_connection_client__release_profile(conn);
    (void)az_iot_connection_client__unregister_inbound_handlers(conn, client);
    az_iot_connection_client__unregister_feature_client_bind(conn, client);
    memset(client, 0, sizeof(*client));
    return result;
  }

  return AZ_IOT_OK;
}

void az_iot_mqttv5_direct_method_client_deinit(az_iot_mqttv5_direct_method_client* client)
{
  if (!client)
  {
    return;
  }
  az_iot_connection_client__remove_feature_observer(DI(client).conn, on_connection_event, client);
  az_iot_connection_client__unregister_feature_client_bind(DI(client).conn, client);
  az_iot_connection_client__release_profile(DI(client).conn);
  (void)az_iot_connection_client__unregister_inbound_handlers(DI(client).conn, client);
  if (DI(client).workspace != NULL)
  {
    memset(DI(client).workspace, 0, DI(client).workspace_size);
  }
  memset(client, 0, sizeof(*client));
}

AZ_NODISCARD az_iot_result az_iot_mqttv5_direct_method_client_register_method(
    az_iot_mqttv5_direct_method_client* client,
    const char* method_name,
    uint32_t minimum_execution_seconds,
    az_iot_direct_method_handler_callback handler,
    void* user_ctx)
{
  if (client == NULL || method_name == NULL || method_name[0] == '\0' || handler == NULL)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }

  size_t name_len = strlen(method_name);
  if (name_len >= AZ_IOT_DM_METHOD_NAME_MAX)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "method name '%s' does not fit %u bytes; a request could never match it anyway",
        method_name,
        (unsigned)AZ_IOT_DM_METHOD_NAME_MAX);
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (minimum_execution_seconds > AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "'%s' needs at least %u s, but no request waits longer than %u s",
        method_name,
        (unsigned)minimum_execution_seconds,
        (unsigned)AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS);
    return AZ_IOT_ERR_INVALID_ARG;
  }

  az_iot_mqttv5_direct_method_registration* entry = method_find(client, method_name);
  for (size_t i = 0; entry == NULL && i < DI(client).limits.max_methods; ++i)
  {
    if (!DI(client).methods[i]._internal.in_use)
    {
      entry = &DI(client).methods[i];
    }
  }
  if (entry == NULL)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "cannot register '%s', all %lu method slots are taken; raise limits.max_methods",
        method_name,
        (unsigned long)DI(client).limits.max_methods);
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }

  RI(entry).in_use = true;
  memcpy(RI(entry).name, method_name, name_len + 1u);
  RI(entry).minimum_execution_seconds = minimum_execution_seconds;
  RI(entry).handler = handler;
  RI(entry).handler_ctx = user_ctx;
  return AZ_IOT_OK;
}

az_iot_result az_iot_mqttv5_direct_method_client_unregister_method(
    az_iot_mqttv5_direct_method_client* client,
    const char* method_name)
{
  if (client == NULL || method_name == NULL)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  az_iot_mqttv5_direct_method_registration* entry = method_find(client, method_name);
  if (entry == NULL)
  {
    return AZ_IOT_ERR_NOT_FOUND;
  }
  memset(entry, 0, sizeof(*entry));
  return AZ_IOT_OK;
}

/** @brief True for a publish error that sent nothing and may succeed on a later call. */
static bool result_publish_can_be_retried(az_iot_result result)
{
  return result == AZ_IOT_ERR_NOT_CONNECTED || result == AZ_IOT_ERR_BUSY
      || result == AZ_IOT_ERR_NOT_ENOUGH_SPACE;
}

az_iot_result az_iot_mqttv5_direct_method_respond(
    az_iot_mqttv5_direct_method_client* client,
    az_iot_direct_method_request request,
    int status_code,
    const uint8_t* payload,
    size_t payload_len)
{
  if (client == NULL || (payload_len > 0 && payload == NULL))
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "respond() needs the client that delivered the invocation, and a "
        "payload whenever payload_len is not zero");
    return AZ_IOT_ERR_INVALID_ARG;
  }
  if (RI(&request).profile != AZ_IOT_CONNECTION_PROFILE_MQTT_V5)
  {
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "this request was delivered by the mqttv3 client");
    return AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH;
  }

  az_iot_mqttv5_direct_method_client* dm = client;
  /* Already answered, ended, or reused by another invocation: none may reach the wire, and the
   * last would otherwise publish under that call's request id. */
  az_iot_mqttv5_direct_method_invocation* invocation = invocation_resolve(dm, request);
  if (invocation == NULL)
  {
    if (request_expired(dm, request))
    {
      AZ_IOT_LOG_WARN(
          AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
          "respond() called after the response timeout; sending no result");
      return AZ_IOT_ERR_TIMEOUT;
    }
    AZ_IOT_LOG_ERROR(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "respond() called on a request that is no longer live -- it was already answered, or "
        "its invocation ended");
    return AZ_IOT_ERR_INVALID_ARG;
  }

  /* The service stops waiting response_timeout_seconds after it published the request: a
   * result after that is discarded, so none is sent. Checked first: a body that does not fit
   * cannot be fixed in time either. */
  if (az_iot_time_mono_ms() >= invocation->deadline_ms)
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "'%s' finished at or after its response timeout; sending no result",
        RI(&invocation->slot).method_name);
    invocation_expire(invocation);
    return AZ_IOT_ERR_TIMEOUT;
  }

  if (payload_len > DI(dm).limits.max_result_body_size)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "a %lu byte result body is over limits.max_result_body_size (%lu); send a shorter one",
        (unsigned long)payload_len,
        (unsigned long)DI(dm).limits.max_result_body_size);
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }

  size_t frame_len = 0;
  az_iot_result result = az_iot_dm_proto_encode_method_result(
      DI(dm).result_buffer,
      DI(dm).limits.max_result_body_size + AZ_IOT_MQTTV5_DM_RESULT_FRAME_OVERHEAD,
      AZ_IOT_DM_PROTO_OUTCOME_EXECUTED,
      (int32_t)status_code,
      payload,
      payload_len,
      &frame_len);
  if (result == AZ_IOT_OK)
  {
    result = method_result_publish(
        dm, RI(&invocation->slot).correlation_data, DI(dm).result_buffer, frame_len);
  }
  if (result != AZ_IOT_OK && result_publish_can_be_retried(result))
  {
    AZ_IOT_LOG_WARNF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "could not send the result of '%s' (%s); nothing was sent, respond() again",
        RI(&invocation->slot).method_name,
        az_iot_result_to_string(result));
    return result;
  }
  if (result != AZ_IOT_OK)
  {
    AZ_IOT_LOG_ERRORF(
        AZ_IOT_LOG_COMPONENT_MQTTV5_DIRECT_METHOD,
        "could not send the result of '%s' (%s); the caller will time out",
        RI(&invocation->slot).method_name,
        az_iot_result_to_string(result));
  }
  RI(&invocation->slot).in_use = false;
  return result;
}
