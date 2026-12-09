// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* software_update/esp32 - real Azure software updates over-the-air firmware update on an
 * ESP32-WROOM, end to end:
 *
 *   Network -> DPS provisioning (X.509, az_mqtt) -> software update check ->
 *   manifest JWS verification (mbedTLS) -> HTTPS download straight into the
 *   inactive OTA partition -> per-file SHA-256 check -> set boot partition ->
 *   reboot -> resume the workflow in the new image -> report the new version.
 *
 * Unlike the desktop "software_update/pc" samples, nothing here is simulated: the
 * payload is a genuine ESP32 app image and install_fn flashes it with the native
 * OTA stack.
 *
 * Route: a device that has never connected to its hub has no device record, so
 * it asks on the onboarding route; once it has (recorded in NVS), it asks on
 * the regular route. After connecting it checks every SU_POLL_INTERVAL_S.
 *
 * Configure the network (Wi-Fi, or Ethernet in QEMU: sdkconfig.qemu) and DPS via
 * `idf.py menuconfig` (see Kconfig.projbuild). The
 * device certificate and key come from the esp_secure_cert partition; on chips
 * with the Digital Signature peripheral the key never leaves it. An optional
 * server CA is compiled in from main/certs/trusted_ca.pem (EMBED_TXTFILES).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "azure/iot/az_iot.h"
#include "azure/iot/az_iot_su.h"
#include "azure/iot/adapters/az_iot_adapter_az_mqtt.h"

#include "su_version.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "protocol_examples_common.h"
#include "az_iot_certificate_provider_esp_secure_cert.h"
#include "az_iot_crypto_mbedtls.h"
#include "az_iot_su_esp32_ota.h"
#ifdef CONFIG_SU_TRUST_TEST_ROOT_KEYS
#include "e2e_su_test_roots.h"
#endif

static const char* TAG = "su_esp32";

/** @brief MQTT message store: one full-size message with az_mqtt's 18-byte per-message overhead,
 * kept for the resumed hub session. */
#define MQTT_MESSAGE_STORE_SIZE (CONFIG_AZ_IOT_AZ_MQTT_SEND_BUFFER_SIZE + 32u)
/** @brief Copies a connect makes: host, client ID, user name, device certificate and key PEM. */
#define MQTT_CONNECT_STRINGS_SIZE 8192u
/** @brief Bound of az_mqtt's TLS state with mbedTLS (about 4.5 KB). */
#define MQTT_TLS_STATE_SIZE 8192u

/* Server CA compiled into the firmware (see main/CMakeLists.txt EMBED_TXTFILES).
 * Text embedding NUL-terminates it, so the *_start symbol is a C string. */
extern const char trusted_ca_pem_start[] asm("_binary_trusted_ca_pem_start");

/* ------------------------------------------------------------------------- */
/* connection-state logging                                                  */
/* ------------------------------------------------------------------------- */

static az_iot_connection_state g_conn_state = AZ_IOT_CONN_STATE_IDLE;
static int g_provisioning_faulted;

static void on_conn_state(const az_iot_connection_state_event* event, void* ctx)
{
  /* A rejected assignment or a failed registration faults the provisioning
   * lifecycle and leaves the hub IDLE, so the wait below must watch for it. */
  if (event->scope == AZ_IOT_CONN_SCOPE_DPS)
  {
    if (event->state == AZ_IOT_CONN_STATE_FAULTED)
    {
      g_provisioning_faulted = 1;
    }
    return;
  }

  /* Hub lifecycle only: the provisioning session reports on its own scope,
   * and storing its state here would overwrite the hub state this code acts
   * on. */
  if (event->scope != AZ_IOT_CONN_SCOPE_HUB)
  {
    return;
  }

  az_iot_connection_state st = event->state;
  az_iot_result reason = event->reason;
  (void)ctx;
  if (st != g_conn_state)
  {
    ESP_LOGI(
        TAG,
        "connection: %s -> %s (reason=0x%08x)",
        az_iot_connection_state_to_string(g_conn_state),
        az_iot_connection_state_to_string(st),
        (unsigned)reason);
  }
  g_conn_state = st;
}

static const char* su_state_name(az_iot_su_state s)
{
  switch (s)
  {
    case AZ_IOT_SU_STATE_IDLE:
      return "Idle";
    case AZ_IOT_SU_STATE_MANIFEST_RECEIVED:
      return "ManifestReceived";
    case AZ_IOT_SU_STATE_VERIFYING_MANIFEST:
      return "VerifyingManifest";
    case AZ_IOT_SU_STATE_DOWNLOAD_STARTED:
      return "DownloadStarted";
    case AZ_IOT_SU_STATE_DOWNLOAD_COMPLETE:
      return "DownloadComplete";
    case AZ_IOT_SU_STATE_BACKUP_STARTED:
      return "BackupStarted";
    case AZ_IOT_SU_STATE_BACKUP_COMPLETE:
      return "BackupComplete";
    case AZ_IOT_SU_STATE_INSTALL_STARTED:
      return "InstallStarted";
    case AZ_IOT_SU_STATE_INSTALL_COMPLETE:
      return "InstallComplete";
    case AZ_IOT_SU_STATE_APPLY_STARTED:
      return "ApplyStarted";
    case AZ_IOT_SU_STATE_RESTORE_STARTED:
      return "RestoreStarted";
    case AZ_IOT_SU_STATE_FAILED:
      return "Failed";
    case AZ_IOT_SU_STATE_DELEGATED:
      return "Delegated";
    default:
      return "?";
  }
}

/** @brief Name of a workflow outcome, for the log. */
static const char* su_outcome_name(az_iot_su_outcome o)
{
  switch (o)
  {
    case AZ_IOT_SU_OUTCOME_IN_PROGRESS:
      return "InProgress";
    case AZ_IOT_SU_OUTCOME_SUCCEEDED:
      return "Succeeded";
    case AZ_IOT_SU_OUTCOME_FAILED:
      return "Failed";
    case AZ_IOT_SU_OUTCOME_CANCELED:
      return "Canceled";
    case AZ_IOT_SU_OUTCOME_SKIPPED:
      return "Skipped";
    default:
      return "?";
  }
}

/* ------------------------------------------------------------------------- */
/* update-check route                                                        */
/* ------------------------------------------------------------------------- */

/* Separate from the adapter's "su_sample" namespace, which holds the resume blob. */
#define APP_NVS_NAMESPACE "su_app"
#define APP_NVS_REGISTERED_KEY "registered"

/**
 * @brief Whether this device has connected to its hub before, so has a device
 * record and must use the regular route.
 */
static bool app_is_registered(void)
{
  nvs_handle_t h;
  uint8_t v = 0;
  if (nvs_open(APP_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK)
  {
    (void)nvs_get_u8(h, APP_NVS_REGISTERED_KEY, &v);
    nvs_close(h);
  }
  return v != 0;
}

/** @brief Record that the device has a device record. Logged on failure only. */
static void app_set_registered(void)
{
  nvs_handle_t h;
  if (nvs_open(APP_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK)
  {
    ESP_LOGW(TAG, "could not record registration; the next boot asks on the onboarding route");
    return;
  }
  if (nvs_set_u8(h, APP_NVS_REGISTERED_KEY, 1) != ESP_OK || nvs_commit(h) != ESP_OK)
  {
    ESP_LOGW(TAG, "could not record registration; the next boot asks on the onboarding route");
  }
  nvs_close(h);
}

/**
 * @brief Ask for an update check on the route this device qualifies for.
 *
 * @param su Software updates client.
 * @param registered Whether the device has a device record (regular route).
 * @param timeout_ms Request timeout.
 * @return The request call's result.
 */
static az_iot_result app_request_check(az_iot_su_client* su, bool registered, uint32_t timeout_ms)
{
  ESP_LOGI(TAG, "checking for updates on the %s route", registered ? "regular" : "onboarding");
  return registered ? az_iot_su_client_request_update(su, timeout_ms)
                    : az_iot_su_client_request_onboarding_update(su, timeout_ms);
}

/* Service-requested delay before the next check, set by on_su_event. */
static uint32_t g_retry_after_ms;
/* persist_workflow_state_fn is failing: the checkpoint a reboot needs is not stored. */
static bool g_persist_failing;

/** @brief Logs abandoned operations (the poll loop asks again later) and tracks persist failures.
 */
static void on_su_event(const az_iot_su_event* event, void* ctx)
{
  (void)ctx;
  if (event->kind == AZ_IOT_SU_EVENT_OPERATION_ABANDONED)
  {
    ESP_LOGW(
        TAG,
        "operation %d abandoned: reason=0x%08x code=%d message=\"%s\" trackingId=\"%s\"",
        (int)event->operation,
        (unsigned)event->reason,
        (int)event->service_error.code,
        event->service_error.message,
        event->service_error.tracking_id);
    if (event->operation != AZ_IOT_SU_OP_REPORT_STATUS)
    {
      g_retry_after_ms = event->service_error.retry_after_ms;
    }
  }
  else if (event->kind == AZ_IOT_SU_EVENT_PERSIST_FAILED)
  {
    ESP_LOGE(TAG, "NVS write failing; update reboot deferred");
    g_persist_failing = true;
  }
  else if (event->kind == AZ_IOT_SU_EVENT_PERSIST_RECOVERED)
  {
    g_persist_failing = false;
  }
  else if (event->kind == AZ_IOT_SU_EVENT_UPDATE_REFUSED)
  {
    ESP_LOGE(TAG, "update refused: reason=0x%08x", (unsigned)event->reason);
  }
  else if (event->kind == AZ_IOT_SU_EVENT_UPDATE_DEFERRED)
  {
    ESP_LOGI(
        TAG,
        "new update deferred until %s",
        event->state == AZ_IOT_SU_STATE_IDLE ? "the device reboots" : "the current one ends");
  }
  else if (event->kind == AZ_IOT_SU_EVENT_WORKFLOW_COMPLETED)
  {
    ESP_LOGI(
        TAG,
        "update workflow completed: %s, final report %s",
        event->report != NULL ? su_outcome_name(event->report->outcome) : "?",
        event->reason == AZ_IOT_OK ? "accepted" : "rejected");
  }
}

/**
 * @brief Reboot into the image install_fn flashed, once it asks to.
 *
 * Waits while the NVS write is failing: resume() needs that record. If the client gives up,
 * the rollback clears reboot_pending.
 *
 * @param[in] ota The OTA hooks' context.
 */
static void app_reboot_if_update_installed(const az_iot_su_esp32_ota_context* ota)
{
  if (ota->reboot_pending && !g_persist_failing)
  {
    ESP_LOGI(TAG, "rebooting into the new firmware to apply the update");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
  }
}

/* ------------------------------------------------------------------------- */
/* app entry                                                                 */
/* ------------------------------------------------------------------------- */

void app_main(void)
{
  ESP_LOGI(TAG, "Software updates ESP32 sample starting (firmware version %s)", SU_UPDATE_VERSION);

  /* NVS is required by Wi-Fi and is used to persist the software updates resume blob. */
  esp_err_t nvs = nvs_flash_init();
  if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND)
  {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ESP_ERROR_CHECK(nvs_flash_init());
  }

  /* Wi-Fi, or OpenCores Ethernet in QEMU (sdkconfig.qemu); blocks until an IPv4 address. */
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  if (example_connect() != ESP_OK)
  {
    ESP_LOGE(TAG, "network connect failed; rebooting");
    esp_restart();
  }

  az_iot_log_sink log = az_iot_log_stderr_sink(AZ_IOT_LOG_LEVEL_INFO);
  az_iot_log_set_global_sink(&log);

  /* Certificate provider: the device certificate and key from the esp_secure_cert partition.
   * certs/trusted_ca.pem holds a CA only if it starts with "-----BEGIN"; with no CA, the MQTT
   * adapter trusts the ESP-IDF certificate bundle. Never deinitialized: conn uses it until the
   * task ends, which it never does. */
  const char* trusted_ca_pem = trusted_ca_pem_start[0] == '-' ? trusted_ca_pem_start : NULL;
  static az_iot_certificate_provider_esp_secure_cert certs;
  if (az_iot_certificate_provider_esp_secure_cert_init(&certs, trusted_ca_pem) != AZ_IOT_OK)
  {
    ESP_LOGE(TAG, "no device certificate in the esp_secure_cert partition; see README");
    esp_restart();
  }

  /* Connection client: DPS provisioning + X.509, mbedTLS crypto. */
  /* Memory for the connection client's entries, sized for the default limits. */
  static uint8_t connection_workspace[AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE];
  az_iot_connection_client_options copts = az_iot_connection_client_options_default();
  copts.workspace = connection_workspace;
  copts.workspace_size = sizeof(connection_workspace);
  copts.dps.id_scope = CONFIG_SU_DPS_ID_SCOPE;
  copts.dps.registration_id = CONFIG_SU_DPS_REGISTRATION_ID;
  copts.dps.global_endpoint
      = CONFIG_SU_DPS_GLOBAL_ENDPOINT[0] != '\0' ? CONFIG_SU_DPS_GLOBAL_ENDPOINT : NULL;
  copts.certificate_provider = &certs.base;
  copts.crypto = az_iot_crypto_mbedtls();
  /* The az_mqtt adapter builds each session's MQTT client in this workspace, one at a time:
   * MQTT 3.1.1 for DPS and an mqttv3 hub, MQTT 5 for an mqttv5 hub. Sizes: menuconfig. */
  static uint8_t mqtt_workspace[AZ_IOT_AZ_MQTT_WORKSPACE_SIZE(
      CONFIG_AZ_IOT_AZ_MQTT_SEND_BUFFER_SIZE,
      CONFIG_AZ_IOT_AZ_MQTT_RECEIVE_BUFFER_SIZE,
      CONFIG_AZ_IOT_AZ_MQTT_INFLIGHT_MAX,
      MQTT_MESSAGE_STORE_SIZE,
      MQTT_CONNECT_STRINGS_SIZE,
      MQTT_TLS_STATE_SIZE)];
  copts.mqtt_adapter = az_iot_az_mqtt_get_adapter();
  copts.mqtt_limits = (az_iot_mqtt_limits){
    .send_buffer_size = CONFIG_AZ_IOT_AZ_MQTT_SEND_BUFFER_SIZE,
    .receive_buffer_size = CONFIG_AZ_IOT_AZ_MQTT_RECEIVE_BUFFER_SIZE,
    .max_in_flight_messages = CONFIG_AZ_IOT_AZ_MQTT_INFLIGHT_MAX,
    .message_store_size = MQTT_MESSAGE_STORE_SIZE,
    .connect_strings_size = MQTT_CONNECT_STRINGS_SIZE,
  };
  copts.mqtt_workspace = mqtt_workspace;
  copts.mqtt_workspace_size = sizeof(mqtt_workspace);

  az_iot_connection_client conn;
  if (az_iot_connection_client_init(&conn, &copts) != AZ_IOT_OK)
  {
    ESP_LOGE(TAG, "connection_client_init failed");
    esp_restart();
  }
  az_iot_connection_client_add_state_observer(&conn, on_conn_state, NULL);

  /* Real OTA platform hooks + Microsoft root keys. */
  az_iot_su_esp32_ota_context ota = { 0 };
  ota.installed_version = SU_UPDATE_VERSION;
  az_iot_su_platform_hooks hooks = az_iot_su_esp32_ota_get_platform_hooks(&ota);

  size_t root_key_count = 0;
  const az_iot_su_root_key* root_keys = az_iot_su_microsoft_root_keys(&root_key_count);
#ifdef CONFIG_SU_TRUST_TEST_ROOT_KEYS
  /* e2e tests only: the Microsoft roots, then the Device Update test roots. */
  static az_iot_su_root_key trusted_root_keys[AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS];
  size_t test_root_key_count = 0;
  const az_iot_su_root_key* test_root_keys = e2e_su_test_roots(&test_root_key_count);
  if (root_key_count + test_root_key_count > AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS)
  {
    ESP_LOGE(TAG, "too many root keys");
    esp_restart();
  }
  memcpy(trusted_root_keys, root_keys, root_key_count * sizeof(*root_keys));
  memcpy(
      trusted_root_keys + root_key_count,
      test_root_keys,
      test_root_key_count * sizeof(*test_root_keys));
  root_keys = trusted_root_keys;
  root_key_count += test_root_key_count;
  ESP_LOGW(TAG, "also trusting the Device Update test root keys: never on a production device");
#endif

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = CONFIG_SU_DEVICE_MANUFACTURER;
  device_properties.model = CONFIG_SU_DEVICE_MODEL;
  device_properties.installed_update_id.provider = SU_UPDATE_PROVIDER;
  device_properties.installed_update_id.name = SU_UPDATE_NAME;
  device_properties.installed_update_id.version = SU_UPDATE_VERSION;

  /* Largest detached manifest file of a mini manifest, which the service sends for a full
   * manifest over 4 KiB. 20 KiB holds a full manifest of about 16 KiB once JSON-escaped. */
#define SU_MAX_DETACHED_MANIFEST_FILE_SIZE 20480
  /* Largest update accepted: a mini manifest's request (about 3 KiB, plus about 160 bytes per file
   * URL) followed by its detached manifest file. A request with a full manifest is smaller. NVS
   * (partitions*.csv) must hold two generations of the largest checkpoint
   * (AZ_IOT_SU_STATE_BLOB_MAX_SIZE(), about 27 KiB) while one replaces the other. */
#define SU_MAX_UPDATE_SIZE (SU_MAX_DETACHED_MANIFEST_FILE_SIZE + 4096)
  /* The client's memory (about 55 KB) and the detached manifest file's buffer come from the heap,
   * once: the ESP32's static DRAM is too small for them, and the heap also uses DRAM that static
   * data cannot. The workspace needs no alignment. */
  const size_t su_workspace_size = AZ_IOT_SU_WORKSPACE_SIZE(
      SU_MAX_UPDATE_SIZE,
      AZ_IOT_SU_VERIFY_SCRATCH_SIZE,
      AZ_IOT_SU_DEFAULT_MAX_MESSAGE_SIZE,
      AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE,
      AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE,
      AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS,
      AZ_IOT_SU_DEFAULT_MAX_OBSERVERS,
      AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES);
  uint8_t* const su_workspace = malloc(su_workspace_size);
  uint8_t* const detached_manifest_buffer = malloc(SU_MAX_DETACHED_MANIFEST_FILE_SIZE);
  if (su_workspace == NULL || detached_manifest_buffer == NULL)
  {
    ESP_LOGE(
        TAG,
        "out of memory for the software update client (%u + %u bytes)",
        (unsigned)su_workspace_size,
        (unsigned)SU_MAX_DETACHED_MANIFEST_FILE_SIZE);
    esp_restart();
  }
  ota.detached_manifest_buffer
      = az_span_create(detached_manifest_buffer, SU_MAX_DETACHED_MANIFEST_FILE_SIZE);
  static az_iot_su_client su;
  az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
  su_opts.hooks = &hooks;
  su_opts.root_keys = root_keys;
  su_opts.root_key_count = root_key_count;
  su_opts.device_properties = &device_properties;
  su_opts.limits.max_update_size = SU_MAX_UPDATE_SIZE;
  su_opts.limits.scratch_size = AZ_IOT_SU_VERIFY_SCRATCH_SIZE;
  su_opts.limits.max_message_size = AZ_IOT_SU_DEFAULT_MAX_MESSAGE_SIZE;
  su_opts.limits.device_properties_size = AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE;
  su_opts.limits.result_details_size = AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE;
  su_opts.workspace = su_workspace;
  su_opts.workspace_size = su_workspace_size;
  if (az_iot_su_client_init(&su, &conn, &su_opts) != AZ_IOT_OK)
  {
    ESP_LOGE(TAG, "az_iot_su_client_init failed");
    esp_restart();
  }

  /* Registered before resume(), which replays a persisted state to observers.
   * The OTA hooks' observer tells them the workflow state and releases a download the client
   * abandons. */
  if (az_iot_su_client_add_observer(&su, on_su_event, NULL) != AZ_IOT_OK
      || az_iot_su_client_add_observer(&su, az_iot_su_esp32_ota_handle_event, &ota) != AZ_IOT_OK)
  {
    ESP_LOGE(TAG, "su_client_add_observer failed");
    esp_restart();
  }

  /* Resume a workflow that was mid-flight before this (post-OTA) reboot. */
  if (az_iot_su_client_resume(&su) == AZ_IOT_OK
      && az_iot_su_client_get_state(&su) != AZ_IOT_SU_STATE_IDLE)
  {
    ESP_LOGI(
        TAG,
        "resumed persisted workflow at state: %s",
        su_state_name(az_iot_su_client_get_state(&su)));
  }

  /* Nothing is fetched unless the application asks, and only it knows the
   * route: onboarding until the device has a device record, regular after.
   * Asked before open(), so the check runs on the first provisioning session,
   * whose registration the SDK holds until the check reaches a verdict.
   *
   * The timeout bounds how long the CLIENT keeps reissuing this check before
   * giving up and raising AZ_IOT_SU_EVENT_OPERATION_ABANDONED with
   * AZ_IOT_ERR_TIMEOUT -- a check pauses the hub session while it runs, so a
   * longer bound keeps the device off its hub for longer.
   * It is bounded to half the poll interval: a new request resets the
   * deadline, so a longer bound would let an unanswered check outlive every
   * poll. */
  const uint32_t request_timeout_ms
      = ((uint32_t)CONFIG_SU_POLL_INTERVAL_S * 500u < AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS)
      ? (uint32_t)CONFIG_SU_POLL_INTERVAL_S * 500u
      : AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS;
  const bool registered = app_is_registered();
  /* Only from Idle: a workflow restored by resume() (e.g. after the OTA
   * reboot) is finished first, since a check now could deliver a different
   * workflow, which supersedes it. The check is then asked in the connect loop
   * below, whose verdict releases the registration hold. */
  bool check_deferred = (az_iot_su_client_get_state(&su) != AZ_IOT_SU_STATE_IDLE);
  if (!check_deferred && app_request_check(&su, registered, request_timeout_ms) != AZ_IOT_OK)
  {
    ESP_LOGE(TAG, "could not request an update check");
    esp_restart();
  }

  if (az_iot_connection_client_open(&conn) != AZ_IOT_OK)
  {
    ESP_LOGE(TAG, "connection open failed");
    esp_restart();
  }

  /* Pump until connected (or faulted). The device-update client is ticked here
   * too: its first update check runs on the provisioning session, BEFORE the
   * device registers, so pumping only the connection client would leave that
   * check unissued and the hold would simply expire.
   *
   * The bound must exceed AZ_IOT_DPS_HOLD_TIMEOUT_MS: a fixed 1200 iterations
   * at 50 ms was exactly the hold timeout, so a stalled check would have ended
   * this loop on the same tick the hold expired and the device would have
   * looked unreachable instead of registering anyway. */
  /* Derived from the hold timeout rather than hard-coded: a build that raises
   * AZ_IOT_DPS_HOLD_TIMEOUT_MS must not have this loop give up while the
   * connection is still legitimately holding. Twice the hold leaves room for
   * the registration that follows it. */
  const unsigned tick_ms = 50u;
  const unsigned max_ticks = (2u * (unsigned)AZ_IOT_DPS_HOLD_TIMEOUT_MS) / tick_ms;
  for (unsigned i = 0; i < max_ticks && g_conn_state != AZ_IOT_CONN_STATE_CONNECTED; ++i)
  {
    TickType_t const tick_start = xTaskGetTickCount();
    (void)az_iot_connection_client_do_work(&conn, tick_ms);
    (void)az_iot_su_client_do_work(&su);
    /* An update delivered before registration also installs here. */
    app_reboot_if_update_installed(&ota);
    if (check_deferred && az_iot_su_client_get_state(&su) == AZ_IOT_SU_STATE_IDLE)
    {
      check_deferred = false;
      if (app_request_check(&su, registered, request_timeout_ms) != AZ_IOT_OK)
      {
        ESP_LOGW(TAG, "could not request an update check");
      }
    }
    if (g_conn_state == AZ_IOT_CONN_STATE_FAULTED || g_provisioning_faulted)
    {
      break;
    }
    /* do_work() returns at once while no session is open (a retry backoff):
     * wait out the tick, so the bound holds and the idle task runs. */
    TickType_t const spent = xTaskGetTickCount() - tick_start;
    if (spent < pdMS_TO_TICKS(tick_ms))
    {
      vTaskDelay(pdMS_TO_TICKS(tick_ms) - spent);
    }
  }

  if (g_conn_state != AZ_IOT_CONN_STATE_CONNECTED)
  {
    ESP_LOGE(TAG, "could not connect; rebooting");
    esp_restart();
  }

  /* Connected to IoT Hub: this image works, so cancel any pending rollback. */
  az_iot_su_esp32_ota_mark_running_image_valid();

  /* Registration created the device record: later checks use the regular route. */
  if (!registered)
  {
    app_set_registered();
  }

  ESP_LOGI(
      TAG,
      "connected; reporting %s/%s installedUpdateId=%s",
      CONFIG_SU_DEVICE_MANUFACTURER,
      CONFIG_SU_DEVICE_MODEL,
      SU_UPDATE_VERSION);
  ESP_LOGI(TAG, "checking for updates every %d s", CONFIG_SU_POLL_INTERVAL_S);

  /* Poll on the regular route while no deployment is in flight. Tick
   * arithmetic is unsigned, so it survives the counter wrapping. */
  const TickType_t poll_ticks = pdMS_TO_TICKS((uint32_t)CONFIG_SU_POLL_INTERVAL_S * 1000u);
  TickType_t last_check = xTaskGetTickCount();
  TickType_t wait_ticks = poll_ticks;

  az_iot_su_state prev = az_iot_su_client_get_state(&su);
  for (;;)
  {
    (void)az_iot_connection_client_do_work(&conn, 50);
    (void)az_iot_su_client_do_work(&su);

    az_iot_su_state cur = az_iot_su_client_get_state(&su);
    if (cur != prev)
    {
      ESP_LOGI(TAG, "Software updates state: %s -> %s", su_state_name(prev), su_state_name(cur));
      prev = cur;
    }

    /* The service's requested delay, when longer, pushes the next check. */
    if (g_retry_after_ms > 0)
    {
      TickType_t delay = pdMS_TO_TICKS(g_retry_after_ms);
      TickType_t elapsed = xTaskGetTickCount() - last_check;
      if (elapsed + delay > wait_ticks)
      {
        wait_ticks = elapsed + delay;
      }
      g_retry_after_ms = 0;
    }

    /* FAULTED is settled until close(): no further check could be sent, so
     * restart rather than poll forever. A workflow in flight finishes first. */
    if (cur == AZ_IOT_SU_STATE_IDLE
        && (g_conn_state == AZ_IOT_CONN_STATE_FAULTED || g_provisioning_faulted))
    {
      ESP_LOGE(TAG, "connection faulted; rebooting");
      esp_restart();
    }

    if (cur == AZ_IOT_SU_STATE_IDLE && xTaskGetTickCount() - last_check >= wait_ticks)
    {
      last_check = xTaskGetTickCount();
      wait_ticks = poll_ticks;
      if (az_iot_su_client_request_update(&su, request_timeout_ms) != AZ_IOT_OK)
      {
        ESP_LOGW(TAG, "could not request an update check");
      }
    }

    app_reboot_if_update_installed(&ota);

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
