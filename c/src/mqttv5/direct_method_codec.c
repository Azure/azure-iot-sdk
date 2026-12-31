// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief MethodRequest decoder and MethodResult encoder (iothub.methods.v2) on the shared proto3
 *        helpers.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "azure/iot/mqttv5/az_iot_direct_method_client.h"

#include "internal/direct_method_codec.h"
#include "internal/proto3.h"

/* MethodRequest field numbers. */
#define METHOD_REQUEST_FIELD_METHOD_NAME 1u
#define METHOD_REQUEST_FIELD_PAYLOAD 2u
#define METHOD_REQUEST_FIELD_RESPONSE_TIMEOUT 3u

/* MethodResult field numbers. */
#define METHOD_RESULT_FIELD_OUTCOME 1u
#define METHOD_RESULT_FIELD_STATUS 2u
#define METHOD_RESULT_FIELD_PAYLOAD 3u

AZ_NODISCARD az_iot_result az_iot_dm_proto_decode_method_request(
    const uint8_t* buffer,
    size_t length,
    az_iot_dm_proto_method_request* out_request)
{
  if (out_request == NULL || (buffer == NULL && length > 0u))
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  az_iot_dm_proto_method_request request = { 0 };
  size_t pos = 0;
  while (pos < length)
  {
    uint32_t field = 0;
    uint8_t wire = 0;
    if (!az_iot_proto3_read_tag(buffer, length, &pos, &field, &wire))
    {
      return AZ_IOT_ERR_PROTOCOL;
    }
    bool ok;
    if (field == METHOD_REQUEST_FIELD_METHOD_NAME && wire == AZ_IOT_PROTO3_WIRE_LEN)
    {
      const uint8_t* name = NULL;
      ok = az_iot_proto3_read_bytes(buffer, length, &pos, &name, &request.method_name_len);
      request.method_name = (const char*)name;
    }
    else if (field == METHOD_REQUEST_FIELD_PAYLOAD && wire == AZ_IOT_PROTO3_WIRE_LEN)
    {
      ok = az_iot_proto3_read_bytes(buffer, length, &pos, &request.payload, &request.payload_len);
    }
    else if (field == METHOD_REQUEST_FIELD_RESPONSE_TIMEOUT && wire == AZ_IOT_PROTO3_WIRE_VARINT)
    {
      uint64_t value = 0;
      ok = az_iot_proto3_read_varint(buffer, length, &pos, &value) && value <= UINT32_MAX;
      request.response_timeout_seconds = (uint32_t)value;
    }
    else if (
        field == METHOD_REQUEST_FIELD_METHOD_NAME || field == METHOD_REQUEST_FIELD_PAYLOAD
        || field == METHOD_REQUEST_FIELD_RESPONSE_TIMEOUT)
    {
      ok = false; /* a known field on the wrong wire type */
    }
    else
    {
      ok = az_iot_proto3_skip_field(buffer, length, &pos, wire);
    }
    if (!ok)
    {
      return AZ_IOT_ERR_PROTOCOL;
    }
  }
  /* Absent (0) is out of range too: the service always sets it. */
  if (request.response_timeout_seconds < AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MIN_SECONDS
      || request.response_timeout_seconds > AZ_IOT_MQTTV5_DM_RESPONSE_TIMEOUT_MAX_SECONDS)
  {
    return AZ_IOT_ERR_PROTOCOL;
  }
  *out_request = request;
  return AZ_IOT_OK;
}

AZ_NODISCARD az_iot_result az_iot_dm_proto_encode_method_result(
    uint8_t* buffer,
    size_t capacity,
    az_iot_dm_proto_outcome outcome,
    int32_t status,
    const uint8_t* payload,
    size_t payload_len,
    size_t* out_length)
{
  if (buffer == NULL || out_length == NULL || (payload == NULL && payload_len > 0u))
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  size_t pos = 0;
  bool ok = true;
  if (outcome != AZ_IOT_DM_PROTO_OUTCOME_UNSPECIFIED)
  {
    ok = az_iot_proto3_write_varint_field(
        buffer, capacity, &pos, METHOD_RESULT_FIELD_OUTCOME, (uint64_t)outcome);
  }
  if (ok && outcome == AZ_IOT_DM_PROTO_OUTCOME_EXECUTED && status != 0)
  {
    /* proto3 int32: a negative value is sign-extended to 64 bits. */
    ok = az_iot_proto3_write_varint_field(
        buffer, capacity, &pos, METHOD_RESULT_FIELD_STATUS, (uint64_t)(int64_t)status);
  }
  if (ok && outcome == AZ_IOT_DM_PROTO_OUTCOME_EXECUTED && payload_len > 0u)
  {
    ok = az_iot_proto3_write_bytes_field(
        buffer, capacity, &pos, METHOD_RESULT_FIELD_PAYLOAD, payload, payload_len);
  }
  if (!ok)
  {
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }
  *out_length = pos;
  return AZ_IOT_OK;
}
