// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/**
 * @file
 * @brief `{deviceId}` expansion in topic names and filters.
 */
#ifndef AZ_IOT_INTERNAL_TOPIC_TEMPLATE_H
#define AZ_IOT_INTERNAL_TOPIC_TEMPLATE_H

#include <stdbool.h>
#include <stddef.h>

#include "azure/iot/az_iot_result.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief The variable az_iot_topic_template__expand() replaces with the device id. */
#define AZ_IOT_TOPIC_TEMPLATE_DEVICE_ID "{deviceId}"

  /**
   * @brief Write @p topic_template with each `{deviceId}` replaced by @p device_id.
   *
   * @param[out] out_len Length written, terminator excluded; may be NULL.
   * @return AZ_IOT_ERR_INVALID_ARG for a NULL argument, @p out_size 0 or above INT32_MAX, or a `{`
   *         or `}` outside `{deviceId}`; AZ_IOT_ERR_NOT_ENOUGH_SPACE when the result and its
   *         terminator do not fit @p out_size. @p out is empty on any error.
   */
  az_iot_result az_iot_topic_template__expand(
      const char* topic_template,
      const char* device_id,
      char* out,
      size_t out_size,
      size_t* out_len);

  /**
   * @brief Whether @p first and @p second expand to the same topic with @p device_id.
   *
   * Compares without writing the expansions; a `{` or `}` outside `{deviceId}` is compared as
   * written.
   */
  bool az_iot_topic_template__expansions_equal(
      const char* first,
      const char* second,
      const char* device_id);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IOT_INTERNAL_TOPIC_TEMPLATE_H */
