// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* A stand-in for the Eclipse Paho MQTTAsync API.
 *
 * az_iot_mqtt_paho.c is compiled straight into the connect-cleanup test and
 * linked against this instead of the real library. The reason is that the
 * failures under test -- MQTTAsync_createWithOptions, MQTTAsync_setCallbacks,
 * MQTTAsync_setDisconnected or MQTTAsync_connect returning an error after the
 * adapter has already taken custody of a private key -- cannot be provoked
 * through the real library from the adapter's own connect(): it validates its
 * inputs before it gets there. Choosing which call fails is the only thing this
 * mock exists for; it models no MQTT behaviour whatsoever.
 *
 * It also keeps the suite hermetic: the real MQTTAsync_connect starts a
 * background thread and a socket, neither of which a leak test wants. */
#ifndef AZ_IOT_TEST_MOCK_PAHO_ASYNC_H
#define AZ_IOT_TEST_MOCK_PAHO_ASYNC_H

#include <MQTTAsync.h>

#include <stdbool.h>

/* Back to "every call succeeds", counters zeroed. */
void mock_paho_reset(void);

/* Result of each hook the adapter calls, in the order connect() calls them.
 * MQTTASYNC_SUCCESS -- the reset default -- lets the call through. */
void mock_paho_set_create_rc(int rc);
void mock_paho_set_set_callbacks_rc(int rc);
void mock_paho_set_set_disconnected_rc(int rc);
void mock_paho_set_connect_rc(int rc);

/* Result of MQTTAsync_disconnect, and what it does with the completion
 * callbacks the adapter supplies.
 *
 * MQTTASYNC_SUCCESS (the reset default) accepts the call and invokes
 * onSuccess, which is what the real client does for a disconnect it completes.
 * mock_paho_set_disconnect_completion(false) accepts the call but invokes
 * onFailure instead. A non-success rc from mock_paho_set_disconnect_rc()
 * refuses the call outright and invokes neither, which is the one case the
 * adapter has to report for itself. */
void mock_paho_set_disconnect_rc(int rc);
void mock_paho_set_disconnect_completion(bool success);

int mock_paho_disconnect_calls(void);

/* Did the adapter supply completion callbacks and a context at all? Without
 * them the real client reports a client-initiated disconnect to nobody. */
bool mock_paho_disconnect_had_callbacks(void);

int mock_paho_create_calls(void);
int mock_paho_connect_calls(void);
int mock_paho_destroy_calls(void);

/* What the adapter asked for on the last MQTTAsync_connect. Valid once
 * mock_paho_connect_calls() is non-zero. */

/* The serverURI the adapter built, so a test can tell ssl:// from tcp://. */
const char* mock_paho_last_server_uri(void);

/* Were SSL options attached to the connect at all? */
bool mock_paho_last_connect_had_ssl(void);

/* MQTTAsync_SSLOptions::enableServerCertAuth (chain) and ::verify (hostname)
 * as the adapter set them. -1 when no SSL options were attached. */
int mock_paho_last_enable_server_cert_auth(void);
int mock_paho_last_verify(void);

/* MQTTAsync_SSLOptions::privateKey, i.e. the path handed to the TLS stack. */
const char* mock_paho_last_private_key(void);

/* MQTTAsync_connectOptions::httpProxy / ::httpsProxy as the adapter set them,
 * NULL when it set neither. Paho picks between them by scheme, so a proxied
 * connect must carry both. */
const char* mock_paho_last_http_proxy(void);
const char* mock_paho_last_https_proxy(void);

/* MQTTAsync_connectOptions::struct_version on the last connect. Paho ignores
 * the proxy fields below version 8, so setting them is only meaningful if the
 * options the adapter passes declare at least that. */
int mock_paho_last_connect_struct_version(void);

/* MQTTAsync_connectOptions::connectTimeout on the last connect; -1 before any. */
int mock_paho_last_connect_timeout(void);

/* The trace callback the adapter installed, so a test can drive it directly and
 * assert on what it forwards. NULL until the adapter installs one. */
MQTTAsync_traceCallback* mock_paho_trace_callback(void);

/* ------------------------------------------------------------------------- */
/* Driving the adapter's inbound callbacks directly.                          */
/*                                                                            */
/* Paho calls these from ITS OWN threads while the application thread is in    */
/* process_loop(). That concurrency is the adapter's contract, and the only    */
/* way to exercise it deterministically is to be the producer thread -- so     */
/* the mock records what the adapter registered and hands it back.             */
/*                                                                            */
/* All three are NULL until the adapter's connect() has registered them.       */
/* ------------------------------------------------------------------------- */

/* The context the adapter passed to MQTTAsync_setCallbacks: its own client
 * object, which every callback below expects as its first argument. */
void* mock_paho_callback_context(void);

MQTTAsync_messageArrived* mock_paho_message_arrived(void);
MQTTAsync_connectionLost* mock_paho_connection_lost(void);
/* The MQTT 5 server-DISCONNECT callback and its context, from MQTTAsync_setDisconnected(). */
MQTTAsync_disconnected* mock_paho_disconnected(void);
void* mock_paho_disconnected_context(void);

/* Script the MQTT v5 User Properties that mock_paho_inbound_properties() returns
 * for an inbound message, so a test can drive the adapter's inbound property
 * handling without a broker. The getters walk the MQTTProperties they are given,
 * as Paho's do.
 *
 * `pairs` is 2 * `count` NUL-terminated strings, key first. The mock keeps
 * POINTERS to them -- they must outlive the test -- and copies nothing, which
 * is what lets the property table be read concurrently by several producer
 * threads without the mock itself becoming the race under investigation.
 * Call with count 0 to go back to reporting no properties.
 *
 * MQTTProperties_add() (outbound) only records a shallow copy, so the outbound path makes no
 * allocations for the no-op MQTTProperties_free() to leak. */
void mock_paho_set_inbound_user_properties(const char* const* pairs, int count);

/** @brief An MQTTProperties over the table set by mock_paho_set_inbound_user_properties(), for an
 * inbound message. Points into the table; MQTTProperties_free() is a no-op. */
MQTTProperties mock_paho_inbound_properties(void);

/** @brief Make the @p call-th MQTTProperties_add() from now (0 first) fail; -1: never. */
void mock_paho_set_properties_add_fail_at(int call);

/** @brief The last property with @p identifier added by MQTTProperties_add() since
 * mock_paho_reset() or mock_paho_clear_added_properties(); NULL: none. Its data points at the
 * caller's storage. */
const MQTTProperty* mock_paho_added_property(enum MQTTPropertyCodes identifier);

/** @brief Forgets the properties added so far. */
void mock_paho_clear_added_properties(void);

/** @brief MQTTAsync_sendMessage() calls since mock_paho_reset(). */
int mock_paho_send_calls(void);

/** @brief Result of MQTTAsync_sendMessage(); a refused call (not MQTTASYNC_SUCCESS) keeps nothing.
 *         An accepted one gets token N, the N-th call since mock_paho_reset(). */
void mock_paho_set_send_rc(int rc);

/** @brief Result of MQTTAsync_subscribe() and MQTTAsync_unsubscribe(). Reset: MQTTASYNC_SUCCESS. */
void mock_paho_set_request_rc(int rc);

/** @brief Whether an accepted MQTTAsync_sendMessage() fails the send (MQTTASYNC_FAILURE, token 0)
 *         before it returns, as Paho's send thread may. Reset: false. */
void mock_paho_set_send_completes_at_once(bool completes_at_once);

/** @brief The response options of the last accepted MQTTAsync_sendMessage() call: its completion
 *         callbacks and context, which complete the send through the mock. Paho completes each
 *         send once: a second completion aborts, and MQTTAsync_destroy() fails the sends still
 *         pending (MQTTASYNC_OPERATION_INCOMPLETE). */
const MQTTAsync_responseOptions* mock_paho_last_send_response(void);

/** @brief The response options of the last accepted MQTTAsync_unsubscribe() call, which a test
 *         calls to deliver its UNSUBACK. */
const MQTTAsync_responseOptions* mock_paho_last_unsubscribe_response(void);

#endif /* AZ_IOT_TEST_MOCK_PAHO_ASYNC_H */
