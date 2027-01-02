// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* MQTT v5 twin client unit tests, driven through the public API and the
 * in-memory mock_mqtt_iface.
 *
 * The mqttv5 twin uses one topic each way -- ih/{device}/srv outbound, dev/twin inbound
 * -- with the message kind in a `type` user property and a protobuf body.
 * Device-initiated exchanges correlate on a per-attempt 16-byte UUID;
 * desired-patch carries none.
 *
 * Bodies are written out as literal protobuf bytes rather than built with the
 * SDK's own encoder, so a test proves the wire format instead of agreeing with
 * whatever the encoder happens to emit. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_log.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"
#include "azure/iot/mqttv5/az_iot_twin_client.h"

#include "internal/connection_client_internal.h"
#include "internal/mono_time.h"
#include "internal/deadline.h"
#include "support/connection_test_harness.h"
#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"
#include "support/subscription_ack.h"

#define TWIN_SRV_TOPIC "ih/ut-device/srv"
#define TWIN_DEV_TOPIC "ih/ut-device/dev/twin"

/* ------------------------------------------------------------------------- */
/* fixtures                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct section_record
{
  uint64_t version;
  char payload[64];
  size_t payload_len;
  bool has_payload;
} section_record;

static void copy_section(const az_iot_mqttv5_twin_section* src, section_record* dst)
{
  dst->version = src->version;
  dst->has_payload = (src->payload != NULL);
  if (src->payload && src->payload_len > 0 && src->payload_len < sizeof(dst->payload))
  {
    memcpy(dst->payload, src->payload, src->payload_len);
    dst->payload[src->payload_len] = '\0';
    dst->payload_len = src->payload_len;
  }
}

typedef struct get_record
{
  bool fired;
  az_iot_result status;
  bool had_twin;
  section_record desired;
  section_record reported;
} get_record;

static void on_get(az_iot_result status, const az_iot_mqttv5_twin_state* twin, void* user_ctx)
{
  get_record* r = (get_record*)user_ctx;
  r->fired = true;
  r->status = status;
  r->had_twin = (twin != NULL);
  if (twin)
  {
    copy_section(&twin->desired, &r->desired);
    copy_section(&twin->reported, &r->reported);
  }
}

typedef struct patch_record
{
  bool fired;
  az_iot_result status;
  bool had_result;
  az_iot_mqttv5_twin_patch_status verdict;
  uint64_t version;
} patch_record;

static void on_patch(
    az_iot_result status,
    const az_iot_mqttv5_twin_patch_result* result,
    void* user_ctx)
{
  patch_record* r = (patch_record*)user_ctx;
  r->fired = true;
  r->status = status;
  r->had_result = (result != NULL);
  if (result)
  {
    r->verdict = result->status;
    r->version = result->version;
  }
}

typedef struct desired_record
{
  bool fired;
  int count;
  int snapshots;
  az_iot_mqttv5_twin_desired_kind kind;
  char payload[64];
  size_t payload_len;
  uint64_t version;
} desired_record;

static void on_desired(
    az_iot_mqttv5_twin_desired_kind kind,
    uint64_t version,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  desired_record* r = (desired_record*)user_ctx;
  r->fired = true;
  r->count++;
  r->kind = kind;
  if (kind == AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT)
  {
    r->snapshots++;
  }
  r->version = version;
  r->payload_len = 0;
  r->payload[0] = '\0';
  if (payload && payload_len > 0 && payload_len < sizeof(r->payload))
  {
    memcpy(r->payload, payload, payload_len);
    r->payload[payload_len] = '\0';
    r->payload_len = payload_len;
  }
}

/* A second distinct handler, so a test can prove set_desired_handler() replaces
 * rather than appends. */
static void on_desired_other(
    az_iot_mqttv5_twin_desired_kind kind,
    uint64_t version,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  on_desired(kind, version, payload, payload_len, user_ctx);
}

typedef struct fixture
{
  az_iot_connection_client conn;
  az_iot_mqttv5_twin_client twin;
  az_iot_mock_mqtt_client* mock;
  uint8_t workspace[AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE];
  az_iot_mqttv5_twin_client_options options;
  uint8_t encode_buffer[256];
  uint8_t desired_patch_buffer[AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_SIZE(8)];
} fixture;

/** @brief Options with the default limits, in @p workspace of the default size. */
static az_iot_mqttv5_twin_client_options default_options(uint8_t* workspace)
{
  az_iot_mqttv5_twin_client_options options = az_iot_mqttv5_twin_client_options_default();
  options.workspace = workspace;
  options.workspace_size = AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE;
  return options;
}

static void init_connection(az_iot_connection_client* conn)
{
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  assert_int_equal(az_iot_test_connection_client_init(conn, &opts), AZ_IOT_OK);
}

static int setup(void** state)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  init_connection(&fx->conn);

  fx->options = default_options(fx->workspace);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);

  *state = fx;
  return 0;
}

/** @brief Re-initialize the twin client with desired updates and a desired patch buffer. */
static void enable_desired_updates(fixture* fx)
{
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  fx->options.desired_updates = true;
  fx->options.desired_patch_buffer = AZ_SPAN_FROM_BUFFER(fx->desired_patch_buffer);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);
}

static int teardown(void** state)
{
  fixture* fx = (fixture*)*state;
  if (fx)
  {
    az_iot_mqttv5_twin_client_deinit(&fx->twin);
    az_iot_test_connection_client_deinit(&fx->conn);
    free(fx);
  }
  return 0;
}

static const az_iot_mock_call* find_subscribe(az_iot_mock_mqtt_client* m, const char* expected)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i);
    if (c->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE && strcmp(c->topic, expected) == 0)
    {
      return c;
    }
  }
  return NULL;
}

static bool is_twin_request(const az_iot_mock_call* c)
{
  return c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->topic, TWIN_SRV_TOPIC) == 0;
}

/* Most recent twin request PUBLISH, or NULL. */
static const az_iot_mock_call* find_twin_request(az_iot_mock_mqtt_client* m)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i - 1);
    if (is_twin_request(c))
    {
      return c;
    }
  }
  return NULL;
}

/* Count the twin publishes so far, so a test can prove nothing new went out. */
static size_t count_twin_publishes(az_iot_mock_mqtt_client* m)
{
  size_t count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i);
    if (is_twin_request(c))
    {
      count++;
    }
  }
  return count;
}

/* open() and CONNACK: the hub stays CONNECTING until the ih/{id}/dev/# SUBACK. */
static void open_to_connack(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->mock);
  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &connack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(az_iot_connection_client__is_connected(&fx->conn));
}

/* SUBACK what the session subscribed: the hub reaches CONNECTED. */
static void finish_connect(fixture* fx)
{
  assert_true(az_iot_test_grant_pending_subscriptions(&fx->conn, fx->mock));
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
}

static void open_to_connected(fixture* fx)
{
  open_to_connack(fx);
  finish_connect(fx);
}

/* Drop the session. The mock client dies with it. */
static void drop_session(fixture* fx)
{
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

/* Bring up a new session, running @p before_connected (if any) between CONNACK and CONNECTED. */
static void reopen_hooked(fixture* fx, void (*before_connected)(fixture* fx))
{
  open_to_connack(fx);
  if (before_connected != NULL)
  {
    before_connected(fx);
  }
  finish_connect(fx);
}

/* Drop the session and bring up a new one. */
static void reconnect(fixture* fx)
{
  drop_session(fx);
  reopen_hooked(fx, NULL);
}

/* Deliver an inbound twin message: @p type in the `type` user property, @p corr
 * as Correlation Data. */
static void queue_twin_on(
    fixture* fx,
    const char* topic,
    const char* type,
    const uint8_t* corr,
    size_t corr_len,
    const uint8_t* payload,
    size_t payload_len)
{
  /* `type` comes after 20 other properties, past any fixed array an adapter
   * used to hold, so every case here also proves it is found there. */
  /* Static: the mock keeps the property array, not a copy, until the event is delivered. */
  static az_iot_mqtt_user_property props[21];
  for (size_t i = 0; i < 20; ++i)
  {
    props[i].key = "filler";
    props[i].value = "x";
  }
  props[20].key = "type";
  props[20].value = type;
  az_iot_mqtt_message msg;
  memset(&msg, 0, sizeof(msg));
  msg.topic = topic;
  msg.payload = payload;
  msg.payload_len = payload_len;
  msg.correlation_data = corr;
  msg.correlation_data_len = corr_len;
  msg.content_type = "application/protobuf";
  msg.qos = AZ_IOT_MQTT_QOS_0;
  msg.user_properties = az_iot_mqtt_user_properties_from_array(props, type != NULL ? 21 : 20);
  az_iot_mqtt_event evt;
  memset(&evt, 0, sizeof(evt));
  evt.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  evt.message = &msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &evt));
}

/* Queue a twin message and pump it. */
static void inject_twin_on(
    fixture* fx,
    const char* topic,
    const char* type,
    const uint8_t* corr,
    size_t corr_len,
    const uint8_t* payload,
    size_t payload_len)
{
  queue_twin_on(fx, topic, type, corr, corr_len, payload, payload_len);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

static void inject_twin(
    fixture* fx,
    const char* type,
    const uint8_t* corr,
    const uint8_t* payload,
    size_t payload_len)
{
  inject_twin_on(fx, TWIN_DEV_TOPIC, type, corr, corr ? 16u : 0u, payload, payload_len);
}

/* Issue a GET and return the correlation id it published under. */
static void issue_get(fixture* fx, get_record* rec, uint8_t out_corr[16])
{
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, rec), AZ_IOT_OK);
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  assert_int_equal(pub->correlation_data_len, 16);
  memcpy(out_corr, pub->correlation_data, 16);
}

/* Answer an application GET with @p desired and @p reported as the service's versions. */
static void learn_versions_from_a_get(fixture* fx, uint8_t desired, uint8_t reported)
{
  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  /* TwinGetResponse { 1: desired_version, 2: reported_version } */
  const uint8_t body[] = { 0x08, desired, 0x10, reported };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
}

/* Connect, then learn @p desired and @p reported from a GET. */
static void open_to_connected_with_versions(fixture* fx, uint8_t desired, uint8_t reported)
{
  open_to_connected(fx);
  learn_versions_from_a_get(fx, desired, reported);
}

/** @brief End the application time limit of every waiting GET, without the clock. */
static void expire_get_waiters(fixture* fx)
{
  for (size_t i = 0; i < fx->twin._internal.max_pending_requests; ++i)
  {
    if (fx->twin._internal.waiters[i].in_use)
    {
      az_iot_deadline__expire_now(&fx->twin._internal.waiters[i].deadline);
    }
  }
}

/** @brief End the resend timeout (twin spec 4.6) of each twin request on the wire. */
static void expire_wire_request_timeouts(fixture* fx)
{
  if (fx->twin._internal.get.live)
  {
    az_iot_deadline__expire_now(&fx->twin._internal.get.resend_deadline);
  }
  if (fx->twin._internal.patch.live)
  {
    az_iot_deadline__expire_now(&fx->twin._internal.patch.resend_deadline);
  }
}

/** @brief End every twin time limit: the GET waiters' and the wire requests'. */
static void expire_held_twin_requests(fixture* fx)
{
  expire_get_waiters(fx);
  expire_wire_request_timeouts(fx);
}

/* ------------------------------------------------------------------------- */
/* topic binding                                                             */
/* ------------------------------------------------------------------------- */

static void init_subscribes_no_per_feature_twin_filter(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* The inbound twin topic is a strict subset of ih/ut-device/dev/#, which the
   * connection client already holds, so mqttv5 registers nothing of its own.
   * Messages still route by dispatch prefix -- see the tests below. */
  assert_non_null(find_subscribe(fx->mock, "ih/ut-device/dev/#"));
  assert_null(find_subscribe(fx->mock, TWIN_DEV_TOPIC));
}

/* ------------------------------------------------------------------------- */
/* get                                                                       */
/* ------------------------------------------------------------------------- */

/* The GET goes to the single service topic as a protobuf TwinGet, at QoS 0,
 * with its kind in the `type` user property and a 16-byte correlation id. */
static void get_publishes_a_conformant_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);

  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  assert_int_equal(pub->qos, AZ_IOT_MQTT_QOS_0);
  assert_string_equal(pub->user_type, "twin-get:1");
  assert_string_equal(pub->content_type, "application/protobuf");
  assert_int_equal(pub->correlation_data_len, 16);

  /* TwinGet { 1: sections = BOTH }. */
  const uint8_t expect[] = { 0x08, 0x03 };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* The correlation id is a fresh UUID per GET on the wire, not a counter: a late answer to an
 * earlier GET must not complete a later one. */
static void each_request_carries_a_distinct_correlation_id(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record first = { 0 };
  uint8_t corr_a[16];
  issue_get(fx, &first, corr_a);
  const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "twin-get-response:1", corr_a, body, sizeof(body));
  assert_true(first.fired);

  get_record second = { 0 };
  uint8_t corr_b[16];
  issue_get(fx, &second, corr_b);
  assert_memory_not_equal(corr_a, corr_b, sizeof(corr_a));

  /* It is also a well-formed v4 UUID, which is what the service expects. */
  assert_int_equal(corr_a[6] & 0xF0, 0x40);
  assert_int_equal(corr_a[8] & 0xC0, 0x80);
}

/* The response is correlated by the request's UUID and decoded into the two
 * sections, each with its authoritative version. */
static void get_response_decodes_both_sections(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  /* TwinGetResponse { 1: desired_version=7, 2: reported_version=9,
   *                   3: desired_payload, 4: reported_payload } */
  const uint8_t body[] = {
    0x08, 0x07, 0x10, 0x09, 0x1A, 0x07, '{', '"', 'd', '"', ':',
    '1',  '}',  0x22, 0x07, '{',  '"',  'r', '"', ':', '2', '}',
  };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
  assert_true(rec.had_twin);
  assert_int_equal(rec.desired.version, 7);
  assert_int_equal(rec.reported.version, 9);
  assert_string_equal(rec.desired.payload, "{\"d\":1}");
  assert_string_equal(rec.reported.payload, "{\"r\":2}");
}

/* A section the service omitted comes back with its version but a NULL payload:
 * that is how an if-not-match hit is reported, and it must be distinguishable
 * from an empty payload. */
static void a_get_response_may_omit_a_section_payload(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  /* TwinGetResponse { 1: desired_version=4, 2: reported_version=5 } */
  const uint8_t body[] = { 0x08, 0x04, 0x10, 0x05 };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_int_equal(rec.desired.version, 4);
  assert_int_equal(rec.reported.version, 5);
  assert_false(rec.desired.has_payload);
  assert_false(rec.reported.has_payload);
}

/* A field the SDK does not know must be skipped, not abandoned, or a later
 * service-side schema addition would hide every field behind it. */
static void a_get_response_skips_unknown_fields(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  const uint8_t body[] = {
    0x08, 0x07, /* f1 desired_version = 7                */
    0x2A, 0x03, 'a', 'b', 'c', /* f5 length-delimited, unknown           */
    0x35, 1,    2,   3,   4, /* f6 32-bit, unknown                     */
    0x10, 0x09, /* f2 reported_version = 9                */
  };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_int_equal(rec.desired.version, 7);
  assert_int_equal(rec.reported.version, 9);
}

/* A response whose correlation data belongs to no pending request is dropped. */
static void a_response_with_unknown_correlation_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  uint8_t wrong[16];
  memset(wrong, 0xAB, sizeof(wrong));
  const uint8_t body[] = { 0x08, 0x07 };
  inject_twin(fx, "twin-get-response:1", wrong, body, sizeof(body));

  assert_false(rec.fired);
}

/* Correlation data is the only thing tying a response to its request, so a
 * message without it cannot be attributed and is dropped. */
static void a_response_without_correlation_data_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  const uint8_t body[] = { 0x08, 0x07 };
  inject_twin(fx, "twin-get-response:1", NULL, body, sizeof(body));

  assert_false(rec.fired);
}

/* Correlation data of the wrong width is not one of ours, however its bytes
 * begin. */
static void correlation_data_of_the_wrong_length_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  /* The right bytes, one short. */
  inject_twin_on(fx, TWIN_DEV_TOPIC, "twin-get-response:1", corr, 15u, NULL, 0);

  assert_false(rec.fired);
}

/* A message correlating to a pending request that cannot be read as its answer
 * -- no type, an unknown type, or the other request kind -- must release the
 * slot rather than strand it. The service sends one answer per request, so
 * waiting for a better one would hold the slot until the session ends, and
 * AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS of these would wedge the client. */
static void a_response_with_an_unusable_type_releases_the_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  inject_twin(fx, "who-knows:1", corr, NULL, 0);

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_PROTOCOL);
  assert_false(rec.had_twin);
}

/* A `type` value shorter than the names it is compared against must not be
 * read past its terminator. strncmp stops at the first difference, so the
 * one-past check only runs when the whole prefix matched -- but the value comes
 * from the broker, so the boundary is pinned here and the suite runs under
 * ASan in CI. */
static void a_short_type_value_is_handled(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  inject_twin(fx, "g", corr, NULL, 0);

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_PROTOCOL);
}

/* The schema version is pinned, not skipped. A future "get-response:2" is a
 * message this SDK does not know how to read; accepting it as v1 would complete
 * a live request from fields that may have been redefined. */
static void a_response_with_an_unsupported_schema_version_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  const uint8_t body[] = { 0x08, 0x07, 0x10, 0x09 };
  inject_twin(fx, "get-response:2", corr, body, sizeof(body));

  /* Not decoded as v1; the slot is released as a protocol error instead. */
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_PROTOCOL);
  assert_false(rec.had_twin);
}

/* A section the service sent as explicitly empty is an update to empty, and
 * must stay distinguishable from one it omitted for an if-not-match hit. */
static void an_explicitly_empty_section_payload_is_present(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  /* TwinGetResponse { 1: desired_version=4, 2: reported_version=5,
   *                   3: desired_payload = "" }  -- field 3 present, empty. */
  const uint8_t body[] = { 0x08, 0x04, 0x10, 0x05, 0x1A, 0x00 };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_true(rec.desired.has_payload); /* present */
  assert_int_equal(rec.desired.payload_len, 0); /* and empty */
  assert_false(rec.reported.has_payload); /* omitted entirely */
}

static void a_response_without_a_type_releases_the_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  inject_twin(fx, NULL, corr, NULL, 0);

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_PROTOCOL);
}

/* A patch response quoting a GET's correlation id answers no question the slot
 * asked, so it releases it as a protocol error rather than reporting a patch
 * verdict to a GET caller. */
static void a_patch_response_does_not_satisfy_a_get_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "twin-reported-patch-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_PROTOCOL);
}

/* Dispatch matches by prefix, so a message published below the twin topic is
 * delivered here; nothing lives below it in the protocol, so it is dropped. */
static void a_message_on_a_longer_topic_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  const uint8_t body[] = { 0x08, 0x07 };
  inject_twin_on(fx, TWIN_DEV_TOPIC "/extra", "twin-get-response:1", corr, 16u, body, sizeof(body));

  assert_false(rec.fired);
}

static void get_rejects_a_null_client(void** state)
{
  (void)state;
  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(NULL, on_get, &rec), AZ_IOT_ERR_INVALID_ARG);
}

/* Before the connection resolves there is no device id, so the topic cannot be
 * built and the request is refused rather than published somewhere wrong. */
static void get_before_the_device_id_is_assigned_is_refused(void** state)
{
  (void)state;

  az_iot_connection_client_options opts = { 0 };
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  az_iot_connection_client conn;
  assert_int_equal(az_iot_test_connection_client_init(&conn, &opts), AZ_IOT_OK);

  static uint8_t workspace[AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE];
  const az_iot_mqttv5_twin_client_options options = default_options(workspace);
  az_iot_mqttv5_twin_client twin;
  assert_int_equal(az_iot_mqttv5_twin_client_init(&twin, &conn, &options), AZ_IOT_OK);

  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&twin, on_get, &rec), AZ_IOT_ERR_NOT_CONNECTED);

  az_iot_mqttv5_twin_client_deinit(&twin);
  az_iot_test_connection_client_deinit(&conn);
}

static void get_with_a_full_pending_table_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record recs[AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS];
  memset(recs, 0, sizeof(recs));
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &recs[i]), AZ_IOT_OK);
  }

  get_record overflow = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &overflow), AZ_IOT_ERR_NOT_SUPPORTED);
}

#define TWIN_GET_TYPE "twin-get:1"
#define TWIN_PATCH_TYPE "twin-reported-patch:1"

static const az_iot_mock_call* last_get(fixture* fx);
static size_t count_gets(fixture* fx);

/* Most recent twin publish of @p type on the current session's client, or NULL. */
static const az_iot_mock_call* last_publish_of(fixture* fx, const char* type)
{
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i - 1);
    if (is_twin_request(c) && strcmp(c->user_type, type) == 0)
    {
      return c;
    }
  }
  return NULL;
}

/* Twin publishes of @p type on the current session's client, refused ones included. */
static size_t count_publishes_of(fixture* fx, const char* type)
{
  size_t count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i);
    if (is_twin_request(c) && strcmp(c->user_type, type) == 0)
    {
      count++;
    }
  }
  return count;
}

/* Copy the 16-byte correlation data of @p call to @p out. */
static void copy_correlation(const az_iot_mock_call* call, uint8_t out[16])
{
  assert_non_null(call);
  assert_int_equal(call->correlation_data_len, 16);
  memcpy(out, call->correlation_data, 16);
}

static const uint8_t k_patch[] = "{\"x\":1}";

/* Make the reported patch {"x":1}. */
static void make_patch(fixture* fx, patch_record* rec)
{
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, k_patch, sizeof(k_patch) - 1, on_patch, rec),
      AZ_IOT_OK);
}

/* The last patch publish is {"x":1} with @p if_match: ReportedPatch { 2: payload, 1: if_match },
 * field 1 after the payload, which stays where it was framed. */
static void assert_last_patch_is(fixture* fx, uint8_t if_match)
{
  const az_iot_mock_call* pub = last_publish_of(fx, TWIN_PATCH_TYPE);
  assert_non_null(pub);
  uint8_t expect[] = { 0x12, 0x07, '{', '"', 'x', '"', ':', '1', '}', 0x08, 0x00 };
  expect[10] = if_match;
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* Answer the last patch with ReportedPatchResponse { 1: result, 2: version }. */
static void answer_last_patch(fixture* fx, uint8_t result, uint8_t version)
{
  uint8_t corr[16];
  copy_correlation(last_publish_of(fx, TWIN_PATCH_TYPE), corr);
  uint8_t body[] = { 0x08, 0x00, 0x10, 0x00 };
  body[1] = result;
  body[3] = version;
  inject_twin(fx, "twin-reported-patch-response:1", corr, body, sizeof(body));
}

/* Answer the last GET with TwinGetResponse { 1: desired, 2: reported } and no payloads. */
static void answer_last_get_with_versions(fixture* fx, uint8_t desired, uint8_t reported)
{
  uint8_t corr[16];
  copy_correlation(last_publish_of(fx, TWIN_GET_TYPE), corr);
  uint8_t body[] = { 0x08, 0x00, 0x10, 0x00 };
  body[1] = desired;
  body[3] = reported;
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
}

/* ------------------------------------------------------------------------- */
/* reported patch                                                            */
/* ------------------------------------------------------------------------- */

/* The patch is wrapped in ReportedPatch{if_match, payload}, with if_match the last reported
 * version the client learned, so optimistic concurrency works without the application tracking
 * anything. */
static void patch_frames_if_match_from_the_last_reported_version(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 7, 9);

  patch_record rec = { 0 };
  make_patch(fx, &rec);

  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  assert_int_equal(pub->qos, AZ_IOT_MQTT_QOS_0);
  assert_string_equal(pub->user_type, "twin-reported-patch:1");
  assert_string_equal(pub->content_type, "application/protobuf");
  assert_int_equal(pub->correlation_data_len, 16);
  assert_last_patch_is(fx, 9);
}

/* With no reported version yet, the client reads it first with a versions-only GET
 * (SECTIONS_UNSPECIFIED, an empty body), then sends the patch with it: if_match is never 0. */
static void patch_without_a_known_version_reads_it_first(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  patch_record rec = { 0 };
  make_patch(fx, &rec);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 0);
  const az_iot_mock_call* get = last_publish_of(fx, TWIN_GET_TYPE);
  assert_non_null(get);
  assert_int_equal(get->payload_len, 0);

  answer_last_get_with_versions(fx, 0, 9);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
  assert_last_patch_is(fx, 9);
  assert_false(rec.fired);
}

/* An accepted patch reports the verdict and the new authoritative version. */
static void a_patch_response_reports_the_verdict(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 7, 9);

  patch_record rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  uint8_t corr[16];
  memcpy(corr, pub->correlation_data, sizeof(corr));

  /* ReportedPatchResponse { 1: result = OK, 2: version = 10 } */
  const uint8_t body[] = { 0x08, 0x01, 0x10, 0x0A };
  inject_twin(fx, "twin-reported-patch-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
  assert_true(rec.had_result);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
  assert_int_equal(rec.version, 10);
}

/* VERSION_MISMATCH at a version that is neither if_match nor if_match + 1 is checked with a
 * reported GET; the version it reads reaches the caller as the verdict, and the next patch
 * carries it. */
static void a_version_mismatch_reaches_the_caller_and_corrects_the_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 7, 9);

  patch_record rec = { 0 };
  make_patch(fx, &rec);
  answer_last_patch(fx, 2, 12);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 2);
  const uint8_t reported_get[] = { 0x08, 0x02 };
  assert_int_equal(last_get(fx)->payload_len, sizeof(reported_get));
  assert_memory_equal(last_get(fx)->payload, reported_get, sizeof(reported_get));

  answer_last_get_with_versions(fx, 7, 12);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_VERSION_MISMATCH);
  assert_int_equal(rec.version, 12);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);

  patch_record retry = { 0 };
  make_patch(fx, &retry);
  assert_last_patch_is(fx, 12);
}

/* The SDK does not allocate, so without a buffer to frame the patch into there
 * is nothing to publish. Refused up front rather than sending an unframed body
 * the service would reject. */
static void patch_without_an_encode_buffer_reports_no_space(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(&fx->twin, AZ_SPAN_EMPTY), AZ_IOT_OK);

  patch_record rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(count_twin_publishes(fx->mock), 0);
}

/* A patch too large for the buffer is refused, and must not leave a slot
 * claimed for a request that never went out. */
static void a_patch_larger_than_the_encode_buffer_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  uint8_t small[AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD];
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(&fx->twin, AZ_SPAN_FROM_BUFFER(small)),
      AZ_IOT_OK);

  uint8_t big[AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD * 2];
  memset(big, 'x', sizeof(big));
  patch_record rec = { 0 };
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS + 2; ++i)
  {
    assert_int_equal(
        az_iot_mqttv5_twin_client_patch_reported(&fx->twin, big, sizeof(big), on_patch, &rec),
        AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  }

  /* The slots were released, so a patch that does fit still goes out. */
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, big, sizeof(big), on_patch, &rec),
      AZ_IOT_OK);
}

/* The documented size is "your largest patch plus the overhead", so a buffer of
 * exactly the overhead is the valid minimum: it frames a zero-length patch. */
static void set_encode_buffer_accepts_exactly_the_documented_overhead(void** state)
{
  fixture* fx = (fixture*)*state;

  uint8_t buf[AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD];
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(&fx->twin, AZ_SPAN_FROM_BUFFER(buf)), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, az_span_create(buf, (int32_t)sizeof(buf) - 1)),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

/* A negative or pointer-less span would become a huge size_t capacity. */
static void set_encode_buffer_rejects_a_malformed_span(void** state)
{
  fixture* fx = (fixture*)*state;
  uint8_t buf[AZ_IOT_MQTTV5_TWIN_ENCODE_OVERHEAD];
  az_span negative = AZ_SPAN_FROM_BUFFER(buf);
  negative._internal.size = -1;
  az_span no_ptr = AZ_SPAN_FROM_BUFFER(buf);
  no_ptr._internal.ptr = NULL;
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(&fx->twin, negative), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(&fx->twin, no_ptr), AZ_IOT_ERR_INVALID_ARG);
}

static void set_encode_buffer_rejects_a_null_client(void** state)
{
  (void)state;
  uint8_t buf[64];
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(NULL, AZ_SPAN_FROM_BUFFER(buf)),
      AZ_IOT_ERR_INVALID_ARG);
}

static void patch_rejects_a_null_client(void** state)
{
  (void)state;
  static const uint8_t patch[] = "{}";
  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(NULL, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_ERR_INVALID_ARG);
}

static void patch_rejects_a_null_patch_with_a_length(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, NULL, 4, on_patch, &rec),
      AZ_IOT_ERR_INVALID_ARG);
}

/* An empty patch is legal: proto3 still emits the payload field, so the service
 * sees an explicitly-present empty patch rather than an absent one. */
static void an_empty_patch_is_publishable(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);

  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, NULL, 0, on_patch, &rec), AZ_IOT_OK);

  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  const uint8_t expect[] = { 0x12, 0x00, 0x08, 0x09 };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* ------------------------------------------------------------------------- */
/* desired sync                                                              */
/* ------------------------------------------------------------------------- */

/* Deliver a desired-patch at @p version; NULL @p payload makes it a probe. */
static void inject_desired(fixture* fx, uint8_t version, const char* payload)
{
  uint8_t body[64];
  size_t n = 0;
  body[n++] = 0x08;
  body[n++] = version;
  if (payload)
  {
    size_t len = strlen(payload);
    body[n++] = 0x12;
    body[n++] = (uint8_t)len;
    memcpy(body + n, payload, len);
    n += len;
  }
  inject_twin(fx, "desired-patch:1", NULL, body, n);
}

/* Most recent twin GET publish, or NULL. */
static const az_iot_mock_call* last_get(fixture* fx)
{
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i - 1);
    if (c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->topic, TWIN_SRV_TOPIC) == 0
        && strcmp(c->user_type, "twin-get:1") == 0)
    {
      return c;
    }
  }
  return NULL;
}

static size_t count_gets(fixture* fx)
{
  size_t count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i);
    if (c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->topic, TWIN_SRV_TOPIC) == 0
        && strcmp(c->user_type, "twin-get:1") == 0)
    {
      count++;
    }
  }
  return count;
}

/* Answer the last GET with TwinGetResponse { 1: desired_version, 3: payload }. */
static void answer_last_get(fixture* fx, uint8_t desired_version, const char* payload)
{
  const az_iot_mock_call* get = last_get(fx);
  assert_non_null(get);
  uint8_t corr[16];
  memcpy(corr, get->correlation_data, sizeof(corr));

  uint8_t body[64];
  size_t n = 0;
  body[n++] = 0x08;
  body[n++] = desired_version;
  if (payload)
  {
    size_t len = strlen(payload);
    body[n++] = 0x1A;
    body[n++] = (uint8_t)len;
    memcpy(body + n, payload, len);
    n += len;
  }
  inject_twin(fx, "twin-get-response:1", corr, body, n);
}

static void set_desired(fixture* fx, desired_record* rec)
{
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, on_desired, rec), AZ_IOT_OK);
}

/* Set the handler while connected and answer its desired GET at version 0: idle at D = 0. */
static void set_desired_in_sync(fixture* fx, desired_record* rec)
{
  set_desired(fx, rec);
  answer_last_get(fx, 0, NULL);
  assert_false(rec->fired);
}

static void in_order_patches_are_delivered_as_patches(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);
  assert_string_equal(rec.payload, "{\"a\":1}");

  inject_desired(fx, 2, "{\"b\":2}");
  assert_int_equal(rec.count, 2);
  assert_int_equal(rec.version, 2);
  assert_int_equal(count_gets(fx), 1);
}

/* A missing version cannot be merged over; the client fetches the document. */
static void a_gap_fetches_a_desired_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 3, "{\"c\":3}"); /* v2 lost */
  assert_int_equal(rec.count, 1);

  /* TwinGet { sections = DESIRED, if_not_match_desired = 1 } */
  const az_iot_mock_call* get = last_get(fx);
  assert_non_null(get);
  const uint8_t expect[] = { 0x08, 0x01, 0x10, 0x01 };
  assert_int_equal(get->payload_len, sizeof(expect));
  assert_memory_equal(get->payload, expect, sizeof(expect));

  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.count, 2);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
  assert_string_equal(rec.payload, "{\"s\":3}");

  inject_desired(fx, 4, "{\"d\":4}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 4);
}

static void only_one_snapshot_is_in_flight(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 3, "{\"c\":3}");
  inject_desired(fx, 5, "{\"e\":5}");
  inject_desired(fx, 6, "{\"f\":6}");
  assert_int_equal(count_gets(fx), 1);
  assert_false(rec.fired);
}

/* Patches that arrive during a resync are buffered, then applied in order after the snapshot
 * (twin spec 4.3 rules 1, 4, 6, 9). */
static void patches_buffered_while_resyncing_apply_after_the_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 3, "{\"c\":3}"); /* gap: buffered, GET */
  inject_desired(fx, 4, "{\"d\":4}"); /* buffered */
  assert_false(rec.fired);
  answer_last_get(fx, 2, "{\"s\":2}");
  assert_int_equal(rec.count, 3);
  assert_int_equal(rec.snapshots, 1);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 4);
  assert_string_equal(rec.payload, "{\"d\":4}");
  assert_int_equal(count_gets(fx), 2);

  inject_desired(fx, 5, "{}"); /* idle again */
  assert_int_equal(rec.version, 5);
  assert_int_equal(count_gets(fx), 2);
}

/* An if-not-match hit (version, no payload) means the handler is current. */
static void an_if_not_match_hit_delivers_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 2, NULL); /* probe ahead: GET */
  answer_last_get(fx, 1, NULL);
  assert_int_equal(rec.count, 1);
}

static void stale_and_duplicate_patches_are_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 2, "{\"b\":2}");
  inject_desired(fx, 2, "{\"b\":9}");
  inject_desired(fx, 1, "{\"a\":9}");
  assert_int_equal(rec.count, 2);
  assert_int_equal(count_gets(fx), 1);
}

static void a_probe_at_the_delivered_version_costs_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 1, NULL);
  assert_int_equal(rec.count, 1);
  assert_int_equal(count_gets(fx), 1);
}

static void a_probe_ahead_fetches_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 5, NULL);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 2);
}

/* An empty payload is still a patch; only an absent one is a probe. */
static void an_empty_desired_payload_is_still_a_patch(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  const uint8_t body[] = { 0x08, 0x01, 0x12, 0x00 };
  inject_twin(fx, "desired-patch:1", NULL, body, sizeof(body));
  assert_true(rec.fired);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
}

/* desired-patch needs no correlation data. */
static void a_desired_patch_without_correlation_data_is_delivered(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  const uint8_t body[] = { 0x08, 0x01, 0x12, 0x02, '{', '}' };
  inject_twin_on(fx, TWIN_DEV_TOPIC, "desired-patch:1", NULL, 0, body, sizeof(body));
  assert_int_equal(rec.count, 1);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);
}

/* Hub CONNECTED fetches the desired snapshot; nothing delivered yet, so no filter. */
static void connecting_fetches_a_desired_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  open_to_connected(fx);
  const az_iot_mock_call* get = last_get(fx);
  assert_non_null(get);
  const uint8_t expect[] = { 0x08, 0x01 }; /* DESIRED, no filter */
  assert_int_equal(get->payload_len, sizeof(expect));
  assert_memory_equal(get->payload, expect, sizeof(expect));

  answer_last_get(fx, 5, "{\"s\":5}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 5);
}

/* A desired-patch before hub CONNECTED is delivered in order; CONNECTED then fetches only what
 * the handler lacks. */
static void a_desired_patch_before_connected_is_delivered(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connack(fx);

  /* DesiredPatch { 1: version=1, 2: payload } */
  const uint8_t body[] = { 0x08, 0x01, 0x12, 0x07, '{', '"', 'p', '"', ':', '1', '}' };
  inject_twin(fx, "desired-patch:1", NULL, body, sizeof(body));
  assert_int_equal(rec.count, 1);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);

  finish_connect(fx);
  assert_int_equal(count_gets(fx), 1);
  const uint8_t expect[] = { 0x08, 0x01, 0x10, 0x01 }; /* DESIRED, if_not_match_desired = 1 */
  assert_int_equal(last_get(fx)->payload_len, sizeof(expect));
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));
  answer_last_get(fx, 1, NULL);
  assert_int_equal(rec.count, 1);
}

/* A reconnect fetches the snapshot with the delivered version as its filter. */
static void a_reconnect_fetches_only_what_the_handler_lacks(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);
  answer_last_get(fx, 5, "{}");
  assert_int_equal(rec.count, 1);

  reconnect(fx);
  assert_int_equal(count_gets(fx), 1);
  const uint8_t expect[] = { 0x08, 0x01, 0x10, 0x05 }; /* DESIRED, if_not_match_desired = 5 */
  assert_int_equal(last_get(fx)->payload_len, sizeof(expect));
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));
  answer_last_get(fx, 5, NULL);
  assert_int_equal(rec.count, 1);
}

/* Idle, an application GET whose desired version is ahead delivers its payload (twin spec 4.4
 * rule 4). */
static void an_app_get_ahead_of_the_handler_delivers_its_desired_payload(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record drec = { 0 };
  set_desired_in_sync(fx, &drec);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  /* TwinGetResponse { 1: desired_version=3, 2: reported_version=1, 3: {"s":3} } */
  const uint8_t body[] = { 0x08, 0x03, 0x10, 0x01, 0x1A, 0x07, '{', '"', 's', '"', ':', '3', '}' };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
  assert_int_equal(drec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(drec.version, 3);
  assert_int_equal(count_gets(fx), 2);

  inject_desired(fx, 4, "{}");
  assert_int_equal(drec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(drec.version, 4);
}

/* A handler set while connected starts from a snapshot. */
static void setting_a_handler_while_connected_fetches_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected_with_versions(fx, 5, 0);
  assert_int_equal(count_gets(fx), 1);

  desired_record rec = { 0 };
  set_desired(fx, &rec);
  assert_int_equal(count_gets(fx), 2);
  answer_last_get(fx, 5, "{\"s\":5}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
}

/* Nothing received while paused counts as delivered. */
static void a_resumed_handler_does_not_merge_over_what_it_missed(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);
  inject_desired(fx, 1, "{\"a\":1}");

  assert_int_equal(az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, NULL, NULL), AZ_IOT_OK);
  inject_desired(fx, 2, "{\"b\":2}");
  assert_int_equal(rec.count, 1);

  set_desired(fx, &rec); /* resume: behind at 2, so a snapshot */
  answer_last_get(fx, 2, "{\"s\":2}");
  assert_int_equal(rec.count, 2);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
}

static void setting_a_desired_handler_replaces_the_previous_one(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);

  desired_record first = { 0 };
  desired_record second = { 0 };
  set_desired(fx, &first);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, on_desired_other, &second),
      AZ_IOT_OK);
  answer_last_get(fx, 0, NULL);

  inject_desired(fx, 1, "{}");
  assert_false(first.fired);
  assert_true(second.fired);
}

/* The next-version check must not wrap at UINT64_MAX. */
static void a_patch_after_the_maximum_version_is_not_in_order(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  inject_desired(fx, 3, "{}"); /* gap: snapshot GET */
  const az_iot_mock_call* get = last_get(fx);
  uint8_t corr[16];
  memcpy(corr, get->correlation_data, sizeof(corr));
  /* TwinGetResponse { 1: UINT64_MAX, 3: "{}" } */
  const uint8_t max_body[] = { 0x08, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                               0xFF, 0xFF, 0x01, 0x1A, 0x02, 0x7B, 0x7D };
  inject_twin(fx, "twin-get-response:1", corr, max_body, sizeof(max_body));
  assert_true(rec.version == UINT64_MAX);
  int delivered = rec.count;

  const uint8_t zero_patch[] = { 0x12, 0x02, 0x7B, 0x7D }; /* version 0 (omitted) */
  inject_twin(fx, "desired-patch:1", NULL, zero_patch, sizeof(zero_patch));
  assert_int_equal(rec.count, delivered);
}

/* The largest TwinGet body fits: BOTH plus two ten-byte filters. */
static void the_largest_get_body_fits(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  az_iot_mqttv5_twin_get_options opts = az_iot_mqttv5_twin_get_options_default();
  opts.if_not_match_desired = UINT64_MAX;
  opts.if_not_match_reported = UINT64_MAX;
  get_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &opts, on_get, &rec), AZ_IOT_OK);
  assert_int_equal(last_get(fx)->payload_len, 24);
}

/* With no patch unacknowledged, a GET raises the reported version but never lowers it. */
static void a_get_never_lowers_the_reported_version(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  learn_versions_from_a_get(fx, 0, 3);

  patch_record rec = { 0 };
  make_patch(fx, &rec);
  assert_last_patch_is(fx, 9);
}

/* A gap seen before hub CONNECTED is fetched once CONNECTED. */
static void a_gap_before_connected_is_fetched_once_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  open_to_connack(fx);
  inject_desired(fx, 3, "{}"); /* gap while not yet CONNECTED */
  assert_int_equal(count_gets(fx), 0);

  finish_connect(fx);
  assert_int_equal(count_gets(fx), 1);
}

/* A publish the adapter refuses stays queued and is sent again, under the same correlation data,
 * by the connection's next do_work(). A second patch is AZ_IOT_ERR_BUSY meanwhile. */
static void a_refused_publish_is_sent_again_and_a_second_patch_is_busy(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);

  get_record rec = { 0 };
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);
  size_t const before = count_gets(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), before + 1);
  answer_last_get(fx, 1, NULL);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);

  patch_record patched = { 0 };
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  make_patch(fx, &patched);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
  uint8_t refused[16];
  copy_correlation(last_publish_of(fx, TWIN_PATCH_TYPE), refused);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 2);
  assert_memory_equal(
      last_publish_of(fx, TWIN_PATCH_TYPE)->correlation_data, refused, sizeof(refused));

  patch_record second = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, k_patch, sizeof(k_patch) - 1, on_patch, &second),
      AZ_IOT_ERR_BUSY);
  assert_false(patched.fired);
  assert_false(second.fired);
}

/* A refused snapshot publish stays in flight and is sent again, so it is still answered. */
static void a_refused_snapshot_publish_is_sent_again(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);

  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  inject_desired(fx, 3, "{}");
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  size_t const sent = count_gets(fx);
  assert_int_equal(sent, 3u); /* the sync GET, the refused attempt, then its retry */
  inject_desired(fx, 4, "{}");
  assert_int_equal(count_gets(fx), sent); /* still the one in flight */
  answer_last_get(fx, 4, "{\"s\":4}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 4);
}

/* A replacement handler holds nothing, even when the old one was current. */
static void a_replacement_handler_starts_from_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record first = { 0 };
  set_desired_in_sync(fx, &first);
  inject_desired(fx, 1, "{\"a\":1}");
  assert_int_equal(count_gets(fx), 1);

  desired_record second = { 0 };
  set_desired(fx, &second);
  assert_int_equal(count_gets(fx), 2);
  const uint8_t expect[] = { 0x08, 0x01 }; /* no if_not_match: it has nothing */
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));
  answer_last_get(fx, 1, "{\"s\":1}");
  assert_int_equal(second.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(first.count, 1);
}

/* Without desired updates (the default) a handler is never called: no GET on connect, desired
 * patches and application GETs deliver nothing to it (twin spec 4.1). */
static void without_desired_updates_the_handler_is_never_called(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  set_desired(fx, &des);
  open_to_connected(fx);
  assert_int_equal(count_gets(fx), 0);

  inject_desired(fx, 1, "{}");
  inject_desired(fx, 3, "{}");
  inject_desired(fx, 4, NULL);
  assert_int_equal(count_gets(fx), 0);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  const uint8_t body[] = { 0x08, 0x03, 0x1A, 0x02, '{', '}' };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
  assert_false(des.fired);
  assert_int_equal(count_gets(fx), 1);
}

/* The snapshot GET does not use the application's pending slots. */
static void the_snapshot_does_not_take_an_app_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record des = { 0 };
  set_desired_in_sync(fx, &des);
  inject_desired(fx, 3, "{}"); /* snapshot in flight */

  get_record recs[AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS];
  memset(recs, 0, sizeof(recs));
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &recs[i]), AZ_IOT_OK);
  }
}

static void set_desired_handler_rejects_a_null_client(void** state)
{
  (void)state;
  desired_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_desired_handler(NULL, on_desired, &rec),
      AZ_IOT_ERR_INVALID_ARG);
}

/* ------------------------------------------------------------------------- */
/* explicit if_match, options, timeouts                                      */
/* ------------------------------------------------------------------------- */

static void get_with_options_encodes_the_selector_and_filters(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  az_iot_mqttv5_twin_get_options opts = az_iot_mqttv5_twin_get_options_default();
  opts.if_not_match_desired = 7;
  opts.if_not_match_reported = UINT64_MAX;
  get_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &opts, on_get, &rec), AZ_IOT_OK);

  /* { 1: BOTH, 2: 7, 3: UINT64_MAX (10-byte varint) } */
  const uint8_t expect[] = { 0x08, 0x03, 0x10, 0x07, 0x18, 0xFF, 0xFF, 0xFF,
                             0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01 };
  const az_iot_mock_call* get = last_get(fx);
  assert_int_equal(get->payload_len, sizeof(expect));
  assert_memory_equal(get->payload, expect, sizeof(expect));
}

/* A versions-only GET sends no selector; its answer carries both versions and no payload (twin
 * spec 5 rule 14). */
static void a_versions_only_get_delivers_both_versions_without_payloads(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  az_iot_mqttv5_twin_get_options opts = az_iot_mqttv5_twin_get_options_default();
  opts.sections = AZ_IOT_MQTTV5_TWIN_SECTIONS_UNSPECIFIED;
  get_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &opts, on_get, &rec), AZ_IOT_OK);
  const az_iot_mock_call* get = last_get(fx);
  assert_int_equal(get->payload_len, 0);
  assert_int_equal(get->correlation_data_len, 16);
  uint8_t corr[16];
  memcpy(corr, get->correlation_data, sizeof(corr));

  /* { 1: desired_version=3, 2: reported_version=5, 3: "{}", 4: "{}" } */
  const uint8_t body[] = { 0x08, 0x03, 0x10, 0x05, 0x1A, 0x02, '{', '}', 0x22, 0x02, '{', '}' };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
  assert_int_equal(rec.desired.version, 3);
  assert_false(rec.desired.has_payload);
  assert_int_equal(rec.reported.version, 5);
  assert_false(rec.reported.has_payload);
}

static void get_with_options_rejects_invalid_arguments(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_twin_get_options opts = az_iot_mqttv5_twin_get_options_default();
  get_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(NULL, &opts, on_get, &rec),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, NULL, on_get, &rec),
      AZ_IOT_ERR_INVALID_ARG);
  opts.sections = (az_iot_mqttv5_twin_sections)4;
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &opts, on_get, &rec),
      AZ_IOT_ERR_INVALID_ARG);
}

static void the_default_get_options_request_both_sections(void** state)
{
  (void)state;
  az_iot_mqttv5_twin_get_options opts = az_iot_mqttv5_twin_get_options_default();
  assert_int_equal(opts.sections, AZ_IOT_MQTTV5_TWIN_SECTIONS_BOTH);
  assert_int_equal(opts.if_not_match_desired, 0);
  assert_int_equal(opts.if_not_match_reported, 0);
}

/* An unanswered GET completes once, with AZ_IOT_ERR_TIMEOUT, at the configured request timeout
 * counted from the call. The GET on the wire is then dropped, and a late answer changes
 * nothing. */
static void an_unanswered_get_times_out_for_the_application(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  uint32_t const request_timeout_ms = 30000u;
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_request_timeout(&fx->twin, request_timeout_ms), AZ_IOT_OK);

  get_record rec = { 0 };
  uint8_t corr[16];
  uint64_t const called_after_ms = az_iot_time_mono_ms();
  issue_get(fx, &rec, corr);
  uint64_t const returned_before_ms = az_iot_time_mono_ms();
  assert_in_range(
      fx->twin._internal.waiters[0].deadline._internal.at_ms,
      called_after_ms + request_timeout_ms,
      returned_before_ms + request_timeout_ms);
  expire_get_waiters(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(count_gets(fx), 1);
  assert_false(fx->twin._internal.get.live);

  rec.fired = false;
  const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_false(rec.fired);
}

/* A patch has no application timeout: at its twin spec 4.6 timeout it is sent again, same
 * if_match and payload, under new correlation data. An answer to the earlier send is dropped. */
static void an_unanswered_patch_is_sent_again_at_its_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);

  patch_record rec = { 0 };
  make_patch(fx, &rec);
  uint8_t first[16];
  copy_correlation(last_publish_of(fx, TWIN_PATCH_TYPE), first);

  expire_wire_request_timeouts(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 2);
  assert_last_patch_is(fx, 9);
  assert_memory_not_equal(
      last_publish_of(fx, TWIN_PATCH_TYPE)->correlation_data, first, sizeof(first));
  assert_false(rec.fired);

  const uint8_t ok[] = { 0x08, 0x01, 0x10, 0x0A };
  inject_twin(fx, "twin-reported-patch-response:1", first, ok, sizeof(ok));
  assert_false(rec.fired);

  answer_last_patch(fx, 1, 10);
  assert_true(rec.fired);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
  assert_int_equal(rec.version, 10);
}

/* An unanswered desired GET is sent again at its timeout, under new correlation data. */
static void an_unanswered_desired_get_is_sent_again_at_its_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 3, "{}");
  assert_int_equal(count_gets(fx), 1);
  uint8_t first[16];
  copy_correlation(last_get(fx), first);

  expire_wire_request_timeouts(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 2);
  assert_memory_not_equal(last_get(fx)->correlation_data, first, sizeof(first));

  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
}

static void set_request_timeout_and_do_work_reject_a_null_client(void** state)
{
  (void)state;
  assert_int_equal(az_iot_mqttv5_twin_client_set_request_timeout(NULL, 1), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(NULL), AZ_IOT_ERR_INVALID_ARG);
}

/* A session end drops the GET in flight (twin spec 4.7): the next session sends a new one, under
 * new correlation data, and an answer to the old one is dropped. */
static void a_session_end_drops_the_desired_get(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  inject_desired(fx, 3, "{}");
  uint8_t first_corr[16];
  copy_correlation(last_get(fx), first_corr);

  reconnect(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);
  assert_memory_not_equal(last_get(fx)->correlation_data, first_corr, sizeof(first_corr));

  const uint8_t stale[] = { 0x08, 0x03, 0x1A, 0x02, '{', '}' };
  inject_twin(fx, "twin-get-response:1", first_corr, stale, sizeof(stale));
  assert_false(rec.fired);

  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
}

/* A hub session ended for a provisioning session (a software update check) is
 * an ordinary session end: the desired GET is dropped, and the hub session that reconnects
 * afterwards sends a new one. */
static void a_session_ended_for_a_provisioning_session_sends_a_new_desired_get_after_reconnect(
    void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  fx->conn.opts.dps.id_scope = "0ne00000000";
  fx->conn.opts.dps.registration_id = "ut-device";
  /* The provisioning session is MQTT 3.1.1: the mock adapter of both versions, same workspace. */
  fx->conn.opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter();
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  inject_desired(fx, 3, "{}");
  const az_iot_mock_call* first = last_get(fx);
  uint8_t first_corr[16];
  memcpy(first_corr, first->correlation_data, sizeof(first_corr));

  /* The hub session ends first, at the settle bound with the snapshot still awaited; the
   * provisioning session opens once it is gone. */
  assert_int_equal(az_iot_connection_client__dps_session_ensure(&fx->conn), AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  az_iot_connection_client__planned_hub_session_end_force_timeout(&fx->conn);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_null(fx->conn.active_client);
  assert_non_null(fx->conn.dps_mqtt);
  assert_null(az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5));

  /* Released: the hub session reconnects and the twin resumes. */
  az_iot_connection_client__dps_session_release(&fx->conn);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_null(fx->conn.dps_mqtt);
  fx->mock = az_iot_mock_mqtt_adapter_last_client_of(AZ_IOT_MQTT_VERSION_5);
  assert_non_null(fx->mock);
  assert_true(az_iot_test_complete_mqttv5_connect(&fx->conn, fx->mock));
  assert_non_null(find_subscribe(fx->mock, "ih/ut-device/dev/#"));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);
  assert_memory_not_equal(last_get(fx)->correlation_data, first_corr, sizeof(first_corr));
  assert_false(rec.fired);

  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
}

/* A snapshot whose time limit passed during the outage is replaced at CONNECTED by a new one,
 * under a new id, and its answer is delivered. */
static void a_snapshot_expired_before_connected_is_replaced(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  inject_desired(fx, 3, "{}");
  uint8_t first_corr[16];
  memcpy(first_corr, last_get(fx)->correlation_data, sizeof(first_corr));

  drop_session(fx);
  reopen_hooked(fx, expire_held_twin_requests);
  assert_int_equal(count_gets(fx), 1);
  assert_memory_not_equal(last_get(fx)->correlation_data, first_corr, sizeof(first_corr));
  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
}

/* ------------------------------------------------------------------------- */
/* versions across connections                                               */
/* ------------------------------------------------------------------------- */

/* Both exchanges are in flight at once and each completes on its own
 * correlation id. */
static void concurrent_get_and_patch_correlate_independently(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 7, 9);

  get_record get_rec = { 0 };
  uint8_t get_corr[16];
  issue_get(fx, &get_rec, get_corr);

  patch_record patch_rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, patch, sizeof(patch) - 1, on_patch, &patch_rec),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  uint8_t patch_corr[16];
  memcpy(patch_corr, pub->correlation_data, sizeof(patch_corr));
  assert_memory_not_equal(get_corr, patch_corr, sizeof(get_corr));

  const uint8_t patch_body[] = { 0x08, 0x01, 0x10, 0x0A };
  inject_twin(fx, "twin-reported-patch-response:1", patch_corr, patch_body, sizeof(patch_body));
  assert_true(patch_rec.fired);
  assert_false(get_rec.fired);

  const uint8_t get_body[] = { 0x08, 0x07, 0x10, 0x0A };
  inject_twin(fx, "twin-get-response:1", get_corr, get_body, sizeof(get_body));
  assert_true(get_rec.fired);
  assert_int_equal(get_rec.desired.version, 7);
}

/* ------------------------------------------------------------------------- */
/* session end                                                               */
/* ------------------------------------------------------------------------- */

/* A GET waiting when its session ends keeps waiting: the next session sends a new GET for it,
 * under new correlation data, and an answer to the old one is dropped. */
static void a_waiting_get_is_sent_again_on_the_next_session(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  reconnect(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 1);
  assert_memory_not_equal(last_get(fx)->correlation_data, corr, sizeof(corr));

  const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_false(rec.fired);

  answer_last_get(fx, 1, NULL);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
}

/* Every GET waiting at a session end shares the one GET the next session sends. */
static void every_waiting_get_shares_one_get_on_the_next_session(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record recs[AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS];
  memset(recs, 0, sizeof(recs));
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &recs[i]), AZ_IOT_OK);
  }

  reconnect(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);
  answer_last_get(fx, 1, NULL);
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_true(recs[i].fired);
    assert_int_equal(recs[i].status, AZ_IOT_OK);
  }
}

/* A GET made while disconnected waits and is sent once connected. */
static void a_get_made_while_disconnected_is_sent_once_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  drop_session(fx);

  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);
  assert_false(rec.fired);

  reopen_hooked(fx, NULL);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);
  answer_last_get(fx, 1, NULL);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
}

/* The connection's do_work() alone times a request out: the twin do_work() is optional. */
static void a_request_times_out_without_the_twin_do_work(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  expire_held_twin_requests(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_TIMEOUT);
}

/* A request that times out on a session that skipped SUBSCRIBE (Session Present, dev/# already
 * granted) re-subscribes dev/# once; a second timeout on the same session does not. */
static void a_timeout_after_a_skipped_subscribe_resubscribes_once(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  drop_session(fx);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_test_complete_mqttv5_connect_with_session_present(&fx->conn, fx->mock, true));
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);

  for (int attempt = 0; attempt < 2; ++attempt)
  {
    get_record rec = { 0 };
    uint8_t corr[16];
    issue_get(fx, &rec, corr);
    expire_held_twin_requests(fx);
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
    assert_int_equal(rec.status, AZ_IOT_ERR_TIMEOUT);
    assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE), 1);
  }
  assert_non_null(find_subscribe(fx->mock, "ih/ut-device/dev/#"));
}

/* The SDK's desired-snapshot GET that times out on a skipped SUBSCRIBE is sent again after the
 * re-SUBSCRIBE. */
static void a_snapshot_timeout_after_a_skipped_subscribe_is_sent_again(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);
  answer_last_get(fx, 5, "{\"s\":5}");
  drop_session(fx);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_test_complete_mqttv5_connect_with_session_present(&fx->conn, fx->mock, true));
  assert_int_equal(count_gets(fx), 1);

  expire_held_twin_requests(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE), 1);
  assert_int_equal(count_gets(fx), 1);
  assert_true(az_iot_test_grant_pending_subscriptions(&fx->conn, fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 2);
}

/* A re-SUBSCRIBE refused with BUSY is retried; the snapshot waits until dev/# is granted. */
static void a_snapshot_waits_for_a_busy_resubscribe_to_be_granted(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);
  answer_last_get(fx, 5, "{\"s\":5}");
  drop_session(fx);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_test_complete_mqttv5_connect_with_session_present(&fx->conn, fx->mock, true));
  assert_int_equal(count_gets(fx), 1);

  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE, AZ_IOT_ERR_BUSY);
  expire_held_twin_requests(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);

  assert_true(az_iot_test_grant_pending_subscriptions(&fx->conn, fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 2);
}

/* A patch made while disconnected is accepted and sent once connected; another one is BUSY until
 * it is acknowledged. */
static void a_patch_while_disconnected_is_sent_once_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  drop_session(fx);

  patch_record rec = { 0 };
  make_patch(fx, &rec);
  patch_record other = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, k_patch, sizeof(k_patch) - 1, on_patch, &other),
      AZ_IOT_ERR_BUSY);

  reopen_hooked(fx, NULL);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
  assert_last_patch_is(fx, 9);
  answer_last_patch(fx, 1, 10);
  assert_true(rec.fired);
  assert_false(other.fired);
}

/* Queue a GET whose first send is refused, and end its time limit: the next flush expires it. */
static void queue_an_expired_get(fixture* fx, az_iot_mqttv5_twin_get_callback cb, void* ctx)
{
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, cb, ctx), AZ_IOT_OK);
  expire_held_twin_requests(fx);
}

typedef struct nested_call
{
  fixture* fx;
  bool fired;
  az_iot_result nested_result;
} nested_call;

static void patch_from_get_callback(
    az_iot_result status,
    const az_iot_mqttv5_twin_state* twin,
    void* user_ctx)
{
  (void)status;
  (void)twin;
  nested_call* call = (nested_call*)user_ctx;
  call->fired = true;
  static const uint8_t nested[] = "{\"nested\":1}";
  patch_record rec = { 0 };
  call->nested_result = az_iot_mqttv5_twin_client_patch_reported(
      &call->fx->twin, nested, sizeof(nested) - 1, on_patch, &rec);
}

/* A patch made from a callback the patch call runs is refused BUSY before it touches the encode
 * buffer, so the outer patch sends its own bytes. */
static void a_patch_from_a_callback_of_a_patch_call_keeps_the_outer_patch(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  nested_call call = { fx, false, AZ_IOT_OK };
  queue_an_expired_get(fx, patch_from_get_callback, &call);

  static const uint8_t outer[] = "{\"outer\":1}";
  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, outer, sizeof(outer) - 1, on_patch, &rec),
      AZ_IOT_OK);
  assert_true(call.fired);
  assert_int_equal(call.nested_result, AZ_IOT_ERR_BUSY);
  const az_iot_mock_call* sent
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(sent);
  assert_string_equal(sent->user_type, "twin-reported-patch:1");
  assert_int_equal(sent->payload_len, 2u + (sizeof(outer) - 1) + 2u);
  assert_memory_equal(sent->payload + 2, outer, sizeof(outer) - 1);
}

static void deinit_from_get_callback(
    az_iot_result status,
    const az_iot_mqttv5_twin_state* twin,
    void* user_ctx)
{
  (void)status;
  (void)twin;
  nested_call* call = (nested_call*)user_ctx;
  call->fired = true;
  az_iot_mqttv5_twin_client_deinit(&call->fx->twin);
}

/* A callback that deinitializes the client during a request call: the call returns
 * AZ_IOT_ERR_NOT_INITIALIZED without touching the client again. */
static void a_client_deinitialized_by_a_callback_during_a_request_call(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  nested_call call = { fx, false, AZ_IOT_OK };
  queue_an_expired_get(fx, deinit_from_get_callback, &call);

  get_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_ERR_NOT_INITIALIZED);
  assert_true(call.fired);
  assert_false(rec.fired);
}

/* A GET callback that deinitializes the client while an answer is delivered: no other waiter is
 * called on the deinitialized client. */
static void a_client_deinitialized_by_a_callback_during_an_answer(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  nested_call call = { fx, false, AZ_IOT_OK };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get(&fx->twin, deinit_from_get_callback, &call), AZ_IOT_OK);
  get_record later = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &later), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);

  uint8_t corr[16];
  copy_correlation(last_get(fx), corr);
  const uint8_t body[] = { 0x08, 0x01 };
  queue_twin_on(fx, TWIN_DEV_TOPIC, "twin-get-response:1", corr, 16u, body, sizeof(body));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  assert_true(call.fired);
  assert_false(later.fired);
}

static void count_puback(az_iot_result status, void* user_ctx)
{
  (void)status;
  ++*(int*)user_ctx;
}

/* With every shared PUBACK slot taken, a refused GET (QoS 0, needing none) still bounds the
 * connection's wait to the retry interval. */
static void a_refused_get_is_retried_soon_when_puback_slots_are_full(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  int acks = 0;
  az_iot_mqtt_message msg = { 0 };
  msg.topic = "ih/ut-device/srv/telemetry";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  while (az_iot_connection_client__publish(&fx->conn, fx, &msg, count_puback, &acks) == AZ_IOT_OK)
  {
  }
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(&fx->conn, 60000u);
  assert_true(
      az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms
      <= 1000u);
}

/* A GET awaiting its answer is an unsettled delivery, so a SAS renewal waits for it. */
static void a_get_awaiting_its_answer_is_unsettled(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_false(az_iot_test_has_unsettled_deliveries(&fx->conn));
  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  assert_true(az_iot_test_has_unsettled_deliveries(&fx->conn));
  const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
  assert_false(az_iot_test_has_unsettled_deliveries(&fx->conn));
}

static uint8_t g_replacement_encode_buffer[64];

typedef struct buffer_swap_call
{
  fixture* fx;
  az_iot_result result;
} buffer_swap_call;

static void replace_encode_buffer_from_get_callback(
    az_iot_result status,
    const az_iot_mqttv5_twin_state* twin,
    void* user_ctx)
{
  (void)status;
  (void)twin;
  buffer_swap_call* call = (buffer_swap_call*)user_ctx;
  memset(g_replacement_encode_buffer, 'x', sizeof(g_replacement_encode_buffer));
  call->result = az_iot_mqttv5_twin_client_set_encode_buffer(
      &call->fx->twin, AZ_SPAN_FROM_BUFFER(g_replacement_encode_buffer));
}

/* The encode buffer cannot be replaced from a callback a patch call runs: the outer patch still
 * sends its own bytes. */
static void the_encode_buffer_cannot_be_replaced_during_a_patch_call(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  buffer_swap_call call = { fx, AZ_IOT_OK };
  queue_an_expired_get(fx, replace_encode_buffer_from_get_callback, &call);

  static const uint8_t outer[] = "{\"outer\":1}";
  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, outer, sizeof(outer) - 1, on_patch, &rec),
      AZ_IOT_OK);
  assert_int_equal(call.result, AZ_IOT_ERR_BUSY);
  const az_iot_mock_call* sent
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(sent);
  assert_memory_equal(sent->payload + 2, outer, sizeof(outer) - 1);
}

static void deinit_and_poison_from_get_callback(
    az_iot_result status,
    const az_iot_mqttv5_twin_state* twin,
    void* user_ctx)
{
  (void)status;
  (void)twin;
  nested_call* call = (nested_call*)user_ctx;
  call->fired = true;
  az_iot_mqttv5_twin_client_deinit(&call->fx->twin);
  memset(&call->fx->twin, 0xA5, sizeof(call->fx->twin)); /* As if freed. */
}

static void refuse_the_next_publish_as_invalid(fixture* fx)
{
  az_iot_mock_mqtt_client_set_next_result(
      fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_INVALID_ARG);
}

/* A callback run by the catch-up snapshot at hub CONNECTED (a queued GET the adapter refuses,
 * sent first) that deinitializes and frees the client: the CONNECTED handling stops there. */
static void a_client_deinitialized_by_a_callback_at_hub_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  drop_session(fx);
  nested_call call = { fx, false, AZ_IOT_OK };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get(&fx->twin, deinit_and_poison_from_get_callback, &call),
      AZ_IOT_OK);

  reopen_hooked(fx, refuse_the_next_publish_as_invalid);
  assert_true(call.fired);
  memset(&fx->twin, 0, sizeof(fx->twin)); /* Nothing left for teardown. */
}

typedef struct desired_call
{
  fixture* fx;
  desired_record* rec;
} desired_call;

static void set_desired_from_get_callback(
    az_iot_result status,
    const az_iot_mqttv5_twin_state* twin,
    void* user_ctx)
{
  (void)status;
  (void)twin;
  desired_call* call = (desired_call*)user_ctx;
  set_desired(call->fx, call->rec);
}

/* A desired handler set from a callback that a patch call runs: the patch's version read and the
 * handler's snapshot share one GET, whose answer feeds both. */
static void a_desired_handler_set_from_a_callback_shares_the_get_with_the_patch(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected_with_versions(fx, 3, 0);
  desired_record rec = { 0 };
  desired_call call = { fx, &rec };
  queue_an_expired_get(fx, set_desired_from_get_callback, &call);

  patch_record patched = { 0 };
  make_patch(fx, &patched);
  const uint8_t desired_get[] = { 0x08, 0x01 };
  assert_int_equal(last_get(fx)->payload_len, sizeof(desired_get));
  assert_memory_equal(last_get(fx)->payload, desired_get, sizeof(desired_get));
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 0);

  uint8_t corr[16];
  copy_correlation(last_get(fx), corr);
  /* TwinGetResponse { 1: 3, 2: 9, 3: {"s":3} } */
  const uint8_t body[] = { 0x08, 0x03, 0x10, 0x09, 0x1A, 0x07, '{', '"', 's', '"', ':', '3', '}' };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
  assert_last_patch_is(fx, 9);
}

/* A patch unacknowledged at a session end is kept (twin spec 4.7) and sent again on the next
 * session, same if_match and payload, under new correlation data. */
static void a_patch_unacknowledged_at_a_session_end_is_sent_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);
  uint8_t first[16];
  copy_correlation(last_publish_of(fx, TWIN_PATCH_TYPE), first);

  reconnect(fx);
  assert_false(rec.fired);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
  assert_last_patch_is(fx, 9);
  assert_memory_not_equal(
      last_publish_of(fx, TWIN_PATCH_TYPE)->correlation_data, first, sizeof(first));

  const uint8_t ok[] = { 0x08, 0x01, 0x10, 0x0A };
  inject_twin(fx, "twin-reported-patch-response:1", first, ok, sizeof(ok));
  assert_false(rec.fired);
  answer_last_patch(fx, 1, 10);
  assert_true(rec.fired);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
}

/* ------------------------------------------------------------------------- */
/* argument rejection and lifecycle                                          */
/* ------------------------------------------------------------------------- */

/* Jitter of 0: the twin spec 4.6 timeouts are exactly their bases. */
static uint64_t no_jitter(void* context)
{
  (void)context;
  return 0u;
}

/* Run the delivery tracker's connection observer before the twin's (they register the other way
 * round), so an outcome reaches the twin before its own event does. */
static void put_the_tracker_observer_first(fixture* fx)
{
  az_iot_connection_feature_observer* observers = fx->conn.feature_observers;
  size_t twin_index = SIZE_MAX;
  size_t tracker_index = SIZE_MAX;
  for (size_t i = 0; i < fx->conn.opts.limits.max_feature_observers; ++i)
  {
    if (observers[i].user_ctx == &fx->twin)
    {
      twin_index = i;
    }
    else if (observers[i].user_ctx == &fx->twin._internal.tracker)
    {
      tracker_index = i;
    }
  }
  assert_true(twin_index < tracker_index && tracker_index != SIZE_MAX);
  az_iot_connection_feature_observer const twin_observer = observers[twin_index];
  observers[twin_index] = observers[tracker_index];
  observers[tracker_index] = twin_observer;
}

/* What DPS does on an assignment to another hub or device id: count it, then tell the
 * IDENTITY_CHANGED observers in registration order. */
static void announce_identity_change(az_iot_connection_client* conn)
{
  ++conn->identity_changes;
  az_iot_connection_feature_event const event = { AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED,
                                                  NULL,
                                                  AZ_IOT_CONNECTION_SESSION_END_LOST,
                                                  NULL,
                                                  NULL };
  for (size_t i = 0; i < conn->opts.limits.max_feature_observers; ++i)
  {
    const az_iot_connection_feature_observer* observer = &conn->feature_observers[i];
    if (observer->cb != NULL
        && (observer->events & AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED))
    {
      observer->cb(&event, observer->user_ctx);
    }
  }
}

/* With desired updates but no handler, nothing is fetched and desired patches are ignored
 * (twin spec 4.1). */
static void desired_updates_without_a_handler_fetch_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  inject_desired(fx, 1, "{}");
  inject_desired(fx, 3, "{}");
  assert_int_equal(count_gets(fx), 0);
}

/* A desired patch during the connect GET is buffered, then applied after the answer (twin spec
 * 4.2, 4.3 rule 6). */
static void a_desired_patch_during_the_connect_get_is_applied_after_it(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);

  inject_desired(fx, 1, "{\"a\":1}");
  assert_false(rec.fired);
  answer_last_get(fx, 0, NULL);
  assert_int_equal(rec.count, 1);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);
  assert_string_equal(rec.payload, "{\"a\":1}");

  inject_desired(fx, 2, "{}");
  assert_int_equal(rec.version, 2);
  assert_int_equal(count_gets(fx), 1);
}

/* An idle probe ahead of the handler raises the announced version too: an older answer to a GET
 * already on the wire does not end the resync (twin spec 4.3 rules 1, 8). */
static void an_idle_probe_ahead_outlasts_an_older_get_answer(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired_in_sync(fx, &rec);
  inject_desired(fx, 1, "{\"a\":1}");

  get_record app = { 0 };
  uint8_t corr[16];
  issue_get(fx, &app, corr);
  size_t const gets = count_gets(fx);
  inject_desired(fx, 5, NULL);
  assert_int_equal(count_gets(fx), gets); /* The probe's need joins the GET on the wire. */

  /* TwinGetResponse { 1: desired_version = 2, 3: desired_payload } */
  const uint8_t body[] = { 0x08, 0x02, 0x1A, 0x07, '{', '"', 's', '"', ':', '2', '}' };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(app.fired);
  assert_int_equal(rec.version, 2);
  assert_int_equal(count_gets(fx), gets + 1);

  answer_last_get(fx, 5, "{\"s\":5}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 5);
  inject_desired(fx, 6, "{}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(count_gets(fx), gets + 1);
}

/* A probe during a resync raises the announced version; GETs continue until the snapshot reaches
 * it (twin spec 4.3 rules 1, 8, 9). */
static void a_probe_during_a_resync_fetches_until_its_version(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);

  inject_desired(fx, 3, NULL);
  assert_int_equal(count_gets(fx), 1);
  answer_last_get(fx, 2, "{\"s\":2}");
  assert_int_equal(rec.snapshots, 1);
  assert_int_equal(count_gets(fx), 2);
  const uint8_t expect[] = { 0x08, 0x01, 0x10, 0x02 }; /* DESIRED, if_not_match_desired = 2 */
  assert_int_equal(last_get(fx)->payload_len, sizeof(expect));
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));

  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.snapshots, 2);
  assert_int_equal(rec.version, 3);
  inject_desired(fx, 4, "{}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(count_gets(fx), 2);
}

/* A gap inside the buffer keeps the resync going with a GET from the applied version (twin spec
 * 4.3 rule 7). */
static void a_gap_in_the_buffered_patches_fetches_again(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 3, "{\"c\":3}");
  answer_last_get(fx, 0, NULL);
  assert_int_equal(rec.count, 1);
  assert_int_equal(rec.version, 1);
  assert_int_equal(count_gets(fx), 2);
  const uint8_t expect[] = { 0x08, 0x01, 0x10, 0x01 }; /* DESIRED, if_not_match_desired = 1 */
  assert_int_equal(last_get(fx)->payload_len, sizeof(expect));
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));

  answer_last_get(fx, 2, "{\"s\":2}");
  assert_int_equal(rec.count, 3);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 3);
  assert_string_equal(rec.payload, "{\"c\":3}");
  assert_int_equal(count_gets(fx), 2);
}

/* More patches than the buffer holds: it is emptied, the GET on the wire finishes, and the next
 * one catches up to the highest version dropped (twin spec 4.3 rules 2, 8). */
static void a_full_desired_patch_buffer_is_dropped_and_fetched_again(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);

  for (uint8_t version = 1; version <= AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_MAX_PATCHES + 1u;
       ++version)
  {
    inject_desired(fx, version, "{}");
  }
  assert_int_equal(count_gets(fx), 1);
  answer_last_get(fx, 0, NULL);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 2);

  answer_last_get(fx, 9, "{\"s\":9}");
  assert_int_equal(rec.count, 1);
  assert_int_equal(rec.version, 9);
  inject_desired(fx, 10, "{}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(count_gets(fx), 2);
}

/* A patch larger than the room left empties the buffer, as does any patch without a buffer. */
static void a_patch_that_does_not_fit_empties_the_buffer(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);

  char large[57];
  memset(large, 'x', sizeof(large) - 1u);
  large[sizeof(large) - 1u] = '\0';
  inject_desired(fx, 3, large);
  inject_desired(fx, 1, large);
  inject_desired(fx, 2, large); /* 3 * (12 + 56) > 8 * (12 + 8): drops 3 too */
  answer_last_get(fx, 0, NULL);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 2);
  answer_last_get(fx, 2, "{\"s\":2}");
  assert_int_equal(count_gets(fx), 3);
  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.snapshots, 2);
  assert_int_equal(count_gets(fx), 3);

  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  fx->options.desired_patch_buffer = AZ_SPAN_EMPTY;
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);
  memset(&rec, 0, sizeof(rec));
  set_desired(fx, &rec);
  size_t const gets = count_gets(fx);
  inject_desired(fx, 1, "{}");
  answer_last_get(fx, 0, NULL);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), gets + 1u);
  answer_last_get(fx, 1, "{\"s\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 1);
}

/* Idle, an application GET behind the handler delivers nothing (twin spec 4.4 rule 4). */
static void an_app_get_behind_the_handler_delivers_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);
  desired_record drec = { 0 };
  set_desired(fx, &drec);
  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(drec.count, 1);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  const uint8_t body[] = { 0x08, 0x02, 0x1A, 0x02, '{', '}' };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
  assert_int_equal(drec.count, 1);
  assert_int_equal(drec.version, 3);
}

typedef enum desired_reentry_action
{
  DESIRED_REENTRY_CLEAR,
  DESIRED_REENTRY_REPLACE,
  DESIRED_REENTRY_DEINIT,
} desired_reentry_action;

typedef struct desired_reentry
{
  fixture* fx;
  desired_record rec;
  desired_record replacement;
  uint64_t at_version;
  desired_reentry_action action;
} desired_reentry;

/* At version at_version, clear or replace the handler, or deinitialize the client. */
static void on_desired_reentering(
    az_iot_mqttv5_twin_desired_kind kind,
    uint64_t version,
    const uint8_t* payload,
    size_t payload_len,
    void* user_ctx)
{
  desired_reentry* r = (desired_reentry*)user_ctx;
  on_desired(kind, version, payload, payload_len, &r->rec);
  if (version != r->at_version)
  {
    return;
  }
  switch (r->action)
  {
    case DESIRED_REENTRY_CLEAR:
      assert_int_equal(
          az_iot_mqttv5_twin_client_set_desired_handler(&r->fx->twin, NULL, NULL), AZ_IOT_OK);
      break;
    case DESIRED_REENTRY_REPLACE:
      assert_int_equal(
          az_iot_mqttv5_twin_client_set_desired_handler(&r->fx->twin, on_desired, &r->replacement),
          AZ_IOT_OK);
      break;
    case DESIRED_REENTRY_DEINIT:
      az_iot_mqttv5_twin_client_deinit(&r->fx->twin);
      break;
  }
}

/* A handler cleared or replaced, or the client deinitialized, from a buffered patch stops the
 * rest; a replacement starts its own resync. */
static void a_handler_change_during_buffered_patches_stops_them(void** state)
{
  for (int action = DESIRED_REENTRY_CLEAR; action <= DESIRED_REENTRY_DEINIT; ++action)
  {
    fixture* fx = (fixture*)*state;
    if (action != DESIRED_REENTRY_CLEAR)
    {
      assert_int_equal(teardown(state), 0);
      assert_int_equal(setup(state), 0);
      fx = (fixture*)*state;
    }
    enable_desired_updates(fx);
    desired_reentry reentry = { fx, { 0 }, { 0 }, 1, (desired_reentry_action)action };
    assert_int_equal(
        az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, on_desired_reentering, &reentry),
        AZ_IOT_OK);
    open_to_connected(fx);
    inject_desired(fx, 1, "{}");
    inject_desired(fx, 2, "{}");
    answer_last_get(fx, 0, NULL);
    assert_int_equal(reentry.rec.count, 1);
    assert_int_equal(reentry.rec.version, 1);
    assert_false(reentry.replacement.fired);
    if (action == DESIRED_REENTRY_REPLACE)
    {
      assert_int_equal(count_gets(fx), 2);
      const uint8_t expect[] = { 0x08, 0x01 }; /* DESIRED, no filter */
      assert_int_equal(last_get(fx)->payload_len, sizeof(expect));
      assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));
      answer_last_get(fx, 2, "{\"s\":2}");
      assert_int_equal(reentry.replacement.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
      assert_int_equal(reentry.replacement.version, 2);
    }
    else
    {
      assert_int_equal(count_gets(fx), 1);
    }
    if (action == DESIRED_REENTRY_DEINIT)
    {
      assert_int_equal(
          az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
    }
  }
}

/* Clearing the handler drops the buffered patches and the desired need (twin spec 4.1). */
static void clearing_the_handler_drops_the_buffered_patches(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);
  inject_desired(fx, 2, "{\"b\":2}");

  assert_int_equal(az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, NULL, NULL), AZ_IOT_OK);
  answer_last_get(fx, 0, NULL);
  assert_int_equal(count_gets(fx), 1);

  set_desired(fx, &rec);
  assert_int_equal(count_gets(fx), 2);
  answer_last_get(fx, 0, NULL);
  assert_false(rec.fired);
  inject_desired(fx, 1, "{\"a\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);
}

/* A session end drops the buffer and the announced version (twin spec 4.7). */
static void a_session_end_drops_the_buffered_desired_patches(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);
  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 5, NULL);

  reconnect(fx);
  assert_int_equal(count_gets(fx), 1);
  answer_last_get(fx, 0, NULL);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 1);
  inject_desired(fx, 1, "{\"a\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
}

/* An identity change forgets the applied desired version. */
static void an_identity_change_forgets_the_desired_version(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);
  answer_last_get(fx, 3, "{\"s\":3}");

  drop_session(fx);
  announce_identity_change(&fx->conn);
  reopen_hooked(fx, NULL);
  const uint8_t expect[] = { 0x08, 0x01 }; /* DESIRED, no filter */
  assert_int_equal(last_get(fx)->payload_len, sizeof(expect));
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));
}

static void init_rejects_a_malformed_desired_patch_buffer(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  az_span no_ptr = AZ_SPAN_FROM_BUFFER(fx->desired_patch_buffer);
  no_ptr._internal.ptr = NULL;
  az_span negative = AZ_SPAN_FROM_BUFFER(fx->desired_patch_buffer);
  negative._internal.size = -1;
  fx->options.desired_patch_buffer = no_ptr;
  assert_int_equal(
      az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_ERR_INVALID_ARG);
  fx->options.desired_patch_buffer = negative;
  assert_int_equal(
      az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_ERR_INVALID_ARG);
  fx->options.desired_patch_buffer = AZ_SPAN_EMPTY;
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* Assert @p deadline ends @p delay_ms after a time in [@p from_ms, now]. */
static void assert_deadline_after(
    const az_iot_deadline* deadline,
    uint64_t from_ms,
    uint64_t delay_ms)
{
  assert_true(az_iot_deadline__is_set(deadline));
  assert_in_range(deadline->_internal.at_ms, from_ms + delay_ms, az_iot_time_mono_ms() + delay_ms);
}

/* Fail the next publish on the current session's client with AZ_IOT_ERR_NOT_ENOUGH_SPACE. */
static void refuse_the_next_publish_as_too_large(fixture* fx)
{
  az_iot_mock_mqtt_client_set_next_result(
      fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

/* Reconnect with the twin observer first, or the tracker's. */
static void reconnect_in_order(
    fixture* fx,
    bool tracker_first,
    void (*before_connected)(fixture* fx))
{
  if (tracker_first)
  {
    put_the_tracker_observer_first(fx);
  }
  drop_session(fx);
  reopen_hooked(fx, before_connected);
}

/* ------------------------------------------------------------------------- */
/* one GET on the wire (twin spec 4.4, 9.1)                                  */
/* ------------------------------------------------------------------------- */
/* A GET the GET on the wire covers shares it, and each waiter sees only what it asked for. */
static void a_get_covered_by_the_get_on_the_wire_shares_it(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record both = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &both), AZ_IOT_OK);
  az_iot_mqttv5_twin_get_options desired_only = az_iot_mqttv5_twin_get_options_default();
  desired_only.sections = AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED;
  get_record desired = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &desired_only, on_get, &desired),
      AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);

  uint8_t corr[16];
  copy_correlation(last_get(fx), corr);
  /* TwinGetResponse { 1: 3, 2: 9, 3: {"d":3}, 4: {"r":9} } */
  const uint8_t body[] = { 0x08, 0x03, 0x10, 0x09, 0x1A, 0x07, '{', '"', 'd', '"', ':',
                           '3',  '}',  0x22, 0x07, '{',  '"',  'r', '"', ':', '9', '}' };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(both.fired);
  assert_true(both.desired.has_payload);
  assert_true(both.reported.has_payload);
  assert_true(desired.fired);
  assert_true(desired.desired.has_payload);
  assert_false(desired.reported.has_payload);
  assert_int_equal(desired.reported.version, 9);
}

/* A GET the GET on the wire does not cover replaces it with one for both, under new correlation
 * data; an answer to the replaced one is dropped. */
static void a_get_not_covered_by_the_get_on_the_wire_replaces_it(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  az_iot_mqttv5_twin_get_options options = az_iot_mqttv5_twin_get_options_default();
  options.sections = AZ_IOT_MQTTV5_TWIN_SECTIONS_DESIRED;
  get_record desired = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &options, on_get, &desired), AZ_IOT_OK);
  uint8_t first[16];
  copy_correlation(last_get(fx), first);
  options.sections = AZ_IOT_MQTTV5_TWIN_SECTIONS_REPORTED;
  get_record reported = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &options, on_get, &reported),
      AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 2);
  assert_memory_not_equal(last_get(fx)->correlation_data, first, sizeof(first));
  const uint8_t both_sections[] = { 0x08, 0x03 };
  assert_int_equal(last_get(fx)->payload_len, sizeof(both_sections));
  assert_memory_equal(last_get(fx)->payload, both_sections, sizeof(both_sections));

  const uint8_t body[] = { 0x08, 0x03, 0x10, 0x09 };
  inject_twin(fx, "twin-get-response:1", first, body, sizeof(body));
  assert_false(desired.fired);
  assert_false(reported.fired);

  answer_last_get_with_versions(fx, 3, 9);
  assert_true(desired.fired);
  assert_true(reported.fired);
}

/* A GET on the wire for two minutes or more is not shared: a new GET replaces it. */
static void a_get_on_the_wire_for_two_minutes_is_not_shared(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record first = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &first), AZ_IOT_OK);
  az_iot_deadline__expire_now(&fx->twin._internal.get_attach_deadline);
  get_record second = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &second), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 2);

  answer_last_get_with_versions(fx, 3, 9);
  assert_true(first.fired);
  assert_true(second.fired);
}

/* ------------------------------------------------------------------------- */
/* reported patch rules (twin spec 4.5)                                      */
/* ------------------------------------------------------------------------- */

/* Until the patch is acknowledged, another patch and a new encode buffer are AZ_IOT_ERR_BUSY:
 * the patch is sent again from the buffer. */
static void a_second_patch_and_a_new_encode_buffer_are_busy_until_the_patch_is_acknowledged(
    void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  patch_record second = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, k_patch, sizeof(k_patch) - 1, on_patch, &second),
      AZ_IOT_ERR_BUSY);
  uint8_t other_buffer[64];
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(&fx->twin, AZ_SPAN_FROM_BUFFER(other_buffer)),
      AZ_IOT_ERR_BUSY);

  answer_last_patch(fx, 1, 10);
  assert_true(rec.fired);
  assert_false(second.fired);
  make_patch(fx, &second);
  assert_last_patch_is(fx, 10);
}

/* A patch over AZ_IOT_MQTTV5_TWIN_REPORTED_PATCH_MAX bytes is refused; one of exactly that
 * size is sent. */
static void a_patch_over_the_maximum_size_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;
  static uint8_t payload[AZ_IOT_MQTTV5_TWIN_REPORTED_PATCH_MAX + 1u];
  static uint8_t buffer[AZ_IOT_MQTTV5_TWIN_REPORTED_PATCH_MAX + 32u];
  memset(payload, ' ', sizeof(payload));
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(&fx->twin, AZ_SPAN_FROM_BUFFER(buffer)),
      AZ_IOT_OK);
  open_to_connected_with_versions(fx, 0, 9);

  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, payload, sizeof(payload), on_patch, &rec),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 0);
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, payload, sizeof(payload) - 1u, on_patch, &rec),
      AZ_IOT_OK);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
}

/* A reported version of 0 never becomes if_match: the version is read again at the GET's
 * timeout, and the patch is sent once it is known. */
static void a_reported_version_of_zero_never_becomes_if_match(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  answer_last_get_with_versions(fx, 0, 0);
  assert_int_equal(count_gets(fx), 1);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 0);

  az_iot_deadline__expire_now(&fx->twin._internal.get.resend_deadline);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 2);
  answer_last_get_with_versions(fx, 0, 9);
  assert_last_patch_is(fx, 9);
  assert_false(rec.fired);
}

/* VERSION_MISMATCH at if_match contradicts itself: the patch is sent again at once, then only
 * at its timeout. */
static void a_version_mismatch_at_if_match_is_sent_again_once_then_at_its_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  answer_last_patch(fx, 2, 9);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 2);
  assert_last_patch_is(fx, 9);
  answer_last_patch(fx, 2, 9);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 2);

  az_iot_deadline__expire_now(&fx->twin._internal.patch.resend_deadline);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 3);
  assert_last_patch_is(fx, 9);
  assert_false(rec.fired);
}

/* VERSION_MISMATCH at if_match + 1: the patch was applied by an earlier send. */
static void a_version_mismatch_at_the_next_version_is_success(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  answer_last_patch(fx, 2, 10);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
  assert_int_equal(rec.version, 10);
}

/* VERSION_MISMATCH without a version is checked with a reported GET; a GET at if_match sends
 * the patch again. */
static void a_version_mismatch_without_a_version_reads_it_then_sends_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  answer_last_patch(fx, 2, 0);
  assert_int_equal(count_gets(fx), 2);
  answer_last_get_with_versions(fx, 0, 9);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 2);
  assert_last_patch_is(fx, 9);
  assert_false(rec.fired);
}

/* PAYLOAD_INVALID ends the patch with its verdict; its version is the next if_match. */
static void a_rejected_payload_reaches_the_caller_with_the_reported_version(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  answer_last_patch(fx, 3, 11);
  assert_true(rec.fired);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_PAYLOAD_INVALID);
  assert_int_equal(rec.version, 11);
  patch_record next = { 0 };
  make_patch(fx, &next);
  assert_last_patch_is(fx, 11);
}

/* INTERNAL_ERROR, THROTTLED, UNSPECIFIED, an unknown result and an unreadable answer leave the
 * outcome unknown: the patch is sent again at its timeout, under new correlation data. */
static void a_patch_without_a_verdict_is_sent_again_at_its_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  const uint8_t results[] = { 5, 6, 0, 99 };
  for (size_t i = 0; i <= sizeof(results); ++i)
  {
    size_t const sent = count_publishes_of(fx, TWIN_PATCH_TYPE);
    uint8_t corr[16];
    copy_correlation(last_publish_of(fx, TWIN_PATCH_TYPE), corr);
    if (i < sizeof(results))
    {
      answer_last_patch(fx, results[i], 9);
    }
    else
    {
      const uint8_t truncated[] = { 0x08 };
      inject_twin(fx, "twin-reported-patch-response:1", corr, truncated, sizeof(truncated));
    }
    assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), sent);
    az_iot_deadline__expire_now(&fx->twin._internal.patch.resend_deadline);
    assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
    assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), sent + 1u);
    assert_last_patch_is(fx, 9);
    assert_memory_not_equal(
        last_publish_of(fx, TWIN_PATCH_TYPE)->correlation_data, corr, sizeof(corr));
  }
  assert_false(rec.fired);
}

/* A GET answer from before the patch was made does not speak for it: at if_match it does not
 * end the wait for the patch's timeout. */
static void a_get_answer_from_before_the_patch_does_not_send_it_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  get_record got = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &got), AZ_IOT_OK);
  patch_record rec = { 0 };
  make_patch(fx, &rec);
  answer_last_patch(fx, 5, 9);

  answer_last_get_with_versions(fx, 0, 9);
  assert_true(got.fired);
  assert_false(rec.fired);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
}

/* A GET answer at if_match + 1 acknowledges the patch: its tracker entry ends and a late patch
 * answer is dropped. */
static void a_get_answer_at_the_next_version_acknowledges_the_patch(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  get_record got = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &got), AZ_IOT_OK);
  patch_record rec = { 0 };
  make_patch(fx, &rec);
  uint8_t patch_corr[16];
  copy_correlation(last_publish_of(fx, TWIN_PATCH_TYPE), patch_corr);

  answer_last_get_with_versions(fx, 0, 10);
  assert_true(rec.fired);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
  assert_int_equal(rec.version, 10);
  assert_false(az_iot_test_has_unsettled_deliveries(&fx->conn));

  rec.fired = false;
  const uint8_t ok[] = { 0x08, 0x01, 0x10, 0x0A };
  inject_twin(fx, "twin-reported-patch-response:1", patch_corr, ok, sizeof(ok));
  assert_false(rec.fired);
}

/* ------------------------------------------------------------------------- */
/* timeouts (twin spec 4.6)                                                  */
/* ------------------------------------------------------------------------- */

/* Each unanswered send waits longer (5, 6, 8 minutes, plus jitter); an answer starts the
 * schedule over. */
static void the_resend_timeout_follows_the_schedule_and_starts_over_after_an_answer(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_connection_client__set_defensive_timeout_random_source(&fx->conn, no_jitter, NULL);
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  uint64_t from_ms = az_iot_time_mono_ms();
  make_patch(fx, &rec);
  assert_deadline_after(&fx->twin._internal.patch.resend_deadline, from_ms, 300000u);

  const uint32_t next_ms[] = { 360000u, 480000u };
  for (size_t i = 0; i < 2; ++i)
  {
    expire_wire_request_timeouts(fx);
    from_ms = az_iot_time_mono_ms();
    assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
    assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), i + 2u);
    assert_deadline_after(&fx->twin._internal.patch.resend_deadline, from_ms, next_ms[i]);
  }

  from_ms = az_iot_time_mono_ms();
  answer_last_patch(fx, 5, 9);
  assert_deadline_after(&fx->twin._internal.patch.resend_deadline, from_ms, 300000u);
  assert_false(rec.fired);
}

/* Only an unanswered request checks a skipped SUBSCRIBE before it is sent again: one answered
 * without a verdict is sent again without it. */
static void only_an_unanswered_request_rechecks_a_skipped_subscribe(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  drop_session(fx);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_test_complete_mqttv5_connect_with_session_present(&fx->conn, fx->mock, true));
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  answer_last_patch(fx, 5, 9);
  az_iot_deadline__expire_now(&fx->twin._internal.patch.resend_deadline);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 2);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);

  expire_wire_request_timeouts(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE), 1);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 2);
  assert_true(az_iot_test_grant_pending_subscriptions(&fx->conn, fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 3);
}

/* The connection waits no longer than the twin's next deadline: here a GET's request timeout. */
static void the_connection_wait_ends_at_the_next_twin_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_set_request_timeout(&fx->twin, 2000u), AZ_IOT_OK);
  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);
  (void)az_iot_connection_client_do_work(&fx->conn, 60000u);
  assert_true(
      az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms
      <= 2000u);
}

/* ------------------------------------------------------------------------- */
/* session end, discards, identity (twin spec 4.7)                           */
/* ------------------------------------------------------------------------- */

/* A patch still queued (the adapter refused it) at a session end is sent once on the next
 * session, whichever observer hears of the end first. */
static void a_queued_patch_at_a_session_end_is_sent_once_on_the_next_session(void** state)
{
  for (int tracker_first = 0; tracker_first < 2; ++tracker_first)
  {
    fixture* fx = (fixture*)*state;
    if (tracker_first)
    {
      assert_int_equal(teardown(state), 0);
      assert_int_equal(setup(state), 0);
      fx = (fixture*)*state;
    }
    open_to_connected_with_versions(fx, 0, 9);
    az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
    patch_record rec = { 0 };
    make_patch(fx, &rec);

    reconnect_in_order(fx, tracker_first != 0, NULL);
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
    assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
    assert_last_patch_is(fx, 9);
    answer_last_patch(fx, 1, 10);
    assert_true(rec.fired);
    assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
  }
}

/* A patch unacknowledged at a session end is sent again on a resumed session that skips the
 * SUBSCRIBE (twin spec 4.7). */
static void a_patch_unacknowledged_at_a_session_end_is_sent_again_when_the_subscribe_is_skipped(
    void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);
  drop_session(fx);

  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_true(az_iot_test_complete_mqttv5_connect_with_session_present(&fx->conn, fx->mock, true));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE), 0);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
  assert_last_patch_is(fx, 9);
  answer_last_patch(fx, 1, 10);
  assert_true(rec.fired);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
}

/* A patch the adapter cannot fit fails the call, not the callback, and holds nothing. */
static void a_patch_the_adapter_cannot_fit_fails_the_call(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  refuse_the_next_publish_as_too_large(fx);
  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, k_patch, sizeof(k_patch) - 1, on_patch, &rec),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_false(rec.fired);

  make_patch(fx, &rec);
  assert_last_patch_is(fx, 9);
}

/* A patch made offline that the adapter cannot fit once connected fails its callback, once. */
static void a_patch_made_offline_that_cannot_be_sent_fails_its_callback_once(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  drop_session(fx);
  patch_record rec = { 0 };
  make_patch(fx, &rec);

  reopen_hooked(fx, refuse_the_next_publish_as_too_large);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_false(rec.had_result);
  rec.fired = false;
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(rec.fired);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), 1);
}

/* A sent patch whose resend cannot be sent may have been applied: the next patch reads the
 * reported version first (twin spec 4.5 rule 3) instead of reusing the old if_match. */
static void a_sent_patch_that_cannot_be_sent_again_makes_the_next_patch_read_the_version(
    void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record first = { 0 };
  make_patch(fx, &first);
  assert_last_patch_is(fx, 9);
  drop_session(fx);

  reopen_hooked(fx, refuse_the_next_publish_as_too_large);
  assert_true(first.fired);
  assert_int_equal(first.status, AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  size_t const gets = count_publishes_of(fx, TWIN_GET_TYPE);
  size_t const patches = count_publishes_of(fx, TWIN_PATCH_TYPE); /* the refused resend */
  patch_record second = { 0 };
  make_patch(fx, &second);
  assert_int_equal(count_publishes_of(fx, TWIN_GET_TYPE), gets + 1);
  assert_int_equal(count_publishes_of(fx, TWIN_PATCH_TYPE), patches);
  answer_last_get_with_versions(fx, 0, 10);
  assert_last_patch_is(fx, 10);
  assert_false(second.fired);
}

/* A GET the adapter cannot fit fails its waiter with AZ_IOT_ERR_NOT_ENOUGH_SPACE. */
static void a_get_the_adapter_cannot_fit_fails_its_waiter(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  refuse_the_next_publish_as_too_large(fx);
  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

/* An identity change fails the patch and the waiting GETs with AZ_IOT_ERR_NOT_CONNECTED and
 * forgets the reported version, whichever observer hears of it first. */
static void an_identity_change_fails_the_patch_and_the_gets_and_forgets_the_version(void** state)
{
  for (int tracker_first = 0; tracker_first < 2; ++tracker_first)
  {
    fixture* fx = (fixture*)*state;
    if (tracker_first)
    {
      assert_int_equal(teardown(state), 0);
      assert_int_equal(setup(state), 0);
      fx = (fixture*)*state;
      put_the_tracker_observer_first(fx);
    }
    open_to_connected_with_versions(fx, 0, 9);
    get_record got = { 0 };
    assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &got), AZ_IOT_OK);
    patch_record rec = { 0 };
    make_patch(fx, &rec);

    announce_identity_change(&fx->conn);
    assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
    assert_true(rec.fired);
    assert_int_equal(rec.status, AZ_IOT_ERR_NOT_CONNECTED);
    assert_true(got.fired);
    assert_int_equal(got.status, AZ_IOT_ERR_NOT_CONNECTED);

    size_t const gets = count_gets(fx);
    patch_record next = { 0 };
    make_patch(fx, &next);
    assert_int_equal(count_gets(fx), gets + 1u);
    assert_int_equal(last_get(fx)->payload_len, 0);
  }
}

/* deinit drops an unacknowledged patch without calling its callback. */
static void deinit_drops_an_unacknowledged_patch_silently(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  patch_record rec = { 0 };
  make_patch(fx, &rec);
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  assert_false(rec.fired);
}

static void init_rejects_a_null_client(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_mqttv5_twin_client_init(NULL, &fx->conn, &fx->options), AZ_IOT_ERR_INVALID_ARG);
}

static void init_rejects_a_null_connection(void** state)
{
  (void)state;
  static uint8_t workspace[AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE];
  const az_iot_mqttv5_twin_client_options options = default_options(workspace);
  az_iot_mqttv5_twin_client local;
  assert_int_equal(az_iot_mqttv5_twin_client_init(&local, NULL, &options), AZ_IOT_ERR_INVALID_ARG);
}

static void init_against_an_mqtt_v3_connection_is_rejected(void** state)
{
  (void)state;

  /* A direct connection declares its generation up front, so the pin can be
   * answered at init rather than deferred to connect. */
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V3;
  az_iot_connection_client conn;
  assert_int_equal(az_iot_test_connection_client_init(&conn, &opts), AZ_IOT_OK);

  static uint8_t workspace[AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE];
  const az_iot_mqttv5_twin_client_options options = default_options(workspace);
  az_iot_mqttv5_twin_client twin;
  assert_int_equal(
      az_iot_mqttv5_twin_client_init(&twin, &conn, &options),
      AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH);

  az_iot_test_connection_client_deinit(&conn);
}

static void deinit_tolerates_null(void** state)
{
  (void)state;
  az_iot_mqttv5_twin_client_deinit(NULL);
}

static void deinit_zeroes_the_client(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqttv5_twin_client_deinit(&fx->twin);

  /* Zeroed rather than merely flagged: a stale connection pointer left behind
   * is what a later get() would publish through. */
  const unsigned char* raw = (const unsigned char*)&fx->twin;
  for (size_t i = 0; i < sizeof(fx->twin); ++i)
  {
    assert_int_equal(raw[i], 0);
  }

  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
}

static void deinit_is_idempotent(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  /* The second call runs against a zeroed struct and must not follow the
   * now-NULL connection pointer into unregister. */
  az_iot_mqttv5_twin_client_deinit(&fx->twin);

  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
}

static void deinit_unregisters_the_inbound_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  enable_desired_updates(fx);
  open_to_connected(fx);

  desired_record des = { 0 };
  get_record get = { 0 };
  uint8_t corr[16];
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, on_desired, &des), AZ_IOT_OK);
  issue_get(fx, &get, corr);

  az_iot_mqttv5_twin_client_deinit(&fx->twin);

  /* The handler must be gone: left behind, it would dispatch into a zeroed
   * client. */
  const uint8_t body[] = { 0x08, 0x04, 0x12, 0x02, '{', '}' };
  inject_twin(fx, "desired-patch:1", NULL, body, sizeof(body));
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_false(des.fired);
  assert_false(get.fired);

  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
}

static void deinit_frees_the_connect_time_bind_slot(void** state)
{
  (void)state;

  /* deinit() must withdraw the bind registration. Releasing the profile does
   * NOT do it. A leak retires one of the connection's
   * AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_CLIENTS slots per cycle and -- far worse -- leaves
   * the connection holding a callback into a destroyed client to invoke on the next connect.
   * Distinct addresses, because the registry is keyed on the owner pointer and reusing one address
   * would overwrite the same slot and hide the leak. */
  az_iot_connection_client conn;
  init_connection(&conn);

  az_iot_mqttv5_twin_client twins[AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_FEATURE_CLIENTS + 2];
  static uint8_t workspace[AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE];
  const az_iot_mqttv5_twin_client_options options = default_options(workspace);
  for (size_t i = 0; i < sizeof(twins) / sizeof(twins[0]); ++i)
  {
    assert_int_equal(az_iot_mqttv5_twin_client_init(&twins[i], &conn, &options), AZ_IOT_OK);
    az_iot_mqttv5_twin_client_deinit(&twins[i]);
  }

  az_iot_test_connection_client_deinit(&conn);
}

static void a_deinitialized_twin_client_is_not_called_on_a_later_session_end(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);

  /* deinit() must unhook the session-end handler too. If it did not, the
   * connection would call into a zeroed client -- and, worse, into whatever the
   * application had already freed behind the user context. */
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  assert_false(rec.fired);

  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* Ending the session needs a CONNECTED hub and a failure reason. */
static void ending_the_hub_session_needs_a_connected_session(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client__end_hub_session(NULL, AZ_IOT_ERR_TIMEOUT), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__end_hub_session(&fx->conn, AZ_IOT_ERR_TIMEOUT),
      AZ_IOT_ERR_NOT_CONNECTED);
  open_to_connected(fx);
  assert_int_equal(
      az_iot_connection_client__end_hub_session(&fx->conn, AZ_IOT_OK), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__end_hub_session(&fx->conn, AZ_IOT_ERR_TIMEOUT), AZ_IOT_OK);
  /* A second request while the first DISCONNECT is outstanding sends no other. */
  assert_int_equal(
      az_iot_connection_client__end_hub_session(&fx->conn, AZ_IOT_ERR_TIMEOUT), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
}

/* ------------------------------------------------------------------------- */
/* run-time limits and workspace                                             */
/* ------------------------------------------------------------------------- */

/* The size query and the constant-expression macro agree, 0 selects the default, and a NULL or
 * out-of-range limit has no size. */
static void the_workspace_size_matches_the_macro(void** state)
{
  (void)state;
  const az_iot_mqttv5_twin_client_options defaults = az_iot_mqttv5_twin_client_options_default();
  assert_null(defaults.workspace);
  assert_int_equal(defaults.workspace_size, 0);
  az_iot_twin_client_limits limits = defaults.limits;
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE);
  limits.max_pending_requests = 1;
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(1));
  limits.max_pending_requests = AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT;
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_workspace_size(&limits),
      AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT));
  limits.max_pending_requests = AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT + 1u;
  assert_int_equal(az_iot_mqttv5_twin_client_get_workspace_size(&limits), 0);
  assert_int_equal(az_iot_mqttv5_twin_client_get_workspace_size(NULL), 0);
}

typedef struct error_capture
{
  int error_count;
  char last_error[AZ_IOT_LOG_MESSAGE_MAX];
} error_capture;

static void capture_errors(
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
  error_capture* c = (error_capture*)user_ctx;
  if (level == AZ_IOT_LOG_LEVEL_ERROR && msg != NULL)
  {
    c->error_count++;
    snprintf(c->last_error, sizeof(c->last_error), "%s", msg);
  }
}

/** @brief Runs init with @p options on a fresh client, capturing ERROR logs in @p c. */
static az_iot_result init_capturing_errors(
    fixture* fx,
    const az_iot_mqttv5_twin_client_options* options,
    error_capture* c)
{
  memset(c, 0, sizeof(*c));
  az_iot_log_sink sink = { 0 };
  sink.sink = capture_errors;
  sink.user_ctx = c;
  sink.min_level = AZ_IOT_LOG_LEVEL_ERROR;
  az_iot_log_set_global_sink(&sink);
  az_iot_mqttv5_twin_client twin;
  az_iot_result result = az_iot_mqttv5_twin_client_init(&twin, &fx->conn, options);
  az_iot_log_set_global_sink(NULL);
  return result;
}

/* A limit above its maximum, NULL options, and a NULL or too-small workspace are refused with an
 * ERROR log, before anything is attached to the connection. */
static void init_rejects_invalid_limits_and_workspaces(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  error_capture cap;

  az_iot_mqttv5_twin_client_options options = fx->options;
  options.limits.max_pending_requests = AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT + 1u;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.error_count, 1);
  assert_non_null(strstr(cap.last_error, "max_pending_requests"));

  assert_int_equal(init_capturing_errors(fx, NULL, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.error_count, 1);

  options = fx->options;
  options.workspace = NULL;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(cap.error_count, 1);
  assert_non_null(strstr(cap.last_error, "needed"));

  options = fx->options;
  options.workspace_size = AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE - 1u;
  assert_int_equal(init_capturing_errors(fx, &options, &cap), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(cap.error_count, 1);
  assert_non_null(strstr(cap.last_error, "needed"));

  /* Nothing was attached: the client can still be initialized. */
  assert_int_equal(fx->conn.required_profile_refs, 0);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
}

/* At a limit of 1, in a workspace of exactly that size at an odd address, one request is held,
 * the next is refused, and answering the first makes room again. */
static void a_limit_of_one_holds_one_request(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  static uint8_t unaligned[AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(1) + 1u];
  az_iot_mqttv5_twin_client_options options = { 0 };
  options.limits.max_pending_requests = 1;
  options.workspace = unaligned + 1;
  options.workspace_size = AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(1);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);
  open_to_connected(fx);

  get_record first = { 0 };
  uint8_t corr[16];
  issue_get(fx, &first, corr);
  get_record second = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &second), AZ_IOT_ERR_NOT_SUPPORTED);

  static const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(first.fired);
  assert_int_equal(first.status, AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &second), AZ_IOT_OK);
}

/* At the largest limit, in a workspace of exactly its size: every request is held, the next is
 * refused, and answering one makes room again. */
static void the_largest_limit_holds_every_request(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  static uint8_t workspace[AZ_IOT_MQTTV5_TWIN_CLIENT_WORKSPACE_SIZE(
      AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT)];
  az_iot_mqttv5_twin_client_options options = az_iot_mqttv5_twin_client_options_default();
  options.limits.max_pending_requests = AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT;
  options.workspace = workspace;
  options.workspace_size = sizeof(workspace);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);
  open_to_connected(fx);

  get_record first = { 0 };
  uint8_t corr[16];
  issue_get(fx, &first, corr);
  /* Never answered: they share one record. */
  get_record unanswered = { 0 };
  for (size_t i = 1; i < AZ_IOT_TWIN_CLIENT_MAX_PENDING_REQUESTS_LIMIT; ++i)
  {
    assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &unanswered), AZ_IOT_OK);
  }
  get_record refused = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &refused), AZ_IOT_ERR_NOT_SUPPORTED);

  static const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "twin-get-response:1", corr, body, sizeof(body));
  assert_true(first.fired);
  assert_int_equal(first.status, AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &refused), AZ_IOT_OK);
}

/* deinit wipes the workspace: it held requests and their callbacks. */
static void deinit_wipes_the_workspace(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  get_record rec = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);

  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  for (size_t i = 0; i < sizeof(fx->workspace); ++i)
  {
    assert_int_equal(fx->workspace[i], 0);
  }
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_setup_teardown(
        ending_the_hub_session_needs_a_connected_session, setup, teardown),
    cmocka_unit_test_setup_teardown(init_subscribes_no_per_feature_twin_filter, setup, teardown),
    cmocka_unit_test_setup_teardown(get_publishes_a_conformant_request, setup, teardown),
    cmocka_unit_test_setup_teardown(
        each_request_carries_a_distinct_correlation_id, setup, teardown),
    cmocka_unit_test_setup_teardown(get_response_decodes_both_sections, setup, teardown),
    cmocka_unit_test_setup_teardown(a_get_response_may_omit_a_section_payload, setup, teardown),
    cmocka_unit_test_setup_teardown(a_get_response_skips_unknown_fields, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_response_with_unknown_correlation_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_response_without_correlation_data_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        correlation_data_of_the_wrong_length_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_response_with_an_unusable_type_releases_the_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(a_short_type_value_is_handled, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_response_with_an_unsupported_schema_version_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_explicitly_empty_section_payload_is_present, setup, teardown),
    cmocka_unit_test_setup_teardown(a_response_without_a_type_releases_the_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(a_patch_response_does_not_satisfy_a_get_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(a_message_on_a_longer_topic_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(get_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        get_before_the_device_id_is_assigned_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(get_with_a_full_pending_table_is_rejected, setup, teardown),
    cmocka_unit_test(the_workspace_size_matches_the_macro),
    cmocka_unit_test_setup_teardown(init_rejects_invalid_limits_and_workspaces, setup, teardown),
    cmocka_unit_test_setup_teardown(a_limit_of_one_holds_one_request, setup, teardown),
    cmocka_unit_test_setup_teardown(the_largest_limit_holds_every_request, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_wipes_the_workspace, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_publish_is_sent_again_and_a_second_patch_is_busy, setup, teardown),
    cmocka_unit_test_setup_teardown(
        patch_frames_if_match_from_the_last_reported_version, setup, teardown),
    cmocka_unit_test_setup_teardown(patch_without_a_known_version_reads_it_first, setup, teardown),
    cmocka_unit_test_setup_teardown(a_patch_response_reports_the_verdict, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_version_mismatch_reaches_the_caller_and_corrects_the_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        patch_without_an_encode_buffer_reports_no_space, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_larger_than_the_encode_buffer_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        set_encode_buffer_accepts_exactly_the_documented_overhead, setup, teardown),
    cmocka_unit_test_setup_teardown(set_encode_buffer_rejects_a_malformed_span, setup, teardown),
    cmocka_unit_test_setup_teardown(set_encode_buffer_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(patch_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(patch_rejects_a_null_patch_with_a_length, setup, teardown),
    cmocka_unit_test_setup_teardown(an_empty_patch_is_publishable, setup, teardown),
    cmocka_unit_test_setup_teardown(in_order_patches_are_delivered_as_patches, setup, teardown),
    cmocka_unit_test_setup_teardown(a_gap_fetches_a_desired_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(only_one_snapshot_is_in_flight, setup, teardown),
    cmocka_unit_test_setup_teardown(
        patches_buffered_while_resyncing_apply_after_the_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(an_if_not_match_hit_delivers_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(stale_and_duplicate_patches_are_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_probe_at_the_delivered_version_costs_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(a_probe_ahead_fetches_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(an_empty_desired_payload_is_still_a_patch, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_desired_patch_without_correlation_data_is_delivered, setup, teardown),
    cmocka_unit_test_setup_teardown(connecting_fetches_a_desired_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(a_desired_patch_before_connected_is_delivered, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_reconnect_fetches_only_what_the_handler_lacks, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_app_get_ahead_of_the_handler_delivers_its_desired_payload, setup, teardown),
    cmocka_unit_test_setup_teardown(
        setting_a_handler_while_connected_fetches_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_resumed_handler_does_not_merge_over_what_it_missed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        setting_a_desired_handler_replaces_the_previous_one, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_after_the_maximum_version_is_not_in_order, setup, teardown),
    cmocka_unit_test_setup_teardown(the_largest_get_body_fits, setup, teardown),
    cmocka_unit_test_setup_teardown(a_get_never_lowers_the_reported_version, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_gap_before_connected_is_fetched_once_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(a_refused_snapshot_publish_is_sent_again, setup, teardown),
    cmocka_unit_test_setup_teardown(a_replacement_handler_starts_from_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        without_desired_updates_the_handler_is_never_called, setup, teardown),
    cmocka_unit_test_setup_teardown(
        desired_updates_without_a_handler_fetch_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_desired_patch_during_the_connect_get_is_applied_after_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_probe_during_a_resync_fetches_until_its_version, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_idle_probe_ahead_outlasts_an_older_get_answer, setup, teardown),
    cmocka_unit_test_setup_teardown(a_gap_in_the_buffered_patches_fetches_again, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_full_desired_patch_buffer_is_dropped_and_fetched_again, setup, teardown),
    cmocka_unit_test_setup_teardown(a_patch_that_does_not_fit_empties_the_buffer, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_app_get_behind_the_handler_delivers_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_handler_change_during_buffered_patches_stops_them, setup, teardown),
    cmocka_unit_test_setup_teardown(
        clearing_the_handler_drops_the_buffered_patches, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_end_drops_the_buffered_desired_patches, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_identity_change_forgets_the_desired_version, setup, teardown),
    cmocka_unit_test_setup_teardown(init_rejects_a_malformed_desired_patch_buffer, setup, teardown),
    cmocka_unit_test_setup_teardown(the_snapshot_does_not_take_an_app_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(set_desired_handler_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        get_with_options_encodes_the_selector_and_filters, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_versions_only_get_delivers_both_versions_without_payloads, setup, teardown),
    cmocka_unit_test_setup_teardown(get_with_options_rejects_invalid_arguments, setup, teardown),
    cmocka_unit_test_setup_teardown(the_default_get_options_request_both_sections, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_get_times_out_for_the_application, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_patch_is_sent_again_at_its_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_desired_get_is_sent_again_at_its_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(
        set_request_timeout_and_do_work_reject_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(a_session_end_drops_the_desired_get, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_snapshot_expired_before_connected_is_replaced, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_ended_for_a_provisioning_session_sends_a_new_desired_get_after_reconnect,
        setup,
        teardown),
    cmocka_unit_test_setup_teardown(
        concurrent_get_and_patch_correlate_independently, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_waiting_get_is_sent_again_on_the_next_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        every_waiting_get_shares_one_get_on_the_next_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_made_while_disconnected_is_sent_once_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(a_request_times_out_without_the_twin_do_work, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_timeout_after_a_skipped_subscribe_resubscribes_once, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_snapshot_timeout_after_a_skipped_subscribe_is_sent_again, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_snapshot_waits_for_a_busy_resubscribe_to_be_granted, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_while_disconnected_is_sent_once_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_from_a_callback_of_a_patch_call_keeps_the_outer_patch, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_client_deinitialized_by_a_callback_during_a_request_call, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_client_deinitialized_by_a_callback_during_an_answer, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_get_is_retried_soon_when_puback_slots_are_full, setup, teardown),
    cmocka_unit_test_setup_teardown(a_get_awaiting_its_answer_is_unsettled, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_encode_buffer_cannot_be_replaced_during_a_patch_call, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_client_deinitialized_by_a_callback_at_hub_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_desired_handler_set_from_a_callback_shares_the_get_with_the_patch, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_unacknowledged_at_a_session_end_is_sent_again, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_covered_by_the_get_on_the_wire_shares_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_not_covered_by_the_get_on_the_wire_replaces_it, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_on_the_wire_for_two_minutes_is_not_shared, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_second_patch_and_a_new_encode_buffer_are_busy_until_the_patch_is_acknowledged,
        setup,
        teardown),
    cmocka_unit_test_setup_teardown(a_patch_over_the_maximum_size_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_reported_version_of_zero_never_becomes_if_match, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_version_mismatch_at_if_match_is_sent_again_once_then_at_its_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_version_mismatch_at_the_next_version_is_success, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_version_mismatch_without_a_version_reads_it_then_sends_again, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_rejected_payload_reaches_the_caller_with_the_reported_version, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_without_a_verdict_is_sent_again_at_its_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_answer_from_before_the_patch_does_not_send_it_again, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_answer_at_the_next_version_acknowledges_the_patch, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_resend_timeout_follows_the_schedule_and_starts_over_after_an_answer, setup, teardown),
    cmocka_unit_test_setup_teardown(
        only_an_unanswered_request_rechecks_a_skipped_subscribe, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_connection_wait_ends_at_the_next_twin_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_queued_patch_at_a_session_end_is_sent_once_on_the_next_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_unacknowledged_at_a_session_end_is_sent_again_when_the_subscribe_is_skipped,
        setup,
        teardown),
    cmocka_unit_test_setup_teardown(a_patch_the_adapter_cannot_fit_fails_the_call, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_made_offline_that_cannot_be_sent_fails_its_callback_once, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_sent_patch_that_cannot_be_sent_again_makes_the_next_patch_read_the_version,
        setup,
        teardown),
    cmocka_unit_test_setup_teardown(a_get_the_adapter_cannot_fit_fails_its_waiter, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_identity_change_fails_the_patch_and_the_gets_and_forgets_the_version, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_drops_an_unacknowledged_patch_silently, setup, teardown),
    cmocka_unit_test_setup_teardown(init_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(init_rejects_a_null_connection, setup, teardown),
    cmocka_unit_test_setup_teardown(
        init_against_an_mqtt_v3_connection_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_tolerates_null, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_zeroes_the_client, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_is_idempotent, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_unregisters_the_inbound_handler, setup, teardown),
    cmocka_unit_test_setup_teardown(deinit_frees_the_connect_time_bind_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_deinitialized_twin_client_is_not_called_on_a_later_session_end, setup, teardown),
  };
  return cmocka_run_group_tests_name("mqttv5_twin_client", tests, NULL, NULL);
}
