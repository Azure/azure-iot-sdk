// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* Driving the CONNECTED subscription gate from a test.
 *
 * Kept separate from connection_test_harness.h on purpose: that header pulls in
 * internal/mono_time.h, which is only on the include path for the connection
 * suites. The feature suites (twin, c2d, direct method, software updates) need this helper
 * and nothing else from it.
 */
#ifndef AZ_IOT_TEST_SUBSCRIPTION_ACK_H
#define AZ_IOT_TEST_SUBSCRIPTION_ACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "azure/iot/az_iot_connection_client.h"

#include "support/mock_mqtt_iface.h"

/* Acknowledge every SUBSCRIBE the client has issued so far.
 *
 * CONNECTED is gated on the persistent subscriptions being SUBACKed, so a test
 * that injects only a CONNACK never reaches CONNECTED and every subsequent call
 * fails with AZ_IOT_ERR_NOT_CONNECTED.
 *
 * The mock delivers at most one queued event per process_loop, so each ack gets
 * its own do_work rather than queueing them all and pumping once. */
static inline void az_iot_test_ack_subscriptions(
    az_iot_connection_client* client,
    az_iot_mock_mqtt_client* m)
{
  size_t n = az_iot_mock_mqtt_client_call_count(m);
  for (size_t i = 0; i < n; ++i)
  {
    const az_iot_mock_call* call = az_iot_mock_mqtt_client_call_at(m, i);
    if (!call || call->kind != AZ_IOT_MOCK_CALL_SUBSCRIBE)
    {
      continue;
    }
    uint16_t packet_id = call->packet_id;
    (void)az_iot_mock_mqtt_client_inject_suback(m, packet_id, AZ_IOT_OK);
    (void)az_iot_connection_client_do_work(client, 0);
  }
}

/**
 * @brief Grants every SUBSCRIBE @p conn still awaits a SUBACK for, one SUBACK per do_work(),
 * until none is left (a SUBACK may lead to more SUBSCRIBEs).
 *
 * @param[in,out] conn The connection client.
 * @param[in,out] mock The hub session's mock MQTT client.
 * @return true when every SUBSCRIBE was granted.
 */
static inline bool az_iot_test_grant_pending_subscriptions(
    az_iot_connection_client* conn,
    az_iot_mock_mqtt_client* mock)
{
  for (size_t round = 0; round < 8u; ++round)
  {
    uint16_t packet_ids[256];
    size_t count = 0;
    for (size_t i = 0; i < conn->subscriptions.capacity && count < 256u; ++i)
    {
      if (conn->subscriptions.entries[i].state == AZ_IOT_CONNECTION_SUBSCRIPTION_SUBSCRIBING)
      {
        packet_ids[count++] = conn->subscriptions.entries[i].packet_id;
      }
    }
    if (count == 0)
    {
      return true;
    }
    for (size_t i = 0; i < count; ++i)
    {
      if (!az_iot_mock_mqtt_client_inject_suback(mock, packet_ids[i], AZ_IOT_OK))
      {
        return false;
      }
      (void)az_iot_connection_client_do_work(conn, 0);
    }
  }
  return false;
}

/**
 * @brief Completes a hub connect: a successful CONNACK with Session Present @p session_present,
 * then a granted SUBACK for every SUBSCRIBE that follows.
 *
 * @param[in,out] conn The connection client, CONNECTING on @p mock.
 * @param[in,out] mock The hub session's mock MQTT client.
 * @param[in] session_present The CONNACK's Session Present flag.
 * @return true when the CONNACK was delivered and every SUBSCRIBE granted.
 */
static inline bool az_iot_test_complete_mqttv5_connect_with_session_present(
    az_iot_connection_client* conn,
    az_iot_mock_mqtt_client* mock,
    bool session_present)
{
  az_iot_mqtt_event connack = { 0 };
  connack.kind = AZ_IOT_MQTT_EVT_CONNECTED;
  connack.status = AZ_IOT_OK;
  connack.session_present = session_present;
  if (!az_iot_mock_mqtt_client_inject_event(mock, &connack))
  {
    return false;
  }
  (void)az_iot_connection_client_do_work(conn, 0);
  return az_iot_test_grant_pending_subscriptions(conn, mock);
}

/**
 * @brief az_iot_test_complete_mqttv5_connect_with_session_present() for a new session (Session
 * Present 0).
 *
 * @param[in,out] conn The connection client, CONNECTING on @p mock.
 * @param[in,out] mock The hub session's mock MQTT client.
 * @return true when the CONNACK was delivered and every SUBSCRIBE granted.
 */
static inline bool az_iot_test_complete_mqttv5_connect(
    az_iot_connection_client* conn,
    az_iot_mock_mqtt_client* mock)
{
  return az_iot_test_complete_mqttv5_connect_with_session_present(conn, mock, false);
}

#endif /* AZ_IOT_TEST_SUBSCRIPTION_ACK_H */
