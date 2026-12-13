// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

#ifndef SAMPLE_UTILS_H
#define SAMPLE_UTILS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "azure/iot/az_iot_connection_client.h"
#include "azure/iot/az_iot_log_file.h"

typedef struct sample_config
{
  char* id_scope;
  char* reg_id;
  char* cert;
  char* key;
  char* ca;
  /* AZ_IOT_DPS_GLOBAL_ENDPOINT (optional). NULL selects the SDK default,
   * global.azure-devices-provisioning.net. Set it to run a sample against a
   * regional, private-link or sovereign-cloud provisioning endpoint, which
   * otherwise required editing the sample. */
  char* dps_global_endpoint;
} sample_config;

/**
 * @name MQTT client limits of the samples
 * @brief az_iot_connection_client_options::mqtt_limits of every sample, and the workspace that
 * holds one MQTT client of those limits. Paho sizes its own buffers and only checks the limits.
 *
 * - Send 8 KiB: CONNECT with a SAS token, a DPS request with a CSR, telemetry, twin patches and
 *   method responses of the samples.
 * - Receive 160 KiB: the smallest Maximum Packet Size the mqttv5 hub allows; holds a full direct
 *   method request and a twin GET response with both sections. Also holds a 64 KB cloud-to-device
 *   message and a DPS response with an issued chain.
 * - 8 QoS 1 exchanges in flight.
 * - Message store 16 KiB: unacknowledged messages kept for the resumed hub session, one of full
 *   size or many of the samples' size.
 * - Connect strings 4 KiB: host, client ID, user name, SAS token, TLS file paths or key URI, proxy
 *   and WebSocket path.
 * @{
 */
#define SAMPLE_MQTT_SEND_BUFFER_SIZE ((size_t)8u * 1024u)
#define SAMPLE_MQTT_RECEIVE_BUFFER_SIZE ((size_t)160u * 1024u)
#define SAMPLE_MQTT_MAX_IN_FLIGHT_MESSAGES 8u
#define SAMPLE_MQTT_MESSAGE_STORE_SIZE ((size_t)16u * 1024u)
#define SAMPLE_MQTT_CONNECT_STRINGS_SIZE ((size_t)4u * 1024u)
/** @brief Bound of az_mqtt's TLS state: Schannel on Windows (about 197 KB), else OpenSSL or
 * mbedTLS (under 5 KB). */
#if defined(_WIN32)
#define SAMPLE_MQTT_TLS_STATE_SIZE ((size_t)256u * 1024u)
#else
#define SAMPLE_MQTT_TLS_STATE_SIZE ((size_t)8u * 1024u)
#endif

/** @brief The limits above, for az_iot_connection_client_options::mqtt_limits. */
#define SAMPLE_MQTT_LIMITS                                                    \
  ((az_iot_mqtt_limits){                                                      \
      .send_buffer_size = SAMPLE_MQTT_SEND_BUFFER_SIZE,                       \
      .receive_buffer_size = SAMPLE_MQTT_RECEIVE_BUFFER_SIZE,                 \
      .max_in_flight_messages = (uint16_t)SAMPLE_MQTT_MAX_IN_FLIGHT_MESSAGES, \
      .message_store_size = SAMPLE_MQTT_MESSAGE_STORE_SIZE,                   \
      .connect_strings_size = SAMPLE_MQTT_CONNECT_STRINGS_SIZE,               \
  })

/** @brief Largest payload a sample sends back from inbound data, such as a method echo: the send
 * buffer less room for the topic and packet header. A sample answers a larger one with status 413
 * (Paho builds too, so both behave alike). */
#define SAMPLE_MQTT_ECHO_PAYLOAD_MAX (SAMPLE_MQTT_SEND_BUFFER_SIZE - 256u)

/** @brief Bytes of a static workspace for one MQTT client of #SAMPLE_MQTT_LIMITS, for the
 * adapter this build of the sample uses. */
#if defined(AZ_IOT_SAMPLE_ADAPTER_PAHO)
#define SAMPLE_MQTT_WORKSPACE_SIZE AZ_IOT_PAHO_WORKSPACE_SIZE
#elif defined(AZ_IOT_SAMPLE_ADAPTER_AZ_MQTT)
#define SAMPLE_MQTT_WORKSPACE_SIZE        \
  AZ_IOT_AZ_MQTT_WORKSPACE_SIZE(          \
      SAMPLE_MQTT_SEND_BUFFER_SIZE,       \
      SAMPLE_MQTT_RECEIVE_BUFFER_SIZE,    \
      SAMPLE_MQTT_MAX_IN_FLIGHT_MESSAGES, \
      SAMPLE_MQTT_MESSAGE_STORE_SIZE,     \
      SAMPLE_MQTT_CONNECT_STRINGS_SIZE,   \
      SAMPLE_MQTT_TLS_STATE_SIZE)
#endif
/** @} */

/**
 * @brief Log sink for samples. With AZ_IOT_SAMPLE_LOG_TO_FILE set (any
 * non-empty value), a rotating file sink writing AZ_IOT_LOG_FILE_DEFAULT_NAME in
 * the working directory (see az_iot_log_file_sink_open()); otherwise stderr.
 * Falls back to stderr, with a message, if the file cannot be opened.
 *
 * @param[in] min_level Lowest level written.
 * @return Sink to pass to az_iot_log_set_global_sink().
 */
az_iot_log_sink sample_log_sink(az_iot_log_level min_level);

// Reads DPS configuration from environment variables.
// Returns 0 on success, non-zero if any required variable is missing.
int sample_config_load(sample_config* config);

// Releases memory allocated by sample_config_load (Windows only; no-op on Linux).
void sample_config_release(sample_config* config);

// Returns a heap copy of environment variable `name`, or a heap copy of
// `fallback` when the variable is unset/empty (fallback may be NULL). Caller
// frees with free(). Avoids getenv()/strdup() to stay clean under MSVC /WX.
char* sample_env_copy(const char* name, const char* fallback);

/**
 * @brief Copy @p src into @p dst, NUL included. Portable stand-in for C11
 * strcpy_s(), which glibc does not provide.
 *
 * @param[out] dst      Destination; unchanged when @p src does not fit.
 * @param[in] dst_size  Capacity of @p dst in bytes.
 * @param[in] src       NUL-terminated source.
 * @return true if copied; false if @p src does not fit.
 */
bool sample_string_copy(char* dst, size_t dst_size, const char* src);

/**
 * @brief Read environment variable @p name, or @p fallback when unset/empty,
 * into @p dst. Prints a line to stderr when the value does not fit.
 *
 * @param[in] name      Variable name.
 * @param[in] fallback  Value when unset/empty; may be NULL.
 * @param[out] dst      Destination buffer.
 * @param[in] dst_size  Capacity of @p dst in bytes.
 * @return true if copied; false when unset with no fallback, out of memory or
 * too long.
 */
bool sample_env_copy_to_buffer(const char* name, const char* fallback, char* dst, size_t dst_size);

/**
 * @brief Whether @p name, a decoded manifest file id, can name a file in a directory without
 * leaving it: not empty, `.` or `..`, and free of `/`, `\\`, `:` and NUL.
 *
 * @param[in] name Name to check.
 * @return true when @p name is a single, plain file name.
 */
bool sample_is_plain_file_name(az_span name);

/**
 * @brief Open @p path for binary writing with owner-only access (0600) on
 * POSIX rather than fopen()'s 0666 less umask. On Windows the file keeps the
 * ACL inherited from its directory.
 *
 * @param[in] path File to write.
 * @param[in] replace false: create or truncate @p path. true: remove @p path,
 * then create it exclusively, so a file or link planted there is never opened.
 * @return Stream to close with fclose(), or NULL on failure (with @p replace,
 * including when @p path cannot be removed).
 */
FILE* sample_file_open_private(const char* path, bool replace);

/**
 * @brief Create @p path for binary writing with owner-only access (0600) on
 * POSIX. Fails when @p path exists, so nothing already there is replaced or
 * written through.
 *
 * @param[in] path File to create.
 * @return Stream to close with fclose(), or NULL on failure.
 */
FILE* sample_file_create_private(const char* path);

/**
 * @brief Create a new file, named @p path plus a unique suffix, for binary
 * writing with owner-only access (0600) on POSIX. Nothing already there is
 * replaced or written through. Being in @p path's directory, it can then
 * replace @p path through sample_file_replace().
 *
 * @param[in]  path             Name the new file's name starts with.
 * @param[out] out_unique_path  The new file's name, to free(); NULL on failure.
 * @return Stream to close with fclose(), or NULL on failure.
 */
FILE* sample_file_create_private_unique(const char* path, char** out_unique_path);

/**
 * @brief Open @p path for binary reading; on POSIX only a regular file, not
 * through a symbolic link, is opened.
 *
 * @param[in] path File to read.
 * @return Stream to close with fclose(), or NULL on failure.
 */
FILE* sample_file_open_read_no_follow(const char* path);

/**
 * @brief Open the existing file @p path for binary writing, emptied. The file itself is kept, with
 * its mode and any lock held on it; nothing is created. On POSIX only a regular file, not through a
 * symbolic link, is opened.
 *
 * @param[in] path File to rewrite.
 * @return Stream to close with fclose(), or NULL on failure.
 */
FILE* sample_file_rewrite_existing_no_follow(const char* path);

/**
 * @brief Flush @p file's buffered writes and the operating system's cache to
 * storage, so they survive a power loss.
 *
 * @param[in] file Stream open for writing.
 * @return true on success.
 */
bool sample_file_flush_to_storage(FILE* file);

/**
 * @brief Remove @p path, then, on POSIX, sync its directory so the removal
 * survives a power loss. Succeeds when @p path does not exist.
 *
 * The directory is synced also when @p path did not exist, in case an earlier
 * removal had not reached storage. If that sync fails, a line is written to
 * stderr and true is still returned, as in sample_file_replace(). On Windows
 * nothing is synced. In both cases a power loss may bring the file back.
 *
 * @param[in] path File to remove.
 * @return true when @p path is gone; durably only on POSIX, when the sync
 * succeeded.
 */
bool sample_file_remove_durably(const char* path);

/**
 * @brief Replace @p destination_path with @p source_path in one step, durably:
 * a reader sees the old file or the new one, never a partial one, and the
 * replacement survives a power loss. Flush @p source_path to storage first.
 *
 * On POSIX the directory is synced after the rename. If that sync fails, a line
 * is written to stderr and true is still returned, since readers already get
 * the new file: only then may a power loss bring back the old file (never a
 * partial one).
 *
 * @param[in] source_path      Complete file; renamed, so it is gone on success.
 * @param[in] destination_path File to replace; created when absent. Same file
 *                             system as @p source_path.
 * @return true when the destination was replaced; false when it was left as it
 * was.
 */
bool sample_file_replace(const char* source_path, const char* destination_path);

/**
 * @brief Replace @p path with a file holding @p data, atomically and durably:
 * written to a new file from sample_file_create_private_unique(), flushed with
 * sample_file_flush_to_storage(), then moved over @p path with
 * sample_file_replace(). On failure that new file is removed and @p path is
 * left as it was.
 *
 * @param[in] path File to replace; created (owner-only on POSIX) when absent.
 * @param[in] data Bytes to write; may be NULL when @p size is 0.
 * @param[in] size Number of bytes in @p data.
 * @return true when @p path holds @p data.
 */
bool sample_file_write_atomically(const char* path, const void* data, size_t size);

/**
 * @brief Finish what sample_file_write_atomically() does, for contents written
 * piece by piece: flush and close @p file, then move @p temporary_path over
 * @p path with sample_file_replace(). When @p contents_written is false, or a
 * step fails, @p temporary_path is removed and @p path is left as it was.
 *
 * @param[in] file             Stream from sample_file_create_private_unique();
 *                             closed in all cases.
 * @param[in] temporary_path   Its name, from the same call; freed in all cases.
 * @param[in] path             File to replace; the @p path given to that call.
 * @param[in] contents_written Whether every write to @p file succeeded.
 * @return true when @p path holds what was written.
 */
bool sample_file_complete_atomic_write(
    FILE* file,
    char* temporary_path,
    const char* path,
    bool contents_written);

/**
 * @brief Delete @p path durably: the deletion survives a power loss. A missing
 * file counts as deleted.
 *
 * On POSIX the directory is synced after the removal; if that fails, a line is
 * written to stderr and true is still returned, since the file is already gone.
 *
 * @param[in] path File to delete.
 * @return true when @p path no longer exists; false when it is still there,
 * with errno set by remove().
 */
bool sample_file_delete(const char* path);

/**
 * @brief Record SIGINT (Ctrl+C) and SIGTERM instead of ending the process, so a
 * sample's loop can stop and release its clients. Call once, from main().
 */
void sample_install_stop_handler(void);

/**
 * @brief Whether SIGINT or SIGTERM arrived since sample_install_stop_handler().
 *
 * @return true once a stop was requested.
 */
bool sample_is_stop_requested(void);

/**
 * @name Pipeline hooks
 * @brief Let a CI pipeline drive a sample. Compiled in only with SAMPLE_PIPELINE_HOOKS
 * (CMake option AZ_IOT_BUILD_SAMPLES_WITH_PIPELINE_HOOKS); otherwise they are no-ops and
 * sample_pipeline_checks_end() yields its argument.
 *
 * Each prints one line to stdout, at line start:
 * - `sample-pipeline: begin`
 * - `sample-pipeline: end rc=<rc>`
 * - `sample-pipeline: stop <reason>`
 *
 * sample_pipeline_checks_begin() also records CTRL_BREAK (Windows) as a stop request.
 * @{
 */
#if defined(SAMPLE_PIPELINE_HOOKS)
/** @brief Pipeline builds only: unbuffered output, begin marker, stop handler. */
void sample_pipeline_checks_begin(void);
/** @brief Pipeline builds only: prints the end marker. @return @p rc. */
int sample_pipeline_checks_end(int rc);
/** @brief Pipeline builds only: prints @p reason and requests the sample loop to stop. */
void sample_pipeline_checks_request_stop(const char* reason);
#else
#define sample_pipeline_checks_begin() ((void)0)
#define sample_pipeline_checks_end(rc) (rc)
#define sample_pipeline_checks_request_stop(reason) ((void)0)
#endif
/** @} */

// Milliseconds from an unspecified origin, never moving backwards. Only
// differences are meaningful. The SDK keeps its clock internal, so a sample
// that has to measure elapsed time brings its own.
uint64_t sample_now_ms(void);

// Blocks the calling thread for `ms` milliseconds; returns immediately for
// ms <= 0. Portable across Windows and POSIX, which every polling sample needs
// for its do_work loop.
void sample_sleep_ms(long ms);

/**
 * @brief Sleep for what is left of a @p tick_ms tick that began at
 * @p tick_start_ms (a sample_now_ms() value), so a do_work() loop cannot spin
 * when do_work() returns early. Returns at once when the tick is over.
 *
 * @param[in] tick_start_ms sample_now_ms() when the tick began.
 * @param[in] tick_ms       Tick length.
 */
void sample_sleep_until_tick_end(uint64_t tick_start_ms, uint32_t tick_ms);

/**
 * @brief Longest wait for a connection client to reach CONNECTED after open(), DPS registration
 * included. DPS assignment can remain pending beyond 180 s, so allow the e2e suites' 300 s DPS
 * budget plus 60 s for the hub connection.
 */
#define SAMPLE_CONNECT_TIMEOUT_MS 360000u

/** @brief Longest wait, once a sample's loop ended, for its send in flight to complete. */
#define SAMPLE_SEND_COMPLETION_TIMEOUT_MS 5000u

/**
 * @brief How long a sample runs: up to SAMPLE_CONNECT_TIMEOUT_MS to connect, then a fixed time
 * from the first connect, so a slow DPS registration does not shorten the run. A stop request ends
 * it early.
 */
typedef struct
{
  uint64_t end_ms; /**< sample_now_ms() when the current phase ends. */
  uint32_t run_ms; /**< Length of the run once connected. */
  bool connected; /**< The first connect happened and the run began. */
} sample_run_deadline;

/**
 * @brief Starts waiting to connect. Call right after az_iot_connection_client_open().
 *
 * @param[out] deadline Deadline to start.
 * @param[in]  run_ms   Length of the run once connected.
 */
void sample_run_deadline_start(sample_run_deadline* deadline, uint32_t run_ms);

/**
 * @brief Whether a sample's loop goes on. The first call with @p is_connected true starts the run.
 *
 * @param[in,out] deadline     From sample_run_deadline_start().
 * @param[in]     is_connected Whether the client is CONNECTED now.
 * @return false once the run is over, when the client did not connect in time, or once a stop was
 * requested (sample_is_stop_requested(); printed).
 */
bool sample_run_deadline_has_time_left(sample_run_deadline* deadline, bool is_connected);

#endif // SAMPLE_UTILS_H
