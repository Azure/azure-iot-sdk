// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* Software updates client (Phase 1) unit tests. Drives the state machine through the public
 * API + the in-memory mock_mqtt_iface, with recording platform hooks and crypto backend.
 *
 * The manifest is taken from azure-sdk-for-c's own parser tests (the only known
 * parser-valid v5 manifest) and wrapped in the software updates updateMetadata object. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cmocka.h>

#include <azure/core/az_base64.h>
#include <azure/core/az_json.h>
#include <azure/core/az_span.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_log_components.h"

#include "internal/connection_client_internal.h"
#include "internal/mono_time.h"
#include "../../src/features/su/internal/su_channel_internal.h"
#include "../../src/features/su/internal/su_internal.h"
#include "azure/iot/az_iot_mqtt_iface.h"
#include "azure/iot/az_iot_result.h"
#include "azure/iot/az_iot_su.h"

#include "support/mock_mqtt_iface.h"
#include "support/test_provider.h"
#include "support/subscription_ack.h"
#include "support/su_error_cases.h"

/* ------------------------------------------------------------------------- */
/* parser-valid payloads (from azure-sdk-for-c test_az_iot_adu.c)            */
/* ------------------------------------------------------------------------- */

/* The escaped updateManifest property shared by both payload shapes; `%s` is
 * the manifest version. */
#define SU_TEST_MANIFEST_PROPERTY                                                               \
  "\"updateManifest\":\"{\\\"manifestVersion\\\":\\\"5\\\",\\\"updateId\\\":{\\\"provider\\\":" \
  "\\\"Contoso\\\",\\\"name\\\":\\\"Foobar\\\",\\\"version\\\":\\\"%s\\\"},"                    \
  "\\\"compatibility\\\":[{\\\"deviceManufacturer\\\":\\\"Contoso\\\",\\\"deviceModel\\\":"     \
  "\\\"Foobar\\\"}],\\\"instructions\\\":{\\\"steps\\\":[{\\\"handler\\\":\\\"microsoft/"       \
  "swupdate:1\\\",\\\"files\\\":[\\\"f2f4a804ca17afbae\\\"],\\\"handlerProperties\\\":{"        \
  "\\\"installedCriteria\\\":\\\"1.0\\\"}}]},\\\"files\\\":{\\\"f2f4a804ca17afbae\\\":{"        \
  "\\\"fileName\\\":\\\"iot-middleware-sample-adu-v1.1\\\",\\\"sizeInBytes\\\":844976,"         \
  "\\\"hashes\\\":{\\\"sha256\\\":\\\"xsoCnYAMkZZ7m9RL9Vyg9jKfFehCNxyuPFaJVM/"                  \
  "WBi0=\\\"}}},\\\"createdDateTime\\\":\\\"2022-07-07T03:02:48.8449038Z\\\"}\""

/* A single-step, single-file v5 deployment as the updateMetadata object the
 * channel delivers. Filled with workflow id, manifest version and a
 * structurally-valid JWS (see signed_patch()): core fully parses the JWS/SJWK
 * chain even though the mock crypto backend ignores the signature bytes. The
 * unknown property must be skipped. */
static const char k_patch_fmt[]
    = "{\"workflowId\":\"%s\",\"futureField\":{\"a\":[1,2]}," SU_TEST_MANIFEST_PROPERTY ","
      "\"updateManifestSignature\":\"%s\","
      "\"fileUrls\":{\"f2f4a804ca17afbae\":\"http://example.com/payload.bin\"}}";

/* The fixed digest the mock SHA-256 returns; the JWS payload below carries its
 * base64, so the manifest-binding check (step 6 of verify) passes regardless of
 * the actual manifest bytes. */
#define SU_TEST_HASH_BYTE 0xAB

/* The base64 SHA-256 the test manifest carries for its single file. The
 * streaming file-hash mock returns the decoded bytes so verification passes;
 * the mismatch test overrides it. */
#define SU_TEST_FILE_HASH_B64 "xsoCnYAMkZZ7m9RL9Vyg9jKfFehCNxyuPFaJVM/WBi0="

/* Capacity of a test-built update payload. */
#define SU_TEST_PATCH_SIZE 16384

/* Persisted-record header size and format version (su_client.c). */
#define SU_TEST_PERSIST_HEADER_SIZE 48u
#define SU_TEST_PERSIST_VERSION 4

/* Workspace for clients a test builds beside the fixture's; one extra byte
 * lets a test pass an unaligned workspace. */
static uint8_t g_second_workspace[AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE + 1];

/* Root key trusted to sign the SJWK; matched by `kid`. The mock verify hook
 * ignores the key bytes, so dummy modulus/exponent are sufficient here. */
static const uint8_t k_root_mod[] = { 0x01, 0x02, 0x03 };
static const uint8_t k_root_exp[] = { 0x01, 0x00, 0x01 };
static const az_iot_su_root_key k_root_keys[]
    = { { "testkid", k_root_mod, sizeof(k_root_mod), k_root_exp, sizeof(k_root_exp), false } };

/* base64url-encode `data` into a NUL-terminated C string. az_core 1.5.0 ships
 * only standard base64 encode, so we translate +/ to -_ and drop padding. */
static void b64url_str(const void* data, int32_t len, char* dst, int32_t cap)
{
  int32_t w = 0;
  assert_true(az_result_succeeded(az_base64_encode(
      az_span_create((uint8_t*)dst, cap), az_span_create((uint8_t*)(uintptr_t)data, len), &w)));
  int32_t out = 0;
  for (int32_t i = 0; i < w; ++i)
  {
    char c = dst[i];
    if (c == '=')
    {
      continue;
    }
    if (c == '+')
    {
      c = '-';
    }
    else if (c == '/')
    {
      c = '_';
    }
    dst[out++] = c;
  }
  assert_true(out < cap);
  dst[out] = '\0';
}

/* Write `"name":"aaa...",` with `len` filler bytes into `dst`, or "" when `len` is 0. */
static void pad_property(char* dst, size_t cap, const char* name, size_t len)
{
  dst[0] = '\0';
  if (len == 0)
  {
    return;
  }
  int n = snprintf(dst, cap, "\"%s\":\"", name);
  assert_true(n > 0 && (size_t)n + len + 3 < cap);
  memset(dst + n, 'a', len);
  memcpy(dst + (size_t)n + len, "\",", 3);
}

/* Build a structurally-valid manifest JWS: header carries alg=RS256 + an SJWK
 * (itself a JWS over a JWK signing key, signed by the root key `root_kid`); the
 * payload carries SHA-256(manifest) so the binding check passes. Signature bytes
 * are arbitrary because the mock backend does not validate them.
 * `jwk_pad` and `hdr_pad` add that many bytes of an unknown property to the
 * signing JWK and to the manifest JWS header. `escaped_n` encodes the modulus as
 * standard base64 with JSON-escaped slashes, as some serializers emit it. */
/* alg written into both JWS headers. */
static const char* g_jws_alg = "RS256";

static void build_jws_ex(
    char* out,
    int32_t out_cap,
    size_t jwk_pad,
    size_t hdr_pad,
    bool escaped_n,
    const char* root_kid)
{
  static char pad[16384];

  uint8_t fixed_hash[32];
  memset(fixed_hash, SU_TEST_HASH_BYTE, sizeof(fixed_hash));
  char hash_b64[64];
  int32_t w = 0;
  assert_true(az_result_succeeded(az_base64_encode(
      az_span_create((uint8_t*)hash_b64, (int32_t)sizeof(hash_b64)),
      az_span_create(fixed_hash, (int32_t)sizeof(fixed_hash)),
      &w)));
  hash_b64[w] = '\0';

  char pl_json[128];
  snprintf(pl_json, sizeof(pl_json), "{\"sha256\":\"%s\"}", hash_b64);
  char pl_b64[256];
  b64url_str(pl_json, (int32_t)strlen(pl_json), pl_b64, (int32_t)sizeof(pl_b64));

  char sjwk_hdr[320];
  snprintf(sjwk_hdr, sizeof(sjwk_hdr), "{\"alg\":\"%s\",\"kid\":\"%s\"}", g_jws_alg, root_kid);
  char shdr_b64[448];
  b64url_str(sjwk_hdr, (int32_t)strlen(sjwk_hdr), shdr_b64, (int32_t)sizeof(shdr_b64));

  char n_b64[32];
  char e_b64[16];
  b64url_str(k_root_mod, (int32_t)sizeof(k_root_mod), n_b64, (int32_t)sizeof(n_b64));
  b64url_str(k_root_exp, (int32_t)sizeof(k_root_exp), e_b64, (int32_t)sizeof(e_b64));
  if (escaped_n)
  {
    /* Standard base64 of FF FF FF is "////". */
    snprintf(n_b64, sizeof(n_b64), "\\/\\/\\/\\/");
  }
  pad_property(pad, sizeof(pad), "x5t", jwk_pad);
  static char sp_json[16384];
  int n = snprintf(
      sp_json, sizeof(sp_json), "{\"kty\":\"RSA\",%s\"n\":\"%s\",\"e\":\"%s\"}", pad, n_b64, e_b64);
  assert_true(n > 0 && (size_t)n < sizeof(sp_json));
  static char sp_b64[24576];
  b64url_str(sp_json, (int32_t)strlen(sp_json), sp_b64, (int32_t)sizeof(sp_b64));

  const uint8_t dummy_sig[] = { 0xDE, 0xAD, 0xBE, 0xEF };
  char sig_b64[16];
  b64url_str(dummy_sig, (int32_t)sizeof(dummy_sig), sig_b64, (int32_t)sizeof(sig_b64));

  static char sjwk[24576];
  n = snprintf(sjwk, sizeof(sjwk), "%s.%s.%s", shdr_b64, sp_b64, sig_b64);
  assert_true(n > 0 && (size_t)n < sizeof(sjwk));

  pad_property(pad, sizeof(pad), "x5c", hdr_pad);
  static char mhdr_json[49152];
  n = snprintf(
      mhdr_json, sizeof(mhdr_json), "{\"alg\":\"%s\",%s\"sjwk\":\"%s\"}", g_jws_alg, pad, sjwk);
  assert_true(n > 0 && (size_t)n < sizeof(mhdr_json));
  static char mhdr_b64[65536];
  b64url_str(mhdr_json, (int32_t)strlen(mhdr_json), mhdr_b64, (int32_t)sizeof(mhdr_b64));

  n = snprintf(out, (size_t)out_cap, "%s.%s.%s", mhdr_b64, pl_b64, sig_b64);
  assert_true(n > 0 && n < out_cap);
}

static void build_jws(char* out, int32_t out_cap)
{
  build_jws_ex(out, out_cap, 0, 0, false, "testkid");
}

/* Build a single-step payload with a caller-chosen workflow `id` and manifest
 * `version`. Returns a static buffer, valid until the next call. */
static const char* build_patch_ex(const char* id, const char* version)
{
  static char patch[4096];
  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));
  int n = snprintf(patch, sizeof(patch), k_patch_fmt, id, version, jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  return patch;
}

/* Build a single-step payload with the default manifest version ("1.1"). */
static const char* build_patch(const char* id) { return build_patch_ex(id, "1.1"); }

/* The default single-step deployment. */
static const char* signed_patch(void)
{
  return build_patch("51552a54-765e-419f-892a-c822549b6f38");
}

/* ------------------------------------------------------------------------- */
/* recording hooks                                                           */
/* ------------------------------------------------------------------------- */

typedef enum
{
  OP_VERIFY = 1,
  OP_IS_INSTALLED,
  OP_DOWNLOAD,
  OP_BACKUP,
  OP_INSTALL,
  OP_APPLY,
  OP_RESTORE,
  OP_CHOOSE_RELATED_FILE,
  OP_BUILD_FILE_FROM_RELATED,
  OP_WORKFLOW_ENDED
} op_kind;

#define MAX_OPS 96

typedef struct
{
  op_kind ops[MAX_OPS];
  uint32_t op_steps[MAX_OPS];
  size_t op_count;

  /* Configurable per-op return codes (default SUCCESS). */
  int32_t download_result;
  int32_t backup_result;
  int32_t install_result;
  int32_t apply_result;
  int32_t restore_result;
  int32_t is_installed_result;
  int32_t verify_result;
  int verify_calls;
  int verify_fail_call; /* when non-zero, only this 1-based verify_rs256 call fails */
  az_iot_result verify_error; /* what a failing verify returns; AZ_IOT_OK means AZ_IOT_ERR_AUTH */
  bool manifest_sha256_wrong; /* the manifest digest differs from the signed one */
  int sha256_calls; /* SHA-256 digests of something other than a file (the manifest) */
  bool manifest_sha256_fails; /* the manifest digest returns AZ_IOT_ERR_INTERNAL */

  bool install_in_progress_once; /* first install returns IN_PROGRESS */
  bool install_in_progress_consumed;

  /* Streaming per-file hash verification. */
  uint8_t file_hash[32]; /* what the incremental SHA-256 mock returns */
  size_t file_len; /* bytes the read-back mock serves */

  /* Persistence / resume. */
  int persist_failures; /* this many persist calls fail before one succeeds */
  int32_t persist_error; /* what a failing persist call returns; 0 means 1 */
  int persist_blob_failures; /* this many non-empty writes fail; erases succeed */
  int persist_calls;
  uint8_t persist_blob[AZ_IOT_SU_STATE_BLOB_MAX_SIZE(
      AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE,
      AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE,
      AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES)];
  size_t persist_len;
  bool have_persist;

  /* URL the last download was handed. */
  char last_download_url[128];

  /* Per-download record of the resolved manifest file, so a test can prove a
   * step-local file id maps to the right manifest entry. */
  int download_calls;
  char download_file_ids[MAX_OPS][32];
  char download_urls[MAX_OPS][64];

  /* Download handlers: per-file faults, by file id. */
  int download_in_progress; /* download_fn returns IN_PROGRESS this many times first */
  char download_fail_id[32]; /* download_fn fails for this file */
  char corrupt_file_id[32]; /* read_file_fn serves content that does not match its hash... */
  int corrupt_reads; /* ...this many times */

  /* Detached manifest file: read_file_fn serves this content for this file id. */
  const char* detached_file_content;
  char detached_file_id[32];
  bool detached_file_read_fails; /* read_file_fn fails for it */

  /* Key, exponent and signature of the last verify_rs256 call. */
  const uint8_t* first_verify_modulus; /* modulus of the first RS256 verify (the root key) */
  uint8_t verify_mod[8];
  size_t verify_mod_len;
  uint8_t verify_exp[8];
  size_t verify_exp_len;
  uint8_t verify_sig[8];
  size_t verify_sig_len;

  /* When set, is_installed sets these details on step is_installed_details_step of su_client. */
  az_iot_su_client* su_client;
  const char* is_installed_details;
  uint32_t is_installed_details_step;
  az_iot_result is_installed_details_result;
} hook_log;

/** @brief What the test download handler does and was asked. */
typedef struct
{
  hook_log* log;
  int choose_in_progress; /* choose returns IN_PROGRESS this many times first */
  int32_t choose_result;
  uint32_t chosen_index;
  int build_in_progress; /* build returns IN_PROGRESS this many times first */
  char build_fail_id[32]; /* build fails for this file */
  int choose_calls;
  int build_calls;
  int ended_calls;
  az_iot_su_outcome ended_outcomes[2]; /* of the first calls to workflow_ended_fn */
  char ended_last_file_id[2][32]; /* the id of the last file of their manifest */
  char built_file_id[32];
  char built_from_id[32];
  uint32_t built_file_index;
} delta_handler_log;

static void span_to_cstr(az_span s, char* out, size_t cap)
{
  size_t n = (size_t)az_span_size(s);
  if (n >= cap)
  {
    n = cap - 1;
  }
  if (n > 0)
  {
    memcpy(out, az_span_ptr(s), n);
  }
  out[n] = '\0';
}

static void log_op(hook_log* l, op_kind k, uint32_t step)
{
  if (l->op_count < MAX_OPS)
  {
    l->ops[l->op_count] = k;
    l->op_steps[l->op_count] = step;
    l->op_count++;
  }
}

static int32_t mock_download(
    const az_iot_su_client_update_manifest_file* file,
    az_span url,
    uint32_t file_index,
    uint32_t file_count,
    void* ctx)
{
  (void)file_index;
  (void)file_count;
  hook_log* l = (hook_log*)ctx;
  int slot = l->download_calls++;
  if (slot < MAX_OPS)
  {
    span_to_cstr(file->id, l->download_file_ids[slot], sizeof(l->download_file_ids[slot]));
    span_to_cstr(url, l->download_urls[slot], sizeof(l->download_urls[slot]));
  }
  int32_t n = az_span_size(url);
  if (n < 0 || (size_t)n >= sizeof(l->last_download_url))
  {
    n = 0;
  }
  if (n > 0)
  {
    memcpy(l->last_download_url, az_span_ptr(url), (size_t)n);
  }
  l->last_download_url[n] = '\0';
  log_op(l, OP_DOWNLOAD, file_index);
  if (l->download_in_progress > 0)
  {
    l->download_in_progress--;
    return AZ_IOT_SU_RESULT_IN_PROGRESS;
  }
  if (az_span_is_content_equal(file->id, az_span_create_from_str(l->download_fail_id)))
  {
    return AZ_IOT_SU_RESULT_FAILURE;
  }
  return l->download_result;
}

static int32_t mock_install(const az_iot_su_client_update_manifest* m, uint32_t step, void* ctx)
{
  (void)m;
  hook_log* l = (hook_log*)ctx;
  log_op(l, OP_INSTALL, step);
  if (l->install_in_progress_once && !l->install_in_progress_consumed)
  {
    l->install_in_progress_consumed = true;
    return AZ_IOT_SU_RESULT_IN_PROGRESS;
  }
  return l->install_result;
}

static int32_t mock_apply(const az_iot_su_client_update_manifest* m, uint32_t step, void* ctx)
{
  (void)m;
  hook_log* l = (hook_log*)ctx;
  log_op(l, OP_APPLY, step);
  return l->apply_result;
}

static int32_t mock_backup(const az_iot_su_client_update_manifest* m, uint32_t step, void* ctx)
{
  (void)m;
  hook_log* l = (hook_log*)ctx;
  log_op(l, OP_BACKUP, step);
  return l->backup_result;
}

static int32_t mock_restore(const az_iot_su_client_update_manifest* m, uint32_t step, void* ctx)
{
  (void)m;
  hook_log* l = (hook_log*)ctx;
  log_op(l, OP_RESTORE, step);
  return l->restore_result;
}

static int32_t mock_is_installed(const az_iot_su_client_update_manifest* m, void* ctx)
{
  (void)m;
  hook_log* l = (hook_log*)ctx;
  log_op(l, OP_IS_INSTALLED, 0);
  if (l->su_client != NULL && l->is_installed_details != NULL)
  {
    l->is_installed_details_result = az_iot_su_client_set_step_result_details(
        l->su_client,
        l->is_installed_details_step,
        az_span_create_from_str((char*)(uintptr_t)l->is_installed_details));
  }
  return l->is_installed_result;
}

/** @brief Mock crypto backend; reaches the hook log through the embedding struct. */
typedef struct mock_crypto
{
  az_iot_crypto base; /**< Must be first. */
  hook_log* log;
} mock_crypto;

static hook_log* mock_log(const az_iot_crypto* self) { return ((const mock_crypto*)self)->log; }

static az_iot_result mock_verify_rs256(
    const az_iot_crypto* self,
    const uint8_t* mod,
    size_t mod_len,
    const uint8_t* exp,
    size_t exp_len,
    const uint8_t* signed_data,
    size_t signed_len,
    const uint8_t* sig,
    size_t sig_len)
{
  (void)signed_data;
  (void)signed_len;
  hook_log* l = mock_log(self);
  /* Truncated copies; the length is kept whole so a wrong decode still shows. */
  if (l->first_verify_modulus == NULL)
  {
    l->first_verify_modulus = mod;
  }
  memcpy(l->verify_mod, mod, mod_len < sizeof(l->verify_mod) ? mod_len : sizeof(l->verify_mod));
  l->verify_mod_len = mod_len;
  memcpy(l->verify_exp, exp, exp_len < sizeof(l->verify_exp) ? exp_len : sizeof(l->verify_exp));
  l->verify_exp_len = exp_len;
  memcpy(l->verify_sig, sig, sig_len < sizeof(l->verify_sig) ? sig_len : sizeof(l->verify_sig));
  l->verify_sig_len = sig_len;
  log_op(l, OP_VERIFY, 0);
  l->verify_calls++;
  bool fail = (l->verify_fail_call != 0) ? (l->verify_calls == l->verify_fail_call)
                                         : (l->verify_result != AZ_IOT_SU_RESULT_SUCCESS);
  if (!fail)
  {
    return AZ_IOT_OK;
  }
  return (l->verify_error != AZ_IOT_OK) ? l->verify_error : AZ_IOT_ERR_AUTH;
}

/* Serve fx->log.file_len bytes of dummy content in chunks, then EOF; the detached manifest file
 * from fx->log.detached_file_content. */
static int32_t mock_read_file(
    const az_iot_su_client_update_manifest_file* file,
    uint32_t file_index,
    size_t offset,
    uint8_t* buffer,
    size_t buffer_size,
    size_t* out_read,
    void* ctx)
{
  (void)file_index;
  hook_log* l = (hook_log*)ctx;
  if (l->detached_file_content != NULL
      && az_span_is_content_equal(file->id, az_span_create_from_str(l->detached_file_id)))
  {
    size_t length = strlen(l->detached_file_content);
    size_t n = (offset < length) ? length - offset : 0u;
    n = (n < buffer_size) ? n : buffer_size;
    n = (n > 100u) ? 100u : n; /* chunked */
    memcpy(buffer, l->detached_file_content + offset, n);
    *out_read = n;
    return l->detached_file_read_fails ? AZ_IOT_SU_RESULT_FAILURE : AZ_IOT_SU_RESULT_SUCCESS;
  }
  if (offset >= l->file_len)
  {
    *out_read = 0;
    return AZ_IOT_SU_RESULT_SUCCESS;
  }
  size_t remain = l->file_len - offset;
  size_t n = remain < buffer_size ? remain : buffer_size;
  memset(buffer, 0x55, n);
  if (offset == 0 && l->corrupt_reads > 0
      && az_span_is_content_equal(file->id, az_span_create_from_str(l->corrupt_file_id)))
  {
    /* The mock SHA-256 hashes a file by its first byte. */
    l->corrupt_reads--;
    buffer[0] = 0x00;
  }
  *out_read = n;
  return AZ_IOT_SU_RESULT_SUCCESS;
}

/* The mock tells a file from a manifest by the first byte hashed: mock_read_file
 * serves 0x55, a manifest starts with '{'. opaque[0] holds that byte + 1, 0
 * before any data. */
static az_iot_result mock_sha_init(const az_iot_crypto* self, az_iot_sha256_ctx* ctx)
{
  (void)self;
  ctx->opaque[0] = 0;
  return AZ_IOT_OK;
}

static az_iot_result mock_sha_update(
    const az_iot_crypto* self,
    az_iot_sha256_ctx* ctx,
    const uint8_t* data,
    size_t len)
{
  (void)self;
  if (ctx->opaque[0] == 0 && len > 0)
  {
    ctx->opaque[0] = (uint64_t)data[0] + 1u;
  }
  return AZ_IOT_OK;
}

/* A file hashes to log->file_hash; anything else to SU_TEST_HASH_BYTE repeated,
 * the digest build_jws() signs for the manifest. */
static az_iot_result mock_sha_final(
    const az_iot_crypto* self,
    az_iot_sha256_ctx* ctx,
    uint8_t out[AZ_IOT_SHA256_SIZE])
{
  if (out != NULL)
  {
    if (ctx->opaque[0] == 0x55u + 1u)
    {
      memcpy(out, mock_log(self)->file_hash, AZ_IOT_SHA256_SIZE);
    }
    else
    {
      mock_log(self)->sha256_calls++;
      memset(out, SU_TEST_HASH_BYTE, AZ_IOT_SHA256_SIZE);
      if (mock_log(self)->manifest_sha256_wrong)
      {
        out[0] ^= 0xFFu;
      }
      if (mock_log(self)->manifest_sha256_fails)
      {
        return AZ_IOT_ERR_INTERNAL;
      }
    }
  }
  return AZ_IOT_OK;
}

/** @brief A complete mock backend over @p log. */
static mock_crypto make_mock_crypto(hook_log* log)
{
  mock_crypto c;
  memset(&c, 0, sizeof(c));
  c.base.version = AZ_IOT_CRYPTO_VERSION;
  c.base.sha256_init = mock_sha_init;
  c.base.sha256_update = mock_sha_update;
  c.base.sha256_final = mock_sha_final;
  c.base.verify_rs256 = mock_verify_rs256;
  c.log = log;
  return c;
}

static int32_t mock_persist(const uint8_t* blob, size_t len, void* ctx)
{
  hook_log* l = (hook_log*)ctx;
  l->persist_calls++;
  if (l->persist_failures > 0)
  {
    l->persist_failures--;
    return (l->persist_error != 0) ? l->persist_error : 1;
  }
  if (len > 0 && l->persist_blob_failures > 0)
  {
    l->persist_blob_failures--;
    return 1;
  }
  if (len == 0)
  {
    /* A zero-length write retires the stored checkpoint. */
    l->persist_len = 0;
    l->have_persist = false;
    return 0;
  }
  assert_true(len <= sizeof(l->persist_blob));
  memcpy(l->persist_blob, blob, len);
  l->persist_len = len;
  l->have_persist = true;
  return 0;
}

static int32_t mock_load(uint8_t* blob, size_t cap, size_t* out_len, void* ctx)
{
  hook_log* l = (hook_log*)ctx;
  if (!l->have_persist || l->persist_len > cap)
  {
    return 1; /* nothing persisted */
  }
  memcpy(blob, l->persist_blob, l->persist_len);
  *out_len = l->persist_len;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* fake channel                                                              */
/* ------------------------------------------------------------------------- */
/* The engine names no transport, so the suite drives it through a channel that
 * carries nothing: deliveries are injected by the test and reports are captured
 * for inspection. No MQTT, no HTTP, no service. */

typedef struct
{
  az_iot_su_channel_update_cb cb;
  az_iot_su_channel_result_cb result_cb;
  void* engine_ctx;
  bool opened;
  int request_update_count;
  az_iot_result request_update_result;
  az_iot_su_operation last_request_operation;
  int cancel_count;
  az_iot_su_operation last_cancel_operation;
  /* When true, the verdict is delivered from INSIDE request_update(), which the
   * channel contract explicitly permits for a synchronous channel. */
  bool result_is_synchronous;
  az_iot_su_error_action synchronous_action;

  int report_count;
  /* AZ_IOT_OK unless a test wants to see a refusal handled. */
  az_iot_result report_result;
  /* A report with step details does not fit: refused as too large. */
  bool report_details_do_not_fit;
  /* An accepted report gets an OK verdict from inside report(), as from a
   * service that accepts it; true leaves the verdict to the test. */
  bool report_verdict_deferred;
  /* The next accepted report gets a no-hint retryable verdict from inside report(). */
  bool report_sync_retry_once;
  /* Opaque state handed out by save_state(); empty means nothing to keep. */
  char saved_state[32];
  uint8_t restored_state[AZ_IOT_SU_CHANNEL_STATE_MAX_SIZE];
  size_t restored_len;
  int restore_count;
  az_iot_su_report last_report;
  /* Outcome and workflow id of each report, in order. */
  az_iot_su_outcome outcomes[64];
  char workflow_ids[64][48];
  char last_workflow_id[AZ_IOT_SU_WORKFLOW_ID_SIZE + 1];
  char last_extended[32];
  char last_details[256];
  bool last_had_installed_update_id;
  char last_installed_provider[64];
  char last_installed_name[64];
  char last_installed_version[64];
  az_iot_su_step_result last_step_results[AZ_IOT_SU_MAX_STEP_COUNT];
  uint8_t last_step_details[AZ_IOT_SU_MAX_STEP_COUNT][256];
  size_t do_work_count;
  size_t set_properties_count;
  az_iot_result set_properties_result;
  az_iot_su_device_properties properties;
  az_iot_su_custom_property custom_properties[AZ_IOT_SU_MAX_COMPATIBILITY_PROPERTIES];
  char property_strings[1024];
  /* Simulates the channel deferring because the SERVICE asked, as opposed to
   * because an operation is already outstanding. Monotonic instant; 0 = none. */
} fake_channel;

static az_iot_result fake_channel_open(
    void* ctx,
    az_iot_su_channel_update_cb cb,
    az_iot_su_channel_result_cb result_cb,
    void* engine_ctx)
{
  fake_channel* fc = (fake_channel*)ctx;
  fc->cb = cb;
  fc->result_cb = result_cb;
  fc->engine_ctx = engine_ctx;
  fc->opened = true;
  return AZ_IOT_OK;
}

static void fake_channel_close(void* ctx) { ((fake_channel*)ctx)->opened = false; }

static az_iot_result fake_channel_do_work(void* ctx)
{
  fake_channel* fc = (fake_channel*)ctx;
  /* Faithful to the DPS channel: its retry_after gate SELF-EXPIRES as a side
   * effect of being read, and several channel operations read it -- the
   * status-report path among them, which do_work() runs ahead of the fetch
   * path. Modelled on the channel tick because that is the earliest of them.
   * Without this the fake cannot reproduce the ordering hazard at all. */
  fc->do_work_count++;
  return AZ_IOT_OK;
}

static az_iot_result fake_channel_request_update(void* ctx, az_iot_su_operation operation)
{
  fake_channel* fc = (fake_channel*)ctx;
  fc->request_update_count++;
  fc->last_request_operation = operation;
  if (fc->result_is_synchronous && fc->result_cb != NULL)
  {
    fc->result_cb(operation, AZ_IOT_ERR_DPS, fc->synchronous_action, NULL, fc->engine_ctx);
  }
  return fc->request_update_result;
}

static void copy_str(char* dst, size_t cap, const char* src)
{
  if (src == NULL)
  {
    dst[0] = '\0';
    return;
  }
  size_t n = strlen(src);
  if (n > cap - 1)
  {
    n = cap - 1;
  }
  memcpy(dst, src, n);
  dst[n] = '\0';
}

static az_iot_result fake_channel_report(void* ctx, const az_iot_su_report* report)
{
  fake_channel* fc = (fake_channel*)ctx;
  if (fc->report_details_do_not_fit)
  {
    if (report->result_details != NULL)
    {
      return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
    }
    for (int32_t i = 0; i < report->step_results_count; ++i)
    {
      if (az_span_size(report->step_results[i].result_details) > 0)
      {
        return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
      }
    }
  }
  fc->report_count++;
  fc->last_report = *report;
  assert_true(report->step_results_count >= 0);
  assert_true(report->step_results_count <= AZ_IOT_SU_MAX_STEP_COUNT);
  if (report->step_results_count == 0)
  {
    assert_null(report->step_results);
  }
  else
  {
    assert_non_null(report->step_results);
  }
  for (int32_t i = 0; i < report->step_results_count; ++i)
  {
    fc->last_step_results[i] = report->step_results[i];
    az_span details = report->step_results[i].result_details;
    int32_t len = az_span_size(details);
    assert_true(len >= 0 && (size_t)len <= sizeof(fc->last_step_details[i]));
    if (len > 0)
    {
      memcpy(fc->last_step_details[i], az_span_ptr(details), (size_t)len);
      fc->last_step_results[i].result_details = az_span_create(fc->last_step_details[i], len);
    }
  }
  fc->last_report.step_results = (report->step_results_count > 0) ? fc->last_step_results : NULL;
  copy_str(fc->last_workflow_id, sizeof(fc->last_workflow_id), report->workflow_id);
  if (fc->report_count <= (int)(sizeof(fc->outcomes) / sizeof(fc->outcomes[0])))
  {
    fc->outcomes[fc->report_count - 1] = report->outcome;
    copy_str(
        fc->workflow_ids[fc->report_count - 1], sizeof(fc->workflow_ids[0]), report->workflow_id);
  }
  copy_str(fc->last_extended, sizeof(fc->last_extended), report->extended_result_codes);
  copy_str(fc->last_details, sizeof(fc->last_details), report->result_details);
  fc->last_had_installed_update_id = (report->installed_update_id != NULL);
  if (report->installed_update_id != NULL)
  {
    copy_str(
        fc->last_installed_provider,
        sizeof(fc->last_installed_provider),
        report->installed_update_id->provider);
    copy_str(
        fc->last_installed_name,
        sizeof(fc->last_installed_name),
        report->installed_update_id->name);
    copy_str(
        fc->last_installed_version,
        sizeof(fc->last_installed_version),
        report->installed_update_id->version);
  }
  if (fc->report_result == AZ_IOT_OK && fc->report_sync_retry_once && fc->result_cb != NULL)
  {
    az_iot_su_service_error se
        = { .code = 503000, .message = "", .tracking_id = "", .retry_after_ms = 0 };
    fc->report_sync_retry_once = false;
    fc->result_cb(
        AZ_IOT_SU_OP_REPORT_STATUS,
        AZ_IOT_ERR_DPS,
        AZ_IOT_SU_ERROR_ACTION_RETRY,
        &se,
        fc->engine_ctx);
    return AZ_IOT_OK;
  }
  if (fc->report_result == AZ_IOT_OK && !fc->report_verdict_deferred && fc->result_cb != NULL)
  {
    fc->result_cb(
        AZ_IOT_SU_OP_REPORT_STATUS, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fc->engine_ctx);
  }
  return fc->report_result;
}

/* The public default means what the header says. Pinned because a sample or an
 * application compiled against a changed value would change silently. */
static void the_public_timeout_macros_hold_their_contract(void** state)
{
  (void)state;
  assert_int_equal(AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS, 120000u);
}

/* The request timeout these tests pass to the request functions. */
#define UT_TIMEOUT_MS 300000u
/* A service-requested delay far longer than UT_TIMEOUT_MS -- the case that
 * matters, since the protocol accepts retry-after values in hours. */
#define SERVICE_DELAY_MS 3600000u

static az_iot_result fake_channel_set_properties(
    void* ctx,
    const az_iot_su_device_properties* properties)
{
  fake_channel* fc = (fake_channel*)ctx;
  fc->set_properties_count++;
  if (fc->set_properties_result != AZ_IOT_OK)
  {
    return fc->set_properties_result;
  }
  size_t strings_size = 0;
  az_iot_result r = az_iot_su__measure_device_properties(properties, &strings_size);
  if (r != AZ_IOT_OK)
  {
    return r;
  }
  if (strings_size > sizeof(fc->property_strings))
  {
    return AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  }
  az_iot_su__copy_device_properties(
      properties, fc->property_strings, &fc->properties, fc->custom_properties);
  return AZ_IOT_OK;
}

static void fake_channel_cancel_update(void* ctx, az_iot_su_operation operation)
{
  fake_channel* fc = (fake_channel*)ctx;
  fc->cancel_count++;
  fc->last_cancel_operation = operation;
}

static az_iot_result fake_channel_save_state(void* ctx, uint8_t* buf, size_t cap, size_t* out_len)
{
  fake_channel* fc = (fake_channel*)ctx;
  size_t n = strlen(fc->saved_state);
  assert_true(n <= cap);
  memcpy(buf, fc->saved_state, n);
  *out_len = n;
  return AZ_IOT_OK;
}

static az_iot_result fake_channel_restore_state(void* ctx, const uint8_t* buf, size_t len)
{
  fake_channel* fc = (fake_channel*)ctx;
  assert_true(len <= sizeof(fc->restored_state));
  memcpy(fc->restored_state, buf, len);
  fc->restored_len = len;
  fc->restore_count++;
  return AZ_IOT_OK;
}

static const az_iot_su_channel_vtable k_fake_channel_vtable = {
  .open = fake_channel_open,
  .close = fake_channel_close,
  .request_update = fake_channel_request_update,
  .report = fake_channel_report,
  .set_device_properties = fake_channel_set_properties,
  .do_work = fake_channel_do_work,
  .cancel_update = fake_channel_cancel_update,
  .save_state = fake_channel_save_state,
  .restore_state = fake_channel_restore_state,
};

/* ------------------------------------------------------------------------- */
/* fixture                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct
{
  const su_error_case* error_case;
  az_iot_connection_client conn;
  fake_channel chan;
  az_iot_su_channel channel;
  az_iot_su_client su;
  az_iot_mock_mqtt_client* mock;

  hook_log log;
  mock_crypto crypto; /**< Outlives su: the client keeps a pointer. */
  delta_handler_log delta;
  az_iot_su_download_handler download_handler; /**< See use_test_download_handler(). */
  /* Registered at each init, reboot_client() included. */
  const az_iot_su_download_handler* download_handlers;
  size_t download_handler_count;
  uint8_t workspace[AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE];

  /* What the application would have been told. */
  int abandoned_count;
  az_iot_result last_abandoned_reason;
  az_iot_su_operation last_abandoned_operation;
  int32_t last_error_code;
  char last_error_text[64];
  char last_tracking_id[64];
  uint32_t last_retry_after_ms;

  int state_event_count;
  az_iot_su_state last_state;
  az_iot_su_state last_previous_state;
  az_iot_su_state states[16]; /* first states entered, in order */

  int persist_failed_count;
  int persist_recovered_count;
  int persist_calls_at_give_up;
  uint32_t last_persist_attempts;
  bool last_persist_retrying;
  az_iot_result last_persist_reason;

  int refused_count;
  int accepted_report_count; /* REPORT_ACCEPTED events that carried the report */
  az_iot_su_outcome accepted_report_outcome;
  int32_t accepted_report_result_code;
  char accepted_workflow_id[AZ_IOT_SU_WORKFLOW_ID_SIZE + 1];
  int32_t accepted_report_steps;
  char accepted_step_details[64];
  bool accepted_has_installed;
  char accepted_installed[3][AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE];
  az_iot_result last_refused_reason;

  int completed_count;
  az_iot_result last_completed_reason;
  int32_t last_completed_code;
  bool last_completed_has_report;
  az_iot_su_outcome last_completed_outcome;
  bool completed_after_verdict_event; /* REPORT_ACCEPTED/ABANDONED came first */
  int verdict_events; /* REPORT_ACCEPTED + ABANDONED of REPORT_STATUS */

  int deferred_count;
  az_iot_result last_deferred_reason;
  az_iot_su_state last_deferred_state;

  int failed_count;
  az_iot_result last_failed_reason;
  int32_t last_failed_extended;

  int no_update_count;
  az_iot_su_operation last_no_update_operation;

  int duplicate_count;
  az_iot_su_state last_duplicate_state;

  int accepted_count;
  int accepted_terminal_count;

  int retry_wait_count;
  uint32_t last_retry_wait_ms;
  az_iot_su_state last_retry_wait_state;

  int update_available_count;
  const az_iot_su_client_update_request* last_request;
  const az_iot_su_client_update_manifest* last_manifest;
} fixture;

/* Records whatever the client raises. */
static void on_event(const az_iot_su_event* event, void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  if (event->kind == AZ_IOT_SU_EVENT_OPERATION_ABANDONED)
  {
    fx->verdict_events += event->operation == AZ_IOT_SU_OP_REPORT_STATUS ? 1 : 0;
    fx->abandoned_count++;
    fx->last_abandoned_reason = event->reason;
    fx->last_abandoned_operation = event->operation;
    fx->last_error_code = event->service_error.code;
    snprintf(fx->last_error_text, sizeof(fx->last_error_text), "%s", event->service_error.message);
    snprintf(
        fx->last_tracking_id, sizeof(fx->last_tracking_id), "%s", event->service_error.tracking_id);
    fx->last_retry_after_ms = event->service_error.retry_after_ms;
  }
  else if (event->kind == AZ_IOT_SU_EVENT_WORKFLOW_STATE_CHANGED)
  {
    if (fx->state_event_count < (int)(sizeof(fx->states) / sizeof(fx->states[0])))
    {
      fx->states[fx->state_event_count] = event->state;
    }
    fx->state_event_count++;
    fx->last_state = event->state;
    fx->last_previous_state = event->previous_state;
    if (event->state == AZ_IOT_SU_STATE_FAILED)
    {
      fx->failed_count++;
      fx->last_failed_reason = event->reason;
      fx->last_failed_extended = event->extended_result_code;
      assert_int_not_equal(event->reason, AZ_IOT_OK);
    }
    else
    {
      assert_int_equal(event->reason, AZ_IOT_OK);
      assert_int_equal(event->extended_result_code, 0);
    }
  }
  else if (event->kind == AZ_IOT_SU_EVENT_NO_UPDATE)
  {
    fx->no_update_count++;
    fx->last_no_update_operation = event->operation;
  }
  else if (event->kind == AZ_IOT_SU_EVENT_UPDATE_DUPLICATE)
  {
    fx->duplicate_count++;
    fx->last_duplicate_state = event->state;
  }
  else if (event->kind == AZ_IOT_SU_EVENT_WORKFLOW_COMPLETED)
  {
    fx->completed_count++;
    fx->last_completed_reason = event->reason;
    fx->last_completed_code = event->service_error.code;
    fx->last_completed_has_report = event->report != NULL;
    fx->completed_after_verdict_event = fx->verdict_events > 0;
    if (event->report != NULL)
    {
      fx->last_completed_outcome = event->report->outcome;
    }
  }
  else if (event->kind == AZ_IOT_SU_EVENT_REPORT_ACCEPTED)
  {
    fx->verdict_events++;
    fx->accepted_count++;
    fx->accepted_terminal_count += event->report_terminal ? 1 : 0;
    /* The report comes with, and only with, a terminal acceptance. */
    assert_true((event->report != NULL) == event->report_terminal);
    if (event->report != NULL)
    {
      fx->accepted_report_count++;
      fx->accepted_report_outcome = event->report->outcome;
      fx->accepted_report_result_code = event->report->result_code;
      copy_str(
          fx->accepted_workflow_id, sizeof(fx->accepted_workflow_id), event->report->workflow_id);
      fx->accepted_report_steps = event->report->step_results_count;
      fx->accepted_has_installed = event->report->installed_update_id != NULL;
      if (fx->accepted_has_installed)
      {
        const az_iot_su_report_update_id* id = event->report->installed_update_id;
        copy_str(fx->accepted_installed[0], sizeof(fx->accepted_installed[0]), id->provider);
        copy_str(fx->accepted_installed[1], sizeof(fx->accepted_installed[1]), id->name);
        copy_str(fx->accepted_installed[2], sizeof(fx->accepted_installed[2]), id->version);
      }
      fx->accepted_step_details[0] = '\0';
      if (event->report->step_results_count > 0)
      {
        az_span d = event->report->step_results[0].result_details;
        int32_t n = az_span_size(d);
        assert_true(n >= 0 && (size_t)n < sizeof(fx->accepted_step_details));
        if (n > 0)
        {
          memcpy(fx->accepted_step_details, az_span_ptr(d), (size_t)n);
        }
        fx->accepted_step_details[n] = '\0';
      }
    }
  }
  else if (event->kind == AZ_IOT_SU_EVENT_UPDATE_REFUSED)
  {
    fx->refused_count++;
    fx->last_refused_reason = event->reason;
  }
  else if (event->kind == AZ_IOT_SU_EVENT_UPDATE_RETRY_WAIT)
  {
    fx->retry_wait_count++;
    fx->last_retry_wait_ms = event->retry_after_ms;
    fx->last_retry_wait_state = event->state;
  }
  else if (event->kind == AZ_IOT_SU_EVENT_UPDATE_AVAILABLE)
  {
    fx->update_available_count++;
    fx->last_request = event->request;
    fx->last_manifest = event->manifest;
    assert_int_equal(event->state, AZ_IOT_SU_STATE_DELEGATED);
  }
  else if (event->kind == AZ_IOT_SU_EVENT_UPDATE_DEFERRED)
  {
    fx->deferred_count++;
    fx->last_deferred_reason = event->reason;
    fx->last_deferred_state = event->state;
  }
  else if (
      event->kind == AZ_IOT_SU_EVENT_PERSIST_FAILED
      || event->kind == AZ_IOT_SU_EVENT_PERSIST_RECOVERED)
  {
    if (event->kind == AZ_IOT_SU_EVENT_PERSIST_FAILED)
    {
      fx->persist_failed_count++;
    }
    else
    {
      fx->persist_recovered_count++;
    }
    fx->last_persist_attempts = event->persist_attempts;
    fx->last_persist_retrying = event->persist_retrying;
    if (event->kind == AZ_IOT_SU_EVENT_PERSIST_FAILED && !event->persist_retrying)
    {
      fx->persist_calls_at_give_up = fx->log.persist_calls;
    }
    fx->last_persist_reason = event->reason;
    assert_non_null(event->service_error.message);
    assert_non_null(event->service_error.tracking_id);
  }
}

/* Counts events through a bare int, for the standalone-init case. */
static void count_events(const az_iot_su_event* event, void* user_ctx)
{
  (void)event;
  (*(int*)user_ctx)++;
}

static void wire_hooks(hook_log* log, az_iot_su_platform_hooks* hooks, mock_crypto* crypto)
{
  memset(hooks, 0, sizeof(*hooks));
  *crypto = make_mock_crypto(log);

  /* default all results to SUCCESS */
  log->download_result = AZ_IOT_SU_RESULT_SUCCESS;
  log->backup_result = AZ_IOT_SU_RESULT_SUCCESS;
  log->install_result = AZ_IOT_SU_RESULT_SUCCESS;
  log->apply_result = AZ_IOT_SU_RESULT_SUCCESS;
  log->restore_result = AZ_IOT_SU_RESULT_SUCCESS;
  log->is_installed_result = AZ_IOT_SU_RESULT_SUCCESS;
  log->verify_result = AZ_IOT_SU_RESULT_SUCCESS;

  hooks->download_fn = mock_download;
  hooks->read_file_fn = mock_read_file;
  hooks->install_fn = mock_install;
  hooks->apply_fn = mock_apply;
  hooks->backup_fn = mock_backup;
  hooks->restore_fn = mock_restore;
  hooks->is_installed_fn = mock_is_installed;
  hooks->persist_workflow_state_fn = mock_persist;
  hooks->load_workflow_state_fn = mock_load;
  hooks->user_ctx = log;

  /* By default the streaming file-hash matches the manifest, so the happy
   * paths pass verification. Serve a multi-chunk file to exercise the loop. */
  log->file_len = 700;
  int32_t hw = 0;
  assert_true(az_result_succeeded(az_base64_decode(
      az_span_create(log->file_hash, (int32_t)sizeof(log->file_hash)),
      AZ_SPAN_FROM_STR(SU_TEST_FILE_HASH_B64),
      &hw)));
  assert_int_equal(hw, 32);
}

static void init_hooks(fixture* fx, az_iot_su_platform_hooks* hooks, mock_crypto* crypto)
{
  wire_hooks(&fx->log, hooks, crypto);
}

/** @brief Attempt limit the fixture pins; high enough for every retry test. */
#define SU_TEST_PERSIST_MAX_ATTEMPTS 5u

/** @brief Initialize fx->su over the fake channel with @p hooks and @p limits
 * (NULL: the defaults). NULL @p hooks selects library mode. */
static void init_fixture_client_with_limits(
    fixture* fx,
    const az_iot_su_platform_hooks* hooks,
    const az_iot_su_limits* limits)
{
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";

  az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
  su_opts.hooks = hooks;
  su_opts.library_mode = (hooks == NULL);
  su_opts.root_keys = k_root_keys;
  su_opts.root_key_count = sizeof(k_root_keys) / sizeof(k_root_keys[0]);
  su_opts.device_properties = &device_properties;
  if (limits != NULL)
  {
    su_opts.limits = *limits;
  }
  su_opts.workspace = fx->workspace;
  su_opts.workspace_size = sizeof(fx->workspace);
  su_opts.download_handlers = fx->download_handlers;
  su_opts.download_handler_count = fx->download_handler_count;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &su_opts),
      AZ_IOT_OK);
  assert_int_equal(fx->su._internal.persist_max_attempts, AZ_IOT_SU_PERSIST_MAX_ATTEMPTS);
  /* Pinned so the retry tests do not depend on an AZ_IOT_SU_PERSIST_MAX_ATTEMPTS
   * override; limit-1 behaviour has its own test. */
  fx->su._internal.persist_max_attempts = SU_TEST_PERSIST_MAX_ATTEMPTS;
}

/** @brief Initialize fx->su over the fake channel with @p hooks and the default limits. */
static void init_fixture_client(fixture* fx, const az_iot_su_platform_hooks* hooks)
{
  init_fixture_client_with_limits(fx, hooks, NULL);
}

static int setup(void** state)
{
  fixture* fx = (fixture*)calloc(1, sizeof(*fx));
  assert_non_null(fx);

  fx->crypto = make_mock_crypto(&fx->log);
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device";
  opts.crypto = &fx->crypto.base;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->conn, &opts), AZ_IOT_OK);

  memset(&fx->chan, 0, sizeof(fx->chan));
  fx->chan.report_result = AZ_IOT_OK;
  fx->channel.vtable = &k_fake_channel_vtable;
  fx->channel.ctx = &fx->chan;

  az_iot_su_platform_hooks hooks;
  init_hooks(fx, &hooks, &fx->crypto);
  init_fixture_client(fx, &hooks);

  *state = fx;
  return 0;
}

/**
 * @brief Simulate a device reboot: a fresh client over the same hooks,
 * workspace and hook log (which holds the persisted record).
 */
static void reboot_client(fixture* fx)
{
  az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
  az_iot_su_client_deinit(&fx->su);
  init_fixture_client(fx, &hooks);
}

static int teardown(void** state)
{
  fixture* fx = (fixture*)*state;
  if (fx)
  {
    az_iot_su_client_deinit(&fx->su);

    az_iot_test_connection_client_deinit(&fx->conn);
    free(fx);
  }
  return 0;
}

static void open_to_connected(fixture* fx)
{
  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->mock);
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_test_ack_subscriptions(&fx->conn, fx->mock);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
}

/* Deliver an update payload through the channel. The engine does not know what
 * carried it, so the test hands the payload straight to the channel callback. */
static void inject_patch(fixture* fx, const char* body)
{
  assert_true(fx->chan.opened);
  assert_non_null(fx->chan.cb);
  fx->chan.cb((const uint8_t*)body, strlen(body), fx->chan.engine_ctx);
}

/* Pump the software updates state machine until Idle or a max iteration cap. */
static void pump(fixture* fx, int max_iters)
{
  for (int i = 0; i < max_iters; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    if (az_iot_su_client_get_state(&fx->su) == AZ_IOT_SU_STATE_IDLE && i > 0)
    {
      break;
    }
  }
}

static size_t count_ops(const hook_log* l, op_kind k)
{
  size_t n = 0;
  for (size_t i = 0; i < l->op_count; ++i)
  {
    n += (l->ops[i] == k);
  }
  return n;
}

/* Pump until the post-install checkpoint is stored. A finished workflow retires
 * its checkpoint, so resume tests must stop here to have one to resume from. */
static void pump_to_checkpoint(fixture* fx)
{
  for (int i = 0; i < 40 && !fx->log.have_persist; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_true(fx->log.have_persist);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
}

static void assert_idle_report_retains_outcome(fixture* fx, az_iot_su_outcome outcome)
{
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->chan.report_count > 0);
  assert_int_equal(fx->chan.last_report.outcome, outcome);
  int32_t result_code = fx->chan.last_report.result_code;
  az_iot_su_failure_origin failure_origin = fx->chan.last_report.failure_origin;
  int32_t step_count = fx->chan.last_report.step_results_count;
  char workflow_id[sizeof(fx->chan.last_workflow_id)];
  char extended[sizeof(fx->chan.last_extended)];
  copy_str(workflow_id, sizeof(workflow_id), fx->chan.last_workflow_id);
  copy_str(extended, sizeof(extended), fx->chan.last_extended);

  for (int i = 0; i < 2; ++i)
  {
    int report_count = fx->chan.report_count;
    assert_int_equal(az_iot_su__report_state(&fx->su), AZ_IOT_OK);
    assert_int_equal(fx->chan.report_count, report_count + 1);
    assert_int_equal(fx->chan.last_report.outcome, outcome);
    assert_int_equal(fx->chan.last_report.result_code, result_code);
    assert_int_equal(fx->chan.last_report.failure_origin, failure_origin);
    assert_int_equal(fx->chan.last_report.step_results_count, step_count);
    assert_string_equal(fx->chan.last_workflow_id, workflow_id);
    assert_string_equal(fx->chan.last_extended, extended);
  }
}

static bool ops_contain_sequence(const hook_log* l, const op_kind* seq, size_t n)
{
  if (l->op_count < n)
  {
    return false;
  }
  /* Find seq as an ordered (contiguous-relative) subsequence. */
  size_t si = 0;
  for (size_t i = 0; i < l->op_count && si < n; ++i)
  {
    if (l->ops[i] == seq[si])
    {
      si++;
    }
  }
  return si == n;
}

/* ------------------------------------------------------------------------- */
/* tests                                                                     */
/* ------------------------------------------------------------------------- */

static void init_starts_idle_and_pending_report(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  /* The startup device-properties report is pending; first do_work consumes
   * it and stays Idle. */
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

static void deployment_drives_full_workflow_single_step(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, signed_patch());
  /* The patch moves us out of Idle into ManifestReceived. */
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  pump(fx, 40);

  /* Ends back at Idle after a successful single-step deployment. */
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);

  /* Expected ordered op sequence for one step. */
  static const op_kind expect[]
      = { OP_VERIFY, OP_IS_INSTALLED, OP_DOWNLOAD, OP_BACKUP, OP_INSTALL, OP_APPLY };
  assert_true(ops_contain_sequence(&fx->log, expect, sizeof(expect) / sizeof(expect[0])));
  /* No rollback on the happy path. */
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    assert_int_not_equal(fx->log.ops[i], OP_RESTORE);
  }
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_int_equal(fx->chan.last_report.step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(
      fx->chan.last_report.step_results[0].failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_int_equal(
      fx->chan.last_report.step_results[0].result_code, AZ_IOT_SU_AGENT_RESULT_CODE_SUCCESS);
  assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, 0);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* The provisioning channel delivers the software updates updateMetadata object, not a twin
 * patch. It must drive the same workflow, keyed on its workflowId. */
static void update_metadata_drives_full_workflow(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, build_patch("56db153e-6ae7-410f-9949-c201b6fd0d59"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  pump(fx, 40);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  static const op_kind expect[]
      = { OP_VERIFY, OP_IS_INSTALLED, OP_DOWNLOAD, OP_BACKUP, OP_INSTALL, OP_APPLY };
  assert_true(ops_contain_sequence(&fx->log, expect, sizeof(expect) / sizeof(expect[0])));
  assert_string_equal(fx->log.last_download_url, "http://example.com/payload.bin");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "56db153e-6ae7-410f-9949-c201b6fd0d59");

  /* The service re-offers the same workflow until it is superseded. */
  fx->log.op_count = 0;
  inject_patch(fx, build_patch("56db153e-6ae7-410f-9949-c201b6fd0d59"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
}

/* A fileUrls value using JSON escapes reaches download_fn decoded. */
static void escaped_file_url_is_decoded(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  static const char plain[] = "\"http://example.com/payload.bin\"";
  static const char escaped[] = "\"https:\\/\\/host\\/p.bin?x=1\\u0026y=2\"";
  static char doc[4096];
  const char* base = build_patch("escaped-url");
  const char* at = strstr(base, plain);
  assert_non_null(at);
  int n = snprintf(
      doc, sizeof(doc), "%.*s%s%s", (int)(at - base), base, escaped, at + sizeof(plain) - 1);
  assert_true(n > 0 && (size_t)n < sizeof(doc));

  inject_patch(fx, doc);
  pump(fx, 40);
  assert_string_equal(fx->log.last_download_url, "https://host/p.bin?x=1&y=2");
}

/* Storage for az_iot_su_parse_update_request() in these tests. */
static az_iot_su_client_file_url
    g_parse_file_urls[AZ_IOT_SU_FILE_URL_CAPACITY(AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES)];
static az_iot_su_client_update_manifest_file
    g_parse_related_files[AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES];
static const az_iot_su_update_request_storage g_parse_storage
    = { g_parse_file_urls, g_parse_related_files, AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES };

static az_iot_result parse_with_storage(
    hook_log* log,
    const char* patch,
    const az_iot_su_root_key* roots,
    size_t root_count,
    const az_iot_su_update_request_storage* storage,
    az_iot_su_client_update_request* out_req,
    az_iot_su_client_update_manifest* out_manifest);

static az_iot_result parse_with_roots(
    hook_log* log,
    const char* patch,
    const az_iot_su_root_key* roots,
    size_t root_count,
    az_iot_su_client_update_request* out_req,
    az_iot_su_client_update_manifest* out_manifest);

/* updateManifest is decoded with \u support on both the managed and the
 * public path; a \u escape must not truncate it. */
static const char* manifest_with_unicode_escape(void)
{
  static char doc[4096];
  static const char plain[] = "iot-middleware-sample-adu-v1.1";
  const char* base = build_patch("unicode-manifest");
  const char* at = strstr(base, plain);
  assert_non_null(at);
  int n = snprintf(
      doc,
      sizeof(doc),
      "%.*siot-middleware-sample-adu-v1\\u002e1%s",
      (int)(at - base),
      base,
      at + sizeof(plain) - 1);
  assert_true(n > 0 && (size_t)n < sizeof(doc));
  return doc;
}

static void manifest_unicode_escape_is_decoded(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, manifest_with_unicode_escape());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);

  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;
  assert_int_equal(
      parse_with_roots(&fx->log, manifest_with_unicode_escape(), k_root_keys, 1, &req, &manifest),
      AZ_IOT_OK);
  assert_true(az_span_is_content_equal(
      manifest.files[0].file_name, AZ_SPAN_FROM_STR("iot-middleware-sample-adu-v1.1")));
  /* out_request exposes the decoded manifest, with no stale escaped tail. */
  int32_t len = az_span_size(req.update_manifest);
  assert_true(len > 0);
  assert_int_equal(az_span_ptr(req.update_manifest)[len - 1], (uint8_t)'}');
  assert_null(memchr(az_span_ptr(req.update_manifest), '\\', (size_t)len));
  assert_true(az_span_find(req.update_manifest, AZ_SPAN_FROM_STR("sample-adu-v1.1")) >= 0);
}

/* workflowId is decoded before it is stored, reported and compared: an escaped
 * spelling of the active id is a duplicate, and the report carries the decoded
 * id. An undecodable id is ignored. */
static void escaped_workflow_id_is_decoded(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, build_patch("wf\\u002d1"));
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_string_equal(fx->chan.last_workflow_id, "wf-1");

  fx->log.op_count = 0;
  int reports = fx->chan.report_count;
  inject_patch(fx, build_patch("wf\\u002D1")); /* another spelling of the same id */
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  pump(fx, 5);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_int_equal(fx->chan.report_count, reports);

  inject_patch(fx, build_patch("wf\\q"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
}

/* An updateMetadata the engine cannot act on is ignored, not half-applied. */
static void unusable_update_metadata_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  const char* bad[] = {
    "{\"updateManifest\":\"{}\",\"updateManifestSignature\":\"a.b.c\"}",
    "{\"workflowId\":\"w\",\"updateManifestSignature\":\"a.b.c\"}",
    "{\"workflowId\":7,\"updateManifest\":\"{}\"}",
    "{\"workflowId\":\"w\",\"updateManifest\":\"{}\",\"fileUrls\":{\"f\":1}}",
    "{\"workflowId\":\"w\",\"updateManifest\":\"{}\",\"fileUrls\":\"u\"}",
    "{\"workflowId\":\"w\",\"updateManifest\":\"{}\",\"fileUrls\":[\"u\"]}",
    "{\"workflowId\":\"w\",\"updateManifest\":\"{}\",\"fileUrls\":null}",
    "{\"workflowId\":\"w\",\"updateManifest\":\"{}\"",
    "{\"workflowId\":\"w\",\"updateManifest\":\"{}\"} x",
    "{\"workflowId\":\"w\",\"updateManifest\":\"{}\",\"fileUrls\":{\"f\":\"a\\uD800\"}}",
  };
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
  {
    inject_patch(fx, bad[i]);
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
    assert_int_equal(fx->refused_count, (int)i + 1);
    assert_int_equal(fx->last_refused_reason, AZ_IOT_ERR_PROTOCOL);
  }
  assert_int_equal((int)fx->log.op_count, 0);
}

/* Counts ERROR lines containing `needle`. */
typedef struct
{
  const char* needle;
  int count;
} su_error_log_capture;

static void su_error_log_sink(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  (void)component;
  su_error_log_capture* cap = (su_error_log_capture*)user_ctx;
  (void)file;
  (void)line;
  if (level == AZ_IOT_LOG_LEVEL_ERROR && msg != NULL && strstr(msg, cap->needle) != NULL)
  {
    cap->count++;
  }
}

/* fileUrls is bounded by AZ_IOT_SU_MAX_FILE_COUNT: at the bound the payload is accepted, one past
 * it is refused with AZ_IOT_ERR_NOT_ENOUGH_SPACE and an error log rather than overflowing. */
static void file_urls_are_bounded(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* One URL per file and per related file: max_related_files 0 keeps AZ_IOT_SU_MAX_FILE_COUNT. */
  const size_t related_limits[] = { AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES, 0 };
  for (size_t l = 0; l < sizeof(related_limits) / sizeof(related_limits[0]); ++l)
  {
    az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
    az_iot_su_client_deinit(&fx->su);
    az_iot_su_limits limits = az_iot_su_limits_default();
    limits.max_related_files = related_limits[l];
    init_fixture_client_with_limits(fx, &hooks, &limits);
    assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

    const int capacity = (int)AZ_IOT_SU_FILE_URL_CAPACITY(related_limits[l]);
    for (int count = capacity + 1; count >= capacity; --count)
    {
      char urls[1024] = "";
      size_t used = 0;
      for (int i = 0; i < count; ++i)
      {
        int w = snprintf(urls + used, sizeof(urls) - used, "%s\"f%d\":\"u\"", i ? "," : "", i);
        assert_true(w > 0 && (size_t)w < sizeof(urls) - used);
        used += (size_t)w;
      }
      char doc[1280];
      int n = snprintf(
          doc,
          sizeof(doc),
          "{\"workflowId\":\"w%d-%d\",\"updateManifest\":\"{}\",\"fileUrls\":{%s}}",
          (int)l,
          count,
          urls);
      assert_true(n > 0 && (size_t)n < sizeof(doc));

      su_error_log_capture cap = { .needle = "AZ_IOT_SU_FILE_URL_CAPACITY", .count = 0 };
      az_iot_log_sink sink
          = { .sink = su_error_log_sink, .user_ctx = &cap, .min_level = AZ_IOT_LOG_LEVEL_ERROR };
      az_iot_log_set_global_sink(&sink);
      int refused_before = fx->refused_count;
      inject_patch(fx, doc);
      az_iot_log_set_global_sink(NULL);
      bool over = count > capacity;
      assert_int_equal(
          az_iot_su_client_get_state(&fx->su),
          over ? AZ_IOT_SU_STATE_IDLE : AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
      assert_int_equal(cap.count, over ? 1 : 0);
      assert_int_equal(fx->refused_count, refused_before + (over ? 1 : 0));
      if (!over)
      {
        assert_int_equal(fx->su._internal.current_request.file_urls_count, (uint32_t)capacity);
        assert_ptr_equal(
            fx->su._internal.current_request.file_urls, fx->su._internal.file_url_storage);
      }
    }
  }
}

/* A payload larger than the request buffer is ignored, not truncated. */
static void oversized_update_metadata_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  static char big[AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE + 64];
  const char* base = signed_patch();
  size_t len = strlen(base);
  memcpy(big, base, len - 1); /* drop the closing brace */
  size_t pos = len - 1;
  pos += (size_t)snprintf(big + pos, sizeof(big) - pos, ",\"pad\":\"");
  while (pos < sizeof(big) - 3)
  {
    big[pos++] = 'x';
  }
  big[pos++] = '"';
  big[pos++] = '}';
  big[pos] = '\0';
  assert_true(strlen(big) > AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE);

  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  inject_patch(fx, big);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_int_equal(fx->refused_count, 1);
  assert_int_equal(fx->last_refused_reason, AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  /* Its workflow id is known, so it is reported FAILED as too large. */
  pump(fx, 5);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_int_equal(fx->chan.report_count, 1);
  assert_string_equal(fx->chan.last_workflow_id, "51552a54-765e-419f-892a-c822549b6f38");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_extended, "b0000001");
}

static void verify_failure_blocks_download_and_fails(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.verify_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  /* Verify ran; download never did. */
  bool saw_verify = false, saw_download = false;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_VERIFY)
    {
      saw_verify = true;
    }
    if (fx->log.ops[i] == OP_DOWNLOAD)
    {
      saw_download = true;
    }
  }
  assert_true(saw_verify);
  assert_false(saw_download);
  /* Terminal: machine returns to Idle after reporting FAILED. */
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
}

/* A manifest that is not JSON, with a well-formed JWS around it. */
static const char* not_json_manifest_patch(void)
{
  static char patch[4096];
  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));
  int n = snprintf(
      patch,
      sizeof(patch),
      "{\"workflowId\":\"7d2f0a8e-not-json\",\"updateManifest\":\"not-json\","
      "\"updateManifestSignature\":\"%s\","
      "\"fileUrls\":{\"f2f4a804ca17afbae\":\"http://example.com/payload.bin\"}}",
      jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  return patch;
}

/* A rejected signature fails the workflow before the manifest is parsed. */
static void rejected_signature_fails_before_manifest_is_parsed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  fx->log.verify_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, not_json_manifest_patch());
  pump(fx, 40);

  assert_int_equal((int)count_ops(&fx->log, OP_VERIFY), 1);
  assert_int_equal(fx->log.sha256_calls, 0);
  assert_int_equal((int)count_ops(&fx->log, OP_IS_INSTALLED), 0);
  assert_int_equal((int)count_ops(&fx->log, OP_DOWNLOAD), 0);
  assert_true(fx->state_event_count >= 3);
  assert_int_equal(fx->states[0], AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fx->states[1], AZ_IOT_SU_STATE_VERIFYING_MANIFEST);
  assert_int_equal(fx->states[2], AZ_IOT_SU_STATE_FAILED);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_int_equal(
      fx->chan.last_report.step_results[0].extended_result_code,
      (int32_t)AZ_IOT_SU_EXTENDED_RESULT(
          AZ_IOT_SU_FACILITY_MANIFEST, AZ_IOT_SU_MANIFEST_ERROR_ROOT_SIGNATURE));
  /* The FAILED transition says why. */
  assert_int_equal(fx->failed_count, 1);
  assert_int_equal(fx->last_failed_reason, AZ_IOT_ERR_AUTH);
  assert_int_equal(
      fx->last_failed_extended, fx->chan.last_report.step_results[0].extended_result_code);
}

/* A verified manifest that does not parse fails after verification. */
static void verified_malformed_manifest_fails_after_verification(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  inject_patch(fx, not_json_manifest_patch());
  pump(fx, 40);

  assert_int_equal((int)count_ops(&fx->log, OP_VERIFY), 2); /* SJWK + manifest */
  assert_int_equal(fx->log.sha256_calls, 1);
  assert_int_equal((int)count_ops(&fx->log, OP_IS_INSTALLED), 0);
  assert_int_equal((int)count_ops(&fx->log, OP_DOWNLOAD), 0);
  assert_true(fx->state_event_count >= 3);
  assert_int_equal(fx->states[1], AZ_IOT_SU_STATE_VERIFYING_MANIFEST);
  assert_int_equal(fx->states[2], AZ_IOT_SU_STATE_FAILED);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_int_equal(
      fx->chan.last_report.step_results[0].extended_result_code,
      (int32_t)AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_INTERNAL, 0u));
  assert_int_equal(fx->failed_count, 1);
  assert_int_equal(fx->last_failed_reason, AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(
      fx->last_failed_extended,
      (int32_t)AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_INTERNAL, 0u));
}

/* Build a payload signed under @p kid, or carrying @p jws_override when non-NULL. */
static const char* patch_with_jws(const char* id, const char* kid, const char* jws_override)
{
  static char jws[2048];
  static char patch[4096];
  if (jws_override == NULL)
  {
    build_jws_ex(jws, (int32_t)sizeof(jws), 0, 0, false, kid);
  }
  int n = snprintf(
      patch, sizeof(patch), k_patch_fmt, id, "1.1", jws_override != NULL ? jws_override : jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  return patch;
}

/* Each manifest verification failure reaches the report and the FAILED event
 * with its own sub-code. */
static void manifest_verification_failures_carry_their_cause(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  static char long_kid[201];
  memset(long_kid, 'k', sizeof(long_kid) - 1);

  struct
  {
    const char* id;
    const char* kid; /* NULL: "testkid" */
    const char* jws; /* NULL: built */
    const char* alg; /* NULL: "RS256" */
    int verify_fail_call; /* 0: none fails */
    az_iot_result verify_error; /* AZ_IOT_OK: AZ_IOT_ERR_AUTH */
    bool sha256_fails;
    bool sha256_wrong;
    uint32_t sub_code;
    az_iot_result reason;
  } cases[] = {
    { .id = "wf-root-signature",
      .verify_fail_call = 1,
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_ROOT_SIGNATURE,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-signature",
      .verify_fail_call = 2,
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_SIGNATURE,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-unsupported-key",
      .verify_fail_call = 2,
      .verify_error = AZ_IOT_ERR_INVALID_ARG,
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_SIGNATURE,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-unknown-kid",
      .kid = "not-a-root",
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_UNKNOWN_KID,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-alg",
      .alg = "RS512",
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_ALG,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-long-kid",
      .kid = long_kid,
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_TOO_LARGE,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-hash",
      .sha256_wrong = true,
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_HASH,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-two-parts",
      .jws = "aGVhZGVy.cGF5bG9hZA",
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_MALFORMED,
      .reason = AZ_IOT_ERR_AUTH },
    { .id = "wf-not-base64",
      .jws = "!!!.cGF5bG9hZA.c2ln",
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_MALFORMED,
      .reason = AZ_IOT_ERR_AUTH },
    /* Backend faults are not authentication failures. */
    { .id = "wf-sha-fails",
      .sha256_fails = true,
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_CRYPTO,
      .reason = AZ_IOT_ERR_INTERNAL },
    { .id = "wf-verify-out-of-memory",
      .verify_fail_call = 1,
      .verify_error = AZ_IOT_ERR_OUT_OF_MEMORY,
      .sub_code = AZ_IOT_SU_MANIFEST_ERROR_CRYPTO,
      .reason = AZ_IOT_ERR_INTERNAL },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    fx->log.verify_calls = 0;
    fx->log.verify_fail_call = cases[i].verify_fail_call;
    fx->log.verify_error = cases[i].verify_error;
    fx->log.manifest_sha256_fails = cases[i].sha256_fails;
    fx->log.manifest_sha256_wrong = cases[i].sha256_wrong;
    g_jws_alg = (cases[i].alg != NULL) ? cases[i].alg : "RS256";
    int failed_before = fx->failed_count;
    const char* patch = patch_with_jws(
        cases[i].id, (cases[i].kid != NULL) ? cases[i].kid : "testkid", cases[i].jws);
    g_jws_alg = "RS256";
    inject_patch(fx, patch);
    pump(fx, 40);

    int32_t expected
        = (int32_t)AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_MANIFEST, cases[i].sub_code);
    assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
    assert_string_equal(fx->chan.last_workflow_id, cases[i].id);
    assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, expected);
    assert_int_equal(fx->failed_count, failed_before + 1);
    assert_int_equal(fx->last_failed_reason, cases[i].reason);
    assert_int_equal(fx->last_failed_extended, expected);
  }
}

static void install_failure_triggers_rollback(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  /* Install ran and failed; restore (rollback) ran for step 0; apply never ran. */
  bool saw_install = false, saw_restore = false, saw_apply = false;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_INSTALL)
    {
      saw_install = true;
    }
    if (fx->log.ops[i] == OP_RESTORE)
    {
      saw_restore = true;
    }
    if (fx->log.ops[i] == OP_APPLY)
    {
      saw_apply = true;
    }
  }
  assert_true(saw_install);
  assert_true(saw_restore);
  assert_false(saw_apply);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
}

/* A failed install is the cause the FAILED event names, even when the
 * rollback also fails and replaces the overall extended result. */
static void a_failed_rollback_keeps_the_failure_cause(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  fx->log.restore_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  int32_t cause = (int32_t)AZ_IOT_SU_EXTENDED_RESULT(
      AZ_IOT_SU_FACILITY_INSTALL, (uint32_t)AZ_IOT_SU_RESULT_FAILURE);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, cause);
  assert_int_equal(fx->failed_count, 1);
  assert_int_equal(fx->last_failed_reason, AZ_IOT_ERR_INTERNAL);
  assert_int_equal(fx->last_failed_extended, cause);
}

static void hash_mismatch_blocks_install_and_fails(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  /* Make the streaming SHA-256 disagree with the manifest's expected hash. */
  memset(fx->log.file_hash, 0x00, sizeof(fx->log.file_hash));
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  /* Download happened, but the hash check failed before install/apply. */
  bool saw_download = false, saw_install = false, saw_apply = false;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_DOWNLOAD)
    {
      saw_download = true;
    }
    if (fx->log.ops[i] == OP_INSTALL)
    {
      saw_install = true;
    }
    if (fx->log.ops[i] == OP_APPLY)
    {
      saw_apply = true;
    }
  }
  assert_true(saw_download);
  assert_false(saw_install);
  assert_false(saw_apply);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->failed_count, 1);
  assert_int_equal(fx->last_failed_reason, AZ_IOT_ERR_AUTH);
  assert_int_equal(((uint32_t)fx->last_failed_extended >> 28), AZ_IOT_SU_FACILITY_HASH);
}

static void already_installed_is_rejected_without_download(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.is_installed_result = AZ_IOT_SU_RESULT_ALREADY_INSTALLED;
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  /* is_installed consulted; download never ran; back to Idle. */
  bool saw_is_installed = false, saw_download = false;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_IS_INSTALLED)
    {
      saw_is_installed = true;
    }
    if (fx->log.ops[i] == OP_DOWNLOAD)
    {
      saw_download = true;
    }
  }
  assert_true(saw_is_installed);
  assert_false(saw_download);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_int_equal(fx->chan.last_report.step_results[0].outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(
      fx->chan.last_report.step_results[0].failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_int_equal(fx->chan.last_report.step_results[0].result_code, 0);
  assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, 0);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_SKIPPED);
}

static void install_in_progress_reenters_then_completes(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_in_progress_once = true;
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  /* Install was called at least twice (once IN_PROGRESS, once SUCCESS), then
   * apply ran and we finished Idle. */
  int install_calls = 0;
  bool saw_apply = false;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_INSTALL)
    {
      install_calls++;
    }
    if (fx->log.ops[i] == OP_APPLY)
    {
      saw_apply = true;
    }
  }
  assert_true(install_calls >= 2);
  assert_true(saw_apply);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

static void reboot_required_persists_and_resumes(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* Install requires a reboot: the workflow snapshots itself via persist. */
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);
  assert_true(fx->log.persist_len > 40);
  assert_true(
      fx->log.persist_len <= AZ_IOT_SU_STATE_BLOB_MAX_SIZE(
          AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE,
          AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE,
          AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES));

  /* Simulate a reboot: forget the in-RAM workflow and the pre-reboot op log,
   * then resume purely from the persisted blob (post-reboot the install is
   * already applied, so it now reports SUCCESS). */
  fx->log.op_count = 0;
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;

  /* A workflow in progress is not overwritten by a resume. */
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_ERR_BUSY);
  assert_true(fx->su._internal.have_request);

  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  /* Resumed at the post-install boundary, not Idle. */
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);

  /* Continue: apply runs for the resumed step and the workflow finishes. */
  pump(fx, 40);
  bool saw_apply = false;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_APPLY)
    {
      saw_apply = true;
    }
  }
  assert_true(saw_apply);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

/* Resume raises its state change, synchronously, from inside resume().
 *
 * Deliberately a SECOND client over the same persisted store: that is the real
 * post-reboot shape, and it is the only way the event is observable. The other
 * resume tests reuse the instance that is already at INSTALL_COMPLETE, so
 * set_su_state() suppresses the unchanged value and nothing is raised -- they
 * would pass whether or not resume reported at all. */
static void resuming_a_fresh_client_reports_the_restored_state(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* Get a non-Idle state into the store. */
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  az_iot_su_platform_hooks hooks;
  init_hooks(fx, &hooks, &fx->crypto);

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";

  az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
  su_opts.hooks = &hooks;
  su_opts.root_keys = k_root_keys;
  su_opts.root_key_count = sizeof(k_root_keys) / sizeof(k_root_keys[0]);
  su_opts.device_properties = &device_properties;
  su_opts.workspace = g_second_workspace;
  su_opts.workspace_size = sizeof(g_second_workspace);

  fake_channel chan2;
  memset(&chan2, 0, sizeof(chan2));
  chan2.report_result = AZ_IOT_OK;
  az_iot_su_channel channel2;
  channel2.vtable = &k_fake_channel_vtable;
  channel2.ctx = &chan2;

  /* Heap-allocated: the client struct is far too large for a test frame. */
  az_iot_su_client* fresh = (az_iot_su_client*)calloc(1, sizeof(*fresh));
  assert_non_null(fresh);
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(fresh, &channel2, &fx->crypto.base, &su_opts),
      AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(fresh), AZ_IOT_SU_STATE_IDLE);

  /* Observing from before the resume, which is the only way to see it. */
  fx->state_event_count = 0;
  assert_int_equal(az_iot_su_client_add_observer(fresh, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_resume(fresh), AZ_IOT_OK);

  /* Raised during resume(), not on a later pump. */
  assert_int_equal(fx->state_event_count, 1);
  assert_int_equal(fx->last_previous_state, AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->last_state, AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_int_equal(az_iot_su_client_get_state(fresh), AZ_IOT_SU_STATE_INSTALL_COMPLETE);

  /* The restored record is the fresh client's to retire once it finishes. */
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  for (int i = 0; i < 40 && az_iot_su_client_get_state(fresh) != AZ_IOT_SU_STATE_IDLE; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(fresh), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(fresh), AZ_IOT_SU_STATE_IDLE);
  assert_false(fx->log.have_persist);

  az_iot_su_client_deinit(fresh);
  free(fresh);
}

static void resume_with_no_persisted_state_stays_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* No blob persisted yet: resume is a clean no-op. */
  assert_false(fx->log.have_persist);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

/* Reporting is keyed on workflowId and is therefore per-workflow: a device with
 * no workflow in flight has nothing the service could attribute a report to.
 * Refreshing device properties must be accepted and must NOT manufacture a
 * report. */
static void update_device_properties_is_accepted_without_reporting(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  /* drain the startup tick */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  fx->chan.report_count = 0;

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar2";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "2.0";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, 0);
}

/* With a workflow in flight the same tick DOES report, and the report carries
 * the workflow id the deployment was delivered with. */
static void report_carries_the_active_workflow_id(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  fx->chan.report_count = 0;

  inject_patch(fx, signed_patch());
  pump(fx, 40);

  assert_true(fx->chan.report_count > 0);
  assert_string_equal(fx->chan.last_workflow_id, "51552a54-765e-419f-892a-c822549b6f38");
}

static void failure_after_success_does_not_replay_success(void** state)
{
  fixture* fx = (fixture*)*state;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);

  fx->log.verify_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, build_patch("failed-after-success"));
  pump(fx, 40);
  assert_string_equal(fx->chan.last_workflow_id, "failed-after-success");
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);

  fx->log.verify_result = AZ_IOT_SU_RESULT_SUCCESS;
  inject_patch(fx, build_patch("new-after-failure"));
  pump(fx, 2);
  assert_string_equal(fx->chan.last_workflow_id, "new-after-failure");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  pump(fx, 40);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

static void rejected_failure_report_retains_outcome_after_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && az_iot_su_client_get_state(&fx->su) != AZ_IOT_SU_STATE_FAILED; ++i)
  {
    if (az_iot_su_client_get_state(&fx->su) == AZ_IOT_SU_STATE_DOWNLOAD_STARTED)
    {
      fx->chan.report_result = AZ_IOT_ERR_TIMEOUT;
    }
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_FAILED);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_true(fx->su._internal.device_properties_report_pending);

  /* The refused failure report is retried, then the machine returns to Idle. */
  fx->chan.report_result = AZ_IOT_OK;
  pump(fx, 40);
  assert_false(fx->su._internal.device_properties_report_pending);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
}

static void report_before_manifest_parse_has_no_step_results(void** state)
{
  fixture* fx = (fixture*)*state;
  inject_patch(fx, signed_patch());

  assert_int_equal(az_iot_su__report_state(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, 1);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  assert_int_equal(fx->chan.last_report.step_results_count, 0);
  assert_null(fx->chan.last_report.step_results);
}

static void terminal_report_preserves_step_results_at_capacity(void** state)
{
  fixture* fx = (fixture*)*state;
  inject_patch(fx, signed_patch());

  fx->su._internal.state = AZ_IOT_SU_STATE_IDLE;
  fx->su._internal.pending_outcome = AZ_IOT_SU_OUTCOME_FAILED;
  fx->su._internal.step_results_count = AZ_IOT_SU_MAX_STEP_COUNT;
  uint8_t details[] = { 'a', '\0', 'b' };
  for (int32_t i = 0; i < fx->su._internal.step_results_count; ++i)
  {
    fx->su._internal.step_results[i].outcome = AZ_IOT_SU_OUTCOME_FAILED;
    fx->su._internal.step_results[i].failure_origin = AZ_IOT_SU_FAILURE_ORIGIN_AGENT_CORE;
    fx->su._internal.step_results[i].result_code = -(100 + i);
    fx->su._internal.step_results[i].extended_result_code
        = AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_INTERNAL, (uint32_t)i);
    fx->su._internal.step_results[i].result_details = AZ_SPAN_FROM_BUFFER(details);
  }

  assert_int_equal(az_iot_su__report_state(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, 1);
  assert_int_equal(fx->chan.last_report.step_results_count, AZ_IOT_SU_MAX_STEP_COUNT);

  /* A retaining channel copies the array and span bytes before the engine
   * reuses its storage for another workflow. */
  memset(fx->su._internal.step_results, 0, sizeof(fx->su._internal.step_results));
  memset(details, 0, sizeof(details));
  static const uint8_t expected_details[] = { 'a', '\0', 'b' };
  for (int32_t i = 0; i < fx->chan.last_report.step_results_count; ++i)
  {
    const az_iot_su_step_result* step = &fx->chan.last_report.step_results[i];
    assert_int_equal(step->outcome, AZ_IOT_SU_OUTCOME_FAILED);
    assert_int_equal(step->failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_AGENT_CORE);
    assert_int_equal(step->result_code, -(100 + i));
    assert_int_equal(
        step->extended_result_code,
        AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_INTERNAL, (uint32_t)i));
    assert_int_equal(az_span_size(step->result_details), sizeof(expected_details));
    assert_memory_equal(
        az_span_ptr(step->result_details), expected_details, sizeof(expected_details));
  }
}

/* Custom (compatibility) properties are cached by the engine and, under software updates,
 * are carried in agentInfo on the fetch, which is the channel's business, not
 * the engine's. What remains engine-side is that they are accepted and cached. */
static void custom_device_properties_are_accepted_and_serialized(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);

  static const az_iot_su_custom_property customs[] = {
    { "location", "building42" },
    { "tier", "gold" },
  };
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";
  device_properties.custom_properties = customs;
  device_properties.custom_properties_count = sizeof(customs) / sizeof(customs[0]);
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);

  const az_iot_su_device_properties* cached = &fx->su._internal.device_properties;
  assert_int_equal(cached->custom_properties_count, 2);
  assert_string_equal(cached->custom_properties[0].name, "location");
  assert_string_equal(cached->custom_properties[0].value, "building42");
  assert_string_equal(cached->custom_properties[1].name, "tier");
  assert_string_equal(cached->custom_properties[1].value, "gold");
}

/* The public entry point takes a CONNECTION and nothing else: the SDK owns the
 * device-update protocol end to end. */

static void public_initialize_takes_a_connection_and_builds_its_own_channel(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)fx;

  hook_log log = { 0 };
  mock_crypto crypto = make_mock_crypto(&log);

  /* The client takes its crypto backend from the connection. */
  az_iot_connection_client conn;
  az_iot_connection_client_options copts = { 0 };
  copts.iothub_hostname = "broker.example";
  copts.port = 8883;
  copts.device_id = "ut-su-public";
  copts.crypto = &crypto.base;
  assert_int_equal(az_iot_test_connection_client_init(&conn, &copts), AZ_IOT_OK);

  az_iot_su_platform_hooks hooks = { 0 };
  hooks.install_fn = mock_install;
  hooks.apply_fn = mock_apply;
  hooks.user_ctx = &log;

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";

  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  o.hooks = &hooks;
  o.device_properties = &device_properties;
  o.workspace = g_second_workspace;
  o.workspace_size = sizeof(g_second_workspace);

  /* The connection is NOT open: the bootstrap update check runs before the
   * device registers, so initialize must not require a live session. */
  az_iot_su_client su;
  assert_int_equal(az_iot_su_client_init(&su, &conn, &o), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&su), AZ_IOT_SU_STATE_IDLE);
  az_iot_su_client_deinit(&su);

  /* The channel state lives INSIDE the client. Initialization must not zero the
   * client after building it there, or the channel would be left bound to a
   * wiped state struct -- with a NULL connection -- and would fail only later,
   * on the first operation. Reaching the connection through the client proves
   * it survived initialization. */
  az_iot_su_client su_state;
  assert_int_equal(az_iot_su_client_init(&su_state, &conn, &o), AZ_IOT_OK);
  const az_iot_su_channel_dps* bound
      = (const az_iot_su_channel_dps*)(const void*)&su_state._internal.channel_storage;
  assert_ptr_equal(bound->connection, &conn);
  assert_ptr_equal(su_state._internal.channel.ctx, bound);
  az_iot_su_client_deinit(&su_state);

  az_iot_su_client su_no_conn;
  assert_int_equal(az_iot_su_client_init(&su_no_conn, NULL, &o), AZ_IOT_ERR_INVALID_ARG);

  az_iot_test_connection_client_deinit(&conn);
}

typedef struct layout_log
{
  char last_error[256];
  int errors;
} layout_log;

static void layout_log_sink(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  layout_log* log = (layout_log*)user_ctx;
  (void)component;
  (void)file;
  (void)line;
  if (level == AZ_IOT_LOG_LEVEL_ERROR)
  {
    log->errors++;
    snprintf(log->last_error, sizeof(log->last_error), "%s", msg);
  }
}

/* The application allocates az_iot_su_client with its own capacity macros. A
 * value that differs from the SDK build is refused before the client is
 * written, since the SDK's view of it may be larger than the allocation. */
static void public_initialize_rejects_a_client_layout_mismatch(void** state)
{
  (void)state;

  hook_log log = { 0 };
  mock_crypto crypto = make_mock_crypto(&log);

  az_iot_connection_client conn;
  az_iot_connection_client_options copts = { 0 };
  copts.iothub_hostname = "broker.example";
  copts.port = 8883;
  copts.device_id = "ut-su-layout";
  copts.crypto = &crypto.base;
  assert_int_equal(az_iot_test_connection_client_init(&conn, &copts), AZ_IOT_OK);

  az_iot_su_platform_hooks hooks = { 0 };
  hooks.install_fn = mock_install;
  hooks.apply_fn = mock_apply;
  hooks.user_ctx = &log;

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";

  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  o.hooks = &hooks;
  o.device_properties = &device_properties;
  o.workspace = g_second_workspace;
  o.workspace_size = sizeof(g_second_workspace);

  layout_log captured = { 0 };
  az_iot_log_sink sink = { layout_log_sink, &captured, AZ_IOT_LOG_LEVEL_ERROR };
  az_iot_log_set_global_sink(&sink);

  static az_iot_su_client su;
  static uint8_t untouched[sizeof(az_iot_su_client)];
  memset(untouched, 0xA5, sizeof(untouched));

  const az_iot_su_client_layout good = {
    sizeof(az_iot_su_client_layout),           sizeof(az_iot_su_client),
    (size_t)AZ_IOT_SU_MAX_STEP_COUNT,          (size_t)AZ_IOT_SU_MAX_FILE_COUNT,
    (size_t)AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP,
  };
  const struct
  {
    size_t offset;
    const char* named;
  } fields[] = {
    { offsetof(az_iot_su_client_layout, layout_size), "az_iot_su_client_layout" },
    { offsetof(az_iot_su_client_layout, client_size), "sizeof(az_iot_su_client)" },
    { offsetof(az_iot_su_client_layout, max_step_count), "AZ_IOT_SU_MAX_STEP_COUNT" },
    { offsetof(az_iot_su_client_layout, max_file_count), "AZ_IOT_SU_MAX_FILE_COUNT" },
    { offsetof(az_iot_su_client_layout, max_file_count_per_step),
      "AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP" },
  };
  const long deltas[] = { -1, 1 };

  for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
  {
    for (size_t d = 0; d < sizeof(deltas) / sizeof(deltas[0]); ++d)
    {
      az_iot_su_client_layout bad = good;
      size_t* field = (size_t*)((uint8_t*)&bad + fields[i].offset);
      *field = (size_t)((long)*field + deltas[d]);

      memset(&su, 0xA5, sizeof(su));
      captured.errors = 0;
      captured.last_error[0] = '\0';
      assert_int_equal(az_iot_su_client_init_checked(&su, &conn, &o, &bad), AZ_IOT_ERR_INVALID_ARG);
      assert_memory_equal(&su, untouched, sizeof(su));
      assert_int_equal(captured.errors, 1);
      assert_non_null(strstr(captured.last_error, fields[i].named));
    }
  }

  /* NULL layout, and a layout checked even when the other arguments are NULL. */
  captured.last_error[0] = '\0';
  assert_int_equal(az_iot_su_client_init_checked(&su, &conn, &o, NULL), AZ_IOT_ERR_INVALID_ARG);
  assert_non_null(strstr(captured.last_error, "az_iot_su_client_layout"));
  az_iot_su_client_layout bad_req = good;
  bad_req.max_step_count++;
  captured.last_error[0] = '\0';
  assert_int_equal(
      az_iot_su_client_init_checked(NULL, NULL, NULL, &bad_req), AZ_IOT_ERR_INVALID_ARG);
  assert_non_null(strstr(captured.last_error, "AZ_IOT_SU_MAX_STEP_COUNT"));

  captured.errors = 0;
  assert_int_equal(az_iot_su_client_init_checked(&su, &conn, &o, &good), AZ_IOT_OK);
  assert_int_equal(captured.errors, 0);
  assert_int_equal(az_iot_su_client_get_state(&su), AZ_IOT_SU_STATE_IDLE);
  az_iot_su_client_deinit(&su);

  az_iot_log_set_global_sink(NULL);
  az_iot_test_connection_client_deinit(&conn);
}

/* extendedResultCodes is contract-shaped: comma-separated UNSIGNED hex int32,
 * NO "0x" prefix, no fixed width, case-insensitive. Pinned here because nothing
 * else asserts the wire form, and a prefixed or zero-padded value is accepted by
 * the compiler while being wrong on the wire. */
static void extended_result_codes_are_bare_hex(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  fx->chan.report_count = 0;

  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  assert_true(fx->chan.report_count > 0);
  const char* ext = fx->chan.last_extended;
  assert_non_null(ext);
  assert_true(ext[0] != '\0');
  /* no 0x/0X prefix */
  assert_false(ext[0] == '0' && (ext[1] == 'x' || ext[1] == 'X'));
  /* Walk the comma-separated list explicitly: every segment must be non-empty
   * and hex-only. Checking the character set alone would accept a leading or
   * trailing comma and empty segments such as "1,,2", none of which are valid
   * values of this field. */
  const char* c = ext;
  size_t segments = 0;
  while (*c != '\0')
  {
    size_t digits = 0;
    while (*c != '\0' && *c != ',')
    {
      assert_true((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f') || (*c >= 'A' && *c <= 'F'));
      ++digits;
      ++c;
    }
    /* Rejects "", a leading comma, a trailing comma, and ",,". */
    assert_true(digits > 0);
    /* Unsigned int32, so at most 8 hex digits. */
    assert_true(digits <= 8);
    ++segments;

    if (*c == ',')
    {
      ++c; /* a separator must be followed by another segment */
      assert_true(*c != '\0');
    }
  }
  assert_true(segments > 0);
}

static void device_properties_too_small_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)fx;

  az_iot_connection_client conn;
  fake_channel fc;
  az_iot_su_channel channel;
  az_iot_su_client su;
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device2";
  assert_int_equal(az_iot_test_connection_client_init(&conn, &opts), AZ_IOT_OK);
  memset(&fc, 0, sizeof(fc));
  channel.vtable = &k_fake_channel_vtable;
  channel.ctx = &fc;

  hook_log log = { 0 };
  az_iot_su_platform_hooks hooks = { 0 };
  mock_crypto crypto = make_mock_crypto(&log);
  hooks.install_fn = mock_install;
  hooks.apply_fn = mock_apply;
  hooks.user_ctx = &log;

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "AReallyLongManufacturerNameThatWillNotFit";
  device_properties.model = "AndAModelToo";

  az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
  su_opts.hooks = &hooks;
  su_opts.device_properties = &device_properties;
  su_opts.limits.device_properties_size = 8;
  su_opts.workspace = g_second_workspace;
  su_opts.workspace_size = az_iot_su_workspace_size(&su_opts.limits);
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su, &channel, &crypto.base, &su_opts),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  az_iot_test_connection_client_deinit(&conn);
}

/* cancel_update is required: without it a late verdict could be taken for a
 * newer request's, since verdicts carry no request identity. */
static void a_channel_without_cancel_update_is_rejected(void** state)
{
  (void)state;
  fake_channel fc;
  memset(&fc, 0, sizeof(fc));
  az_iot_su_channel_vtable vtable = k_fake_channel_vtable;
  vtable.cancel_update = NULL;
  az_iot_su_channel channel = { .vtable = &vtable, .ctx = &fc };

  hook_log log = { 0 };
  az_iot_su_platform_hooks hooks = { 0 };
  mock_crypto crypto = make_mock_crypto(&log);
  hooks.install_fn = mock_install;
  hooks.apply_fn = mock_apply;
  hooks.user_ctx = &log;
  az_iot_su_device_properties device_properties = { .manufacturer = "m", .model = "n" };
  az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
  su_opts.hooks = &hooks;
  su_opts.device_properties = &device_properties;
  su_opts.workspace = g_second_workspace;
  su_opts.workspace_size = sizeof(g_second_workspace);

  az_iot_su_client su;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su, &channel, &crypto.base, &su_opts),
      AZ_IOT_ERR_INVALID_ARG);
  assert_false(fc.opened);
}

/** @brief Run do_work until the workflow reaches @p target; fails after @p max_iters. */
static void pump_to_state(fixture* fx, az_iot_su_state target, int max_iters)
{
  for (int i = 0; i < max_iters && az_iot_su_client_get_state(&fx->su) != target; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), target);
}

/* Details are taken only for a step of a verified workflow, bounded by
 * result_details_size, and reported with the terminal step result. The
 * observer gets that report on the terminal acceptance. */
static void step_result_details_are_bounded_and_reported(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  az_span ok = AZ_SPAN_FROM_STR("flash bank B written");

  assert_int_equal(az_iot_su_client_set_step_result_details(NULL, 0, ok), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_set_step_result_details(&fx->su, 0, ok), AZ_IOT_ERR_NOT_FOUND);

  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_set_step_result_details(&fx->su, 0, ok), AZ_IOT_ERR_NOT_FOUND);
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);

  uint8_t too_long[AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE + 1];
  memset(too_long, 'x', sizeof(too_long));
  assert_int_equal(
      az_iot_su_client_set_step_result_details(
          &fx->su, 0, az_span_create(too_long, (int32_t)sizeof(too_long))),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_su_client_set_step_result_details(
          &fx->su, 0, az_span_create(too_long, (int32_t)sizeof(too_long) - 1)),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_su_client_set_step_result_details(
          &fx->su, (uint32_t)fx->su._internal.step_results_count, ok),
      AZ_IOT_ERR_NOT_FOUND);
  /* The last call wins; the caller's buffer is not referenced. */
  char text[32];
  snprintf(text, sizeof(text), "%s", "flash bank B written");
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, az_span_create_from_str(text)),
      AZ_IOT_OK);
  memset(text, 0, sizeof(text));

  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_true(az_span_is_content_equal(fx->chan.last_report.step_results[0].result_details, ok));
  assert_int_equal(fx->accepted_report_count, 1);
  assert_int_equal(fx->accepted_report_outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->accepted_report_steps, 1);
  assert_string_equal(fx->accepted_step_details, "flash bank B written");

  /* After the workflow there is no step to annotate. */
  assert_int_equal(az_iot_su_client_set_step_result_details(&fx->su, 0, ok), AZ_IOT_ERR_NOT_FOUND);
}

/* Details of a step that failed are reported with its failure. */
static void a_failed_step_reports_its_details(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);
  assert_int_equal(
      az_iot_su_client_set_step_result_details(
          &fx->su, 0, AZ_SPAN_FROM_STR("signature check of image failed")),
      AZ_IOT_OK);
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.step_results[0].outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_true(az_span_is_content_equal(
      fx->chan.last_report.step_results[0].result_details,
      AZ_SPAN_FROM_STR("signature check of image failed")));
}

/* Details set before a reboot are persisted with the step and reported after it. */
static void step_result_details_survive_a_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("installed slot 2")),
      AZ_IOT_OK);
  pump_to_checkpoint(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_true(az_span_is_content_equal(
      fx->chan.last_report.step_results[0].result_details, AZ_SPAN_FROM_STR("installed slot 2")));
}

/* Details replaced or cleared while waiting for the reboot are saved before
 * the workflow goes on, and the resumed workflow reports them. */
static void change_details_at_the_reboot_point(fixture* fx, az_span replacement)
{
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("first text")),
      AZ_IOT_OK);
  pump_to_checkpoint(fx);

  int writes = fx->log.persist_calls;
  assert_int_equal(az_iot_su_client_set_step_result_details(&fx->su, 0, replacement), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  /* Rewritten before the workflow moves on; the device reboots here. */
  assert_int_equal(fx->log.persist_calls, writes + 1);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);

  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_true(
      az_span_is_content_equal(fx->chan.last_report.step_results[0].result_details, replacement));
}

static void step_result_details_replaced_at_the_reboot_point_are_saved(void** state)
{
  change_details_at_the_reboot_point((fixture*)*state, AZ_SPAN_FROM_STR("second text"));
}

static void step_result_details_cleared_at_the_reboot_point_are_saved(void** state)
{
  change_details_at_the_reboot_point((fixture*)*state, AZ_SPAN_EMPTY);
}

/* Setting the saved text again at a reboot point, as a hook called per chunk
 * may, writes nothing; a different text still rewrites the record once. */
static void unchanged_step_result_details_write_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("same text")),
      AZ_IOT_OK);
  pump_to_checkpoint(fx);

  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(
        az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("same text")),
        AZ_IOT_OK);
    assert_false(fx->su._internal.checkpoint_pending);
  }
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("other text")),
      AZ_IOT_OK);
  assert_true(fx->su._internal.checkpoint_pending);
  int writes = fx->log.persist_calls;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->log.persist_calls, writes + 1);
}

/* A failed rewrite is reported and retried; the workflow waits, and the
 * change is durable only after PERSIST_RECOVERED. */
static void a_failed_details_rewrite_is_retried_before_the_workflow_goes_on(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);
  pump_to_checkpoint(fx);

  fx->log.persist_failures = 1;
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("new text")),
      AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->persist_failed_count, 1);
  assert_int_equal(fx->persist_recovered_count, 0);
  assert_true(fx->su._internal.checkpoint_pending);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);

  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->persist_recovered_count, 1);
  assert_false(fx->su._internal.checkpoint_pending);

  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_true(az_span_is_content_equal(
      fx->chan.last_report.step_results[0].result_details, AZ_SPAN_FROM_STR("new text")));
}

/* A report that does not fit the message limit goes out without step
 * details rather than not at all. */
static void a_report_too_large_is_sent_without_step_details(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->chan.report_details_do_not_fit = true;
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("long text")),
      AZ_IOT_OK);
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_int_equal(az_span_size(fx->chan.last_report.step_results[0].result_details), 0);
  assert_int_equal(
      fx->chan.last_report.step_results[0].result_code, AZ_IOT_SU_AGENT_RESULT_CODE_SUCCESS);
  /* The event carries the report as sent: without the details. */
  assert_int_equal(fx->accepted_report_count, 1);
  assert_int_equal(fx->accepted_report_steps, 1);
  assert_string_equal(fx->accepted_step_details, "");
}

/* Details set from is_installed_fn are reported with the SKIPPED outcome. */
static void details_set_from_is_installed_are_reported(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->log.is_installed_result = AZ_IOT_SU_RESULT_ALREADY_INSTALLED;
  fx->log.su_client = &fx->su;
  fx->log.is_installed_details = "version 1.0 found";
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(fx->log.is_installed_details_result, AZ_IOT_OK);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_true(az_span_is_content_equal(
      fx->chan.last_report.step_results[0].result_details, AZ_SPAN_FROM_STR("version 1.0 found")));
  assert_int_equal(fx->accepted_report_outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_string_equal(fx->accepted_step_details, "version 1.0 found");
}

/* A refused report leaves an earlier one awaiting its verdict as the one the
 * verdict reports. */
static void a_refused_report_keeps_the_pending_one(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  int32_t sent_code = fx->chan.last_report.result_code;

  /* A newer terminal report, with another result, is refused. */
  fx->su._internal.pending_outcome = AZ_IOT_SU_OUTCOME_SKIPPED;
  fx->su._internal.install_result.result_code = -77;
  fx->chan.report_result = AZ_IOT_ERR_BUSY;
  assert_int_equal(az_iot_su__report_state(&fx->su), AZ_IOT_ERR_BUSY);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->accepted_report_count, 1);
  assert_int_equal(fx->accepted_report_outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->accepted_report_result_code, sent_code);
}

/* The largest installed update id the client accepts (its three parts and their
 * terminators fill AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE) reaches the accepted-report
 * event whole, whichever parts are long; one byte more is refused up front. */
static void the_largest_installed_id_reaches_the_accepted_report(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;

  /* Provider and name take at most 64 characters; the version takes the rest. */
  static char long_provider[65];
  static char long_name[65];
  memset(long_provider, 'p', 64);
  memset(long_name, 'n', 64);
  enum
  {
    LONG_VERSION = AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE - 5, /* two 1-byte parts, three NULs */
    MID_VERSION = AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE - 65 - 2 - 1, /* a 64-byte and a 1-byte part */
    SHORT_VERSION = AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE - 2 * 65 - 1 /* two 64-byte parts */
  };
  static char long_version[LONG_VERSION + 2];
  memset(long_version, '0', LONG_VERSION + 1);
  long_version[1] = '.';
  long_version[LONG_VERSION + 1] = '\0';
  static char mid_version[MID_VERSION + 1];
  memcpy(mid_version, long_version, MID_VERSION);
  static char short_version[SHORT_VERSION + 1];
  memcpy(short_version, long_version, SHORT_VERSION);

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "a";
  device_properties.installed_update_id.name = "b";
  device_properties.installed_update_id.version = long_version; /* one byte too many */
  assert_int_not_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  long_version[LONG_VERSION] = '\0';

  const char* workflows[3] = { "aaaaaaaa-0000-0000-0000-00000000000a",
                               "bbbbbbbb-0000-0000-0000-00000000000b",
                               "cccccccc-0000-0000-0000-00000000000c" };
  const char* ids[3][3] = { { "a", "b", long_version },
                            { long_provider, "b", mid_version },
                            { long_provider, long_name, short_version } };
  for (int i = 0; i < 3; ++i)
  {
    const char* parts[3] = { ids[i][0], ids[i][1], ids[i][2] };
    device_properties.installed_update_id.provider = parts[0];
    device_properties.installed_update_id.name = parts[1];
    device_properties.installed_update_id.version = parts[2];
    assert_int_equal(
        az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);

    inject_patch(fx, build_patch(workflows[i]));
    pump(fx, 40);
    assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
    int before = fx->accepted_report_count;
    fx->chan.result_cb(
        AZ_IOT_SU_OP_REPORT_STATUS,
        AZ_IOT_OK,
        AZ_IOT_SU_ERROR_ACTION_NONE,
        NULL,
        fx->chan.engine_ctx);
    assert_int_equal(fx->accepted_report_count, before + 1);
    assert_true(fx->accepted_has_installed);
    for (int k = 0; k < 3; ++k)
    {
      assert_string_equal(fx->accepted_installed[k], parts[k]);
    }
  }
}

static void workspace_size_follows_the_limits(void** state)
{
  (void)state;
  az_iot_su_limits limits = az_iot_su_limits_default();
  assert_int_equal(limits.max_update_size, AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE);
  assert_int_equal(limits.scratch_size, AZ_IOT_SU_VERIFY_SCRATCH_SIZE);
  assert_int_equal(limits.max_message_size, AZ_IOT_SU_DEFAULT_MAX_MESSAGE_SIZE);
  assert_int_equal(limits.device_properties_size, AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE);
  assert_int_equal(limits.result_details_size, AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE);
  assert_int_equal(limits.max_related_files, AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES);
  assert_int_equal(az_iot_su_workspace_size(&limits), AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE);
  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  assert_memory_equal(&o.limits, &limits, sizeof(limits));

  limits.max_update_size = 1000;
  limits.scratch_size = 300;
  limits.max_message_size = AZ_IOT_SU_MIN_MESSAGE_SIZE;
  limits.device_properties_size = 50;
  limits.result_details_size = 10;
  assert_int_equal(
      az_iot_su_workspace_size(&limits),
      1300 + 2u * 50u + AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE + AZ_IOT_SU_MIN_MESSAGE_SIZE
          + 2u * AZ_IOT_SU_PERSIST_OVERHEAD + 50u * AZ_IOT_SU_MAX_STEP_COUNT + 11u
          + AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS * sizeof(az_iot_su_root_key)
          + AZ_IOT_SU_DEFAULT_MAX_OBSERVERS * sizeof(az_iot_su_observer_registration)
          + AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES
              * (sizeof(az_iot_su_client_update_manifest_file) + 16u
                 + sizeof(az_iot_su_client_file_url))
          + (AZ_IOT_SU_MAX_FILE_COUNT + 1u) * sizeof(az_iot_su_client_file_url)
          + sizeof(az_iot_su_workspace_alignment) - 1u);
  assert_int_equal(
      az_iot_su_workspace_size(&limits),
      AZ_IOT_SU_WORKSPACE_SIZE(
          1000,
          300,
          AZ_IOT_SU_MIN_MESSAGE_SIZE,
          50,
          10,
          AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS,
          AZ_IOT_SU_DEFAULT_MAX_OBSERVERS,
          AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES));
  limits.max_root_keys = 0;
  limits.max_observers = 0;
  limits.max_related_files = 0;
  assert_int_equal(
      az_iot_su_workspace_size(&limits),
      AZ_IOT_SU_WORKSPACE_SIZE(1000, 300, AZ_IOT_SU_MIN_MESSAGE_SIZE, 50, 10, 0, 0, 0));
  limits.max_related_files = AZ_IOT_SU_MAX_LIMIT_COUNT + 1u;
  assert_int_equal(az_iot_su_workspace_size(&limits), 0);
  limits.max_root_keys = AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS;
  limits.max_observers = AZ_IOT_SU_DEFAULT_MAX_OBSERVERS;
  limits.max_related_files = AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES;

  assert_int_equal(az_iot_su_workspace_size(NULL), 0);
  az_iot_su_limits bad = limits;
  bad.max_update_size = 255;
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
  bad = limits;
  bad.scratch_size = 255;
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
  bad = limits;
  bad.max_message_size = AZ_IOT_SU_MIN_MESSAGE_SIZE - 1; /* the largest report might not fit */
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
  bad = limits;
  bad.device_properties_size = 0;
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
  bad = limits;
  bad.result_details_size = AZ_IOT_SU_MAX_RESULT_DETAILS_SIZE + 1;
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
  bad = limits;
  bad.max_root_keys = AZ_IOT_SU_MAX_LIMIT_COUNT + 1;
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
  bad = limits;
  bad.max_observers = AZ_IOT_SU_MAX_LIMIT_COUNT + 1;
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
  bad = limits;
  bad.max_update_size = (size_t)INT32_MAX;
  assert_int_equal(az_iot_su_workspace_size(&bad), 0);
}

static void init_checks_the_workspace(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_device_properties device_properties = { .manufacturer = "m" };
  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  o.hooks = &fx->su._internal.hooks;
  o.device_properties = &device_properties;
  o.limits.max_update_size = 1024;
  size_t need = az_iot_su_workspace_size(&o.limits);
  az_iot_su_client client;
  fake_channel fc = { 0 };
  az_iot_su_channel channel = { &k_fake_channel_vtable, &fc };

  o.workspace = NULL;
  o.workspace_size = need;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &o),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_init(&client, &fx->conn, &o), AZ_IOT_ERR_INVALID_ARG);

  o.workspace = g_second_workspace;
  o.workspace_size = need - 1;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &o),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(az_iot_su_client_init(&client, &fx->conn, &o), AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  o.workspace_size = need;
  o.limits.scratch_size = 10;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &o),
      AZ_IOT_ERR_INVALID_ARG);
  assert_false(fc.opened);
  assert_false(fx->conn.dps_session_wanted);

  o.limits.scratch_size = AZ_IOT_SU_VERIFY_SCRATCH_SIZE;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &o),
      AZ_IOT_OK);
  /* The root keys, observers, related files, file URLs, update copy, records and scratch lie
   * inside the workspace, in that order. */
  assert_true((uint8_t*)client._internal.root_keys >= g_second_workspace);
  assert_ptr_equal(
      client._internal.related_file_storage,
      (void*)((uint8_t*)client._internal.observers
              + o.limits.max_observers * sizeof(az_iot_su_observer_registration)));
  assert_ptr_equal(
      client._internal.file_url_storage,
      (void*)(client._internal.related_file_storage + o.limits.max_related_files));
  assert_ptr_equal(
      client._internal.persist_blob,
      (uint8_t*)(client._internal.file_url_storage
                 + AZ_IOT_SU_FILE_URL_CAPACITY(o.limits.max_related_files)));
  assert_true(client._internal.request_buffer > client._internal.persist_blob);
  assert_int_equal(client._internal.request_buffer_size, 1024);
  assert_true(
      client._internal.device_properties_buffer + client._internal.device_properties_buffer_size
      <= g_second_workspace + need);
  az_iot_su_client_deinit(&client);
}

/* A file URL longer than the scratch cannot be checked, so the update is
 * refused as too large, not as malformed, and nothing is started. */
static void a_string_over_the_scratch_is_refused_as_too_large(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
  az_iot_su_client_deinit(&fx->su);
  az_iot_su_limits limits = az_iot_su_limits_default();
  limits.scratch_size = 256;
  init_fixture_client_with_limits(fx, &hooks, &limits);
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  static char patch[SU_TEST_PATCH_SIZE];
  const char* base = signed_patch();
  const char* url = strstr(base, "http://example.com/payload.bin");
  assert_non_null(url);
  char long_url[300];
  memset(long_url, 'u', sizeof(long_url) - 1);
  long_url[sizeof(long_url) - 1] = '\0';
  int n = snprintf(
      patch,
      sizeof(patch),
      "%.*shttp://example.com/%s%s",
      (int)(url - base),
      base,
      long_url,
      url + strlen("http://example.com/payload.bin"));
  assert_true(n > 0 && (size_t)n < sizeof(patch));

  inject_patch(fx, patch);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->refused_count, 1);
  assert_int_equal(fx->last_refused_reason, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal((int)fx->log.op_count, 0);
}

static void device_properties_buffer_size_matches_need(void** state)
{
  fixture* fx = (fixture*)*state;
  (void)fx;

  assert_int_equal(az_iot_su_device_properties_buffer_size(NULL), 0);

  az_iot_connection_client conn;
  fake_channel fc;
  az_iot_su_channel channel;
  az_iot_connection_client_options opts = { 0 };
  opts.iothub_hostname = "broker.example";
  opts.port = 8883;
  opts.device_id = "ut-device3";
  assert_int_equal(az_iot_test_connection_client_init(&conn, &opts), AZ_IOT_OK);
  memset(&fc, 0, sizeof(fc));
  channel.vtable = &k_fake_channel_vtable;
  channel.ctx = &fc;

  hook_log log = { 0 };
  az_iot_su_platform_hooks hooks = { 0 };
  mock_crypto crypto = make_mock_crypto(&log);
  hooks.install_fn = mock_install;
  hooks.apply_fn = mock_apply;
  hooks.user_ctx = &log;

  az_iot_su_custom_property customs[] = { { "location", "building42" } };
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";
  device_properties.custom_properties = customs;
  device_properties.custom_properties_count = 1;

  size_t need = az_iot_su_device_properties_buffer_size(&device_properties);
  assert_int_equal(need, 8 + 7 + 8 + 7 + 4 + 9 + 11);

  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  o.hooks = &hooks;
  o.device_properties = &device_properties;
  o.workspace = g_second_workspace;
  o.workspace_size = sizeof(g_second_workspace);

  /* Exactly `need` bytes must succeed; one byte short must be rejected. */
  az_iot_su_client su_ok;
  o.limits.device_properties_size = need;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su_ok, &channel, &crypto.base, &o), AZ_IOT_OK);
  az_iot_su_client_deinit(&su_ok);

  az_iot_su_client su_short;
  o.limits.device_properties_size = need - 1;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su_short, &channel, &crypto.base, &o),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  az_iot_test_connection_client_deinit(&conn);
}

static void rejected_properties_preserve_the_entire_cache(void** state)
{
  fixture* fx = (fixture*)*state;
  static const az_iot_su_custom_property six[]
      = { { "a", "1" }, { "b", "2" }, { "c", "3" }, { "d", "4" }, { "e", "5" }, { "f", "6" } };
  static const az_iot_su_custom_property malformed[]
      = { { NULL, "value" }, { "", "value" }, { "key", NULL } };
  static const az_iot_su_custom_property duplicates[] = { { "x", "1" }, { "x", "2" } };
  static const az_iot_su_custom_property manufacturer[] = { { "manufacturer", "other" } };
  static const az_iot_su_custom_property model[] = { { "model", "other" } };
  az_iot_su_device_properties cases[] = {
    { 0 },
    { .custom_properties_count = 1 },
    { .custom_properties = six, .custom_properties_count = 6 },
    { .manufacturer = "m", .model = "n", .custom_properties = six, .custom_properties_count = 4 },
    { .custom_properties = &malformed[0], .custom_properties_count = 1 },
    { .custom_properties = &malformed[1], .custom_properties_count = 1 },
    { .custom_properties = &malformed[2], .custom_properties_count = 1 },
    { .custom_properties = duplicates, .custom_properties_count = 2 },
    { .manufacturer = "m", .custom_properties = manufacturer, .custom_properties_count = 1 },
    { .model = "m", .custom_properties = model, .custom_properties_count = 1 },
    { .custom_properties = six, .custom_properties_count = SIZE_MAX },
  };
  const az_iot_result expected[] = {
    AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_NOT_ENOUGH_SPACE,
    AZ_IOT_ERR_NOT_ENOUGH_SPACE, AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_INVALID_ARG,
    AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_INVALID_ARG,
    AZ_IOT_ERR_INVALID_ARG,      AZ_IOT_ERR_NOT_ENOUGH_SPACE,
  };
  az_iot_su_client before;
  memcpy(&before, &fx->su, sizeof(before));
  uint8_t buffer_before[AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE];
  memcpy(buffer_before, fx->su._internal.device_properties_buffer, sizeof(buffer_before));
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    assert_int_equal(az_iot_su_client_update_device_properties(&fx->su, &cases[i]), expected[i]);
    assert_int_equal(az_iot_su_device_properties_buffer_size(&cases[i]), 0);
    assert_memory_equal(&fx->su, &before, sizeof(before));
    assert_memory_equal(
        fx->su._internal.device_properties_buffer, buffer_before, sizeof(buffer_before));
    assert_int_equal(fx->chan.set_properties_count, 0);
  }

  for (unsigned mask = 1; mask < 7; ++mask)
  {
    az_iot_su_device_properties device_properties = { .manufacturer = "m" };
    device_properties.installed_update_id.provider = (mask & 1) != 0 ? "p" : NULL;
    device_properties.installed_update_id.name = (mask & 2) != 0 ? "n" : NULL;
    device_properties.installed_update_id.version = (mask & 4) != 0 ? "v" : NULL;
    assert_int_equal(
        az_iot_su_client_update_device_properties(&fx->su, &device_properties),
        AZ_IOT_ERR_INVALID_ARG);
    assert_memory_equal(&fx->su, &before, sizeof(before));
    assert_memory_equal(
        fx->su._internal.device_properties_buffer, buffer_before, sizeof(buffer_before));
  }
  for (size_t i = 0; i < 3; ++i)
  {
    const char* parts[] = { "p", "n", "v" };
    parts[i] = "";
    az_iot_su_device_properties device_properties
        = { .manufacturer = "m", .installed_update_id = { parts[0], parts[1], parts[2] } };
    assert_int_equal(
        az_iot_su_client_update_device_properties(&fx->su, &device_properties),
        AZ_IOT_ERR_INVALID_ARG);
    assert_memory_equal(&fx->su, &before, sizeof(before));
    assert_memory_equal(
        fx->su._internal.device_properties_buffer, buffer_before, sizeof(buffer_before));
  }
}

static void a_channel_rejection_does_not_replace_the_engine_cache(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_client before;
  memcpy(&before, &fx->su, sizeof(before));
  uint8_t buffer_before[AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE];
  memcpy(buffer_before, fx->su._internal.device_properties_buffer, sizeof(buffer_before));
  fx->chan.set_properties_result = AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  az_iot_su_device_properties device_properties = { .manufacturer = "replacement" };
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(fx->chan.set_properties_count, 1);
  assert_memory_equal(&fx->su, &before, sizeof(before));
  assert_memory_equal(
      fx->su._internal.device_properties_buffer, buffer_before, sizeof(buffer_before));
}

static void property_copies_survive_mutation_and_aliasing(void** state)
{
  fixture* fx = (fixture*)*state;
  char manufacturer[] = "Fabrikam";
  char name[] = "board";
  char value[] = "revision-2";
  char version[] = "2.0";
  az_iot_su_custom_property custom[] = { { name, value } };
  az_iot_su_device_properties device_properties = {
    .manufacturer = manufacturer,
    .installed_update_id = { "provider", "name", version },
    .custom_properties = custom,
    .custom_properties_count = 1,
  };
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  memset(manufacturer, 'x', sizeof(manufacturer));
  memset(name, 'x', sizeof(name));
  memset(value, 'x', sizeof(value));
  memset(version, 'x', sizeof(version));
  memset(&device_properties, 0, sizeof(device_properties));
  memset(custom, 0, sizeof(custom));

  const az_iot_su_device_properties* cached = &fx->su._internal.device_properties;
  assert_string_equal(cached->manufacturer, "Fabrikam");
  assert_string_equal(cached->custom_properties[0].name, "board");
  assert_string_equal(cached->custom_properties[0].value, "revision-2");
  assert_string_equal(cached->installed_update_id.version, "2.0");
  assert_string_equal(fx->chan.properties.custom_properties[0].value, "revision-2");

  /* Properties pointing into the client's copy would be overwritten while copied: refused. */
  static az_iot_su_client before;
  memcpy(&before, &fx->su, sizeof(before));
  device_properties = *cached;
  device_properties.manufacturer = "A much longer manufacturer";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, cached), AZ_IOT_ERR_INVALID_ARG);
  assert_memory_equal(&fx->su, &before, sizeof(before));
  assert_string_equal(cached->manufacturer, "Fabrikam");
  assert_string_equal(cached->custom_properties[0].value, "revision-2");
}

/* Compatibility strings are bounded by az_iot_su_limits::device_properties_size, and the
 * installed update ID by AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE. An exact fit is accepted; one byte
 * more is refused with the client unchanged. The workspace needs no alignment. */
static void properties_fit_device_properties_size_exactly(void** state)
{
  fixture* fx = (fixture*)*state;
  /* Five properties at the service's 32-character name and 64-character value limits, the
   * last value one character short. */
  static char names[5][33];
  static char values[5][65];
  az_iot_su_custom_property custom[5];
  for (int i = 0; i < 5; ++i)
  {
    memset(names[i], 'a' + i, 32);
    memset(values[i], 'v', 64);
    custom[i] = (az_iot_su_custom_property){ names[i], values[i] };
  }
  values[4][63] = '\0';
  char version[AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE - 4 + 1]; /* with "p" and "n": the whole ID */
  memset(version, '0', sizeof(version));
  version[1] = '.';
  version[sizeof(version) - 2] = '\0';
  az_iot_su_device_properties device_properties = { .custom_properties = custom,
                                                    .custom_properties_count = 5,
                                                    .installed_update_id = { "p", "n", version } };
  const size_t need = 5u * 98u - 1u + AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE;
  assert_int_equal(az_iot_su_device_properties_buffer_size(&device_properties), need);

  az_iot_su_client_config_options opts = az_iot_su_client_config_options_default();
  opts.hooks = &fx->su._internal.hooks;
  opts.device_properties = &device_properties;
  opts.limits.max_update_size = 4096;
  opts.limits.device_properties_size = need;
  opts.workspace = g_second_workspace + 1;
  opts.workspace_size = sizeof(g_second_workspace) - 1;
  assert_true(az_iot_su_workspace_size(&opts.limits) <= opts.workspace_size);
  static az_iot_su_client client;
  fake_channel fc = { 0 };
  az_iot_su_channel channel = { &k_fake_channel_vtable, &fc };
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &opts),
      AZ_IOT_OK);
  assert_string_equal(client._internal.device_properties.custom_properties[4].value, values[4]);
  assert_string_equal(client._internal.device_properties.installed_update_id.version, version);
  assert_int_equal(
      az_iot_su_client_update_device_properties(&client, &device_properties), AZ_IOT_OK);
  assert_string_equal(client._internal.device_properties.custom_properties[4].value, values[4]);

  static az_iot_su_client before;
  memcpy(&before, &client, sizeof(before));
  su_error_log_capture cap
      = { "need 682 bytes; az_iot_su_limits::device_properties_size is 681", 0 };
  az_iot_log_sink sink
      = { .sink = su_error_log_sink, .user_ctx = &cap, .min_level = AZ_IOT_LOG_LEVEL_ERROR };
  az_iot_log_set_global_sink(&sink);
  values[4][63] = 'v';
  assert_int_equal(
      az_iot_su_client_update_device_properties(&client, &device_properties),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_memory_equal(&client, &before, sizeof(before));
  assert_int_equal(cap.count, 1);
  values[4][63] = '\0';
  version[sizeof(version) - 2] = '1';
  version[sizeof(version) - 1] = '\0';
  cap = (su_error_log_capture){
    "installed update ID needs 193 bytes; AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE is 192", 0
  };
  assert_int_equal(
      az_iot_su_client_update_device_properties(&client, &device_properties),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_memory_equal(&client, &before, sizeof(before));
  assert_int_equal(cap.count, 1);
  az_iot_log_set_global_sink(NULL);
  assert_int_equal(az_iot_su_device_properties_buffer_size(&device_properties), 0);
  az_iot_su_client_deinit(&client);
}

/* Device properties the service refuses fail locally, at initialization and on replacement,
 * leaving the client unchanged; installed update IDs at the service limits are accepted. */
static void properties_the_service_refuses_are_rejected_before_sending(void** state)
{
  fixture* fx = (fixture*)*state;
  char part_64[65];
  char part_65[66];
  memset(part_64, 'p', sizeof(part_64) - 1);
  part_64[sizeof(part_64) - 1] = '\0';
  memset(part_65, 'p', sizeof(part_65) - 1);
  part_65[sizeof(part_65) - 1] = '\0';
  az_iot_su_custom_property case_duplicate[] = { { "MANUFACTURER", "other" } };

  const az_iot_su_device_properties accepted[] = {
    { .manufacturer = "m", .installed_update_id = { part_64, part_64, "1.0" } },
    { .manufacturer = "m", .installed_update_id = { "Contoso.Inc-2", "Foo.bar-1", "0.1.2.3" } },
    { .manufacturer = "m",
      .installed_update_id = { "p", "n", "2147483647.000000000002147483647" } },
  };
  const az_iot_su_device_properties refused[] = {
    { .manufacturer = "m", .installed_update_id = { part_65, "n", "1.0" } },
    { .manufacturer = "m", .installed_update_id = { "p", part_65, "1.0" } },
    { .manufacturer = "m", .installed_update_id = { "Contoso_Inc", "n", "1.0" } },
    { .manufacturer = "m", .installed_update_id = { "p", "Foo bar", "1.0" } },
    { .manufacturer = "m", .installed_update_id = { "p", "n", "1" } },
    { .manufacturer = "m", .installed_update_id = { "p", "n", "1.2.3.4.5" } },
    { .manufacturer = "m", .installed_update_id = { "p", "n", "1..2" } },
    { .manufacturer = "m", .installed_update_id = { "p", "n", "1.2." } },
    { .manufacturer = "m", .installed_update_id = { "p", "n", "v1.0" } },
    { .manufacturer = "m", .installed_update_id = { "p", "n", "1.2147483648" } },
    { .manufacturer = "m", .installed_update_id = { "p", "n", "99999999999.0" } },
    { .manufacturer = "Contoso",
      .custom_properties = case_duplicate,
      .custom_properties_count = 1 },
  };

  for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); ++i)
  {
    assert_int_equal(az_iot_su_client_update_device_properties(&fx->su, &accepted[i]), AZ_IOT_OK);
  }

  static az_iot_su_client before;
  memcpy(&before, &fx->su, sizeof(before));
  az_iot_su_client_config_options opts = az_iot_su_client_config_options_default();
  opts.hooks = &fx->su._internal.hooks;
  opts.workspace = g_second_workspace;
  opts.workspace_size = sizeof(g_second_workspace);
  for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i)
  {
    assert_int_equal(
        az_iot_su_client_update_device_properties(&fx->su, &refused[i]), AZ_IOT_ERR_INVALID_ARG);
    assert_memory_equal(&fx->su, &before, sizeof(before));
    assert_int_equal(az_iot_su_device_properties_buffer_size(&refused[i]), 0);

    opts.device_properties = &refused[i];
    static az_iot_su_client client;
    fake_channel fc = { 0 };
    az_iot_su_channel channel = { &k_fake_channel_vtable, &fc };
    assert_int_equal(
        az_iot_su_client__initialize_with_channel(
            &client, &channel, fx->su._internal.crypto, &opts),
        AZ_IOT_ERR_INVALID_ARG);
  }
}

static void properties_validate_initialization_before_opening_the_channel(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_device_properties device_properties = { 0 };
  az_iot_su_client_config_options opts = az_iot_su_client_config_options_default();
  opts.hooks = &fx->su._internal.hooks;
  opts.device_properties = &device_properties;
  /* Unaligned: the workspace needs no alignment. */
  opts.workspace = g_second_workspace + 1;
  opts.workspace_size = sizeof(g_second_workspace) - 1;
  az_iot_su_client client;
  fake_channel fc = { 0 };
  az_iot_su_channel channel = { &k_fake_channel_vtable, &fc };
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &opts),
      AZ_IOT_ERR_INVALID_ARG);
  assert_false(fc.opened);
  assert_int_equal(az_iot_su_client_init(&client, &fx->conn, &opts), AZ_IOT_ERR_INVALID_ARG);
  assert_false(fx->conn.dps_session_wanted);
  assert_int_equal(fx->conn.dps_hold_count, 0);

  device_properties.manufacturer = "m";
  assert_int_equal(az_iot_su_client_init(&client, &fx->conn, &opts), AZ_IOT_OK);
  assert_string_equal(client._internal.device_properties.manufacturer, "m");
  az_iot_su_client_deinit(&client);
  assert_false(fx->conn.dps_session_wanted);
  assert_int_equal(
      az_iot_su_client_update_device_properties(&client, &device_properties),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

static void property_updates_work_without_a_channel_setter(void** state)
{
  fixture* fx = (fixture*)*state;
  static const az_iot_su_channel_vtable vtable = {
    .open = fake_channel_open,
    .close = fake_channel_close,
    .request_update = fake_channel_request_update,
    .report = fake_channel_report,
    .do_work = fake_channel_do_work,
    .cancel_update = fake_channel_cancel_update,
  };
  fx->su._internal.channel.vtable = &vtable;
  az_iot_su_custom_property custom = { "board", "" };
  az_iot_su_device_properties properties
      = { .manufacturer = "m", .custom_properties = &custom, .custom_properties_count = 1 };
  assert_int_equal(az_iot_su_client_update_device_properties(&fx->su, &properties), AZ_IOT_OK);
  assert_string_equal(fx->su._internal.device_properties.manufacturer, "m");
  assert_string_equal(fx->su._internal.device_properties.custom_properties[0].name, "board");
  assert_string_equal(fx->su._internal.device_properties.custom_properties[0].value, "");
  assert_int_equal(fx->chan.set_properties_count, 0);
  assert_int_equal(fx->chan.report_count, 0);
  assert_int_equal(fx->chan.request_update_count, 0);

  properties = (az_iot_su_device_properties){ 0 };
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &properties), AZ_IOT_ERR_INVALID_ARG);
  assert_string_equal(fx->su._internal.device_properties.custom_properties[0].name, "board");
  fx->su._internal.channel.vtable = &k_fake_channel_vtable;
}

static void duplicate_redelivery_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  /* Run the deployment to completion. */
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->duplicate_count, 0);

  /* Redeliver the identical deployment (same id, no retryTimestamp), as a
   * reconnect twin GET would. It MUST be ignored: state stays Idle and no
   * platform hooks are invoked a second time. */
  fx->log.op_count = 0;
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_int_equal(fx->duplicate_count, 1);
  assert_int_equal(fx->last_duplicate_state, AZ_IOT_SU_STATE_IDLE);
  inject_patch(fx, signed_patch());
  assert_int_equal(fx->duplicate_count, 2);
  assert_int_equal(fx->refused_count, 0);
  assert_int_equal(fx->deferred_count, 0);

  for (int i = 0; i < 5; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
}

static void replacement_with_new_id_restarts(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  /* Drain the startup device-properties report so the next do_work advances
   * the state machine rather than the report. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);

  /* Start deployment A and let it advance past ManifestReceived. */
  inject_patch(fx, build_patch("aaaaaaaa-0000-0000-0000-000000000001"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_VERIFYING_MANIFEST);

  /* A different deployment id arrives mid-flight: a replacement restarts from
   * ManifestReceived (state moves backwards, proving it was not ignored). */
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

static void workflow_id_survives_resume(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* The install requires a reboot, so the workflow snapshots itself. */
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  /* Simulate the reboot: forget the in-RAM workflow, resume from the blob. */
  fx->log.op_count = 0;
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);

  /* The service re-offers the same workflow while the resumed one finishes. The
   * id round-tripped through the snapshot, so it is ignored as a duplicate. */
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);

  /* And the resumed workflow still completes normally. */
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

/* workflowId is the sole identity: the same id with different manifest bytes
 * is a redelivery, not a new deployment, so no second install or report. */
static void same_id_changed_manifest_is_a_duplicate(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, build_patch_ex("51552a54-765e-419f-892a-c822549b6f38", "1.1"));
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  int reports = fx->chan.report_count;

  fx->log.op_count = 0;
  inject_patch(fx, build_patch_ex("51552a54-765e-419f-892a-c822549b6f38", "1.2"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  pump(fx, 5);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_int_equal(fx->chan.report_count, reports);
}

static void microsoft_root_keys_are_embedded(void** state)
{
  (void)state;
  size_t count = 0;
  const az_iot_su_root_key* keys = az_iot_su_microsoft_root_keys(&count);
  assert_non_null(keys);
  static const char* const kids[] = { "ADU.200702.R", "ADU.200703.R", "ADU.241112.R" };
  assert_int_equal(count, sizeof(kids) / sizeof(kids[0]));
  assert_true(count <= AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS);
  for (size_t i = 0; i < count; i++)
  {
    assert_string_equal(keys[i].kid, kids[i]);
    assert_non_null(keys[i].modulus);
    /* 3072-bit modulus with a leading zero byte. */
    assert_int_equal(keys[i].modulus_len, 385);
    assert_non_null(keys[i].exponent);
    assert_true(keys[i].exponent_len > 0);
    assert_false(keys[i].disabled);
  }
}

/* ------------------------------------------------------------------------- */
/* workflow: multi-step, download failure                                    */
/* ------------------------------------------------------------------------- */

/* Two-step variant of k_patch_fmt. Both steps use the same file so the fixture's
 * single hash still verifies; what is under test is the ordering, not the file
 * set. */
static const char k_patch_two_steps_fmt[]
    = "{\"workflowId\":\"%s\","
      "\"updateManifest\":\"{\\\"manifestVersion\\\":\\\"5\\\",\\\"updateId\\\":{\\\"provider\\\":"
      "\\\"Contoso\\\",\\\"name\\\":\\\"Foobar\\\",\\\"version\\\":\\\"%s\\\"},"
      "\\\"compatibility\\\":[{\\\"deviceManufacturer\\\":\\\"Contoso\\\",\\\"deviceModel\\\":"
      "\\\"Foobar\\\"}],\\\"instructions\\\":{\\\"steps\\\":[{\\\"handler\\\":\\\"microsoft/"
      "swupdate:1\\\",\\\"files\\\":[\\\"f2f4a804ca17afbae\\\"],\\\"handlerProperties\\\":{"
      "\\\"installedCriteria\\\":\\\"1.0\\\"}},{\\\"handler\\\":\\\"microsoft/"
      "swupdate:1\\\",\\\"files\\\":[\\\"f2f4a804ca17afbae\\\"],\\\"handlerProperties\\\":{"
      "\\\"installedCriteria\\\":\\\"1.1\\\"}}]},\\\"files\\\":{\\\"f2f4a804ca17afbae\\\":{"
      "\\\"fileName\\\":\\\"iot-middleware-sample-adu-v1.1\\\",\\\"sizeInBytes\\\":844976,"
      "\\\"hashes\\\":{\\\"sha256\\\":\\\"xsoCnYAMkZZ7m9RL9Vyg9jKfFehCNxyuPFaJVM/"
      "WBi0=\\\"}}},\\\"createdDateTime\\\":\\\"2022-07-07T03:02:48.8449038Z\\\"}\","
      "\"updateManifestSignature\":\"%s\","
      "\"fileUrls\":{\"f2f4a804ca17afbae\":\"http://example.com/payload.bin\"}}";

/** @brief A two-step update offered as workflow @p workflow_id. */
static const char* two_step_patch_for_workflow(const char* workflow_id)
{
  static char patch[4096];
  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));
  int n = snprintf(patch, sizeof(patch), k_patch_two_steps_fmt, workflow_id, "1.1", jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  return patch;
}

static const char* two_step_patch(void)
{
  return two_step_patch_for_workflow("multi-step-deployment");
}

/* Two steps, each with its own file. The `files` map lists "fa00000000000001"
 * first while step 0 references the SECOND entry, so resolving a step-local
 * slot positionally against manifest.files[] picks the wrong file. Both
 * entries share one hash because the SHA-256 mock returns a single digest. */
static const char k_patch_distinct_files_fmt[]
    = "{\"workflowId\":\"%s\","
      "\"updateManifest\":\"{\\\"manifestVersion\\\":\\\"5\\\",\\\"updateId\\\":{\\\"provider\\\":"
      "\\\"Contoso\\\",\\\"name\\\":\\\"Foobar\\\",\\\"version\\\":\\\"%s\\\"},"
      "\\\"compatibility\\\":[{\\\"deviceManufacturer\\\":\\\"Contoso\\\",\\\"deviceModel\\\":"
      "\\\"Foobar\\\"}],\\\"instructions\\\":{\\\"steps\\\":[{\\\"handler\\\":\\\"microsoft/"
      "swupdate:1\\\",\\\"files\\\":[\\\"fb00000000000002\\\"],\\\"handlerProperties\\\":{"
      "\\\"installedCriteria\\\":\\\"1.0\\\"}},{\\\"handler\\\":\\\"microsoft/"
      "swupdate:1\\\",\\\"files\\\":[\\\"fa00000000000001\\\"],\\\"handlerProperties\\\":{"
      "\\\"installedCriteria\\\":\\\"1.1\\\"}}]},\\\"files\\\":{\\\"fa00000000000001\\\":{"
      "\\\"fileName\\\":\\\"payload-a.bin\\\",\\\"sizeInBytes\\\":844976,"
      "\\\"hashes\\\":{\\\"sha256\\\":\\\"" SU_TEST_FILE_HASH_B64 "\\\"}},"
      "\\\"fb00000000000002\\\":{"
      "\\\"fileName\\\":\\\"payload-b.bin\\\",\\\"sizeInBytes\\\":844976,"
      "\\\"hashes\\\":{\\\"sha256\\\":\\\"" SU_TEST_FILE_HASH_B64 "\\\"}}},"
      "\\\"createdDateTime\\\":\\\"2022-07-07T03:02:48.8449038Z\\\"}\","
      "\"updateManifestSignature\":\"%s\","
      "\"fileUrls\":{\"fa00000000000001\":\"http://example.com/payload-a.bin\","
      "\"fb00000000000002\":\"http://example.com/payload-b.bin\"}}";

static const char* distinct_files_patch(void)
{
  static char patch[4096];
  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));
  int n = snprintf(
      patch, sizeof(patch), k_patch_distinct_files_fmt, "distinct-files-deployment", "1.1", jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  return patch;
}

/* A one-step update whose file has @p related_count related files (`d0`, `d1`, ...) and a
 * downloadHandler, with a URL for the file and each related file. Returns a static buffer,
 * valid until the next call. */
static const char* delta_patch(const char* workflow_id, int related_count)
{
  static char related[4096];
  static char urls[2048];
  size_t r_used = 0;
  size_t u_used = 0;
  for (int i = 0; i < related_count; ++i)
  {
    int w = snprintf(
        related + r_used,
        sizeof(related) - r_used,
        "%s\\\"d%d\\\":{\\\"fileName\\\":\\\"d%d.delta\\\",\\\"sizeInBytes\\\":1,"
        "\\\"hashes\\\":{\\\"sha256\\\":\\\"" SU_TEST_FILE_HASH_B64 "\\\"},"
        "\\\"properties\\\":{\\\"microsoft.sourceFileHash\\\":\\\"S%d\\\"}}",
        i ? "," : "",
        i,
        i,
        i);
    assert_true(w > 0 && (size_t)w < sizeof(related) - r_used);
    r_used += (size_t)w;
    w = snprintf(
        urls + u_used, sizeof(urls) - u_used, ",\"d%d\":\"http://example.com/d%d.delta\"", i, i);
    assert_true(w > 0 && (size_t)w < sizeof(urls) - u_used);
    u_used += (size_t)w;
  }
  related[r_used] = '\0';
  urls[u_used] = '\0';

  static char patch[SU_TEST_PATCH_SIZE];
  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));
  int n = snprintf(
      patch,
      sizeof(patch),
      "{\"workflowId\":\"%s\","
      "\"updateManifest\":\"{\\\"manifestVersion\\\":\\\"5\\\",\\\"updateId\\\":{\\\"provider\\\":"
      "\\\"Contoso\\\",\\\"name\\\":\\\"Foobar\\\",\\\"version\\\":\\\"1.1\\\"},"
      "\\\"instructions\\\":{\\\"steps\\\":[{\\\"handler\\\":\\\"microsoft/swupdate:1\\\","
      "\\\"files\\\":[\\\"full\\\"],\\\"handlerProperties\\\":{\\\"installedCriteria\\\":"
      "\\\"1.0\\\"}}]},\\\"files\\\":{\\\"full\\\":{\\\"fileName\\\":\\\"full.bin\\\","
      "\\\"sizeInBytes\\\":844976,\\\"hashes\\\":{\\\"sha256\\\":\\\"" SU_TEST_FILE_HASH_B64
      "\\\"},"
      "\\\"downloadHandler\\\":{\\\"id\\\":\\\"microsoft/delta:1\\\"},"
      "\\\"relatedFiles\\\":{%s}}},"
      "\\\"createdDateTime\\\":\\\"2022-07-07T03:02:48.8449038Z\\\"}\","
      "\"updateManifestSignature\":\"%s\","
      "\"fileUrls\":{\"full\":\"http://example.com/full.bin\"%s}}",
      workflow_id,
      related,
      jws,
      urls);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  return patch;
}

/* ------------------------------------------------------------------------- */
/* Download handlers                                                         */
/* ------------------------------------------------------------------------- */

#define SU_TEST_DELTA_HANDLER_ID "microsoft/delta:1"

static int32_t test_choose_related_file(
    const az_iot_su_client_update_manifest* manifest,
    const az_iot_su_client_update_manifest_file* file,
    uint32_t* out_related_file_index,
    void* user_ctx)
{
  delta_handler_log* d = (delta_handler_log*)user_ctx;
  assert_non_null(manifest);
  assert_true(file->related_files_count > 0);
  log_op(d->log, OP_CHOOSE_RELATED_FILE, 0);
  d->choose_calls++;
  if (d->choose_in_progress > 0)
  {
    d->choose_in_progress--;
    return AZ_IOT_SU_RESULT_IN_PROGRESS;
  }
  *out_related_file_index = d->chosen_index;
  return d->choose_result;
}

static int32_t test_build_file_from_related(
    const az_iot_su_client_update_manifest_file* file,
    const az_iot_su_client_update_manifest_file* related_file,
    uint32_t file_index,
    void* user_ctx)
{
  delta_handler_log* d = (delta_handler_log*)user_ctx;
  log_op(d->log, OP_BUILD_FILE_FROM_RELATED, file_index);
  d->build_calls++;
  span_to_cstr(file->id, d->built_file_id, sizeof(d->built_file_id));
  span_to_cstr(related_file->id, d->built_from_id, sizeof(d->built_from_id));
  d->built_file_index = file_index;
  if (d->build_in_progress > 0)
  {
    d->build_in_progress--;
    return AZ_IOT_SU_RESULT_IN_PROGRESS;
  }
  return az_span_is_content_equal(file->id, az_span_create_from_str(d->build_fail_id))
      ? AZ_IOT_SU_RESULT_FAILURE
      : AZ_IOT_SU_RESULT_SUCCESS;
}

static void test_workflow_ended(
    const az_iot_su_client_update_manifest* manifest,
    az_iot_su_outcome outcome,
    void* user_ctx)
{
  delta_handler_log* d = (delta_handler_log*)user_ctx;
  assert_true(manifest->files_count > 0);
  log_op(d->log, OP_WORKFLOW_ENDED, 0);
  if (d->ended_calls < 2)
  {
    d->ended_outcomes[d->ended_calls] = outcome;
    span_to_cstr(
        manifest->files[manifest->files_count - 1].id,
        d->ended_last_file_id[d->ended_calls],
        sizeof(d->ended_last_file_id[0]));
  }
  d->ended_calls++;
}

/** @brief Re-initialize fx->su with one test download handler of id @p id. */
static void use_test_download_handler(fixture* fx, const char* id)
{
  memset(&fx->delta, 0, sizeof(fx->delta));
  fx->delta.log = &fx->log;
  fx->delta.choose_result = AZ_IOT_SU_RESULT_SUCCESS;
  fx->download_handler = (az_iot_su_download_handler){
    id, test_choose_related_file, test_build_file_from_related, test_workflow_ended, &fx->delta,
  };
  fx->download_handlers = &fx->download_handler;
  fx->download_handler_count = 1;
  reboot_client(fx);
}

/** @brief Assert that workflow_ended_fn was called once, with @p outcome. */
static void assert_workflow_ended_once(const fixture* fx, az_iot_su_outcome outcome)
{
  assert_int_equal(fx->delta.ended_calls, 1);
  assert_int_equal(fx->delta.ended_outcomes[0], outcome);
}

#define SU_TEST_APPEND(buffer, used, ...)                                             \
  do                                                                                  \
  {                                                                                   \
    int written_ = snprintf((buffer) + (used), sizeof(buffer) - (used), __VA_ARGS__); \
    assert_true(written_ >= 0 && (size_t)written_ < sizeof(buffer) - (used));         \
    (used) += (size_t)written_;                                                       \
  } while (0)

/* A quote, in the manifest formats below. */
#define Q "\""

static const char* signed_patch_for_manifest(
    const char* workflow_id,
    const char* manifest,
    const char* file_urls);

/* The manifest of an update of @p step_count steps of @p files_per_step files. File "s<S>f<F>"
 * names download handler @p handler_id (none when NULL) and has @p related_count related files
 * "s<S>f<F>r<R>". Its quotes are not escaped; @p handler_id is copied as is. @p out_file_urls
 * gets the fileUrls members: "http://example.com/<id>" for every file. Returns static buffers,
 * valid until the next call. */
static const char* delta_steps_manifest(
    int step_count,
    int files_per_step,
    const char* handler_id,
    int related_count,
    const char** out_file_urls)
{
  static char steps[1024];
  static char files[16384];
  static char urls[4096];
  size_t s_used = 0;
  size_t f_used = 0;
  size_t u_used = 0;
  for (int s = 0; s < step_count; ++s)
  {
    SU_TEST_APPEND(
        steps,
        s_used,
        "%s{" Q "handler" Q ":" Q "microsoft/swupdate:1" Q "," Q "files" Q ":[",
        s ? "," : "");
    for (int f = 0; f < files_per_step; ++f)
    {
      SU_TEST_APPEND(steps, s_used, "%s" Q "s%df%d" Q, f ? "," : "", s, f);
      SU_TEST_APPEND(
          files,
          f_used,
          "%s" Q "s%df%d" Q ":{" Q "fileName" Q ":" Q "s%df%d.bin" Q "," Q "sizeInBytes" Q
          ":844976," Q "hashes" Q ":{" Q "sha256" Q ":" Q SU_TEST_FILE_HASH_B64 Q "}",
          (s || f) ? "," : "",
          s,
          f,
          s,
          f);
      SU_TEST_APPEND(urls, u_used, ",\"s%df%d\":\"http://example.com/s%df%d\"", s, f, s, f);
      if (handler_id != NULL)
      {
        SU_TEST_APPEND(
            files, f_used, "," Q "downloadHandler" Q ":{" Q "id" Q ":" Q "%s" Q "}", handler_id);
      }
      if (related_count > 0)
      {
        SU_TEST_APPEND(files, f_used, "," Q "relatedFiles" Q ":{");
        for (int r = 0; r < related_count; ++r)
        {
          SU_TEST_APPEND(
              files,
              f_used,
              "%s" Q "s%df%dr%d" Q ":{" Q "fileName" Q ":" Q "s%df%dr%d.delta" Q "," Q
              "sizeInBytes" Q ":1," Q "hashes" Q ":{" Q "sha256" Q ":" Q SU_TEST_FILE_HASH_B64 Q
              "}}",
              r ? "," : "",
              s,
              f,
              r,
              s,
              f,
              r);
          SU_TEST_APPEND(
              urls, u_used, ",\"s%df%dr%d\":\"http://example.com/s%df%dr%d\"", s, f, r, s, f, r);
        }
        SU_TEST_APPEND(files, f_used, "}");
      }
      SU_TEST_APPEND(files, f_used, "}");
    }
    SU_TEST_APPEND(
        steps,
        s_used,
        "]," Q "handlerProperties" Q ":{" Q "installedCriteria" Q ":" Q "1.%d" Q "}}",
        s);
  }

  static char manifest[sizeof(steps) + sizeof(files) + 256];
  size_t used = 0;
  SU_TEST_APPEND(
      manifest,
      used,
      "{" Q "manifestVersion" Q ":" Q "5" Q "," Q "updateId" Q ":{" Q "provider" Q ":" Q "Contoso" Q
      "," Q "name" Q ":" Q "Foobar" Q "," Q "version" Q ":" Q "1.1" Q "}," Q "instructions" Q ":{" Q
      "steps" Q ":[%s]}," Q "files" Q ":{%s}," Q "createdDateTime" Q ":" Q
      "2022-07-07T03:02:48.8449038Z" Q "}",
      steps,
      files);
  *out_file_urls = urls + 1;
  return manifest;
}

/* A signed payload of delta_steps_manifest() and its URLs. Returns a static buffer, valid until
 * the next call. */
static const char* delta_steps_patch(
    const char* workflow_id,
    int step_count,
    int files_per_step,
    const char* handler_id,
    int related_count)
{
  const char* file_urls = NULL;
  const char* manifest
      = delta_steps_manifest(step_count, files_per_step, handler_id, related_count, &file_urls);
  return signed_patch_for_manifest(workflow_id, manifest, file_urls);
}

#undef Q

/** @brief The file ids download_fn got, in order, joined by spaces. */
static void downloaded_file_ids(const fixture* fx, char* out, size_t out_size)
{
  size_t used = 0;
  out[0] = '\0';
  for (int i = 0; i < fx->log.download_calls && i < MAX_OPS; ++i)
  {
    int written
        = snprintf(out + used, out_size - used, "%s%s", i ? " " : "", fx->log.download_file_ids[i]);
    assert_true(written >= 0 && (size_t)written < out_size - used);
    used += (size_t)written;
  }
}

static void assert_downloads(const fixture* fx, const char* expected)
{
  char ids[512];
  downloaded_file_ids(fx, ids, sizeof(ids));
  assert_string_equal(ids, expected);
}

/** @brief The workflow is reported SUCCEEDED; step @p step carries @p sub_code
 * (0: none), as does the overall result. */
static void assert_succeeded_with_delta_code(
    const fixture* fx,
    int32_t step,
    uint32_t sub_code,
    const char* details)
{
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.result_code, AZ_IOT_SU_AGENT_RESULT_CODE_SUCCESS);
  assert_int_equal(fx->chan.last_report.failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_true(step < fx->chan.last_report.step_results_count);
  const az_iot_su_step_result* result = &fx->chan.last_report.step_results[step];
  assert_int_equal(result->outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(result->failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_int_equal(result->result_code, AZ_IOT_SU_AGENT_RESULT_CODE_SUCCESS);
  int32_t extended
      = sub_code == 0 ? 0 : AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_DELTA, sub_code);
  assert_int_equal(result->extended_result_code, extended);
  char text[64];
  span_to_cstr(result->result_details, text, sizeof(text));
  assert_string_equal(text, details);
  char overall[16];
  (void)snprintf(overall, sizeof(overall), "%x", (unsigned)extended);
  assert_string_equal(fx->chan.last_extended, overall);
}

/* A file naming a registered handler is built from the related file the handler chose: only
 * that related file is downloaded and verified, then the built file is verified. The step
 * reports success with no extended code, and the handler hears of it. */
static void a_download_handler_builds_a_file_from_a_related_file(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->delta.chosen_index = 1;

  inject_patch(fx, delta_steps_patch("delta-built", 1, 1, SU_TEST_DELTA_HANDLER_ID, 2));
  pump(fx, 40);

  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_downloads(fx, "s0f0r1");
  assert_string_equal(fx->log.download_urls[0], "http://example.com/s0f0r1");
  assert_int_equal(fx->delta.choose_calls, 1);
  assert_int_equal(fx->delta.build_calls, 1);
  assert_string_equal(fx->delta.built_file_id, "s0f0");
  assert_string_equal(fx->delta.built_from_id, "s0f0r1");
  assert_int_equal(fx->delta.built_file_index, 0);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  static const op_kind expect[] = {
    OP_IS_INSTALLED, OP_CHOOSE_RELATED_FILE,
    OP_DOWNLOAD,     OP_BUILD_FILE_FROM_RELATED,
    OP_BACKUP,       OP_INSTALL,
    OP_APPLY,        OP_WORKFLOW_ENDED,
  };
  assert_true(ops_contain_sequence(&fx->log, expect, sizeof(expect) / sizeof(expect[0])));
  assert_int_equal(fx->failed_count, 0);
}

/* A manifest may escape the handler id ("microsoft\/delta:1"): it still selects the registered
 * handler, which hears of the success once. */
static void an_escaped_download_handler_id_selects_its_handler(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);

  inject_patch(fx, delta_steps_patch("delta-escaped-handler", 1, 1, "microsoft\\\\/delta:1", 1));
  pump(fx, 40);

  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_downloads(fx, "s0f0r0");
  assert_int_equal(fx->delta.build_calls, 1);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* A related file id escaped in the manifest ("s0f0r\u0031") finds its decoded fileUrls id. */
static void an_escaped_related_file_id_finds_its_url(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  fx->delta.chosen_index = 1;

  static const char plain[] = "\\\"s0f0r1\\\":{";
  static char doc[SU_TEST_PATCH_SIZE];
  const char* base = delta_steps_patch("delta-escaped-related", 1, 1, SU_TEST_DELTA_HANDLER_ID, 2);
  const char* at = strstr(base, plain);
  assert_non_null(at);
  int n = snprintf(
      doc,
      sizeof(doc),
      "%.*s\\\"s0f0r\\\\u0031\\\":{%s",
      (int)(at - base),
      base,
      at + sizeof(plain) - 1);
  assert_true(n > 0 && (size_t)n < sizeof(doc));

  inject_patch(fx, doc);
  pump(fx, 40);

  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_string_equal(fx->log.download_urls[0], "http://example.com/s0f0r1");
  assert_string_equal(fx->delta.built_from_id, "s0f0r\\u0031");
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/** @brief How a delta fallback case is provoked. */
typedef enum
{
  DELTA_FAULT_HANDLER_ID,
  DELTA_FAULT_NO_RELATED_FILE,
  DELTA_FAULT_CHOOSE_FAILS,
  DELTA_FAULT_CHOSEN_OUT_OF_RANGE,
  DELTA_FAULT_RELATED_DOWNLOAD,
  DELTA_FAULT_RELATED_HASH,
  DELTA_FAULT_BUILD,
  DELTA_FAULT_BUILT_HASH,
} delta_fault;

/* A delta step that fails is logged and the file is downloaded in full; the workflow
 * succeeds with the fallback's AZ_IOT_SU_FACILITY_DELTA code and details. */
static void run_delta_fallback_case(
    void** state,
    delta_fault fault,
    uint32_t sub_code,
    const char* details,
    const char* downloads)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(
      fx, fault == DELTA_FAULT_HANDLER_ID ? "contoso/delta:1" : SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  switch (fault)
  {
    case DELTA_FAULT_CHOOSE_FAILS:
      fx->delta.choose_result = AZ_IOT_SU_RESULT_FAILURE;
      break;
    case DELTA_FAULT_CHOSEN_OUT_OF_RANGE:
      fx->delta.chosen_index = 1;
      break;
    case DELTA_FAULT_RELATED_DOWNLOAD:
      (void)snprintf(fx->log.download_fail_id, sizeof(fx->log.download_fail_id), "s0f0r0");
      break;
    case DELTA_FAULT_RELATED_HASH:
      (void)snprintf(fx->log.corrupt_file_id, sizeof(fx->log.corrupt_file_id), "s0f0r0");
      fx->log.corrupt_reads = 1;
      break;
    case DELTA_FAULT_BUILD:
      (void)snprintf(fx->delta.build_fail_id, sizeof(fx->delta.build_fail_id), "s0f0");
      break;
    case DELTA_FAULT_BUILT_HASH:
      (void)snprintf(fx->log.corrupt_file_id, sizeof(fx->log.corrupt_file_id), "s0f0");
      fx->log.corrupt_reads = 1;
      break;
    case DELTA_FAULT_HANDLER_ID:
    case DELTA_FAULT_NO_RELATED_FILE:
      break;
  }

  int related_count = fault == DELTA_FAULT_NO_RELATED_FILE ? 0 : 1;
  inject_patch(
      fx, delta_steps_patch("delta-fallback", 1, 1, SU_TEST_DELTA_HANDLER_ID, related_count));
  pump(fx, 40);

  assert_succeeded_with_delta_code(fx, 0, sub_code, details);
  assert_downloads(fx, downloads);
  bool chooses = fault != DELTA_FAULT_HANDLER_ID && fault != DELTA_FAULT_NO_RELATED_FILE;
  assert_int_equal(fx->delta.choose_calls, chooses ? 1 : 0);
  assert_int_equal(
      fx->delta.build_calls,
      (fault == DELTA_FAULT_BUILD || fault == DELTA_FAULT_BUILT_HASH) ? 1 : 0);
  assert_int_equal(fx->log.corrupt_reads, 0);
  /* The handler hears of the end of an update naming it, built or not. */
  if (fault == DELTA_FAULT_HANDLER_ID)
  {
    assert_int_equal(fx->delta.ended_calls, 0);
  }
  else
  {
    assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  }
  assert_int_equal(fx->failed_count, 0);
}

static void a_file_naming_no_registered_handler_is_downloaded_in_full(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_HANDLER_ID,
      AZ_IOT_SU_DELTA_ERROR_NO_HANDLER,
      "full download: no download handler",
      "s0f0");
}

static void a_file_with_no_related_file_is_downloaded_in_full(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_NO_RELATED_FILE,
      AZ_IOT_SU_DELTA_ERROR_NO_SOURCE,
      "full download: no source",
      "s0f0");
}

static void a_file_whose_handler_chooses_no_source_is_downloaded_in_full(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_CHOOSE_FAILS,
      AZ_IOT_SU_DELTA_ERROR_NO_SOURCE,
      "full download: no source",
      "s0f0");
}

static void a_file_whose_handler_chooses_out_of_range_is_downloaded_in_full(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_CHOSEN_OUT_OF_RANGE,
      AZ_IOT_SU_DELTA_ERROR_NO_SOURCE,
      "full download: no source",
      "s0f0");
}

static void a_failed_related_file_download_falls_back_to_a_full_download(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_RELATED_DOWNLOAD,
      AZ_IOT_SU_DELTA_ERROR_RELATED_DOWNLOAD,
      "full download: related file download failed",
      "s0f0r0 s0f0");
}

static void a_related_file_hash_mismatch_falls_back_to_a_full_download(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_RELATED_HASH,
      AZ_IOT_SU_DELTA_ERROR_RELATED_HASH,
      "full download: related file hash mismatch",
      "s0f0r0 s0f0");
}

static void a_failed_build_falls_back_to_a_full_download(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_BUILD,
      AZ_IOT_SU_DELTA_ERROR_BUILD,
      "full download: build from related file failed",
      "s0f0r0 s0f0");
}

static void a_built_file_hash_mismatch_falls_back_to_a_full_download(void** state)
{
  run_delta_fallback_case(
      state,
      DELTA_FAULT_BUILT_HASH,
      AZ_IOT_SU_DELTA_ERROR_BUILT_HASH,
      "full download: built file hash mismatch",
      "s0f0r0 s0f0");
}

/* A full download that fails after a fallback fails the workflow as any download does, and
 * the handler hears of it as FAILED. */
static void a_failed_full_download_after_a_fallback_fails_the_workflow(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;

  inject_patch(fx, delta_steps_patch("delta-failed", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 40);

  int32_t extended
      = AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_DOWNLOAD, (uint32_t)AZ_IOT_SU_RESULT_FAILURE);
  assert_downloads(fx, "s0f0r0 s0f0");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.step_results[0].outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, extended);
  assert_int_equal(fx->last_failed_extended, extended);
  assert_int_equal(fx->delta.build_calls, 0);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal((int)count_ops(&fx->log, OP_INSTALL), 0);
}

/* Each handler hook and download_fn may return IN_PROGRESS: do_work() returns and calls it
 * again, without repeating an earlier phase. */
static void download_handler_phases_may_be_in_progress(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  fx->delta.choose_in_progress = 2;
  fx->log.download_in_progress = 2;
  fx->delta.build_in_progress = 2;

  inject_patch(fx, delta_steps_patch("delta-in-progress", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 20);
  for (int i = 0; i < 2; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    assert_int_equal(fx->delta.choose_calls, i + 1);
    assert_int_equal(fx->log.download_calls, 0);
  }
  for (int i = 0; i < 2; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    assert_int_equal(fx->delta.choose_calls, 3);
    assert_int_equal(fx->log.download_calls, i + 1);
    assert_int_equal(fx->delta.build_calls, 0);
  }
  for (int i = 0; i < 2; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    assert_int_equal(fx->log.download_calls, 3);
    assert_int_equal(fx->delta.build_calls, i + 1);
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  }
  pump(fx, 40);

  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_int_equal(fx->delta.choose_calls, 3);
  assert_int_equal(fx->log.download_calls, 3);
  assert_int_equal(fx->delta.build_calls, 3);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* A full download after a fallback may be in progress too; the handler is not asked again. */
static void a_full_download_after_a_fallback_may_be_in_progress(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  fx->delta.choose_result = AZ_IOT_SU_RESULT_FAILURE;
  fx->log.download_in_progress = 3;

  inject_patch(fx, delta_steps_patch("delta-full-in-progress", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 40);

  assert_succeeded_with_delta_code(
      fx, 0, AZ_IOT_SU_DELTA_ERROR_NO_SOURCE, "full download: no source");
  assert_int_equal(fx->delta.choose_calls, 1);
  assert_downloads(fx, "s0f0 s0f0 s0f0 s0f0");
}

/* After a fallback the full download starts on the next do_work(): download_fn is called at
 * most once per call. */
static void a_full_download_after_a_fallback_starts_on_the_next_do_work(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  (void)snprintf(fx->log.download_fail_id, sizeof(fx->log.download_fail_id), "s0f0r0");

  inject_patch(fx, delta_steps_patch("delta-next-call", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 20);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_downloads(fx, "s0f0r0");
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_downloads(fx, "s0f0r0 s0f0");
  pump(fx, 40);

  assert_succeeded_with_delta_code(
      fx, 0, AZ_IOT_SU_DELTA_ERROR_RELATED_DOWNLOAD, "full download: related file download failed");
  assert_int_equal(fx->delta.choose_calls, 1);
}

/* Every file of a step goes through the handler, with its own position in the step; a step
 * keeps the code of its first fallback. */
static void download_handlers_build_every_file_of_a_step(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  (void)snprintf(fx->log.corrupt_file_id, sizeof(fx->log.corrupt_file_id), "s0f0r0");
  fx->log.corrupt_reads = 1;
  (void)snprintf(fx->delta.build_fail_id, sizeof(fx->delta.build_fail_id), "s0f1");

  inject_patch(fx, delta_steps_patch("delta-files", 1, 2, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 60);

  assert_succeeded_with_delta_code(
      fx, 0, AZ_IOT_SU_DELTA_ERROR_RELATED_HASH, "full download: related file hash mismatch");
  assert_downloads(fx, "s0f0r0 s0f0 s0f1r0 s0f1");
  assert_int_equal(fx->delta.choose_calls, 2);
  assert_int_equal(fx->delta.build_calls, 1);
  assert_string_equal(fx->delta.built_file_id, "s0f1");
  assert_string_equal(fx->delta.built_from_id, "s0f1r0");
  assert_int_equal(fx->delta.built_file_index, 1);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* Each step's files go through the handler; a fallback is reported on its step only, and the
 * overall result carries the first. The handler hears once of the whole workflow. */
static void download_handlers_build_files_of_every_step(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  (void)snprintf(fx->delta.build_fail_id, sizeof(fx->delta.build_fail_id), "s1f0");

  inject_patch(fx, delta_steps_patch("delta-steps", 2, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 80);

  assert_succeeded_with_delta_code(
      fx, 1, AZ_IOT_SU_DELTA_ERROR_BUILD, "full download: build from related file failed");
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  assert_int_equal(fx->chan.last_report.step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, 0);
  assert_int_equal(az_span_size(fx->chan.last_report.step_results[0].result_details), 0);
  assert_downloads(fx, "s0f0r0 s1f0r0 s1f0");
  assert_int_equal(fx->delta.choose_calls, 2);
  assert_int_equal(fx->delta.build_calls, 2);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/** @brief Details of the fallback in run_fallback_details_case(). */
#define SU_TEST_BUILD_FALLBACK_DETAILS "full download: build from related file failed"

/**
 * @brief Step 0 of a two-step update falls back to a full download, with every step's details
 * slot @p details_size bytes. is_installed_fn sets @p app_details (none when NULL) on step
 * @p app_details_step. Step 0 keeps its delta code and reports @p step0_details; step 1 reports
 * no code and its own details.
 */
static void run_fallback_details_case(
    void** state,
    size_t details_size,
    const char* app_details,
    uint32_t app_details_step,
    const char* step0_details)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
  az_iot_su_client_deinit(&fx->su);
  az_iot_su_limits limits = az_iot_su_limits_default();
  limits.result_details_size = details_size;
  init_fixture_client_with_limits(fx, &hooks, &limits);
  open_to_connected(fx);
  (void)snprintf(fx->delta.build_fail_id, sizeof(fx->delta.build_fail_id), "s0f0");
  fx->log.su_client = &fx->su;
  fx->log.is_installed_details = app_details;
  fx->log.is_installed_details_step = app_details_step;

  inject_patch(fx, delta_steps_patch("delta-details", 2, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 80);

  if (app_details != NULL)
  {
    assert_int_equal(fx->log.is_installed_details_result, AZ_IOT_OK);
  }
  assert_succeeded_with_delta_code(fx, 0, AZ_IOT_SU_DELTA_ERROR_BUILD, step0_details);
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  const az_iot_su_step_result* neighbor = &fx->chan.last_report.step_results[1];
  assert_int_equal(neighbor->outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(neighbor->extended_result_code, 0);
  char text[64];
  span_to_cstr(neighbor->result_details, text, sizeof(text));
  assert_string_equal(text, (app_details != NULL && app_details_step == 1) ? app_details : "");
  assert_int_equal(fx->delta.build_calls, 2);
}

/* With no room for details, a fallback reports its code alone. */
static void a_fallback_with_no_details_room_reports_its_code_alone(void** state)
{
  run_fallback_details_case(state, 0, NULL, 0, "");
}

/* Fallback details one byte too long are left out; the next step's details are intact. */
static void fallback_details_one_byte_too_long_are_left_out(void** state)
{
  run_fallback_details_case(state, sizeof(SU_TEST_BUILD_FALLBACK_DETAILS) - 2, "next step", 1, "");
}

/* Fallback details that fill their slot exactly are reported, and the next step's details
 * are intact. */
static void fallback_details_filling_their_slot_are_reported(void** state)
{
  run_fallback_details_case(
      state,
      sizeof(SU_TEST_BUILD_FALLBACK_DETAILS) - 1,
      "next step",
      1,
      SU_TEST_BUILD_FALLBACK_DETAILS);
}

/* Details the application set on the step are kept: a fallback adds only its code. */
static void a_fallback_keeps_the_application_details(void** state)
{
  run_fallback_details_case(
      state, AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE, "app details", 0, "app details");
}

/* With handlers registered, a file naming none is downloaded in full as usual, with no code;
 * the handlers do not hear of the workflow. */
static void a_file_naming_no_download_handler_is_downloaded_as_usual(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);

  inject_patch(fx, delta_steps_patch("no-delta", 1, 1, NULL, 1));
  pump(fx, 40);

  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_downloads(fx, "s0f0");
  assert_int_equal(fx->delta.choose_calls, 0);
  assert_int_equal(fx->delta.ended_calls, 0);
}

/* workflow_ended_fn tells the handler how the workflow ended: SKIPPED for an update already
 * installed, FAILED for one whose install fails after its files were built. */
static void workflow_ended_fn_is_told_the_outcome(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  fx->log.is_installed_result = AZ_IOT_SU_RESULT_ALREADY_INSTALLED;
  inject_patch(fx, delta_steps_patch("delta-skipped", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(fx->delta.choose_calls, 0);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SKIPPED);

  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  fx->log.is_installed_result = AZ_IOT_SU_RESULT_SUCCESS;
  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, delta_steps_patch("delta-install-fails", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->delta.build_calls, 1);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_FAILED);
}

/* A workflow whose manifest fails verification, or parses but names a file with no URL, ends
 * without reaching the handlers. */
static void workflow_ended_fn_is_not_called_for_a_manifest_not_accepted(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  fx->log.verify_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, delta_steps_patch("delta-unverified", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->delta.ended_calls, 0);

  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  fx->log.verify_result = AZ_IOT_SU_RESULT_SUCCESS;
  char* patch
      = (char*)(uintptr_t)delta_steps_patch("delta-unresolved", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1);
  char* url = strstr(patch, "\"s0f0\":\"http");
  assert_non_null(url);
  url[1] = 'z';
  inject_patch(fx, patch);
  pump(fx, 40);
  assert_string_equal(fx->chan.last_workflow_id, "delta-unresolved");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->delta.choose_calls, 0);
  assert_int_equal(fx->delta.ended_calls, 0);
}

/* A new workflow arriving while a file is being built cancels it as it would a download: the
 * new workflow starts its files from the handler's choice, and the handler hears of the replaced
 * workflow's end as CANCELED. */
static void a_new_workflow_cancels_a_file_being_built(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  fx->delta.build_in_progress = 1000;

  inject_patch(fx, delta_steps_patch("delta-replaced", 2, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 20);
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->delta.build_calls, 3);

  inject_patch(fx, delta_steps_patch("delta-replacement", 1, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  fx->delta.build_in_progress = 0;
  pump(fx, 40);

  assert_string_equal(fx->chan.last_workflow_id, "delta-replacement");
  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_int_equal(fx->delta.choose_calls, 2);
  assert_int_equal(fx->delta.build_calls, 4);
  assert_downloads(fx, "s0f0r0 s0f0r0");
  /* The replaced workflow ends first, with its own manifest. */
  assert_int_equal(fx->delta.ended_calls, 2);
  assert_int_equal(fx->delta.ended_outcomes[0], AZ_IOT_SU_OUTCOME_CANCELED);
  assert_string_equal(fx->delta.ended_last_file_id[0], "s1f0");
  assert_int_equal(fx->delta.ended_outcomes[1], AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->delta.ended_last_file_id[1], "s0f0");
}

/* A file being built is not resumed after a reboot: the step resumed from its record starts
 * the file again with the handler's choice. */
static void a_file_being_built_restarts_after_a_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  fx->log.apply_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, delta_steps_patch("delta-reboot", 2, 1, SU_TEST_DELTA_HANDLER_ID, 1));
  for (int i = 0; i < 40 && fx->su._internal.current_step == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->su._internal.current_step, 1);
  assert_true(fx->log.have_persist);
  fx->log.apply_result = AZ_IOT_SU_RESULT_SUCCESS;
  fx->delta.build_in_progress = 1;
  for (int i = 0; i < 20 && fx->delta.build_calls < 2; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->delta.build_calls, 2);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);

  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(fx->su._internal.current_step, 1);
  pump(fx, 40);

  assert_succeeded_with_delta_code(fx, 1, 0, "");
  assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, 0);
  assert_int_equal(fx->delta.choose_calls, 3);
  assert_int_equal(fx->delta.build_calls, 3);
  assert_downloads(fx, "s0f0r0 s1f0r0 s1f0r0");
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* A delta update keeps its related files and more URLs than AZ_IOT_SU_MAX_FILE_COUNT, in the
 * workspace, across a reboot. Only the file is downloaded: no download handler is registered. */
static void delta_update_keeps_related_files_across_a_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  const int related_count = AZ_IOT_SU_MAX_FILE_COUNT + 5;
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, delta_patch("delta-deployment", related_count));
  pump_to_checkpoint(fx);
  assert_true(
      fx->log.persist_len <= AZ_IOT_SU_STATE_BLOB_MAX_SIZE(
          AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE,
          AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE,
          AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES));

  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);

  const int last = related_count - 1;
  char last_id[16];
  char last_properties[64];
  char last_url[64];
  (void)snprintf(last_id, sizeof(last_id), "d%d", last);
  (void)snprintf(
      last_properties, sizeof(last_properties), "{\"microsoft.sourceFileHash\":\"S%d\"}", last);
  (void)snprintf(last_url, sizeof(last_url), "http://example.com/d%d.delta", last);

  const az_iot_su_client_update_manifest* m = &fx->su._internal.current_manifest;
  assert_ptr_equal(m->related_files, fx->su._internal.related_file_storage);
  assert_int_equal(m->related_files_count, related_count);
  assert_int_equal(m->files[0].related_files_count, related_count);
  assert_true(az_span_is_content_equal(
      m->files[0].download_handler_id, AZ_SPAN_FROM_STR("microsoft/delta:1")));
  assert_true(
      az_span_is_content_equal(m->related_files[last].id, az_span_create_from_str(last_id)));
  assert_true(az_span_is_content_equal(
      m->related_files[last].properties, az_span_create_from_str(last_properties)));
  const az_iot_su_client_update_request* req = &fx->su._internal.current_request;
  assert_ptr_equal(req->file_urls, fx->su._internal.file_url_storage);
  assert_int_equal(req->file_urls_count, related_count + 1);
  assert_true(
      az_span_is_content_equal(req->file_urls[related_count].id, az_span_create_from_str(last_id)));
  assert_true(az_span_is_content_equal(
      req->file_urls[related_count].url, az_span_create_from_str(last_url)));

  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* az_iot_su_parse_update_request() fills the caller's storage; its max_related_files bounds the
 * related files kept and, with AZ_IOT_SU_MAX_FILE_COUNT, the URLs accepted. */
static void public_parser_fills_the_caller_storage(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;

  assert_int_equal(
      parse_with_roots(&fx->log, delta_patch("p", 3), k_root_keys, 1, &req, &manifest), AZ_IOT_OK);
  assert_ptr_equal(req.file_urls, g_parse_file_urls);
  assert_int_equal(req.file_urls_count, 4);
  assert_ptr_equal(manifest.related_files, g_parse_related_files);
  assert_int_equal(manifest.related_files_count, 3);
  assert_true(az_span_is_content_equal(manifest.related_files[2].id, AZ_SPAN_FROM_STR("d2")));

  /* Without related-file storage, the URLs fit AZ_IOT_SU_FILE_URL_CAPACITY(0). */
  az_iot_su_update_request_storage none = { g_parse_file_urls, NULL, 0 };
  assert_int_equal(
      parse_with_storage(
          &fx->log,
          delta_patch("p", AZ_IOT_SU_MAX_FILE_COUNT),
          k_root_keys,
          1,
          &none,
          &req,
          &manifest),
      AZ_IOT_OK);
  assert_int_equal(req.file_urls_count, AZ_IOT_SU_FILE_URL_CAPACITY(0));
  assert_int_equal(manifest.related_files_count, 0);
  assert_int_equal(manifest.files[0].related_files_count, 0);

  assert_int_equal(
      parse_with_storage(
          &fx->log,
          delta_patch("p", AZ_IOT_SU_MAX_FILE_COUNT + 1),
          k_root_keys,
          1,
          &none,
          &req,
          &manifest),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

/* Each step downloads the file its own `files` entry names, not the manifest's
 * first entry. */
static void each_step_downloads_its_own_file(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, distinct_files_patch());
  pump(fx, 60);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->log.download_calls, 2);
  assert_string_equal(fx->log.download_file_ids[0], "fb00000000000002");
  assert_string_equal(fx->log.download_urls[0], "http://example.com/payload-b.bin");
  assert_string_equal(fx->log.download_file_ids[1], "fa00000000000001");
  assert_string_equal(fx->log.download_urls[1], "http://example.com/payload-a.bin");
}

/* Rename the first `fileUrls` id, so the file it named has no download URL. */
static char* with_first_file_url_renamed(const char* patch)
{
  char* writable = (char*)(uintptr_t)patch;
  const char needle[] = "\"fileUrls\":{\"f";
  char* at = strstr(writable, needle);
  assert_non_null(at);
  at[sizeof(needle) - 1] = 'z';
  return writable;
}

/* Replace the first @p from in @p text with @p to. */
static void replace_first(char* text, size_t capacity, const char* from, const char* to)
{
  char* at = strstr(text, from);
  assert_non_null(at);
  size_t from_len = strlen(from);
  size_t to_len = strlen(to);
  size_t tail_len = strlen(at + from_len) + 1;
  assert_true((size_t)(at - text) + to_len + tail_len <= capacity);
  memmove(at + to_len, at + from_len, tail_len);
  memcpy(at, to, to_len);
}

/* distinct_files_patch() with the file ids spelled with JSON escapes: step 0's file id
 * (`\u0066b...`), the manifest `files` key of step 1's file (`f\u0061...`) and a `fileUrls` id. */
static const char* escaped_file_ids_patch(void)
{
  static char patch[4096];
  copy_str(patch, sizeof(patch), distinct_files_patch());
  replace_first(
      patch, sizeof(patch), "[\\\"fb00000000000002\\\"]", "[\\\"\\\\u0066b00000000000002\\\"]");
  replace_first(
      patch, sizeof(patch), "\\\"fa00000000000001\\\":{", "\\\"f\\\\u006100000000000001\\\":{");
  replace_first(patch, sizeof(patch), "\"fileUrls\":{\"fa", "\"fileUrls\":{\"\\u0066a");
  return patch;
}

/* File ids are compared decoded, so ids spelled with JSON escapes still resolve and download
 * from their own URL. */
static void escaped_file_ids_resolve_to_their_files_and_urls(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, escaped_file_ids_patch());
  pump(fx, 60);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->log.download_calls, 2);
  assert_string_equal(fx->log.download_urls[0], "http://example.com/payload-b.bin");
  assert_string_equal(fx->log.download_urls[1], "http://example.com/payload-a.bin");
}

/* Assert that the offer was refused before any step ran. */
static void assert_nothing_downloaded_or_installed(fixture* fx)
{
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->log.download_calls, 0);
  assert_int_equal((int)count_ops(&fx->log, OP_DOWNLOAD), 0);
  assert_int_equal((int)count_ops(&fx->log, OP_BACKUP), 0);
  assert_int_equal((int)count_ops(&fx->log, OP_INSTALL), 0);
  assert_int_equal((int)count_ops(&fx->log, OP_APPLY), 0);
  assert_int_equal((int)count_ops(&fx->log, OP_RESTORE), 0);
}

/* A step whose file id is not in the manifest file map is refused before any
 * step downloads or installs, so no earlier step needs rolling back. */
static void an_unknown_step_file_id_is_rejected_before_any_download(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* Point step 1 at an id the files map does not have. */
  char* patch = (char*)(uintptr_t)distinct_files_patch();
  const char needle[] = "[\\\"fa00000000000001\\\"],";
  char* at = strstr(patch, needle);
  assert_non_null(at);
  memcpy(at + 3, "fc", 2);

  inject_patch(fx, patch);
  pump(fx, 60);

  assert_nothing_downloaded_or_installed(fx);
}

/* A step file with no `fileUrls` entry is refused before any step runs, rather
 * than reaching download_fn with an empty URL. */
static void a_step_file_without_a_url_is_rejected_before_any_download(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, with_first_file_url_renamed(distinct_files_patch()));
  pump(fx, 60);

  assert_nothing_downloaded_or_installed(fx);
}

/* Completed step results survive a checkpoint taken at a later step. */
static void earlier_step_results_survive_a_later_checkpoint(void** state)
{
  fixture* source = (fixture*)*state;
  open_to_connected(source);

  inject_patch(source, distinct_files_patch());
  for (int i = 0; i < 60 && source->su._internal.current_step == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&source->su), AZ_IOT_OK);
  }
  assert_int_equal(source->su._internal.current_step, 1);

  /* Distinct values, so a dropped or misordered field is caught. */
  az_iot_su_step_result* done = &source->su._internal.step_results[0];
  done->outcome = AZ_IOT_SU_OUTCOME_SKIPPED;
  done->failure_origin = AZ_IOT_SU_FAILURE_ORIGIN_OTHER;
  done->result_code = 12345;
  done->extended_result_code = 0x0BADF00D;

  source->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  pump_to_checkpoint(source);

  void* fresh_state = NULL;
  assert_int_equal(setup(&fresh_state), 0);
  fixture* fresh = (fixture*)fresh_state;
  memcpy(fresh->log.persist_blob, source->log.persist_blob, source->log.persist_len);
  fresh->log.persist_len = source->log.persist_len;
  fresh->log.have_persist = true;
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);

  assert_int_equal(fresh->su._internal.current_step, 1);
  const az_iot_su_step_result* got = &fresh->su._internal.step_results[0];
  assert_int_equal(got->outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(got->failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_OTHER);
  assert_int_equal(got->result_code, 12345);
  assert_int_equal(got->extended_result_code, 0x0BADF00D);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* Checkpoint the distinct-files workflow at step 0 (install asks for a reboot),
 * then resume it on a fresh client. */
static fixture* resume_distinct_files_from_step_0(fixture* source, void** fresh_state)
{
  source->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(source, distinct_files_patch());
  for (int i = 0; i < 40 && !source->log.have_persist; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&source->su), AZ_IOT_OK);
  }
  assert_true(source->log.have_persist);
  assert_int_equal(source->su._internal.current_step, 0);

  assert_int_equal(setup(fresh_state), 0);
  fixture* fresh = (fixture*)*fresh_state;
  memcpy(fresh->log.persist_blob, source->log.persist_blob, source->log.persist_len);
  fresh->log.persist_len = source->log.persist_len;
  fresh->log.have_persist = true;
  return fresh;
}

/* Resume before the last step must still be able to download the next step's
 * own file: the snapshot carries the fileUrls map. */
static void resume_before_last_step_downloads_the_next_step_file(void** state)
{
  fixture* source = (fixture*)*state;
  void* fresh_state = NULL;
  fixture* fresh = resume_distinct_files_from_step_0(source, &fresh_state);

  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  pump(fresh, 60);

  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fresh->log.download_calls, 1);
  assert_string_equal(fresh->log.download_file_ids[0], "fa00000000000001");
  assert_string_equal(fresh->log.download_urls[0], "http://example.com/payload-a.bin");
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A finished workflow retires its checkpoint, so a later reboot does not
 * reload, re-apply and re-report it. */
static void finished_workflow_is_not_replayed_after_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  reboot_client(fx);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_false(fx->log.have_persist);

  /* The next boot finds nothing to resume. */
  fx->log.op_count = 0;
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  pump(fx, 5);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);

  /* With nothing stored, a later workflow costs only its terminal record and
   * that record's retirement once the report is accepted. */
  int writes = fx->log.persist_calls;
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->log.persist_calls, writes + 2);
  assert_false(fx->log.have_persist);
}

/* A failed retire write is retried on the next terminal transition. */
static void a_failed_checkpoint_retire_is_retried(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  /* Fail the terminal write, its fallback clear, the clear on acceptance, and
   * the first Idle retry. */
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  fx->log.persist_failures = 4;
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->log.have_persist);

  /* Idle retries are paced, then fail once more. */
  int calls = fx->log.persist_calls;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->log.persist_calls, calls);
  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->log.persist_calls, calls + 1);
  assert_true(fx->log.have_persist);

  /* A superseding workflow also retries it. */
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_false(fx->log.have_persist);
}

/* A failed clear is retried while Idle, so a reboot before the next workflow
 * does not resume the finished one. */
static void a_failed_checkpoint_clear_is_retried_while_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  /* Fail the terminal write, its fallback clear and the clear on acceptance. */
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  fx->log.persist_failures = 3;
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->log.have_persist);

  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_false(fx->log.have_persist);
  assert_false(fx->su._internal.checkpoint_stored);

  /* Nothing is left to resume; no further clears are written. */
  int calls = fx->log.persist_calls;
  pump(fx, 5);
  assert_int_equal(fx->log.persist_calls, calls);
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

/* A new workflow that fails to decode is ignored before it disturbs the active
 * workflow or retires its checkpoint. */
static void an_undecodable_replacement_keeps_the_active_checkpoint(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);
  uint8_t blob[sizeof(fx->log.persist_blob)];
  size_t blob_len = fx->log.persist_len;
  memcpy(blob, fx->log.persist_blob, blob_len);

  inject_patch(
      fx, "{\"workflowId\":\"new\",\"updateManifest\":\"{}\",\"fileUrls\":{\"f\":\"a\\uD800\"}}");
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_true(fx->log.have_persist);
  assert_int_equal(fx->log.persist_len, blob_len);
  assert_memory_equal(fx->log.persist_blob, blob, blob_len);

  /* The active workflow still finishes. */
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* Without persist_workflow_state_fn a restored record could never be retired, so every
 * boot would re-apply it; resume refuses it instead. */
static void resume_without_a_persist_hook_is_not_supported(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  reboot_client(fx);
  fx->su._internal.hooks.persist_workflow_state_fn = NULL;
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_ERR_NOT_SUPPORTED);
}

/* --- Blob helpers ------------------------------------------------------- */

static uint32_t blob_u32(const uint8_t* p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void blob_put_u32(uint8_t* p, uint32_t v)
{
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

/* Recompute the trailing CRC-32 of a blob of @p len bytes. */
static void blob_reseal(uint8_t* b, size_t len)
{
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len - 4u; ++i)
  {
    crc ^= b[i];
    for (int k = 0; k < 8; ++k)
    {
      crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
  }
  blob_put_u32(&b[len - 4u], crc ^ 0xFFFFFFFFu);
}

/* A record whose URLs do not cover a later step's files is refused and
 * retired, instead of resuming into a download with no URL. */
static void a_snapshot_missing_a_needed_url_is_refused(void** state)
{
  fixture* source = (fixture*)*state;
  void* fresh_state = NULL;
  fixture* fresh = resume_distinct_files_from_step_0(source, &fresh_state);

  /* Rename every URL's file id so none matches the manifest, then re-seal. */
  uint8_t* b = fresh->log.persist_blob;
  uint32_t t = SU_TEST_PERSIST_HEADER_SIZE + blob_u32(&b[36]);
  uint32_t urls_at = t + 16u + blob_u32(&b[t + 12u]) * 16u;
  uint32_t n = blob_u32(&b[urls_at]);
  assert_true(n > 0);
  for (uint32_t i = 0; i < n; ++i)
  {
    b[SU_TEST_PERSIST_HEADER_SIZE + blob_u32(&b[urls_at + 4u + i * 16u])] ^= 0x20u;
  }
  blob_reseal(b, fresh->log.persist_len);

  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fresh->log.download_calls, 0);
  /* Retired, so it is not refused again on every boot. */
  assert_false(fresh->log.have_persist);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A record whose manifest the client does not support (here a reference step) is refused and
 * retired, not resumed. */
static void a_snapshot_of_an_unsupported_manifest_is_refused(void** state)
{
  fixture* source = (fixture*)*state;
  void* fresh_state = NULL;
  fixture* fresh = resume_distinct_files_from_step_0(source, &fresh_state);

  /* Turn step 0 of the parsed manifest text into a reference step of the same length. */
  static const char inline_step[] = "\"handler\":\"microsoft/swupdate:1\"";
  static const char reference_step[] = "\"type\":\"reference\",\"x\":\"aaaaaaa\"";
  assert_int_equal(sizeof(inline_step), sizeof(reference_step));
  uint8_t* b = fresh->log.persist_blob;
  uint8_t* at = NULL;
  for (size_t i = 0; at == NULL && i + sizeof(inline_step) <= fresh->log.persist_len; ++i)
  {
    at = memcmp(&b[i], inline_step, sizeof(inline_step) - 1u) == 0 ? &b[i] : NULL;
  }
  assert_non_null(at);
  memcpy(at, reference_step, sizeof(reference_step) - 1u);
  blob_reseal(b, fresh->log.persist_len);

  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fresh->log.download_calls, 0);
  assert_false(fresh->log.have_persist);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A record of another magic or format version (versions 1 to 3) is ignored, not resumed, with
 * or without a persist hook. */
static void a_record_of_another_format_is_ignored(void** state)
{
  fixture* source = (fixture*)*state;
  for (int c = 0; c < 8; ++c)
  {
    void* fresh_state = NULL;
    fixture* fresh = resume_distinct_files_from_step_0(source, &fresh_state);
    if (c >= 4)
    {
      fresh->su._internal.hooks.persist_workflow_state_fn = NULL;
    }
    uint8_t* b = fresh->log.persist_blob;
    assert_memory_equal(b, "SUCP", 4);
    assert_int_equal(b[4], SU_TEST_PERSIST_VERSION);
    assert_int_equal(b[5], 0);
    if (c % 4 == 0)
    {
      memcpy(b, "XXXX", 4);
    }
    else
    {
      b[4] = (uint8_t)(c % 4); /* earlier formats */
    }
    blob_reseal(b, fresh->log.persist_len);
    assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
    assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
    assert_false(fresh->su._internal.active_workflow_valid);
    assert_int_equal(teardown(&fresh_state), 0);
  }
}

/* A failed checkpoint write must not let Apply run: the device would activate
 * an update it could not resume after the reboot. It is retried, and Install
 * is not re-run. */
static void a_failed_checkpoint_blocks_apply_until_it_is_written(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.persist_failures = 3;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && fx->log.persist_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }

  /* Still failing: parked at INSTALL_COMPLETE, retrying, no Apply. Retries
   * are spaced: ticks before the retry time write nothing. */
  while (fx->log.persist_failures > 0)
  {
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
    assert_true(fx->su._internal.checkpoint_pending);
    assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);
    int calls = fx->log.persist_calls;
    for (int i = 0; i < 5; ++i)
    {
      assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    }
    assert_int_equal(fx->log.persist_calls, calls);
    fx->su._internal.persist_retry._internal.due_ms = 0;
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    assert_int_equal(fx->log.persist_calls, calls + 1);
  }
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);
  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK); /* this write succeeds */
  assert_true(fx->log.have_persist);
  assert_false(fx->su._internal.checkpoint_pending);
  assert_int_equal(fx->log.persist_calls, 4);

  /* Written: Apply may now run, and Install is never re-run. */
  pump(fx, 20);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 1);
  assert_int_equal(count_ops(&fx->log, OP_INSTALL), 1);
}

/* --- Durable terminal report ------------------------------------------- */

/* Offset of the workflow-id length field of a blob. */
static uint32_t blob_wf_field(const uint8_t* b)
{
  uint32_t t = SU_TEST_PERSIST_HEADER_SIZE + blob_u32(&b[36]);
  uint32_t p = t + 16u + blob_u32(&b[t + 12u]) * 16u;
  return p + 4u + blob_u32(&b[p]) * 16u;
}

/* Simulate a reboot: a fresh client over a copy of @p source's store. */
static fixture* reboot_into_fresh(const fixture* source, void** fresh_state)
{
  assert_int_equal(setup(fresh_state), 0);
  fixture* fresh = (fixture*)*fresh_state;
  memcpy(fresh->log.persist_blob, source->log.persist_blob, source->log.persist_len);
  fresh->log.persist_len = source->log.persist_len;
  fresh->log.have_persist = source->log.have_persist;
  return fresh;
}

/* Finish signed_patch() with the report's verdict withheld. */
static void finish_with_report_unacknowledged(fixture* fx)
{
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* A new workflow does not replace one whose install asked for a reboot: its
 * checkpoint, step and results are kept, nothing is rolled back, and the
 * deferral is raised on each delivery. After the reboot the resumed workflow
 * finishes and the new one is taken when offered again. */
static void a_new_workflow_is_deferred_at_a_stored_reboot_checkpoint(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);
  uint8_t blob[sizeof(fx->log.persist_blob)];
  size_t blob_len = fx->log.persist_len;
  memcpy(blob, fx->log.persist_blob, blob_len);
  int persist_calls = fx->log.persist_calls;
  size_t ops = fx->log.op_count;

  for (int i = 1; i <= 2; ++i)
  {
    inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
    assert_int_equal(fx->deferred_count, i);
  }
  assert_int_equal(fx->last_deferred_reason, AZ_IOT_ERR_BUSY);
  assert_int_equal(fx->last_deferred_state, AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_int_equal(fx->su._internal.current_step, 0);
  assert_int_equal(fx->log.persist_calls, persist_calls);
  assert_int_equal(fx->log.persist_len, blob_len);
  assert_memory_equal(fx->log.persist_blob, blob, blob_len);
  assert_int_equal(fx->log.op_count, ops);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_add_observer(&fresh->su, on_event, fresh), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  inject_patch(fresh, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(fresh->deferred_count, 1);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);

  pump(fresh, 40);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_string_equal(fresh->chan.last_workflow_id, "51552a54-765e-419f-892a-c822549b6f38");
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(count_ops(&fresh->log, OP_RESTORE), 0);

  inject_patch(fresh, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fresh->deferred_count, 1);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A deployment is validated as a whole: once a step's install has begun, a new
 * workflow waits for the current one to end, also between steps. Before the
 * first install it still replaces (replacement_with_new_id_restarts). */
static void a_new_workflow_is_deferred_once_an_install_began(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);

  /* Step 0's install is in progress. */
  fx->log.install_result = AZ_IOT_SU_RESULT_IN_PROGRESS;
  inject_patch(fx, distinct_files_patch());
  for (int i = 0; i < 40 && az_iot_su_client_get_state(&fx->su) != AZ_IOT_SU_STATE_INSTALL_STARTED;
       ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_STARTED);
  assert_int_equal(count_ops(&fx->log, OP_INSTALL), 1);
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(fx->deferred_count, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_STARTED);

  /* Step 0 applied; step 1 not yet installed. */
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  for (int i = 0; i < 40 && fx->su._internal.current_step == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->su._internal.current_step, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(fx->deferred_count, 2);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(fx->su._internal.current_step, 1);
  assert_int_equal(fx->su._internal.step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);

  pump(fx, 60);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_string_equal(fx->chan.last_workflow_id, "distinct-files-deployment");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(count_ops(&fx->log, OP_RESTORE), 0);

  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fx->deferred_count, 2);
}

/* Entering Install is not the boundary: until install_fn is called, a new
 * workflow still replaces the current one. */
static void a_new_workflow_replaces_before_install_fn_is_called(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);

  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && az_iot_su_client_get_state(&fx->su) != AZ_IOT_SU_STATE_INSTALL_STARTED;
       ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_STARTED);
  assert_int_equal(count_ops(&fx->log, OP_INSTALL), 0);

  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(fx->deferred_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  /* A failed install ends that workflow; the next one starts with no install called. */
  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  for (int i = 0; i < 40 && az_iot_su_client_get_state(&fx->su) != AZ_IOT_SU_STATE_FAILED; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_FAILED);
  inject_patch(fx, build_patch("cccccccc-0000-0000-0000-000000000003"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  inject_patch(fx, build_patch("dddddddd-0000-0000-0000-000000000004"));
  assert_int_equal(fx->deferred_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
}

/* A last apply that asked for a reboot ends the workflow, but the device has
 * not activated it: a new workflow waits for the reboot, and the owed terminal
 * report and its record are kept. */
static void a_new_workflow_is_deferred_until_a_last_apply_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->log.apply_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  finish_with_report_unacknowledged(fx);
  assert_true(fx->log.have_persist);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(fx->deferred_count, 1);
  assert_int_equal(fx->last_deferred_state, AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->su._internal.report_owed);
  assert_true(fx->log.have_persist);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_add_observer(&fresh->su, on_event, fresh), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  inject_patch(fresh, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fresh->deferred_count, 0);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* Only AZ_IOT_SU_REPLACEMENT_DEFER is supported. */
static void the_replacement_policy_is_validated(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_device_properties device_properties = { .manufacturer = "m" };
  az_iot_su_client_config_options opts = az_iot_su_client_config_options_default();
  assert_int_equal(opts.replacement_policy, AZ_IOT_SU_REPLACEMENT_DEFER);
  opts.hooks = &fx->su._internal.hooks;
  opts.device_properties = &device_properties;
  opts.workspace = g_second_workspace;
  opts.workspace_size = sizeof(g_second_workspace);
  az_iot_su_client client;
  fake_channel fc = { 0 };
  az_iot_su_channel channel = { &k_fake_channel_vtable, &fc };

  opts.replacement_policy = AZ_IOT_SU_REPLACEMENT_ROLLBACK;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &opts),
      AZ_IOT_ERR_NOT_SUPPORTED);
  assert_int_equal(az_iot_su_client_init(&client, &fx->conn, &opts), AZ_IOT_ERR_NOT_SUPPORTED);
  assert_false(fx->conn.dps_session_wanted);
  opts.replacement_policy = (az_iot_su_replacement_policy)2;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &opts),
      AZ_IOT_ERR_INVALID_ARG);
  assert_false(fc.opened);
  opts.replacement_policy = AZ_IOT_SU_REPLACEMENT_DEFER;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&client, &channel, fx->su._internal.crypto, &opts),
      AZ_IOT_OK);
  az_iot_su_client_deinit(&client);
}

/* A terminal report the service has not accepted survives a reboot: resume
 * restores it, stays Idle, re-sends it, and retires it once accepted. The
 * last step's apply asking for a reboot is covered by the same record. */
static void an_unacknowledged_terminal_report_survives_a_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->log.apply_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  finish_with_report_unacknowledged(fx);

  assert_true(fx->log.have_persist);
  assert_int_equal(fx->log.persist_blob[4], SU_TEST_PERSIST_VERSION);
  assert_true((fx->log.persist_blob[6] & 0x4u) != 0);
  assert_int_equal(blob_u32(&fx->log.persist_blob[8]), AZ_IOT_SU_STATE_IDLE);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  fresh->chan.report_verdict_deferred = true;
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fresh->su._internal.report_owed);

  assert_int_equal(az_iot_su_client_do_work(&fresh->su), AZ_IOT_OK);
  assert_int_equal(fresh->chan.report_count, 1);
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fresh->chan.last_report.result_code, fx->chan.last_report.result_code);
  assert_string_equal(fresh->chan.last_workflow_id, "51552a54-765e-419f-892a-c822549b6f38");
  assert_true(fresh->chan.last_had_installed_update_id);
  assert_string_equal(fresh->chan.last_installed_provider, "Contoso");
  assert_string_equal(fresh->chan.last_installed_name, "Foobar");
  assert_string_equal(fresh->chan.last_installed_version, "1.1");
  assert_int_equal(fresh->chan.last_report.step_results_count, 1);
  assert_int_equal(fresh->chan.last_step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(count_ops(&fresh->log, OP_APPLY), 0);
  assert_true(fresh->log.have_persist);

  /* Accepted: the record is retired, and a redelivery is still a duplicate. */
  fresh->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fresh->chan.engine_ctx);
  assert_false(fresh->log.have_persist);
  assert_false(fresh->su._internal.report_owed);
  inject_patch(fresh, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* The service does not re-offer a SUCCEEDED workflow. If it does after a
 * reboot, when the acknowledged report's record is gone and the workflow id
 * with it, the installed check turns the offer into SKIPPED: nothing is
 * downloaded, installed or applied again. */
static void a_succeeded_workflow_reoffered_after_a_reboot_is_skipped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_false(fx->log.have_persist);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_add_observer(&fresh->su, on_event, fresh), AZ_IOT_OK);
  fresh->log.is_installed_result = AZ_IOT_SU_RESULT_ALREADY_INSTALLED;

  inject_patch(fresh, signed_patch());
  pump(fresh, 40);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fresh->duplicate_count, 0);
  assert_int_equal(count_ops(&fresh->log, OP_IS_INSTALLED), 1);
  assert_int_equal(count_ops(&fresh->log, OP_DOWNLOAD), 0);
  assert_int_equal(count_ops(&fresh->log, OP_INSTALL), 0);
  assert_int_equal(count_ops(&fresh->log, OP_APPLY), 0);
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_string_equal(fresh->chan.last_workflow_id, "51552a54-765e-419f-892a-c822549b6f38");
  assert_int_equal(teardown(&fresh_state), 0);
}

/* The record is kept through a retryable verdict and a report abandoned for
 * want of a session; a final service rejection retires it. */
static void the_terminal_record_is_kept_until_the_report_is_final(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_true(fx->log.have_persist);
  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_true(fx->log.have_persist);
  assert_true(fx->su._internal.report_owed);
  fx->su._internal.persist_retry._internal.due_ms = 0;
  pump(fx, 3);
  assert_true(fx->log.have_persist);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  fresh->chan.report_verdict_deferred = true;
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fresh->su), AZ_IOT_OK);
  assert_int_equal(fresh->chan.report_count, 1);
  fresh->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fresh->chan.engine_ctx);
  assert_false(fresh->log.have_persist);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* An update check waits for the owed terminal report's verdict, then goes out. */
static void a_check_waits_for_the_owed_terminal_report(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int requests = fx->chan.request_update_count;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  pump(fx, 3);
  assert_int_equal(fx->chan.request_update_count, requests);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, requests + 1);
}

/* A terminal report left owed with nothing queued (its session was lost) is
 * sent again ahead of a check; the check follows its verdict. */
static void a_check_resends_an_owed_terminal_report_first(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_true(fx->su._internal.report_owed);
  int reports = fx->chan.report_count;
  int requests = fx->chan.request_update_count;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, reports + 1);
  assert_true(fx->chan.last_report.outcome == AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.request_update_count, requests);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, requests + 1);
}

/* If that resend loses its session for good too, the held check is
 * abandoned and the report stays owed: no resend past the session bound. */
static void a_held_check_is_abandoned_when_its_report_cannot_be_sent(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  finish_with_report_unacknowledged(fx);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  pump(fx, 3);
  int reports = fx->chan.report_count;
  fx->abandoned_count = 0;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 2);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_NOT_CONNECTED);
  assert_true(fx->su._internal.report_owed);
  pump(fx, 5);
  assert_int_equal(fx->chan.report_count, reports);
}

/* A held check already past its deadline when the report's session is lost
 * is abandoned with AZ_IOT_ERR_TIMEOUT. */
static void an_expired_held_check_is_abandoned_as_a_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  finish_with_report_unacknowledged(fx);
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  fx->su._internal.pending_fetch_deadline_ms = az_iot_time_mono_ms();
  fx->abandoned_count = 0;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 2);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
}

/* Requests a check when a status report is abandoned. */
static void request_on_report_abandoned(const az_iot_su_event* event, void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  if (event->kind == AZ_IOT_SU_EVENT_OPERATION_ABANDONED
      && event->operation == AZ_IOT_SU_OP_REPORT_STATUS)
  {
    assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  }
}

/* A check an observer queues from the report's abandonment is not the held
 * one, and stays. */
static void a_check_queued_by_an_observer_is_kept(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  assert_int_equal(
      az_iot_su_client_add_observer(&fx->su, request_on_report_abandoned, fx), AZ_IOT_OK);
  finish_with_report_unacknowledged(fx);
  fx->abandoned_count = 0;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_int_equal(fx->su._internal.pending_fetch, SU_FETCH_REGULAR);
}

/* The check's deadline still holds while it waits for the report. */
static void a_check_held_for_a_report_keeps_its_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  finish_with_report_unacknowledged(fx);
  fx->abandoned_count = 0;
  int requests = fx->chan.request_update_count;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  fx->su._internal.pending_fetch_deadline_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->chan.request_update_count, requests);
}

/* A SUCCEEDED workflow's applied update becomes the installed update id the
 * client and its channel advertise; after a restart, a restored terminal
 * record does the same. */
static void a_succeeded_update_becomes_the_installed_id(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  assert_true(fx->chan.last_had_installed_update_id);
  const az_iot_su_device_properties* cached = &fx->su._internal.device_properties;
  assert_string_equal(cached->installed_update_id.provider, fx->chan.last_installed_provider);
  assert_string_equal(cached->installed_update_id.name, fx->chan.last_installed_name);
  assert_string_equal(cached->installed_update_id.version, fx->chan.last_installed_version);
  const az_iot_su_device_properties* channel = &fx->chan.properties;
  assert_string_equal(channel->installed_update_id.version, fx->chan.last_installed_version);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_string_equal(
      fresh->su._internal.device_properties.installed_update_id.version,
      fx->chan.last_installed_version);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* Root keys and observers are bounded by az_iot_su_limits, not by the client struct, and live in
 * the workspace, aligned even when the workspace is not. */
static void root_keys_and_observers_are_bounded_by_the_limits(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
  az_iot_su_device_properties device_properties = { .manufacturer = "Contoso" };
  az_iot_su_client_deinit(&fx->su);
  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  o.hooks = &hooks;
  o.root_keys = k_root_keys;
  o.root_key_count = sizeof(k_root_keys) / sizeof(k_root_keys[0]);
  o.device_properties = &device_properties;
  o.workspace = fx->workspace + 1;
  o.workspace_size = sizeof(fx->workspace) - 1;

  o.limits.max_root_keys = o.root_key_count - 1;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &o),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  o.limits.max_root_keys = o.root_key_count;
  o.limits.max_observers = 1;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &o),
      AZ_IOT_OK);
  assert_int_equal(
      (uintptr_t)fx->su._internal.root_keys % sizeof(az_iot_su_workspace_alignment), 0);
  assert_int_equal(
      (uintptr_t)fx->su._internal.observers % sizeof(az_iot_su_workspace_alignment), 0);
  assert_string_equal(fx->su._internal.root_keys[0].kid, k_root_keys[0].kid);
  int first = 0;
  int second = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, count_events, &first), AZ_IOT_OK);
  assert_int_equal(
      az_iot_su_client_add_observer(&fx->su, count_events, &second), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  az_iot_su_client_deinit(&fx->su);

  o.limits.max_observers = 0;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &o),
      AZ_IOT_OK);
  assert_int_equal(
      az_iot_su_client_add_observer(&fx->su, count_events, &first), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
}

/* Adoption does not depend on room in the device-properties buffer: one
 * sized exactly for the startup properties still advertises the applied id. */
static void the_applied_id_is_adopted_with_an_exact_sized_cache(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foo"; /* shorter than the applied "Foobar" */
  device_properties.installed_update_id.version = "1.0";
  az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
  az_iot_su_client_deinit(&fx->su);
  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  o.hooks = &hooks;
  o.root_keys = k_root_keys;
  o.root_key_count = sizeof(k_root_keys) / sizeof(k_root_keys[0]);
  o.device_properties = &device_properties;
  o.limits.device_properties_size = az_iot_su_device_properties_buffer_size(&device_properties);
  o.workspace = fx->workspace;
  o.workspace_size = sizeof(fx->workspace);
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &o),
      AZ_IOT_OK);

  finish_with_report_unacknowledged(fx);
  const az_iot_su_device_properties* cached = &fx->su._internal.device_properties;
  assert_string_equal(cached->installed_update_id.provider, fx->chan.last_installed_provider);
  assert_string_equal(cached->installed_update_id.name, fx->chan.last_installed_name);
  assert_string_equal(cached->installed_update_id.version, fx->chan.last_installed_version);
  assert_string_equal(fx->chan.properties.installed_update_id.name, fx->chan.last_installed_name);
}

/* CRC-32 over a persisted record, as the client computes it. */
static uint32_t record_crc32(const uint8_t* data, size_t len)
{
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i)
  {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b)
    {
      crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
  }
  return crc ^ 0xFFFFFFFFu;
}

/* A later adoption the channel refuses leaves the adopted installed id intact,
 * even when the new id's components have other lengths. */
static void a_refused_adoption_keeps_the_adopted_installed_id(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  const az_iot_su_update_id_info* id = &fresh->su._internal.device_properties.installed_update_id;
  assert_string_equal(id->provider, fx->chan.last_installed_provider);

  /* The same record with the applied id split elsewhere: same bytes overall,
   * components of other lengths ("Contoso\0Foobar\0..." -> "Con\0tosoFoobar\0..."). */
  const char* provider = fx->chan.last_installed_provider;
  const char* name = fx->chan.last_installed_name;
  const char* version = fx->chan.last_installed_version;
  size_t provider_len = strlen(provider);
  size_t name_len = strlen(name);
  size_t version_len = strlen(version);
  size_t applied_len = provider_len + name_len + version_len + 3u;
  char applied[64];
  char split[64];
  assert_true(provider_len > 3u && applied_len <= sizeof(applied));
  memcpy(applied, provider, provider_len + 1u);
  memcpy(&applied[provider_len + 1u], name, name_len + 1u);
  memcpy(&applied[provider_len + name_len + 2u], version, version_len + 1u);
  memcpy(split, provider, 3u);
  split[3] = '\0';
  memcpy(&split[4], &provider[3], provider_len - 3u);
  memcpy(&split[provider_len + 1u], name, name_len + 1u);
  memcpy(&split[provider_len + name_len + 2u], version, version_len + 1u);
  uint8_t* blob = fresh->log.persist_blob;
  size_t len = fx->log.persist_len;
  size_t at = 0;
  while (at + applied_len <= len && memcmp(&blob[at], applied, applied_len) != 0)
  {
    ++at;
  }
  assert_true(at + applied_len <= len);
  memcpy(&blob[at], split, applied_len);
  uint32_t crc = record_crc32(blob, len - 4u);
  for (int i = 0; i < 4; ++i)
  {
    blob[len - 4u + (size_t)i] = (uint8_t)(crc >> (8 * i));
  }
  fresh->log.persist_len = len;

  fresh->chan.set_properties_result = AZ_IOT_ERR_NOT_ENOUGH_SPACE;
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_string_equal(fresh->su._internal.applied_update_id.provider, split);
  assert_string_equal(id->provider, fx->chan.last_installed_provider);
  assert_string_equal(id->name, fx->chan.last_installed_name);
  assert_string_equal(id->version, fx->chan.last_installed_version);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* Once the terminal report is settled, new device properties are not
 * followed by that report again; the next check carries them. */
static void new_properties_do_not_resend_a_settled_report(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  int sent = fx->chan.report_count;

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "9.9";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, sent);
  assert_string_equal(fx->chan.properties.installed_update_id.version, "9.9");
}

/* WORKFLOW_COMPLETED follows the verdict that settles the terminal report:
 * once on acceptance, once on a permanent rejection, never for a report kept
 * after a lost session (it settles when sent again). */
static void the_workflow_completes_once_its_report_settles(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  finish_with_report_unacknowledged(fx);
  assert_int_equal(fx->completed_count, 0);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->completed_count, 0);

  /* Sent again ahead of a check, then accepted. */
  fx->verdict_events = 0;
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  pump(fx, 3);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->completed_count, 1);
  assert_true(fx->completed_after_verdict_event);
  assert_int_equal(fx->last_completed_reason, AZ_IOT_OK);
  assert_true(fx->last_completed_has_report);
  assert_int_equal(fx->last_completed_outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);

  /* Nothing more for that workflow. */
  int sent = fx->chan.report_count;
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, sent);
  assert_int_equal(fx->completed_count, 1);
}

/* Properties changed while the terminal verdict is pending do not re-send
 * that report after it settles, nor complete the workflow twice. */
static void properties_changed_before_the_verdict_complete_once(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  finish_with_report_unacknowledged(fx);
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->completed_count, 1);
  int sent = fx->chan.report_count;
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, sent);
  assert_int_equal(fx->completed_count, 1);
}

/* A permanent rejection completes the workflow with the service's verdict. */
static void a_rejected_report_completes_the_workflow(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  finish_with_report_unacknowledged(fx);
  az_iot_su_service_error se
      = { .code = 404001, .message = "UNKNOWN_WORKFLOW_ID", .tracking_id = "t-2" };
  fx->verdict_events = 0;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      &se,
      fx->chan.engine_ctx);
  assert_int_equal(fx->completed_count, 1);
  assert_true(fx->completed_after_verdict_event);
  assert_int_equal(fx->last_completed_reason, AZ_IOT_ERR_DPS);
  assert_int_equal(fx->last_completed_code, 404001);
  assert_true(fx->last_completed_has_report);
  assert_false(fx->su._internal.report_owed);
}

/* An install that asks for a reboot is READY once its position record is
 * stored, PENDING while that write fails. */
static void an_install_reboot_is_ready_once_its_record_is_stored(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_get_reboot_state(NULL), AZ_IOT_SU_REBOOT_NONE);
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_INSTALL_STARTED, 20);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_NONE);

  fx->log.persist_failures = 1;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_PENDING);

  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_READY);
}

/* After the last apply asks for a reboot, READY needs the terminal record
 * stored; a workflow that fails after asking needs no reboot. */
static void a_last_apply_reboot_waits_for_the_terminal_record(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  fx->log.apply_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.persist_failures = 1;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_PENDING);

  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_true(fx->su._internal.checkpoint_terminal);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_READY);
}

/* Storage behind is PENDING even with no reboot asked for: a restart then
 * could resume a finished workflow. */
static void storage_behind_is_pending_without_a_reboot_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  fx->log.persist_failures = 1;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_PENDING);

  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_NONE);
}

static void a_failed_workflow_needs_no_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.apply_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_READY);
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_NONE);
}

/* A later workflow that fails does not cancel an earlier one's outstanding
 * reboot: the install asked for one, the application did not reboot, and the
 * workflow still succeeded. */
static void a_later_failed_workflow_keeps_an_earlier_reboot_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_READY);

  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000003"));
  pump(fx, 40);
  assert_string_equal(fx->chan.last_workflow_id, "bbbbbbbb-0000-0000-0000-000000000003");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_READY);
}

/* A failed workflow stores its terminal report, with its retry schedule,
 * before sending it. Once accepted after a reboot, the retry record remains
 * and the wait still holds. */
static void a_failed_workflow_report_survives_a_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->log.have_persist);
  assert_true((fx->log.persist_blob[6] & 0x4u) != 0);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_add_observer(&fresh->su, on_event, fresh), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(fresh->su._internal.workflow_retry._internal.attempt, 1);
  assert_int_equal(az_iot_su_client_do_work(&fresh->su), AZ_IOT_OK);
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fresh->chan.last_report.result_code, fx->chan.last_report.result_code);
  assert_string_equal(fresh->chan.last_extended, fx->chan.last_extended);
  /* The fresh channel accepts it at once: only the retry record is left. */
  assert_true(fresh->log.have_persist);
  assert_true((fresh->log.persist_blob[6] & 0xCu) == 0x8u);
  inject_patch(fresh, signed_patch());
  assert_int_equal(fresh->retry_wait_count, 1);
  assert_true(fresh->last_retry_wait_ms > 3500u * 1000u);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(count_ops(&fresh->log, OP_DOWNLOAD), 0);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* --- Failed-workflow retries -------------------------------------------- */

/** @brief The workflow id of signed_patch(). */
#define SU_TEST_WORKFLOW_ID "51552a54-765e-419f-892a-c822549b6f38"
/** @brief One hour in milliseconds, the first retry wait. */
#define SU_TEST_HOUR_MS 3600000u

/* Run signed_patch() to a FAILED download; later attempts download fine. */
static void fail_signed_patch(fixture* fx)
{
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_workflow_id, SU_TEST_WORKFLOW_ID);
  fx->log.download_result = AZ_IOT_SU_RESULT_SUCCESS;
}

/* Milliseconds left of the retry wait. */
static uint64_t retry_wait_left_ms(const fixture* fx)
{
  uint64_t now = az_iot_time_mono_ms();
  uint64_t due = fx->su._internal.workflow_retry._internal.due_ms;
  return due > now ? due - now : 0u;
}

/* The wait is base_ms plus at most 10% jitter, less what has elapsed since. */
static void assert_retry_wait(const fixture* fx, uint64_t base_ms)
{
  uint64_t left = retry_wait_left_ms(fx);
  assert_true(left + 1000u >= base_ms);
  assert_true(left <= base_ms + base_ms / 10u);
}

/* Let the retry wait elapse. */
static void elapse_retry_wait(fixture* fx)
{
  fx->su._internal.workflow_retry._internal.due_ms = az_iot_time_mono_ms();
}

/* Ask for an update on @p operation and have signed_patch() delivered as its answer. */
static void offer_on_route(fixture* fx, az_iot_su_operation operation)
{
  int requests = fx->chan.request_update_count;
  if (operation == AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE)
  {
    assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  }
  else
  {
    assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, requests + 1);
  assert_int_equal(fx->chan.last_request_operation, operation);
  inject_patch(fx, signed_patch());
  fx->chan.result_cb(operation, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
}

/* Pump to Idle and check every report from @p first on carries the workflow
 * id, IN_PROGRESS first and @p outcome last. */
static void assert_attempt_reported(fixture* fx, int first, az_iot_su_outcome outcome)
{
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  int last = fx->chan.report_count - 1;
  assert_true(last > first && last < 64);
  assert_int_equal(fx->chan.outcomes[first], AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  assert_int_equal(fx->chan.outcomes[last], outcome);
  for (int i = first; i <= last; ++i)
  {
    assert_string_equal(fx->chan.workflow_ids[i], SU_TEST_WORKFLOW_ID);
  }
}

/* A FAILED workflow offered again on @p operation waits, then runs again
 * under the same workflow id. */
static void retry_after_failure_on_route(void** state, az_iot_su_operation operation)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  fail_signed_patch(fx);
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 1);
  assert_retry_wait(fx, SU_TEST_HOUR_MS);

  /* Too early: not started, and told how long is left. */
  fx->log.op_count = 0;
  int reports = fx->chan.report_count;
  offer_on_route(fx, operation);
  assert_int_equal(fx->retry_wait_count, 1);
  assert_int_equal(fx->last_retry_wait_state, AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->last_retry_wait_ms + 1000u >= SU_TEST_HOUR_MS);
  assert_true(fx->last_retry_wait_ms <= SU_TEST_HOUR_MS + SU_TEST_HOUR_MS / 10u);
  assert_int_equal(fx->duplicate_count, 0);
  assert_int_equal(fx->no_update_count, 0);
  pump(fx, 5);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_int_equal(fx->chan.report_count, reports);

  /* Due: a new attempt from ManifestReceived, reported under the same id. */
  elapse_retry_wait(fx);
  offer_on_route(fx, operation);
  assert_int_equal(fx->retry_wait_count, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fx->su._internal.step_results_count, 0);
  assert_attempt_reported(fx, reports, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(count_ops(&fx->log, OP_DOWNLOAD), 1);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 1);
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_int_equal(fx->chan.last_step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);

  /* Succeeded: the schedule and its record are gone; the id is a duplicate again. */
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 0);
  assert_false(fx->log.have_persist);
  inject_patch(fx, signed_patch());
  assert_int_equal(fx->duplicate_count, 1);
  assert_int_equal(fx->retry_wait_count, 1);
}

static void a_failed_workflow_is_retried_after_its_wait_regular(void** state)
{
  retry_after_failure_on_route(state, AZ_IOT_SU_OP_GET_UPDATE);
}

static void a_failed_workflow_is_retried_after_its_wait_onboarding(void** state)
{
  retry_after_failure_on_route(state, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
}

/* Consecutive failures wait 1, 2, 4, 8, 16, then 24 hours, plus at most 10%. */
static void consecutive_failures_double_the_wait_up_to_a_day(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  static const uint32_t hours[] = { 1, 2, 4, 8, 16, 24, 24, 24 };
  for (size_t i = 0; i < sizeof(hours) / sizeof(hours[0]); ++i)
  {
    fx->log.op_count = 0;
    fail_signed_patch(fx);
    assert_int_equal(count_ops(&fx->log, OP_DOWNLOAD), 1);
    assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, i + 1u);
    assert_retry_wait(fx, (uint64_t)hours[i] * SU_TEST_HOUR_MS);

    /* The stored retry record carries the same wait, in seconds. */
    assert_true(fx->log.have_persist);
    const uint8_t* retry = &fx->log.persist_blob[fx->log.persist_len - 20u];
    assert_int_equal(blob_u32(retry), i + 1u);
    assert_true(blob_u32(retry + 4) >= hours[i] * 3600u);
    assert_true(blob_u32(retry + 4) <= hours[i] * 3960u + 1u);

    inject_patch(fx, signed_patch());
    assert_int_equal(fx->retry_wait_count, (int)i + 1);
    elapse_retry_wait(fx);
  }
}

/* The running workflow and a SKIPPED one are still duplicates, not retries. */
static void running_and_skipped_workflows_are_still_duplicates(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  az_iot_su_state running = az_iot_su_client_get_state(&fx->su);
  inject_patch(fx, signed_patch());
  assert_int_equal(fx->duplicate_count, 1);
  assert_int_equal(fx->last_duplicate_state, running);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), running);

  fx->log.is_installed_result = AZ_IOT_SU_RESULT_ALREADY_INSTALLED;
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  inject_patch(fx, signed_patch());
  assert_int_equal(fx->duplicate_count, 2);
  assert_int_equal(fx->retry_wait_count, 0);
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 0);
  assert_false(fx->log.have_persist);
}

/* Neither the terminal report's acceptance, an empty answer nor a successful
 * fetch moves or clears the retry wait. */
static void fetches_and_report_acceptance_keep_the_retry_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  fail_signed_patch(fx);
  uint64_t due = fx->su._internal.workflow_retry._internal.due_ms;
  assert_true(fx->su._internal.report_owed);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->accepted_terminal_count, 1);
  assert_false(fx->su._internal.report_owed);
  assert_int_equal(fx->su._internal.workflow_retry._internal.due_ms, due);
  assert_true((fx->log.persist_blob[6] & 0xCu) == 0x8u);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
  assert_int_equal(fx->no_update_count, 1);
  assert_int_equal(fx->su._internal.workflow_retry._internal.due_ms, due);

  offer_on_route(fx, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->retry_wait_count, 1);
  assert_int_equal(fx->su._internal.workflow_retry._internal.due_ms, due);
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

/* Another workflow id resets the count: its own failure waits one hour. */
static void a_new_workflow_id_resets_the_retry_count(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fail_signed_patch(fx);
  elapse_retry_wait(fx);
  fail_signed_patch(fx);
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 2);

  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 0);
  assert_false(fx->log.have_persist);
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  pump(fx, 40);
  assert_string_equal(fx->chan.last_workflow_id, "bbbbbbbb-0000-0000-0000-000000000002");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 1);
  assert_retry_wait(fx, SU_TEST_HOUR_MS);

  /* The first id is forgotten: it is a new workflow, not a retry. */
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fx->su._internal.workflow_retry._internal.attempt, 0);
  assert_int_equal(fx->retry_wait_count, 0);
}

/* A due retry waits for the failed attempt's report to settle: that report is
 * neither lost nor overwritten, and is still sent. */
static void an_owed_failed_report_defers_its_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  fail_signed_patch(fx);
  assert_true(fx->su._internal.report_owed);
  uint8_t record[sizeof(fx->log.persist_blob)];
  size_t record_len = fx->log.persist_len;
  memcpy(record, fx->log.persist_blob, record_len);

  /* The verdict is lost with the session; the report is sent again. */
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_true(fx->su._internal.report_owed);

  elapse_retry_wait(fx);
  fx->log.op_count = 0;
  inject_patch(fx, signed_patch());
  assert_int_equal(fx->deferred_count, 1);
  assert_int_equal(fx->last_deferred_reason, AZ_IOT_ERR_BUSY);
  assert_int_equal(fx->retry_wait_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_true(fx->su._internal.report_owed);
  assert_int_equal(fx->log.persist_len, record_len);
  assert_memory_equal(fx->log.persist_blob, record, record_len);

  /* The due offer re-queues the owed report; no other trigger is needed. */
  int reports = fx->chan.report_count;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, reports + 1);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  fx->chan.report_verdict_deferred = false;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_false(fx->su._internal.report_owed);

  reports = fx->chan.report_count;
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_attempt_reported(fx, reports, AZ_IOT_SU_OUTCOME_SUCCEEDED);
}

/* A failed retry-record write is retried on the persistence backoff, not on
 * the next tick. */
static void a_failed_retry_record_write_waits_for_its_backoff(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && az_iot_su_client_get_state(&fx->su) != AZ_IOT_SU_STATE_FAILED; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_FAILED);
  assert_true(fx->su._internal.terminal_report_in_flight);

  fx->log.persist_failures = 100;
  int calls = fx->log.persist_calls;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->log.persist_calls, calls + 1);
  assert_false(fx->su._internal.checkpoint_retry);

  pump(fx, 5);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->log.persist_calls, calls + 1);

  fx->log.persist_failures = 0;
  fx->su._internal.persist_retry._internal.due_ms = 0;
  pump(fx, 3);
  assert_true(fx->su._internal.checkpoint_retry);
  assert_int_equal(fx->log.persist_calls, calls + 2);
}

/** @brief Test Unix time source: the seconds @p ctx points at. */
static uint64_t test_unix_time(void* ctx) { return *(const uint64_t*)ctx; }

/* Reboot @p source into a client reading Unix time from @p unix_now, and resume. */
static fixture* resume_with_unix_time(const fixture* source, void** fresh_state, uint64_t* unix_now)
{
  fixture* fresh = reboot_into_fresh(source, fresh_state);
  fresh->su._internal.unix_time_fn = test_unix_time;
  fresh->su._internal.unix_time_ctx = unix_now;
  assert_int_equal(az_iot_su_client_add_observer(&fresh->su, on_event, fresh), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  open_to_connected(fresh);
  return fresh;
}

/* The Unix deadline covers the clock's unknown fraction: a restart one second
 * before it still waits, one at it runs, and a restore keeps it unchanged. */
static void the_unix_retry_deadline_never_shortens_the_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t unix_now = 1800000000u;
  fx->su._internal.unix_time_fn = test_unix_time;
  fx->su._internal.unix_time_ctx = &unix_now;
  open_to_connected(fx);
  fail_signed_patch(fx);
  uint64_t left_ms = retry_wait_left_ms(fx);
  uint64_t due_unix = fx->su._internal.workflow_retry._internal.due_unix_s;
  assert_true(due_unix >= unix_now + (left_ms + 999u) / 1000u + 1u);

  uint64_t reboot_at = due_unix - 1u;
  void* fresh_state = NULL;
  fixture* fresh = resume_with_unix_time(fx, &fresh_state, &reboot_at);
  assert_int_equal(fresh->su._internal.workflow_retry._internal.due_unix_s, due_unix);
  inject_patch(fresh, signed_patch());
  assert_int_equal(fresh->retry_wait_count, 1);
  assert_true(fresh->last_retry_wait_ms > 0u && fresh->last_retry_wait_ms <= 1000u);
  assert_int_equal(count_ops(&fresh->log, OP_DOWNLOAD), 0);
  assert_int_equal(teardown(&fresh_state), 0);

  reboot_at = due_unix;
  fresh = resume_with_unix_time(fx, &fresh_state, &reboot_at);
  inject_patch(fresh, signed_patch());
  assert_int_equal(fresh->retry_wait_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* The wait survives a restart: from the Unix deadline when the time is known,
 * else the whole wait left when the record was written. */
static void the_retry_wait_survives_a_reboot(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t unix_now = 1800000000u;
  fx->su._internal.unix_time_fn = test_unix_time;
  fx->su._internal.unix_time_ctx = &unix_now;
  open_to_connected(fx);
  fail_signed_patch(fx);
  assert_true((fx->log.persist_blob[6] & 0xCu) == 0x8u);
  uint64_t due_unix = fx->su._internal.workflow_retry._internal.due_unix_s;
  assert_true(due_unix >= unix_now + 3600u && due_unix <= unix_now + 3960u + 1u);

  /* Rebooted half an hour later: not run, and half an hour less to wait. */
  unix_now += 1800u;
  void* fresh_state = NULL;
  fixture* fresh = resume_with_unix_time(fx, &fresh_state, &unix_now);
  assert_int_equal(fresh->su._internal.workflow_retry._internal.attempt, 1);
  assert_false(fresh->su._internal.report_owed);
  pump(fresh, 3);
  inject_patch(fresh, signed_patch());
  assert_int_equal(fresh->retry_wait_count, 1);
  assert_true(fresh->last_retry_wait_ms + 1000u >= (due_unix - unix_now) * 1000u);
  assert_true(fresh->last_retry_wait_ms <= (due_unix - unix_now) * 1000u);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(count_ops(&fresh->log, OP_DOWNLOAD), 0);
  assert_int_equal(teardown(&fresh_state), 0);

  /* Unknown Unix time: the whole wait left at the write applies. */
  uint64_t unsynced = 1000u;
  fresh = resume_with_unix_time(fx, &fresh_state, &unsynced);
  inject_patch(fresh, signed_patch());
  assert_int_equal(fresh->retry_wait_count, 1);
  assert_true(fresh->last_retry_wait_ms + 2000u >= SU_TEST_HOUR_MS);
  assert_int_equal(teardown(&fresh_state), 0);

  /* Past the deadline: the retry runs at once, and a second failure waits two hours. */
  unix_now = due_unix + 1u;
  fresh = resume_with_unix_time(fx, &fresh_state, &unix_now);
  int reports = fresh->chan.report_count;
  fresh->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fresh, signed_patch());
  assert_int_equal(fresh->retry_wait_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_attempt_reported(fresh, reports, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fresh->su._internal.workflow_retry._internal.attempt, 2);
  assert_retry_wait(fresh, 2u * SU_TEST_HOUR_MS);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A reboot during a retry attempt keeps the failure count, so its failure
 * waits two hours. */
static void a_reboot_during_a_retry_keeps_the_failure_count(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fail_signed_patch(fx);
  elapse_retry_wait(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && az_iot_su_client_get_state(&fx->su) != AZ_IOT_SU_STATE_INSTALL_COMPLETE;
       ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  /* The position record replaced the retry record, and carries the count. */
  assert_int_equal(blob_u32(&fx->log.persist_blob[8]), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_true((fx->log.persist_blob[6] & 0xCu) == 0u);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(fresh->su._internal.workflow_retry._internal.attempt, 1);
  assert_true(fresh->su._internal.active_workflow_running);
  fresh->log.apply_result = AZ_IOT_SU_RESULT_FAILURE;
  pump(fresh, 40);
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fresh->su._internal.workflow_retry._internal.attempt, 2);
  assert_retry_wait(fresh, 2u * SU_TEST_HOUR_MS);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* The retry record round-trips: Idle, no request, nothing owed, the failed
 * report's fields and the schedule. */
static void the_retry_record_round_trips_through_the_blob(void** state)
{
  fixture* fx = (fixture*)*state;
  uint64_t unix_now = 1800000000u;
  fx->su._internal.unix_time_fn = test_unix_time;
  fx->su._internal.unix_time_ctx = &unix_now;
  open_to_connected(fx);
  fail_signed_patch(fx);

  const uint8_t* b = fx->log.persist_blob;
  assert_memory_equal(b, "SUCP", 4);
  assert_int_equal(b[4], SU_TEST_PERSIST_VERSION);
  assert_int_equal(blob_u32(&b[4]) >> 16, 0x8u);
  assert_int_equal(blob_u32(&b[8]), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(blob_u32(&b[36]), 0);
  assert_int_equal(blob_u32(&b[SU_TEST_PERSIST_HEADER_SIZE]), AZ_IOT_SU_OUTCOME_FAILED);
  uint32_t wf = blob_wf_field(b);
  assert_int_equal(blob_u32(&b[wf]), strlen(SU_TEST_WORKFLOW_ID));
  assert_memory_equal(&b[wf + 4u], SU_TEST_WORKFLOW_ID, strlen(SU_TEST_WORKFLOW_ID));
  const uint8_t* retry = &b[fx->log.persist_len - 20u];
  assert_int_equal(blob_u32(retry), 1);
  uint32_t left_s = blob_u32(retry + 4);
  assert_true(left_s >= 3600u && left_s <= 3961u);
  assert_int_equal(blob_u32(retry + 8), fx->su._internal.workflow_retry._internal.due_unix_s);
  assert_int_equal(blob_u32(retry + 12), 0);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  fresh->su._internal.unix_time_fn = test_unix_time;
  fresh->su._internal.unix_time_ctx = &unix_now;
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fresh->su._internal.active_workflow_valid);
  assert_false(fresh->su._internal.active_workflow_running);
  assert_false(fresh->su._internal.report_owed);
  assert_false(fresh->su._internal.have_request);
  assert_true(fresh->su._internal.checkpoint_retry);
  assert_false(fresh->su._internal.checkpoint_terminal);
  assert_int_equal(fresh->su._internal.pending_outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fresh->su._internal.workflow_retry._internal.attempt, 1);
  assert_int_equal(
      fresh->su._internal.workflow_retry._internal.due_unix_s,
      fx->su._internal.workflow_retry._internal.due_unix_s);
  assert_retry_wait(fresh, (uint64_t)left_s * 1000u - 1000u);
  assert_false(fresh->su._internal.device_properties_report_pending);

  /* Nothing is rewritten or re-reported while it waits. */
  int writes = fresh->log.persist_calls;
  open_to_connected(fresh);
  pump(fresh, 3);
  assert_int_equal(fresh->chan.report_count, 0);
  inject_patch(fresh, signed_patch());
  inject_patch(fresh, signed_patch());
  assert_int_equal(fresh->log.persist_calls, writes);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* The first step is no resume point: details set there during a retry write
 * no position record over the retry record, and are reported. */
static void step_result_details_set_at_a_retry_start_write_nothing(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fail_signed_patch(fx);
  elapse_retry_wait(fx);
  inject_patch(fx, signed_patch());
  pump_to_state(fx, AZ_IOT_SU_STATE_DOWNLOAD_STARTED, 10);

  int writes = fx->log.persist_calls;
  assert_int_equal(
      az_iot_su_client_set_step_result_details(&fx->su, 0, AZ_SPAN_FROM_STR("retry text")),
      AZ_IOT_OK);
  assert_false(fx->su._internal.checkpoint_pending);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->log.persist_calls, writes);

  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_true(az_span_is_content_equal(
      fx->chan.last_report.step_results[0].result_details, AZ_SPAN_FROM_STR("retry text")));
}

/* A new workflow replaces an owed report of the one it supersedes. */
static void a_new_workflow_supersedes_an_owed_report(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  assert_true(fx->log.have_persist);

  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_false(fx->log.have_persist);
  assert_false(fx->su._internal.report_owed);
}

/* An apply that asks for a reboot before the last step persists the next
 * step's start, so the resumed workflow neither re-applies nor loses it. */
static void an_apply_requested_reboot_resumes_at_the_next_step(void** state)
{
  fixture* source = (fixture*)*state;
  source->log.apply_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(source, distinct_files_patch());
  for (int i = 0; i < 40 && !source->log.have_persist; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&source->su), AZ_IOT_OK);
  }
  assert_true(source->log.have_persist);
  assert_int_equal(az_iot_su_client_get_state(&source->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(source->su._internal.current_step, 1);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(source, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(fresh->su._internal.current_step, 1);
  assert_int_equal(fresh->su._internal.step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);

  pump(fresh, 60);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fresh->log.download_calls, 1);
  assert_string_equal(fresh->log.download_file_ids[0], "fa00000000000001");
  assert_int_equal(count_ops(&fresh->log, OP_APPLY), 1);
  assert_int_equal(fresh->log.op_steps[fresh->log.op_count - 1u], 1);
  assert_false(fresh->log.have_persist);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* Moving past a step whose install checkpoint is stored refreshes it, so a
 * reboot afterwards does not re-apply the finished step. */
static void advancing_past_a_stored_checkpoint_refreshes_it(void** state)
{
  fixture* source = (fixture*)*state;
  source->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(source, distinct_files_patch());
  for (int i = 0; i < 40 && !source->log.have_persist; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&source->su), AZ_IOT_OK);
  }
  source->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  for (int i = 0; i < 40 && source->su._internal.current_step == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&source->su), AZ_IOT_OK);
  }
  assert_int_equal(blob_u32(&source->log.persist_blob[8]), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(blob_u32(&source->log.persist_blob[12]), 1);
}

/* Channel state (ETags) rides both record kinds and is handed back on resume. */
static void channel_state_round_trips_through_the_blob(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  memcpy(fx->chan.saved_state, "etag-state", sizeof("etag-state"));
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(fresh->chan.restore_count, 1);
  assert_int_equal(fresh->chan.restored_len, strlen("etag-state"));
  assert_memory_equal(fresh->chan.restored_state, "etag-state", fresh->chan.restored_len);
  assert_int_equal(teardown(&fresh_state), 0);

  fx->chan.report_verdict_deferred = true;
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  pump(fx, 40);
  assert_true(fx->log.have_persist);
  fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_true(fresh->su._internal.report_owed);
  assert_int_equal(fresh->chan.restore_count, 1);
  assert_memory_equal(fresh->chan.restored_state, "etag-state", fresh->chan.restored_len);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A workflow id longer than AZ_IOT_SU_WORKFLOW_ID_SIZE could never be
 * reported, so the deployment is refused before anything runs, and the
 * application is told. A redelivery is refused again. */
static void an_oversized_workflow_id_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  char id[AZ_IOT_SU_WORKFLOW_ID_SIZE + 2];
  memset(id, 'w', sizeof(id) - 1);
  id[sizeof(id) - 1] = '\0';

  for (int delivery = 1; delivery <= 2; ++delivery)
  {
    inject_patch(fx, build_patch(id));
    assert_int_equal(fx->refused_count, delivery);
    assert_int_equal(fx->last_refused_reason, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
    pump(fx, 40);
    assert_int_equal((int)fx->log.op_count, 0);
    assert_int_equal(fx->state_event_count, 0);
    assert_false(fx->su._internal.have_request);
    assert_false(fx->log.have_persist);
    assert_int_equal(fx->chan.report_count, 0);
  }
}

/* An oversized id does not disturb the workflow already running. */
static void an_oversized_workflow_id_leaves_the_active_workflow(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  char id[AZ_IOT_SU_WORKFLOW_ID_SIZE + 2];
  memset(id, 'w', sizeof(id) - 1);
  id[sizeof(id) - 1] = '\0';
  inject_patch(fx, build_patch(id));
  assert_int_equal(fx->refused_count, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->chan.report_count > 0);
  assert_string_equal(fx->chan.last_workflow_id, "51552a54-765e-419f-892a-c822549b6f38");
}

/* The limit applies to the decoded id: one of exactly AZ_IOT_SU_WORKFLOW_ID_SIZE
 * bytes, even when escaped longer on the wire, runs and is reported in full. */
static void a_workflow_id_at_the_limit_is_reported_in_full(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  /* Wire form: "\/" then SIZE-1 'w'; decoded: "/" then SIZE-1 'w'. */
  char wire[AZ_IOT_SU_WORKFLOW_ID_SIZE + 2];
  wire[0] = '\\';
  wire[1] = '/';
  memset(&wire[2], 'w', AZ_IOT_SU_WORKFLOW_ID_SIZE - 1);
  wire[sizeof(wire) - 1] = '\0';
  char decoded[AZ_IOT_SU_WORKFLOW_ID_SIZE + 1];
  decoded[0] = '/';
  memset(&decoded[1], 'w', AZ_IOT_SU_WORKFLOW_ID_SIZE - 1);
  decoded[sizeof(decoded) - 1] = '\0';

  inject_patch(fx, build_patch(wire));
  pump(fx, 40);
  assert_int_equal(fx->refused_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->chan.report_count > 0);
  assert_int_equal(strlen(fx->chan.last_workflow_id), AZ_IOT_SU_WORKFLOW_ID_SIZE);
  assert_string_equal(fx->chan.last_workflow_id, decoded);
}

/* Counts DEBUG and TRACE "su" lines containing `needle` and a JSON body. */
typedef struct
{
  const char* needle;
  int debug_count;
  int trace_count;
} su_level_log_capture;

static void su_level_log_sink(
    void* user_ctx,
    az_iot_log_level level,
    const char* component,
    const char* file,
    int line,
    const char* msg)
{
  su_level_log_capture* cap = (su_level_log_capture*)user_ctx;
  (void)file;
  (void)line;
  /* A body is JSON, so a line carrying one has a '{'. */
  if (strcmp(component, AZ_IOT_LOG_COMPONENT_SU) != 0 || strstr(msg, cap->needle) == NULL
      || strchr(msg, '{') == NULL)
  {
    return;
  }
  cap->debug_count += level == AZ_IOT_LOG_LEVEL_DEBUG ? 1 : 0;
  cap->trace_count += level == AZ_IOT_LOG_LEVEL_TRACE ? 1 : 0;
}

/* --- Manifest limits (AZ_IOT_SU_MAX_*) ------------------------------------ */

/** @brief Shape of a payload built by manifest_limits_patch(). */
typedef struct
{
  int step_count;
  int file_count; /* in the manifest `files` map; fileUrls lists at most AZ_IOT_SU_MAX_FILE_COUNT */
  int first_step_file_count; /* ids f00, f01, ... listed by step 0; other steps list one file */
  int hash_count; /* per file; the first is the fixture's sha256 */
  const char* file_extra; /* appended to each file object when not NULL */
} manifest_shape;

static size_t append_text(char* buffer, size_t capacity, size_t used, const char* text)
{
  size_t length = strlen(text);
  assert_true(used + length < capacity);
  memcpy(buffer + used, text, length + 1);
  return used + length;
}

/* Wrap @p manifest (unescaped JSON) in a signed payload for @p workflow_id with the fileUrls
 * members @p file_urls. Returns a static buffer, valid until it is called again. */
static const char* signed_patch_for_manifest(
    const char* workflow_id,
    const char* manifest,
    const char* file_urls)
{
  static char patch[SU_TEST_PATCH_SIZE];
  char item[160];
  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));
  (void)snprintf(item, sizeof(item), "{\"workflowId\":\"%s\",\"updateManifest\":\"", workflow_id);
  size_t used = append_text(patch, sizeof(patch), 0, item);
  for (const char* c = manifest; *c != '\0'; ++c)
  {
    char one[2];
    one[0] = *c;
    one[1] = '\0';
    used = append_text(patch, sizeof(patch), used, *c == '"' ? "\\\"" : one);
  }
  used = append_text(patch, sizeof(patch), used, "\",\"updateManifestSignature\":\"");
  used = append_text(patch, sizeof(patch), used, jws);
  used = append_text(patch, sizeof(patch), used, "\",\"fileUrls\":{");
  used = append_text(patch, sizeof(patch), used, file_urls);
  (void)append_text(patch, sizeof(patch), used, "}}");
  return patch;
}

/* Build a signed payload whose manifest has the given shape. Returns a static buffer, valid
 * until the next call. */
static const char* manifest_limits_patch(const char* workflow_id, manifest_shape shape)
{
  static char manifest[8192];
  char item[160];
  size_t used = append_text(
      manifest,
      sizeof(manifest),
      0,
      "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
      "\"version\":\"1.1\"},\"compatibility\":[{\"deviceManufacturer\":\"Contoso\","
      "\"deviceModel\":\"Foobar\"}],\"instructions\":{\"steps\":[");
  for (int step = 0; step < shape.step_count; ++step)
  {
    used = append_text(
        manifest,
        sizeof(manifest),
        used,
        step == 0 ? "{\"handler\":\"microsoft/swupdate:1\",\"files\":["
                  : ",{\"handler\":\"microsoft/swupdate:1\",\"files\":[");
    int listed = step == 0 ? shape.first_step_file_count : 1;
    for (int i = 0; i < listed; ++i)
    {
      int file = step == 0 ? i : step % shape.file_count;
      (void)snprintf(item, sizeof(item), "%s\"f%02d\"", i == 0 ? "" : ",", file);
      used = append_text(manifest, sizeof(manifest), used, item);
    }
    (void)snprintf(
        item, sizeof(item), "],\"handlerProperties\":{\"installedCriteria\":\"%d\"}}", step);
    used = append_text(manifest, sizeof(manifest), used, item);
  }
  used = append_text(manifest, sizeof(manifest), used, "]},\"files\":{");
  for (int file = 0; file < shape.file_count; ++file)
  {
    (void)snprintf(
        item,
        sizeof(item),
        "%s\"f%02d\":{\"fileName\":\"payload-%02d.bin\",\"sizeInBytes\":64,\"hashes\":{"
        "\"sha256\":\"" SU_TEST_FILE_HASH_B64 "\"",
        file == 0 ? "" : ",",
        file,
        file);
    used = append_text(manifest, sizeof(manifest), used, item);
    for (int hash = 1; hash < shape.hash_count; ++hash)
    {
      (void)snprintf(item, sizeof(item), ",\"sha%d\":\"AAAA\"", 384 + hash);
      used = append_text(manifest, sizeof(manifest), used, item);
    }
    used = append_text(manifest, sizeof(manifest), used, "}");
    if (shape.file_extra != NULL)
    {
      used = append_text(manifest, sizeof(manifest), used, shape.file_extra);
    }
    used = append_text(manifest, sizeof(manifest), used, "}");
  }
  used = append_text(
      manifest, sizeof(manifest), used, "},\"createdDateTime\":\"2022-07-07T03:02:48.8449038Z\"}");

  char file_urls[1024];
  used = 0;
  file_urls[0] = '\0';
  int url_count
      = shape.file_count < AZ_IOT_SU_MAX_FILE_COUNT ? shape.file_count : AZ_IOT_SU_MAX_FILE_COUNT;
  for (int file = 0; file < url_count; ++file)
  {
    (void)snprintf(
        item,
        sizeof(item),
        "%s\"f%02d\":\"http://example.com/payload-%02d.bin\"",
        file == 0 ? "" : ",",
        file,
        file);
    used = append_text(file_urls, sizeof(file_urls), used, item);
  }
  return signed_patch_for_manifest(workflow_id, manifest, file_urls);
}

/* The largest manifest the limits allow, by default the Device Update limits (10 steps,
 * 10 files, all 10 in one step), installs every step and reports each. */
static void update_at_the_manifest_limits_installs_every_step(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const manifest_shape shape = { .step_count = AZ_IOT_SU_MAX_STEP_COUNT,
                                 .file_count = AZ_IOT_SU_MAX_FILE_COUNT,
                                 .first_step_file_count = AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP,
                                 .hash_count = 1 };

  inject_patch(fx, manifest_limits_patch("at-the-limits", shape));
  pump(fx, 400);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.step_results_count, AZ_IOT_SU_MAX_STEP_COUNT);
  for (int32_t i = 0; i < AZ_IOT_SU_MAX_STEP_COUNT; ++i)
  {
    assert_int_equal(fx->chan.last_report.step_results[i].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  }
  assert_int_equal((int)count_ops(&fx->log, OP_INSTALL), AZ_IOT_SU_MAX_STEP_COUNT);
  assert_int_equal(
      fx->log.download_calls, AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP + AZ_IOT_SU_MAX_STEP_COUNT - 1);

  /* The public parser yields the same layout: the field after every array is intact. */
  az_iot_su_client_update_request request;
  az_iot_su_client_update_manifest manifest;
  assert_int_equal(
      parse_with_roots(
          &fx->log,
          manifest_limits_patch("at-the-limits", shape),
          k_root_keys,
          1,
          &request,
          &manifest),
      AZ_IOT_OK);
  assert_int_equal(manifest.instructions.steps_count, AZ_IOT_SU_MAX_STEP_COUNT);
  assert_int_equal(manifest.instructions.steps[0].files_count, AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP);
  assert_int_equal(manifest.files_count, AZ_IOT_SU_MAX_FILE_COUNT);
  assert_int_equal(request.file_urls_count, AZ_IOT_SU_MAX_FILE_COUNT);
  assert_true(az_span_is_content_equal(
      manifest.create_date_time, AZ_SPAN_FROM_STR("2022-07-07T03:02:48.8449038Z")));
}

/* A manifest one over any limit fails before anything is downloaded, is reported failed, and
 * logs the limit; the public parser refuses it with AZ_IOT_ERR_NOT_ENOUGH_SPACE. */
static void update_over_a_manifest_limit_fails_before_download(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  const struct
  {
    manifest_shape shape;
    const char* logged;
  } cases[] = {
    { { AZ_IOT_SU_MAX_STEP_COUNT + 1, AZ_IOT_SU_MAX_FILE_COUNT, 1, 1, NULL },
      "AZ_IOT_SU_MAX_STEP_COUNT" },
    { { 1, AZ_IOT_SU_MAX_FILE_COUNT + 1, 1, 1, NULL }, "AZ_IOT_SU_MAX_FILE_COUNT is" },
    { { 1, AZ_IOT_SU_MAX_FILE_COUNT, AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP + 1, 1, NULL },
      "AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP" },
    { { 1, 1, 1, AZ_IOT_SU_MAX_FILE_HASH_COUNT + 1, NULL }, "hashes" },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    char workflow_id[32];
    (void)snprintf(workflow_id, sizeof(workflow_id), "over-the-limits-%u", (unsigned)i);
    int reports = fx->chan.report_count;

    su_error_log_capture cap = { .needle = cases[i].logged, .count = 0 };
    az_iot_log_sink sink
        = { .sink = su_error_log_sink, .user_ctx = &cap, .min_level = AZ_IOT_LOG_LEVEL_ERROR };
    az_iot_log_set_global_sink(&sink);
    inject_patch(fx, manifest_limits_patch(workflow_id, cases[i].shape));
    pump(fx, 60);
    az_iot_log_set_global_sink(NULL);

    assert_int_equal(cap.count, 1);
    assert_true(fx->chan.report_count > reports);
    assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
    assert_string_equal(fx->chan.last_workflow_id, workflow_id);
    assert_int_equal(fx->log.download_calls, 0);
    assert_int_equal((int)count_ops(&fx->log, OP_IS_INSTALLED), 0);

    az_iot_su_client_update_request request;
    az_iot_su_client_update_manifest manifest;
    assert_int_equal(
        parse_with_roots(
            &fx->log,
            manifest_limits_patch(workflow_id, cases[i].shape),
            k_root_keys,
            1,
            &request,
            &manifest),
        AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  }
}

/* A file mimeType that is not a string makes the manifest malformed: it fails before
 * download. */
static void manifest_with_a_non_string_mime_type_fails_before_download(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const manifest_shape shape
      = { .step_count = 1,
          .file_count = 1,
          .first_step_file_count = 1,
          .hash_count = 1,
          .file_extra
          = ",\"mimeType\":{\"hashes\":{\"sha256\":\"a\",\"sha384\":\"b\",\"sha512\":\"c\"}}" };

  inject_patch(fx, manifest_limits_patch("non-string-mime-type", shape));
  pump(fx, 60);

  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_workflow_id, "non-string-mime-type");
  assert_int_equal(fx->log.download_calls, 0);

  az_iot_su_client_update_request request;
  az_iot_su_client_update_manifest manifest;
  assert_int_equal(
      parse_with_roots(
          &fx->log,
          manifest_limits_patch("non-string-mime-type", shape),
          k_root_keys,
          1,
          &request,
          &manifest),
      AZ_IOT_ERR_INVALID_ARG);
}

/* A file carrying delta members (properties, relatedFiles, downloadHandler) installs. */
static void manifest_with_delta_file_members_installs(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const manifest_shape shape
      = { .step_count = 1,
          .file_count = 1,
          .first_step_file_count = 1,
          .hash_count = 1,
          .file_extra = ",\"properties\":{\"k\":\"v\"},\"relatedFiles\":{\"d\":{\"fileName\":"
                        "\"d.delta\",\"sizeInBytes\":8,\"hashes\":{\"sha256\":\"AAAA\"},"
                        "\"properties\":{\"microsoft.sourceFileHash\":\"AAAA\"}}},"
                        "\"downloadHandler\":{\"id\":\"microsoft/delta:1\"}" };

  inject_patch(fx, manifest_limits_patch("delta-file-members", shape));
  pump(fx, 60);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->log.download_calls, 1);
}

/** @brief A manifest whose second step is a `reference` step (to file f01). */
#define SU_TEST_REFERENCE_STEP_MANIFEST                                                    \
  "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\"," \
  "\"version\":\"1.1\"},\"instructions\":{\"steps\":["                                     \
  "{\"handler\":\"microsoft/swupdate:1\",\"files\":[\"f00\"]},"                            \
  "{\"type\":\"reference\",\"detachedManifestFileId\":\"f01\"}]},\"files\":{"              \
  "\"f00\":{\"fileName\":\"payload-00.bin\",\"sizeInBytes\":64,"                           \
  "\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64 "\"}},"                                \
  "\"f01\":{\"fileName\":\"leaf.importmanifest.json\",\"sizeInBytes\":64,"                 \
  "\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64 "\"}}}}"

/** @brief A manifest the client does not support, and how it is refused. */
typedef struct
{
  const char* workflow_id;
  const char* manifest; /* unescaped JSON */
  const char* file_urls; /* fileUrls members */
  uint32_t manifest_error; /* AZ_IOT_SU_MANIFEST_ERROR_* reported */
  az_iot_result failed_reason; /* reason of the FAILED event */
  az_iot_result parse_result; /* of az_iot_su_parse_update_request() */
} unsupported_manifest;

/** @brief 160 characters of an update version. */
#define SU_TEST_VERSION_160                                                                    \
  "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789" \
  "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

/* A manifest without steps, one whose second step is a reference step, after a step that would
 * install, and one whose updateId takes AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE + 1 bytes (7 + 6 + 177
 * characters and 3 NULs), so it could not be reported installed. */
static const unsupported_manifest k_unsupported_manifests[] = {
  { "update-id-too-large",
    "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
    "\"version\":\"" SU_TEST_VERSION_160 "0123456789abcdef0\"},\"instructions\":{\"steps\":["
    "{\"handler\":\"microsoft/swupdate:1\",\"files\":[\"f00\"]}]},\"files\":{\"f00\":{"
    "\"fileName\":\"payload-00.bin\",\"sizeInBytes\":64,"
    "\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64 "\"}}}}",
    "\"f00\":\"http://example.com/payload-00.bin\"",
    AZ_IOT_SU_MANIFEST_ERROR_UPDATE_ID_TOO_LARGE,
    AZ_IOT_ERR_NOT_ENOUGH_SPACE,
    AZ_IOT_ERR_NOT_ENOUGH_SPACE },
  { "no-steps",
    "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
    "\"version\":\"1.1\"},\"instructions\":{\"steps\":[]},\"files\":{\"f00\":{"
    "\"fileName\":\"payload-00.bin\",\"sizeInBytes\":64,"
    "\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64 "\"}}}}",
    "\"f00\":\"http://example.com/payload-00.bin\"",
    AZ_IOT_SU_MANIFEST_ERROR_NO_STEPS,
    AZ_IOT_ERR_PROTOCOL,
    AZ_IOT_ERR_INVALID_ARG },
  { "reference-step",
    SU_TEST_REFERENCE_STEP_MANIFEST,
    "\"f00\":\"http://example.com/payload-00.bin\",\"f01\":\"http://example.com/leaf.json\"",
    AZ_IOT_SU_MANIFEST_ERROR_REFERENCE_STEP,
    AZ_IOT_ERR_NOT_SUPPORTED,
    AZ_IOT_ERR_NOT_SUPPORTED },
};

/* A verified manifest the managed client does not support fails before any hook runs, reported
 * with its sub-code; a normal manifest still installs. */
static void unsupported_manifest_fails_before_any_hook(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  for (size_t i = 0; i < sizeof(k_unsupported_manifests) / sizeof(k_unsupported_manifests[0]); ++i)
  {
    const unsupported_manifest* c = &k_unsupported_manifests[i];
    int failed_before = fx->failed_count;
    inject_patch(fx, signed_patch_for_manifest(c->workflow_id, c->manifest, c->file_urls));
    pump(fx, 60);

    int32_t expected
        = (int32_t)AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_MANIFEST, c->manifest_error);
    assert_nothing_downloaded_or_installed(fx);
    assert_int_equal((int)count_ops(&fx->log, OP_IS_INSTALLED), 0);
    assert_string_equal(fx->chan.last_workflow_id, c->workflow_id);
    assert_int_equal(fx->chan.last_report.step_results_count, 1);
    assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, expected);
    assert_int_equal(fx->failed_count, failed_before + 1);
    assert_int_equal(fx->last_failed_reason, c->failed_reason);
    assert_int_equal(fx->last_failed_extended, expected);
  }

  const manifest_shape shape
      = { .step_count = 1, .file_count = 1, .first_step_file_count = 1, .hash_count = 1 };
  inject_patch(fx, manifest_limits_patch("supported", shape));
  pump(fx, 60);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal((int)count_ops(&fx->log, OP_INSTALL), 1);
}

/* --- Detached (mini) manifests --------------------------------------------------------------- */

/* Id of the detached manifest file in the test mini manifests. */
#define SU_TEST_DETACHED_FILE_ID "fMini"
/* What the mock SHA-256 hashes a detached manifest file to (it starts with '{'). */
#define SU_TEST_DETACHED_FILE_HASH_B64 "q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s="
/* fileUrls member of the detached manifest file. */
#define SU_TEST_DETACHED_FILE_URL \
  "\"" SU_TEST_DETACHED_FILE_ID "\":\"http://example.com/manifest.json\""
/* Download URL of each file of k_detached_full_manifest, after the detached file's. */
#define SU_TEST_DETACHED_STEP_URLS \
  "\"f01\":\"http://example.com/payload-01.bin\",\"f00\":\"http://example.com/payload-00.bin\""

/* A full manifest of two steps, with escaped and multibyte (UTF-8 and \u) text. */
static const char k_detached_full_manifest[]
    = "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
      "\"version\":\"1.1\"},\"compatibility\":[{\"deviceManufacturer\":\"Contoso\","
      "\"deviceModel\":\"Foobar\"}],\"description\":\"quote \\\" backslash \\\\ "
      "e-acute \xc3\xa9 \\u00e9\",\"instructions\":{\"steps\":["
      "{\"handler\":\"microsoft/swupdate:1\",\"files\":[\"f00\"]},"
      "{\"handler\":\"microsoft/swupdate:1\",\"files\":[\"f01\"]}]},\"files\":{"
      "\"f00\":{\"fileName\":\"payload-00.bin\",\"sizeInBytes\":64,"
      "\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64 "\"}},"
      "\"f01\":{\"fileName\":\"payload-01.bin\",\"sizeInBytes\":64,"
      "\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64 "\"}}},"
      "\"createdDateTime\":\"2026-11-01T00:00:00Z\"}";

/** @brief How a test mini manifest and its detached manifest file differ from a valid pair. */
typedef struct
{
  const char* full_manifest; /* unescaped; NULL: k_detached_full_manifest */
  const char* detached_file; /* the whole file; NULL: the wrapper of full_manifest */
  const char* mini_files; /* `files` members of the mini; NULL: the detached file's entry */
  const char* file_urls; /* fileUrls members; NULL: the detached file's and the steps' */
  const char* version; /* updateId version of the mini; NULL: "1.1" */
  const char* sha256; /* hash of the detached file; NULL: SU_TEST_DETACHED_FILE_HASH_B64 */
  int size_delta; /* added to the detached file's size in the mini */
  const char* retry_timestamp; /* the payload's retryTimestamp; NULL: none */
} detached_manifest_case;

/** @brief The detached manifest file read_file_fn serves; valid until the next build. */
static char g_detached_file[16384];

/**
 * @brief Build a signed payload with a mini manifest per @p c, and have fx's read_file_fn serve
 * its detached manifest file.
 *
 * @return A static buffer, valid until the next call.
 */
static const char* detached_manifest_patch(
    fixture* fx,
    const char* workflow_id,
    const detached_manifest_case* c)
{
  size_t used = 0;
  if (c->detached_file != NULL)
  {
    used = append_text(g_detached_file, sizeof(g_detached_file), 0, c->detached_file);
  }
  else
  {
    const char* full = (c->full_manifest != NULL) ? c->full_manifest : k_detached_full_manifest;
    used = append_text(g_detached_file, sizeof(g_detached_file), 0, "{\"updateManifest\":\"");
    for (const char* at = full; *at != '\0'; ++at)
    {
      char one[3] = { '\\', *at, '\0' };
      used = append_text(
          g_detached_file,
          sizeof(g_detached_file),
          used,
          (*at == '"' || *at == '\\') ? one : one + 1);
    }
    used = append_text(g_detached_file, sizeof(g_detached_file), used, "\"}");
  }
  fx->log.detached_file_content = g_detached_file;
  copy_str(fx->log.detached_file_id, sizeof(fx->log.detached_file_id), SU_TEST_DETACHED_FILE_ID);

  char entry[256];
  (void)snprintf(
      entry,
      sizeof(entry),
      "\"" SU_TEST_DETACHED_FILE_ID "\":{\"fileName\":\"contoso.foobar.1.1.updatemanifest.json\","
      "\"sizeInBytes\":%d,\"hashes\":{\"sha256\":\"%s\"}}",
      (int)used + c->size_delta,
      (c->sha256 != NULL) ? c->sha256 : SU_TEST_DETACHED_FILE_HASH_B64);
  static char mini[1024];
  (void)snprintf(
      mini,
      sizeof(mini),
      "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
      "\"version\":\"%s\"},\"detachedManifestFileId\":\"" SU_TEST_DETACHED_FILE_ID "\","
      "\"files\":{%s},\"createdDateTime\":\"2026-11-01T00:00:00Z\"}",
      (c->version != NULL) ? c->version : "1.1",
      (c->mini_files != NULL) ? c->mini_files : entry);
  const char* patch = signed_patch_for_manifest(
      workflow_id,
      mini,
      (c->file_urls != NULL) ? c->file_urls
                             : SU_TEST_DETACHED_FILE_URL "," SU_TEST_DETACHED_STEP_URLS);
  if (c->retry_timestamp == NULL)
  {
    return patch;
  }
  static char retried[SU_TEST_PATCH_SIZE];
  int written = snprintf(
      retried, sizeof(retried), "{\"retryTimestamp\":\"%s\",%s", c->retry_timestamp, patch + 1);
  assert_true(written > 0 && (size_t)written < sizeof(retried));
  return retried;
}

/** @brief Count the downloads of @p file_id. */
static int count_downloads_of(const fixture* fx, const char* file_id)
{
  int count = 0;
  for (int i = 0; i < fx->log.download_calls && i < MAX_OPS; ++i)
  {
    count += (strcmp(fx->log.download_file_ids[i], file_id) == 0) ? 1 : 0;
  }
  return count;
}

/* A mini manifest's detached manifest file is downloaded (IN_PROGRESS first), read back and
 * verified; the steps of the full manifest it carries then run and are reported, with URLs
 * found by file id, not by order. */
static void a_mini_manifest_installs_its_full_manifest(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const detached_manifest_case c = { 0 };
  fx->log.download_in_progress = 1;
  inject_patch(fx, detached_manifest_patch(fx, "mini-ok", &c));
  pump(fx, 80);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "mini-ok");
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  assert_int_equal(fx->log.download_calls, 4);
  assert_string_equal(fx->log.download_file_ids[0], SU_TEST_DETACHED_FILE_ID);
  assert_string_equal(fx->log.download_file_ids[1], SU_TEST_DETACHED_FILE_ID);
  assert_string_equal(fx->log.download_urls[1], "http://example.com/manifest.json");
  assert_string_equal(fx->log.download_file_ids[2], "f00");
  assert_string_equal(fx->log.download_urls[2], "http://example.com/payload-00.bin");
  assert_string_equal(fx->log.download_file_ids[3], "f01");
  assert_int_equal((int)count_ops(&fx->log, OP_IS_INSTALLED), 1);
  assert_int_equal((int)count_ops(&fx->log, OP_INSTALL), 2);
  assert_int_equal((int)count_ops(&fx->log, OP_APPLY), 2);
}

/* The detached manifest file is stored after the request: one exactly the size of the space
 * left by az_iot_su_limits::max_update_size fits, one byte more does not. */
static void a_detached_manifest_file_must_fit_after_the_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  const detached_manifest_case c = { 0 };
  const char* patch = detached_manifest_patch(fx, "mini-fit", &c);
  size_t needed = strlen(patch) + strlen(g_detached_file);

  for (size_t spare = 0; spare < 2; ++spare)
  {
    az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
    az_iot_su_client_deinit(&fx->su);
    az_iot_su_limits limits = az_iot_su_limits_default();
    limits.max_update_size = needed - 1u + spare;
    init_fixture_client_with_limits(fx, &hooks, &limits);
    assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
    fx->log.download_calls = 0;
    fx->log.op_count = 0;
    inject_patch(fx, detached_manifest_patch(fx, spare ? "mini-fit" : "mini-big", &c));
    pump(fx, 80);
    if (spare == 0)
    {
      int32_t expected = (int32_t)AZ_IOT_SU_EXTENDED_RESULT(
          AZ_IOT_SU_FACILITY_MANIFEST, AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_TOO_LARGE);
      assert_nothing_downloaded_or_installed(fx);
      assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, expected);
      assert_int_equal(fx->last_failed_reason, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
    }
    else
    {
      assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
      assert_int_equal(fx->chan.last_report.step_results_count, 2);
    }
  }
}

/** @brief A mini manifest or detached manifest file that fails, and how. */
typedef struct
{
  const char* name;
  detached_manifest_case shape;
  bool no_reader; /* read_file_fn is NULL */
  bool download_fails; /* download_fn fails for the detached file */
  bool read_fails; /* read_file_fn fails for the detached file */
  uint32_t facility;
  uint32_t code;
  az_iot_result failed_reason;
  int downloads; /* download_fn calls */
} detached_manifest_failure;

/* Each check of a mini manifest and its detached manifest file fails the workflow with its own
 * sub-code before any step runs. */
static void a_bad_mini_manifest_fails_before_any_step(void** state)
{
  static const char nested_full[]
      = "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
        "\"version\":\"1.1\"},\"detachedManifestFileId\":\"f00\",\"files\":{\"f00\":{"
        "\"fileName\":\"m.json\",\"sizeInBytes\":64,\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64
        "\"}}}}";
  static const char no_steps_full[]
      = "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
        "\"version\":\"1.1\"},\"instructions\":{\"steps\":[]},\"files\":{}}";
  static const char other_entry[]
      = "\"fOther\":{\"fileName\":\"m.json\",\"sizeInBytes\":10,\"hashes\":{\"sha256\":"
        "\"" SU_TEST_DETACHED_FILE_HASH_B64 "\"}}";
  static const char two_entries[]
      = "\"" SU_TEST_DETACHED_FILE_ID "\":{\"fileName\":\"m.json\",\"sizeInBytes\":10,\"hashes\":{"
        "\"sha256\":\"" SU_TEST_DETACHED_FILE_HASH_B64 "\"}},\"fOther\":{\"fileName\":\"o.json\","
        "\"sizeInBytes\":10,\"hashes\":{\"sha256\":\"" SU_TEST_DETACHED_FILE_HASH_B64 "\"}}";
  const detached_manifest_failure cases[] = {
    { "no-entry",
      { .mini_files = "" },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_ENTRY,
      AZ_IOT_ERR_PROTOCOL,
      0 },
    { "two-entries",
      { .mini_files = two_entries },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_ENTRY,
      AZ_IOT_ERR_PROTOCOL,
      0 },
    { "other-entry",
      { .mini_files = other_entry },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_ENTRY,
      AZ_IOT_ERR_PROTOCOL,
      0 },
    { "no-url",
      { .file_urls = SU_TEST_DETACHED_STEP_URLS },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_URL,
      AZ_IOT_ERR_PROTOCOL,
      0 },
    { "no-reader",
      { 0 },
      true,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_NO_READER,
      AZ_IOT_ERR_NOT_SUPPORTED,
      0 },
    { "download-fails",
      { 0 },
      false,
      true,
      false,
      AZ_IOT_SU_FACILITY_DOWNLOAD,
      (uint32_t)AZ_IOT_SU_RESULT_FAILURE,
      AZ_IOT_ERR_INTERNAL,
      1 },
    { "read-fails",
      { 0 },
      false,
      false,
      true,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_READ,
      AZ_IOT_ERR_INTERNAL,
      1 },
    { "hash",
      { .sha256 = SU_TEST_FILE_HASH_B64 },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_HASH,
      AZ_IOT_ERR_AUTH,
      1 },
    { "shorter",
      { .size_delta = 1 },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_HASH,
      AZ_IOT_ERR_AUTH,
      1 },
    { "longer",
      { .size_delta = -1 },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_HASH,
      AZ_IOT_ERR_AUTH,
      1 },
    { "wrapper",
      { .detached_file = "{\"manifest\":\"{}\"}" },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_INVALID,
      AZ_IOT_ERR_PROTOCOL,
      1 },
    { "update-id",
      { .version = "1.2" },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_UPDATE_ID,
      AZ_IOT_ERR_PROTOCOL,
      1 },
    { "nested",
      { .full_manifest = nested_full },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_NESTED,
      AZ_IOT_ERR_PROTOCOL,
      1 },
    { "no-steps",
      { .full_manifest = no_steps_full },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_NO_STEPS,
      AZ_IOT_ERR_PROTOCOL,
      1 },
    { "reference-step",
      { .full_manifest = SU_TEST_REFERENCE_STEP_MANIFEST },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_REFERENCE_STEP,
      AZ_IOT_ERR_NOT_SUPPORTED,
      1 },
    /* A full manifest step file with no URL is an unusable full manifest. */
    { "no-step-file-url",
      { .file_urls = SU_TEST_DETACHED_FILE_URL ",\"f00\":\"http://example.com/payload-00.bin\"" },
      false,
      false,
      false,
      AZ_IOT_SU_FACILITY_MANIFEST,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_INVALID,
      AZ_IOT_ERR_PROTOCOL,
      1 },
  };
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  az_iot_su_platform_hooks hooks = fx->su._internal.hooks;

  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    const detached_manifest_failure* c = &cases[i];
    fx->su._internal.hooks.read_file_fn = c->no_reader ? NULL : hooks.read_file_fn;
    copy_str(
        fx->log.download_fail_id,
        sizeof(fx->log.download_fail_id),
        c->download_fails ? SU_TEST_DETACHED_FILE_ID : "");
    fx->log.detached_file_read_fails = c->read_fails;
    fx->log.download_calls = 0;
    fx->log.op_count = 0;
    int failed_before = fx->failed_count;
    inject_patch(fx, detached_manifest_patch(fx, c->name, &c->shape));
    pump(fx, 60);

    int32_t expected = (int32_t)AZ_IOT_SU_EXTENDED_RESULT(c->facility, c->code);
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
    assert_string_equal(fx->chan.last_workflow_id, c->name);
    assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
    assert_int_equal(fx->chan.last_report.step_results_count, 1);
    assert_int_equal(fx->chan.last_report.step_results[0].extended_result_code, expected);
    assert_int_equal(fx->failed_count, failed_before + 1);
    assert_int_equal(fx->last_failed_reason, c->failed_reason);
    assert_int_equal(fx->log.download_calls, c->downloads);
    assert_int_equal((int)count_ops(&fx->log, OP_IS_INSTALLED), 0);
    assert_int_equal((int)count_ops(&fx->log, OP_BACKUP), 0);
    assert_int_equal((int)count_ops(&fx->log, OP_INSTALL), 0);
  }
}

/* After a reboot at install, a mini manifest's workflow resumes from the full manifest stored in
 * the record: the detached manifest file is not downloaded or read again. */
static void a_mini_manifest_resumes_from_its_stored_full_manifest(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const detached_manifest_case c = { 0 };
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, detached_manifest_patch(fx, "mini-reboot", &c));
  pump_to_checkpoint(fx);
  const uint8_t* b = fx->log.persist_blob;
  assert_int_equal(b[4], SU_TEST_PERSIST_VERSION);
  assert_int_equal(blob_u32(&b[44]), strlen(k_detached_full_manifest));
  assert_memory_equal(
      &b[SU_TEST_PERSIST_HEADER_SIZE + blob_u32(&b[40])],
      k_detached_full_manifest,
      strlen(k_detached_full_manifest));
  assert_int_equal(count_downloads_of(fx, SU_TEST_DETACHED_FILE_ID), 1);

  reboot_client(fx);
  fx->log.detached_file_content = NULL;
  fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
  fx->log.download_calls = 0;
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_int_equal(fx->su._internal.current_manifest.instructions.steps_count, 2);
  pump(fx, 80);

  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "mini-reboot");
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  assert_int_equal(fx->log.download_calls, 1);
  assert_string_equal(fx->log.download_file_ids[0], "f01");
}

/* A record past verification that holds a mini manifest without its full manifest can never be
 * resumed: it is refused and retired. */
static void a_mini_manifest_record_without_its_full_manifest_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const detached_manifest_case c = { 0 };
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, detached_manifest_patch(fx, "mini-lost", &c));
  pump_to_checkpoint(fx);
  uint8_t* b = fx->log.persist_blob;
  blob_put_u32(&b[40], 0u);
  blob_put_u32(&b[44], 0u);
  blob_reseal(b, fx->log.persist_len);

  reboot_client(fx);
  fx->log.download_calls = 0;
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->log.download_calls, 0);
  assert_false(fx->log.have_persist);
}

/* A new workflow replaces one whose detached manifest file is still downloading. */
static void a_new_workflow_replaces_one_fetching_its_full_manifest(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const detached_manifest_case c = { 0 };
  fx->log.download_in_progress = 1000;
  inject_patch(fx, detached_manifest_patch(fx, "mini-replaced", &c));
  for (int i = 0; i < 6; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_VERIFYING_MANIFEST);
  assert_true(fx->log.download_calls > 0);
  assert_int_equal(count_downloads_of(fx, SU_TEST_DETACHED_FILE_ID), fx->log.download_calls);

  fx->log.download_in_progress = 0;
  fx->log.download_calls = 0;
  inject_patch(fx, signed_patch());
  pump(fx, 60);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_not_equal(fx->chan.last_workflow_id, "mini-replaced");
  assert_true(fx->log.download_calls > 0);
  assert_int_equal(count_downloads_of(fx, SU_TEST_DETACHED_FILE_ID), 0);
  assert_int_equal(fx->su._internal.current_manifest.instructions.steps_count, 0);
}

/** @brief Run the workflow until its full manifest is fetched and verified. */
static void pump_past_full_manifest_fetch(fixture* fx)
{
  for (int i = 0; i < 40; ++i)
  {
    az_iot_su_state state = az_iot_su_client_get_state(&fx->su);
    if (state != AZ_IOT_SU_STATE_MANIFEST_RECEIVED && state != AZ_IOT_SU_STATE_VERIFYING_MANIFEST)
    {
      break;
    }
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_true(az_span_size(fx->su._internal.full_manifest_text) > 0);
}

/** @brief k_detached_full_manifest is stored right after the request of @p request_len bytes. */
static void assert_full_manifest_stored_after_request(const fixture* fx, size_t request_len)
{
  static const char wrapper[] = "{\"updateManifest\":\"";
  az_span full = fx->su._internal.full_manifest_text;
  assert_int_equal(fx->su._internal.request_len, request_len + strlen(g_detached_file));
  assert_ptr_equal(
      az_span_ptr(full), fx->su._internal.request_buffer + request_len + sizeof(wrapper) - 1u);
  assert_int_equal(az_span_size(full), strlen(k_detached_full_manifest));
  assert_memory_equal(
      az_span_ptr(full), k_detached_full_manifest, strlen(k_detached_full_manifest));
}

/* A mini manifest whose full manifest is a delta update: the detached manifest file is fetched
 * first, then the related file the download handler chose, found by id in a fileUrls ordered
 * unlike `files`; the file is built from it and the full manifest's step is reported. */
static void a_mini_manifest_carries_a_delta_update(void** state)
{
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->delta.chosen_index = 1;
  const char* step_urls = NULL;
  detached_manifest_case c = { 0 };
  c.full_manifest = delta_steps_manifest(1, 1, SU_TEST_DELTA_HANDLER_ID, 2, &step_urls);
  c.file_urls = "\"s0f0r1\":\"http://example.com/s0f0r1\"," SU_TEST_DETACHED_FILE_URL
                ",\"s0f0r0\":\"http://example.com/s0f0r0\",\"s0f0\":\"http://example.com/s0f0\"";
  fx->log.download_in_progress = 1;

  inject_patch(fx, detached_manifest_patch(fx, "mini-delta", &c));
  pump(fx, 80);

  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_string_equal(fx->chan.last_workflow_id, "mini-delta");
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_downloads(fx, SU_TEST_DETACHED_FILE_ID " " SU_TEST_DETACHED_FILE_ID " s0f0r1");
  assert_string_equal(fx->log.download_urls[1], "http://example.com/manifest.json");
  assert_string_equal(fx->log.download_urls[2], "http://example.com/s0f0r1");
  assert_int_equal(fx->delta.choose_calls, 1);
  assert_int_equal(fx->delta.build_calls, 1);
  assert_string_equal(fx->delta.built_file_id, "s0f0");
  assert_string_equal(fx->delta.built_from_id, "s0f0r1");
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  static const op_kind expect[] = {
    OP_DOWNLOAD,
    OP_IS_INSTALLED,
    OP_CHOOSE_RELATED_FILE,
    OP_DOWNLOAD,
    OP_BUILD_FILE_FROM_RELATED,
    OP_BACKUP,
    OP_INSTALL,
    OP_APPLY,
    OP_WORKFLOW_ENDED,
  };
  assert_true(ops_contain_sequence(&fx->log, expect, sizeof(expect) / sizeof(expect[0])));
  assert_int_equal(fx->failed_count, 0);
}

/* A mini manifest whose delta full manifest has AZ_IOT_SU_MAX_FILE_COUNT files and the default
 * max_related_files related files has exactly AZ_IOT_SU_FILE_URL_CAPACITY() URLs with the
 * detached manifest file's, and installs; one URL more is refused and reported FAILED. */
static void a_mini_manifest_delta_update_may_fill_the_file_url_capacity(void** state)
{
  static char file_urls[8192];
  const int related_per_file = AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES / AZ_IOT_SU_MAX_FILE_COUNT;
  assert_int_equal(
      1 + AZ_IOT_SU_MAX_FILE_COUNT * (1 + related_per_file),
      AZ_IOT_SU_FILE_URL_CAPACITY(AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES));
  fixture* fx = (fixture*)*state;
  use_test_download_handler(fx, SU_TEST_DELTA_HANDLER_ID);
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->delta.chosen_index = 1;
  const char* step_urls = NULL;
  detached_manifest_case c = { 0 };
  c.full_manifest = delta_steps_manifest(
      1, AZ_IOT_SU_MAX_FILE_COUNT, SU_TEST_DELTA_HANDLER_ID, related_per_file, &step_urls);
  size_t used = 0;
  SU_TEST_APPEND(file_urls, used, "%s,%s", SU_TEST_DETACHED_FILE_URL, step_urls);
  c.file_urls = file_urls;

  inject_patch(fx, detached_manifest_patch(fx, "mini-delta-full", &c));
  pump(fx, 200);

  assert_succeeded_with_delta_code(fx, 0, 0, "");
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  char expected[512];
  size_t expected_used = 0;
  SU_TEST_APPEND(expected, expected_used, "%s", SU_TEST_DETACHED_FILE_ID);
  for (int f = 0; f < AZ_IOT_SU_MAX_FILE_COUNT; ++f)
  {
    SU_TEST_APPEND(expected, expected_used, " s0f%dr1", f);
  }
  assert_downloads(fx, expected);
  assert_int_equal(fx->delta.build_calls, AZ_IOT_SU_MAX_FILE_COUNT);
  assert_workflow_ended_once(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);

  int refused_before = fx->refused_count;
  fx->log.download_calls = 0;
  SU_TEST_APPEND(file_urls, used, ",\"extra\":\"http://example.com/extra\"");
  inject_patch(fx, detached_manifest_patch(fx, "mini-delta-over", &c));
  pump(fx, 20);
  assert_int_equal(fx->refused_count, refused_before + 1);
  assert_int_equal(fx->last_refused_reason, AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->log.download_calls, 0);
  assert_string_equal(fx->chan.last_workflow_id, "mini-delta-over");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_extended, "b0000001");
}

/* A FAILED mini manifest workflow offered again with a retryTimestamp, once its retry wait is
 * over, fetches and verifies its detached manifest file again and stores its full manifest after
 * the new request, not where the failed attempt left it. */
static void a_failed_mini_manifest_workflow_is_retried(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  detached_manifest_case c = { 0 };
  copy_str(fx->log.download_fail_id, sizeof(fx->log.download_fail_id), "f01");
  inject_patch(fx, detached_manifest_patch(fx, "mini-retry", &c));
  pump(fx, 80);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(count_downloads_of(fx, SU_TEST_DETACHED_FILE_ID), 1);

  fx->log.download_fail_id[0] = '\0';
  fx->log.download_calls = 0;
  fx->log.op_count = 0;
  c.retry_timestamp = "2026-11-02T00:00:00Z";
  const char* retry = detached_manifest_patch(fx, "mini-retry", &c);
  size_t retry_len = strlen(retry);
  inject_patch(fx, retry);
  assert_int_equal(fx->retry_wait_count, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);

  elapse_retry_wait(fx);
  fx->log.download_in_progress = 1;
  inject_patch(fx, retry);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fx->su._internal.request_len, retry_len);
  assert_int_equal(az_span_size(fx->su._internal.full_manifest_text), 0);
  pump_past_full_manifest_fetch(fx);
  assert_full_manifest_stored_after_request(fx, retry_len);
  pump(fx, 80);

  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "mini-retry");
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  assert_downloads(fx, SU_TEST_DETACHED_FILE_ID " " SU_TEST_DETACHED_FILE_ID " f00 f01");
  assert_int_equal(fx->retry_wait_count, 1);
  assert_int_equal(fx->duplicate_count, 0);
}

/* A mini manifest workflow redelivered while it fetches its detached manifest file, and again
 * once it downloads the full manifest's files, is a duplicate: the run goes on, and the full
 * manifest stored after the request is not overwritten. */
static void a_redelivered_mini_manifest_workflow_is_a_duplicate(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  const detached_manifest_case c = { 0 };
  const char* patch = detached_manifest_patch(fx, "mini-duplicate", &c);
  size_t patch_len = strlen(patch);
  fx->log.download_in_progress = 3;
  inject_patch(fx, patch);
  for (int i = 0; i < 10 && fx->log.download_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_VERIFYING_MANIFEST);

  inject_patch(fx, patch);
  assert_int_equal(fx->duplicate_count, 1);
  assert_int_equal(fx->last_duplicate_state, AZ_IOT_SU_STATE_VERIFYING_MANIFEST);
  assert_int_equal(fx->su._internal.request_len, patch_len);
  assert_int_equal(az_span_size(fx->su._internal.full_manifest_text), 0);

  pump_past_full_manifest_fetch(fx);
  fx->log.download_in_progress = 2;
  for (int i = 0; i < 10 && count_downloads_of(fx, "f00") == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_full_manifest_stored_after_request(fx, patch_len);

  inject_patch(fx, patch);
  assert_int_equal(fx->duplicate_count, 2);
  assert_int_equal(fx->last_duplicate_state, AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_full_manifest_stored_after_request(fx, patch_len);
  pump(fx, 80);

  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "mini-duplicate");
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  assert_int_equal(count_downloads_of(fx, SU_TEST_DETACHED_FILE_ID), 4);
  assert_int_equal(count_downloads_of(fx, "f00"), 3);
  assert_int_equal(count_downloads_of(fx, "f01"), 1);
}

/* A reboot while the detached manifest file downloads: no record was stored, so resume has
 * nothing to restore, and the service's redelivery starts the workflow again, which fetches the
 * file anew and succeeds. */
static void a_reboot_while_fetching_the_full_manifest_restarts_the_workflow(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  const detached_manifest_case c = { 0 };
  const char* patch = detached_manifest_patch(fx, "mini-fetch-reboot", &c);
  fx->log.download_in_progress = 1000;
  inject_patch(fx, patch);
  for (int i = 0; i < 6; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_VERIFYING_MANIFEST);
  assert_true(fx->log.download_calls > 0);
  assert_false(fx->log.have_persist);

  reboot_client(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->log.download_in_progress = 0;
  fx->log.download_calls = 0;
  fx->log.op_count = 0;
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);

  inject_patch(fx, patch);
  assert_int_equal(fx->duplicate_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  pump(fx, 80);

  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "mini-fetch-reboot");
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  assert_downloads(fx, SU_TEST_DETACHED_FILE_ID " f00 f01");
  assert_false(fx->log.have_persist);
}

/* The update body carries service-issued download URLs; DEBUG logs only its
 * size, TRACE the body. */
static void update_payload_body_is_logged_only_at_trace(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  su_level_log_capture cap = { .needle = "update payload", .debug_count = 0, .trace_count = 0 };
  az_iot_log_sink sink
      = { .sink = su_level_log_sink, .user_ctx = &cap, .min_level = AZ_IOT_LOG_LEVEL_TRACE };

  az_iot_log_set_global_sink(&sink);
  inject_patch(fx, signed_patch());
  az_iot_log_set_global_sink(NULL);

  assert_int_equal(cap.debug_count, 0);
  assert_int_equal(cap.trace_count, 1);
}

/* A checkpoint written before oversized ids were refused holds the id only in
 * its stored request (the kept-id field is empty). Resuming it continues the
 * install but logs that the workflow cannot be reported. */
static void a_resumed_oversized_workflow_id_is_logged(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  inject_patch(fx, signed_patch());
  pump_to_checkpoint(fx);

  /* Splice an id too long to keep into the stored request. It is the first
   * string, so every later request offset moves by `delta`. */
  static uint8_t old_blob[AZ_IOT_SU_STATE_BLOB_MAX_SIZE(
      AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE,
      AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE,
      AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES)];
  size_t old_len = fx->log.persist_len;
  memcpy(old_blob, fx->log.persist_blob, old_len);
  uint32_t old_req_len = blob_u32(&old_blob[36]);
  uint32_t wf_off = blob_u32(&old_blob[20]);
  uint32_t old_wf_len = blob_u32(&old_blob[24]);

  char id[AZ_IOT_SU_WORKFLOW_ID_SIZE + 2];
  memset(id, 'w', sizeof(id) - 1);
  id[sizeof(id) - 1] = '\0';
  uint32_t delta = (uint32_t)strlen(id) - old_wf_len;
  uint32_t req_len = old_req_len + delta;

  uint8_t* b = fx->log.persist_blob;
  memcpy(b, old_blob, SU_TEST_PERSIST_HEADER_SIZE + wf_off);
  memcpy(&b[SU_TEST_PERSIST_HEADER_SIZE + wf_off], id, strlen(id));
  memcpy(
      &b[SU_TEST_PERSIST_HEADER_SIZE + wf_off + strlen(id)],
      &old_blob[SU_TEST_PERSIST_HEADER_SIZE + wf_off + old_wf_len],
      old_req_len - wf_off - old_wf_len);
  blob_put_u32(&b[24], (uint32_t)strlen(id));
  blob_put_u32(&b[28], blob_u32(&old_blob[28]) + delta);
  blob_put_u32(&b[36], req_len);

  uint32_t old_t = SU_TEST_PERSIST_HEADER_SIZE + old_req_len;
  uint32_t old_urls = old_t + 16u + blob_u32(&old_blob[old_t + 12u]) * 16u;
  uint32_t url_count = blob_u32(&old_blob[old_urls]);
  uint32_t old_wf = old_urls + 4u + url_count * 16u;
  uint32_t old_after_wf = old_wf + 4u + blob_u32(&old_blob[old_wf]);

  uint32_t p = SU_TEST_PERSIST_HEADER_SIZE + req_len;
  memcpy(&b[p], &old_blob[old_t], old_wf - old_t);
  uint32_t urls = p + (old_urls - old_t);
  for (uint32_t i = 0; i < url_count; ++i)
  {
    uint8_t* u = &b[urls + 4u + i * 16u];
    blob_put_u32(u, blob_u32(u) + delta);
    blob_put_u32(u + 8, blob_u32(u + 8) + delta);
  }
  p += old_wf - old_t;
  blob_put_u32(&b[p], 0u); /* no id kept */
  p += 4u;
  memcpy(&b[p], &old_blob[old_after_wf], old_len - old_after_wf);
  fx->log.persist_len = p + (old_len - old_after_wf);
  blob_reseal(b, fx->log.persist_len);

  su_error_log_capture cap = { .needle = "does not fit AZ_IOT_SU_WORKFLOW_ID_SIZE", .count = 0 };
  az_iot_log_sink sink
      = { .sink = su_error_log_sink, .user_ctx = &cap, .min_level = AZ_IOT_LOG_LEVEL_TRACE };
  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  az_iot_log_set_global_sink(&sink);
  az_iot_result r = az_iot_su_client_resume(&fresh->su);
  az_iot_log_set_global_sink(NULL);
  assert_int_equal(r, AZ_IOT_OK);
  assert_int_equal(cap.count, 1);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_false(fresh->su._internal.active_workflow_valid);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A workflow with no workflow id kept (as resumed from a record written by an
 * earlier build) has no terminal record to write; that is not retried as a
 * failed write. */
static void an_unrepresentable_terminal_record_is_not_retried(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  inject_patch(fx, signed_patch());
  fx->su._internal.active_workflow_valid = false;
  fx->su._internal.active_workflow_id_len = 0;
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_false(fx->log.have_persist);
  assert_false(fx->su._internal.report_owed);

  int calls = fx->log.persist_calls;
  fx->su._internal.persist_retry._internal.due_ms = 0;
  pump(fx, 3);
  assert_int_equal(fx->log.persist_calls, calls);
}

/* A superseded record that cannot be retired holds the new workflow: a reboot
 * would otherwise resume the old one or re-send its report. */
static void a_failed_supersede_clear_holds_the_new_workflow(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  assert_true(fx->log.have_persist);

  fx->log.persist_failures = 1;
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_true(fx->log.have_persist);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_false(fx->log.have_persist);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_VERIFYING_MANIFEST);
}

/* A report refused while an earlier terminal report awaits its verdict does
 * not stop that verdict from retiring the record. */
static void a_refused_report_keeps_the_pending_terminal_verdict(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  assert_true(fx->log.have_persist);

  fx->chan.report_result = AZ_IOT_ERR_BUSY;
  fx->su._internal.device_properties_report_pending = true;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_true(fx->su._internal.device_properties_report_pending);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_false(fx->su._internal.report_owed);
  assert_false(fx->log.have_persist);
}

/* A malformed terminal record is ignored: nothing is restored or re-sent. */
static void a_malformed_terminal_record_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  uint8_t good[sizeof(fx->log.persist_blob)];
  size_t len = fx->log.persist_len;
  memcpy(good, fx->log.persist_blob, len);
  uint32_t wf = blob_wf_field(good);
  uint32_t wf_len = blob_u32(&good[wf]);
  uint32_t applied = wf + 4u + wf_len;
  assert_true(blob_u32(&good[applied]) > 0);

  for (int c = 0; c < 6; ++c)
  {
    memcpy(fx->log.persist_blob, good, len);
    fx->log.persist_len = len;
    uint8_t* b = fx->log.persist_blob;
    switch (c)
    {
      case 0: /* oversized workflow id */
        blob_put_u32(&b[wf], AZ_IOT_SU_WORKFLOW_ID_SIZE + 1u);
        break;
      case 1: /* empty workflow id */
        blob_put_u32(&b[wf], 0);
        break;
      case 2: /* applied update id without its NULs */
        memset(&b[applied + 4u], 'x', blob_u32(&b[applied]));
        break;
      case 3: /* not a terminal outcome */
        blob_put_u32(&b[SU_TEST_PERSIST_HEADER_SIZE], AZ_IOT_SU_OUTCOME_IN_PROGRESS);
        break;
      case 5: /* valid record followed by extra bytes */
        memset(&b[len], 0xA5, 8u);
        fx->log.persist_len = len + 8u;
        break;
      default: /* corrupt payload */
        b[applied + 4u] ^= 0xFFu;
        break;
    }
    if (c < 4)
    {
      blob_reseal(b, len);
    }

    void* fresh_state = NULL;
    fixture* fresh = reboot_into_fresh(fx, &fresh_state);
    assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
    assert_false(fresh->su._internal.report_owed);
    assert_false(fresh->su._internal.active_workflow_valid);
    assert_int_equal(az_iot_su_client_do_work(&fresh->su), AZ_IOT_OK);
    assert_int_equal(fresh->chan.report_count, 0);
    assert_int_equal(teardown(&fresh_state), 0);
  }
}

/* A failed checkpoint write after an apply-requested reboot holds the next
 * step: no hook runs until the write lands, and a reboot then resumes there. */
static void a_failed_apply_reboot_checkpoint_holds_the_next_step(void** state)
{
  fixture* fx = (fixture*)*state;
  /* Step 0's apply asks for a reboot; the checkpoint written with it fails. */
  fx->log.apply_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.persist_failures = 2;
  inject_patch(fx, distinct_files_patch());
  for (int i = 0; i < 40 && fx->log.persist_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 1);
  assert_false(fx->log.have_persist);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(fx->su._internal.current_step, 1);
  assert_true(fx->su._internal.checkpoint_pending);
  size_t ops = fx->log.op_count;

  /* Held: no next-step hook runs, and retries are spaced. */
  for (int i = 0; i < 5; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->log.op_count, ops);
  assert_int_equal(fx->log.persist_calls, 1);
  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK); /* fails again */
  assert_int_equal(fx->log.op_count, ops);
  assert_false(fx->log.have_persist);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);

  /* The write lands, recording the next step. */
  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_true(fx->log.have_persist);
  assert_false(fx->su._internal.checkpoint_pending);
  assert_int_equal(blob_u32(&fx->log.persist_blob[8]), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(blob_u32(&fx->log.persist_blob[12]), 1);

  /* A reboot now resumes at that step and finishes. */
  void* fresh_state = NULL;
  fixture* fresh = reboot_into_fresh(fx, &fresh_state);
  assert_int_equal(az_iot_su_client_resume(&fresh->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(fresh->su._internal.current_step, 1);
  pump(fresh, 60);
  assert_int_equal(az_iot_su_client_get_state(&fresh->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fresh->log.download_calls, 1);
  assert_string_equal(fresh->log.download_file_ids[0], "fa00000000000001");
  assert_int_equal(fresh->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(teardown(&fresh_state), 0);
}

/* A failed checkpoint write is retried even while a report cannot be sent:
 * storage recovery must not wait on connectivity. */
static void a_failed_checkpoint_is_retried_while_a_report_is_pending(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.persist_failures = 1;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && fx->log.persist_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_true(fx->su._internal.checkpoint_pending);
  assert_false(fx->log.have_persist);

  fx->chan.report_result = AZ_IOT_ERR_BUSY;
  fx->su._internal.device_properties_report_pending = true;
  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_true(fx->su._internal.device_properties_report_pending);
  assert_true(fx->log.have_persist);
  assert_false(fx->su._internal.checkpoint_pending);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_INSTALL_COMPLETE);
}

/* --- persist_workflow_state_fn failure: back-off, events, giving up -------------- */

/* Make the next retry due now and tick once. */
static void persist_retry_now(fixture* fx)
{
  fx->su._internal.persist_retry._internal.due_ms = 0;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
}

/* Failed retries double their delay from 1 s; the application hears once when
 * the failures start and once when they end. */
static void persist_retries_back_off_and_report_recovery(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.persist_failures = 4;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && fx->log.persist_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->persist_failed_count, 1);
  assert_int_equal(fx->last_persist_attempts, 1);
  assert_true(fx->last_persist_retrying);
  assert_int_equal(fx->last_persist_reason, AZ_IOT_ERR_INTERNAL);

  const uint64_t expected[] = { 1000u, 2000u, 4000u, 8000u };
  for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i)
  {
    uint64_t delay = fx->su._internal.persist_retry._internal.due_ms - az_iot_time_mono_ms();
    assert_true(delay <= expected[i] && delay + 200u > expected[i]);
    assert_int_equal(fx->su._internal.persist_retry._internal.attempt, (uint32_t)(i + 1u));
    if (i + 1u < sizeof(expected) / sizeof(expected[0]))
    {
      persist_retry_now(fx);
    }
  }
  assert_int_equal(fx->persist_failed_count, 1);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);

  persist_retry_now(fx); /* lands */
  assert_true(fx->log.have_persist);
  assert_int_equal(fx->persist_recovered_count, 1);
  assert_int_equal(fx->last_persist_attempts, 4);
  assert_int_equal(fx->su._internal.persist_retry._internal.attempt, 0);
  pump(fx, 20);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 1);
}

/* The delay stops doubling at 60 s. */
static void persist_retry_delay_is_capped(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->su._internal.persist_retry._internal.attempt = 10;
  fx->log.persist_failures = 1;
  fx->su._internal.checkpoint_stored = true;
  inject_patch(fx, signed_patch()); /* the supersede clear fails */
  uint64_t delay = fx->su._internal.persist_retry._internal.due_ms - az_iot_time_mono_ms();
  assert_true(delay <= 60000u && delay + 200u > 60000u);
}

/* A reboot checkpoint that never lands fails the workflow after
 * the attempt limit: rolled back, reported FAILED with the
 * persist facility, and nothing more is retried: the terminal record gets one
 * attempt, even with its report still owed. A later write is still tried once,
 * and its success reports recovery. */
static void a_reboot_checkpoint_that_never_lands_fails_the_workflow(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.persist_failures = 1000;
  fx->log.persist_error = 0x2A;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && fx->log.persist_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  while (fx->su._internal.persist_retry._internal.attempt + 1u < SU_TEST_PERSIST_MAX_ATTEMPTS)
  {
    persist_retry_now(fx);
  }
  /* The last attempt fails with a report also pending: one report goes out. */
  fx->su._internal.device_properties_report_pending = true;
  int reports = fx->chan.report_count;
  persist_retry_now(fx);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_FAILED);
  assert_int_equal(fx->chan.report_count, reports + 1);
  assert_int_equal(
      fx->su._internal.persist_retry._internal.attempt >= SU_TEST_PERSIST_MAX_ATTEMPTS, true);
  assert_int_equal(fx->persist_failed_count, 2);
  assert_false(fx->last_persist_retrying);
  assert_int_equal(fx->last_persist_attempts, SU_TEST_PERSIST_MAX_ATTEMPTS);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);
  assert_int_equal(count_ops(&fx->log, OP_RESTORE), 1);

  pump(fx, 10);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_extended, "8000002a");
  assert_int_equal(fx->log.persist_calls, fx->persist_calls_at_give_up + 1);
  assert_int_equal(fx->chan.last_step_results[0].extended_result_code, (int32_t)0x8000002Au);

  /* Given up: no more retries. */
  int calls = fx->log.persist_calls;
  for (int i = 0; i < 10; ++i)
  {
    persist_retry_now(fx);
  }
  assert_int_equal(fx->log.persist_calls, calls);
  assert_int_equal(fx->persist_failed_count, 2);

  /* Storage is back: the next workflow's checkpoint is attempted and lands. */
  fx->log.persist_failures = 0;
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  for (int i = 0; i < 40 && !fx->log.have_persist; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_true(fx->log.have_persist);
  assert_int_equal(fx->persist_recovered_count, 1);
  assert_int_equal(fx->su._internal.persist_retry._internal.attempt, 0);
  assert_false(fx->su._internal.checkpoint_pending);
}

/* A terminal record that never lands stops being retried; the report itself
 * is still sent. */
static void a_terminal_record_that_never_lands_stops_being_retried(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  fx->log.persist_failures = 1000;
  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_false(fx->log.have_persist);

  for (int i = 0; i < 20; ++i)
  {
    persist_retry_now(fx);
  }
  assert_int_equal(fx->su._internal.persist_retry._internal.attempt, SU_TEST_PERSIST_MAX_ATTEMPTS);
  assert_int_equal(fx->persist_failed_count, 2);
  assert_false(fx->last_persist_retrying);
  int calls = fx->log.persist_calls;
  for (int i = 0; i < 10; ++i)
  {
    persist_retry_now(fx);
  }
  assert_int_equal(fx->log.persist_calls, calls);
}

/* A superseded record that can never be cleared stops holding the new
 * workflow once the client gives up; the reboot state stays PENDING until a
 * later write replaces it. */
static void a_supersede_clear_that_never_lands_lets_the_new_workflow_proceed(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  assert_true(fx->log.have_persist);
  fx->log.persist_failures = 1000;
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  assert_true(fx->su._internal.checkpoint_superseded);

  for (int i = 0; i < 20 && fx->su._internal.checkpoint_superseded; ++i)
  {
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
    persist_retry_now(fx);
  }
  assert_false(fx->su._internal.checkpoint_superseded);
  assert_int_equal(fx->su._internal.persist_retry._internal.attempt, SU_TEST_PERSIST_MAX_ATTEMPTS);
  /* The superseded record is still stored: a restart now would resume it. */
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_PENDING);
  fx->log.persist_failures = 0;
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_string_equal(fx->chan.last_workflow_id, "bbbbbbbb-0000-0000-0000-000000000002");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_false(fx->su._internal.superseded_record_stored);
  assert_int_not_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_PENDING);
}

/* With a limit of 1, the first failed reboot checkpoint gives up at once: one
 * non-retrying PERSIST_FAILED, the workflow rolled back and reported FAILED. */
static void a_limit_of_one_gives_up_on_the_first_failure(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->su._internal.persist_max_attempts = 1;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  fx->log.persist_failures = 1000;
  fx->log.persist_error = 0x2A;
  inject_patch(fx, signed_patch());
  for (int i = 0; i < 40 && fx->log.persist_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->persist_failed_count, 1);
  assert_false(fx->last_persist_retrying);
  assert_int_equal(fx->last_persist_attempts, 1);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK); /* gives up */
  assert_int_equal(count_ops(&fx->log, OP_RESTORE), 1);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), 0);
  pump(fx, 10);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_extended, "8000002a");
  assert_int_equal(fx->persist_failed_count, 1);
}

/* Hold a distinct-files workflow at a reboot boundary with a checkpoint write
 * that keeps failing: after install (INSTALL_COMPLETE, step 0) or after an
 * apply that asked for a reboot (DOWNLOAD_STARTED, step 1). */
static void hold_at_reboot_boundary(fixture* fx, bool apply_reboot)
{
  if (apply_reboot)
  {
    fx->log.apply_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  }
  else
  {
    fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
  }
  fx->log.persist_failures = 1000;
  inject_patch(fx, distinct_files_patch());
  for (int i = 0; i < 40 && fx->log.persist_calls == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(
      az_iot_su_client_get_state(&fx->su),
      apply_reboot ? AZ_IOT_SU_STATE_DOWNLOAD_STARTED : AZ_IOT_SU_STATE_INSTALL_COMPLETE);
  assert_int_equal(fx->su._internal.current_step, apply_reboot ? 1u : 0u);
  assert_true(fx->su._internal.checkpoint_pending);
}

/* A new workflow is not taken while one is held at a reboot boundary: nothing
 * is rolled back or replaced. Once the checkpoint lands the held workflow
 * finishes, and the new one is taken when offered again. */
static void a_new_workflow_waits_for_a_held_workflow(void** state)
{
  (void)state;
  for (int c = 0; c < 2; ++c)
  {
    void* st = NULL;
    assert_int_equal(setup(&st), 0);
    fixture* fx = (fixture*)st;
    assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
    hold_at_reboot_boundary(fx, c == 1);
    az_iot_su_state held = az_iot_su_client_get_state(&fx->su);
    size_t ops = fx->log.op_count;

    inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
    assert_int_equal(az_iot_su_client_get_state(&fx->su), held);
    assert_int_equal(fx->deferred_count, 1);
    assert_true(fx->su._internal.checkpoint_pending);
    assert_int_equal(fx->log.op_count, ops);
    assert_int_equal(count_ops(&fx->log, OP_RESTORE), 0);

    /* Storage recovers: the held workflow resumes and completes. */
    fx->log.persist_failures = 0;
    fx->log.apply_result = AZ_IOT_SU_RESULT_SUCCESS;
    fx->su._internal.persist_retry._internal.due_ms = 0;
    pump(fx, 60);
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
    assert_string_equal(fx->chan.last_workflow_id, "distinct-files-deployment");
    assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
    assert_int_equal(count_ops(&fx->log, OP_RESTORE), 0);

    inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
    assert_int_equal(teardown(&st), 0);
  }
}

/* Giving up at the apply-reboot boundary rolls back the applied steps only;
 * the next step was never started. */
static void giving_up_after_an_apply_reboot_restores_the_applied_steps(void** state)
{
  fixture* fx = (fixture*)*state;
  hold_at_reboot_boundary(fx, true);
  while (az_iot_su_client_get_state(&fx->su) == AZ_IOT_SU_STATE_DOWNLOAD_STARTED)
  {
    persist_retry_now(fx);
  }
  assert_int_equal(count_ops(&fx->log, OP_RESTORE), 1);
  assert_int_equal(fx->log.op_steps[fx->log.op_count - 1u], 0u);
  assert_int_equal(fx->log.download_calls, 1); /* step 1 never downloaded */
  pump(fx, 10);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal((uint32_t)fx->chan.last_step_results[1].extended_result_code >> 28, 0x8u);
}

/* A rollback that cannot happen is reported, not implied: without restore_fn
 * the overall extended result is RESTORE/0; a failing restore_fn reports its
 * own code. The step keeps the persist facility. */
static void a_rollback_that_does_not_happen_is_reported(void** state)
{
  (void)state;
  for (int c = 0; c < 2; ++c)
  {
    void* st = NULL;
    assert_int_equal(setup(&st), 0);
    fixture* fx = (fixture*)st;
    open_to_connected(fx);
    if (c == 0)
    {
      fx->su._internal.hooks.restore_fn = NULL;
    }
    else
    {
      fx->log.restore_result = 0x33;
    }
    hold_at_reboot_boundary(fx, false);
    while (az_iot_su_client_get_state(&fx->su) == AZ_IOT_SU_STATE_INSTALL_COMPLETE)
    {
      persist_retry_now(fx);
    }
    pump(fx, 10);
    assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
    assert_string_equal(fx->chan.last_extended, (c == 0) ? "70000000" : "70000033");
    assert_int_equal((uint32_t)fx->chan.last_step_results[0].extended_result_code >> 28, 0x8u);
    assert_int_equal(teardown(&st), 0);
  }
}

/* The terminal write of a resumed workflow (a position record is stored) that
 * keeps failing counts one attempt per retry: the stale-record clear that
 * follows it is neither counted nor reported, even when it succeeds. */
static void a_failed_terminal_write_counts_once_with_a_stored_record(void** state)
{
  (void)state;
  for (int c = 0; c < 2; ++c)
  {
    void* st = NULL;
    assert_int_equal(setup(&st), 0);
    fixture* fx = (fixture*)st;
    open_to_connected(fx);
    assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
    fx->chan.report_verdict_deferred = true;
    fx->log.install_result = AZ_IOT_SU_RESULT_REBOOT_REQUIRED;
    inject_patch(fx, signed_patch());
    pump_to_checkpoint(fx);
    assert_true(fx->su._internal.checkpoint_stored);

    /* c == 0: every write fails. c == 1: blob writes fail, erases succeed. */
    fx->log.install_result = AZ_IOT_SU_RESULT_SUCCESS;
    if (c == 0)
    {
      fx->log.persist_failures = 1000;
    }
    else
    {
      fx->log.persist_blob_failures = 1000;
    }
    pump(fx, 40);
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
    assert_int_equal(fx->su._internal.persist_retry._internal.attempt, 1u);
    assert_int_equal(fx->persist_failed_count, 1);
    if (c == 1)
    {
      assert_false(fx->log.have_persist); /* the stale record is gone */
    }

    /* Nothing is written before the retry is due. */
    int calls = fx->log.persist_calls;
    for (int i = 0; i < 5; ++i)
    {
      assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    }
    assert_int_equal(fx->log.persist_calls, calls);

    for (uint32_t n = 2; n <= SU_TEST_PERSIST_MAX_ATTEMPTS; ++n)
    {
      persist_retry_now(fx);
      assert_int_equal(fx->su._internal.persist_retry._internal.attempt, n);
    }
    assert_int_equal(fx->persist_failed_count, 2);
    assert_false(fx->last_persist_retrying);
    assert_int_equal(fx->persist_recovered_count, 0);
    assert_int_equal(teardown(&st), 0);
  }
}

static void multi_step_update_runs_every_step_in_order(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, two_step_patch());
  pump(fx, 60);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);

  /* Step 1 must be fully installed and applied before step 2 begins: a build
   * that interleaved them would install over a half-applied step. */
  int install0 = -1, apply0 = -1, install1 = -1, apply1 = -1;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_INSTALL && fx->log.op_steps[i] == 0 && install0 < 0)
    {
      install0 = (int)i;
    }
    if (fx->log.ops[i] == OP_APPLY && fx->log.op_steps[i] == 0 && apply0 < 0)
    {
      apply0 = (int)i;
    }
    if (fx->log.ops[i] == OP_INSTALL && fx->log.op_steps[i] == 1 && install1 < 0)
    {
      install1 = (int)i;
    }
    if (fx->log.ops[i] == OP_APPLY && fx->log.op_steps[i] == 1 && apply1 < 0)
    {
      apply1 = (int)i;
    }
  }
  assert_true(install0 >= 0);
  assert_true(apply0 >= 0);
  assert_true(install1 >= 0);
  assert_true(apply1 >= 0);
  assert_true(install0 < apply0);
  assert_true(apply0 < install1);
  assert_true(install1 < apply1);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  for (int32_t i = 0; i < fx->chan.last_report.step_results_count; ++i)
  {
    assert_int_equal(fx->chan.last_report.step_results[i].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
    assert_int_equal(
        fx->chan.last_report.step_results[i].failure_origin,
        AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
    assert_int_equal(
        fx->chan.last_report.step_results[i].result_code, AZ_IOT_SU_AGENT_RESULT_CODE_SUCCESS);
    assert_int_equal(fx->chan.last_report.step_results[i].extended_result_code, 0);
  }
}

static void multi_step_report_preserves_progress_and_failure(void** state)
{
  fixture* fx = (fixture*)*state;
  inject_patch(fx, two_step_patch());
  for (int i = 0; i < 40 && fx->su._internal.current_step == 0; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->su._internal.current_step, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);

  const az_iot_su_report* report = &fx->chan.last_report;
  assert_int_equal(report->outcome, AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  assert_int_equal(report->step_results_count, 0);
  assert_null(report->step_results);

  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  fx->log.restore_result = AZ_IOT_SU_RESULT_FAILURE;
  pump(fx, 40);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(report->outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(report->step_results_count, 2);
  assert_int_equal(report->step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(report->step_results[0].failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_int_equal(report->step_results[0].result_code, AZ_IOT_SU_AGENT_RESULT_CODE_SUCCESS);
  assert_int_equal(report->step_results[0].extended_result_code, 0);
  assert_int_equal(report->step_results[1].outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(report->step_results[1].failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_AGENT_CORE);
  assert_int_equal(report->step_results[1].result_code, -(int32_t)AZ_IOT_SU_FACILITY_INSTALL);
  assert_int_equal(
      report->step_results[1].extended_result_code,
      AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_INSTALL, (uint32_t)AZ_IOT_SU_RESULT_FAILURE));
  assert_int_equal(
      fx->su._internal.install_result.extended_result_code,
      AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_RESTORE, (uint32_t)AZ_IOT_SU_RESULT_FAILURE));
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
}

static void multi_step_failure_preserves_unexecuted_step_results(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, two_step_patch());
  pump(fx, 40);

  const az_iot_su_report* report = &fx->chan.last_report;
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(report->outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(report->step_results_count, 2);
  assert_int_equal(report->step_results[0].outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(report->step_results[0].failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_AGENT_CORE);
  assert_int_equal(report->step_results[0].result_code, -(int32_t)AZ_IOT_SU_FACILITY_DOWNLOAD);
  assert_int_equal(
      report->step_results[0].extended_result_code,
      AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_DOWNLOAD, (uint32_t)AZ_IOT_SU_RESULT_FAILURE));
  assert_int_equal(report->step_results[1].outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(report->step_results[1].failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_int_equal(report->step_results[1].result_code, 0);
  assert_int_equal(report->step_results[1].extended_result_code, 0);
}

static void download_failure_is_reported_and_does_not_install(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, signed_patch());
  pump(fx, 40);

  /* Installing bytes that never arrived is the failure mode this guards. */
  bool saw_download = false, saw_install = false, saw_apply = false;
  for (size_t i = 0; i < fx->log.op_count; ++i)
  {
    if (fx->log.ops[i] == OP_DOWNLOAD)
    {
      saw_download = true;
    }
    if (fx->log.ops[i] == OP_INSTALL)
    {
      saw_install = true;
    }
    if (fx->log.ops[i] == OP_APPLY)
    {
      saw_apply = true;
    }
  }
  assert_true(saw_download);
  assert_false(saw_install);
  assert_false(saw_apply);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);

  /* The outcome reaches the service rather than the agent going quiet. Under
   * the structured contract this is an explicit FAILED outcome attributed to
   * the agent core, not an agent-state integer. */
  assert_true(fx->chan.report_count > 0);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_AGENT_CORE);
  assert_true(fx->chan.last_report.result_code <= 0);
  assert_true(fx->chan.last_workflow_id[0] != '\0');
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
}

/* ------------------------------------------------------------------------- */
/* standalone api: report building, manifest verification                    */
/* ------------------------------------------------------------------------- */

static void build_report_with_too_small_a_buffer_is_rejected(void** state)
{
  (void)state;
  az_iot_su_report_update_id installed = { "Contoso", "Foobar", "1.0" };
  az_iot_su_report report = { .workflow_id = "wf-1",
                              .installed_update_id = &installed,
                              .outcome = AZ_IOT_SU_OUTCOME_IN_PROGRESS,
                              .result_code = 1,
                              .extended_result_codes = "0" };

  /* Truncating the report would publish JSON the service cannot parse, so the
   * bound is reported instead. */
  uint8_t tiny[8];
  size_t written = 1;
  assert_int_equal(
      az_iot_su_build_report(&report, tiny, sizeof(tiny), &written), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(written, 0);

  /* The same call succeeds once the buffer is big enough, which proves the
   * rejection was about size and not about the arguments. */
  uint8_t big[SU_TEST_PATCH_SIZE];
  assert_int_equal(az_iot_su_build_report(&report, big, sizeof(big), &written), AZ_IOT_OK);
  assert_true(written > 0);
}

/* Parse a patch with the mock crypto backend, the given root keys and storage. */
static az_iot_result parse_with_storage(
    hook_log* log,
    const char* patch,
    const az_iot_su_root_key* roots,
    size_t root_count,
    const az_iot_su_update_request_storage* storage,
    az_iot_su_client_update_request* out_req,
    az_iot_su_client_update_manifest* out_manifest)
{
  az_iot_su_platform_hooks hooks;
  mock_crypto crypto;
  wire_hooks(log, &hooks, &crypto);

  /* The parser unescapes the manifest in place, so it needs a writable copy. */
  static char scratch[SU_TEST_PATCH_SIZE];
  size_t len = strlen(patch);
  assert_true(len < sizeof(scratch));
  memcpy(scratch, patch, len);

  return az_iot_su_parse_update_request(
      az_span_create((uint8_t*)scratch, (int32_t)len),
      &crypto.base,
      roots,
      root_count,
      storage,
      out_req,
      out_manifest);
}

/* Parse a patch with the mock crypto backend and the given root keys. */
static az_iot_result parse_with_roots(
    hook_log* log,
    const char* patch,
    const az_iot_su_root_key* roots,
    size_t root_count,
    az_iot_su_client_update_request* out_req,
    az_iot_su_client_update_manifest* out_manifest)
{
  return parse_with_storage(log, patch, roots, root_count, &g_parse_storage, out_req, out_manifest);
}

static void manifest_signed_by_an_unknown_root_key_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;

  /* Same manifest, same signature, a root key set that does not contain the
   * signing kid. Accepting it would let anyone who can reach the twin deploy
   * firmware. */
  static const uint8_t other_mod[] = { 0x09, 0x08, 0x07 };
  static const uint8_t other_exp[] = { 0x01, 0x00, 0x01 };
  const az_iot_su_root_key strangers[] = {
    { "not-the-testkid", other_mod, sizeof(other_mod), other_exp, sizeof(other_exp), false }
  };

  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;
  memset(&req, 0, sizeof(req));
  memset(&manifest, 0, sizeof(manifest));
  assert_int_equal(
      parse_with_roots(&fx->log, signed_patch(), strangers, 1, &req, &manifest), AZ_IOT_ERR_AUTH);
}

static void manifest_under_root_adu_241112_r_resolves_to_that_key(void** state)
{
  fixture* fx = (fixture*)*state;

  char jws[2048];
  build_jws_ex(jws, (int32_t)sizeof(jws), 0, 0, false, "ADU.241112.R");
  static char patch[4096];
  int n = snprintf(patch, sizeof(patch), k_patch_fmt, "wf-241112", "1.1", jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));

  size_t count = 0;
  const az_iot_su_root_key* keys = az_iot_su_microsoft_root_keys(&count);
  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;
  fx->log.first_verify_modulus = NULL;
  assert_int_equal(parse_with_roots(&fx->log, patch, keys, count, &req, &manifest), AZ_IOT_OK);
  assert_ptr_equal(fx->log.first_verify_modulus, keys[2].modulus);
}

/* The public parser accepts the software updates updateMetadata shape too. */
static void public_parser_accepts_update_metadata(void** state)
{
  fixture* fx = (fixture*)*state;

  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;
  assert_int_equal(
      parse_with_roots(&fx->log, build_patch("wf-1"), k_root_keys, 1, &req, &manifest), AZ_IOT_OK);
  assert_int_equal(req.workflow.action, AZ_IOT_SU_CLIENT_SERVICE_ACTION_APPLY_DEPLOYMENT);
  assert_true(az_span_is_content_equal(req.workflow.id, AZ_SPAN_FROM_STR("wf-1")));
  assert_int_equal(req.file_urls_count, 1);
  assert_int_equal(manifest.instructions.steps_count, 1);

  assert_int_equal(
      parse_with_roots(&fx->log, "{\"other\":1}", k_root_keys, 1, &req, &manifest),
      AZ_IOT_ERR_NOT_FOUND);
}

static void malformed_jws_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;

  /* Two segments instead of three, then a third with bytes that are not
   * base64url. Both must be refused before any manifest field is trusted. */
  const char* broken[] = {
    "aGVhZGVy.cGF5bG9hZA",
    "aGVhZGVy.cGF5bG9hZA.!!!not-base64url!!!",
    "",
  };
  for (size_t i = 0; i < sizeof(broken) / sizeof(broken[0]); ++i)
  {
    static char patch[4096];
    int n = snprintf(patch, sizeof(patch), k_patch_fmt, "bad-jws", "1.1", broken[i]);
    assert_true(n > 0 && (size_t)n < sizeof(patch));

    az_iot_su_client_update_request req;
    az_iot_su_client_update_manifest manifest;
    memset(&req, 0, sizeof(req));
    memset(&manifest, 0, sizeof(manifest));
    az_iot_result r = parse_with_roots(&fx->log, patch, k_root_keys, 1, &req, &manifest);
    assert_int_not_equal(r, AZ_IOT_OK);
  }
}

/* A signing key and JWS header larger than 2 KiB, as the service sends after a
 * key rotation, in an offer larger than 4 KiB. The modulus is standard base64
 * with JSON-escaped slashes. */
static const char* large_signature_patch(void)
{
  static char jws[SU_TEST_PATCH_SIZE];
  static char patch[SU_TEST_PATCH_SIZE];
  build_jws_ex(jws, (int32_t)sizeof(jws), 2400, 600, true, "testkid");
  int n = snprintf(patch, sizeof(patch), k_patch_fmt, "large-signature", "1.1", jws);
  assert_true(n > 4096 && (size_t)n < sizeof(patch));
  return patch;
}

/* The last verify_rs256 (the manifest's) got the escaped standard-base64
 * modulus "\/\/\/\/" as FF FF FF, the exponent and the signature decoded. */
static void assert_signing_key_decoded(const hook_log* l)
{
  static const uint8_t ff[] = { 0xFF, 0xFF, 0xFF };
  static const uint8_t sig[] = { 0xDE, 0xAD, 0xBE, 0xEF };
  assert_int_equal(l->verify_mod_len, sizeof(ff));
  assert_memory_equal(l->verify_mod, ff, sizeof(ff));
  assert_int_equal(l->verify_exp_len, sizeof(k_root_exp));
  assert_memory_equal(l->verify_exp, k_root_exp, sizeof(k_root_exp));
  assert_int_equal(l->verify_sig_len, sizeof(sig));
  assert_memory_equal(l->verify_sig, sig, sizeof(sig));
}

static void large_signature_is_verified(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  inject_patch(fx, large_signature_patch());
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_signing_key_decoded(&fx->log);

  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;
  memset(&fx->log.verify_mod, 0, sizeof(fx->log.verify_mod));
  assert_int_equal(
      parse_with_roots(&fx->log, large_signature_patch(), k_root_keys, 1, &req, &manifest),
      AZ_IOT_OK);
  assert_signing_key_decoded(&fx->log);
}

/* An offer whose signature is close to the default scratch_size, almost all
 * of it the signing JWK, nested in the SJWK in the outer header. Decoding the
 * JWK beside the outer header would need more than the scratch. */
static void near_limit_nested_signing_key_is_verified(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  static char jws[SU_TEST_PATCH_SIZE];
  static char patch[SU_TEST_PATCH_SIZE];
  size_t jwk_pad = (AZ_IOT_SU_VERIFY_SCRATCH_SIZE - 1500) * 9 / 16;
  build_jws_ex(jws, (int32_t)sizeof(jws), jwk_pad, 0, false, "testkid");
  int n = snprintf(patch, sizeof(patch), k_patch_fmt, "near-limit", "1.1", jws);
  assert_true(n > AZ_IOT_SU_VERIFY_SCRATCH_SIZE * 7 / 8 && (size_t)n < sizeof(patch));

  inject_patch(fx, patch);
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->log.verify_mod_len, sizeof(k_root_mod));
  assert_memory_equal(fx->log.verify_mod, k_root_mod, sizeof(k_root_mod));
}

/* A signature part that does not fit the scratch is logged as too large; a
 * malformed one as not valid. */
static void oversized_signature_is_reported_as_too_large(void** state)
{
  fixture* fx = (fixture*)*state;
  static char jws[SU_TEST_PATCH_SIZE];
  static char patch[SU_TEST_PATCH_SIZE];
  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;

  build_jws_ex(jws, (int32_t)sizeof(jws), 0, AZ_IOT_SU_VERIFY_SCRATCH_SIZE, false, "testkid");
  int n = snprintf(patch, sizeof(patch), k_patch_fmt, "too-large", "1.1", jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  su_error_log_capture too_large = { .needle = "manifest JWS header too large", .count = 0 };
  az_iot_log_sink sink
      = { .sink = su_error_log_sink, .user_ctx = &too_large, .min_level = AZ_IOT_LOG_LEVEL_ERROR };
  az_iot_log_set_global_sink(&sink);
  az_iot_result r = parse_with_roots(&fx->log, patch, k_root_keys, 1, &req, &manifest);
  az_iot_log_set_global_sink(NULL);
  assert_int_equal(r, AZ_IOT_ERR_AUTH);
  assert_int_equal(too_large.count, 1);

  build_jws(jws, (int32_t)sizeof(jws));
  jws[0] = '!';
  n = snprintf(patch, sizeof(patch), k_patch_fmt, "not-valid", "1.1", jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));
  su_error_log_capture invalid = { .needle = "manifest JWS header not valid", .count = 0 };
  sink.user_ctx = &invalid;
  az_iot_log_set_global_sink(&sink);
  r = parse_with_roots(&fx->log, patch, k_root_keys, 1, &req, &manifest);
  az_iot_log_set_global_sink(NULL);
  assert_int_equal(r, AZ_IOT_ERR_AUTH);
  assert_int_equal(invalid.count, 1);
}

static void malformed_manifest_json_is_rejected(void** state)
{
  fixture* fx = (fixture*)*state;

  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));

  /* A well-formed envelope whose updateManifest is not parseable JSON. */
  static char patch[4096];
  int n = snprintf(
      patch,
      sizeof(patch),
      "{\"workflowId\":\"bad-manifest\","
      "\"updateManifest\":\"{\\\"manifestVersion\\\":\\\"5\\\",\\\"updateId\\\":{\","
      "\"updateManifestSignature\":\"%s\","
      "\"fileUrls\":{\"f\":\"http://example.com/p.bin\"}}",
      jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));

  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;
  memset(&req, 0, sizeof(req));
  memset(&manifest, 0, sizeof(manifest));
  assert_int_not_equal(
      parse_with_roots(&fx->log, patch, k_root_keys, 1, &req, &manifest), AZ_IOT_OK);
}

/* Serves bytes for the standalone hash check. */
static int32_t standalone_read_chunk(
    size_t offset,
    uint8_t* buffer,
    size_t buffer_size,
    size_t* out_read,
    void* read_ctx)
{
  (void)read_ctx;
  size_t total = 64;
  if (offset >= total)
  {
    *out_read = 0;
    return AZ_IOT_SU_RESULT_SUCCESS;
  }
  size_t n = total - offset;
  if (n > buffer_size)
  {
    n = buffer_size;
  }
  memset(buffer, 0x5A, n);
  *out_read = n;
  return AZ_IOT_SU_RESULT_SUCCESS;
}

static void verify_file_hash_rejects_an_unsupported_algorithm(void** state)
{
  fixture* fx = (fixture*)*state;

  /* A manifest whose only listed digest is sha512. The agent cannot compute it,
   * and treating "no algorithm I know" as a pass would skip integrity entirely. */
  static const char k_patch_sha512_fmt[]
      = "{\"workflowId\":\"sha512-only\","
        "\"updateManifest\":\"{\\\"manifestVersion\\\":\\\"5\\\",\\\"updateId\\\":{"
        "\\\"provider\\\":\\\"Contoso\\\",\\\"name\\\":\\\"Foobar\\\",\\\"version\\\":"
        "\\\"1.1\\\"},\\\"compatibility\\\":[{\\\"deviceManufacturer\\\":\\\"Contoso\\\","
        "\\\"deviceModel\\\":\\\"Foobar\\\"}],\\\"instructions\\\":{\\\"steps\\\":[{"
        "\\\"handler\\\":\\\"microsoft/swupdate:1\\\",\\\"files\\\":[\\\"f2f4a804ca17afbae\\\"],"
        "\\\"handlerProperties\\\":{\\\"installedCriteria\\\":\\\"1.0\\\"}}]},\\\"files\\\":{"
        "\\\"f2f4a804ca17afbae\\\":{\\\"fileName\\\":\\\"payload.bin\\\",\\\"sizeInBytes\\\":64,"
        "\\\"hashes\\\":{\\\"sha512\\\":\\\"AAAA\\\"}}},\\\"createdDateTime\\\":"
        "\\\"2022-07-07T03:02:48.8449038Z\\\"}\","
        "\"updateManifestSignature\":\"%s\","
        "\"fileUrls\":{\"f2f4a804ca17afbae\":\"http://example.com/payload.bin\"}}";

  char jws[2048];
  build_jws(jws, (int32_t)sizeof(jws));
  static char patch[4096];
  int n = snprintf(patch, sizeof(patch), k_patch_sha512_fmt, jws);
  assert_true(n > 0 && (size_t)n < sizeof(patch));

  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;
  memset(&req, 0, sizeof(req));
  memset(&manifest, 0, sizeof(manifest));
  assert_int_equal(parse_with_roots(&fx->log, patch, k_root_keys, 1, &req, &manifest), AZ_IOT_OK);
  assert_true(manifest.files_count > 0);

  az_iot_su_platform_hooks hooks;
  mock_crypto crypto;
  wire_hooks(&fx->log, &hooks, &crypto);
  assert_int_equal(
      az_iot_su_verify_file_hash(&manifest.files[0], &crypto.base, standalone_read_chunk, &fx->log),
      AZ_IOT_ERR_AUTH);
}

/* The backend must have SHA-256 and this header's version; software updates
 * also need verify_rs256. The public entry point takes it from the connection. */
static void init_requires_a_crypto_backend_that_verifies(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_device_properties device_properties = { .manufacturer = "m", .model = "n" };
  az_iot_su_client_config_options o = az_iot_su_client_config_options_default();
  o.hooks = &fx->su._internal.hooks;
  o.device_properties = &device_properties;
  o.workspace = g_second_workspace;
  o.workspace_size = sizeof(g_second_workspace);
  fake_channel fc = { 0 };
  az_iot_su_channel channel = { &k_fake_channel_vtable, &fc };
  az_iot_su_client su;

  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su, &channel, NULL, &o), AZ_IOT_ERR_INVALID_ARG);

  mock_crypto no_update = make_mock_crypto(&fx->log);
  no_update.base.sha256_update = NULL;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su, &channel, &no_update.base, &o),
      AZ_IOT_ERR_INVALID_ARG);

  mock_crypto newer = make_mock_crypto(&fx->log);
  newer.base.version = AZ_IOT_CRYPTO_VERSION + 1u;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su, &channel, &newer.base, &o),
      AZ_IOT_ERR_INVALID_ARG);

  mock_crypto no_verify = make_mock_crypto(&fx->log);
  no_verify.base.verify_rs256 = NULL;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&su, &channel, &no_verify.base, &o),
      AZ_IOT_ERR_NOT_SUPPORTED);
  assert_false(fc.opened);

  az_iot_connection_client conn;
  az_iot_connection_client_options copts = { 0 };
  copts.iothub_hostname = "broker.example";
  copts.port = 8883;
  copts.device_id = "ut-no-crypto";
  assert_int_equal(az_iot_test_connection_client_init(&conn, &copts), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_init(&su, &conn, &o), AZ_IOT_ERR_INVALID_ARG);
  az_iot_test_connection_client_deinit(&conn);
}

/** @brief Whether all @p len bytes at @p p are zero. */
static bool all_zero(const void* p, size_t len)
{
  const uint8_t* b = (const uint8_t*)p;
  for (size_t i = 0; i < len; ++i)
  {
    if (b[i] != 0)
    {
      return false;
    }
  }
  return true;
}

/* The standalone entry points take the backend directly. Parsing verifies
 * signatures, so it needs verify_rs256; a file-hash check needs only SHA-256. */
/* az_iot_su_decode_manifest_string() decodes escaped ids, in place too, and refuses malformed ones.
 */
static void decode_manifest_string_decodes_escaped_ids(void** state)
{
  (void)state;
  uint8_t buffer[16];
  az_span decoded;
  assert_int_equal(
      az_iot_su_decode_manifest_string(
          AZ_SPAN_FROM_STR("f\\u0031\\/x"), AZ_SPAN_FROM_BUFFER(buffer), &decoded),
      AZ_IOT_OK);
  assert_true(az_span_is_content_equal(decoded, AZ_SPAN_FROM_STR("f1/x")));

  char in_place[] = "a\\u0062c";
  az_span escaped = az_span_create((uint8_t*)in_place, (int32_t)strlen(in_place));
  assert_int_equal(az_iot_su_decode_manifest_string(escaped, escaped, &decoded), AZ_IOT_OK);
  assert_true(az_span_is_content_equal(decoded, AZ_SPAN_FROM_STR("abc")));

  assert_int_equal(
      az_iot_su_decode_manifest_string(
          AZ_SPAN_FROM_STR("abc"), az_span_create(buffer, 2), &decoded),
      AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  assert_int_equal(
      az_iot_su_decode_manifest_string(
          AZ_SPAN_FROM_STR("a\\x"), AZ_SPAN_FROM_BUFFER(buffer), &decoded),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_decode_manifest_string(
          AZ_SPAN_FROM_STR("\\u0000"), AZ_SPAN_FROM_BUFFER(buffer), &decoded),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_decode_manifest_string(AZ_SPAN_FROM_STR("a"), AZ_SPAN_FROM_BUFFER(buffer), NULL),
      AZ_IOT_ERR_INVALID_ARG);
}

static void standalone_entry_points_check_the_backend_they_need(void** state)
{
  fixture* fx = (fixture*)*state;
  char request[] = "{}";
  az_span json = az_span_create((uint8_t*)request, (int32_t)strlen(request));
  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;

  /* Outputs are zeroed on every error, including the argument checks. */
  memset(&req, 0xA5, sizeof(req));
  memset(&manifest, 0xA5, sizeof(manifest));
  assert_int_equal(
      az_iot_su_parse_update_request(json, NULL, k_root_keys, 1, &g_parse_storage, &req, &manifest),
      AZ_IOT_ERR_INVALID_ARG);
  assert_true(all_zero(&req, sizeof(req)));
  assert_true(all_zero(&manifest, sizeof(manifest)));

  mock_crypto no_verify = make_mock_crypto(&fx->log);
  no_verify.base.verify_rs256 = NULL;
  memset(&req, 0xA5, sizeof(req));
  memset(&manifest, 0xA5, sizeof(manifest));
  assert_int_equal(
      az_iot_su_parse_update_request(
          json, &no_verify.base, k_root_keys, 1, &g_parse_storage, &req, &manifest),
      AZ_IOT_ERR_NOT_SUPPORTED);
  assert_true(all_zero(&req, sizeof(req)));
  assert_true(all_zero(&manifest, sizeof(manifest)));

  /* With one output missing, the other is still cleared. */
  memset(&req, 0xA5, sizeof(req));
  assert_int_equal(
      az_iot_su_parse_update_request(
          json, &fx->crypto.base, k_root_keys, 1, &g_parse_storage, &req, NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_true(all_zero(&req, sizeof(req)));

  /* Storage is required, and related-file storage when related files are kept. */
  az_iot_su_update_request_storage no_related = g_parse_storage;
  no_related.related_files = NULL;
  const az_iot_su_update_request_storage* bad_storage[] = { NULL, &no_related };
  for (size_t i = 0; i < sizeof(bad_storage) / sizeof(bad_storage[0]); ++i)
  {
    memset(&req, 0xA5, sizeof(req));
    assert_int_equal(
        az_iot_su_parse_update_request(
            json, &fx->crypto.base, k_root_keys, 1, bad_storage[i], &req, &manifest),
        AZ_IOT_ERR_INVALID_ARG);
    assert_true(all_zero(&req, sizeof(req)));
  }

  az_iot_su_client_update_manifest_file file;
  memset(&file, 0, sizeof(file));
  assert_int_equal(
      az_iot_su_verify_file_hash(&file, NULL, standalone_read_chunk, &fx->log),
      AZ_IOT_ERR_INVALID_ARG);

  /* The mock digests a file not starting with 0x55 to SU_TEST_HASH_BYTE x 32. */
  uint8_t digest[32];
  memset(digest, SU_TEST_HASH_BYTE, sizeof(digest));
  char digest_b64[64];
  int32_t written = 0;
  assert_true(az_result_succeeded(az_base64_encode(
      az_span_create((uint8_t*)digest_b64, (int32_t)sizeof(digest_b64)),
      az_span_create(digest, (int32_t)sizeof(digest)),
      &written)));
  file.hashes[0].hash_type = AZ_SPAN_FROM_STR("sha256");
  file.hashes[0].hash_value = az_span_create((uint8_t*)digest_b64, written);
  file.hashes_count = 1;
  assert_int_equal(
      az_iot_su_verify_file_hash(&file, &no_verify.base, standalone_read_chunk, &fx->log),
      AZ_IOT_OK);
}

/** @brief az_iot_su_verify_manifest() of @p manifest / @p signature; *out_error starts non-zero. */
static az_iot_result verify_manifest_with(
    fixture* fx,
    az_span manifest,
    az_span signature,
    const az_iot_su_root_key* roots,
    size_t root_count,
    uint32_t* out_error)
{
  fx->log.verify_calls = 0;
  *out_error = 0xFFu;
  return az_iot_su_verify_manifest(
      manifest, signature, &fx->crypto.base, roots, root_count, out_error);
}

static void standalone_manifest_verification_reports_why_it_fails(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest parsed;
  assert_int_equal(
      parse_with_roots(&fx->log, build_patch("wf-verify"), k_root_keys, 1, &req, &parsed),
      AZ_IOT_OK);
  char text[2048];
  int32_t text_len = az_span_size(req.update_manifest);
  assert_true(text_len > 0 && (size_t)text_len < sizeof(text));
  memcpy(text, az_span_ptr(req.update_manifest), (size_t)text_len);
  az_span manifest = az_span_create((uint8_t*)text, text_len);
  az_span signature = req.update_manifest_signature;
  uint32_t why = 0;

  /* Verifies, and leaves its inputs untouched. */
  assert_int_equal(verify_manifest_with(fx, manifest, signature, k_root_keys, 1, &why), AZ_IOT_OK);
  assert_int_equal(why, 0);
  assert_memory_equal(text, az_span_ptr(req.update_manifest), (size_t)text_len);
  assert_int_equal(
      az_iot_su_verify_manifest(manifest, signature, &fx->crypto.base, k_root_keys, 1, NULL),
      AZ_IOT_OK);

  static const uint8_t other_mod[] = { 0x09, 0x08, 0x07 };
  static const uint8_t other_exp[] = { 0x01, 0x00, 0x01 };
  const az_iot_su_root_key strangers[] = {
    { "not-the-testkid", other_mod, sizeof(other_mod), other_exp, sizeof(other_exp), false }
  };
  assert_int_equal(
      verify_manifest_with(fx, manifest, signature, strangers, 1, &why), AZ_IOT_ERR_AUTH);
  assert_int_equal(why, AZ_IOT_SU_MANIFEST_ERROR_UNKNOWN_KID);
  assert_int_equal(
      verify_manifest_with(fx, manifest, AZ_SPAN_EMPTY, k_root_keys, 1, &why), AZ_IOT_ERR_AUTH);
  assert_int_equal(why, AZ_IOT_SU_MANIFEST_ERROR_MALFORMED);

  fx->log.verify_fail_call = 1;
  assert_int_equal(
      verify_manifest_with(fx, manifest, signature, k_root_keys, 1, &why), AZ_IOT_ERR_AUTH);
  assert_int_equal(why, AZ_IOT_SU_MANIFEST_ERROR_ROOT_SIGNATURE);
  fx->log.verify_fail_call = 2;
  assert_int_equal(
      verify_manifest_with(fx, manifest, signature, k_root_keys, 1, &why), AZ_IOT_ERR_AUTH);
  assert_int_equal(why, AZ_IOT_SU_MANIFEST_ERROR_SIGNATURE);
  fx->log.verify_fail_call = 0;

  /* A backend fault is not a rejection. */
  fx->log.verify_result = AZ_IOT_SU_RESULT_FAILURE;
  fx->log.verify_error = AZ_IOT_ERR_INTERNAL;
  assert_int_equal(
      verify_manifest_with(fx, manifest, signature, k_root_keys, 1, &why), AZ_IOT_ERR_INTERNAL);
  assert_int_equal(why, AZ_IOT_SU_MANIFEST_ERROR_CRYPTO);
  static char patch[SU_TEST_PATCH_SIZE];
  copy_str(patch, sizeof(patch), build_patch("wf-verify"));
  assert_int_equal(
      az_iot_su_parse_update_request(
          az_span_create_from_str(patch),
          &fx->crypto.base,
          k_root_keys,
          1,
          &g_parse_storage,
          &req,
          &parsed),
      AZ_IOT_ERR_INTERNAL);
  fx->log.verify_result = AZ_IOT_SU_RESULT_SUCCESS;
  fx->log.verify_error = AZ_IOT_OK;

  fx->log.manifest_sha256_wrong = true;
  assert_int_equal(
      verify_manifest_with(fx, manifest, signature, k_root_keys, 1, &why), AZ_IOT_ERR_AUTH);
  assert_int_equal(why, AZ_IOT_SU_MANIFEST_ERROR_HASH);
  fx->log.manifest_sha256_wrong = false;

  /* Arguments: no error reason, since nothing was verified. */
  assert_int_equal(
      az_iot_su_verify_manifest(manifest, signature, NULL, k_root_keys, 1, &why),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(why, 0);
  assert_int_equal(
      verify_manifest_with(fx, manifest, signature, NULL, 1, &why), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(why, 0);
  mock_crypto no_verify = make_mock_crypto(&fx->log);
  no_verify.base.verify_rs256 = NULL;
  assert_int_equal(
      az_iot_su_verify_manifest(manifest, signature, &no_verify.base, k_root_keys, 1, &why),
      AZ_IOT_ERR_NOT_SUPPORTED);
  assert_int_equal(why, 0);
}

/* The vtable advertises an optional do_work hook for a channel with
 * asynchronous work of its own. A channel that reports lost operations there
 * depends on actually being ticked, so pin that the engine drives it. */
static void do_work_drives_the_channel(void** state)
{
  fixture* fx = (fixture*)*state;
  size_t before = fx->chan.do_work_count;

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.do_work_count, before + 1);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.do_work_count, before + 2);
}

/* Verdicts the engine must NOT retry. Re-arming them would retry forever, and
 * during a held bootstrap session that starves the update check until the hold
 * expires.
 *
 * Asserted on the pending flag rather than a report count: an advancing
 * workflow emits progress reports of its own, which would mask the difference.
 */
static void a_terminal_verdict_does_not_re_arm_the_report(void** state)
{
  fixture* fx = (fixture*)*state;

  fx->su._internal.device_properties_report_pending = false;

  assert_non_null(fx->chan.result_cb);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_PROCEED,
      NULL,
      fx->chan.engine_ctx);
  assert_false(fx->su._internal.device_properties_report_pending);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_false(fx->su._internal.device_properties_report_pending);

  /* A retryable verdict IS re-armed -- otherwise the assertions above would
   * pass for a callback that simply did nothing. */
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_true(fx->su._internal.device_properties_report_pending);
}

/* An operation the client gives up on reaches the application, with the route
 * and what the service said. Without this, "refused permanently" and "checked,
 * nothing to install" are indistinguishable from outside. */
static void an_abandoned_operation_is_reported_to_observers(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->abandoned_count = 0;

  assert_non_null(fx->chan.result_cb);

  /* A retryable verdict is not an abandonment. */
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 0);

  /* Nor is a success. */
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 0);

  /* FATAL is, and carries the diagnosis. */
  az_iot_su_service_error se
      = { .code = 400002, .message = "INVALID_REQUEST", .tracking_id = "abc-123" };
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      &se,
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_DPS);
  assert_int_equal(fx->last_error_code, 400002);
  assert_string_equal(fx->last_error_text, "INVALID_REQUEST");
  assert_string_equal(fx->last_tracking_id, "abc-123");
}

/* PROCEED drops the request just as FATAL does, and must be reported for the
 * same reason. It is UPDATE_ACCOUNT_NOT_LINKED on a fetch: the device asked,
 * was refused permanently, and without this it reads exactly like "no update
 * available" -- for ever, with no other signal. */
static void a_proceed_verdict_is_also_reported(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->abandoned_count = 0;

  az_iot_su_service_error se
      = { .code = 409000, .message = "UPDATE_ACCOUNT_NOT_LINKED", .tracking_id = "t-9" };
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_PROCEED,
      &se,
      fx->chan.engine_ctx);

  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_string_equal(fx->last_error_text, "UPDATE_ACCOUNT_NOT_LINKED");
}

/* A conflicting report queues a check on the route last requested, and leaves a
 * check the application already queued untouched. */
static void a_report_conflict_rechecks_on_the_last_requested_route(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->abandoned_count = 0;
  az_iot_su_service_error se
      = { .code = 409000, .message = "REPORT_CONFLICT", .tracking_id = "t-1" };

  /* An application check already queued wins: same route, same deadline. */
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, 5000u), AZ_IOT_OK);
  uint64_t deadline = fx->su._internal.pending_fetch_deadline_ms;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RECHECK,
      &se,
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_string_equal(fx->last_error_text, "REPORT_CONFLICT");
  assert_int_equal(fx->su._internal.pending_fetch, SU_FETCH_ONBOARDING);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, deadline);

  /* With nothing queued, the conflict queues one on that same route. */
  fx->su._internal.pending_fetch = SU_FETCH_NONE;
  fx->su._internal.pending_fetch_deadline_ms = 0;
  uint64_t before = az_iot_time_mono_ms();
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RECHECK,
      &se,
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 2);
  assert_int_equal(fx->su._internal.pending_fetch, SU_FETCH_ONBOARDING);
  assert_false(fx->su._internal.pending_fetch_paced);
  assert_int_equal(fx->su._internal.pending_fetch_timeout_ms, AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS);
  assert_true(
      fx->su._internal.pending_fetch_deadline_ms >= before + AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS);

  /* A check in flight also covers it. */
  fx->su._internal.pending_fetch = SU_FETCH_NONE;
  fx->su._internal.fetch_in_flight = SU_FETCH_REGULAR;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RECHECK,
      &se,
      fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.pending_fetch, SU_FETCH_NONE);
  fx->su._internal.fetch_in_flight = SU_FETCH_NONE;

  /* FATAL on a report queues nothing. */
  fx->su._internal.pending_fetch_deadline_ms = 0;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      &se,
      fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.pending_fetch, SU_FETCH_NONE);
}

/* A verdict with no service response behind it still delivers a usable event:
 * the strings are empty, never NULL, so an observer never has to null-check. */
static void an_abandonment_without_a_service_error_carries_empty_strings(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->abandoned_count = 0;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_PROTOCOL,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);

  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_error_code, 0);
  assert_string_equal(fx->last_error_text, "");
  assert_string_equal(fx->last_tracking_id, "");
}

/* Registry mechanics: the pool is bounded, the pair is the identity, and the
 * reentrancy rules match the connection client so an application learns one
 * pattern for the whole SDK. */
static az_iot_su_client* g_reentrant_client;
static az_iot_result g_reentrant_add;
static az_iot_result g_reentrant_remove;

static void reentrant_observer(const az_iot_su_event* event, void* user_ctx)
{
  (void)event;
  (void)user_ctx;
  g_reentrant_add
      = az_iot_su_client_add_observer(g_reentrant_client, reentrant_observer, (void*)(uintptr_t)1);
  /* Removing itself, which is what an owner torn down in reaction to an event
   * must be able to do. */
  g_reentrant_remove
      = az_iot_su_client_remove_observer(g_reentrant_client, reentrant_observer, NULL);
}

static void the_observer_registry_enforces_its_contract(void** state)
{
  fixture* fx = (fixture*)*state;

  assert_int_equal(az_iot_su_client_add_observer(NULL, on_event, fx), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, NULL, fx), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_remove_observer(&fx->su, on_event, fx), AZ_IOT_ERR_NOT_FOUND);

  /* Idempotent on the PAIR, so this consumes one slot, not two. */
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  /* ... but the same callback with a different context is a second
   * subscription, and is delivered twice. */
  int seen = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, count_events, &seen), AZ_IOT_OK);
  int other = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, count_events, &other), AZ_IOT_OK);

  /* Pool is bounded and says so rather than overwriting. */
  int spare = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, count_events, &spare), AZ_IOT_OK);
  int overflow = 0;
  assert_int_equal(
      az_iot_su_client_add_observer(&fx->su, count_events, &overflow), AZ_IOT_ERR_NOT_ENOUGH_SPACE);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(seen, 1);
  assert_int_equal(other, 1);

  /* Withdrawing one context leaves the other subscribed. */
  assert_int_equal(az_iot_su_client_remove_observer(&fx->su, count_events, &seen), AZ_IOT_OK);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(seen, 1);
  assert_int_equal(other, 2);
}

/* Adding from inside a dispatch is refused; removing is permitted, and must be
 * -- an owner destroyed in reaction to an event has to give its seat back
 * before its storage goes away. Same asymmetry as the connection client. */
static void adding_is_refused_from_inside_an_observer_but_removing_is_not(void** state)
{
  fixture* fx = (fixture*)*state;
  g_reentrant_client = &fx->su;
  g_reentrant_add = AZ_IOT_OK;
  g_reentrant_remove = AZ_IOT_ERR_BUSY;

  assert_int_equal(az_iot_su_client_add_observer(&fx->su, reentrant_observer, NULL), AZ_IOT_OK);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);

  assert_int_equal(g_reentrant_add, AZ_IOT_ERR_BUSY);
  assert_int_equal(g_reentrant_remove, AZ_IOT_OK);

  /* The withdrawal took effect: a later event does not reach it. */
  g_reentrant_add = AZ_IOT_OK;
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(g_reentrant_add, AZ_IOT_OK);
}

/* Workflow transitions are reported, so an application no longer has to poll
 * az_iot_su_client_get_state() to see a deployment move. */
static void a_workflow_transition_is_reported(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->state_event_count = 0;

  open_to_connected(fx);

  /* The offer arriving moves Idle -> ManifestReceived, which an application
   * previously could only see by polling. */
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  assert_int_equal(fx->state_event_count, 1);
  assert_int_equal(fx->last_previous_state, AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->last_state, AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  /* Driving the deployment reports every further transition, and the last one
   * always agrees with the getter. */
  pump(fx, 40);
  assert_true(fx->state_event_count > 1);
  assert_int_equal(fx->last_state, az_iot_su_client_get_state(&fx->su));
}

/* A request the channel never accepts is bounded, and the application is told.
 *
 * The pending slot auto-retries: the channel refusing puts the request straight
 * back, so a request that can NEVER be served -- the device never provisions,
 * the enrollment is missing -- was reissued for the life of the client with the
 * application never told. It could not tell that from "no update available". */
static void a_request_the_channel_never_accepts_is_abandoned(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_ERR_NOT_CONNECTED;
  fx->abandoned_count = 0;

  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_int_not_equal(fx->su._internal.pending_fetch_deadline_ms, 0);

  /* Retried while the deadline stands, and not abandoned. */
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_su_client_do_work(&fx->su);
  }
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->abandoned_count, 0);
  assert_true(fx->chan.request_update_count >= 5);

  /* Force the deadline into the past rather than waiting out the real timeout. */
  fx->su._internal.pending_fetch_deadline_ms = 1;
  (void)az_iot_su_client_do_work(&fx->su);

  /* Given up on, the slot cleared, and the application told WHICH route and
   * why -- not silently dropped. */
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
  /* WHICH route, so a route-mapping regression is caught: the application
   * responds by asking again on the same one. */
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);

  /* And it stops: no further attempts, no repeated reports. */
  int attempts_after = fx->chan.request_update_count;
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_su_client_do_work(&fx->su);
  }
  assert_int_equal(fx->chan.request_update_count, attempts_after);
  assert_int_equal(fx->abandoned_count, 1);

  /* The onboarding route reports itself, not a constant. */
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  fx->su._internal.pending_fetch_deadline_ms = 1;
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->abandoned_count, 2);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
}

/* A newer request queued while an earlier fetch is still in flight keeps its
 * own deadline. The earlier verdict must not strip it -- that would leave the
 * newer request retrying for ever, which is the defect this change removes. */
static void a_newer_request_keeps_its_deadline_when_an_older_verdict_arrives(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK; /* accepted, verdict comes later */

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->su._internal.pending_fetch, 0); /* accepted */

  /* The application asks again before the first verdict arrives. */
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  uint64_t newer_deadline = fx->su._internal.pending_fetch_deadline_ms;
  assert_int_not_equal(newer_deadline, 0);

  /* Now the EARLIER request's verdict lands, terminally. */
  assert_non_null(fx->chan.result_cb);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);

  /* The newer request still holds the slot AND its deadline. */
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, newer_deadline);
}

/* Asking again is how an application responds to an abandonment, so the new
 * request must get a fresh clock rather than inherit the expired one. */
static void a_new_request_restarts_the_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_ERR_NOT_CONNECTED;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  fx->su._internal.pending_fetch_deadline_ms = 1;
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->su._internal.pending_fetch, 0);

  /* A fresh request is not abandoned on the next tick. */
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_not_equal(fx->su._internal.pending_fetch_deadline_ms, 1);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
}

/* An update check answered with no update raises NO_UPDATE on its route; one
 * that delivered an update, or failed, does not. */
static void an_empty_answer_raises_no_update(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
  assert_int_equal(fx->no_update_count, 1);
  assert_int_equal(fx->last_no_update_operation, AZ_IOT_SU_OP_GET_UPDATE);

  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->no_update_count, 2);
  assert_int_equal(fx->last_no_update_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);

  /* A failed check is not "no update". */
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->no_update_count, 2);

  /* An answer that delivered an update, even a refused one, is not "no update". */
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  inject_patch(fx, "{\"other\":1}");
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
  assert_int_equal(fx->no_update_count, 2);
  assert_int_equal(fx->refused_count, 1);

  /* The flag is per check: the next empty answer is reported again. */
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
  assert_int_equal(fx->no_update_count, 3);

  /* A refused request does not erase the delivery seen by the fetch still in
   * flight. */
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  inject_patch(fx, "{\"other\":1}");
  fx->chan.request_update_result = AZ_IOT_ERR_NOT_CONNECTED;
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
  assert_int_equal(fx->no_update_count, 3);
}

/* REPORT_ACCEPTED is raised once per report the service accepts, and marks the
 * terminal one; a rejected report raises none. */
static void accepted_reports_are_raised(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  inject_patch(fx, signed_patch());
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_true(fx->chan.report_count > 1);
  assert_int_equal(fx->accepted_count, fx->chan.report_count);
  assert_int_equal(fx->accepted_terminal_count, 1);
  assert_int_equal(fx->completed_count, 1);

  /* Held verdicts: nothing until the service answers, nothing for a rejection. */
  fx->chan.report_verdict_deferred = true;
  fx->log.install_result = AZ_IOT_SU_RESULT_FAILURE;
  int accepted = fx->accepted_count;
  inject_patch(fx, build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->accepted_count, accepted);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->accepted_count, accepted);
  assert_int_equal(fx->completed_count, 2);

  inject_patch(fx, build_patch("cccccccc-0000-0000-0000-000000000003"));
  pump(fx, 40);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->accepted_count, accepted + 1);
  assert_int_equal(fx->accepted_terminal_count, 2);
  assert_int_equal(fx->completed_count, 3);

  /* A workflow that supersedes one whose terminal verdict is pending does not
   * change what that verdict reports. */
  inject_patch(fx, build_patch("dddddddd-0000-0000-0000-000000000004"));
  pump(fx, 40);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  int reports = fx->accepted_report_count;
  inject_patch(fx, build_patch("eeeeeeee-0000-0000-0000-000000000005"));
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->accepted_count, accepted + 2);
  assert_int_equal(fx->accepted_terminal_count, 3);
  assert_int_equal(fx->accepted_report_count, reports + 1);
  assert_int_equal(fx->accepted_report_outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->accepted_workflow_id, "dddddddd-0000-0000-0000-000000000004");
  /* Its workflow completes too. */
  assert_int_equal(fx->completed_count, 4);
  assert_int_equal(fx->last_completed_outcome, AZ_IOT_SU_OUTCOME_FAILED);
}

/* A LATE verdict must not resurrect an operation after the slot was abandoned.
 *
 * Request A is accepted, B replaces it in the slot, B is abandoned on its
 * deadline -- which clears it -- and then A's late retryable verdict arrives
 * and re-arms A. Without a deadline armed at that point A would retry for
 * ever, which is exactly what this change removes. */
static void a_late_verdict_cannot_resurrect_an_unbounded_request(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK; /* A is accepted */

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->su._internal.pending_fetch, 0);

  /* B queued behind A, then abandoned on its own deadline. */
  fx->chan.request_update_result = AZ_IOT_ERR_NOT_CONNECTED;
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  fx->su._internal.pending_fetch_deadline_ms = 1;
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);

  /* A's late retryable verdict re-arms it -- WITH a deadline. */
  assert_non_null(fx->chan.result_cb);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_int_not_equal(fx->su._internal.pending_fetch_deadline_ms, 0);
}

/* The timeout bounds the WHOLE wait: a request the channel accepted but never
 * answered is abandoned at its deadline, and the channel told to stop waiting.
 * Without it one lost answer holds the channel's single slot for good, and
 * every later request is refused as busy. */
static void an_accepted_request_without_an_answer_is_abandoned(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK; /* accepted; no verdict follows */
  fx->abandoned_count = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_int_not_equal(fx->su._internal.fetch_in_flight, 0);
  assert_int_not_equal(fx->su._internal.pending_fetch_deadline_ms, 0);

  /* Awaited while the deadline stands; sent once, not resent. */
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_su_client_do_work(&fx->su);
  }
  assert_int_equal(fx->abandoned_count, 0);
  assert_int_equal(fx->chan.request_update_count, 1);
  assert_int_equal(fx->chan.cancel_count, 0);

  fx->su._internal.pending_fetch_deadline_ms = 1;
  (void)az_iot_su_client_do_work(&fx->su);

  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->chan.cancel_count, 1);
  assert_int_equal(fx->chan.last_cancel_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->su._internal.fetch_in_flight, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);

  /* Once: no repeat, no resend. */
  for (int i = 0; i < 5; ++i)
  {
    (void)az_iot_su_client_do_work(&fx->su);
  }
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->chan.request_update_count, 1);
}

/* An answer that arrives after the deadline -- before the tick noticed -- is
 * ignored: the update is not started, and the check is abandoned once. */
static void an_answer_after_the_deadline_is_ignored(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK;
  fx->abandoned_count = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_not_equal(fx->su._internal.fetch_in_flight, 0);
  fx->su._internal.pending_fetch_deadline_ms = 1;

  /* The channel delivers the update, then its verdict. */
  const char* patch = signed_patch();
  fx->chan.cb((const uint8_t*)patch, strlen(patch), fx->chan.engine_ctx);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);

  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->su._internal.fetch_in_flight, 0);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);

  pump(fx, 5);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->abandoned_count, 1);
}

/* A retryable verdict after the deadline does not re-arm the check. */
static void a_retryable_verdict_after_the_deadline_abandons(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK;
  fx->abandoned_count = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  fx->su._internal.pending_fetch_deadline_ms = 1;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);

  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  int sent = fx->chan.request_update_count;
  pump(fx, 5);
  assert_int_equal(fx->chan.request_update_count, sent);
}

/* An answer ends the wait: nothing is abandoned after it. */
static void an_answer_ends_the_in_flight_wait(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK;
  fx->abandoned_count = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_not_equal(fx->su._internal.fetch_in_flight, 0);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.fetch_in_flight, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);

  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->abandoned_count, 0);
  assert_int_equal(fx->chan.cancel_count, 0);
}

/* A newer request queued behind an unanswered one shares its fate at the
 * deadline: one abandonment, for the newer route, and the older one cancelled
 * so it does not hold the channel with no bound. */
static void a_superseded_in_flight_request_is_cancelled_with_the_newer_one(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK;
  fx->abandoned_count = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->su._internal.fetch_in_flight, 2);

  /* The channel is busy with the first; the second stays queued. */
  fx->chan.request_update_result = AZ_IOT_ERR_BUSY;
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.fetch_in_flight, 2); /* a refusal does not clear it */

  fx->su._internal.pending_fetch_deadline_ms = 1;
  (void)az_iot_su_client_do_work(&fx->su);

  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
  /* The accepted one is cancelled, and the abandoned one's demand dropped. */
  assert_int_equal(fx->chan.cancel_count, 2);
  assert_int_equal(fx->chan.last_cancel_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.fetch_in_flight, 0);
}

/* A check the channel never accepted (no session) and the deadline ends is
 * cancelled on the channel too, so it stops asking for a session for it. */
static void an_unaccepted_check_abandoned_at_its_deadline_is_cancelled(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_ERR_NOT_CONNECTED;
  fx->abandoned_count = 0;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.fetch_in_flight, 0);
  assert_int_equal(fx->chan.cancel_count, 0);

  fx->su._internal.pending_fetch_deadline_ms = 1;
  (void)az_iot_su_client_do_work(&fx->su);

  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->chan.cancel_count, 1);
  assert_int_equal(fx->chan.last_cancel_operation, AZ_IOT_SU_OP_GET_UPDATE);
}

/* A report the channel stopped awaiting (AZ_IOT_ERR_TIMEOUT) stays owed and is
 * sent again on the engine's backoff, not on the next tick. */
static void a_report_left_unanswered_is_retried_on_the_backoff(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_TIMEOUT,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_true(fx->su._internal.device_properties_report_pending);
  assert_true(fx->su._internal.report_paced);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent);

  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
}

/* Properties for a report queued by az_iot_su_client_update_device_properties(). */
static void queue_device_properties_report(fixture* fx)
{
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar2";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "2.0";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
}

/* A report the channel stopped awaiting, then the newer one queued since are sent on its backoff,
 * not on the next tick. */
static void assert_report_waits_out_the_backoff(fixture* fx, int sent)
{
  assert_true(fx->su._internal.device_properties_report_pending);
  assert_true(fx->su._internal.report_paced);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent);

  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
}

/* A report queued while the previous one is awaited waits out that one's timeout backoff too. */
static void a_report_queued_before_a_timeout_waits_out_its_backoff(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;
  queue_device_properties_report(fx);
  assert_true(fx->su._internal.device_properties_report_pending);
  assert_false(fx->su._internal.report_paced);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_TIMEOUT,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_report_waits_out_the_backoff(fx, sent);
}

/* A report queued after a timeout does not cut the backoff short. */
static void a_report_queued_after_a_timeout_keeps_its_backoff(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_TIMEOUT,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  queue_device_properties_report(fx);
  assert_report_waits_out_the_backoff(fx, sent);
}

/* A request without a bound is refused: while a check is outstanding the hub
 * session is paused, so every check needs a deadline. */
static void a_zero_timeout_is_refused(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_request_update(&fx->su, 0u), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, 0u), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
}

/* A check the channel stopped awaiting (AZ_IOT_ERR_TIMEOUT) is asked again on
 * the engine's backoff, not on the next tick, under its own deadline. */
static void a_check_left_unanswered_is_retried_on_the_backoff(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_OK;
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  (void)az_iot_su_client_do_work(&fx->su);
  int const sent = fx->chan.request_update_count;
  uint64_t const deadline = fx->su._internal.pending_fetch_deadline_ms;
  assert_int_not_equal(fx->su._internal.fetch_in_flight, 0);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_TIMEOUT,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.fetch_in_flight, 0);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_true(fx->su._internal.pending_fetch_paced);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, deadline);
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->chan.request_update_count, sent);

  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->chan.request_update_count, sent + 1);
}

/* The deadline is the CALLER's, in wall-clock terms, and each call carries its
 * own. A compile-time constant could not express both a short boot-time probe
 * and a long background poll. */
static void each_request_carries_its_own_timeout(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_ERR_NOT_CONNECTED;

  uint64_t before = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_request_update(&fx->su, 1000u), AZ_IOT_OK);
  uint64_t d1 = fx->su._internal.pending_fetch_deadline_ms;
  assert_true(d1 >= before + 1000u && d1 <= az_iot_time_mono_ms() + 1000u);

  before = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, 90000u), AZ_IOT_OK);
  uint64_t d2 = fx->su._internal.pending_fetch_deadline_ms;
  assert_true(d2 >= before + 90000u && d2 <= az_iot_time_mono_ms() + 90000u);

  /* Different calls, different deadlines -- not one shared constant. */
  assert_true(d2 > d1);
}

/* A service-requested delay is NOT excluded from the caller's budget.
 *
 * Excluding it would silently move the deadline the caller set: a device that
 * asked for an answer within 5 minutes would be answered in an hour, and its
 * own scheduling would be built on a promise the SDK had quietly rewritten. */
static void a_service_delay_does_not_extend_the_callers_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->chan.request_update_result = AZ_IOT_ERR_BUSY;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  uint64_t armed = fx->su._internal.pending_fetch_deadline_ms;

  az_iot_su_service_error se
      = { .code = 429001, .message = "", .tracking_id = "", .retry_after_ms = 1000u };
  for (int i = 0; i < 5; ++i)
  {
    fx->chan.result_cb(
        AZ_IOT_SU_OP_GET_UPDATE,
        AZ_IOT_ERR_DPS,
        AZ_IOT_SU_ERROR_ACTION_RETRY,
        &se,
        fx->chan.engine_ctx);
  }

  /* Unmoved, however many delays the service asks for. */
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, armed);
}

/* A delay that cannot fit ends the request AT ONCE, and says how long the
 * service asked for.
 *
 * Waiting for the deadline would buy nothing -- the channel refuses for the
 * whole delay -- and would withhold the one fact the application needs to
 * schedule its next attempt. */
static void a_delay_that_cannot_fit_abandons_immediately_and_reports_it(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->abandoned_count = 0;
  fx->last_retry_after_ms = 0;
  fx->chan.request_update_result = AZ_IOT_ERR_BUSY;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);

  az_iot_su_service_error se = { .code = 429001,
                                 .message = "TooManyRequests",
                                 .tracking_id = "tid-1",
                                 .retry_after_ms = SERVICE_DELAY_MS };
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      &se,
      fx->chan.engine_ctx);

  /* Told now, not at the deadline, and told WHEN to come back. */
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->last_retry_after_ms, SERVICE_DELAY_MS);
  assert_int_equal(fx->last_error_code, 429001);

  /* And the slot is genuinely empty: no further attempts. */
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);
  size_t before = fx->chan.request_update_count;
  (void)az_iot_su_client_do_work(&fx->su);
  assert_int_equal(fx->chan.request_update_count, before);
}

/* A delay that DOES fit is waited out normally: the request stays queued and
 * keeps its deadline. Otherwise any retry-after at all would end a request the
 * service was willing to serve within the caller's budget. */
static void a_delay_that_fits_leaves_the_request_queued(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->abandoned_count = 0;
  fx->chan.request_update_result = AZ_IOT_ERR_BUSY;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  uint64_t armed = fx->su._internal.pending_fetch_deadline_ms;

  az_iot_su_service_error se
      = { .code = 429001, .message = "", .tracking_id = "", .retry_after_ms = 1000u };
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      &se,
      fx->chan.engine_ctx);

  assert_int_equal(fx->abandoned_count, 0);
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, armed);
}

/* --- explicit update requests -------------------------------------------- */

/* The application chooses the route, so the SDK must not pick one for it. An
 * unrequested fetch at init would query a route the SDK guessed, and on a
 * device with no device record the regular route is an outright error. */
static void no_update_is_fetched_until_one_is_requested(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 0);
}

static void each_request_function_asks_for_its_own_route(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_UPDATE);

  /* One request, one fetch: a further tick must not re-issue it. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
}

/* A channel that is not ready yet must not lose the request, and must not
 * downgrade it to the other route on the retry. */
static void a_refused_request_is_retried_on_the_same_route(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->chan.request_update_result = AZ_IOT_ERR_NOT_CONNECTED;
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_UPDATE);

  fx->chan.request_update_result = AZ_IOT_OK;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_UPDATE);
}

/* The same rule for a service-side retryable rejection: the verdict arrives
 * after the channel already accepted the publish, so the engine re-arms it --
 * and must re-arm the route that was actually asked for. */
static void a_retryable_verdict_re_arms_the_same_route(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);

  assert_non_null(fx->chan.result_cb);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);

  /* Paced: not on the next tick, but once the fallback delay elapses. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);
  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_UPDATE);
}

/* A verdict belongs to a request the channel accepted earlier, so the
 * application may have queued a different route in the meantime. Re-arming the
 * old route over it would silently discard the newer request. */
static void a_retryable_verdict_does_not_overwrite_a_newer_request(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* Regular is asked for and accepted; it is now in flight. */
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_UPDATE);

  /* The application changes its mind before the answer arrives. */
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);

  /* The in-flight regular request then fails retryably. */
  assert_non_null(fx->chan.result_cb);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);

  /* The newer onboarding request must survive, not be replaced by a regular
   * retry. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);

  /* And it is not issued twice. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
}

/* A synchronous channel delivers its verdict from inside request_update(), so
 * the re-arm happens before that call returns. Clearing the slot after the call
 * would wipe the retry the verdict just armed. */
static void a_synchronous_retryable_verdict_is_not_lost(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->chan.result_is_synchronous = true;
  fx->chan.synchronous_action = AZ_IOT_SU_ERROR_ACTION_RETRY;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);

  /* The retry survived the accepted publish and goes out again, on the route
   * that was asked for. */
  assert_int_not_equal(fx->su._internal.pending_fetch, 0);
  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_UPDATE);
}

/** @brief A retryable verdict with no service delay, as for a 500 with no Retry-After. */
static void deliver_no_hint_retry(fixture* fx, az_iot_su_operation operation)
{
  az_iot_su_service_error se = {
    .code = 500000, .message = "INTERNAL_SERVER_ERROR", .tracking_id = "", .retry_after_ms = 0
  };
  fx->chan.result_cb(
      operation, AZ_IOT_ERR_DPS, AZ_IOT_SU_ERROR_ACTION_RETRY, &se, fx->chan.engine_ctx);
}

/** @brief Asserts the armed fallback delay is base * 2^(attempt-1), capped, +/- jitter. */
static void assert_fallback_delay(fixture* fx, uint64_t before, uint32_t attempt)
{
  uint64_t base = (attempt > 7u) ? 60000u : (uint64_t)1000u << (attempt - 1u);
  if (base > 60000u)
  {
    base = 60000u;
  }
  uint64_t due = fx->su._internal.retry._internal.due_ms;
  assert_int_equal(fx->su._internal.retry._internal.attempt, attempt);
  assert_true(due >= before + base - base / 5u);
  assert_true(due <= az_iot_time_mono_ms() + base + base / 5u);
}

/* A no-hint retryable fetch is not resent at pump frequency, and the caller's
 * deadline still abandons it exactly once. */
static void a_no_hint_retryable_fetch_is_paced_and_keeps_its_deadline(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->abandoned_count = 0;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  uint64_t armed = fx->su._internal.pending_fetch_deadline_ms;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);

  uint64_t before = az_iot_time_mono_ms();
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_GET_UPDATE);
  assert_fallback_delay(fx, before, 1u);

  pump(fx, 5);
  assert_int_equal(fx->chan.request_update_count, 1);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, armed);
  assert_int_equal(fx->abandoned_count, 0);

  fx->su._internal.pending_fetch_deadline_ms = az_iot_time_mono_ms();
  pump(fx, 3);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->chan.request_update_count, 1);
}

/* A no-hint retryable report waits for the fallback delay, then is resent
 * unchanged and without reinstalling. */
static void a_no_hint_retryable_report_is_paced(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;
  az_iot_su_report first = fx->chan.last_report;
  char workflow_id[128];
  char extended[32];
  memcpy(workflow_id, fx->chan.last_workflow_id, sizeof(workflow_id));
  memcpy(extended, fx->chan.last_extended, sizeof(extended));
  size_t installs = count_ops(&fx->log, OP_INSTALL);

  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_REPORT_STATUS);
  pump(fx, 5);
  assert_int_equal(fx->chan.report_count, sent);

  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
  assert_int_equal(fx->chan.last_report.outcome, first.outcome);
  assert_int_equal(fx->chan.last_report.result_code, first.result_code);
  assert_string_equal(fx->chan.last_workflow_id, workflow_id);
  assert_string_equal(fx->chan.last_extended, extended);
  assert_int_equal(count_ops(&fx->log, OP_INSTALL), installs);
}

/* A throttle naming its delay does not arm the fallback (the delay is the
 * channel's), nor does a lost session (the connection client's) or a
 * corrective resend (due at once). */
static void a_named_throttle_session_loss_or_resend_does_not_arm_the_fallback(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);

  az_iot_su_service_error throttled
      = { .code = 429001, .message = "", .tracking_id = "", .retry_after_ms = 1000u };
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RETRY_AFTER,
      &throttled,
      fx->chan.engine_ctx);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RESEND_AGENT_INFO,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.retry._internal.due_ms, 0);
  assert_int_equal(fx->su._internal.retry._internal.attempt, 0);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
}

/** @brief A transient failure (5xx) naming a delay, as DPS sends on every 5xx. */
static void deliver_transient_failure_naming_a_delay(fixture* fx, az_iot_su_operation operation)
{
  az_iot_su_service_error se = {
    .code = 503000, .message = "UPSTREAM_UNAVAILABLE", .tracking_id = "", .retry_after_ms = 3000u
  };
  fx->chan.result_cb(
      operation, AZ_IOT_ERR_DPS, AZ_IOT_SU_ERROR_ACTION_RETRY, &se, fx->chan.engine_ctx);
}

/* A delay named on a 5xx does not replace the backoff: a fetch failing again
 * and again waits longer each time, not just the named delay. */
static void a_transient_failure_naming_a_delay_still_backs_off(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);

  for (uint32_t attempt = 1u; attempt <= 3u; ++attempt)
  {
    uint64_t before = az_iot_time_mono_ms();
    deliver_transient_failure_naming_a_delay(fx, AZ_IOT_SU_OP_GET_UPDATE);
    assert_fallback_delay(fx, before, attempt);
    assert_true(fx->su._internal.pending_fetch_paced);

    pump(fx, 3);
    assert_int_equal(fx->chan.request_update_count, (int)attempt);

    fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    assert_int_equal(fx->chan.request_update_count, (int)attempt + 1);
  }
}

/* Likewise for a report: a 5xx naming a delay paces its resend. */
static void a_transient_report_failure_naming_a_delay_still_backs_off(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;

  uint64_t before = az_iot_time_mono_ms();
  deliver_transient_failure_naming_a_delay(fx, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_fallback_delay(fx, before, 1u);
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, sent);

  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
}

/* A fresh application request is not held by the fallback: the application
 * owns its cadence. */
static void a_new_application_request_is_not_paced(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);
}

/* A fallback already running does not hold a retry whose own verdict did not
 * arm it: session loss, a corrective resend, or a service-named delay. */
static void a_stale_fallback_does_not_hold_an_excluded_fetch_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  az_iot_su_service_error hinted
      = { .code = 503000, .message = "", .tracking_id = "", .retry_after_ms = 1000u };
  struct
  {
    az_iot_result result;
    az_iot_su_error_action action;
    const az_iot_su_service_error* service_error;
  } verdicts[] = {
    { AZ_IOT_ERR_NOT_CONNECTED, AZ_IOT_SU_ERROR_ACTION_RETRY, NULL },
    { AZ_IOT_ERR_DPS, AZ_IOT_SU_ERROR_ACTION_RESEND_AGENT_INFO, NULL },
    { AZ_IOT_ERR_DPS, AZ_IOT_SU_ERROR_ACTION_RETRY_AFTER, &hinted },
  };

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_GET_UPDATE);
  /* The application asks again, bypassing the fallback, which stays armed. */
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 2);

  for (size_t i = 0; i < sizeof(verdicts) / sizeof(verdicts[0]); ++i)
  {
    assert_true(fx->su._internal.retry._internal.due_ms > az_iot_time_mono_ms());
    fx->chan.result_cb(
        AZ_IOT_SU_OP_GET_UPDATE,
        verdicts[i].result,
        verdicts[i].action,
        verdicts[i].service_error,
        fx->chan.engine_ctx);
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    assert_int_equal(fx->chan.request_update_count, 3 + i);
  }
}

/* Likewise for a report: a fallback armed by a fetch does not hold a report
 * retried after a session loss. */
static void a_stale_fallback_does_not_hold_an_excluded_report_retry(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;
  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms() + 60000u;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_NOT_CONNECTED,
      AZ_IOT_SU_ERROR_ACTION_RETRY,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
}

/* A retryable verdict delivered from inside report() keeps the report queued
 * and paced, rather than being cleared by report() returning OK. */
static void a_synchronous_retryable_report_verdict_is_not_lost(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_REPORT_STATUS);
  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();

  fx->chan.report_sync_retry_once = true;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
  assert_true(fx->su._internal.device_properties_report_pending);
  assert_true(fx->su._internal.report_paced);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 2);
}

/** @brief A payload the client refuses as malformed, whose workflow id is "wf-refused". */
#define REFUSED_PATCH \
  "{\"workflowId\":\"wf\\u002drefused\",\"updateManifest\":\"{}\",\"fileUrls\":{\"f\":1}}"

/* A refused update with a known workflow id is reported FAILED once, from the
 * tick, so the service stops offering it; nothing runs. */
static void a_refused_update_is_reported_failed(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar2";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);

  inject_patch(fx, REFUSED_PATCH);
  assert_int_equal(fx->refused_count, 1);
  assert_int_equal(fx->last_refused_reason, AZ_IOT_ERR_PROTOCOL);
  assert_int_equal(fx->chan.report_count, 0);

  pump(fx, 5);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal((int)fx->log.op_count, 0);
  assert_int_equal(fx->chan.report_count, 1);
  assert_string_equal(fx->chan.last_workflow_id, "wf-refused");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_AGENT_CORE);
  assert_int_equal(fx->chan.last_report.result_code, -(int32_t)AZ_IOT_SU_FACILITY_REFUSED);
  assert_string_equal(fx->chan.last_extended, "b0000002");
  assert_int_equal(fx->chan.last_report.step_results_count, 0);
  assert_true(fx->chan.last_had_installed_update_id);
  assert_string_equal(fx->chan.last_installed_version, "1.0");
  assert_int_equal(fx->completed_count, 0);
  assert_int_equal(fx->accepted_report_count, 1);
  assert_string_equal(fx->accepted_workflow_id, "wf-refused");
  assert_int_equal(fx->accepted_report_outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_ACCEPTED);

  /* The service re-offers a FAILED workflow: refused again, not reported again. */
  inject_patch(fx, REFUSED_PATCH);
  assert_int_equal(fx->refused_count, 2);
  pump(fx, 5);
  assert_int_equal(fx->chan.report_count, 1);
}

/* REPORT_ACCEPTED carries the refused update's report as sent, though the
 * installed update id changed before the verdict. */
static void a_refused_update_report_is_accepted_as_sent(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar2";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.0";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  inject_patch(fx, REFUSED_PATCH);
  pump(fx, 3);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_IN_FLIGHT);
  assert_string_equal(fx->chan.last_installed_version, "1.0");

  device_properties.installed_update_id.version = "1.1";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_OK,
      AZ_IOT_SU_ERROR_ACTION_NONE,
      NULL,
      fx->chan.engine_ctx);
  assert_int_equal(fx->accepted_report_count, 1);
  assert_string_equal(fx->accepted_workflow_id, "wf-refused");
  assert_true(fx->accepted_has_installed);
  assert_string_equal(fx->accepted_installed[2], "1.0");
}

/* The workflow id is found wherever it sits: a property refused before it is
 * read does not hide it. */
static void a_refused_update_is_reported_whatever_its_property_order(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  inject_patch(
      fx,
      "{\"fileUrls\":{\"f\":1,\"g\":{\"x\":[1]}},\"workflowId\":\"wf-refused\","
      "\"updateManifest\":\"{}\"}");
  assert_int_equal(fx->refused_count, 1);
  pump(fx, 5);
  assert_int_equal(fx->chan.report_count, 1);
  assert_string_equal(fx->chan.last_workflow_id, "wf-refused");
  assert_string_equal(fx->chan.last_extended, "b0000002");
}

/* A refused update's report the service asks to resend with the agent
 * information stays owed and is sent again. */
static void a_refused_update_report_is_resent_with_agent_info(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  inject_patch(fx, REFUSED_PATCH);
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, 1);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RESEND_AGENT_INFO,
      &(az_iot_su_service_error){ .code = 409001, .message = "", .tracking_id = "" },
      fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_OWED);
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, 2);
  assert_string_equal(fx->chan.last_workflow_id, "wf-refused");
}

/* A conflict on a refused update's report is abandoned and, as for any report,
 * queues one update check. */
static void a_conflicting_refused_update_report_queues_a_check(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  fx->chan.report_verdict_deferred = true;
  inject_patch(fx, REFUSED_PATCH);
  pump(fx, 3);
  int checks = fx->chan.request_update_count;

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_RECHECK,
      &(az_iot_su_service_error){ .code = 409000, .message = "", .tracking_id = "" },
      fx->chan.engine_ctx);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_int_equal(fx->completed_count, 0);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_NONE);
  pump(fx, 3);
  assert_int_equal(fx->chan.request_update_count, checks + 1);
  assert_int_equal(fx->chan.report_count, 1);
}

/* The active workflow's id, refused on redelivery, is not reported FAILED: its
 * own reports speak for it. */
static void a_refused_redelivery_of_the_active_workflow_is_not_reported(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);

  inject_patch(
      fx,
      "{\"workflowId\":\"51552a54-765e-419f-892a-c822549b6f38\",\"updateManifest\":\"{}\","
      "\"fileUrls\":{\"f\":1}}");
  assert_int_equal(fx->refused_count, 1);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_NONE);

  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  for (int i = 0; i < fx->chan.report_count; ++i)
  {
    assert_true(fx->chan.outcomes[i] != AZ_IOT_SU_OUTCOME_FAILED);
  }
}

/* A refused update's report holds update checks until it settles: a retryable
 * verdict sends it again after the backoff, a fatal one drops it. */
static void a_refused_update_report_is_retried_then_dropped(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  inject_patch(fx, REFUSED_PATCH);
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, 1);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_IN_FLIGHT);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  int checks = fx->chan.request_update_count;
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_OWED);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, 1);
  assert_int_equal(fx->chan.request_update_count, checks);

  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, 2);
  assert_string_equal(fx->chan.last_workflow_id, "wf-refused");
  assert_int_equal(fx->chan.request_update_count, checks);

  fx->chan.result_cb(
      AZ_IOT_SU_OP_REPORT_STATUS,
      AZ_IOT_ERR_DPS,
      AZ_IOT_SU_ERROR_ACTION_FATAL,
      &(az_iot_su_service_error){ .code = 400000, .message = "", .tracking_id = "" },
      fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_NONE);
  pump(fx, 3);
  assert_int_equal(fx->chan.report_count, 2);
  assert_int_equal(fx->chan.request_update_count, checks + 1);
}

/* A refused update's report the channel cannot take yet stays owed; one for an
 * update since superseded by an accepted workflow is not sent. */
/* A refused update's report the channel could not take for want of memory is
 * sent once it can. */
static void a_refused_update_report_survives_out_of_memory(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_result = AZ_IOT_ERR_OUT_OF_MEMORY;
  inject_patch(fx, REFUSED_PATCH);
  pump(fx, 3);
  assert_true(fx->chan.report_count > 0);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_OWED);

  fx->chan.report_result = AZ_IOT_OK;
  pump(fx, 3);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_ACCEPTED);
  assert_string_equal(fx->chan.last_workflow_id, "wf-refused");
}

static void an_accepted_workflow_drops_an_owed_refused_report(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_result = AZ_IOT_ERR_BUSY;
  inject_patch(fx, REFUSED_PATCH);
  pump(fx, 3);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_OWED);

  fx->chan.report_result = AZ_IOT_OK;
  int sent = fx->chan.report_count;
  inject_patch(fx, signed_patch());
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_NONE);
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->chan.report_count > sent);
  for (int i = sent; i < fx->chan.report_count; ++i)
  {
    assert_string_equal(fx->chan.workflow_ids[i], "51552a54-765e-419f-892a-c822549b6f38");
  }
}

/* A retryable verdict on a refused update's report that a workflow accepted
 * since has superseded neither re-owes it nor arms a backoff. */
static void an_accepted_workflow_drops_an_in_flight_refused_report(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  fx->chan.report_verdict_deferred = true;
  inject_patch(fx, REFUSED_PATCH);
  pump(fx, 3);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_IN_FLIGHT);

  int sent = fx->chan.report_count;
  inject_patch(fx, signed_patch());
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_SUPERSEDED);
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_int_equal(fx->su._internal.refused_report.state, AZ_IOT_SU_REFUSED_REPORT_NONE);

  fx->chan.report_verdict_deferred = false;
  pump(fx, 40);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_true(fx->chan.report_count > sent);
  for (int i = sent; i < fx->chan.report_count; ++i)
  {
    assert_string_equal(fx->chan.workflow_ids[i], "51552a54-765e-419f-892a-c822549b6f38");
  }
}

/* A late verdict for an older report does not pace a report the application
 * queued since. */
static void a_late_report_verdict_does_not_pace_a_newer_report(void** state)
{
  fixture* fx = (fixture*)*state;
  finish_with_report_unacknowledged(fx);
  int sent = fx->chan.report_count;

  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar2";
  device_properties.installed_update_id.provider = "Contoso";
  device_properties.installed_update_id.name = "Foobar";
  device_properties.installed_update_id.version = "1.1";
  assert_int_equal(
      az_iot_su_client_update_device_properties(&fx->su, &device_properties), AZ_IOT_OK);
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_true(fx->su._internal.retry._internal.due_ms > az_iot_time_mono_ms());

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
}

/* The fallback doubles to a cap, and an accepted operation resets it. */
static void the_fallback_backs_off_and_resets_on_success(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);
  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);

  for (uint32_t attempt = 1u; attempt <= 10u; ++attempt)
  {
    uint64_t before = az_iot_time_mono_ms();
    deliver_no_hint_retry(fx, AZ_IOT_SU_OP_GET_UPDATE);
    assert_fallback_delay(fx, before, attempt);
  }

  fx->chan.result_cb(
      AZ_IOT_SU_OP_GET_UPDATE, AZ_IOT_OK, AZ_IOT_SU_ERROR_ACTION_NONE, NULL, fx->chan.engine_ctx);
  assert_int_equal(fx->su._internal.retry._internal.attempt, 0);
  assert_int_equal(fx->su._internal.retry._internal.due_ms, 0);
}

/* The mirror case: a synchronous TERMINAL verdict must not be retried, or the
 * test above would pass for an engine that simply never clears the slot. */
static void a_synchronous_terminal_verdict_is_not_retried(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  fx->chan.result_is_synchronous = true;
  fx->chan.synchronous_action = AZ_IOT_SU_ERROR_ACTION_FATAL;

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);
}

/* One pending slot, newest wins: two requests before a do_work() issue one
 * fetch, not two. This is the documented public contract. */
static void two_requests_before_do_work_issue_only_the_newest(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  assert_int_equal(az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);
  assert_int_equal(fx->chan.last_request_operation, AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE);

  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.request_update_count, 1);
}

/* A report the channel cannot take right now must not be lost. Most callers are
 * state transitions that discard the result, so the engine has to re-arm it
 * itself -- and a status report is the only record the service gets of what
 * this device did. */
static void a_refused_report_is_re_armed_and_resent(void** state)
{
  fixture* fx = (fixture*)*state;
  open_to_connected(fx);

  /* Drain the startup report so the next one is the interesting one. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  int before = fx->chan.report_count;

  fx->chan.report_result = AZ_IOT_ERR_BUSY;
  inject_patch(fx, signed_patch());
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_true(fx->chan.report_count > before);
  /* Refused, so the engine must be holding it for another go. */
  assert_true(fx->su._internal.device_properties_report_pending);

  fx->chan.report_result = AZ_IOT_OK;
  int refused = fx->chan.report_count;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_true(fx->chan.report_count > refused);
  assert_false(fx->su._internal.device_properties_report_pending);
}

static void a_request_on_a_null_client_is_rejected(void** state)
{
  (void)state;
  assert_int_equal(az_iot_su_client_request_update(NULL, UT_TIMEOUT_MS), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_client_request_onboarding_update(NULL, UT_TIMEOUT_MS), AZ_IOT_ERR_INVALID_ARG);
}

static az_iot_su_channel_dps* wire_channel(fixture* fx)
{
  return (az_iot_su_channel_dps*)fx->su._internal.channel.ctx;
}

static int setup_wire_error_case(void** state)
{
  const su_error_case* row = (const su_error_case*)*state;
  int result = setup(state);
  fixture* fx = (fixture*)*state;
  fx->error_case = row;
  az_iot_su_client_deinit(&fx->su);
  az_iot_test_connection_client_deinit(&fx->conn);
  az_iot_connection_client_options opts = { 0 };
  opts.device_id = "ut-device";
  opts.dps.id_scope = "0ne00000000";
  opts.dps.registration_id = "ut-device";
  opts.dps_hold_timeout_ms = 60000;
  opts.crypto = &fx->crypto.base;
  opts.mqtt_adapter = az_iot_mock_mqtt_get_adapter_for_version(AZ_IOT_MQTT_VERSION_3_1_1);
  assert_int_equal(az_iot_test_connection_client_init(&fx->conn, &opts), AZ_IOT_OK);

  az_iot_su_platform_hooks hooks;
  init_hooks(fx, &hooks, &fx->crypto);
  az_iot_su_device_properties device_properties = { 0 };
  device_properties.manufacturer = "Contoso";
  device_properties.model = "Foobar";
  device_properties.installed_update_id = (az_iot_su_update_id_info){ "Contoso", "Foobar", "1.0" };
  az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
  su_opts.hooks = &hooks;
  su_opts.root_keys = k_root_keys;
  su_opts.root_key_count = sizeof(k_root_keys) / sizeof(k_root_keys[0]);
  su_opts.device_properties = &device_properties;
  su_opts.workspace = fx->workspace;
  su_opts.workspace_size = sizeof(fx->workspace);
  assert_int_equal(az_iot_su_client_init(&fx->su, &fx->conn, &su_opts), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);

  assert_int_equal(az_iot_connection_client_open(&fx->conn), AZ_IOT_OK);
  fx->mock = az_iot_mock_mqtt_adapter_last_client();
  assert_non_null(fx->mock);
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  const az_iot_mock_call* sub
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(fx->mock, sub->packet_id, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  az_iot_mock_mqtt_client_clear_calls(fx->mock);
  return result;
}

static void wire_response(
    fixture* fx,
    const char* rid,
    int32_t status,
    const char* query,
    const char* body)
{
  char topic[256];
  int n = snprintf(
      topic, sizeof(topic), "$dps/registrations/res/%d/?$rid=%s%s", (int)status, rid, query);
  assert_true(n > 0 && (size_t)n < sizeof(topic));
  assert_true(az_iot_mock_mqtt_client_inject_message(
      fx->mock, topic, (const uint8_t*)body, strlen(body), AZ_IOT_MQTT_QOS_1));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
}

static void wire_pending_response(fixture* fx, int32_t status, const char* query, const char* body)
{
  assert_true(wire_channel(fx)->request_pending);
  char rid[64];
  copy_str(rid, sizeof(rid), wire_channel(fx)->pending_rid);
  wire_response(fx, rid, status, query, body);
}

/**
 * @brief Brings a provisioning session up for the next operation once the last one ended: the hub
 * session that took over is connected, then ended for it. Points fx->mock at the new session.
 */
static void wire_session_for_next_operation(fixture* fx)
{
  if (az_iot_connection_client__dps_session_ready(&fx->conn))
  {
    return;
  }
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_non_null(fx->conn.active_client);
  az_iot_mock_mqtt_client* hub = az_iot_mock_mqtt_client_from(fx->conn.active_client);
  if (az_iot_connection_client_get_state(&fx->conn, AZ_IOT_CONN_SCOPE_HUB)
      != AZ_IOT_CONN_STATE_CONNECTED)
  {
    assert_true(az_iot_mock_mqtt_client_inject_connected(hub, AZ_IOT_OK));
    assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  }
  /* The operation is refused, then the channel asks for a session. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_non_null(az_iot_mock_mqtt_client_last_of(hub, AZ_IOT_MOCK_CALL_DISCONNECT));
  assert_null(fx->conn.dps_mqtt);
  assert_true(az_iot_mock_mqtt_client_inject_disconnected(hub));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_null(fx->conn.active_client);
  assert_non_null(fx->conn.dps_mqtt);
  fx->mock = az_iot_mock_mqtt_client_from(fx->conn.dps_mqtt);
  assert_true(az_iot_mock_mqtt_client_inject_connected(fx->mock, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  const az_iot_mock_call* sub
      = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_SUBSCRIBE);
  assert_non_null(sub);
  assert_true(az_iot_mock_mqtt_client_inject_suback(fx->mock, sub->packet_id, AZ_IOT_OK));
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  assert_true(az_iot_connection_client__dps_session_ready(&fx->conn));
}

static void wire_fetch(fixture* fx, az_iot_su_operation operation)
{
  assert_int_equal(
      operation == AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE
          ? az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS)
          : az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS),
      AZ_IOT_OK);
  wire_session_for_next_operation(fx);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_true(wire_channel(fx)->request_pending);
  assert_int_equal(wire_channel(fx)->pending_operation, operation);
}

/* Complete a real mock-MQTT fetch and installation, acknowledging progress but
 * withholding the terminal report's service verdict. */
static void wire_finish_unacknowledged(fixture* fx)
{
  wire_fetch(fx, AZ_IOT_SU_OP_GET_UPDATE);
  char offer[4096];
  int n = snprintf(offer, sizeof(offer), "{\"updateMetadata\":%s}", signed_patch());
  assert_true(n > 0 && (size_t)n < sizeof(offer));
  wire_pending_response(fx, 200, "", offer);
  assert_int_equal(az_iot_connection_client_do_work(&fx->conn, 0), AZ_IOT_OK);
  wire_response(
      fx,
      "1",
      200,
      "",
      "{\"operationId\":\"op-1\",\"status\":\"assigned\","
      "\"registrationState\":{\"registrationId\":\"ut-device\","
      "\"assignedHub\":\"myhub.azure-devices.net\",\"deviceId\":\"assigned-device\"}}");

  for (int i = 0; i < 80; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    if (wire_channel(fx)->request_pending)
    {
      assert_int_equal(wire_channel(fx)->pending_operation, AZ_IOT_SU_OP_REPORT_STATUS);
      if (fx->su._internal.terminal_report_in_flight
          && (az_iot_su_client_get_state(&fx->su) == AZ_IOT_SU_STATE_IDLE
              || az_iot_su_client_get_state(&fx->su) == AZ_IOT_SU_STATE_FAILED))
      {
        assert_true(fx->su._internal.report_owed);
        assert_true(fx->log.have_persist);
        return;
      }
      wire_pending_response(fx, 200, "", "");
    }
  }
  fail_msg("terminal report was not published");
}

static void assert_wire_pumps_do_not_publish(fixture* fx, size_t sent)
{
  for (int i = 0; i < 3; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH), sent);
}

static void catalog_engine_error(void** state)
{
  fixture* fx = (fixture*)*state;
  const su_error_case* row = fx->error_case;
  bool report = row->operation == AZ_IOT_SU_OP_REPORT_STATUS;
  if (report)
  {
    wire_finish_unacknowledged(fx);
  }
  else
  {
    memcpy(wire_channel(fx)->agent_info_etag, "cached-agent", sizeof("cached-agent"));
    memcpy(wire_channel(fx)->service_config_etag, "cached-config", sizeof("cached-config"));
    wire_fetch(fx, row->operation);
  }
  uint64_t deadline = fx->su._internal.pending_fetch_deadline_ms;
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  uint8_t first_payload[AZ_IOT_MOCK_PAYLOAD_MAX];
  size_t first_len = pub->payload_len;
  memcpy(first_payload, pub->payload, first_len);
  char original_rid[64];
  copy_str(original_rid, sizeof(original_rid), wire_channel(fx)->pending_rid);
  size_t installs = count_ops(&fx->log, OP_INSTALL);
  size_t applies = count_ops(&fx->log, OP_APPLY);
  size_t hook_calls = fx->log.op_count;
  if (report && fx->log.download_result == AZ_IOT_SU_RESULT_FAILURE)
  {
    assert_non_null(strstr((const char*)pub->payload, "\"outcome\":\"FAILED\""));
    assert_non_null(strstr((const char*)pub->payload, "\"failureOrigin\":\"AGENT_CORE\""));
    assert_non_null(strstr((const char*)pub->payload, "\"stepResults\":{\"step_0\":"));
    assert_non_null(
        strstr((const char*)pub->payload, "\"resultDetails\":\"catalog failure detail\""));
    assert_non_null(strstr((const char*)pub->payload, "\"resultDetails\":\"catalog step detail\""));
  }
  size_t sent = az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  static uint8_t checkpoint[AZ_IOT_SU_STATE_BLOB_MAX_SIZE(
      AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE,
      AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE,
      AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES)];
  size_t checkpoint_len = fx->log.persist_len;
  memcpy(checkpoint, fx->log.persist_blob, checkpoint_len);

  char body[512];
  (void)su_error_body_build(row, body, sizeof(body));
  wire_response(fx, "su999999", row->status, row->query, body);
  assert_true(wire_channel(fx)->request_pending);
  assert_string_equal(wire_channel(fx)->pending_rid, original_rid);
  assert_int_equal(fx->abandoned_count, 0);
  uint64_t before = az_iot_time_mono_ms();
  wire_pending_response(fx, row->status, row->query, body);
  assert_false(wire_channel(fx)->request_pending);
  assert_int_equal(count_ops(&fx->log, OP_INSTALL), installs);
  assert_int_equal(count_ops(&fx->log, OP_APPLY), applies);

  bool recheck = row->action == AZ_IOT_SU_ERROR_ACTION_RECHECK;
  /* Deferred to the next scheduled check: ends now, no backoff. */
  bool deferred = row->action == AZ_IOT_SU_ERROR_ACTION_RETRY_NEXT_CHECK && row->delay_ms == 0;
  bool terminal = row->action == AZ_IOT_SU_ERROR_ACTION_FATAL
      || row->action == AZ_IOT_SU_ERROR_ACTION_PROCEED || recheck || deferred;
  if (terminal)
  {
    assert_int_equal(fx->abandoned_count, 1);
    assert_int_equal(fx->last_abandoned_operation, row->operation);
    assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_DPS);
    assert_int_equal(fx->last_error_code, row->numeric);
    assert_string_equal(fx->last_error_text, row->code);
    assert_string_equal(fx->last_tracking_id, "catalog-track");
    assert_int_equal(fx->su._internal.fetch_in_flight, 0);
    assert_false(fx->su._internal.device_properties_report_pending);
    if (recheck)
    {
      /* A conflict queues a check on the route last requested, with the default timeout. */
      assert_true(report);
      assert_int_equal(fx->su._internal.pending_fetch, SU_FETCH_REGULAR);
      assert_false(fx->su._internal.pending_fetch_paced);
      assert_true(
          fx->su._internal.pending_fetch_deadline_ms
          <= az_iot_time_mono_ms() + AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS);
      assert_true(
          fx->su._internal.pending_fetch_deadline_ms
          >= before + AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS);
    }
    else
    {
      assert_int_equal(fx->su._internal.pending_fetch, 0);
      assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);
    }
    if (report)
    {
      assert_false(fx->su._internal.report_owed);
      assert_false(fx->log.have_persist);
      if (recheck)
      {
        assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
        assert_int_equal(
            az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH), sent + 1);
        assert_true(wire_channel(fx)->request_pending);
        assert_int_equal(wire_channel(fx)->pending_operation, AZ_IOT_SU_OP_GET_UPDATE);
        assert_wire_pumps_do_not_publish(fx, sent + 1);
      }
      else
      {
        assert_wire_pumps_do_not_publish(fx, sent);
      }
      wire_response(fx, original_rid, 200, "", "");
      assert_int_equal(fx->abandoned_count, 1);
      if (!recheck)
      {
        /* Recovery is an explicit application poll, not acceptance of the report. */
        wire_fetch(fx, AZ_IOT_SU_OP_GET_UPDATE);
      }
      wire_response(fx, original_rid, 200, "", "");
      assert_true(wire_channel(fx)->request_pending);
      assert_int_not_equal(fx->su._internal.fetch_in_flight, 0);
      char next_offer[4096];
      int n = snprintf(
          next_offer,
          sizeof(next_offer),
          "{\"updateMetadata\":%s}",
          build_patch("bbbbbbbb-0000-0000-0000-000000000002"));
      assert_true(n > 0 && (size_t)n < sizeof(next_offer));
      wire_pending_response(fx, 200, "", next_offer);
      assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_MANIFEST_RECEIVED);
      static const char next_id[] = "bbbbbbbb-0000-0000-0000-000000000002";
      assert_int_equal(fx->su._internal.active_workflow_id_len, sizeof(next_id) - 1);
      assert_memory_equal(fx->su._internal.active_workflow_id, next_id, sizeof(next_id) - 1);
    }
    else
    {
      assert_wire_pumps_do_not_publish(fx, sent);
      if (deferred)
      {
        /* No backoff: the next scheduled check is not paced. */
        assert_int_equal(fx->su._internal.retry._internal.due_ms, 0);
        assert_int_equal(
            row->operation == AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE
                ? az_iot_su_client_request_onboarding_update(&fx->su, UT_TIMEOUT_MS)
                : az_iot_su_client_request_update(&fx->su, UT_TIMEOUT_MS),
            AZ_IOT_OK);
        assert_int_not_equal(fx->su._internal.pending_fetch, 0);
        assert_false(fx->su._internal.pending_fetch_paced);
      }
    }
    return;
  }

  assert_int_equal(fx->abandoned_count, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, deadline);
  if (report)
  {
    assert_true(fx->su._internal.report_owed);
    assert_true(fx->log.have_persist);
    assert_int_equal(fx->log.persist_len, checkpoint_len);
    assert_memory_equal(fx->log.persist_blob, checkpoint, checkpoint_len);
  }
  bool corrective = row->action == AZ_IOT_SU_ERROR_ACTION_RESEND_AGENT_INFO;
  if (!corrective)
  {
    if (row->delay_ms != 0)
    {
      assert_true(wire_channel(fx)->retry_after_deadline_ms >= before + row->delay_ms);
    }
    /* A throttle's named delay replaces the backoff; on a 5xx it is only a floor. */
    if (row->delay_ms != 0 && row->action == AZ_IOT_SU_ERROR_ACTION_RETRY_AFTER)
    {
      assert_int_equal(fx->su._internal.retry._internal.due_ms, 0);
    }
    else
    {
      assert_fallback_delay(fx, before, 1);
    }
    assert_wire_pumps_do_not_publish(fx, sent);
    if (row->delay_ms != 0)
    {
      wire_channel(fx)->retry_after_deadline_ms = az_iot_time_mono_ms();
    }
    /* A named throttle delay is the only gate: it resends with no backoff armed. */
    if (row->delay_ms == 0 || row->action != AZ_IOT_SU_ERROR_ACTION_RETRY_AFTER)
    {
      if (row->delay_ms != 0)
      {
        assert_wire_pumps_do_not_publish(fx, sent);
      }
      fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
    }
  }
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH), sent + 1);
  assert_true(wire_channel(fx)->request_pending);
  assert_int_equal(wire_channel(fx)->pending_operation, row->operation);
  assert_string_not_equal(wire_channel(fx)->pending_rid, original_rid);
  pub = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  if (corrective)
  {
    assert_string_equal(wire_channel(fx)->agent_info_etag, "");
    assert_string_equal(wire_channel(fx)->service_config_etag, "");
    assert_non_null(strstr((const char*)pub->payload, "\"agentInfo\":"));
    assert_non_null(strstr((const char*)pub->payload, "\"agentSdkVersion\":"));
    assert_non_null(strstr((const char*)pub->payload, "\"agentProfile\":"));
    assert_non_null(strstr((const char*)pub->payload, "\"manufacturer\":\"Contoso\""));
    assert_non_null(strstr((const char*)pub->payload, "\"model\":\"Foobar\""));
    assert_null(strstr((const char*)pub->payload, "Etag"));
  }
  else
  {
    assert_int_equal(pub->payload_len, first_len);
    assert_memory_equal(pub->payload, first_payload, first_len);
  }
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, deadline);
  wire_response(fx, original_rid, 200, "", "");
  assert_true(wire_channel(fx)->request_pending);
  assert_int_equal(fx->abandoned_count, 0);
  if (report)
  {
    assert_true(fx->su._internal.report_owed);
    assert_true(fx->log.have_persist);
    wire_pending_response(fx, 200, "", "");
    assert_false(fx->su._internal.report_owed);
    /* A FAILED workflow leaves only its retry record. */
    bool failed = fx->su._internal.pending_outcome == AZ_IOT_SU_OUTCOME_FAILED;
    assert_int_equal(fx->log.have_persist, failed);
    assert_int_equal(fx->su._internal.checkpoint_retry, failed);
    assert_int_equal(count_ops(&fx->log, OP_INSTALL), installs);
    assert_int_equal(count_ops(&fx->log, OP_APPLY), applies);
    assert_int_equal(fx->log.op_count, hook_calls);
    assert_wire_pumps_do_not_publish(fx, sent + 1);
  }
  else
  {
    fx->su._internal.pending_fetch_deadline_ms = az_iot_time_mono_ms();
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
    assert_false(wire_channel(fx)->request_pending);
    assert_int_equal(fx->abandoned_count, 1);
    assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
    assert_int_equal(fx->last_abandoned_operation, row->operation);
  }
}

static void a_correlated_empty_200_report_is_accepted(void** state)
{
  fixture* fx = (fixture*)*state;
  wire_finish_unacknowledged(fx);
  size_t sent = az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  wire_pending_response(fx, 200, "", "");
  assert_int_equal(fx->abandoned_count, 0);
  assert_false(fx->su._internal.report_owed);
  assert_false(fx->log.have_persist);
  assert_wire_pumps_do_not_publish(fx, sent);
}

static void add_failure_details(const az_iot_su_event* event, void* user_ctx)
{
  fixture* fx = (fixture*)user_ctx;
  if (event->kind == AZ_IOT_SU_EVENT_WORKFLOW_STATE_CHANGED
      && event->state == AZ_IOT_SU_STATE_FAILED)
  {
    /* Seed optional diagnostics before the engine persists and serializes the verdict. */
    fx->su._internal.install_result.result_details = AZ_SPAN_FROM_STR("catalog failure detail");
    fx->su._internal.step_results[0].result_details = AZ_SPAN_FROM_STR("catalog step detail");
  }
}

/* A resend verdict gets one full fetch. The same verdict on that full fetch
 * abandons the check instead of repeating it at pump frequency. */
static void a_repeated_resend_verdict_on_a_fetch_is_abandoned(void** state)
{
  fixture* fx = (fixture*)*state;
  static const char resend[]
      = "{\"errorCode\":400004,\"info\":{\"aduErrorCode\":\"OUTDATED_AGENT_INFO\"}}";
  memcpy(wire_channel(fx)->agent_info_etag, "cached-agent", sizeof("cached-agent"));
  wire_fetch(fx, AZ_IOT_SU_OP_GET_UPDATE);
  size_t sent = az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);

  wire_pending_response(fx, 400, "", resend);
  assert_int_equal(fx->abandoned_count, 0);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH), sent + 1);
  const az_iot_mock_call* pub = az_iot_mock_mqtt_client_last_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  assert_non_null(pub);
  assert_null(strstr((const char*)pub->payload, "Etag"));

  wire_pending_response(fx, 400, "", resend);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, AZ_IOT_SU_OP_GET_UPDATE);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_DPS);
  assert_int_equal(fx->last_error_code, 400004);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_wire_pumps_do_not_publish(fx, sent + 1);
}

static void a_retryable_failed_report_preserves_all_wire_fields(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->log.download_result = AZ_IOT_SU_RESULT_FAILURE;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, add_failure_details, fx), AZ_IOT_OK);
  catalog_engine_error(state);
}

static void a_service_delay_outside_the_fetch_budget_abandons(void** state)
{
  fixture* fx = (fixture*)*state;
  const su_error_case* row = fx->error_case;
  assert_int_equal(
      row->operation == AZ_IOT_SU_OP_GET_ONBOARDING_UPDATE
          ? az_iot_su_client_request_onboarding_update(&fx->su, 1000)
          : az_iot_su_client_request_update(&fx->su, 1000),
      AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  char rid[64];
  copy_str(rid, sizeof(rid), wire_channel(fx)->pending_rid);
  size_t sent = az_iot_mock_mqtt_client_count_of(fx->mock, AZ_IOT_MOCK_CALL_PUBLISH);
  char body[512];
  (void)su_error_body_build(row, body, sizeof(body));
  wire_pending_response(fx, row->status, row->query, body);
  assert_int_equal(fx->abandoned_count, 1);
  assert_int_equal(fx->last_abandoned_operation, row->operation);
  assert_int_equal(fx->last_abandoned_reason, AZ_IOT_ERR_TIMEOUT);
  assert_int_equal(fx->last_retry_after_ms, 2000);
  assert_int_equal(fx->last_error_code, row->numeric);
  assert_string_equal(fx->last_error_text, row->code);
  assert_int_equal(fx->su._internal.pending_fetch, 0);
  assert_int_equal(fx->su._internal.fetch_in_flight, 0);
  assert_int_equal(fx->su._internal.pending_fetch_deadline_ms, 0);
  assert_wire_pumps_do_not_publish(fx, sent);
  wire_response(fx, rid, row->status, row->query, body);
  assert_int_equal(fx->abandoned_count, 1);
  assert_false(wire_channel(fx)->request_pending);
}

#define SU_REGISTER_ENGINE_CASE(name, op, code, status, numeric, action, shape, query, delay) \
  { #name, catalog_engine_error, setup_wire_error_case, teardown, (void*)&name },

/* ------------------------------------------------------------------------- */
/* library mode                                                              */
/* ------------------------------------------------------------------------- */

/* A library-mode fixture: no platform hooks, so any hook call would crash. */
static int setup_library(void** state)
{
  assert_int_equal(setup(state), 0);
  fixture* fx = (fixture*)*state;
  az_iot_su_client_deinit(&fx->su);
  memset(&fx->chan, 0, sizeof(fx->chan));
  fx->chan.report_result = AZ_IOT_OK;
  init_fixture_client(fx, NULL);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, on_event, fx), AZ_IOT_OK);
  return 0;
}

/* Deliver `patch` and pump until the update is delegated. */
static void delegate(fixture* fx, const char* patch)
{
  int before = fx->update_available_count;
  inject_patch(fx, patch);
  for (int i = 0; i < 8 && fx->update_available_count == before; ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(fx->update_available_count, before + 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DELEGATED);
}

static az_iot_su_step_result lib_result(az_iot_su_outcome outcome)
{
  az_iot_su_step_result r = { 0 };
  r.outcome = outcome;
  r.failure_origin = (outcome == AZ_IOT_SU_OUTCOME_FAILED)
      ? AZ_IOT_SU_FAILURE_ORIGIN_DEVICE
      : AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE;
  return r;
}

static void library_mode_needs_no_platform_hooks_but_a_trust_store(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_device_properties device_properties = { .manufacturer = "Contoso", .model = "Foobar" };
  az_iot_su_client_config_options opts = az_iot_su_client_config_options_default();
  opts.root_keys = k_root_keys;
  opts.root_key_count = 1;
  opts.device_properties = &device_properties;
  opts.workspace = fx->workspace;
  opts.workspace_size = sizeof(fx->workspace);
  az_iot_su_client_deinit(&fx->su);

  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &opts),
      AZ_IOT_ERR_INVALID_ARG);
  opts.library_mode = true;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &opts),
      AZ_IOT_OK);
  az_iot_su_client_deinit(&fx->su);

  /* Nothing is handed over unverified. */
  opts.root_key_count = 0;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &opts),
      AZ_IOT_ERR_INVALID_ARG);
  opts.root_key_count = 1;
  opts.root_keys = NULL;
  assert_int_equal(
      az_iot_su_client__initialize_with_channel(&fx->su, &fx->channel, &fx->crypto.base, &opts),
      AZ_IOT_ERR_INVALID_ARG);
  opts.root_keys = k_root_keys;
  init_fixture_client(fx, NULL);
}

static int32_t stub_choose_related_file(
    const az_iot_su_client_update_manifest* manifest,
    const az_iot_su_client_update_manifest_file* file,
    uint32_t* out_related_file_index,
    void* user_ctx)
{
  (void)manifest;
  (void)file;
  (void)out_related_file_index;
  (void)user_ctx;
  return AZ_IOT_SU_RESULT_FAILURE;
}

static int32_t stub_build_file_from_related(
    const az_iot_su_client_update_manifest_file* file,
    const az_iot_su_client_update_manifest_file* related_file,
    uint32_t file_index,
    void* user_ctx)
{
  (void)file;
  (void)related_file;
  (void)file_index;
  (void)user_ctx;
  return AZ_IOT_SU_RESULT_FAILURE;
}

static az_iot_result init_with_options(fixture* fx, const az_iot_su_client_config_options* options)
{
  az_iot_su_client_deinit(&fx->su);
  return az_iot_su_client__initialize_with_channel(
      &fx->su, &fx->channel, &fx->crypto.base, options);
}

/* Download handlers are referenced; each needs both hooks and a distinct id of 1 to 64 printable
 * ASCII characters, and the client needs read_file_fn and managed mode. */
static void init_validates_download_handlers(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_platform_hooks hooks = fx->su._internal.hooks;
  az_iot_su_device_properties device_properties = { .manufacturer = "Contoso", .model = "Foobar" };
  az_iot_su_download_handler handlers[2] = {
    { "microsoft/delta:1", stub_choose_related_file, stub_build_file_from_related, NULL, NULL },
    { "contoso/delta:1", stub_choose_related_file, stub_build_file_from_related, NULL, NULL },
  };
  const az_iot_su_platform_hooks wired_hooks = hooks;
  char id_64[AZ_IOT_SU_MAX_DOWNLOAD_HANDLER_ID_SIZE + 1] = { 0 };
  memset(id_64, 'a', AZ_IOT_SU_MAX_DOWNLOAD_HANDLER_ID_SIZE);
  char id_65[AZ_IOT_SU_MAX_DOWNLOAD_HANDLER_ID_SIZE + 2] = { 0 };
  memset(id_65, 'a', AZ_IOT_SU_MAX_DOWNLOAD_HANDLER_ID_SIZE + 1);
  az_iot_su_client_config_options opts = az_iot_su_client_config_options_default();
  opts.hooks = &hooks;
  opts.root_keys = k_root_keys;
  opts.root_key_count = 1;
  opts.device_properties = &device_properties;
  opts.workspace = fx->workspace;
  opts.workspace_size = sizeof(fx->workspace);
  opts.download_handlers = handlers;
  opts.download_handler_count = 2;

  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_OK);
  assert_ptr_equal(fx->su._internal.download_handlers, handlers);
  assert_int_equal(fx->su._internal.download_handler_count, 2);
  handlers[1].id = id_64;
  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_OK);

  const char* const invalid_ids[] = {
    NULL, "", "contoso/delta 1", id_65, "contoso/d\xC3\xA9lta:1", "microsoft/delta:1",
  };
  for (size_t i = 0; i < sizeof(invalid_ids) / sizeof(invalid_ids[0]); ++i)
  {
    handlers[1].id = invalid_ids[i];
    assert_int_equal(init_with_options(fx, &opts), AZ_IOT_ERR_INVALID_ARG);
  }
  handlers[1].id = "contoso/delta:1";

  handlers[1].choose_related_file_fn = NULL;
  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_ERR_INVALID_ARG);
  handlers[1].choose_related_file_fn = stub_choose_related_file;
  handlers[1].build_file_from_related_fn = NULL;
  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_ERR_INVALID_ARG);
  handlers[1].build_file_from_related_fn = stub_build_file_from_related;

  opts.download_handlers = NULL;
  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_ERR_INVALID_ARG);
  opts.download_handlers = handlers;

  /* Without read_file_fn neither the related file nor the built file can be verified. */
  hooks.read_file_fn = NULL;
  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_ERR_INVALID_ARG);
  hooks = wired_hooks;

  /* Library mode downloads nothing. */
  opts.library_mode = true;
  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_ERR_INVALID_ARG);
  opts.library_mode = false;

  opts.download_handler_count = 0;
  opts.download_handlers = NULL;
  assert_int_equal(init_with_options(fx, &opts), AZ_IOT_OK);
}

static void library_mode_hands_the_verified_update_to_the_application(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, build_patch("wf-lib"));

  /* Verified, and nothing of the SDK's workflow ran. */
  assert_true(count_ops(&fx->log, OP_VERIFY) > 0);
  assert_int_equal(fx->log.op_count, count_ops(&fx->log, OP_VERIFY));

  assert_non_null(fx->last_request);
  assert_non_null(fx->last_manifest);
  assert_true(az_span_is_content_equal(fx->last_request->workflow.id, AZ_SPAN_FROM_STR("wf-lib")));
  assert_int_equal(fx->last_request->file_urls_count, 1);
  assert_int_equal(fx->last_manifest->instructions.steps_count, 1);
  assert_true(
      az_span_is_content_equal(fx->last_manifest->update_id.version, AZ_SPAN_FROM_STR("1.1")));

  /* The pointers outlive the event and further ticks. */
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DELEGATED);
  assert_true(az_span_is_content_equal(fx->last_request->workflow.id, AZ_SPAN_FROM_STR("wf-lib")));
  assert_int_equal(fx->last_manifest->instructions.steps_count, 1);

  /* Nothing is stored, and a restart has nothing to resume. */
  assert_int_equal(az_iot_su_client_resume(&fx->su), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_reboot_state(&fx->su), AZ_IOT_SU_REBOOT_NONE);
}

static void library_mode_does_not_hand_over_an_unverified_update(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->log.verify_result = AZ_IOT_SU_RESULT_FAILURE;
  inject_patch(fx, build_patch("wf-bad"));
  pump(fx, 8);

  assert_int_equal(fx->update_available_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_workflow_id, "wf-bad");
}

/* The application is not offered an update whose step names a file with no URL. */
static void library_mode_does_not_hand_over_an_update_with_an_unresolved_file(void** state)
{
  fixture* fx = (fixture*)*state;
  inject_patch(fx, with_first_file_url_renamed(build_patch("wf-unresolved")));
  pump(fx, 8);

  assert_int_equal(fx->update_available_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_workflow_id, "wf-unresolved");
}

/* An update whose file ids are spelled with JSON escapes is offered to the application. */
static void library_mode_hands_over_an_update_with_escaped_file_ids(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, escaped_file_ids_patch());
  assert_int_equal(fx->last_manifest->instructions.steps_count, 2);
}

/* az_iot_su_parse_update_request() refuses a verified update with an unresolved step file, and
 * leaves its outputs zeroed. */
static void parsing_an_update_request_rejects_an_unresolved_step_file(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_client_update_request req;
  az_iot_su_client_update_manifest manifest;

  /* The same update resolves when its URLs are intact, also with escaped ids. */
  assert_int_equal(
      parse_with_roots(&fx->log, distinct_files_patch(), k_root_keys, 1, &req, &manifest),
      AZ_IOT_OK);
  assert_int_equal(
      parse_with_roots(&fx->log, escaped_file_ids_patch(), k_root_keys, 1, &req, &manifest),
      AZ_IOT_OK);

  /* No URL for a step file. */
  assert_int_equal(
      parse_with_roots(
          &fx->log,
          with_first_file_url_renamed(distinct_files_patch()),
          k_root_keys,
          1,
          &req,
          &manifest),
      AZ_IOT_ERR_INVALID_ARG);
  assert_true(all_zero(&req, sizeof(req)));
  assert_true(all_zero(&manifest, sizeof(manifest)));

  /* A step file the manifest does not describe. */
  char* patch = (char*)(uintptr_t)distinct_files_patch();
  const char needle[] = "[\\\"fa00000000000001\\\"],";
  char* at = strstr(patch, needle);
  assert_non_null(at);
  memcpy(at + 3, "fc", 2);
  assert_int_equal(
      parse_with_roots(&fx->log, patch, k_root_keys, 1, &req, &manifest), AZ_IOT_ERR_INVALID_ARG);
  assert_true(all_zero(&req, sizeof(req)));
  assert_true(all_zero(&manifest, sizeof(manifest)));
}

/* az_iot_su_parse_update_request() refuses a manifest the client does not support, and leaves
 * its outputs zeroed. */
static void parsing_an_update_request_rejects_an_unsupported_manifest(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_client_update_request request;
  az_iot_su_client_update_manifest manifest;

  for (size_t i = 0; i < sizeof(k_unsupported_manifests) / sizeof(k_unsupported_manifests[0]); ++i)
  {
    const unsupported_manifest* c = &k_unsupported_manifests[i];
    assert_int_equal(
        parse_with_roots(
            &fx->log,
            signed_patch_for_manifest(c->workflow_id, c->manifest, c->file_urls),
            k_root_keys,
            1,
            &request,
            &manifest),
        c->parse_result);
    assert_true(all_zero(&request, sizeof(request)));
    assert_true(all_zero(&manifest, sizeof(manifest)));
  }
}

/* The application is not offered an update whose manifest the client does not support. */
static void library_mode_does_not_hand_over_an_unsupported_manifest(void** state)
{
  fixture* fx = (fixture*)*state;
  for (size_t i = 0; i < sizeof(k_unsupported_manifests) / sizeof(k_unsupported_manifests[0]); ++i)
  {
    const unsupported_manifest* c = &k_unsupported_manifests[i];
    inject_patch(fx, signed_patch_for_manifest(c->workflow_id, c->manifest, c->file_urls));
    pump(fx, 8);

    assert_int_equal(fx->update_available_count, 0);
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
    assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
    assert_string_equal(fx->chan.last_workflow_id, c->workflow_id);
    assert_int_equal(
        fx->chan.last_report.step_results[0].extended_result_code,
        (int32_t)AZ_IOT_SU_EXTENDED_RESULT(AZ_IOT_SU_FACILITY_MANIFEST, c->manifest_error));
  }
}

/* Library mode hands over a mini manifest as it is. The application gets the full manifest with
 * az_iot_su_parse_detached_manifest() in its own storage, and reports one result per full
 * manifest step; the client keeps the mini manifest. */
static void library_mode_hands_over_a_mini_manifest(void** state)
{
  static char file[sizeof(g_detached_file)];
  fixture* fx = (fixture*)*state;
  const detached_manifest_case c = { 0 };
  delegate(fx, detached_manifest_patch(fx, "lib-mini", &c));
  const az_iot_su_client_update_manifest* mini = fx->last_manifest;
  assert_true(az_iot_su_manifest_is_detached(mini));
  assert_true(az_span_is_content_equal(
      mini->detached_manifest_file_id, AZ_SPAN_FROM_STR(SU_TEST_DETACHED_FILE_ID)));
  assert_int_equal(mini->instructions.steps_count, 0);

  copy_str(file, sizeof(file), g_detached_file);
  az_iot_su_client_update_manifest full;
  az_iot_su_client_update_manifest_file related_files[AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES];
  uint32_t error = 1;
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          mini,
          fx->last_request,
          az_span_create_from_str(file),
          &fx->crypto.base,
          related_files,
          AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES,
          &full,
          &error),
      AZ_IOT_OK);
  assert_int_equal(error, 0);
  assert_false(az_iot_su_manifest_is_detached(&full));
  assert_int_equal(full.instructions.steps_count, 2);

  const az_iot_su_client_update_request* request = NULL;
  const az_iot_su_client_update_manifest* manifest = NULL;
  assert_int_equal(az_iot_su_client_get_current_update(&fx->su, &request, &manifest), AZ_IOT_OK);
  assert_ptr_equal(manifest, mini);
  assert_true(az_iot_su_manifest_is_detached(manifest));

  az_iot_su_step_result success = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  az_iot_su_step_result steps[2]
      = { lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED), lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED) };
  assert_int_equal(
      az_iot_su_client_report_status(
          &fx->su, &success, steps, (int32_t)full.instructions.steps_count),
      AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_string_equal(fx->chan.last_workflow_id, "lib-mini");
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
}

/**
 * @brief Parse the mini manifest of @p c with az_iot_su_parse_update_request(), then its detached
 * manifest file (a copy of the one built, or @p file) with az_iot_su_parse_detached_manifest(),
 * into @p related_files of @p max_related_files.
 */
static az_iot_result parse_detached_manifest_case(
    fixture* fx,
    const detached_manifest_case* c,
    const char* file,
    az_iot_su_client_update_manifest_file* related_files,
    size_t max_related_files,
    az_iot_su_client_update_manifest* out_manifest,
    uint32_t* out_error)
{
  static char file_copy[sizeof(g_detached_file)];
  az_iot_su_client_update_request request;
  az_iot_su_client_update_manifest mini;
  assert_int_equal(
      parse_with_roots(
          &fx->log, detached_manifest_patch(fx, "stateless", c), k_root_keys, 1, &request, &mini),
      AZ_IOT_OK);
  assert_true(az_iot_su_manifest_is_detached(&mini));
  assert_int_equal(mini.instructions.steps_count, 0);
  copy_str(file_copy, sizeof(file_copy), (file != NULL) ? file : g_detached_file);

  az_iot_su_platform_hooks hooks;
  mock_crypto crypto;
  wire_hooks(&fx->log, &hooks, &crypto);
  return az_iot_su_parse_detached_manifest(
      &mini,
      &request,
      az_span_create_from_str(file_copy),
      &crypto.base,
      related_files,
      max_related_files,
      out_manifest,
      out_error);
}

/* az_iot_su_parse_update_request() hands over a mini manifest, and
 * az_iot_su_parse_detached_manifest() turns it and its file into the full manifest, or fails
 * closed with the sub-code of each check. */
static void a_mini_manifest_parses_into_its_full_manifest(void** state)
{
  static const char nested_full[]
      = "{\"manifestVersion\":\"5\",\"updateId\":{\"provider\":\"Contoso\",\"name\":\"Foobar\","
        "\"version\":\"1.1\"},\"detachedManifestFileId\":\"f00\",\"files\":{\"f00\":{"
        "\"fileName\":\"m.json\",\"sizeInBytes\":64,\"hashes\":{\"sha256\":\"" SU_TEST_FILE_HASH_B64
        "\"}}}}";
  static const char two_entries[]
      = "\"" SU_TEST_DETACHED_FILE_ID "\":{\"fileName\":\"m.json\",\"sizeInBytes\":10,\"hashes\":{"
        "\"sha256\":\"" SU_TEST_DETACHED_FILE_HASH_B64 "\"}},\"fOther\":{\"fileName\":\"o.json\","
        "\"sizeInBytes\":10,\"hashes\":{\"sha256\":\"" SU_TEST_DETACHED_FILE_HASH_B64 "\"}}";
  static const struct
  {
    detached_manifest_case shape;
    const char* file; /* NULL: the one built */
    az_iot_result result;
    uint32_t error;
  } cases[] = {
    { { 0 }, NULL, AZ_IOT_OK, 0 },
    { { .mini_files = two_entries },
      NULL,
      AZ_IOT_ERR_INVALID_ARG,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_ENTRY },
    { { .sha256 = SU_TEST_FILE_HASH_B64 },
      NULL,
      AZ_IOT_ERR_AUTH,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_HASH },
    { { .size_delta = 1 }, NULL, AZ_IOT_ERR_AUTH, AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_HASH },
    { { .detached_file = "{\"manifest\":\"{}\"}" },
      NULL,
      AZ_IOT_ERR_INVALID_ARG,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_INVALID },
    { { .version = "1.2" },
      NULL,
      AZ_IOT_ERR_INVALID_ARG,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_UPDATE_ID },
    { { .full_manifest = nested_full },
      NULL,
      AZ_IOT_ERR_INVALID_ARG,
      AZ_IOT_SU_MANIFEST_ERROR_DETACHED_NESTED },
  };
  fixture* fx = (fixture*)*state;
  static az_iot_su_client_update_manifest_file
      case_related_files[AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES];
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
  {
    az_iot_su_client_update_manifest manifest;
    memset(&manifest, 0xA5, sizeof(manifest));
    uint32_t error = 0xFFu;
    assert_int_equal(
        parse_detached_manifest_case(
            fx,
            &cases[i].shape,
            cases[i].file,
            case_related_files,
            AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES,
            &manifest,
            &error),
        cases[i].result);
    assert_int_equal(error, cases[i].error);
    if (cases[i].result == AZ_IOT_OK)
    {
      assert_int_equal(manifest.instructions.steps_count, 2);
      assert_int_equal(az_span_size(manifest.detached_manifest_file_id), 0);
      assert_true(az_span_is_content_equal(manifest.update_id.version, AZ_SPAN_FROM_STR("1.1")));
    }
    else
    {
      assert_true(all_zero(&manifest, sizeof(manifest)));
    }
  }

  /* The full manifest may replace the mini manifest it comes from. */
  az_iot_su_client_update_request request;
  az_iot_su_client_update_manifest manifest;
  az_iot_su_client_update_manifest_file related_files[AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES];
  const detached_manifest_case valid = { 0 };
  assert_int_equal(
      parse_with_roots(
          &fx->log,
          detached_manifest_patch(fx, "stateless", &valid),
          k_root_keys,
          1,
          &request,
          &manifest),
      AZ_IOT_OK);
  az_iot_su_platform_hooks hooks;
  mock_crypto crypto;
  wire_hooks(&fx->log, &hooks, &crypto);
  az_span file = az_span_create_from_str(g_detached_file);
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          &manifest,
          &request,
          file,
          &crypto.base,
          related_files,
          AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES,
          &manifest,
          NULL),
      AZ_IOT_OK);
  assert_int_equal(manifest.instructions.steps_count, 2);

  /* Bad arguments, each against a fresh mini manifest and intact detached file. */
  az_iot_su_client_update_manifest mini;
  assert_int_equal(
      parse_with_roots(
          &fx->log,
          detached_manifest_patch(fx, "stateless", &valid),
          k_root_keys,
          1,
          &request,
          &mini),
      AZ_IOT_OK);
  assert_true(az_iot_su_manifest_is_detached(&mini));
  file = az_span_create_from_str(g_detached_file);
  uint32_t error = 0xFFu;
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          NULL, &request, file, &crypto.base, related_files, 1, &manifest, &error),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(error, 0);
  assert_true(all_zero(&manifest, sizeof(manifest)));
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          &mini, NULL, file, &crypto.base, related_files, 1, &manifest, NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          &mini, &request, AZ_SPAN_EMPTY, &crypto.base, related_files, 1, &manifest, NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          &mini, &request, file, NULL, related_files, 1, &manifest, NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          &mini, &request, file, &crypto.base, NULL, 1, &manifest, NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          &mini,
          &request,
          file,
          &crypto.base,
          related_files,
          AZ_IOT_SU_MAX_LIMIT_COUNT + 1u,
          &manifest,
          NULL),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_parse_detached_manifest(
          &mini, &request, file, &crypto.base, related_files, 1, NULL, NULL),
      AZ_IOT_ERR_INVALID_ARG);
}

/* az_iot_su_parse_detached_manifest() of a delta full manifest fills the caller's related files
 * storage; storage too small keeps the first related files only and writes nothing past it. */
static void a_mini_manifest_parses_into_its_delta_full_manifest(void** state)
{
  static char file_urls[1024];
  static az_iot_su_client_update_manifest_file related_files[5];
  static const char* const k_related_ids[] = { "s0f0r0", "s0f0r1", "s0f1r0", "s0f1r1" };
  fixture* fx = (fixture*)*state;
  const char* step_urls = NULL;
  detached_manifest_case c = { 0 };
  c.full_manifest = delta_steps_manifest(1, 2, SU_TEST_DELTA_HANDLER_ID, 2, &step_urls);
  size_t used = 0;
  SU_TEST_APPEND(file_urls, used, "%s,%s", SU_TEST_DETACHED_FILE_URL, step_urls);
  c.file_urls = file_urls;

  for (size_t kept = 4; kept >= 3; --kept)
  {
    uint8_t untouched[sizeof(related_files[0])];
    memset(untouched, 0xA5, sizeof(untouched));
    memset(related_files, 0xA5, sizeof(related_files));
    az_iot_su_client_update_manifest manifest;
    uint32_t error = 0xFFu;
    assert_int_equal(
        parse_detached_manifest_case(fx, &c, NULL, related_files, kept, &manifest, &error),
        AZ_IOT_OK);
    assert_int_equal(error, 0);
    assert_int_equal(manifest.instructions.steps_count, 1);
    assert_int_equal(manifest.files_count, 2);
    assert_ptr_equal(manifest.related_files, related_files);
    assert_int_equal(manifest.related_files_count, kept);
    assert_true(az_span_is_content_equal(
        manifest.files[1].download_handler_id, AZ_SPAN_FROM_STR(SU_TEST_DELTA_HANDLER_ID)));
    assert_int_equal(manifest.files[0].related_files_index, 0);
    assert_int_equal(manifest.files[0].related_files_count, 2);
    assert_int_equal(manifest.files[1].related_files_index, 2);
    assert_int_equal(manifest.files[1].related_files_count, kept - 2u);
    for (size_t i = 0; i < kept; ++i)
    {
      assert_true(az_span_is_content_equal(
          related_files[i].id, az_span_create_from_str((char*)(uintptr_t)k_related_ids[i])));
    }
    assert_memory_equal(&related_files[kept], untouched, sizeof(untouched));
  }
}

/** @brief What an observer read with az_iot_su_client_get_current_update() on entering a state. */
typedef struct
{
  az_iot_su_client* su;
  az_iot_su_state at;
  bool seen;
  bool had_manifest;
  char workflow_id[32];
  char manifest_text[1024];
  int32_t signature_size;
  uint32_t file_urls_count;
} current_update_probe;

static void span_to_str(char* dst, size_t cap, az_span s)
{
  int32_t n = az_span_size(s);
  assert_true(n >= 0 && (size_t)n < cap);
  if (n > 0)
  {
    memcpy(dst, az_span_ptr(s), (size_t)n);
  }
  dst[n] = '\0';
}

static void read_current_update_on_state(const az_iot_su_event* event, void* ctx)
{
  current_update_probe* p = (current_update_probe*)ctx;
  if (event->kind != AZ_IOT_SU_EVENT_WORKFLOW_STATE_CHANGED || event->state != p->at)
  {
    return;
  }
  const az_iot_su_client_update_request* request = NULL;
  const az_iot_su_client_update_manifest* manifest = NULL;
  assert_int_equal(az_iot_su_client_get_current_update(p->su, &request, &manifest), AZ_IOT_OK);
  assert_non_null(request);
  p->seen = true;
  p->had_manifest = manifest != NULL;
  span_to_str(p->workflow_id, sizeof(p->workflow_id), request->workflow.id);
  span_to_str(p->manifest_text, sizeof(p->manifest_text), request->update_manifest);
  p->signature_size = az_span_size(request->update_manifest_signature);
  p->file_urls_count = request->file_urls_count;
}

static void current_update_is_readable_from_manifest_received_until_idle(void** state)
{
  fixture* fx = (fixture*)*state;
  const az_iot_su_client_update_request* request = NULL;
  const az_iot_su_client_update_manifest* manifest = NULL;
  assert_int_equal(
      az_iot_su_client_get_current_update(&fx->su, &request, &manifest), AZ_IOT_ERR_NOT_FOUND);
  assert_null(request);
  assert_null(manifest);
  assert_int_equal(
      az_iot_su_client_get_current_update(NULL, &request, &manifest), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_client_get_current_update(&fx->su, NULL, &manifest), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(
      az_iot_su_client_get_current_update(&fx->su, &request, NULL), AZ_IOT_ERR_INVALID_ARG);

  current_update_probe probe = { .su = &fx->su, .at = AZ_IOT_SU_STATE_MANIFEST_RECEIVED };
  assert_int_equal(
      az_iot_su_client_add_observer(&fx->su, read_current_update_on_state, &probe), AZ_IOT_OK);
  inject_patch(fx, build_patch("wf-current"));

  /* The whole offer, not yet verified, with the manifest already unescaped. */
  assert_true(probe.seen);
  assert_false(probe.had_manifest);
  assert_string_equal(probe.workflow_id, "wf-current");
  assert_non_null(strstr(probe.manifest_text, "{\"manifestVersion\":\"5\""));
  assert_null(strchr(probe.manifest_text, '\\'));
  assert_true(probe.signature_size > 0);
  assert_int_equal(probe.file_urls_count, 1);

  for (int i = 0; i < 8 && az_iot_su_client_get_state(&fx->su) != AZ_IOT_SU_STATE_DOWNLOAD_STARTED;
       ++i)
  {
    assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  }
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DOWNLOAD_STARTED);
  assert_int_equal(az_iot_su_client_get_current_update(&fx->su, &request, &manifest), AZ_IOT_OK);
  assert_non_null(manifest);
  assert_int_equal(manifest->instructions.steps_count, 1);
  assert_true(az_span_is_content_equal(manifest->update_id.version, AZ_SPAN_FROM_STR("1.1")));
  assert_true(az_span_is_content_equal(
      request->update_manifest, az_span_create_from_str(probe.manifest_text)));

  pump(fx, 64);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(
      az_iot_su_client_get_current_update(&fx->su, &request, &manifest), AZ_IOT_ERR_NOT_FOUND);
}

static void current_update_of_a_failed_workflow_has_no_manifest(void** state)
{
  fixture* fx = (fixture*)*state;
  fx->log.verify_result = AZ_IOT_SU_RESULT_FAILURE;
  current_update_probe probe = { .su = &fx->su, .at = AZ_IOT_SU_STATE_FAILED };
  assert_int_equal(
      az_iot_su_client_add_observer(&fx->su, read_current_update_on_state, &probe), AZ_IOT_OK);
  inject_patch(fx, build_patch("wf-unverified"));
  pump(fx, 8);

  assert_true(probe.seen);
  assert_false(probe.had_manifest);
  assert_string_equal(probe.workflow_id, "wf-unverified");
}

static void current_update_with_an_undecodable_manifest_fails_before_verification(void** state)
{
  fixture* fx = (fixture*)*state;
  /* A lone high surrogate in the escaped manifest: staged, but not decodable. */
  static char patch[SU_TEST_PATCH_SIZE];
  copy_str(patch, sizeof(patch), build_patch("wf-undecodable"));
  char* at = strstr(patch, "manifestVersion");
  assert_non_null(at);
  assert_true(strlen(patch) + 6 < sizeof(patch));
  memmove(at + 6, at, strlen(at) + 1);
  memcpy(at, "\\ud800", 6);

  current_update_probe probe = { .su = &fx->su, .at = AZ_IOT_SU_STATE_MANIFEST_RECEIVED };
  assert_int_equal(
      az_iot_su_client_add_observer(&fx->su, read_current_update_on_state, &probe), AZ_IOT_OK);
  inject_patch(fx, patch);
  assert_true(probe.seen);
  assert_false(probe.had_manifest);
  assert_string_equal(probe.workflow_id, "wf-undecodable");
  assert_string_equal(probe.manifest_text, "");

  pump(fx, 8);
  assert_int_equal(fx->log.verify_calls, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_string_equal(fx->chan.last_workflow_id, "wf-undecodable");
}

static void current_update_in_library_mode_is_the_delegated_one(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, build_patch("wf-lib-current"));

  const az_iot_su_client_update_request* request = NULL;
  const az_iot_su_client_update_manifest* manifest = NULL;
  assert_int_equal(az_iot_su_client_get_current_update(&fx->su, &request, &manifest), AZ_IOT_OK);
  assert_ptr_equal(request, fx->last_request);
  assert_ptr_equal(manifest, fx->last_manifest);

  az_iot_su_step_result success = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  az_iot_su_step_result steps[1] = { lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED) };
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &success, steps, 1), AZ_IOT_OK);
  assert_int_equal(
      az_iot_su_client_get_current_update(&fx->su, &request, &manifest), AZ_IOT_ERR_NOT_FOUND);
}

static void report_status_sends_progress_then_success(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, build_patch("wf-ok"));

  char details[] = "downloading";
  az_iot_su_step_result progress = lib_result(AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  progress.result_code = 55;
  progress.result_details = az_span_create((uint8_t*)details, (int32_t)strlen(details));
  int before = fx->chan.report_count;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &progress, NULL, 0), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, before + 1);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  assert_int_equal(fx->chan.last_report.result_code, 1);
  assert_int_equal(fx->chan.last_report.step_results_count, 0);
  assert_string_equal(fx->chan.last_details, "downloading");
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DELEGATED);

  /* The details were copied: a resend does not see the caller's buffer. */
  memset(details, 'x', strlen(details));
  assert_int_equal(az_iot_su__report_state(&fx->su), AZ_IOT_OK);
  assert_string_equal(fx->chan.last_details, "downloading");

  char step_details[] = "flashed";
  az_iot_su_step_result step = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  step.result_code = 700;
  step.result_details = az_span_create((uint8_t*)step_details, (int32_t)strlen(step_details));
  az_iot_su_step_result done = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  done.result_code = 12;
  done.extended_result_code = 0x1234;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &done, &step, 1), AZ_IOT_OK);
  memset(step_details, 'x', strlen(step_details));

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->last_state, AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->last_previous_state, AZ_IOT_SU_STATE_DELEGATED);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->chan.last_report.result_code, 700);
  assert_string_equal(fx->chan.last_extended, "1234");
  assert_int_equal(fx->chan.last_report.failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_string_equal(fx->chan.last_workflow_id, "wf-ok");
  /* What is installed now is the update the application applied. */
  assert_true(fx->chan.last_had_installed_update_id);
  assert_string_equal(fx->chan.last_installed_version, "1.1");
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
  assert_int_equal(fx->chan.last_step_results[0].outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_true(az_span_is_content_equal(
      fx->chan.last_step_results[0].result_details, AZ_SPAN_FROM_STR("flashed")));

  /* The workflow is over, and a redelivery of it is not a new one. */
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &done, NULL, 0), AZ_IOT_ERR_NOT_FOUND);
  inject_patch(fx, build_patch("wf-ok"));
  pump(fx, 4);
  assert_int_equal(fx->update_available_count, 1);
  assert_int_equal(fx->duplicate_count, 1);

  /* Idle re-reports keep the application's outcome. */
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(fx->log.op_count, count_ops(&fx->log, OP_VERIFY));
}

static void report_status_carries_the_application_failure(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, two_step_patch());

  char why[] = "flash failed";
  az_iot_su_step_result failed = lib_result(AZ_IOT_SU_OUTCOME_FAILED);
  failed.failure_origin = AZ_IOT_SU_FAILURE_ORIGIN_AGENT_EXTENSION;
  failed.result_code = 42 - 100;
  failed.extended_result_code = 0x30000001;
  failed.result_details = az_span_create((uint8_t*)why, (int32_t)strlen(why));
  az_iot_su_step_result steps[2]
      = { lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED), lib_result(AZ_IOT_SU_OUTCOME_FAILED) };
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &failed, steps, 2), AZ_IOT_OK);

  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->chan.last_report.failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_AGENT_EXTENSION);
  assert_int_equal(fx->chan.last_report.result_code, -58);
  assert_string_equal(fx->chan.last_extended, "30000001");
  assert_string_equal(fx->chan.last_details, "flash failed");
  /* Not the manifest's update: nothing new is installed. */
  assert_string_equal(fx->chan.last_installed_version, "1.0");
  assert_int_equal(fx->chan.last_report.step_results_count, 2);
  assert_int_equal(fx->chan.last_step_results[1].failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_DEVICE);
  assert_idle_report_retains_outcome(fx, AZ_IOT_SU_OUTCOME_FAILED);
  assert_int_equal(fx->failed_count, 0);

  /* A new workflow starts clean: no failure origin or details carried over. */
  delegate(fx, build_patch("wf-skip"));
  az_iot_su_step_result skipped = lib_result(AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &skipped, &skipped, 1), AZ_IOT_OK);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_equal(fx->chan.last_report.failure_origin, AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE);
  assert_int_equal(fx->chan.last_report.result_code, -1);
  assert_string_equal(fx->chan.last_details, "");
  assert_int_equal(fx->chan.last_report.step_results_count, 1);
}

static void report_status_rejects_what_it_cannot_send(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_step_result ok = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);

  assert_int_equal(az_iot_su_client_report_status(NULL, &ok, NULL, 0), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &ok, NULL, 0), AZ_IOT_ERR_NOT_FOUND);

  delegate(fx, two_step_patch());
  char progress_text[] = "kept";
  az_iot_su_step_result progress = lib_result(AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  progress.result_details = az_span_create((uint8_t*)progress_text, 4);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &progress, NULL, 0), AZ_IOT_OK);
  int reports = fx->chan.report_count;

  az_iot_su_step_result steps[2] = { ok, ok };
  az_iot_su_step_result bad = ok;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, NULL, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &ok, NULL, 2), AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &ok, steps, -1), AZ_IOT_ERR_INVALID_ARG);
  bad.failure_origin = AZ_IOT_SU_FAILURE_ORIGIN_DEVICE;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  bad = lib_result(AZ_IOT_SU_OUTCOME_FAILED);
  bad.failure_origin = AZ_IOT_SU_FAILURE_ORIGIN_NOT_APPLICABLE;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  bad = ok;
  bad.result_details = az_span_create((uint8_t*)"a\0b", 3);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  bad = ok;
  bad.outcome = (az_iot_su_outcome)(AZ_IOT_SU_OUTCOME_SKIPPED + 1);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_ERR_INVALID_ARG);

  /* CANCELED is the service's: neither the overall result nor a step may carry it. */
  bad = lib_result(AZ_IOT_SU_OUTCOME_CANCELED);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  steps[1] = bad;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &ok, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  steps[1] = ok;

  /* A positive code reads as success, so it cannot carry a failure. */
  bad = lib_result(AZ_IOT_SU_OUTCOME_FAILED);
  bad.result_code = 5;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  steps[1] = lib_result(AZ_IOT_SU_OUTCOME_FAILED);
  steps[1].result_code = 1;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &ok, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  steps[1] = ok;

  /* At most AZ_IOT_SU_MAX_STEP_COUNT step results, none IN_PROGRESS. */
  static az_iot_su_step_result too_many[AZ_IOT_SU_MAX_STEP_COUNT + 1];
  for (int32_t i = 0; i < AZ_IOT_SU_MAX_STEP_COUNT + 1; ++i)
  {
    too_many[i] = ok;
  }
  assert_int_equal(
      az_iot_su_client_report_status(&fx->su, &ok, too_many, AZ_IOT_SU_MAX_STEP_COUNT + 1),
      AZ_IOT_ERR_INVALID_ARG);
  assert_int_equal(fx->su._internal.step_results_count, 2);
  steps[0].outcome = AZ_IOT_SU_OUTCOME_IN_PROGRESS;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &ok, steps, 2), AZ_IOT_ERR_INVALID_ARG);
  steps[0] = ok;

  /* Details are bounded by the limit, overall and per step. */
  static uint8_t long_details[AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE + 1];
  memset(long_details, 'd', sizeof(long_details));
  bad = ok;
  bad.result_details = az_span_create(long_details, (int32_t)sizeof(long_details));
  assert_int_equal(
      az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  steps[1].result_details = bad.result_details;
  assert_int_equal(
      az_iot_su_client_report_status(&fx->su, &ok, steps, 2), AZ_IOT_ERR_NOT_ENOUGH_SPACE);
  steps[1] = ok;

  /* Every refusal left the workflow, its steps and the last report untouched. */
  assert_int_equal(fx->chan.report_count, reports);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DELEGATED);
  assert_int_equal(az_span_size(fx->su._internal.step_results[1].result_details), 0);
  assert_int_equal(az_iot_su__report_state(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  assert_string_equal(fx->chan.last_details, "kept");

  /* Details at the limit fit. */
  bad.result_details = az_span_create(long_details, AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE);
  steps[1].result_details = bad.result_details;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &bad, steps, 2), AZ_IOT_OK);
  assert_int_equal(
      az_span_size(fx->chan.last_step_results[1].result_details),
      AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE);
}

/**
 * @brief Assert the last report's wire form has keys `step_0` to `step_<count - 1>` in
 *        `stepResults`, @p count being its step result count, and no `stepResults` when 0.
 */
static void assert_last_report_step_result_keys(const fake_channel* channel, int32_t count)
{
  assert_int_equal(channel->last_report.step_results_count, count);
  az_iot_su_report report = { .workflow_id = channel->last_workflow_id,
                              .outcome = channel->last_report.outcome,
                              .result_code = AZ_IOT_SU_AGENT_RESULT_CODE_SUCCESS,
                              .extended_result_codes = "0",
                              .step_results = channel->last_report.step_results,
                              .step_results_count = count };
  static uint8_t json[SU_TEST_PATCH_SIZE];
  size_t written = 0;
  assert_int_equal(az_iot_su_build_report(&report, json, sizeof(json) - 1, &written), AZ_IOT_OK);
  json[written] = '\0';
  assert_true((count == 0) == (strstr((const char*)json, "\"stepResults\"") == NULL));
  char key[32];
  for (int32_t i = 0; i <= count; ++i)
  {
    (void)snprintf(key, sizeof(key), "\"step_%d\"", (int)i);
    assert_true((i < count) == (strstr((const char*)json, key) != NULL));
  }
}

static void report_status_takes_any_number_of_step_results_up_to_the_limit(void** state)
{
  fixture* fx = (fixture*)*state;
  static az_iot_su_step_result steps[AZ_IOT_SU_MAX_STEP_COUNT];
  for (int32_t i = 0; i < AZ_IOT_SU_MAX_STEP_COUNT; ++i)
  {
    steps[i] = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  }
  az_iot_su_step_result done = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);

  /* Against the two-step manifest: none, fewer, as many, more (when the limit allows). */
  int32_t counts[] = { 0, 1, 2, AZ_IOT_SU_MAX_STEP_COUNT };
  for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); ++c)
  {
    char workflow_id[32];
    (void)snprintf(workflow_id, sizeof(workflow_id), "wf-steps-%d", (int)c);
    delegate(fx, two_step_patch_for_workflow(workflow_id));
    assert_int_equal(fx->su._internal.step_results_count, 2);
    int32_t count = counts[c];
    char details[] = "last step";
    if (count > 0)
    {
      steps[count - 1].result_details = az_span_create((uint8_t*)details, (int32_t)strlen(details));
    }
    assert_int_equal(az_iot_su_client_report_status(&fx->su, &done, steps, count), AZ_IOT_OK);

    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
    assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
    assert_last_report_step_result_keys(&fx->chan, count);
    if (count > 0)
    {
      assert_true(az_span_is_content_equal(
          fx->chan.last_step_results[count - 1].result_details, AZ_SPAN_FROM_STR("last step")));
      steps[count - 1].result_details = AZ_SPAN_EMPTY;
    }
  }

  /* More step results than a one-step manifest has. */
  delegate(fx, build_patch("wf-more-steps"));
  assert_int_equal(fx->su._internal.step_results_count, 1);
  assert_int_equal(
      az_iot_su_client_report_status(&fx->su, &done, steps, AZ_IOT_SU_MAX_STEP_COUNT), AZ_IOT_OK);
  assert_last_report_step_result_keys(&fx->chan, AZ_IOT_SU_MAX_STEP_COUNT);
}

static void report_status_is_not_for_the_managed_client(void** state)
{
  fixture* fx = (fixture*)*state;
  az_iot_su_step_result ok = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &ok, NULL, 0), AZ_IOT_ERR_NOT_SUPPORTED);
}

static void a_refused_status_report_is_resent(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, build_patch("wf-retry"));

  fx->chan.report_result = AZ_IOT_ERR_BUSY;
  az_iot_su_step_result done = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &done, &done, 1), AZ_IOT_OK);
  assert_true(fx->su._internal.device_properties_report_pending);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);

  fx->chan.report_result = AZ_IOT_OK;
  int refused = fx->chan.report_count;
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, refused + 1);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "wf-retry");
  assert_false(fx->su._internal.device_properties_report_pending);
}

/* A report whose details do not fit the message goes out without them, the
 * overall details included, rather than staying owed for ever. */
static void an_oversized_status_report_is_sent_without_details(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, build_patch("wf-big"));

  fx->chan.report_details_do_not_fit = true;
  az_iot_su_step_result progress = lib_result(AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  progress.result_details = AZ_SPAN_FROM_STR("too big");
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &progress, NULL, 0), AZ_IOT_OK);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  assert_null(fx->chan.last_report.result_details);

  az_iot_su_step_result done = lib_result(AZ_IOT_SU_OUTCOME_FAILED);
  done.result_details = AZ_SPAN_FROM_STR("too big");
  az_iot_su_step_result step = done;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &done, &step, 1), AZ_IOT_OK);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_FAILED);
  assert_null(fx->chan.last_report.result_details);
  assert_int_equal(az_span_size(fx->chan.last_step_results[0].result_details), 0);
  assert_false(fx->su._internal.device_properties_report_pending);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
}

/* After a retryable refusal with no service delay, a newer report waits for
 * the backoff; the latest one goes out when it is due. */
static void a_status_report_waits_for_the_backoff(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, build_patch("wf-paced"));

  fx->chan.report_verdict_deferred = true;
  az_iot_su_step_result progress = lib_result(AZ_IOT_SU_OUTCOME_IN_PROGRESS);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &progress, NULL, 0), AZ_IOT_OK);
  int sent = fx->chan.report_count;
  deliver_no_hint_retry(fx, AZ_IOT_SU_OP_REPORT_STATUS);
  assert_true(fx->su._internal.report_paced);

  fx->chan.report_verdict_deferred = false;
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &progress, NULL, 0), AZ_IOT_OK);
  az_iot_su_step_result done = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &done, &done, 1), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent);
  assert_true(fx->su._internal.device_properties_report_pending);

  fx->su._internal.retry._internal.due_ms = az_iot_time_mono_ms();
  assert_int_equal(az_iot_su_client_do_work(&fx->su), AZ_IOT_OK);
  assert_int_equal(fx->chan.report_count, sent + 1);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_string_equal(fx->chan.last_workflow_id, "wf-paced");
  assert_false(fx->su._internal.device_properties_report_pending);
}

static void report_from_observer(const az_iot_su_event* event, void* user_ctx)
{
  if (event->kind == AZ_IOT_SU_EVENT_UPDATE_AVAILABLE)
  {
    fixture* fx = (fixture*)user_ctx;
    az_iot_su_step_result skipped = lib_result(AZ_IOT_SU_OUTCOME_SKIPPED);
    assert_int_equal(az_iot_su_client_report_status(&fx->su, &skipped, &skipped, 1), AZ_IOT_OK);
  }
}

/* Registered after report_from_observer: still sees a usable update. */
static void later_observer(const az_iot_su_event* event, void* user_ctx)
{
  if (event->kind == AZ_IOT_SU_EVENT_UPDATE_AVAILABLE)
  {
    fixture* fx = (fixture*)user_ctx;
    assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DELEGATED);
    assert_int_equal(event->manifest->instructions.steps_count, 1);
    assert_true(
        az_span_is_content_equal(event->request->workflow.id, AZ_SPAN_FROM_STR("wf-observer")));
    az_iot_su_step_result done = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
    assert_int_equal(
        az_iot_su_client_report_status(&fx->su, &done, &done, 1), AZ_IOT_ERR_NOT_FOUND);
    fx->state_event_count += 100;
  }
}

static void report_status_is_legal_from_the_observer(void** state)
{
  fixture* fx = (fixture*)*state;
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, report_from_observer, fx), AZ_IOT_OK);
  assert_int_equal(az_iot_su_client_add_observer(&fx->su, later_observer, fx), AZ_IOT_OK);
  inject_patch(fx, build_patch("wf-observer"));
  pump(fx, 8);

  assert_int_equal(fx->update_available_count, 1);
  assert_true(fx->state_event_count >= 100);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);
  assert_int_equal(fx->last_previous_state, AZ_IOT_SU_STATE_DELEGATED);
  assert_int_equal(fx->chan.last_report.outcome, AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_string_equal(fx->chan.last_workflow_id, "wf-observer");
  assert_int_equal(fx->chan.outcomes[fx->chan.report_count - 1], AZ_IOT_SU_OUTCOME_SKIPPED);
  assert_int_not_equal(fx->chan.outcomes[fx->chan.report_count - 2], AZ_IOT_SU_OUTCOME_SKIPPED);
}

static void a_newer_update_waits_for_the_delegated_one(void** state)
{
  fixture* fx = (fixture*)*state;
  delegate(fx, build_patch("wf-old"));
  const az_iot_su_client_update_request* request = fx->last_request;

  /* A different id waits; the same one is a redelivery. */
  inject_patch(fx, build_patch_ex("wf-new", "2.0"));
  inject_patch(fx, build_patch("wf-old"));
  pump(fx, 4);
  assert_int_equal(fx->update_available_count, 1);
  assert_int_equal(fx->deferred_count, 1);
  assert_int_equal(fx->last_deferred_state, AZ_IOT_SU_STATE_DELEGATED);
  assert_int_equal(fx->duplicate_count, 1);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_DELEGATED);
  assert_true(az_span_is_content_equal(request->workflow.id, AZ_SPAN_FROM_STR("wf-old")));

  az_iot_su_step_result done = lib_result(AZ_IOT_SU_OUTCOME_SUCCEEDED);
  assert_int_equal(az_iot_su_client_report_status(&fx->su, &done, &done, 1), AZ_IOT_OK);
  assert_string_equal(fx->chan.last_workflow_id, "wf-old");
  assert_string_equal(fx->chan.last_installed_version, "1.1");

  delegate(fx, build_patch_ex("wf-new", "2.0"));
  assert_true(az_span_is_content_equal(fx->last_request->workflow.id, AZ_SPAN_FROM_STR("wf-new")));
  assert_true(
      az_span_is_content_equal(fx->last_manifest->update_id.version, AZ_SPAN_FROM_STR("2.0")));
}

static void an_unreportable_workflow_is_not_delegated(void** state)
{
  fixture* fx = (fixture*)*state;
  char id[AZ_IOT_SU_WORKFLOW_ID_SIZE + 2];
  memset(id, 'w', sizeof(id) - 1);
  id[sizeof(id) - 1] = '\0';
  inject_patch(fx, build_patch(id));
  pump(fx, 8);

  assert_int_equal(fx->update_available_count, 0);
  assert_int_equal(az_iot_su_client_get_state(&fx->su), AZ_IOT_SU_STATE_IDLE);

  /* The client is free for the next update. */
  delegate(fx, build_patch("wf-next"));
}

int main(void)
{
  const struct CMUnitTest tests[] = {
    SU_ERROR_CASES(SU_REGISTER_ENGINE_CASE) cmocka_unit_test_setup_teardown(
        a_correlated_empty_200_report_is_accepted, setup_wire_error_case, teardown),
    cmocka_unit_test_setup_teardown(
        a_repeated_resend_verdict_on_a_fetch_is_abandoned, setup_wire_error_case, teardown),
    { "failed_report_internal_server_error",
      a_retryable_failed_report_preserves_all_wire_fields,
      setup_wire_error_case,
      teardown,
      (void*)&INTERNAL_SERVER_ERROR_report_info },
    { "failed_report_upstream_delayed",
      a_retryable_failed_report_preserves_all_wire_fields,
      setup_wire_error_case,
      teardown,
      (void*)&UPSTREAM_UNAVAILABLE_report_delayed_info },
    { "failed_report_throttled",
      a_retryable_failed_report_preserves_all_wire_fields,
      setup_wire_error_case,
      teardown,
      (void*)&throttle_report_typed_supplied },
    { "regular_throttle_exceeds_caller_budget",
      a_service_delay_outside_the_fetch_budget_abandons,
      setup_wire_error_case,
      teardown,
      (void*)&throttle_regular_typed_supplied },
    { "onboarding_throttle_exceeds_caller_budget",
      a_service_delay_outside_the_fetch_budget_abandons,
      setup_wire_error_case,
      teardown,
      (void*)&throttle_onboarding_typed_supplied },
    { "regular_upstream_exceeds_caller_budget",
      a_service_delay_outside_the_fetch_budget_abandons,
      setup_wire_error_case,
      teardown,
      (void*)&UPSTREAM_UNAVAILABLE_regular_delayed_info },
    { "onboarding_upstream_exceeds_caller_budget",
      a_service_delay_outside_the_fetch_budget_abandons,
      setup_wire_error_case,
      teardown,
      (void*)&UPSTREAM_UNAVAILABLE_onboarding_delayed_info },
    cmocka_unit_test_setup_teardown(rejected_properties_preserve_the_entire_cache, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_channel_rejection_does_not_replace_the_engine_cache, setup, teardown),
    cmocka_unit_test_setup_teardown(property_copies_survive_mutation_and_aliasing, setup, teardown),
    cmocka_unit_test_setup_teardown(properties_fit_device_properties_size_exactly, setup, teardown),
    cmocka_unit_test_setup_teardown(
        properties_the_service_refuses_are_rejected_before_sending, setup, teardown),
    cmocka_unit_test_setup_teardown(
        properties_validate_initialization_before_opening_the_channel, setup, teardown),
    cmocka_unit_test_setup_teardown(
        property_updates_work_without_a_channel_setter, setup, teardown),
    cmocka_unit_test_setup_teardown(init_starts_idle_and_pending_report, setup, teardown),
    cmocka_unit_test_setup_teardown(no_update_is_fetched_until_one_is_requested, setup, teardown),
    cmocka_unit_test_setup_teardown(each_request_function_asks_for_its_own_route, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_request_is_retried_on_the_same_route, setup, teardown),
    cmocka_unit_test_setup_teardown(a_retryable_verdict_re_arms_the_same_route, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_retryable_verdict_does_not_overwrite_a_newer_request, setup, teardown),
    cmocka_unit_test_setup_teardown(a_synchronous_retryable_verdict_is_not_lost, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_no_hint_retryable_fetch_is_paced_and_keeps_its_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(a_no_hint_retryable_report_is_paced, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_named_throttle_session_loss_or_resend_does_not_arm_the_fallback, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_transient_failure_naming_a_delay_still_backs_off, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_transient_report_failure_naming_a_delay_still_backs_off, setup, teardown),
    cmocka_unit_test_setup_teardown(a_new_application_request_is_not_paced, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_stale_fallback_does_not_hold_an_excluded_fetch_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_stale_fallback_does_not_hold_an_excluded_report_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_synchronous_retryable_report_verdict_is_not_lost, setup, teardown),
    cmocka_unit_test_setup_teardown(a_refused_update_is_reported_failed, setup, teardown),
    cmocka_unit_test_setup_teardown(a_refused_update_report_is_accepted_as_sent, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_update_is_reported_whatever_its_property_order, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_update_report_is_resent_with_agent_info, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_update_report_survives_out_of_memory, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_conflicting_refused_update_report_queues_a_check, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_redelivery_of_the_active_workflow_is_not_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_update_report_is_retried_then_dropped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_accepted_workflow_drops_an_owed_refused_report, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_accepted_workflow_drops_an_in_flight_refused_report, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_late_report_verdict_does_not_pace_a_newer_report, setup, teardown),
    cmocka_unit_test_setup_teardown(the_fallback_backs_off_and_resets_on_success, setup, teardown),
    cmocka_unit_test_setup_teardown(a_synchronous_terminal_verdict_is_not_retried, setup, teardown),
    cmocka_unit_test_setup_teardown(
        two_requests_before_do_work_issue_only_the_newest, setup, teardown),
    cmocka_unit_test_setup_teardown(a_refused_report_is_re_armed_and_resent, setup, teardown),
    cmocka_unit_test(a_request_on_a_null_client_is_rejected),
    cmocka_unit_test_setup_teardown(deployment_drives_full_workflow_single_step, setup, teardown),
    cmocka_unit_test_setup_teardown(update_payload_body_is_logged_only_at_trace, setup, teardown),
    cmocka_unit_test_setup_teardown(
        update_at_the_manifest_limits_installs_every_step, setup, teardown),
    cmocka_unit_test_setup_teardown(
        update_over_a_manifest_limit_fails_before_download, setup, teardown),
    cmocka_unit_test_setup_teardown(
        manifest_with_a_non_string_mime_type_fails_before_download, setup, teardown),
    cmocka_unit_test_setup_teardown(manifest_with_delta_file_members_installs, setup, teardown),
    cmocka_unit_test_setup_teardown(unsupported_manifest_fails_before_any_hook, setup, teardown),
    cmocka_unit_test_setup_teardown(a_mini_manifest_installs_its_full_manifest, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_detached_manifest_file_must_fit_after_the_request, setup, teardown),
    cmocka_unit_test_setup_teardown(a_bad_mini_manifest_fails_before_any_step, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_mini_manifest_resumes_from_its_stored_full_manifest, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_mini_manifest_record_without_its_full_manifest_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_new_workflow_replaces_one_fetching_its_full_manifest, setup, teardown),
    cmocka_unit_test_setup_teardown(a_mini_manifest_carries_a_delta_update, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_mini_manifest_delta_update_may_fill_the_file_url_capacity, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_mini_manifest_workflow_is_retried, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_redelivered_mini_manifest_workflow_is_a_duplicate, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_reboot_while_fetching_the_full_manifest_restarts_the_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(update_metadata_drives_full_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(escaped_file_url_is_decoded, setup, teardown),
    cmocka_unit_test_setup_teardown(escaped_workflow_id_is_decoded, setup, teardown),
    cmocka_unit_test_setup_teardown(manifest_unicode_escape_is_decoded, setup, teardown),
    cmocka_unit_test_setup_teardown(unusable_update_metadata_is_ignored, setup, teardown),
    cmocka_unit_test_setup_teardown(file_urls_are_bounded, setup, teardown),
    cmocka_unit_test_setup_teardown(oversized_update_metadata_is_ignored, setup, teardown),
    cmocka_unit_test_setup_teardown(public_parser_accepts_update_metadata, setup, teardown),
    cmocka_unit_test_setup_teardown(public_parser_fills_the_caller_storage, setup, teardown),
    cmocka_unit_test_setup_teardown(verify_failure_blocks_download_and_fails, setup, teardown),
    cmocka_unit_test_setup_teardown(
        rejected_signature_fails_before_manifest_is_parsed, setup, teardown),
    cmocka_unit_test_setup_teardown(
        verified_malformed_manifest_fails_after_verification, setup, teardown),
    cmocka_unit_test_setup_teardown(
        manifest_verification_failures_carry_their_cause, setup, teardown),
    cmocka_unit_test_setup_teardown(install_failure_triggers_rollback, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_rollback_keeps_the_failure_cause, setup, teardown),
    cmocka_unit_test_setup_teardown(hash_mismatch_blocks_install_and_fails, setup, teardown),
    cmocka_unit_test_setup_teardown(
        already_installed_is_rejected_without_download, setup, teardown),
    cmocka_unit_test_setup_teardown(install_in_progress_reenters_then_completes, setup, teardown),
    cmocka_unit_test_setup_teardown(reboot_required_persists_and_resumes, setup, teardown),
    cmocka_unit_test_setup_teardown(
        delta_update_keeps_related_files_across_a_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_download_handler_builds_a_file_from_a_related_file, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_file_naming_no_registered_handler_is_downloaded_in_full, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_file_with_no_related_file_is_downloaded_in_full, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_file_whose_handler_chooses_no_source_is_downloaded_in_full, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_file_whose_handler_chooses_out_of_range_is_downloaded_in_full, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_related_file_download_falls_back_to_a_full_download, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_related_file_hash_mismatch_falls_back_to_a_full_download, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_build_falls_back_to_a_full_download, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_built_file_hash_mismatch_falls_back_to_a_full_download, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_full_download_after_a_fallback_fails_the_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(download_handler_phases_may_be_in_progress, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_escaped_download_handler_id_selects_its_handler, setup, teardown),
    cmocka_unit_test_setup_teardown(an_escaped_related_file_id_finds_its_url, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_full_download_after_a_fallback_may_be_in_progress, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_full_download_after_a_fallback_starts_on_the_next_do_work, setup, teardown),
    cmocka_unit_test_setup_teardown(download_handlers_build_every_file_of_a_step, setup, teardown),
    cmocka_unit_test_setup_teardown(download_handlers_build_files_of_every_step, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_fallback_with_no_details_room_reports_its_code_alone, setup, teardown),
    cmocka_unit_test_setup_teardown(
        fallback_details_one_byte_too_long_are_left_out, setup, teardown),
    cmocka_unit_test_setup_teardown(
        fallback_details_filling_their_slot_are_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(a_fallback_keeps_the_application_details, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_file_naming_no_download_handler_is_downloaded_as_usual, setup, teardown),
    cmocka_unit_test_setup_teardown(workflow_ended_fn_is_told_the_outcome, setup, teardown),
    cmocka_unit_test_setup_teardown(
        workflow_ended_fn_is_not_called_for_a_manifest_not_accepted, setup, teardown),
    cmocka_unit_test_setup_teardown(a_new_workflow_cancels_a_file_being_built, setup, teardown),
    cmocka_unit_test_setup_teardown(a_file_being_built_restarts_after_a_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        resuming_a_fresh_client_reports_the_restored_state, setup, teardown),
    cmocka_unit_test_setup_teardown(resume_with_no_persisted_state_stays_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        update_device_properties_is_accepted_without_reporting, setup, teardown),
    cmocka_unit_test_setup_teardown(report_carries_the_active_workflow_id, setup, teardown),
    cmocka_unit_test_setup_teardown(failure_after_success_does_not_replay_success, setup, teardown),
    cmocka_unit_test_setup_teardown(
        rejected_failure_report_retains_outcome_after_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        report_before_manifest_parse_has_no_step_results, setup, teardown),
    cmocka_unit_test_setup_teardown(
        terminal_report_preserves_step_results_at_capacity, setup, teardown),
    cmocka_unit_test_setup_teardown(
        custom_device_properties_are_accepted_and_serialized, setup, teardown),
    cmocka_unit_test_setup_teardown(
        public_initialize_takes_a_connection_and_builds_its_own_channel, setup, teardown),
    cmocka_unit_test_setup_teardown(
        public_initialize_rejects_a_client_layout_mismatch, setup, teardown),
    cmocka_unit_test_setup_teardown(extended_result_codes_are_bare_hex, setup, teardown),
    cmocka_unit_test_setup_teardown(device_properties_too_small_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(device_properties_buffer_size_matches_need, setup, teardown),
    cmocka_unit_test(workspace_size_follows_the_limits),
    cmocka_unit_test_setup_teardown(step_result_details_are_bounded_and_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_step_reports_its_details, setup, teardown),
    cmocka_unit_test_setup_teardown(step_result_details_survive_a_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_too_large_is_sent_without_step_details, setup, teardown),
    cmocka_unit_test_setup_teardown(details_set_from_is_installed_are_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(a_refused_report_keeps_the_pending_one, setup, teardown),
    cmocka_unit_test_setup_teardown(
        step_result_details_set_at_a_retry_start_write_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(
        step_result_details_replaced_at_the_reboot_point_are_saved, setup, teardown),
    cmocka_unit_test_setup_teardown(
        step_result_details_cleared_at_the_reboot_point_are_saved, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_details_rewrite_is_retried_before_the_workflow_goes_on, setup, teardown),
    cmocka_unit_test_setup_teardown(unchanged_step_result_details_write_nothing, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_largest_installed_id_reaches_the_accepted_report, setup, teardown),
    cmocka_unit_test_setup_teardown(init_checks_the_workspace, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_string_over_the_scratch_is_refused_as_too_large, setup, teardown),
    cmocka_unit_test_setup_teardown(duplicate_redelivery_is_ignored, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_workflow_is_retried_after_its_wait_regular, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_workflow_is_retried_after_its_wait_onboarding, setup, teardown),
    cmocka_unit_test_setup_teardown(
        consecutive_failures_double_the_wait_up_to_a_day, setup, teardown),
    cmocka_unit_test_setup_teardown(
        running_and_skipped_workflows_are_still_duplicates, setup, teardown),
    cmocka_unit_test_setup_teardown(
        fetches_and_report_acceptance_keep_the_retry_wait, setup, teardown),
    cmocka_unit_test_setup_teardown(a_new_workflow_id_resets_the_retry_count, setup, teardown),
    cmocka_unit_test_setup_teardown(an_owed_failed_report_defers_its_retry, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_retry_record_write_waits_for_its_backoff, setup, teardown),
    cmocka_unit_test_setup_teardown(the_retry_wait_survives_a_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_unix_retry_deadline_never_shortens_the_wait, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_reboot_during_a_retry_keeps_the_failure_count, setup, teardown),
    cmocka_unit_test_setup_teardown(the_retry_record_round_trips_through_the_blob, setup, teardown),
    cmocka_unit_test_setup_teardown(replacement_with_new_id_restarts, setup, teardown),
    cmocka_unit_test_setup_teardown(workflow_id_survives_resume, setup, teardown),
    cmocka_unit_test_setup_teardown(same_id_changed_manifest_is_a_duplicate, setup, teardown),
    cmocka_unit_test(microsoft_root_keys_are_embedded),
    cmocka_unit_test_setup_teardown(multi_step_update_runs_every_step_in_order, setup, teardown),
    cmocka_unit_test_setup_teardown(each_step_downloads_its_own_file, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unknown_step_file_id_is_rejected_before_any_download, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_step_file_without_a_url_is_rejected_before_any_download, setup, teardown),
    cmocka_unit_test_setup_teardown(
        escaped_file_ids_resolve_to_their_files_and_urls, setup, teardown),
    cmocka_unit_test_setup_teardown(
        earlier_step_results_survive_a_later_checkpoint, setup, teardown),
    cmocka_unit_test_setup_teardown(
        resume_before_last_step_downloads_the_next_step_file, setup, teardown),
    cmocka_unit_test_setup_teardown(
        finished_workflow_is_not_replayed_after_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_checkpoint_retire_is_retried, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unacknowledged_terminal_report_survives_a_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_succeeded_workflow_reoffered_after_a_reboot_is_skipped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_terminal_record_is_kept_until_the_report_is_final, setup, teardown),
    cmocka_unit_test_setup_teardown(a_check_waits_for_the_owed_terminal_report, setup, teardown),
    cmocka_unit_test_setup_teardown(a_succeeded_update_becomes_the_installed_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_applied_id_is_adopted_with_an_exact_sized_cache, setup, teardown),
    cmocka_unit_test_setup_teardown(
        root_keys_and_observers_are_bounded_by_the_limits, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_adoption_keeps_the_adopted_installed_id, setup, teardown),
    cmocka_unit_test_setup_teardown(
        the_workflow_completes_once_its_report_settles, setup, teardown),
    cmocka_unit_test_setup_teardown(a_rejected_report_completes_the_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(
        properties_changed_before_the_verdict_complete_once, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_install_reboot_is_ready_once_its_record_is_stored, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_last_apply_reboot_waits_for_the_terminal_record, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_workflow_needs_no_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_later_failed_workflow_keeps_an_earlier_reboot_request, setup, teardown),
    cmocka_unit_test_setup_teardown(
        storage_behind_is_pending_without_a_reboot_request, setup, teardown),
    cmocka_unit_test_setup_teardown(new_properties_do_not_resend_a_settled_report, setup, teardown),
    cmocka_unit_test_setup_teardown(a_check_resends_an_owed_terminal_report_first, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_held_check_is_abandoned_when_its_report_cannot_be_sent, setup, teardown),
    cmocka_unit_test_setup_teardown(a_check_queued_by_an_observer_is_kept, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_expired_held_check_is_abandoned_as_a_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(a_check_held_for_a_report_keeps_its_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(a_failed_workflow_report_survives_a_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(a_new_workflow_supersedes_an_owed_report, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_apply_requested_reboot_resumes_at_the_next_step, setup, teardown),
    cmocka_unit_test_setup_teardown(
        advancing_past_a_stored_checkpoint_refreshes_it, setup, teardown),
    cmocka_unit_test_setup_teardown(channel_state_round_trips_through_the_blob, setup, teardown),
    cmocka_unit_test_setup_teardown(a_malformed_terminal_record_is_ignored, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_refused_report_keeps_the_pending_terminal_verdict, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_supersede_clear_holds_the_new_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_checkpoint_is_retried_while_a_report_is_pending, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_apply_reboot_checkpoint_holds_the_next_step, setup, teardown),
    cmocka_unit_test_setup_teardown(persist_retries_back_off_and_report_recovery, setup, teardown),
    cmocka_unit_test_setup_teardown(persist_retry_delay_is_capped, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_reboot_checkpoint_that_never_lands_fails_the_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_terminal_record_that_never_lands_stops_being_retried, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_supersede_clear_that_never_lands_lets_the_new_workflow_proceed, setup, teardown),
    cmocka_unit_test_setup_teardown(a_limit_of_one_gives_up_on_the_first_failure, setup, teardown),
    cmocka_unit_test_setup_teardown(a_new_workflow_waits_for_a_held_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(
        giving_up_after_an_apply_reboot_restores_the_applied_steps, setup, teardown),
    cmocka_unit_test_setup_teardown(a_rollback_that_does_not_happen_is_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_terminal_write_counts_once_with_a_stored_record, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unrepresentable_terminal_record_is_not_retried, setup, teardown),
    cmocka_unit_test_setup_teardown(an_oversized_workflow_id_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_oversized_workflow_id_leaves_the_active_workflow, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_workflow_id_at_the_limit_is_reported_in_full, setup, teardown),
    cmocka_unit_test_setup_teardown(a_resumed_oversized_workflow_id_is_logged, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_checkpoint_clear_is_retried_while_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_new_workflow_is_deferred_at_a_stored_reboot_checkpoint, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_new_workflow_is_deferred_once_an_install_began, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_new_workflow_replaces_before_install_fn_is_called, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_new_workflow_is_deferred_until_a_last_apply_reboot, setup, teardown),
    cmocka_unit_test_setup_teardown(the_replacement_policy_is_validated, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_undecodable_replacement_keeps_the_active_checkpoint, setup, teardown),
    cmocka_unit_test_setup_teardown(
        resume_without_a_persist_hook_is_not_supported, setup, teardown),
    cmocka_unit_test_setup_teardown(a_snapshot_missing_a_needed_url_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_snapshot_of_an_unsupported_manifest_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(a_record_of_another_format_is_ignored, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_failed_checkpoint_blocks_apply_until_it_is_written, setup, teardown),
    cmocka_unit_test_setup_teardown(
        multi_step_report_preserves_progress_and_failure, setup, teardown),
    cmocka_unit_test_setup_teardown(
        multi_step_failure_preserves_unexecuted_step_results, setup, teardown),
    cmocka_unit_test_setup_teardown(
        download_failure_is_reported_and_does_not_install, setup, teardown),
    cmocka_unit_test(build_report_with_too_small_a_buffer_is_rejected),
    cmocka_unit_test_setup_teardown(
        manifest_signed_by_an_unknown_root_key_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        manifest_under_root_adu_241112_r_resolves_to_that_key, setup, teardown),
    cmocka_unit_test_setup_teardown(malformed_jws_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(large_signature_is_verified, setup, teardown),
    cmocka_unit_test_setup_teardown(near_limit_nested_signing_key_is_verified, setup, teardown),
    cmocka_unit_test_setup_teardown(oversized_signature_is_reported_as_too_large, setup, teardown),
    cmocka_unit_test_setup_teardown(malformed_manifest_json_is_rejected, setup, teardown),
    cmocka_unit_test_setup_teardown(
        verify_file_hash_rejects_an_unsupported_algorithm, setup, teardown),
    cmocka_unit_test_setup_teardown(init_requires_a_crypto_backend_that_verifies, setup, teardown),
    cmocka_unit_test_setup_teardown(
        standalone_entry_points_check_the_backend_they_need, setup, teardown),
    cmocka_unit_test(decode_manifest_string_decodes_escaped_ids),
    cmocka_unit_test_setup_teardown(
        standalone_manifest_verification_reports_why_it_fails, setup, teardown),
    cmocka_unit_test_setup_teardown(do_work_drives_the_channel, setup, teardown),
    cmocka_unit_test_setup_teardown(a_terminal_verdict_does_not_re_arm_the_report, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_abandoned_operation_is_reported_to_observers, setup, teardown),
    cmocka_unit_test_setup_teardown(a_proceed_verdict_is_also_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_conflict_rechecks_on_the_last_requested_route, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_abandonment_without_a_service_error_carries_empty_strings, setup, teardown),
    cmocka_unit_test_setup_teardown(the_observer_registry_enforces_its_contract, setup, teardown),
    cmocka_unit_test_setup_teardown(
        adding_is_refused_from_inside_an_observer_but_removing_is_not, setup, teardown),
    cmocka_unit_test_setup_teardown(a_workflow_transition_is_reported, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_request_the_channel_never_accepts_is_abandoned, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_newer_request_keeps_its_deadline_when_an_older_verdict_arrives, setup, teardown),
    cmocka_unit_test_setup_teardown(a_new_request_restarts_the_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(an_empty_answer_raises_no_update, setup, teardown),
    cmocka_unit_test_setup_teardown(accepted_reports_are_raised, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_late_verdict_cannot_resurrect_an_unbounded_request, setup, teardown),
    cmocka_unit_test(the_public_timeout_macros_hold_their_contract),
    cmocka_unit_test_setup_teardown(
        an_accepted_request_without_an_answer_is_abandoned, setup, teardown),
    cmocka_unit_test_setup_teardown(an_answer_ends_the_in_flight_wait, setup, teardown),
    cmocka_unit_test(a_channel_without_cancel_update_is_rejected),
    cmocka_unit_test_setup_teardown(an_answer_after_the_deadline_is_ignored, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_retryable_verdict_after_the_deadline_abandons, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_superseded_in_flight_request_is_cancelled_with_the_newer_one, setup, teardown),
    cmocka_unit_test_setup_teardown(
        an_unaccepted_check_abandoned_at_its_deadline_is_cancelled, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_left_unanswered_is_retried_on_the_backoff, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_check_left_unanswered_is_retried_on_the_backoff, setup, teardown),
    cmocka_unit_test_setup_teardown(a_zero_timeout_is_refused, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_queued_before_a_timeout_waits_out_its_backoff, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_report_queued_after_a_timeout_keeps_its_backoff, setup, teardown),
    cmocka_unit_test_setup_teardown(each_request_carries_its_own_timeout, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_service_delay_does_not_extend_the_callers_deadline, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_delay_that_cannot_fit_abandons_immediately_and_reports_it, setup, teardown),
    cmocka_unit_test_setup_teardown(a_delay_that_fits_leaves_the_request_queued, setup, teardown),
    cmocka_unit_test_setup_teardown(init_validates_download_handlers, setup, teardown),
    cmocka_unit_test_setup_teardown(
        library_mode_needs_no_platform_hooks_but_a_trust_store, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        library_mode_hands_the_verified_update_to_the_application, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        library_mode_does_not_hand_over_an_unverified_update, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        library_mode_does_not_hand_over_an_update_with_an_unresolved_file, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        library_mode_does_not_hand_over_an_unsupported_manifest, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        library_mode_hands_over_a_mini_manifest, setup_library, teardown),
    cmocka_unit_test_setup_teardown(a_mini_manifest_parses_into_its_full_manifest, setup, teardown),
    cmocka_unit_test_setup_teardown(
        a_mini_manifest_parses_into_its_delta_full_manifest, setup, teardown),
    cmocka_unit_test_setup_teardown(
        library_mode_hands_over_an_update_with_escaped_file_ids, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        parsing_an_update_request_rejects_an_unresolved_step_file, setup, teardown),
    cmocka_unit_test_setup_teardown(
        parsing_an_update_request_rejects_an_unsupported_manifest, setup, teardown),
    cmocka_unit_test_setup_teardown(
        current_update_is_readable_from_manifest_received_until_idle, setup, teardown),
    cmocka_unit_test_setup_teardown(
        current_update_of_a_failed_workflow_has_no_manifest, setup, teardown),
    cmocka_unit_test_setup_teardown(
        current_update_with_an_undecodable_manifest_fails_before_verification, setup, teardown),
    cmocka_unit_test_setup_teardown(
        current_update_in_library_mode_is_the_delegated_one, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        report_status_sends_progress_then_success, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        report_status_carries_the_application_failure, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        report_status_rejects_what_it_cannot_send, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        report_status_takes_any_number_of_step_results_up_to_the_limit, setup_library, teardown),
    cmocka_unit_test_setup_teardown(report_status_is_not_for_the_managed_client, setup, teardown),
    cmocka_unit_test_setup_teardown(a_refused_status_report_is_resent, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        an_oversized_status_report_is_sent_without_details, setup_library, teardown),
    cmocka_unit_test_setup_teardown(a_status_report_waits_for_the_backoff, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        report_status_is_legal_from_the_observer, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        a_newer_update_waits_for_the_delegated_one, setup_library, teardown),
    cmocka_unit_test_setup_teardown(
        an_unreportable_workflow_is_not_delegated, setup_library, teardown),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
