// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */

/**
 * @file e2e_su_offer_script.c
 * @brief e2e_su_offer_script_run(): su-e2e-offer.ps1 through az_iot_e2e_process.
 */

#include "e2e_su_offer_script.h"

#include <stddef.h>
#include <stdio.h>
#include <time.h>

#include "support/e2e_process.h"

/* Set by tests/e2e/CMakeLists.txt. */
#ifndef AZ_IOT_E2E_SU_OFFER_SCRIPT
#error "Define AZ_IOT_E2E_SU_OFFER_SCRIPT, the path of tests/e2e/scripts/su-e2e-offer.ps1"
#endif

/** @brief Milliseconds each wait for the script's exit lasts, between two pumps. */
#define E2E_SU_OFFER_SCRIPT_TICK_MS 50
/** @brief Milliseconds the script gets to stop once its time is up. */
#define E2E_SU_OFFER_SCRIPT_STOP_GRACE_MS 5000

/** @brief Appends "-<name> <value>" to @p arguments at @p *count when @p value is not NULL. */
static void add_argument(const char** arguments, size_t* count, const char* name, const char* value)
{
  if (value != NULL)
  {
    arguments[(*count)++] = name;
    arguments[(*count)++] = value;
  }
}

bool e2e_su_offer_script_run(
    const char* action,
    const char* scenario,
    const char* registration_id,
    const char* offer_path,
    int timeout_s,
    e2e_su_offer_script_pump pump,
    void* context)
{
  /* Large: keep it out of the stack. One script runs at a time. */
  static az_iot_e2e_process script;
  const char* arguments[16] = {
    "pwsh", "-NoProfile", "-NonInteractive", "-File", AZ_IOT_E2E_SU_OFFER_SCRIPT,
  };
  size_t count = 5;
  add_argument(arguments, &count, "-Action", action);
  add_argument(arguments, &count, "-Scenario", scenario);
  add_argument(arguments, &count, "-RegistrationId", registration_id);
  add_argument(arguments, &count, "-OfferPath", offer_path);

  printf("[e2e] su-e2e-offer.ps1 -Action %s\n", action);
  if (!az_iot_e2e_process_start(&script, arguments, NULL, "[su-offer] "))
  {
    printf("[e2e] could not start pwsh\n");
    return false;
  }
  time_t const end = time(NULL) + timeout_s;
  int exit_code = -1;
  while (!az_iot_e2e_process_wait_for_exit(&script, E2E_SU_OFFER_SCRIPT_TICK_MS, &exit_code))
  {
    if (time(NULL) >= end)
    {
      (void)az_iot_e2e_process_stop(&script, E2E_SU_OFFER_SCRIPT_STOP_GRACE_MS);
      printf(
          "[e2e] su-e2e-offer.ps1 -Action %s ran past %d s and was stopped\n", action, timeout_s);
      return false;
    }
    if (pump != NULL)
    {
      pump(context);
    }
  }
  (void)az_iot_e2e_process_stop(&script, 0);
  printf("[e2e] su-e2e-offer.ps1 -Action %s exited with %d\n", action, exit_code);
  return exit_code == 0;
}
