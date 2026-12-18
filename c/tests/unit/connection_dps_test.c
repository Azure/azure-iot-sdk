// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* ConnectionClient DPS-before-connect unit tests: the provisioning leg that
 * runs when opts.iothub_hostname is NULL and opts.dps is configured -- endpoint/version
 * selection, the register/poll handshake, the handoff to the assigned hub, and
 * the failure paths -- and the saved hub (opts.iothub_hostname with opts.dps) that falls
 * back to it.
 *
 * The CSR-enrollment variant of this flow is covered in connection_client_test.c
 * (dps_csr_flow_sends_csr_and_stores_issued_chain); this suite is the plain
 * (no operational certificate) flow and its error handling. */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/core/az_precondition.h"
#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_log.h"
#include "azure/iot/az_iot_log_components.h"
#include "support/test_provider.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"

#include "internal/connection_client_internal.h"
#include "internal/deadline.h"

#include "support/connection_test_harness.h"

#define DPS_RESPONSE_TOPIC_ASSIGNED "$dps/registrations/res/200/?$rid=1"
#define DPS_RESPONSE_TOPIC_ACCEPTED "$dps/registrations/res/202/?$rid=1&retry-after=1"
#define DPS_RESPONSE_TOPIC_ACCEPTED_NOW "$dps/registrations/res/202/?$rid=1&retry-after=0"

static const char k_assigned_body[]
    = "{\"operationId\":\"op-1\",\"status\":\"assigned\","
      "\"registrationState\":{\"registrationId\":\"ut-device\","
      "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"assigned-device\"}}";

static const char k_assigning_body[] = "{\"operationId\":\"op-1\",\"status\":\"assigning\"}";
static const char k_failed_body[]
    = "{\"operationId\":\"op-1\",\"status\":\"failed\","
      "\"registrationState\":{\"errorCode\":400207,\"errorMessage\":\"Custom allocation failed\"}}";
static const char k_disabled_body[] = "{\"operationId\":\"op-1\",\"status\":\"disabled\"}";
/* A failed reprovisioning as the service sends it: deviceId without
 * assignedHub, which azure-sdk-for-c's parser rejects. */
static const char k_failed_reprovision_body[]
    = "{\"operationId\":\"5.d4efd58e18727f30.2b209797-336b-4390-a470-1ae47878bd73\","
      "\"status\":\"failed\",\"registrationState\":{\"x509\":{},"
      "\"registrationId\":\"ut-device\",\"createdDateTimeUtc\":\"2026-10-08T22:51:05.7162705Z\","
      "\"connectionProfile\":\"classic\",\"deviceId\":\"ut-device\",\"status\":\"failed\","
      "\"substatus\":\"reprovisionedToInitialAssignment\",\"errorCode\":403,"
      "\"errorMessage\":\"Unauthorized\",\"lastUpdatedDateTimeUtc\":\"2026-10-09T02:10:32."
      "6294082Z\","
      "\"etag\":\"IjU0MDBkZWNhLTAwMDAtMzMwMC0wMDAwLTZhYzg0ZDE4MDAwMCI=\"}}";
/* A request-level refusal (no operation). */
#define DPS_RESPONSE_TOPIC_REFUSED "$dps/registrations/res/401/?$rid=1"
static const char k_refused_body[]
    = "{\"errorCode\":401002,\"message\":\"Unauthorized\",\"trackingId\":\"t-1\"}";

/* connectionProfile variants. The property is a readOnly string on
 * DeviceRegistrationResult (api-version 2026-11-02-preview) and an extensible
 * union, so "absent", "null" and "a value we have never seen" are all real
 * cases the service is allowed to produce. */
#define ASSIGNED_BODY_WITH_PROFILE(profile_json)             \
  "{\"operationId\":\"op-1\",\"status\":\"assigned\","       \
  "\"registrationState\":{\"registrationId\":\"ut-device\"," \
  "\"assignedHub\":\"myhub.azure-devices.net\","             \
  "\"connectionProfile\":" profile_json ","                  \
  "\"deviceId\":\"assigned-device\"}}"

static const char k_assigned_mqtt_v3[] = ASSIGNED_BODY_WITH_PROFILE("\"classic\"");
static const char k_assigned_mqtt_v5[] = ASSIGNED_BODY_WITH_PROFILE("\"mqttV5\"");
static const char k_assigned_profile_null[] = ASSIGNED_BODY_WITH_PROFILE("null");
static const char k_assigned_profile_unknown[] = ASSIGNED_BODY_WITH_PROFILE("\"mqttV9-quantum\"");
/* Longer than AZ_IOT_CONNECTION_PROFILE_RAW_BUF (64), so the raw string cannot
 * be reported whole and the caller has to be told so. */
static const char k_assigned_profile_overlong[] = ASSIGNED_BODY_WITH_PROFILE(
    "\"mqttV5-with-an-absurdly-long-forward-compatible-suffix-that-will-not-fit\"");

/* ------------------------------------------------------------------------- */
/* fixture                                                                   */
/* ------------------------------------------------------------------------- */

static uint8_t g_connection_workspace[AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE];

static az_iot_connection_client_options dps_options(void)
{
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = NULL; /* DPS mode */
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  return opts;
}

/** @brief The DPS fixture; its MQTT clients come from the mock adapter. */
static int setup(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = dps_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);

  *state = fx;
  return 0;
}

static int teardown(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  if (fx)
  {
    az_iot_test_connection_client_deinit(&fx->client_storage);
    free(fx);
  }
  return 0;
}

/* open() -> the DPS adapter instance, still awaiting CONNACK. */
static az_iot_mock_mqtt_client* dps_open(az_iot_test_conn* fx)
{
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  return m;
}

/* Drive CONNACK -> SUBACK so the register PUBLISH has been issued. */
static az_iot_mock_mqtt_client* dps_open_to_registering(az_iot_test_conn* fx)
{
  az_iot_mock_mqtt_client* m = dps_open(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  return m;
}

static bool inject_dps_response(az_iot_mock_mqtt_client* m, const char* topic, const char* body)
{
  return az_iot_mock_mqtt_client_inject_message(
      m, topic, (const uint8_t*)body, strlen(body), AZ_IOT_MQTT_QOS_1);
}

/* ------------------------------------------------------------------------- */
/* re-provisioning after an identity rejection                                */
/* ------------------------------------------------------------------------- */

/* Fixture with a reconnection policy so the retry path is live. Backoff is
 * too long to elapse during a test, so pumping cannot fire a retry before the
 * test has observed RETRY_PENDING; tests fire it with
 * az_iot_test_make_retry_due_now(). Shorter than the 30 s retry-after of
 * a_service_retry_after_outranks_the_policy_backoff. */
#define REPROVISION_DELAY_MS 10000u

/** @brief setup() with a reconnection policy. */
static int setup_with_reconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = dps_options();
  opts.reconnection_policy.initial_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.max_attempts = 3;
  opts.reconnection_policy.jitter_pct = 0;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);
  az_iot_connection_client__seed_rng(fx->client, 0xC0FFEEFEEDFACEull);

  *state = fx;
  return 0;
}

/* REPROVISION mode, the zero value, stated explicitly; the tests using this pin the
 * re-provisioning path itself. */
static void use_reprovision_mode(az_iot_test_conn* fx)
{
  fx->client->opts.identity_recovery.mode = AZ_IOT_IDENTITY_RECOVERY_REPROVISION;
}

/* Provision, then hand back the hub adapter sitting in CONNECTING. */
static az_iot_mock_mqtt_client* provision_to_hub_connecting(az_iot_test_conn* fx)
{
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "myhub.azure-devices.net");
  return hub;
}

/** @brief Rejects the identity on @p hub, re-registers with @p body; returns the new hub adapter.
 */
static az_iot_mock_mqtt_client* reprovision_with(
    az_iot_test_conn* fx,
    az_iot_mock_mqtt_client* hub,
    const char* body)
{
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_mock_mqtt_client* reassigned_hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(reassigned_hub);
  return reassigned_hub;
}

/* In RETRY_HUB mode an identity rejection is retried against the cached hub: the
 * refusal does not say the assignment is stale, so DPS is not contacted. */
static void hub_identity_rejection_retries_the_cached_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.identity_recovery.mode = AZ_IOT_IDENTITY_RECOVERY_RETRY_HUB;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_false(fx->client->needs_reprovision);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* retry = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(retry);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(retry, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "myhub.azure-devices.net");
}

/* In REPROVISION mode a DPS-provisioned device goes back to DPS for a fresh
 * assignment. */
static void hub_identity_rejection_reprovisions_through_dps(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* The retry targets DPS, not the hub that just refused us. */
  az_iot_mock_mqtt_client* retry = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(retry);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(retry, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "global.azure-devices-provisioning.net");
}

/* A transport failure says nothing about the identity, so the cached hub
 * assignment stays valid and DPS must not be involved. */
static void hub_transport_error_reconnects_without_reprovisioning(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* retry = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(retry);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(retry, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "myhub.azure-devices.net");
}

/* A hub that has been vacated service-side may simply stop answering rather
 * than rejecting the identity, so a threshold on consecutive hub failures is
 * the only thing that would ever send the device back to DPS. */
#define REPROVISION_THRESHOLD 2u

static int setup_with_reprovision_threshold(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = dps_options();
  opts.reconnection_policy.initial_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.max_attempts = 0; /* the threshold is what is under test */
  opts.reconnection_policy.jitter_pct = 0;
  opts.dps.max_hub_connect_attempts_before_reprovision = REPROVISION_THRESHOLD;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);
  az_iot_connection_client__seed_rng(fx->client, 0xC0FFEEFEEDFACEull);

  *state = fx;
  return 0;
}

static const char* last_connect_host(az_iot_mock_mqtt_client* m)
{
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  return c->connect.host;
}

/* Fail the attempt `m` is carrying and pump through to the next one. */
static az_iot_mock_mqtt_client* fail_hub_attempt(az_iot_test_conn* fx, az_iot_mock_mqtt_client* m)
{
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  return next;
}

static void hub_unreachable_past_the_threshold_reprovisions(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  /* The first failure still trusts the cached assignment. */
  az_iot_mock_mqtt_client* second = fail_hub_attempt(fx, hub);
  assert_string_equal(last_connect_host(second), "myhub.azure-devices.net");

  /* The second crosses the threshold, so the next attempt asks DPS where the
   * device lives now instead of retrying a host that never answers. */
  az_iot_mock_mqtt_client* third = fail_hub_attempt(fx, second);
  assert_string_equal(last_connect_host(third), "global.azure-devices-provisioning.net");
}

/* The hub-failure counter must be reset by a SUCCESSFUL connection, whether or
 * not anyone is watching the connection state.
 *
 * It used to be reset inside the `if (state_cb)` branch of the transition, so a
 * client with no observer registered never cleared it: every successful
 * reconnect left the count standing, and after enough intermittent outages --
 * separated by working connections -- the device would re-provision as though
 * the hub had been unreachable throughout. Observability must not change
 * behaviour, which is what this pins.
 *
 * The fixture's own observer is withdrawn first, because with it registered the
 * old code path happened to do the right thing. */
static void a_successful_connect_clears_the_hub_failure_count_without_an_observer(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client_remove_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);

  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  az_iot_mock_mqtt_client* second = fail_hub_attempt(fx, hub);
  assert_string_equal(last_connect_host(second), "myhub.azure-devices.net");

  assert_true(az_iot_mock_mqtt_client_inject_connected(second, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  /* Read the state directly: there is deliberately no observer to log it. */
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);

  /* Without the reset this drop would be failure number two and divert to DPS.
   * a_successful_hub_connection_resets_the_failure_count proves the same thing
   * WITH an observer registered, which is why it could not catch the reset
   * living inside the observer branch. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(second));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* third = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(third);
  assert_string_equal(last_connect_host(third), "myhub.azure-devices.net");
}

static void a_zero_threshold_never_reprovisions(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.dps.max_hub_connect_attempts_before_reprovision = 0;

  az_iot_mock_mqtt_client* m = provision_to_hub_connecting(fx);
  for (int i = 0; i < 4; ++i)
  {
    m = fail_hub_attempt(fx, m);
    assert_string_equal(last_connect_host(m), "myhub.azure-devices.net");
  }
}

static void a_successful_hub_connection_resets_the_failure_count(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  az_iot_mock_mqtt_client* second = fail_hub_attempt(fx, hub);
  assert_string_equal(last_connect_host(second), "myhub.azure-devices.net");

  assert_true(az_iot_mock_mqtt_client_inject_connected(second, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTED);

  /* Without the reset this drop would be failure number two and divert to DPS;
   * an intermittent link must not accumulate its way into re-provisioning. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(second));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* third = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(third);
  assert_string_equal(last_connect_host(third), "myhub.azure-devices.net");
}

/* Re-provisioning completes end to end: DPS answers with a new assignment and
 * the client connects to it. */
static void reprovisioning_connects_to_the_new_assignment(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  static const char k_reassigned[]
      = "{\"operationId\":\"op-2\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"otherhub.azure-devices.net\",\"deviceId\":\"assigned-device\"}}";
  az_iot_mock_mqtt_client* hub2 = reprovision_with(fx, hub, k_reassigned);
  assert_non_null(hub2);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub2, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "otherhub.azure-devices.net");

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
}

typedef struct identity_log
{
  const az_iot_connection_client* client;
  int identity_changes;
  int identity_changes_seen_by_assignment;
} identity_log;

static void count_identity_change(const az_iot_connection_feature_event* event, void* user_ctx)
{
  assert_int_equal(event->kind, AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED);
  identity_log* log = (identity_log*)user_ctx;
  /* Counted before any observer runs. */
  assert_int_equal(log->client->identity_changes, (uint32_t)log->identity_changes + 1u);
  ++log->identity_changes;
}

static void note_assignment(const az_iot_dps_assignment* assignment, void* user_ctx)
{
  (void)assignment;
  identity_log* log = (identity_log*)user_ctx;
  log->identity_changes_seen_by_assignment = log->identity_changes;
}

typedef struct assignment_lifecycle_calls
{
  az_iot_connection_client* client;
  int calls;
  az_iot_result close_result;
  az_iot_result open_result;
  az_iot_result deinit_result;
} assignment_lifecycle_calls;

static void close_open_and_deinit_on_assignment(
    const az_iot_dps_assignment* assignment,
    void* user_ctx)
{
  (void)assignment;
  assignment_lifecycle_calls* r = (assignment_lifecycle_calls*)user_ctx;
  r->calls++;
  r->close_result = az_iot_connection_client_close(r->client);
  r->open_result = az_iot_connection_client_open(r->client);
  r->deinit_result = az_iot_connection_client_deinit(r->client);
}

/* close(), open() and deinit() from the assignment callback are refused; the hub connect still
 * starts. */
static void close_open_and_deinit_from_the_assignment_callback_are_refused(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assignment_lifecycle_calls r = { fx->client, 0, AZ_IOT_OK, AZ_IOT_OK, AZ_IOT_OK };
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(
          fx->client, close_open_and_deinit_on_assignment, &r),
      AZ_IOT_OK);
  assert_non_null(provision_to_hub_connecting(fx));
  assert_int_equal(r.calls, 1);
  assert_int_equal(r.close_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(r.open_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(r.deinit_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTING);
}

/* IDENTITY_CHANGED fires only when an assignment replaces a different hub or device id, and
 * before the assignment callback. */
static void a_different_assignment_reports_an_identity_change(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  identity_log log = { 0 };
  log.client = fx->client;
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client,
          AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED,
          count_identity_change,
          &log),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(fx->client, note_assignment, &log),
      AZ_IOT_OK);

  /* First assignment: nothing to replace. */
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_int_equal(log.identity_changes, 0);

  /* Same hub and device id. */
  hub = reprovision_with(fx, hub, k_assigned_body);
  assert_int_equal(log.identity_changes, 0);

  /* Another device id on the same hub. */
  static const char k_other_device[]
      = "{\"operationId\":\"op-3\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"other-device\"}}";
  hub = reprovision_with(fx, hub, k_other_device);
  assert_int_equal(log.identity_changes, 1);
  assert_int_equal(log.identity_changes_seen_by_assignment, 1);

  /* Another hub. */
  static const char k_other_hub[]
      = "{\"operationId\":\"op-4\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"otherhub.azure-devices.net\",\"deviceId\":\"other-device\"}}";
  (void)reprovision_with(fx, hub, k_other_hub);
  assert_int_equal(log.identity_changes, 2);
  assert_int_equal(log.identity_changes_seen_by_assignment, 2);
  az_iot_connection_client__remove_feature_observer(fx->client, count_identity_change, &log);
}

/* A withdrawal owed to the previous identity's broker session is not sent to the next one, even
 * when that one is resumed (Session Present), and `{deviceId}` now names the new device. */
static void an_identity_change_forgets_what_the_previous_broker_session_held(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  static int owner;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));

  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          fx->client,
          "app/{deviceId}/#",
          AZ_IOT_MQTT_QOS_1,
          &owner,
          fx->client->connection_profile,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          NULL),
      AZ_IOT_OK);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_string_equal(sub->topic, "app/assigned-device/#");
  assert_true(az_iot_mock_mqtt_client_inject_suback(hub, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client__remove_subscription(fx->client, &owner, "app/{deviceId}/#"),
      AZ_IOT_OK);
  az_iot_mqtt_event unsuback = { 0 };
  unsuback.kind = AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK;
  unsuback.packet_id
      = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_UNSUBSCRIBE)->packet_id;
  unsuback.status = AZ_IOT_ERR_MQTT;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &unsuback));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  static const char k_other_device[]
      = "{\"operationId\":\"op-2\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"other-device\"}}";
  hub = reprovision_with(fx, az_iot_mock_mqtt_adapter_last_client(), k_other_device);

  az_iot_mqtt_event connected = { 0 };
  connected.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connected.status = AZ_IOT_OK;
  connected.session_present = true;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &connected));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_connection_client__is_connected(fx->client));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 0);
}

/* Re-provisioning runs through the reconnection policy, so a device whose
 * enrollment has genuinely been deleted stops instead of hammering DPS. */
static void repeated_identity_rejection_still_honors_max_attempts(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* m = provision_to_hub_connecting(fx);

  for (int i = 0; i < 6 && !az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED); ++i)
  {
    assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_IDENTITY_REJECTED));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    (void)az_iot_connection_client_do_work(fx->client, 0);
    if (az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED))
    {
      break;
    }
    az_iot_test_make_retry_due_now(fx->client);
    (void)az_iot_connection_client_do_work(fx->client, 0);
    m = az_iot_mock_mqtt_adapter_last_client();
    if (!m)
    {
      break;
    }
  }
  assert_true(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

/* Without a reconnection policy there is no retry to carry a re-provision, so
 * the rejection must still fault rather than silently restart DPS. */
static void identity_rejection_without_a_policy_faults(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
}

/* ...but in REPROVISION mode the verdict is not thrown away with the retry.
 * Disabling retries stops the SDK acting on its own; it does not make the
 * client forget the opt-in, so the next open() registers instead of walking
 * back into the hub that just rejected it. */
static void identity_rejection_without_a_policy_still_reprovisions_on_reopen(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_string_equal(fx->client->opts.iothub_hostname, "myhub.azure-devices.net");

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_true(fx->client->needs_reprovision);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  assert_string_equal(last_connect_host(next), "global.azure-devices-provisioning.net");
}

/* ------------------------------------------------------------------------- */
/* endpoint + version selection                                              */
/* ------------------------------------------------------------------------- */

static void dps_connects_to_the_global_endpoint_by_default(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);

  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "global.azure-devices-provisioning.net");
  assert_string_equal(
      c->username, "0ne00000000/registrations/ut-device/api-version=2026-11-02-preview");
}

static void dps_provision_only_uses_the_current_api_version(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.dps.provision_only = true;
  az_iot_mock_mqtt_client* m = dps_open(fx);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(
      c->username, "0ne00000000/registrations/ut-device/api-version=2026-11-02-preview");
}

static void dps_oversized_username_fails_before_creating_a_client(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  char registration_id[230];
  memset(registration_id, 'a', sizeof(registration_id) - 1);
  registration_id[sizeof(registration_id) - 1] = '\0';
  fx->client->opts.dps.registration_id = registration_id;

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

static void dps_honors_a_custom_global_endpoint(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.dps.global_endpoint = "my-dps.example.net";
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(call);
  assert_string_equal(call->connect.host, "my-dps.example.net");

  az_iot_test_connection_client_deinit(&c);
}

/* Provisioning is the one connect that happens unattended on a first boot, so
 * an application that tuned the timings for its link needs them to apply there
 * too. They used to be hardcoded on this path. */
static void dps_honors_the_configured_timings(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.keep_alive_seconds = 120;
  opts.connect_timeout_seconds = 7;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(call);
  assert_int_equal(call->connect.keep_alive_seconds, 120);
  assert_int_equal(call->connect.connect_timeout_seconds, 7);

  az_iot_test_connection_client_deinit(&c);
}

static void dps_defaults_the_timings_when_unset(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(call);
  assert_int_equal(call->connect.keep_alive_seconds, AZ_IOT_DEFAULT_KEEP_ALIVE_SECONDS);
  assert_int_equal(call->connect.connect_timeout_seconds, AZ_IOT_DEFAULT_CONNECT_TIMEOUT_SECONDS);

  az_iot_test_connection_client_deinit(&c);
}

/* The proxy and the transport apply to provisioning too. A device that can only
 * reach the network through a proxy, or only over 443, cannot reach DPS either
 * -- and DPS is the FIRST connect it makes, so getting this wrong means the
 * device never provisions at all. */
static void dps_carries_the_proxy_and_transport(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.transport = AZ_IOT_MQTT_TRANSPORT_WEBSOCKET;
  opts.proxy.host = "proxy.corp.example";
  opts.proxy.port = 3128;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(call);
  assert_int_equal(call->connect.transport, AZ_IOT_MQTT_TRANSPORT_WEBSOCKET);
  assert_int_equal(call->connect.port, 443);
  assert_string_equal(call->connect.proxy_host, "proxy.corp.example");
  assert_int_equal(call->connect.proxy_port, 3128);

  az_iot_test_connection_client_deinit(&c);
}

/* The provisioning service does not implement session persistence -- it treats
 * every session as non-persistent whatever the CONNECT flag says -- so DPS asks
 * for a clean one, and never carries the hub's Will, which nothing on this
 * service would consume.
 *
 * Both are asserted against an EXPLICIT caller request for the opposite, which
 * is what makes this a guard rather than a restatement of the default. It is
 * also the regression guard for the session becoming longer-lived than
 * registration: neither term is derived from how long the session lasts, so a
 * provisioning session held open past its assignment must still connect on
 * exactly these terms. */
static void dps_connects_with_a_clean_session_and_no_will(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.lwt.topic = "app/ut-device/gone";
  opts.lwt.qos = AZ_IOT_MQTT_QOS_1;
  opts.lwt.will_delay_seconds = 30;
  /* Even asked for explicitly, session continuity must not reach DPS: the
   * provisioning service does not implement session persistence, so honouring
   * the request would promise something the service does not do. */
  opts.session_continuity = AZ_IOT_SESSION_CONTINUITY_RESUME;
  opts.session_expiry_seconds = 900;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(call);
  assert_true(call->connect.clean_start);
  assert_string_equal(call->connect.lwt_topic, "");
  assert_int_equal(call->connect.lwt_will_delay_seconds, 0);
  /* v3.1.1: no session expiry property and no DISCONNECT reason code. */
  assert_int_equal(call->connect.session_expiry_seconds, 0);
  assert_int_equal(call->connect.disconnect_reason_code, 0);

  az_iot_test_connection_client_deinit(&c);
}

/* DPS speaks MQTT v3.1.1 only. Even when the device is headed for a v5
 * MQTTv5 endpoint, the provisioning leg must use a v3.1.1 client. */
static void dps_uses_v3_1_1_even_when_the_hub_is_mqtt_v5(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter();

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);
  assert_null(az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5));
  assert_non_null(az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_3_1_1));

  az_iot_test_connection_client_deinit(&c);
}

static void dps_without_v3_1_1_clients_is_not_supported(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_NOT_SUPPORTED);
  az_iot_test_connection_client_deinit(&c);
}

/* ------------------------------------------------------------------------- */
/* register handshake                                                        */
/* ------------------------------------------------------------------------- */

static void dps_subscribes_the_registration_response_topic(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_string_equal(sub->topic, "$dps/registrations/res/#");
}

static void dps_publishes_register_only_after_the_suback(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  /* Registering before the subscription is confirmed would race the response. */
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "$dps/registrations/PUT/iotdps-register"));
}

/* ------------------------------------------------------------------------- */
/* polling                                                                   */
/* ------------------------------------------------------------------------- */

static void dps_polls_operation_status_after_an_assigning_response(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  az_iot_mock_mqtt_client_clear_calls(m);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ACCEPTED_NOW, k_assigning_body));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  /* retry-after 0: the very next pump issues the status query. */
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "$dps/registrations/GET/iotdps-get-operationstatus"));
}

/* The service tells the device how long to back off; polling sooner is a
 * throttling risk, so the deadline must actually gate the query. */
static void dps_honors_the_retry_after_delay(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  az_iot_mock_mqtt_client_clear_calls(m);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ACCEPTED, k_assigning_body));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 0);

  az_iot_test_wait_ms(1050);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 1);
}

/** @brief INFO DPS "register: status=" lines: how many, and the last one. */
typedef struct registration_status_capture
{
  int count; /**< Lines seen. */
  char last[128]; /**< Last line, truncated. */
} registration_status_capture;

/** @brief Log sink filling a registration_status_capture. */
static void capture_registration_status(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  registration_status_capture* out = (registration_status_capture*)user_ctx;
  (void)file;
  (void)line;
  if (level == AZ_IOT_LOG_LEVEL_INFO && strcmp(component, AZ_IOT_LOG_COMPONENT_DPS) == 0
      && strncmp(msg, "register: status=", 17) == 0)
  {
    size_t n = strlen(msg);
    n = n < sizeof(out->last) - 1u ? n : sizeof(out->last) - 1u;
    memcpy(out->last, msg, n);
    out->last[n] = '\0';
    out->count++;
  }
}

/* Each pending answer is visible at INFO, with its operation ID and retry-after. */
static void dps_logs_each_assigning_response(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  registration_status_capture first = { 0 };
  registration_status_capture second = { 0 };
  az_iot_log_sink sink = { .sink = capture_registration_status,
                           .user_ctx = &first,
                           .min_level = AZ_IOT_LOG_LEVEL_INFO };

  /* Asserts wait until the sink is removed: it points at this frame. */
  az_iot_log_set_global_sink(&sink);
  bool injected_first = inject_dps_response(m, DPS_RESPONSE_TOPIC_ACCEPTED_NOW, k_assigning_body);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client_clear_calls(m);
  sink.user_ctx = &second;
  az_iot_log_set_global_sink(&sink);
  /* retry-after 0: this pump queries the operation status; its answer is the second one. */
  (void)az_iot_connection_client_do_work(fx->client, 0);
  size_t polls = az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  bool injected_second = inject_dps_response(m, DPS_RESPONSE_TOPIC_ACCEPTED, k_assigning_body);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_log_set_global_sink(NULL);

  assert_true(injected_first);
  assert_int_equal(first.count, 1);
  assert_string_equal(
      first.last, "register: status=assigning operationId=op-1; querying again in 0 s");
  assert_int_equal(polls, 1);
  assert_true(injected_second);
  assert_int_equal(second.count, 1);
  assert_string_equal(
      second.last, "register: status=assigning operationId=op-1; querying again in 1 s");
}

/* ------------------------------------------------------------------------- */
/* response timeout                                                          */
/* ------------------------------------------------------------------------- */

/* options_default() sets the default; init() turns 0 into it and keeps a set value. */
static void dps_response_timeout_defaults_and_resolves_zero(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(
      az_iot_connection_client_options_default().dps_response_timeout_ms,
      AZ_IOT_DEFAULT_DPS_RESPONSE_TIMEOUT_MS);
  /* The fixture initialized with 0. */
  assert_int_equal(
      fx->client->opts.dps_response_timeout_ms, AZ_IOT_DEFAULT_DPS_RESPONSE_TIMEOUT_MS);

  az_iot_test_connection_client_deinit(&fx->client_storage);
  az_iot_connection_client_options opts = dps_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  opts.dps_response_timeout_ms = 1234u;
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  assert_int_equal(fx->client->opts.dps_response_timeout_ms, 1234u);
}

/* The registration is awaited for opts.dps_response_timeout_ms, which bounds the do_work() wait;
 * unanswered, it is sent again on the same session and awaited again. */
static void dps_resends_an_unanswered_registration(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.dps_response_timeout_ms = 5000u;
  uint64_t const before = az_iot_time_mono_ms();
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  uint64_t const after = az_iot_time_mono_ms();
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 1);
  assert_true(az_iot_deadline__is_set(&fx->client->dps_response_deadline));
  uint64_t const left = az_iot_deadline__remaining_ms(&fx->client->dps_response_deadline, after);
  assert_true(left <= 5000u && left >= 5000u - (after - before));

  /* A long do_work() wait ends by the deadline. */
  (void)az_iot_connection_client_do_work(fx->client, 60000u);
  uint32_t const waited
      = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms;
  assert_true(waited <= 5000u && waited >= 4000u);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 1);

  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 2);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(strstr(pub->topic, "$dps/registrations/PUT/iotdps-register"));
  assert_false(
      az_iot_deadline__has_passed(&fx->client->dps_response_deadline, az_iot_time_mono_ms()));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_DISCONNECT), 0);

  /* An answer to either request completes the registration. */
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "myhub.azure-devices.net");
}

/* An unanswered status query is sent again with the operation id. */
static void dps_resends_an_unanswered_status_query(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ACCEPTED_NOW, k_assigning_body));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client_clear_calls(m);

  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 1);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(strstr(pub->topic, "$dps/registrations/GET/iotdps-get-operationstatus"));
  assert_non_null(strstr(pub->topic, "operationId=op-1"));
}

/* A response before the timeout ends the wait: nothing is sent again. */
static void dps_response_before_the_timeout_cancels_the_resend(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(az_iot_deadline__is_set(&fx->client->dps_response_deadline));

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ACCEPTED, k_assigning_body));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_deadline__is_set(&fx->client->dps_response_deadline));
  assert_int_equal(fx->client->dps_unanswered_request_count, 0);
  az_iot_mock_mqtt_client_clear_calls(m);
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 0);
}

/* A re-sent request that goes unanswered too ends the session with AZ_IOT_ERR_TIMEOUT; the
 * reconnection policy registers again on a new session. */
static void dps_ends_the_session_when_the_resent_request_is_unanswered(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 2);
  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  size_t const loops = az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP);
  (void)az_iot_connection_client_do_work(fx->client, 60000u);

  /* The session ends in this pass, with no wait first. */
  assert_true(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP) > loops);
  assert_int_equal(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms, 0u);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 2);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  assert_int_equal(
      az_iot_test_last_state_for(&fx->log, AZ_IOT_CONN_SCOPE_DPS), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_TIMEOUT);

  size_t const built = az_iot_mock_mqtt_adapter_get_stats().built;
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_adapter_get_stats().built, built + 1u);
  az_iot_mock_mqtt_client* retry = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(retry, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "global.azure-devices-provisioning.net");
}

/* An answer queued before the last deadline passed is handled, not dropped by the timeout. */
static void dps_handles_an_answer_queued_before_the_last_deadline(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 2);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_OK);
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "myhub.azure-devices.net");
}

/* A re-send that fails at once ends the session in the same pass, with no wait first. */
static void dps_ends_the_session_at_once_when_the_resend_fails(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  (void)az_iot_connection_client_do_work(fx->client, 60000u);

  assert_int_equal(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms, 0u);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_MQTT);
}

static void count_registration_payload(az_span payload, void* ctx)
{
  (void)payload;
  ++*(int*)ctx;
}

/* Answers to a registration and its re-send can arrive together: only the first is acted on. */
static void dps_ignores_a_response_after_the_outcome_is_decided(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  int payloads = 0;
  assert_int_equal(
      az_iot_connection_client_set_registration_payload_callback(
          fx->client, count_registration_payload, &payloads),
      AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  az_iot_deadline__expire_now(&fx->client->dps_response_deadline);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  static const char body[]
      = "{\"operationId\":\"op-1\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"assigned-device\","
        "\"payload\":{\"tier\":2}}}";
  az_iot_mock_mqtt_client_set_events_per_loop(m, 2);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, body));
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, body));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(payloads, 1);
}

/* ------------------------------------------------------------------------- */
/* assignment handoff                                                        */
/* ------------------------------------------------------------------------- */

static void dps_assignment_connects_to_the_assigned_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);

  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "myhub.azure-devices.net");
}

/* The hub identity is the DPS-assigned deviceId, not the registrationId the
 * device happened to be configured with. */
static void dps_assignment_uses_the_assigned_device_id(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);

  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.client_id, "assigned-device");
}

static void dps_session_reaches_connected_after_assignment(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);

  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_connection_client__is_connected(fx->client));
}

/* ------------------------------------------------------------------------- */
/* failure paths                                                             */
/* ------------------------------------------------------------------------- */

/* With no reconnection policy there is no retry to carry a re-registration, so
 * the failure is terminal. The retrying counterpart is
 * dps_failed_status_retries_under_the_policy(). */
static void dps_failed_status_faults_with_a_dps_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_DPS);
}

static void dps_disabled_status_faults_with_a_dps_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_disabled_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_DPS);
}

/* A registration failure is the most transient failure a device meets: the
 * enrollment may not exist yet, or the DPS may have no linked hub yet. It must
 * go through the reconnection policy like every other failure, not straight to
 * a terminal fault -- a device configured to retry forever must retry. */
static void dps_failed_status_retries_under_the_policy(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), AZ_IOT_ERR_DPS);
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

/* And the retry is a re-REGISTRATION, not a connect to a host the client was
 * never assigned. */
static void dps_failed_status_retries_against_dps(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* second = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(second);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(second, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "global.azure-devices-provisioning.net");
}

/* max_attempts still bounds it, so an enrollment that really is absent stops
 * instead of hammering the service. */
/* A DPS retry whose dps_start() fails must stay on the DPS path when there is
 * no cached assignment to fall back to.
 *
 * do_work() clears needs_reprovision before the attempt, deliberately, so a
 * failing dps_start() falls back to an ordinary retry rather than looping
 * through provisioning forever. That fallback is right for a device that HAS
 * an assignment -- it still has a hub to try. For a device that has never
 * registered, opts.iothub_hostname is NULL, so the hub path has no endpoint at all and
 * the client would never reach DPS again. */
static void a_failed_dps_retry_stays_on_dps_when_no_hub_is_known(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  /* No assignment has ever been made. */
  assert_null(fx->client->opts.iothub_hostname);

  /* Registration fails -> retry scheduled on the DPS ladder. */
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_true(fx->client->needs_reprovision);

  /* Make the next connect fail synchronously, so dps_start() itself fails. */
  az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_MQTT);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* The demand must survive: there is no hub to fall back to. */
  assert_true(fx->client->needs_reprovision);

  /* And the next retry really does go to DPS rather than a NULL endpoint. */
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  assert_string_equal(last_connect_host(next), "global.azure-devices-provisioning.net");
}

static void dps_failed_status_still_honors_max_attempts(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  for (int i = 0; i < 6 && !az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED); ++i)
  {
    assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
    for (int j = 0; j < 3; ++j)
    {
      (void)az_iot_connection_client_do_work(fx->client, 0);
    }
    if (az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED))
    {
      break;
    }
    az_iot_test_make_retry_due_now(fx->client);
    (void)az_iot_connection_client_do_work(fx->client, 0);

    m = az_iot_mock_mqtt_adapter_last_client();
    if (!m)
    {
      break;
    }
    assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
    if (!sub)
    {
      break;
    }
    assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_true(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
  assert_int_equal(az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_DPS);
  /* It got there by exhausting the policy, not by faulting on the first
   * failure. */
  assert_true(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING));
  assert_int_equal(az_iot_test_count_state(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING), 3);
}

/* ------------------------------------------------------------------------- */
/* one provisioning session, refcounted                                      */
/* ------------------------------------------------------------------------- */

/** @brief Provisions with a feature client holding the session: registered, session kept. */
static az_iot_mock_mqtt_client* provision_with_a_held_session(az_iot_test_conn* fx)
{
  fx->client->dps_session_wanted = true;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->dps_mqtt), dps);
  return dps;
}

/** @brief Asserts the hub session waits for the provisioning session: no hub client. */
static void assert_hub_waits(const az_iot_test_conn* fx)
{
  assert_null(fx->client->active_client);
  assert_true(fx->client->hub_waits_for_provisioning_session);
  assert_int_equal(fx->client->reconnect_due_ms, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
}

/** @brief Counts the registration requests @p dps published. */
static size_t count_registration_publishes(az_iot_mock_mqtt_client* dps)
{
  size_t n = 0;
  for (size_t i = 0; i < az_iot_mock_mqtt_client_call_count(dps); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(dps, i);
    if (call->kind == AZ_IOT_MOCK_CALL_PUBLISH
        && strncmp(call->topic, "$dps/registrations/PUT/", 23) == 0)
    {
      ++n;
    }
  }
  return n;
}

/* A device with a feature client attached keeps ONE provisioning connection
 * across registration, and the hub session waits for it: the two sessions
 * never coexist. */
static void a_held_session_survives_registration_and_the_hub_waits_for_it(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = provision_with_a_held_session(fx);

  /* Same session object, still SUBACKed and usable. */
  assert_true(az_iot_connection_client__dps_session_ready(fx->client));
  /* And the registration ref is gone: registration is over, the holder is not. */
  assert_false(fx->client->dps_registration_ref);

  /* The assignment is adopted, but no hub client was created beside the session. */
  assert_string_equal(fx->client->opts.iothub_hostname, "myhub.azure-devices.net");
  assert_ptr_equal(az_iot_mock_mqtt_adapter_last_client(), dps);
  assert_hub_waits(fx);
  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(i, SIZE_MAX);
  assert_int_equal(fx->log.reasons[i], AZ_IOT_OK);
  assert_false(fx->log.recovery_present[i]);
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_SETTING_UP), 0);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* The bootstrap: a feature client holds registration for its exchange and the
 * session after it. The hub starts only once it lets go, on the assignment
 * just obtained: no second registration. */
static void a_bootstrap_hold_defers_the_hub_until_released(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(az_iot_connection_client__dps_hold_acquire(fx->client), AZ_IOT_OK);
  fx->client->dps_session_wanted = true;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(az_iot_connection_client__dps_hold_is_active(fx->client));
  assert_int_equal(count_registration_publishes(dps), 0);

  /* The feature client's exchange, then registration. */
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "$dps/registrations/GET/feature/?$rid=su1";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  assert_int_equal(az_iot_connection_client__dps_publish(fx->client, &msg), AZ_IOT_OK);
  az_iot_connection_client__dps_hold_release(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(count_registration_publishes(dps), 1);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_true(az_iot_connection_client__dps_session_ready(fx->client));
  assert_hub_waits(fx);

  /* Released: the session ends, then the hub connects to the assigned hub. */
  assert_int_equal(count_registration_publishes(dps), 1);
  fx->log.count = 0;
  az_iot_connection_client__dps_session_release(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(fx->client->dps_mqtt);
  assert_false(fx->client->hub_waits_for_provisioning_session);
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_string_equal(last_connect_host(hub), "myhub.azure-devices.net");
  assert_true(
      az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_IDLE)
      < az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_SETTING_UP));
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_SETTING_UP), 0);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

/** @brief Provisions without a held session and connects the hub. */
static az_iot_mock_mqtt_client* provision_to_hub_connected(az_iot_test_conn* fx)
{
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  return hub;
}

/**
 * @brief A feature client asks for a provisioning session while the hub is up.
 * @return The provisioning session, SUBACKed, once the hub session has ended.
 */
static az_iot_mock_mqtt_client* open_feature_session_after_the_hub(
    az_iot_test_conn* fx,
    az_iot_mock_mqtt_client* hub)
{
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  /* The hub session is ended first: DISCONNECT sent, no provisioning client yet. */
  assert_non_null(az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT));
  assert_null(fx->client->dps_mqtt);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_null(fx->client->dps_mqtt);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_hub_waits(fx);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_client_from(fx->client->dps_mqtt);
  assert_non_null(dps);
  assert_ptr_equal(az_iot_mock_mqtt_adapter_last_client(), dps);
  assert_string_equal(last_connect_host(dps), "global.azure-devices-provisioning.net");

  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_OK);
  assert_hub_waits(fx);
  return dps;
}

/* The operational case: a feature client's provisioning session ends the hub
 * session first, as planned, and the hub reconnects to the cached assignment
 * once the session is released -- without registering again. */
static void a_feature_session_ends_the_hub_session_first(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connected(fx);
  fx->log.count = 0;

  az_iot_mock_mqtt_client* dps = open_feature_session_after_the_hub(fx, hub);

  /* The hub went to RETRY_PENDING, planned (reason AZ_IOT_OK, no recovery),
   * before the provisioning session started. */
  size_t paused
      = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(paused, SIZE_MAX);
  assert_int_equal(fx->log.reasons[paused], AZ_IOT_OK);
  assert_false(fx->log.recovery_present[paused]);
  assert_true(
      paused < az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_SETTING_UP));
  /* No registration on the feature client's session. */
  assert_int_equal(count_registration_publishes(dps), 0);
  assert_null(az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_PUBLISH));

  /* Released: the session ends from the pump, then the hub reconnects. */
  fx->log.count = 0;
  az_iot_connection_client__dps_session_release(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(fx->client->dps_mqtt);
  hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->active_client), hub);
  assert_string_equal(last_connect_host(hub), "myhub.azure-devices.net");
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_SETTING_UP), 0);
  assert_true(
      az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_IDLE)
      < az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_SETTING_UP));
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

/* Ending the hub session for a feature client is planned, not a failure: it
 * neither climbs the hub ladder nor counts toward re-provisioning. */
static void a_session_end_for_a_feature_client_does_not_count_toward_reprovisioning(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connected(fx);

  for (unsigned round = 0; round <= REPROVISION_THRESHOLD; ++round)
  {
    (void)open_feature_session_after_the_hub(fx, hub);
    assert_int_equal(fx->client->consecutive_hub_connect_failures, 0);
    assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_HUB], 0);
    assert_false(fx->client->needs_reprovision);

    az_iot_connection_client__dps_session_release(fx->client);
    (void)az_iot_connection_client_do_work(fx->client, 0);
    hub = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(hub);
    assert_string_equal(last_connect_host(hub), "myhub.azure-devices.net");
    assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    assert_int_equal(
        az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
        AZ_IOT_CONN_STATE_CONNECTED);
  }
  assert_int_equal(fx->client->consecutive_hub_connect_failures, 0);
  assert_false(fx->client->needs_reprovision);
}

/* close() while the hub session is being ended for a feature client: the hub
 * settles at IDLE and no provisioning session opens. */
static void close_while_the_hub_ends_for_a_feature_session_settles_idle(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connected(fx);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_null(fx->client->active_client);
  assert_null(fx->client->dps_mqtt);
  assert_false(fx->client->hub_waits_for_provisioning_session);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* deinit() while the hub session waits ends the provisioning session. */
static void deinit_while_the_hub_waits_ends_the_held_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connected(fx);
  (void)open_feature_session_after_the_hub(fx, hub);

  assert_int_equal(az_iot_connection_client_deinit(fx->client), AZ_IOT_OK);
  assert_null(fx->client->dps_mqtt);
  assert_null(fx->client->active_client);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
}

/** @brief Counts a hub PUBACK and keeps its result. */
typedef struct puback_record
{
  int count;
  az_iot_result result;
} puback_record;

static void record_puback(az_iot_result status, void* user_ctx)
{
  puback_record* record = (puback_record*)user_ctx;
  record->count++;
  record->result = status;
}

/** @brief Publishes a QoS 1 message on the hub session; returns its packet id. */
static uint16_t publish_awaiting_puback_on_hub(
    az_iot_test_conn* fx,
    az_iot_mock_mqtt_client* hub,
    puback_record* record)
{
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "devices/ut-device/messages/events/";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  assert_int_equal(
      az_iot_connection_client__publish(fx->client, fx, &msg, record_puback, record), AZ_IOT_OK);
  return az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_PUBLISH)->packet_id;
}

/**
 * @brief Connects the hub with a PUBACK awaited, then asks for a provisioning session: the hub
 * session settles, CONNECTED, no DISCONNECT yet, new tracked sends held.
 */
static az_iot_mock_mqtt_client* start_settling_for_a_provisioning_session(
    az_iot_test_conn* fx,
    puback_record* record,
    uint16_t* packet_id)
{
  az_iot_mock_mqtt_client* hub = provision_to_hub_connected(fx);
  *packet_id = publish_awaiting_puback_on_hub(fx, hub, record);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  assert_true(az_iot_connection_client__holds_sends_for_session_end(fx->client));
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_null(fx->client->dps_mqtt);
  return hub;
}

/* The hub session ended for a provisioning session first lets its deliveries settle: it waits for
 * an awaited PUBACK, and ends as soon as it is in. */
static void a_session_end_for_a_provisioning_session_waits_for_its_deliveries(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  puback_record record = { 0 };
  uint16_t packet_id = 0;
  az_iot_mock_mqtt_client* hub = start_settling_for_a_provisioning_session(fx, &record, &packet_id);
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  assert_null(fx->client->dps_mqtt);

  assert_true(az_iot_mock_mqtt_client_inject_puback(hub, packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(record.count, 1);
  assert_int_equal(record.result, AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 1);

  fx->log.count = 0;
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_hub_waits(fx);
  assert_non_null(fx->client->dps_mqtt);
  size_t paused
      = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(paused, SIZE_MAX);
  assert_int_equal(fx->log.reasons[paused], AZ_IOT_OK);
  assert_int_equal(fx->client->consecutive_hub_connect_failures, 0);
  assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_HUB], 0);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* Keeps whether the settle bound's warning was logged. */
static void capture_settle_bound_warning(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  (void)file;
  (void)line;
  if (level == AZ_IOT_LOG_LEVEL_WARN && strcmp(component, AZ_IOT_LOG_COMPONENT_CONNECTION) == 0
      && strstr(msg, "unsettled at the settle bound") != NULL)
  {
    *(bool*)user_ctx = true;
  }
}

/* The settle bound ends the wait with a warning: the PUBACK still awaited completes
 * NOT_CONNECTED, and the end stays planned. */
static void a_session_end_for_a_provisioning_session_settles_for_at_most_its_bound(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  puback_record record = { 0 };
  uint16_t packet_id = 0;
  az_iot_mock_mqtt_client* hub = start_settling_for_a_provisioning_session(fx, &record, &packet_id);
  assert_true(
      az_iot_deadline__remaining_ms(
          &fx->client->planned_hub_session_end.drain_deadline, az_iot_time_mono_ms())
      <= 5000u);

  bool warned = false;
  az_iot_log_sink sink = { .sink = capture_settle_bound_warning,
                           .user_ctx = &warned,
                           .min_level = AZ_IOT_LOG_LEVEL_WARN };
  az_iot_connection_client__planned_hub_session_end_force_timeout(fx->client);
  az_iot_log_set_global_sink(&sink);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_log_set_global_sink(NULL);
  assert_true(warned);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 1);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(record.count, 1);
  assert_int_equal(record.result, AZ_IOT_ERR_NOT_CONNECTED);
  assert_hub_waits(fx);
  assert_int_equal(fx->client->consecutive_hub_connect_failures, 0);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* close() during the settle takes the end over: the hub settles at IDLE and no provisioning
 * session opens. */
static void close_during_the_settle_for_a_provisioning_session_settles_idle(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  puback_record record = { 0 };
  uint16_t packet_id = 0;
  az_iot_mock_mqtt_client* hub = start_settling_for_a_provisioning_session(fx, &record, &packet_id);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_null(fx->client->active_client);
  assert_null(fx->client->dps_mqtt);
  assert_false(fx->client->hub_waits_for_provisioning_session);
  assert_false(fx->client->planned_hub_session_end.for_provisioning_session);
  assert_false(az_iot_connection_client__holds_sends_for_session_end(fx->client));
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(record.count, 1);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* A link lost during the settle ends it as a lost session: nothing is held any more, and the end
 * is not reported as planned. */
static void a_link_lost_during_the_settle_for_a_provisioning_session_ends_it(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  puback_record record = { 0 };
  uint16_t packet_id = 0;
  az_iot_mock_mqtt_client* hub = start_settling_for_a_provisioning_session(fx, &record, &packet_id);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  /* The pass below ends the session and destroys the hub client. */
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(fx->client->active_client);
  assert_false(az_iot_connection_client__holds_sends_for_session_end(fx->client));
  assert_false(fx->client->planned_hub_session_end.for_provisioning_session);
  assert_false(fx->client->hub_waits_for_provisioning_session);
  assert_int_equal(record.count, 1);
  assert_int_equal(record.result, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* A provisioning session released before the settle ends: the hub session stays, and new tracked
 * sends go out again. */
static void a_release_during_the_settle_keeps_the_hub_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  puback_record record = { 0 };
  uint16_t packet_id = 0;
  az_iot_mock_mqtt_client* hub = start_settling_for_a_provisioning_session(fx, &record, &packet_id);

  az_iot_connection_client__dps_session_release(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_false(az_iot_connection_client__holds_sends_for_session_end(fx->client));
  assert_false(fx->client->planned_hub_session_end.for_provisioning_session);
  assert_true(az_iot_mock_mqtt_client_inject_puback(hub, packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(record.count, 1);
  assert_int_equal(record.result, AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->active_client), hub);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_null(fx->client->dps_mqtt);
}

/* An X.509 hub session does not inherit the expiry of a token an earlier session used: an expired
 * one does not end its settle at once. */
static void an_earlier_session_token_does_not_end_an_x509_settle(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->hub_session_token_expiry_ms = 1u;
  fx->client->hub_session_token_expiry_unix_seconds = 1u;
  puback_record record = { 0 };
  uint16_t packet_id = 0;
  (void)start_settling_for_a_provisioning_session(fx, &record, &packet_id);
  assert_int_equal(fx->client->hub_session_token_expiry_ms, 0);
  assert_int_equal(fx->client->hub_session_token_expiry_unix_seconds, 0);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* Releases the provisioning session from an UNSETTLED_QUERY, reporting nothing unsettled. */
static void release_on_unsettled_query(const az_iot_connection_feature_event* event, void* user_ctx)
{
  (void)event;
  az_iot_connection_client__dps_session_release((az_iot_connection_client*)user_ctx);
}

/* A release from the settle's own UNSETTLED_QUERY keeps the hub session: no DISCONNECT for the
 * withdrawn request. */
static void a_release_from_the_unsettled_query_keeps_the_hub_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connected(fx);
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client,
          AZ_IOT_CONNECTION_FEATURE_EVENT_UNSETTLED_QUERY,
          release_on_unsettled_query,
          fx->client),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  assert_false(az_iot_connection_client__holds_sends_for_session_end(fx->client));
  assert_false(fx->client->planned_hub_session_end.for_provisioning_session);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  az_iot_connection_client__remove_feature_observer(
      fx->client, release_on_unsettled_query, fx->client);
}

/* deinit() during the settle ends the hub session without calling back. */
static void deinit_during_the_settle_for_a_provisioning_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  puback_record record = { 0 };
  uint16_t packet_id = 0;
  (void)start_settling_for_a_provisioning_session(fx, &record, &packet_id);

  assert_int_equal(az_iot_connection_client_deinit(fx->client), AZ_IOT_OK);
  assert_null(fx->client->active_client);
  assert_null(fx->client->dps_mqtt);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  assert_int_equal(record.count, 0);
}

/* The mirror image, and the behaviour every device without a feature client
 * gets: nobody holds it, so registration is the end of it.
 *
 * Two places enforce this -- dps_apply_deferred() drops it immediately, and the
 * pump closes any session nobody holds -- so this pins the INVARIANT rather
 * than either mechanism. Existing assignment tests cover the immediate drop. */
static void an_unheld_session_is_dropped_at_registration(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_non_null(fx->client->dps_mqtt);

  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_null(fx->client->dps_mqtt);
  /* Announced, not merely applied: the DPS lifecycle settles. */
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_DISCONNECTING), 1);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
}

/* Releasing the last ref closes the session -- but from the PUMP, never from
 * release itself. Release is reachable from inside a message callback, where
 * freeing the adapter would free the object still being dispatched on. The
 * hub session that waited for it starts in the same pass. */
static void releasing_the_last_ref_closes_the_session_from_the_pump(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = provision_with_a_held_session(fx);

  az_iot_connection_client__dps_session_release(fx->client);
  /* Still there: release must not free anything itself, nor start the hub. */
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->dps_mqtt), dps);
  assert_hub_waits(fx);

  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(fx->client->dps_mqtt);
  assert_non_null(fx->client->active_client);
}

/* A session kept across registration sits at DPS_PHASE_DONE. A pump gated on
 * the registration phases would never service it, so nothing inbound would
 * arrive on the very session the refcount kept alive -- the holder would see a
 * connection that is "ready" and permanently silent. */
static void a_kept_session_is_still_pumped(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = provision_with_a_held_session(fx);

  size_t before = az_iot_mock_mqtt_client_count_of(dps, AZ_IOT_MOCK_CALL_PROCESS_LOOP);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(az_iot_mock_mqtt_client_count_of(dps, AZ_IOT_MOCK_CALL_PROCESS_LOOP) > before);
  assert_hub_waits(fx);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* close() must end the PROVISIONING session too, and the hub session waiting
 * for it must not start afterwards.
 *
 * The refs themselves SURVIVE: they are an interest in the session, not in
 * this particular one, so the next open() reopens for the same holder. */
static void close_ends_a_session_held_by_a_feature_client(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)provision_with_a_held_session(fx);
  assert_hub_waits(fx);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);

  assert_null(fx->client->dps_mqtt);
  assert_false(fx->client->hub_waits_for_provisioning_session);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);
  /* The interest is untouched, so a later open() serves it again. */
  assert_true(fx->client->dps_session_wanted);

  /* Closed: neither session comes back on its own. */
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(fx->client->active_client);
  assert_null(fx->client->dps_mqtt);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* close() from a FAULTED scope must end a provisioning session its users hold.
 *
 * The FAULTED and RETRY_PENDING branches return early, and each used to return
 * without touching the provisioning session -- which the pump would not
 * collect either while a ref was held. The teardown therefore has to happen
 * before every branch, not inside the ordinary one. */
static void close_from_a_faulted_registration_still_ends_the_held_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  /* An assignment this SDK cannot use is terminal; the session its user
   * holds is untouched by that. */
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_profile_unknown));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_non_null(fx->client->dps_mqtt);
  assert_null(fx->client->active_client);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);

  assert_null(fx->client->dps_mqtt);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  assert_true(fx->client->dps_session_wanted);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* A registration must adopt a session its users hold, not build a second one.
 *
 * An unconditional dps_start() would overwrite dps_mqtt, orphaning that
 * socket and losing any exchange in flight on it. */
static void count_dps_tick(const az_iot_connection_feature_event* event, void* user_ctx)
{
  (void)event;
  ++*(int*)user_ctx;
}

static void a_registration_adopts_the_session_its_users_hold(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mqtt_client* held = fx->client->dps_mqtt;
  assert_non_null(held);

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  /* Same session object: adopted, not replaced. */
  assert_ptr_equal(fx->client->dps_mqtt, held);
  /* And the registration really is running on it. */
  assert_true(fx->client->dps_registration_ref);
  assert_int_equal(count_registration_publishes(dps), 1);

  /* do_work() returns early while a registration runs; tick observers still run. */
  int ticks = 0;
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client, AZ_IOT_CONNECTION_FEATURE_EVENT_TICK, count_dps_tick, &ticks),
      AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(fx->client->dps_registration_ref);
  assert_int_equal(ticks, 1);
  az_iot_connection_client__remove_feature_observer(fx->client, count_dps_tick, &ticks);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* Process-loop hook: record the wait the client was given. */
static void record_process_loop_timeout(az_iot_mock_mqtt_client* m, void* ctx)
{
  *(uint32_t*)ctx = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms;
}

/* A registration that adopts its users' session before its SUBACK owns it: a
 * passed readiness bound, which only a users' session is ended for, does not
 * cut the wait to 0 either. */
static void an_adopted_session_waits_past_its_readiness_bound(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_false(az_iot_connection_client__dps_session_ready(fx->client));
  assert_int_not_equal(fx->client->dps_session_ready_deadline_ms, 0);

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_true(fx->client->dps_registration_ref);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->dps_mqtt), dps);

  uint32_t dps_wait = 0;
  az_iot_mock_mqtt_client_set_process_loop_hook(dps, record_process_loop_timeout, &dps_wait);
  fx->client->dps_session_ready_deadline_ms = 1;
  (void)az_iot_connection_client_do_work(fx->client, 5000u);
  assert_true(dps_wait > 0u);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->dps_mqtt), dps);
  az_iot_mock_mqtt_client_set_process_loop_hook(dps, NULL, NULL);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* A session user must not be able to open one while a registration retry is
 * scheduled.
 *
 * Opening moves the DPS lifecycle to CONNECTING without consuming the pending
 * deadline, so the retry gate -- which matches on RETRY_PENDING -- stops
 * matching. The registration never fires and the device stays unregistered. */
static void a_pending_retry_refuses_a_new_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  /* A registration failure schedules a DPS retry. */
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(fx->client->reconnect_due_ms, 0);

  /* Refused, and the pending retry is left intact. */
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_null(fx->client->dps_mqtt);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(fx->client->reconnect_due_ms, 0);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* A feature client cannot register on the session it wants: registration runs
 * only while the CONNECTION CLIENT holds the registration ref. Without that
 * rule a session opened for a feature client would take the assignment path,
 * rewrite the host and role, and move the hub session to a new assignment. */
static void a_session_without_the_registration_ref_does_not_register(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  /* Opened by the holder, with no open() anywhere: no registration ref. */
  fx->client->dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_false(fx->client->dps_registration_ref);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Ready for the holder, and nothing was published: no registration. */
  assert_true(az_iot_connection_client__dps_session_ready(fx->client));
  assert_null(az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH));

  az_iot_connection_client__dps_session_release(fx->client);
}

/* dps_apply_deferred() also finalizes sessions held by their USERS. Those can
 * only reach it by failing, and the registration retry must not apply to them.
 * The hub session that waited for it reconnects, with no failure reported for
 * the application's connection, while the session's users are paced. */
static void a_failing_feature_held_session_lets_the_waiting_hub_reconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connected(fx);
  fx->log.count = 0;

  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_hub_waits(fx);
  /* A session held only by a feature client: no registration ref. */
  assert_false(fx->client->dps_registration_ref);
  az_iot_mock_mqtt_client* aux = az_iot_mock_mqtt_client_from(fx->client->dps_mqtt);
  assert_non_null(aux);

  assert_true(az_iot_mock_mqtt_client_inject_connected(aux, AZ_IOT_ERR_MQTT));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  /* The user-held session is gone and paced; the hub reconnects to its
   * assignment, and no failure was reported for it. */
  assert_null(fx->client->dps_mqtt);
  assert_int_not_equal(fx->client->dps_user_retry._internal.due_ms, 0);
  assert_false(fx->client->hub_waits_for_provisioning_session);
  hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->active_client), hub);
  assert_string_equal(last_connect_host(hub), "myhub.azure-devices.net");
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_RETRY_PENDING), 1);
  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(fx->log.reasons[i], AZ_IOT_OK);
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
  assert_int_equal(fx->client->consecutive_hub_connect_failures, 0);

  /* Paced: asking again does not end the hub session before the retry is due. */
  fx->client->dps_user_retry._internal.due_ms = az_iot_time_mono_ms() + 60000u;
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_null(az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT));
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* --- pacing for a session held by its users ------------------------------ */

/* Bring up a provisioning session held only by a feature client, then fail it.
 * Returns with the session gone and the pacing recorded. */
static void fail_a_user_held_session(az_iot_test_conn* fx)
{
  fx->client->dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_false(fx->client->dps_registration_ref);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_MQTT));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_null(fx->client->dps_mqtt);
}

/* THE DEFECT. A user-held session that fails settles the DPS scope at IDLE --
 * correctly, because faulting would be wrong and scheduling a reconnect would
 * retry the hub session for nothing. But IDLE is what dps_session_ensure() lets through, so before
 * this change the next pump tick opened another session: a full TLS handshake,
 * CONNECT and SUBSCRIBE per tick against a service that is already failing. */
static void a_failed_user_session_is_not_reopened_immediately(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  fail_a_user_held_session(fx);

  /* The scope really is IDLE: the gate under test is the new one, not the
   * pre-existing FAULTED/RETRY_PENDING gate. */
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  assert_int_not_equal(fx->client->dps_user_retry._internal.due_ms, 0);

  /* Asking again, repeatedly, opens nothing. */
  for (int i = 0; i < 5; ++i)
  {
    assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
    assert_null(fx->client->dps_mqtt);
  }

  az_iot_connection_client__dps_session_release(fx->client);
}

/* The pacing is a delay, not a refusal: once the deadline passes the holder
 * gets its session. Without this the fix would strand every feature client. */
static void a_user_session_reopens_once_the_backoff_expires(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  fail_a_user_held_session(fx);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_null(fx->client->dps_mqtt);

  /* Move the deadline into the past rather than sleeping. */
  fx->client->dps_user_retry._internal.due_ms = az_iot_time_mono_ms() - 1u;
  fx->client->dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  assert_non_null(fx->client->dps_mqtt);
  /* Consumed on firing, so it cannot authorize a second attempt. */
  assert_int_equal(fx->client->dps_user_retry._internal.due_ms, 0);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* Keeps the last INFO "dps session retry" line. */
static void capture_session_retry(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  char* out = (char*)user_ctx;
  (void)file;
  (void)line;
  if (level == AZ_IOT_LOG_LEVEL_INFO && strcmp(component, AZ_IOT_LOG_COMPONENT_CONNECTION) == 0
      && strncmp(msg, "dps session retry ", 18) == 0)
  {
    size_t n = strlen(msg);
    n = n < 127u ? n : 127u;
    memcpy(out, msg, n);
    out[n] = '\0';
  }
}

/* A provisioning-session retry for its holders is visible at INFO, with its
 * attempt and delay. */
static void a_user_session_retry_is_logged(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  char logged[128] = { 0 };
  az_iot_log_sink sink
      = { .sink = capture_session_retry, .user_ctx = logged, .min_level = AZ_IOT_LOG_LEVEL_INFO };
  fx->client->dps_session_wanted = true;

  az_iot_log_set_global_sink(&sink);
  fail_a_user_held_session(fx);
  az_iot_log_set_global_sink(NULL);

  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 1u);
  assert_non_null(strstr(logged, "dps session retry 1 in "));
  assert_non_null(strstr(logged, " ms"));
  az_iot_connection_client__dps_session_release(fx->client);
}

/* The delay climbs. A flat retry is still a herd; the whole point of routing
 * this through the configured policy is that it inherits the ladder. */
static void repeated_user_session_failures_climb_the_ladder(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  /* Room to climb, and no bound in the way. */
  fx->client->opts.reconnection_policy.initial_delay_ms = 10000u;
  fx->client->opts.reconnection_policy.max_delay_ms = 1000000u;
  fx->client->opts.reconnection_policy.max_attempts = 0u;
  fx->client->opts.reconnection_policy.jitter_pct = 0u;

  fail_a_user_held_session(fx);
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 1u);
  uint64_t first = fx->client->dps_user_retry._internal.due_ms - az_iot_time_mono_ms();

  fx->client->dps_user_retry._internal.due_ms = az_iot_time_mono_ms() - 1u;
  fail_a_user_held_session(fx);
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 2u);
  uint64_t second = fx->client->dps_user_retry._internal.due_ms - az_iot_time_mono_ms();

  assert_true(second > first);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* The registration ladder must not pay for a user session's outage. They are
 * separate budgets for the same reason the DPS and HUB ladders are: a device
 * whose side channel flapped must still have attempts left for the
 * re-provisioning it may need afterwards. */
static void a_user_session_failure_does_not_spend_the_registration_budget(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  for (int i = 0; i < 3; ++i)
  {
    fx->client->dps_user_retry._internal.due_ms = 0;
    fail_a_user_held_session(fx);
  }

  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 3u);
  assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_DPS], 0u);
  assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_HUB], 0u);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* Retries disabled means initial_delay_ms == 0, and az_iot_retry_policy__delay_ms()
 * returns a 0 ms delay for that -- which would pace nothing. The refusal has to
 * be explicit, or "no retries" would be the one setting that reproduces the
 * hot loop this change exists to remove. */
static void retries_disabled_refuses_rather_than_pacing_at_zero(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  fx->client->opts.reconnection_policy.initial_delay_ms = 0u;

  fail_a_user_held_session(fx);

  assert_true(fx->client->dps_user_retry_blocked);
  /* A settled answer the holder can report, not a deadline that expires. */
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(
        az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_NOT_SUPPORTED);
    assert_null(fx->client->dps_mqtt);
  }

  az_iot_connection_client__dps_session_release(fx->client);
}

/* max_attempts bounds this ladder too. */
static void a_spent_user_session_budget_settles(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  fx->client->opts.reconnection_policy.max_attempts = 2u;

  for (int i = 0; i < 2; ++i)
  {
    fx->client->dps_user_retry._internal.due_ms = 0;
    fail_a_user_held_session(fx);
    assert_false(fx->client->dps_user_retry_blocked);
  }
  fx->client->dps_user_retry._internal.due_ms = 0;
  fail_a_user_held_session(fx);

  assert_true(fx->client->dps_user_retry_blocked);
  assert_int_equal(
      az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_NOT_SUPPORTED);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* close() is the documented exit from a settled refusal, and it clears this
 * ladder as it clears the others. Without it a device that spent the budget
 * could never get a provisioning session again. */
static void close_clears_a_settled_user_session_refusal(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  fx->client->opts.reconnection_policy.initial_delay_ms = 0u;

  fail_a_user_held_session(fx);
  assert_true(fx->client->dps_user_retry_blocked);

  /* Both scopes are IDLE here, so this takes close()'s idempotent early
   * return -- which is the DPS-only device, and the case the reset has to
   * survive. */
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);

  assert_false(fx->client->dps_user_retry_blocked);
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 0u);
  assert_int_equal(fx->client->dps_user_retry._internal.due_ms, 0u);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* The release ends the demand. A later want is NEW demand and must not
 * inherit a backoff, or a latched refusal, earned by its predecessor. */
static void the_release_clears_the_user_session_ladder(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  fx->client->opts.reconnection_policy.initial_delay_ms = 0u;

  fail_a_user_held_session(fx);
  assert_true(fx->client->dps_user_retry_blocked);

  az_iot_connection_client__dps_session_release(fx->client);
  assert_false(fx->client->dps_session_wanted);
  assert_false(fx->client->dps_user_retry_blocked);
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 0u);
}

/* A session that comes up is proof the service is reachable, so the ladder it
 * climbed is spent evidence. Without this reset a device whose side channel
 * flapped occasionally would ratchet its backoff up for the life of the
 * client. */
static void a_user_session_coming_up_resets_the_ladder(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  fail_a_user_held_session(fx);
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 1u);

  /* Let it through, then bring the next session all the way up. */
  fx->client->dps_user_retry._internal.due_ms = az_iot_time_mono_ms() - 1u;
  fx->client->dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_true(az_iot_connection_client__dps_session_ready(fx->client));
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 0u);
  assert_int_equal(fx->client->dps_user_retry._internal.due_ms, 0u);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* A SYNCHRONOUS dps_start() failure -- the adapter cannot be built, or connect()
 * refuses inline -- never reaches dps_finalize(), so the deferred path does not
 * pace it. Without pacing here the caller gets the error and asks again on the
 * very next pump tick: the same hot loop, on the path least likely to fix
 * itself. */
static void a_synchronous_start_failure_is_paced_too(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;

  az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_MQTT);
  fx->client->dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_not_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_OK);
  assert_null(fx->client->dps_mqtt);

  /* Paced, and asking again opens nothing. */
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, 1u);
  assert_int_not_equal(fx->client->dps_user_retry._internal.due_ms, 0u);
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);
    assert_null(fx->client->dps_mqtt);
  }

  az_iot_connection_client__dps_session_release(fx->client);
}

/* A throttle or a server error carries a retry-after, and that is the service
 * telling the device when it may come back. It must win over the policy's own
 * backoff, or routing this failure through the policy (which this change does)
 * would let a throttled device retry sooner than it was asked to. */
static void a_service_retry_after_outranks_the_policy_backoff(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  /* A request-level throttle: 4xx/5xx response topic with retry-after, and a
   * body carrying errorCode/message and no operationId. The parser reports it
   * as FAILED, the same branch an operation-level failure takes. */
  static const char k_throttled_body[]
      = "{\"errorCode\":429001,\"trackingId\":\"t-1\",\"message\":\"Too many requests.\"}";
  assert_true(inject_dps_response(
      m, "$dps/registrations/res/429/?$rid=1&retry-after=30", k_throttled_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);

  /* The policy in this fixture would have retried after REPROVISION_DELAY_MS
   * (10 s). The service asked for 30 s, so the deadline must be beyond it. */
  uint64_t now = az_iot_time_mono_ms();
  assert_true(fx->client->reconnect_due_ms > now + 20000ull);

  /* And no new provisioning session is opened when the policy's own delay
   * elapses. The failed session was destroyed, which clears the mock's cached
   * last client, so a non-NULL one here would mean a retry was issued. */
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  az_iot_test_age_retry_schedule_ms(fx->client, REPROVISION_DELAY_MS);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
}

static void dps_connack_failure_faults(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_IDENTITY_REJECTED));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_IDENTITY_REJECTED);
}

/** @brief Provision, then return the hub session's mock client before its CONNACK. */
static az_iot_mock_mqtt_client* hub_open_after_assignment(az_iot_test_conn* fx)
{
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  return hub;
}

/** @brief Observer that, on the first hub IDLE carrying error detail, has a feature holder start
 * its provisioning session with a connect that fails, so new detail is staged while that event is
 * still dispatched. */
typedef struct
{
  az_iot_connection_client* client;
  bool started;
  az_iot_result ensure_result;
} dps_starting_observer;

static void start_dps_on_hub_failure(const az_iot_connection_state_event* event, void* user_ctx)
{
  dps_starting_observer* o = (dps_starting_observer*)user_ctx;
  if (event->scope != AZ_IOT_CONN_SCOPE_HUB || event->state != AZ_IOT_CONN_STATE_IDLE
      || event->error == NULL || o->started)
  {
    return;
  }
  o->started = true;
  az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_MQTT);
  o->ensure_result = az_iot_connection_client__dps_session_ensure(o->client);
}

/* An event's error message is the one staged for it, even when an earlier observer stages new
 * detail (a feature holder starting its provisioning session, whose connect fails) before later
 * observers see the event. */
static void the_error_message_is_stable_while_an_event_is_dispatched(void** state)
{
  (void)state;
  az_iot_test_conn fx;
  memset(&fx, 0, sizeof(fx));
  az_iot_connection_client_options opts = dps_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx.client_storage, &opts), AZ_IOT_OK);
  fx.client = &fx.client_storage;
  dps_starting_observer starter = { fx.client, false, AZ_IOT_OK };
  /* Before the recording observer, so the event is altered before it is recorded. */
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx.client, start_dps_on_hub_failure, &starter),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx.client, az_iot_test_on_state, &fx.log),
      AZ_IOT_OK);
  az_iot_mock_mqtt_client* hub = hub_open_after_assignment(&fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx.client, 0);
  fx.client->dps_session_wanted = true;

  static const char reason[] = "server shutting down";
  assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(hub, 0x8B, reason));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx.client, 0);
  }

  assert_true(starter.started);
  size_t found = SIZE_MAX;
  for (size_t i = 0; i < fx.log.count && found == SIZE_MAX; ++i)
  {
    if (fx.log.scopes[i] == AZ_IOT_CONN_SCOPE_HUB && fx.log.states[i] == AZ_IOT_CONN_STATE_IDLE
        && fx.log.error_present[i])
    {
      found = i;
    }
  }
  assert_int_not_equal(found, SIZE_MAX);
  assert_int_equal(fx.log.error_codes[found], 0x8B);
  assert_string_equal(fx.log.error_message[found], reason);

  az_iot_connection_client__dps_session_release(fx.client);
  az_iot_test_connection_client_deinit(&fx.client_storage);
}

static void dps_suback_failure_faults(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_ERR_MQTT));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_MQTT);
}

/* A failed SUBACK drained after a DPS server DISCONNECT in the same process_loop belongs to the
 * ending session: the DISCONNECT's status and detail stand. */
static void dps_suback_failure_after_a_server_disconnect_is_ignored(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);

  static const char reason[] = "server shutting down";
  az_iot_mqtt_event disconnect;
  memset(&disconnect, 0, sizeof(disconnect));
  disconnect.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  disconnect.status = az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x8B);
  disconnect.protocol_code = 0x8B;
  disconnect.reason_string = reason;
  disconnect.reason_string_len = sizeof(reason) - 1;
  az_iot_mock_mqtt_client_set_events_per_loop(m, SIZE_MAX);
  fx->log.count = 0;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &disconnect));
  assert_true(az_iot_mock_mqtt_client_inject_suback_refusal(m, sub->packet_id, 0x87));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t found = SIZE_MAX;
  for (size_t i = 0; i < fx->log.count && found == SIZE_MAX; ++i)
  {
    if (fx->log.scopes[i] == AZ_IOT_CONN_SCOPE_DPS && fx->log.error_present[i])
    {
      found = i;
    }
  }
  assert_int_not_equal(found, SIZE_MAX);
  assert_int_equal(fx->log.reasons[found], disconnect.status);
  assert_int_equal(fx->log.error_codes[found], 0x8B);
  assert_string_equal(fx->log.error_message[found], reason);
}

static void dps_disconnect_midflow_faults(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  /* The link drops between REGISTER and the assignment response. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_NOT_CONNECTED);
}

/* The body azure-sdk-for-c rejects (deviceId without assignedHub) is a DPS
 * verdict: it used to be reported as AZ_IOT_ERR_PROTOCOL. */
static void a_failed_reprovisioning_is_a_dps_verdict_not_a_protocol_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_reprovision_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(i, SIZE_MAX);
  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_DPS);
  assert_true(fx->log.is_retriable[i]);
  assert_true(fx->log.error_present[i]);
  assert_int_equal(fx->log.error_sources[i], AZ_IOT_CONN_ERR_SRC_DPS);
  assert_int_equal(fx->log.error_codes[i], 403);
  assert_string_equal(fx->log.error_message[i], "Unauthorized");
}

/* Inject @p body as the registration response; return the DPS FAULTED index,
 * asserting there was no retry. */
static size_t fault_without_retry(az_iot_test_conn* fx, const char* topic, const char* body)
{
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, topic, body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  /* Past the policy's delay, so a scheduled retry would have fired. */
  az_iot_test_age_retry_schedule_ms(fx->client, REPROVISION_DELAY_MS);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_RETRY_PENDING));
  assert_int_equal(fx->client->reconnect_due_ms, 0);
  assert_null(fx->client->dps_mqtt);
  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_FAULTED);
  assert_int_not_equal(i, SIZE_MAX);
  return i;
}

static void a_malformed_failed_body_faults_with_a_protocol_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  /* errorCode must be a number. */
  size_t i = fault_without_retry(
      fx,
      DPS_RESPONSE_TOPIC_ASSIGNED,
      "{\"operationId\":\"op-1\",\"status\":\"failed\","
      "\"registrationState\":{\"deviceId\":\"d\",\"errorCode\":\"403\"}}");

  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_PROTOCOL);
}

static void a_truncated_failed_body_faults_with_a_protocol_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  size_t i = fault_without_retry(
      fx,
      DPS_RESPONSE_TOPIC_ASSIGNED,
      "{\"operationId\":\"op-1\",\"status\":\"failed\","
      "\"registrationState\":{\"deviceId\":\"d\",\"errorCode\":403}");

  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_PROTOCOL);
}

static void a_failed_body_with_only_assigned_hub_faults_with_a_protocol_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  size_t i = fault_without_retry(
      fx,
      DPS_RESPONSE_TOPIC_ASSIGNED,
      "{\"operationId\":\"op-1\",\"status\":\"failed\","
      "\"registrationState\":{\"assignedHub\":\"h\",\"errorCode\":403}}");

  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_PROTOCOL);
}

static void a_failed_body_with_a_non_string_device_id_faults_with_a_protocol_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  size_t i = fault_without_retry(
      fx,
      DPS_RESPONSE_TOPIC_ASSIGNED,
      "{\"operationId\":\"op-1\",\"status\":\"failed\","
      "\"registrationState\":{\"deviceId\":7,\"errorCode\":403}}");

  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_PROTOCOL);
}

static void a_failed_body_with_trailing_content_faults_with_a_protocol_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  size_t i = fault_without_retry(
      fx,
      DPS_RESPONSE_TOPIC_ASSIGNED,
      "{\"operationId\":\"op-1\",\"status\":\"failed\","
      "\"registrationState\":{\"deviceId\":\"d\",\"errorCode\":403}} {}");

  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_PROTOCOL);
}

/* azure-sdk-for-c accepts "assigned" without a registrationState: both halves of the
 * assignment are absent (empty spans with NULL pointers). Found by fuzzing; the sanitizer
 * build catches a copy from those NULL pointers. */
static void an_assignment_without_registration_state_is_not_adopted(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(
      m, DPS_RESPONSE_TOPIC_ASSIGNED, "{\"operationId\":\"op-1\",\"status\":\"assigned\"}"));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_INVALID_ARG);
  assert_null(fx->client->opts.iothub_hostname);
}

/* Top-level errorCode/message are kept when registrationState has none, and
 * registrationState's own values win when it has them. */
static void a_failed_reprovisioning_keeps_the_top_level_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  size_t i = fault_without_retry(
      fx,
      DPS_RESPONSE_TOPIC_ASSIGNED,
      "{\"operationId\":\"op-1\",\"status\":\"failed\",\"errorCode\":401002,"
      "\"message\":\"top\",\"registrationState\":{\"deviceId\":\"d\"}}");

  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_DPS);
  assert_int_equal(fx->log.error_codes[i], 401002);
  assert_string_equal(fx->log.error_message[i], "top");
}

static void a_failed_reprovisioning_prefers_the_registration_state_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  size_t i = fault_without_retry(
      fx,
      DPS_RESPONSE_TOPIC_ASSIGNED,
      "{\"operationId\":\"op-1\",\"status\":\"failed\",\"errorCode\":401002,"
      "\"message\":\"top\",\"registrationState\":{\"deviceId\":\"d\",\"errorCode\":403,"
      "\"errorMessage\":\"nested\"}}");

  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_DPS);
  assert_int_equal(fx->log.error_codes[i], 403);
  assert_string_equal(fx->log.error_message[i], "nested");
}

static void capture_register_error(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  char* out = (char*)user_ctx;
  (void)file;
  (void)line;
  if (level == AZ_IOT_LOG_LEVEL_ERROR && strcmp(component, AZ_IOT_LOG_COMPONENT_DPS) == 0
      && strncmp(msg, "register: errorCode=", 20) == 0)
  {
    size_t n = strlen(msg);
    n = n < 255u ? n : 255u;
    memcpy(out, msg, n);
    out[n] = '\0';
  }
}

/* The failure log line carries the operationId with the service's verdict. */
static void a_failed_registration_logs_its_operation_id(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  char logged[256] = { 0 };
  az_iot_log_sink sink
      = { .sink = capture_register_error, .user_ctx = logged, .min_level = AZ_IOT_LOG_LEVEL_ERROR };
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  az_iot_log_set_global_sink(&sink);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_log_set_global_sink(NULL);

  assert_string_equal(
      logged, "register: errorCode=400207 errorMessage=Custom allocation failed operationId=op-1");
}

static void a_request_level_refusal_carries_the_service_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_REFUSED, k_refused_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(i, SIZE_MAX);
  assert_int_equal(fx->log.reasons[i], AZ_IOT_ERR_DPS);
  assert_true(fx->log.is_retriable[i]);
  assert_true(fx->log.error_present[i]);
  assert_int_equal(fx->log.error_sources[i], AZ_IOT_CONN_ERR_SRC_DPS);
  assert_int_equal(fx->log.error_codes[i], 401002);
  assert_string_equal(fx->log.error_message[i], "Unauthorized");
}

/* A registration response the SDK cannot parse has no knowable outcome, and
 * waiting longer cannot produce one. Failing the attempt (with the body in the
 * log) is recoverable; sitting in CONNECTING with no fault and no diagnostic is
 * indistinguishable from a hang. */
static void dps_malformed_response_faults_with_a_protocol_error(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, "{ not json"));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_PROTOCOL);
  /* Scoped: DPS does reach CONNECTED at its SUBACK; the HUB never did. */
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTED), 0);
}

/* MQTT permits an empty payload, and an adapter may legally report that as a
 * NULL pointer with zero length. An empty body cannot parse, so the diagnostic
 * path above runs -- and it must not hand that NULL to the logger's "%.*s",
 * which is undefined behaviour even at precision 0. The fault must still be
 * reported normally. */
static void dps_empty_response_body_faults_without_a_null_deref(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(az_iot_mock_mqtt_client_inject_message(
      m, DPS_RESPONSE_TOPIC_ASSIGNED, NULL, 0, AZ_IOT_MQTT_QOS_1));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_PROTOCOL);
  /* Scoped: DPS does reach CONNECTED at its SUBACK; the HUB never did. */
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTED), 0);
}

/**
 * @brief Deliver a valid body on @p topic and assert the attempt faults with a protocol error.
 * @details Each topic below failed a precondition in the azure-sdk-for-c response parser, whose
 * default handler spins forever. Found by fuzzing.
 */
static void assert_dps_response_topic_faults_with_a_protocol_error(
    az_iot_test_conn* fx,
    const char* topic)
{
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  assert_true(inject_dps_response(m, topic, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTED), 0);
}

static void dps_empty_response_topic_faults_with_a_protocol_error(void** state)
{
  assert_dps_response_topic_faults_with_a_protocol_error((az_iot_test_conn*)*state, "");
}

static void dps_response_topic_without_a_status_faults_with_a_protocol_error(void** state)
{
  assert_dps_response_topic_faults_with_a_protocol_error(
      (az_iot_test_conn*)*state, "$dps/registrations/res/");
}

static void dps_response_topic_with_an_empty_status_faults_with_a_protocol_error(void** state)
{
  assert_dps_response_topic_faults_with_a_protocol_error(
      (az_iot_test_conn*)*state, "$dps/registrations/res//?$rid=1");
}

static void dps_response_topic_with_an_empty_retry_after_faults_with_a_protocol_error(void** state)
{
  assert_dps_response_topic_faults_with_a_protocol_error(
      (az_iot_test_conn*)*state, "$dps/registrations/res/202/?$rid=1&retry-after=");
}

static void dps_response_topic_with_an_empty_retry_after_before_a_property_faults(void** state)
{
  assert_dps_response_topic_faults_with_a_protocol_error(
      (az_iot_test_conn*)*state, "$dps/registrations/res/202/?retry-after=&$rid=1");
}

/* A DPS identity the SDK cannot use must come back as an error, not as a hang.
 * These spans are handed to az_core, whose precondition handler in this build is
 * an infinite loop, so the check has to happen before that call: an empty or
 * missing registration id used to wedge the calling thread inside open(). */
static void dps_rejects_a_null_registration_id(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = { 0 };
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = NULL;

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_INVALID_ARG);
  az_iot_test_connection_client_deinit(&c);
}

static void dps_rejects_an_empty_registration_id(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = { 0 };
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "";

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_INVALID_ARG);
  az_iot_test_connection_client_deinit(&c);
}

/* A rejected open() must leave the client reusable, not stuck mid-provisioning. */
static void dps_rejected_identity_leaves_the_client_idle(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = { 0 };
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "";

  az_iot_test_state_log log = { 0 };
  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_add_state_observer(&c, az_iot_test_on_state, &log), AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_INVALID_ARG);
  assert_false(az_iot_test_saw_state(&log, AZ_IOT_CONN_STATE_CONNECTING));
  assert_false(az_iot_test_saw_state(&log, AZ_IOT_CONN_STATE_FAULTED));
  /* Reported and settled, with the step that refused it. */
  assert_int_equal(log.count, 2);
  assert_int_equal(log.states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_int_equal(log.scopes[1], AZ_IOT_CONN_SCOPE_DPS);
  assert_int_equal(log.states[1], AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(log.reasons[1], AZ_IOT_ERR_INVALID_ARG);
  assert_true(log.error_present[1]);
  assert_int_equal(log.error_sources[1], AZ_IOT_CONN_ERR_SRC_LOCAL);
  assert_string_equal(log.error_message[1], "dps.registration_id is not set");

  /* Still IDLE, so a corrected configuration can be opened on this instance. */
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_INVALID_ARG);
  az_iot_test_connection_client_deinit(&c);
}

/* ------------------------------------------------------------------------- */
/* connection profile                                                        */
/* ------------------------------------------------------------------------- */

/* A DPS client whose MQTT clients, from the mock adapter, may be of either version, so the
 * assignment is free to land on either generation -- which is the whole point of these tests. */
typedef struct profile_fixture
{
  az_iot_connection_client c;
  az_iot_test_state_log log;
} profile_fixture;

/** @brief Opens @p pf's client. */
static void profile_fixture_open(profile_fixture* pf)
{
  az_iot_connection_client_options opts = dps_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter();
  assert_int_equal(az_iot_test_connection_client_init(&pf->c, &opts), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_add_state_observer(&pf->c, az_iot_test_on_state, &pf->log),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&pf->c), AZ_IOT_OK);
}

/* Drive the provisioning leg through CONNACK/SUBACK and deliver `body` as the
 * ASSIGNED response. */
static void profile_assign(profile_fixture* pf, const char* body)
{
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_non_null(dps);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&pf->c, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&pf->c, 0);

  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(&pf->c, 0);
  }
}

/* The hub leg is what proves the profile was acted on rather than merely
 * recorded: the SDK picks the MQTT version from it. */
static void assert_hub_leg_used(az_iot_mqtt_version expected)
{
  az_iot_mqtt_version other
      = (expected == AZ_IOT_MQTT_VERSION_3_1_1) ? AZ_IOT_MQTT_VERSION_5 : AZ_IOT_MQTT_VERSION_3_1_1;
  az_iot_mock_mqtt_client* used = az_iot_mock_mqtt_adapter_last_client_of(expected);
  assert_non_null(used);
  const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(used, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(call);
  assert_string_equal(call->connect.host, "myhub.azure-devices.net");
  /* v3.1.1 also carried the provisioning leg, so it is only v5 that can be
   * asserted untouched. */
  if (other == AZ_IOT_MQTT_VERSION_5)
  {
    assert_null(az_iot_mock_mqtt_adapter_last_client_of(other));
  }
}

static void profile_fixture_close(profile_fixture* pf)
{
  az_iot_test_connection_client_deinit(&pf->c);
}

/* Carry the hub leg all the way to CONNECTED, which is what makes the profile
 * readable. MQTTv3 needs only a CONNACK; MQTTv5 additionally has to complete
 * the presence handshake, since there it is the birth-ack -- not the CONNACK --
 * that announces the session. */
static void profile_finish_hub_leg(profile_fixture* pf, bool mqtt_v5)
{
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client_of(
      mqtt_v5 ? AZ_IOT_MQTT_VERSION_5 : AZ_IOT_MQTT_VERSION_3_1_1);
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&pf->c, 0);

  if (!mqtt_v5)
  {
    return;
  }

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(hub, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&pf->c, 0);

  const az_iot_mock_call* birth = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(birth);
  assert_int_equal(birth->correlation_data_len, 16);

  /* nonce and ack_type must outlive the do_work that delivers the event. */
  uint8_t nonce[16];
  memcpy(nonce, birth->correlation_data, sizeof(nonce));
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/assigned-device/dev/presence";
  ack_msg.correlation_data = nonce;
  ack_msg.correlation_data_len = sizeof(nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &ack));
  (void)az_iot_connection_client_do_work(&pf->c, 0);
}

/* "mqttV5" is the whole reason the field exists: it is what routes a
 * DPS-provisioned device onto an MQTTv5 hub endpoint instead of MQTTv3. */
static void dps_mqtt_v5_profile_connects_the_hub_over_v5(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_mqtt_v5);

  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_5);
  profile_finish_hub_leg(&pf, true);
  assert_int_equal(az_iot_test_last_state(&pf.log), AZ_IOT_CONN_STATE_CONNECTED);

  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(&pf.c, &hp), AZ_IOT_OK);
  assert_int_equal(hp.connection_profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
  assert_string_equal(hp.connection_profile_raw, "mqttV5");

  profile_fixture_close(&pf);
}

static void dps_mqtt_v3_profile_connects_the_hub_over_v3_1_1(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_mqtt_v3);

  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_3_1_1);
  profile_finish_hub_leg(&pf, false);
  assert_int_equal(az_iot_test_last_state(&pf.log), AZ_IOT_CONN_STATE_CONNECTED);

  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(&pf.c, &hp), AZ_IOT_OK);
  assert_int_equal(hp.connection_profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V3);
  assert_string_equal(hp.connection_profile_raw, "classic");

  profile_fixture_close(&pf);
}

static void assert_state_event_contract(
    const az_iot_test_state_log* log,
    az_iot_connection_profile expected_profile,
    const char* expected_raw)
{
  bool saw_connected = false;
  for (size_t i = 0; i < log->count; ++i)
  {
    /* HUB:CONNECTED only: DPS reaches CONNECTED at its SUBACK, before any
     * assignment exists to name a generation. */
    if (log->scopes[i] == AZ_IOT_CONN_SCOPE_HUB && log->states[i] == AZ_IOT_CONN_STATE_CONNECTED)
    {
      saw_connected = true;
      assert_true(log->profile_present[i]);
      assert_int_equal(log->profiles[i], expected_profile);
      assert_string_equal(log->profile_raw[i], expected_raw);
    }
    else
    {
      assert_false(log->profile_present[i]);
    }
  }
  assert_true(saw_connected);
}

static void mqtt_v3_state_events_carry_profile_only_on_connected(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_mqtt_v3);
  profile_finish_hub_leg(&pf, false);

  assert_state_event_contract(&pf.log, AZ_IOT_CONNECTION_PROFILE_MQTT_V3, "classic");

  profile_fixture_close(&pf);
}

static void mqtt_v5_state_events_carry_profile_only_on_connected(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_mqtt_v5);
  profile_finish_hub_leg(&pf, true);

  assert_state_event_contract(&pf.log, AZ_IOT_CONNECTION_PROFILE_MQTT_V5, "mqttV5");

  profile_fixture_close(&pf);
}

/* Absent is not an error. The service contract documents it as meaning
 * "classic", which is also what every hub predating the field will send. */
static void dps_absent_profile_defaults_to_mqtt_v3(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_body); /* no connectionProfile at all */

  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_3_1_1);
  profile_finish_hub_leg(&pf, false);

  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(&pf.c, &hp), AZ_IOT_OK);
  assert_int_equal(hp.connection_profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V3);
  assert_string_equal(hp.connection_profile_raw, "classic");

  profile_fixture_close(&pf);
}

/* Explicit null resolves the same way as absent -- the contract lists both. */
static void dps_null_profile_defaults_to_mqtt_v3(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_profile_null);

  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_3_1_1);
  profile_finish_hub_leg(&pf, false);

  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(&pf.c, &hp), AZ_IOT_OK);
  assert_int_equal(hp.connection_profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V3);

  profile_fixture_close(&pf);
}

/* An unrecognised profile means the SDK does not know which wire protocol to
 * speak. Guessing would produce a device that appears to connect and then
 * misbehaves; failing closed produces one clear error. */
static void dps_unknown_profile_faults_the_connection(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_profile_unknown);

  assert_true(az_iot_test_saw_state(&pf.log, AZ_IOT_CONN_STATE_FAULTED));
  assert_int_equal(
      az_iot_test_reason_for(&pf.log, AZ_IOT_CONN_STATE_FAULTED),
      AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED);
  /* Scoped: the provisioning session came up; the HUB never did. */
  assert_int_equal(
      az_iot_test_count_for(&pf.log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTED), 0);
  /* No hub leg was attempted on either generation. */
  assert_null(az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5));

  profile_fixture_close(&pf);
}

/* The value must survive the trip into C even when the enum cannot hold it.
 * Discarding it would turn a deliberately forward-compatible wire format into a
 * lossy one at the library boundary -- and this is exactly the case where a
 * support engineer needs to see what the service actually said. */
static void dps_unknown_profile_is_still_reported_verbatim(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_profile_unknown);

  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(&pf.c, &hp), AZ_IOT_OK);
  assert_int_equal(hp.connection_profile, AZ_IOT_CONNECTION_PROFILE_UNKNOWN);
  assert_string_equal(hp.connection_profile_raw, "mqttV9-quantum");
  assert_false(hp.connection_profile_raw_truncated);

  profile_fixture_close(&pf);
}

/* A value too long for the buffer cannot be reported verbatim, so the contract
 * is that it is reported as a PREFIX and says so. Silently handing back a
 * shortened string as if it were what the service sent would be the one
 * genuinely misleading outcome -- an operator would chase a profile name that
 * was never on the wire. */
static void dps_overlong_profile_is_flagged_as_truncated(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_profile_overlong);

  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(&pf.c, &hp), AZ_IOT_OK);
  assert_true(hp.connection_profile_raw_truncated);
  /* Unknown, so the connection fails closed rather than guessing a protocol. */
  assert_int_equal(hp.connection_profile, AZ_IOT_CONNECTION_PROFILE_UNKNOWN);
  assert_int_equal(
      az_iot_test_reason_for(&pf.log, AZ_IOT_CONN_STATE_FAULTED),
      AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED);
  /* What was kept is a genuine prefix of what was sent, not arbitrary bytes. */
  assert_int_equal(strlen(hp.connection_profile_raw), AZ_IOT_CONNECTION_PROFILE_RAW_BUF - 1);
  assert_memory_equal(
      hp.connection_profile_raw,
      "mqttV5-with-an-absurdly-long",
      strlen("mqttV5-with-an-absurdly-long"));

  profile_fixture_close(&pf);
}

/* ---- get_hub_profile() contract ----------------------------------------- */

/* On the DPS path the profile is genuinely unknown until provisioning finishes,
 * so reading it early has to fail rather than report a plausible default. */
static void get_hub_profile_before_connected_is_rejected(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);

  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(&c, &hp), AZ_IOT_ERR_NOT_CONNECTED);

  az_iot_test_connection_client_deinit(&c);
}

static void get_hub_profile_rejects_null_arguments(void** state)
{
  (void)state;
  az_iot_hub_profile hp;
  assert_int_equal(az_iot_connection_client_get_hub_profile(NULL, &hp), AZ_IOT_ERR_INVALID_ARG);

  az_iot_connection_client_options opts = dps_options();
  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_get_hub_profile(&c, NULL), AZ_IOT_ERR_INVALID_ARG);
  az_iot_test_connection_client_deinit(&c);
}

/* ---- get_device_id() contract ------------------------------------------- */

/* The assigned device id differs from both the registration id and the
 * caller's client_id here, so only the adopted value can satisfy the checks. */
static void get_device_id_returns_the_assigned_device_id(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  /* A caller client_id on a DPS client is not the device id DPS will assign. */
  assert_null(az_iot_connection_client_get_device_id(&pf.c));

  profile_assign(&pf, k_assigned_mqtt_v3);
  assert_string_equal(az_iot_connection_client_get_device_id(&pf.c), "assigned-device");
  assert_string_equal(
      az_iot_connection_client_get_iothub_address(&pf.c), "myhub.azure-devices.net");
  const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(
      az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_3_1_1), AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(call);
  assert_string_equal(call->connect.client_id, "assigned-device");

  profile_finish_hub_leg(&pf, false);
  assert_string_equal(az_iot_connection_client_get_device_id(&pf.c), "assigned-device");

  profile_fixture_close(&pf);
}

/* A re-provision keeps the previous pair until the new assignment is adopted,
 * then replaces both together. */
static void get_device_id_follows_a_reprovision(void** state)
{
  (void)state;
  static const char reassigned[]
      = "{\"operationId\":\"op-2\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"otherhub.azure-devices.net\","
        "\"connectionProfile\":\"classic\",\"deviceId\":\"reassigned-device\"}}";
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_mqtt_v3);
  profile_finish_hub_leg(&pf, false);

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_connection_client_close(&pf.c), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(&pf.c, 0);
  assert_int_equal(az_iot_connection_client_request_reprovision(&pf.c), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&pf.c), AZ_IOT_OK);
  assert_string_equal(az_iot_connection_client_get_device_id(&pf.c), "assigned-device");

  profile_assign(&pf, reassigned);
  assert_string_equal(az_iot_connection_client_get_device_id(&pf.c), "reassigned-device");
  assert_string_equal(
      az_iot_connection_client_get_iothub_address(&pf.c), "otherhub.azure-devices.net");

  profile_fixture_close(&pf);
}

/* A rejected assignment is never adopted, so its device id is not reported. */
static void get_device_id_ignores_a_rejected_assignment(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  profile_assign(&pf, k_assigned_profile_unknown);

  assert_true(az_iot_test_saw_state(&pf.log, AZ_IOT_CONN_STATE_FAULTED));
  assert_null(az_iot_connection_client_get_device_id(&pf.c));
  assert_null(az_iot_connection_client_get_iothub_address(&pf.c));

  profile_fixture_close(&pf);
}

static void get_device_id_rejects_a_null_client(void** state)
{
  (void)state;
  assert_null(az_iot_connection_client_get_device_id(NULL));
}

/* UNKNOWN only ever comes back FROM the service. A caller declaring it is asking
 * the SDK to speak a protocol it has no implementation for, so it is refused at
 * the boundary rather than silently falling through to MQTTv3. */
static void init_rejects_a_connection_profile_the_sdk_cannot_speak(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_UNKNOWN;

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_ERR_INVALID_ARG);
}

static az_iot_result noop_sha256_init(const az_iot_crypto* self, az_iot_sha256_ctx* ctx)
{
  (void)self;
  (void)ctx;
  return AZ_IOT_OK;
}

static az_iot_result noop_sha256_update(
    const az_iot_crypto* self,
    az_iot_sha256_ctx* ctx,
    const uint8_t* data,
    size_t len)
{
  (void)self;
  (void)ctx;
  (void)data;
  (void)len;
  return AZ_IOT_OK;
}

static az_iot_result noop_sha256_final(
    const az_iot_crypto* self,
    az_iot_sha256_ctx* ctx,
    uint8_t out[AZ_IOT_SHA256_SIZE])
{
  (void)self;
  (void)ctx;
  (void)out;
  return AZ_IOT_OK;
}

/* A backend is checked once, at init, rather than failing at first use deep
 * inside a feature. verify_rs256 is optional: only software updates need it. */
static void init_rejects_an_incomplete_crypto_backend(void** state)
{
  (void)state;
  az_iot_crypto crypto = {
    .version = AZ_IOT_CRYPTO_VERSION,
    .sha256_init = noop_sha256_init,
    .sha256_update = noop_sha256_update,
    .sha256_final = noop_sha256_final,
  };
  az_iot_connection_client_options opts = dps_options();
  opts.crypto = &crypto;
  az_iot_connection_client c;

  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
  az_iot_test_connection_client_deinit(&c);

  crypto.sha256_final = NULL;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_ERR_INVALID_ARG);

  crypto.sha256_final = noop_sha256_final;
  crypto.version = AZ_IOT_CRYPTO_VERSION + 1u;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_ERR_INVALID_ARG);
}

/* A reassignment can move a device to a different generation. Filters registered
 * for the old one must not be re-issued at the new hub -- MQTTv5 does not grant
 * $iothub/..., and once CONNECTED is gated on those SUBACKs (P1c) a session
 * carrying them could never come up. Dropping them is what keeps the two P1c
 * fixes from deadlocking each other. */
static void reassignment_to_another_generation_drops_the_old_filters(void** state)
{
  (void)state;
  int owner = 0;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);

  /* An MQTTv3-shaped filter, registered while the client still defaults to
   * MQTTv3 -- exactly what an mqttv3 feature client would have left behind. */
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &pf.c,
          "$iothub/twin/res/#",
          AZ_IOT_MQTT_QOS_1,
          &owner,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);

  profile_assign(&pf, k_assigned_mqtt_v5);
  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_5);

  /* Drive the presence handshake to completion, because it is announce_connected
   * -- reached only on the birth-ack -- that re-issues the persistent filters.
   * Stopping at CONNACK would make this test pass whether or not the stale
   * filter was dropped. */
  profile_finish_hub_leg(&pf, true);
  assert_int_equal(az_iot_test_last_state(&pf.log), AZ_IOT_CONN_STATE_CONNECTED);

  /* The only SUBSCRIBE on an mqttv5 session is the presence handshake's own
   * ih/{id}/dev/#; the MQTTv3 filter must not have come along. */
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5);
  assert_non_null(hub);
  assert_int_not_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
  for (size_t i = 0; i < az_iot_mock_mqtt_client_call_count(hub); ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(hub, i);
    assert_non_null(call);
    if (call->kind != AZ_IOT_MOCK_CALL_SUBSCRIBE)
    {
      continue;
    }
    assert_null(strstr(call->topic, "$iothub/"));
  }

  profile_fixture_close(&pf);
}

/** @brief Records the result a dropped FAILS_SELF filter's owner is given. */
static void record_subscription_result(
    const char* topic_filter,
    az_iot_result reason,
    int32_t protocol_code,
    const char* reason_string,
    size_t reason_string_len,
    const void* owner)
{
  (void)topic_filter;
  (void)protocol_code;
  (void)reason_string;
  (void)reason_string_len;
  *(az_iot_result*)(uintptr_t)owner = reason;
}

/* An application filter dropped by a reassignment is gone for good, so its owner is told. */
static void reassignment_to_another_generation_reports_the_dropped_application_filter(void** state)
{
  (void)state;
  az_iot_result reported = AZ_IOT_OK;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &pf.c,
          "app/#",
          AZ_IOT_MQTT_QOS_1,
          &reported,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V3,
          AZ_IOT_SUBSCRIPTION_FAILS_SELF,
          record_subscription_result),
      AZ_IOT_OK);

  profile_assign(&pf, k_assigned_mqtt_v5);

  assert_int_equal(reported, AZ_IOT_ERR_NOT_SUPPORTED);
  profile_fixture_close(&pf);
}

/* Removal withdraws the filter from the broker on mqttv5 as well, not just on
 * MQTTv3. The device-wide ih/{id}/dev/# subscription is not endangered by
 * that: the presence handshake issues it directly rather than through the
 * persistent-subscription registry, so it has no owner and removal can never
 * select it. Anything an mqttv5 feature client did register is its own, and
 * leaving it live until the session ends would be the very slot leak this
 * change exists to close. */
static void removal_on_mqttv5_unsubscribes_only_the_owners_filter(void** state)
{
  (void)state;
  int owner = 0;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);

  profile_assign(&pf, k_assigned_mqtt_v5);
  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_5);
  profile_finish_hub_leg(&pf, true);
  assert_int_equal(az_iot_test_last_state(&pf.log), AZ_IOT_CONN_STATE_CONNECTED);

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5);
  assert_non_null(hub);

  /* A filter registered underneath the presence wildcard. No mqttv5 feature
   * client does this any more -- the wildcard covers them -- but an application
   * custom topic will, and the property being pinned is about the registry, not
   * about which caller filled it. */
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &pf.c,
          "ih/assigned-device/dev/twin/desired",
          AZ_IOT_MQTT_QOS_1,
          &owner,
          AZ_IOT_CONNECTION_PROFILE_MQTT_V5,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client__remove_subscriptions_for(&pf.c, &owner), 1);

  /* Exactly one UNSUBSCRIBE, and it is the feature filter -- never the
   * device-wide wildcard the presence handshake owns. */
  assert_int_equal(az_iot_mock_mqtt_client_count_of(hub, AZ_IOT_MOCK_CALL_UNSUBSCRIBE), 1);
  const az_iot_mock_call* uns = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_UNSUBSCRIBE);
  assert_non_null(uns);
  assert_string_equal(uns->topic, "ih/assigned-device/dev/twin/desired");

  profile_fixture_close(&pf);
}

/* ------------------------------------------------------------------------- */
/* close() during provisioning                                               */
/* ------------------------------------------------------------------------- */

/* Before provisioning completes there is a DPS session but no hub adapter, so
 * close() has to cancel that session itself. Without this it reported
 * NOT_INITIALIZED and left the client in CONNECTING with nothing able to take
 * it out -- the same shape as a fault. */
static void close_during_provisioning_returns_to_idle(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)dps_open(fx);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_CONNECTING);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_IDLE);
  assert_false(az_iot_connection_client__dps_session_ready(fx->client));

  /* And the client is reusable. */
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_CONNECTING);
}

/* A registration response that arrived just before the close must not move a
 * client the application has already closed. */
static void close_during_provisioning_drops_the_pending_outcome(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);

  /* Queued, not yet applied: the deferred finalize runs from do_work(). */
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_IDLE);

  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_IDLE);
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

/* An assignment the SDK cannot speak must not be adopted. If opts.iothub_hostname were
 * rewritten before the profile was checked, the next open() would see a host,
 * skip DPS and connect to that hub with the pre-provisioning session role --
 * speaking a protocol the service just said this hub does not use. */
static void an_unsupported_profile_does_not_adopt_the_assigned_hub(void** state)
{
  (void)state;

  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);
  az_iot_connection_client_options opts = dps_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_profile_unknown));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED),
      AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED);

  /* The rejected assignment was not adopted. */
  assert_null(fx->client->opts.iothub_hostname);

  /* So the retry asks DPS again instead of connecting to the rejected hub. */
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* second = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(second);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(second, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "global.azure-devices-provisioning.net");

  az_iot_test_connection_client_deinit(&fx->client_storage);
  free(fx);
}

/* ------------------------------------------------------------------------- */
/* a rejected or unusable assignment must not leave a reusable cached one     */
/*                                                                           */
/* These all exist because FAULTED is now recoverable: close() + open() is a  */
/* supported retry, and open() skips DPS whenever opts.iothub_hostname is set. Anything  */
/* that faults while an assignment is cached therefore has to say explicitly  */
/* that the cache is no good, or the retry walks straight back into it.       */
/* ------------------------------------------------------------------------- */

/* A device that has already provisioned, re-provisions, and is handed a
 * profile this SDK cannot speak. The new assignment is refused -- but the
 * PREVIOUS one is still cached, so the retry must still go to DPS. */
static void a_rejected_reprovision_does_not_reuse_the_cached_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);

  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_string_equal(fx->client->opts.iothub_hostname, "myhub.azure-devices.net");

  /* Hub refuses the identity, so the client goes back to DPS. */
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* dps2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps2);
  assert_string_equal(last_connect_host(dps2), "global.azure-devices-provisioning.net");
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps2, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps2, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* The new assignment carries a profile the SDK cannot speak. */
  assert_true(inject_dps_response(dps2, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_profile_unknown));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED),
      AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED);

  /* The retry must re-provision, NOT reconnect to the hub still in opts.iothub_hostname. */
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  assert_string_equal(last_connect_host(next), "global.azure-devices-provisioning.net");
}

/* The response parser accepts an empty device id -- it rejects only a negative
 * or oversized one -- so an assignment can be half usable. Neither half may be
 * adopted, or the client would hold the new hub with the previous device id. */
static void a_half_usable_assignment_is_not_partially_adopted(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  static const char k_assigned_no_device_id[]
      = "{\"operationId\":\"op-1\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"\"}}";

  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_no_device_id));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(
      az_iot_test_reason_for(&fx->log, AZ_IOT_CONN_STATE_FAULTED), AZ_IOT_ERR_INVALID_ARG);
  /* The hub half was NOT committed on the way to the fault. */
  assert_null(fx->client->opts.iothub_hostname);

  /* And the retry provisions again rather than connecting to a half-assignment. */
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  assert_string_equal(last_connect_host(next), "global.azure-devices-provisioning.net");
}

/* An identity rejection in REPROVISION mode records that the device must
 * re-provision, and a failing registration can then exhaust the policy and
 * fault. close() must not throw that intent away: the cached host would
 * otherwise send open() back to the hub that just rejected this identity. */
static void the_reprovision_demand_survives_close_and_open(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  fx->client->opts.reconnection_policy.max_attempts = 1;

  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  /* Identity rejected: sets the re-provision demand. The registration is paced
   * by the identity ladder, so the DPS ladder keeps its whole budget. */
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* dps2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps2);
  assert_string_equal(last_connect_host(dps2), "global.azure-devices-provisioning.net");

  /* Now exhaust the DPS ladder, so the client faults still holding the demand. */
  for (int n = 0; n < 3 && az_iot_test_last_state(&fx->log) != AZ_IOT_CONN_STATE_FAULTED; ++n)
  {
    az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(m);
    assert_string_equal(last_connect_host(m), "global.azure-devices-provisioning.net");
    assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_MQTT));
    for (int i = 0; i < 3; ++i)
    {
      (void)az_iot_connection_client_do_work(fx->client, 0);
    }
    if (az_iot_test_last_state(&fx->log) == AZ_IOT_CONN_STATE_RETRY_PENDING)
    {
      az_iot_test_make_retry_due_now(fx->client);
      (void)az_iot_connection_client_do_work(fx->client, 0);
    }
  }
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_FAULTED);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  assert_string_equal(last_connect_host(next), "global.azure-devices-provisioning.net");
}

/* ------------------------------------------------------------------------- */
/* the two retry ladders are independent                                     */
/* ------------------------------------------------------------------------- */

/* A real exponential ladder, unlike setup_with_reconnect's deliberately flat
 * one, so a position on it is observable in the scheduled delay. Too long to
 * elapse during a test, like REPROVISION_DELAY_MS. */
#define LADDER_INITIAL_MS 10000u

static int setup_with_exponential_reconnect(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = dps_options();
  opts.reconnection_policy.initial_delay_ms = LADDER_INITIAL_MS;
  opts.reconnection_policy.max_delay_ms = 100u * LADDER_INITIAL_MS;
  opts.reconnection_policy.max_attempts = 0; /* forever */
  opts.reconnection_policy.jitter_pct = 0; /* deterministic */
  opts.dps.max_hub_connect_attempts_before_reprovision = 3;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);
  az_iot_connection_client__seed_rng(fx->client, 0xC0FFEEFEEDFACEull);

  *state = fx;
  return 0;
}

/* Crossing into provisioning must start the DPS ladder at initial_delay_ms.
 * With one shared counter the first registration retry inherited the hub's
 * exhausted backoff, so a device that had been failing against a dead hub for
 * a while waited at the cap before asking DPS where it actually lives. */
/* ------------------------------------------------------------------------- */
/* scoped state: DPS and the hub are two independent lifecycles              */
/* ------------------------------------------------------------------------- */

/* dps_start() announces DPS:CONNECTING before it calls connect(), so a
 * SYNCHRONOUS connect failure has to settle the lifecycle again -- there is no
 * inbound event coming to do it later.
 *
 * Exercised through dps_session_ensure(), the path a FEATURE client uses.
 * open() happens to settle the scope on its own failure path, so a test that
 * went through open() would pass whether or not dps_start() cleaned up after
 * itself -- and the feature-client path would still leak.
 *
 * Left pinned at CONNECTING, two things break: the next dps_start() announces
 * nothing, because the value is unchanged, so a retry is invisible; and open()
 * would see a DPS lifecycle it cannot explain. */
static void a_synchronous_dps_connect_failure_settles_the_scope(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  /* Stand in for a feature client holding an interest in the session. */
  fx->client->dps_session_wanted = true;

  az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_MQTT);
  assert_int_not_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);

  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  /* The hub lifecycle was never involved. */
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);
}
/* The headline change. A DPS-provisioned device runs provisioning and then the
 * hub; before scopes both collapsed into one enum, so the whole provisioning
 * phase was invisible -- set_state_to() suppressed the hub's CONNECTING because
 * the VALUE already matched the DPS one, and a device could sit in CONNECTING
 * for a minute with no way to tell which half it was in. */
static void a_dps_run_reports_both_lifecycles_in_order(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  size_t dps_connecting
      = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_CONNECTING);
  size_t hub_connecting
      = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTING);
  size_t hub_connected
      = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTED);

  assert_int_not_equal(dps_connecting, SIZE_MAX);
  assert_int_not_equal(hub_connecting, SIZE_MAX);
  assert_int_not_equal(hub_connected, SIZE_MAX);
  /* Provisioning first, then the hub. The hub's CONNECTING is the one the old
   * single-state machine swallowed. */
  assert_true(dps_connecting < hub_connecting);
  assert_true(hub_connecting < hub_connected);
}

/* The per-scope comparison in set_state_to(). With one shared `state` the
 * second CONNECTING is dropped as a no-op; this is the regression that would
 * reintroduce the invisible provisioning phase. */
static void the_hub_connecting_is_not_swallowed_by_the_dps_one(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  (void)provision_to_hub_connecting(fx);

  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_CONNECTING), 1);
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTING), 1);
}

/* Same (scope, state) twice in a row is still one event: the suppression is
 * per scope, not abandoned. */
static void a_repeated_state_in_one_scope_is_still_suppressed(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  /* A second CONNACK on a session already CONNECTED must not re-announce. */
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTED), 1);
}

/* A registration that fails is a DPS-scope event. The hub never started, so its
 * lifecycle must never have left IDLE -- an application waiting on
 * HUB:CONNECTED must not be told the hub faulted when there was no hub. */
static void a_registration_failure_is_reported_on_the_dps_scope_only(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_FAULTED), 0);
  assert_int_not_equal(
      az_iot_test_last_state_for(&fx->log, AZ_IOT_CONN_SCOPE_DPS), AZ_IOT_CONN_STATE_IDLE);
}

/* The scoped getter is the supported way to ask, and the two lifecycles
 * genuinely differ: the provisioning session is torn down at registration, so
 * its scope settles to IDLE while the hub is CONNECTED.
 *
 * Asserted as IDLE, not merely "not CONNECTED": leaving the DPS scope pinned at
 * CONNECTING after its session died would satisfy the weaker form, and would
 * then silently suppress the CONNECTING of any later re-provisioning run. */
static void the_scoped_getter_reports_each_lifecycle_separately(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  /* And the teardown was announced, not just applied. */
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_DISCONNECTING), 1);
}

/* A hub failure that diverts to re-provisioning must fire the retry ONCE.
 *
 * `reconnect_due_ms` is the pending-retry token and firing consumes it. Gating
 * the retry on the STATE alone is not enough once the scopes are independent:
 * a hub failure whose recovery is a re-registration leaves HUB in RETRY_PENDING
 * while the attempt runs on DPS, so a state-only gate re-fires dps_start() on
 * every tick for as long as the hub stays down.
 *
 * Asserted on the token rather than on the state log on purpose: a repeated
 * dps_start() re-announces nothing, because DPS is already CONNECTING and
 * set_state_to() suppresses it -- so the storm is invisible in the log and a
 * log-based assertion would pass while the device hammered the service. */
static void a_diverted_retry_consumes_its_pending_token(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* A retry really is pending, and it is the hub scope that is waiting even
   * though the attempt will be a registration. */
  assert_int_not_equal(fx->client->reconnect_due_ms, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);

  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Fired, and the token is spent: further ticks cannot start another attempt
   * while this one is in flight. */
  assert_int_equal(fx->client->reconnect_due_ms, 0);
  for (int i = 0; i < 20; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(fx->client->reconnect_due_ms, 0);
}

/* close() is a statement about the whole client: whichever scope was waiting or
 * faulted, both settle. */
static void close_settles_both_lifecycles(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
}

static void the_dps_ladder_does_not_inherit_the_hub_backoff(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  /* Climb the hub ladder: 10, 20, 40 s. The third failure crosses
   * max_hub_connect_attempts_before_reprovision and switches to DPS. */
  uint64_t last_delay = 0;
  for (int i = 0; i < 3; ++i)
  {
    az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(hub);
    assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_MQTT));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    (void)az_iot_connection_client_do_work(fx->client, 0);
    assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
    size_t last = fx->log.count - 1u;
    assert_true(fx->log.recovery_present[last]);
    last_delay = fx->log.recovery[last].next_attempt_delay_ms;
    if (i < 2)
    {
      az_iot_test_make_retry_due_now(fx->client);
      (void)az_iot_connection_client_do_work(fx->client, 0);
    }
  }

  /* The hub ladder had reached 40 s; the DPS one starts over at 10 s. */
  assert_true(fx->client->needs_reprovision);
  assert_int_equal(last_delay, LADDER_INITIAL_MS);
  assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_DPS], 1);

  /* And the attempt that deadline schedules really is a registration -- the
   * observable fact the short delay is only evidence for. */
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  assert_string_equal(last_connect_host(next), "global.azure-devices-provisioning.net");
}

/* max_attempts is a budget PER ladder. With one shared counter a long hub
 * outage could leave a registration that would have succeeded first try with
 * no attempts left at all. */
static void the_hub_ladder_cannot_spend_the_dps_budget(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  /* Two hub retries is the whole budget; the fixture crosses to DPS on the
   * third consecutive hub failure. */
  fx->client->opts.reconnection_policy.max_attempts = 2;

  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  for (int i = 0; i < 3; ++i)
  {
    az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(hub);
    assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_MQTT));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    (void)az_iot_connection_client_do_work(fx->client, 0);
    assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
    az_iot_test_make_retry_due_now(fx->client);
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  /* The hub ladder is at its limit -- one more hub retry would fault -- yet a
   * registration attempt was still made on a budget of its own. */
  assert_int_equal(
      fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_HUB],
      fx->client->opts.reconnection_policy.max_attempts);
  assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_DPS], 1);
  az_iot_mock_mqtt_client* dps2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps2);
  assert_string_equal(last_connect_host(dps2), "global.azure-devices-provisioning.net");
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

/* A successful registration clears both ladders: the new assignment has not
 * failed, so its first connect must not back off for the old hub's failures. */
static void a_successful_registration_clears_both_ladders(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);

  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  /* Two hub failures, then an identity rejection that sends us back to DPS
   * (REPROVISION mode). */
  for (int i = 0; i < 2; ++i)
  {
    az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(hub);
    assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_MQTT));
    (void)az_iot_connection_client_do_work(fx->client, 0);
    (void)az_iot_connection_client_do_work(fx->client, 0);
    az_iot_test_make_retry_due_now(fx->client);
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_true(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_HUB] > 0);

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Re-register successfully. */
  az_iot_mock_mqtt_client* dps2 = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(dps2);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps2, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps2, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(inject_dps_response(dps2, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_DPS], 0);
  assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_HUB], 0);
  /* The identity ladder is not: a hub that refuses again continues it. */
  assert_int_equal(fx->client->identity_retry_attempt, 1);
}

/* close() is legal from inside the state callback, and the CONNECTING
 * announcement in dps_start() runs that callback synchronously -- before
 * dps_start() has finished with the adapter it just stored. A close() there
 * destroys that adapter, so dps_start() must notice rather than keep using it. */
typedef struct
{
  az_iot_connection_client* client;
  az_iot_test_state_log* log;
  int closed;
} close_from_callback_ctx;

/* --- provision_only: a device that has no IoT Hub -------------------------- */

/** @brief Bring a provision_only client up: open(), then CONNACK + SUBACK. */
static az_iot_mock_mqtt_client* provision_only_open(az_iot_test_conn* fx)
{
  fx->client->opts.dps.provision_only = true;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  return m;
}

/* Settled shape: DPS:CONNECTED, HUB never leaves IDLE, nothing published --
 * no registration is attempted, because nothing can be assigned. */
static void provision_only_settles_at_dps_connected_with_no_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  az_iot_mock_mqtt_client* m = provision_only_open(fx);

  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);

  /* No registration: the PUBLISH that would carry one was never issued. */
  assert_null(az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH));
  assert_false(fx->client->dps_registration_ref);

  /* The HUB lifecycle was never announced at all -- nothing for an application
   * to wait on that cannot come. */
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTING), 0);
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_CONNECTED), 0);

  /* And it STAYS there: pumping does not drift it anywhere. */
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_non_null(fx->client->dps_mqtt);

  (void)az_iot_connection_client_close(fx->client);
}

/* The session IS the connection, so it must survive a pump with no feature
 * client attached; the collect at the top of do_work() would otherwise take
 * it. */
static void provision_only_session_is_not_collected_with_no_feature_client(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  (void)provision_only_open(fx);
  assert_false(fx->client->dps_session_wanted);

  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_non_null(fx->client->dps_mqtt);
  assert_true(az_iot_connection_client__dps_session_ready(fx->client));
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_CONNECTED);

  (void)az_iot_connection_client_close(fx->client);
}

/* A dropped session is re-established: with no hub connect to fall back on,
 * the device is otherwise off the air. */
static void provision_only_reopens_a_dropped_session(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  az_iot_mock_mqtt_client* m = provision_only_open(fx);

  /* The peer drops it. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_null(fx->client->dps_mqtt);

  /* Pacing applies here too: an immediate reopen would be the hot loop. */
  fx->client->dps_user_retry._internal.due_ms = 0;
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_non_null(fx->client->dps_mqtt);

  (void)az_iot_connection_client_close(fx->client);
}

/* close() ends the standing demand, or the next pump tick reopens what was
 * just closed. Both scopes are IDLE here, which is close()'s early return. */
static void close_ends_the_provision_only_demand(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  (void)provision_only_open(fx);
  assert_true(fx->client->dps_standing_ref);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_false(fx->client->dps_standing_ref);
  assert_null(fx->client->dps_mqtt);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);

  /* Stays closed. */
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_null(fx->client->dps_mqtt);
}

/* close() then open() is the supported reuse, and it must work here too. */
static void provision_only_reopens_after_close(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  (void)provision_only_open(fx);
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);

  (void)provision_only_open(fx);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_CONNECTED);

  (void)az_iot_connection_client_close(fx->client);
}

/* A second open() is refused as on any client. The standing ref is what makes
 * the DPS scope the application's; the old rule saw only the registration
 * ref. */
static void provision_only_rejects_a_second_open(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  (void)provision_only_open(fx);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_ALREADY_INITIALIZED);

  (void)az_iot_connection_client_close(fx->client);
}

/* opts.iothub_hostname names the hub this option says does not exist. */
static void provision_only_with_a_host_is_rejected(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.dps.provision_only = true;
  fx->client->opts.iothub_hostname = "example.azure-devices.net";

  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_INVALID_ARG);
  assert_null(fx->client->dps_mqtt);
  assert_false(fx->client->dps_standing_ref);
}

/* An operational certificate is issued BY a registration, which this device
 * never performs. */
static void provision_only_with_a_csr_request_is_rejected(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.dps.provision_only = true;
  fx->client->opts.dps.request_operational_certificate = true;

  /* INVALID_ARG specifically: without the new check this still fails, with
   * NOT_SUPPORTED from the existing certificate-provider rule. */
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_INVALID_ARG);
  assert_null(fx->client->dps_mqtt);
  assert_false(fx->client->dps_standing_ref);
}

/* An ordinary DPS device sees DPS:CONNECTED too: it reports the session being
 * usable, not provision_only. */
static void an_ordinary_dps_run_announces_dps_connected_before_registering(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_non_null(dps);

  size_t i_conn
      = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_not_equal(i_conn, SIZE_MAX);

  /* It really did register, and the PUBLISH came after the announcement. */
  assert_non_null(az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_PUBLISH));
  assert_true(fx->client->dps_registration_ref);
}

/* The profile rides HUB:CONNECTED only. connection_profile_resolved stays true
 * across runs, so keying on it would republish a stale profile. */
static void dps_connected_never_carries_a_profile_even_after_a_previous_assignment(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  az_iot_mock_mqtt_client* m = dps_open(fx);

  /* Stand in for a client already assigned once: the flag survives close()
   * and a re-provision. Set directly; a full hub leg would test teardown. */
  fx->client->connection_profile_resolved = true;
  fx->client->connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;

  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Announced, and carrying no profile. */
  size_t i_dps = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_not_equal(i_dps, SIZE_MAX);
  assert_false(fx->log.profile_present[i_dps]);
}

/* Between a drop and the paced reopen the scope is IDLE with no session; a
 * second open() accepted there would reset the ladder and start unpaced. */
static void provision_only_rejects_a_second_open_while_backing_off(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;

  az_iot_mock_mqtt_client* m = provision_only_open(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  /* What used to let a second open() through. */
  assert_null(fx->client->dps_mqtt);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  assert_true(fx->client->dps_standing_ref);

  uint32_t attempts_before = fx->client->dps_user_retry._internal.attempt;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_ALREADY_INITIALIZED);
  /* Refused, and the pacing it would have reset is intact. */
  assert_int_equal(fx->client->dps_user_retry._internal.attempt, attempts_before);
  assert_null(fx->client->dps_mqtt);

  (void)az_iot_connection_client_close(fx->client);
}

/* --- item 8: diagnostic detail on the state event ------------------------- */

/* The DPS verdict reached the application. Before this, errorCode and
 * errorMessage were parsed, logged and thrown away, so "registration failed"
 * and "no hub is linked to this enrollment" were the same opaque
 * AZ_IOT_ERR_DPS. */
static void a_dps_failure_carries_the_service_error_code_and_message(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i_fault = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_FAULTED);
  if (i_fault == SIZE_MAX)
  {
    i_fault
        = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_RETRY_PENDING);
  }
  assert_int_not_equal(i_fault, SIZE_MAX);

  assert_int_equal(fx->log.reasons[i_fault], AZ_IOT_ERR_DPS);
  assert_true(fx->log.error_present[i_fault]);
  assert_int_equal(fx->log.error_sources[i_fault], AZ_IOT_CONN_ERR_SRC_DPS);
  assert_int_equal(fx->log.error_codes[i_fault], 400207);
  assert_string_equal(fx->log.error_message[i_fault], "Custom allocation failed");
}

/* The staged message must not point at the adapter's buffer.
 *
 * It is captured inside the adapter callback and reported later, from the pump,
 * by which time a real adapter has freed or reused that buffer. The mock now
 * scrubs its backing storage the moment the callback returns, so holding a span
 * into it reads zeroes here instead of passing locally and failing only under
 * valgrind or ASan. */
static void the_dps_error_message_survives_its_source_buffer(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);

  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i_evt = SIZE_MAX;
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    if (fx->log.error_present[i] && fx->log.error_sources[i] == AZ_IOT_CONN_ERR_SRC_DPS)
    {
      i_evt = i;
      break;
    }
  }
  assert_int_not_equal(i_evt, SIZE_MAX);
  assert_string_equal(fx->log.error_message[i_evt], "Custom allocation failed");
}

/* A refused CONNACK reaches the application as the wire code, under the MQTT
 * codebook -- not a hub-specific one. `scope` already says which connection. */
static void a_refused_connack_carries_the_wire_code_as_mqtt(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  fx->log.count = 0;
  /* 0x86 "bad user name or password", carried as a wire code. */
  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_ERR_AUTH;
  connack.protocol_code = 0x86;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &connack));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i_evt = SIZE_MAX;
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    if (fx->log.scopes[i] == AZ_IOT_CONN_SCOPE_HUB && fx->log.error_present[i])
    {
      i_evt = i;
      break;
    }
  }
  assert_int_not_equal(i_evt, SIZE_MAX);
  assert_int_equal(fx->log.error_sources[i_evt], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[i_evt], 0x86);
  /* No Reason String in the CONNACK: no message. */
  assert_int_equal(fx->log.error_message_lengths[i_evt], 0);
  /* A refused credential is not worth retrying with the same inputs. */
  assert_false(fx->log.is_retriable[i_evt]);
}

/** @brief Run the client on what was injected; return the index of the first hub state event
 * carrying error detail. */
static size_t hub_error_event_after_injected(az_iot_test_conn* fx)
{
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  size_t found = SIZE_MAX;
  for (size_t i = 0; i < fx->log.count && found == SIZE_MAX; ++i)
  {
    if (fx->log.scopes[i] == AZ_IOT_CONN_SCOPE_HUB && fx->log.error_present[i])
    {
      found = i;
    }
  }
  assert_int_not_equal(found, SIZE_MAX);
  return found;
}

/** @brief Inject @p event on @p hub, then as hub_error_event_after_injected(). */
static size_t hub_error_event_after(
    az_iot_test_conn* fx,
    az_iot_mock_mqtt_client* hub,
    const az_iot_mqtt_event* event)
{
  fx->log.count = 0;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, event));
  return hub_error_event_after_injected(fx);
}

/* A refused CONNACK's MQTT 5 Reason String is the server's explanation of the code: it reaches the
 * application as the error message. */
static void a_refused_connack_reason_string_reaches_the_app_as_the_message(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = hub_open_after_assignment(fx);

  static const char reason[] = "client certificate thumbprint mismatch";
  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_ERR_AUTH;
  connack.protocol_code = 0x86;
  connack.reason_string = reason;
  connack.reason_string_len = sizeof(reason) - 1;
  size_t const i_evt = hub_error_event_after(fx, hub, &connack);

  assert_int_equal(fx->log.error_sources[i_evt], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[i_evt], 0x86);
  assert_int_equal(fx->log.error_message_lengths[i_evt], sizeof(reason) - 1);
  assert_string_equal(fx->log.error_message[i_evt], reason);
}

/* As for a CONNACK: a server DISCONNECT's Reason String says why the hub ended the session. */
static void a_server_disconnect_reason_string_reaches_the_app_as_the_message(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = hub_open_after_assignment(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  static const char reason[] = "quota exceeded";
  az_iot_mqtt_event disconnect;
  memset(&disconnect, 0, sizeof(disconnect));
  disconnect.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  disconnect.status = az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x97);
  disconnect.protocol_code = 0x97;
  disconnect.reason_string = reason;
  disconnect.reason_string_len = sizeof(reason) - 1;
  size_t const i_evt = hub_error_event_after(fx, hub, &disconnect);

  assert_int_equal(fx->log.error_sources[i_evt], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[i_evt], 0x97);
  assert_string_equal(fx->log.error_message[i_evt], reason);
}

/* The message keeps the first AZ_IOT_CONN_ERROR_MESSAGE_MAX bytes of a longer Reason String. */
static void a_long_reason_string_is_truncated_to_the_message_bound(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = hub_open_after_assignment(fx);

  char reason[AZ_IOT_CONN_ERROR_MESSAGE_MAX + 10];
  for (size_t i = 0; i < sizeof(reason); ++i)
  {
    reason[i] = (char)('a' + (i % 26));
  }
  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_ERR_AUTH;
  connack.protocol_code = 0x87;
  connack.reason_string = reason;
  connack.reason_string_len = sizeof(reason);
  size_t const i_evt = hub_error_event_after(fx, hub, &connack);

  assert_int_equal(fx->log.error_message_lengths[i_evt], AZ_IOT_CONN_ERROR_MESSAGE_MAX);
  assert_memory_equal(fx->log.error_message[i_evt], reason, AZ_IOT_CONN_ERROR_MESSAGE_MAX);
}

/* A refused PUBACK does not end the session and is reported to its publish callback: its code and
 * Reason String must not become the detail of a later disconnection that carries none. */
static void a_refused_puback_is_not_reported_as_a_later_disconnect_cause(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = hub_open_after_assignment(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  static const char reason[] = "no topic template allows this topic";
  az_iot_mqtt_event puback;
  memset(&puback, 0, sizeof(puback));
  puback.kind = AZ_IOT_MQTT_EVT_PUBLISH_ACK;
  puback.packet_id = 7;
  puback.status = AZ_IOT_ERR_PUBLISH_REFUSED;
  puback.protocol_code = 0x87;
  puback.reason_string = reason;
  puback.reason_string_len = sizeof(reason) - 1;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &puback));
  fx->log.count = 0;
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_true(fx->log.count > 0);
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    assert_false(fx->log.error_present[i] && fx->log.error_codes[i] == 0x87);
    assert_int_equal(fx->log.error_message_lengths[i], 0);
  }
}

/* A failed acknowledgement that does not end the session (here an UNSUBACK) must not replace the
 * code and Reason String of the server DISCONNECT that does, when both are drained together. */
static void a_failed_unsuback_does_not_replace_the_disconnect_detail(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = hub_open_after_assignment(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  static const char reason[] = "quota exceeded";
  az_iot_mqtt_event unsuback;
  memset(&unsuback, 0, sizeof(unsuback));
  unsuback.kind = AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK;
  unsuback.packet_id = 9;
  unsuback.status = AZ_IOT_ERR_MQTT;
  unsuback.transport_code = -3;
  /* Both reach the core in one process_loop(), before the DISCONNECT is acted on. */
  az_iot_mock_mqtt_client_set_events_per_loop(hub, SIZE_MAX);
  fx->log.count = 0;
  assert_true(az_iot_mock_mqtt_client_inject_server_disconnect(hub, 0x97, reason));
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &unsuback));
  size_t const i_evt = hub_error_event_after_injected(fx);

  assert_int_equal(fx->log.error_sources[i_evt], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[i_evt], 0x97);
  assert_string_equal(fx->log.error_message[i_evt], reason);
}

/* Below MQTT there is no wire code. The adapter's own negative code is what
 * separates "connection refused" from "TLS handshake failed" from "DNS", all
 * of which used to arrive as one AZ_IOT_ERR_MQTT. */
static void a_transport_failure_carries_the_adapter_code(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);
  /* -1 is MQTTASYNC_FAILURE's shape: negative, so not a wire code. */
  az_iot_mqtt_event fail;
  memset(&fail, 0, sizeof(fail));
  fail.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  fail.status = AZ_IOT_ERR_MQTT;
  fail.transport_code = -1;
  assert_true(az_iot_mock_mqtt_client_inject_event(m, &fail));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i_evt = SIZE_MAX;
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    if (fx->log.error_present[i])
    {
      i_evt = i;
      break;
    }
  }
  assert_int_not_equal(i_evt, SIZE_MAX);
  assert_int_equal(fx->log.error_sources[i_evt], AZ_IOT_CONN_ERR_SRC_TRANSPORT);
  assert_int_equal(fx->log.error_codes[i_evt], -1);
  /* A transport failure is worth another attempt. */
  assert_true(fx->log.is_retriable[i_evt]);
}

/* A SUBACK that SUCCEEDED also carries a protocol_code -- the granted QoS --
 * and staging that would hand a LATER failure a code describing something that
 * worked.
 *
 * Driven on a hub session that is already CONNECTED, because a successful
 * SUBACK during the initial handshake is followed by a CONNECTED transition
 * which discards staged detail anyway; only a re-subscribe on a live session
 * leaves the window open. */
static void a_successful_suback_does_not_stage_its_granted_qos(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);

  /* A successful SUBACK on the live session: granted QoS 1, status OK. */
  az_iot_mqtt_event suback;
  memset(&suback, 0, sizeof(suback));
  suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
  suback.status = AZ_IOT_OK;
  suback.packet_id = 1;
  suback.protocol_code = 1;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &suback));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  /* Nothing may be staged by a success. */
  assert_int_equal(fx->client->error_source, AZ_IOT_CONN_ERR_SRC_NONE);

  /* And a later failure that carries no code of its own must report none. */
  fx->log.count = 0;
  az_iot_mqtt_event err;
  memset(&err, 0, sizeof(err));
  err.kind = AZ_IOT_MQTT_EVT_ERROR;
  err.status = AZ_IOT_ERR_MQTT;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &err));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    assert_false(fx->log.error_present[i]);
  }
}

/* Detail is scoped: a staged DPS verdict must not attach to a HUB event.
 * Without the scope test, the hub failure below -- which carries no code of its
 * own -- would report the provisioning service's 401001. */
static void a_dps_verdict_does_not_attach_to_a_hub_event(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  /* Stage a DPS verdict directly: reaching this state through a real
   * registration failure would also tear the hub down, which is a different
   * test. */
  fx->client->error_scope = AZ_IOT_CONN_SCOPE_DPS;
  fx->client->error_source = AZ_IOT_CONN_ERR_SRC_DPS;
  fx->client->error_code = 401001;
  fx->client->error_message_len = 0;

  /* A hub failure with no code of its own. */
  fx->log.count = 0;
  az_iot_mqtt_event err;
  memset(&err, 0, sizeof(err));
  err.kind = AZ_IOT_MQTT_EVT_ERROR;
  err.status = AZ_IOT_ERR_MQTT;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &err));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  bool saw_hub_event = false;
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    if (fx->log.scopes[i] == AZ_IOT_CONN_SCOPE_HUB)
    {
      saw_hub_event = true;
      assert_false(fx->log.error_present[i]);
    }
  }
  assert_true(saw_hub_event);
}

/* A server-sent MQTT 5 DISCONNECT with an error reason is NOT a clean close.
 * Reported as AZ_IOT_OK it settled the session at IDLE carrying nothing, which
 * is exactly the no-retry case this API exists for: the application owns the
 * ladder and had no way to learn the hub had closed it for quota. */
static void a_server_disconnect_reason_reaches_the_app_with_retries_disabled(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  /* The application owns the retry ladder. */
  fx->client->opts.reconnection_policy = az_iot_connection_client_get_disabled_retry_policy();

  /* 0x97 quota exceeded, classified by the adapter as a failure. */
  fx->log.count = 0;
  az_iot_mqtt_event disc;
  memset(&disc, 0, sizeof(disc));
  disc.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  disc.status = az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x97);
  disc.protocol_code = 0x97;
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &disc));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i_evt = SIZE_MAX;
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    if (fx->log.scopes[i] == AZ_IOT_CONN_SCOPE_HUB && fx->log.error_present[i])
    {
      i_evt = i;
      break;
    }
  }
  assert_int_not_equal(i_evt, SIZE_MAX);
  assert_int_equal(fx->log.error_sources[i_evt], AZ_IOT_CONN_ERR_SRC_MQTT);
  assert_int_equal(fx->log.error_codes[i_evt], 0x97);
  /* Quota clears with time, so another attempt is worth making. */
  assert_true(fx->log.is_retriable[i_evt]);
}

/* 0x00 is an ordinary close: retriable, and not AZ_IOT_OK, which only a
 * disconnect the client asked for reports. */
static void a_normal_server_disconnect_is_not_a_requested_disconnect(void** state)
{
  (void)state;
  assert_int_equal(
      az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x00), AZ_IOT_ERR_NOT_CONNECTED);
  /* v3.1.1 has no reason code at all. */
  assert_int_equal(
      az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_3_1_1, 0), AZ_IOT_ERR_NOT_CONNECTED);
  /* A refused credential is named, so is_retriable can say "do not bother". */
  assert_int_equal(az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x87), AZ_IOT_ERR_AUTH);
  /* Transient service-side conditions stay retriable. */
  assert_int_equal(az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x8D), AZ_IOT_ERR_MQTT);
  assert_int_equal(az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, 0x97), AZ_IOT_ERR_MQTT);
  /* An adapter's own negative code carries no verdict from the server. */
  assert_int_equal(az_iot_mqtt_disconnect_result(AZ_IOT_MQTT_VERSION_5, -1), AZ_IOT_ERR_MQTT);
}

/* A failed client-initiated disconnect has an adapter code and used to drop it,
 * so the teardown failure arrived with no detail at all. */
static void a_failed_disconnect_carries_the_adapter_code(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  fx->log.count = 0;
  az_iot_mqtt_event disc;
  memset(&disc, 0, sizeof(disc));
  disc.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  disc.status = AZ_IOT_ERR_MQTT;
  disc.transport_code = -3; /* MQTTASYNC_DISCONNECTED's shape: negative. */
  assert_true(az_iot_mock_mqtt_client_inject_event(hub, &disc));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i_evt = SIZE_MAX;
  for (size_t i = 0; i < fx->log.count; ++i)
  {
    if (fx->log.error_present[i])
    {
      i_evt = i;
      break;
    }
  }
  assert_int_not_equal(i_evt, SIZE_MAX);
  assert_int_equal(fx->log.error_sources[i_evt], AZ_IOT_CONN_ERR_SRC_TRANSPORT);
  assert_int_equal(fx->log.error_codes[i_evt], -3);
}

/* ------------------------------------------------------------------------- */
/* every failed attempt is reported                                          */
/* ------------------------------------------------------------------------- */

/* load() answers `rc` for every role. */
typedef struct switchable_provider
{
  az_iot_certificate_provider base;
  az_iot_result rc;
} switchable_provider;

static az_iot_result switchable_load(
    az_iot_certificate_provider* s,
    az_iot_cert_role role,
    uint8_t index,
    az_iot_certificate_material* out)
{
  if (index != 0)
  {
    return AZ_IOT_ERR_NOT_FOUND;
  }
  (void)role;
  memset(out, 0, sizeof(*out));
  az_iot_result rc = ((switchable_provider*)s)->rc;
  if (rc == AZ_IOT_OK)
  {
    out->client_cert_path = "cert.pem";
    out->client_key_path = "key.pem";
  }
  return rc;
}

static void switchable_release(az_iot_certificate_provider* s, az_iot_certificate_material* m)
{
  (void)s;
  (void)m;
}

static void switchable_deinit(az_iot_certificate_provider* s) { (void)s; }

static const az_iot_certificate_provider_vtable k_switchable_vtable = {
  .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
  .load = switchable_load,
  .release = switchable_release,
  .deinit = switchable_deinit,
};

/* Fire the pending retry; return the log index of the DPS RETRY_PENDING. */
static size_t fire_dps_retry(az_iot_test_conn* fx)
{
  fx->log.count = 0;
  fx->client->reconnect_due_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->log.scopes[0], AZ_IOT_CONN_SCOPE_DPS);
  assert_int_equal(fx->log.states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(i, SIZE_MAX);
  return i;
}

static void assert_dps_local_failure(
    const az_iot_test_conn* fx,
    size_t i,
    az_iot_result reason,
    const char* step)
{
  assert_int_equal(fx->log.reasons[i], reason);
  assert_true(fx->log.error_present[i]);
  assert_int_equal(fx->log.error_sources[i], AZ_IOT_CONN_ERR_SRC_LOCAL);
  assert_int_equal(fx->log.error_codes[i], (int32_t)reason);
  assert_string_equal(fx->log.error_message[i], step);
}

/* With retries for ever, a registration retry that failed before the session
 * existed used to be invisible: DPS was already waiting to retry. Each one is now
 * SETTING_UP then RETRY_PENDING, with no teardown for a session never built. */
static void every_failed_registration_setup_is_reported_with_its_step(void** state)
{
  (void)state;
  switchable_provider prov = { .base.vtable = &k_switchable_vtable, .rc = AZ_IOT_OK };
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);
  az_iot_connection_client_options opts = dps_options();
  opts.certificate_provider = &prov.base;
  opts.reconnection_policy.initial_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.max_attempts = 0;
  opts.reconnection_policy.jitter_pct = 0;
  opts.workspace = g_connection_workspace;
  opts.workspace_size = sizeof(g_connection_workspace);
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);

  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_RETRY_PENDING);

  assert_int_equal(fx->client->auth[AZ_IOT_CONN_SCOPE_DPS].source, AZ_IOT_AUTH_SOURCE_X509);
  prov.rc = AZ_IOT_ERR_INTERNAL;
  for (int attempt = 0; attempt < 3; ++attempt)
  {
    size_t i = fire_dps_retry(fx);
    assert_int_equal(fx->log.count, 2);
    assert_dps_local_failure(fx, i, AZ_IOT_ERR_INTERNAL, "certificate provider load() failed");
    assert_true(fx->log.is_retriable[i]);
    /* No credential was selected for this attempt, so the previous session's
     * is not reported. */
    assert_int_equal(fx->log.auth_sources[0], AZ_IOT_AUTH_SOURCE_NONE);
    assert_int_equal(fx->log.auth_sources[i], AZ_IOT_AUTH_SOURCE_NONE);
  }

  fx->client->opts.certificate_provider = NULL;
  size_t i = fire_dps_retry(fx);
  assert_dps_local_failure(
      fx,
      i,
      AZ_IOT_ERR_CREDENTIAL_INCOMPLETE,
      "no certificate provider and no SAS key or token callback");
  assert_false(fx->log.is_retriable[i]);

  az_iot_test_connection_client_deinit(&fx->client_storage);
  free(fx);
}

/* A registration retried on a session a feature client keeps up never
 * passes CONNECTING. Each attempt still moves DPS, so a repeated failure is
 * not dropped -- and a failed one releases its ref, or the retry never fires.
 * Its fallback to the cached hub waits for that session instead of starting
 * beside it. */
static void a_registration_retry_on_a_held_session_is_reported_each_time(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.reconnection_policy.max_attempts = 0;
  az_iot_mock_mqtt_client* dps = provision_with_a_held_session(fx);
  assert_hub_waits(fx);

  for (int attempt = 0; attempt < 2; ++attempt)
  {
    /* A re-registration is due while the hub session waits. */
    fx->client->needs_reprovision = true;
    az_iot_mock_mqtt_client_set_next_result(dps, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
    size_t i = fire_dps_retry(fx);
    assert_dps_local_failure(fx, i, AZ_IOT_ERR_MQTT, "registration publish() failed");
    assert_false(fx->client->dps_registration_ref);

    /* With an assignment cached, the next retry falls back to the hub, which
     * keeps waiting while the held session is up. */
    fx->client->reconnect_due_ms = az_iot_time_mono_ms();
    (void)az_iot_connection_client_do_work(fx->client, 0);
    assert_ptr_equal(az_iot_mock_mqtt_adapter_last_client(), dps);
    assert_hub_waits(fx);
    /* The spent DPS retry settles to the held session's real state. */
    assert_int_equal(
        az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
        AZ_IOT_CONN_STATE_CONNECTED);
  }

  /* A reprovision asked for while the hub waits schedules nothing by itself. */
  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);
  assert_true(fx->client->needs_reprovision);
  assert_int_equal(fx->client->reconnect_due_ms, 0);

  /* A successful retry on the held session: SETTING_UP then CONNECTED, no
   * error, and the session's credential is still the one reported. */
  az_iot_auth_source session_source = fx->client->auth[AZ_IOT_CONN_SCOPE_DPS].source;
  assert_int_not_equal(session_source, AZ_IOT_AUTH_SOURCE_NONE);
  fx->log.count = 0;
  fx->client->reconnect_due_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(fx->log.count, 2);
  for (size_t i = 0; i < 2; ++i)
  {
    assert_int_equal(fx->log.scopes[i], AZ_IOT_CONN_SCOPE_DPS);
    assert_int_equal(fx->log.reasons[i], AZ_IOT_OK);
    assert_false(fx->log.error_present[i]);
    assert_int_equal(fx->log.auth_sources[i], session_source);
  }
  assert_int_equal(fx->log.states[0], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_int_equal(fx->log.states[1], AZ_IOT_CONN_STATE_CONNECTED);
  assert_true(fx->client->dps_registration_ref);

  /* Assigned: the hub still waits for the held session, then connects. */
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  assert_false(fx->client->dps_registration_ref);
  assert_hub_waits(fx);
  az_iot_connection_client__dps_session_release(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_string_equal(last_connect_host(hub), "myhub.azure-devices.net");
}

/* The SUBACK path registers before its deferred DPS:CONNECTED. A
 * registration that fails there keeps its detail across that announcement. */
static void a_registration_failing_at_the_suback_keeps_its_detail(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_FAULTED);
  assert_int_not_equal(i, SIZE_MAX);
  assert_dps_local_failure(fx, i, AZ_IOT_ERR_MQTT, "registration publish() failed");
}

/* The hub attempt started by an assignment follows the policy like every
 * other hub failure: a setup failure is retried, not faulted. */
static void a_hub_setup_failure_after_assignment_is_retried(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  /* The DPS session is up; the hub attempt will find no credential. */
  fx->client->opts.certificate_provider = NULL;
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_not_equal(i, SIZE_MAX);
  assert_int_equal(fx->log.states[i - 1u], AZ_IOT_CONN_STATE_SETTING_UP);
  assert_dps_local_failure(
      fx,
      i,
      AZ_IOT_ERR_CREDENTIAL_INCOMPLETE,
      "no certificate provider and no SAS key or token callback");
  assert_int_equal(
      az_iot_test_count_for(&fx->log, AZ_IOT_CONN_SCOPE_HUB, AZ_IOT_CONN_STATE_FAULTED), 0);
}

/* A registration retry that fails falls back to the cached hub, which must
 * keep its assigned protocol: on an MQTTv5 assignment, the v5 adapter and
 * the birth handshake. Both a refused publish on a session a feature client
 * holds (the hub then waits for that session to end) and a failed session
 * start are covered. */
static void a_failed_registration_retry_falls_back_with_the_cached_hub_protocol(void** state)
{
  (void)state;
  for (int held = 0; held < 2; ++held)
  {
    profile_fixture pf = { 0 };
    profile_fixture_open(&pf);
    pf.c.opts.reconnection_policy.initial_delay_ms = REPROVISION_DELAY_MS;
    pf.c.opts.reconnection_policy.max_delay_ms = REPROVISION_DELAY_MS;
    pf.c.opts.reconnection_policy.max_attempts = 0;
    pf.c.opts.reconnection_policy.jitter_pct = 0;
    if (held)
    {
      pf.c.dps_session_wanted = true;
    }
    profile_assign(&pf, k_assigned_mqtt_v5);

    /* The registration retry fails. */
    if (held)
    {
      /* The hub session waits for the held session; a re-registration is due. */
      assert_null(az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5));
      assert_true(pf.c.hub_waits_for_provisioning_session);
      pf.c.needs_reprovision = true;
      az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_client_from(pf.c.dps_mqtt);
      assert_non_null(dps);
      az_iot_mock_mqtt_client_set_next_result(dps, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
    }
    else
    {
      /* The hub fails and the application asks for a re-registration. */
      assert_hub_leg_used(AZ_IOT_MQTT_VERSION_5);
      az_iot_mock_mqtt_client* failed
          = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5);
      assert_true(az_iot_mock_mqtt_client_inject_connected(failed, AZ_IOT_ERR_MQTT));
      (void)az_iot_connection_client_do_work(&pf.c, 0);
      assert_int_equal(az_iot_connection_client_request_reprovision(&pf.c), AZ_IOT_OK);
      assert_null(pf.c.dps_mqtt);
      az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_TLS);
    }
    pf.log.count = 0;
    pf.c.reconnect_due_ms = az_iot_time_mono_ms();
    (void)az_iot_connection_client_do_work(&pf.c, 0);
    assert_int_not_equal(
        az_iot_test_index_of(&pf.log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_RETRY_PENDING),
        SIZE_MAX);

    /* The fallback reaches the cached hub over MQTT v5, once no provisioning
     * session is up. */
    pf.c.reconnect_due_ms = az_iot_time_mono_ms();
    (void)az_iot_connection_client_do_work(&pf.c, 0);
    if (held)
    {
      assert_null(az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5));
      assert_true(pf.c.hub_waits_for_provisioning_session);
      az_iot_connection_client__dps_session_release(&pf.c);
      (void)az_iot_connection_client_do_work(&pf.c, 0);
      assert_null(pf.c.dps_mqtt);
    }
    assert_int_equal(pf.c.session_role, AZ_IOT_MQTT_ROLE_HUB_MQTT_V5);
    az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5);
    assert_non_null(hub);
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
    assert_non_null(call);
    assert_string_equal(call->connect.host, "myhub.azure-devices.net");

    /* CONNACK starts the birth handshake instead of announcing CONNECTED. */
    assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
    (void)az_iot_connection_client_do_work(&pf.c, 0);
    assert_non_null(az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_SUBSCRIBE));
    assert_int_not_equal(
        az_iot_connection_client_get_state(&pf.c, AZ_IOT_CONN_SCOPE_HUB),
        AZ_IOT_CONN_STATE_CONNECTED);

    /* The spent DPS retry no longer stands, so close() disconnects the live
     * hub rather than taking the no-session path. */
    assert_int_equal(
        az_iot_connection_client_get_state(&pf.c, AZ_IOT_CONN_SCOPE_DPS), AZ_IOT_CONN_STATE_IDLE);
    assert_int_equal(az_iot_connection_client_close(&pf.c), AZ_IOT_OK);
    assert_non_null(az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT));
    assert_int_equal(
        az_iot_connection_client_get_state(&pf.c, AZ_IOT_CONN_SCOPE_HUB),
        AZ_IOT_CONN_STATE_DISCONNECTING);
    assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
    (void)az_iot_connection_client_do_work(&pf.c, 0);
    assert_int_equal(
        az_iot_connection_client_get_state(&pf.c, AZ_IOT_CONN_SCOPE_HUB), AZ_IOT_CONN_STATE_IDLE);
    assert_int_equal(
        az_iot_connection_client_get_state(&pf.c, AZ_IOT_CONN_SCOPE_DPS), AZ_IOT_CONN_STATE_IDLE);

    profile_fixture_close(&pf);
  }
}

/* A provisioning SUBSCRIBE the adapter refuses synchronously comes with no
 * adapter event; the failure carries the step as LOCAL detail. */
static void a_refused_provisioning_subscribe_reports_the_step(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open(fx);
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_MQTT);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_FAULTED);
  assert_int_not_equal(i, SIZE_MAX);
  assert_dps_local_failure(fx, i, AZ_IOT_ERR_MQTT, "provisioning subscribe() failed");
}

/* A status query the adapter refuses synchronously has no adapter event; the
 * failure carries the step as LOCAL detail. */
static void a_refused_status_query_reports_the_step(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* m = dps_open_to_registering(fx);
  assert_true(inject_dps_response(m, DPS_RESPONSE_TOPIC_ACCEPTED_NOW, k_assigning_body));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  /* retry-after 0: the next pump issues the query, which is refused. */
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_MQTT);
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  size_t i = az_iot_test_index_of(&fx->log, AZ_IOT_CONN_SCOPE_DPS, AZ_IOT_CONN_STATE_FAULTED);
  assert_int_not_equal(i, SIZE_MAX);
  assert_dps_local_failure(fx, i, AZ_IOT_ERR_MQTT, "status query publish() failed");
}

/* The closed registration's ref must not carry over to the feature session:
 * its SUBACK would otherwise register and connect a hub after close(). */
static void a_feature_session_started_after_close_does_not_register(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client__dps_session_ensure(fx->client), AZ_IOT_ERR_BUSY);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client->dps_mqtt), m);
  assert_false(fx->client->dps_registration_ref);

  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
  /* Ready for its users; no registration was published. */
  assert_true(az_iot_connection_client__dps_session_ready(fx->client));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_IDLE);

  az_iot_connection_client__dps_session_release(fx->client);
}

/* open() during a pending registration retry must not reset it: the client
 * is not IDLE, and accepting would bypass the scheduled backoff. Both a
 * synchronous retry failure and a service refusal leave DPS:RETRY_PENDING. */
static void open_during_a_pending_registration_retry_is_rejected(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* dps = dps_open_to_registering(fx);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_failed_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  for (int sync = 0; sync < 2; ++sync)
  {
    if (sync)
    {
      /* The retry fires and fails before a session exists. */
      az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_TLS);
      fx->client->reconnect_due_ms = az_iot_time_mono_ms();
      (void)az_iot_connection_client_do_work(fx->client, 0);
    }
    assert_int_equal(
        az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
        AZ_IOT_CONN_STATE_RETRY_PENDING);
    assert_int_equal(
        az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
        AZ_IOT_CONN_STATE_IDLE);
    assert_false(fx->client->dps_registration_ref);

    uint64_t due = fx->client->reconnect_due_ms;
    uint32_t attempt = fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_DPS];
    assert_int_not_equal(due, 0);
    assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_ERR_ALREADY_INITIALIZED);
    assert_int_equal(fx->client->reconnect_due_ms, due);
    assert_int_equal(fx->client->retry_attempt[AZ_IOT_CONN_SCOPE_DPS], attempt);
    assert_null(fx->client->dps_mqtt);
  }
}

/* A registration retry that fails falls back to the cached hub; when that hub
 * attempt fails too, the DPS retry it replaced is spent. Left at
 * RETRY_PENDING, request_reprovision() would take it for a pending
 * registration and keep the hub's backoff. */
static void a_failed_hub_fallback_settles_the_spent_dps_retry(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.reconnection_policy.max_attempts = 0;
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);

  /* The registration retry fails before a session exists. */
  az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_TLS);
  fx->client->reconnect_due_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_false(fx->client->needs_reprovision);

  /* The hub fallback fails too. */
  az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_TLS);
  fx->client->reconnect_due_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_null(fx->client->active_client);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);

  /* A new reprovision request brings the hub's pending retry forward. */
  fx->client->reconnect_due_ms = az_iot_time_mono_ms() + 3600000u; /* a long backoff */
  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);
  assert_true(fx->client->reconnect_due_ms <= az_iot_time_mono_ms());
}

typedef struct ensure_from_idle_ctx
{
  az_iot_connection_client* client;
  bool closing;
  int ensured;
  az_iot_result ensure;
} ensure_from_idle_ctx;

/* A feature client ensures a session from the DPS:IDLE that close() announces. */
static void ensure_from_close_idle(const az_iot_connection_state_event* event, void* user_ctx)
{
  ensure_from_idle_ctx* ctx = (ensure_from_idle_ctx*)user_ctx;
  if (ctx->closing && ctx->ensured == 0 && event->scope == AZ_IOT_CONN_SCOPE_DPS
      && event->state == AZ_IOT_CONN_STATE_IDLE)
  {
    ctx->ensured = 1;
    ctx->ensure = az_iot_connection_client__dps_session_ensure(ctx->client);
  }
}

/* A feature session started from the IDLE that close() announces is not the
 * closed attempt: close() must leave it CONNECTING, and a following close()
 * must tear it down. */
static void a_feature_session_ensured_from_close_idle_survives_the_close(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->dps_session_wanted = true;
  ensure_from_idle_ctx ctx = { fx->client, false, 0, AZ_IOT_ERR_INTERNAL };
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, ensure_from_close_idle, &ctx),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(fx->client), AZ_IOT_OK);

  /* close() ends the registration; the feature session started from its IDLE. */
  ctx.closing = true;
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_int_equal(ctx.ensured, 1);
  assert_int_equal(ctx.ensure, AZ_IOT_ERR_BUSY);
  assert_non_null(fx->client->dps_mqtt);
  assert_false(fx->client->dps_registration_ref);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_CONNECTING);

  assert_int_equal(
      az_iot_connection_client_remove_state_observer(fx->client, ensure_from_close_idle, &ctx),
      AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  assert_null(fx->client->dps_mqtt);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  az_iot_connection_client__dps_session_release(fx->client);
}

/* ------------------------------------------------------------------------- */
/* saved hub first, DPS fallback (host + client_id + dps)                     */
/* ------------------------------------------------------------------------- */

#define SAVED_HUB "savedhub.azure-devices.net"
#define SAVED_DEVICE "saved-device"
#define DPS_GLOBAL "global.azure-devices-provisioning.net"

/* A previous registration result restored after a reboot, plus the DPS fields
 * to fall back on. */
static az_iot_connection_client_options saved_hub_options(void)
{
  az_iot_connection_client_options opts = dps_options();
  opts.iothub_hostname = SAVED_HUB;
  opts.device_id = SAVED_DEVICE;
  opts.reconnection_policy.initial_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.max_delay_ms = REPROVISION_DELAY_MS;
  opts.reconnection_policy.jitter_pct = 0;
  opts.dps.max_hub_connect_attempts_before_reprovision = REPROVISION_THRESHOLD;
  return opts;
}

static int setup_saved_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = saved_hub_options();
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client_storage, &opts), AZ_IOT_OK);
  fx->client = &fx->client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);
  az_iot_connection_client__seed_rng(fx->client, 0xC0FFEEFEEDFACEull);

  *state = fx;
  return 0;
}

/* open() -> the saved hub's adapter, awaiting CONNACK. */
static az_iot_mock_mqtt_client* saved_hub_open(az_iot_test_conn* fx)
{
  az_iot_mock_mqtt_client* m = dps_open(fx);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, SAVED_HUB);
  assert_string_equal(c->connect.client_id, SAVED_DEVICE);
  return m;
}

/* Refuse the identity at CONNACK and pump to the next attempt. */
static az_iot_mock_mqtt_client* refuse_saved_hub(az_iot_test_conn* fx, az_iot_mock_mqtt_client* m)
{
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_test_last_state(&fx->log), AZ_IOT_CONN_STATE_RETRY_PENDING);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  return next;
}

/** @brief Registers on DPS adapter @p dps and answers with @p body. */
static void answer_registration(
    az_iot_test_conn* fx,
    az_iot_mock_mqtt_client* dps,
    const char* body)
{
  assert_string_equal(last_connect_host(dps), DPS_GLOBAL);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, body));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }
}

/* Register on DPS adapter @p dps and return the assigned hub's adapter. */
static az_iot_mock_mqtt_client* register_to_assigned_hub(
    az_iot_test_conn* fx,
    az_iot_mock_mqtt_client* dps)
{
  answer_registration(fx, dps, k_assigned_body);
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  return hub;
}

/* host + client_id with the dps fields: open() goes to the saved hub, and DPS
 * is not contacted while it answers. */
static void a_saved_hub_is_connected_without_dps(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = saved_hub_open(fx);
  assert_string_equal(az_iot_connection_client_get_iothub_address(fx->client), SAVED_HUB);

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_IDLE);
  assert_ptr_equal(az_iot_mock_mqtt_adapter_last_client(), hub);
}

/* In REPROVISION mode a saved hub that refuses the identity is replaced by a
 * DPS registration, and the assignment is adopted. */
static void a_saved_hub_identity_refusal_falls_back_to_dps(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* dps = refuse_saved_hub(fx, saved_hub_open(fx));

  az_iot_mock_mqtt_client* hub = register_to_assigned_hub(fx, dps);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "myhub.azure-devices.net");
  assert_string_equal(c->connect.client_id, "assigned-device");
  assert_string_equal(
      az_iot_connection_client_get_iothub_address(fx->client), "myhub.azure-devices.net");
}

/* In RETRY_HUB mode a refusal retries the saved hub; DPS is not contacted. */
static void a_saved_hub_identity_refusal_retries_it_in_retry_hub_mode(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.identity_recovery.mode = AZ_IOT_IDENTITY_RECOVERY_RETRY_HUB;
  az_iot_mock_mqtt_client* retry = refuse_saved_hub(fx, saved_hub_open(fx));
  assert_string_equal(last_connect_host(retry), SAVED_HUB);
}

/* A saved hub that stops answering falls back to DPS after
 * dps.max_hub_connect_attempts_before_reprovision consecutive failures. */
static void an_unreachable_saved_hub_falls_back_to_dps(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* second = fail_hub_attempt(fx, saved_hub_open(fx));
  assert_string_equal(last_connect_host(second), SAVED_HUB);

  az_iot_mock_mqtt_client* dps = fail_hub_attempt(fx, second);
  az_iot_mock_mqtt_client* hub = register_to_assigned_hub(fx, dps);
  assert_string_equal(last_connect_host(hub), "myhub.azure-devices.net");
}

/* request_reprovision() before open() skips the saved hub. */
static void request_reprovision_skips_the_saved_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = dps_open(fx);
  assert_string_equal(last_connect_host(m), DPS_GLOBAL);
}

/* The saved connection_profile is declared: it picks the hub protocol, and a
 * feature client for the other generation is refused at once instead of
 * riding a session of the wrong generation. */
static void a_saved_hub_profile_is_declared(void** state)
{
  (void)state;
  for (int v5 = 0; v5 < 2; ++v5)
  {
    az_iot_connection_client_options opts = saved_hub_options();
    opts.connection_profile
        = v5 ? AZ_IOT_CONNECTION_PROFILE_MQTT_V5 : AZ_IOT_CONNECTION_PROFILE_MQTT_V3;
    az_iot_connection_profile other
        = v5 ? AZ_IOT_CONNECTION_PROFILE_MQTT_V3 : AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
    opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter();

    az_iot_connection_client c;
    assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
    assert_int_equal(
        az_iot_connection_client__require_profile(&c, other),
        AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
    assert_int_equal(
        az_iot_connection_client__require_profile(&c, opts.connection_profile), AZ_IOT_OK);
    az_iot_connection_client__release_profile(&c);

    assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);
    az_iot_mock_mqtt_client* used = az_iot_mock_mqtt_adapter_last_client_of(
        v5 ? AZ_IOT_MQTT_VERSION_5 : AZ_IOT_MQTT_VERSION_3_1_1);
    assert_non_null(used);
    assert_null(az_iot_mock_mqtt_adapter_last_client_of(
        v5 ? AZ_IOT_MQTT_VERSION_3_1_1 : AZ_IOT_MQTT_VERSION_5));
    assert_string_equal(last_connect_host(used), SAVED_HUB);
    az_iot_test_connection_client_deinit(&c);
  }
}

/* host without client_id (NULL or empty) is not a usable saved result, also
 * when a re-provision is due. */
static void a_saved_hub_without_a_device_id_is_refused(void** state)
{
  (void)state;
  for (int i = 0; i < 4; ++i)
  {
    int reprovision = i & 1;
    az_iot_connection_client_options opts = saved_hub_options();
    opts.device_id = (i & 2) ? "" : NULL;
    opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
    az_iot_connection_client c;
    assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
    if (reprovision)
    {
      assert_int_equal(az_iot_connection_client_request_reprovision(&c), AZ_IOT_OK);
    }
    assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_INVALID_ARG);
    assert_null(az_iot_mock_mqtt_adapter_last_client());
    az_iot_test_connection_client_deinit(&c);
  }
}

/* An empty iothub_hostname is refused, also when a re-provision is due. */
static void an_empty_saved_hub_hostname_is_refused(void** state)
{
  (void)state;
  for (int reprovision = 0; reprovision < 2; ++reprovision)
  {
    az_iot_connection_client_options opts = saved_hub_options();
    opts.iothub_hostname = "";
    opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
    az_iot_connection_client c;
    assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);
    if (reprovision)
    {
      assert_int_equal(az_iot_connection_client_request_reprovision(&c), AZ_IOT_OK);
    }
    assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_ERR_INVALID_ARG);
    assert_null(az_iot_mock_mqtt_adapter_last_client());
    az_iot_test_connection_client_deinit(&c);
  }
}

/* Provider holding an operational certificate stored before a reboot. */
typedef struct saved_cert_provider
{
  az_iot_certificate_provider base;
  int csr_calls;
  az_iot_result csr_rc; /* get_csr() result; 0 = AZ_IOT_OK */
  az_iot_result store_rc; /* store_issued_certificate() result */
} saved_cert_provider;

static az_iot_result saved_cert_load(
    az_iot_certificate_provider* self,
    az_iot_cert_role role,
    uint8_t index,
    az_iot_certificate_material* out)
{
  (void)self;
  if (index != 0)
  {
    return AZ_IOT_ERR_NOT_FOUND;
  }
  memset(out, 0, sizeof(*out));
  bool op = role == AZ_IOT_CRED_OPERATIONAL;
  out->client_cert_path = op ? "operational-cert.pem" : "bootstrap-cert.pem";
  out->client_key_path = op ? "operational-key.pem" : "bootstrap-key.pem";
  return AZ_IOT_OK;
}

static void saved_cert_release(az_iot_certificate_provider* self, az_iot_certificate_material* m)
{
  (void)self;
  (void)m;
}

static void saved_cert_deinit(az_iot_certificate_provider* self) { (void)self; }

static az_iot_result saved_cert_get_csr(
    az_iot_certificate_provider* self,
    const char* subject,
    az_iot_certificate_signing_request* out)
{
  (void)subject;
  saved_cert_provider* p = (saved_cert_provider*)self;
  p->csr_calls++;
  out->csr_base64 = "TESTCSRBASE64==";
  return p->csr_rc;
}

static void saved_cert_release_csr(
    az_iot_certificate_provider* self,
    az_iot_certificate_signing_request* csr)
{
  (void)self;
  (void)csr;
}

static az_iot_result saved_cert_store(
    az_iot_certificate_provider* self,
    const az_iot_issued_certificate* issued)
{
  (void)issued;
  return ((saved_cert_provider*)self)->store_rc;
}

static const az_iot_certificate_provider_vtable k_saved_cert_vtable = {
  .version = AZ_IOT_CERTIFICATE_PROVIDER_VTABLE_VERSION,
  .load = saved_cert_load,
  .release = saved_cert_release,
  .deinit = saved_cert_deinit,
  .get_csr = saved_cert_get_csr,
  .release_csr = saved_cert_release_csr,
  .store_issued_certificate = saved_cert_store,
};

/* After a reboot the saved hub is connected with the operational certificate
 * the provider kept, without a new certificate request; a fallback
 * registration authenticates to DPS with the bootstrap certificate. */
static void a_saved_hub_uses_the_stored_operational_certificate(void** state)
{
  (void)state;
  static uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  saved_cert_provider prov = { .base = { .vtable = &k_saved_cert_vtable } };
  az_iot_connection_client_options opts = saved_hub_options();
  opts.certificate_provider = &prov.base;
  opts.dps.request_operational_certificate = true;
  opts.csr_payload_buffer = az_span_create(csr_buf, (int32_t)sizeof(csr_buf));
  opts.workspace = g_connection_workspace;
  opts.workspace_size = sizeof(g_connection_workspace);

  az_iot_test_conn fx = { 0 };
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx.client_storage, &opts), AZ_IOT_OK);
  fx.client = &fx.client_storage;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(fx.client, az_iot_test_on_state, &fx.log),
      AZ_IOT_OK);

  az_iot_mock_mqtt_client* hub = saved_hub_open(&fx);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_string_equal(c->connect.client_cert_path, "operational-cert.pem");
  assert_int_equal(prov.csr_calls, 0);

  az_iot_mock_mqtt_client* dps = refuse_saved_hub(&fx, hub);
  c = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_CONNECT);
  assert_string_equal(c->connect.host, DPS_GLOBAL);
  assert_string_equal(c->connect.client_cert_path, "bootstrap-cert.pem");

  az_iot_test_connection_client_deinit(fx.client);
}

/* An assignment that fails before it is adopted (here: storing the issued
 * certificate) leaves the saved profile declared, so reopening the saved hub
 * keeps both the protocol and the feature-client check on that profile. */
static void a_failed_enrollment_keeps_the_saved_profile(void** state)
{
  (void)state;
  static const char k_assigned_with_chain[]
      = "{\"operationId\":\"op-1\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"assigned-device\","
        "\"connectionProfile\":\"classic\",\"issuedCertificateChain\":[\"TEEF\"]}}";
  static uint8_t csr_buf[AZ_IOT_CSR_PAYLOAD_BUFFER_MIN];
  saved_cert_provider prov
      = { .base = { .vtable = &k_saved_cert_vtable }, .store_rc = AZ_IOT_ERR_INTERNAL };
  az_iot_connection_client_options opts = saved_hub_options();
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.reconnection_policy = az_iot_connection_client_get_disabled_retry_policy();
  opts.certificate_provider = &prov.base;
  opts.dps.request_operational_certificate = true;
  opts.csr_payload_buffer = az_span_create(csr_buf, (int32_t)sizeof(csr_buf));
  opts.workspace = g_connection_workspace;
  opts.workspace_size = sizeof(g_connection_workspace);
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter();

  az_iot_connection_client c;
  assert_int_equal(az_iot_test_connection_client_init(&c, &opts), AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_request_reprovision(&c), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);
  az_iot_mock_mqtt_client* dps = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_non_null(dps);
  assert_string_equal(last_connect_host(dps), DPS_GLOBAL);
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&c, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&c, 0);
  assert_true(inject_dps_response(dps, DPS_RESPONSE_TOPIC_ASSIGNED, k_assigned_with_chain));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(&c, 0);
  }
  assert_int_equal(
      az_iot_connection_client_get_state(&c, AZ_IOT_CONN_SCOPE_DPS), AZ_IOT_CONN_STATE_FAULTED);
  assert_string_equal(az_iot_connection_client_get_iothub_address(&c), SAVED_HUB);

  assert_int_equal(
      az_iot_connection_client__require_profile(&c, AZ_IOT_CONNECTION_PROFILE_MQTT_V3),
      AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
  assert_int_equal(
      az_iot_connection_client__require_profile(&c, AZ_IOT_CONNECTION_PROFILE_MQTT_V5), AZ_IOT_OK);
  az_iot_connection_client__release_profile(&c);

  (void)az_iot_connection_client_close(&c);
  assert_int_equal(az_iot_connection_client_open(&c), AZ_IOT_OK);
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5);
  assert_non_null(hub);
  assert_string_equal(last_connect_host(hub), SAVED_HUB);
  az_iot_test_connection_client_deinit(&c);
}

/* ------------------------------------------------------------------------- */
/* assignment notification (persist / restore)                               */
/* ------------------------------------------------------------------------- */

typedef struct assignment_record
{
  int count;
  char hub[128];
  char device_id[128];
  az_iot_connection_profile profile;
  char profile_raw[AZ_IOT_CONNECTION_PROFILE_RAW_BUF];
  /* Set: record whether an MQTT 5 client (the hub's) existed at callback time. */
  bool check_mqtt_v5_client;
  bool hub_client_existed;
  /* Set: close() the client from the callback. */
  az_iot_connection_client* close_from_cb;
} assignment_record;

static void record_assignment(const az_iot_dps_assignment* a, void* user_ctx)
{
  assignment_record* rec = (assignment_record*)user_ctx;
  assert_non_null(a);
  assert_non_null(a->hub_hostname);
  assert_non_null(a->device_id);
  assert_non_null(a->profile);
  rec->count++;
  (void)snprintf(rec->hub, sizeof(rec->hub), "%s", a->hub_hostname);
  (void)snprintf(rec->device_id, sizeof(rec->device_id), "%s", a->device_id);
  rec->profile = a->profile->connection_profile;
  (void)snprintf(
      rec->profile_raw, sizeof(rec->profile_raw), "%s", a->profile->connection_profile_raw);
  if (rec->check_mqtt_v5_client)
  {
    rec->hub_client_existed
        = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5) != NULL;
  }
  if (rec->close_from_cb != NULL)
  {
    (void)az_iot_connection_client_close(rec->close_from_cb);
  }
}

/* The application learns hub, device id and profile once adopted, before the
 * hub connect starts. */
static void assignment_callback_reports_the_adopted_assignment(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  assignment_record rec = { 0 };
  rec.check_mqtt_v5_client = true;
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(&pf.c, record_assignment, &rec),
      AZ_IOT_OK);

  profile_assign(&pf, k_assigned_mqtt_v5);

  assert_int_equal(rec.count, 1);
  assert_string_equal(rec.hub, "myhub.azure-devices.net");
  assert_string_equal(rec.device_id, "assigned-device");
  assert_int_equal(rec.profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V5);
  assert_string_equal(rec.profile_raw, "mqttV5");
  assert_false(rec.hub_client_existed);
  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_5);

  profile_finish_hub_leg(&pf, true);
  assert_int_equal(rec.count, 1);
  profile_fixture_close(&pf);
}

/* A rejected assignment is not adopted, so it is not reported. */
static void assignment_callback_is_not_fired_for_a_rejected_assignment(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  assignment_record rec = { 0 };
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(&pf.c, record_assignment, &rec),
      AZ_IOT_OK);

  profile_assign(&pf, k_assigned_profile_unknown);

  assert_true(az_iot_test_saw_state(&pf.log, AZ_IOT_CONN_STATE_FAULTED));
  assert_int_equal(rec.count, 0);
  profile_fixture_close(&pf);
}

typedef struct close_on_dps_state
{
  az_iot_connection_client* client;
  az_iot_connection_state state;
  bool closed;
} close_on_dps_state;

/* A re-provision reports the new assignment too. */
static void assignment_callback_fires_again_on_reprovision(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  assignment_record rec = { 0 };
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(fx->client, record_assignment, &rec),
      AZ_IOT_OK);
  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_int_equal(rec.count, 1);
  assert_string_equal(rec.hub, "myhub.azure-devices.net");

  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_test_make_retry_due_now(fx->client);
  (void)az_iot_connection_client_do_work(fx->client, 0);

  az_iot_mock_mqtt_client* dps2 = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_mock_mqtt_client_inject_connected(dps2, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(dps2, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(dps2, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);

  static const char k_reassigned[]
      = "{\"operationId\":\"op-2\",\"status\":\"assigned\","
        "\"registrationState\":{\"registrationId\":\"ut-device\","
        "\"assignedHub\":\"otherhub.azure-devices.net\",\"deviceId\":\"moved-device\"}}";
  assert_true(inject_dps_response(dps2, DPS_RESPONSE_TOPIC_ASSIGNED, k_reassigned));
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_connection_client_do_work(fx->client, 0);
  }

  assert_int_equal(rec.count, 2);
  assert_string_equal(rec.hub, "otherhub.azure-devices.net");
  assert_string_equal(rec.device_id, "moved-device");
  assert_int_equal(rec.profile, AZ_IOT_CONNECTION_PROFILE_MQTT_V3);
  assert_string_equal(rec.profile_raw, "classic");
}

/* Restore: a saved hub, device id and profile connect straight to the hub with
 * DPS still configured; no registration, no assignment callback. */
static void a_restored_assignment_connects_without_registering(void** state)
{
  (void)state;
  az_iot_connection_client_options opts = dps_options();
  opts.iothub_hostname = "savedhub.azure-devices.net";
  opts.device_id = "saved-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  profile_fixture pf = { 0 };
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter();
  assert_int_equal(az_iot_test_connection_client_init(&pf.c, &opts), AZ_IOT_OK);
  assignment_record rec = { 0 };
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(&pf.c, record_assignment, &rec),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(&pf.c), AZ_IOT_OK);

  assert_null(az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_3_1_1));
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5);
  assert_non_null(hub);
  const az_iot_mock_call* c = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(c);
  assert_string_equal(c->connect.host, "savedhub.azure-devices.net");
  assert_string_equal(c->connect.client_id, "saved-device");
  assert_int_equal(rec.count, 0);
  profile_fixture_close(&pf);
}

/* A NULL callback unregisters: an adopted assignment no longer reaches the old one. */
static void a_null_assignment_callback_unregisters(void** state)
{
  (void)state;
  profile_fixture pf = { 0 };
  profile_fixture_open(&pf);
  assignment_record rec = { 0 };
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(&pf.c, record_assignment, &rec),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(&pf.c, NULL, NULL), AZ_IOT_OK);

  profile_assign(&pf, k_assigned_mqtt_v5);

  assert_int_equal(rec.count, 0);
  assert_hub_leg_used(AZ_IOT_MQTT_VERSION_5);
  profile_fixture_close(&pf);
}

static void set_dps_assignment_callback_rejects_a_null_client(void** state)
{
  (void)state;
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(NULL, record_assignment, NULL),
      AZ_IOT_ERR_INVALID_ARG);
}

/* ------------------------------------------------------------------------- */
/* assignment invalidation (delete the saved copy)                           */
/* ------------------------------------------------------------------------- */

typedef struct invalidation_record
{
  int count;
  az_iot_result reason;
  /* Read in the callback. */
  uint32_t identity_changes;
  az_iot_connection_state hub_state;
  /* Set: call close(), open() and deinit() on it from the callback. */
  az_iot_connection_client* lifecycle_client;
  az_iot_result close_result;
  az_iot_result open_result;
  az_iot_result deinit_result;
} invalidation_record;

typedef struct invalidation_watch
{
  az_iot_connection_client* client;
  invalidation_record rec;
} invalidation_watch;

static void record_invalidation(az_iot_result reason, void* user_ctx)
{
  invalidation_watch* w = (invalidation_watch*)user_ctx;
  w->rec.count++;
  w->rec.reason = reason;
  w->rec.identity_changes = w->client->identity_changes;
  w->rec.hub_state = az_iot_connection_client_get_state(w->client, AZ_IOT_CONN_SCOPE_HUB);
  if (w->rec.lifecycle_client != NULL)
  {
    w->rec.close_result = az_iot_connection_client_close(w->rec.lifecycle_client);
    w->rec.open_result = az_iot_connection_client_open(w->rec.lifecycle_client);
    w->rec.deinit_result = az_iot_connection_client_deinit(w->rec.lifecycle_client);
  }
}

/** @brief Registers record_invalidation() on @p client with @p w. */
static void watch_invalidation(az_iot_connection_client* client, invalidation_watch* w)
{
  memset(w, 0, sizeof(*w));
  w->client = client;
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_invalidated_callback(
          client, record_invalidation, w),
      AZ_IOT_OK);
}

/* A re-registration the client rejects invalidates the saved hub, once, and
 * request_reprovision() alone does not. */
static void a_rejected_assignment_invalidates_the_saved_one(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  assignment_record rec = { 0 };
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(fx->client, record_assignment, &rec),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* dps = dps_open(fx);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(w.rec.count, 0);

  answer_registration(fx, dps, k_assigned_profile_unknown);
  assert_true(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
  assert_int_equal(w.rec.count, 1);
  assert_int_equal(w.rec.reason, AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED);
  assert_int_equal(w.rec.identity_changes, 0);
  assert_int_equal(rec.count, 0);
  assert_string_equal(az_iot_connection_client_get_iothub_address(fx->client), SAVED_HUB);

  /* The same held hub is not invalidated twice. */
  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  dps = dps_open(fx);
  answer_registration(fx, dps, k_assigned_profile_unknown);
  assert_int_equal(w.rec.count, 1);
}

/* An assignment for the other generation than the attached feature clients
 * require invalidates the saved hub. */
static void a_mismatched_assignment_invalidates_the_saved_one(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  assert_int_equal(
      az_iot_connection_client__require_profile(fx->client, AZ_IOT_CONNECTION_PROFILE_MQTT_V3),
      AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);
  answer_registration(fx, dps_open(fx), k_assigned_mqtt_v5);

  assert_int_equal(w.rec.count, 1);
  assert_int_equal(w.rec.reason, AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);
  az_iot_connection_client__release_profile(fx->client);
}

/* In REPROVISION mode a refusal of the saved identity invalidates it before
 * the registration, without an identity change; the adoption is reported by the
 * assignment callback only. */
static void a_saved_hub_identity_refusal_invalidates_it(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  assignment_record rec = { 0 };
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_callback(fx->client, record_assignment, &rec),
      AZ_IOT_OK);

  az_iot_mock_mqtt_client* dps = refuse_saved_hub(fx, saved_hub_open(fx));
  assert_int_equal(w.rec.count, 1);
  assert_int_equal(w.rec.reason, AZ_IOT_ERR_IDENTITY_REJECTED);
  assert_int_equal(w.rec.hub_state, AZ_IOT_CONN_STATE_RETRY_PENDING);
  assert_int_equal(w.rec.identity_changes, 0);
  assert_int_equal(fx->client->identity_changes, 0);

  (void)register_to_assigned_hub(fx, dps);
  assert_int_equal(rec.count, 1);
  assert_int_equal(w.rec.count, 1);
}

/* In RETRY_HUB mode a refusal keeps the saved hub: nothing is invalidated. */
static void a_saved_hub_identity_refusal_in_retry_hub_mode_invalidates_nothing(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.identity_recovery.mode = AZ_IOT_IDENTITY_RECOVERY_RETRY_HUB;
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  (void)refuse_saved_hub(fx, saved_hub_open(fx));
  assert_int_equal(w.rec.count, 0);
}

/* The unreachable-hub threshold invalidates the saved hub when it is crossed,
 * with the last failure as the reason. */
static void an_unreachable_saved_hub_is_invalidated_at_the_threshold(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  invalidation_watch w;
  watch_invalidation(fx->client, &w);

  az_iot_mock_mqtt_client* second = fail_hub_attempt(fx, saved_hub_open(fx));
  assert_int_equal(w.rec.count, 0);

  az_iot_mock_mqtt_client* dps = fail_hub_attempt(fx, second);
  assert_string_equal(last_connect_host(dps), DPS_GLOBAL);
  assert_int_equal(w.rec.count, 1);
  assert_int_equal(w.rec.reason, AZ_IOT_ERR_MQTT);
}

/* request_reprovision() and the assignment it adopts invalidate nothing. */
static void a_requested_reprovision_invalidates_nothing(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);
  (void)register_to_assigned_hub(fx, dps_open(fx));
  assert_int_equal(w.rec.count, 0);
}

/* A first registration holds no hub: adopting or rejecting its assignment
 * invalidates nothing. */
static void a_first_registration_invalidates_nothing(void** state)
{
  (void)state;
  for (int rejected = 0; rejected < 2; ++rejected)
  {
    profile_fixture pf = { 0 };
    profile_fixture_open(&pf);
    invalidation_watch w;
    watch_invalidation(&pf.c, &w);
    profile_assign(&pf, rejected ? k_assigned_profile_unknown : k_assigned_mqtt_v5);
    assert_int_equal(az_iot_test_saw_state(&pf.log, AZ_IOT_CONN_STATE_FAULTED), rejected != 0);
    assert_int_equal(w.rec.count, 0);
    profile_fixture_close(&pf);
  }
}

/* An adopted assignment replaces the invalidated one, so it can be invalidated
 * in turn. */
static void an_adopted_assignment_can_be_invalidated_again(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  invalidation_watch w;
  watch_invalidation(fx->client, &w);

  az_iot_mock_mqtt_client* hub = provision_to_hub_connecting(fx);
  assert_int_equal(w.rec.count, 0);
  hub = reprovision_with(fx, hub, k_assigned_body);
  assert_int_equal(w.rec.count, 1);
  (void)reprovision_with(fx, hub, k_assigned_body);
  assert_int_equal(w.rec.count, 2);
  assert_int_equal(w.rec.reason, AZ_IOT_ERR_IDENTITY_REJECTED);
}

/* close(), open() and deinit() from the invalidated callback are refused; the
 * registration still starts. */
static void close_open_and_deinit_from_the_invalidated_callback_are_refused(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  w.rec.lifecycle_client = fx->client;

  az_iot_mock_mqtt_client* dps = refuse_saved_hub(fx, saved_hub_open(fx));
  assert_int_equal(w.rec.count, 1);
  assert_int_equal(w.rec.close_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(w.rec.open_result, AZ_IOT_ERR_BUSY);
  assert_int_equal(w.rec.deinit_result, AZ_IOT_ERR_BUSY);
  assert_string_equal(last_connect_host(dps), DPS_GLOBAL);
}

/** @brief Fails the start of the registration that is due, and returns the
 * attempt that follows it. */
static az_iot_mock_mqtt_client* fail_registration_start(az_iot_test_conn* fx)
{
  az_iot_mock_mqtt_adapter_fail_next_connect(AZ_IOT_ERR_TLS);
  az_iot_test_wait_ms(REPROVISION_DELAY_MS + 5u);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_RETRY_PENDING);
  az_iot_test_wait_ms(REPROVISION_DELAY_MS + 5u);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_mock_mqtt_client* next = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(next);
  return next;
}

/* A registration that fails to start retries DPS, not the invalidated hub. */
static void a_failed_registration_start_does_not_fall_back_to_an_invalidated_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* hub = saved_hub_open(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_IDENTITY_REJECTED));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_true(fx->client->held_assignment_invalidated);

  assert_string_equal(last_connect_host(fail_registration_start(fx)), DPS_GLOBAL);
}

/* After request_reprovision() the saved hub stays the fallback of a
 * registration that fails to start. */
static void a_failed_requested_registration_start_falls_back_to_the_saved_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  az_iot_mock_mqtt_client* hub = saved_hub_open(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_MQTT));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);

  assert_string_equal(last_connect_host(fail_registration_start(fx)), SAVED_HUB);
}

/* close() during the registration that replaces an invalidated hub, then
 * open(): DPS again, not that hub. */
static void reopening_during_registration_does_not_reuse_an_invalidated_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  az_iot_mock_mqtt_client* dps = refuse_saved_hub(fx, saved_hub_open(fx));
  assert_string_equal(last_connect_host(dps), DPS_GLOBAL);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  assert_string_equal(last_connect_host(dps_open(fx)), DPS_GLOBAL);
}

/* close() during a registration request_reprovision() asked for, then open():
 * the saved hub, as before. */
static void reopening_during_a_requested_registration_reuses_the_saved_hub(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  assert_int_equal(az_iot_connection_client_request_reprovision(fx->client), AZ_IOT_OK);
  assert_string_equal(last_connect_host(dps_open(fx)), DPS_GLOBAL);

  assert_int_equal(az_iot_connection_client_close(fx->client), AZ_IOT_OK);
  (void)saved_hub_open(fx);
}

typedef struct end_session_on_tick
{
  az_iot_connection_client* client;
  int ends;
} end_session_on_tick;

/** @brief TICK observer: ends the hub session once with a failure, as an overdue feature request
 * does. */
static void end_hub_session_once_on_tick(const az_iot_connection_feature_event* event, void* ctx)
{
  assert_int_equal(event->kind, AZ_IOT_CONNECTION_FEATURE_EVENT_TICK);
  end_session_on_tick* e = (end_session_on_tick*)ctx;
  if (e->ends == 0)
  {
    e->ends++;
    assert_int_equal(
        az_iot_connection_client__end_hub_session(e->client, AZ_IOT_ERR_TIMEOUT), AZ_IOT_OK);
  }
}

/* An invalidation raised by a TICK observer is delivered by the same do_work(). */
static void an_invalidation_from_a_tick_observer_is_delivered_in_the_same_do_work(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  fx->client->opts.dps.max_hub_connect_attempts_before_reprovision = 1;
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  az_iot_mock_mqtt_client* hub = saved_hub_open(fx);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);

  /* The DISCONNECT fails at once, so the session ends inside the observer. */
  az_iot_mock_mqtt_client_set_next_result(hub, AZ_IOT_MOCK_CALL_DISCONNECT, AZ_IOT_ERR_MQTT);
  end_session_on_tick e = { fx->client, 0 };
  assert_int_equal(
      az_iot_connection_client__add_feature_observer(
          fx->client, AZ_IOT_CONNECTION_FEATURE_EVENT_TICK, end_hub_session_once_on_tick, &e),
      AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(fx->client, 0);
  az_iot_connection_client__remove_feature_observer(fx->client, end_hub_session_once_on_tick, &e);

  assert_int_equal(e.ends, 1);
  assert_int_equal(w.rec.count, 1);
  assert_int_equal(w.rec.reason, AZ_IOT_ERR_TIMEOUT);
}

/* A NULL callback unregisters. */
static void a_null_invalidated_callback_unregisters(void** state)
{
  az_iot_test_conn* fx = (az_iot_test_conn*)*state;
  use_reprovision_mode(fx);
  invalidation_watch w;
  watch_invalidation(fx->client, &w);
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_invalidated_callback(fx->client, NULL, NULL),
      AZ_IOT_OK);
  (void)refuse_saved_hub(fx, saved_hub_open(fx));
  assert_int_equal(w.rec.count, 0);
}

static void set_dps_assignment_invalidated_callback_rejects_a_null_client(void** state)
{
  (void)state;
  assert_int_equal(
      az_iot_connection_client_set_dps_assignment_invalidated_callback(
          NULL, record_invalidation, NULL),
      AZ_IOT_ERR_INVALID_ARG);
}

/** @brief Abort on an azure-sdk-for-c precondition failure; its default handler spins forever. */
static void abort_on_precondition_failure(void) { abort(); }

int main(void)
{
  az_precondition_failed_set_callback(abort_on_precondition_failure);
  const struct CMUnitTest tests[] = {
    /* assignment notification */
    cmocka_unit_test(assignment_callback_reports_the_adopted_assignment),
    cmocka_unit_test(assignment_callback_is_not_fired_for_a_rejected_assignment),
    cmocka_unit_test_setup_teardown(
        assignment_callback_fires_again_on_reprovision, setup_with_reconnect, teardown),
    cmocka_unit_test(a_restored_assignment_connects_without_registering),
    cmocka_unit_test(a_null_assignment_callback_unregisters),
    cmocka_unit_test(set_dps_assignment_callback_rejects_a_null_client),
    /* assignment invalidation */
    cmocka_unit_test_setup_teardown(
        a_rejected_assignment_invalidates_the_saved_one, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        a_mismatched_assignment_invalidates_the_saved_one, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        a_saved_hub_identity_refusal_invalidates_it, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        a_saved_hub_identity_refusal_in_retry_hub_mode_invalidates_nothing,
        setup_saved_hub,
        teardown),
    cmocka_unit_test_setup_teardown(
        an_unreachable_saved_hub_is_invalidated_at_the_threshold, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        a_requested_reprovision_invalidates_nothing, setup_saved_hub, teardown),
    cmocka_unit_test(a_first_registration_invalidates_nothing),
    cmocka_unit_test_setup_teardown(
        an_adopted_assignment_can_be_invalidated_again, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_the_invalidated_callback_are_refused, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        a_null_invalidated_callback_unregisters, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        an_invalidation_from_a_tick_observer_is_delivered_in_the_same_do_work,
        setup_saved_hub,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_registration_start_does_not_fall_back_to_an_invalidated_hub,
        setup_saved_hub,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_requested_registration_start_falls_back_to_the_saved_hub,
        setup_saved_hub,
        teardown),
    cmocka_unit_test_setup_teardown(
        reopening_during_registration_does_not_reuse_an_invalidated_hub, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        reopening_during_a_requested_registration_reuses_the_saved_hub, setup_saved_hub, teardown),
    cmocka_unit_test(set_dps_assignment_invalidated_callback_rejects_a_null_client),
    /* endpoint + version selection */
    cmocka_unit_test_setup_teardown(
        dps_connects_to_the_global_endpoint_by_default, setup, teardown),
    cmocka_unit_test(dps_honors_the_configured_timings),
    cmocka_unit_test(dps_defaults_the_timings_when_unset),
    cmocka_unit_test(dps_carries_the_proxy_and_transport),
    cmocka_unit_test(dps_connects_with_a_clean_session_and_no_will),
    cmocka_unit_test(dps_honors_a_custom_global_endpoint),
    cmocka_unit_test(dps_uses_v3_1_1_even_when_the_hub_is_mqtt_v5),
    cmocka_unit_test(dps_without_v3_1_1_clients_is_not_supported),
    /* register handshake */
    cmocka_unit_test_setup_teardown(
        dps_subscribes_the_registration_response_topic, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_publishes_register_only_after_the_suback, setup, teardown),
    /* polling */
    cmocka_unit_test_setup_teardown(
        dps_polls_operation_status_after_an_assigning_response, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_honors_the_retry_after_delay, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_logs_each_assigning_response, setup, teardown),
    /* response timeout */
    cmocka_unit_test_setup_teardown(
        dps_response_timeout_defaults_and_resolves_zero, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_resends_an_unanswered_registration, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_resends_an_unanswered_status_query, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_response_before_the_timeout_cancels_the_resend, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_ends_the_session_when_the_resent_request_is_unanswered, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        dps_handles_an_answer_queued_before_the_last_deadline, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        dps_ends_the_session_at_once_when_the_resend_fails, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        dps_ignores_a_response_after_the_outcome_is_decided, setup, teardown),
    /* assignment handoff */
    cmocka_unit_test_setup_teardown(dps_assignment_connects_to_the_assigned_hub, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_assignment_uses_the_assigned_device_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_session_reaches_connected_after_assignment, setup, teardown),
    /* failure paths */
    cmocka_unit_test_setup_teardown(dps_failed_status_faults_with_a_dps_error, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_disabled_status_faults_with_a_dps_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_failed_status_retries_under_the_policy, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        dps_failed_status_retries_against_dps, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        dps_failed_status_still_honors_max_attempts, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_dps_retry_stays_on_dps_when_no_hub_is_known, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_service_retry_after_outranks_the_policy_backoff, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_failing_feature_held_session_lets_the_waiting_hub_reconnect,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_user_session_is_not_reopened_immediately, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_user_session_reopens_once_the_backoff_expires, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(a_user_session_retry_is_logged, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        repeated_user_session_failures_climb_the_ladder, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_user_session_failure_does_not_spend_the_registration_budget,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        retries_disabled_refuses_rather_than_pacing_at_zero, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_spent_user_session_budget_settles, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        close_clears_a_settled_user_session_refusal, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        the_release_clears_the_user_session_ladder, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_user_session_coming_up_resets_the_ladder, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_synchronous_start_failure_is_paced_too, setup_with_reconnect, teardown),
    /* one provisioning session, refcounted */
    cmocka_unit_test_setup_teardown(
        a_held_session_survives_registration_and_the_hub_waits_for_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_bootstrap_hold_defers_the_hub_until_released, setup, teardown),
    cmocka_unit_test_setup_teardown(a_feature_session_ends_the_hub_session_first, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_end_for_a_feature_client_does_not_count_toward_reprovisioning,
        setup_with_reprovision_threshold,
        teardown),
    cmocka_unit_test_setup_teardown(
        close_while_the_hub_ends_for_a_feature_session_settles_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        deinit_while_the_hub_waits_ends_the_held_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_end_for_a_provisioning_session_waits_for_its_deliveries, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_end_for_a_provisioning_session_settles_for_at_most_its_bound, setup, teardown),
    cmocka_unit_test_setup_teardown(
        close_during_the_settle_for_a_provisioning_session_settles_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_link_lost_during_the_settle_for_a_provisioning_session_ends_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_release_during_the_settle_keeps_the_hub_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_earlier_session_token_does_not_end_an_x509_settle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_release_from_the_unsettled_query_keeps_the_hub_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        deinit_during_the_settle_for_a_provisioning_session, setup, teardown),
    cmocka_unit_test_setup_teardown(an_unheld_session_is_dropped_at_registration, setup, teardown),
    cmocka_unit_test_setup_teardown(
        releasing_the_last_ref_closes_the_session_from_the_pump, setup, teardown),
    cmocka_unit_test_setup_teardown(a_kept_session_is_still_pumped, setup, teardown),
    cmocka_unit_test_setup_teardown(close_ends_a_session_held_by_a_feature_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        close_from_a_faulted_registration_still_ends_the_held_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_registration_adopts_the_session_its_users_hold, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_adopted_session_waits_past_its_readiness_bound, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_pending_retry_refuses_a_new_session, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_without_the_registration_ref_does_not_register, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_connack_failure_faults, setup, teardown),
    cmocka_unit_test(the_error_message_is_stable_while_an_event_is_dispatched),
    cmocka_unit_test_setup_teardown(dps_suback_failure_faults, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_suback_failure_after_a_server_disconnect_is_ignored, setup, teardown),
    cmocka_unit_test_setup_teardown(dps_disconnect_midflow_faults, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_malformed_response_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_reprovisioning_is_a_dps_verdict_not_a_protocol_error,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_malformed_failed_body_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_truncated_failed_body_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_body_with_only_assigned_hub_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_body_with_a_non_string_device_id_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_body_with_trailing_content_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_assignment_without_registration_state_is_not_adopted, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_level_refusal_carries_the_service_error, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_reprovisioning_keeps_the_top_level_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_reprovisioning_prefers_the_registration_state_error, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_registration_logs_its_operation_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_empty_response_body_faults_without_a_null_deref, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_empty_response_topic_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_response_topic_without_a_status_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_response_topic_with_an_empty_status_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_response_topic_with_an_empty_retry_after_faults_with_a_protocol_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_response_topic_with_an_empty_retry_after_before_a_property_faults, setup, teardown),
    /* identity validation */
    cmocka_unit_test(dps_rejects_a_null_registration_id),
    cmocka_unit_test(dps_rejects_an_empty_registration_id),
    cmocka_unit_test(dps_rejected_identity_leaves_the_client_idle),
    /* re-provisioning after an identity rejection */
    cmocka_unit_test_setup_teardown(
        hub_identity_rejection_reprovisions_through_dps, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        hub_identity_rejection_retries_the_cached_hub, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        hub_transport_error_reconnects_without_reprovisioning, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        hub_unreachable_past_the_threshold_reprovisions,
        setup_with_reprovision_threshold,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_zero_threshold_never_reprovisions, setup_with_reprovision_threshold, teardown),
    cmocka_unit_test_setup_teardown(
        a_successful_connect_clears_the_hub_failure_count_without_an_observer,
        setup_with_reprovision_threshold,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_successful_hub_connection_resets_the_failure_count,
        setup_with_reprovision_threshold,
        teardown),
    cmocka_unit_test_setup_teardown(
        reprovisioning_connects_to_the_new_assignment, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_different_assignment_reports_an_identity_change, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_identity_change_forgets_what_the_previous_broker_session_held,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        close_open_and_deinit_from_the_assignment_callback_are_refused,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        repeated_identity_rejection_still_honors_max_attempts, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(identity_rejection_without_a_policy_faults, setup, teardown),
    cmocka_unit_test_setup_teardown(
        identity_rejection_without_a_policy_still_reprovisions_on_reopen, setup, teardown),
    /* connection profile */
    cmocka_unit_test(dps_mqtt_v5_profile_connects_the_hub_over_v5),
    cmocka_unit_test(dps_mqtt_v3_profile_connects_the_hub_over_v3_1_1),
    cmocka_unit_test(mqtt_v3_state_events_carry_profile_only_on_connected),
    cmocka_unit_test(mqtt_v5_state_events_carry_profile_only_on_connected),
    cmocka_unit_test(dps_absent_profile_defaults_to_mqtt_v3),
    cmocka_unit_test(dps_null_profile_defaults_to_mqtt_v3),
    cmocka_unit_test(dps_unknown_profile_faults_the_connection),
    cmocka_unit_test(dps_unknown_profile_is_still_reported_verbatim),
    cmocka_unit_test(dps_overlong_profile_is_flagged_as_truncated),
    cmocka_unit_test(get_hub_profile_before_connected_is_rejected),
    cmocka_unit_test(get_hub_profile_rejects_null_arguments),
    cmocka_unit_test(get_device_id_returns_the_assigned_device_id),
    cmocka_unit_test(get_device_id_follows_a_reprovision),
    cmocka_unit_test(get_device_id_ignores_a_rejected_assignment),
    cmocka_unit_test(get_device_id_rejects_a_null_client),
    cmocka_unit_test(init_rejects_a_connection_profile_the_sdk_cannot_speak),
    cmocka_unit_test(init_rejects_an_incomplete_crypto_backend),
    cmocka_unit_test(reassignment_to_another_generation_drops_the_old_filters),
    cmocka_unit_test(reassignment_to_another_generation_reports_the_dropped_application_filter),
    cmocka_unit_test(removal_on_mqttv5_unsubscribes_only_the_owners_filter),
    /* close() during provisioning */
    cmocka_unit_test_setup_teardown(close_during_provisioning_returns_to_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        close_during_provisioning_drops_the_pending_outcome, setup, teardown),
    cmocka_unit_test(an_unsupported_profile_does_not_adopt_the_assigned_hub),
    /* a rejected or unusable assignment must not leave a reusable cached one */
    cmocka_unit_test_setup_teardown(
        a_rejected_reprovision_does_not_reuse_the_cached_hub, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_half_usable_assignment_is_not_partially_adopted, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_reprovision_demand_survives_close_and_open, setup_with_reconnect, teardown),
    /* scoped state: the two lifecycles are independent */
    cmocka_unit_test_setup_teardown(
        a_synchronous_dps_connect_failure_settles_the_scope, setup, teardown),
    cmocka_unit_test_setup_teardown(a_dps_run_reports_both_lifecycles_in_order, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_hub_connecting_is_not_swallowed_by_the_dps_one, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_repeated_state_in_one_scope_is_still_suppressed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_registration_failure_is_reported_on_the_dps_scope_only, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_scoped_getter_reports_each_lifecycle_separately, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_diverted_retry_consumes_its_pending_token, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(close_settles_both_lifecycles, setup_with_reconnect, teardown),
    /* the two retry ladders are independent */
    cmocka_unit_test_setup_teardown(
        the_dps_ladder_does_not_inherit_the_hub_backoff,
        setup_with_exponential_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        the_hub_ladder_cannot_spend_the_dps_budget, setup_with_exponential_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_successful_registration_clears_both_ladders, setup_with_exponential_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_settles_at_dps_connected_with_no_hub, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        dps_provision_only_uses_the_current_api_version, setup, teardown),
    cmocka_unit_test_setup_teardown(
        dps_oversized_username_fails_before_creating_a_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_session_is_not_collected_with_no_feature_client,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_reopens_a_dropped_session, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        close_ends_the_provision_only_demand, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_reopens_after_close, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_rejects_a_second_open, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_with_a_host_is_rejected, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_with_a_csr_request_is_rejected, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_ordinary_dps_run_announces_dps_connected_before_registering,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        dps_connected_never_carries_a_profile_even_after_a_previous_assignment,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        provision_only_rejects_a_second_open_while_backing_off, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_dps_failure_carries_the_service_error_code_and_message, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        the_dps_error_message_survives_its_source_buffer, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_server_disconnect_reason_reaches_the_app_with_retries_disabled,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_normal_server_disconnect_is_not_a_requested_disconnect, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_disconnect_carries_the_adapter_code, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_connack_carries_the_wire_code_as_mqtt, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_connack_reason_string_reaches_the_app_as_the_message,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_server_disconnect_reason_string_reaches_the_app_as_the_message,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_long_reason_string_is_truncated_to_the_message_bound, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_puback_is_not_reported_as_a_later_disconnect_cause,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_unsuback_does_not_replace_the_disconnect_detail, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_transport_failure_carries_the_adapter_code, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_successful_suback_does_not_stage_its_granted_qos, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_dps_verdict_does_not_attach_to_a_hub_event, setup_with_reconnect, teardown),
    cmocka_unit_test(every_failed_registration_setup_is_reported_with_its_step),
    cmocka_unit_test_setup_teardown(
        a_registration_retry_on_a_held_session_is_reported_each_time,
        setup_with_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_registration_failing_at_the_suback_keeps_its_detail, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_hub_setup_failure_after_assignment_is_retried, setup_with_reconnect, teardown),
    cmocka_unit_test(a_failed_registration_retry_falls_back_with_the_cached_hub_protocol),
    cmocka_unit_test_setup_teardown(
        a_refused_provisioning_subscribe_reports_the_step, setup, teardown),
    cmocka_unit_test_setup_teardown(a_refused_status_query_reports_the_step, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_feature_session_started_after_close_does_not_register, setup, teardown),
    cmocka_unit_test_setup_teardown(
        open_during_a_pending_registration_retry_is_rejected, setup_with_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_feature_session_ensured_from_close_idle_survives_the_close, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_hub_fallback_settles_the_spent_dps_retry, setup_with_reconnect, teardown),
    /* saved hub first, DPS fallback */
    cmocka_unit_test_setup_teardown(
        a_saved_hub_is_connected_without_dps, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        a_saved_hub_identity_refusal_falls_back_to_dps, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        a_saved_hub_identity_refusal_retries_it_in_retry_hub_mode, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        an_unreachable_saved_hub_falls_back_to_dps, setup_saved_hub, teardown),
    cmocka_unit_test_setup_teardown(
        request_reprovision_skips_the_saved_hub, setup_saved_hub, teardown),
    cmocka_unit_test(a_saved_hub_profile_is_declared),
    cmocka_unit_test(a_saved_hub_without_a_device_id_is_refused),
    cmocka_unit_test(an_empty_saved_hub_hostname_is_refused),
    cmocka_unit_test(a_saved_hub_uses_the_stored_operational_certificate),
    cmocka_unit_test(a_failed_enrollment_keeps_the_saved_profile),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
