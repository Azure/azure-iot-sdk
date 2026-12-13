// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* mqttv5/twin_get_patch - sample.
 *
 * Issue a twin GET and a reported-properties PATCH against an MQTTv5
 * hub over MQTT v5. An application that must serve either hub generation picks
 * at runtime -- see unified/twin_get_patch.
 *
 * The client is created before the connection opens, because
 * az_iot_mqttv5_twin_client_init() records the generation it needs rather than
 * reading one off a live connection. A sample that served both generations
 * could not do that: it would have to wait for CONNECTED, read the resolved
 * profile, and only then build the right client -- and rebuild it whenever a
 * reconnect landed on the other generation.
 *
 * The hub leg is MQTT v5, but the DPS leg is still v3.1.1: the adapter builds
 * an MQTT v3.1.1 client to provision, then an MQTT v5 one for the hub.
 *
 * Two things differ from MQTTv3 beyond the client type, and both are protocol
 * rather than API taste:
 *
 *   - GET returns the desired and reported sections separately, each with its
 *     own authoritative version, so it has its own callback shape.
 *   - PATCH reports the service's verdict as well as a transport status. A
 *     patch can complete and still be refused -- another writer moved the
 *     version first -- so a run is only successful when the verdict is OK.
 *
 * Provision via DPS, open, GET + PATCH, close. DPS is handled internally by the
 * connection client when dps.id_scope is set.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "azure/iot/az_iot.h"
/* The MQTT adapter this build of the sample uses (see samples/CMakeLists.txt). */
#if defined(AZ_IOT_SAMPLE_ADAPTER_PAHO)
#include "azure/iot/adapters/az_iot_adapter_paho.h"
#elif defined(AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT)
#include "azure/iot/adapters/az_iot_adapter_az_mqtt.h"
#else
#error "Define AZ_IOT_SAMPLE_ADAPTER_PAHO or AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT"
#endif

#include "sample_utils.h"

/** @brief Twin requests the sample holds at once: a GET and a reported patch. */
#define SAMPLE_TWIN_MAX_PENDING_REQUESTS 2

typedef struct
{
  sample_config config;
  az_iot_certificate_provider_pem certs;
  az_iot_connection_client connection_client;
  az_iot_mqttv5_twin_client twin;
  /* The twin client's requests: the sample has at most a GET and a patch in flight. */
  uint8_t
      twin_workspace[AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(SAMPLE_TWIN_MAX_PENDING_REQUESTS)];
  int twin_initialized;
} sample_state;

static void sample_state_destroy(sample_state* s)
{
  if (s->twin_initialized)
  {
    az_iot_mqttv5_twin_client_deinit(&s->twin);
    s->twin_initialized = 0;
  }
  az_iot_connection_client_deinit(&s->connection_client);
  az_iot_certificate_provider_pem_deinit(&s->certs);
  sample_config_release(&s->config);
}

typedef struct
{
  az_iot_connection_state conn_state;
  /* A rejected assignment faults the PROVISIONING lifecycle, not the hub one,
   * so the hub state alone never settles and the wait below would run to its
   * full length for a failure already decided. */
  int provisioning_faulted;
  int get_done;
  int patch_done;
  int desired_count;
  az_iot_result get_status;
  az_iot_result patch_status;
  /* The service's verdict, which is separate from patch_status: the exchange
   * can complete (AZ_IOT_OK) while the write itself is refused. */
  az_iot_mqttv5_twin_patch_status patch_verdict;
  uint64_t patch_version;
} user_context;

/* A reported patch is framed into protobuf before it goes out, and the SDK does
 * not allocate, so the application supplies the scratch for it. */
static uint8_t s_twin_encode_buffer[256];
/* Desired patches that arrive while the twin client fetches the desired state. */
static uint8_t s_twin_desired_patch_buffer[AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_SIZE(128)];

static void on_conn_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;

  /* The provisioning lifecycle reports on its own scope. It is watched only
   * for its terminal state: this sample pins one generation, and an assignment
   * to the other is rejected there -- the hub lifecycle never leaves IDLE, so
   * a hub-only observer would wait out the whole connect budget for a failure
   * that has already been decided. */
  if (event->scope == AZ_IOT_CONN_SCOPE_DPS)
  {
    if (event->state == AZ_IOT_CONN_STATE_FAULTED)
    {
      ctx->provisioning_faulted = 1;
      if (event->reason == AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH)
      {
        printf("Provisioned to an MQTTv3 hub; this MQTTv5-only sample cannot serve it. "
               "Use the unified twin_get_patch sample.\n");
      }
    }
    return;
  }

  /* Hub lifecycle: what the GET and PATCH below actually wait on. */
  ctx->conn_state = event->state;
}

/* A SNAPSHOT replaces local desired state; a PATCH merges onto it. */
static void on_desired(
    az_iot_mqttv5_twin_desired_kind kind,
    uint64_t version,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  ctx->desired_count++;
  printf(
      "twin desired %s (version %llu): %.*s\n",
      kind == AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT ? "snapshot" : "patch",
      (unsigned long long)version,
      (int)payload_len,
      (const char*)payload);
}

/* mqttv5 returns the two twin sections separately, each with its own
 * authoritative version. */
static void on_get(az_iot_result status, const az_iot_mqttv5_twin_state* twin, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  ctx->get_status = status;
  ctx->get_done = 1;
  if (status == AZ_IOT_OK && twin)
  {
    printf(
        "twin GET desired (version %llu): %.*s\n",
        (unsigned long long)twin->desired.version,
        (int)twin->desired.payload_len,
        twin->desired.payload ? (const char*)twin->desired.payload : "");
    printf(
        "twin GET reported (version %llu): %.*s\n",
        (unsigned long long)twin->reported.version,
        (int)twin->reported.payload_len,
        twin->reported.payload ? (const char*)twin->reported.payload : "");
  }
}

/* mqttv5 reports the service's verdict rather than just a version: a patch can
 * complete yet be refused, when another writer moved the version first. */
static void on_patch(
    az_iot_result status,
    const az_iot_mqttv5_twin_patch_result* result,
    void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  ctx->patch_status = status;
  ctx->patch_verdict = result ? result->status : AZ_IOT_MQTTV5_TWIN_PATCH_UNSPECIFIED;
  ctx->patch_version = result ? result->version : 0;
  ctx->patch_done = 1;
  if (status == AZ_IOT_OK && result && result->status != AZ_IOT_MQTTV5_TWIN_PATCH_OK)
  {
    printf(
        "twin patch refused (status %d, current version %llu)\n",
        (int)result->status,
        (unsigned long long)result->version);
  }
}

int main(void)
{
  // Used only by automatic ci-pipeline verification of this sample.
  // When porting this code to your own application, please ignore this call.
  sample_pipeline_checks_begin();
  az_iot_log_sink log = sample_log_sink(AZ_IOT_LOG_LEVEL_INFO);
  az_iot_log_set_global_sink(&log);

  sample_state state = { 0 };
  if (sample_config_load(&state.config) != 0)
  {
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }

  int rc = 1;
  user_context user_ctx = { 0 };

  /* Certificate provider */
  az_iot_certificate_provider_pem_options pem = az_iot_certificate_provider_pem_options_default();
  pem.trusted_ca_pem_path = state.config.ca;
  pem.client_cert_pem_path = state.config.cert;
  pem.client_key_pem_path = state.config.key;

  if (az_iot_certificate_provider_pem_init(&state.certs, &pem) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }

  /* Connection client (DPS provisioning is internal) */
  /* Memory for the connection client's entries, sized for the default limits. */
  static uint8_t connection_workspace[AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE];
  az_iot_connection_client_options copts = az_iot_connection_client_options_default();
  copts.workspace = connection_workspace;
  copts.workspace_size = sizeof(connection_workspace);
  copts.dps.id_scope = state.config.id_scope;
  copts.dps.registration_id = state.config.reg_id;
  copts.dps.global_endpoint = state.config.dps_global_endpoint; /* NULL: the global default */
  copts.certificate_provider = &state.certs.base;
  /* The adapter builds each session's MQTT client in this workspace, one at a time: MQTT 3.1.1
   * for DPS, MQTT 5 for the MQTTv5 hub. Limits: sample_utils.h. */
  static uint8_t mqtt_workspace[SAMPLE_MQTT_WORKSPACE_SIZE];
#if defined(AZ_IOT_SAMPLE_ADAPTER_PAHO)
  copts.mqtt_adapter = az_iot_paho_get_adapter();
#elif defined(AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT)
  copts.mqtt_adapter = az_iot_az_mqtt_get_adapter();
#endif
  copts.mqtt_limits = SAMPLE_MQTT_LIMITS;
  copts.mqtt_workspace = mqtt_workspace;
  copts.mqtt_workspace_size = sizeof(mqtt_workspace);

  if (az_iot_connection_client_init(&state.connection_client, &copts) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }
  az_iot_connection_client_add_state_observer(&state.connection_client, on_conn_state, &user_ctx);

  /* Before open(): this records the generation the sample needs, so an
   * assignment to the other one is refused rather than discovered later. */
  if (az_iot_mqttv5_twin_client_init(
          &state.twin,
          &state.connection_client,
          &(az_iot_mqttv5_twin_client_options){
              .limits = { .max_pending_requests = SAMPLE_TWIN_MAX_PENDING_REQUESTS },
              .workspace = state.twin_workspace,
              .workspace_size = sizeof(state.twin_workspace),
              .desired_updates = true,
              .desired_patch_buffer = AZ_SPAN_FROM_BUFFER(s_twin_desired_patch_buffer) })
      != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }
  state.twin_initialized = 1;

  if (az_iot_mqttv5_twin_client_set_desired_handler(&state.twin, on_desired, &user_ctx)
      != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }
  if (az_iot_mqttv5_twin_client_set_encode_buffer(
          &state.twin, AZ_SPAN_FROM_BUFFER(s_twin_encode_buffer))
      != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }

  /* Open (internally provisions via DPS then connects to assigned hub) */
  if (az_iot_connection_client_open(&state.connection_client) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }

  uint64_t connect_end_ms = sample_now_ms() + SAMPLE_CONNECT_TIMEOUT_MS;
  while (user_ctx.conn_state != AZ_IOT_CONN_STATE_CONNECTED && sample_now_ms() < connect_end_ms)
  {
    (void)az_iot_connection_client_do_work(&state.connection_client, 50);
    if (user_ctx.conn_state == AZ_IOT_CONN_STATE_FAULTED || user_ctx.provisioning_faulted)
    {
      break;
    }
  }

  if (user_ctx.conn_state == AZ_IOT_CONN_STATE_CONNECTED)
  {
    /* The return is the send/queue status; the twin data arrives
     * asynchronously via on_get / on_patch, checked below. */
    static const uint8_t patch[] = "{\"sample\":\"hello\"}";
    az_iot_result get_rc = az_iot_mqttv5_twin_client_get(&state.twin, on_get, &user_ctx);
    az_iot_result patch_rc = az_iot_mqttv5_twin_client_patch_reported(
        &state.twin, patch, sizeof(patch) - 1, on_patch, &user_ctx);
    (void)get_rc;
    (void)patch_rc;

    /* Pump until both responses arrive */
    for (int i = 0; i < 600 && (!user_ctx.get_done || !user_ctx.patch_done); ++i)
    {
      (void)az_iot_connection_client_do_work(&state.connection_client, 50);
    }

    /* A refused write is a failed sample run: the exchange completing is not
     * the same as the twin being updated. */
    if (user_ctx.get_done && user_ctx.get_status == AZ_IOT_OK && user_ctx.patch_done
        && user_ctx.patch_status == AZ_IOT_OK
        && user_ctx.patch_verdict == AZ_IOT_MQTTV5_TWIN_PATCH_OK)
    {
      rc = 0;
    }

    printf(
        "twin_get:       done=%d status=%s\n",
        user_ctx.get_done,
        az_iot_result_to_string(user_ctx.get_status));
    printf(
        "patch_reported: done=%d status=%s verdict=%d version=%llu\n",
        user_ctx.patch_done,
        az_iot_result_to_string(user_ctx.patch_status),
        (int)user_ctx.patch_verdict,
        (unsigned long long)user_ctx.patch_version);
  }

  /* Close connection */
  az_iot_connection_client_close(&state.connection_client);

  for (int i = 0; i < 100 && user_ctx.conn_state != AZ_IOT_CONN_STATE_IDLE; ++i)
  {
    (void)az_iot_connection_client_do_work(&state.connection_client, 50);
  }

  sample_state_destroy(&state);

  // Used only by automatic ci-pipeline verification of this sample.
  // When porting this code to your own application, please ignore this call or return the value
  // directly.
  return sample_pipeline_checks_end(rc);
}
