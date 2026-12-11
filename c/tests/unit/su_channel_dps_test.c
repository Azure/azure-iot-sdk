// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* Device-update channel over the provisioning session, at the MQTT level.
 *
 * su_protocol_test.c pins the wire format as pure functions. This suite pins
 * the part that can only go wrong once a real connection client is underneath:
 * what actually reaches the broker, how a response is correlated back, and the
 * paths that can fault provisioning or silently lose a report --
 *
 *   - the publish and its topic/request id, and the one-at-a-time pending slot
 *   - the observer running BEFORE the provisioning parser, and a response for
 *     the channel never reaching that parser
 *   - a late or unmatched request id being consumed rather than handed on
 *   - the session going away with a request outstanding
 *   - an error response producing a verdict the engine can act on
 */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_log.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"

#include "internal/connection_client_internal.h"

#include "su_channel_internal.h"

#include "support/connection_test_harness.h"
#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"
#include "support/su_error_cases.h"

/* A registration response the provisioning parser accepts, used to prove the
 * channel's observer does not disturb the provisioning flow. */
static const char k_assigned_body[]
    = "{\"operationId\":\"op-1\",\"status\":\"assigned\","
      "\"registrationState\":{\"registrationId\":\"ut-device\","
      "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"assigned-device\"}}";

typedef struct
{
  const su_error_case* error_case;
  az_iot_connection_client client;
  az_iot_test_state_log log;

  az_iot_su_channel_dps channel_state;
  az_iot_su_channel channel;
  /* 2048 bytes: storage-sized device properties, fully escaped, overflow it. */
  uint8_t body[2048];
  char device_properties_strings[AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE];

  /* What the engine would have been told. */
  size_t update_count;
  char last_update[512];

  size_t result_count;
  az_iot_su_operation last_op;
  az_iot_result last_result;
  az_iot_su_error_action last_action;

  /* What the channel forwarded about a refused operation. */
  bool had_service_error;
  int32_t last_error_code;
  char last_error_text[256];
  char last_tracking_id[64];
  uint32_t last_retry_after_ms;
  bool service_error_strings_were_non_null;
} fixture;

static void on_update(const uint8_t* payload, size_t payload_len, void* engine_ctx)
{
  fixture* fx = (fixture*)engine_ctx;
  fx->update_count++;
  size_t n = payload_len < sizeof(fx->last_update) - 1 ? payload_len : sizeof(fx->last_update) - 1;
  memcpy(fx->last_update, payload, n);
  fx->last_update[n] = '\0';
}

static void on_result(
    az_iot_su_operation operation,
    az_iot_result result,
    az_iot_su_error_action action,
    const az_iot_su_service_error* service_error,
    void* engine_ctx)
{
  fixture* fx = (fixture*)engine_ctx;
  fx->last_error_code = 0;
  fx->last_error_text[0] = '\0';
  fx->last_tracking_id[0] = '\0';
  fx->last_retry_after_ms = 0;
  fx->had_service_error = (service_error != NULL);
  fx->service_error_strings_were_non_null
      = (service_error != NULL && service_error->message != NULL
         && service_error->tracking_id != NULL);
  if (service_error != NULL)
  {
    fx->last_error_code = service_error->code;
    fx->last_retry_after_ms = service_error->retry_after_ms;
    snprintf(fx->last_error_text, sizeof(fx->last_error_text), "%s", service_error->message);
    snprintf(fx->last_tracking_id, sizeof(fx->last_tracking_id), "%s", service_error->tracking_id);
  }
  fx->result_count++;
  fx->last_op = operation;
  fx->last_result = result;
  fx->last_action = action;
}

/* The channel never hashes or verifies, but the client it is built for needs a
 * complete backend to initialize. */
static az_iot_result stub_sha256_init(const az_iot_crypto* self, az_iot_sha256_ctx* ctx)
{
  (void)self;
  (void)ctx;
  return AZ_IOT_OK;
}

static az_iot_result stub_sha256_update(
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

static az_iot_result stub_sha256_final(
    const az_iot_crypto* self,
    az_iot_sha256_ctx* ctx,
    uint8_t out[AZ_IOT_SHA256_SIZE])
{
  (void)self;
  (void)ctx;
  if (out != NULL)
  {
    memset(out, 0, AZ_IOT_SHA256_SIZE);
  }
  return AZ_IOT_OK;
}

static az_iot_result stub_verify_rs256(
    const az_iot_crypto* self,
    const uint8_t* modulus,
    size_t modulus_len,
    const uint8_t* exponent,
    size_t exponent_len,
    const uint8_t* data,
    size_t data_len,
    const uint8_t* signature,
    size_t signature_len)
{
  (void)self;
  (void)modulus;
  (void)modulus_len;
  (void)exponent;
  (void)exponent_len;
  (void)data;
  (void)data_len;
  (void)signature;
  (void)signature_len;
  return AZ_IOT_ERR_AUTH;
}

static const az_iot_crypto k_stub_crypto = {
  .version = AZ_IOT_CRYPTO_VERSION,
  .sha256_init = stub_sha256_init,
  .sha256_update = stub_sha256_update,
  .sha256_final = stub_sha256_final,
  .verify_rs256 = stub_verify_rs256,
};

/**
 * @brief The fixture, its MQTT clients built by @p mqtt_adapter in a workspace
 * az_iot_test_connection_client_init() lends.
 */
static int setup_with_adapter(void** state, const az_iot_mqtt_adapter* mqtt_adapter)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = NULL; /* DPS mode */
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  /* Short so the advisory-expiry case is testable without a long wait. */
  opts.dps_hold_timeout_ms = 50;
  opts.crypto = &k_stub_crypto;
  opts.mqtt_adapter = mqtt_adapter;
  assert_int_equal(az_iot_test_connection_client_init(&fx->client, &opts), AZ_IOT_OK);

  assert_int_equal(
      az_iot_connection_client_add_state_observer(&fx->client, az_iot_test_on_state, &fx->log),
      AZ_IOT_OK);

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";
  assert_int_equal(
      az_iot_su_channel_dps_init(
          &fx->channel_state,
          &fx->client,
          &device_properties,
          fx->body,
          sizeof(fx->body),
          fx->device_properties_strings,
          sizeof(fx->device_properties_strings),
          &fx->channel),
      AZ_IOT_OK);

  *state = fx;
  return 0;
}

/** @brief The fixture over the MQTT 3.1.1 mock adapter: the provisioning and assigned hub
 * sessions. */
static int setup(void** state)
{
  return setup_with_adapter(
      state, az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1));
}

/** @brief The fixture over a mock adapter that builds only MQTT 5 clients, so no provisioning
 * session can be created. */
static int setup_without_mqtt_3_1_1(void** state)
{
  return setup_with_adapter(state, az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5));
}

static int teardown(void** state)
{
  fixture* fx = (fixture*)*state;
  if (fx)
  {
    fx->channel.vtable->close(fx->channel.ctx);
    az_iot_test_connection_client_deinit(&fx->client);
    free(fx);
  }
  return 0;
}

/* Drive an ALREADY-CREATED session (one dps_session_ensure() started) up to
 * usable. Distinct from open_to_registering(), which calls
 * az_iot_connection_client_open() and so cannot be used when a session object
 * already exists. */
static az_iot_mock_mqtt_client* drive_existing_session(fixture* fx)
{
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  return m;
}

/* CONNACK -> SUBACK, which is what makes the provisioning session usable. */
static az_iot_mock_mqtt_client* open_to_registering(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(&fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  return m;
}

/* Bind the channel BEFORE the session comes up, which is the supported order:
 * binding takes the hold, so the session stops for the check instead of
 * registering straight through. Binding afterwards cannot take a hold and the
 * channel then defers its operations to the next session, so a helper that
 * bound late would not be able to publish at all. */
static az_iot_mock_mqtt_client* open_and_bind(fixture* fx)
{
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  return open_to_registering(fx);
}

static bool inject_raw(az_iot_mock_mqtt_client* m, const char* topic, const char* body)
{
  return az_iot_mock_mqtt_client_inject_message(
      m, topic, (const uint8_t*)body, strlen(body), AZ_IOT_MQTT_QOS_1);
}

/* Inject and pump: an injected message is only dispatched on the next tick. */
static bool inject(fixture* fx, az_iot_mock_mqtt_client* m, const char* topic, const char* body)
{
  bool ok = inject_raw(m, topic, body);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  return ok;
}

/* The request id the channel just used, read off the PUBLISH it issued. */
static void last_rid(az_iot_mock_mqtt_client* m, char* out, size_t out_size)
{
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  const char* p = strstr(pub->topic, "$rid=");
  assert_non_null(p);
  p += 5;
  size_t n = strlen(p);
  assert_true(n < out_size);
  memcpy(out, p, n + 1);
}

/* ------------------------------------------------------------------------- */

/* The fetch goes out on the provisioning topic, carrying a request id. */
static void request_update_publishes_on_the_dps_topic(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);

  const char expected_rid[sizeof(fx->channel_state.pending_rid)] = "su1";
  assert_memory_equal(fx->channel_state.pending_rid, expected_rid, sizeof(expected_rid));

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "$dps/registrations/POST/"));
  assert_non_null(strstr(pub->topic, "deviceupdate"));
  assert_non_null(strstr(pub->topic, "$rid=su"));
  /* The compatibility properties are what the service matches on. */
  assert_non_null(strstr((const char*)pub->payload, "Contoso"));
}

/* One operation at a time: the slot is held until the response arrives. */
static void a_second_request_is_refused_while_one_is_outstanding(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_BUSY);

  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));

  /* The slot is free again -- the answer retired it, so this is no longer BUSY.
   * It is refused for the other reason: that response also ended the exchange
   * and released the hold, so registration is about to go out and this session
   * can no longer carry a reply. */
  assert_false(fx->channel_state.request_pending);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
}

/* A response addressed to the channel must not reach the provisioning parser,
 * which would read it as a malformed registration response and fault the whole
 * attempt. */
static void a_channel_response_does_not_disturb_provisioning(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));

  /* Provisioning is still live: the registration response is still accepted. */
  assert_true(inject(fx, m, "$dps/registrations/res/200/?$rid=1", k_assigned_body));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

/* A reply we are no longer waiting for is consumed and dropped, not delivered
 * and not handed to the provisioning parser. */
static void a_late_response_is_consumed_and_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);

  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));
  size_t results_after_first = fx->result_count;

  /* The same reply again: already retired, so it yields nothing. */
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));
  assert_int_equal(fx->result_count, results_after_first);
  assert_int_equal(fx->update_count, 0);

  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
}

/* An update document reaches the engine, and the operation is reported OK. */
static void an_available_update_is_delivered_to_the_engine(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);

  assert_true(inject(fx, m, topic, "{\"updateMetadata\":{\"manifestVersion\":\"5\"}}"));

  assert_int_equal(fx->update_count, 1);
  assert_int_equal(fx->result_count, 1);
  assert_int_equal(fx->last_result, AZ_IOT_OK);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_NONE);
}

/* An error response produces a verdict, so the engine can retry rather than
 * treating a rejected operation as delivered. */
static void an_error_response_reports_an_action(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/500/?$rid=%s", rid);

  assert_true(inject(fx, m, topic, "{\"errorCode\":500000,\"message\":\"server error\"}"));

  assert_int_equal(fx->result_count, 1);
  assert_int_not_equal(fx->last_result, AZ_IOT_OK);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_int_equal(fx->update_count, 0);

  /* The slot was released, so the retry can actually be issued. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
}

/* A report is published and, once accepted, reported as delivered. */
static void a_report_is_published_and_acknowledged(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  az_iot_su_report report = { 0 };
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);

  const char expected_rid[sizeof(fx->channel_state.pending_rid)] = "su1";
  assert_memory_equal(fx->channel_state.pending_rid, expected_rid, sizeof(expected_rid));

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "deviceupdatestatus"));

  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, ""));

  assert_int_equal(fx->result_count, 1);
  assert_int_equal(fx->last_op, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_int_equal(fx->last_result, AZ_IOT_OK);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_NONE);
  assert_false(fx->channel_state.request_pending);
}

/* Registration no longer costs the channel its request.
 *
 * The provisioning session used to be destroyed the moment registration
 * finished, so a check still in flight was lost and had to be retried on a
 * session that then had to be built from scratch. The channel holds an interest
 * in the session, so the refcount keeps it across registration and the reply
 * still has somewhere to arrive.
 *
 * (The "lost request is released with a retry verdict" rule still holds and is
 * covered by a_request_lost_to_teardown_is_reported_on_the_next_tick, which
 * kills the session outright rather than assuming registration does it.) */
static void registration_does_not_cost_the_channel_its_request(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  /* Captured now: the registration publish below is the last one on the wire
   * afterwards, so asking for the last rid later would return the
   * registration's, not this request's. */
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_BUSY);

  /* The check is never answered, so the hold expires and the device registers
   * with the request still outstanding. Provisioning then completes. */
  az_iot_test_wait_ms(60); /* opts.dps_hold_timeout_ms is 50 */
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(inject(fx, m, "$dps/registrations/res/200/?$rid=1", k_assigned_body));
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  /* The session is still up, because the channel still holds it. */
  assert_non_null(fx->client.dps_mqtt);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));

  /* So the request was never lost: still outstanding, and no failure reported
   * to the engine. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_BUSY);
  assert_int_equal(fx->result_count, 0);

  /* And the answer still arrives on it. */
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));
  assert_int_equal(fx->result_count, 1);
  assert_int_equal(fx->last_result, AZ_IOT_OK);
}

/* Asserts the published body's top-level installedUpdateId is exactly
 * {provider, name, version}, compared unescaped; absent when provider is NULL. */
static void assert_installed_id_on_wire(
    const az_iot_mock_call* pub,
    const char* provider,
    const char* name,
    const char* version)
{
  const char* names[] = { "provider", "name", "version" };
  const char* values[] = { provider, name, version };
  az_json_reader reader;
  assert_int_equal(
      az_json_reader_init(
          &reader, az_span_create((uint8_t*)pub->payload, (int32_t)pub->payload_len), NULL),
      AZ_OK);
  size_t found = 0;
  int depth = 0;
  while (az_result_succeeded(az_json_reader_next_token(&reader)))
  {
    if (reader.token.kind == AZ_JSON_TOKEN_BEGIN_OBJECT
        || reader.token.kind == AZ_JSON_TOKEN_BEGIN_ARRAY)
    {
      depth++;
    }
    else if (
        reader.token.kind == AZ_JSON_TOKEN_END_OBJECT
        || reader.token.kind == AZ_JSON_TOKEN_END_ARRAY)
    {
      depth--;
    }
    else if (
        depth == 1 && reader.token.kind == AZ_JSON_TOKEN_PROPERTY_NAME
        && az_json_token_is_text_equal(&reader.token, AZ_SPAN_FROM_STR("installedUpdateId")))
    {
      found++;
      assert_int_equal(az_json_reader_next_token(&reader), AZ_OK);
      assert_int_equal(reader.token.kind, AZ_JSON_TOKEN_BEGIN_OBJECT);
      for (size_t i = 0; i < 3; ++i)
      {
        assert_int_equal(az_json_reader_next_token(&reader), AZ_OK);
        assert_int_equal(reader.token.kind, AZ_JSON_TOKEN_PROPERTY_NAME);
        assert_true(
            az_json_token_is_text_equal(&reader.token, az_span_create_from_str((char*)names[i])));
        assert_int_equal(az_json_reader_next_token(&reader), AZ_OK);
        assert_int_equal(reader.token.kind, AZ_JSON_TOKEN_STRING);
        assert_true(
            az_json_token_is_text_equal(&reader.token, az_span_create_from_str((char*)values[i])));
      }
      assert_int_equal(az_json_reader_next_token(&reader), AZ_OK);
      assert_int_equal(reader.token.kind, AZ_JSON_TOKEN_END_OBJECT);
    }
  }
  assert_int_equal(depth, 0);
  assert_int_equal(found, provider != NULL ? 1 : 0);
}

/* Refreshing device properties must reach the channel: otherwise every later
 * fetch still carries the identity captured at startup. */
static void updated_device_properties_change_what_is_sent(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_non_null(fx->channel.vtable->set_device_properties);

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Fabrikam";
  device_properties.model = "Gizmo";
  device_properties.installed_update_id.provider = "Fabrikam";
  device_properties.installed_update_id.name = "Gizmo";
  device_properties.installed_update_id.version = "2.0";
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &device_properties), AZ_IOT_OK);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr((const char*)pub->payload, "Fabrikam"));
  assert_non_null(strstr((const char*)pub->payload, "Gizmo"));
  assert_installed_id_on_wire(pub, "Fabrikam", "Gizmo", "2.0");
  /* The startup identity is gone, not merely appended to. */
  assert_null(strstr((const char*)pub->payload, "Contoso"));
}

/* The route reaches the wire: onboarding picks its own topic, and still sends
 * the installed update id the device holds -- an unprovisioned device may
 * already have one, and the service uses it to withhold an offer for it. */
static void the_onboarding_route_selects_its_topic_and_sends_the_installed_id(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "iotdps-get-onboarding-deviceupdate"));
  assert_installed_id_on_wire(pub, "Contoso", "Foobar", "1.0");
}

/* The regular route is a different topic, and it DOES carry installedUpdateId --
 * that is how the service knows what to offer next. */
static void the_regular_route_selects_its_topic_and_sends_the_installed_id(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "iotdps-get-deviceupdate"));
  assert_null(strstr(pub->topic, "onboarding"));
  assert_installed_id_on_wire(pub, "Contoso", "Foobar", "1.0");
}

/* Nothing installed: the key is absent on either route, never null or empty. */
static void assert_route_omits_the_installed_id_when_nothing_is_installed(
    fixture* fx,
    az_iot_su_operation operation)
{
  az_iot_su_device_properties device_properties = { .manufacturer = "Contoso", .model = "Foobar" };
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &device_properties), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(fx->channel.vtable->request_update(fx->channel.ctx, operation), AZ_IOT_OK);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_installed_id_on_wire(pub, NULL, NULL, NULL);
  assert_null(strstr((const char*)pub->payload, "installedUpdateId"));
  assert_null(strstr((const char*)pub->payload, "null"));
}

static void the_onboarding_route_omits_the_installed_id_when_nothing_is_installed(void** state)
{
  assert_route_omits_the_installed_id_when_nothing_is_installed(
      (fixture*)*state, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
}

static void the_regular_route_omits_the_installed_id_when_nothing_is_installed(void** state)
{
  assert_route_omits_the_installed_id_when_nothing_is_installed(
      (fixture*)*state, AZ_IOT_SU_OP_GET_UPDATE);
}

/* Report status is not a fetch route; the fetch entry point must not accept it. */
static void a_request_for_a_non_fetch_operation_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_REPORT_STATUS),
      AZ_IOT_ERR_INVALID_ARG);
}

/* MQTT carries no headers, so a throttled or failing service puts the delay on
 * the response topic. Honouring it is the whole point: without this the device
 * retries on its own schedule and ignores what it was asked for. */
static void a_retry_after_on_the_topic_defers_the_next_request(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/500/?$rid=%s&retry-after=30", rid);

  /* Throttling is the realistic pairing for a delay, and it is retryable, so
   * the pre-registration hold survives the answer and the refusal below can
   * only be the delay. */
  assert_true(inject(fx, m, topic, "{\"errorCode\":429000,\"message\":\"THROTTLED\"}"));
  assert_int_equal(fx->result_count, 1);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY_AFTER);
  /* Forwarded to the engine, in milliseconds. The engine bounds the operation
   * against the CALLER's deadline, so it has to be told how long the service
   * asked for -- a delay that cannot fit ends the request at once, and the
   * value reaches the application on the abandonment event. */
  assert_true(fx->had_service_error);
  assert_int_equal(fx->last_retry_after_ms, 30000u);

  /* The slot is free -- the answer retired it -- so BUSY here is the delay
   * talking, not the one-operation-at-a-time rule. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_BUSY);
  /* A report is deferred too: the delay is the service asking for quiet, not
   * for one particular operation to stop. */
  az_iot_su_report report = { 0 };
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_BUSY);

  /* Once it elapses the channel publishes again, and does not stay wedged. */
  az_iot_su_channel_dps* c = (az_iot_su_channel_dps*)fx->channel.ctx;
  c->retry_after_deadline_ms = az_iot_time_mono_ms();
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  assert_int_equal(c->retry_after_deadline_ms, 0);
}

/* During a delay a request must NOT ask for a provisioning session: it would be
 * opened only to have the publish refused, over and over for the whole
 * backoff. */
static void a_request_during_a_delay_does_not_ask_for_a_session(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  /* Provisioned, with no session up -- the state in which a request would
   * otherwise open one. */
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));

  fx->channel_state.retry_after_deadline_ms = az_iot_time_mono_ms() + 60000u;

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_BUSY);
  assert_int_equal(fx->channel_state.session_demand, 0);

  /* So the tick opens nothing. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_null(fx->client.dps_mqtt);

  /* Once it expires the demand is recorded again and the session is opened,
   * so the delay defers the request rather than dropping it. */
  fx->channel_state.retry_after_deadline_ms = az_iot_time_mono_ms();
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(fx->channel_state.session_demand, 0);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_non_null(fx->client.dps_mqtt);
}

/* The tick's own delay gate, which is a SEPARATE branch from the one
 * request_update() applies.
 *
 * Demand already recorded (session_demand), no session up, and a delay running:
 * do_work() must not open one. a_request_during_a_delay_does_not_ask_for_a_session
 * cannot pin this -- there the delay stops the demand ever being recorded, so
 * had_work is false and the branch is never reached.
 *
 * Without this the service's quiet period would be honoured for the PUBLISH and
 * ignored for the TLS handshake and CONNECT underneath it, which is the more
 * expensive half. */
static void a_delay_stops_the_tick_reopening_the_session(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));

  /* Stale demand: recorded before the delay began, which is the real sequence
   * -- a request goes out, the service answers with retry-after, and the
   * demand from that request is still standing. */
  fx->channel_state.session_demand = (uint8_t)(1u << AZ_IOT_SU_OP_GET_UPDATE);
  fx->channel_state.retry_after_deadline_ms = az_iot_time_mono_ms() + 60000u;

  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_null(fx->client.dps_mqtt);
  /* The demand survives the refusal -- deferred, not dropped. */
  assert_int_not_equal(fx->channel_state.session_demand, 0);

  /* Repeated ticks inside the window change nothing. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_null(fx->client.dps_mqtt);

  /* On expiry the same tick opens one. */
  fx->channel_state.retry_after_deadline_ms = az_iot_time_mono_ms();
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_non_null(fx->client.dps_mqtt);
}

/* A failure WITHOUT the parameter must not invent a delay, or every ordinary
 * error would silently stall the next request. */
static void a_failure_without_a_retry_after_defers_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->last_retry_after_ms = 0xFFFFFFFFu;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/500/?$rid=%s", rid);

  assert_true(inject(fx, m, topic, "{\"errorCode\":500000,\"message\":\"server error\"}"));
  /* And nothing is invented for the engine either: 0 means "the service named
   * no delay", which is what lets the engine tell it apart from one it must
   * measure against the caller's deadline. */
  assert_int_equal(fx->last_retry_after_ms, 0u);

  az_iot_su_channel_dps* c = (az_iot_su_channel_dps*)fx->channel.ctx;
  assert_int_equal(c->retry_after_deadline_ms, 0);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
}

/* Publish one operation and answer it on `status` with `body`, using the
 * request's own $rid. `query` is appended after the $rid (e.g. "&retry-after=2"). */
static void answer_operation(
    fixture* fx,
    az_iot_su_operation operation,
    int status,
    const char* query,
    const char* body)
{
  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  if (operation == AZ_IOT_SU_OP_REPORT_STATUS)
  {
    az_iot_su_report report = { 0 };
    report.workflow_id = "wf-1";
    report.extended_result_codes = "00000000";
    assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  }
  else
  {
    assert_int_equal(fx->channel.vtable->request_update(fx->channel.ctx, operation), AZ_IOT_OK);
  }
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  int n
      = snprintf(topic, sizeof(topic), "$dps/registrations/res/%d/?$rid=%s%s", status, rid, query);
  assert_true(n > 0 && (size_t)n < sizeof(topic));
  assert_true(inject(fx, m, topic, body));
  assert_int_equal(fx->result_count, 1);
  assert_int_equal(fx->last_op, operation);
  assert_int_equal(fx->last_result, AZ_IOT_ERR_DPS);
}

/* A bodyless 429 is throttling: the transport status classifies it when the
 * body carries no code, and the topic delay is honoured. The missing service
 * code stays 0 rather than being synthesized. */
static void a_bodyless_429_fetch_is_throttled_not_fatal(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 429, "&retry-after=2", "");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY_AFTER);
  assert_int_equal(fx->last_retry_after_ms, 2000u);
  assert_int_equal(fx->last_error_code, 0);
  assert_string_equal(fx->last_error_text, "");
  assert_true(fx->channel_state.retry_after_deadline_ms != 0);
  /* Retryable: the pre-registration hold is kept. */
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));
}

static void a_bodyless_429_report_is_throttled_not_fatal(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(fx, AZ_IOT_SU_OP_REPORT_STATUS, 429, "&retry-after=2", "");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY_AFTER);
  assert_int_equal(fx->last_retry_after_ms, 2000u);
  assert_int_equal(fx->last_error_code, 0);
}

static void a_bodyless_503_fetch_is_retryable_not_fatal(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 503, "", "");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_int_equal(fx->last_retry_after_ms, 0u);
  assert_int_equal(fx->last_error_code, 0);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));
}

static void a_bodyless_503_report_is_retryable_not_fatal(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(fx, AZ_IOT_SU_OP_REPORT_STATUS, 503, "", "");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_int_equal(fx->last_error_code, 0);
}

/* A body with no recognizable error signal (e.g. a gateway HTML page) is the
 * same as no body: the status decides. */
static void an_unparseable_503_body_falls_back_to_the_status(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 503, "", "<html>busy</html>");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_int_equal(fx->last_error_code, 0);
}

/* A truncated body is rejected whole: a code read before the cut must not
 * override the status, nor drop the ETags. */
static void a_truncated_503_body_falls_back_to_the_status(void** state)
{
  fixture* fx = (fixture*)*state;
  memcpy(fx->channel_state.agent_info_etag, "agent", sizeof("agent"));
  answer_operation(
      fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 503, "", "{\"errorCode\":400004,\"message\":\"x\"");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_int_equal(fx->last_error_code, 0);
  assert_string_equal(fx->last_error_text, "");
  assert_string_equal(fx->channel_state.agent_info_etag, "agent");
}

/* An oversized string code does not discard the body: its numeric code still
 * takes precedence over the status. */
static void an_oversized_string_code_still_classifies_by_the_body(void** state)
{
  fixture* fx = (fixture*)*state;
  char body[512];
  int n = snprintf(
      body, sizeof(body), "{\"errorCode\":400004,\"info\":{\"aduErrorCode\":\"%0300d\"}}", 0);
  assert_true(n > 0 && (size_t)n < sizeof(body));
  memcpy(fx->channel_state.agent_info_etag, "agent", sizeof("agent"));
  answer_operation(fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 503, "", body);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RESEND_AGENT_INFO);
  assert_int_equal(fx->last_error_code, 400004);
}

/* A fetch sent without ETags already carried the full agentInfo: a resend
 * verdict on it cannot be satisfied, so it is fatal rather than repeated. */
static void a_resend_verdict_on_a_full_fetch_is_fatal(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(
      fx,
      AZ_IOT_SU_OP_GET_UPDATE,
      400,
      "",
      "{\"errorCode\":400004,\"info\":{\"aduErrorCode\":\"OUTDATED_AGENT_INFO\"}}");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
  assert_int_equal(fx->last_error_code, 400004);
  assert_string_equal(fx->channel_state.agent_info_etag, "");
  assert_string_equal(fx->channel_state.service_config_etag, "");
}

/* Either cached ETag makes the fetch a partial one, which a resend corrects. */
static void a_resend_verdict_with_one_cached_etag_drops_it(void** state)
{
  fixture* fx = (fixture*)*state;
  memcpy(fx->channel_state.service_config_etag, "config", sizeof("config"));
  answer_operation(fx, AZ_IOT_SU_OP_GET_UPDATE, 400, "", "{\"errorCode\":400004}");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RESEND_AGENT_INFO);
  assert_string_equal(fx->channel_state.service_config_etag, "");
}

/* On a report the resend family is fatal and leaves the cached ETags alone. */
static void a_resend_verdict_on_a_report_is_fatal_and_keeps_the_etags(void** state)
{
  fixture* fx = (fixture*)*state;
  memcpy(fx->channel_state.agent_info_etag, "agent", sizeof("agent"));
  answer_operation(fx, AZ_IOT_SU_OP_REPORT_STATUS, 400, "", "{\"errorCode\":400004}");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
  assert_string_equal(fx->channel_state.agent_info_etag, "agent");
}

/* The status fallback must not widen every bodyless failure into a retry. */
static void a_bodyless_4xx_stays_fatal(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 401, "", "");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
  assert_int_equal(fx->last_error_code, 0);
}

/* A bodyless 409 is not assumed to be either documented 409 meaning. */
static void a_bodyless_409_report_stays_fatal(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(fx, AZ_IOT_SU_OP_REPORT_STATUS, 409, "", "");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
}

/* A typed body still takes precedence over the transport status. */
/* A string code without errorCode: a recognized one beats the status; prose
 * does not, so it cannot turn a transient status fatal. */
static void a_string_only_body_is_classified_by_code_then_status(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(
      fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 503, "", "{\"message\":\"INVALID_REQUEST\"}");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
}

static void a_prose_only_503_body_is_retryable(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(
      fx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE, 503, "", "{\"message\":\"Service is busy.\"}");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_string_equal(fx->last_error_text, "Service is busy.");
  assert_int_equal(fx->last_error_code, 0);
}

static void a_typed_body_takes_precedence_over_the_status(void** state)
{
  fixture* fx = (fixture*)*state;
  answer_operation(
      fx,
      AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE,
      503,
      "",
      "{\"errorCode\":400000,\"message\":\"INVALID_REQUEST\"}");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
  assert_int_equal(fx->last_error_code, 400000);
}

/**
 * @brief Fills five compatibility properties at the service's 32-character name and 64-character
 *   value limits with @p fill, each name starting with a distinct letter.
 */
static void fill_longest_custom_properties(
    char names[5][33],
    char values[5][65],
    az_iot_su_custom_property custom[5],
    char fill)
{
  for (int i = 0; i < 5; ++i)
  {
    memset(names[i], fill, 32);
    names[i][0] = (char)('a' + i);
    names[i][32] = '\0';
    memset(values[i], fill, 64);
    values[i][64] = '\0';
    custom[i] = (az_iot_su_custom_property){ names[i], values[i] };
  }
}

static void invalid_replacements_preserve_channel_state_and_outstanding_body(void** state)
{
  fixture* fx = (fixture*)*state;
  open_and_bind(fx);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  memcpy(fx->channel_state.agent_info_etag, "agent", sizeof("agent"));
  memcpy(fx->channel_state.service_config_etag, "config", sizeof("config"));
  az_iot_su_channel_dps before;
  memcpy(&before, &fx->channel_state, sizeof(before));
  uint8_t body_before[sizeof(fx->body)];
  memcpy(body_before, fx->body, sizeof(body_before));
  az_iot_su_custom_property six[]
      = { { "a", "1" }, { "b", "2" }, { "c", "3" }, { "d", "4" }, { "e", "5" }, { "f", "6" } };
  az_iot_su_custom_property duplicate[] = { { "manufacturer", "other" } };
  /* Valid, but over a channel copy of AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE bytes. */
  char long_names[5][33];
  char long_values[5][65];
  az_iot_su_custom_property longest[5];
  fill_longest_custom_properties(long_names, long_values, longest, 'x');
  char long_part[65];
  memset(long_part, 'p', sizeof(long_part) - 1);
  long_part[sizeof(long_part) - 1] = '\0';
  /* Valid, but over the update-check body once escaped. */
  char escaped_names[5][33];
  char escaped_values[5][65];
  az_iot_su_custom_property escaped[5];
  fill_longest_custom_properties(escaped_names, escaped_values, escaped, '\1');
  az_iot_su_device_properties cases[] = {
    { 0 },
    { .custom_properties_count = 1 },
    { .custom_properties = six, .custom_properties_count = 6 },
    { .manufacturer = "m", .custom_properties = duplicate, .custom_properties_count = 1 },
    { .custom_properties = longest,
      .custom_properties_count = 5,
      .installed_update_id = { long_part, long_part, "1.0" } },
    { .manufacturer = "m", .installed_update_id = { "p", NULL, "1.0" } },
    { .custom_properties = escaped, .custom_properties_count = 5 },
  };
  const az_iot_result expected[] = {
    AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_NOT_ENOUGH_SPACE,
    AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_NOT_ENOUGH_SPACE, AZ_IOT_ERR_INVALID_ARG,
    AZ_IOT_ERR_NOT_ENOUGH_SPACE,
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    assert_int_equal(
        fx->channel.vtable->set_device_properties(fx->channel.ctx, &cases[i]), expected[i]);
    assert_memory_equal(&fx->channel_state, &before, sizeof(before));
    assert_int_equal(fx->result_count, 0);
  }

  az_iot_su_device_properties valid = { .manufacturer = "replacement" };
  assert_int_equal(fx->channel.vtable->set_device_properties(fx->channel.ctx, &valid), AZ_IOT_OK);
  assert_true(fx->channel_state.request_pending);
  assert_memory_equal(fx->body, body_before, sizeof(body_before));
  assert_string_equal(fx->channel_state.pending_rid, before.pending_rid);
  assert_int_equal(fx->channel_state.pending_operation, before.pending_operation);
  assert_int_equal(fx->result_count, 0);
}

/** @brief Spreads @p length escaped bytes over five values of up to 64 characters. */
static void fill_escaped_values(char values[5][65], size_t length)
{
  for (size_t i = 0; i < 5; ++i)
  {
    size_t part = length > 64u * i ? length - 64u * i : 0u;
    part = part > 64u ? 64u : part;
    memset(values[i], '\1', part);
    values[i][part] = '\0';
  }
}

/* Accepted properties leave room in the update-check body for the longest installed ID: the
 * applied ID adopted after a successful update always fits. */
static void accepted_properties_leave_room_for_the_longest_installed_id(void** state)
{
  fixture* fx = (fixture*)*state;
  static char values[5][65];
  az_iot_su_custom_property custom[5] = {
    { "a", values[0] }, { "b", values[1] }, { "c", values[2] },
    { "d", values[3] }, { "e", values[4] },
  };
  az_iot_su_device_properties properties = { .custom_properties = custom,
                                             .custom_properties_count = 5,
                                             .installed_update_id = { "p", "n", "1.0" } };

  /* Grow fully escaped values until the channel refuses them. */
  size_t refused_length = 0;
  for (size_t length = 1; length <= 5u * 64u && refused_length == 0; ++length)
  {
    fill_escaped_values(values, length);
    if (fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties) != AZ_IOT_OK)
    {
      refused_length = length;
    }
  }
  assert_true(refused_length > 1);

  /* The refused set fits with its own short installed ID: room is reserved. */
  az_iot_su_agent_info agent = { 0 };
  agent.agent_sdk_version = AZ_IOT_SU_CLIENT_AGENT_VERSION;
  agent.agent_profile = 1;
  agent.compatibility_properties = custom;
  agent.compatibility_properties_count = 5;
  az_iot_su_report_update_id short_id = { "p", "n", "1.0" };
  size_t body_length = 0;
  assert_int_equal(
      az_iot_su__fetch_request_size(&agent, &short_id, NULL, NULL, sizeof(fx->body), &body_length),
      AZ_IOT_OK);

  /* The longest accepted set still takes the longest installed ID. */
  fill_escaped_values(values, refused_length - 1);
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties), AZ_IOT_OK);
  char long_part[65];
  memset(long_part, 'p', sizeof(long_part) - 1);
  long_part[sizeof(long_part) - 1] = '\0';
  char long_version[AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE - 2 * sizeof(long_part)];
  memset(long_version, '0', sizeof(long_version) - 1);
  long_version[1] = '.';
  long_version[sizeof(long_version) - 1] = '\0';
  properties.installed_update_id = (az_iot_su_update_id_info){ long_part, long_part, long_version };
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties), AZ_IOT_OK);
  assert_string_equal(fx->channel_state.installed_update_id.version, long_version);

  /* That boundary request is actually serialized and sent. */
  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_true(pub->payload_len <= sizeof(fx->body));
}

/* The channel's copy holds at most its storage; one byte more is refused, unchanged. */
static void channel_property_copy_is_bounded_by_its_storage(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_device_properties exact = { .manufacturer = "abc", .model = "de" };
  fx->channel_state.device_properties_strings_size = 7;
  assert_int_equal(fx->channel.vtable->set_device_properties(fx->channel.ctx, &exact), AZ_IOT_OK);
  assert_string_equal(fx->channel_state.compat[0].value, "abc");

  az_iot_su_channel_dps before;
  memcpy(&before, &fx->channel_state, sizeof(before));
  az_iot_su_device_properties over = { .manufacturer = "abcd", .model = "de" };
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &over),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_memory_equal(&fx->channel_state, &before, sizeof(before));
}

static void channel_keeps_all_five_custom_properties_and_owns_their_strings(void** state)
{
  fixture* fx = (fixture*)*state;
  char value[] = "revision-2";
  az_iot_su_custom_property custom[]
      = { { "a", value }, { "b", "" }, { "c", "3" }, { "d", "4" }, { "e", "5" } };
  az_iot_su_device_properties properties = { .custom_properties = custom,
                                             .custom_properties_count = 5,
                                             .installed_update_id = { "provider", "name", "1.0" } };
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties), AZ_IOT_OK);
  memset(value, 'x', sizeof(value));
  memset(custom, 0, sizeof(custom));
  assert_int_equal(fx->channel_state.compat_count, 5);
  assert_string_equal(fx->channel_state.compat[0].value, "revision-2");
  assert_string_equal(fx->channel_state.compat[1].value, "");
  assert_string_equal(fx->channel_state.compat[4].name, "e");

  /* Properties pointing into the channel's copy would be overwritten while copied: refused. */
  az_iot_su_channel_dps before;
  memcpy(&before, &fx->channel_state, sizeof(before));
  properties = fx->channel_state.device_properties;
  properties.installed_update_id = (az_iot_su_update_id_info){ "provider-2", "name-2", "2.0" };
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties),
      AZ_IOT_ERR_INVALID_ARG);
  assert_memory_equal(&fx->channel_state, &before, sizeof(before));

  az_iot_su_custom_property again[]
      = { { "a", "revision-2" }, { "b", "" }, { "c", "3" }, { "d", "4" }, { "e", "5" } };
  properties = (az_iot_su_device_properties){
    .custom_properties = again,
    .custom_properties_count = 5,
    .installed_update_id = { "provider-2", "name-2", "2.0" },
  };
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties), AZ_IOT_OK);
  assert_string_equal(fx->channel_state.compat[0].value, "revision-2");
  assert_string_equal(fx->channel_state.installed_update_id.version, "2.0");
  properties.installed_update_id = (az_iot_su_update_id_info){ 0 };
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties), AZ_IOT_OK);
  assert_false(fx->channel_state.has_installed_update_id);
  assert_null(fx->channel_state.installed_update_id.provider);

  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  az_json_reader reader;
  assert_int_equal(
      az_json_reader_init(
          &reader, az_span_create((uint8_t*)pub->payload, (int32_t)pub->payload_len), NULL),
      AZ_OK);
  size_t found = 0;
  while (az_result_succeeded(az_json_reader_next_token(&reader)))
  {
    if (reader.token.kind == AZ_JSON_TOKEN_PROPERTY_NAME
        && az_json_token_is_text_equal(&reader.token, AZ_SPAN_FROM_STR("compatibilityProperties")))
    {
      assert_int_equal(az_json_reader_next_token(&reader), AZ_OK);
      assert_int_equal(reader.token.kind, AZ_JSON_TOKEN_BEGIN_OBJECT);
      while (az_result_succeeded(az_json_reader_next_token(&reader))
             && reader.token.kind != AZ_JSON_TOKEN_END_OBJECT)
      {
        if (reader.token.kind == AZ_JSON_TOKEN_PROPERTY_NAME)
        {
          found++;
        }
      }
    }
  }
  assert_int_equal(found, 5);
}

/* ETags round-trip through save_state()/restore_state(), at their largest size
 * too. */
static void etags_round_trip_through_saved_state(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_channel_dps* c = &fx->channel_state;
  const az_iot_su_channel_vtable* vt = fx->channel.vtable;
  assert_non_null(vt->save_state);
  assert_non_null(vt->restore_state);

  uint8_t buf[AZ_IOT_SU_CHANNEL_STATE_MAX_SIZE];
  size_t len = 99;
  assert_int_equal(vt->save_state(c, buf, sizeof(buf), &len), AZ_IOT_OK);
  assert_int_equal(len, 0); /* nothing held yet */

  memset(c->agent_info_etag, 'a', sizeof(c->agent_info_etag) - 1);
  c->agent_info_etag[sizeof(c->agent_info_etag) - 1] = '\0';
  memset(c->service_config_etag, 's', sizeof(c->service_config_etag) - 1);
  c->service_config_etag[sizeof(c->service_config_etag) - 1] = '\0';
  char agent[sizeof(c->agent_info_etag)];
  char config[sizeof(c->service_config_etag)];
  memcpy(agent, c->agent_info_etag, sizeof(agent));
  memcpy(config, c->service_config_etag, sizeof(config));

  assert_int_equal(vt->save_state(c, buf, sizeof(buf) - 1u, &len), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(vt->save_state(c, buf, sizeof(buf), &len), AZ_IOT_OK);
  assert_int_equal(len, sizeof(buf));

  c->agent_info_etag[0] = '\0';
  c->service_config_etag[0] = '\0';
  assert_int_equal(vt->restore_state(c, buf, len), AZ_IOT_OK);
  assert_string_equal(c->agent_info_etag, agent);
  assert_string_equal(c->service_config_etag, config);

  memcpy(c->agent_info_etag, "agent", sizeof("agent"));
  c->service_config_etag[0] = '\0';
  assert_int_equal(vt->save_state(c, buf, sizeof(buf), &len), AZ_IOT_OK);
  c->agent_info_etag[0] = '\0';
  assert_int_equal(vt->restore_state(c, buf, len), AZ_IOT_OK);
  assert_string_equal(c->agent_info_etag, "agent");
  assert_string_equal(c->service_config_etag, "");
}

/* Anything save_state() did not write is refused and changes nothing. */
static void malformed_saved_state_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_channel_dps* c = &fx->channel_state;
  const az_iot_su_channel_vtable* vt = fx->channel.vtable;
  memcpy(c->agent_info_etag, "agent", sizeof("agent"));
  memcpy(c->service_config_etag, "config", sizeof("config"));

  static const uint8_t big[2 + 128] = { 128 };
  const struct
  {
    const uint8_t* buf;
    size_t len;
  } cases[] = {
    { (const uint8_t*)"\0", 1 }, /* too short */
    { (const uint8_t*)"\0\0", 2 }, /* both empty: never saved */
    { (const uint8_t*)"\1a\1b\0", 5 }, /* trailing byte */
    { (const uint8_t*)"\2a", 2 }, /* agent ETag past the end */
    { (const uint8_t*)"\1a\2b", 4 }, /* config ETag past the end */
    { (const uint8_t*)"\2a\0\0", 4 }, /* embedded NUL */
    { big, sizeof(big) }, /* agent ETag too long */
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    assert_int_equal(vt->restore_state(c, cases[i].buf, cases[i].len), AZ_IOT_ERR_INVALID_ARG);
    assert_string_equal(c->agent_info_etag, "agent");
    assert_string_equal(c->service_config_etag, "config");
  }
}

/* Cached ETags never make a validated property set unsendable: properties are
 * sized without them, and a request they would overflow is sent without them.
 * The installed update id is part of the sized body on both routes, and
 * survives the drop escaped. */
static void assert_oversized_cached_etags_are_dropped(fixture* fx, az_iot_su_operation operation)
{
  char manufacturer[65];
  memset(manufacturer, '\1', sizeof(manufacturer) - 1);
  manufacturer[sizeof(manufacturer) - 1] = '\0';
  char model[37];
  memset(model, '\1', sizeof(model) - 1);
  model[sizeof(model) - 1] = '\0';
  az_iot_su_device_properties properties
      = { .manufacturer = manufacturer,
          .model = model,
          .installed_update_id = { "Contoso", "Foobar", "1.0" } };

  /* Worst-case escaped ETags already cached. */
  memset(fx->channel_state.agent_info_etag, '\1', sizeof(fx->channel_state.agent_info_etag) - 1);
  fx->channel_state.agent_info_etag[sizeof(fx->channel_state.agent_info_etag) - 1] = '\0';
  memset(
      fx->channel_state.service_config_etag,
      '\1',
      sizeof(fx->channel_state.service_config_etag) - 1);
  fx->channel_state.service_config_etag[sizeof(fx->channel_state.service_config_etag) - 1] = '\0';
  assert_int_equal(
      fx->channel.vtable->set_device_properties(fx->channel.ctx, &properties), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  assert_int_equal(fx->channel.vtable->request_update(fx->channel.ctx, operation), AZ_IOT_OK);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  char body[sizeof(fx->body) + 1];
  assert_true(pub->payload_len < sizeof(body));
  memcpy(body, pub->payload, pub->payload_len);
  body[pub->payload_len] = '\0';
  assert_null(strstr(body, "Etag"));
  assert_non_null(strstr(body, "manufacturer"));
  assert_installed_id_on_wire(pub, "Contoso", "Foobar", "1.0");
  assert_string_equal(fx->channel_state.agent_info_etag, "");
  assert_string_equal(fx->channel_state.service_config_etag, "");
}

static void oversized_cached_etags_are_dropped_from_the_request(void** state)
{
  assert_oversized_cached_etags_are_dropped((fixture*)*state, AZ_IOT_SU_OP_GET_UPDATE);
}

static void oversized_cached_etags_are_dropped_from_an_onboarding_request(void** state)
{
  assert_oversized_cached_etags_are_dropped((fixture*)*state, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
}

static void public_replacement_is_atomic_when_properties_do_not_fit(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_platform_hooks hooks = { 0 };
  az_iot_su_device_properties properties = { .manufacturer = "original" };
  static uint8_t workspace[AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE];
  az_iot_su_client_config_options options = az_iot_su_client_config_options_default();
  options.hooks = &hooks;
  options.device_properties = &properties;
  options.workspace = workspace;
  options.workspace_size = sizeof(workspace);
  az_iot_su_client client;
  assert_int_equal(az_iot_su_client_init(&client, &fx->client, &options), AZ_IOT_OK);

  /* Valid, but over az_iot_su_limits::device_properties_size. */
  char names[5][33];
  char values[5][65];
  az_iot_su_custom_property longest[5];
  fill_longest_custom_properties(names, values, longest, 'x');
  char long_part[65];
  memset(long_part, 'p', sizeof(long_part) - 1);
  long_part[sizeof(long_part) - 1] = '\0';
  properties = (az_iot_su_device_properties){
    .custom_properties = longest,
    .custom_properties_count = 5,
    .installed_update_id = { long_part, long_part, "1.0" },
  };
  assert_true(
      az_iot_su_device_properties_buffer_size(&properties)
      > AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE);

  az_iot_su_client before;
  memcpy(&before, &client, sizeof(before));
  static uint8_t workspace_before[sizeof(workspace)];
  memcpy(workspace_before, workspace, sizeof(workspace));
  assert_int_equal(
      az_iot_su_client_update_device_properties(&client, &properties), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_memory_equal(&client, &before, sizeof(before));
  assert_memory_equal(workspace, workspace_before, sizeof(workspace_before));
  az_iot_su_client_deinit(&client);

  /* The same validation must run during initialization, before opening the channel. */
  assert_int_equal(
      az_iot_su_client_init(&client, &fx->client, &options), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_false(fx->client.dps_session_wanted);
  assert_int_equal(fx->client.dps_hold_count, 0);
}

/** @brief Records the capacity in the update-check body ERROR line. */
static void body_capacity_log_sink(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  (void)component;
  (void)file;
  (void)line;
  static const char prefix[]
      = "an update check with these device properties needs a body capacity of ";
  const char* found = msg != NULL ? strstr(msg, prefix) : NULL;
  if (level == AZ_IOT_LOG_LEVEL_ERROR && found != NULL)
  {
    *(unsigned long*)user_ctx = strtoul(found + sizeof(prefix) - 1u, NULL, 10);
  }
}

/* The capacity logged for an oversized update-check body is the smallest one accepted, not the
 * serialized length: the JSON writer needs headroom past it. */
static void update_check_body_log_gives_the_smallest_accepted_capacity(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_platform_hooks hooks = { 0 };
  char names[5][33];
  char values[5][65];
  az_iot_su_custom_property escaped[5];
  fill_longest_custom_properties(names, values, escaped, '\1');
  az_iot_su_device_properties properties
      = { .custom_properties = escaped, .custom_properties_count = 5 };
  static uint8_t workspace[4u * AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE];
  az_iot_su_client_config_options options = az_iot_su_client_config_options_default();
  options.hooks = &hooks;
  options.device_properties = &properties;
  options.workspace = workspace;
  options.workspace_size = sizeof(workspace);
  az_iot_su_client client;

  unsigned long logged = 0;
  az_iot_log_sink sink = { .sink = body_capacity_log_sink,
                           .user_ctx = &logged,
                           .min_level = AZ_IOT_LOG_LEVEL_ERROR };
  az_iot_log_set_global_sink(&sink);
  assert_int_equal(
      az_iot_su_client_init(&client, &fx->client, &options), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  az_iot_log_set_global_sink(NULL);
  assert_true(logged > options.limits.max_message_size);

  options.limits.max_message_size = (size_t)logged - 1u;
  assert_true(az_iot_su_workspace_size(&options.limits) <= options.workspace_size);
  assert_int_equal(
      az_iot_su_client_init(&client, &fx->client, &options), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  options.limits.max_message_size = (size_t)logged;
  assert_int_equal(az_iot_su_client_init(&client, &fx->client, &options), AZ_IOT_OK);
  az_iot_su_client_deinit(&client);
}

/* Without a usable provisioning session there is nothing to publish onto. */
static void a_request_before_the_session_is_ready_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
}

/* ------------------------------------------------------------------------- */
/* the pre-registration hold                                                 */
/* ------------------------------------------------------------------------- */

/* Registration is issued from the SUBACK handler and the session is torn down
 * on its response, so without a hold the first update check never has a
 * session to run on. */
static void the_channel_holds_registration_so_bootstrap_can_run(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = open_to_registering(fx);

  /* Held at the SUBACK: no registration went out. */
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_HOLD);
  assert_null(az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH));

  /* And the session is usable, which is the whole point of holding it. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "deviceupdate"));
}

/* Finishing the exchange lets provisioning continue. */
static void finishing_the_check_releases_the_hold_and_registration_follows(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = open_to_registering(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));

  /* The holder let go; the phase still says held until the next tick, because
   * registration is published from the pump rather than from inside a message
   * callback. */
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));

  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_connection_client__dps_hold_is_active(&fx->client));
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);

  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "$dps/registrations/PUT/iotdps-register"));
}

/* Cancelling an unanswered fetch frees the slot, ignores its late answer and
 * lets registration proceed. No verdict is reported: the engine abandoned it. */
static void cancelling_an_unanswered_fetch_frees_the_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = open_to_registering(fx);
  assert_non_null(fx->channel.vtable->cancel_update);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_BUSY);

  /* A different operation is not the outstanding one: nothing changes. */
  fx->channel.vtable->cancel_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_BUSY);

  size_t results_before = fx->result_count;
  fx->channel.vtable->cancel_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
  assert_int_equal(fx->result_count, results_before);

  /* The hold is released, as on any final verdict for a fetch. */
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_connection_client__dps_hold_is_active(&fx->client));

  /* The late answer is consumed and ignored. */
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  (void)inject(fx, m, topic, "{\"updateMetadata\":null}");
  assert_int_equal(fx->result_count, results_before);
  assert_int_equal(fx->update_count, 0);
}

/* The load-bearing rule: a stalled or unavailable device-update service must
 * never stop a device from provisioning. */
static void the_hold_expires_and_registration_proceeds_anyway(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = open_to_registering(fx);

  /* Never answered: the hold is still held. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));

  az_iot_test_wait_ms(60); /* opts.dps_hold_timeout_ms is 50 */
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "$dps/registrations/PUT/iotdps-register"));
}

/* A client with no device update behaves exactly as before. */
static void without_a_holder_registration_is_not_delayed(void** state)
{
  fixture* fx = (fixture*)*state;
  /* Channel never opened, so no hold is taken. */
  az_iot_mock_mqtt_client* m = open_to_registering(fx);

  assert_false(az_iot_connection_client__dps_hold_is_active(&fx->client));
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "$dps/registrations/PUT/iotdps-register"));
}

/* Closing releases the hold, so destroying the software updates client cannot strand a
 * device short of registration. */
static void closing_the_channel_releases_the_hold(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  (void)open_to_registering(fx);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));

  fx->channel.vtable->close(fx->channel.ctx);
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);
}

/* Asking for a hold once registration is under way is refused rather than
 * silently doing nothing. */
static void a_hold_taken_too_late_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)open_to_registering(fx); /* no holder: goes straight to REGISTERING */

  assert_int_equal(
      az_iot_connection_client__dps_hold_acquire(&fx->client), AZ_IOT_ERR_NOT_SUPPORTED);
}

/* A request outstanding when the session goes away can never be answered. The
 * engine cleared its pending flag when the request was accepted, so nothing
 * would ever retire it and every later automatic check would be suppressed.
 * The channel's tick is what reports the loss. */
static void a_request_lost_to_teardown_is_reported_on_the_next_tick(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = open_to_registering(fx);

  /* Held, and a check goes out that the service never answers. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  size_t results_before = fx->result_count;

  /* The session dies under the outstanding request. A transport drop, because
   * that kills a session no matter who holds it -- registration completing no
   * longer does, since the channel's interest keeps the session alive across
   * it. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  /* Nothing has told the engine yet. */
  assert_int_equal(fx->result_count, results_before);

  assert_non_null(fx->channel.vtable->do_work);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);

  assert_int_equal(fx->result_count, results_before + 1);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_int_not_equal(fx->last_result, AZ_IOT_OK);
}

/* Binding after registration has started cannot take a hold, but the interest
 * must survive so the next session stops for the check rather than racing it. */
static void a_late_bind_still_holds_the_next_session(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)open_to_registering(fx); /* registration already in flight */

  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  assert_false(az_iot_connection_client__dps_hold_is_active(&fx->client));

  /* A later session -- a reprovision -- is early enough, and the tick takes the
   * hold that could not be taken at bind time. */
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_CONNECTING;
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->client.dps_hold_count, 1);
}

/* Releasing on a retryable failure would race registration, so it must not. */
static void a_retryable_failure_keeps_the_hold(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = open_to_registering(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/500/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"errorCode\":500000,\"message\":\"server error\"}"));

  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  /* Still held: the retry is meant to happen on this session. */
  assert_int_equal(fx->client.dps_hold_count, 1);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));

  /* A success then releases it and registration follows. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  last_rid(m, rid, sizeof(rid));
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));
  assert_int_equal(fx->client.dps_hold_count, 0);
}

/** @brief Fail an onboarding check with UPSTREAM_UNAVAILABLE on a held session. */
static void fail_held_check_with_unavailable_upstream(fixture* fx, const char* topic_query)
{
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = open_to_registering(fx);
  assert_int_equal(fx->client.dps_hold_count, 1);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/503/?$rid=%s%s", rid, topic_query);
  assert_true(inject(fx, m, topic, "{\"errorCode\":503000,\"message\":\"UPSTREAM_UNAVAILABLE\"}"));
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY_NEXT_CHECK);
}

/* Without a delay the check is left to the next scheduled one, so registration
 * must not wait for a retry that will not come. */
static void an_unavailable_upstream_without_a_delay_releases_the_hold(void** state)
{
  fixture* fx = (fixture*)*state;
  fail_held_check_with_unavailable_upstream(fx, "");
  assert_int_equal(fx->last_retry_after_ms, 0);
  assert_int_equal(fx->client.dps_hold_count, 0);
  assert_false(fx->channel_state.holds_registration);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_connection_client__dps_hold_is_active(&fx->client));
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);
}

/* With a delay the check is retried on this session, so the hold stays. */
static void an_unavailable_upstream_with_a_delay_keeps_the_hold(void** state)
{
  fixture* fx = (fixture*)*state;
  fail_held_check_with_unavailable_upstream(fx, "&retry-after=2");
  assert_int_equal(fx->last_retry_after_ms, 2000);
  assert_int_equal(fx->client.dps_hold_count, 1);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));
}

/* The holder count is a uint8_t; refuse rather than wrap. */
static void the_hold_count_refuses_to_overflow(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_CONNECTING;
  fx->client.dps_hold_count = UINT8_MAX;

  assert_int_equal(
      az_iot_connection_client__dps_hold_acquire(&fx->client), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(fx->client.dps_hold_count, UINT8_MAX);

  fx->client.dps_hold_count = 0; /* so teardown is not left holding */
}

/* Binding to a session that is already registering cannot take a hold. The
 * session still reports ready, so without gating the very first tick would
 * publish onto a registration already in flight -- whose response tears the
 * session down before any reply could arrive. */
static void a_late_bind_defers_operations_to_the_next_session(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_to_registering(fx); /* registers straight through */
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  /* The session is ready by the readiness test, but the hold is owed. */
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);

  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_CONNECTED);

  /* Nothing of ours went onto the registration in flight. */
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_null(strstr(pub->topic, "deviceupdate"));
}

/* The standing interest outlives the exchange. A device that reprovisions opens
 * a new session, and that session must be held for its own check rather than
 * registering straight through. */
static void a_reprovision_is_held_again_after_a_completed_check(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  /* First session: the check runs and releases the hold. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));
  assert_int_equal(fx->client.dps_hold_count, 0);

  /* The session ends -- a transport drop, since registration completing no
   * longer ends it while the channel holds an interest. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));

  /* The channel's tick notices and re-arms for the next session. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->client.dps_hold_count, 1);
}

/* Closing ends the standing interest, so a destroyed software updates client cannot hold a
 * later provisioning session back. */
static void closing_ends_the_standing_interest(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  fx->channel.vtable->close(fx->channel.ctx);

  assert_int_equal(fx->client.dps_hold_count, 0);
  /* A tick after close must not re-acquire. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->client.dps_hold_count, 0);
}

/* The hold is advisory, so it can expire while the channel still believes it
 * holds one. The connection registers, and until that registration is answered
 * the session still reports ready -- so a late operation would publish onto a
 * session about to be torn down and lose its reply. */
static void an_operation_after_hold_expiry_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));

  /* Nothing answers, so the hold times out and the device registers anyway. */
  az_iot_test_wait_ms(60); /* opts.dps_hold_timeout_ms is 50 */
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);

  /* The channel still thinks it holds one, and the session still reports
   * ready -- neither on its own is enough to make publishing safe. */
  assert_true(fx->channel_state.holds_registration);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_false(az_iot_connection_client__dps_hold_is_active(&fx->client));

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);

  /* And nothing of ours reached the wire after the registration. */
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_null(strstr(pub->topic, "deviceupdate"));
}

/* "No update service is configured for this device" is a terminal answer, not a
 * failure: the hold must be released so the device registers, and no retry may
 * be scheduled -- a retry would fire onto the registration session. */
static void a_not_linked_response_releases_the_hold_without_retrying(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/409/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"errorCode\":409000,\"message\":\"not linked\"}"));

  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_PROCEED);
  /* Released, so registration is free to proceed. */
  assert_int_equal(fx->client.dps_hold_count, 0);
  assert_false(fx->channel_state.holds_registration);

  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);
}

/* A zero timeout selects the compiled-in default. Asserted by showing the hold
 * is still held well past the 50 ms the other tests use, without waiting out
 * the full default. */
static void a_zero_hold_timeout_selects_the_default(void** state)
{
  (void)state;
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = NULL;
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  opts.dps_hold_timeout_ms = 0; /* -> AZ_IOT_DPS_HOLD_TIMEOUT_MS */
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->client, &opts), AZ_IOT_OK);

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  assert_int_equal(
      az_iot_su_channel_dps_init(
          &fx->channel_state,
          &fx->client,
          &device_properties,
          fx->body,
          sizeof(fx->body),
          fx->device_properties_strings,
          sizeof(fx->device_properties_strings),
          &fx->channel),
      AZ_IOT_OK);
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  (void)open_to_registering(fx);

  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));
  /* Far past the 50 ms the other tests configure, and nowhere near the default. */
  az_iot_test_wait_ms(120);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_HOLD);

  fx->channel.vtable->close(fx->channel.ctx);
  az_iot_test_connection_client_deinit(&fx->client);
  free(fx);
}

/* The deadline is only a real bound if the pump cannot sleep past it. A caller
 * asking for a long wait must not be able to defer registration: the DPS pump
 * caps what it hands the adapter at the time remaining. */
static void the_dps_pump_caps_its_wait_at_the_hold_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));

  /* opts.dps_hold_timeout_ms is 50, so a 10s request must be cut down. */
  (void)az_iot_connection_client_do_work(&fx->client, 10000);

  const az_iot_mock_call* loop = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP);
  assert_non_null(loop);
  assert_true(loop->timeout_ms <= 50);
}

/* DONE is where a provisioned client waits until it reprovisions, so a holder
 * must be able to reserve the next session from there. Refusing would leave the
 * reprovision running from SUBACK straight into registration, unheld. */
static void a_hold_can_be_reserved_once_provisioning_is_done(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  fx->client.dps_hold_count = 0;

  assert_int_equal(az_iot_connection_client__dps_hold_acquire(&fx->client), AZ_IOT_OK);
  assert_int_equal(fx->client.dps_hold_count, 1);

  /* Still refused where registration is actually in flight. */
  fx->client.dps_hold_count = 0;
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_REGISTERING;
  assert_int_equal(
      az_iot_connection_client__dps_hold_acquire(&fx->client), AZ_IOT_ERR_NOT_SUPPORTED);
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_POLLING;
  assert_int_equal(
      az_iot_connection_client__dps_hold_acquire(&fx->client), AZ_IOT_ERR_NOT_SUPPORTED);
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_NONE;
}

/* Releasing the hold does not make the session usable again. Registration goes
 * out on the next pump, so an operation issued in between -- the engine
 * reporting its state on the following tick, typically -- would be accepted onto
 * a session about to be torn down and never hear back. */
static void a_report_after_the_exchange_is_refused_not_lost(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));

  /* Hold released, but registration has not been published yet, so the session
   * still looks usable. */
  assert_int_equal(fx->client.dps_hold_count, 0);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));

  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_CONNECTED);

  /* Nothing was put on the wire, so there is no accepted operation to lose. */
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_null(strstr(pub->topic, "deviceupdatestatus"));
}

/* ------------------------------------------------------------------------- */
/* the operational session                                                   */
/* ------------------------------------------------------------------------- */

/* After the device provisions, the ordinary flow has torn its session down, so
 * an operation has nothing to publish on. The channel asks for one -- and only
 * then: an idle channel holds no interest, so it never keeps a session (or the
 * hub session waiting for it) for nothing. */
static void a_session_is_opened_on_demand_after_provisioning(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  /* No interest is taken at bind. */
  assert_false(fx->client.dps_session_wanted);

  /* Provisioning is over and nothing is open. */
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->client.dps_session_wanted);
  assert_null(fx->client.dps_mqtt);

  /* An operation takes the interest, and the tick opens the session. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_true(fx->client.dps_session_wanted);
  assert_non_null(fx->client.dps_mqtt);
}

/* A session nobody registered on must not register. Registering would take the
 * assignment path, which rewrites the host and role and moves the hub session
 * to a new assignment.
 *
 * No software updates channel here on purpose: the channel also holds registration back for
 * its pre-registration check, and that hold would stop the session first,
 * proving nothing about this guard. */
static void a_session_without_the_registration_ref_never_registers(void** state)
{
  fixture* fx = (fixture*)*state;

  fx->client.dps_session_wanted = true;
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(az_iot_connection_client__dps_session_ensure(&fx->client), AZ_IOT_ERR_BUSY);
  assert_non_null(fx->client.dps_mqtt);
  assert_int_equal(fx->client.dps_hold_count, 0); /* nothing else is holding it */

  az_iot_mock_mqtt_client* m = drive_existing_session(fx);

  /* Usable for our traffic ... */
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));
  /* ... and nothing was published. Asserted as "no publish at all": checking
   * only for the register topic passes vacuously if nothing publishes. */
  assert_null(az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH));
  assert_int_not_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);
  assert_non_null(fx->client.dps_mqtt);

  az_iot_connection_client__dps_session_release(&fx->client);
}

/** @brief Bound channel, provisioned: an operation is refused, the tick opens a
 * session for it, and the session comes up. */
static az_iot_mock_mqtt_client* open_session_for_an_operation(fixture* fx)
{
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = drive_existing_session(fx);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));
  return m;
}

/* Releasing the last interest closes the session -- from the pump, not from the
 * release call, which may run inside a callback. */
static void the_session_closes_when_the_last_user_lets_go(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)open_session_for_an_operation(fx);

  /* Still open while the interest is held. */
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_non_null(fx->client.dps_mqtt);

  fx->channel.vtable->close(fx->channel.ctx);
  assert_false(fx->client.dps_session_wanted);

  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));
}

/* The session lives as long as the channel has work for it, and goes when it
 * has none: the hub session waits meanwhile. */
static void the_session_survives_while_held_and_closes_when_released(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_session_for_an_operation(fx);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);

  /* A request outstanding, pumped repeatedly: the session must NOT be closed
   * out from under it. */
  for (int i = 0; i < 10; ++i)
  {
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    (void)az_iot_connection_client_do_work(&fx->client, 0);
  }
  assert_non_null(fx->client.dps_mqtt);
  assert_true(fx->client.dps_session_wanted);

  /* Answered: the next tick lets go, and the pump closes it at a safe point --
   * not at release time, which is reachable from inside a callback. */
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));
  assert_non_null(fx->client.dps_mqtt);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->client.dps_session_wanted);
  assert_non_null(fx->client.dps_mqtt);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
}

/* A status report whose answer never comes, on a session that stays up, does
 * not keep the session -- and the hub session waiting for it -- for ever: past
 * AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS the engine is told to retry it,
 * and the session is released meanwhile. */
static void an_unanswered_report_releases_the_session_for_a_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)open_session_for_an_operation(fx);
  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  assert_true(fx->channel_state.request_pending);
  uint64_t now = az_iot_time_mono_ms();
  assert_true(fx->channel_state.response_deadline_ms > now);
  assert_true(
      fx->channel_state.response_deadline_ms <= now + AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS);

  /* Awaited while the bound stands. */
  size_t results = fx->result_count;
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(fx->channel_state.request_pending);
  assert_int_equal(fx->result_count, results);
  assert_true(fx->client.dps_session_wanted);

  /* Past it: retried by the engine, and the session let go. */
  fx->channel_state.response_deadline_ms = az_iot_time_mono_ms();
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->channel_state.request_pending);
  assert_int_equal(fx->result_count, results + 1u);
  assert_int_equal(fx->last_op, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_int_equal(fx->last_result, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_false(fx->client.dps_session_wanted);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
}

/* An update check sent but never answered, on a session that stays up, does
 * not keep the session for ever either, even when the caller set no timeout:
 * past AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS the engine is told to retry it, and
 * the session is released meanwhile. */
static void an_unanswered_check_releases_the_session_for_a_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)open_session_for_an_operation(fx);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);
  assert_true(fx->channel_state.request_pending);
  uint64_t const now = az_iot_time_mono_ms();
  assert_true(fx->channel_state.response_deadline_ms > now);
  assert_true(
      fx->channel_state.response_deadline_ms <= now + AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS);

  size_t const results = fx->result_count;
  fx->channel_state.response_deadline_ms = az_iot_time_mono_ms();
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->channel_state.request_pending);
  assert_int_equal(fx->result_count, results + 1u);
  assert_int_equal(fx->last_op, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->last_result, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_false(fx->client.dps_session_wanted);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
}

/* The awaited report's response deadline bounds the provisioning session's
 * wait, so a long do_work() timeout does not postpone the report's timeout. */
static void an_awaited_report_bounds_the_connection_wait_to_its_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_session_for_an_operation(fx);
  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);

  (void)az_iot_connection_client_do_work(&fx->client, 2u * AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS);
  assert_true(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms
      <= AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS);

  fx->channel_state.response_deadline_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(&fx->client, 2u * AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS);
  assert_int_equal(
      az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms, 0u);
}

/* An abandoned update check that was never accepted drops its demand for a
 * session, so the channel stops holding one for it; a report still waiting for
 * a session keeps the demand. */
static void an_abandoned_unaccepted_check_drops_its_session_demand(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;

  /* A check refused for want of a session, then abandoned: the next tick lets
   * the session go. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_true(fx->client.dps_session_wanted);
  assert_non_null(fx->client.dps_mqtt);
  fx->channel.vtable->cancel_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->channel_state.session_demand, 0);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->client.dps_session_wanted);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);

  /* A check and a report refused; abandoning the check keeps the report's demand. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_CONNECTED);
  fx->channel.vtable->cancel_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_not_equal(fx->channel_state.session_demand, 0);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_true(fx->client.dps_session_wanted);
}

/* A request lost with its session is retried by the engine, which asks for a
 * session again: the channel keeps its interest across that, so the connection
 * client's pacing (here, retries disabled) still applies and no session is
 * reopened unpaced. */
static void a_request_lost_with_its_session_keeps_the_session_pacing(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_session_for_an_operation(fx);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->channel_state.session_demand, 0);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);

  /* The session is lost; with retries disabled no other session is allowed. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
  assert_true(fx->client.dps_user_retry_blocked);

  /* The lost request goes back to the engine; the interest, and the pacing, stay. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->last_result, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_true(fx->client.dps_session_wanted);
  assert_true(fx->client.dps_user_retry_blocked);

  /* The engine asks again: still no session. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_null(fx->client.dps_mqtt);
  assert_true(fx->client.dps_session_wanted);
  assert_true(fx->client.dps_user_retry_blocked);
}

/* A report whose deadline passes after its session was lost is handled as lost
 * with its session, not as unanswered: the interest, and so the connection
 * client's pacing (here, retries disabled), stays. */
static void a_report_lost_with_its_session_past_its_deadline_keeps_the_session_pacing(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_session_for_an_operation(fx);
  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  assert_true(fx->channel_state.request_pending);

  /* The session is lost, and the report's deadline passes before the next tick. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
  assert_true(fx->client.dps_user_retry_blocked);
  fx->channel_state.response_deadline_ms = az_iot_time_mono_ms();

  /* Lost with its session: retried by the engine, with the interest kept. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->channel_state.request_pending);
  assert_int_equal(fx->last_op, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_int_equal(fx->last_result, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
  assert_true(fx->client.dps_session_wanted);
  assert_true(fx->client.dps_user_retry_blocked);

  /* No attempt is admitted while the retry waits, so no readiness bound runs;
   * later ticks, past the publishing pause, keep the pacing and open nothing. */
  fx->channel_state.publish_resume_at_ms = 1;
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    (void)az_iot_connection_client_do_work(&fx->client, 0);
  }
  assert_int_equal(fx->client.dps_session_ready_deadline_ms, 0);
  assert_null(fx->client.dps_mqtt);
  assert_true(fx->client.dps_session_wanted);
  assert_true(fx->client.dps_user_retry_blocked);
}

/* Register, then connect the hub session to its assignment. @return The hub client. */
static az_iot_mock_mqtt_client* connect_hub_after_assignment(fixture* fx)
{
  az_iot_mock_mqtt_client* m = open_to_registering(fx);
  assert_true(inject(fx, m, "$dps/registrations/res/200/?$rid=1", k_assigned_body));
  for (int i = 0; i < 3; ++i)
  {
    (void)az_iot_connection_client_do_work(&fx->client, 0);
  }
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  return hub;
}

/* A software updates client on the fixture's connection, its startup report
 * taken as sent so only the test's checks ask for a session. */
static void init_su_client_without_startup_report(fixture* fx, az_iot_su_client* su)
{
  static az_iot_su_platform_hooks hooks;
  static az_iot_su_device_properties properties = { .manufacturer = "Contoso" };
  static uint8_t workspace[AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE];
  az_iot_su_client_config_options options = az_iot_su_client_config_options_default();
  options.hooks = &hooks;
  options.device_properties = &properties;
  options.workspace = workspace;
  options.workspace_size = sizeof(workspace);
  assert_int_equal(az_iot_su_client_init(su, &fx->client, &options), AZ_IOT_OK);
  su->_internal.device_properties_report_pending = false;
}

/* The hub session is left alone, and no provisioning session is asked for. */
static void assert_hub_session_undisturbed(
    fixture* fx,
    const az_iot_su_client* su,
    az_iot_mock_mqtt_client* hub)
{
  const az_iot_su_channel_dps* channel
      = (const az_iot_su_channel_dps*)(const void*)&su->_internal.channel_storage;
  assert_int_equal(channel->session_demand, 0);
  assert_null(az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client.active_client), hub);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

/* A check refused for want of a session and expired before the next tick is
 * given up before the channel's tick, so the hub session is not ended for it. */
static void an_expired_check_does_not_end_the_hub_session(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* hub = connect_hub_after_assignment(fx);
  az_iot_su_client su;
  init_su_client_without_startup_report(fx, &su);

  assert_int_equal(az_iot_su_client_request_update(&su, 60000u), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&su), AZ_IOT_OK);
  assert_int_not_equal(su._internal.pending_fetch, 0);

  su._internal.pending_fetch_deadline_ms = 1;
  assert_int_equal(az_iot_su_client_do_work(&su), AZ_IOT_OK);
  assert_int_equal(su._internal.pending_fetch, 0);
  assert_hub_session_undisturbed(fx, &su, hub);
  az_iot_su_client_deinit(&su);
}

/* A check replaced by one of the other kind before either was accepted takes
 * its session demand with it: once the replacement expires, nothing keeps
 * asking for a session. */
static void a_replaced_unaccepted_check_takes_its_session_demand_with_it(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* hub = connect_hub_after_assignment(fx);
  az_iot_su_client su;
  init_su_client_without_startup_report(fx, &su);

  assert_int_equal(az_iot_su_client_request_update(&su, 60000u), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_request_onboarding_update(&su, 60000u), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&su), AZ_IOT_OK);
  assert_int_not_equal(su._internal.pending_fetch, 0);

  su._internal.pending_fetch_deadline_ms = 1;
  assert_int_equal(az_iot_su_client_do_work(&su), AZ_IOT_OK);
  assert_int_equal(su._internal.pending_fetch, 0);
  assert_hub_session_undisturbed(fx, &su, hub);
  az_iot_su_client_deinit(&su);
}

/* A report the adapter keeps refusing at send pauses publishing, doubling per
 * refusal, and lets the session go meanwhile, so the hub session waiting for it
 * can resume instead of waiting while the report is retried every tick. */
static void a_report_refused_at_send_pauses_and_lets_the_session_go(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_session_for_an_operation(fx);
  /* The session is up: the check's demand for one is met. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  size_t publishes = az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH);

  /* Refused at send: paused, and the session interest let go. */
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_INTERNAL);
  assert_int_not_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), publishes + 1u);
  uint64_t now = az_iot_time_mono_ms();
  assert_true(fx->channel_state.publish_resume_at_ms > now);
  assert_true(
      fx->channel_state.publish_resume_at_ms <= now + AZ_IOT_SU_CHANNEL_PUBLISH_RETRY_BASE_MS);
  assert_false(fx->client.dps_session_wanted);

  /* Refused while paused, before a publish or a session is asked for. */
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_BUSY);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), publishes + 1u);
  assert_false(fx->client.dps_session_wanted);

  /* Refused again once the pause ends: the next pause is twice as long. */
  fx->channel_state.publish_resume_at_ms = 1;
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_INTERNAL);
  assert_int_not_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), publishes + 2u);
  now = az_iot_time_mono_ms();
  assert_true(
      fx->channel_state.publish_resume_at_ms > now + AZ_IOT_SU_CHANNEL_PUBLISH_RETRY_BASE_MS);
  assert_false(fx->client.dps_session_wanted);

  /* The provisioning session ends meanwhile. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);

  /* An accepted publish ends the run of refusals. */
  fx->channel_state.publish_resume_at_ms = 1;
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  m = drive_existing_session(fx);
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  assert_int_equal(fx->channel_state.publish_refusals, 0);
}

/* A report refused as too large is not paused at once, so the report sent again
 * without its details still goes out; a refusal after it pauses. */
static void a_report_refused_as_too_large_can_be_sent_again_at_once(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_session_for_an_operation(fx);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  size_t publishes = az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH);

  /* Too large, then too large again: the second attempt is sent, then paused. */
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(fx->channel_state.publish_resume_at_ms, 0);
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), publishes + 2u);
  assert_true(fx->channel_state.publish_resume_at_ms > az_iot_time_mono_ms());
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_BUSY);

  /* After the pause: too large, then the smaller report is accepted. */
  fx->channel_state.publish_resume_at_ms = 1;
  az_iot_mock_mqtt_client_set_next_result(m, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), publishes + 4u);
  assert_int_equal(fx->channel_state.publish_refusals, 0);
  assert_false(fx->channel_state.publish_refused_too_large);
}

/* Process-loop hook: record the wait the client was given. */
static void record_process_loop_timeout(az_iot_mock_mqtt_client* m, void* ctx)
{
  *(uint32_t*)ctx = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms;
}

/* A provisioning session opened for an operation that connects but never
 * acknowledges its SUBSCRIBE ends as failed past its readiness bound: the hub
 * session resumes, the channel keeps its demand, and the next attempt waits out
 * the reconnection policy (here, retries disabled). */
static void a_session_never_ready_ends_as_failed_and_the_hub_resumes(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* hub = connect_hub_after_assignment(fx);
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  az_iot_su_report report;
  memset(&report, 0, sizeof(report));
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";

  /* The report asks for a session: the hub session ends and one is created. */
  assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->client.dps_session_ready_deadline_ms, 0);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->client.dps_mqtt);
  assert_true(fx->client.dps_session_ready_deadline_ms > az_iot_time_mono_ms());

  /* Connected, never subscribed: waiting within the bound. */
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_non_null(fx->client.dps_mqtt);

  /* Past it: ended as failed, without waiting first, paced, and the hub
   * session reconnects. */
  uint32_t dps_wait = UINT32_MAX;
  az_iot_mock_mqtt_client_set_process_loop_hook(m, record_process_loop_timeout, &dps_wait);
  fx->client.dps_session_ready_deadline_ms = 1;
  (void)az_iot_connection_client_do_work(&fx->client, 120000u);
  assert_int_equal(dps_wait, 0);
  assert_null(fx->client.dps_mqtt);
  assert_int_equal(fx->client.dps_session_ready_deadline_ms, 0);
  assert_true(fx->client.dps_user_retry_blocked);
  assert_true(fx->client.dps_session_wanted);
  assert_int_not_equal(fx->channel_state.session_demand, 0);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  az_iot_mock_mqtt_client* hub_again = az_iot_mock_mqtt_adapter_last_client();
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client.active_client), hub_again);
  assert_string_equal(
      az_iot_mock_mqtt_client_last_of(hub_again, AZ_IOT_MOCK_CALL_CONNECT)->connect.host,
      "myhub.azure-devices.net");

  /* The channel keeps asking; the paced retry opens nothing. */
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    (void)az_iot_connection_client_do_work(&fx->client, 0);
  }
  assert_null(fx->client.dps_mqtt);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client.active_client), hub_again);
  az_iot_mock_mqtt_client_set_process_loop_hook(hub_again, NULL, NULL);
}

/* An update check's deadline bounds the connection's wait, waiting for a
 * session included, so a long do_work() timeout does not postpone its expiry. */
static void a_pending_check_bounds_the_connection_wait_to_its_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* hub = connect_hub_after_assignment(fx);
  az_iot_su_client su;
  init_su_client_without_startup_report(fx, &su);

  assert_int_equal(az_iot_su_client_request_update(&su, 60000u), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&su), AZ_IOT_OK);
  assert_int_not_equal(su._internal.pending_fetch, 0);

  (void)az_iot_connection_client_do_work(&fx->client, 120000u);
  assert_true(
      az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms <= 60000u);

  su._internal.pending_fetch_deadline_ms = az_iot_time_mono_ms();
  (void)az_iot_connection_client_do_work(&fx->client, 120000u);
  assert_int_equal(
      az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms, 0u);
  az_iot_su_client_deinit(&su);
}

/* One MQTT session at a time: an operation after provisioning ends the hub
 * session first, runs on a provisioning session opened only once the hub client
 * is gone, and the hub reconnects to its assignment once the channel has no
 * work left -- without registering again. */
static void the_hub_session_ends_before_the_channel_session_opens(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* hub = connect_hub_after_assignment(fx);

  /* An operation: the hub session is ended first; no provisioning client yet. */
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_non_null(az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT));
  assert_null(fx->client.dps_mqtt);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.active_client);
  assert_non_null(fx->client.dps_mqtt);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_RETRY_PENDING);

  /* The operation runs on the new session, which does not register. */
  az_iot_mock_mqtt_client* m = drive_existing_session(fx);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "deviceupdate"));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), 1);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));
  assert_int_equal(fx->last_result, AZ_IOT_OK);

  /* No work left: the session ends and the hub reconnects to its assignment. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
  hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_ptr_equal(az_iot_mock_mqtt_client_from(fx->client.active_client), hub);
  const az_iot_mock_call* connect = az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_CONNECT);
  assert_non_null(connect);
  assert_string_equal(connect->connect.host, "myhub.azure-devices.net");
}

/* The path that makes an operation possible after the device has provisioned:
 * a request is refused because no session is up, the tick notices and opens
 * one, and the retry then publishes.
 *
 * This is what the first version got wrong. The tick tested request_pending,
 * but the call immediately above it clears request_pending precisely when the
 * session is gone -- so the condition could never be true and the session was
 * never reopened. Every post-provisioning operation would have failed forever.
 */
static void a_refused_request_causes_a_session_to_be_opened(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  /* Provisioned, and the ordinary flow has taken its session away. */
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));

  /* Refused -- and the demand is recorded. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(fx->channel_state.session_demand, 0);

  /* The tick acts on it. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_non_null(fx->client.dps_mqtt);

  az_iot_mock_mqtt_client* m = drive_existing_session(fx);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));

  /* And the retry now reaches the wire -- the publish gate must not demand a
   * hold on a session that never registers. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "deviceupdate"));
}

/* The demand for a session is cleared once one is up, and an idle channel
 * therefore stops asking.
 *
 * Without this the flag latches on for the life of the client: it is only ever
 * cleared on dps_session_ensure() answering AZ_IOT_OK, and that answer requires
 * a session that is already ready -- which is exactly the case in which the
 * call is not made. */
static void a_satisfied_session_demand_stops_reopening_sessions(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);

  /* Provisioned, and the ordinary flow has taken its session away. */
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(fx->channel_state.session_demand, 0);

  /* The tick opens one, and it comes up. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = drive_existing_session(fx);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));

  /* The demand is satisfied: the caller can publish now. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->channel_state.session_demand, 0);

  /* Run the operation to completion so nothing is outstanding either. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));
  assert_false(fx->channel_state.request_pending);

  /* With no work outstanding the channel lets the session go and does not
   * reopen it. */
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    (void)az_iot_connection_client_do_work(&fx->client, 0);
  }
  assert_null(fx->client.dps_mqtt);
  assert_null(az_iot_mock_mqtt_adapter_last_client());
  assert_false(fx->client.dps_session_wanted);
  assert_int_equal(fx->channel_state.session_demand, 0);
}

/* Closing the binding drops the demand with it: a channel bound afterwards must
 * not inherit a request the previous binding made. */
static void closing_the_channel_drops_the_session_demand(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(fx->channel_state.session_demand, 0);

  fx->channel.vtable->close(fx->channel.ctx);
  assert_int_equal(fx->channel_state.session_demand, 0);
}

/* A demand raised BEFORE the session was ready still reaches a provisioning
 * session, even when the hold expires and registration publishes underneath it.
 *
 * Clearing the demand on readiness is safe because the publish gate's refusal
 * is not the end of the story: the engine reissues the operation on every tick,
 * and the moment the session is actually torn down the refusal records the
 * demand again. This pins that recovery so the clearing rule cannot be tightened
 * into a stall. */
static void a_demand_queued_before_the_hold_expires_runs_on_the_kept_session(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_connected(m, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  /* Queued while the subscription is still unconfirmed, so the session is not
   * usable yet. */
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(fx->channel_state.session_demand, 0);

  const az_iot_mock_call* sub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(m, sub->packet_id, AZ_IOT_OK));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));

  /* The hold expires and registration goes out, so the publish gate now
   * refuses even though the session still reports ready. */
  az_iot_test_wait_ms(60); /* opts.dps_hold_timeout_ms is 50 */
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->channel_state.session_demand, 0);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);

  /* Registration completes. The session SURVIVES it, because the channel holds
   * an interest while its check is owed -- and that is the improvement: the operation the hold
   * expiry pushed aside can now run immediately, with no reconnect in between. */
  assert_true(inject(fx, m, "$dps/registrations/res/200/?$rid=1", k_assigned_body));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));

  /* The gate reopens once the registration is no longer pending, so the
   * engine's next attempt is accepted on the session already up. */
  /* The hub session waits for it. */
  assert_null(fx->client.active_client);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  assert_non_null(fx->client.dps_mqtt);
}

/* The service diagnosis reaches the engine. The classification alone collapses
 * failures that need different operator responses -- a malformed body, a device
 * that is not onboarded, a rejected credential -- and the trackingId is the one
 * value a support request needs. Parsed and then dropped is the defect. */
static void the_service_diagnosis_is_forwarded(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/400/?$rid=%s", rid);
  assert_true(inject(
      fx,
      m,
      topic,
      "{\"errorCode\":400002,\"trackingId\":\"9f1c-aa\",\"message\":\"INVALID_REQUEST\"}"));

  assert_true(fx->had_service_error);
  assert_int_equal(fx->last_error_code, 400002);
  assert_string_equal(fx->last_error_text, "INVALID_REQUEST");
  assert_string_equal(fx->last_tracking_id, "9f1c-aa");
}

/* A prose message, as a 5xx carries, is forwarded whole rather than dropped. */
static void a_prose_service_message_is_forwarded(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/500/?$rid=%s", rid);
  assert_true(inject(
      fx,
      m,
      topic,
      "{\"errorCode\":500001,\"trackingId\":\"t-1\",\"message\":\"The upstream resource "
      "could not be read to authorize this request.\"}"));

  assert_int_equal(fx->last_error_code, 500001);
  assert_string_equal(
      fx->last_error_text, "The upstream resource could not be read to authorize this request.");
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
}

/* A verdict with no service response behind it forwards an EMPTY diagnosis,
 * rather than a stale or invented one -- and never a NULL pointer.
 *
 * "The service said nothing" is a value: a zero code, empty (not NULL) strings
 * and no delay. Passing NULL instead would put a check at every point the
 * diagnosis is read, and one missed check is a crash inside the application's
 * own callback. */
static void a_verdict_without_a_response_forwards_an_empty_diagnosis(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));

  /* Present, and empty. */
  assert_true(fx->had_service_error);
  assert_int_equal(fx->last_error_code, 0);
  assert_string_equal(fx->last_error_text, "");
  assert_string_equal(fx->last_tracking_id, "");
  assert_int_equal(fx->last_retry_after_ms, 0);
  /* The strings an application may print without checking. */
  assert_true(fx->service_error_strings_were_non_null);
}

/* The session-failure log is LATCHED, and the latch is not a permanent mute.
 *
 * This runs at the application's pump frequency and the demand is not cleared
 * until a session is ready, so an unlatched log would emit one line per tick
 * for as long as the failure lasted. A latch that is only cleared on a
 * SUCCESSFUL ask is the opposite failure: a quiet spell leaves it set, and the
 * next episode goes unreported.
 *
 * Asserted on the real log sink, not just the flag, so the thing the operator
 * actually sees is what is pinned. */
typedef struct
{
  size_t count;
  char last[256];
} su_log_capture;

static void su_log_sink(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  (void)component;
  su_log_capture* cap = (su_log_capture*)user_ctx;
  (void)file;
  (void)line;
  /* Only the line this test is about; the channel logs other things. */
  if (level != AZ_IOT_LOG_LEVEL_ERROR || msg == NULL
      || strstr(msg, "could not obtain a provisioning session") == NULL)
  {
    return;
  }
  cap->count++;
  snprintf(cap->last, sizeof(cap->last), "%s", msg);
}

static void a_persistent_session_failure_is_logged_once_per_episode(void** state)
{
  fixture* fx = (fixture*)*state;
  su_log_capture cap;
  memset(&cap, 0, sizeof(cap));
  az_iot_log_sink sink;
  sink.sink = su_log_sink;
  sink.user_ctx = &cap;
  sink.min_level = AZ_IOT_LOG_LEVEL_TRACE;
  az_iot_log_set_global_sink(&sink);

  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  /* The adapter builds no MQTT 3.1.1 client, so starting a session fails outright -- not
   * BUSY, which is the ordinary "coming up" answer. */
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(fx->channel_state.session_demand, 0);

  /* First failure is reported. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(cap.count, 1);

  /* Repeats are not: one line per episode, not one per tick. */
  for (int i = 0; i < 20; ++i)
  {
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  }
  assert_int_equal(cap.count, 1);

  /* A tick that does not fail ends the episode -- including one that does not
   * ASK, which is what a quiet spell looks like. */
  fx->channel_state.session_demand = 0;
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->channel_state.ensure_error_logged);

  /* So the next episode is reported again rather than swallowed. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(cap.count, 2);

  az_iot_log_set_global_sink(NULL);
}

/* The retry the channel asks for after losing a session is BOUNDED.
 *
 * What normally ended the session is the REGISTRATION failing, and reopening a
 * session cannot fix that -- so an unbounded retry is a reconnect loop that can
 * never succeed. Past the bound the operation is abandoned with a verdict the
 * engine does not re-arm.
 *
 * The BOUND only: spacing the attempts out is the connection client's job, and
 * a second ladder here would pace the same reconnect twice without jitter. */
static void a_lost_session_is_retried_a_bounded_number_of_times(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;

  /* The connection client paces its own re-opening of a user-held provisioning
   * session from the application's reconnection policy, and reads an unset
   * policy (initial_delay_ms == 0) as "retries disabled" -- a settled refusal
   * after the first loss. The fixture leaves the policy zeroed, so give this
   * test the configuration a device that wants retries would have; otherwise
   * the core settles first and the channel's bound is never reached.
   * max_attempts = 0 is "no ceiling", which keeps the ceiling under test the
   * channel's. */
  fx->client.opts.reconnection_policy.initial_delay_ms = 10u;
  fx->client.opts.reconnection_policy.max_delay_ms = 10u;
  fx->client.opts.reconnection_policy.max_attempts = 0u;
  fx->client.opts.reconnection_policy.jitter_pct = 0u;

  /* N retries, then the (N+1)th loss abandons -- which is what the macro name
   * says, and is why the loop runs one past the bound. */
  for (unsigned attempt = 1; attempt <= AZ_IOT_SU_CHANNEL_MAX_SESSION_RETRIES + 1u; ++attempt)
  {
    /* Expire the connection client's pacing of user-held provisioning
     * sessions. That ladder spaces out the next session after a loss; this
     * test is about the channel's bound on how many of those the OPERATION is
     * worth, so the wait is skipped rather than slept through. The pacing
     * itself is covered by az_iot_tests_connection_dps.
     *
     * Asserted not-blocked because a spent ladder would refuse outright and
     * the loop would stall on a cause that is not what is under test. */
    fx->client.dps_user_retry._internal.due_ms = 0;
    assert_false(fx->client.dps_user_retry_blocked);

    /* A session, a request on it, and then the session goes away. */
    assert_int_equal(
        fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
        AZ_IOT_ERR_NOT_CONNECTED);
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    (void)drive_existing_session(fx);
    assert_int_equal(
        fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);

    /* The session dies under the outstanding request: a transport drop, which
     * kills it no matter who holds an interest. */
    az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
    assert_non_null(m);
    assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
    (void)az_iot_connection_client_do_work(&fx->client, 0);
    assert_false(az_iot_connection_client__dps_session_ready(&fx->client));

    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    assert_int_equal(fx->result_count, attempt);
    assert_int_equal(fx->last_result, AZ_IOT_ERR_NOT_CONNECTED);

    if (attempt <= AZ_IOT_SU_CHANNEL_MAX_SESSION_RETRIES)
    {
      assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);
      assert_int_equal(fx->channel_state.session_loss_attempts, attempt);
      /* Nothing defers the next attempt here: the retry is available at once,
       * and the pacing comes from the connection client. */
      assert_int_equal(
          fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
          AZ_IOT_ERR_NOT_CONNECTED);
    }
    else
    {
      /* Exhausted: abandoned, not retried, and the count starts over. */
      assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
      assert_int_equal(fx->channel_state.session_loss_attempts, 0);
      assert_int_equal(fx->channel_state.session_demand, 0);
    }
  }
}

/* An abandoned operation takes its demand with it. `had_work` is captured
 * before the loss is processed, so acting on it afterwards would open a session
 * for an operation that has just been given up on -- the loop the bound exists
 * to end. */
static void abandoning_an_operation_does_not_reopen_a_session(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;

  /* One loss short of the bound, so the next one abandons. */
  fx->channel_state.session_loss_attempts = AZ_IOT_SU_CHANNEL_MAX_SESSION_RETRIES;

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  (void)drive_existing_session(fx);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);

  az_iot_mock_mqtt_client* m = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(m);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));

  /* The tick that abandons must not also ask for a session. Asserted on
   * dps_mqtt, not on session_ready: ensure() answers BUSY while a session it
   * just started comes up, so "not ready" would pass either way. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_FATAL);
  assert_int_equal(fx->channel_state.session_demand, 0);
  assert_null(fx->client.dps_mqtt);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));
}

/* An answered operation is proof the session works, so the run of losses that
 * armed the bound is over. Without this a device that loses a session now and
 * then, months apart, eventually abandons an operation for no reason. */
static void an_answered_operation_clears_the_retry_count(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  fx->channel_state.session_loss_attempts = AZ_IOT_SU_CHANNEL_MAX_SESSION_RETRIES - 1;

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));

  assert_int_equal(fx->last_result, AZ_IOT_OK);
  assert_int_equal(fx->channel_state.session_loss_attempts, 0);
}

/* The channel's seat in the connection-state registry: taken at open, returned
 * at close. The entry points at the channel, so one left behind is a call into
 * freed storage on the next transition. */
/** @brief Occupies a feature-observer entry. */
static void ignore_feature_event(const az_iot_connection_feature_event* event, void* user_ctx)
{
  (void)event;
  (void)user_ctx;
}

static bool channel_observes_state(const fixture* fx)
{
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS; ++i)
  {
    if (fx->client.feature_observers[i].cb != NULL
        && fx->client.feature_observers[i].user_ctx == &fx->channel_state)
    {
      return true;
    }
  }
  return false;
}

static void the_channel_takes_and_returns_a_state_observer_seat(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_false(channel_observes_state(fx));

  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  assert_true(channel_observes_state(fx));

  fx->channel.vtable->close(fx->channel.ctx);
  assert_false(channel_observes_state(fx));

  /* More bind/unbind cycles than the pool has seats: none leak. */
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS + 2u; ++i)
  {
    assert_int_equal(
        fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
    fx->channel.vtable->close(fx->channel.ctx);
  }
  assert_false(channel_observes_state(fx));
}

/* Without a seat the channel cannot see its session being replaced, so the
 * binding is refused rather than made silently unreliable. */
static void a_full_observer_pool_refuses_the_bind(void** state)
{
  fixture* fx = (fixture*)*state;
  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS; ++i)
  {
    fx->client.feature_observers[i].cb = ignore_feature_event;
    fx->client.feature_observers[i].user_ctx = &fx->log;
    fx->client.feature_observers[i].events = AZ_IOT_CONNECTION_FEATURE_EVENT_STATE;
  }

  assert_int_equal(
      fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  /* Nothing else it took is left behind. */
  assert_false(fx->client.dps_session_wanted);
  assert_int_equal(fx->client.dps_hold_count, 0);

  memset(
      fx->client.feature_observers,
      0,
      AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS
          * sizeof(*fx->client.feature_observers));
}

/* The session a request rode can be replaced between two channel ticks: the
 * application recovers with close() + open() and pumps the connection until
 * the new session is up. Polling "is a session ready?" then reads true
 * throughout, so the lost request was never retired and the channel answered
 * BUSY for the life of the binding. */
static void a_request_lost_to_a_replaced_session_is_reported(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);

  /* Replaced with no channel tick in between. */
  assert_int_equal(az_iot_connection_client_close(&fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&fx->client), AZ_IOT_OK);
  az_iot_mock_mqtt_client* new_m = drive_existing_session(fx);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_int_equal(fx->result_count, 0);

  /* The loss is reported, as for any other session that went away. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_int_equal(fx->result_count, 1);
  assert_int_equal(fx->last_result, AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->last_action, AZ_IOT_SU_ERROR_ACTION_RETRY);

  /* And the channel is free again: the retry goes out on the new session. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(new_m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_non_null(strstr(pub->topic, "deviceupdate"));
}

/* Same replacement, after the check on the first session completed. The next
 * session needs its own check, so it must be held -- and the hold has to be in
 * place before that session's SUBACK, which can arrive before the channel's
 * next tick. */
static void a_replaced_session_is_held_for_its_own_check(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));
  assert_int_equal(fx->client.dps_hold_count, 0);

  assert_int_equal(az_iot_connection_client_close(&fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&fx->client), AZ_IOT_OK);
  (void)drive_existing_session(fx);

  assert_int_equal(fx->client.dps_hold_count, 1);
  assert_true(az_iot_connection_client__dps_hold_is_active(&fx->client));
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_HOLD);
}

/* The teardown that ends a failed registration is announced while the phase
 * still refuses a hold, so the hold for the next session is taken when that
 * session starts -- still before its SUBACK, and without a channel tick. */
static void a_session_after_a_failed_registration_is_held_for_its_check(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);

  assert_true(inject(
      fx,
      m,
      "$dps/registrations/res/401/?$rid=1",
      "{\"errorCode\":401002,\"message\":\"unauthorized\"}"));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(fx->client.dps_hold_count, 0);

  assert_int_equal(az_iot_connection_client_close(&fx->client), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&fx->client), AZ_IOT_OK);
  (void)drive_existing_session(fx);

  assert_int_equal(fx->client.dps_hold_count, 1);
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_HOLD);
}

/* Binding from inside a connection-state callback: the registry refuses a new
 * seat mid-dispatch, so the bind succeeds without one and the seat is taken on
 * the channel's next entry. */
static fixture* g_bind_from_observer_fx;
static az_iot_result g_bind_from_observer_result;
static az_iot_result g_request_from_observer_result;

static void bind_channel_on_dps_connecting(
    const az_iot_connection_state_event* event,
    void* user_ctx)
{
  (void)user_ctx;
  if (g_bind_from_observer_fx != NULL && event->scope == AZ_IOT_CONN_SCOPE_DPS
      && event->state == AZ_IOT_CONN_STATE_CONNECTING)
  {
    fixture* fx = g_bind_from_observer_fx;
    g_bind_from_observer_fx = NULL;
    g_bind_from_observer_result
        = fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx);
    g_request_from_observer_result
        = fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE);
  }
}

static void binding_from_a_state_observer_takes_the_seat_later(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(
          &fx->client, bind_channel_on_dps_connecting, NULL),
      AZ_IOT_OK);

  g_bind_from_observer_fx = fx;
  g_bind_from_observer_result = AZ_IOT_ERR_INTERNAL;
  assert_int_equal(az_iot_connection_client_open(&fx->client), AZ_IOT_OK);
  assert_null(g_bind_from_observer_fx);
  assert_int_equal(g_bind_from_observer_result, AZ_IOT_OK);
  /* No seat yet, so nothing goes out: a replaced session would be invisible. */
  assert_int_equal(g_request_from_observer_result, AZ_IOT_ERR_BUSY);
  assert_false(channel_observes_state(fx));

  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_true(channel_observes_state(fx));
  assert_int_equal(
      fx->channel_state.conn_state[AZ_IOT_CONN_SCOPE_DPS], AZ_IOT_CONN_STATE_CONNECTING);

  assert_int_equal(
      az_iot_connection_client_remove_state_observer(
          &fx->client, bind_channel_on_dps_connecting, NULL),
      AZ_IOT_OK);
}

/* The deferred seat is not guaranteed: the pool can fill before the channel's
 * next entry. Operations are then refused, as the bind would have been, until
 * a seat frees up. */
static void a_deferred_seat_refused_by_a_full_pool_refuses_operations(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client_add_state_observer(
          &fx->client, bind_channel_on_dps_connecting, NULL),
      AZ_IOT_OK);

  g_bind_from_observer_fx = fx;
  g_bind_from_observer_result = AZ_IOT_ERR_INTERNAL;
  assert_int_equal(az_iot_connection_client_open(&fx->client), AZ_IOT_OK);
  assert_int_equal(g_bind_from_observer_result, AZ_IOT_OK);
  assert_false(channel_observes_state(fx));

  for (size_t i = 0; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS; ++i)
  {
    fx->client.feature_observers[i].cb = ignore_feature_event;
    fx->client.feature_observers[i].user_ctx = &fx->log;
    fx->client.feature_observers[i].events = AZ_IOT_CONNECTION_FEATURE_EVENT_STATE;
  }

  az_iot_su_report report = { 0 };
  report.workflow_id = "wf-1";
  report.extended_result_codes = "00000000";
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_false(channel_observes_state(fx));

  /* A seat frees up: the next entry takes it. */
  memset(&fx->client.feature_observers[0], 0, sizeof(fx->client.feature_observers[0]));
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_true(channel_observes_state(fx));

  for (size_t i = 1; i < AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_OBSERVERS; ++i)
  {
    memset(&fx->client.feature_observers[i], 0, sizeof(fx->client.feature_observers[i]));
  }
  assert_int_equal(
      az_iot_connection_client_remove_state_observer(
          &fx->client, bind_channel_on_dps_connecting, NULL),
      AZ_IOT_OK);
}

/* The channel rides the provisioning session, and the hub session waits while
 * it is up: the session kept across registration serves the channel's next
 * operation. Once it is gone a hub fault matters: the connection client will
 * not open another session until close(), so the channel does not ask. */
static void a_hub_fault_after_the_kept_session_ends_stops_the_channel(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  /* The check completes and the device registers; the channel's interest
   * keeps the session, so the hub waits. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(inject(fx, m, "$dps/registrations/res/200/?$rid=1", k_assigned_body));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_null(fx->client.active_client);
  assert_ptr_equal(az_iot_mock_mqtt_adapter_last_client(), m);

  /* The kept session serves the next operation at once. */
  size_t results = fx->result_count;
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE), AZ_IOT_OK);
  last_rid(m, rid, sizeof(rid));
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateAvailable\":false}"));
  assert_int_equal(fx->result_count, results + 1u);
  assert_int_equal(fx->last_result, AZ_IOT_OK);

  /* No work left: the session ends and the hub starts; it fails, and with
   * retries disabled it settles in FAULTED. */
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_false(fx->client.dps_session_wanted);
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_null(fx->client.dps_mqtt);
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(hub);
  assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_ERR_TIMEOUT));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->client, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(fx->channel_state.conn_state[AZ_IOT_CONN_SCOPE_HUB], AZ_IOT_CONN_STATE_FAULTED);

  /* The connection client refuses a new session from here, and the channel
   * does not ask. */
  assert_false(az_iot_connection_client__dps_session_ready(&fx->client));
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel_state.session_demand, 0);
  assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  assert_null(fx->client.dps_mqtt);
  assert_false(fx->client.dps_session_wanted);
}

/* Counts the channel's "could not obtain a provisioning session" line. */
static su_log_capture g_ensure_log;

static void count_ensure_failures(void)
{
  memset(&g_ensure_log, 0, sizeof(g_ensure_log));
  static az_iot_log_sink sink;
  sink.sink = su_log_sink;
  sink.user_ctx = &g_ensure_log;
  sink.min_level = AZ_IOT_LOG_LEVEL_TRACE;
  az_iot_log_set_global_sink(&sink);
}

/* Registration fails with retries disabled: DPS settles in FAULTED. A
 * provisioning session cannot be had from there, so the channel stops asking
 * for one instead of being refused -- and logging the refusal -- on every tick.
 * close() is the exit, and the demand returns with it. */
static void a_settled_fault_stops_the_channel_asking_for_a_session(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);

  /* The check completes, the hold is released and registration goes out. */
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE),
      AZ_IOT_OK);
  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char topic[256];
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, "{\"updateMetadata\":null}"));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);

  /* The service rejects the registration. The fixture's policy is zeroed, so
   * retries are disabled and the fault settles. */
  assert_true(inject(
      fx,
      m,
      "$dps/registrations/res/401/?$rid=1",
      "{\"errorCode\":401002,\"message\":\"unauthorized\"}"));
  (void)az_iot_connection_client_do_work(&fx->client, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_null(fx->client.dps_mqtt);

  count_ensure_failures();
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel_state.session_demand, 0);
  for (int i = 0; i < 5; ++i)
  {
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
  }
  assert_int_equal(g_ensure_log.count, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->client, AZ_IOT_CONN_SCOPE_DPS),
      AZ_IOT_CONN_STATE_FAULTED);
  az_iot_log_set_global_sink(NULL);

  /* close() leaves the fault; a refused operation asks for a session again. */
  assert_int_equal(az_iot_connection_client_close(&fx->client), AZ_IOT_OK);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_not_equal(fx->channel_state.session_demand, 0);
}

/* A channel bound to a connection that has ALREADY faulted learns it from the
 * scoped getter: it will never see the transition. */
static void a_channel_bound_after_a_fault_starts_settled(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->client.state[AZ_IOT_CONN_SCOPE_DPS] = AZ_IOT_CONN_STATE_FAULTED;
  fx->client.dps_phase = AZ_IOT_DPS_PHASE_DONE;

  assert_int_equal(fx->channel.vtable->open(fx->channel.ctx, on_update, on_result, fx), AZ_IOT_OK);
  assert_int_equal(
      fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
      AZ_IOT_ERR_NOT_CONNECTED);
  assert_int_equal(fx->channel_state.session_demand, 0);

  fx->client.state[AZ_IOT_CONN_SCOPE_DPS] = AZ_IOT_CONN_STATE_IDLE;
}

/* An application may destroy the software updates client from its own state observer. The
 * channel's seat must be returned there too, or the rest of that dispatch -- and
 * every later one -- calls into the storage being released. Run under ASan in
 * CI; fails there as a use-after-free if the seat is left behind. */
static fixture* g_close_from_observer_fx;

static void close_channel_on_dps_idle(const az_iot_connection_state_event* event, void* user_ctx)
{
  (void)user_ctx;
  if (g_close_from_observer_fx != NULL && event->scope == AZ_IOT_CONN_SCOPE_DPS
      && event->state == AZ_IOT_CONN_STATE_IDLE)
  {
    fixture* fx = g_close_from_observer_fx;
    g_close_from_observer_fx = NULL;
    fx->channel.vtable->close(fx->channel.ctx);
  }
}

static void closing_the_channel_from_a_state_observer_returns_the_seat(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  assert_true(channel_observes_state(fx));
  assert_int_equal(
      az_iot_connection_client_add_state_observer(&fx->client, close_channel_on_dps_idle, NULL),
      AZ_IOT_OK);

  g_close_from_observer_fx = fx;
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(m));
  (void)az_iot_connection_client_do_work(&fx->client, 0);

  assert_null(g_close_from_observer_fx);
  assert_false(channel_observes_state(fx));
  assert_int_equal(
      az_iot_connection_client_remove_state_observer(&fx->client, close_channel_on_dps_idle, NULL),
      AZ_IOT_OK);
}

static int setup_error_case(void** state)
{
  const su_error_case* row = (const su_error_case*)*state;
  int result = setup(state);
  fixture* fx = (fixture*)*state;
  fx->error_case = row;
  fx->client.opts.dps_hold_timeout_ms = 60000;
  return result;
}

static void catalog_send(fixture* fx, az_iot_su_operation operation)
{
  if (operation == AZ_IOT_SU_OP_REPORT_STATUS)
  {
    az_iot_su_report report = { 0 };
    report.workflow_id = "catalog-workflow";
    report.outcome = AZ_IOT_SU_OUTCOME_FAILED;
    report.failure_origin = AZ_IOT_SU_FAILURE_ORIGIN_DEVICE;
    report.result_code = -7;
    report.extended_result_codes = "0000000A";
    report.result_details = "catalog failure";
    assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_OK);
  }
  else
  {
    assert_int_equal(fx->channel.vtable->request_update(fx->channel.ctx, operation), AZ_IOT_OK);
  }
}

static void catalog_channel_error(void** state)
{
  fixture* fx = (fixture*)*state;
  const su_error_case* row = fx->error_case;
  az_iot_mock_mqtt_client* m = open_and_bind(fx);
  memcpy(fx->channel_state.agent_info_etag, "cached-agent", sizeof("cached-agent"));
  memcpy(fx->channel_state.service_config_etag, "cached-config", sizeof("cached-config"));
  catalog_send(fx, row->operation);

  char rid[64];
  last_rid(m, rid, sizeof(rid));
  char body[512];
  (void)su_error_body_build(row, body, sizeof(body));
  char topic[256];
  int n = snprintf(
      topic,
      sizeof(topic),
      "$dps/registrations/res/%d/?$rid=%s%s",
      (int)row->status,
      rid,
      row->query);
  assert_true(n > 0 && (size_t)n < sizeof(topic));
  assert_true(inject(fx, m, "$dps/registrations/res/200/?$rid=su999999", ""));
  assert_int_equal(fx->result_count, 0);
  assert_true(fx->channel_state.request_pending);
  assert_string_equal(fx->channel_state.pending_rid, rid);

  uint64_t before = az_iot_time_mono_ms();
  assert_true(inject(fx, m, topic, body));
  assert_int_equal(fx->result_count, 1);
  assert_int_equal(fx->last_op, row->operation);
  assert_int_equal(fx->last_result, AZ_IOT_ERR_DPS);
  assert_int_equal(fx->last_action, row->action);
  assert_int_equal(fx->last_error_code, row->numeric);
  assert_string_equal(fx->last_error_text, row->code);
  assert_string_equal(fx->last_tracking_id, row->shape == SU_ERROR_BODYLESS ? "" : "catalog-track");
  assert_int_equal(fx->last_retry_after_ms, row->delay_ms);
  assert_true(fx->service_error_strings_were_non_null);
  assert_false(fx->channel_state.request_pending);
  assert_int_equal(fx->update_count, 0);

  bool corrective = row->action == AZ_IOT_SU_ERROR_ACTION_RESEND_AGENT_INFO;
  assert_string_equal(fx->channel_state.agent_info_etag, corrective ? "" : "cached-agent");
  assert_string_equal(fx->channel_state.service_config_etag, corrective ? "" : "cached-config");
  uint8_t saved[AZ_IOT_SU_CHANNEL_STATE_MAX_SIZE];
  size_t saved_len = 999;
  assert_int_equal(
      fx->channel.vtable->save_state(fx->channel.ctx, saved, sizeof(saved), &saved_len), AZ_IOT_OK);
  assert_true(corrective ? saved_len == 0 : saved_len > 0);

  assert_true(inject(fx, m, topic, body));
  assert_int_equal(fx->result_count, 1);
  bool terminal = row->action == AZ_IOT_SU_ERROR_ACTION_FATAL
      || row->action == AZ_IOT_SU_ERROR_ACTION_PROCEED
      || (row->action == AZ_IOT_SU_ERROR_ACTION_RETRY_NEXT_CHECK && row->delay_ms == 0);
  if (terminal && row->operation != AZ_IOT_SU_OP_REPORT_STATUS)
  {
    assert_int_equal(fx->client.dps_hold_count, 0);
    assert_int_equal(fx->channel.vtable->do_work(fx->channel.ctx), AZ_IOT_OK);
    assert_int_equal(az_iot_connection_client_do_work(&fx->client, 0), AZ_IOT_OK);
    assert_int_equal(fx->client.dps_phase, AZ_IOT_DPS_PHASE_REGISTERING);
    assert_true(inject(fx, m, "$dps/registrations/res/200/?$rid=1", k_assigned_body));
    assert_false(az_iot_test_saw_state(&fx->log, AZ_IOT_CONN_STATE_FAULTED));
    return;
  }

  if (row->delay_ms != 0)
  {
    assert_true(fx->channel_state.retry_after_deadline_ms >= before + row->delay_ms);
    assert_true(fx->channel_state.retry_after_deadline_ms <= az_iot_time_mono_ms() + row->delay_ms);
    size_t sent = az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
    assert_int_equal(
        fx->channel.vtable->request_update(fx->channel.ctx, AZ_IOT_SU_OP_GET_UPDATE),
        AZ_IOT_ERR_BUSY);
    az_iot_su_report report = { .workflow_id = "other", .extended_result_codes = "00000000" };
    assert_int_equal(fx->channel.vtable->report(fx->channel.ctx, &report), AZ_IOT_ERR_BUSY);
    assert_int_equal(az_iot_mock_mqtt_client_count_of(m, AZ_IOT_MOCK_CALL_PUBLISH), sent);
    fx->channel_state.retry_after_deadline_ms = az_iot_time_mono_ms();
  }
  else
  {
    assert_int_equal(fx->channel_state.retry_after_deadline_ms, 0);
  }
  catalog_send(fx, row->operation);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(m, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  if (corrective)
  {
    assert_non_null(strstr((const char*)pub->payload, "\"agentInfo\":"));
    assert_non_null(strstr((const char*)pub->payload, "\"agentProfile\":"));
    assert_non_null(strstr((const char*)pub->payload, "\"manufacturer\":\"Contoso\""));
    assert_non_null(strstr((const char*)pub->payload, "\"model\":\"Foobar\""));
    assert_null(strstr((const char*)pub->payload, "Etag"));
  }
  char newer_rid[64];
  last_rid(m, newer_rid, sizeof(newer_rid));
  assert_string_not_equal(newer_rid, rid);
  snprintf(topic, sizeof(topic), "$dps/registrations/res/200/?$rid=%s", rid);
  assert_true(inject(fx, m, topic, ""));
  assert_int_equal(fx->result_count, 1);
  assert_true(fx->channel_state.request_pending);
  assert_string_equal(fx->channel_state.pending_rid, newer_rid);
}

#define SU_REGISTER_CHANNEL_CASE(name, op, code, status, numeric, action, shape, query, delay) \
  { #name, catalog_channel_error, setup_error_case, teardown, (void*)&name },

int main(void)
{
  const struct CMUnitTest tests[] = {
    SU_ERROR_CASES(SU_REGISTER_CHANNEL_CASE) cmocka_unit_test_setup_teardown(
        the_channel_takes_and_returns_a_state_observer_seat, setup, teardown),
    cmocka_unit_test_setup_teardown(a_full_observer_pool_refuses_the_bind, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_lost_to_a_replaced_session_is_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(a_replaced_session_is_held_for_its_own_check, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_after_a_failed_registration_is_held_for_its_check, setup, teardown),
    cmocka_unit_test_setup_teardown(
        binding_from_a_state_observer_takes_the_seat_later, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_deferred_seat_refused_by_a_full_pool_refuses_operations, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_hub_fault_after_the_kept_session_ends_stops_the_channel, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_settled_fault_stops_the_channel_asking_for_a_session, setup, teardown),
    cmocka_unit_test_setup_teardown(a_channel_bound_after_a_fault_starts_settled, setup, teardown),
    cmocka_unit_test_setup_teardown(
        closing_the_channel_from_a_state_observer_returns_the_seat, setup, teardown),
    cmocka_unit_test_setup_teardown(
        invalid_replacements_preserve_channel_state_and_outstanding_body, setup, teardown),
    cmocka_unit_test_setup_teardown(
        channel_property_copy_is_bounded_by_its_storage, setup, teardown),
    cmocka_unit_test_setup_teardown(
        accepted_properties_leave_room_for_the_longest_installed_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        channel_keeps_all_five_custom_properties_and_owns_their_strings, setup, teardown),
    cmocka_unit_test_setup_teardown(
        oversized_cached_etags_are_dropped_from_the_request, setup, teardown),
    cmocka_unit_test_setup_teardown(
        oversized_cached_etags_are_dropped_from_an_onboarding_request, setup, teardown),
    cmocka_unit_test_setup_teardown(etags_round_trip_through_saved_state, setup, teardown),
    cmocka_unit_test_setup_teardown(malformed_saved_state_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        public_replacement_is_atomic_when_properties_do_not_fit, setup, teardown),
    cmocka_unit_test_setup_teardown(
        update_check_body_log_gives_the_smallest_accepted_capacity, setup, teardown),
    cmocka_unit_test_setup_teardown(request_update_publishes_on_the_dps_topic, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_onboarding_route_selects_its_topic_and_sends_the_installed_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_regular_route_selects_its_topic_and_sends_the_installed_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_onboarding_route_omits_the_installed_id_when_nothing_is_installed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_regular_route_omits_the_installed_id_when_nothing_is_installed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_for_a_non_fetch_operation_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_second_request_is_refused_while_one_is_outstanding, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_channel_response_does_not_disturb_provisioning, setup, teardown),
    cmocka_unit_test_setup_teardown(a_late_response_is_consumed_and_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_available_update_is_delivered_to_the_engine, setup, teardown),
    cmocka_unit_test_setup_teardown(an_error_response_reports_an_action, setup, teardown),
    cmocka_unit_test_setup_teardown(the_service_diagnosis_is_forwarded, setup, teardown),
    cmocka_unit_test_setup_teardown(a_prose_service_message_is_forwarded, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_verdict_without_a_response_forwards_an_empty_diagnosis, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_persistent_session_failure_is_logged_once_per_episode,
        setup_without_mqtt_3_1_1,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_lost_session_is_retried_a_bounded_number_of_times, setup, teardown),
    cmocka_unit_test_setup_teardown(an_answered_operation_clears_the_retry_count, setup, teardown),
    cmocka_unit_test_setup_teardown(
        abandoning_an_operation_does_not_reopen_a_session, setup, teardown),
    cmocka_unit_test_setup_teardown(a_report_is_published_and_acknowledged, setup, teardown),
    cmocka_unit_test_setup_teardown(
        registration_does_not_cost_the_channel_its_request, setup, teardown),
    cmocka_unit_test_setup_teardown(updated_device_properties_change_what_is_sent, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_before_the_session_is_ready_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_retry_after_on_the_topic_defers_the_next_request, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failure_without_a_retry_after_defers_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_during_a_delay_does_not_ask_for_a_session, setup, teardown),
    cmocka_unit_test_setup_teardown(a_delay_stops_the_tick_reopening_the_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_channel_holds_registration_so_bootstrap_can_run, setup, teardown),
    cmocka_unit_test_setup_teardown(
        finishing_the_check_releases_the_hold_and_registration_follows, setup, teardown),
    cmocka_unit_test_setup_teardown(cancelling_an_unanswered_fetch_frees_the_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_hold_expires_and_registration_proceeds_anyway, setup, teardown),
    cmocka_unit_test_setup_teardown(without_a_holder_registration_is_not_delayed, setup, teardown),
    cmocka_unit_test_setup_teardown(closing_the_channel_releases_the_hold, setup, teardown),
    cmocka_unit_test_setup_teardown(a_hold_taken_too_late_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_lost_to_teardown_is_reported_on_the_next_tick, setup, teardown),
    cmocka_unit_test_setup_teardown(a_late_bind_still_holds_the_next_session, setup, teardown),
    cmocka_unit_test_setup_teardown(a_retryable_failure_keeps_the_hold, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unavailable_upstream_without_a_delay_releases_the_hold, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unavailable_upstream_with_a_delay_keeps_the_hold, setup, teardown),
    cmocka_unit_test_setup_teardown(the_hold_count_refuses_to_overflow, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_late_bind_defers_operations_to_the_next_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_reprovision_is_held_again_after_a_completed_check, setup, teardown),
    cmocka_unit_test_setup_teardown(closing_ends_the_standing_interest, setup, teardown),
    cmocka_unit_test_setup_teardown(an_operation_after_hold_expiry_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_after_the_exchange_is_refused_not_lost, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_not_linked_response_releases_the_hold_without_retrying, setup, teardown),
    cmocka_unit_test(a_zero_hold_timeout_selects_the_default),
    cmocka_unit_test_setup_teardown(
        a_hold_can_be_reserved_once_provisioning_is_done, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_is_opened_on_demand_after_provisioning, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_without_the_registration_ref_never_registers, setup, teardown),
    cmocka_unit_test_setup_teardown(the_session_closes_when_the_last_user_lets_go, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_session_survives_while_held_and_closes_when_released, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_report_releases_the_session_for_a_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_check_releases_the_session_for_a_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_awaited_report_bounds_the_connection_wait_to_its_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_abandoned_unaccepted_check_drops_its_session_demand, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_lost_with_its_session_keeps_the_session_pacing, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_lost_with_its_session_past_its_deadline_keeps_the_session_pacing, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_request_causes_a_session_to_be_opened, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_satisfied_session_demand_stops_reopening_sessions, setup, teardown),
    cmocka_unit_test_setup_teardown(closing_the_channel_drops_the_session_demand, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_demand_queued_before_the_hold_expires_runs_on_the_kept_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_hub_session_ends_before_the_channel_session_opens, setup, teardown),
    cmocka_unit_test_setup_teardown(an_expired_check_does_not_end_the_hub_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_replaced_unaccepted_check_takes_its_session_demand_with_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_refused_at_send_pauses_and_lets_the_session_go, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_refused_as_too_large_can_be_sent_again_at_once, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_never_ready_ends_as_failed_and_the_hub_resumes, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_pending_check_bounds_the_connection_wait_to_its_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_dps_pump_caps_its_wait_at_the_hold_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(a_bodyless_429_fetch_is_throttled_not_fatal, setup, teardown),
    cmocka_unit_test_setup_teardown(a_bodyless_429_report_is_throttled_not_fatal, setup, teardown),
    cmocka_unit_test_setup_teardown(a_bodyless_503_fetch_is_retryable_not_fatal, setup, teardown),
    cmocka_unit_test_setup_teardown(a_bodyless_503_report_is_retryable_not_fatal, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unparseable_503_body_falls_back_to_the_status, setup, teardown),
    cmocka_unit_test_setup_teardown(a_truncated_503_body_falls_back_to_the_status, setup, teardown),
    cmocka_unit_test_setup_teardown(a_bodyless_4xx_stays_fatal, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_oversized_string_code_still_classifies_by_the_body, setup, teardown),
    cmocka_unit_test_setup_teardown(a_resend_verdict_on_a_full_fetch_is_fatal, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_resend_verdict_with_one_cached_etag_drops_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_resend_verdict_on_a_report_is_fatal_and_keeps_the_etags, setup, teardown),
    cmocka_unit_test_setup_teardown(a_bodyless_409_report_stays_fatal, setup, teardown),
    cmocka_unit_test_setup_teardown(a_typed_body_takes_precedence_over_the_status, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_string_only_body_is_classified_by_code_then_status, setup, teardown),
    cmocka_unit_test_setup_teardown(a_prose_only_503_body_is_retryable, setup, teardown),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
