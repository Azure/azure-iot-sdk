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

const char* az_iot_topic_filter__skip_share(const char* topic_filter)
{
  static const char prefix[] = AZ_IOT_TOPIC_FILTER_SHARE_PREFIX;
  if (topic_filter == NULL || strncmp(topic_filter, prefix, sizeof(prefix) - 1) != 0)
  {
    return topic_filter;
  }
  const char* group = topic_filter + sizeof(prefix) - 1;
  size_t const group_len = strcspn(group, "/+#");
  if (group_len == 0 || group[group_len] != '/' || group[group_len + 1] == '\0')
  {
    return NULL;
  }
  return group + group_len + 1;
}

bool az_iot_topic_filter__matches(const char* topic_filter, const char* topic)
{
  const char* filter = az_iot_topic_filter__skip_share(topic_filter);
  if (filter == NULL || topic == NULL || ((*filter == '+' || *filter == '#') && *topic == '$'))
  {
    return false;
  }
  for (;;)
  {
    if (*filter == '#')
    {
      return true;
    }
    if (*filter == '+')
    {
      topic += strcspn(topic, "/");
      ++filter;
    }
    else
    {
      size_t const level_len = strcspn(filter, "/");
      if (strncmp(filter, topic, level_len) != 0
          || (topic[level_len] != '\0' && topic[level_len] != '/'))
      {
        return false;
      }
      filter += level_len;
      topic += level_len;
    }
    if (*filter == '\0')
    {
      return *topic == '\0';
    }
    if (*topic == '\0')
    {
      /* `a/#` also matches `a`. */
      return strcmp(filter, "/#") == 0;
    }
    ++filter;
    ++topic;
  }
}

/** @brief Reads a template's expansion one character at a time. */
typedef struct topic_template_reader
{
  const char* template_cursor;
  const char* device_id_cursor;
} topic_template_reader;

/** @brief The next character of the expansion, or '\0' at its end. */
static char read_expanded_character(topic_template_reader* reader, const char* device_id)
{
  static const char variable[] = AZ_IOT_TOPIC_TEMPLATE_DEVICE_ID;
  const size_t variable_len = sizeof(variable) - 1;
  while (reader->device_id_cursor == NULL || *reader->device_id_cursor == '\0')
  {
    reader->device_id_cursor = NULL;
    if (strncmp(reader->template_cursor, variable, variable_len) != 0)
    {
      if (*reader->template_cursor == '\0')
      {
        return '\0';
      }
      return *reader->template_cursor++;
    }
    reader->template_cursor += variable_len;
    reader->device_id_cursor = device_id;
  }
  return *reader->device_id_cursor++;
}

bool az_iot_topic_template__expansions_equal(
    const char* first,
    const char* second,
    const char* device_id)
{
  if (first == NULL || second == NULL || device_id == NULL)
  {
    return false;
  }
  topic_template_reader a = { first, NULL };
  topic_template_reader b = { second, NULL };
  char c = '\0';
  do
  {
    c = read_expanded_character(&a, device_id);
    if (c != read_expanded_character(&b, device_id))
    {
      return false;
    }
  } while (c != '\0');
  return true;
}
