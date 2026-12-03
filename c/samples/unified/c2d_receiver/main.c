// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* unified/c2d_receiver - sample.
 *
 * Receive cloud-to-device messages for ~60 seconds once connected. C2D is an
 * MQTTv3 IoT Hub feature: the client subscribes to
 * devices/<id>/messages/devicebound/#, and
 * the properties ride in the topic, so the client percent-decodes them before
 * the handler sees anything.
 *
 * There is no MQTT v5 counterpart: C2D is not carried on the MQTTv5 hub. The mqttv3
 * client pins MQTTv3 at init(), before open(), so DPS assigning an MQTTv5 hub --
 * on the first connect or after a move -- stops the connection with
 * AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH. The sample reports that and exits
 * non-zero; it does not rebuild. A move to another MQTTv3 hub needs nothing
 * from the application.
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

/** @brief How long the sample listens once connected. */
#define SAMPLE_RUN_MS 60000u

typedef struct
{
  sample_config config;
  az_iot_certificate_provider_pem certs;
  az_iot_connection_client connection_client;
  az_iot_mqttv3_c2d_client c2d;
  int c2d_initialized;
} sample_state;

typedef struct
{
  az_iot_connection_state conn_state;
  int connected_count;
  int faulted; /* terminal: nothing this sample can do about it */
  int unsupported_hub; /* DPS assigned `assigned_profile`, which has no C2D */
  az_iot_connection_profile assigned_profile;
  int messages_received;
} user_context;

static void sample_state_destroy(sample_state* s)
{
  if (s->c2d_initialized)
  {
    az_iot_mqttv3_c2d_client_deinit(&s->c2d);
    s->c2d_initialized = 0;
  }
  az_iot_connection_client_deinit(&s->connection_client);
  az_iot_certificate_provider_pem_deinit(&s->certs);
  sample_config_release(&s->config);
}

static void on_conn_state(const az_iot_connection_state_event* event, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;

  if (event->state == AZ_IOT_CONN_STATE_FAULTED
      && event->reason == AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH && event->profile != NULL)
  {
    ctx->assigned_profile = event->profile->connection_profile;
    ctx->unsupported_hub = 1;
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

static void on_c2d(const az_iot_c2d_message* msg, void* user_ctx)
{
  user_context* ctx = (user_context*)user_ctx;
  ctx->messages_received++;

  printf("C2D #%d: %zu bytes", ctx->messages_received, msg->payload_len);

  /* Properties are decoded on demand into buffers the application owns. */
  char value[128];
  if (az_iot_c2d_message_get_message_id(msg, value, sizeof(value), NULL) == AZ_IOT_OK)
  {
    printf(" mid=%s", value);
  }
  if (az_iot_c2d_message_get_correlation_id(msg, value, sizeof(value), NULL) == AZ_IOT_OK)
  {
    printf(" cid=%s", value);
  }

  /* Every property, system ones included. One that does not fit or does not
   * decode is reported and skipped; the message is still delivered. */
  char key[64];
  size_t cursor = 0;
  az_iot_result r;
  while ((r = az_iot_c2d_properties_next(
              &msg->properties, &cursor, key, sizeof(key), NULL, value, sizeof(value), NULL, NULL))
         != AZ_IOT_ERR_NOT_FOUND)
  {
    if (r == AZ_IOT_OK)
    {
      printf(" %s=%s", key, value);
    }
    else
    {
      printf(" [property skipped: %s]", az_iot_result_to_string(r));
    }
  }

  if (msg->payload_len > 0 && msg->payload_len <= 256)
  {
    printf(" => %.*s", (int)msg->payload_len, (const char*)msg->payload);
  }
  printf("\n");
}

static void pump(sample_state* s, uint32_t timeout_ms)
{
  (void)az_iot_connection_client_do_work(&s->connection_client, timeout_ms);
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

  /* Pins MQTTv3: an MQTTv5 assignment is refused before that hub is reached. */
  if (az_iot_mqttv3_c2d_client_init(&state.c2d, &state.connection_client) != AZ_IOT_OK)
  {
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }
  state.c2d_initialized = 1;

  if (az_iot_mqttv3_c2d_client_set_handler(&state.c2d, on_c2d, &user_ctx) != AZ_IOT_OK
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
  while (!user_ctx.faulted && !user_ctx.unsupported_hub
         && sample_run_deadline_has_time_left(
             &run_deadline, user_ctx.conn_state == AZ_IOT_CONN_STATE_CONNECTED))
  {
    pump(&state, 100);
  }

  if (user_ctx.unsupported_hub)
  {
    printf(
        "DPS assigned %s. Cloud-to-device messages are not available on this hub generation.\n",
        az_iot_connection_profile_to_string(user_ctx.assigned_profile));
  }

  printf("Received %d message(s).\n", user_ctx.messages_received);
  int rc = (user_ctx.connected_count > 0 && !user_ctx.faulted && !user_ctx.unsupported_hub) ? 0 : 1;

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
