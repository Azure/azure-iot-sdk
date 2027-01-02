// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* Paho adapter: what happens to a non-extractable key reference when connect()
 * gives up part way through (D8).
 *
 * az_iot_paho_key_custody_prepare() takes custody of a private key BEFORE the
 * adapter builds anything else, and on a token-backed credential that custody
 * is a reference file on disk. Every path out of connect() after that point
 * therefore has to release it; one that does not leaves the file behind until
 * the next connect or destroy. Nothing about that is visible in the return
 * code, so each case here drives connect() to one specific failure and then
 * looks for the file.
 *
 * The suite compiles az_iot_mqtt_paho.c directly against two doubles -- see
 * mock_paho_async.h and fake_paho_key_custody.h for why neither the real Paho
 * nor the real custody module can produce these situations on a machine with no
 * PKCS#11 token. */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include "azure/iot/adapters/az_iot_adapter_paho.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"

#include "fake_paho_key_custody.h"
#include "mock_paho_async.h"

/* ------------------------------------------------------------------------- */
/* malloc fault injection                                                     */
/*                                                                            */
/* The one early return in connect() that no mock can reach is the allocation  */
/* failure for server_uri / client_id: both inputs are already validated       */
/* non-NULL, so only malloc itself can send it there. --wrap is a GNU ld /     */
/* lld feature, so the case is registered only where the build system could    */
/* ask for it.                                                                 */
/* ------------------------------------------------------------------------- */
#if defined(AZ_IOT_TEST_WRAP_MALLOC)

static void track_block(void* p, size_t size);
void* __real_malloc(size_t size);
void* __wrap_malloc(size_t size);

/* -1 disables injection; otherwise the number of allocations still to be let
 * through before one is failed. */
static int s_malloc_countdown = -1;

void* __wrap_malloc(size_t size)
{
  if (s_malloc_countdown >= 0)
  {
    if (s_malloc_countdown == 0)
    {
      s_malloc_countdown = -1;
      return NULL;
    }
    --s_malloc_countdown;
  }
  void* const p = __real_malloc(size);
  track_block(p, size);
  return p;
}

/* calloc() fails with malloc(), from the same countdown: the adapter allocates its events with it.
 */
void* __real_calloc(size_t count, size_t size);
void* __wrap_calloc(size_t count, size_t size);

void* __wrap_calloc(size_t count, size_t size)
{
  if (s_malloc_countdown >= 0)
  {
    if (s_malloc_countdown == 0)
    {
      s_malloc_countdown = -1;
      return NULL;
    }
    --s_malloc_countdown;
  }
  return __real_calloc(count, size);
}

/* Freed proxy credentials: malloc records each block while tracking is on; free
 * reports a block that still holds s_secret. */
void __real_free(void* p);
void __wrap_free(void* p);

#define TRACKED_MAX 64
static struct
{
  void* p;
  size_t size;
} s_tracked[TRACKED_MAX];
static bool s_tracking;
static const char* s_secret;
static int s_secret_freed;

static void track_block(void* p, size_t size)
{
  for (size_t i = 0; s_tracking && p != NULL && i < TRACKED_MAX; i++)
  {
    if (s_tracked[i].p == NULL)
    {
      s_tracked[i].p = p;
      s_tracked[i].size = size;
      return;
    }
  }
}

void __wrap_free(void* p)
{
  for (size_t i = 0; p != NULL && i < TRACKED_MAX; i++)
  {
    if (s_tracked[i].p == p)
    {
      size_t const n = strlen(s_secret);
      for (size_t off = 0; off + n <= s_tracked[i].size; off++)
      {
        if (memcmp((const char*)p + off, s_secret, n) == 0)
        {
          s_secret_freed++;
          break;
        }
      }
      s_tracked[i].p = NULL;
      break;
    }
  }
  __real_free(p);
}
static void fail_malloc_after(int allowed) { s_malloc_countdown = allowed; }
static void stop_failing_malloc(void) { s_malloc_countdown = -1; }
/* Whether the allocation fail_malloc_after() set up to fail is still to come. */
static bool malloc_failure_pending(void) { return s_malloc_countdown == 0; }

#endif /* AZ_IOT_TEST_WRAP_MALLOC */

/* ------------------------------------------------------------------------- */
/* fixture                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct
{
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  az_iot_mqtt_client* client;
} fixture;

/** @brief Builds a @p version client in @p workspace with the Paho adapter. */
static az_iot_mqtt_client* build_client(
    az_iot_mqtt_version version,
    uint8_t* workspace,
    size_t workspace_size)
{
  /* Paho sizes its own buffers: the limits only have to be valid. */
  static const az_iot_mqtt_limits limits = { 1024, 1024, 4, 0, 0 };
  az_iot_mqtt_client* client = NULL;
  assert_int_equal(
      az_iot_paho_get_adapter()->init(version, &limits, workspace, workspace_size, &client),
      AZ_IOT_OK);
  return client;
}

static int setup(void** state)
{
  mock_paho_reset();
  fake_custody_reset();

  fixture* fx = (fixture*)calloc(1, sizeof(fixture));
  assert_non_null(fx);
  fx->client = build_client(AZ_IOT_MQTT_VERSION_3_1_1, fx->workspace, sizeof(fx->workspace));
  *state = fx;
  return 0;
}

static int teardown(void** state)
{
  fixture* fx = (fixture*)*state;
  if (fx)
  {
    if (fx->client)
    {
      fx->client->iface->destroy(fx->client);
    }
    free(fx);
  }
  fake_custody_reset();
  return 0;
}

/* A credential the adapter must route through key custody: a URI plus the
 * provider that owns it, and no readable key file anywhere. */
static void custody_connect_options(az_iot_mqtt_connect_options* opts)
{
  memset(opts, 0, sizeof(*opts));
  opts->host = "broker.invalid";
  opts->port = 8883;
  opts->client_id = "ut-device";
  opts->tls.client_cert_path = "/dev/null/device.pem";
  opts->tls.client_key_uri = "pkcs11:object=device-key;type=private";
  opts->tls.crypto_engine_id = "pkcs11";
  opts->tls.use_tls = true;
}

/* Drive connect() once with a custody credential and hand back what it
 * returned, having first checked that custody really was taken -- otherwise a
 * case could "pass" because there was never a file to leak. */
static az_iot_result connect_with_custody(fixture* fx)
{
  az_iot_mqtt_connect_options opts;
  custody_connect_options(&opts);
  int before = fake_custody_prepare_calls();
  az_iot_result rc = fx->client->iface->connect(fx->client, &opts);
  assert_int_equal(fake_custody_prepare_calls(), before + 1);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* the early returns after prepare()                                          */
/* ------------------------------------------------------------------------- */

/* Nothing was taken, so nothing has to be given back, and the caller sees the
 * reason custody failed rather than a generic MQTT error. */
static void a_refused_key_reference_fails_the_connect(void** state)
{
  fixture* fx = (fixture*)*state;
  fake_custody_set_prepare_result(AZ_IOT_ERR_NOT_SUPPORTED);

  assert_int_equal(connect_with_custody(fx), AZ_IOT_ERR_NOT_SUPPORTED);
  assert_null(fake_custody_reference_path());
  assert_int_equal(mock_paho_create_calls(), 0);
}

static void a_create_failure_releases_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;
  mock_paho_set_create_rc(MQTTASYNC_FAILURE);

  assert_int_equal(connect_with_custody(fx), AZ_IOT_ERR_MQTT);
  assert_non_null(fake_custody_reference_path());
  assert_false(fake_custody_reference_file_exists());
}

static void a_set_callbacks_failure_releases_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;
  mock_paho_set_set_callbacks_rc(MQTTASYNC_FAILURE);

  assert_int_equal(connect_with_custody(fx), AZ_IOT_ERR_MQTT);
  assert_non_null(fake_custody_reference_path());
  assert_false(fake_custody_reference_file_exists());
}

static void a_set_disconnected_failure_releases_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;
  mock_paho_set_set_disconnected_rc(MQTTASYNC_FAILURE);

  assert_int_equal(connect_with_custody(fx), AZ_IOT_ERR_MQTT);
  assert_non_null(fake_custody_reference_path());
  assert_false(fake_custody_reference_file_exists());
}

static void a_connect_failure_releases_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;
  mock_paho_set_connect_rc(MQTTASYNC_FAILURE);

  assert_int_equal(connect_with_custody(fx), AZ_IOT_ERR_MQTT);
  assert_int_equal(mock_paho_connect_calls(), 1);
  assert_non_null(fake_custody_reference_path());
  assert_false(fake_custody_reference_file_exists());
}

#if defined(AZ_IOT_TEST_WRAP_MALLOC)
/* The allocation failure between prepare() and the Paho handle. One allocation
 * is let through -- the double's own copy of the reference path -- and the next,
 * which is the adapter's server_uri, fails. */
static void an_allocation_failure_releases_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;

  fail_malloc_after(1);
  az_iot_result rc = connect_with_custody(fx);
  stop_failing_malloc();

  assert_int_equal(rc, AZ_IOT_ERR_OUT_OF_MEMORY);
  assert_int_equal(mock_paho_create_calls(), 0);
  assert_non_null(fake_custody_reference_path());
  assert_false(fake_custody_reference_file_exists());
}
#endif

/* ------------------------------------------------------------------------- */
/* the paths that must NOT release                                            */
/* ------------------------------------------------------------------------- */

/* MQTTAsync_connect is asynchronous: Paho opens the TLS session on its own
 * thread afterwards and reads the key file then. Releasing on the success path
 * would delete the file out from under the handshake -- so an accepted connect
 * must leave it in place. */
static void an_accepted_connect_keeps_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;

  assert_int_equal(connect_with_custody(fx), AZ_IOT_OK);
  assert_true(fake_custody_reference_file_exists());
}

/* ...and it is released at the next connect, so a reconnecting client does not
 * accumulate one reference file per attempt. */
static void reconnecting_replaces_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;

  assert_int_equal(connect_with_custody(fx), AZ_IOT_OK);
  const char* first = fake_custody_reference_path();
  assert_non_null(first);
  char kept[512];
  snprintf(kept, sizeof(kept), "%s", first);

  assert_int_equal(connect_with_custody(fx), AZ_IOT_OK);
  const char* second = fake_custody_reference_path();
  assert_non_null(second);
  assert_string_not_equal(kept, second);

  FILE* stale = fopen(kept, "rb");
  assert_null(stale);
  assert_true(fake_custody_reference_file_exists());
}

/* ...and at destroy, which is the only other place it can go. */
static void destroy_releases_the_key_reference(void** state)
{
  fixture* fx = (fixture*)*state;

  assert_int_equal(connect_with_custody(fx), AZ_IOT_OK);
  assert_true(fake_custody_reference_file_exists());

  fx->client->iface->destroy(fx->client);
  fx->client = NULL; /* teardown must not destroy it twice */

  assert_false(fake_custody_reference_file_exists());
}

/* A credential with no key reference at all still goes through prepare() and
 * release(), and must come out with the caller's own key path and no temporary
 * file. This is the ordinary PEM connect, which the custody work must not have
 * changed. */
static void a_plain_credential_takes_no_custody(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.tls.client_cert_path = "/dev/null/device.pem";
  opts.tls.client_key_path = "/dev/null/device.key";
  opts.tls.use_tls = true;

  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);
  assert_int_equal(fake_custody_prepare_calls(), 1);
  assert_null(fake_custody_reference_path());
}

/* Paho has no PSA key route: the connect fails before custody or a socket. */
static void a_psa_client_key_is_not_supported(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.tls.client_cert_path = "/dev/null/device.pem";
  opts.tls.client_key_psa_id = 0x7FFF0001u;

  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_ERR_NOT_SUPPORTED);
  assert_int_equal(fake_custody_prepare_calls(), 0);
}

/* ------------------------------------------------------------------------- */
/* server certificate validation                                              */
/* ------------------------------------------------------------------------- */

/* Validation is a property of the client, not a caller policy. There is no
 * field that can ask for an unverified session any more, so the case to pin is
 * the one that used to produce one: TLS selected purely by credential material,
 * with every byte of tls left at its zero default. The session must still be
 * verified -- chain (enableServerCertAuth) AND hostname (verify).
 *
 * This is the case that mattered, because the slot now called use_tls used to
 * be verify_server, and false is what a zero-initialized
 * az_iot_mqtt_connect_options holds -- so "forgot to set it" and "asked for it
 * to be off" were the same bytes, and both yielded an unverified connection. */
static void server_validation_cannot_be_switched_off(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.tls.client_cert_path = "/dev/null/device.pem";
  opts.tls.client_key_path = "/dev/null/device.key";
  /* use_tls deliberately left false: the certificate selects TLS, and nothing
   * here consents to validation. */

  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);

  assert_true(mock_paho_last_connect_had_ssl());
  assert_int_equal(mock_paho_last_enable_server_cert_auth(), 1);
  assert_int_equal(mock_paho_last_verify(), 1);
}

/* The same for a custody credential, which is the connect shape this change
 * introduced: it reaches the TLS branch through the key reference rather than
 * through a certificate path. */
static void a_custody_connect_verifies_the_server(void** state)
{
  fixture* fx = (fixture*)*state;

  assert_int_equal(connect_with_custody(fx), AZ_IOT_OK);

  assert_true(mock_paho_last_connect_had_ssl());
  assert_int_equal(mock_paho_last_enable_server_cert_auth(), 1);
  assert_int_equal(mock_paho_last_verify(), 1);
}

/* A key reference alone must select TLS. Without it the adapter would build a
 * tcp:// URI and connect in the clear with the very credential that exists
 * because the key must never be exposed -- and the key reference would be
 * handed to a session that never uses it. */
static void a_key_reference_alone_selects_tls(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.tls.client_key_uri = "pkcs11:object=device-key;type=private";
  opts.tls.crypto_engine_id = "pkcs11";
  /* No certificate, no CA, no use_tls: the key reference is the only
   * thing asking for TLS. */

  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);

  const char* uri = mock_paho_last_server_uri();
  assert_non_null(uri);
  assert_int_equal(strncmp(uri, "ssl://", 6), 0);
  assert_true(mock_paho_last_connect_had_ssl());
  assert_int_equal(mock_paho_last_enable_server_cert_auth(), 1);
  assert_int_equal(mock_paho_last_verify(), 1);

  /* ...and the reference file, not the caller's NULL client_key_path, is what
   * the TLS stack was pointed at. */
  const char* key = mock_paho_last_private_key();
  assert_non_null(key);
  assert_string_equal(key, fake_custody_reference_path());
}

/* A connection with no TLS material at all stays plaintext, and carries no SSL
 * options to verify anything with. The verification rule above must not have
 * turned every connect into a TLS connect. */
static void a_plaintext_connect_stays_plaintext(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 1883;
  opts.client_id = "ut-device";

  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);

  const char* uri = mock_paho_last_server_uri();
  assert_non_null(uri);
  assert_int_equal(strncmp(uri, "tcp://", 6), 0);
  assert_false(mock_paho_last_connect_had_ssl());
}

/* ------------------------------------------------------------------------- */
/* client-initiated disconnect completion                                     */
/*                                                                            */
/* Paho reports a disconnect the PEER caused through connectionLost() and the  */
/* v5 disconnected() callback, but reports the one the application asked for   */
/* only through the completion callbacks passed to MQTTAsync_disconnect. With  */
/* none supplied the event never arrived and a caller waiting for the session  */
/* to settle waited forever.                                                   */
/* ------------------------------------------------------------------------- */

/* Collects the events the adapter raises. */
typedef struct
{
  int disconnected;
  az_iot_result last_status;
} evt_sink;

static void on_evt(const az_iot_mqtt_event* e, void* ctx)
{
  evt_sink* s = (evt_sink*)ctx;
  if (e->kind == AZ_IOT_MQTT_EVT_DISCONNECTED)
  {
    s->disconnected++;
    s->last_status = e->status;
  }
}

/* Connect, disconnect, and drain whatever the adapter queued. */
static void connect_then_disconnect(fixture* fx, evt_sink* sink, az_iot_result* disc_rc)
{
  fx->client->iface->set_inbound_cb(fx->client, on_evt, sink);

  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.tls.client_cert_path = "/dev/null/device.pem";
  opts.tls.client_key_path = "/dev/null/device.key";
  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);

  *disc_rc = fx->client->iface->disconnect(fx->client);
  for (int i = 0; i < 20 && sink->disconnected == 0; ++i)
  {
    (void)fx->client->iface->process_loop(fx->client, 1);
  }
}

/* A connection the client did not close is reported with an error, not AZ_IOT_OK, so it
 * cannot be taken for the completion of a requested disconnect. */
static void a_lost_connection_reports_an_error(void** state)
{
  fixture* fx = (fixture*)*state;
  evt_sink sink = { 0 };
  fx->client->iface->set_inbound_cb(fx->client, on_evt, &sink);
  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.tls.client_cert_path = "/dev/null/device.pem";
  opts.tls.client_key_path = "/dev/null/device.key";
  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);

  MQTTAsync_connectionLost* lost = mock_paho_connection_lost();
  assert_non_null(lost);
  lost(mock_paho_callback_context(), NULL);
  for (int i = 0; i < 20 && sink.disconnected == 0; ++i)
  {
    (void)fx->client->iface->process_loop(fx->client, 1);
  }
  assert_int_equal(sink.disconnected, 1);
  assert_int_equal(sink.last_status, AZ_IOT_ERR_NOT_CONNECTED);
}

/* The completion of a disconnect the application asked for is reported. */
static void a_client_initiated_disconnect_reports_disconnected(void** state)
{
  fixture* fx = (fixture*)*state;
  evt_sink sink = { 0 };
  az_iot_result rc = AZ_IOT_OK;

  connect_then_disconnect(fx, &sink, &rc);

  assert_int_equal(rc, AZ_IOT_OK);
  assert_int_equal(mock_paho_disconnect_calls(), 1);
  /* Without callbacks and a context the real client reports this to nobody. */
  assert_true(mock_paho_disconnect_had_callbacks());
  assert_int_equal(sink.disconnected, 1);
  assert_int_equal(sink.last_status, AZ_IOT_OK);
}

/* Same on MQTT v5. Only the v3 completion callbacks are set, which is correct:
 * for a DISCONNECT command Paho calls onSuccess when it is set and falls back
 * to onSuccess5 only when it is not, so one pair serves both versions. This
 * pins that, because setting the wrong pair fails silently -- the disconnect
 * still succeeds and the event simply never arrives. */
static void a_v5_client_initiated_disconnect_reports_disconnected(void** state)
{
  (void)state;
  mock_paho_reset();
  fake_custody_reset();

  fixture local;
  memset(&local, 0, sizeof(local));
  local.client = build_client(AZ_IOT_MQTT_VERSION_5, local.workspace, sizeof(local.workspace));

  evt_sink sink = { 0 };
  az_iot_result rc = AZ_IOT_OK;
  connect_then_disconnect(&local, &sink, &rc);

  assert_int_equal(rc, AZ_IOT_OK);
  assert_true(mock_paho_disconnect_had_callbacks());
  assert_int_equal(sink.disconnected, 1);

  local.client->iface->destroy(local.client);
}

/* A disconnect that completes with a FAILURE still ends the session, so it is
 * still DISCONNECTED -- but it carries the error. The core surfaces
 * evt->status as the reason the connection ended, so reporting AZ_IOT_OK here
 * would tell the application the opposite of what happened. */
static void a_failed_disconnect_completion_carries_the_error(void** state)
{
  fixture* fx = (fixture*)*state;
  mock_paho_set_disconnect_completion(false);

  evt_sink sink = { 0 };
  az_iot_result rc = AZ_IOT_OK;
  connect_then_disconnect(fx, &sink, &rc);

  assert_int_equal(sink.disconnected, 1);
  assert_int_equal(sink.last_status, AZ_IOT_ERR_MQTT);
}

/* A refused MQTTAsync_disconnect runs no completion callback at all, so the
 * adapter has to raise the event itself -- otherwise this is the one path that
 * still hangs. */
static void a_refused_disconnect_still_reports_disconnected(void** state)
{
  fixture* fx = (fixture*)*state;
  mock_paho_set_disconnect_rc(MQTTASYNC_FAILURE);

  evt_sink sink = { 0 };
  az_iot_result rc = AZ_IOT_OK;
  connect_then_disconnect(fx, &sink, &rc);

  assert_int_equal(rc, AZ_IOT_ERR_MQTT);
  assert_int_equal(sink.disconnected, 1);
  assert_int_equal(sink.last_status, AZ_IOT_ERR_MQTT);
}

#if defined(AZ_IOT_TEST_WRAP_MALLOC)
/* The proxy URI holds the Basic credential: a reconnect that replaces it and the
 * destroy that releases it free it only after wiping it. */
static void proxy_credentials_are_wiped_before_they_are_freed(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.proxy.host = "proxy.invalid";
  opts.proxy.username = "proxy-user";
  opts.proxy.password = "proxy-secret-pw";

  memset(s_tracked, 0, sizeof(s_tracked));
  s_secret = opts.proxy.password;
  s_secret_freed = 0;
  s_tracking = true;
  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);
  assert_int_equal(fx->client->iface->connect(fx->client, &opts), AZ_IOT_OK);
  fx->client->iface->destroy(fx->client);
  fx->client = NULL;
  s_tracking = false;

  assert_int_equal(s_secret_freed, 0);
}
#endif

/* ------------------------------------------------------------------------- */
/* Publish completions                                                        */
/* ------------------------------------------------------------------------- */

/* Keeps the last PUBLISH_ACK the adapter raises. */
typedef struct
{
  int count;
  az_iot_mqtt_event last;
} puback_sink;

static void on_puback(const az_iot_mqtt_event* e, void* ctx)
{
  puback_sink* s = (puback_sink*)ctx;
  if (e->kind == AZ_IOT_MQTT_EVT_PUBLISH_ACK)
  {
    s->count++;
    s->last = *e;
  }
}

/** @brief A @p version client in @p workspace, connected, reporting to @p sink. */
static az_iot_mqtt_client* connect_publishing_client(
    az_iot_mqtt_version version,
    uint8_t* workspace,
    size_t workspace_size,
    puback_sink* sink)
{
  az_iot_mqtt_client* client = build_client(version, workspace, workspace_size);
  client->iface->set_inbound_cb(client, on_puback, sink);
  az_iot_mqtt_connect_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.host = "broker.invalid";
  opts.port = 8883;
  opts.client_id = "ut-device";
  opts.tls.client_cert_path = "/dev/null/device.pem";
  opts.tls.client_key_path = "/dev/null/device.key";
  assert_int_equal(client->iface->connect(client, &opts), AZ_IOT_OK);
  return client;
}

/** @brief Publishes one QoS 1 message on @p client; returns what publish() returned. */
static az_iot_result publish_one(az_iot_mqtt_client* client, uint16_t* packet_id)
{
  az_iot_mqtt_message msg;
  memset(&msg, 0, sizeof(msg));
  msg.topic = "devices/ut-device/messages/events/";
  msg.qos = AZ_IOT_MQTT_QOS_1;
  return client->iface->publish(client, &msg, packet_id);
}

/** @brief A @p version client, connected, with one QoS 1 publish sent as *packet_id. */
static az_iot_mqtt_client* publish_on_a_client(
    az_iot_mqtt_version version,
    uint8_t* workspace,
    size_t workspace_size,
    puback_sink* sink,
    uint16_t* packet_id)
{
  az_iot_mqtt_client* client = connect_publishing_client(version, workspace, workspace_size, sink);
  /* A first publish, so the one under test does not get the first token. */
  uint16_t other_packet_id = 0;
  assert_int_equal(publish_one(client, &other_packet_id), AZ_IOT_OK);
  assert_int_equal(publish_one(client, packet_id), AZ_IOT_OK);
  assert_int_not_equal(*packet_id, 0);
  assert_int_not_equal(*packet_id, other_packet_id);
  return client;
}

/** @brief Drains the adapter's queue until a PUBLISH_ACK arrives. */
static void wait_for_puback(az_iot_mqtt_client* client, puback_sink* sink)
{
  for (int i = 0; i < 20 && sink->count == 0; ++i)
  {
    (void)client->iface->process_loop(client, 1);
  }
  assert_int_equal(sink->count, 1);
}

/* A publish whose write failed: Paho 1.3.16 leaves reasonCode and properties uninitialized
 * (MQTTAsync_writeComplete()). They are not read: an ERR_MQTT failure with no protocol code. */
static void a_v5_publish_write_failure_ignores_its_uninitialized_reason_code(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink sink = { 0 };
  uint16_t packet_id = 0;
  az_iot_mqtt_client* client
      = publish_on_a_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &sink, &packet_id);

  const MQTTAsync_responseOptions* resp = mock_paho_last_send_response();
  MQTTAsync_failureData5 data;
  memset(&data, 0x5A, sizeof(data)); /* stack garbage, as Paho leaves it: reasonCode >= 0x80 */
  data.token = packet_id;
  data.code = -1;
  data.message = NULL;
  data.packet_type = 3; /* PUBLISH */
  resp->onFailure5(resp->context, &data);
  wait_for_puback(client, &sink);
  assert_int_equal(sink.last.packet_id, packet_id);
  assert_int_equal(sink.last.status, AZ_IOT_ERR_MQTT);
  assert_int_equal(sink.last.protocol_code, 0);
  assert_int_equal(sink.last.reason_string_len, 0);

  client->iface->destroy(client);
}

/* A PUBACK refusal keeps its reason code. */
static void a_v5_puback_refusal_keeps_its_reason_code(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink sink = { 0 };
  uint16_t packet_id = 0;
  az_iot_mqtt_client* client
      = publish_on_a_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &sink, &packet_id);

  const MQTTAsync_responseOptions* resp = mock_paho_last_send_response();
  MQTTAsync_failureData5 data = MQTTAsync_failureData5_initializer;
  data.token = packet_id;
  data.reasonCode = MQTTREASONCODE_NOT_AUTHORIZED;
  resp->onFailure5(resp->context, &data);
  wait_for_puback(client, &sink);
  assert_int_equal(sink.last.packet_id, packet_id);
  assert_int_not_equal(sink.last.status, AZ_IOT_OK);
  assert_int_equal(sink.last.protocol_code, MQTTREASONCODE_NOT_AUTHORIZED);

  client->iface->destroy(client);
}

/* Paho 1.3.16 reports a PUBLISH it failed to write with token 0 (MQTTAsync_processCommand()):
 * the event still names the publish, from the adapter's own context. */
static void a_v5_publish_whose_write_failed_reports_its_packet_id(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink sink = { 0 };
  uint16_t packet_id = 0;
  az_iot_mqtt_client* client
      = publish_on_a_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &sink, &packet_id);

  const MQTTAsync_responseOptions* resp = mock_paho_last_send_response();
  MQTTAsync_failureData5 data = MQTTAsync_failureData5_initializer;
  data.code = MQTTASYNC_FAILURE; /* SOCKET_ERROR */
  resp->onFailure5(resp->context, &data);
  wait_for_puback(client, &sink);
  assert_int_equal(sink.last.packet_id, packet_id);
  assert_int_equal(sink.last.status, AZ_IOT_ERR_MQTT);
  assert_int_equal(sink.last.protocol_code, 0);
  assert_int_equal(sink.last.transport_code, MQTTASYNC_FAILURE);

  client->iface->destroy(client);
}

static void a_v3_publish_whose_write_failed_reports_its_packet_id(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink sink = { 0 };
  uint16_t packet_id = 0;
  az_iot_mqtt_client* client = publish_on_a_client(
      AZ_IOT_MQTT_VERSION_3_1_1, workspace, sizeof(workspace), &sink, &packet_id);

  const MQTTAsync_responseOptions* resp = mock_paho_last_send_response();
  assert_non_null(resp->onFailure);
  MQTTAsync_failureData data;
  memset(&data, 0, sizeof(data));
  data.code = MQTTASYNC_FAILURE; /* SOCKET_ERROR, token 0 */
  resp->onFailure(resp->context, &data);
  wait_for_puback(client, &sink);
  assert_int_equal(sink.last.packet_id, packet_id);
  assert_int_equal(sink.last.status, AZ_IOT_ERR_MQTT);
  assert_int_equal(sink.last.transport_code, MQTTASYNC_FAILURE);

  client->iface->destroy(client);
}

/* A PUBACK reports the publish it acknowledges, on both versions. */
static void a_puback_reports_its_packet_id(void** state)
{
  (void)state;
  static const az_iot_mqtt_version versions[]
      = { AZ_IOT_MQTT_VERSION_3_1_1, AZ_IOT_MQTT_VERSION_5 };
  for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); ++i)
  {
    mock_paho_reset();
    uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
    puback_sink sink = { 0 };
    uint16_t packet_id = 0;
    az_iot_mqtt_client* client
        = publish_on_a_client(versions[i], workspace, sizeof(workspace), &sink, &packet_id);

    const MQTTAsync_responseOptions* resp = mock_paho_last_send_response();
    if (versions[i] == AZ_IOT_MQTT_VERSION_5)
    {
      MQTTAsync_successData5 data = MQTTAsync_successData5_initializer;
      data.token = packet_id;
      resp->onSuccess5(resp->context, &data);
    }
    else
    {
      MQTTAsync_successData data;
      memset(&data, 0, sizeof(data));
      data.token = packet_id;
      resp->onSuccess(resp->context, &data);
    }
    wait_for_puback(client, &sink);
    assert_int_equal(sink.last.packet_id, packet_id);
    assert_int_equal(sink.last.status, AZ_IOT_OK);

    client->iface->destroy(client);
  }
}

/* A publish Paho refuses runs no callback: publish() reports it and keeps nothing. */
static void a_refused_publish_reports_an_error_and_no_event(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink sink = { 0 };
  az_iot_mqtt_client* client
      = connect_publishing_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &sink);

  mock_paho_set_send_rc(MQTTASYNC_DISCONNECTED);
  uint16_t packet_id = 0;
  assert_int_equal(publish_one(client, &packet_id), AZ_IOT_ERR_MQTT);
  assert_int_equal(mock_paho_send_calls(), 1);
  (void)client->iface->process_loop(client, 1);
  assert_int_equal(sink.count, 0);

  client->iface->destroy(client);
}

/* A refused subscribe or unsubscribe says whether to wait for the next session (NOT_CONNECTED) or
 * try again soon (BUSY); the registry gives an UNSUBSCRIBE up only on other errors. */
static void a_refused_subscribe_or_unsubscribe_says_whether_to_retry(void** state)
{
  (void)state;
  static const struct
  {
    int paho_rc;
    az_iot_result expected;
  } cases[] = {
    { MQTTASYNC_SUCCESS, AZ_IOT_OK },
    { MQTTASYNC_DISCONNECTED, AZ_IOT_ERR_NOT_CONNECTED },
    { MQTTASYNC_NO_MORE_MSGIDS, AZ_IOT_ERR_BUSY },
    { MQTTASYNC_MAX_BUFFERED_MESSAGES, AZ_IOT_ERR_BUSY },
    { MQTTASYNC_FAILURE, AZ_IOT_ERR_MQTT },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    mock_paho_reset();
    uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
    puback_sink sink = { 0 };
    az_iot_mqtt_client* client
        = connect_publishing_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &sink);
    mock_paho_set_request_rc(cases[i].paho_rc);
    uint16_t packet_id = 0;
    assert_int_equal(
        client->iface->subscribe(client, "app/#", AZ_IOT_MQTT_QOS_1, 0, &packet_id),
        cases[i].expected);
    assert_int_equal(client->iface->unsubscribe(client, "app/#", &packet_id), cases[i].expected);
    client->iface->destroy(client);
  }
}

/* Keeps the last UNSUBSCRIBE_ACK the adapter raises. */
static void on_unsuback(const az_iot_mqtt_event* e, void* ctx)
{
  puback_sink* s = (puback_sink*)ctx;
  if (e->kind == AZ_IOT_MQTT_EVT_UNSUBSCRIBE_ACK)
  {
    s->count++;
    s->last = *e;
  }
}

/* An UNSUBACK the broker refused is reported as one by status, which the core acts on: its reason
 * code is diagnostics only. */
static void an_unsuback_reason_code_is_classified_in_its_status(void** state)
{
  (void)state;
  static const struct
  {
    int reason_code;
    az_iot_result expected;
  } cases[] = {
    { MQTTREASONCODE_SUCCESS, AZ_IOT_OK },
    { MQTTREASONCODE_NO_SUBSCRIPTION_FOUND, AZ_IOT_OK },
    { MQTTREASONCODE_UNSPECIFIED_ERROR, AZ_IOT_ERR_SUBSCRIPTION_REFUSED },
    { MQTTREASONCODE_NOT_AUTHORIZED, AZ_IOT_ERR_SUBSCRIPTION_REFUSED },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    mock_paho_reset();
    uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
    puback_sink sink = { 0 };
    az_iot_mqtt_client* client
        = connect_publishing_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &sink);
    client->iface->set_inbound_cb(client, on_unsuback, &sink);
    uint16_t packet_id = 0;
    assert_int_equal(client->iface->unsubscribe(client, "app/#", &packet_id), AZ_IOT_OK);

    const MQTTAsync_responseOptions* resp = mock_paho_last_unsubscribe_response();
    MQTTAsync_successData5 data = MQTTAsync_successData5_initializer;
    data.reasonCode = (enum MQTTReasonCodes)cases[i].reason_code;
    resp->onSuccess5(resp->context, &data);
    for (int j = 0; j < 20 && sink.count == 0; ++j)
    {
      (void)client->iface->process_loop(client, 1);
    }
    assert_int_equal(sink.count, 1);
    assert_int_equal(sink.last.status, cases[i].expected);
    assert_int_equal(sink.last.protocol_code, cases[i].reason_code);
    client->iface->destroy(client);
  }
}

/* A completion still queued when the client is destroyed is freed with it (leak-checked). */
static void a_completion_queued_at_destroy_is_freed(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink sink = { 0 };
  uint16_t packet_id = 0;
  az_iot_mqtt_client* client
      = publish_on_a_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &sink, &packet_id);

  const MQTTAsync_responseOptions* resp = mock_paho_last_send_response();
  MQTTAsync_failureData5 data = MQTTAsync_failureData5_initializer;
  data.code = MQTTASYNC_FAILURE;
  resp->onFailure5(resp->context, &data);

  client->iface->destroy(client);
  assert_int_equal(sink.count, 0);
}

#if defined(AZ_IOT_TEST_WRAP_MALLOC)
/* The publish's completion event cannot be allocated: nothing is sent. */
static void a_publish_without_memory_for_its_completion_is_not_sent(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink sink = { 0 };
  az_iot_mqtt_client* client
      = connect_publishing_client(AZ_IOT_MQTT_VERSION_3_1_1, workspace, sizeof(workspace), &sink);

  fail_malloc_after(0);
  uint16_t packet_id = 0;
  az_iot_result const rc = publish_one(client, &packet_id);
  stop_failing_malloc();
  assert_int_equal(rc, AZ_IOT_ERR_OUT_OF_MEMORY);
  assert_int_equal(mock_paho_send_calls(), 0);

  client->iface->destroy(client);
}

/** @brief The inbound messages delivered, with the v5 fields that are heap copies. */
typedef struct
{
  int messages;
  bool complete;
} message_sink;

static void on_message(const az_iot_mqtt_event* e, void* ctx)
{
  message_sink* s = (message_sink*)ctx;
  if (e->kind == AZ_IOT_MQTT_EVT_MESSAGE)
  {
    s->messages++;
    const az_iot_mqtt_message* m = e->message;
    s->complete = m->topic != NULL && strcmp(m->topic, "t/1") == 0 && m->payload_len == 2
        && m->content_type != NULL && strcmp(m->content_type, "ct") == 0
        && m->response_topic != NULL && strcmp(m->response_topic, "reply") == 0
        && m->correlation_data_len == 2;
  }
}

/* No inbound message is delivered without one of its copies: the callback returns 0, which makes
 * Paho keep the message and deliver it again, and the second delivery is complete. Allocations: 0
 * the event, 1 the topic, 2 the payload, 3 Content Type, 4 Response Topic, 5 Correlation Data. */
static void an_inbound_message_without_memory_for_a_copy_is_delivered_again(void** state)
{
  (void)state;
  mock_paho_reset();
  uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
  puback_sink unused = { 0 };
  az_iot_mqtt_client* client
      = connect_publishing_client(AZ_IOT_MQTT_VERSION_5, workspace, sizeof(workspace), &unused);
  message_sink sink = { 0 };
  client->iface->set_inbound_cb(client, on_message, &sink);

  char content_type[] = "ct";
  char response_topic[] = "reply";
  char correlation_data[] = "cd";
  MQTTProperty props[3];
  memset(props, 0, sizeof(props));
  props[0].identifier = MQTTPROPERTY_CODE_CONTENT_TYPE;
  props[0].value.data.data = content_type;
  props[0].value.data.len = 2;
  props[1].identifier = MQTTPROPERTY_CODE_RESPONSE_TOPIC;
  props[1].value.data.data = response_topic;
  props[1].value.data.len = 5;
  props[2].identifier = MQTTPROPERTY_CODE_CORRELATION_DATA;
  props[2].value.data.data = correlation_data;
  props[2].value.data.len = 2;
  static const MQTTAsync_message initializer = MQTTAsync_message_initializer;
  MQTTAsync_messageArrived* arrived = mock_paho_message_arrived();

  for (int fail_at = 0; fail_at < 6; ++fail_at)
  {
    MQTTAsync_message* msg = (MQTTAsync_message*)malloc(sizeof(*msg));
    assert_non_null(msg);
    *msg = initializer;
    msg->payload = (void*)(uintptr_t) "pl";
    msg->payloadlen = 2;
    msg->properties.count = 3;
    msg->properties.max_count = 3;
    msg->properties.array = props;
    memset(&sink, 0, sizeof(sink));

    fail_malloc_after(fail_at);
    int const handled = arrived(mock_paho_callback_context(), (char*)(uintptr_t) "t/1", 3, msg);
    stop_failing_malloc();
    assert_int_equal(handled, 0);
    assert_int_equal(client->iface->process_loop(client, 0), AZ_IOT_OK);
    assert_int_equal(sink.messages, 0);

    /* Paho's retry: the message it kept is delivered whole. */
    assert_int_equal(arrived(mock_paho_callback_context(), (char*)(uintptr_t) "t/1", 3, msg), 1);
    assert_int_equal(client->iface->process_loop(client, 0), AZ_IOT_OK);
    assert_int_equal(sink.messages, 1);
    assert_true(sink.complete);
  }

  client->iface->destroy(client);
}
#endif

/* Paho may complete a publish before MQTTAsync_sendMessage() returns (a write that fails at once,
 * token 0). The completion allocates nothing, so it cannot fail and free what publish() still
 * writes, and the event carries the packet id publish() returned. */
static void a_publish_completed_before_publish_returns_reports_its_packet_id(void** state)
{
  (void)state;
  static const az_iot_mqtt_version versions[]
      = { AZ_IOT_MQTT_VERSION_3_1_1, AZ_IOT_MQTT_VERSION_5 };
  for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); ++i)
  {
    mock_paho_reset();
    uint8_t workspace[AZ_IOT_PAHO_WORKSPACE_SIZE];
    puback_sink sink = { 0 };
    az_iot_mqtt_client* client
        = connect_publishing_client(versions[i], workspace, sizeof(workspace), &sink);

    mock_paho_set_send_completes_at_once(true);
    uint16_t packet_id = 0;
#if defined(AZ_IOT_TEST_WRAP_MALLOC)
    /* Only the publish's own allocation succeeds. */
    fail_malloc_after(1);
#endif
    assert_int_equal(publish_one(client, &packet_id), AZ_IOT_OK);
#if defined(AZ_IOT_TEST_WRAP_MALLOC)
    bool const completion_allocated = !malloc_failure_pending();
    stop_failing_malloc();
    assert_false(completion_allocated);
#endif
    assert_int_not_equal(packet_id, 0);
    wait_for_puback(client, &sink);
    assert_int_equal(sink.last.packet_id, packet_id);
    assert_int_equal(sink.last.status, AZ_IOT_ERR_MQTT);
    assert_int_equal(sink.last.transport_code, MQTTASYNC_FAILURE);

    client->iface->destroy(client);
  }
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test_setup_teardown(a_refused_key_reference_fails_the_connect, setup, teardown),
    cmocka_unit_test_setup_teardown(a_create_failure_releases_the_key_reference, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_set_callbacks_failure_releases_the_key_reference, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_set_disconnected_failure_releases_the_key_reference, setup, teardown),
    cmocka_unit_test_setup_teardown(a_connect_failure_releases_the_key_reference, setup, teardown),
#if defined(AZ_IOT_TEST_WRAP_MALLOC)
    cmocka_unit_test_setup_teardown(
        an_allocation_failure_releases_the_key_reference, setup, teardown),
    cmocka_unit_test_setup_teardown(
        proxy_credentials_are_wiped_before_they_are_freed, setup, teardown),
#endif
    cmocka_unit_test_setup_teardown(an_accepted_connect_keeps_the_key_reference, setup, teardown),
    cmocka_unit_test_setup_teardown(reconnecting_replaces_the_key_reference, setup, teardown),
    cmocka_unit_test_setup_teardown(destroy_releases_the_key_reference, setup, teardown),
    cmocka_unit_test_setup_teardown(a_plain_credential_takes_no_custody, setup, teardown),
    cmocka_unit_test_setup_teardown(a_psa_client_key_is_not_supported, setup, teardown),
    cmocka_unit_test_setup_teardown(server_validation_cannot_be_switched_off, setup, teardown),
    cmocka_unit_test_setup_teardown(a_custody_connect_verifies_the_server, setup, teardown),
    cmocka_unit_test_setup_teardown(a_key_reference_alone_selects_tls, setup, teardown),
    cmocka_unit_test_setup_teardown(a_plaintext_connect_stays_plaintext, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_client_initiated_disconnect_reports_disconnected, setup, teardown),
    cmocka_unit_test_setup_teardown(a_lost_connection_reports_an_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_v5_client_initiated_disconnect_reports_disconnected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_disconnect_completion_carries_the_error, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_disconnect_still_reports_disconnected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_v5_publish_write_failure_ignores_its_uninitialized_reason_code, setup, teardown),
    cmocka_unit_test_setup_teardown(a_v5_puback_refusal_keeps_its_reason_code, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_v5_publish_whose_write_failed_reports_its_packet_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_v3_publish_whose_write_failed_reports_its_packet_id, setup, teardown),
    cmocka_unit_test_setup_teardown(a_puback_reports_its_packet_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_publish_reports_an_error_and_no_event, setup, teardown),
    cmocka_unit_test_setup_teardown(a_completion_queued_at_destroy_is_freed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_subscribe_or_unsubscribe_says_whether_to_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unsuback_reason_code_is_classified_in_its_status, setup, teardown),
#if defined(AZ_IOT_TEST_WRAP_MALLOC)
    cmocka_unit_test_setup_teardown(
        a_publish_without_memory_for_its_completion_is_not_sent, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_inbound_message_without_memory_for_a_copy_is_delivered_again, setup, teardown),
#endif
    cmocka_unit_test_setup_teardown(
        a_publish_completed_before_publish_returns_reports_its_packet_id, setup, teardown),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
