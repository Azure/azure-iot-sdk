// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* Must precede every system header: glibc gates clock_gettime, CLOCK_MONOTONIC,
 * O_NOFOLLOW and fsync on it, and the first header included fixes the choice. */
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "sample_utils.h"

#include "azure/iot/az_iot.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

// Returns a heap copy of `s` (NUL-terminated), or NULL when `s` is NULL or on
// allocation failure. Caller frees with free().
static char* copy_string(const char* s)
{
  if (!s)
  {
    return NULL;
  }
  size_t n = strlen(s) + 1;
  char* out = (char*)malloc(n);
  if (out)
  {
    memcpy(out, s, n);
  }
  return out;
}

// Reads a REQUIRED environment variable, logging to stderr and returning NULL
// when it is unset/empty. On Windows the returned string is CRT-heap-owned
// (_dupenv_s) and freed by sample_config_release; on POSIX it points into the
// process environment and must not be freed.
static char* read_env_var(const char* name)
{
  char* value;

#ifdef _WIN32
  size_t value_size;
  int read_result = _dupenv_s(&value, &value_size, name);

  if (read_result != 0 || !value || !value[0])
  {
    fprintf(stderr, "Required env var %s not set.\n", name);
    return NULL;
  }
#else
  value = getenv(name);

  if (!value || !value[0])
  {
    fprintf(stderr, "Required env var %s not set.\n", name);
    return NULL;
  }
#endif

  return value;
}

// Reads an OPTIONAL environment variable, returning NULL (no logging) when it
// is unset/empty. Same platform ownership rules as read_env_var().
static char* read_env_var_optional(const char* name)
{
  char* value;
#ifdef _WIN32
  size_t value_size;
  int read_result = _dupenv_s(&value, &value_size, name);
  if (read_result != 0 || !value || !value[0])
  {
    free(value);
    return NULL;
  }
#else
  value = getenv(name);
  if (!value || !value[0])
  {
    return NULL;
  }
#endif
  return value;
}

int sample_config_load(sample_config* config)
{
  memset(config, 0, sizeof(*config));

  config->id_scope = read_env_var("AZ_IOT_DPS_ID_SCOPE");
  config->reg_id = read_env_var("AZ_IOT_DPS_REGISTRATION_ID");
  config->cert = read_env_var("AZ_IOT_CLIENT_CERT");
  config->key = read_env_var("AZ_IOT_CLIENT_KEY");
  config->ca = read_env_var("AZ_IOT_TRUSTED_CA");

  /* Optional: a provisioning endpoint other than the global one. */
  config->dps_global_endpoint = read_env_var_optional("AZ_IOT_DPS_GLOBAL_ENDPOINT");

  if (!config->id_scope || !config->reg_id || !config->cert || !config->key || !config->ca)
  {
    /* Release what did load. Without this the strings already read leak on
     * Windows, where read_env_var() allocates -- the callers all return
     * immediately on failure rather than releasing a config they were told was
     * unusable. */
    sample_config_release(config);
    return 1;
  }

  return 0;
}

void sample_config_release(sample_config* config)
{
#ifdef _WIN32
  free(config->id_scope);
  free(config->reg_id);
  free(config->cert);
  free(config->key);
  free(config->ca);
  free(config->dps_global_endpoint);
#endif
  memset(config, 0, sizeof(*config));
}

az_iot_log_sink sample_log_sink(az_iot_log_level min_level)
{
  /* Static: the sink writes through this state for the life of the process. */
  static az_iot_log_file_sink s_file_sink;
  az_iot_log_sink sink;
  char* enabled = sample_env_copy("AZ_IOT_SAMPLE_LOG_TO_FILE", NULL);
  if (enabled == NULL)
  {
    return az_iot_log_stderr_sink(min_level);
  }
  free(enabled);
  az_iot_result r = az_iot_log_file_sink_open(
      &s_file_sink, AZ_IOT_LOG_FILE_DEFAULT_NAME, NULL, min_level, &sink);
  if (r != AZ_IOT_OK)
  {
    fprintf(
        stderr,
        "AZ_IOT_SAMPLE_LOG_TO_FILE: cannot open '%s' (%s); logging to stderr\n",
        AZ_IOT_LOG_FILE_DEFAULT_NAME,
        az_iot_result_to_string(r));
    sink = az_iot_log_stderr_sink(min_level);
  }
  return sink;
}

char* sample_env_copy(const char* name, const char* fallback)
{
#ifdef _WIN32
  char* value = NULL;
  size_t value_size = 0;
  if (_dupenv_s(&value, &value_size, name) == 0 && value && value[0])
  {
    return value; /* heap-owned by the CRT; caller frees */
  }
  free(value);
  return copy_string(fallback);
#else
  const char* v = getenv(name);
  if (v && v[0])
  {
    return copy_string(v);
  }
  return copy_string(fallback);
#endif
}

bool sample_is_plain_file_name(az_span name)
{
  int32_t size = az_span_size(name);
  const uint8_t* bytes = az_span_ptr(name);
  if (size <= 0 || (size == 1 && bytes[0] == '.')
      || (size == 2 && bytes[0] == '.' && bytes[1] == '.'))
  {
    return false;
  }
  for (int32_t i = 0; i < size; i++)
  {
    if (bytes[i] == '/' || bytes[i] == '\\' || bytes[i] == ':' || bytes[i] == '\0')
    {
      return false;
    }
  }
  return true;
}

bool sample_string_copy(char* dst, size_t dst_size, const char* src)
{
  size_t n = strlen(src);
  if (n >= dst_size)
  {
    return false;
  }
  memcpy(dst, src, n + 1);
  return true;
}

bool sample_env_copy_to_buffer(const char* name, const char* fallback, char* dst, size_t dst_size)
{
  char* v = sample_env_copy(name, fallback);
  bool ok = (v != NULL) && sample_string_copy(dst, dst_size, v);
  if (v != NULL && !ok)
  {
    fprintf(stderr, "%s is too long (max %zu characters).\n", name, dst_size - 1);
  }
  free(v);
  return ok;
}

/** @brief Open @p path for binary writing, owner-only (0600) on POSIX.
 *  @p exclusive: create it, failing when the name exists (a link included);
 *  otherwise create or truncate it. */
static FILE* open_private(const char* path, bool exclusive)
{
  FILE* f = NULL;
  int fd;
#ifdef _WIN32
  int flags = _O_WRONLY | _O_CREAT | _O_BINARY | (exclusive ? _O_EXCL : _O_TRUNC);
  if (_sopen_s(&fd, path, flags, _SH_DENYWR, _S_IREAD | _S_IWRITE) != 0)
  {
    return NULL;
  }
  f = _fdopen(fd, "wb");
  if (!f)
  {
    (void)_close(fd);
  }
#else
  /* O_EXCL fails on any existing name, a symbolic link included. */
  fd = open(path, O_WRONLY | O_CREAT | (exclusive ? O_EXCL : O_TRUNC), S_IRUSR | S_IWUSR);
  if (fd < 0)
  {
    return NULL;
  }
  /* open() keeps the mode of a file that already exists. */
  if (exclusive || fchmod(fd, S_IRUSR | S_IWUSR) == 0)
  {
    f = fdopen(fd, "wb");
  }
  if (!f)
  {
    (void)close(fd);
  }
#endif
  if (!f && exclusive)
  {
    /* Created by this call: an empty file would block later attempts. */
    (void)remove(path);
  }
  return f;
}

FILE* sample_file_open_private(const char* path, bool replace)
{
  if (!path || (replace && remove(path) != 0 && errno != ENOENT))
  {
    return NULL;
  }
  return open_private(path, replace);
}

FILE* sample_file_create_private(const char* path)
{
  return path != NULL ? open_private(path, true) : NULL;
}

/** @brief Attempts at a name not yet taken (Windows), and room for the suffix: ".XXXXXX"
 *  (POSIX) or ".<8 hex>.tmp" (Windows), plus NUL. */
#define SAMPLE_UNIQUE_NAME_ATTEMPTS 16
#define SAMPLE_UNIQUE_SUFFIX_MAX 16

FILE* sample_file_create_private_unique(const char* path, char** out_unique_path)
{
  if (out_unique_path == NULL)
  {
    return NULL;
  }
  *out_unique_path = NULL;
  if (path == NULL)
  {
    return NULL;
  }
  size_t size = strlen(path) + SAMPLE_UNIQUE_SUFFIX_MAX;
  char* unique_path = (char*)malloc(size);
  if (unique_path == NULL)
  {
    return NULL;
  }
  FILE* f = NULL;
#ifdef _WIN32
  unsigned long seed
      = (unsigned long)GetTickCount64() ^ ((unsigned long)GetCurrentProcessId() << 16);
  for (int i = 0; i < SAMPLE_UNIQUE_NAME_ATTEMPTS && f == NULL; ++i)
  {
    seed = seed * 1103515245UL + 12345UL;
    (void)snprintf(unique_path, size, "%s.%08lx.tmp", path, seed & 0xFFFFFFFFUL);
    errno = 0;
    f = open_private(unique_path, true);
    if (f == NULL && errno != EEXIST)
    {
      break;
    }
  }
#else
  (void)snprintf(unique_path, size, "%s.XXXXXX", path);
  int fd = mkstemp(unique_path); /* O_CREAT | O_EXCL */
  if (fd >= 0)
  {
    if (fchmod(fd, S_IRUSR | S_IWUSR) == 0)
    {
      f = fdopen(fd, "wb");
    }
    if (f == NULL)
    {
      (void)close(fd);
      (void)unlink(unique_path);
    }
  }
#endif
  if (f == NULL)
  {
    free(unique_path);
    return NULL;
  }
  *out_unique_path = unique_path;
  return f;
}

FILE* sample_file_open_read_no_follow(const char* path)
{
  if (!path)
  {
    return NULL;
  }
#ifdef _WIN32
  FILE* f = NULL;
  return fopen_s(&f, path, "rb") == 0 ? f : NULL;
#elif !defined(O_NOFOLLOW)
  return fopen(path, "rb");
#else
  /* O_NONBLOCK: opening a FIFO does not wait for a writer; it is then refused. */
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
  {
    return NULL;
  }
  struct stat st;
  FILE* f = NULL;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
  {
    f = fdopen(fd, "rb");
  }
  if (!f)
  {
    (void)close(fd);
  }
  return f;
#endif
}

FILE* sample_file_rewrite_existing_no_follow(const char* path)
{
  if (!path)
  {
    return NULL;
  }
  FILE* f = NULL;
  int fd;
#ifdef _WIN32
  if (_sopen_s(&fd, path, _O_WRONLY | _O_TRUNC | _O_BINARY, _SH_DENYWR, 0) != 0)
  {
    return NULL;
  }
  f = _fdopen(fd, "wb");
  if (!f)
  {
    (void)_close(fd);
  }
#else
#ifdef O_NOFOLLOW
  fd = open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK);
#else
  fd = open(path, O_WRONLY | O_NONBLOCK);
#endif
  if (fd < 0)
  {
    return NULL;
  }
  /* Emptied only once known to be a regular file; "wb" on a descriptor does not truncate. */
  struct stat st;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && ftruncate(fd, 0) == 0)
  {
    f = fdopen(fd, "wb");
  }
  if (!f)
  {
    (void)close(fd);
  }
#endif
  return f;
}

bool sample_file_flush_to_storage(FILE* file)
{
  if (file == NULL || fflush(file) != 0)
  {
    return false;
  }
#ifdef _WIN32
  return _commit(_fileno(file)) == 0;
#else
  return fsync(fileno(file)) == 0;
#endif
}

#ifndef _WIN32
/** @brief Sync the directory holding @p path, so a rename into it is durable.
 *  @return true on success. */
static bool sync_parent_directory(const char* path)
{
  const char* last_slash = strrchr(path, '/');
  char* directory = NULL;
  if (last_slash == NULL)
  {
    directory = copy_string(".");
  }
  else
  {
    size_t length = (last_slash == path) ? 1u : (size_t)(last_slash - path);
    directory = (char*)malloc(length + 1u);
    if (directory != NULL)
    {
      memcpy(directory, path, length);
      directory[length] = '\0';
    }
  }
  if (directory == NULL)
  {
    return false;
  }
  int directory_fd = open(directory, O_RDONLY);
  free(directory);
  if (directory_fd < 0)
  {
    return false;
  }
  bool synced = fsync(directory_fd) == 0;
  (void)close(directory_fd);
  return synced;
}
#endif

bool sample_file_remove_durably(const char* path)
{
  if (path == NULL)
  {
    return false;
  }
  /* Synced on ENOENT too: an earlier removal may not have reached storage. */
  if (remove(path) != 0 && errno != ENOENT)
  {
    return false;
  }
#ifndef _WIN32
  if (!sync_parent_directory(path))
  {
    fprintf(stderr, "%s: gone, but its directory could not be synced to storage\n", path);
  }
#endif
  return true;
}

bool sample_file_replace(const char* source_path, const char* destination_path)
{
  if (source_path == NULL || destination_path == NULL)
  {
    return false;
  }
#ifdef _WIN32
  /* rename() does not replace an existing file on Windows. */
  return MoveFileExA(
             source_path, destination_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
      != 0;
#else
  if (rename(source_path, destination_path) != 0)
  {
    return false;
  }
  /* Replaced: report true whatever follows, so callers never see a failure
   * while the new file is already the one readers get. */
  if (!sync_parent_directory(destination_path))
  {
    fprintf(
        stderr,
        "%s: replaced, but its directory could not be synced to storage\n",
        destination_path);
  }
  return true;
#endif
}

bool sample_file_write_atomically(const char* path, const void* data, size_t size)
{
  if (data == NULL && size > 0)
  {
    return false;
  }
  char* temporary_path = NULL;
  FILE* file = sample_file_create_private_unique(path, &temporary_path);
  if (file == NULL)
  {
    return false;
  }
  bool written = size == 0 || fwrite(data, 1, size, file) == size;
  return sample_file_complete_atomic_write(file, temporary_path, path, written);
}

bool sample_file_complete_atomic_write(
    FILE* file,
    char* temporary_path,
    const char* path,
    bool contents_written)
{
  bool replaced = file != NULL && contents_written && sample_file_flush_to_storage(file);
  /* fclose() can report a delayed write failure. */
  if (file != NULL && fclose(file) != 0)
  {
    replaced = false;
  }
  replaced = replaced && temporary_path != NULL && sample_file_replace(temporary_path, path);
  if (!replaced && temporary_path != NULL)
  {
    (void)remove(temporary_path);
  }
  free(temporary_path);
  return replaced;
}

bool sample_file_delete(const char* path)
{
  if (path == NULL)
  {
    errno = EINVAL;
    return false;
  }
  if (remove(path) != 0)
  {
    return errno == ENOENT;
  }
#ifndef _WIN32
  if (!sync_parent_directory(path))
  {
    fprintf(stderr, "%s: deleted, but its directory could not be synced to storage\n", path);
  }
#endif
  return true;
}

/** @brief Set by on_stop_signal(); sig_atomic_t is the only type a handler may write. */
static volatile sig_atomic_t s_stop_requested = 0;

/** @brief SIGINT/SIGTERM handler: records the request only. */
static void on_stop_signal(int signal_number)
{
  (void)signal_number;
  s_stop_requested = 1;
}

void sample_install_stop_handler(void)
{
  (void)signal(SIGINT, on_stop_signal);
  (void)signal(SIGTERM, on_stop_signal);
}

bool sample_is_stop_requested(void) { return s_stop_requested != 0; }

#if defined(SAMPLE_PIPELINE_HOOKS)
void sample_pipeline_checks_begin(void)
{
  (void)setvbuf(stdout, NULL, _IONBF, 0);
  (void)setvbuf(stderr, NULL, _IONBF, 0);
  /* Before the marker, so a stop sent as soon as it appears is recorded. */
  sample_install_stop_handler();
#if defined(SIGBREAK)
  /* Windows: CTRL_BREAK_EVENT, the only console event a process in its own group receives. */
  (void)signal(SIGBREAK, on_stop_signal);
#endif
  printf("sample-pipeline: begin\n");
}

int sample_pipeline_checks_end(int rc)
{
  printf("sample-pipeline: end rc=%d\n", rc);
  return rc;
}

void sample_pipeline_checks_request_stop(const char* reason)
{
  printf("sample-pipeline: stop %s\n", reason);
  s_stop_requested = 1;
}
#endif

uint64_t sample_now_ms(void)
{
#ifdef _WIN32
  return (uint64_t)GetTickCount64();
#else
  struct timespec ts;
  /* CLOCK_MONOTONIC rather than time(): a step from NTP must not shorten or
   * extend a deadline measured against it. */
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
  {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
}

void sample_sleep_ms(long ms)
{
  if (ms <= 0)
  {
    return;
  }
#if defined(_WIN32)
  Sleep((DWORD)ms);
#else
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  (void)nanosleep(&ts, NULL);
#endif
}

void sample_sleep_until_tick_end(uint64_t tick_start_ms, uint32_t tick_ms)
{
  uint64_t spent_ms = sample_now_ms() - tick_start_ms;
  if (spent_ms < tick_ms)
  {
    sample_sleep_ms((long)(tick_ms - spent_ms));
  }
}

void sample_run_deadline_start(sample_run_deadline* deadline, uint32_t run_ms)
{
  deadline->end_ms = sample_now_ms() + SAMPLE_CONNECT_TIMEOUT_MS;
  deadline->run_ms = run_ms;
  deadline->connected = false;
}

bool sample_run_deadline_has_time_left(sample_run_deadline* deadline, bool is_connected)
{
  if (sample_is_stop_requested())
  {
    printf("Stop requested.\n");
    return false;
  }
  uint64_t now_ms = sample_now_ms();
  if (!deadline->connected && is_connected)
  {
    deadline->connected = true;
    deadline->end_ms = now_ms + deadline->run_ms;
  }
  if (now_ms < deadline->end_ms)
  {
    return true;
  }
  if (!deadline->connected)
  {
    printf("Not connected within %u s.\n", SAMPLE_CONNECT_TIMEOUT_MS / 1000u);
  }
  return false;
}
