// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief mqttv5 direct method client.
 *
 * One request and one result per invocation, both QoS 0, with no Message Expiry:
 *
 *   method-request:1  service -> device  "ih/{device_id}/dev/methods"  MethodRequest
 *   method-result:1   device -> service  "ih/{device_id}/srv"          MethodResult
 *
 * The message kind is the `type` user property, the request id is 16 bytes of MQTT v5
 * Correlation Data copied into the result, and both payloads are protobuf
 * (package iothub.methods.v2, Content Type application/protobuf).
 *
 * For each request the client answers at most once, in this order:
 *
 *   1. no handler registered for the name                    MethodResult{METHOD_NOT_FOUND}
 *   2. response timeout < method's minimum_execution_seconds  MethodResult{INSUFFICIENT_TIME}
 *   3. limits.max_concurrent_invocations held                MethodResult{DEVICE_BUSY}
 *   4. otherwise the handler runs once, and az_iot_mqttv5_direct_method_respond() sends
 *      MethodResult{EXECUTED, status, payload}.
 *
 * Nothing is resent and no completed request ids are kept: a lost request or result leaves the
 * caller to time out. No subscription of its own: delivery is covered by the connection's
 * "ih/{device_id}/dev/#".
 */
#ifndef AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_H
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_message.h"
#include "azure/iot/az_iot_result.h"

#ifdef __cplusplus
extern "C"
{
#endif

#if defined(AZ_IOT_MQTTV5_DM_TOPIC_MAX)
#error "AZ_IOT_MQTTV5_DM_TOPIC_MAX is fixed: see c/docs/client-configuration.md."
#endif

/** @brief Longest topic this client builds: "ih/" + device id + "/dev/methods". Fixed. */
#define AZ_IOT_MQTTV5_DM_TOPIC_MAX 192

#if defined(AZ_IOT_MQTTV5_DM_MAX_CONCURRENT) || defined(AZ_IOT_MQTTV5_DM_NOTICE_QUEUE_MAX) \
    || defined(AZ_IOT_MQTTV5_DM_MAX_METHODS) || defined(AZ_IOT_MQTTV5_DM_RESULT_BODY_MAX)
#error \
    "AZ_IOT_MQTTV5_DM_MAX_CONCURRENT, _NOTICE_QUEUE_MAX, _MAX_METHODS and _RESULT_BODY_MAX are removed: set az_iot_mqttv5_direct_method_client_limits"
#endif

/** @brief Bytes the protobuf framing adds around a result body: the outcome (tag + 1-byte varint),
 *         the status (tag + ten-byte varint) and the body (tag + five-byte length varint). */
#define AZ_IOT_MQTTV5_DM_RESULT_FRAME_OVERHEAD 19u

/** @brief Default az_iot_mqttv5_direct_method_client_limits::max_concurrent_invocations. */
#ifndef AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS 16
#endif

/** @brief Default az_iot_mqttv5_direct_method_client_limits::max_methods. */
#ifndef AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS 8
#endif

/** @brief Default az_iot_mqttv5_direct_method_client_limits::max_result_body_size. */
#ifndef AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE 512
#endif

/** @brief Largest az_iot_mqttv5_direct_method_client_limits::max_concurrent_invocations. */
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT 255
/** @brief Largest az_iot_mqttv5_direct_method_client_limits::max_methods. */
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_METHODS_LIMIT 1024
/** @brief Largest az_iot_mqttv5_direct_method_client_limits::max_result_body_size: the IoT Hub
 * direct method payload limit, 128 KiB. */
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT 131072

#if AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS < 1 \
    || AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS  \
        > AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT \
    || AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS < 1             \
    || AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS                 \
        > AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_METHODS_LIMIT                \
    || AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE < 1    \
    || AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE        \
        > AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT
#error "AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_*: each must be from 1 to its _LIMIT"
#endif

  /**
   * @brief How much the client holds. 0 fields select the defaults.
   *
   * Run-time values: the client struct does not depend on them. Everything they count lives in
   * az_iot_mqttv5_direct_method_client_options::workspace.
   */
  typedef struct az_iot_mqttv5_direct_method_client_limits
  {
    /** Invocations handed to a handler and not answered yet. A request past it is answered
     * DEVICE_BUSY without running a handler. Default
     * AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS (16), at most
     * AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_CONCURRENT_INVOCATIONS_LIMIT (255). */
    size_t max_concurrent_invocations;
    /** Method names one client can register. Default
     * AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS (8), at most
     * AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_METHODS_LIMIT (1024). */
    size_t max_methods;
    /** Bytes of a result body az_iot_mqttv5_direct_method_respond() sends; a larger one is refused
     * with AZ_IOT_ERR_NOT_ENOUGH_SPACE. The client keeps one buffer of this size plus
     * AZ_IOT_MQTTV5_DM_RESULT_FRAME_OVERHEAD, shared by every invocation. The connection's
     * mqtt_limits.send_buffer_size must also hold the whole PUBLISH. Default
     * AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE (512), at most
     * AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT (131072). */
    size_t max_result_body_size;
  } az_iot_mqttv5_direct_method_client_limits;

  /** @brief Options for az_iot_mqttv5_direct_method_client_init(). */
  typedef struct az_iot_mqttv5_direct_method_client_options
  {
    /** Counts and sizes; 0 fields select the defaults. */
    az_iot_mqttv5_direct_method_client_limits limits;
    /** Required. The client's invocations, methods and result buffer, owned by the client until
     * deinit(), which wipes it. At least
     * az_iot_mqttv5_direct_method_client_get_workspace_size(&limits) bytes, any alignment. */
    uint8_t* workspace;
    size_t workspace_size; /**< Bytes in workspace. */
  } az_iot_mqttv5_direct_method_client_options;

  /**
   * @brief Returns options with the default limits (0 fields) and no workspace.
   *
   * Set workspace and workspace_size before az_iot_mqttv5_direct_method_client_init().
   *
   * @return The options.
   */
  AZ_NODISCARD az_iot_mqttv5_direct_method_client_options
  az_iot_mqttv5_direct_method_client_options_default(void);

/** @brief Bytes of the request id: a binary UUID in MQTT v5 Correlation Data. */
#define AZ_IOT_MQTTV5_DM_REQUEST_ID_LEN 16u

/** @brief Shortest MethodRequest response_timeout_seconds the service sends. */
#define AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MIN_SECONDS 1u
/** @brief Longest MethodRequest response_timeout_seconds the service sends. */
#define AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS 300u

  /* What is received is never truncated into a buffer:
   *
   *   request id      16 bytes. Correlation data of any other length is dropped and logged.
   *   method name     never longer than AZ_IOT_DM_METHOD_NAME_MAX - 1 once registered, so a
   *                   longer one, an empty one or one with an embedded NUL is answered
   *                   METHOD_NOT_FOUND.
   *   payload         never copied: the handler receives a view into the received message.
   *   topics          built once at connect. A device id too long for AZ_IOT_MQTTV5_DM_TOPIC_MAX
   *                   fails the connect attempt with a log naming the fixed limit.
   *
   * A request whose payload is not a MethodRequest is answered with an empty MethodResult
   * (OUTCOME_UNSPECIFIED), which the service reports as an internal error. So is one whose
   * response_timeout_seconds is absent or outside AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MIN_SECONDS to
   * AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS, which the service never sends. A request with no
   * `type`, another `type`, or no 16-byte request id is dropped: it cannot be answered. */

  /** @brief Internal: one registered method, in the workspace. Opaque -- do NOT read _internal. */
  typedef struct az_iot_mqttv5_direct_method_registration
  {
    struct
    {
      bool in_use;
      char name[AZ_IOT_DM_METHOD_NAME_MAX];
      uint32_t minimum_execution_seconds;
      az_iot_direct_method_handler_callback handler;
      void* handler_ctx;
    } _internal;
  } az_iot_mqttv5_direct_method_registration;

  /** @brief Internal: one invocation, in the workspace. */
  typedef struct az_iot_mqttv5_direct_method_invocation
  {
    az_iot_direct_method_slot slot;
    /** Monotonic milliseconds at and after which no result is sent: receipt time plus the
     *  request's response_timeout_seconds. */
    uint64_t deadline_ms;
    /** seq of the last invocation reclaimed here at its deadline, so respond() on it still
     *  returns AZ_IOT_ERR_TIMEOUT. */
    uint32_t expired_request_seq;
  } az_iot_mqttv5_direct_method_invocation;

/**
 * @brief Workspace bytes for these limits, as a constant expression for static arrays. Pass the
 * values az_iot_mqttv5_direct_method_client_limits would hold, with the defaults written out in
 * place of 0. Equal to az_iot_mqttv5_direct_method_client_get_workspace_size() for the same values.
 */
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(                                    \
    max_concurrent_invocations, max_methods, max_result_body_size)                            \
  (15u                                                                                        \
   + AZ_IOT_CONNECTION_CLIENT_WORKSPACE_ALIGN(                                                \
       (size_t)(max_concurrent_invocations) * sizeof(az_iot_mqttv5_direct_method_invocation)) \
   + AZ_IOT_CONNECTION_CLIENT_WORKSPACE_ALIGN(                                                \
       (size_t)(max_methods) * sizeof(az_iot_mqttv5_direct_method_registration))              \
   + AZ_IOT_CONNECTION_CLIENT_WORKSPACE_ALIGN(                                                \
       (size_t)(max_result_body_size) + AZ_IOT_MQTTV5_DM_RESULT_FRAME_OVERHEAD))

/** @brief Workspace bytes for the default limits, as a constant expression for static arrays. */
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_WORKSPACE_SIZE            \
  AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(                         \
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS, \
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS,                \
      AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE)

  /** @brief mqttv5 direct method client. Opaque -- do NOT read _internal. */
  typedef struct az_iot_mqttv5_direct_method_client
  {
    struct
    {
      az_iot_connection_client* conn;
      /* limits.max_concurrent_invocations entries, in the workspace. */
      az_iot_mqttv5_direct_method_invocation* invocations;
      /* Bumped on every acquire and copied into the request handed out, so a
       * request naming a slot that has since been reused no longer matches. */
      uint32_t next_seq;
      /* Next invocations index to try. Allocation cycles rather than always taking
       * the lowest free slot, so a slot just reclaimed is the last one reused. */
      size_t next_slot;
      /* limits.max_methods entries, in the workspace. */
      az_iot_mqttv5_direct_method_registration* methods;
      /* limits.max_result_body_size + AZ_IOT_MQTTV5_DM_RESULT_FRAME_OVERHEAD bytes, in the
       * workspace: the result being published. The adapter reads it only during publish(). */
      uint8_t* result_buffer;
      /* Built by the connect-time bind callback, once the assigned device id is
       * authoritative. Empty before the first connect. */
      char inbound_topic[AZ_IOT_MQTTV5_DM_TOPIC_MAX];
      char outbound_topic[AZ_IOT_MQTTV5_DM_TOPIC_MAX];
      /* Resolved: no field is 0. */
      az_iot_mqttv5_direct_method_client_limits limits;
      uint8_t* workspace;
      size_t workspace_size;
    } _internal;
  } az_iot_mqttv5_direct_method_client;

  /**
   * @brief Workspace bytes az_iot_mqttv5_direct_method_client_init() needs for @p limits (0
   * fields: defaults).
   *
   * @return The size, or 0 when @p limits is NULL or a value is above its maximum.
   */
  AZ_NODISCARD size_t az_iot_mqttv5_direct_method_client_get_workspace_size(
      const az_iot_mqttv5_direct_method_client_limits* limits);

  /**
   * @brief Initialize the mqttv5 direct method client.
   *
   * The connection need not be open: this records that it must resolve to the
   * MQTT v5 profile, and the topics are built when it connects and the
   * assigned device id is known. A connection already known to be mqttv3 -- a
   * direct connection, or a DPS one past assignment -- is rejected here with
   * AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH; otherwise a conflict surfaces when
   * the connection resolves, which fails it before it reports CONNECTED. The
   * same error is returned when an mqttv3 client is already attached.
   *
   * Takes one feature client, one feature observer (identity changes) and one inbound handler of
   * the connection; no PUBACK slots, since every message is QoS 0.
   *
   * @p options is read during the call only; its workspace is used until deinit(). Returns
   * AZ_IOT_ERR_INVALID_ARG when @p options is NULL, a limit is above its maximum or the workspace
   * is NULL, and AZ_IOT_ERR_NOT_ENOUGH_SPACE when the workspace is too small; both workspace
   * errors log the size needed.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_direct_method_client_init(
      az_iot_mqttv5_direct_method_client* client,
      az_iot_connection_client* conn,
      const az_iot_mqttv5_direct_method_client_options* options);

  /** @brief Detaches the client and wipes its workspace. Unanswered invocations get no result. */
  void az_iot_mqttv5_direct_method_client_deinit(az_iot_mqttv5_direct_method_client* client);

  /**
   * @brief Register a method this device implements, and the handler that runs it.
   *
   * Nothing is registered by default: a request for any other name is answered
   * METHOD_NOT_FOUND and never reaches the application.
   *
   * **Name matching is an exact byte comparison** -- case-sensitive, with no
   * normalization. Register the name exactly as the service caller sends it.
   *
   * The handler is called from do_work(), at most once per request, with the request payload as a
   * view valid during the call. It answers with az_iot_mqttv5_direct_method_respond(), there or
   * later. It may call deinit() or unregister_method().
   *
   * @param minimum_execution_seconds Shortest response timeout this method can work with. A
   *        request whose response_timeout_seconds is below it is answered INSUFFICIENT_TIME
   *        without running the handler. 0 accepts any timeout; at most
   *        AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS, since no request waits longer.
   *
   * Registering the same name twice replaces the previous registration rather than consuming a
   * second entry. Safe to call before or after the connection is open; the registry is local.
   *
   * @return AZ_IOT_ERR_INVALID_ARG for a NULL @p handler, or a NULL, empty or
   *         over-long name, or @p minimum_execution_seconds above
   *         AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS; AZ_IOT_ERR_NOT_ENOUGH_SPACE when
   *         limits.max_methods names are already registered.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_direct_method_client_register_method(
      az_iot_mqttv5_direct_method_client* client,
      const char* method_name,
      uint32_t minimum_execution_seconds,
      az_iot_direct_method_handler_callback handler,
      void* user_ctx);

  /**
   * @brief Withdraw a method, so requests for it are answered METHOD_NOT_FOUND again.
   *
   * Invocations already handed to its handler are left alone and can still be answered.
   *
   * Not AZ_NODISCARD: withdrawing something that was never registered is not an
   * error worth forcing every caller to check.
   *
   * @return AZ_IOT_ERR_NOT_FOUND when the name was not registered.
   */
  az_iot_result az_iot_mqttv5_direct_method_client_unregister_method(
      az_iot_mqttv5_direct_method_client* client,
      const char* method_name);

  /**
   * @brief Answer an invocation: publish MethodResult{EXECUTED, @p status_code, @p payload}.
   *
   * Not AZ_NODISCARD: best-effort response send, commonly fire-and-forget.
   *
   * **Deadline.** The service waits response_timeout_seconds from when it published the request.
   * The client stops at the request's receipt time plus that timeout: a call at or past it
   * publishes nothing, ends the invocation and returns AZ_IOT_ERR_TIMEOUT.
   *
   * The result is published once, at QoS 0, while the call runs; nothing is held or resent. A
   * result lost on the way leaves the caller to time out.
   *
   * The request stays live -- call again -- when nothing was sent: invalid arguments, a body
   * over limits.max_result_body_size or the adapter's send buffer (AZ_IOT_ERR_NOT_ENOUGH_SPACE),
   * or a connection that is not CONNECTED or busy (AZ_IOT_ERR_NOT_CONNECTED, AZ_IOT_ERR_BUSY).
   * Every other outcome ends it.
   *
   * @p request names a slot rather than pointing at one, so a slot that has
   * since been reclaimed and handed to another invocation no longer matches and
   * the late answer is refused instead of being published under that other
   * call's correlation id.
   *
   * @return AZ_IOT_OK once handed to the adapter;
   *         AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH if @p request came from an
   *         mqttv3 client; AZ_IOT_ERR_INVALID_ARG if it was already answered, if
   *         its slot was reclaimed and reused, or if it never came from this
   *         client; AZ_IOT_ERR_TIMEOUT at or past the deadline, also when its slot
   *         was already reclaimed there; AZ_IOT_ERR_NOT_ENOUGH_SPACE,
   *         AZ_IOT_ERR_NOT_CONNECTED or AZ_IOT_ERR_BUSY with the request still live;
   *         otherwise the adapter's error.
   */
  az_iot_result az_iot_mqttv5_direct_method_respond(
      az_iot_mqttv5_direct_method_client* client,
      az_iot_direct_method_request request,
      int status_code,
      const uint8_t* payload,
      size_t payload_len);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_H */
