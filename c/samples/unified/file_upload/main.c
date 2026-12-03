// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* unified/file_upload - sample.
 *
 * File upload is an MQTTv3 hub feature:
 *   1. az_iot_mqttv3_file_upload_client_get_sas_uri()   -> SAS URI + correlation id
 *   2. the app PUTs the file to that SAS URI on Azure Storage (HTTPS)
 *   3. az_iot_mqttv3_file_upload_client_notify_complete()
 *
 * The control plane is HTTPS to the hub, performed through the application HTTP
 * hook this sample registers -- the SDK ships no HTTP client, so the hook is
 * required at init(). The blob PUT to Azure Storage is always the application's
 * own HTTPS call.
 *
 * There is no MQTT v5 counterpart: file upload is not carried on that hub, and
 * this client pins MQTTv3, so init() on an MQTT v5 connection is refused with
 * AZ_IOT_ERR_CONNECTION_PROFILE_MISMATCH. init() also needs the assigned hub,
 * so this sample builds its client the way unified/connect_first does: once
 * CONNECTED, after reading the profile. On an MQTTv5 hub it reports that and
 * exits non-zero. One-shot: it does not wait for the device to be moved.
 *
 * This sample uses libcurl (compiled in when CMake's find_package(CURL) succeeds
 * and defines AZ_IOT_SAMPLE_WITH_CURL) both as the HTTP hook and for the Storage
 * PUT. Without libcurl it still provisions and connects, but the HTTPS calls are
 * unavailable and the sample explains how to enable them.
 *
 * Authentication: the hub REST calls use the X.509 device certificate (mutual
 * TLS) -- the same cert/key used for MQTT. libcurl gets them as one PKCS#12 built
 * in memory, the form both its OpenSSL and its Schannel (Windows) TLS take. For a
 * SAS-key device the SDK passes a hub SAS token as `authorization`, which the hook
 * sends as the Authorization header. The Storage PUT is authenticated by the SAS
 * token embedded in the blob URI.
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

#ifdef AZ_IOT_SAMPLE_WITH_CURL
#include <curl/curl.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#endif

/* The blob to create and the content to upload. */
static const char k_blob_name[] = "sample-data/test.txt";
static const char k_blob_content[] = "Hello from the Azure IoT C SDK file upload sample.\n";

/* The device certificate and key the HTTP hook authenticates the MQTTv3 hub REST
 * calls with (mTLS), as one PKCS#12. */
typedef struct
{
  unsigned char* client_pkcs12;
  size_t client_pkcs12_size;
} hub_http_ctx;

typedef struct
{
  sample_config config;
  az_iot_certificate_provider_pem certs;
  hub_http_ctx hub_http;
  az_iot_connection_client connection_client;
  az_iot_mqttv3_file_upload_client file_upload_client;
} sample_state;

static void sample_state_destroy(sample_state* s)
{
  az_iot_mqttv3_file_upload_client_deinit(&s->file_upload_client);
  az_iot_connection_client_deinit(&s->connection_client);
#ifdef AZ_IOT_SAMPLE_WITH_CURL
  OPENSSL_free(s->hub_http.client_pkcs12);
#endif
  az_iot_certificate_provider_pem_deinit(&s->certs);
  sample_config_release(&s->config);
}

typedef struct
{
  az_iot_connection_state conn_state;
  int provisioning_faulted;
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

#ifdef AZ_IOT_SAMPLE_WITH_CURL

typedef struct
{
  char* buf;
  size_t cap;
  size_t len;
} response_sink;

static size_t on_curl_write(char* ptr, size_t size, size_t nmemb, void* userdata)
{
  response_sink* sink = (response_sink*)userdata;
  size_t chunk = size * nmemb;
  if (sink->buf && sink->cap)
  {
    size_t room = (sink->len + 1 < sink->cap) ? (sink->cap - 1 - sink->len) : 0;
    size_t copy = (chunk < room) ? chunk : room;
    if (copy)
    {
      memcpy(sink->buf + sink->len, ptr, copy);
      sink->len += copy;
      sink->buf[sink->len] = '\0';
    }
  }
  return chunk; /* report full consumption so curl does not abort the transfer */
}

/* Append "name: value" (or value alone when name is NULL) to *list. On failure *list
 * is unchanged and still owned by the caller. Returns false if the header does not
 * fit or curl cannot allocate. */
static bool append_header(struct curl_slist** list, const char* name, const char* value)
{
  char h[576];
  int n = (name != NULL) ? snprintf(h, sizeof(h), "%s: %s", name, value)
                         : snprintf(h, sizeof(h), "%s", value);
  if (n < 0 || (size_t)n >= sizeof(h))
  {
    return false;
  }
  struct curl_slist* appended = curl_slist_append(*list, h);
  if (appended == NULL)
  {
    return false;
  }
  *list = appended;
  return true;
}

/* The PKCS#12 below is never stored: its password only satisfies the format. */
static const char k_pkcs12_password[] = "az-iot-file-upload-sample";

/**
 * @brief Builds one PKCS#12 in memory from the PEM device certificate chain (leaf
 * first) and private key: Schannel, the TLS of libcurl on Windows, takes no PEM
 * files; OpenSSL takes this form too.
 * @return 0 on success; sample_state_destroy() frees @p out's PKCS#12.
 */
static int client_certificate_to_pkcs12(
    const char* cert_path,
    const char* key_path,
    hub_http_ctx* out)
{
  int rc = 1;
  BIO* cert_file = BIO_new_file(cert_path, "r");
  BIO* key_file = BIO_new_file(key_path, "r");
  EVP_PKEY* key = (key_file != NULL) ? PEM_read_bio_PrivateKey(key_file, NULL, NULL, NULL) : NULL;
  X509* leaf = (cert_file != NULL) ? PEM_read_bio_X509(cert_file, NULL, NULL, NULL) : NULL;
  STACK_OF(X509)* issuers = sk_X509_new_null();
  PKCS12* pkcs12 = NULL;
  if (key != NULL && leaf != NULL && issuers != NULL)
  {
    X509* issuer;
    while ((issuer = PEM_read_bio_X509(cert_file, NULL, NULL, NULL)) != NULL)
    {
      if (sk_X509_push(issuers, issuer) <= 0)
      {
        X509_free(issuer);
        break;
      }
    }
    pkcs12 = PKCS12_create(k_pkcs12_password, NULL, key, leaf, issuers, 0, 0, 0, 0, 0);
    unsigned char* der = NULL;
    int der_size = (pkcs12 != NULL) ? i2d_PKCS12(pkcs12, &der) : -1;
    if (der_size > 0)
    {
      out->client_pkcs12 = der;
      out->client_pkcs12_size = (size_t)der_size;
      rc = 0;
    }
  }
  PKCS12_free(pkcs12);
  sk_X509_pop_free(issuers, X509_free);
  X509_free(leaf);
  EVP_PKEY_free(key);
  BIO_free(key_file);
  BIO_free(cert_file);
  return rc;
}

/* Perform one HTTPS request with libcurl. Returns the HTTP status code, or -1 on
 * a transport failure. When client_pkcs12 is non-NULL, mutual-TLS auth is used
 * (required for the IoT Hub REST calls). */
static long https_request(
    const char* method,
    const char* url,
    const char* content_type,
    const char* authorization,
    const void* body,
    size_t body_len,
    const char* extra_header,
    const unsigned char* client_pkcs12,
    size_t client_pkcs12_size,
    char* resp,
    size_t resp_cap,
    size_t* resp_len)
{
  CURL* curl = curl_easy_init();
  if (!curl)
  {
    return -1;
  }

  struct curl_slist* headers = NULL;
  if ((content_type && content_type[0] && !append_header(&headers, "Content-Type", content_type))
      || (authorization && authorization[0]
          && !append_header(&headers, "Authorization", authorization))
      || (extra_header && extra_header[0] && !append_header(&headers, NULL, extra_header)))
  {
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return -1;
  }

  response_sink sink = { resp, resp_cap, 0 };
  if (resp && resp_cap)
  {
    resp[0] = '\0';
  }

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
  if (body && body_len)
  {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body_len);
  }
  if (headers)
  {
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  }
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_curl_write);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
  if (client_pkcs12)
  {
    struct curl_blob certificate = { (void*)client_pkcs12, client_pkcs12_size, CURL_BLOB_NOCOPY };
    curl_easy_setopt(curl, CURLOPT_SSLCERT_BLOB, &certificate);
    curl_easy_setopt(curl, CURLOPT_SSLCERTTYPE, "P12");
    curl_easy_setopt(curl, CURLOPT_KEYPASSWD, k_pkcs12_password);
  }

  long status = -1;
  CURLcode cc = curl_easy_perform(curl);
  if (cc == CURLE_OK)
  {
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  }
  else
  {
    fprintf(stderr, "HTTP %s failed: %s\n", method, curl_easy_strerror(cc));
  }

  if (resp_len)
  {
    *resp_len = sink.len;
  }
  if (headers)
  {
    curl_slist_free_all(headers);
  }
  curl_easy_cleanup(curl);
  return status;
}

#endif /* AZ_IOT_SAMPLE_WITH_CURL */

/* HTTP transport hook the SDK calls for the MQTTv3 control plane (SAS-URI
 * request + completion notification). Always defined so the file upload client
 * can be initialized on MQTTv3 even in a build without libcurl. */
static az_iot_result curl_http_send(
    const char* method,
    const char* url,
    const char* authorization,
    const char* content_type,
    const uint8_t* body,
    size_t body_len,
    az_iot_file_upload_http_response* response,
    void* hook_ctx)
{
#ifdef AZ_IOT_SAMPLE_WITH_CURL
  hub_http_ctx* hc = (hub_http_ctx*)hook_ctx;
  long status = https_request(
      method,
      url,
      content_type,
      authorization,
      body,
      body_len,
      NULL,
      hc->client_pkcs12,
      hc->client_pkcs12_size,
      (char*)response->body,
      response->body_capacity,
      &response->body_len);
  if (status < 0)
  {
    return AZ_IOT_ERR_MQTT; /* transport failure */
  }
  response->status_code = (int)status;
  return AZ_IOT_OK;
#else
  (void)url;
  (void)authorization;
  (void)content_type;
  (void)body;
  (void)body_len;
  (void)response;
  (void)hook_ctx;
  fprintf(stderr, "libcurl not built in; cannot perform HTTPS %s.\n", method);
  return AZ_IOT_ERR_MQTT;
#endif
}

typedef struct
{
  bool sas_done;
  az_iot_result sas_status;
  char sas_uri[AZ_IOT_FILE_UPLOAD_SAS_URI_MAX];
  char correlation_id[AZ_IOT_FILE_UPLOAD_CORR_ID_MAX];
  bool notify_done;
  az_iot_result notify_status;
} upload_ctx;

static void on_sas(
    az_iot_result status,
    const char* blob_sas_uri,
    const char* correlation_id,
    void* user_ctx)
{
  upload_ctx* u = (upload_ctx*)user_ctx;
  u->sas_done = true;
  u->sas_status = status;
  if (status == AZ_IOT_OK && blob_sas_uri && correlation_id)
  {
    int n1 = snprintf(u->sas_uri, sizeof(u->sas_uri), "%s", blob_sas_uri);
    int n2 = snprintf(u->correlation_id, sizeof(u->correlation_id), "%s", correlation_id);
    if (n1 < 0 || (size_t)n1 >= sizeof(u->sas_uri) || n2 < 0
        || (size_t)n2 >= sizeof(u->correlation_id))
    {
      u->sas_status = AZ_IOT_ERR_NOT_ENOUGH_SPACE;
    }
  }
}

static void on_notify(az_iot_result status, void* user_ctx)
{
  upload_ctx* u = (upload_ctx*)user_ctx;
  u->notify_done = true;
  u->notify_status = status;
}

/* Drive the three-step upload. Returns 0 on a fully successful upload. */
static int run_file_upload(sample_state* state)
{
  az_iot_mqttv3_file_upload_client* fu = &state->file_upload_client;
  upload_ctx u;
  memset(&u, 0, sizeof(u));

  /* Step 1: request a SAS URI. on_sas fires synchronously here -- the HTTP hook
   * is synchronous. */
  printf("Requesting SAS URI for '%s'...\n", k_blob_name);
  az_iot_result gr = az_iot_mqttv3_file_upload_client_get_sas_uri(fu, k_blob_name, on_sas, &u);
  if (gr != AZ_IOT_OK)
  {
    printf("Failed to start the SAS URI request: %s\n", az_iot_result_to_string(gr));
    return 1;
  }
  if (!u.sas_done || u.sas_status != AZ_IOT_OK)
  {
    printf("SAS URI request did not succeed: %s\n", az_iot_result_to_string(u.sas_status));
#ifndef AZ_IOT_SAMPLE_WITH_CURL
    printf(
        "(Rebuild with libcurl to upload the %lu bytes of '%s'.)\n",
        (unsigned long)strlen(k_blob_content),
        k_blob_name);
#endif
    return 1;
  }
  printf("Received SAS URI (correlation id: %s).\n", u.correlation_id);

  /* Step 2: PUT the blob to Azure Storage (SAS token in the URI; no cert). */
  bool put_ok = false;
#ifdef AZ_IOT_SAMPLE_WITH_CURL
  printf("Uploading %lu bytes to Azure Storage...\n", (unsigned long)strlen(k_blob_content));
  long put = https_request(
      "PUT",
      u.sas_uri,
      NULL,
      NULL,
      k_blob_content,
      strlen(k_blob_content),
      "x-ms-blob-type: BlockBlob",
      NULL,
      0,
      NULL,
      0,
      NULL);
  put_ok = (put >= 200 && put < 300);
  printf("Storage PUT completed (HTTP %ld).\n", put);
#endif

  /* Step 3: notify IoT Hub of the outcome (always, success or failure). */
  printf("Notifying IoT Hub of completion...\n");
  az_iot_result nr = az_iot_mqttv3_file_upload_client_notify_complete(
      fu, u.correlation_id, put_ok, on_notify, &u);
  if (nr != AZ_IOT_OK)
  {
    printf("Failed to send the completion notification: %s\n", az_iot_result_to_string(nr));
    return 1;
  }
  if (!u.notify_done || u.notify_status != AZ_IOT_OK)
  {
    printf(
        "Completion notification did not succeed: %s\n", az_iot_result_to_string(u.notify_status));
    return 1;
  }

  if (!put_ok)
  {
    printf("Blob upload failed; IoT Hub was notified of the failure.\n");
    return 1;
  }
  printf("File upload completed successfully.\n");
  return 0;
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

  /* Certificate provider (X.509). */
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

#ifdef AZ_IOT_SAMPLE_WITH_CURL
  /* The same certificate and key, for the HTTPS calls to the hub. */
  if (client_certificate_to_pkcs12(state.config.cert, state.config.key, &state.hub_http) != 0)
  {
    printf("Failed to read the device certificate and key for HTTPS.\n");
    sample_state_destroy(&state);
    // Used only by automatic ci-pipeline verification of this sample.
    // When porting this code to your own application, please ignore this call or return the value
    // directly.
    return sample_pipeline_checks_end(1);
  }
#endif

  /* Connection client (DPS provisioning is internal). */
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

  /* Open (internally provisions via DPS then connects to the assigned hub). */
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

  az_iot_hub_profile hub_profile = { 0 };
  if (user_ctx.conn_state != AZ_IOT_CONN_STATE_CONNECTED)
  {
    printf("Failed to reach CONNECTED (state=%d).\n", (int)user_ctx.conn_state);
  }
  else if (
      az_iot_connection_client_get_hub_profile(&state.connection_client, &hub_profile) != AZ_IOT_OK)
  {
    printf("Hub profile not available.\n");
  }
  else if (hub_profile.connection_profile != AZ_IOT_CONNECTION_PROFILE_MQTT_V3)
  {
    /* No mqttv5 file upload client exists; the mqttv3 one would refuse this
     * connection at init(). */
    printf("File upload is not available on this hub generation.\n");
  }
  else
  {
    printf(
        "Connected. IoT Hub: %s\n",
        az_iot_connection_client_get_iothub_address(&state.connection_client));

    /* The control plane needs an app HTTP transport (mTLS with the device
     * cert); the SDK ships no HTTP client, so init() requires it. */
    az_iot_file_upload_http_transport http = { curl_http_send, &state.hub_http };

    if (az_iot_mqttv3_file_upload_client_init(
            &state.file_upload_client, &state.connection_client, &http)
        != AZ_IOT_OK)
    {
      printf("Failed to initialize the file upload client.\n");
    }
    else
    {
#ifdef AZ_IOT_SAMPLE_WITH_CURL
      curl_global_init(CURL_GLOBAL_DEFAULT);
#endif
      rc = run_file_upload(&state);
#ifdef AZ_IOT_SAMPLE_WITH_CURL
      curl_global_cleanup();
#endif
    }
  }

  /* Close connection. */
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
