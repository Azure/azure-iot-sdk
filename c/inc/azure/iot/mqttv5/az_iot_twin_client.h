// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief MQTT v5 (MQTTv5 hub) twin client, hub protocol 2.0.
 *
 * Application GETs share one GET on the wire; each completes once, with the
 * service's answer, AZ_IOT_ERR_TIMEOUT after its request timeout, or an error.
 * One reported patch is unacknowledged at a time; the client sends it with
 * `if_match` set to the last known reported version, sends it again (same
 * `if_match` and payload) after a timeout or a reconnect until the service
 * answers, and completes it once with the outcome. Unanswered requests are sent
 * again on the twin spec's escalating 5-15 min schedule.
 *
 * With az_iot_mqttv5_twin_client_options.desired_updates and a desired handler,
 * desired properties reach the handler as a @ref AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT
 * (full document) on each connection and whenever the device falls behind, then
 * as each in-order @ref AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH.
 */
#ifndef AZ_IOT_MQTTV5_TWIN_CLIENT_H
#define AZ_IOT_MQTTV5_TWIN_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_deadline.h"
#include "azure/iot/az_iot_delivery_tracker.h"
#include "azure/iot/az_iot_message.h"
#include "azure/iot/az_iot_result.h"

#ifdef __cplusplus
extern "C"
{
#endif

  /**
   * @brief One twin section and the service's version of it.
   *
   * `payload` is NULL when the service sent none: not requested, or the GET's
   * if-not-match matched. Valid only during the callback.
   */
  typedef struct az_iot_mqttv5_twin_section
  {
    /** Service version; 0 means none. */
    uint64_t version;
    /** Opaque section content, or NULL. */
    const uint8_t* payload;
    size_t payload_len;
  } az_iot_mqttv5_twin_section;

  /** @brief Both twin sections, as returned by a GET. */
  typedef struct az_iot_mqttv5_twin_state
  {
    az_iot_mqttv5_twin_section desired;
    az_iot_mqttv5_twin_section reported;
  } az_iot_mqttv5_twin_state;

  /**
   * @brief The service's verdict on a reported patch.
   *
   * The client handles the others itself and reports only OK, VERSION_MISMATCH,
   * PAYLOAD_INVALID and PAYLOAD_TOO_LARGE.
   */
  typedef enum az_iot_mqttv5_twin_patch_status
  {
    AZ_IOT_MQTTV5_TWIN_PATCH_UNSPECIFIED = 0,
    AZ_IOT_MQTTV5_TWIN_PATCH_OK = 1,
    /** The reported section changed in a way the patch does not explain (another writer, or
     * the device was re-created); not applied. Merge against a fresh GET and patch again. */
    AZ_IOT_MQTTV5_TWIN_PATCH_VERSION_MISMATCH = 2,
    AZ_IOT_MQTTV5_TWIN_PATCH_PAYLOAD_INVALID = 3,
    AZ_IOT_MQTTV5_TWIN_PATCH_PAYLOAD_TOO_LARGE = 4,
    /** Outcome unknown; the client sends the patch again. */
    AZ_IOT_MQTTV5_TWIN_PATCH_INTERNAL_ERROR = 5,
    /** Reserved; handled as INTERNAL_ERROR. */
    AZ_IOT_MQTTV5_TWIN_PATCH_THROTTLED = 6
  } az_iot_mqttv5_twin_patch_status;

  /** @brief Outcome of a reported patch. */
  typedef struct az_iot_mqttv5_twin_patch_result
  {
    az_iot_mqttv5_twin_patch_status status;
    /** New reported version on OK; the current one otherwise (0: unknown). */
    uint64_t version;
  } az_iot_mqttv5_twin_patch_result;

  /** @brief What a desired-handler delivery contains. */
  typedef enum az_iot_mqttv5_twin_desired_kind
  {
    /** Incremental change; merge it onto the previous delivery. */
    AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH = 0,
    /** Full desired document; replace local desired state with it. */
    AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT = 1
  } az_iot_mqttv5_twin_desired_kind;

  /** @brief Selects the sections a GET returns. */
  typedef enum az_iot_mqttv5_twin_sections
  {
    /** Both versions, no payload. */
    AZ_IOT_MQTTV5_TWIN_SECTIONS_UNSPECIFIED = 0,
    AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED = 1,
    AZ_IOT_MQTTV5_TWIN_SECTIONS_REPORTED = 2,
    AZ_IOT_MQTTV5_TWIN_SECTIONS_BOTH = 3
  } az_iot_mqttv5_twin_sections;

  /** @brief GET options. Initialize with az_iot_mqttv5_twin_get_options_default(). */
  typedef struct az_iot_mqttv5_twin_get_options
  {
    az_iot_mqttv5_twin_sections sections;
    /** Omit the desired payload if the service version equals this; 0 = no filter. */
    uint64_t if_not_match_desired;
    /** Omit the reported payload if the service version equals this; 0 = no filter. */
    uint64_t if_not_match_reported;
  } az_iot_mqttv5_twin_get_options;

  /**
   * @brief Delivers a GET result.
   *
   * @param status   AZ_IOT_OK; AZ_IOT_ERR_TIMEOUT after the request timeout;
   *                 AZ_IOT_ERR_PROTOCOL for an unreadable response;
   *                 AZ_IOT_ERR_NOT_CONNECTED when the device identity changed;
   *                 AZ_IOT_ERR_NOT_ENOUGH_SPACE when the GET cannot be sent.
   * @param twin     The sections asked for; a payload is NULL when not asked for or
   *                 its if-not-match matched. NULL unless @p status is AZ_IOT_OK.
   * @param user_ctx Context given to the GET call.
   */
  typedef void (*az_iot_mqttv5_twin_get_callback)(
      az_iot_result status,
      const az_iot_mqttv5_twin_state* twin,
      void* user_ctx);

  /**
   * @brief Delivers a reported-patch outcome.
   *
   * @param status   AZ_IOT_OK: the outcome is known, see @p result.
   *                 AZ_IOT_ERR_NOT_CONNECTED: the device identity changed; the patch
   *                 may have been applied.
   *                 AZ_IOT_ERR_NOT_ENOUGH_SPACE: the patch cannot be sent.
   * @param result   OK, VERSION_MISMATCH, PAYLOAD_INVALID or PAYLOAD_TOO_LARGE; NULL
   *                 unless @p status is AZ_IOT_OK.
   * @param user_ctx Context given to the patch call.
   */
  typedef void (*az_iot_mqttv5_twin_patch_ack_callback)(
      az_iot_result status,
      const az_iot_mqttv5_twin_patch_result* result,
      void* user_ctx);

  /**
   * @brief Delivers desired state.
   *
   * @param kind        Whether @p payload is a patch or the full document.
   * @param version     Desired version after applying this delivery.
   * @param payload     The content; valid only during the call.
   * @param payload_len Length of @p payload.
   * @param user_ctx    Context given to az_iot_mqttv5_twin_client_set_desired_handler().
   */
  typedef void (*az_iot_mqttv5_twin_desired_callback)(
      az_iot_mqttv5_twin_desired_kind kind,
      uint64_t version,
      const uint8_t* payload,
      size_t payload_len,
      void* user_ctx);

/** @brief Protobuf framing added around a reported patch. Size the encode buffer to the
 * largest patch plus this. */
#define AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD 24

/** @brief Size of a twin MQTT v5 Correlation Data value: a binary UUID. */
#define AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN 16u

/** @brief Largest reported patch payload (twin spec section 9.1: 32 KiB). */
#define AZ_IOT_MQTTV5_TWIN_REPORTED_PATCH_MAX 32768u

/** @brief Default for az_iot_mqttv5_twin_client_set_request_timeout(). */
#define AZ_IOT_MQTTV5_TWIN_REQUEST_TIMEOUT_MS_DEFAULT 60000u

/** @brief Longest `ih/{device_id}/dev/twin` or `ih/{device_id}/srv` topic, with its terminator. */
#define AZ_IOT_MQTTV5_TWIN_TOPIC_MAX 192u

/** @brief Largest encoded GET body: three varint fields. */
#define AZ_IOT_MQTTV5_TWIN_GET_BODY_MAX 33u

/** @brief Most desired patches the desired patch buffer holds (twin spec section 4.3). */
#define AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_MAX_PATCHES 8u

/** @brief Bytes the desired patch buffer uses per patch besides its payload. */
#define AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_RECORD_OVERHEAD 12u

/** @brief Desired patch buffer bytes for the most patches of up to @p largest_patch bytes each. */
#define AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_SIZE(largest_patch) \
  (AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_MAX_PATCHES              \
   * ((size_t)(largest_patch) + AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_RECORD_OVERHEAD))

  /** @brief An application GET waiting for its answer. Internal; treat as opaque. */
  typedef struct az_iot_mqttv5_twin_get_waiter
  {
    az_iot_mqttv5_twin_get_options options;
    az_iot_mqttv5_twin_get_callback callback;
    void* user_ctx;
    az_iot_deadline deadline; /* Ends it with AZ_IOT_ERR_TIMEOUT. */
    az_iot_result failure; /* Set: completes with this error on the next pass. */
    bool in_use;
    bool attached; /* The GET on the wire answers it. */
  } az_iot_mqttv5_twin_get_waiter;

  /** @brief One twin request on the wire and its resend schedule. Internal; treat as opaque. */
  typedef struct az_iot_mqttv5_twin_wire_request
  {
    uint8_t correlation_id[AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN];
    az_iot_deadline resend_deadline; /* Sent again when it passes. */
    uint32_t consecutive_timeouts; /* Since its last answer; sets the twin spec 4.6 attempt. */
    bool live; /* Holds its tracker entry: queued or sent, unanswered. */
  } az_iot_mqttv5_twin_wire_request;

/**
 * @brief Workspace bytes for @p max_pending_requests, as a constant expression for static arrays.
 * Pass the default written out in place of 0. Equal to
 * az_iot_mqttv5_twin_client_get_workspace_size() for the same value.
 */
#define AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(max_pending_requests) \
  (15u                                                                 \
   + AZ_IOT_CONNECTION_CLIENT_WORKSPACE_ALIGN(                         \
       (size_t)(max_pending_requests) * sizeof(az_iot_mqttv5_twin_get_waiter)))

/** @brief Workspace bytes for the default limits, as a constant expression for static arrays. */
#define AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE \
  AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS)

  /** @brief Options for az_iot_mqttv5_twin_client_init(). */
  typedef struct az_iot_mqttv5_twin_client_options
  {
    /** max_pending_requests counts application GETs (one reported patch is held besides); 0
     * fields select the defaults. */
    az_iot_twin_client_limits limits;
    /** Required. The client's pending GETs, owned by the client until deinit(), which wipes it. At
     * least az_iot_mqttv5_twin_client_get_workspace_size(&limits) bytes, any alignment. */
    uint8_t* workspace;
    size_t workspace_size; /**< Bytes in workspace. */
    /** Deliver desired properties to the desired handler (twin spec section 4.1); default
     * false: desired patches are ignored and nothing is fetched on connect. */
    bool desired_updates;
    /** Optional, borrowed until deinit(). Holds desired patches that arrive while the client
     * catches up, so it need not fetch again; see AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_SIZE.
     * Empty: each patch that arrives out of order is fetched again. */
    az_span desired_patch_buffer;
  } az_iot_mqttv5_twin_client_options;

  /**
   * @brief Returns options with the default limits (0 fields) and no workspace.
   *
   * Set workspace and workspace_size before az_iot_mqttv5_twin_client_init().
   *
   * @return The options.
   */
  AZ_NODISCARD az_iot_mqttv5_twin_client_options az_iot_mqttv5_twin_client_options_default(void);

  /** @brief MQTT v5 twin client. Caller-allocated; treat as opaque. */
  typedef struct az_iot_mqttv5_twin_client
  {
    struct
    {
      az_iot_connection_client* conn;
      az_iot_mqttv5_twin_desired_callback desired_handler;
      void* desired_handler_ctx;
      /* Counts handler changes, so a GET answer sees one made by its desired callback. */
      uint32_t desired_handler_generation;
      /* Length of "ih/{device_id}/dev/twin"; 0 until bound. */
      size_t inbound_topic_len;
      /* Version the handler has applied (D_local); 0 before the first delivery. */
      uint64_t desired_version;
      /* Highest desired version a probe or a dropped patch announced (P_max); 0: none. */
      uint64_t desired_highest_announced_version;
      /* Desired patches buffered while resyncing: [version][length][payload] records. */
      az_span desired_patch_buffer;
      size_t desired_patch_buffer_used;
      size_t desired_buffered_patch_count;
      /* az_iot_mqttv5_twin_client_options.desired_updates. */
      bool desired_updates;
      /* Catching up with a desired GET (twin spec 4.3 state `resyncing`); else idle. */
      bool desired_resyncing;
      /* Last known reported version (R_local); 0: unknown. */
      uint64_t reported_version;
      /* Counts changes of reported_version and new reported-version needs, so a GET
       * response that predates one is told apart. */
      uint32_t reported_generation;
      /* conn's identity change count this client has handled. */
      uint32_t identity_changes_seen;

      /* The GET on the wire: what it asks for and which needs it answers. */
      az_iot_mqttv5_twin_wire_request get;
      az_iot_mqttv5_twin_get_options get_options;
      uint32_t get_reported_generation;
      az_iot_deadline get_attach_deadline; /* New needs join it only before this. */
      bool get_answers_desired_need;
      bool get_answers_reported_need;

      /* The unacknowledged reported patch, framed in encode_buffer. */
      az_iot_mqttv5_twin_wire_request patch;
      az_iot_mqttv5_twin_patch_ack_callback patch_callback;
      void* patch_user_ctx;
      size_t patch_framed_length; /* Bytes of field 2 (payload) in encode_buffer. */
      uint64_t patch_if_match; /* 0: waits for a GET to learn it. */
      az_iot_result patch_completion_status;
      az_iot_mqttv5_twin_patch_result patch_completion_result;
      bool patch_active;
      bool patch_needs_reported_version; /* A GET answers before it is sent again. */
      bool patch_ever_sent;
      bool patch_immediate_resend_used;
      bool patch_completed; /* Its callback runs on the next pass. */
      bool patch_call_in_progress; /* Inside az_iot_mqttv5_twin_client_patch_reported(). */

      az_iot_mqttv5_twin_get_waiter* waiters; /* In the workspace. */
      size_t max_pending_requests;
      uint8_t* workspace;
      size_t workspace_size;
      az_span encode_buffer;
      uint32_t request_timeout_ms;
      bool processing; /* A pass is running; nested calls only change state. */
      bool work_pending; /* Another pass is needed. */
      /* Where encode() builds the message the tracker sends next. */
      char outbound_topic[AZ_IOT_MQTTV5_TWIN_TOPIC_MAX];
      uint8_t get_body[AZ_IOT_MQTTV5_TWIN_GET_BODY_MAX];
      az_iot_mqtt_user_property outbound_type;
      az_iot_delivery_tracker tracker;
      /* Entry 0: the GET; entry 1: the reported patch. */
      az_iot_delivery_tracker_entry tracker_entries[2];
    } _internal;
  } az_iot_mqttv5_twin_client;

  /**
   * @brief Workspace bytes az_iot_mqttv5_twin_client_init() needs for @p limits (0 fields:
   * defaults).
   *
   * @return The size, or 0 when @p limits is NULL or a value is above its maximum.
   */
  AZ_NODISCARD size_t
  az_iot_mqttv5_twin_client_get_workspace_size(const az_iot_twin_client_limits* limits);

  /**
   * @brief Initialize the client on @p conn.
   *
   * Receives on `ih/{device_id}/dev/twin`, which the connection's
   * `ih/{device_id}/dev/#` subscription covers. @p conn need not be open.
   *
   * @p options is read during the call only; its workspace and desired patch buffer are used
   * until deinit().
   *
   * @return AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH if @p conn is known to be
   *         MQTTv3, or an mqttv3 twin client is attached; AZ_IOT_ERR_INVALID_ARG when @p options
   *         is NULL, a limit is above its maximum, the workspace is NULL or the desired patch
   *         buffer is malformed;
   *         AZ_IOT_ERR_NOT_ENOUGH_SPACE when the workspace is too small. Both workspace errors
   *         log the size needed.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_init(
      az_iot_mqttv5_twin_client* client,
      az_iot_connection_client* conn,
      const az_iot_mqttv5_twin_client_options* options);

  /**
   * @brief Detach from the connection, wipe the workspace and zero @p client.
   *
   * Pending GETs and the reported patch are dropped without their callbacks.
   */
  void az_iot_mqttv5_twin_client_deinit(az_iot_mqttv5_twin_client* client);

  /** @brief Returns GET options for both sections with no filters. */
  AZ_NODISCARD az_iot_mqttv5_twin_get_options az_iot_mqttv5_twin_get_options_default(void);

  /**
   * @brief Request both twin sections.
   *
   * Sent now, or once connected. Concurrent GETs share one GET on the wire.
   *
   * @return AZ_IOT_ERR_NOT_SUPPORTED when limits.max_pending_requests GETs are waiting;
   *         AZ_IOT_ERR_NOT_CONNECTED before the device id is known;
   *         AZ_IOT_ERR_NOT_INITIALIZED when a callback run by the call deinitialized @p twin.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_get(
      az_iot_mqttv5_twin_client* twin,
      az_iot_mqttv5_twin_get_callback cb,
      void* user_ctx);

  /**
   * @brief Request selected sections, optionally skipping ones already held.
   *
   * @return AZ_IOT_ERR_INVALID_ARG for an unknown section selector.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_get_with_options(
      az_iot_mqttv5_twin_client* twin,
      const az_iot_mqttv5_twin_get_options* opts,
      az_iot_mqttv5_twin_get_callback cb,
      void* user_ctx);

  /**
   * @brief Merge @p patch into the reported section.
   *
   * One patch at a time. The client sends it with `if_match` set to the last known reported
   * version, first fetching that version when it has none. It sends the same patch again
   * after a timeout, a reconnect or a service error until the service answers; @p cb then
   * runs exactly once. Made while disconnected, it is sent once connected.
   * az_iot_mqttv5_twin_client_deinit() drops it without calling @p cb.
   *
   * @return AZ_IOT_ERR_INVALID_ARG for a NULL @p twin, a NULL @p patch with a length, or
   *         @p patch_len above AZ_IOT_MQTTV5_TWIN_REPORTED_PATCH_MAX;
   *         AZ_IOT_ERR_BUSY while an earlier patch is unacknowledged (possibly for long);
   *         AZ_IOT_ERR_NOT_ENOUGH_SPACE when no encode buffer is set, the framed patch does
   *         not fit it, or the patch cannot be sent;
   *         AZ_IOT_ERR_NOT_CONNECTED before the device id is known;
   *         AZ_IOT_ERR_NOT_INITIALIZED when a callback run by the call deinitialized @p twin.
   *         @p cb does not run on an error.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_patch_reported(
      az_iot_mqttv5_twin_client* twin,
      const uint8_t* patch,
      size_t patch_len,
      az_iot_mqttv5_twin_patch_ack_callback cb,
      void* user_ctx);

  /**
   * @brief Set the desired-state handler. Called only with
   *        az_iot_mqttv5_twin_client_options.desired_updates.
   *
   * A new handler holds nothing: it starts from a snapshot, fetched now when connected, else on
   * connect. NULL stops delivery and drops buffered patches.
   */
  az_iot_result az_iot_mqttv5_twin_client_set_desired_handler(
      az_iot_mqttv5_twin_client* twin,
      az_iot_mqttv5_twin_desired_callback cb,
      void* user_ctx);

  /**
   * @brief Provide the buffer reported patches are framed in.
   *
   * Borrowed; must outlive the client. Size it to the largest patch plus
   * AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD. Held while a patch is unacknowledged.
   * AZ_SPAN_EMPTY removes it.
   *
   * @return AZ_IOT_ERR_INVALID_ARG for a negative size, or a non-empty span with a NULL pointer.
   * @return AZ_IOT_ERR_NOT_ENOUGH_SPACE when smaller than the framing alone.
   * @return AZ_IOT_ERR_BUSY while a patch is unacknowledged.
   */
  az_iot_result az_iot_mqttv5_twin_client_set_encode_buffer(
      az_iot_mqttv5_twin_client* twin,
      az_span buffer);

  /**
   * @brief How long a GET made after this call waits for its answer, from the call, before
   *        completing with AZ_IOT_ERR_TIMEOUT. 0 selects
   *        AZ_IOT_MQTTV5_TWIN_REQUEST_TIMEOUT_MS_DEFAULT. Reported patches have no timeout.
   */
  az_iot_result az_iot_mqttv5_twin_client_set_request_timeout(
      az_iot_mqttv5_twin_client* twin,
      uint32_t timeout_ms);

  /**
   * @brief Complete GETs past their timeout and send what is due now. Optional:
   *        az_iot_connection_client_do_work() does it on time.
   */
  az_iot_result az_iot_mqttv5_twin_client_do_work(az_iot_mqttv5_twin_client* twin);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_MQTTV5_TWIN_CLIENT_H */
