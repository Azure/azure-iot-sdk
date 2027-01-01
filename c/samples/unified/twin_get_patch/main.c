// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* unified/twin_get_patch - sample.
 *
 * Issue a twin GET and a reported-properties PATCH on every connect, for ~60
 * seconds once connected, on whichever hub DPS assigns: MQTTv3 or MQTTv5,
 * including after the device is moved to a hub of the other generation. The
 * MQTTv5-only route is mqttv5/twin_get_patch. Same shape as unified/telemetry:
 * build for an assumed generation before open(), rebuild when DPS assigns the
 * other one.
 *
 * The two twin clients differ in protocol, not only in type, so each has its
 * own callbacks:
 *
 *   - GET: MQTTv3 returns one document; MQTTv5 returns the desired and reported
 *     sections separately, each with its own authoritative version.
 *   - PATCH: MQTTv3 reports the new version; MQTTv5 also reports the service's
 *     verdict. An MQTTv5 patch can complete and still be refused -- another writer
 *     moved the version first -- so a run only succeeds when the verdict is OK.
 *   - The MQTTv5 client frames patches into protobuf in an application-supplied
 *     buffer, and needs its own do_work() in the pump.
 *
 * DPS is handled internally by the connection client when dps.id_scope is set.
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

/** @brief How long the sample runs once connected. */
#define SAMPLE_RUN_MS 60000u

typedef struct
{
  sample_config config;
  az_iot_certificate_provider_pem certs;
  az_iot_connection_client connection_client;
  /* Only the one matching `profile` is ever initialized. */
  az_iot_mqttv3_twin_client mqttv3;
  az_iot_mqttv5_twin_client mqttv5;
  /* The requests of whichever client is initialized, for the default limits. */
  uint8_t twin_workspace
      [AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE
               > AZ_IOT_MQTTV3_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE
           ? AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE
           : AZ_IOT_MQTTV3_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE];
  az_iot_connection_profile profile;
  int twin_initialized;
} sample_state;

typedef struct
{
  az_iot_connection_state conn_state;
  int connected_count;
  int faulted; /* terminal: nothing this sample can do about it */
  int rebuild; /* DPS assigned `assigned_profile`; rebuild for it */
  az_iot_connection_profile assigned_profile;
  int get_done;
  int patch_done;
  int desired_count;
  az_iot_result get_status;
  az_iot_result patch_status;
  /* MQTTv5 only: the service's verdict, separate from patch_status. MQTTv3 has
   * none, so its patch sets it to OK once the exchange completes. */
  az_iot_mqttv5_twin_patch_status patch_verdict;
  uint64_t patch_version;
} user_context;

static void clients_destroy(sample_state* s)
{
  if (!s->twin_initialized)
  {
    return;
  }
  if (s->profile == AZ_IOT_CONNECTION_PROFILE_MQTT_V5)
  {
    az_iot_mqttv5_twin_client_deinit(&s->mqttv5);
  }
  else
  {
    az_iot_mqttv3_twin_client_deinit(&s->mqttv3);
  }
  s->twin_initialized = 0;
}

static void sample_state_destroy(sample_state* s)
{
  clients_destroy(s);
  az_iot_connection_client_deinit(&s->connection_client);
  az_iot_certificate_provider_pem_deinit(&s->certs);
  sample_config_release(&s->config);
}

/* MQTTv5 frames a reported patch into protobuf before it goes out, and the SDK does
 * not allocate, so the application supplies the scratch for it. */
static uint8_t s_twin_encode_buffer[256];
/* Desired patches that arrive while the mqttv5 twin client fetches the desired state. */
static uint8_t s_twin_desired_patch_buffer[AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_SIZE(128)];

static void on_conn_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;

  /* Only record it: feature clients must not be destroyed from inside the
   * callback, which runs nested in do_work(). */
  if (event->state == AZ_IOT_CONN_STATE_FAULTED
      && event->reason == AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH && event->profile != NULL)
  {
    ctx->assigned_profile = event->profile->connection_profile;
    ctx->rebuild = 1;
    return;
  }

  if (event->state == AZ_IOT_CONN_STATE_FAULTED)
  {
    ctx->faulted = 1;
    /* DPS assigned a hub generation newer than this SDK. */
    if (event->reason == AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED && event->profile != NULL)
    {
      printf(
          "Unsupported hub generation \"%s\"%s. Upgrade the SDK.\n",
          event->profile->connection_profile_raw != NULL ? event->profile->connection_profile_raw
                                                         : "(none)",
          event->profile->connection_profile_raw_truncated ? " (truncated)" : "");
    }
  }

  /* The provisioning lifecycle reports on its own scope; only the hub one says
   * whether the feature client can work. */
  if (event->scope == AZ_IOT_CONN_SCOPE_HUB)
  {
    if (event->state == AZ_IOT_CONN_STATE_CONNECTED)
    {
      ctx->connected_count++;
    }
    ctx->conn_state = event->state;
  }
}

/* ---- MQTTv3 (mqttv3) callbacks ---------------------------------------------- */

static void on_desired_mqttv3(
    const uint8_t* patch,
    size_t patch_len,
    uint64_t version,
    void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  ctx->desired_count++;
  printf(
      "twin desired (version %llu): %.*s\n",
      (unsigned long long)version,
      (int)patch_len,
      (const char*)patch);
}

static void on_get_mqttv3(az_iot_result status, const uint8_t* body, size_t len, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  ctx->get_status = status;
  ctx->get_done = 1;
  if (status == AZ_IOT_OK)
  {
    printf("twin GET: %.*s\n", (int)len, (const char*)body);
  }
}

static void on_patch_mqttv3(az_iot_result status, uint64_t version, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  ctx->patch_status = status;
  ctx->patch_verdict = AZ_IOT_MQTTV5_TWIN_PATCH_OK;
  ctx->patch_version = version;
  ctx->patch_done = 1;
}

/* ---- MQTTv5 (mqttv5) callbacks -------------------------------------------------- */

/* A SNAPSHOT replaces local desired state; a PATCH merges onto it. */
static void on_desired_mqttv5(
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

static void on_get_mqttv5(
    az_iot_result status,
    const az_iot_mqttv5_twin_state* twin,
    void* user_ctx)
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

static void on_patch_mqttv5(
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

/* Pins the connection to `profile`: an assignment to the other generation is
 * then refused with AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH. */
static az_iot_result clients_build(
    sample_state* s,
    az_iot_connection_profile profile,
    user_context* ctx)
{
  az_iot_result result;
  switch (profile)
  {
    case AZ_IOT_CONNECTION_PROFILE_MQTT_V5:
      result = az_iot_mqttv5_twin_client_init(
          &s->mqttv5,
          &s->connection_client,
          &(az_iot_mqttv5_twin_client_options){
              .workspace = s->twin_workspace,
              .workspace_size = sizeof(s->twin_workspace),
              .desired_updates = true,
              .desired_patch_buffer = AZ_SPAN_FROM_BUFFER(s_twin_desired_patch_buffer) });
      if (result != AZ_IOT_OK)
      {
        return result;
      }
      s->profile = profile;
      s->twin_initialized = 1;
      result = az_iot_mqttv5_twin_client_set_encode_buffer(
          &s->mqttv5, AZ_SPAN_FROM_BUFFER(s_twin_encode_buffer));
      if (result == AZ_IOT_OK)
      {
        result = az_iot_mqttv5_twin_client_set_desired_handler(&s->mqttv5, on_desired_mqttv5, ctx);
      }
      return result;
    case AZ_IOT_CONNECTION_PROFILE_MQTT_V3:
      result = az_iot_mqttv3_twin_client_init(
          &s->mqttv3,
          &s->connection_client,
          &(az_iot_mqttv3_twin_client_options){ .workspace = s->twin_workspace,
                                                .workspace_size = sizeof(s->twin_workspace) });
      if (result != AZ_IOT_OK)
      {
        return result;
      }
      s->profile = profile;
      s->twin_initialized = 1;
      return az_iot_mqttv3_twin_client_set_desired_handler(&s->mqttv3, on_desired_mqttv3, ctx);
    case AZ_IOT_CONNECTION_PROFILE_UNKNOWN:
    default:
      return AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED;
  }
}

/* One pump step: the connection also drives the twin clients' timeouts. */
static void pump(sample_state* s, uint32_t timeout_ms)
{
  (void)az_iot_connection_client_do_work(&s->connection_client, timeout_ms);
}

/* GET + PATCH, answered through the callbacks. A request that was never queued
 * has no callback coming, so it completes here. */
static void start_round(sample_state* s, user_context* ctx)
{
  static const uint8_t patch[] = "{\"sample\":\"hello\"}";
  az_iot_result get_rc;
  az_iot_result patch_rc;

  ctx->get_done = 0;
  ctx->patch_done = 0;
  if (s->profile == AZ_IOT_CONNECTION_PROFILE_MQTT_V5)
  {
    get_rc = az_iot_mqttv5_twin_client_get(&s->mqttv5, on_get_mqttv5, ctx);
    patch_rc = az_iot_mqttv5_twin_client_patch_reported(
        &s->mqttv5, patch, sizeof(patch) - 1, on_patch_mqttv5, ctx);
  }
  else
  {
    get_rc = az_iot_mqttv3_twin_client_get(&s->mqttv3, on_get_mqttv3, ctx);
    patch_rc = az_iot_mqttv3_twin_client_patch_reported(
        &s->mqttv3, patch, sizeof(patch) - 1, on_patch_mqttv3, ctx);
  }
  if (get_rc != AZ_IOT_OK)
  {
    ctx->get_status = get_rc;
    ctx->get_done = 1;
  }
  if (patch_rc != AZ_IOT_OK)
  {
    ctx->patch_status = patch_rc;
    ctx->patch_done = 1;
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

  /* Connection client (DPS provisioning is internal). The default reconnection
   * and identity recovery policies keep the device reconnecting on its own. */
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

  if (az_iot_connection_client_init(&state.connection_client, &copts) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }
  az_iot_connection_client_add_state_observer(&state.connection_client, on_conn_state, &user_ctx);

  /* Assume a generation until DPS says otherwise; see unified/telemetry. */
  if (clients_build(&state, AZ_IOT_CONNECTION_PROFILE_MQTT_V3, &user_ctx) != AZ_IOT_OK
      || az_iot_connection_client_open(&state.connection_client) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }

  sample_run_deadline run_deadline;
  sample_run_deadline_start(&run_deadline, SAMPLE_RUN_MS);
  int rounds = 0; /* connects already served */
  int round_active = 0;
  int rounds_ok = 0;
  int rounds_failed = 0;
  while (!user_ctx.faulted
         && sample_run_deadline_has_time_left(
             &run_deadline, user_ctx.conn_state == AZ_IOT_CONN_STATE_CONNECTED))
  {
    pump(&state, 100);

    if (user_ctx.rebuild)
    {
      user_ctx.rebuild = 0;
      printf(
          "DPS assigned %s; rebuilding the feature client.\n",
          az_iot_connection_profile_to_string(user_ctx.assigned_profile));
      clients_destroy(&state);
      round_active = 0; /* lost with the old client */
      az_iot_connection_client_close(&state.connection_client);
      if (clients_build(&state, user_ctx.assigned_profile, &user_ctx) != AZ_IOT_OK
          || az_iot_connection_client_open(&state.connection_client) != AZ_IOT_OK)
      {
        user_ctx.faulted = 1; /* recovery failed */
        break;
      }
      continue;
    }

    /* Every connect, including one to a rebuilt client, refreshes the twin. */
    if (user_ctx.conn_state == AZ_IOT_CONN_STATE_CONNECTED && user_ctx.connected_count > rounds)
    {
      rounds = user_ctx.connected_count;
      round_active = 1;
      start_round(&state, &user_ctx);
    }

    if (round_active && user_ctx.get_done && user_ctx.patch_done)
    {
      round_active = 0;
      printf(
          "twin_get: %s, patch_reported: %s version=%llu\n",
          az_iot_result_to_string(user_ctx.get_status),
          az_iot_result_to_string(user_ctx.patch_status),
          (unsigned long long)user_ctx.patch_version);
      /* A refused write is a failure: the exchange completing is not the same
       * as the twin being updated. */
      if (user_ctx.get_status == AZ_IOT_OK && user_ctx.patch_status == AZ_IOT_OK
          && user_ctx.patch_verdict == AZ_IOT_MQTTV5_TWIN_PATCH_OK)
      {
        rounds_ok++;
      }
      /* Cut short by the session ending (e.g. the device was moved): not a
       * failure, the next connect starts a new round. */
      else if (
          user_ctx.get_status != AZ_IOT_ERR_NOT_CONNECTED
          && user_ctx.patch_status != AZ_IOT_ERR_NOT_CONNECTED)
      {
        rounds_failed++;
      }
    }
  }

  int rc = (rounds_ok > 0 && rounds_failed == 0 && !user_ctx.faulted) ? 0 : 1;

  az_iot_connection_client_close(&state.connection_client);
  for (int i = 0; i < 100 && user_ctx.conn_state != AZ_IOT_CONN_STATE_IDLE; ++i)
  {
    pump(&state, 50);
  }

  sample_state_destroy(&state);

  // Used only by automatic ci-pipeline verification of this sample.
  // When porting this code to your own application, please ignore this call or return the value
  // directly.
  return sample_pipeline_checks_end(rc);
}
