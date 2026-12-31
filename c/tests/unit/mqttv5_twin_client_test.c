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
 * backend-initiated ones carry the connection's birth nonce instead.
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
#include "internal/twin_client_internal.h"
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

typedef struct reported_record
{
  bool fired;
  section_record section;
} reported_record;

static void on_reported(const az_iot_mqttv5_twin_section* section, void* user_ctx)
{
  reported_record* r = (reported_record*)user_ctx;
  r->fired = true;
  copy_section(section, &r->section);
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
  /* The birth nonce of the current connection, which backend-initiated
   * messages must carry to be accepted. */
  uint8_t nonce[16];
  uint8_t encode_buffer[256];
} fixture;

/** @brief Options with the default limits, in @p workspace of the default size. */
static az_iot_mqttv5_twin_client_options default_options(uint8_t* workspace)
{
  az_iot_mqttv5_twin_client_options options = az_iot_mqttv5_twin_client_options_default();
  options.workspace = workspace;
  options.workspace_size = AZ_IOT_MQTTV5_TWIN_CLIENT_DEFAULT_WORKSPACE_SIZE;
  return options;
}

static void init_connection_ex(az_iot_connection_client* conn, bool push_desired)
{
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.twin_push.push_desired = push_desired;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  assert_int_equal(az_iot_test_connection_client_init(conn, &opts), AZ_IOT_OK);
}

static void init_connection(az_iot_connection_client* conn) { init_connection_ex(conn, false); }

static int setup_ex(void** state, bool push_desired)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  init_connection_ex(&fx->conn, push_desired);

  fx->options = default_options(fx->workspace);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);

  *state = fx;
  return 0;
}

static int setup(void** state) { return setup_ex(state, false); }

/* The birth asks the service to push desired state, so the client does not
 * fetch it on connect. */
static int setup_push_desired(void** state) { return setup_ex(state, true); }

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

/* The birth shares the service-bound topic with the twin requests; `type` tells them apart. */
static bool is_birth(const az_iot_mock_call* c)
{
  return c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->topic, TWIN_SRV_TOPIC) == 0
      && strcmp(c->user_type, "birth:1") == 0;
}

static bool is_twin_request(const az_iot_mock_call* c)
{
  return c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->topic, TWIN_SRV_TOPIC) == 0
      && !is_birth(c);
}

/* Most recent birth PUBLISH, or NULL. */
static const az_iot_mock_call* find_birth(az_iot_mock_mqtt_client* m)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(m, i - 1);
    if (is_birth(c))
    {
      return c;
    }
  }
  return NULL;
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

/* CONNACK and SUBACKs after open(), up to the published birth; records its nonce. */
static void open_to_birth_after_open(fixture* fx)
{
  assert_non_null(fx->mock);

  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &connack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  /* Collect the packet ids first: injecting appends to the same history the
   * iteration walks, so acking in place would read a moving array. */
  uint16_t ids[16];
  size_t id_count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = 0; i < n && id_count < (sizeof(ids) / sizeof(ids[0])); ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i);
    if (c->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE)
    {
      ids[id_count++] = c->packet_id;
    }
  }
  assert_true(id_count > 0);

  for (size_t i = 0; i < id_count; ++i)
  {
    az_iot_mqtt_event suback;
    memset(&suback, 0, sizeof(suback));
    suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
    suback.status = AZ_IOT_OK;
    suback.packet_id = ids[i];
    assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &suback));
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }

  const az_iot_mock_call* birth = find_birth(fx->mock);
  assert_non_null(birth);
  assert_int_equal(birth->correlation_data_len, 16);
  memcpy(fx->nonce, birth->correlation_data, sizeof(fx->nonce));
}

/* Answer the birth recorded by open_to_birth_after_open(). */
static void ack_birth(fixture* fx, uint64_t desired, uint64_t reported)
{
  /* BirthAck { 10: desired_version, 11: reported_version }; proto3 omits a
   * zero, so an unset version simply is not written. */
  uint8_t ack_body[24];
  size_t ack_len = 0;
  if (desired)
  {
    ack_body[ack_len++] = 0x50;
    assert_true(desired < 128);
    ack_body[ack_len++] = (uint8_t)desired;
  }
  if (reported)
  {
    ack_body[ack_len++] = 0x58;
    assert_true(reported < 128);
    ack_body[ack_len++] = (uint8_t)reported;
  }

  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = fx->nonce;
  ack_msg.correlation_data_len = sizeof(fx->nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  ack_msg.payload = ack_len ? ack_body : NULL;
  ack_msg.payload_len = ack_len;
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &ack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

/* From an opened session (fx->mock set): CONNACK, presence SUBACKs, birth-ack. */
static void open_to_birth_ack_after_open(fixture* fx, uint64_t desired, uint64_t reported)
{
  open_to_birth_after_open(fx);
  ack_birth(fx, desired, reported);
}

static void open_to_birth_ack_with_versions(fixture* fx, uint64_t desired, uint64_t reported)
{
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  open_to_birth_ack_after_open(fx, desired, reported);
}

/* Drive an MQTT v5 session to CONNECTED: birth-ack with @p desired and @p reported as the
 * authoritative twin versions, then feature SUBACKs. Unlike MQTTv3, CONNACK alone does not
 * announce CONNECTED. */
static void open_to_connected_with_versions(fixture* fx, uint64_t desired, uint64_t reported)
{
  open_to_birth_ack_with_versions(fx, desired, reported);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
}

static void open_to_connected(fixture* fx) { open_to_connected_with_versions(fx, 0, 0); }

/* Drop the session. The mock client dies with it. */
static void drop_session(fixture* fx)
{
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

/* Bring up a new session whose birth-ack carries @p desired and @p reported. */
static void reopen_with_versions_hooked(
    fixture* fx,
    uint8_t desired,
    uint8_t reported,
    void (*before_birth_ack)(fixture* fx))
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

  uint16_t ids[16];
  size_t id_count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = 0; i < n && id_count < (sizeof(ids) / sizeof(ids[0])); ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i);
    if (c->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE)
    {
      ids[id_count++] = c->packet_id;
    }
  }
  for (size_t i = 0; i < id_count; ++i)
  {
    az_iot_mqtt_event suback;
    memset(&suback, 0, sizeof(suback));
    suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
    suback.status = AZ_IOT_OK;
    suback.packet_id = ids[i];
    assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &suback));
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }

  const az_iot_mock_call* birth = find_birth(fx->mock);
  assert_non_null(birth);
  memcpy(fx->nonce, birth->correlation_data, sizeof(fx->nonce));

  uint8_t ack_body[4];
  size_t ack_len = 0;
  if (desired)
  {
    ack_body[ack_len++] = 0x50;
    ack_body[ack_len++] = desired;
  }
  if (reported)
  {
    ack_body[ack_len++] = 0x58;
    ack_body[ack_len++] = reported;
  }
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = fx->nonce;
  ack_msg.correlation_data_len = sizeof(fx->nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  ack_msg.payload = ack_len ? ack_body : NULL;
  ack_msg.payload_len = ack_len;
  if (before_birth_ack != NULL)
  {
    before_birth_ack(fx);
  }
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &ack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
}

static void reopen_with_versions(fixture* fx, uint8_t desired, uint8_t reported)
{
  reopen_with_versions_hooked(fx, desired, reported, NULL);
}

/* Drop the session and bring up a new one whose birth-ack carries @p desired and @p reported. */
static void reconnect_with_versions(fixture* fx, uint8_t desired, uint8_t reported)
{
  drop_session(fx);
  reopen_with_versions(fx, desired, reported);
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

/** @brief End the time limit of every twin request the tracker holds, without the clock. */
static void expire_held_twin_requests(fixture* fx)
{
  for (size_t i = 0; i < fx->twin._internal.tracked_message_count; ++i)
  {
    if (fx->twin._internal.requests[i].kind != 0)
    {
      az_iot_deadline__expire_now(
          &fx->twin._internal.tracker._internal.entries[i]._internal.deadline);
    }
  }
}

/* ------------------------------------------------------------------------- */
/* topic binding                                                             */
/* ------------------------------------------------------------------------- */

static void init_subscribes_no_per_feature_twin_filter(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* The inbound twin topic is a strict subset of ih/ut-device/dev/#, which the
   * presence handshake already holds, so mqttv5 registers nothing of its own.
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
  assert_string_equal(pub->user_type, "get:1");
  assert_string_equal(pub->content_type, "application/protobuf");
  assert_int_equal(pub->correlation_data_len, 16);

  /* TwinGet { 1: sections = BOTH }. */
  const uint8_t expect[] = { 0x08, 0x03 };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* The correlation id is a fresh UUID per attempt, not a counter: two GETs must
 * not collide, or one response would complete the wrong request. */
static void each_request_carries_a_distinct_correlation_id(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record first = { 0 };
  get_record second = { 0 };
  uint8_t corr_a[16];
  uint8_t corr_b[16];
  issue_get(fx, &first, corr_a);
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
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));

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
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));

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
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));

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
  inject_twin(fx, "get-response:1", wrong, body, sizeof(body));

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
  inject_twin(fx, "get-response:1", NULL, body, sizeof(body));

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
  inject_twin_on(fx, TWIN_DEV_TOPIC, "get-response:1", corr, 15u, NULL, 0);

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
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));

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
  inject_twin(fx, "reported-patch-response:1", corr, body, sizeof(body));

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
  inject_twin_on(fx, TWIN_DEV_TOPIC "/extra", "get-response:1", corr, 16u, body, sizeof(body));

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

/* ------------------------------------------------------------------------- */
/* reported patch                                                            */
/* ------------------------------------------------------------------------- */

/* The patch is wrapped in ReportedPatch{if_match, payload}, with if_match
 * seeded from the birth-ack so optimistic concurrency works on the first write
 * of a connection without the application tracking anything. */
static void patch_frames_if_match_from_the_birth_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 7, 9);

  patch_record rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_OK);

  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  assert_int_equal(pub->qos, AZ_IOT_MQTT_QOS_0);
  assert_string_equal(pub->user_type, "reported-patch:1");
  assert_string_equal(pub->content_type, "application/protobuf");
  assert_int_equal(pub->correlation_data_len, 16);

  /* ReportedPatch { 1: if_match = 9 (the reported version), 2: payload }. */
  const uint8_t expect[] = {
    0x08, 0x09, 0x12, 0x07, '{', '"', 'x', '"', ':', '1', '}',
  };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* With no authoritative version yet, if_match is 0 and proto3 omits it, so the
 * body is the payload field alone. */
static void patch_without_a_known_version_omits_if_match(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  patch_record rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_OK);

  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  const uint8_t expect[] = { 0x12, 0x07, '{', '"', 'x', '"', ':', '1', '}' };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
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
  inject_twin(fx, "reported-patch-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
  assert_true(rec.had_result);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_OK);
  assert_int_equal(rec.version, 10);
}

/* A rejected write is not a failed exchange: the status is OK and the verdict
 * carries the reason. It used to be indistinguishable from success. The client
 * adopts the version the service returned, so the retry is correct without the
 * application tracking versions itself. */
static void a_version_mismatch_reaches_the_caller_and_corrects_the_retry(void** state)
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

  /* ReportedPatchResponse { 1: result = VERSION_MISMATCH, 2: version = 12 } */
  const uint8_t body[] = { 0x08, 0x02, 0x10, 0x0C };
  inject_twin(fx, "reported-patch-response:1", corr, body, sizeof(body));

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
  assert_int_equal(rec.verdict, AZ_IOT_MQTTV5_TWIN_PATCH_VERSION_MISMATCH);
  assert_int_equal(rec.version, 12);

  /* The retry carries the corrected if_match. */
  patch_record retry = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, patch, sizeof(patch) - 1, on_patch, &retry),
      AZ_IOT_OK);
  const az_iot_mock_call* second = find_twin_request(fx->mock);
  assert_non_null(second);
  const uint8_t expect[] = {
    0x08, 0x0C, 0x12, 0x07, '{', '"', 'x', '"', ':', '1', '}',
  };
  assert_int_equal(second->payload_len, sizeof(expect));
  assert_memory_equal(second->payload, expect, sizeof(expect));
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
  open_to_connected(fx);

  patch_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, NULL, 0, on_patch, &rec), AZ_IOT_OK);

  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  const uint8_t expect[] = { 0x12, 0x00 };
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
  inject_twin(fx, "desired-patch:1", fx->nonce, body, n);
}

/* Most recent twin GET publish, or NULL. */
static const az_iot_mock_call* last_get(fixture* fx)
{
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = n; i > 0; --i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i - 1);
    if (c->kind == AZ_IOT_MOCK_CALL_PUBLISH && strcmp(c->topic, TWIN_SRV_TOPIC) == 0
        && strcmp(c->user_type, "get:1") == 0)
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
        && strcmp(c->user_type, "get:1") == 0)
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
  inject_twin(fx, "get-response:1", corr, body, n);
}

static void set_desired(fixture* fx, desired_record* rec)
{
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, on_desired, rec), AZ_IOT_OK);
}

static void in_order_patches_are_delivered_as_patches(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);
  assert_string_equal(rec.payload, "{\"a\":1}");

  inject_desired(fx, 2, "{\"b\":2}");
  assert_int_equal(rec.count, 2);
  assert_int_equal(rec.version, 2);
  assert_int_equal(count_gets(fx), 0);
}

/* A missing version cannot be merged over; the client fetches the document. */
static void a_gap_fetches_a_desired_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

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
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 3, "{\"c\":3}");
  inject_desired(fx, 5, "{\"e\":5}");
  inject_desired(fx, 6, "{\"f\":6}");
  assert_int_equal(count_gets(fx), 1);
  assert_false(rec.fired);
}

/* If the service moved on while the snapshot was in flight, fetch again. */
static void a_snapshot_older_than_the_service_fetches_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 3, "{\"c\":3}"); /* gap: GET issued */
  inject_desired(fx, 4, "{\"d\":4}"); /* dropped while in flight */
  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.version, 3);

  assert_int_equal(count_gets(fx), 2);
  const uint8_t expect[] = { 0x08, 0x01, 0x10, 0x03 }; /* if_not_match = 3 */
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));

  answer_last_get(fx, 4, "{\"s\":4}");
  assert_int_equal(rec.version, 4);
  assert_int_equal(count_gets(fx), 2);
}

/* An if-not-match hit (version, no payload) means the handler is current. */
static void an_if_not_match_hit_delivers_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 2, NULL); /* probe ahead: GET */
  answer_last_get(fx, 1, NULL);
  assert_int_equal(rec.count, 1);
}

static void stale_and_duplicate_patches_are_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 2, "{\"b\":2}");
  inject_desired(fx, 2, "{\"b\":9}");
  inject_desired(fx, 1, "{\"a\":9}");
  assert_int_equal(rec.count, 2);
  assert_int_equal(count_gets(fx), 0);
}

static void a_probe_at_the_delivered_version_costs_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 1, NULL);
  assert_int_equal(rec.count, 1);
  assert_int_equal(count_gets(fx), 0);
}

static void a_probe_ahead_fetches_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 5, NULL);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 1);
}

/* An empty payload is still a patch; only an absent one is a probe. */
static void an_empty_desired_payload_is_still_a_patch(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  const uint8_t body[] = { 0x08, 0x01, 0x12, 0x00 };
  inject_twin(fx, "desired-patch:1", fx->nonce, body, sizeof(body));
  assert_true(rec.fired);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
}

static void a_desired_patch_from_another_connection_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  uint8_t stale[16];
  memset(stale, 0x5A, sizeof(stale));
  const uint8_t body[] = { 0x08, 0x01, 0x12, 0x02, '{', '}' };
  inject_twin(fx, "desired-patch:1", stale, body, sizeof(body));
  assert_false(rec.fired);
}

/* Behind at birth-ack: fetch on connect. */
static void connecting_behind_fetches_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  open_to_connected_with_versions(fx, 5, 0);
  const az_iot_mock_call* get = last_get(fx);
  assert_non_null(get);
  const uint8_t expect[] = { 0x08, 0x01 }; /* DESIRED, no filter */
  assert_int_equal(get->payload_len, sizeof(expect));
  assert_memory_equal(get->payload, expect, sizeof(expect));

  answer_last_get(fx, 5, "{\"s\":5}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 5);
}

/* push_desired: the service pushes on connect, so no GET is issued. */
static void with_push_desired_connecting_does_not_fetch(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  open_to_connected_with_versions(fx, 5, 0);
  assert_int_equal(count_gets(fx), 0);

  /* TwinPush { 1: Section{ version=5, payload } } */
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 5);
}

static void open_to_birth(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  open_to_birth_after_open(fx);
}

/* The service may push before the birth-ack; the push is delivered once and not refetched. */
static void with_push_desired_a_push_before_the_birth_ack_is_delivered(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);

  /* TwinPush { 1: Section{ version=5, payload } } */
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_int_equal(rec.count, 1);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 5);

  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(rec.count, 1);
  assert_int_equal(count_gets(fx), 0);
}

/* After close() during the birth, a push for that connection is dropped. */
static void a_push_after_close_during_the_birth_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  az_iot_connection_client_close(&fx->conn);

  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_false(rec.fired);
}

/* Before the birth-ack, a push for another connection is still dropped. */
static void a_push_before_the_birth_ack_from_another_connection_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);

  uint8_t other[16];
  memcpy(other, fx->nonce, sizeof(other));
  other[0] ^= 0xFF;
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", other, body, sizeof(body));
  assert_false(rec.fired);
}

/* A desired-patch before the birth-ack is delivered in order; the birth-ack adds no fetch. */
static void a_desired_patch_before_the_birth_ack_is_delivered(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);

  /* DesiredPatch { 1: version=1, 2: payload } */
  const uint8_t body[] = { 0x08, 0x01, 0x12, 0x07, '{', '"', 'p', '"', ':', '1', '}' };
  inject_twin(fx, "desired-patch:1", fx->nonce, body, sizeof(body));
  assert_int_equal(rec.count, 1);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);

  ack_birth(fx, 1, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(rec.count, 1);
  assert_int_equal(count_gets(fx), 0);
}

/* A push and a patch before the birth-ack advance past its version: the twin was not replaced, so
 * no fetch follows and the next patch is delivered. */
static void a_push_and_patch_before_a_lower_birth_ack_are_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);

  /* TwinPush { 1: Section{ version=5, payload } } */
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  inject_desired(fx, 6, "{\"p\":6}");
  assert_int_equal(rec.count, 2);
  assert_int_equal(rec.version, 6);

  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(count_gets(fx), 0);

  inject_desired(fx, 7, "{\"p\":7}");
  assert_int_equal(rec.count, 3);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 7);
  assert_int_equal(count_gets(fx), 0);
}

/* A version delivered before the birth-ack of a connection since dropped does not exempt the next
 * connection's lower birth-ack: the twin was replaced. */
static void a_delivery_on_a_dropped_birth_does_not_exempt_the_next_birth_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);

  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_int_equal(rec.version, 5);

  drop_session(fx);
  reopen_with_versions(fx, 2, 0);
  assert_int_equal(count_gets(fx), 1);

  inject_desired(fx, 6, "{\"p\":6}"); /* not a PATCH on the old lineage */
  assert_int_equal(rec.count, 1);
}

/* Before the birth-ack after a reconnect: a replacement push at 4 and patch 5 are not delivered
 * over version 5, patch 6 is. */
static void deliver_replacement_push_and_patches(fixture* fx)
{
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x04, 0x12, 0x07, '{', '"', 'r', '"', ':', '4', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  inject_desired(fx, 5, "{\"r\":5}");
  inject_desired(fx, 6, "{\"r\":6}");
}

/* Patches before the birth-ack that only continue the version the handler held before the
 * reconnect do not hide a replacement: a birth-ack below that version still fetches a snapshot. */
static void patches_before_a_birth_ack_below_the_held_version_still_fetch(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(rec.version, 5);

  drop_session(fx);
  reopen_with_versions_hooked(fx, 4, 0, deliver_replacement_push_and_patches);
  assert_int_equal(rec.version, 6);
  assert_int_equal(count_gets(fx), 1);

  answer_last_get(fx, 6, "{\"r\":6}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 6);
}

/* Before the birth-ack after a reconnect: a replacement push at 2. */
static void deliver_replacement_push_at_2(fixture* fx)
{
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x02, 0x12, 0x07, '{', '"', 'r', '"', ':', '2', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
}

/* A service version seen on an earlier connection is not kept over a push and birth-ack of this
 * one: the resent snapshot GET's answer settles it, with no GET after it. */
static void a_service_version_from_an_earlier_birth_is_not_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x01, 0x12, 0x07, '{', '"', 's', '"', ':', '1', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  ack_birth(fx, 1, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  inject_desired(fx, 100, NULL); /* probe: GET, left unanswered */
  assert_int_equal(count_gets(fx), 1);

  drop_session(fx);
  reopen_with_versions_hooked(fx, 2, 0, deliver_replacement_push_at_2);
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 2);
  assert_int_equal(count_gets(fx), 1); /* the snapshot GET, sent again */

  answer_last_get(fx, 2, "{\"r\":2}");
  assert_int_equal(count_gets(fx), 1);
}

/* Before birth-ack 1: a push of the replaced twin at 1, then the answer to a GET of the dropped
 * connection at 11. */
static uint8_t earlier_get_correlation[16];
static void push_replacement_then_answer_earlier_get(fixture* fx)
{
  const uint8_t push[] = { 0x0A, 0x0B, 0x08, 0x01, 0x12, 0x07, '{', '"', 'n', '"', ':', '1', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, push, sizeof(push));
  const uint8_t answer[] = { 0x08, 0x0B, 0x1A, 0x08, '{', '"', 's', '"', ':', '1', '1', '}' };
  inject_twin(fx, "get-response:1", earlier_get_correlation, answer, sizeof(answer));
}

/* A GET answer before the birth-ack may predate the birth: unlike a pushed snapshot, it does not
 * hide a lower birth-ack, and its version is not kept, so the replaced twin is fetched once. */
static void a_get_answer_before_a_lower_birth_ack_does_not_hide_the_replacement(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  inject_desired(fx, 11, NULL); /* probe: GET, left unanswered */
  assert_int_equal(count_gets(fx), 1);
  memcpy(earlier_get_correlation, last_get(fx)->correlation_data, sizeof(earlier_get_correlation));

  drop_session(fx);
  reopen_with_versions_hooked(fx, 1, 0, push_replacement_then_answer_earlier_get);
  assert_int_equal(rec.version, 11);
  assert_int_equal(count_gets(fx), 1);

  answer_last_get(fx, 1, "{\"n\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 1);
  assert_int_equal(count_gets(fx), 1);
}

/* Before birth-ack 6: a push at 6 of this birth, then the answer to a GET of the dropped connection
 * at 11. */
static void push_then_answer_earlier_get(fixture* fx)
{
  const uint8_t push[] = { 0x0A, 0x0B, 0x08, 0x06, 0x12, 0x07, '{', '"', 'n', '"', ':', '6', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, push, sizeof(push));
  const uint8_t answer[] = { 0x08, 0x0B, 0x1A, 0x08, '{', '"', 's', '"', ':', '1', '1', '}' };
  inject_twin(fx, "get-response:1", earlier_get_correlation, answer, sizeof(answer));
}

/* A GET answer of an earlier connection delivered after this birth's push is held from before the
 * birth: a lower birth-ack fetches the current twin, and the patches after it are delivered. */
static void a_get_answer_after_a_push_before_a_lower_birth_ack_is_replaced(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  inject_desired(fx, 11, NULL); /* probe: GET, left unanswered */
  memcpy(earlier_get_correlation, last_get(fx)->correlation_data, sizeof(earlier_get_correlation));

  drop_session(fx);
  reopen_with_versions_hooked(fx, 6, 0, push_then_answer_earlier_get);
  assert_int_equal(rec.version, 11);
  assert_int_equal(count_gets(fx), 1);

  answer_last_get(fx, 6, "{\"n\":6}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 6);
  inject_desired(fx, 7, "{\"p\":7}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 7);
  assert_int_equal(count_gets(fx), 1);
}

/* Before birth-ack 6: a push at 6 of this birth, then the answer at 11 to an application GET of the
 * dropped connection. */
static get_record earlier_application_get;
static void push_then_answer_earlier_application_get(fixture* fx)
{
  const uint8_t push[] = { 0x0A, 0x0B, 0x08, 0x06, 0x12, 0x07, '{', '"', 'n', '"', ':', '6', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, push, sizeof(push));
  const uint8_t answer[] = { 0x08, 0x0B, 0x1A, 0x08, '{', '"', 's', '"', ':', '1', '1', '}' };
  inject_twin(fx, "get-response:1", earlier_get_correlation, answer, sizeof(answer));
  assert_true(earlier_application_get.fired);
}

/* An application GET answered before the birth-ack is from an earlier connection: its version is
 * not kept, so the push of this birth is not followed by a GET. */
static void an_application_get_answer_before_the_birth_ack_is_not_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  memset(&earlier_application_get, 0, sizeof(earlier_application_get));
  issue_get(fx, &earlier_application_get, earlier_get_correlation);

  drop_session(fx);
  reopen_with_versions_hooked(fx, 6, 0, push_then_answer_earlier_application_get);
  assert_int_equal(rec.version, 6);
  assert_int_equal(count_gets(fx), 0);
}

/* A probe before the birth-ack ahead of what a push and patch delivered is kept: the snapshot is
 * fetched at CONNECTED. */
static void a_probe_before_the_birth_ack_still_fetches(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);

  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  inject_desired(fx, 6, "{\"p\":6}");
  inject_desired(fx, 8, NULL);
  assert_int_equal(rec.version, 6);

  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(count_gets(fx), 1);

  answer_last_get(fx, 8, "{\"s\":8}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 8);
}

/* A handler set before the birth-ack keeps the version a patch showed without one: the snapshot is
 * fetched at CONNECTED. */
static void a_handler_set_before_the_birth_ack_fetches_what_a_patch_showed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_birth(fx);
  inject_desired(fx, 1, "{\"p\":1}");

  desired_record rec = { 0 };
  set_desired(fx, &rec);
  ack_birth(fx, 0, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(count_gets(fx), 1);

  answer_last_get(fx, 1, "{\"p\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 1);
}

/* Before the birth-ack after a reconnect: the patch after the announced version 5. */
static void deliver_patch_6(fixture* fx) { inject_desired(fx, 6, "{\"p\":6}"); }

/* After a reconnect announcing version 5, a patch 6 before birth-ack 5 is kept: no fetch, and the
 * next patch is delivered. */
static void a_patch_before_the_birth_ack_of_an_announced_version_is_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);

  drop_session(fx);
  reopen_with_versions_hooked(fx, 5, 0, deliver_patch_6);
  assert_int_equal(rec.version, 6);
  assert_int_equal(count_gets(fx), 0);

  inject_desired(fx, 7, "{\"p\":7}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 7);
  assert_int_equal(count_gets(fx), 0);
}

/* Before the birth-ack after a reconnect: a reattached client, then a twin-push of @p body. */
static desired_record reattached_record;
static void reattach_then_push(fixture* fx, const uint8_t* body, size_t body_len)
{
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  memset(&reattached_record, 0, sizeof(reattached_record));
  set_desired(fx, &reattached_record);
  inject_twin(fx, "twin-push:1", fx->nonce, body, body_len);
}

static void reattach_then_push_reported_only(fixture* fx)
{
  const uint8_t body[] = { 0x12, 0x0B, 0x08, 0x01, 0x12, 0x07, '{', '"', 'r', '"', ':', '1', '}' };
  reattach_then_push(fx, body, sizeof(body));
}

static void reattach_then_push_empty_desired(fixture* fx)
{
  const uint8_t body[] = { 0x0A, 0x00 }; /* desired, version 0 */
  reattach_then_push(fx, body, sizeof(body));
}

/* Hold desired version 5, then reconnect announcing it with @p before_birth_ack run before
 * birth-ack 5: the reattached client fetches version 5. */
static void assert_reattached_client_fetches_the_announced_version(
    fixture* fx,
    void (*before_birth_ack)(fixture* fx))
{
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_birth(fx);
  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  ack_birth(fx, 5, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);

  drop_session(fx);
  reopen_with_versions_hooked(fx, 5, 0, before_birth_ack);
  assert_int_equal(count_gets(fx), 1);

  answer_last_get(fx, 5, "{\"s\":5}");
  assert_int_equal(reattached_record.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(reattached_record.version, 5);
}

/* A reported-only push before the birth-ack shows no desired version: a client reattached during a
 * reconnect announcing version 5 still fetches it. */
static void a_reported_only_push_before_the_birth_ack_still_fetches(void** state)
{
  assert_reattached_client_fetches_the_announced_version(
      (fixture*)*state, reattach_then_push_reported_only);
}

/* An empty desired section before the birth-ack delivers nothing: a client reattached during a
 * reconnect announcing version 5 still fetches it. */
static void an_empty_desired_push_before_the_birth_ack_still_fetches(void** state)
{
  assert_reattached_client_fetches_the_announced_version(
      (fixture*)*state, reattach_then_push_empty_desired);
}

/* Before the birth is published, even this connection's nonce is not accepted. */
static void a_push_before_the_birth_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &connack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_null(find_birth(fx->mock));

  /* The nonce rides the CONNECT username: correlationId=<32 hex>&... */
  const az_iot_mock_call* connect = az_iot_mock_mqtt_client_call_at(fx->mock, 0);
  assert_int_equal(connect->kind, AZ_IOT_MOCK_CALL_CONNECT);
  static const char hexd[] = "0123456789abcdef";
  uint8_t nonce[16];
  for (size_t i = 0; i < sizeof(nonce); ++i)
  {
    const char* hex = connect->username + 14 + i * 2;
    const char* hi = strchr(hexd, hex[0]);
    const char* lo = strchr(hexd, hex[1]);
    assert_true(hex[0] != '\0' && hi != NULL && hex[1] != '\0' && lo != NULL);
    nonce[i] = (uint8_t)(((hi - hexd) << 4) | (lo - hexd));
  }

  const uint8_t body[] = { 0x0A, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 's', '"', ':', '5', '}' };
  inject_twin(fx, "twin-push:1", nonce, body, sizeof(body));
  assert_false(rec.fired);
}

static void connecting_current_does_not_fetch(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected(fx);
  assert_int_equal(count_gets(fx), 0);
}

/* Without push_desired the service sends no patches, so an application GET is how
 * a change made while connected is found: one showing desired ahead fetches a
 * snapshot for the handler. */
static void a_get_ahead_fetches_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record drec = { 0 };
  set_desired(fx, &drec);
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  /* TwinGetResponse { 1: desired_version=3, 2: reported_version=1 } */
  const uint8_t body[] = { 0x08, 0x03, 0x10, 0x01 };
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
  assert_false(drec.fired);
  assert_int_equal(count_gets(fx), 2);

  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(drec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(drec.version, 3);
  assert_string_equal(drec.payload, "{\"s\":3}");
}

/* A handler set while connected starts from a snapshot. */
static void setting_a_handler_while_connected_fetches_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 5, 0);
  assert_int_equal(count_gets(fx), 0);

  desired_record rec = { 0 };
  set_desired(fx, &rec);
  assert_int_equal(count_gets(fx), 1);
  answer_last_get(fx, 5, "{\"s\":5}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
}

/* Nothing received while paused counts as delivered. */
static void a_resumed_handler_does_not_merge_over_what_it_missed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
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
  open_to_connected(fx);

  desired_record first = { 0 };
  desired_record second = { 0 };
  set_desired(fx, &first);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_desired_handler(&fx->twin, on_desired_other, &second),
      AZ_IOT_OK);

  inject_desired(fx, 1, "{}");
  assert_false(first.fired);
  assert_true(second.fired);
}

/* The next-version check must not wrap at UINT64_MAX. */
static void a_patch_after_the_maximum_version_is_not_in_order(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 3, "{}"); /* gap: snapshot GET */
  const az_iot_mock_call* get = last_get(fx);
  uint8_t corr[16];
  memcpy(corr, get->correlation_data, sizeof(corr));
  /* TwinGetResponse { 1: UINT64_MAX, 3: "{}" } */
  const uint8_t max_body[] = { 0x08, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                               0xFF, 0xFF, 0x01, 0x1A, 0x02, 0x7B, 0x7D };
  inject_twin(fx, "get-response:1", corr, max_body, sizeof(max_body));
  assert_true(rec.version == UINT64_MAX);
  int delivered = rec.count;

  const uint8_t zero_patch[] = { 0x12, 0x02, 0x7B, 0x7D }; /* version 0 (omitted) */
  inject_twin(fx, "desired-patch:1", fx->nonce, zero_patch, sizeof(zero_patch));
  assert_int_equal(rec.count, delivered);
}

/* A client initialized on a live session still adopts its birth-ack versions. */
static void init_on_a_live_connection_adopts_the_birth_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  open_to_connected_with_versions(fx, 5, 9);

  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);

  desired_record rec = { 0 };
  set_desired(fx, &rec);
  assert_int_equal(count_gets(fx), 1); /* behind at 5 */

  patch_record prec = { 0 };
  static const uint8_t patch[] = "{}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, patch, sizeof(patch) - 1, on_patch, &prec),
      AZ_IOT_OK);
  const uint8_t expect[] = { 0x08, 0x09, 0x12, 0x02, 0x7B, 0x7D }; /* if_match = 9 */
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* A birth-ack below the delivered version means the twin was replaced; the
 * handler must get a snapshot before any patch. */
static void a_lower_birth_ack_version_requires_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  inject_desired(fx, 3, "{}"); /* gap: GET */
  answer_last_get(fx, 7, "{\"s\":7}");
  assert_int_equal(rec.version, 7);

  reconnect_with_versions(fx, 2, 0);
  const uint8_t expect[] = { 0x08, 0x01 }; /* DESIRED, no filter */
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));

  inject_desired(fx, 3, "{\"p\":3}"); /* not a PATCH on the old lineage */
  assert_int_equal(rec.version, 7);

  answer_last_get(fx, 2, "{\"s\":2}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 2);

  inject_desired(fx, 3, "{\"p\":3}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 3);
}

/* A pushed reported section without a payload still reports its version. */
static void a_version_only_reported_push_reaches_the_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  reported_record rep = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_reported_handler(&fx->twin, on_reported, &rep), AZ_IOT_OK);

  const uint8_t body[] = { 0x12, 0x02, 0x08, 0x15 }; /* TwinPush { 2: Section{21} } */
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_true(rep.fired);
  assert_int_equal(rep.section.version, 21);
  assert_false(rep.section.has_payload);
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

/* A replaced twin with no push yet is fetched in push mode: the service may not
 * push when the device's delivered version was higher. */
static void with_push_desired_a_replaced_twin_is_still_fetched(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected_with_versions(fx, 7, 0);
  const uint8_t push[] = { 0x0A, 0x06, 0x08, 0x07, 0x12, 0x02, 0x7B, 0x7D };
  inject_twin(fx, "twin-push:1", fx->nonce, push, sizeof(push));
  assert_int_equal(rec.version, 7);
  assert_int_equal(count_gets(fx), 0);

  reconnect_with_versions(fx, 2, 0);
  assert_int_equal(count_gets(fx), 1);
  answer_last_get(fx, 2, "{}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 2);
}

/* A pushed snapshot of the new lineage satisfies a replaced twin: no GET. */
static void with_push_desired_a_replaced_twin_is_settled_by_a_push(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          "ih/ut-device/dev/other",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  open_to_connected_with_versions(fx, 7, 0);
  const uint8_t push7[] = { 0x0A, 0x06, 0x08, 0x07, 0x12, 0x02, 0x7B, 0x7D };
  inject_twin(fx, "twin-push:1", fx->nonce, push7, sizeof(push7));
  assert_int_equal(rec.version, 7);

  /* New session at 2; the push arrives before CONNECTED. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  open_to_birth_ack_after_open(fx, 2, 0);
  assert_false(az_iot_connection_client__is_connected(&fx->conn));
  const uint8_t push2[] = { 0x0A, 0x06, 0x08, 0x02, 0x12, 0x02, 0x7B, 0x7D };
  inject_twin(fx, "twin-push:1", fx->nonce, push2, sizeof(push2));
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 2);

  size_t before = count_gets(fx);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
  assert_int_equal(count_gets(fx), before);
}

/* A push that lands before hub CONNECTED (held back here by another feature's
 * subscription) is applied on top of the birth-ack, not overwritten by it. */
static void a_push_before_connected_is_not_overwritten_by_the_birth_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          "ih/ut-device/dev/other",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  open_to_birth_ack_with_versions(fx, 3, 9);
  assert_false(az_iot_connection_client__is_connected(&fx->conn));

  /* TwinPush { 1: Section{5, "{}"}, 2: Section{21} } */
  const uint8_t push[] = { 0x0A, 0x06, 0x08, 0x05, 0x12, 0x02, 0x7B, 0x7D, 0x12, 0x02, 0x08, 0x15 };
  inject_twin(fx, "twin-push:1", fx->nonce, push, sizeof(push));
  assert_int_equal(rec.version, 5);

  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
  assert_int_equal(count_gets(fx), 0); /* current at 5: nothing to fetch */

  patch_record prec = { 0 };
  static const uint8_t patch[] = "{}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, patch, sizeof(patch) - 1, on_patch, &prec),
      AZ_IOT_OK);
  const uint8_t expect[] = { 0x08, 0x15, 0x12, 0x02, 0x7B, 0x7D }; /* if_match = 21, not 9 */
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* Patch reported and return the if_match it carried (0 when omitted). */
static uint8_t patch_and_read_if_match(fixture* fx)
{
  /* No callback: the request outlives this frame. */
  static const uint8_t patch[] = "{}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, NULL, NULL),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  return (pub->payload[0] == 0x08) ? pub->payload[1] : 0;
}

/* Reported version 0 is authoritative (proto3 omits it on the wire). */
static void a_reported_version_reset_to_zero_is_adopted(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);
  assert_int_equal(patch_and_read_if_match(fx), 9);

  /* GET response without reported_version: the service is at 0. */
  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  inject_twin(fx, "get-response:1", corr, NULL, 0);
  assert_int_equal(patch_and_read_if_match(fx), 0);

  /* Push with a present, version-0 reported section. */
  const uint8_t push9[] = { 0x12, 0x02, 0x08, 0x09 };
  inject_twin(fx, "twin-push:1", fx->nonce, push9, sizeof(push9));
  assert_int_equal(patch_and_read_if_match(fx), 9);
  const uint8_t push0[] = { 0x12, 0x00 };
  inject_twin(fx, "twin-push:1", fx->nonce, push0, sizeof(push0));
  assert_int_equal(patch_and_read_if_match(fx), 0);

  /* Patch response carrying version 0. */
  inject_twin(fx, "twin-push:1", fx->nonce, push9, sizeof(push9));
  assert_int_equal(patch_and_read_if_match(fx), 9);
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  uint8_t pcorr[16];
  memcpy(pcorr, pub->correlation_data, sizeof(pcorr));
  const uint8_t resp[] = { 0x08, 0x01 }; /* OK, version 0 */
  inject_twin(fx, "reported-patch-response:1", pcorr, resp, sizeof(resp));
  assert_int_equal(patch_and_read_if_match(fx), 0);
}

/* push_desired suppresses only the birth-ack fetch: a gap seen before CONNECTED
 * is fetched once CONNECTED. */
static void with_push_desired_a_gap_before_connected_is_fetched(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn,
          "ih/ut-device/dev/other",
          AZ_IOT_MQTT_QOS_1,
          fx,
          AZ_IOT_SUBSCRIPTION_FAILS_SESSION,
          NULL),
      AZ_IOT_OK);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  open_to_birth_ack_with_versions(fx, 0, 0);
  assert_false(az_iot_connection_client__is_connected(&fx->conn));
  inject_desired(fx, 3, "{}"); /* gap while not yet CONNECTED */
  assert_int_equal(count_gets(fx), 0);

  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_true(az_iot_connection_client__is_connected(&fx->conn));
  assert_int_equal(count_gets(fx), 1);
}

/* A refused GET publish keeps the request: the connection's next do_work() sends it again. A
 * refused reported patch is refused to the caller with AZ_IOT_ERR_BUSY and holds no slot. */
static void a_refused_get_is_sent_again_and_a_refused_patch_is_busy(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &rec), AZ_IOT_OK);
  size_t const before = count_gets(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), before + 1);
  answer_last_get(fx, 1, NULL);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);

  static const uint8_t patch[] = "{}";
  patch_record refused = { 0 };
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS + 1; ++i)
  {
    az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
    assert_int_equal(
        az_iot_mqttv5_twin_client_patch_reported(
            &fx->twin, patch, sizeof(patch) - 1, on_patch, &refused),
        AZ_IOT_ERR_BUSY);
  }
  assert_false(refused.fired);
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, patch, sizeof(patch) - 1, on_patch, &refused),
      AZ_IOT_OK);
}

/* A refused snapshot publish stays in flight and is sent again, so it is still answered. */
static void a_refused_snapshot_publish_is_sent_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  az_iot_mock_mqtt_client_set_next_result(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH, AZ_IOT_ERR_BUSY);
  inject_desired(fx, 3, "{}");
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  size_t const sent = count_gets(fx);
  assert_int_equal(sent, 2u); /* the refused attempt, then its retry */
  inject_desired(fx, 4, "{}");
  assert_int_equal(count_gets(fx), sent); /* still the one in flight */
  answer_last_get(fx, 4, "{\"s\":4}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 4);
}

/* An in-order patch while still behind (the fetch was lost) fetches again. */
static void an_in_order_patch_while_behind_fetches_again(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 1, "{\"a\":1}");
  inject_desired(fx, 4, "{}"); /* gap: GET */
  expire_held_twin_requests(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK); /* GET lost */
  size_t before = count_gets(fx);

  inject_desired(fx, 2, "{\"b\":2}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 2);
  assert_int_equal(count_gets(fx), before + 1);
}

/* At desired version 0 the document is empty: a live handler has nothing to fetch. */
static void a_handler_set_at_version_zero_fetches_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  assert_int_equal(count_gets(fx), 0);

  inject_desired(fx, 1, "{\"a\":1}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH);
  assert_int_equal(rec.version, 1);
}

/* A replacement handler holds nothing, even when the old one was current. */
static void a_replacement_handler_starts_from_a_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record first = { 0 };
  set_desired(fx, &first);
  inject_desired(fx, 1, "{\"a\":1}");
  assert_int_equal(count_gets(fx), 0);

  desired_record second = { 0 };
  set_desired(fx, &second);
  assert_int_equal(count_gets(fx), 1);
  const uint8_t expect[] = { 0x08, 0x01 }; /* no if_not_match: it has nothing */
  assert_memory_equal(last_get(fx)->payload, expect, sizeof(expect));
  answer_last_get(fx, 1, "{\"s\":1}");
  assert_int_equal(second.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(first.count, 1);
}

/* An application GET is a read: its desired payload is not a handler delivery. */
static void an_app_get_does_not_deliver_to_the_desired_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record des = { 0 };
  set_desired(fx, &des);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);
  const uint8_t body[] = { 0x08, 0x00, 0x1A, 0x02, '{', '}' };
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));
  assert_true(rec.fired);
  assert_false(des.fired);
}

/* The snapshot GET does not use the application's pending slots. */
static void the_snapshot_does_not_take_an_app_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record des = { 0 };
  set_desired(fx, &des);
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
/* twin-push                                                                 */
/* ------------------------------------------------------------------------- */

/* Desired goes to the desired handler as a snapshot; reported to its own handler. */
static void a_twin_push_routes_each_section_to_its_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record des = { 0 };
  reported_record rep = { 0 };
  set_desired(fx, &des);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_reported_handler(&fx->twin, on_reported, &rep), AZ_IOT_OK);

  /* TwinPush { 1: Section{3, "{\"d\":1}"}, 2: Section{5, "{\"r\":2}"} } */
  const uint8_t body[] = {
    0x0A, 0x0B, 0x08, 0x03, 0x12, 0x07, '{', '"', 'd', '"', ':', '1', '}',
    0x12, 0x0B, 0x08, 0x05, 0x12, 0x07, '{', '"', 'r', '"', ':', '2', '}',
  };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));

  assert_int_equal(des.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(des.version, 3);
  assert_string_equal(des.payload, "{\"d\":1}");
  assert_true(rep.fired);
  assert_int_equal(rep.section.version, 5);
  assert_string_equal(rep.section.payload, "{\"r\":2}");
}

/* A push that lands while a snapshot GET is in flight is not delivered twice. */
static void a_push_and_a_snapshot_deliver_once(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record des = { 0 };
  set_desired(fx, &des);
  inject_desired(fx, 3, "{}"); /* GET in flight */

  const uint8_t push[] = { 0x0A, 0x06, 0x08, 0x03, 0x12, 0x02, '{', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, push, sizeof(push));
  answer_last_get(fx, 3, "{}");
  assert_int_equal(des.snapshots, 1);
}

static void a_twin_push_from_another_connection_is_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record des = { 0 };
  set_desired(fx, &des);

  uint8_t stale[16];
  memset(stale, 0x5A, sizeof(stale));
  const uint8_t body[] = { 0x0A, 0x06, 0x08, 0x03, 0x12, 0x02, '{', '}' };
  inject_twin(fx, "twin-push:1", stale, body, sizeof(body));
  assert_false(des.fired);
}

/* A push is authoritative, so it advances the default if_match. */
static void a_twin_push_advances_the_reported_version(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);

  /* TwinPush { 2: Section{1: version=21} } */
  const uint8_t body[] = { 0x12, 0x02, 0x08, 0x15 };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));

  patch_record rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_OK);

  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  const uint8_t expect[] = { 0x08, 0x15, 0x12, 0x07, '{', '"', 'x', '"', ':', '1', '}' };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

static void set_reported_handler_rejects_a_null_client(void** state)
{
  (void)state;
  reported_record rec = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_reported_handler(NULL, on_reported, &rec),
      AZ_IOT_ERR_INVALID_ARG);
}

/* ------------------------------------------------------------------------- */
/* explicit if_match, options, timeouts                                      */
/* ------------------------------------------------------------------------- */

static void patch_reported_if_match_sends_the_given_version(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 9);

  patch_record rec = { 0 };
  static const uint8_t patch[] = "{}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported_if_match(
          &fx->twin, 42, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  const uint8_t expect[] = { 0x08, 0x2A, 0x12, 0x02, '{', '}' };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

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
  opts.sections = (az_iot_mqttv5_twin_sections)0;
  assert_int_equal(
      az_iot_mqttv5_twin_client_get_with_options(&fx->twin, &opts, on_get, &rec),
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

/* An unanswered request completes once, with AZ_IOT_ERR_TIMEOUT; nothing is re-sent. Its time
 * limit is the configured request timeout, counted from the call. */
static void an_unanswered_get_times_out_without_a_retry(void** state)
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
      fx->twin._internal.tracker._internal.entries[0]._internal.deadline._internal.at_ms,
      called_after_ms + request_timeout_ms,
      returned_before_ms + request_timeout_ms);
  expire_held_twin_requests(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(count_gets(fx), 1);

  /* A late answer changes nothing. */
  rec.fired = false;
  const uint8_t body[] = { 0x08, 0x01 };
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));
  assert_false(rec.fired);
}

static void an_unanswered_patch_times_out_and_frees_its_slot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  patch_record recs[AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS];
  memset(recs, 0, sizeof(recs));
  static const uint8_t patch[] = "{}";
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_int_equal(
        az_iot_mqttv5_twin_client_patch_reported(
            &fx->twin, patch, sizeof(patch) - 1, on_patch, &recs[i]),
        AZ_IOT_OK);
  }
  expire_held_twin_requests(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_int_equal(recs[i].status, AZ_IOT_ERR_TIMEOUT);
    assert_false(recs[i].had_result);
  }

  patch_record again = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, patch, sizeof(patch) - 1, on_patch, &again),
      AZ_IOT_OK);
}

/* An expired snapshot is not re-sent on a timer; the next desired event re-requests. */
static void an_unanswered_snapshot_is_re_requested_by_the_next_gap(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);

  inject_desired(fx, 3, "{}");
  assert_int_equal(count_gets(fx), 1);
  expire_held_twin_requests(fx);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);

  inject_desired(fx, 4, "{}");
  assert_int_equal(count_gets(fx), 2);
}

static void set_request_timeout_and_do_work_reject_a_null_client(void** state)
{
  (void)state;
  assert_int_equal(az_iot_mqttv5_twin_client_set_request_timeout(NULL, 1), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(NULL), AZ_IOT_ERR_INVALID_ARG);
}

/* A session end leaves the snapshot in flight: it is sent again, under its id, on the next
 * session, and its answer is delivered. */
static void a_session_end_resends_the_snapshot_on_the_next_session(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  inject_desired(fx, 3, "{}");
  uint8_t first_corr[16];
  memcpy(first_corr, last_get(fx)->correlation_data, sizeof(first_corr));

  reconnect_with_versions(fx, 3, 0);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);
  assert_memory_equal(last_get(fx)->correlation_data, first_corr, sizeof(first_corr));
  assert_false(rec.fired);

  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
}

/* A hub session ended for a provisioning session (a software update check) is
 * an ordinary session end: the snapshot stays in flight and is sent again, under
 * its id, by the hub session that reconnects afterwards. */
static void a_session_ended_for_a_provisioning_session_resends_the_snapshot_after_reconnect(
    void** state)
{
  fixture* fx = (fixture*)*state;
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
  open_to_birth_ack_after_open(fx, 3, 0);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_non_null(find_subscribe(fx->mock, "ih/ut-device/dev/#"));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), 1);
  assert_memory_equal(last_get(fx)->correlation_data, first_corr, sizeof(first_corr));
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
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  inject_desired(fx, 3, "{}");
  uint8_t first_corr[16];
  memcpy(first_corr, last_get(fx)->correlation_data, sizeof(first_corr));

  drop_session(fx);
  reopen_with_versions_hooked(fx, 3, 0, expire_held_twin_requests);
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
  inject_twin(fx, "reported-patch-response:1", patch_corr, patch_body, sizeof(patch_body));
  assert_true(patch_rec.fired);
  assert_false(get_rec.fired);

  const uint8_t get_body[] = { 0x08, 0x07, 0x10, 0x0A };
  inject_twin(fx, "get-response:1", get_corr, get_body, sizeof(get_body));
  assert_true(get_rec.fired);
  assert_int_equal(get_rec.desired.version, 7);
}

/* The versions belong to the connection they were admitted on. A reconnect
 * brings a new birth-ack, and the client must anchor on that rather than on
 * what it learned from a session that has ended. */
static void a_reconnect_reseeds_the_versions_from_the_new_birth_ack(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 7, 9);

  /* Move the tracked version away from the birth-ack value. */
  const uint8_t push[] = { 0x12, 0x02, 0x08, 0x15 };
  inject_twin(fx, "twin-push:1", fx->nonce, push, sizeof(push));

  /* A second connection admits the birth with a different reported version. */
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->mock);

  az_iot_mqtt_event connack;
  memset(&connack, 0, sizeof(connack));
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &connack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  uint16_t ids[16];
  size_t id_count = 0;
  size_t n = az_iot_mock_mqtt_client_call_count(fx->mock);
  for (size_t i = 0; i < n && id_count < (sizeof(ids) / sizeof(ids[0])); ++i)
  {
    const az_iot_mock_call* c = az_iot_mock_mqtt_client_call_at(fx->mock, i);
    if (c->kind == AZ_IOT_MOCK_CALL_SUBSCRIBE)
    {
      ids[id_count++] = c->packet_id;
    }
  }
  for (size_t i = 0; i < id_count; ++i)
  {
    az_iot_mqtt_event suback;
    memset(&suback, 0, sizeof(suback));
    suback.kind = AZ_IOT_MQTT_EVT_SUBSCRIBE_ACK;
    suback.status = AZ_IOT_OK;
    suback.packet_id = ids[i];
    assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &suback));
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }

  const az_iot_mock_call* birth = find_birth(fx->mock);
  assert_non_null(birth);
  memcpy(fx->nonce, birth->correlation_data, sizeof(fx->nonce));

  const uint8_t ack_body[] = { 0x50, 0x02, 0x58, 0x03 }; /* desired=2, reported=3 */
  az_iot_mqtt_user_property ack_type = { "type", "birth-ack:1" };
  az_iot_mqtt_message ack_msg;
  memset(&ack_msg, 0, sizeof(ack_msg));
  ack_msg.topic = "ih/ut-device/dev/presence";
  ack_msg.correlation_data = fx->nonce;
  ack_msg.correlation_data_len = sizeof(fx->nonce);
  ack_msg.user_properties = az_iot_mqtt_user_properties_from_array(&ack_type, 1);
  ack_msg.payload = ack_body;
  ack_msg.payload_len = sizeof(ack_body);
  az_iot_mqtt_event ack;
  memset(&ack, 0, sizeof(ack));
  ack.kind = AZ_IOT_MQTT_EVT_MESSAGE;
  ack.message = &ack_msg;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &ack));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);

  /* The patch must anchor on 3, the new connection's authoritative version --
   * not 21, which the previous session's push had established. */
  patch_record rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_OK);
  const az_iot_mock_call* pub = find_twin_request(fx->mock);
  assert_non_null(pub);
  const uint8_t expect[] = {
    0x08, 0x03, 0x12, 0x07, '{', '"', 'x', '"', ':', '1', '}',
  };
  assert_int_equal(pub->payload_len, sizeof(expect));
  assert_memory_equal(pub->payload, expect, sizeof(expect));
}

/* ------------------------------------------------------------------------- */
/* session end                                                               */
/* ------------------------------------------------------------------------- */

/* A GET unanswered when its session ends is sent again, under its id, on the next session. */
static void a_pending_get_is_sent_again_on_the_next_session(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record rec = { 0 };
  uint8_t corr[16];
  issue_get(fx, &rec, corr);

  reconnect_with_versions(fx, 0, 0);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(rec.fired);
  assert_int_equal(count_gets(fx), 1);
  assert_memory_equal(last_get(fx)->correlation_data, corr, sizeof(corr));

  answer_last_get(fx, 1, NULL);
  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_OK);
}

static void every_pending_get_is_sent_again_not_just_the_first(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  get_record recs[AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS];
  memset(recs, 0, sizeof(recs));
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &recs[i]), AZ_IOT_OK);
  }

  reconnect_with_versions(fx, 0, 0);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS);
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS; ++i)
  {
    assert_false(recs[i].fired);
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

  reopen_with_versions(fx, 0, 0);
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

/* A reported patch while disconnected is refused and holds no slot. */
static void a_patch_while_disconnected_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  drop_session(fx);

  static const uint8_t patch[] = "{}";
  patch_record rec = { 0 };
  for (int i = 0; i < AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS + 1; ++i)
  {
    assert_int_equal(
        az_iot_mqttv5_twin_client_patch_reported(
            &fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
        AZ_IOT_ERR_NOT_CONNECTED);
  }
  assert_false(rec.fired);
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
  open_to_connected(fx);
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
  assert_string_equal(sent->user_type, "reported-patch:1");
  assert_int_equal(sent->payload_len, 2u + (sizeof(outer) - 1));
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

/* A callback that deinitializes the client while an answered request is released: the answer is
 * not reported to a deinitialized client. */
static void a_client_deinitialized_by_a_callback_during_an_answer(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  get_record answered = { 0 };
  uint8_t corr[16];
  issue_get(fx, &answered, corr);
  nested_call call = { fx, false, AZ_IOT_OK };
  queue_an_expired_get(fx, deinit_from_get_callback, &call);

  const uint8_t body[] = { 0x08, 0x01 };
  queue_twin_on(fx, TWIN_DEV_TOPIC, "get-response:1", corr, 16u, body, sizeof(body));
  (void)az_iot_connection_client_do_work(&fx->conn, 0);
  assert_true(call.fired);
  assert_false(answered.fired);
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
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));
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
  open_to_connected(fx);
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
  open_to_connected(fx);
  desired_record rec = { 0 };
  set_desired(fx, &rec);
  drop_session(fx);
  nested_call call = { fx, false, AZ_IOT_OK };
  assert_int_equal(
      az_iot_mqttv5_twin_client_get(&fx->twin, deinit_and_poison_from_get_callback, &call),
      AZ_IOT_OK);

  reopen_with_versions_hooked(fx, 3, 0, refuse_the_next_publish_as_invalid);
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

/* A desired handler set from a callback a patch call runs gets its snapshot on a later TICK. */
static void a_snapshot_refused_during_another_call_is_issued_on_a_later_tick(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 3, 0);
  desired_record rec = { 0 };
  desired_call call = { fx, &rec };
  queue_an_expired_get(fx, set_desired_from_get_callback, &call);

  static const uint8_t patch[] = "{}";
  patch_record patched = { 0 };
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(
          &fx->twin, patch, sizeof(patch) - 1, on_patch, &patched),
      AZ_IOT_OK);
  size_t const before = count_gets(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_gets(fx), before + 1u);
  answer_last_get(fx, 3, "{\"s\":3}");
  assert_int_equal(rec.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(rec.version, 3);
}

/* A pending patch is failed too, and reports no verdict: the exchange never
 * completed, so there is nothing the service decided. */
static void a_pending_patch_is_failed_with_no_verdict(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  patch_record rec = { 0 };
  static const uint8_t patch[] = "{\"x\":1}";
  assert_int_equal(
      az_iot_mqttv5_twin_client_patch_reported(&fx->twin, patch, sizeof(patch) - 1, on_patch, &rec),
      AZ_IOT_OK);

  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);

  assert_true(rec.fired);
  assert_int_equal(rec.status, AZ_IOT_ERR_NOT_CONNECTED);
  assert_false(rec.had_result);
}

/* ------------------------------------------------------------------------- */
/* argument rejection and lifecycle                                          */
/* ------------------------------------------------------------------------- */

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
  inject_twin(fx, "desired-patch:1", fx->nonce, body, sizeof(body));
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));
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

/* ------------------------------------------------------------------------- */
/* twin-push defensive timeout                                               */
/* ------------------------------------------------------------------------- */

#define MINUTE_MS 60000u
/* Fixed jitter, so each armed deadline is exact up to the time the test takes. */
#define TWIN_PUSH_TEST_JITTER_MS 1234u

/* Below the jitter modulus, so the defensive timeout's jitter is exactly this value. */
static uint64_t twin_push_test_random_value(void* context)
{
  (void)context;
  return TWIN_PUSH_TEST_JITTER_MS;
}
/* Slack for the time between arming and reading the deadline. */
#define TWIN_PUSH_TEST_SLACK_MS 5000u

/* CONNECTED with both birth-ack versions 1, so the birth's requested sections (version 0) are out
 * of sync and a twin-push is expected. */
static void open_to_push_expected(fixture* fx) { open_to_connected_with_versions(fx, 1, 1); }

static az_iot_test_state_log s_twin_push_states;

/* A fixture whose birth asks for the given pushes; with @p reconnect, a 1 ms
 * reconnection policy, so a test can follow the session that replaces one. */
static int setup_twin_push(void** state, bool push_desired, bool push_reported, bool reconnect)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.connection_profile = AZ_IOT_CONNECTION_PROFILE_MQTT_V5;
  opts.twin_push.push_desired = push_desired;
  opts.twin_push.push_reported = push_reported;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_5);
  if (reconnect)
  {
    opts.reconnection_policy.initial_delay_ms = 1;
    opts.reconnection_policy.max_delay_ms = 1;
  }
  assert_int_equal(az_iot_test_connection_client_init(&fx->conn, &opts), AZ_IOT_OK);
  az_iot_connection_client__set_defensive_timeout_random_source(
      &fx->conn, twin_push_test_random_value, NULL);
  memset(&s_twin_push_states, 0, sizeof(s_twin_push_states));
  assert_int_equal(
      az_iot_connection_client_add_state_observer(
          &fx->conn, az_iot_test_on_state, &s_twin_push_states),
      AZ_IOT_OK);

  fx->options = default_options(fx->workspace);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  *state = fx;
  return 0;
}

static int setup_push_desired_reconnect(void** state)
{
  return setup_twin_push(state, true, false, true);
}

static int setup_push_reported_only(void** state)
{
  return setup_twin_push(state, false, true, false);
}

static int setup_push_desired_no_policy(void** state)
{
  return setup_twin_push(state, true, false, false);
}

static int setup_push_both(void** state) { return setup_twin_push(state, true, true, false); }

/* Asserts the wait is armed for @p attempt of the defensive-timeout schedule. */
static void assert_twin_push_wait_for_attempt(fixture* fx, uint32_t attempt)
{
  uint64_t remaining = 0;
  assert_true(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, &remaining));
  uint64_t expected = (attempt == 1) ? 5u * MINUTE_MS
      : (attempt == 2)               ? 6u * MINUTE_MS
      : (attempt == 3)               ? 8u * MINUTE_MS
                                     : 10u * MINUTE_MS;
  expected += TWIN_PUSH_TEST_JITTER_MS;
  assert_true(remaining <= expected);
  assert_true(remaining + TWIN_PUSH_TEST_SLACK_MS >= expected);
}

static size_t count_states(az_iot_connection_state wanted, az_iot_result reason)
{
  size_t n = 0;
  for (size_t i = 0; i < s_twin_push_states.count; ++i)
  {
    if (s_twin_push_states.scopes[i] == AZ_IOT_CONN_SCOPE_HUB
        && s_twin_push_states.states[i] == wanted && s_twin_push_states.reasons[i] == reason)
    {
      n++;
    }
  }
  return n;
}

/* close() and report the DISCONNECT it sent: hub IDLE. */
static void close_to_idle(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_close(&fx->conn), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB), AZ_IOT_CONN_STATE_IDLE);
}

/* Expire the armed wait: the twin client ends the session with a DISCONNECT and
 * the session stays up until the adapter reports it. */
static void expire_twin_push_wait_to_disconnect(fixture* fx)
{
  az_iot_mqttv5_twin_client__twin_push_force_timeout(&fx->twin);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
}

/* Expire the armed wait and report the disconnect it sent. */
static void expire_twin_push_wait(fixture* fx)
{
  expire_twin_push_wait_to_disconnect(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

/* After a reconnect was scheduled, drive the replacement session to CONNECTED. */
static void reconnect_to_connected(fixture* fx)
{
  uint64_t give_up = az_iot_time_mono_ms() + 5000u;
  /* Destroying the old MQTT client cleared the adapter's last client; a non-NULL
   * one is its replacement. */
  while (az_iot_mock_mqtt_adapter_last_client() == NULL)
  {
    assert_true(az_iot_time_mono_ms() < give_up);
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  open_to_birth_ack_after_open(fx, 1, 1);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
}

static void push_twin(fixture* fx)
{
  /* TwinPush { 1: Section{ version=1 } }: the birth-ack's desired version in these tests */
  const uint8_t body[] = { 0x0A, 0x02, 0x08, 0x01 };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
}

/* Without push flags the birth asks for no twin-push, so nothing waits for one. */
static void without_twin_push_no_wait_is_armed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* The wait starts at hub CONNECTED, on the first step of the schedule. */
static void with_push_desired_the_twin_push_wait_is_armed_on_connected(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_birth(fx);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
  ack_birth(fx, 1, 1);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_twin_push_wait_for_attempt(fx, 1);
}

static void with_push_reported_the_twin_push_wait_is_armed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* The twin-push cancels the wait; nothing is disconnected. */
static void a_twin_push_cancels_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  push_twin(fx);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
  az_iot_mqttv5_twin_client__twin_push_force_timeout(&fx->twin);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
}

/* An overdue push ends the session with a DISCONNECT; the next one waits longer. */
static void an_overdue_twin_push_disconnects_and_reconnects(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait(fx);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_RETRY_PENDING, AZ_IOT_ERR_TIMEOUT), 1);

  reconnect_to_connected(fx);
  assert_twin_push_wait_for_attempt(fx, 2);
}

/* Without a reconnection policy an overdue push faults the hub scope. */
static void an_overdue_twin_push_without_a_policy_faults(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait(fx);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_FAULTED);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_TIMEOUT), 1);
}

/* A disconnect the adapter never reports ends the session at the disconnect bound. */
static void an_unreported_disconnect_ends_the_session_at_its_bound(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait_to_disconnect(fx);
  az_iot_connection_client__planned_hub_session_end_force_timeout(&fx->conn);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_RETRY_PENDING, AZ_IOT_ERR_TIMEOUT), 1);
}

/* Consecutive misses escalate the wait; a twin-push restarts the schedule. */
static void misses_escalate_and_a_push_restarts_the_schedule(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait(fx);
  reconnect_to_connected(fx);
  expire_twin_push_wait(fx);
  reconnect_to_connected(fx);
  assert_twin_push_wait_for_attempt(fx, 3);

  push_twin(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  reconnect_to_connected(fx);
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* close() and the next open() start a fresh cycle at attempt 1. */
static void a_close_restarts_the_schedule(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait(fx);
  reconnect_to_connected(fx);
  assert_twin_push_wait_for_attempt(fx, 2);

  close_to_idle(fx);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
  open_to_push_expected(fx);
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* close() while the DISCONNECT is outstanding ends at IDLE, not with a timeout. */
static void a_close_during_the_disconnect_ends_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait_to_disconnect(fx);
  assert_int_equal(az_iot_connection_client_close(&fx->conn), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB), AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_RETRY_PENDING, AZ_IOT_ERR_TIMEOUT), 0);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_TIMEOUT), 0);
}

/* A push the client decoded before the birth-ack settles that session: no wait at CONNECTED. */
static void a_push_before_the_birth_ack_settles_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_birth(fx);
  push_twin(fx);
  ack_birth(fx, 1, 1);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTED);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* A push decoded before the birth-ack whose section predates the birth-ack's version does not
 * count: the wait is armed. */
static void a_stale_push_before_the_birth_ack_keeps_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_birth(fx);
  const uint8_t stale[] = { 0x0A, 0x00 }; /* desired, version 0 */
  inject_twin(fx, "twin-push:1", fx->nonce, stale, sizeof(stale));
  ack_birth(fx, 1, 1);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* A client attached after the birth cannot tell whether its push came: it waits. */
static void a_twin_client_attached_after_the_birth_waits(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_birth(fx);
  push_twin(fx);
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  ack_birth(fx, 1, 1);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* A client attached to a session already CONNECTED waits too. */
static void a_twin_client_attached_to_a_connected_session_waits(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* A malformed twin-push is dropped and does not settle the wait. */
static void a_malformed_twin_push_keeps_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  /* Section length past the payload. */
  const uint8_t body[] = { 0x0A, 0x05 };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* A known section on the wrong wire type is malformed: the wait stays. */
static void a_twin_push_with_a_mistyped_section_keeps_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  /* field 1 (desired) as varint 0: read as a length, it would be an empty section */
  const uint8_t body[] = { 0x08, 0x00 };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* A push without a requested section keeps the wait; one carrying it settles it. */
static void a_twin_push_without_the_requested_section_keeps_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  const uint8_t desired_only[] = { 0x0A, 0x02, 0x08, 0x01 };
  inject_twin(fx, "twin-push:1", fx->nonce, desired_only, sizeof(desired_only));
  assert_twin_push_wait_for_attempt(fx, 1);
  const uint8_t reported[] = { 0x12, 0x02, 0x08, 0x01 };
  inject_twin(fx, "twin-push:1", fx->nonce, reported, sizeof(reported));
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* A drop drained after the deadline, before the twin client checked it, still counts a miss. */
static void an_expired_wait_ended_by_a_drop_counts_a_miss(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  az_iot_mqttv5_twin_client__twin_push_force_timeout(&fx->twin);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  reconnect_to_connected(fx);
  assert_twin_push_wait_for_attempt(fx, 2);
}

/* close() during the DISCONNECT sends no other, and settles IDLE at the bound if unreported. */
static void a_close_during_the_disconnect_settles_idle_at_its_bound(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait_to_disconnect(fx);
  assert_int_equal(az_iot_connection_client_close(&fx->conn), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  az_iot_connection_client__planned_hub_session_end_force_timeout(&fx->conn);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB), AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_TIMEOUT), 0);
}

/* The connection's do_work() wakes for the twin-push deadline: its adapter wait is bounded by it.
 */
static void the_connection_wait_is_bounded_by_the_twin_push_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, UINT32_MAX), AZ_IOT_OK);
  uint32_t waited
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PROCESS_LOOP)->timeout_ms;
  assert_true(waited <= 5u * MINUTE_MS + TWIN_PUSH_TEST_JITTER_MS);
  assert_true(waited + TWIN_PUSH_TEST_SLACK_MS >= 5u * MINUTE_MS + TWIN_PUSH_TEST_JITTER_MS);
}

/* The twin client's own do_work() does not end the session (it may run from SDK callbacks). */
static void the_twin_do_work_does_not_end_the_session(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  az_iot_mqttv5_twin_client__twin_push_force_timeout(&fx->twin);
  assert_int_equal(az_iot_mqttv5_twin_client_do_work(&fx->twin), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
}

/* An adapter ERROR after close() took over the DISCONNECT settles IDLE, not FAULTED. */
static void an_error_after_close_takes_over_settles_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait_to_disconnect(fx);
  assert_int_equal(az_iot_connection_client_close(&fx->conn), AZ_IOT_OK);
  assert_true(az_iot_mock_mqtt_client_inject_error(fx->mock, AZ_IOT_ERR_MQTT));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB), AZ_IOT_CONN_STATE_IDLE);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_MQTT), 0);
}

/* A client attached after the birth receives a push that arrives after it attached. */
static void a_push_after_a_late_attach_cancels_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_birth(fx);
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  push_twin(fx);
  ack_birth(fx, 1, 1);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* A push dispatched in a pass that began after the deadline does not cancel the miss. */
static void a_push_after_the_wait_expired_does_not_cancel_the_miss(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  az_iot_mqttv5_twin_client__twin_push_force_timeout(&fx->twin);
  push_twin(fx);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
}

/* Expires the twin-push wait during the adapter wait, after the pass began. */
static void expire_during_the_wait(az_iot_mock_mqtt_client* m, void* user_ctx)
{
  az_iot_mock_mqtt_client_set_process_loop_hook(m, NULL, NULL);
  az_iot_deadline* deadline
      = &((az_iot_mqttv5_twin_client*)user_ctx)->_internal.twin_push_wait.deadline;
  az_iot_deadline__arm_after_ms(deadline, az_iot_time_mono_ms(), 1u);
  while (!az_iot_deadline__has_passed(deadline, az_iot_time_mono_ms()))
  {
    /* busy-wait: about 1 ms, so the deadline passes inside this pass */
  }
}

/* A deadline passing during a pass is declared a miss only by the next pass: a push queued by then
 * is dispatched first and settles the wait. */
static void a_miss_waits_for_a_pass_begun_past_the_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  az_iot_mock_mqtt_client_set_process_loop_hook(fx->mock, expire_during_the_wait, &fx->twin);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
}

static void a_push_queued_when_the_deadline_passes_settles_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  const uint8_t body[] = { 0x0A, 0x02, 0x08, 0x01 };
  queue_twin_on(fx, TWIN_DEV_TOPIC, "twin-push:1", fx->nonce, 16u, body, sizeof(body));
  az_iot_mock_mqtt_client_set_process_loop_hook(fx->mock, expire_during_the_wait, &fx->twin);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 0);
}

/* An adapter ERROR during the timeout's DISCONNECT ends the session with the timeout. */
static void an_error_during_the_timeout_disconnect_keeps_the_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait_to_disconnect(fx);
  assert_true(az_iot_mock_mqtt_client_inject_error(fx->mock, AZ_IOT_ERR_MQTT));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_TIMEOUT), 1);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_MQTT), 0);
}

/* An identity refusal drained with the timeout's DISCONNECT completion keeps its failure. */
static void a_refusal_with_the_timeout_disconnect_keeps_the_refusal(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait_to_disconnect(fx);
  az_iot_mock_mqtt_client_set_events_per_loop(fx->mock, 2);
  az_iot_mqtt_event refusal;
  memset(&refusal, 0, sizeof(refusal));
  refusal.kind = AZ_IOT_MQTT_EVT_DISCONNECTED;
  refusal.status = AZ_IOT_ERR_IDENTITY_REJECTED;
  assert_true(az_iot_mock_mqtt_client_inject_event(fx->mock, &refusal));
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_IDENTITY_REJECTED), 1);
  assert_int_equal(count_states(AZ_IOT_CONN_STATE_FAULTED, AZ_IOT_ERR_TIMEOUT), 0);
}

/* No requested section out of sync (birth-ack versions 0, as advertised): no push comes, so
 * none is waited for. A version on an unrequested section does not count either. */
static void no_wait_when_no_requested_section_is_out_of_sync(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 0, 5);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* Only out-of-sync sections are expected; sections from several pushes accumulate. */
static void the_wait_needs_every_out_of_sync_section(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 1, 1);
  const uint8_t desired[] = { 0x0A, 0x02, 0x08, 0x01 };
  inject_twin(fx, "twin-push:1", fx->nonce, desired, sizeof(desired));
  assert_true(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
  const uint8_t reported[] = { 0x12, 0x02, 0x08, 0x01 };
  inject_twin(fx, "twin-push:1", fx->nonce, reported, sizeof(reported));
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

static void only_the_out_of_sync_section_is_waited_for(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected_with_versions(fx, 1, 0);
  const uint8_t desired[] = { 0x0A, 0x02, 0x08, 0x01 };
  inject_twin(fx, "twin-push:1", fx->nonce, desired, sizeof(desired));
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* Handlers set, then connected with a birth-ack at desired 5 and reported 3, both pushed and
 * delivered. */
static void connect_and_deliver_desired_5_reported_3(
    fixture* fx,
    desired_record* des,
    reported_record* rep)
{
  set_desired(fx, des);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_reported_handler(&fx->twin, on_reported, rep), AZ_IOT_OK);
  open_to_connected_with_versions(fx, 5, 3);
  /* TwinPush { 1: Section{5, "{}"}, 2: Section{3, "{}"} } */
  const uint8_t body[] = { 0x0A, 0x06, 0x08, 0x05, 0x12, 0x02, '{', '}',
                           0x12, 0x06, 0x08, 0x03, 0x12, 0x02, '{', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_int_equal(des->version, 5);
  assert_true(rep->fired);
}

/* Asserts the current session's birth payload is @p expected. */
static void assert_birth_payload(fixture* fx, const uint8_t* expected, size_t expected_len)
{
  const az_iot_mock_call* birth = find_publish(fx->mock, "ih/ut-device/srv/presence");
  assert_non_null(birth);
  assert_int_equal(birth->payload_len, expected_len);
  assert_memory_equal(birth->payload, expected, expected_len);
}

/* The birth announces the delivered versions, so a current device expects no push. */
static void a_reconnect_announces_the_delivered_versions(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  reported_record rep = { 0 };
  connect_and_deliver_desired_5_reported_3(fx, &des, &rep);

  reconnect_with_versions(fx, 5, 3);

  /* Birth { reported_version 3, desired_version 5, push_desired, push_reported } */
  const uint8_t expected[] = { 0x50, 0x03, 0x58, 0x05, 0x60, 0x01, 0x68, 0x01 };
  assert_birth_payload(fx, expected, sizeof(expected));
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* A section whose version moved past the announced one is still pushed, and waited for. */
static void a_section_changed_since_the_announced_version_is_waited_for(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  reported_record rep = { 0 };
  connect_and_deliver_desired_5_reported_3(fx, &des, &rep);

  reconnect_with_versions(fx, 6, 3);

  assert_twin_push_wait_for_attempt(fx, 1);
  const uint8_t desired[] = { 0x0A, 0x02, 0x08, 0x06 };
  inject_twin(fx, "twin-push:1", fx->nonce, desired, sizeof(desired));
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(&fx->twin, NULL));
}

/* A birth-ack reported version of 0 means the reported section was reset: the version held
 * before is not announced again, and a later reported section is waited for. */
static void a_reported_reset_to_zero_is_not_announced_again(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  reported_record rep = { 0 };
  connect_and_deliver_desired_5_reported_3(fx, &des, &rep);

  reconnect_with_versions(fx, 5, 0);
  reconnect_with_versions(fx, 5, 3);

  /* Birth { desired_version 5, push_desired, push_reported } */
  const uint8_t expected[] = { 0x58, 0x05, 0x60, 0x01, 0x68, 0x01 };
  assert_birth_payload(fx, expected, sizeof(expected));
  assert_twin_push_wait_for_attempt(fx, 1);
}

/* An application GET showing the reported section reset to 0 drops the held reported version. */
static void a_get_showing_a_reported_reset_is_not_announced_again(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  reported_record rep = { 0 };
  connect_and_deliver_desired_5_reported_3(fx, &des, &rep);
  get_record got = { 0 };
  assert_int_equal(az_iot_mqttv5_twin_client_get(&fx->twin, on_get, &got), AZ_IOT_OK);
  answer_last_get(fx, 5, "{}");
  assert_true(got.fired);

  reconnect_with_versions(fx, 5, 3);

  /* Birth { desired_version 5, push_desired, push_reported } */
  const uint8_t expected[] = { 0x58, 0x05, 0x60, 0x01, 0x68, 0x01 };
  assert_birth_payload(fx, expected, sizeof(expected));
}

/* A reset shown by a birth-ack whose session drops before hub CONNECTED is still adopted. */
static void a_reported_reset_in_a_session_dropped_before_connected_is_adopted(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  reported_record rep = { 0 };
  connect_and_deliver_desired_5_reported_3(fx, &des, &rep);
  /* A gated subscription holds hub CONNECTED until its SUBACK. */
  assert_int_equal(
      az_iot_connection_client__add_subscription_on_connect(
          &fx->conn, "ut/gated", AZ_IOT_MQTT_QOS_1, fx, AZ_IOT_SUBSCRIPTION_FAILS_SESSION, NULL),
      AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);

  drop_session(fx);
  open_to_birth_ack_with_versions(fx, 5, 0);
  assert_int_equal(
      az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB),
      AZ_IOT_CONN_STATE_CONNECTING);
  reconnect_with_versions(fx, 5, 3);

  /* Birth { desired_version 5, push_desired, push_reported } */
  const uint8_t expected[] = { 0x58, 0x05, 0x60, 0x01, 0x68, 0x01 };
  assert_birth_payload(fx, expected, sizeof(expected));
}

static desired_record reattached_desired;

/* Rebuild the twin client with a new desired handler, as an application may mid-handshake. */
static void reattach_twin_client(fixture* fx)
{
  az_iot_mqttv5_twin_client_deinit(&fx->twin);
  assert_int_equal(az_iot_mqttv5_twin_client_init(&fx->twin, &fx->conn, &fx->options), AZ_IOT_OK);
  assert_int_equal(
      az_iot_mqttv5_twin_client_set_encode_buffer(
          &fx->twin, AZ_SPAN_FROM_BUFFER(fx->encode_buffer)),
      AZ_IOT_OK);
  memset(&reattached_desired, 0, sizeof(reattached_desired));
  set_desired(fx, &reattached_desired);
}

/* A handler set after the birth announced a desired version it does not hold gets that version
 * as a snapshot, though the service does not push it. */
static void a_handler_set_during_the_birth_gets_the_announced_desired_snapshot(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  reported_record rep = { 0 };
  connect_and_deliver_desired_5_reported_3(fx, &des, &rep);

  drop_session(fx);
  reopen_with_versions_hooked(fx, 5, 3, reattach_twin_client);

  assert_non_null(last_get(fx));
  answer_last_get(fx, 5, "{}");
  assert_int_equal(reattached_desired.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(reattached_desired.version, 5);
}

/* What DPS does on an assignment to another hub or device id. */
static void announce_identity_change(az_iot_connection_client* conn)
{
  ++conn->identity_changes;
  az_iot_connection_feature_event const event = { AZ_IOT_CONNECTION_FEATURE_EVENT_IDENTITY_CHANGED,
                                                  NULL,
                                                  AZ_IOT_CONNECTION_SESSION_END_LOST,
                                                  NULL,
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

/* Versions held for the previous identity are not announced; its desired state is redelivered
 * as a snapshot even at the same version. */
static void an_identity_change_announces_no_versions(void** state)
{
  fixture* fx = (fixture*)*state;
  desired_record des = { 0 };
  reported_record rep = { 0 };
  connect_and_deliver_desired_5_reported_3(fx, &des, &rep);

  drop_session(fx);
  announce_identity_change(&fx->conn);
  reopen_with_versions(fx, 5, 3);

  /* Birth { push_desired, push_reported } */
  const uint8_t expected[] = { 0x60, 0x01, 0x68, 0x01 };
  assert_birth_payload(fx, expected, sizeof(expected));
  assert_twin_push_wait_for_attempt(fx, 1);
  memset(&des, 0, sizeof(des));
  const uint8_t desired[] = { 0x0A, 0x06, 0x08, 0x05, 0x12, 0x02, '{', '}' };
  inject_twin(fx, "twin-push:1", fx->nonce, desired, sizeof(desired));
  assert_int_equal(des.kind, AZ_IOT_MQTTV5_TWIN_DESIRED_SNAPSHOT);
  assert_int_equal(des.version, 5);
}

/* A push between the timeout's DISCONNECT and DISCONNECTED does not undo the miss: the next
 * wait escalates. */
static void a_push_during_the_timeout_disconnect_keeps_the_miss(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  expire_twin_push_wait_to_disconnect(fx);
  push_twin(fx);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(fx->mock));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  reconnect_to_connected(fx);
  assert_twin_push_wait_for_attempt(fx, 2);
}

/* A known field inside a section on the wrong wire type is malformed: the wait stays. */
static void a_section_with_a_mistyped_field_keeps_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_push_expected(fx);
  /* desired { payload (field 2) as varint 0 } */
  const uint8_t body[] = { 0x0A, 0x02, 0x10, 0x00 };
  inject_twin(fx, "twin-push:1", fx->nonce, body, sizeof(body));
  assert_twin_push_wait_for_attempt(fx, 1);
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
  open_to_push_expected(fx);
  assert_int_equal(
      az_iot_connection_client__end_hub_session(&fx->conn, AZ_IOT_OK), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_connection_client__end_hub_session(&fx->conn, AZ_IOT_ERR_TIMEOUT), AZ_IOT_OK);
  /* A second request while the first DISCONNECT is outstanding sends no other. */
  assert_int_equal(
      az_iot_connection_client__end_hub_session(&fx->conn, AZ_IOT_ERR_TIMEOUT), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_DISCONNECT), 1);
  az_iot_mqttv5_twin_client__twin_push_force_timeout(NULL);
  assert_false(az_iot_mqttv5_twin_client__twin_push_remaining(NULL, NULL));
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
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));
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
  inject_twin(fx, "get-response:1", corr, body, sizeof(body));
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
    cmocka_unit_test_setup_teardown(without_twin_push_no_wait_is_armed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        with_push_desired_the_twin_push_wait_is_armed_on_connected,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        with_push_reported_the_twin_push_wait_is_armed, setup_push_reported_only, teardown),
    cmocka_unit_test_setup_teardown(
        a_twin_push_with_a_mistyped_section_keeps_the_wait, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_twin_push_without_the_requested_section_keeps_the_wait,
        setup_push_reported_only,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_twin_push_cancels_the_wait, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_overdue_twin_push_disconnects_and_reconnects, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_overdue_twin_push_without_a_policy_faults, setup_push_desired_no_policy, teardown),
    cmocka_unit_test_setup_teardown(
        an_unreported_disconnect_ends_the_session_at_its_bound,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        misses_escalate_and_a_push_restarts_the_schedule, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_close_restarts_the_schedule, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_close_during_the_disconnect_ends_idle, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_before_the_birth_ack_settles_the_wait, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_stale_push_before_the_birth_ack_keeps_the_wait, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_twin_client_attached_after_the_birth_waits, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_twin_client_attached_to_a_connected_session_waits,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_malformed_twin_push_keeps_the_wait, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_expired_wait_ended_by_a_drop_counts_a_miss, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_close_during_the_disconnect_settles_idle_at_its_bound,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        the_connection_wait_is_bounded_by_the_twin_push_wait,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        the_twin_do_work_does_not_end_the_session, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        no_wait_when_no_requested_section_is_out_of_sync, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        the_wait_needs_every_out_of_sync_section, setup_push_both, teardown),
    cmocka_unit_test_setup_teardown(
        only_the_out_of_sync_section_is_waited_for, setup_push_both, teardown),
    cmocka_unit_test_setup_teardown(
        a_reconnect_announces_the_delivered_versions, setup_push_both, teardown),
    cmocka_unit_test_setup_teardown(
        a_section_changed_since_the_announced_version_is_waited_for, setup_push_both, teardown),
    cmocka_unit_test_setup_teardown(
        a_reported_reset_to_zero_is_not_announced_again, setup_push_both, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_showing_a_reported_reset_is_not_announced_again, setup_push_both, teardown),
    cmocka_unit_test_setup_teardown(
        a_reported_reset_in_a_session_dropped_before_connected_is_adopted,
        setup_push_both,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_handler_set_during_the_birth_gets_the_announced_desired_snapshot,
        setup_push_both,
        teardown),
    cmocka_unit_test_setup_teardown(
        an_identity_change_announces_no_versions, setup_push_both, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_during_the_timeout_disconnect_keeps_the_miss,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_section_with_a_mistyped_field_keeps_the_wait, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        an_error_during_the_timeout_disconnect_keeps_the_timeout,
        setup_push_desired_no_policy,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_refusal_with_the_timeout_disconnect_keeps_the_refusal,
        setup_push_desired_no_policy,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_push_after_the_wait_expired_does_not_cancel_the_miss,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_miss_waits_for_a_pass_begun_past_the_deadline, setup_push_desired_reconnect, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_queued_when_the_deadline_passes_settles_the_wait,
        setup_push_desired_reconnect,
        teardown),
    cmocka_unit_test_setup_teardown(
        an_error_after_close_takes_over_settles_idle, setup_push_desired_no_policy, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_after_a_late_attach_cancels_the_wait, setup_push_desired_reconnect, teardown),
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
        a_refused_get_is_sent_again_and_a_refused_patch_is_busy, setup, teardown),
    cmocka_unit_test_setup_teardown(patch_frames_if_match_from_the_birth_ack, setup, teardown),
    cmocka_unit_test_setup_teardown(patch_without_a_known_version_omits_if_match, setup, teardown),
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
        a_snapshot_older_than_the_service_fetches_again, setup, teardown),
    cmocka_unit_test_setup_teardown(an_if_not_match_hit_delivers_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(stale_and_duplicate_patches_are_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_probe_at_the_delivered_version_costs_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(a_probe_ahead_fetches_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(an_empty_desired_payload_is_still_a_patch, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_desired_patch_from_another_connection_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(connecting_behind_fetches_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        with_push_desired_connecting_does_not_fetch, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        with_push_desired_a_push_before_the_birth_ack_is_delivered, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_before_the_birth_ack_from_another_connection_is_dropped,
        setup_push_desired,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_desired_patch_before_the_birth_ack_is_delivered, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_and_patch_before_a_lower_birth_ack_are_kept, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_delivery_on_a_dropped_birth_does_not_exempt_the_next_birth_ack,
        setup_push_desired,
        teardown),
    cmocka_unit_test_setup_teardown(
        patches_before_a_birth_ack_below_the_held_version_still_fetch,
        setup_push_desired,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_service_version_from_an_earlier_birth_is_not_kept, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_answer_before_a_lower_birth_ack_does_not_hide_the_replacement,
        setup_push_desired,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_get_answer_after_a_push_before_a_lower_birth_ack_is_replaced,
        setup_push_desired,
        teardown),
    cmocka_unit_test_setup_teardown(
        an_application_get_answer_before_the_birth_ack_is_not_kept, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_probe_before_the_birth_ack_still_fetches, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_handler_set_before_the_birth_ack_fetches_what_a_patch_showed,
        setup_push_desired,
        teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_before_the_birth_ack_of_an_announced_version_is_kept, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_reported_only_push_before_the_birth_ack_still_fetches, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        an_empty_desired_push_before_the_birth_ack_still_fetches, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_before_the_birth_is_dropped, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_after_close_during_the_birth_is_dropped, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(connecting_current_does_not_fetch, setup, teardown),
    cmocka_unit_test_setup_teardown(a_get_ahead_fetches_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        setting_a_handler_while_connected_fetches_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_resumed_handler_does_not_merge_over_what_it_missed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        setting_a_desired_handler_replaces_the_previous_one, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_patch_after_the_maximum_version_is_not_in_order, setup, teardown),
    cmocka_unit_test_setup_teardown(
        init_on_a_live_connection_adopts_the_birth_ack, setup, teardown),
    cmocka_unit_test_setup_teardown(a_lower_birth_ack_version_requires_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_version_only_reported_push_reaches_the_handler, setup, teardown),
    cmocka_unit_test_setup_teardown(the_largest_get_body_fits, setup, teardown),
    cmocka_unit_test_setup_teardown(
        with_push_desired_a_replaced_twin_is_still_fetched, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        with_push_desired_a_replaced_twin_is_settled_by_a_push, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(
        a_push_before_connected_is_not_overwritten_by_the_birth_ack, setup, teardown),
    cmocka_unit_test_setup_teardown(a_reported_version_reset_to_zero_is_adopted, setup, teardown),
    cmocka_unit_test_setup_teardown(
        with_push_desired_a_gap_before_connected_is_fetched, setup_push_desired, teardown),
    cmocka_unit_test_setup_teardown(a_refused_snapshot_publish_is_sent_again, setup, teardown),
    cmocka_unit_test_setup_teardown(an_in_order_patch_while_behind_fetches_again, setup, teardown),
    cmocka_unit_test_setup_teardown(a_handler_set_at_version_zero_fetches_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(a_replacement_handler_starts_from_a_snapshot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_app_get_does_not_deliver_to_the_desired_handler, setup, teardown),
    cmocka_unit_test_setup_teardown(the_snapshot_does_not_take_an_app_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(set_desired_handler_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_twin_push_routes_each_section_to_its_handler, setup, teardown),
    cmocka_unit_test_setup_teardown(a_push_and_a_snapshot_deliver_once, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_twin_push_from_another_connection_is_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(a_twin_push_advances_the_reported_version, setup, teardown),
    cmocka_unit_test_setup_teardown(set_reported_handler_rejects_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        patch_reported_if_match_sends_the_given_version, setup, teardown),
    cmocka_unit_test_setup_teardown(
        get_with_options_encodes_the_selector_and_filters, setup, teardown),
    cmocka_unit_test_setup_teardown(get_with_options_rejects_invalid_arguments, setup, teardown),
    cmocka_unit_test_setup_teardown(the_default_get_options_request_both_sections, setup, teardown),
    cmocka_unit_test_setup_teardown(an_unanswered_get_times_out_without_a_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_patch_times_out_and_frees_its_slot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unanswered_snapshot_is_re_requested_by_the_next_gap, setup, teardown),
    cmocka_unit_test_setup_teardown(
        set_request_timeout_and_do_work_reject_a_null_client, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_end_resends_the_snapshot_on_the_next_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_snapshot_expired_before_connected_is_replaced, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_session_ended_for_a_provisioning_session_resends_the_snapshot_after_reconnect,
        setup,
        teardown),
    cmocka_unit_test_setup_teardown(
        concurrent_get_and_patch_correlate_independently, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_reconnect_reseeds_the_versions_from_the_new_birth_ack, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_pending_get_is_sent_again_on_the_next_session, setup, teardown),
    cmocka_unit_test_setup_teardown(
        every_pending_get_is_sent_again_not_just_the_first, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_get_made_while_disconnected_is_sent_once_connected, setup, teardown),
    cmocka_unit_test_setup_teardown(a_request_times_out_without_the_twin_do_work, setup, teardown),
    cmocka_unit_test_setup_teardown(a_patch_while_disconnected_is_refused, setup, teardown),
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
        a_snapshot_refused_during_another_call_is_issued_on_a_later_tick, setup, teardown),
    cmocka_unit_test_setup_teardown(a_pending_patch_is_failed_with_no_verdict, setup, teardown),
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
