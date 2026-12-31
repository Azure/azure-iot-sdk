// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* Wire-format tests for the mqttv5 direct method codec: MethodRequest and MethodResult of
 * package iothub.methods.v2.
 *
 * The expected bytes below are written out from the message definitions by hand -- field
 * number, wire type, then the value -- rather than captured from this codec's own output, so a
 * change in what it emits shows up as a failure instead of being ratified.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/iot/az_iot_result.h"
#include "azure/iot/mqttv5/az_iot_direct_method_client.h"

#include "internal/direct_method_codec.h"

/* ------------------------------------------------------------------------- */
/* MethodRequest (service -> device)                                         */
/* ------------------------------------------------------------------------- */

static void a_method_request_decodes_every_field(void** state)
{
  (void)state;
  /* MethodRequest { method_name = "reboot", payload = "{}", response_timeout_seconds = 300 }
   *   0x0A 0x06 "reboot"   f1, wire type 2
   *   0x12 0x02 "{}"       f2, wire type 2
   *   0x18 0xAC 0x02       f3, wire type 0, varint 300 */
  static const uint8_t wire[]
      = { 0x0A, 0x06, 'r', 'e', 'b', 'o', 'o', 't', 0x12, 0x02, '{', '}', 0x18, 0xAC, 0x02 };
  az_iot_dm_proto_method_request request;
  assert_int_equal(az_iot_dm_proto_decode_method_request(wire, sizeof(wire), &request), AZ_IOT_OK);
  assert_int_equal(request.method_name_len, 6);
  assert_memory_equal(request.method_name, "reboot", 6);
  assert_ptr_equal(request.method_name, (const char*)wire + 2);
  assert_int_equal(request.payload_len, 2);
  assert_ptr_equal(request.payload, wire + 10);
  assert_int_equal(request.response_timeout_seconds, 300);
}

static void a_method_request_timeout_outside_1_to_300_is_rejected(void** state)
{
  (void)state;
  az_iot_dm_proto_method_request request;
  /* Absent, 0 and 301 (varint 0xAD 0x02) are out of range. */
  static const uint8_t zero[] = { 0x18, 0x00 };
  static const uint8_t above[] = { 0x18, 0xAD, 0x02 };
  assert_int_equal(az_iot_dm_proto_decode_method_request(NULL, 0, &request), AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(zero, sizeof(zero), &request), AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(above, sizeof(above), &request), AZ_IOT_ERR_PROTOCOL);
  /* 1 and 300 (varint 0xAC 0x02) are the bounds. */
  static const uint8_t lowest[] = { 0x18, 0x01 };
  static const uint8_t highest[] = { 0x18, 0xAC, 0x02 };
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(lowest, sizeof(lowest), &request), AZ_IOT_OK);
  assert_int_equal(request.response_timeout_seconds, 1);
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(highest, sizeof(highest), &request), AZ_IOT_OK);
  assert_int_equal(request.response_timeout_seconds, 300);
}

static void a_method_request_skips_fields_it_does_not_know(void** state)
{
  (void)state;
  /* f9 varint 1, f10 length 1 "x", f11 fixed32, f12 fixed64, then f3 = 5. */
  static const uint8_t wire[] = { 0x48, 0x01, 0x52, 0x01, 'x',  0x5D, 0x01, 0x02, 0x03, 0x04, 0x61,
                                  0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x18, 0x05 };
  az_iot_dm_proto_method_request request;
  assert_int_equal(az_iot_dm_proto_decode_method_request(wire, sizeof(wire), &request), AZ_IOT_OK);
  assert_int_equal(request.response_timeout_seconds, 5);
  assert_int_equal(request.method_name_len, 0);
}

static void a_method_request_payload_past_128_kib_decodes_whole(void** state)
{
  (void)state;
  /* The codec enforces no size limit: rule application happens in the client. */
  size_t const payload_len = 128u * 1024u + 1u;
  uint8_t* wire = (uint8_t*)malloc(payload_len + 6u);
  assert_non_null(wire);
  wire[0] = 0x12;
  wire[1] = 0x81; /* 131073 = 0x20001: varint 0x81 0x80 0x08 */
  wire[2] = 0x80;
  wire[3] = 0x08;
  memset(wire + 4, 'p', payload_len);
  wire[payload_len + 4u] = 0x18; /* f3 = 5 */
  wire[payload_len + 5u] = 0x05;
  az_iot_dm_proto_method_request request;
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(wire, payload_len + 6u, &request), AZ_IOT_OK);
  assert_int_equal(request.payload_len, payload_len);
  assert_ptr_equal(request.payload, wire + 4);
  free(wire);
}

static void a_method_request_timeout_past_32_bits_does_not_wrap(void** state)
{
  (void)state;
  /* f3 = 2^32 + 5: varint 0x85 0x80 0x80 0x80 0x10. Truncated to 32 bits it would read as 5. */
  static const uint8_t wire[] = { 0x18, 0x85, 0x80, 0x80, 0x80, 0x10 };
  az_iot_dm_proto_method_request request;
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(wire, sizeof(wire), &request), AZ_IOT_ERR_PROTOCOL);
}

static void a_malformed_method_request_is_rejected(void** state)
{
  (void)state;
  az_iot_dm_proto_method_request request;
  /* Length past the end of the buffer. */
  static const uint8_t past_end[] = { 0x0A, 0x07, 'r', 'e', 'b', 'o', 'o', 't' };
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(past_end, sizeof(past_end), &request),
      AZ_IOT_ERR_PROTOCOL);
  /* Truncated varint. */
  static const uint8_t truncated[] = { 0x18, 0x80 };
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(truncated, sizeof(truncated), &request),
      AZ_IOT_ERR_PROTOCOL);
  /* Known fields on the wrong wire type: name as varint, payload as varint, timeout as bytes. */
  static const uint8_t name_varint[] = { 0x08, 0x01 };
  static const uint8_t payload_varint[] = { 0x10, 0x01 };
  static const uint8_t timeout_bytes[] = { 0x1A, 0x01, 0x05 };
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(name_varint, sizeof(name_varint), &request),
      AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(payload_varint, sizeof(payload_varint), &request),
      AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(timeout_bytes, sizeof(timeout_bytes), &request),
      AZ_IOT_ERR_PROTOCOL);
  /* Field number 0 and the group wire types are not valid proto3. */
  static const uint8_t field_zero[] = { 0x00, 0x01 };
  static const uint8_t group[] = { 0x4B };
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(field_zero, sizeof(field_zero), &request),
      AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(group, sizeof(group), &request), AZ_IOT_ERR_PROTOCOL);
}

static void decode_rejects_invalid_arguments(void** state)
{
  (void)state;
  static const uint8_t wire[] = { 0x18, 0x05 };
  az_iot_dm_proto_method_request request;
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(wire, sizeof(wire), NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_dm_proto_decode_method_request(NULL, 2, &request), AZ_IOT_ERR_INVALID_ARG);
}

/* ------------------------------------------------------------------------- */
/* MethodResult (device -> service)                                          */
/* ------------------------------------------------------------------------- */

static void an_executed_result_encodes_every_field(void** state)
{
  (void)state;
  /* MethodResult { outcome = EXECUTED, status = 200, payload = "ok" }
   *   0x08 0x01        f1 varint 1
   *   0x10 0xC8 0x01   f2 varint 200
   *   0x1A 0x02 "ok"   f3 bytes */
  static const uint8_t expected[] = { 0x08, 0x01, 0x10, 0xC8, 0x01, 0x1A, 0x02, 'o', 'k' };
  uint8_t buffer[32];
  size_t len = 0;
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer,
          sizeof(buffer),
          AZ_IOT_DM_PROTO_OUTCOME_EXECUTED,
          200,
          (const uint8_t*)"ok",
          2,
          &len),
      AZ_IOT_OK);
  assert_int_equal(len, sizeof(expected));
  assert_memory_equal(buffer, expected, sizeof(expected));
}

static void an_executed_result_omits_default_status_and_payload(void** state)
{
  (void)state;
  uint8_t buffer[8];
  size_t len = 0;
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer, sizeof(buffer), AZ_IOT_DM_PROTO_OUTCOME_EXECUTED, 0, NULL, 0, &len),
      AZ_IOT_OK);
  assert_int_equal(len, 2);
  assert_int_equal(buffer[0], 0x08);
  assert_int_equal(buffer[1], 0x01);
}

static void a_negative_status_is_sign_extended_and_fills_the_overhead(void** state)
{
  (void)state;
  /* int32 -1 is a 10-byte varint: 0xFF x9, 0x01. With the outcome and a payload length tag this
   * is the largest framing a result can take. */
  static const uint8_t expected[] = { 0x08, 0x01, 0x10, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                      0xFF, 0xFF, 0xFF, 0xFF, 0x01, 0x1A, 0x01, 'x' };
  uint8_t buffer[AZ_IOT_DM_PROTO_METHOD_RESULT_OVERHEAD + 1u];
  size_t len = 0;
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer,
          sizeof(buffer),
          AZ_IOT_DM_PROTO_OUTCOME_EXECUTED,
          -1,
          (const uint8_t*)"x",
          1,
          &len),
      AZ_IOT_OK);
  assert_int_equal(len, sizeof(expected));
  assert_memory_equal(buffer, expected, sizeof(expected));
}

static void the_overhead_covers_the_largest_payload_length(void** state)
{
  (void)state;
  /* A body at the largest result limit, with the longest status, fits in body + overhead. */
  size_t const body_len = AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_MAX_RESULT_BODY_SIZE_LIMIT;
  size_t const capacity = body_len + AZ_IOT_DM_PROTO_METHOD_RESULT_OVERHEAD;
  uint8_t* buffer = (uint8_t*)malloc(capacity);
  uint8_t* body = (uint8_t*)calloc(1, body_len);
  assert_non_null(buffer);
  assert_non_null(body);
  size_t len = 0;
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer, capacity, AZ_IOT_DM_PROTO_OUTCOME_EXECUTED, INT32_MIN, body, body_len, &len),
      AZ_IOT_OK);
  assert_true(len <= capacity);
  free(body);
  free(buffer);
}

static void rejections_encode_the_outcome_only(void** state)
{
  (void)state;
  static const struct
  {
    az_iot_dm_proto_outcome outcome;
    uint8_t value;
  } cases[] = {
    { AZ_IOT_DM_PROTO_OUTCOME_METHOD_NOT_FOUND, 0x02 },
    { AZ_IOT_DM_PROTO_OUTCOME_INSUFFICIENT_TIME, 0x03 },
    { AZ_IOT_DM_PROTO_OUTCOME_DEVICE_BUSY, 0x04 },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    uint8_t buffer[AZ_IOT_DM_PROTO_METHOD_RESULT_OUTCOME_ONLY_MAX];
    size_t len = 0;
    /* Status and payload belong to EXECUTED only, so they are not written. */
    assert_int_equal(
        az_iot_dm_proto_encode_method_result(
            buffer, sizeof(buffer), cases[i].outcome, 500, (const uint8_t*)"x", 1, &len),
        AZ_IOT_OK);
    assert_int_equal(len, 2);
    assert_int_equal(buffer[0], 0x08);
    assert_int_equal(buffer[1], cases[i].value);
  }
}

static void an_unspecified_outcome_is_an_empty_message(void** state)
{
  (void)state;
  uint8_t buffer[1];
  size_t len = 99;
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer, sizeof(buffer), AZ_IOT_DM_PROTO_OUTCOME_UNSPECIFIED, 0, NULL, 0, &len),
      AZ_IOT_OK);
  assert_int_equal(len, 0);
}

static void a_result_that_does_not_fit_is_refused(void** state)
{
  (void)state;
  uint8_t buffer[8];
  size_t len = 99;
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer,
          sizeof(buffer),
          AZ_IOT_DM_PROTO_OUTCOME_EXECUTED,
          200,
          (const uint8_t*)"payload",
          7,
          &len),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(len, 99);
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer, 1, AZ_IOT_DM_PROTO_OUTCOME_DEVICE_BUSY, 0, NULL, 0, &len),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

static void encode_rejects_invalid_arguments(void** state)
{
  (void)state;
  uint8_t buffer[8];
  size_t len = 0;
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          NULL, 8, AZ_IOT_DM_PROTO_OUTCOME_EXECUTED, 0, NULL, 0, &len),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer, sizeof(buffer), AZ_IOT_DM_PROTO_OUTCOME_EXECUTED, 0, NULL, 0, NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_dm_proto_encode_method_result(
          buffer, sizeof(buffer), AZ_IOT_DM_PROTO_OUTCOME_EXECUTED, 0, NULL, 1, &len),
      AZ_IOT_ERR_INVALID_ARG);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(a_method_request_decodes_every_field),
    cmocka_unit_test(a_method_request_timeout_outside_1_to_300_is_rejected),
    cmocka_unit_test(a_method_request_skips_fields_it_does_not_know),
    cmocka_unit_test(a_method_request_payload_past_128_kib_decodes_whole),
    cmocka_unit_test(a_method_request_timeout_past_32_bits_does_not_wrap),
    cmocka_unit_test(a_malformed_method_request_is_rejected),
    cmocka_unit_test(decode_rejects_invalid_arguments),
    cmocka_unit_test(an_executed_result_encodes_every_field),
    cmocka_unit_test(an_executed_result_omits_default_status_and_payload),
    cmocka_unit_test(a_negative_status_is_sign_extended_and_fills_the_overhead),
    cmocka_unit_test(the_overhead_covers_the_largest_payload_length),
    cmocka_unit_test(rejections_encode_the_outcome_only),
    cmocka_unit_test(an_unspecified_outcome_is_an_empty_message),
    cmocka_unit_test(a_result_that_does_not_fit_is_refused),
    cmocka_unit_test(encode_rejects_invalid_arguments),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
