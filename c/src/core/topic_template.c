// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "internal/span_writer.h"
#include "internal/topic_template.h"

/**
 * @brief Append the literal @p length bytes at @p literal.
 *
 * @return false, appending nothing, when they cannot fit @p out_size (at most INT32_MAX), which
 *         also keeps @p length within the int32_t az_span_create() takes.
 */
static bool append_literal(
    az_iot_span_writer* writer,
    const char* literal,
    size_t length,
    size_t out_size)
{
  if (length >= out_size)
  {
    return false;
  }
  az_iot_span_writer_append_span(
      writer, az_span_create((uint8_t*)(uintptr_t)literal, (int32_t)length));
  return true;
}

az_iot_result az_iot_topic_template__expand(
    const char* topic_template,
    const char* device_id,
    char* out,
    size_t out_size,
    size_t* out_len)
{
  if (out == NULL || out_size == 0 || out_size > INT32_MAX)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }
  out[0] = '\0';
  if (topic_template == NULL || device_id == NULL)
  {
    return AZ_IOT_ERR_INVALID_ARG;
  }

  static const char variable[] = AZ_IOT_TOPIC_TEMPLATE_DEVICE_ID;
  const size_t variable_len = sizeof(variable) - 1;

  az_iot_span_writer writer;
  az_iot_span_writer_init(&writer, az_span_create((uint8_t*)out, (int32_t)out_size));
  const char* literal = topic_template;
  const char* cursor = topic_template;
  while (*cursor != '\0')
  {
    if (*cursor == '{' && strncmp(cursor, variable, variable_len) == 0)
    {
      if (!append_literal(&writer, literal, (size_t)(cursor - literal), out_size))
      {
        out[0] = '\0';
        return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
      }
      az_iot_span_writer_append_str(&writer, device_id);
      cursor += variable_len;
      literal = cursor;
    }
    else if (*cursor == '{' || *cursor == '}')
    {
      out[0] = '\0';
      return AZ_IOT_ERR_INVALID_ARG;
    }
    else
    {
      ++cursor;
    }
  }
  if (!append_literal(&writer, literal, (size_t)(cursor - literal), out_size))
  {
    out[0] = '\0';
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }
  return az_iot_span_writer_end_str(&writer, out_len);
}
