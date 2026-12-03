// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* authentication/hub_renew
 *
 * Runtime operational-certificate renewal against a connected MQTTv3 hub
 * (D7). Connects to whichever hub DPS assigns; renewal through send_csr() is
 * MQTTv3-only, so on an MQTTv5 hub the sample reports that and exits non-zero.
 * End to end:
 *   1. Register with DPS with a CSR, connect with the operational certificate DPS
 *      issues, then call az_iot_connection_client_send_csr(); the SDK gets the
 *      CSR from the managed provider.
 *   2. The hub responds in two phases - ACCEPTED (202) then ISSUED (200) with
 *      the new chain - and the SDK stores it in the provider before the
 *      callback.
 *   3. A request the hub session ends under is resubmitted with the same id once
 *      reconnected; 409xxx (still active) is replaced, 412xxx (nothing to
 *      replace) sent again, each under a new id.
 *   4. Apply the renewed cert by reconnecting: close + reopen re-establishes the
 *      session with the new operational identity (a new client certificate
 *      requires a fresh TLS handshake, so the cert is applied on reconnect).
 *
 * Requires the managed provider (OpenSSL 3.0+).
 *
 * Environment:
 *   AZ_IOT_DPS_ID_SCOPE, AZ_IOT_DPS_REGISTRATION_ID
 *   AZ_IOT_CLIENT_CERT, AZ_IOT_CLIENT_KEY, AZ_IOT_TRUSTED_CA  (bootstrap X.509)
 *   AZ_IOT_OPERATIONAL_KEY   (optional; default operational_key.pem)
 *   AZ_IOT_OPERATIONAL_CERT  (optional; default operational_cert.pem)
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "azure/iot/az_iot.h"
/* The MQTT adapter this build of the sample uses (see samples/CMakeLists.txt). */
#if defined(AZ_IOT_SAMPLE_ADAPTER_PAHO)
#include "azure/iot/adapters/az_iot_adapter_paho.h"
#elif defined(AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT)
#include "azure/iot/adapters/az_iot_adapter_az_mqtt.h"
#else
#error "Define AZ_IOT_SAMPLE_ADAPTER_PAHO or AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT"
#endif
#include "az_iot_certificate_provider_managed.h"

#include "sample_utils.h"

/** @brief Renewal requests sent at most, the first included. */
#define SAMPLE_RENEW_ATTEMPTS 4

typedef struct
{
  az_iot_connection_state conn_state;
  int provisioning_faulted;
  int csr_done;
  az_iot_result csr_status;
  int32_t csr_service_code;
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

static void on_csr_event(const az_iot_csr_event* evt, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  switch (evt->kind)
  {
    case AZ_IOT_CSR_ACCEPTED:
      fprintf(stderr, "[hub_renew] hub accepted CSR; signing in progress\n");
      break;
    case AZ_IOT_CSR_ISSUED:
      fprintf(
          stderr,
          "[hub_renew] renewed chain issued: %zu cert(s), store: %s\n",
          evt->issued ? evt->issued->count : (size_t)0,
          az_iot_result_to_string(evt->store_status));
      ctx->csr_status = evt->store_status;
      ctx->csr_done = 1;
      break;
    case AZ_IOT_CSR_FAILED:
    default:
      fprintf(
          stderr,
          "[hub_renew] CSR failed: status=%d service_code=%d retry_after=%us "
          "credential_error=%s credential_message=%s tracking_id=%s\n",
          (int)evt->status,
          (int)evt->service_code,
          evt->retry_after_s,
          evt->credential_error,
          evt->credential_message,
          evt->tracking_id);
      ctx->csr_status = evt->status;
      ctx->csr_service_code = evt->service_code;
      ctx->csr_done = 1;
      break;
  }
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
  az_iot_certificate_provider_managed provider = { 0 };
  az_iot_connection_client connection_client = { 0 };

  az_iot_certificate_provider_managed_options mopts
      = az_iot_certificate_provider_managed_options_default();
  mopts.bootstrap_cert_pem_path = config.cert;
  mopts.bootstrap_key_pem_path = config.key;
  mopts.trusted_ca_pem_path = config.ca;
  mopts.operational_key_pem_path = op_key;
  mopts.operational_cert_pem_path = op_cert;
  mopts.key_type = AZ_IOT_MANAGED_KEY_EC_P256;
  if (az_iot_certificate_provider_managed_init(&provider, &mopts) != AZ_IOT_OK)
  {
    fprintf(stderr, "[hub_renew] managed provider init failed\n");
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
  /* The hub accepts the issued certificate only for a device DPS registered with a CSR. */
  copts.dps.request_operational_certificate = true;
  AZ_IOT_CSR_PAYLOAD_STORAGE(csr_payload_buf);
  copts.csr_payload_buffer = az_span_create(csr_payload_buf, sizeof(csr_payload_buf));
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

  az_iot_hub_profile hub_profile = { 0 };
  if (user_ctx.conn_state == AZ_IOT_CONN_STATE_CONNECTED
      && az_iot_connection_client_get_hub_profile(&connection_client, &hub_profile) == AZ_IOT_OK
      && hub_profile.connection_profile != AZ_IOT_CONNECTION_PROFILE_MQTT_V3)
  {
    /* send_csr() is MQTTv3-only and returns AZ_IOT_ERR_NOT_SUPPORTED here. */
    fprintf(stderr, "[hub_renew] runtime renewal is not available on this hub generation\n");
  }
  else if (user_ctx.conn_state == AZ_IOT_CONN_STATE_CONNECTED)
  {
    /* Request renewal; the SDK gets the CSR from the provider. The sample names the request so
     * that it can resubmit it (az_iot_connection_client_send_csr()). */
    char request_id[32];
    unsigned request_base = (unsigned)time(NULL);
    (void)snprintf(request_id, sizeof(request_id), "%08x-0", request_base);
    const char* replace = NULL;
    for (int attempt = 1; attempt <= SAMPLE_RENEW_ATTEMPTS; ++attempt)
    {
      connect_end_ms = sample_now_ms() + SAMPLE_CONNECT_TIMEOUT_MS;
      while (user_ctx.conn_state != AZ_IOT_CONN_STATE_CONNECTED
             && user_ctx.conn_state != AZ_IOT_CONN_STATE_FAULTED
             && sample_now_ms() < connect_end_ms)
      {
        (void)az_iot_connection_client_do_work(&connection_client, 50);
      }
      /* Only this request's result drives the recovery below. */
      user_ctx.csr_done = 0;
      user_ctx.csr_status = AZ_IOT_OK;
      user_ctx.csr_service_code = 0;
      if (user_ctx.conn_state != AZ_IOT_CONN_STATE_CONNECTED
          || az_iot_connection_client_send_csr(
                 &connection_client, request_id, replace, on_csr_event, &user_ctx)
              != AZ_IOT_OK)
      {
        break;
      }
      for (int i = 0; i < 1200 && !user_ctx.csr_done; ++i)
      {
        (void)az_iot_connection_client_do_work(&connection_client, 50);
      }
      int32_t service_status = user_ctx.csr_service_code / 1000;
      if (!user_ctx.csr_done || user_ctx.csr_status == AZ_IOT_OK
          || attempt == SAMPLE_RENEW_ATTEMPTS)
      {
        break;
      }
      /* A lost session: the same request (id and replace), once reconnected. */
      if (user_ctx.csr_status != AZ_IOT_ERR_NOT_CONNECTED)
      {
        if (service_status != 409 && service_status != 412)
        {
          break;
        }
        /* 409: an earlier request is still active, so replace it; 412: it ended, so send again.
         * A new id, so a late response to the earlier request is ignored. */
        replace = service_status == 409 ? "*" : NULL;
        (void)snprintf(request_id, sizeof(request_id), "%08x-%d", request_base, attempt);
      }
      fprintf(stderr, "[hub_renew] resubmitting renewal %s\n", request_id);
    }
  }

  /* Apply the renewed certificate. The SDK stored it in the provider, which flips load() to the
   * OPERATIONAL identity; a new client certificate needs a fresh TLS handshake, so we close and
   * reopen. The reopen's hub connection loads the OPERATIONAL identity first and thus reconnects
   * with the renewed cert. (A production device that already knows its hub could reconnect to it
   * directly instead of re-provisioning.) */
  if (user_ctx.csr_done && user_ctx.csr_status == AZ_IOT_OK)
  {
    fprintf(stderr, "[hub_renew] renewal complete; reconnecting to apply the new certificate\n");

    az_iot_connection_client_close(&connection_client);
    for (int i = 0; i < 100 && user_ctx.conn_state != AZ_IOT_CONN_STATE_IDLE; ++i)
    {
      (void)az_iot_connection_client_do_work(&connection_client, 50);
    }

    if (az_iot_connection_client_open(&connection_client) == AZ_IOT_OK)
    {
      connect_end_ms = sample_now_ms() + SAMPLE_CONNECT_TIMEOUT_MS;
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
        fprintf(stderr, "[hub_renew] reconnected with the renewed operational certificate\n");
        rc = 0;
      }
    }
  }

  az_iot_connection_client_close(&connection_client);
  for (int i = 0; i < 100 && user_ctx.conn_state != AZ_IOT_CONN_STATE_IDLE; ++i)
  {
    (void)az_iot_connection_client_do_work(&connection_client, 50);
  }

cleanup:
  az_iot_connection_client_deinit(&connection_client);
  az_iot_certificate_provider_managed_deinit(&provider);
  free(op_key);
  free(op_cert);
  sample_config_release(&config);
  // Used only by automatic ci-pipeline verification of this sample.
  // When porting this code to your own application, please ignore this call or return the value
  // directly.
  return sample_pipeline_checks_end(rc);
}
