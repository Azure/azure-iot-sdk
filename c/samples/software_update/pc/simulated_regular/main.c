// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* software_update/pc/simulated_regular - Software Update regular (operational)
 * update sample.
 *
 * Portable PC sample (Linux + Windows). Runs the ENTIRE software updates workflow end to end
 * against a real Device Update instance, but with SIMULATED download/install
 * hooks so it is safe to run on a dev box (it never touches real firmware).
 * See the companion README.md and docs/eng/software-updates.md.
 *
 * REGULAR ROUTE: a device that has registered, and so has a device record,
 * asks with az_iot_su_client_request_update(), which sends installedUpdateId.
 * A day-0 device uses the onboarding route instead; see ../simulated_onboarding.
 *
 * AN IOT HUB IS REQUIRED. The device registers through DPS and connects to its
 * assigned hub; registration is what creates the device record. The update
 * checks and status reports still run on the provisioning session, which the
 * SDK reopens on demand after registration.
 *
 * It checks once at startup, again at once after each update succeeds (until
 * the service answers "no update"), and every AZ_IOT_SU_POLL_INTERVAL_S while
 * no deployment is in flight. After an update succeeds it reports the applied
 * update as installed, so the next check asks for what comes after it.
 *
 * Real:      connection, update request/response, manifest receipt, JWS
 *            verification (OpenSSL or mbedTLS), per-file SHA-256 hash check, status
 *            reporting.
 * Simulated: download_fn (synthesizes deterministic payload bytes),
 *            install/apply/backup/restore (log only, optional forced failure
 *            or reboot), persist/load (a temp file so resume() works). See
 *            ../common/su_sim.c.
 *
 * Device identity (environment variables, all optional).
 *
 * MATCHED: manufacturer and model are the COMPATIBILITY PROPERTIES the
 * service matches an update against. If they do not match the imported
 * update, the device is answered "nothing to do" and is never offered
 * anything, so the sample prints what it reported.
 *   AZ_IOT_SU_MANUFACTURER=<s>        default "Contoso"
 *   AZ_IOT_SU_MODEL=<s>               default "SU-Sim"
 *
 * INSTALLED: the update id installed at startup. Sent on every check, so the
 * service knows what to offer next; an offered update with this id is
 * skipped as already installed. Replaced in memory after a successful update
 * only: a restart starts from these values again.
 *   AZ_IOT_SU_INSTALLED_PROVIDER=<s>  default "Contoso"
 *   AZ_IOT_SU_INSTALLED_NAME=<s>      default "SU-Sim"
 *   AZ_IOT_SU_INSTALLED_VERSION=<s>   default "1.0.0"
 *
 * Other knobs (environment variables, all optional):
 *   AZ_IOT_SU_POLL_INTERVAL_S=<s>  seconds between update checks (default
 *                                   14400, 4 h); 0 checks only at startup
 *                                   and after an update. A check not
 *                                   answered within half the interval (at
 *                                   most 120 s) is abandoned.
 *   AZ_IOT_SU_LOG_LEVEL=<lvl>      trace|debug|info|warn|error|off (default
 *                                   info). The SDK's "su:" and "dps:"
 *                                   protocol lines are emitted at debug.
 *   SU_SIM_FAIL_STEP=<n>     force install_fn to fail at 1-based step n
 *   SU_SIM_HASH_MISMATCH=1   corrupt the synthesized payload (hash failure)
 *   SU_SIM_REBOOT=1          install returns REBOOT_REQUIRED; state is
 *                             persisted and the sample exits. Re-run (without
 *                             this knob) to resume() and finish the workflow.
 *   SU_SIM_DELAY_MS=<ms>     per-download delay so progress is observable
 *   SU_SIM_STATE_FILE=<path> resume blob path (default ./su_sim_regular_state.blob)
 *   SU_SIM_FILE_DIR=<dir>    existing directory: the simulated download also writes the
 *                             synthesized files there. In a build with the microsoft/delta:1
 *                             reference handler (AZ_IOT_WITH_SU_DELTA), it also registers that
 *                             handler, with a simulated delta processor (see README).
 *   SU_SIM_DELTA_CACHE_DIR=<dir>  the handler's source cache (default ./su_sim_source_cache)
 *   SU_SIM_DETACHED_MANIFEST_FILE=<path>  copy of a mini manifest's detached manifest file,
 *                             served as its download (the sample prints the URL). Unset: an
 *                             update with a mini manifest fails.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "azure/iot/az_iot.h"
#include "azure/iot/az_iot_su.h"
/* The MQTT adapter this build of the sample uses (see samples/CMakeLists.txt). */
#if defined(AZ_IOT_SAMPLE_ADAPTER_PAHO)
#include "azure/iot/adapters/az_iot_adapter_paho.h"
#elif defined(AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT)
#include "azure/iot/adapters/az_iot_adapter_az_mqtt.h"
#else
#error "Define AZ_IOT_SAMPLE_ADAPTER_PAHO or AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT"
#endif
/* The crypto backend this build of the sample uses (see samples/CMakeLists.txt). */
#if defined(AZ_IOT_SAMPLE_CRYPTO_OPENSSL)
#include "az_iot_crypto_openssl.h"
#elif defined(AZ_IOT_SAMPLE_CRYPTO_MBEDTLS)
#include "az_iot_crypto_mbedtls.h"
#else
#error "Define AZ_IOT_SAMPLE_CRYPTO_OPENSSL or AZ_IOT_SAMPLE_CRYPTO_MBEDTLS"
#endif

#include "sample_utils.h"
#include "su_sim.h"
#if defined(SAMPLE_WITH_SU_DELTA)
#include "az_iot_su_delta.h"
#endif

/* Microsoft's software updates production root keys, compiled into the SDK,
 * anchor manifest trust. To accept updates signed by your OWN root, build an
 * az_iot_su_root_key array (kid + big-endian modulus/exponent) and pass it to
 * az_iot_su_client_init() instead. */

typedef struct
{
  sample_config config;

  az_iot_certificate_provider_pem certs;
  az_iot_connection_client connection_client;
  az_iot_su_client su_client;

  struct su_device_properties
  {
    char* manufacturer;
    char* model;
    /* What is installed now: sent on every check and read by is_offered_update_already_installed().
     */
    char installed_provider[SU_SIM_ID_PART_SIZE];
    char installed_name[SU_SIM_ID_PART_SIZE];
    char installed_version[SU_SIM_ID_PART_SIZE];
    az_iot_su_report_update_id installed_update_id;
  } su_device_properties;

  su_simulation_control simulation_control;

#if defined(SAMPLE_WITH_SU_DELTA)
  /* The microsoft/delta:1 reference handler, registered when SU_SIM_FILE_DIR is set. */
  az_iot_su_delta_handler delta_handler;
  az_iot_su_download_handler download_handlers[1];
  char* delta_source_cache_directory; /* SU_SIM_DELTA_CACHE_DIR */
#endif

  /* Set by the observers. */
  az_iot_connection_state connection_state[AZ_IOT_CONN_SCOPE_COUNT];
  int connection_is_faulted; /* a lifecycle settled at FAULTED: unrecoverable here */
  int device_registered; /* the hub connected at least once, so a device record exists */
  int su_workflow_active; /* a deployment is in flight */
  int su_workflow_completed; /* one finished and returned to Idle */
  int su_workflow_succeeded; /* ...and it was applied successfully */
  uint32_t su_retry_after_ms; /* the service asked to wait before asking again */

} sample_state;

/* The software updates client's memory: update copy, persisted-state record,
 * scratch, message body and device-property strings. Sized for the limits
 * main() sets; static, as it is too large for a stack frame. */
static uint8_t g_su_workspace[AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE];

static void sample_state_destroy(sample_state* s)
{
  az_iot_su_client_deinit(&s->su_client);
#if defined(SAMPLE_WITH_SU_DELTA)
  az_iot_su_delta_handler_deinit(&s->delta_handler);
  free(s->delta_source_cache_directory);
#endif

  az_iot_connection_client_deinit(&s->connection_client);
  az_iot_certificate_provider_pem_deinit(&s->certs);
  sample_config_release(&s->config);

  free(s->simulation_control.state_file);
  free(s->simulation_control.file_directory);
  free(s->simulation_control.detached_manifest_file);
  free(s->su_device_properties.manufacturer);
  free(s->su_device_properties.model);
}

static void fill_device_properties(
    const sample_state* s,
    az_iot_su_device_properties* device_properties)
{
  memset(device_properties, 0, sizeof(*device_properties));
  device_properties->manufacturer = s->su_device_properties.manufacturer;
  device_properties->model = s->su_device_properties.model;
  device_properties->installed_update_id.provider = s->su_device_properties.installed_provider;
  device_properties->installed_update_id.name = s->su_device_properties.installed_name;
  device_properties->installed_update_id.version = s->su_device_properties.installed_version;
}

/* Both lifecycles report here. `state` is meaningless without `scope`. */
static void on_connection_state_event_received(
    const az_iot_connection_state_event* event,
    void* user_ctx)
{
  sample_state* state = (sample_state*)user_ctx;

  /* `scope` indexes an array: ignore one this build does not know. */
  if ((unsigned)event->scope >= AZ_IOT_CONN_SCOPE_COUNT)
  {
    return;
  }

  az_iot_connection_scope scope = event->scope;

  if (state->connection_state[scope] != event->state)
  {
    printf(
        "%s: %s -> %s (%s)\n",
        (scope == AZ_IOT_CONN_SCOPE_DPS) ? "Provisioning" : "Hub",
        az_iot_connection_state_to_string(state->connection_state[scope]),
        az_iot_connection_state_to_string(event->state),
        az_iot_result_to_string(event->reason));
    state->connection_state[scope] = event->state;

    if (scope == AZ_IOT_CONN_SCOPE_HUB && event->state == AZ_IOT_CONN_STATE_CONNECTED)
    {
      state->device_registered = 1;
      printf("Hub connection up. Running (Ctrl-C to exit)...\n");
    }
  }

  if (event->state == AZ_IOT_CONN_STATE_FAULTED)
  {
    state->connection_is_faulted = 1;
  }
}

static void on_su_event(const az_iot_su_event* event, void* user_ctx)
{
  sample_state* state = (sample_state*)user_ctx;

  switch (event->kind)
  {
    case AZ_IOT_SU_EVENT_WORKFLOW_STATE_CHANGED:
      printf(
          "Update workflow: %s -> %s\n",
          su_sample_state_name(event->previous_state),
          su_sample_state_name(event->state));
      if (event->state == AZ_IOT_SU_STATE_FAILED)
      {
        fprintf(
            stderr,
            "Update failed: %s, extended result 0x%08x\n",
            az_iot_result_to_string(event->reason),
            (unsigned)event->extended_result_code);
      }
      state->su_workflow_active = (event->state != AZ_IOT_SU_STATE_IDLE);
      if (!state->su_workflow_active && event->previous_state != AZ_IOT_SU_STATE_IDLE)
      {
        state->su_workflow_completed = 1;
        /* The engine returns to Idle from ApplyStarted only when the last step
         * applied; failures pass through Failed, a skip leaves from
         * VerifyingManifest. */
        state->su_workflow_succeeded = (event->previous_state == AZ_IOT_SU_STATE_APPLY_STARTED);
      }
      break;

    case AZ_IOT_SU_EVENT_OPERATION_ABANDONED:
      fprintf(
          stderr,
          "%s abandoned: %s. Service said: code=%d message=\"%s\" trackingId=\"%s\"\n",
          su_sample_operation_name(event->operation),
          az_iot_result_to_string(event->reason),
          (int)event->service_error.code,
          event->service_error.message,
          event->service_error.tracking_id);
      /* A long-running agent asks again at its next poll. A status report has
       * no public reissue; the client reports again at its next reporting
       * point. */
      if (event->operation == AZ_IOT_SU_OP_GET_UPDATE)
      {
        if (!state->device_registered && event->reason != AZ_IOT_ERR_TIMEOUT)
        {
          fprintf(
              stderr,
              "A device that has never registered has no device record yet; it "
              "registers now, and a later check can succeed.\n");
        }
        state->su_retry_after_ms = event->service_error.retry_after_ms;
      }
      break;
    case AZ_IOT_SU_EVENT_PERSIST_FAILED:
    case AZ_IOT_SU_EVENT_PERSIST_RECOVERED:
      /* While a write is failing the workflow is held: do not reboot. */
      fprintf(
          stderr,
          "Update state storage %s after %u failed write(s)%s\n",
          event->kind == AZ_IOT_SU_EVENT_PERSIST_FAILED ? "failing" : "recovered",
          (unsigned)event->persist_attempts,
          (event->kind == AZ_IOT_SU_EVENT_PERSIST_FAILED && !event->persist_retrying)
              ? "; giving up"
              : "");
      break;
    case AZ_IOT_SU_EVENT_UPDATE_REFUSED:
      /* Nothing was installed or reported; raise the limit named in the log. */
      fprintf(stderr, "Update refused: %s\n", az_iot_result_to_string(event->reason));
      break;
    case AZ_IOT_SU_EVENT_UPDATE_DEFERRED:
      /* A later update check offers it again. Raised in Idle, the last apply
       * asked for a reboot: the deferral lasts until the reboot. */
      printf(
          "New update deferred until %s.\n",
          event->state == AZ_IOT_SU_STATE_IDLE ? "the device reboots" : "the current one ends");
      break;
    case AZ_IOT_SU_EVENT_NO_UPDATE:
      printf("%s: no update available.\n", su_sample_operation_name(event->operation));
      break;
    case AZ_IOT_SU_EVENT_UPDATE_DUPLICATE:
      printf("Update ignored: it repeats the current workflow.\n");
      break;
    case AZ_IOT_SU_EVENT_REPORT_ACCEPTED:
      printf("Status report accepted%s.\n", event->report_terminal ? " (final)" : "");
      break;
    case AZ_IOT_SU_EVENT_UPDATE_RETRY_WAIT:
      /* A later update check offers it again; it is retried once the wait elapses. */
      printf(
          "Failed update offered again; retry in %u s.\n",
          (unsigned)(event->retry_after_ms / 1000u));
      break;
    case AZ_IOT_SU_EVENT_WORKFLOW_COMPLETED:
      printf(
          "Workflow completed; final report %s.\n",
          event->reason == AZ_IOT_OK ? "accepted" : "rejected by the service");
      // Used only by automatic ci-pipeline verification of this sample: the update's outcome is
      // reported, so the run ends. When porting this code to your own application, ignore this
      // call.
      sample_pipeline_checks_request_stop("update workflow completed");
      break;
    case AZ_IOT_SU_EVENT_UPDATE_AVAILABLE:
      /* Library mode only; this sample runs the managed client. */
      break;
  }
}

/**
 * @brief Create the certificate provider and the connection client, observed
 * by on_connection_state_event_received() and building its MQTT clients in a static workspace.
 *
 * No dps.provision_only: the device registers and connects to its hub, which
 * gives it the device record the regular route needs. The reconnection policy
 * is the default from az_iot_connection_client_options_default().
 *
 * @param[in,out] state Sample state; its config must be loaded.
 * @return 0 on success, nonzero on failure. sample_state_destroy() releases
 * what was created either way.
 */
static int initialize_connection_client(sample_state* state)
{
  /* Certificate provider. */
  az_iot_certificate_provider_pem_options pem = az_iot_certificate_provider_pem_options_default();
  pem.trusted_ca_pem_path = state->config.ca;
  pem.client_cert_pem_path = state->config.cert;
  pem.client_key_pem_path = state->config.key;
  if (az_iot_certificate_provider_pem_init(&state->certs, &pem) != AZ_IOT_OK)
  {
    return 1;
  }

  /* Connection client. */
  /* Memory for the connection client's entries, sized for the default limits. */
  static uint8_t connection_workspace[AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE];
  az_iot_connection_client_options copts = az_iot_connection_client_options_default();
  copts.workspace = connection_workspace;
  copts.workspace_size = sizeof(connection_workspace);
  copts.dps.id_scope = state->config.id_scope;
  copts.dps.registration_id = state->config.reg_id;
  copts.dps.global_endpoint = state->config.dps_global_endpoint; /* NULL: the global default */
  copts.certificate_provider = &state->certs.base;
  /* Verifies update manifests and hashes downloaded files. */
#if defined(AZ_IOT_SAMPLE_CRYPTO_OPENSSL)
  copts.crypto = az_iot_crypto_openssl();
#elif defined(AZ_IOT_SAMPLE_CRYPTO_MBEDTLS)
  copts.crypto = az_iot_crypto_mbedtls();
#endif
  /* The adapter builds each session's MQTT client in this workspace, one at a time: MQTT 3.1.1
   * for DPS and an MQTTv3 hub, MQTT 5 for an MQTTv5 hub. Limits: sample_utils.h. */
  static uint8_t mqtt_workspace[SAMPLE_MQTT_WORKSPACE_SIZE];
#if defined(AZ_IOT_SAMPLE_ADAPTER_PAHO)
  copts.mqtt_adapter = az_iot_paho_get_adapter();
#elif defined(AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT)
  copts.mqtt_adapter = az_iot_az_mqtt_get_adapter();
#endif
  copts.mqtt_limits = SAMPLE_MQTT_LIMITS;
  copts.mqtt_workspace = mqtt_workspace;
  copts.mqtt_workspace_size = sizeof(mqtt_workspace);
  if (az_iot_connection_client_init(&state->connection_client, &copts) != AZ_IOT_OK)
  {
    return 1;
  }
  if (az_iot_connection_client_add_state_observer(
          &state->connection_client, on_connection_state_event_received, state)
      != AZ_IOT_OK)
  {
    return 1;
  }

  return 0;
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

int main(void)
{
  // Used only by automatic ci-pipeline verification of this sample, as are the other
  // sample_pipeline_checks_*() calls. When porting this code to your own application, ignore them
  // and return the value sample_pipeline_checks_end() is given.
  sample_pipeline_checks_begin();
  az_iot_log_sink log = sample_log_sink(su_sample_log_level_from_env());
  az_iot_log_set_global_sink(&log);

  sample_install_stop_handler(); /* Ctrl+C or SIGTERM ends the loop below */

  sample_state state = { 0 };

  /* Simulation knobs from the environment. */
  state.simulation_control.fail_step = (int)su_sample_env_long("SU_SIM_FAIL_STEP", 0);
  state.simulation_control.hash_mismatch = su_sample_env_flag("SU_SIM_HASH_MISMATCH");
  state.simulation_control.reboot = su_sample_env_flag("SU_SIM_REBOOT");
  state.simulation_control.delay_ms = su_sample_env_long("SU_SIM_DELAY_MS", 0);
  state.simulation_control.state_file
      = sample_env_copy("SU_SIM_STATE_FILE", "./su_sim_regular_state.blob");
  state.simulation_control.file_directory = sample_env_copy("SU_SIM_FILE_DIR", NULL);
  state.simulation_control.detached_manifest_file
      = sample_env_copy("SU_SIM_DETACHED_MANIFEST_FILE", NULL);
  if (state.simulation_control.state_file == NULL)
  {
    free(state.simulation_control.file_directory);
    free(state.simulation_control.detached_manifest_file);
    return sample_pipeline_checks_end(1);
  }

  /* Every check and report of every device shares one per-instance request
   * budget on the provisioning service, which plans for one check per device
   * every 4 hours. */
  long poll_interval_s = su_sample_env_long("AZ_IOT_SU_POLL_INTERVAL_S", 14400);
  if (poll_interval_s < 0)
  {
    poll_interval_s = 14400;
  }
  /* Each check is bounded to half the poll interval: a new request resets the
   * deadline, so a longer bound would let an unanswered check outlive every
   * poll and never be abandoned. */
  uint32_t request_timeout_ms = AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS;
  if (poll_interval_s > 0 && (uint64_t)poll_interval_s * 500u < request_timeout_ms)
  {
    request_timeout_ms = (uint32_t)poll_interval_s * 500u;
  }

  if (sample_config_load(&state.config) != 0)
  {
    free(state.simulation_control.state_file);
    free(state.simulation_control.file_directory);
    free(state.simulation_control.detached_manifest_file);
    return sample_pipeline_checks_end(1);
  }

  int rc = 1;

  if (initialize_connection_client(&state) != 0)
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  /* Device identity. */
  state.su_device_properties.manufacturer = sample_env_copy("AZ_IOT_SU_MANUFACTURER", "Contoso");
  state.su_device_properties.model = sample_env_copy("AZ_IOT_SU_MODEL", "SU-Sim");
  if (state.su_device_properties.manufacturer == NULL || state.su_device_properties.model == NULL
      || !sample_env_copy_to_buffer(
          "AZ_IOT_SU_INSTALLED_PROVIDER",
          "Contoso",
          state.su_device_properties.installed_provider,
          sizeof(state.su_device_properties.installed_provider))
      || !sample_env_copy_to_buffer(
          "AZ_IOT_SU_INSTALLED_NAME",
          "SU-Sim",
          state.su_device_properties.installed_name,
          sizeof(state.su_device_properties.installed_name))
      || !sample_env_copy_to_buffer(
          "AZ_IOT_SU_INSTALLED_VERSION",
          "1.0.0",
          state.su_device_properties.installed_version,
          sizeof(state.su_device_properties.installed_version)))
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }
  state.su_device_properties.installed_update_id.provider
      = state.su_device_properties.installed_provider;
  state.su_device_properties.installed_update_id.name = state.su_device_properties.installed_name;
  state.su_device_properties.installed_update_id.version
      = state.su_device_properties.installed_version;
  state.simulation_control.installed = &state.su_device_properties.installed_update_id;

  az_iot_su_device_properties device_properties;
  fill_device_properties(&state, &device_properties);

  size_t device_properties_needed = az_iot_su_device_properties_buffer_size(&device_properties);
  if (device_properties_needed == 0
      || device_properties_needed > AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE)
  {
    fprintf(
        stderr,
        "Device properties are invalid or too long for the %zu-byte cache. Need "
        "1-%d compatibility properties and a nonempty installed provider, name and "
        "version.\n",
        (size_t)AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE,
        AZ_IOT_SU_MAX_COMPATIBILITY_PROPERTIES);
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  /* Software updates client. The platform hooks do the device-side work of a
   * deployment; here each one is simulated (see ../common/su_sim.c). */
  az_iot_su_platform_hooks hooks = { 0 };
  hooks.download_fn = simulate_update_file_download;
  hooks.read_file_fn = read_back_simulated_update_file;
  hooks.is_installed_fn = is_offered_update_already_installed;
  hooks.backup_fn = simulate_update_step_backup;
  hooks.install_fn = simulate_update_step_install;
  hooks.apply_fn = simulate_update_step_apply;
  hooks.restore_fn = simulate_update_step_restore;
  hooks.persist_workflow_state_fn = save_update_workflow_to_file;
  hooks.load_workflow_state_fn = load_update_workflow_from_file;
  hooks.user_ctx = &state.simulation_control;
  size_t root_key_count = 0;
  const az_iot_su_root_key* root_keys = az_iot_su_microsoft_root_keys(&root_key_count);

  az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
  su_opts.hooks = &hooks;
  su_opts.root_keys = root_keys;
  su_opts.root_key_count = root_key_count;
  su_opts.device_properties = &device_properties;
  /* Limits, each the SDK default; the workspace is sized for them. */
  su_opts.limits.max_update_size = AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE;
  su_opts.limits.scratch_size = AZ_IOT_SU_VERIFY_SCRATCH_SIZE;
  su_opts.limits.max_message_size = AZ_IOT_SU_DEFAULT_MAX_MESSAGE_SIZE;
  su_opts.limits.device_properties_size = AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE;
  su_opts.limits.result_details_size = AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE;
  su_opts.workspace = g_su_workspace;
  su_opts.workspace_size = sizeof(g_su_workspace);
#if defined(SAMPLE_WITH_SU_DELTA)
  /* microsoft/delta:1: rebuild a file from a downloaded delta and the file of an earlier update,
   * kept in the source cache when that update succeeded. The handler works on files, so it needs
   * SU_SIM_FILE_DIR. Its delta processor is simulated here; leave apply_delta_fn NULL for the
   * real one. A failed rebuild falls back to downloading the full file. */
  if (state.simulation_control.file_directory != NULL)
  {
    state.delta_source_cache_directory
        = sample_env_copy("SU_SIM_DELTA_CACHE_DIR", "./su_sim_source_cache");
    az_iot_su_delta_handler_options delta_options = az_iot_su_delta_handler_options_default();
    delta_options.source_cache_directory = state.delta_source_cache_directory;
    delta_options.get_file_path_fn = su_sim_get_update_file_path;
    delta_options.apply_delta_fn = simulate_delta_apply;
    delta_options.user_ctx = &state.simulation_control;
    if (state.delta_source_cache_directory == NULL
        || az_iot_su_delta_handler_init(&state.delta_handler, &delta_options) != AZ_IOT_OK)
    {
      fprintf(stderr, "az_iot_su_delta_handler_init failed\n");
      sample_state_destroy(&state);
      return sample_pipeline_checks_end(1);
    }
    state.download_handlers[0] = az_iot_su_delta_handler_get_download_handler(&state.delta_handler);
    su_opts.download_handlers = state.download_handlers;
    su_opts.download_handler_count = 1;
    printf(
        "Download handler %s registered; source cache %s\n",
        AZ_IOT_SU_DELTA_DOWNLOAD_HANDLER_ID,
        state.delta_source_cache_directory);
  }
#endif
  if (az_iot_su_client_init(&state.su_client, &state.connection_client, &su_opts) != AZ_IOT_OK)
  {
    fprintf(stderr, "az_iot_su_client_init failed\n");
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  /* Registered before resume(), which replays a persisted workflow state
   * through these observers. su_sim_track_workflow_state() tells the hooks when
   * the file asked for is a mini manifest's detached manifest file. */
  if (az_iot_su_client_add_observer(&state.su_client, on_su_event, &state) != AZ_IOT_OK
      || az_iot_su_client_add_observer(
             &state.su_client, su_sim_track_workflow_state, &state.simulation_control)
          != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  if (az_iot_su_client_resume(&state.su_client) != AZ_IOT_OK)
  {
    fprintf(stderr, "Could not resume the persisted workflow; starting from Idle.\n");
  }

  /* First check, asked before open(): the SDK holds registration until the
   * check on the first provisioning session reaches a verdict, so asking now
   * lets the device register without waiting out that hold. Later checks run
   * on a provisioning session the SDK reopens on demand.
   *
   * Only from Idle: a workflow restored by resume() is finished first, since a
   * check now could deliver a different workflow, which supersedes it. The poll
   * asks once it is done; registration stays held until that check's verdict
   * (at most AZ_IOT_DPS_HOLD_TIMEOUT_MS). */
  if (az_iot_su_client_get_state(&state.su_client) == AZ_IOT_SU_STATE_IDLE
      && az_iot_su_client_request_update(&state.su_client, request_timeout_ms) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  printf(
      "Matched against a deployed update: manufacturer=%s model=%s\n"
      "Installed: %s/%s/%s\n",
      state.su_device_properties.manufacturer,
      state.su_device_properties.model,
      state.su_device_properties.installed_provider,
      state.su_device_properties.installed_name,
      state.su_device_properties.installed_version);
  if (poll_interval_s > 0)
  {
    printf("Checking for updates every %ld s.\n", poll_interval_s);
  }

  if (az_iot_connection_client_open(&state.connection_client) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  uint64_t next_check_ms = sample_now_ms() + (uint64_t)poll_interval_s * 1000u;
  int check_now = 0; /* an update was applied: ask again for what comes after it */

  rc = 0; /* interrupted or asked to reboot is a normal exit */
  while (!sample_is_stop_requested())
  {
    (void)az_iot_connection_client_do_work(&state.connection_client, 50);
    (void)az_iot_su_client_do_work(&state.su_client);

    if (state.su_workflow_completed)
    {
      state.su_workflow_completed = 0;

      /* Report the applied update as installed. Without this the next check
       * still sends the previous id, and is offered the same update again. */
      if (state.su_workflow_succeeded && state.simulation_control.applied_valid)
      {
        az_iot_su_device_properties next;
        fill_device_properties(&state, &next);
        next.installed_update_id.provider = state.simulation_control.applied_provider;
        next.installed_update_id.name = state.simulation_control.applied_name;
        next.installed_update_id.version = state.simulation_control.applied_version;
        /* applied_* and installed_* have the same capacity, so the copies fit. */
        if (az_iot_su_client_update_device_properties(&state.su_client, &next) == AZ_IOT_OK
            && sample_string_copy(
                state.su_device_properties.installed_provider,
                sizeof(state.su_device_properties.installed_provider),
                state.simulation_control.applied_provider)
            && sample_string_copy(
                state.su_device_properties.installed_name,
                sizeof(state.su_device_properties.installed_name),
                state.simulation_control.applied_name)
            && sample_string_copy(
                state.su_device_properties.installed_version,
                sizeof(state.su_device_properties.installed_version),
                state.simulation_control.applied_version))
        {
          printf(
              "Update applied. Installed: %s/%s/%s\n",
              state.su_device_properties.installed_provider,
              state.su_device_properties.installed_name,
              state.su_device_properties.installed_version);
          /* Only with the new id: the old one would be offered the same update again. */
          check_now = 1;
        }
        else
        {
          fprintf(stderr, "Could not record the applied update as installed; not checking now.\n");
        }
      }
      state.su_workflow_succeeded = 0;
      printf("Deployment workflow complete.\n");
    }

    /* A (simulated) reboot was requested. Exit so the operator can "reboot"
     * and re-run to resume, but only once the state is persisted: while the
     * write fails the client retries it, and if it gives up it rolls the
     * update back (clearing reboot_pending) and reports the failure. */
    if (state.simulation_control.reboot_pending && !state.simulation_control.persist_failed)
    {
      printf(
          "Reboot required. Workflow state persisted to %s.\n"
          "Re-run the sample (without SU_SIM_REBOOT) to resume.\n",
          state.simulation_control.state_file);
      break;
    }

    /* FAULTED is settled: the SDK does not retry out of it. A workflow in
     * flight is never interrupted for it. */
    if (state.connection_is_faulted && !state.su_workflow_active)
    {
      fprintf(stderr, "The connection faulted and will not recover on its own.\n");
      rc = 1;
      break;
    }

    /* The service's requested delay, when longer, pushes the next check. */
    if (state.su_retry_after_ms > 0)
    {
      uint64_t earliest = sample_now_ms() + state.su_retry_after_ms;
      if (earliest > next_check_ms)
      {
        next_check_ms = earliest;
      }
      state.su_retry_after_ms = 0;
    }

    /* Poll, and ask again after each applied update, while no deployment is in
     * flight. */
    if (!state.su_workflow_active
        && (check_now || (poll_interval_s > 0 && sample_now_ms() >= next_check_ms)))
    {
      check_now = 0;
      next_check_ms = sample_now_ms() + (uint64_t)poll_interval_s * 1000u;
      if (az_iot_su_client_request_update(&state.su_client, request_timeout_ms) != AZ_IOT_OK)
      {
        fprintf(stderr, "Could not request an update check.\n");
      }
    }
  }

  az_iot_connection_client_close(&state.connection_client);
  for (int i = 0; i < 100
       && (state.connection_state[AZ_IOT_CONN_SCOPE_DPS] != AZ_IOT_CONN_STATE_IDLE
           || state.connection_state[AZ_IOT_CONN_SCOPE_HUB] != AZ_IOT_CONN_STATE_IDLE);
       ++i)
  {
    (void)az_iot_connection_client_do_work(&state.connection_client, 50);
  }

  sample_state_destroy(&state);
  return sample_pipeline_checks_end(rc);
}
