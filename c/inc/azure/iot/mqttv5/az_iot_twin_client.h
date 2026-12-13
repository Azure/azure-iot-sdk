// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief MQTT v5 (MQTTv5 hub) twin client.
 *
 * Desired properties reach the handler as a
 * @ref AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT (full document) whenever the device
 * is behind, then as each in-order @ref AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH. The
 * service sends patches and version probes only when
 * `options.twin_push.push_desired` is set, and then also pushes the snapshot on
 * connect. Otherwise (the default), changes made while connected reach the
 * handler only on reconnect or after a GET. The client fetches a snapshot when
 * the birth-ack (without push_desired), a GET, a patch or a probe shows it
 * behind. It holds no twin content, only versions.
 *
 * GET and reported patches are requests: each completes exactly once, with the
 * service's answer, AZ_IOT_ERR_TIMEOUT, or AZ_IOT_ERR_NOT_CONNECTED, timed from
 * the call. A GET waits for a connection, and one unanswered when its session ends
 * is sent again on the next. A reported patch is sent at once or refused, and one
 * unanswered when its session ends fails with AZ_IOT_ERR_NOT_CONNECTED: it may
 * have been applied. az_iot_connection_client_do_work() times them out.
 *
 * With `options.twin_push.push_desired` or `push_reported` set, the birth asks
 * for a twin-push. Each birth announces the versions last delivered to the
 * desired and reported handlers (0 without a handler, or before the first
 * delivery; kept in memory only), and the service pushes only the requested
 * sections whose version differs. If those sections do not arrive within the
 * mqttv5 defensive timeout of hub CONNECTED (5 to 15 minutes, longer after
 * consecutive misses), the client
 * ends the session with a DISCONNECT and the connection reconnects (or faults
 * without a reconnection policy), since a session without it receives no
 * desired patches. az_iot_connection_client_do_work() checks it.
 */
#ifndef AZ_IOT_MQTTV5_TWIN_CLIENT_H
#define AZ_IOT_MQTTV5_TWIN_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "azure/iot/az_iot_connection_client.h"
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

  /** @brief The service's verdict on a reported patch. */
  typedef enum az_iot_mqttv5_twin_patch_status
  {
    AZ_IOT_MQTTV5_TWIN_PATCH_UNSPECIFIED = 0,
    AZ_IOT_MQTTV5_TWIN_PATCH_OK = 1,
    /** `if_match` was not the current version; another writer was first. */
    AZ_IOT_MQTTV5_TWIN_PATCH_VERSION_MISMATCH = 2,
    AZ_IOT_MQTTV5_TWIN_PATCH_PAYLOAD_INVALID = 3,
    AZ_IOT_MQTTV5_TWIN_PATCH_PAYLOAD_TOO_LARGE = 4,
    AZ_IOT_MQTTV5_TWIN_PATCH_INTERNAL_ERROR = 5
  } az_iot_mqttv5_twin_patch_status;

  /** @brief Outcome of a reported patch. */
  typedef struct az_iot_mqttv5_twin_patch_result
  {
    az_iot_mqttv5_twin_patch_status status;
    /** New reported version on OK; the unchanged current one otherwise. */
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
   * @param status   AZ_IOT_OK, AZ_IOT_ERR_TIMEOUT, AZ_IOT_ERR_NOT_CONNECTED, or
   *                 AZ_IOT_ERR_PROTOCOL for an unreadable response.
   * @param twin     The sections; NULL unless @p status is AZ_IOT_OK.
   * @param user_ctx Context given to the GET call.
   */
  typedef void (*az_iot_mqttv5_twin_get_callback)(
      az_iot_result status,
      const az_iot_mqttv5_twin_state* twin,
      void* user_ctx);

  /**
   * @brief Delivers a reported-patch outcome.
   *
   * @param status   As for az_iot_mqttv5_twin_get_callback. AZ_IOT_OK means the
   *                 service answered; @p result says whether it applied the patch.
   * @param result   The verdict; NULL unless @p status is AZ_IOT_OK.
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

  /**
   * @brief Delivers the reported section the service pushed on connect.
   *
   * Sent only when `options.twin_push.push_reported` is set and the version
   * last delivered to this handler (0 for none) differs from the service's.
   * @p section is valid only during the call.
   */
  typedef void (*az_iot_mqttv5_twin_reported_callback)(
      const az_iot_mqttv5_twin_section* section,
      void* user_ctx);

/** @brief Protobuf framing added around a reported patch. Size the encode buffer to the
 * largest patch plus this. */
#define AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD 24

/** @brief Size of a twin MQTT v5 Correlation Data value: a binary UUID. */
#define AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN 16u

/** @brief Default for az_iot_mqttv5_twin_client_set_request_timeout(). */
#define AZ_IOT_MQTTV5_TWIN_REQUEST_TIMEOUT_MS_DEFAULT 60000u

/** @brief Longest `ih/{device_id}/srv/twin` topic, with its terminator. */
#define AZ_IOT_MQTTV5_TWIN_TOPIC_MAX 192u

/** @brief Largest encoded GET body: three varint fields. */
#define AZ_IOT_MQTTV5_TWIN_GET_BODY_MAX 33u

  /** @brief A twin request held for its tracker entry. Internal; treat as opaque. */
  typedef struct az_iot_mqttv5_twin_request
  {
    int kind; /* internal enum; 0: none */
    uint8_t correlation_id[AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN];
    az_iot_mqttv5_twin_get_options get_options; /* GET */
    size_t patch_length; /* Reported patch: bytes framed in the encode buffer. */
    bool sent;
    union
    {
      az_iot_mqttv5_twin_get_callback get_cb;
      az_iot_mqttv5_twin_patch_ack_callback patch_cb;
    } cb;
    void* user_ctx;
  } az_iot_mqttv5_twin_request;

/**
 * @brief Workspace bytes for @p max_pending_requests, as a constant expression for static arrays.
 * Pass the default written out in place of 0. Equal to
 * az_iot_mqttv5_twin_client_get_workspace_size() for the same value. Holds one request more than
 * @p max_pending_requests: the client's own snapshot GET.
 */
#define AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(max_pending_requests)             \
  (15u                                                                             \
   + AZ_IOT_CONNECTION_CLIENT_WORKSPACE_ALIGN(                                     \
       ((size_t)(max_pending_requests) + 1u) * sizeof(az_iot_mqttv5_twin_request)) \
   + AZ_IOT_CONNECTION_CLIENT_WORKSPACE_ALIGN(                                     \
       ((size_t)(max_pending_requests) + 1u) * sizeof(az_iot_delivery_tracker_entry)))

/** @brief Workspace bytes for the default limits, as a constant expression for static arrays. */
#define AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE \
  AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS)

  /** @brief Options for az_iot_mqttv5_twin_client_init(). */
  typedef struct az_iot_mqttv5_twin_client_options
  {
    /** Request counts; 0 fields select the defaults. */
    az_iot_twin_client_limits limits;
    /** Required. The client's requests, owned by the client until deinit(), which wipes it. At
     * least az_iot_mqttv5_twin_client_get_workspace_size(&limits) bytes, any alignment. */
    uint8_t* workspace;
    size_t workspace_size; /**< Bytes in workspace. */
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
      az_iot_mqttv5_twin_reported_callback reported_handler;
      void* reported_handler_ctx;
      /* Length of "ih/{device_id}/dev/twin"; 0 until bound. */
      size_t inbound_topic_len;
      /* Highest desired version the service has reported. */
      uint64_t desired_properties_service_version;
      /* Version of the last desired delivery to the handler; 0 before the first. */
      uint64_t desired_properties_device_version;
      /* The handler's state predates the service's current lineage (the
       * birth-ack reported a lower version); only a snapshot may follow. */
      bool desired_snapshot_required;
      /* A patch or probe showed the device behind before hub CONNECTED. */
      bool desired_catch_up_pending;
      /* Desired versions the twin-pushes and desired-patches of the latest birth that had one
       * showed; zeros before (a birth nonce is a UUID v4, never all zeros). */
      struct
      {
        uint8_t birth_nonce[AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN];
        /* desired_properties_device_version before the first of them. */
        uint64_t version_held_before;
        /* The highest version they carried, delivered or not. */
        uint64_t highest_version;
        /* One of them was delivered as a snapshot. */
        bool snapshot_delivered;
      } desired_seen_on_birth;
      /* Birth nonce of the session whose birth-ack baseline was adopted. */
      uint8_t birth_nonce[AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN];
      bool birth_nonce_valid;
      /* Service's reported version; the default `if_match`. */
      uint64_t reported_properties_service_version;
      /* Version of the last reported section delivered to the handler; 0 before the first. */
      uint64_t reported_properties_device_version;
      az_span encode_buffer;
      uint32_t request_timeout_ms;
      /* Defensive wait for the twin-push the birth asks for. */
      struct
      {
        az_iot_deadline deadline; /* none while not waiting */
        /* Consecutive waits that expired; selects the next wait's attempt. */
        uint32_t missed_count;
        /* Birth nonce of the twin-pushes decoded, the sections they carried and those sections'
         * newest versions. */
        uint8_t received_birth_nonce[AZ_IOT_MQTTV5_TWIN_CORRELATION_ID_LEN];
        uint8_t received_sections;
        uint64_t received_desired_version;
        uint64_t received_reported_version;
      } twin_push_wait;
      /* The request each tracker entry holds (index = entry), in the workspace. Kind 0: none. */
      az_iot_mqttv5_twin_request* requests;
      size_t max_pending_requests;
      /* Requests and tracker entries: max_pending_requests plus the snapshot GET. */
      size_t tracked_message_count;
      uint8_t* workspace;
      size_t workspace_size;
      size_t submitting_entry; /* The entry being submitted, while submit_in_progress. */
      bool submit_in_progress;
      az_iot_result
          submit_failure; /* How the submitted request ended during submit; OK: it did not. */
      /* Where encode() builds the message the tracker sends next. */
      char outbound_topic[AZ_IOT_MQTTV5_TWIN_TOPIC_MAX];
      uint8_t get_body[AZ_IOT_MQTTV5_TWIN_GET_BODY_MAX];
      az_iot_mqtt_user_property outbound_type;
      az_iot_delivery_tracker tracker;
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
   * Receives on `ih/{device_id}/dev/twin`, which the presence subscription
   * already covers. @p conn need not be open.
   *
   * @p options is read during the call only; its workspace is used until deinit().
   *
   * @return AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH if @p conn is known to be
   *         MQTTv3, or an mqttv3 twin client is attached; AZ_IOT_ERR_INVALID_ARG when @p options
   *         is NULL, a limit is above its maximum or the workspace is NULL;
   *         AZ_IOT_ERR_NOT_ENOUGH_SPACE when the workspace is too small. Both workspace errors
   *         log the size needed.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_init(
      az_iot_mqttv5_twin_client* client,
      az_iot_connection_client* conn,
      const az_iot_mqttv5_twin_client_options* options);

  /** @brief Detach from the connection, wipe the workspace and zero @p client. */
  void az_iot_mqttv5_twin_client_deinit(az_iot_mqttv5_twin_client* client);

  /** @brief Returns GET options for both sections with no filters. */
  AZ_NODISCARD az_iot_mqttv5_twin_get_options az_iot_mqttv5_twin_get_options_default(void);

  /**
   * @brief Request both twin sections.
   *
   * Sent now, or once connected; sent again on the next session if its session ends
   * unanswered.
   *
   * @return AZ_IOT_ERR_NOT_SUPPORTED when limits.max_pending_requests requests are in flight;
   *         AZ_IOT_ERR_NOT_CONNECTED before the device id is known.
   *         AZ_IOT_ERR_BUSY from a twin callback run by another request call.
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
   * Sends the service's last known reported version as `if_match`, so a write
   * that raced another writer is refused with VERSION_MISMATCH. That version
   * is learned from the birth-ack, GET and patch responses, and pushes.
   *
   * @return AZ_IOT_ERR_NOT_ENOUGH_SPACE when no encode buffer is set or the
   *         framed patch does not fit, or the adapter cannot send it;
   *         AZ_IOT_ERR_NOT_CONNECTED when not connected; AZ_IOT_ERR_BUSY when the
   *         connection could not send it now. Nothing is sent on an error.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_patch_reported(
      az_iot_mqttv5_twin_client* twin,
      const uint8_t* patch,
      size_t patch_len,
      az_iot_mqttv5_twin_patch_ack_callback cb,
      void* user_ctx);

  /**
   * @brief As az_iot_mqttv5_twin_client_patch_reported(), with an explicit @p if_match.
   */
  AZ_NODISCARD az_iot_result az_iot_mqttv5_twin_client_patch_reported_if_match(
      az_iot_mqttv5_twin_client* twin,
      uint64_t if_match,
      const uint8_t* patch,
      size_t patch_len,
      az_iot_mqttv5_twin_patch_ack_callback cb,
      void* user_ctx);

  /**
   * @brief Set the desired-state handler.
   *
   * A handler set while connected is fetched a snapshot when the service's
   * desired version is above 0, so one set late or resumed after a pause starts
   * from current state; at version 0 the document is empty and nothing is sent.
   * NULL pauses delivery; nothing received while paused counts as delivered.
   */
  az_iot_result az_iot_mqttv5_twin_client_set_desired_handler(
      az_iot_mqttv5_twin_client* twin,
      az_iot_mqttv5_twin_desired_callback cb,
      void* user_ctx);

  /** @brief Set the handler for a pushed reported section. NULL drops it. A new or resumed
   *  handler holds nothing, so the next birth asks for the full section. */
  az_iot_result az_iot_mqttv5_twin_client_set_reported_handler(
      az_iot_mqttv5_twin_client* twin,
      az_iot_mqttv5_twin_reported_callback cb,
      void* user_ctx);

  /**
   * @brief Provide the buffer reported patches are framed in.
   *
   * Borrowed; must outlive the client. Size it to the largest patch plus
   * AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD. Free for reuse once the patch call returns.
   * AZ_SPAN_EMPTY removes it.
   *
   * @return AZ_IOT_ERR_INVALID_ARG for a negative size, or a non-empty span with a NULL pointer.
   * @return AZ_IOT_ERR_NOT_ENOUGH_SPACE when smaller than the framing alone.
   * @return AZ_IOT_ERR_BUSY from a twin callback run by another request call.
   */
  az_iot_result az_iot_mqttv5_twin_client_set_encode_buffer(
      az_iot_mqttv5_twin_client* twin,
      az_span buffer);

  /**
   * @brief How long a request made after this call waits for its response, from the call,
   *        before completing with AZ_IOT_ERR_TIMEOUT. 0 selects
   *        AZ_IOT_MQTTV5_TWIN_REQUEST_TIMEOUT_MS_DEFAULT.
   */
  az_iot_result az_iot_mqttv5_twin_client_set_request_timeout(
      az_iot_mqttv5_twin_client* twin,
      uint32_t timeout_ms);

  /**
   * @brief Expire requests past their timeout now. Optional:
   *        az_iot_connection_client_do_work() expires them on time.
   */
  az_iot_result az_iot_mqttv5_twin_client_do_work(az_iot_mqttv5_twin_client* twin);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_MQTTV5_TWIN_CLIENT_H */
