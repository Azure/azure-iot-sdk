// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* A software update of the ESP32 sample (samples/software_update/esp32) in QEMU, against the
 * software updates service.
 *
 * E2E_ESP32_QEMU_COMMAND starts the firmware with its UART on stdout (eng/esp-idf-qemu.sh --run);
 * it runs an older version than E2E_ESP32_SU_UPDATE_VERSION, which the service offers it as an
 * image of the same sample (eng/esp-idf-qemu-su-e2e.sh). The test follows the firmware's log
 * through the download, the reboot into the new image and the final report. The service's own
 * record of the outcome is checked after it, by the pipeline (Test-SuE2EImageOffer). */
#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>

#include <cmocka.h>

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "support/e2e_process.h"

#define E2E_BOOT_TIMEOUT_S 120
#define E2E_INSTALL_TIMEOUT_S 900 /* DHCP, DPS, update check, download: TLS emulated */
#define E2E_REBOOT_TIMEOUT_S 120
#define E2E_CONNECT_TIMEOUT_S 600 /* DPS registration and the hub */
#define E2E_REPORT_TIMEOUT_S 600
#define E2E_LINE_TIMEOUT_S 10
#define E2E_STOP_GRACE_MS 5000

/** @brief Starts every line of the sample's update outcome (app_main.c, on_su_event()). */
#define E2E_COMPLETED "su_esp32: update workflow completed: "

static az_iot_e2e_process s_firmware;
static const char* s_update_version;
/** @brief A step failed: the later ones, which need it, are skipped. */
static bool s_broken;

/**
 * @brief Reads the firmware's output until it printed @p text, @p seconds pass, it exits, or it
 * printed @p unless (may be NULL).
 */
static bool wait_for_firmware(const char* text, const char* unless, int seconds)
{
  time_t const end = time(NULL) + seconds;
  for (;;)
  {
    // Reads what is there, without waiting.
    bool const exited = az_iot_e2e_process_wait_for_exit(&s_firmware, 0, NULL);
    if (az_iot_e2e_process_has_printed(&s_firmware, text))
    {
      return true;
    }
    if (unless != NULL && az_iot_e2e_process_has_printed(&s_firmware, unless))
    {
      fprintf(stderr, "[e2e] the firmware printed \"%s\" before \"%s\"\n", unless, text);
      return false;
    }
    if (exited || time(NULL) >= end)
    {
      fprintf(stderr, "[e2e] no \"%s\" within %d s, or the firmware exited\n", text, seconds);
      return false;
    }
    struct timespec const tick = { 0, 50 * 1000 * 1000 };
    (void)nanosleep(&tick, NULL);
  }
}

/** @brief Skips the test when an earlier step failed; otherwise marks it as failing until done. */
static void begin_step(void)
{
  if (s_broken)
  {
    skip();
  }
  s_broken = true;
}

/** @brief Stops the firmware. */
static int group_teardown(void** state)
{
  (void)state;
  (void)az_iot_e2e_process_stop(&s_firmware, E2E_STOP_GRACE_MS);
  return 0;
}

/** @brief Starts the firmware and waits for its start line, which must not be the update's. */
static int group_setup(void** state)
{
  (void)state;
  const char* command = getenv("E2E_ESP32_QEMU_COMMAND");
  s_update_version = getenv("E2E_ESP32_SU_UPDATE_VERSION");
  if (command == NULL || command[0] == '\0' || s_update_version == NULL
      || s_update_version[0] == '\0')
  {
    fprintf(stderr, "[e2e] set E2E_ESP32_QEMU_COMMAND and E2E_ESP32_SU_UPDATE_VERSION\n");
    return -1;
  }
  printf("[e2e] starting the firmware: %s\n", command);
  if (!az_iot_e2e_process_start_shell(&s_firmware, command, NULL, "[esp32] "))
  {
    fprintf(stderr, "[e2e] could not start the firmware: %s\n", strerror(errno));
    return -1;
  }
  char update[96];
  snprintf(update, sizeof(update), "(firmware version %s)", s_update_version);
  if (!wait_for_firmware(
          "Software updates ESP32 sample starting (firmware version ", NULL, E2E_BOOT_TIMEOUT_S)
      || az_iot_e2e_process_has_printed(&s_firmware, update))
  {
    fprintf(stderr, "[e2e] the firmware did not start, or already runs %s\n", s_update_version);
    (void)group_teardown(NULL);
    return -1;
  }
  return 0;
}

/** @brief The offered image is downloaded into the other OTA slot, and the firmware reboots. */
static void the_update_is_downloaded_and_the_firmware_reboots(void** state)
{
  (void)state;
  begin_step();
  assert_true(wait_for_firmware("ota: download complete", E2E_COMPLETED, E2E_INSTALL_TIMEOUT_S));
  assert_true(wait_for_firmware(
      "rebooting into the new firmware to apply the update", E2E_COMPLETED, E2E_REBOOT_TIMEOUT_S));
  s_broken = false;
}

/** @brief The bootloader starts the new image, which connects and cancels the rollback. */
static void the_new_firmware_boots_and_is_confirmed(void** state)
{
  (void)state;
  begin_step();
  char update[96];
  snprintf(update, sizeof(update), "(firmware version %s)", s_update_version);
  assert_true(wait_for_firmware(update, NULL, E2E_REBOOT_TIMEOUT_S));
  assert_true(wait_for_firmware(
      "ota: image confirmed valid; rollback cancelled",
      "could not connect; rebooting",
      E2E_CONNECT_TIMEOUT_S));
  s_broken = false;
}

/** @brief The workflow ends Succeeded and the service accepts the final report. */
static void the_update_is_reported_succeeded(void** state)
{
  (void)state;
  begin_step();
  assert_true(wait_for_firmware(E2E_COMPLETED, NULL, E2E_REPORT_TIMEOUT_S));
  // The rest of the line, which ends with the verdict.
  assert_true(
      wait_for_firmware(", final report accepted", ", final report rejected", E2E_LINE_TIMEOUT_S));
  assert_true(az_iot_e2e_process_has_printed(
      &s_firmware, E2E_COMPLETED "Succeeded, final report accepted"));
  s_broken = false;
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(the_update_is_downloaded_and_the_firmware_reboots),
    cmocka_unit_test(the_new_firmware_boots_and_is_confirmed),
    cmocka_unit_test(the_update_is_reported_succeeded),
  };
  return cmocka_run_group_tests_name("esp32_su_qemu", tests, group_setup, group_teardown);
}
