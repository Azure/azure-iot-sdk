// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
#include "az_iot_e2e_service.h"

#include "e2e_amqp.h"
#include "e2e_dps_enrollment.h"
#include "e2e_http.h"
#include "e2e_sas.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define E2E_SAS_TTL_SECONDS 3600
#define E2E_API_VERSION "2021-04-12"
/* Telemetry enqueued this long before the watch starts is still delivered, so a
 * runner clock ahead of the service cannot filter out the message under test. */
#define E2E_TELEMETRY_CLOCK_SKEW_S 300
/* Pause before reconnecting a watcher whose receiver the service detached, so a reader of the
 * same consumer group can leave. */
#define E2E_TELEMETRY_RECONNECT_DELAY_S 5
/* Limits of one HTTPS request. An idempotent one is abandoned sooner, as it is retried. */
#define E2E_HTTPS_TIMEOUT_S 60
#define E2E_HTTPS_IDEMPOTENT_TIMEOUT_S 20
#define E2E_HTTPS_ATTEMPTS 3
#define E2E_HTTPS_RETRY_PAUSE_MS 2000u
/* Fits a hub SAS token, or "Bearer " and a Microsoft Entra access token (~1.5-3 KB). */
#define E2E_HUB_AUTHORIZATION_MAX 4096

/** @brief A REST call in a slot, with what it takes to send it again. */
typedef struct
{
  e2e_http_request* http; /**< Non-NULL while the call is in flight. */
  const char* method; /**< A string literal. */
  char path[256];
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  char* body; /**< Heap copy; NULL for none. */
  bool idempotent;
  int attempt;
  time_t attempt_start;
  time_t next_attempt_at; /**< 0 while an attempt is in flight. */
} rest_call;

struct az_iot_e2e_service
{
  e2e_conn_info hub_info; /* IoT Hub service endpoint (method/twin/c2d) */
  /* "Bearer <IOTHUB_SERVICE_ACCESS_TOKEN>"; empty when the hub is accessed with SAS tokens. */
  char hub_bearer_authorization[E2E_HUB_AUTHORIZATION_MAX];
  e2e_conn_info eh_info; /* Event Hub-compatible endpoint (telemetry)   */
  /* IOTHUB_EVENTHUB_ACCESS_TOKEN; empty when the Event Hub is read with SAS tokens. */
  char eh_access_token[E2E_AMQP_TOKEN_MAX];
  char entity[128]; /* Event Hub entity name                       */
  char consumer_group[64]; /* Event Hub consumer group; empty = $Default */
  int partition_count;

  e2e_amqp_telemetry* telemetry; /* non-NULL while watching */
  time_t telemetry_reconnect_at; /* 0 unless a receiver was detached */
  e2e_amqp_filenotify* filenotify; /* non-NULL while watching file notifications */
  /* [0] backs the single-request API; the rest are handles. */
  rest_call rest[AZ_IOT_E2E_SERVICE_MAX_REQUESTS];

  char last_error[256];
};

/* Read an environment variable into @p dst without triggering MSVC's C4996. */
static bool env_copy(const char* name, char* dst, size_t cap)
{
  if (cap == 0)
  {
    return false;
  }
  dst[0] = '\0';
#ifdef _WIN32
  size_t needed = 0;
  /* needed counts the terminator, so an empty value gives 1. */
  if (getenv_s(&needed, dst, cap, name) != 0 || needed <= 1)
  {
    dst[0] = '\0';
    return false;
  }
  return true;
#else
  const char* value = getenv(name);
  if (value == NULL || value[0] == '\0')
  {
    return false;
  }
  /* A value that does not fit fails, as getenv_s() does on Windows. */
  const int length = snprintf(dst, cap, "%s", value);
  if (length < 0 || (size_t)length >= cap)
  {
    dst[0] = '\0';
    return false;
  }
  return true;
#endif
}

/** @brief Whether environment variable @p name is set and non-empty, whatever its length. */
static bool env_is_set(const char* name)
{
#ifdef _WIN32
  size_t needed = 0;
  (void)getenv_s(&needed, NULL, 0, name);
  return needed > 1;
#else
  const char* value = getenv(name);
  return value != NULL && value[0] != '\0';
#endif
}

/**
 * @brief Copies optional variable @p name into @p dst, or empties @p dst when it is unset.
 *
 * @return false when @p name is set but does not fit @p dst: it must not fall back to a default.
 */
static bool env_copy_optional(const char* name, char* dst, size_t cap)
{
  if (env_copy(name, dst, cap))
  {
    return true;
  }
  return !env_is_set(name);
}

static void set_error(az_iot_e2e_service* svc, const char* message)
{
  snprintf(svc->last_error, sizeof(svc->last_error), "%s", (message != NULL) ? message : "unknown");
}

static int64_t sas_expiry(void) { return (int64_t)time(NULL) + E2E_SAS_TTL_SECONDS; }

/**
 * @brief Writes the Authorization value of a hub service request to @p out: the Entra bearer
 * token when IOTHUB_SERVICE_ACCESS_TOKEN is set, else a SAS token signed with the key of @p policy.
 */
static bool hub_authorization_create(
    const az_iot_e2e_service* svc,
    const e2e_conn_info* policy,
    char* out,
    size_t out_size)
{
  if (svc->hub_bearer_authorization[0] != '\0')
  {
    const int length = snprintf(out, out_size, "%s", svc->hub_bearer_authorization);
    return length > 0 && (size_t)length < out_size;
  }
  /* IoT Hub service SAS: HMAC key is base64-decode(key); audience is the host. */
  return e2e_sas_token_create(
      svc->hub_info.host, policy->key_name, policy->key, true, sas_expiry(), out, out_size);
}

/** @brief The AMQP CBS token type of the value hub_authorization_create() writes. */
static const char* hub_cbs_token_type(const az_iot_e2e_service* svc)
{
  return svc->hub_bearer_authorization[0] != '\0' ? E2E_AMQP_CBS_TOKEN_TYPE_BEARER
                                                  : AZ_AMQP_CBS_TOKEN_TYPE_SAS;
}

/** @brief Close and free REST slot @p slot, if in use. */
static void end_slot(az_iot_e2e_service* svc, int slot)
{
  rest_call* c = &svc->rest[slot];
  if (c->http != NULL)
  {
    e2e_http_end(c->http);
    free(c->http);
  }
  free(c->body);
  memset(c, 0, sizeof(*c));
}

/**
 * @brief Selects Microsoft Entra authorization of the hub service APIs with @p access_token, on
 * host IOTHUB_HOSTNAME, else that of IOTHUB_CONNECTION_STRING.
 *
 * @return NULL on success, else a static description of the failure.
 */
static const char* hub_bearer_authorization_set(az_iot_e2e_service* svc, const char* access_token)
{
  char host[sizeof(svc->hub_info.host)];
  if (!env_copy_optional("IOTHUB_HOSTNAME", host, sizeof(host)))
  {
    return "IOTHUB_HOSTNAME is too long";
  }
  if (host[0] != '\0')
  {
    memcpy(svc->hub_info.host, host, sizeof(host));
  }
  if (svc->hub_info.host[0] == '\0')
  {
    return "IOTHUB_SERVICE_ACCESS_TOKEN needs IOTHUB_HOSTNAME or IOTHUB_CONNECTION_STRING";
  }
  const int length = snprintf(
      svc->hub_bearer_authorization,
      sizeof(svc->hub_bearer_authorization),
      "Bearer %s",
      access_token);
  return (length > 0 && (size_t)length < sizeof(svc->hub_bearer_authorization))
      ? NULL
      : "IOTHUB_SERVICE_ACCESS_TOKEN is too long";
}

az_iot_e2e_service* az_iot_e2e_service_create(const char** error_out)
{
  char hub_cs[512];
  char eh_cs[512];
  char access_token[E2E_HUB_AUTHORIZATION_MAX];
  if (!env_copy_optional("IOTHUB_SERVICE_ACCESS_TOKEN", access_token, sizeof(access_token)))
  {
    if (error_out != NULL)
    {
      *error_out = "IOTHUB_SERVICE_ACCESS_TOKEN is too long";
    }
    return NULL;
  }
  /* With an access token, the hub connection string is optional: it only names the host. */
  const bool has_access_token = access_token[0] != '\0';
  const bool has_hub_cs = env_copy("IOTHUB_CONNECTION_STRING", hub_cs, sizeof(hub_cs));
  if (!has_hub_cs && !has_access_token)
  {
    if (error_out != NULL)
    {
      *error_out = "IOTHUB_CONNECTION_STRING not set";
    }
    return NULL;
  }
  if (!env_copy("IOTHUB_EVENTHUB_CONNECTION_STRING", eh_cs, sizeof(eh_cs)))
  {
    if (error_out != NULL)
    {
      *error_out = "IOTHUB_EVENTHUB_CONNECTION_STRING not set";
    }
    return NULL;
  }

  az_iot_e2e_service* svc = (az_iot_e2e_service*)calloc(1, sizeof(*svc));
  if (svc == NULL)
  {
    if (error_out != NULL)
    {
      *error_out = "out of memory";
    }
    return NULL;
  }

  if (has_hub_cs && !e2e_conn_info_parse(hub_cs, &svc->hub_info))
  {
    free(svc);
    if (error_out != NULL)
    {
      *error_out = "IOTHUB_CONNECTION_STRING is malformed";
    }
    return NULL;
  }
  const char* bearer_error
      = has_access_token ? hub_bearer_authorization_set(svc, access_token) : NULL;
  if (bearer_error != NULL)
  {
    free(svc);
    if (error_out != NULL)
    {
      *error_out = bearer_error;
    }
    return NULL;
  }
  if (!env_copy_optional(
          "IOTHUB_EVENTHUB_ACCESS_TOKEN", svc->eh_access_token, sizeof(svc->eh_access_token)))
  {
    free(svc);
    if (error_out != NULL)
    {
      *error_out = "IOTHUB_EVENTHUB_ACCESS_TOKEN is too long";
    }
    return NULL;
  }
  /* With an access token, the Event Hub connection string needs no key: it only names the host. */
  if (!e2e_conn_info_parse(eh_cs, &svc->eh_info)
      && (svc->eh_access_token[0] == '\0' || svc->eh_info.host[0] == '\0'))
  {
    free(svc);
    if (error_out != NULL)
    {
      *error_out = "IOTHUB_EVENTHUB_CONNECTION_STRING is malformed";
    }
    return NULL;
  }

  /* Event Hub entity name: from the connection string's EntityPath, else the
   * explicit listen-name env var. */
  if (svc->eh_info.entity_path[0] != '\0')
  {
    snprintf(svc->entity, sizeof(svc->entity), "%s", svc->eh_info.entity_path);
  }
  else if (!env_copy("IOTHUB_EVENTHUB_LISTEN_NAME", svc->entity, sizeof(svc->entity)))
  {
    free(svc);
    if (error_out != NULL)
    {
      *error_out = "Event Hub entity name not found (EntityPath / IOTHUB_EVENTHUB_LISTEN_NAME)";
    }
    return NULL;
  }

  char partitions[16];
  svc->partition_count = 4;
  if (env_copy("IOTHUB_EVENTHUB_PARTITION_COUNT", partitions, sizeof(partitions)))
  {
    int parsed = atoi(partitions);
    if (parsed >= 1)
    {
      svc->partition_count = parsed;
    }
  }

  if (!env_copy("IOTHUB_EVENTHUB_CONSUMER_GROUP", svc->consumer_group, sizeof(svc->consumer_group)))
  {
    svc->consumer_group[0] = '\0';
  }

  return svc;
}

void az_iot_e2e_service_destroy(az_iot_e2e_service* svc)
{
  if (svc == NULL)
  {
    return;
  }
  if (svc->telemetry != NULL)
  {
    e2e_amqp_telemetry_end(svc->telemetry);
    free(svc->telemetry);
  }
  if (svc->filenotify != NULL)
  {
    e2e_amqp_filenotify_end(svc->filenotify);
    free(svc->filenotify);
  }
  for (int i = 0; i < AZ_IOT_E2E_SERVICE_MAX_REQUESTS; i++)
  {
    end_slot(svc, i);
  }
  free(svc);
}

const char* az_iot_e2e_service_last_error(const az_iot_e2e_service* svc)
{
  if (svc == NULL || svc->last_error[0] == '\0')
  {
    return NULL;
  }
  return svc->last_error;
}

/**
 * @brief Starts a telemetry watcher for messages enqueued after @p enqueued_after_ms (Unix ms),
 * from @p device_id (NULL: any device), capturing the bodies containing @p capture_filter.
 */
static bool telemetry_watch_start(
    az_iot_e2e_service* svc,
    const char* capture_filter,
    const char* device_id,
    int64_t enqueued_after_ms)
{
  /* Event Hubs authorizes the entity audience with a Microsoft Entra token, else with a SAS whose
   * HMAC key is the raw key string (NOT base64-decoded) — the Event Hubs/Service Bus convention. */
  /* Sized for the widest possible "amqps://<host>/<entity>": host[256] + entity[128]
   * plus scheme and separator. A tighter bound trips GCC -Werror=format-truncation. */
  char audience[512];
  snprintf(audience, sizeof(audience), "amqps://%s/%s", svc->eh_info.host, svc->entity);

  const bool has_access_token = svc->eh_access_token[0] != '\0';
  char sas[512];
  if (!has_access_token
      && !e2e_sas_token_create(
          audience, svc->eh_info.key_name, svc->eh_info.key, false, sas_expiry(), sas, sizeof(sas)))
  {
    set_error(svc, "telemetry: failed to build SAS token");
    return false;
  }

  svc->telemetry = (e2e_amqp_telemetry*)calloc(1, sizeof(*svc->telemetry));
  if (svc->telemetry == NULL)
  {
    set_error(svc, "telemetry: out of memory");
    return false;
  }

  if (!e2e_amqp_telemetry_set_device_filter(svc->telemetry, device_id))
  {
    set_error(svc, "telemetry: device ID too long");
    free(svc->telemetry);
    svc->telemetry = NULL;
    return false;
  }

  svc->telemetry_reconnect_at = 0;
  const char* err = NULL;
  if (!e2e_amqp_telemetry_begin(
          svc->telemetry,
          svc->eh_info.host,
          svc->entity,
          svc->consumer_group,
          enqueued_after_ms,
          has_access_token ? AZ_AMQP_CBS_TOKEN_TYPE_JWT : AZ_AMQP_CBS_TOKEN_TYPE_SAS,
          has_access_token ? svc->eh_access_token : sas,
          svc->partition_count,
          capture_filter,
          &err))
  {
    set_error(svc, (err != NULL) ? err : "telemetry: begin failed");
    free(svc->telemetry);
    svc->telemetry = NULL;
    return false;
  }
  return true;
}

bool az_iot_e2e_service_telemetry_watch_begin(az_iot_e2e_service* svc, const char* capture_filter)
{
  if (svc->telemetry != NULL)
  {
    if (svc->telemetry->device_filter[0] == '\0'
        && strcmp(svc->telemetry->capture_filter, capture_filter != NULL ? capture_filter : "")
            == 0)
    {
      return true; /* already watching */
    }
    az_iot_e2e_service_telemetry_watch_end(svc);
  }
  return telemetry_watch_start(
      svc, capture_filter, NULL, ((int64_t)time(NULL) - E2E_TELEMETRY_CLOCK_SKEW_S) * 1000);
}

bool az_iot_e2e_service_telemetry_watch_device_begin(
    az_iot_e2e_service* svc,
    const char* device_id,
    int64_t enqueued_after_s)
{
  if (device_id == NULL || device_id[0] == '\0')
  {
    set_error(svc, "telemetry: no device ID");
    return false;
  }
  az_iot_e2e_service_telemetry_watch_end(svc);
  return telemetry_watch_start(svc, NULL, device_id, enqueued_after_s * 1000);
}

/**
 * @brief Reconnects the telemetry watcher, after a pause, when the service detached one of its
 * receivers: Event Hubs refuses a sixth reader of a partition in a consumer group, and concurrent
 * runs share the groups. The watcher reads again from the time the watch began and drops the
 * events it already received; az_iot_e2e_service_do_work() completes the setup step by step.
 *
 * @return false only if the reconnect could not start; the watcher is then gone.
 */
static bool telemetry_reconnect_if_receiver_detached(az_iot_e2e_service* svc)
{
  const int partition = e2e_amqp_telemetry_find_detached_receiver(svc->telemetry);
  if (partition < 0)
  {
    return true;
  }
  const time_t now = time(NULL);
  if (svc->telemetry_reconnect_at == 0)
  {
    svc->telemetry_reconnect_at = now + E2E_TELEMETRY_RECONNECT_DELAY_S;
    printf(
        "[e2e] telemetry: the service detached the receiver of partition %d; reconnecting in "
        "%ds\n",
        partition,
        E2E_TELEMETRY_RECONNECT_DELAY_S);
    return true;
  }
  if (now < svc->telemetry_reconnect_at)
  {
    return true;
  }
  svc->telemetry_reconnect_at = 0;
  if (!e2e_amqp_telemetry_restart(svc->telemetry))
  {
    set_error(svc, svc->telemetry->error);
    az_iot_e2e_service_telemetry_watch_end(svc);
    return false;
  }
  return true;
}

bool az_iot_e2e_service_do_work(az_iot_e2e_service* svc, int timeout_ms)
{
  /* Split the budget when both watchers are up so neither starves the other,
   * but never below 1ms: halving a 1ms budget would turn both pumps into
   * no-wait calls and busy-spin the caller. */
  int slice = timeout_ms;
  if (svc->telemetry != NULL && svc->filenotify != NULL && timeout_ms > 1)
  {
    slice = timeout_ms / 2;
  }

  if (svc->telemetry != NULL && !e2e_amqp_telemetry_do_work(svc->telemetry, slice))
  {
    set_error(svc, svc->telemetry->error);
    return false;
  }
  if (svc->telemetry != NULL && !telemetry_reconnect_if_receiver_detached(svc))
  {
    return false;
  }
  if (svc->filenotify != NULL && !e2e_amqp_filenotify_do_work(svc->filenotify, slice))
  {
    set_error(svc, "filenotify: connection failed or receiver detached");
    return false;
  }
  return true;
}

bool az_iot_e2e_service_telemetry_seen(const az_iot_e2e_service* svc, const char* needle)
{
  return svc->telemetry != NULL && e2e_amqp_telemetry_seen(svc->telemetry, needle);
}

bool az_iot_e2e_service_telemetry_watch_needle(az_iot_e2e_service* svc, const char* needle)
{
  if (svc->telemetry == NULL)
  {
    set_error(svc, "telemetry: not watching");
    return false;
  }
  if (!e2e_amqp_telemetry_watch_needle(svc->telemetry, needle))
  {
    set_error(svc, "telemetry: watched needle table full, or needle empty or too long");
    return false;
  }
  return true;
}

bool az_iot_e2e_service_telemetry_needle_seen(const az_iot_e2e_service* svc, const char* needle)
{
  return svc->telemetry != NULL && e2e_amqp_telemetry_watched_seen(svc->telemetry, needle);
}

static const e2e_amqp_capture* find_telemetry(const az_iot_e2e_service* svc, const char* needle)
{
  return svc->telemetry != NULL ? e2e_amqp_telemetry_find(svc->telemetry, needle) : NULL;
}

int az_iot_e2e_service_telemetry_index(const az_iot_e2e_service* svc, const char* needle)
{
  const e2e_amqp_capture* c = find_telemetry(svc, needle);
  return c != NULL ? (int)c->seq : -1;
}

bool az_iot_e2e_service_telemetry_body_size(
    const az_iot_e2e_service* svc,
    const char* needle,
    size_t* size)
{
  const e2e_amqp_capture* c = find_telemetry(svc, needle);
  if (c == NULL)
  {
    return false;
  }
  *size = c->body_size;
  return true;
}

bool az_iot_e2e_service_telemetry_property(
    const az_iot_e2e_service* svc,
    const char* needle,
    const char* name,
    char* out,
    size_t out_size)
{
  const e2e_amqp_capture* c = find_telemetry(svc, needle);
  if (c != NULL && e2e_amqp_capture_property(c, name, out, out_size))
  {
    return true;
  }
  printf("[e2e] telemetry property '%s' not found\n", name);
  az_iot_e2e_service_telemetry_dump(svc, needle);
  return false;
}

bool az_iot_e2e_service_telemetry_find_value(
    const az_iot_e2e_service* svc,
    const char* needle,
    const char* value,
    char* name_out,
    size_t name_out_size)
{
  const e2e_amqp_capture* c = find_telemetry(svc, needle);
  return c != NULL && e2e_amqp_capture_find_value(c, value, name_out, name_out_size);
}

void az_iot_e2e_service_telemetry_dump(const az_iot_e2e_service* svc, const char* needle)
{
  const e2e_amqp_capture* c = find_telemetry(svc, needle);
  if (c == NULL)
  {
    printf(
        "[e2e] no telemetry containing '%s' (%u messages received)\n",
        needle,
        svc->telemetry != NULL ? (unsigned)svc->telemetry->received_count : 0u);
    return;
  }
  e2e_amqp_capture_dump(c);
}

void az_iot_e2e_service_telemetry_watch_end(az_iot_e2e_service* svc)
{
  if (svc->telemetry != NULL)
  {
    e2e_amqp_telemetry_end(svc->telemetry);
    free(svc->telemetry);
    svc->telemetry = NULL;
  }
}

bool az_iot_e2e_service_file_notification_watch_begin(
    az_iot_e2e_service* svc,
    const char* device_id,
    bool* attach_refused_out)
{
  if (attach_refused_out != NULL)
  {
    *attach_refused_out = false;
  }
  if (svc->filenotify != NULL)
  {
    return true; /* already watching */
  }

  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  if (!hub_authorization_create(svc, &svc->hub_info, authorization, sizeof(authorization)))
  {
    set_error(svc, "filenotify: failed to build the hub authorization");
    return false;
  }

  svc->filenotify = (e2e_amqp_filenotify*)calloc(1, sizeof(*svc->filenotify));
  if (svc->filenotify == NULL)
  {
    set_error(svc, "filenotify: out of memory");
    return false;
  }

  const char* err = NULL;
  if (!e2e_amqp_filenotify_begin(
          svc->filenotify,
          svc->hub_info.host,
          hub_cbs_token_type(svc),
          authorization,
          device_id,
          &err,
          attach_refused_out))
  {
    set_error(svc, (err != NULL) ? err : "filenotify: begin failed");
    free(svc->filenotify);
    svc->filenotify = NULL;
    return false;
  }
  return true;
}

bool az_iot_e2e_service_file_notification_seen(const az_iot_e2e_service* svc, const char* needle)
{
  return svc->filenotify != NULL && e2e_amqp_filenotify_seen(svc->filenotify, needle);
}

void az_iot_e2e_service_file_notification_stats(
    const az_iot_e2e_service* svc,
    int* out_delivered,
    int* out_captured,
    int* out_released,
    int* out_unwatched,
    int* out_unparsed)
{
  if (svc->filenotify != NULL)
  {
    e2e_amqp_filenotify_stats(
        svc->filenotify, out_delivered, out_captured, out_released, out_unwatched, out_unparsed);
    return;
  }
  if (out_delivered != NULL)
  {
    *out_delivered = 0;
  }
  if (out_captured != NULL)
  {
    *out_captured = 0;
  }
  if (out_released != NULL)
  {
    *out_released = 0;
  }
  if (out_unwatched != NULL)
  {
    *out_unwatched = 0;
  }
  if (out_unparsed != NULL)
  {
    *out_unparsed = 0;
  }
}

void az_iot_e2e_service_file_notification_dump(const az_iot_e2e_service* svc)
{
  if (svc->filenotify != NULL)
  {
    e2e_amqp_filenotify_dump(svc->filenotify);
  }
}

void az_iot_e2e_service_file_notification_watch_end(az_iot_e2e_service* svc)
{
  if (svc->filenotify != NULL)
  {
    e2e_amqp_filenotify_end(svc->filenotify);
    free(svc->filenotify);
    svc->filenotify = NULL;
  }
}

bool az_iot_e2e_service_send_c2d(
    az_iot_e2e_service* svc,
    const char* device_id,
    const uint8_t* payload,
    size_t payload_len)
{
  return az_iot_e2e_service_send_c2d_with_properties(svc, device_id, payload, payload_len, NULL);
}

bool az_iot_e2e_service_send_c2d_with_properties(
    az_iot_e2e_service* svc,
    const char* device_id,
    const uint8_t* payload,
    size_t payload_len,
    const az_iot_e2e_c2d_properties* properties)
{
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  if (!hub_authorization_create(svc, &svc->hub_info, authorization, sizeof(authorization)))
  {
    set_error(svc, "c2d: failed to build the hub authorization");
    return false;
  }

  const char* err = NULL;
  if (!e2e_amqp_send_c2d(
          svc->hub_info.host,
          hub_cbs_token_type(svc),
          authorization,
          device_id,
          payload,
          payload_len,
          properties,
          &err))
  {
    set_error(svc, (err != NULL) ? err : "c2d: send failed");
    return false;
  }
  return true;
}

/** @brief Writes the Authorization value of a REST request to @p out. */
static bool build_rest_authorization(az_iot_e2e_service* svc, char* out, size_t out_size)
{
  if (!hub_authorization_create(svc, &svc->hub_info, out, out_size))
  {
    set_error(svc, "rest: failed to build the hub authorization");
    return false;
  }
  return true;
}

static void log_failed_attempt(
    const e2e_http_request* r,
    const char* host,
    const char* method,
    const char* path,
    int attempt,
    long elapsed_s);

/** @brief Start the next attempt of @p c on a new connection. */
static bool begin_attempt(az_iot_e2e_service* svc, rest_call* c)
{
  c->attempt++;
  c->attempt_start = time(NULL);
  c->next_attempt_at = 0;
  if (!e2e_http_begin(c->http, svc->hub_info.host, c->method, c->path, c->authorization, c->body))
  {
    set_error(svc, e2e_http_error(c->http));
    return false;
  }
  return true;
}

/**
 * @brief Start a REST request in @p slot, replacing any previous one there.
 * @param idempotent The request may be sent again whatever stage it reached (see poll_slot()).
 */
static bool begin_request_in(
    az_iot_e2e_service* svc,
    int slot,
    const char* method,
    const char* path,
    const char* authorization,
    const char* body,
    bool idempotent)
{
  end_slot(svc, slot);
  rest_call* c = &svc->rest[slot];
  c->http = (e2e_http_request*)calloc(1, sizeof(*c->http));
  c->body = (body != NULL) ? (char*)malloc(strlen(body) + 1) : NULL;
  if (c->http == NULL || (body != NULL && c->body == NULL))
  {
    end_slot(svc, slot);
    set_error(svc, "rest: out of memory");
    return false;
  }
  if (body != NULL)
  {
    memcpy(c->body, body, strlen(body) + 1);
  }
  c->method = method;
  snprintf(c->path, sizeof(c->path), "%s", path);
  snprintf(c->authorization, sizeof(c->authorization), "%s", authorization);
  c->idempotent = idempotent;
  if (!begin_attempt(svc, c))
  {
    end_slot(svc, slot);
    return false;
  }
  return true;
}

/** @brief Start a REST request in the single-request slot. */
static bool begin_request(
    az_iot_e2e_service* svc,
    const char* method,
    const char* path,
    const char* authorization,
    const char* body,
    bool idempotent)
{
  return begin_request_in(svc, 0, method, path, authorization, body, idempotent);
}

/** @brief Start a direct-method invocation in @p slot. */
static bool begin_method_invoke(
    az_iot_e2e_service* svc,
    int slot,
    const char* device_id,
    const char* method_name,
    const char* json_payload,
    int response_timeout_s,
    int connect_timeout_s)
{
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  if (!build_rest_authorization(svc, authorization, sizeof(authorization)))
  {
    return false;
  }
  char path[256];
  snprintf(path, sizeof(path), "/twins/%s/methods?api-version=%s", device_id, E2E_API_VERSION);
  char body[2048];
  int n = snprintf(
      body,
      sizeof(body),
      "{\"methodName\":\"%s\",\"responseTimeoutInSeconds\":%d,"
      "\"connectTimeoutInSeconds\":%d,\"payload\":%s}",
      method_name,
      response_timeout_s,
      connect_timeout_s,
      (json_payload != NULL) ? json_payload : "null");
  if (n < 0 || n >= (int)sizeof(body))
  {
    set_error(svc, "rest: method invocation body too large");
    return false;
  }
  return begin_request_in(svc, slot, "POST", path, authorization, body, false);
}

bool az_iot_e2e_service_method_invoke_begin(
    az_iot_e2e_service* svc,
    const char* device_id,
    const char* method_name,
    const char* json_payload)
{
  return az_iot_e2e_service_method_invoke_with_timeout_begin(
      svc, device_id, method_name, json_payload, 30, 30);
}

bool az_iot_e2e_service_method_invoke_with_timeout_begin(
    az_iot_e2e_service* svc,
    const char* device_id,
    const char* method_name,
    const char* json_payload,
    int response_timeout_s,
    int connect_timeout_s)
{
  return begin_method_invoke(
      svc, 0, device_id, method_name, json_payload, response_timeout_s, connect_timeout_s);
}

int az_iot_e2e_service_method_invoke_start(
    az_iot_e2e_service* svc,
    const char* device_id,
    const char* method_name,
    const char* json_payload,
    int response_timeout_s,
    int connect_timeout_s)
{
  for (int slot = 1; slot < AZ_IOT_E2E_SERVICE_MAX_REQUESTS; slot++)
  {
    if (svc->rest[slot].http == NULL)
    {
      return begin_method_invoke(
                 svc,
                 slot,
                 device_id,
                 method_name,
                 json_payload,
                 response_timeout_s,
                 connect_timeout_s)
          ? slot
          : -1;
    }
  }
  set_error(svc, "rest: no free request slot");
  return -1;
}

bool az_iot_e2e_service_twin_get_begin(az_iot_e2e_service* svc, const char* device_id)
{
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  if (!build_rest_authorization(svc, authorization, sizeof(authorization)))
  {
    return false;
  }
  char path[256];
  snprintf(path, sizeof(path), "/twins/%s?api-version=%s", device_id, E2E_API_VERSION);
  return begin_request(svc, "GET", path, authorization, NULL, true);
}

bool az_iot_e2e_service_twin_patch_desired_begin(
    az_iot_e2e_service* svc,
    const char* device_id,
    const char* desired_json)
{
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  if (!build_rest_authorization(svc, authorization, sizeof(authorization)))
  {
    return false;
  }
  char path[256];
  snprintf(path, sizeof(path), "/twins/%s?api-version=%s", device_id, E2E_API_VERSION);
  /* Large enough for a software updates deployment desired PATCH (~3 KB: signed JWS +
   * escaped v5 manifest) wrapped in the properties/desired envelope. */
  char body[4096];
  snprintf(
      body,
      sizeof(body),
      "{\"properties\":{\"desired\":%s}}",
      (desired_json != NULL) ? desired_json : "{}");
  /* Sent again after a lost response, it sets the same values. */
  return begin_request(svc, "PATCH", path, authorization, body, true);
}

/**
 * @brief Advance REST slot @p slot; on completion copy out and release it.
 *
 * An attempt that fails, or an idempotent one without a response after
 * #E2E_HTTPS_IDEMPOTENT_TIMEOUT_S, is logged and sent again on a new connection when
 * e2e_http_retry_is_safe() allows it, up to #E2E_HTTPS_ATTEMPTS times,
 * #E2E_HTTPS_RETRY_PAUSE_MS apart.
 */
static int poll_slot(
    az_iot_e2e_service* svc,
    int slot,
    int* out_http_status,
    char* resp_buf,
    size_t resp_buf_size)
{
  rest_call* c = &svc->rest[slot];
  if (c->http == NULL)
  {
    set_error(svc, "rest: no request in flight");
    return -1;
  }
  if (c->next_attempt_at != 0)
  {
    if (time(NULL) < c->next_attempt_at)
    {
      return 0;
    }
    if (!begin_attempt(svc, c))
    {
      end_slot(svc, slot);
      return -1;
    }
  }

  e2e_http_request* r = c->http;
  int rc = e2e_http_poll(r);
  const long elapsed_s = (long)(time(NULL) - c->attempt_start);
  if (rc == 0 && !(c->idempotent && elapsed_s >= E2E_HTTPS_IDEMPOTENT_TIMEOUT_S))
  {
    return 0;
  }
  if (rc != 1)
  {
    log_failed_attempt(r, svc->hub_info.host, c->method, c->path, c->attempt, elapsed_s);
    if (c->attempt < E2E_HTTPS_ATTEMPTS && e2e_http_retry_is_safe(r, c->idempotent))
    {
      e2e_http_end(r);
      memset(r, 0, sizeof(*r));
      c->next_attempt_at = time(NULL) + (time_t)(E2E_HTTPS_RETRY_PAUSE_MS / 1000u);
      return 0;
    }
    rc = -1;
  }

  /* A status line is reported even when the rest of the response did not arrive. */
  if (out_http_status != NULL && e2e_http_status(r) != 0)
  {
    *out_http_status = e2e_http_status(r);
  }
  if (rc == 1)
  {
    if (resp_buf != NULL && resp_buf_size > 0)
    {
      int body_len = 0;
      const uint8_t* body = e2e_http_body(r, &body_len);
      size_t copy = (size_t)body_len;
      if (copy > resp_buf_size - 1)
      {
        copy = resp_buf_size - 1;
      }
      memcpy(resp_buf, body, copy);
      resp_buf[copy] = '\0';
    }
  }
  else
  {
    set_error(svc, e2e_http_error(r) != NULL ? e2e_http_error(r) : "rest: no complete response");
  }

  end_slot(svc, slot);
  return rc;
}

int az_iot_e2e_service_request_poll(
    az_iot_e2e_service* svc,
    int* out_http_status,
    char* resp_buf,
    size_t resp_buf_size)
{
  return poll_slot(svc, 0, out_http_status, resp_buf, resp_buf_size);
}

int az_iot_e2e_service_request_poll_handle(
    az_iot_e2e_service* svc,
    int handle,
    int* out_http_status,
    char* resp_buf,
    size_t resp_buf_size)
{
  if (handle < 1 || handle >= AZ_IOT_E2E_SERVICE_MAX_REQUESTS)
  {
    set_error(svc, "rest: invalid request handle");
    return -1;
  }
  return poll_slot(svc, handle, out_http_status, resp_buf, resp_buf_size);
}

bool az_iot_e2e_service_request_is_sent(const az_iot_e2e_service* svc, int handle)
{
  if (svc == NULL || handle < 1 || handle >= AZ_IOT_E2E_SERVICE_MAX_REQUESTS
      || svc->rest[handle].http == NULL)
  {
    return false;
  }
  const e2e_http_request* r = svc->rest[handle].http;
  return r->phase == E2E_HTTP_PHASE_READING || r->phase == E2E_HTTP_PHASE_DONE;
}

void az_iot_e2e_service_request_cancel(az_iot_e2e_service* svc, int handle)
{
  if (handle >= 1 && handle < AZ_IOT_E2E_SERVICE_MAX_REQUESTS)
  {
    end_slot(svc, handle);
  }
}

/* ---- Device-side HTTPS helper --------------------------------------------- */

/* Read a whole file into a NUL-terminated heap buffer (caller frees). */
static char* read_file_alloc(const char* path)
{
#ifdef _WIN32
  FILE* f = NULL;
  if (fopen_s(&f, path, "rb") != 0 || f == NULL)
  {
    return NULL;
  }
#else
  FILE* f = fopen(path, "rb");
  if (f == NULL)
  {
    return NULL;
  }
#endif
  char* buf = NULL;
  if (fseek(f, 0, SEEK_END) == 0)
  {
    long size = ftell(f);
    if (size >= 0 && fseek(f, 0, SEEK_SET) == 0)
    {
      buf = (char*)malloc((size_t)size + 1);
      if (buf != NULL)
      {
        size_t got = fread(buf, 1, (size_t)size, f);
        buf[got] = '\0';
      }
    }
  }
  fclose(f);
  return buf;
}

/** @brief Waits @p ms milliseconds between two attempts of a request. */
static void pause_between_attempts(unsigned ms)
{
#ifdef _WIN32
  Sleep(ms);
#else
  struct timespec delay = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
  (void)nanosleep(&delay, NULL);
#endif
}

/**
 * @brief Logs why an attempt of @p method on @p host @p path failed, without the query
 * string (it can hold a SAS token).
 */
static void log_failed_attempt(
    const e2e_http_request* r,
    const char* host,
    const char* method,
    const char* path,
    int attempt,
    long elapsed_s)
{
  const char* err = e2e_http_error(r);
  const char* native = (const char*)r->transport_storage.last_error_message;
  (void)fprintf(
      stderr,
      "[e2e] HTTPS %s %s%.*s, attempt %d of %d, after %lds: %s%s; %d of %d request bytes sent, "
      "%d response bytes received%s%s\n",
      method,
      host,
      (int)strcspn(path, "?"),
      path,
      attempt,
      E2E_HTTPS_ATTEMPTS,
      elapsed_s,
      err != NULL ? err : "no complete response while ",
      err != NULL ? "" : e2e_http_phase_name(r->phase),
      r->request_sent,
      r->request_len,
      r->response_len,
      native[0] != '\0' ? "; transport: " : "",
      native);
}

/**
 * @brief Sends one HTTPS request and waits for its response.
 *
 * A request with no response yet is sent again on a new connection, up to
 * #E2E_HTTPS_ATTEMPTS times, when e2e_http_retry_is_safe() allows it. An @p idempotent
 * request is abandoned after #E2E_HTTPS_IDEMPOTENT_TIMEOUT_S rather than
 * #E2E_HTTPS_TIMEOUT_S, as it can be retried whatever stage it reached.
 *
 * @return true when a complete response arrived. @p out_status is set once a status line
 * arrived; the other outputs once the header block did, even with an incomplete body.
 */
static bool https_request(
    const char* host,
    const char* method,
    const char* path,
    const char* authorization,
    const char* client_cert_path,
    const char* client_key_path,
    const char* content_type,
    const char* extra_header,
    const void* body,
    size_t body_len,
    bool idempotent,
    int* out_status,
    char* resp_buf,
    size_t resp_buf_size,
    size_t* out_resp_len,
    unsigned* out_retry_after)
{
  char* cert_pem = (client_cert_path != NULL) ? read_file_alloc(client_cert_path) : NULL;
  char* key_pem = (client_key_path != NULL) ? read_file_alloc(client_key_path) : NULL;
  if ((client_cert_path != NULL && cert_pem == NULL)
      || (client_key_path != NULL && key_pem == NULL))
  {
    free(cert_pem);
    free(key_pem);
    return false;
  }

  e2e_http_request* r = (e2e_http_request*)calloc(1, sizeof(*r));
  if (r == NULL)
  {
    free(cert_pem);
    free(key_pem);
    return false;
  }

  const long timeout_s = idempotent ? E2E_HTTPS_IDEMPOTENT_TIMEOUT_S : E2E_HTTPS_TIMEOUT_S;
  bool ok = false;
  for (int attempt = 1; attempt <= E2E_HTTPS_ATTEMPTS; attempt++)
  {
    if (attempt > 1)
    {
      pause_between_attempts(E2E_HTTPS_RETRY_PAUSE_MS);
    }

    time_t start = time(NULL);
    bool begun = e2e_http_begin_ex(
        r,
        host,
        method,
        path,
        authorization,
        content_type,
        extra_header,
        body,
        body_len,
        cert_pem,
        key_pem);
    int rc = -1;
    if (begun)
    {
      do
      {
        rc = e2e_http_poll(r);
      } while (rc == 0 && (time(NULL) - start) < timeout_s);
    }
    ok = rc == 1;
    if (!ok)
    {
      log_failed_attempt(r, host, method, path, attempt, (long)(time(NULL) - start));
    }
    bool retry = !ok && begun && e2e_http_retry_is_safe(r, idempotent);
    if (!retry)
    {
      break;
    }
    e2e_http_end(r);
  }

  if (out_status != NULL && e2e_http_status(r) != 0)
  {
    *out_status = e2e_http_status(r);
  }
  if (r->headers_done)
  {
    if (out_retry_after != NULL)
    {
      *out_retry_after = e2e_http_retry_after(r);
    }
    int b_len = 0;
    const uint8_t* b = e2e_http_body(r, &b_len);
    size_t copy = (size_t)b_len;
    if (resp_buf != NULL && resp_buf_size > 0)
    {
      if (copy > resp_buf_size - 1)
      {
        copy = resp_buf_size - 1;
      }
      memcpy(resp_buf, b, copy);
      resp_buf[copy] = '\0';
    }
    if (out_resp_len != NULL)
    {
      *out_resp_len = copy;
    }
  }

  e2e_http_end(r);
  free(r);
  free(cert_pem);
  free(key_pem);
  return ok;
}

bool az_iot_e2e_https_request(
    const char* host,
    const char* method,
    const char* path,
    const char* client_cert_path,
    const char* client_key_path,
    const char* content_type,
    const char* extra_header,
    const void* body,
    size_t body_len,
    int* out_status,
    char* resp_buf,
    size_t resp_buf_size,
    size_t* out_resp_len)
{
  return https_request(
      host,
      method,
      path,
      NULL,
      client_cert_path,
      client_key_path,
      content_type,
      extra_header,
      body,
      body_len,
      false,
      out_status,
      resp_buf,
      resp_buf_size,
      out_resp_len,
      NULL);
}

bool az_iot_e2e_https_request_auth(
    const char* host,
    const char* method,
    const char* path,
    const char* authorization,
    const char* content_type,
    const void* body,
    size_t body_len,
    int* out_status,
    char* resp_buf,
    size_t resp_buf_size,
    size_t* out_resp_len,
    unsigned* out_retry_after)
{
  return https_request(
      host,
      method,
      path,
      authorization,
      NULL,
      NULL,
      content_type,
      NULL,
      body,
      body_len,
      false,
      out_status,
      resp_buf,
      resp_buf_size,
      out_resp_len,
      out_retry_after);
}

/* ---- DPS service: individual enrollments -------------------------------------- */

#define E2E_DPS_API_VERSION "2021-10-01"

/**
 * @brief The DPS service host and the Authorization value of a DPS service call.
 *
 * With IOT_DPS_SERVICE_HOSTNAME and IOT_DPS_SERVICE_ACCESS_TOKEN both set: that host and
 * "Bearer <token>" (Microsoft Entra ID; works on a DPS with local authentication disabled).
 * Otherwise: the host of IOT_DPS_CONNECTION_STRING and a SAS token signed with its policy.
 */
static bool dps_service_authorization_get(
    e2e_conn_info* info,
    char* authorization,
    size_t authorization_size)
{
  char access_token[E2E_HUB_AUTHORIZATION_MAX];
  memset(info, 0, sizeof(*info));
  if (!env_copy_optional("IOT_DPS_SERVICE_HOSTNAME", info->host, sizeof(info->host))
      || !env_copy_optional("IOT_DPS_SERVICE_ACCESS_TOKEN", access_token, sizeof(access_token)))
  {
    (void)fprintf(
        stderr, "[e2e] IOT_DPS_SERVICE_HOSTNAME or IOT_DPS_SERVICE_ACCESS_TOKEN is too long\n");
    return false;
  }
  if (info->host[0] != '\0' && access_token[0] != '\0')
  {
    const int length = snprintf(authorization, authorization_size, "Bearer %s", access_token);
    if (length <= 0 || (size_t)length >= authorization_size)
    {
      (void)fprintf(stderr, "[e2e] IOT_DPS_SERVICE_ACCESS_TOKEN is too long\n");
      return false;
    }
    return true;
  }
  char connection_string[512];
  return env_copy("IOT_DPS_CONNECTION_STRING", connection_string, sizeof(connection_string))
      && e2e_conn_info_parse(connection_string, info)
      && e2e_sas_token_create(
             info->host,
             info->key_name,
             info->key,
             true,
             sas_expiry(),
             authorization,
             authorization_size);
}

/**
 * @brief A DPS service REST call; true for a 2xx (or 404 when @p allow_404).
 *
 * A stalled PUT or DELETE is sent again. DPS refuses a resent PUT with 409 when the first one
 * created the enrollment, so the caller settles that case. @p out_status (optional) receives
 * the last HTTP status, 0 when none arrived.
 */
static bool dps_service_call(
    const char* method,
    const char* path,
    const char* body,
    bool allow_404,
    int* out_status)
{
  e2e_conn_info info;
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  if (!dps_service_authorization_get(&info, authorization, sizeof(authorization)))
  {
    return false;
  }
  int status = 0;
  char resp[1024] = { 0 };
  bool ok = https_request(
      info.host,
      method,
      path,
      authorization,
      NULL,
      NULL,
      body != NULL ? "application/json" : NULL,
      strcmp(method, "DELETE") == 0 ? "If-Match: *" : NULL,
      body,
      body != NULL ? strlen(body) : 0,
      strcmp(method, "PUT") == 0 || strcmp(method, "DELETE") == 0,
      &status,
      resp,
      sizeof(resp),
      NULL,
      NULL);
  bool done = ok && ((status >= 200 && status < 300) || (allow_404 && status == 404));
  if (!done)
  {
    (void)fprintf(stderr, "[e2e] DPS service %s %s: HTTP %d %s\n", method, path, status, resp);
  }
  if (out_status != NULL)
  {
    *out_status = status;
  }
  return done;
}

/**
 * @brief Reads the individual enrollment at @p path: whether it is that of @p registration_id
 * and assigns @p device_id (NULL: @p registration_id).
 */
static bool dps_enrollment_assigns(
    const char* path,
    const char* registration_id,
    const char* device_id)
{
  e2e_conn_info info;
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  if (!dps_service_authorization_get(&info, authorization, sizeof(authorization)))
  {
    return false;
  }
  int status = 0;
  char resp[4096] = { 0 };
  bool read = https_request(
      info.host,
      "GET",
      path,
      authorization,
      NULL,
      NULL,
      NULL,
      NULL,
      NULL,
      0,
      true,
      &status,
      resp,
      sizeof(resp),
      NULL,
      NULL);
  bool ok = read && status == 200
      && e2e_dps_enrollment_assigns_device(resp, registration_id, device_id);
  (void)fprintf(
      stderr,
      "[e2e] DPS service GET %s: HTTP %d, %s\n",
      path,
      status,
      ok ? "as requested" : "not as requested");
  return ok;
}

bool az_iot_e2e_dps_tpm_enrollment_create(
    const char* registration_id,
    const char* endorsement_key_base64,
    const char* device_id)
{
  char path[256];
  char body[2048];
  int n = snprintf(
      path, sizeof(path), "/enrollments/%s?api-version=" E2E_DPS_API_VERSION, registration_id);
  int m = snprintf(
      body,
      sizeof(body),
      "{\"registrationId\":\"%s\",%s%s%s\"attestation\":{\"type\":\"tpm\",\"tpm\":"
      "{\"endorsementKey\":\"%s\"}}}",
      registration_id,
      device_id != NULL ? "\"deviceId\":\"" : "",
      device_id != NULL ? device_id : "",
      device_id != NULL ? "\"," : "",
      endorsement_key_base64);
  if (n <= 0 || (size_t)n >= sizeof(path) || m <= 0 || (size_t)m >= sizeof(body))
  {
    return false;
  }
  int status = 0;
  return dps_service_call("PUT", path, body, false, &status)
      || (status == 409 && dps_enrollment_assigns(path, registration_id, device_id));
}

/** @brief Deletes the registration record of @p registration_id; a missing one counts as deleted.
 */
static bool dps_registration_delete(const char* registration_id)
{
  char path[256];
  int n = snprintf(
      path, sizeof(path), "/registrations/%s?api-version=" E2E_DPS_API_VERSION, registration_id);
  return n > 0 && (size_t)n < sizeof(path) && dps_service_call("DELETE", path, NULL, true, NULL);
}

bool az_iot_e2e_dps_enrollment_delete(const char* registration_id)
{
  char path[256];
  bool ok = dps_registration_delete(registration_id);
  int n = snprintf(
      path, sizeof(path), "/enrollments/%s?api-version=" E2E_DPS_API_VERSION, registration_id);
  return n > 0 && (size_t)n < sizeof(path) && dps_service_call("DELETE", path, NULL, true, NULL)
      && ok;
}

bool az_iot_e2e_service_device_delete(az_iot_e2e_service* svc, const char* device_id)
{
  /* The Entra access token when set. Else the policy of IOTHUB_REGISTRY_CONNECTION_STRING
   * (RegistryWrite) when set, else that of the service's hub connection string. The request
   * always goes to the service's host: a hub with a separate device hostname refuses service
   * operations on it. */
  e2e_conn_info info = svc->hub_info;
  char cs[512];
  if (svc->hub_bearer_authorization[0] == '\0'
      && env_copy("IOTHUB_REGISTRY_CONNECTION_STRING", cs, sizeof(cs)))
  {
    e2e_conn_info registry;
    if (!e2e_conn_info_parse(cs, &registry))
    {
      (void)fprintf(stderr, "[e2e] IOTHUB_REGISTRY_CONNECTION_STRING is malformed\n");
      return false;
    }
    memcpy(info.key_name, registry.key_name, sizeof(info.key_name));
    memcpy(info.key, registry.key, sizeof(info.key));
  }
  char authorization[E2E_HUB_AUTHORIZATION_MAX];
  char path[256];
  int n = snprintf(path, sizeof(path), "/devices/%s?api-version=%s", device_id, E2E_API_VERSION);
  if (n <= 0 || (size_t)n >= sizeof(path)
      || !hub_authorization_create(svc, &info, authorization, sizeof(authorization)))
  {
    return false;
  }
  int status = 0;
  char resp[512] = { 0 };
  bool ok = https_request(
      info.host,
      "DELETE",
      path,
      authorization,
      NULL,
      NULL,
      NULL,
      "If-Match: \"*\"",
      NULL,
      0,
      true,
      &status,
      resp,
      sizeof(resp),
      NULL,
      NULL);
  bool done = ok && ((status >= 200 && status < 300) || status == 404);
  if (!done)
  {
    (void)fprintf(stderr, "[e2e] hub DELETE /devices/%s: HTTP %d %s\n", device_id, status, resp);
  }
  return done;
}
