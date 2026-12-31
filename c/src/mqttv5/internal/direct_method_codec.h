// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief proto3 codec for the mqttv5 direct method messages (package iothub.methods.v2):
 *        MethodRequest (method-request:1) and MethodResult (method-result:1).
 *
 * Built on the shared proto3 reader and writer (core/internal/proto3.h). Allocation-free:
 * the decoder returns views into the caller's buffer, the encoder writes into one.
 * Unknown fields are skipped, so a later revision that adds a field still decodes.
 */
#ifndef AZ_IOT_MQTTV5_DIRECT_METHOD_CODEC_H
#define AZ_IOT_MQTTV5_DIRECT_METHOD_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include "azure/iot/az_iot_result.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief Largest MethodResult framing around its payload: outcome (tag + 1-byte varint),
 *         status (tag + 10-byte int32 varint) and payload (tag + 5-byte length varint). */
#define AZ_IOT_DM_PROTO_METHOD_RESULT_OVERHEAD 19u

/** @brief Largest MethodResult without status or payload: outcome tag + 1-byte varint. */
#define AZ_IOT_DM_PROTO_METHOD_RESULT_OUTCOME_ONLY_MAX 2u

  /** @brief MethodResult.outcome (iothub.methods.v2 Outcome). */
  typedef enum
  {
    AZ_IOT_DM_PROTO_OUTCOME_UNSPECIFIED = 0, /**< The request could not be parsed. */
    AZ_IOT_DM_PROTO_OUTCOME_EXECUTED = 1, /**< The handler ran; status and payload are set. */
    AZ_IOT_DM_PROTO_OUTCOME_METHOD_NOT_FOUND = 2, /**< No handler for method_name. */
    AZ_IOT_DM_PROTO_OUTCOME_INSUFFICIENT_TIME = 3, /**< Timeout below the handler minimum. */
    AZ_IOT_DM_PROTO_OUTCOME_DEVICE_BUSY = 4 /**< At the concurrency limit. */
  } az_iot_dm_proto_outcome;

  /** @brief A decoded MethodRequest. Spans point into the decoded buffer; method_name is not
   *         NUL-terminated. Absent fields decode to empty or 0 (proto3 defaults). */
  typedef struct az_iot_dm_proto_method_request
  {
    const char* method_name; /**< UTF-8 method name. */
    size_t method_name_len; /**< Bytes in method_name. */
    const uint8_t* payload; /**< Opaque request payload. */
    size_t payload_len; /**< Bytes in payload. */
    uint32_t response_timeout_seconds; /**< How long the service waits for the result. */
  } az_iot_dm_proto_method_request;

  /**
   * @brief Decode a MethodRequest.
   *
   * @retval AZ_IOT_OK Decoded.
   * @retval AZ_IOT_ERR_PROTOCOL Truncated or malformed, a known field on the wrong wire type, or
   *         response_timeout_seconds absent or outside
   *         AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MIN_SECONDS..AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS.
   * @retval AZ_IOT_ERR_INVALID_ARG @p out_request is NULL, or @p buffer is NULL with a length.
   */
  AZ_NODISCARD az_iot_result az_iot_dm_proto_decode_method_request(
      const uint8_t* buffer,
      size_t length,
      az_iot_dm_proto_method_request* out_request);

  /**
   * @brief Encode a MethodResult.
   *
   * @p status and @p payload are written only for AZ_IOT_DM_PROTO_OUTCOME_EXECUTED, and then only
   * when not their proto3 default (0, empty). A negative status takes ten varint bytes.
   *
   * @retval AZ_IOT_OK Encoded; @p out_length holds its length.
   * @retval AZ_IOT_ERR_NOT_ENOUGH_SPACE @p capacity is too small; needs at most
   *         @p payload_len + AZ_IOT_DM_PROTO_METHOD_RESULT_OVERHEAD bytes.
   * @retval AZ_IOT_ERR_INVALID_ARG A NULL @p buffer or @p out_length, or a NULL @p payload with a
   *         length.
   */
  AZ_NODISCARD az_iot_result az_iot_dm_proto_encode_method_result(
      uint8_t* buffer,
      size_t capacity,
      az_iot_dm_proto_outcome outcome,
      int32_t status,
      const uint8_t* payload,
      size_t payload_len,
      size_t* out_length);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_MQTTV5_DIRECT_METHOD_CODEC_H */
