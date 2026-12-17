// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* software_update/pc/simulated_onboarding - Software Update onboarding sample.
 *
 * Portable PC sample (Linux + Windows). Runs the ENTIRE software updates workflow end to end
 * against a real Device Update instance, but with SIMULATED download/install
 * hooks so it is safe to run on a dev box (it never touches real firmware).
 * See the companion README.md and docs/eng/software-updates.md.
 *
 * ONBOARDING ROUTE ONLY: a day-0 device, with no device record yet, asks with
 * az_iot_su_client_request_onboarding_update(). A device that has already
 * registered uses the regular route instead; see ../simulated_regular.
 *
 * NO IOT HUB IS REQUIRED. Every device-update operation runs on the
 * provisioning session, before the device registers, so the sample declares
 * dps.provision_only: keep that session up, never register, never connect to a
 * hub.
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
 * REPORTED, NOT MATCHED: the installed update id says what is on the device
 * now. It is sent on the update check but takes no part in matching --
 * changing it cannot make an update eligible. The service only uses it to
 * withhold an offer for the update already installed.
 *   AZ_IOT_SU_INSTALLED_PROVIDER=<s>  default "Contoso"
 *   AZ_IOT_SU_INSTALLED_NAME=<s>      default "SU-Sim"
 *   AZ_IOT_SU_INSTALLED_VERSION=<s>   default "1.0.0"
 *
 * Other knobs (environment variables, all optional):
 *   AZ_IOT_SU_LOG_LEVEL=<lvl>      trace|debug|info|warn|error|off (default
 *                                   info). The SDK's "su:" and "dps:"
 *                                   protocol lines are emitted at debug.
 *   SU_SIM_FAIL_STEP=<n>     force install_fn to fail at 1-based step n
 *   SU_SIM_HASH_MISMATCH=1   corrupt the synthesized payload (hash failure)
 *   SU_SIM_REBOOT=1          install returns REBOOT_REQUIRED; state is
 *                             persisted and the sample exits. Re-run (without
 *                             this knob) to resume() and finish the workflow.
 *   SU_SIM_DELAY_MS=<ms>     per-download delay so progress is observable
 *   SU_SIM_STATE_FILE=<path> resume blob path (default ./su_sim_state.blob)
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

/* ------------------------------------------------------------------------- */
/* root keys                                                                 */
/* ------------------------------------------------------------------------- */

/*
 * Software updates anchors manifest trust in one or more RSA root public keys. This sample
 * uses az_iot_su_microsoft_root_keys() — Microsoft's published software updates production
 * roots, compiled into the SDK — so manifests signed under those roots
 * verify out of the box. Other issuers require explicitly trusted keys.
 *
 * To accept updates signed by your OWN root instead, build your own
 * az_iot_su_root_key array (kid + big-endian modulus/exponent) and pass it
 * to az_iot_su_client_init() in place of the Microsoft keys.
 */

typedef struct
{
  sample_config config;

  az_iot_certificate_provider_pem certs;
  az_iot_connection_client connection_client;
  az_iot_su_client su_client;

  /* Device identity, kept past init() only so it can be printed. */
  struct su_device_properties
  {
    char* manufacturer;
    char* model;
    char* installed_provider;
    char* installed_name;
    char* installed_version;
  } su_device_properties;

  su_simulation_control simulation_control;

  /* Set by the observers; the SDK reports everything this sample reacts to, so
   * nothing here is polled or inferred. */
  az_iot_connection_state connection_state[AZ_IOT_CONN_SCOPE_COUNT];
  int connection_is_faulted; /* a lifecycle settled at FAULTED: unrecoverable here */
  int check_su_request_abandoned; /* the update check gave up; see on_su_event */
  int su_workflow_active; /* a deployment is in flight */
  int su_workflow_completed; /* one finished and returned to Idle */
  int su_workflow_succeeded; /* ...and it was applied successfully */

} sample_state;

/* The software updates client's memory: update copy, persisted-state record,
 * scratch, message body and device-property strings. Sized for the limits
 * main() sets; static, as it is too large for a stack frame. */
static uint8_t g_su_workspace[AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE];

static void sample_state_destroy(sample_state* s)
{
  az_iot_su_client_deinit(&s->su_client);

  az_iot_connection_client_deinit(&s->connection_client);
  az_iot_certificate_provider_pem_deinit(&s->certs);
  sample_config_release(&s->config);

  free(s->simulation_control.state_file);
  free(s->simulation_control.detached_manifest_file);
  free(s->su_device_properties.manufacturer);
  free(s->su_device_properties.model);
  free(s->su_device_properties.installed_provider);
  free(s->su_device_properties.installed_name);
  free(s->su_device_properties.installed_version);
}

/* Both lifecycles report here. `state` is meaningless without `scope`: a
 * provisioning session that is up says nothing about a hub, and on a
 * provision_only device the hub scope stays IDLE for good. */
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

    /* Says only that the provisioning session came up. The check's answer is
     * an update or AZ_IOT_SU_EVENT_NO_UPDATE. */
    if (scope == AZ_IOT_CONN_SCOPE_DPS && event->state == AZ_IOT_CONN_STATE_CONNECTED)
    {
      printf("Provisioning session up. Running (Ctrl-C to exit)...\n");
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
        /* Idle from ApplyStarted only when the last step applied. */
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
      /* A status report is diagnostic: there is no public call to reissue one
       * and the client reports again at its next reporting point, so it is
       * logged and nothing more. A fetch giving up is what ends this sample --
       * the device asked and will not be told. */
      if (event->operation != AZ_IOT_SU_OP_REPORT_STATUS)
      {
        state->check_su_request_abandoned = 1;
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
      // Used only by automatic ci-pipeline verification of this sample: nothing more arrives on
      // this run. When porting this code to your own application, ignore this call.
      sample_pipeline_checks_request_stop("no update offered");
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
 * @brief Create the certificate provider and the provision_only connection
 * client, observed by on_connection_state_event_received() and building its MQTT client in a
 * static workspace.
 *
 * The reconnection policy is the default from
 * az_iot_connection_client_options_default().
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
  /* Every device-update operation runs on the provisioning session, before the
   * device registers, so this device declares it has no hub: the session is
   * kept up and pumped, registration never runs, and the hub scope stays IDLE.
   * Declared rather than inferred -- a hubless enrollment and a misconfigured
   * one both fail registration the same way, so inferring it would hide real
   * misconfiguration. */
  copts.dps.provision_only = true;
  /* Verifies update manifests and hashes downloaded files. */
#if defined(AZ_IOT_SAMPLE_CRYPTO_OPENSSL)
  copts.crypto = az_iot_crypto_openssl();
#elif defined(AZ_IOT_SAMPLE_CRYPTO_MBEDTLS)
  copts.crypto = az_iot_crypto_mbedtls();
#endif
  /* The adapter builds the provisioning session's MQTT 3.1.1 client in this workspace (this
   * device has no hub session). Limits: sample_utils.h. */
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
  state.simulation_control.state_file = sample_env_copy("SU_SIM_STATE_FILE", "./su_sim_state.blob");
  state.simulation_control.detached_manifest_file
      = sample_env_copy("SU_SIM_DETACHED_MANIFEST_FILE", NULL);
  if (state.simulation_control.state_file == NULL)
  {
    free(state.simulation_control.detached_manifest_file);
    return sample_pipeline_checks_end(1);
  }

  if (sample_config_load(&state.config) != 0)
  {
    free(state.simulation_control.state_file);
    free(state.simulation_control.detached_manifest_file);
    return sample_pipeline_checks_end(1);
  }

  int rc = 1;

  if (initialize_connection_client(&state) != 0)
  {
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

  /* Microsoft's compiled-in software updates production root keys: anchors the trust chain
   * for updates signed by the real Device Update service. */
  size_t root_key_count = 0;
  const az_iot_su_root_key* root_keys = az_iot_su_microsoft_root_keys(&root_key_count);

  /* Compatibility properties: what the service matches a deployed update
   * against. Configurable because a hard-coded value that does not match the
   * imported update is answered "nothing to do" -- indistinguishable from
   * "nothing deployed" unless the device says what it asked with. */
  state.su_device_properties.manufacturer = sample_env_copy("AZ_IOT_SU_MANUFACTURER", "Contoso");
  state.su_device_properties.model = sample_env_copy("AZ_IOT_SU_MODEL", "SU-Sim");
  state.su_device_properties.installed_provider
      = sample_env_copy("AZ_IOT_SU_INSTALLED_PROVIDER", "Contoso");
  state.su_device_properties.installed_name = sample_env_copy("AZ_IOT_SU_INSTALLED_NAME", "SU-Sim");
  state.su_device_properties.installed_version
      = sample_env_copy("AZ_IOT_SU_INSTALLED_VERSION", "1.0.0");
  if (state.su_device_properties.manufacturer == NULL || state.su_device_properties.model == NULL
      || state.su_device_properties.installed_provider == NULL
      || state.su_device_properties.installed_name == NULL
      || state.su_device_properties.installed_version == NULL)
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = state.su_device_properties.manufacturer;
  device_properties.model = state.su_device_properties.model;
  device_properties.installed_update_id.provider = state.su_device_properties.installed_provider;
  device_properties.installed_update_id.name = state.su_device_properties.installed_name;
  device_properties.installed_update_id.version = state.su_device_properties.installed_version;

  /* Named, rather than a bare error out of init(): the cache is fixed
   * and these values now come from the environment. */
  size_t device_properties_needed = az_iot_su_device_properties_buffer_size(&device_properties);
  if (device_properties_needed == 0)
  {
    fprintf(
        stderr,
        "Device properties are invalid or too long. Need 1-%d compatibility "
        "properties (nonempty, unique names; non-NULL values, empty allowed), and "
        "an installed update id that is unset or has nonempty provider, name and "
        "version.\n",
        AZ_IOT_SU_MAX_COMPATIBILITY_PROPERTIES);
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }
  if (device_properties_needed > AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE)
  {
    fprintf(
        stderr,
        "Device properties need %zu bytes of cache; this sample has %zu. Shorten "
        "them or raise limits.device_properties_size.\n",
        device_properties_needed,
        (size_t)AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE);
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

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

  /* Resume any workflow persisted before a (simulated) reboot. A restored
   * state is reported through the observer registered above, which resume()
   * replays into; nothing to resume is not an error. */
  if (az_iot_su_client_resume(&state.su_client) != AZ_IOT_OK)
  {
    fprintf(stderr, "Could not resume the persisted workflow; starting from Idle.\n");
  }

  /* Ask for a day-0 onboarding update. Nothing is fetched unless the
   * application asks: only it knows whether it has a device record yet, and
   * the onboarding route is the one that needs none. A registered device calls
   * az_iot_su_client_request_update() instead; see ../simulated_regular.
   *
   * The timeout bounds how long the CLIENT keeps reissuing this check before
   * giving up and raising AZ_IOT_SU_EVENT_OPERATION_ABANDONED with
   * AZ_IOT_ERR_TIMEOUT. Without it an unservable check -- no device record, no
   * linked hub -- is retried on every do_work() for the life of the client,
   * and looks exactly like "no update available".
   *
   * AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS is the default for an application
   * with no policy of its own. Pass your own value when you have one; 0 is
   * refused, since a check pauses the hub session while it runs. */
  /* Only from Idle: a workflow restored by resume() is finished first, since a
   * check now could deliver a different workflow, which supersedes it. */
  if (az_iot_su_client_get_state(&state.su_client) == AZ_IOT_SU_STATE_IDLE
      && az_iot_su_client_request_onboarding_update(
             &state.su_client, AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS)
          != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  printf(
      "Matched against a deployed update: manufacturer=%s model=%s\n"
      "Reported only (not matched): "
      "installedUpdateId=%s/%s/%s\n",
      state.su_device_properties.manufacturer,
      state.su_device_properties.model,
      state.su_device_properties.installed_provider,
      state.su_device_properties.installed_name,
      state.su_device_properties.installed_version);

  /* The application always opens the connection its feature clients use. On a
   * provision_only device this brings the provisioning session up and stops
   * there; that session IS the connection. */
  if (az_iot_connection_client_open(&state.connection_client) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    return sample_pipeline_checks_end(1);
  }

  /* One loop, from the moment open() returns. Nothing waits for a hub: the
   * update check runs on the provisioning session, so gating it on the hub
   * scope would leave it unissued on a device that has no hub. Both clients
   * are pumped -- the connection delivers, the software updates client advances -- and
   * everything this loop reacts to arrives through the two observers. */
  rc = 0; /* interrupted or asked to reboot is a normal exit */
  while (!sample_is_stop_requested())
  {
    (void)az_iot_connection_client_do_work(&state.connection_client, 50);
    (void)az_iot_su_client_do_work(&state.su_client);

    /* A workflow ran to completion and returned to Idle. After an applied
     * update, report it as installed and ask again: another update may follow
     * it. Otherwise nothing further arrives on this run. */
    if (state.su_workflow_completed)
    {
      state.su_workflow_completed = 0;
      if (state.su_workflow_succeeded && state.simulation_control.applied_valid)
      {
        az_iot_su_device_properties next = { 0 };
        next.manufacturer = state.su_device_properties.manufacturer;
        next.model = state.su_device_properties.model;
        next.installed_update_id.provider = state.simulation_control.applied_provider;
        next.installed_update_id.name = state.simulation_control.applied_name;
        next.installed_update_id.version = state.simulation_control.applied_version;
        if (az_iot_su_client_update_device_properties(&state.su_client, &next) == AZ_IOT_OK
            && az_iot_su_client_request_onboarding_update(
                   &state.su_client, AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS)
                == AZ_IOT_OK)
        {
          printf(
              "Update applied. Installed: %s/%s/%s. Checking for the next one.\n",
              next.installed_update_id.provider,
              next.installed_update_id.name,
              next.installed_update_id.version);
        }
        else
        {
          fprintf(stderr, "Could not record the applied update or ask again.\n");
        }
      }
      else
      {
        printf("Deployment workflow complete. Restart the sample to ask again.\n");
      }
      state.su_workflow_succeeded = 0;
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

    /* The check gave up, so nothing further can arrive for it. The observer
     * has already printed what the service said. */
    if (state.check_su_request_abandoned)
    {
      rc = 1;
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
