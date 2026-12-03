// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* authentication/custom_certificate_provider
 *
 * The COMPLETE, app-owned certificate-provider path (vs. the shipped "managed"
 * provider used by dps_csr_managed). It wires sample_cert_provider - a real
 * az_iot_certificate_provider implemented next to this file with OpenSSL CSR
 * issuance - into a full DPS CSR
 * enrollment: authenticate to DPS with the bootstrap identity, send a real
 * PKCS#10 CSR, persist the issued operational chain, and connect to the assigned
 * hub with the OPERATIONAL identity.
 *
 * Use this as the copy-paste starting point for integrating your own crypto.
 *
 * Environment:
 *   AZ_IOT_DPS_ID_SCOPE, AZ_IOT_DPS_REGISTRATION_ID
 *   AZ_IOT_CLIENT_CERT, AZ_IOT_CLIENT_KEY, AZ_IOT_TRUSTED_CA  (bootstrap X.509)
 *   AZ_IOT_OPERATIONAL_KEY   (optional; default operational_key.pem)
 *   AZ_IOT_OPERATIONAL_CERT  (optional; default operational_cert.pem)
 */
#include <stdio.h>
#include <stdlib.h>

#include "azure/iot/az_iot.h"
/* The MQTT adapter this build of the sample uses (see samples/CMakeLists.txt). */
#if defined(AZ_IOT_SAMPLE_ADAPTER_PAHO)
#include "azure/iot/adapters/az_iot_adapter_paho.h"
#elif defined(AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT)
#include "azure/iot/adapters/az_iot_adapter_az_mqtt.h"
#else
#error "Define AZ_IOT_SAMPLE_ADAPTER_PAHO or AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT"
#endif

#include "sample_cert_provider.h"
#include "sample_utils.h"

typedef struct
{
  az_iot_connection_state conn_state;
  int provisioning_faulted;
  int issued;
} user_context;

static void on_conn_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  /* A rejected assignment or a failed registration faults the provisioning
   * lifecycle and leaves the hub IDLE, so the wait below must watch for it. */
  if (event->scope == AZ_IOT_CONN_SCOPE_DPS)
  {
    if (event->state == AZ_IOT_CONN_STATE_FAULTED)
    {
      ((user_context*)user_ctx)->provisioning_faulted = 1;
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

  az_iot_connection_state s = event->state;
  az_iot_result reason = event->reason;
  (void)reason;
  ((user_context*)user_ctx)->conn_state = s;
}

static void on_operational_cert(
    const az_iot_issued_certificate* issued,
    az_iot_result store_result,
    void* user_ctx)
{
  ((user_context*)user_ctx)->issued = (store_result == AZ_IOT_OK);
  fprintf(
      stderr,
      "[custom_cert] operational certificate issued: %zu cert(s) in chain, store: %s\n",
      issued ? issued->count : (size_t)0,
      az_iot_result_to_string(store_result));
}

int main(void)
{
  // Used only by automatic ci-pipeline verification of this sample.
  // When porting this code to your own application, please ignore this call.
  sample_pipeline_checks_begin();
  az_iot_log_sink log = sample_log_sink(AZ_IOT_LOG_LEVEL_INFO);
  az_iot_log_set_global_sink(&log);

  sample_config config = { 0 };
  if (sample_config_load(&config) != 0)
  {
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }

  char* op_key = sample_env_copy("AZ_IOT_OPERATIONAL_KEY", "operational_key.pem");
  char* op_cert = sample_env_copy("AZ_IOT_OPERATIONAL_CERT", "operational_cert.pem");

  int rc = 1;
  user_context user_ctx = { 0 };
  sample_cert_provider provider = { 0 };
  az_iot_connection_client connection_client = { 0 };

  sample_cert_provider_options popts = {
    .bootstrap_cert_path = config.cert,
    .bootstrap_key_path = config.key,
    .trusted_ca_path = config.ca,
    .operational_key_path = op_key,
    .operational_cert_path = op_cert,
  };
  if (sample_cert_provider_init(&provider, &popts) != AZ_IOT_OK)
  {
    fprintf(stderr, "[custom_cert] provider init failed\n");
    goto cleanup;
  }

  /* Memory for the connection client's entries, sized for the default limits. */
  static uint8_t connection_workspace[AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE];
  az_iot_connection_client_options copts = az_iot_connection_client_options_default();
  copts.workspace = connection_workspace;
  copts.workspace_size = sizeof(connection_workspace);
  copts.dps.id_scope = config.id_scope;
  copts.dps.registration_id = config.reg_id;
  copts.dps.global_endpoint = config.dps_global_endpoint; /* NULL: the global default */
  copts.certificate_provider = &provider.base;
  AZ_IOT_CSR_PAYLOAD_STORAGE(csr_payload_buf);
  copts.csr_payload_buffer = az_span_create(csr_payload_buf, sizeof(csr_payload_buf));
  copts.dps.request_operational_certificate = true; /* opt in to CSR enrollment */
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

  if (az_iot_connection_client_init(&connection_client, &copts) != AZ_IOT_OK)
  {
    goto cleanup;
  }

  az_iot_connection_client_add_state_observer(&connection_client, on_conn_state, &user_ctx);
  az_iot_connection_client_set_operational_cert_callback(
      &connection_client, on_operational_cert, &user_ctx);

  if (az_iot_connection_client_open(&connection_client) != AZ_IOT_OK)
  {
    goto cleanup;
  }

  uint64_t connect_end_ms = sample_now_ms() + SAMPLE_CONNECT_TIMEOUT_MS;
  while (user_ctx.conn_state != AZ_IOT_CONN_STATE_CONNECTED && sample_now_ms() < connect_end_ms)
  {
    (void)az_iot_connection_client_do_work(&connection_client, 50);
    if (user_ctx.conn_state == AZ_IOT_CONN_STATE_FAULTED || user_ctx.provisioning_faulted)
    {
      break;
    }
  }

  if (user_ctx.conn_state == AZ_IOT_CONN_STATE_CONNECTED)
  {
    az_iot_hub_profile hub_profile;
    if (az_iot_connection_client_get_hub_profile(&connection_client, &hub_profile) == AZ_IOT_OK)
    {
      printf(
          "Hub profile: %s\n", az_iot_connection_profile_to_string(hub_profile.connection_profile));
    }
    fprintf(
        stderr,
        "[custom_cert] connected with %s identity\n",
        user_ctx.issued ? "operational" : "bootstrap");
    rc = 0;
  }

  az_iot_connection_client_close(&connection_client);
  for (int i = 0; i < 100 && user_ctx.conn_state != AZ_IOT_CONN_STATE_IDLE; ++i)
  {
    (void)az_iot_connection_client_do_work(&connection_client, 50);
  }

cleanup:
  az_iot_connection_client_deinit(&connection_client);
  sample_cert_provider_deinit(&provider);
  free(op_key);
  free(op_cert);
  sample_config_release(&config);
  // Used only by automatic ci-pipeline verification of this sample.
  // When porting this code to your own application, please ignore this call or return the value
  // directly.
  return sample_pipeline_checks_end(rc);
}
