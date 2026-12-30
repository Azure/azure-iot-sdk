# End-to-end (e2e) tests — C SDK

This document describes the end-to-end test infrastructure for the C SDK
(`c/`). E2E tests validate real scenarios against a **live Azure IoT Hub / DPS**
instance, complementing the in-memory unit tests and the broker-gated
conformance suite.

> Scope: this infrastructure covers the C SDK only. It deliberately reuses the
> same Azure provisioning script that the dotnet CI uses. The service (cloud)
> side of each scenario is a small **in-process C facade** — there is no dotnet
> harness and no subprocess.

---

## Goals & constraints

The infrastructure was designed to satisfy these requirements:

- **SOLID — no flaky tests.** The suite is a real gate (missing cloud resources
  fail loudly, never a silent skip), uses unique per-run correlation markers,
  starts the telemetry watcher *before* the send, and always tears down its
  resource group.
- **As parallel as possible.** The OS matrix legs run concurrently, each in its
  own isolated resource group.
- **Long-running suites out of PRs.** Software updates e2e needs a DPS, ADR namespace and
  Device Update instance linked together, so it runs in its own workflow, not on PRs.
- **Cross-platform.** Every scenario runs on both Windows and Linux hosts, except those in
  [Not run on Windows](#not-run-on-windows).

---

## Architecture

Every scenario runs **in a single process**: one native cmocka test executable
(`az_iot_tests_e2e`) plays *both* halves and drives them cooperatively. There is
no dotnet, no subprocess, and no cross-process handshake.

```mermaid
flowchart LR
    subgraph Proc["az_iot_tests_e2e — one process (Windows or Linux)"]
        Device["device half<br/>shipping SDK + Paho or az_mqtt<br/>(DPS x509 provision)"]
        Service["cloud half<br/>az_iot_e2e_service facade<br/>(AMQP + HTTPS/SAS, hidden)"]
    end
    Device -- "MQTT: telemetry / c2d / method / twin" --> Azure[("Azure IoT Hub / DPS")]
    Service -- "AMQP: telemetry receive + c2d send" --> Azure
    Service -- "HTTPS + SAS: method invoke, twin get/patch" --> Azure
```

The test loop interleaves `az_iot_connection_client_do_work` (device) with the
service facade's pump/poll so neither side blocks the other. Everything is
single-threaded and non-blocking.

### Device half — the shipping SDK

The device is the public SDK over an MQTT adapter, connected exactly like a
real device: **DPS provisioning with an X.509 individual enrollment**
(`dps.id_scope` set → the connection client provisions internally, then connects to the assigned hub). The connection
client builds its MQTT 3.1.1 and v5 clients with the adapter's descriptor (`mqtt_adapter`) in a heap workspace, sized in
[`e2e_mqtt_adapter.h`](../../tests/e2e/tests/e2e_mqtt_adapter.h). Each suite that connects is built once per adapter in the build:
`<suite>` over Paho and `<suite>_az_mqtt` over az_mqtt, selected in the sources with
`AZ_IOT_E2E_ADAPTER_PAHO` or `AZ_IOT_E2E_ADAPTER_AZ_MQTT`. The workflows enable both, and their
`ctest -R` filters run both. The custody suites run over az_mqtt only with OpenSSL TLS. The send
buffer in those sizes is 1 MiB + 64 KiB: the telemetry size cases publish 1 MiB + 4 KiB, plus MQTT headers. The connect flow + all four scenarios live in
[`e2e_scenarios_test.c`](../../tests/e2e/tests/e2e_scenarios_test.c); the connect
is done once for the whole suite via cmocka's group setup.

Device configuration is environment-driven (materialized to files by CI):

| Env var | Meaning |
| --- | --- |
| `AZ_IOT_DPS_ID_SCOPE` | DPS id scope (required) |
| `AZ_IOT_DPS_REGISTRATION_ID` | registration id; also the **device id** the cloud half targets (required) |
| `AZ_IOT_CLIENT_CERT` | path to the device X.509 cert PEM (required) |
| `AZ_IOT_CLIENT_KEY` | path to the device X.509 private key PEM (required) |
| `AZ_IOT_TRUSTED_CA` | path to a CA bundle PEM for TLS server auth (required) |
| `AZ_IOT_DPS_GLOBAL_ENDPOINT` | DPS global endpoint override (optional) |

### Cloud half — the `az_iot_e2e_service` facade

[`az_iot_e2e_service.h`](../../tests/e2e/service/az_iot_e2e_service.h) is a
plain-C facade that lets the test act as the cloud side **without exposing the
transport it uses**. All of the vendored AMQP (`az_amqp`) and HTTPS/SAS machinery
is confined to its implementation and linked **PRIVATE**, so a test translation
unit can never include an AMQP header. This keeps the SDK's MQTT-only device
charter intact: AMQP lives strictly behind this test boundary.

- **Telemetry** (AMQP receive): watches the Event Hub-compatible endpoint.
- **C2D** (AMQP send): sends a cloud-to-device message and awaits acceptance.
- **Direct method / twin** (HTTPS + SAS): a small pumpable HTTP/1.1 client drives
  the IoT Hub REST API so it interleaves with the device's pump.

Service configuration (set by the provisioning config script):

| Env var | Meaning |
| --- | --- |
| `IOTHUB_CONNECTION_STRING` | IoT Hub service policy connection string (c2d / method / twin); optional with `IOTHUB_SERVICE_ACCESS_TOKEN` |
| `IOTHUB_SERVICE_ACCESS_TOKEN` | Microsoft Entra access token for `https://iothubs.azure.net` (optional). When set, it authorizes every hub service call instead of SAS (`Bearer`, on REST and on the AMQP CBS put-token), for a hub with local authentication disabled |
| `IOTHUB_HOSTNAME` | IoT Hub host name for `IOTHUB_SERVICE_ACCESS_TOKEN` (optional; else that of `IOTHUB_CONNECTION_STRING`) |
| `IOTHUB_EVENTHUB_CONNECTION_STRING` | Event Hub-compatible endpoint connection string (telemetry); no key needed with `IOTHUB_EVENTHUB_ACCESS_TOKEN` |
| `IOTHUB_EVENTHUB_ACCESS_TOKEN` | Microsoft Entra access token for `https://eventhubs.azure.net` (optional). When set, telemetry is read with it (CBS token type `jwt`) instead of SAS. The built-in endpoint accepts only SAS, so this needs device messages routed to an Event Hub |
| `IOTHUB_EVENTHUB_LISTEN_NAME` | Event Hub entity name (optional; else from the connection string) |
| `IOTHUB_EVENTHUB_PARTITION_COUNT` | partitions to watch (optional; default 4) |
| `IOTHUB_EVENTHUB_CONSUMER_GROUP` | consumer group to read (optional; default `$Default`) |

The telemetry watcher only receives messages enqueued from 5 minutes before it
starts (an Event Hubs enqueued-time filter), so a reused hub's backlog is skipped.
That window still holds every device's traffic on a shared hub (often hundreds of
messages), so each test starts the watch with a capture filter (its device id or
marker): only bodies containing it enter the watcher's 64-message capture ring, and
other traffic cannot evict a marker the test is about to check.

Concurrent runs share the consumer groups, and Event Hubs detaches a sixth reader of
a partition in a group. When a receiver is detached, the watcher logs
`[e2e] telemetry: the service detached the receiver of partition <n>`, waits 5 s and
reconnects, reading again from the time the watch began. The replayed events are
dropped by their per-partition sequence number, so none is captured twice. The
reconnect closes the socket without waiting, and each `do_work` call advances the
connection setup by at most one step. Setup ends once every receiver's attach is
answered, and fails after 60 s. `az_iot_tests_e2e_amqp_telemetry` covers replay
dropping, the reconnect and the setup deadline against an in-memory Event Hubs
peer, with no live service.

SAS tokens are built with OpenSSL (HMAC-SHA256 + base64) on both platforms. Note
the two key conventions the facade handles: Event Hubs signs with the **raw** key
string, while IoT Hub **base64-decodes** the key first. With `IOTHUB_SERVICE_ACCESS_TOKEN` set,
the IoT Hub calls send that token instead, and `IOTHUB_REGISTRY_CONNECTION_STRING` is not used.

### Scenarios

The suite runs four scenarios in one process, each with a unique per-run
correlation marker so a fresh hub never confuses stale data:

1. **telemetry** — the device publishes a marked message; the cloud half observes
   it on the Event Hub endpoint. The watcher starts *before* the send (so nothing
   is missed) and is released afterwards.
2. **c2d** — the cloud sends a marked message; the device's C2D handler receives
   and matches it.
3. **direct method** — the cloud invokes `echo`; the device echoes the payload
   back with `200`; the cloud asserts the status and body.
4. **twin** — the cloud patches a desired property (the device observes it), then
   the device reports a property (the cloud reads it back via a twin GET).

**SAS suites** (every run; a DPS symmetric-key enrollment group, provisioned or
shared; env `AZ_IOT_DPS_SAS_GROUP_KEY`, `AZ_IOT_DPS_SAS_REGISTRATION_ID`,
`AZ_IOT_DPS_ID_SCOPE`, `AZ_IOT_TRUSTED_CA`):

- [`e2e_sas_test.c`](../../tests/e2e/tests/e2e_sas_test.c) — DPS and hub over SAS
  from the group key, then telemetry. `ci-c-e2e`.
- [`e2e_fileupload_test.c`](../../tests/e2e/tests/e2e_fileupload_test.c) — its
  SAS-key scenario uploads a file as `<AZ_IOT_DPS_SAS_REGISTRATION_ID>-fu`.
- [`e2e_csr_sas_test.c`](../../tests/e2e/tests/e2e_csr_sas_test.c) — DPS over SAS
  with a CSR; the hub over the DPS-issued certificate, then telemetry. Also needs
  `AZ_IOT_BUILD_E2E_CSR` (group linked to the signing CA). `ci-c-e2e` (`test_csr`).

**TPM suite** (built with every e2e build and run by `ci-c-e2e` on Linux and Windows, on pull
requests and on main; env `AZ_IOT_DPS_ID_SCOPE`, `IOT_DPS_CONNECTION_STRING` (a DPS policy with
EnrollmentWrite and RegistrationStatusWrite) or, for a DPS with local authentication disabled,
`IOT_DPS_SERVICE_HOSTNAME` and `IOT_DPS_SERVICE_ACCESS_TOKEN` (a Microsoft Entra access token for
`https://azure-devices-provisioning.net` of a principal with Device Provisioning Service Data
Contributor on it), `IOTHUB_CONNECTION_STRING` (or `IOTHUB_HOSTNAME` and
`IOTHUB_SERVICE_ACCESS_TOKEN`), `IOTHUB_EVENTHUB_CONNECTION_STRING`; optional
`IOTHUB_REGISTRY_CONNECTION_STRING` (RegistryWrite, its policy signs the device delete when there
is no `IOTHUB_SERVICE_ACCESS_TOKEN`) and `AZ_IOT_TRUSTED_CA`):

- [`e2e_tpm_test.c`](../../tests/e2e/tests/e2e_tpm_test.c) — a TPM simulated in software
  (`samples/common/sample_tpm_sim.c`) gets a new individual enrollment through the DPS service
  API, registers over HTTPS, connects to the assigned mqttv3 hub with TPM-signed SAS tokens and
  sends telemetry. It then deletes the device and its enrollment, expects the hub to refuse the
  identity, enrolls it again under a new device ID, registers again and sends again. The enrollment, registration and device are deleted.
  `ci-c-e2e`.

**mqttv5 suites** (`AZ_IOT_BUILD_E2E_MQTTV5`; DPS assigns the device to an mqttv5 hub):

- [`e2e_mqttv5_custom_topic_test.c`](../../tests/e2e/tests/e2e_mqttv5_custom_topic_test.c) — needs the
  hub's custom topic templates `e2e/{deviceId}/#` and `e2e/shared/#`. Telemetry as a baseline;
  QoS 1 and QoS 0 publishes to those templates reach the events endpoint; a topic no template
  allows and another device's id are refused without disconnecting; a `{deviceId}` template formats
  to the connected id; a topic at exactly 256 bytes or 15 levels is accepted and one past either is
  refused locally (`AZ_IOT_ERR_INVALID_ARG`); several user properties are accepted (body routed); a
  subscription to a filter outside every topic group is refused with SUBACK 0x87, reported to
  `on_subscription`, and the session stays up. Receiving on a granted subscription is in the
  topic group subscribe suite below.
  `ci-c-e2e-mqttv5`.
  `AZ_IOT_E2E_SKIP_CUSTOM_TOPIC_ROUTING` turns the routed checks into skips when nothing arrives.
- [`e2e_mqttv5_topic_group_subscribe_test.c`](../../tests/e2e/tests/e2e_mqttv5_topic_group_subscribe_test.c)
  — needs `AZ_IOT_E2E_PUBSUB_TOPIC_TEMPLATE`, a template the hub's topic groups let the device both
  publish and subscribe to (e.g. `alerts/{deviceId}`). Device side only. A granted QoS 1
  subscription receives the device's own message on the formatted topic with its properties, not
  retained; a QoS 0 subscription receives a QoS 1 publish at QoS 0; an unsubscribed filter receives
  nothing; `$share/<group>/<template>` (a group per device and run) is granted and delivers on the real topic; on a new session
  (`AZ_IOT_SESSION_CONTINUITY_CLEAN`, `close()` then `open()`) the subscription is sent again and
  reported. Not in a pipeline yet: the `ci-c-e2e-mqttv5` hub does not grant topic group
  subscriptions.
- [`e2e_mqttv5_twin_test.c`](../../tests/e2e/tests/e2e_mqttv5_twin_test.c) — desired properties
  patched through the service REST API. Without `twin_push.push_desired`, no change arrives while
  connected and a GET delivers it as a snapshot; with it, the snapshot is pushed on connect and each
  change arrives as a patch. Reported patches are acked with the version the REST twin shows; a
  null member deletes; a stale `if_match`, non-JSON and a 40 KiB patch are refused without losing
  the session. GET returns both sections, or the selected ones, omitting a payload whose version
  `if_not_match` names. `twin_push.push_reported` pushes the reported section on connect; a desired
  change made offline, or before a late handler is set, arrives as a snapshot. A second connection
  with the same identity evicts the session: a GET in flight completes with an error and a desired
  change made during the outage arrives after the automatic reconnect. A 1 ms request timeout
  completes a GET `TIMEOUT`; the default `max_pending_requests` GETs are accepted and the next refused; a
  pushed reported section without a handler is dropped. One connection per test, on one device.
  `ci-c-e2e-mqttv5`.
- [`e2e_mqttv5_connection_test.c`](../../tests/e2e/tests/e2e_mqttv5_connection_test.c) — DPS
  reports the `mqttV5` profile; the saved hub (`iothub_hostname`, `device_id`, `connection_profile`
  with the `dps` fields) connects without DPS and its telemetry reaches the events endpoint; an
  unreachable saved hub and a saved hub declared mqttv3 both end on the mqttv5 hub through DPS;
  three `close()`/`open()` cycles each complete a twin GET; a second connection with the same
  identity evicts the first, which reconnects and sends telemetry and a twin GET. Every state
  transition is printed. `ci-c-e2e-mqttv5`.
- [`e2e_mqttv5_transport_test.c`](../../tests/e2e/tests/e2e_mqttv5_transport_test.c) — DPS and the
  mqttv5 hub over WebSockets (443, default path), over TCP through an HTTP CONNECT proxy, and over
  WebSockets through the proxy, each with a telemetry round trip; the proxy's access log
  (`AZ_IOT_E2E_PROXY_LOG`) must show the CONNECT to DPS, then to the hub. A proxy on a closed port
  keeps the device off the hub and sends nothing, through DPS and on a direct mqttv5 hub connect
  to the assigned hub. Needs `AZ_IOT_PROXY_HOST`/`_PORT`; fails without them. `ci-c-e2e-mqttv5`
  (tinyproxy on Linux; [`eng/e2e-connect-proxy.py`](../../eng/e2e-connect-proxy.py) on Windows,
  which logs the same CONNECT lines).
- [`e2e_mqttv5_direct_method_test.c`](../../tests/e2e/tests/e2e_mqttv5_direct_method_test.c) —
  methods invoked through the service REST API. Answers (200, 500, no payload, a result body of
  exactly a run-time `max_result_body_size` of 1024) reach the caller; undeclared, wrong-case and
  withdrawn calls are refused not found, a call past a run-time `max_concurrent_invocations` busy
  and a too-short timeout insufficient time, without running the handler; an unanswered call times
  out and a late answer is not sent; concurrent calls get their own results; an answer while
  offline is refused `AZ_IOT_ERR_NOT_CONNECTED` and sent after the reconnect, and a call made
  while offline reaches the device after it. One connection for the suite. `ci-c-e2e-mqttv5`.
- [`e2e_mqttv5_telemetry_test.c`](../../tests/e2e/tests/e2e_mqttv5_telemetry_test.c) — telemetry
  read back from the events endpoint with its AMQP properties, application properties and
  annotations: routing; `$.ct` / `$.cid` as AMQP content-type / correlation-id; `$.mid`, `$.ce`,
  `$.uid`, `$.ctime`, `$.sub`; custom application properties; eight messages in flight keep their
  order; a 512 KB - 8 KiB body is routed whole and a 1 MiB + 4 KiB body is refused (or the session
  dropped), never routed, and telemetry flows again after. `ci-c-e2e-mqttv5`.
  `AZ_IOT_E2E_ROUTE_MESSAGE_LIMIT_BYTES` names a lower limit of the route to the Event Hub read:
  the 512 KB - 8 KiB body then need only be acknowledged, and one 8 KiB under that limit is routed
  whole.
- [`e2e_mqttv5_custody_test.c`](../../tests/e2e/tests/e2e_mqttv5_custody_test.c) — the device key
  inside a SoftHSM2 token (`eng/setup-softhsm.sh`, named by `AZ_IOT_CLIENT_KEY_URI`): DPS and the
  mqttv5 hub accept it, telemetry reaches the events endpoint, and a reconnect loads the key
  reference again. Also needs `AZ_IOT_BUILD_E2E_PKCS11`; fails without the token.
  `ci-c-e2e-mqttv5`.

Direct-hub mode (`AZ_IOT_HUB_HOSTNAME`, `AZ_IOT_DEVICE_ID`) reaches an mqttv5 hub with
`AZ_IOT_HUB_CONNECTION_PROFILE=mqttv5`; without DPS, nothing else reports the hub's profile.

---

## Build & CMake wiring

- CMake option `AZ_IOT_BUILD_E2E` (default **OFF**) in
  [`c/cmake/az_iot_options.cmake`](../../cmake/az_iot_options.cmake).
- [`c/tests/CMakeLists.txt`](../../tests/CMakeLists.txt) adds the `e2e`
  subdirectory when `AZ_IOT_BUILD_E2E` is ON; the configure step fails unless Paho or
  az_mqtt is built (the device half needs a real MQTT adapter).
- [`c/tests/e2e/CMakeLists.txt`](../../tests/e2e/CMakeLists.txt) builds the
  vendored `az_amqp` (under `c/tests/deps/amqp`, test-only), the
  `az_iot_e2e_service` facade, and the `az_iot_tests_e2e` cmocka executable
  (registered with CTest as `az_iot_tests_e2e`, so `ctest -R e2e` selects it).

Build & run locally (needs provisioned Azure + the env vars above):

```pwsh
# from c/  (Windows needs a VS dev shell; Linux needs ninja)
cmake --preset windows-msvc-debug -DAZ_IOT_BUILD_E2E=ON -DAZ_IOT_WITH_PAHO=ON -DAZ_IOT_WITH_AZ_MQTT=ON
cmake --build --preset windows-msvc-debug --config Debug --target az_iot_tests_e2e az_iot_tests_e2e_az_mqtt
ctest --test-dir build/windows-msvc-debug -C Debug -R e2e --output-on-failure
```

---

## CI pipelines

### `ci-c-e2e` (Azure Pipelines)

[`.azure-pipelines/ci-c-e2e.yml`](../../../.azure-pipelines/ci-c-e2e.yml)
([`templates/jobs-c-e2e.yml`](../../../.azure-pipelines/templates/jobs-c-e2e.yml)) runs on every
pull request to `main` and `releases/public-preview` that is not a draft (a draft runs once it
is marked ready for review), every merge queue entry of either (its
`gh-readonly-queue/<branch>/*` branch, like a pull request), nightly (11:00 UTC on `main`, 14:00 UTC on
`releases/public-preview`) and on demand. It has no push trigger: what merges is what a pull request
or merge queue run tested. A `changes` job skips the work of a pull request or merge queue entry that
changes nothing under `c/`, `common/` (Markdown aside) or `.azure-pipelines/`, and the `gate` job
(**C e2e gate**) is the single result to require.

| Job | Runs on | Purpose |
| --- | --- | --- |
| `setup` | ubuntu | scheduled and manual runs only: provisions one resource group (IoT Hub + DPS + Event Hubs) and publishes the encrypted test configuration |
| `setup_csr` | ubuntu | scheduled and manual runs only: provisions a certificate-management resource group (IoT Hub + DPS linked to Azure Device Registration) and publishes its encrypted test configuration |
| `setup_samples` | ubuntu | scheduled and manual runs only: provisions the samples' resource group (IoT Hub + DPS + Event Hubs, file upload) |
| `setup_samples_csr` | ubuntu | scheduled and manual runs only: provisions the CSR samples' certificate-management resource group |
| `test` | ubuntu (OpenSSL 3.0 and 4.1.0) + windows (4.1.0) | restores OpenSSL 4.1.0 from the pipeline cache (builds it on a miss), builds the e2e tests once, and runs four groups at the same time, each in its own process on its own device: `core` (every e2e suite but the three below, plus custody on Linux), `transport_paho`, `transport_az_mqtt`, `sas` (both adapters). Each line of a group's output is prefixed with its name. The OpenSSL 3.0 job publishes `coverage-trace-e2e` when every group passed |
| `test_csr` | ubuntu (OpenSSL 3.0) + windows (4.1.0) | builds and runs the CSR suites (`e2e_csr`, both adapters) on its own bootstrap device; the Linux job publishes `coverage-trace-e2e-csr` |
| `coverage_combined` | ubuntu | not on pull requests, nor in the gate: the combined coverage report ([code-coverage.md](code-coverage.md#nightly-combined-coverage)) |
| `esp32_qemu` | ubuntu, esp32, esp32c3 and esp32s3 (matrix) | the ESP32 IoT Hub sample in QEMU, always on the shared environment ([ESP32 in QEMU](#esp32-in-qemu)) |
| `samples` | ubuntu + windows, 2 adapters each | the connecting samples (`samples_mqttv3`, [Samples](#samples)) |
| `samples_csr` | ubuntu + windows, 2 adapters each | the certificate-management samples (`samples_csr`) |
| `teardown`, `teardown_csr`, `teardown_samples`, `teardown_samples_csr` | ubuntu | scheduled and manual runs only: delete the resource groups, even when a job failed or the run was canceled |

Each group of a `test` job has its own device (index os-index * 4 + group-index) and Event Hubs
consumer group, so the groups run in parallel without sharing a device, twin or reader quota (Event
Hubs allows 5 readers per partition per consumer group).

**Local authentication disabled.** The tests reach the hub and the Event Hub with Microsoft Entra
tokens only. Each job takes the pipeline service connection principal's tokens for
`https://iothubs.azure.net` (`IOTHUB_SERVICE_ACCESS_TOKEN`), `https://eventhubs.azure.net`
(`IOTHUB_EVENTHUB_ACCESS_TOKEN`) and `https://azure-devices-provisioning.net`
(`IOT_DPS_SERVICE_ACCESS_TOKEN`) right before the tests, which run without the Azure CLI login. The
tokens live 60-90 minutes. The CSR samples acquire fresh tokens before each of three serial
batches, each limited to 45 minutes of CTest timeouts; the build verifies that every CSR sample
belongs to exactly one batch. Results are published together, and any failed batch fails the job.
Other jobs acquire tokens once. The CSR suites make no hub or DPS
service calls, so `test_csr` takes no tokens. The built-in Event
Hub-compatible endpoint accepts only shared access keys, so device messages are routed to an Event
Hub (`telemetry`, 4 partitions, consumer groups `e2e-0`..`e2e-11`) in a namespace with local
authentication disabled; the hub sends with its system-assigned identity (**Azure Event Hubs Data
Sender**). Devices keep their X.509 and SAS credentials. A provisioned DPS has local authentication
disabled too; the shared one is called with the token once `E2E-SHARED-DPS-SERVICE-HOSTNAME`
is set, and with its connection string otherwise.

**Provisioned environment (scheduled and manual runs).** `setup` creates the hub with
`disableLocalAuth=true` (`iot-sdks-e2e-fx` `-DisableLocalAuth`) and the DPS likewise
(`-DisableDpsLocalAuth`; its configuration has `IOT_DPS_SERVICE_HOSTNAME` instead of
`IOT_DPS_CONNECTION_STRING`), grants the principal **IoT Hub Data Contributor** on the hub,
**Device Provisioning Service Data Contributor** on the DPS (and waits until the DPS accepts its
token) and **Azure Event Hubs Data Receiver** on the Event Hub, and creates one
consumer group per device (`e2e-<index>`). Those role assignments take up to five minutes to apply,
so each test job waits until five minutes after them before it runs the suites. The configuration
is published encrypted, its key passed to the test jobs as a secret output.

The service connection must be allowed to create these role assignments on every new resource
group. If its delegated role-assignment permission has an allowlist condition, retain the existing
roles and include **Device Provisioning Service Data Contributor**
(`dfce44e4-17b7-4bd1-a6d1-04996ec95633`) in the request (write) and resource (delete) role lists.
An Owner or User Access Administrator must update that condition. Shared-environment PR runs do
not exercise this provisioning permission.

**Shared environment (pull requests).** Pull request runs (and manual runs with pipeline parameter
`environment` set to `shared`) skip `setup` and `teardown` and use a
long-lived IoT Hub, DPS and Event Hub, whose settings Key Vault `kv-aziotclb` holds (pipeline
parameter `sharedKeyVault`). Each job reads them with the service connection and issues its own
device certificate from the DPS X.509 enrollment group's CA
([`c/eng/e2e-shared-device.ps1`](../../eng/e2e-shared-device.ps1) `-EntraAuthentication`,
registration ID `ci-ado-<build>-<attempt>-<index>`); the SAS suite registers under the DPS
symmetric-key enrollment group. Its secrets:

| Secret | Value |
| --- | --- |
| `E2E-SHARED-GROUP-CA` | base64 of a PEM holding the X.509 enrollment group's CA certificate and its private key |
| `E2E-SHARED-IOTHUB-HOSTNAME` | IoT Hub host name |
| `E2E-SHARED-EVENTHUB-KEYLESS-CS` | `Endpoint=sb://<namespace>.servicebus.windows.net/;EntityPath=<event hub>`, no key |
| `E2E-SHARED-EVENTHUB-PARTITION-COUNT` | that Event Hub's partition count |
| `E2E-SHARED-ID-SCOPE` | DPS ID scope |
| `E2E-SHARED-SAS-GROUP-KEY` | primary key of the DPS symmetric-key enrollment group |
| `E2E-SHARED-DPS-SERVICE-HOSTNAME` | optional: DPS service host name (`<name>.azure-devices-provisioning.net`); with it, the TPM suite calls DPS with its token |
| `E2E-SHARED-DPS-CS` | DPS policy with EnrollmentWrite and RegistrationStatusWrite, for the .NET suite and, without `E2E-SHARED-DPS-SERVICE-HOSTNAME`, the TPM suite; optional with it |

The principal needs **Key Vault Secrets User** on the vault, **IoT Hub Data Contributor** on the
hub, **Device Provisioning Service Data Contributor** on the DPS and **Azure Event Hubs Data Receiver** on the Event Hub, which needs consumer groups
`e2e-0`..`e2e-11` and, for the samples, `samples-0`..`samples-3`. Jobs pick consumer groups from the build ID and device index, so a run uses
each at most twice. The hub routes device messages to that Event Hub and to the built-in
endpoint, and needs file upload with notifications. The TPM suite deletes its enrollment and
device; other devices the runs register stay in the shared hub. Pull requests from forks get no
service connection and fail.

The .NET e2e pipeline (`ci-dotnet`, standard suite) runs its pull requests on the same hub and DPS:
each test job writes its configuration with `get-c-e2e-access.ps1` (registration ID
`ci-ado-<build>-<attempt>-<0 or 4>`, unused) and its tests take `IOTHUB_HOSTNAME`,
`IOT_DPS_ID_SCOPE` and `IOT_DPS_CONNECTION_STRING` (`E2E-SHARED-DPS-CS`). They create individual
enrollments with random IDs and delete them and their devices, even when a test fails; a canceled
job leaves its current ones in the shared hub and DPS. They read no telemetry and no file upload
notifications. The shared hub is linked to Azure Device Registry, where DPS fails (409000) to register
a device again after its hub identity is deleted, so pull request runs skip the tests in category
`ReprovisioningAfterHubDeviceDeletion`; runs on their own environment include them.

**CSR environment.** The CSR suites need DPS enrollment groups linked to a certificate policy of
Azure Device Registration, which issues the devices' operational certificates. `setup_csr`
provisions one (`provision.ps1` suite `c-e2e-csr`, hub and DPS `disableLocalAuth=true`) with one bootstrap
identity under the X.509 group per `test_csr` job (`IOT_DPS_GROUP_X509_*_<index>`), so both run in
parallel. On the shared environment, each `test_csr` job issues its bootstrap device from the
group's issuing CA ([`e2e-shared-device.ps1`](../../eng/e2e-shared-device.ps1) `-Csr`, registration
ID `ci-ado-csr-<build>-<attempt>-<index>`), with these secrets of the same vault:

| Secret | Value |
| --- | --- |
| `E2E-CSR-SHARED-GROUP-CA` | base64 of a PEM holding the X.509 group's issuing CA certificate and its private key, then any CA certificates above it (issuer first) |
| `E2E-CSR-SHARED-ID-SCOPE` | DPS ID scope |
| `E2E-CSR-SHARED-DPS-HOST` | DPS device endpoint |
| `E2E-CSR-SHARED-SAS-GROUP-KEY` | primary key of the symmetric-key group linked to the same certificate policy |

Both groups assign their devices to the shared environment's hub, so the CSR samples (below) use its
`E2E-SHARED-IOTHUB-HOSTNAME`, `-EVENTHUB-KEYLESS-CS` and `-EVENTHUB-PARTITION-COUNT` and its role
assignments.

The .NET CSR pipeline (`ci-dotnet-e2e-csr`) runs its pull requests on this environment too: each
test job writes its configuration with `get-c-e2e-access.ps1` (`E2E_DOTNET`, registration ID
`ci-ado-csr-<build>-<attempt>-<0 or 1>`) plus the hub's variables. Its tests provision through the
two groups and delete their devices; its TPM test skips, as in provisioned runs, without the
`ADR_CERT_MGMT_*` names of a certificate policy.

See [`.azure-pipelines/README.md`](../../../.azure-pipelines/README.md) for the scripts it shares
with the .NET pipelines and the permissions it needs.

### GitHub Actions workflows

No C e2e test runs in GitHub Actions. The C workflows end with a gate job, the single check name
for rulesets to require: `ci-c-gate`, `ci-c-static-analysis-gate`, `codeql-c-gate` and
`ci-c-yocto-gate`.

[`cleanup-e2e-resources.yml`](../../../.github/workflows/cleanup-e2e-resources.yml)
is the nightly backstop: it reaps any `CSDKE2E*` (C), `DotnetE2ETestPipeline-*`
(dotnet) or `DotnetLonghaul-*` (dotnet longhaul) group older than 8 h (via
`Remove-LeftoverAzureResourceGroups`),
covering what teardown structurally cannot — an asynchronous `--no-wait` delete
failure, or a runner that dies before teardown.

### MQTTv5 e2e (Azure Pipelines)

The shared mqttv5 environment (ADR-linked mqttv5 hub and DPS) is kept usable by the Azure Pipelines
pipeline [`e2e-mqttv5-adr-namespace.yml`](../../../.azure-pipelines/e2e-mqttv5-adr-namespace.yml)
(every 15 minutes on `releases/public-preview`, or manual; a run exits while another one is in
progress). The ADR namespace
can disappear from ARM, removing its role assignments; DPS registrations then fail.
[`c/eng/e2e-mqttv5-adr-namespace.ps1`](../../eng/e2e-mqttv5-adr-namespace.ps1) re-creates it
(same name, hub region), ensures the 8 role assignments, re-links hub and DPS, and pushes the
namespace to DPS; when the namespace is healthy it makes one ARM read. Inputs are Key Vault secrets
(`sharedKeyVault`, default `kv-aziotclb`) `E2E-MQTTV5-SHARED-RESOURCE-GROUP`, `-HUB-NAME`, `-DPS-NAME`
and `-ADR-NAMESPACE`; optional `-SUBSCRIPTION-ID` (default: the service connection's subscription)
and `-ADR-API-VERSION` (default `2026-11-02-preview`), which must match the version the namespace
was linked with. Optional
`-SU-INSTANCE` names the Software Updates instance (same resource group) to keep linked as
`updating/su-1`: linked by a separate PATCH after hub and DPS, with its 3 role assignments. An
optional secret takes its default only when it does not exist; any other Key Vault error fails the
run. A rebuild
re-sends existing updating endpoints, and a namespace still in an operation is waited out, not
rebuilt. The service connection's principal needs Key Vault Secrets User on the vault and Contributor
on the resource group. Grant the link's role assignments (hub, DPS and namespace identities) on the
resource group once: those survive the namespace, so the pipeline creates none and needs no role
assignment write unless the namespace identity changes.

[`ci-c-e2e-mqttv5.yml`](../../../.azure-pipelines/ci-c-e2e-mqttv5.yml) runs the mqttv5 suites and
the [samples](#samples-on-an-mqttv5-hub) on that environment, on Linux and Windows (MSVC: Paho over
OpenSSL 4.1.0, az_mqtt over Schannel; custody is Linux only, see
[Not run on Windows](#not-run-on-windows)). Four jobs per OS each run a few suites one after the
other (variable `suites`, `<suite>:<adapter>[:<shard>]`), about 11-14 minutes of tests per job, each
suite run with its own device; the twin, transport and custom topic suites run per adapter, in
different jobs. A shard (`AZ_IOT_TEST_SHARD=<index>/<count>`, see
[`test_shard.h`](../../tests/support/test_shard.h)) can split a suite further. The jobs rely on
the namespace repair's schedule (above). Each job reads secrets
`E2E-MQTTV5-SHARED-GROUP-CA`, `-ID-SCOPE`, `-DPS-HOST`, `-IOTHUB-HOSTNAME` (the hub's service host
name), `-EVENTHUB-KEYLESS-CS` and `-EVENTHUB-PARTITION-COUNT` from `sharedKeyVault` through the
service connection (Key Vault Secrets User), and issues a device with
`e2e-shared-device.ps1 -Prefix E2E_MQTTV5_SHARED -EntraAuthentication`, registration ID
`ci-ado-mqttv5-<suite>-<build>-<attempt>-<job>`
([`run-c-e2e-mqttv5.ps1`](../../../.azure-pipelines/scripts/run-c-e2e-mqttv5.ps1)). The hub has
local authentication disabled, as for [`ci-c-e2e`](#ci-c-e2e-azure-pipelines): the tests reach it
with the service connection principal's Microsoft Entra tokens (IoT Hub Data Contributor on the
hub), and read telemetry from the Event Hub the hub routes device messages to with its
system-assigned identity (`telemetry`, in a namespace with local authentication disabled; Azure
Event Hubs Data Receiver). Jobs that read events use consumer groups `e2e-0`..`e2e-10` on that
Event Hub, group (build id + slot) mod 11: a group has at most two readers in a run, so two
overlapping runs stay within Event Hubs' five readers per partition; the samples jobs use
`samples-0`..`samples-3`, one each. No SAS: mqttv5 hubs accept
X.509 only. The .NET MQTTv5 pipeline (`ci-dotnet-e2e-mqttv5`) runs its pull requests on this hub and
DPS too, with `-IOTHUB-HOSTNAME`, `-ID-SCOPE`, `-DPS-HOST` and `-DPS-CS` (a DPS service connection
string with `EnrollmentWrite`): its tests create individual enrollments with random IDs and delete
them and their devices, even when a test fails; a canceled job leaves its current ones in the shared
hub and DPS. They read no telemetry. Triggers: pull requests to
`releases/public-preview` and its merge queue entries (the jobs skip when no C or pipeline input changed; the gate job always
reports); daily at 14:30 UTC on `releases/public-preview`; manual.

> **Software updates e2e** runs in its own Azure Pipelines pipeline
> ([`ci-c-e2e-adu.yml`](../../../.azure-pipelines/ci-c-e2e-adu.yml), Linux and Windows) on the same shared mqttv5
> environment. See [Software updates e2e](#software-updates-e2e).

---

## ESP32 in QEMU

[`e2e_esp32_qemu_test.c`](../../tests/e2e/tests/e2e_esp32_qemu_test.c)
(`az_iot_tests_e2e_esp32_qemu`, `-DAZ_IOT_BUILD_E2E_ESP32_QEMU=ON`, POSIX hosts) plays only
the service. The device is the [ESP32 IoT Hub sample](../../samples/unified/esp32/README.md)
firmware in Espressif's QEMU. The test starts it with `E2E_ESP32_QEMU_COMMAND` (through
`/bin/sh -c`, in its own process group) and reads the sample's stable `hub_esp32:` log lines.
It runs the firmware through the child-process helper below.
`E2E_ESP32_DEVICE_ID` is the registration id the firmware was built with. Once the firmware
logs `hub_esp32: ready on`:

1. **telemetry** — `{"deviceId":"<id>",...}` reaches the Event Hub endpoint;
2. **direct method** — `echo` answers `200` with its marked payload;
3. **twin** — the test patches a marked desired property; the firmware logs
   `desired version <v> acknowledged` and a twin GET shows `"desiredVersion":<v>` in reported.

[`eng/esp-idf-qemu-e2e.sh`](../../eng/esp-idf-qemu-e2e.sh) `<target> <cert.pem> <key.pem>`
runs it all in an ESP-IDF environment with QEMU, a host compiler and OpenSSL headers:

1. builds the sample's `qemu` firmware with the device's DPS settings (`SDKCONFIG_EXTRA`
   for [`eng/esp-idf-build.sh`](../../eng/esp-idf-build.sh));
2. writes the identity with [`eng/esp-idf-qemu-identity.sh`](../../eng/esp-idf-qemu-identity.sh):
   - esp32: an `esp_secure_cert` partition holding the certificate and key;
   - esp32c3 and esp32s3: the key goes into the Digital Signature peripheral. The script boots
     QEMU in download mode, and `configure_esp_secure_cert.py --configure_ds` burns the DS key
     into an emulated eFuse image and writes the partition with the encrypted DS parameters. The
     esp32c3 DS takes RSA keys of at most 3072 bits;
3. builds and runs the test, booting the firmware with
   [`eng/esp-idf-qemu.sh`](../../eng/esp-idf-qemu.sh) `--run`.

CI: job `esp32_qemu` in [`ci-c-e2e`](#ci-c-e2e-azure-pipelines). It runs esp32, esp32c3 and
esp32s3 in `espressif/idf:v6.1`, with devices 12, 13 and 14 issued by `e2e-shared-device.ps1`. It
uses the shared environment on every run, nightly included: the per-run enrollments' RSA-4096 keys
exceed the esp32c3 DS's 3072 bits, while the shared group CA issues RSA-2048.

### Child-process helper

[`tests/support/e2e_process.h`](../../tests/support/e2e_process.h) runs a program as a child, on
POSIX and Windows, for suites whose device is another process: it starts an argument list or a
shell command (environment variables set or removed for the child only), captures stdout and stderr through
one pipe, echoes whole lines with a prefix, waits for a text while calling a pump (here the
service facade), and stops the child: SIGTERM to its process group (Windows: `CTRL_BREAK_EVENT`
to its process group), then SIGKILL (Windows: its job object is terminated) after a grace period.
It is built in every build, not only with `AZ_IOT_BUILD_E2E`, and its test,
`az_iot_tests_e2e_process`, runs in `ci-c`'s unit-test ctest on Linux and Windows.

---

## Samples

[`e2e_samples_test.c`](../../tests/e2e/tests/e2e_samples_test.c) runs each connecting sample
against a hub and checks its work from the service side. CMake option
`AZ_IOT_BUILD_E2E_SAMPLES` (needs `AZ_IOT_BUILD_E2E`, `AZ_IOT_BUILD_SAMPLES` and
`AZ_IOT_BUILD_SAMPLES_WITH_PIPELINE_HOOKS`) registers one CTest test per sample and adapter,
`az_iot_samples_e2e_<group>_<name>_<adapter>`, labelled `samples_mqttv3` (mqttv3 hub), or
`samples_csr` for the samples that need a certificate-management environment. Label
`samples_mqttv5` is for a device of an mqttv5 hub: the `mqttv5/` samples, and the unified samples
again as `az_iot_samples_e2e_unified_<name>_on_mqttv5_<adapter>` (see
[mqttv5 hub](#samples-on-an-mqttv5-hub)). Label `samples_su` is for the software updates samples, on the
mqttv5 environment's Device Update ([below](#software-updates-samples)). A sample in scope that is
not built fails the configure.

Each test:

1. gives the sample only the variables it reads (its README): the leg's X.509 device, or a
   registration ID of its own (`<leg registration ID>-<suffix>`), and a work directory. The
   service connection strings are removed from its environment;
2. starts it (each sample waits up to 360 s to connect: the e2e suites' 300 s DPS allowance plus
   60 s for the hub). The one-shot samples run to their own end and are stopped only past the
   test's own limit. The unified samples but `file_upload` run 60 s once connected unless stopped:
   once their action succeeded, the sample printed what it received or reported, and their
   telemetry reached the service, the test asks them to stop (SIGTERM, CTRL_BREAK on Windows), and
   fails if they do not end within 15 s;
3. requires `sample-pipeline: end rc=0` and exit code 0, then the check below.

| Sample | Check |
| --- | --- |
| `unified/telemetry`, `connect_first`, `websockets`, `multithreaded_telemetry` | Telemetry of that device reaches the Event Hub endpoint, enqueued after the test started (the watcher filters on `iothub-connection-device-id`). |
| `unified/proxy` | Same, and the proxy's log shows a `CONNECT` to port 8883 ([proxy.py](https://github.com/abhinavsingh/proxy.py), log in `AZ_IOT_SAMPLES_E2E_PROXY_LOG`). |
| `unified/twin_get_patch` | The sample prints a round with GET and reported patch `AZ_IOT_OK`; after it stopped, a twin GET shows reported `sample` = `hello`, `$lastUpdated` after the start. |
| `unified/direct_method_responder`, `direct_method_slow_responder` | Once the hub session is up, `echo` (`slowEcho`) answers 200 with the payload echoed; retried while the device is not subscribed. |
| `unified/c2d_receiver` | Once the hub session is up, one C2D message is sent; the sample prints it and `Received N message(s).`, N >= 1. |
| `unified/file_upload` | The hub's file-upload notification for that device and `sample-data/test.txt`, within 240 s: watchers of concurrent runs compete for the hub-wide endpoint. A lost watcher is reattached; on a miss, the test lists every notification delivered to it (device, blob, enqueued time, AMQP delivery count, disposition). |
| `authentication/dps_sas_key` | Telemetry `"auth":"sas-key"`; the sample gets `AZ_IOT_DPS_ENROLLMENT_GROUP_KEY`. |
| `authentication/user_provided_sas_token` | rc 0 only; it gets `AZ_IOT_DPS_SYMMETRIC_KEY` derived from the group key. |
| `authentication/hsm_pkcs11` | Telemetry `"custody":"hardware"`; the device key in a SoftHSM2 token, `OPENSSL_CONF` (from `AZ_IOT_SAMPLES_E2E_PKCS11_OPENSSL_CONF`) for this sample only. |
| `authentication/dps_csr_managed` (`samples_csr`) | Prints `[dps_csr] telemetry sent with operational certificate`; telemetry `"source":"dps_csr_managed"`. |
| `authentication/custom_certificate_provider` (`samples_csr`) | Prints `[custom_cert] connected with operational identity`. |
| `authentication/dps_persist_assignment` (`samples_csr`) | Two runs in one work directory: the first registers with DPS and saves the assignment, the second prints `(restored assignment)` once connected to the saved hub. |
| `authentication/hub_renew` (`samples_csr`) | Registers with a CSR, renews over the hub (resubmitting if the hub ends the session first, as it often does right after the CSR registration) and prints `[hub_renew] reconnected with the renewed operational certificate`. |
| `authentication/dps_sas_key_issued_cert` (`samples_csr`) | Telemetry `"auth":"sas-key,x509-issued"`; the sample gets the certificate-management environment's `AZ_IOT_DPS_ENROLLMENT_GROUP_KEY`. |
| `authentication/dps_tpm`, `dps_tpm_tss` | `--enrollment` first; the test creates the TPM individual enrollment, then telemetry `"attestation":"tpm"`. The enrollment and device are always deleted. `dps_tpm_tss` runs against an swtpm the test starts. |

CI: the `samples` and `samples_csr` jobs of [`ci-c-e2e`](#ci-c-e2e-azure-pipelines), with the
service connection principal's Microsoft Entra tokens ([`run-c-samples.ps1`](../../../.azure-pipelines/scripts/run-c-samples.ps1)).

- Jobs: {ubuntu-24.04, windows-latest} x {paho, az_mqtt}, with the image's OpenSSL. A job runs
  its adapter's samples one after the other on its device.
- Slot = os-index * 2 + adapter-index (0..3). Each job reads events on consumer group
  `samples-<slot>`.
- Pull requests use the shared environment: device index = slot, registration ID
  `ci-ado-samples-<build>-<attempt>-<slot>` (`e2e-shared-device.ps1 -EntraAuthentication`).
- Scheduled and manual runs provision `CSDKE2ESamples-Ado-<project>-<build>` (4 X.509
  enrollments, the SAS group, file upload, device messages routed to an Event Hub with consumer
  groups `samples-0`..`samples-3`) and always delete it. Its own hub, since the samples' file-upload
  watchers would compete with the e2e tests'.
- Each job publishes its JUnit and, as an artifact, each sample's `sample-output.log` and the
  proxy log.
- CSR jobs (`samples_csr`): {ubuntu-24.04, windows-latest} x {paho, az_mqtt}, slot 0..3. A job uses
  group identity `IOT_DPS_GROUP_X509_*_<slot>` as its bootstrap device and consumer group
  `samples-<slot>` of the Event Hub its telemetry is routed to, like the other samples jobs (a run
  thus has two readers on `samples-0`..`samples-3`).
- Pull requests use the [shared CSR environment](#ci-c-e2e-azure-pipelines): registration ID
  `ci-ado-csr-samples-<build>-<attempt>-<slot>` (`e2e-shared-device.ps1 -Csr -EntraAuthentication`),
  the shared hub and Event Hub.
- Scheduled and manual runs provision `CSDKE2ESamplesCert-Ado-<project>-<build>` (certificate
  management, hub `disableLocalAuth=true`, an X.509 enrollment group with four devices, the SAS
  group, both linked to the signing CA) and always delete it; once Azure Device Registration links the hub, `az iot hub` refuses to update
  it, so that routing is written through Azure Resource Manager. Two jobs run at a time: with all four registering with a CSR at once, DPS left
  some registrations unanswered past the samples' 60 s.

Not in these jobs: the samples that do not connect, which are CTest tests of `ci-c` already;
`unified/esp32` ([ESP32 in QEMU](#esp32-in-qemu)); the software updates samples (below). Windows: see [Not run on Windows](#not-run-on-windows).

### Samples on an mqttv5 hub

Label `samples_mqttv5`; the test is given `mqttv5` after the work directory.

| Sample | Check |
| --- | --- |
| `mqttv5/telemetry` | Telemetry of that device reaches the Event Hub the hub routes to, enqueued after the test started. |
| `mqttv5/twin_get_patch` | Before the run, the service sets desired `sampleE2e` to a new marker (a device with no twin yet is registered by a first run of the sample); the sample's twin GET prints it, and the service twin shows reported `sample` = `hello`. |
| `mqttv5/direct_method_responder`, `direct_method_slow_responder` | As the unified ones: `echo` (`slowEcho`) answers 200 with the payload echoed. |
| `mqttv5/custom_topic_publisher` | Publishes to `e2e/{deviceId}/sample` (`AZ_IOT_CUSTOM_TOPIC_TEMPLATE`; the hub's template `e2e/{deviceId}/#`) and prints `Published to 'e2e/`: the QoS 1 acknowledgement, which a topic matching no template does not get. Not checked from the service: the hub does not route custom topics yet (as `AZ_IOT_E2E_SKIP_CUSTOM_TOPIC_ROUTING` in the custom topic suite). |
| `unified/*` but `c2d_receiver` and `file_upload` | The checks of the table above. The twin's reported properties have no `$metadata` there: reported `$version` must be at least the one the hub acknowledged to the sample (`patch_reported: ... version=<n>`). The proxy log is that of the suite's CONNECT proxy (tinyproxy, or `eng/e2e-connect-proxy.py` on Windows). |
| `unified/c2d_receiver`, `file_upload` | The feature does not exist on an mqttv5 hub: the sample prints `Cloud-to-device messages are not available on this hub generation.` (`File upload is not available on this hub generation.`), `sample-pipeline: end rc=1`, and exits 1. |

No SAS or certificate-management samples: mqttv5 hubs accept X.509 only, and the shared mqttv5
environment has no CSR enrollment.

CI: job `samples` of [`ci-c-e2e-mqttv5`](#mqttv5-e2e-azure-pipelines), suite `samples` of
[`run-c-e2e-mqttv5.ps1`](../../../.azure-pipelines/scripts/run-c-e2e-mqttv5.ps1): {ubuntu-24.04,
windows-latest} x {paho, az_mqtt}, each with its own device (registration ID
`ci-ado-mqttv5-sa-<build>-<attempt>-<job>`) and consumer group `samples-<os-index * 2 +
adapter-index>` (`samples-0`..`samples-3`), running its samples one after the other through the
suite's CONNECT proxy. Each job publishes its JUnit and each sample's `sample-output.log`.

```pwsh
# from c/, with the variables run-c-e2e-mqttv5.ps1 sets
ctest --test-dir build/linux-gcc-debug -L samples_mqttv5 -R '_paho$' --no-tests=error --output-on-failure
```

Run locally, with the variables above (as `run-c-samples.ps1` sets them) and
proxy.py listening:

```pwsh
# from c/
cmake --preset linux-gcc-debug -DAZ_IOT_WITH_PAHO=ON -DAZ_IOT_WITH_AZ_MQTT=ON -DAZ_IOT_BUILD_E2E=ON `
  -DAZ_IOT_BUILD_SAMPLES_WITH_PIPELINE_HOOKS=ON -DAZ_IOT_BUILD_E2E_SAMPLES=ON
cmake --build --preset linux-gcc-debug --target az_iot_tests_e2e_samples
ctest --test-dir build/linux-gcc-debug -L samples_mqttv3 -R '_paho$' --no-tests=error --output-on-failure
```

### Software updates samples

Label `samples_su`: the six samples of
[`samples/software_update/pc`](../../samples/software_update/pc), on the shared mqttv5 environment
and its Device Update instance ([Software updates e2e](#software-updates-e2e)). Each runs on a new
device (its certificate and key in `AZ_IOT_SAMPLES_E2E_DEVICE_DIRECTORY`): `simulated_onboarding`
on its own (`<leg registration ID>-su-onb`), the five regular-route samples one at a time on one
they share (`-su-reg`; CTest `RESOURCE_LOCK su_regular_device`), so they share its ADR group too
(each group created counts toward the namespace's hourly limit). Each has its own offer, the `SAMPLE_<NAME>` scenario of
`SuE2E.psm1` (zero-filled files, as the samples synthesize them), given through the variables the
sample reads: `AZ_IOT_SU_MANUFACTURER` and `AZ_IOT_SU_MODEL` (the offer's compatibility) and
`AZ_IOT_SU_POLL_INTERVAL_S` 30. There is no hub service: the service side is
[`su-e2e-offer.ps1`](../../tests/e2e/scripts/su-e2e-offer.ps1), run by the test
(`e2e_su_offer_script.h`). Built with the pipeline hooks, each sample stops once its update's final
report is settled (`sample-pipeline: stop update workflow completed`), and the onboarding sample
also when it is offered nothing. Each test then requires its success output, and that the service
recorded `Succeeded` for the device (`-Action Check`).

| Sample | Offer and run |
| --- | --- |
| `simulated_onboarding` | The standing onboarding offer; asks once, before registering. Prints `Update applied. Installed: sdke2es/...`. |
| `simulated_regular`, `library_mode` | Regular route: once the sample's hub session is up (it registered), `-Action StageRegular` offers the update to its device; the sample's checks find it. Prints `Update applied. Installed: sdke2es/...`. |
| `http_download` | Same, downloading the imported files for real (libcurl). Prints `Installed: sdke2es/...`. |
| `multi_step` | Same, a three-step update. Prints `: SUCCEEDED, resultCode` for the final report. |
| `reboot_resume` | Same; install step 1 asks for a reboot and the sample exits with the workflow saved (`Rebooting: ...`), then a second run reads it back (`[load] ...`), finishes it and prints `Workflow completed: outcome 1; final report accepted`. |

The regular-route offer's job is deleted after the test whatever its outcome (`-Action
RemoveRegular`); the shared device's group is kept for the next sample.
CI: job `samples_su` of [`ci-c-e2e-adu`](#software-updates-e2e), {ubuntu-24.04, windows-latest}
x {paho, az_mqtt}, the image's OpenSSL, after the `offers` job. It issues the leg's two devices
(`run-c-e2e-adu.ps1 -Step IssueSampleDevices`, registration IDs
`ci-ado-sus-<build>-<attempt>-<os><adapter>-su-onb` and `-su-reg`), then runs the tests in an
Azure CLI task (`-Step RunSamples`, `ctest -j 3`; the lock leaves two at a time: each holds an ADR
job run while it runs), deletes the shared device's group whatever the outcome (`-Step
RemoveSampleGroup`, `Remove-SuE2EDeviceGroup`), and publishes the JUnit and each sample's
`sample-output.log`.

---

## Software updates e2e

Two suites, built with `-DAZ_IOT_BUILD_E2E_SU=ON` and selected by
`ctest -R e2e_su`. Both run the shipping SDK over each MQTT adapter (Paho, az_mqtt) and X.509 against
the real service. On POSIX the offer suite also needs the `microsoft/delta:1` download handler
(`-DAZ_IOT_WITH_SU_DELTA=ON`, POSIX only) and the real delta processor:
`-DAZ_IOT_SU_DELTA_TEST_LIBRARY=<path of libadudiffapi.so>`, installed by
`eng/install-su-delta-processor.sh`. Without the library its scenario fails; elsewhere (Windows) the
scenario is not built.

| Suite | What it drives |
| --- | --- |
| `az_iot_tests_e2e_su` (`e2e_su_test.c`) | The DPS channel with no update offered: onboarding check, hold release and registration, ETag storage, unknown-workflow report. |
| `az_iot_tests_e2e_su_offer` (`e2e_su_offer_test.c`) | Offered updates through `az_iot_su_client`: OpenSSL crypto, Microsoft plus test root keys, real download (libcurl) and hash; install/apply recorded, failures injected. A spy around the channel records each report and the service's verdict. |

Offered-update scenarios:

| Scenario | Offer |
| --- | --- |
| real update downloaded, verified, installed, reported SUCCEEDED | `AZ_IOT_E2E_SU_OFFER_MODEL` |
| identical terminal report accepted; conflicting one gets 409000 `REPORT_CONFLICT` | same |
| incompatible device offered nothing | none |
| install failure rolled back, reported FAILED | `AZ_IOT_E2E_SU_OFFER_MODEL_INSTALL_FAILURE` |
| already installed, reported SKIPPED | `AZ_IOT_E2E_SU_OFFER_MODEL_ALREADY_INSTALLED` |
| manifest verified against the wrong keys, reported FAILED | `AZ_IOT_E2E_SU_OFFER_MODEL_UNTRUSTED` |
| library mode: verified offer handed to the application, which downloads, hashes and reports progress then SUCCEEDED | `AZ_IOT_E2E_SU_OFFER_MODEL_LIBRARY_MODE` |
| delta update: the device holds the source, downloads only the related file and builds the file from it; SUCCEEDED with no delta code | `AZ_IOT_E2E_SU_OFFER_MODEL_DELTA` |
| delta update, device without the source: the handler declines, the file is downloaded in full; SUCCEEDED with the delta `NO_SOURCE` code | `AZ_IOT_E2E_SU_OFFER_MODEL_DELTA_NO_SOURCE` |
| delta update with the reference `microsoft/delta:1` handler and the real delta processor (POSIX only): built from the cached source, SUCCEEDED with no delta code; the file replaces the source in the cache | `AZ_IOT_E2E_SU_OFFER_MODEL_MICROSOFT_DELTA` |
| detached manifest: full manifest metadata over 4,096 bytes, so the service sends a mini manifest (`detachedManifestFileId`, with a URL in `fileUrls`); expected `Succeeded`: `download_fn` gets the detached manifest file and then the full manifest's files, each by its `fileUrls` URL; install and apply run; the report has the full manifest's steps | `AZ_IOT_E2E_SU_OFFER_MODEL_DETACHED` |
| same, in library mode: expected `Succeeded`; the mini manifest is handed over, the test downloads the detached manifest file by its `fileUrls` URL and parses it with `az_iot_su_parse_detached_manifest()`, then downloads and hashes the full manifest's files and reports SUCCEEDED with one result per full manifest step | `AZ_IOT_E2E_SU_OFFER_MODEL_DETACHED_LIBRARY_MODE` |
| detached manifest whose full manifest is a delta update (managed client, test handler, device holds the source): expected `Succeeded`; `download_fn` gets the detached manifest file and then only the related file, each by its `fileUrls` URL; the file is built from it; SUCCEEDED with no delta code | `AZ_IOT_E2E_SU_OFFER_MODEL_DETACHED_DELTA` |
| regular route (last: it registers the device): once registered, the device asks with `az_iot_su_client_request_update()` until offered, installs, reports SUCCEEDED; the job's result for the device is `Succeeded` | `AZ_IOT_E2E_SU_OFFER_MODEL_REGULAR` |

The detached offers pad their step's `handlerProperties` (kept by the service, unlike unknown import
fields) to a full manifest of about 7 KB. Each scenario's `Expected` in `SuE2E.psm1` is the job result
`Test-SuE2EOffers` checks. `Expected` is not part of the fixture tag: changing it restages nothing.

The `DELTA`, `DELTA_NO_SOURCE` and `DETACHED_DELTA` offers are alike but for the model (a device sees
each offer once) and the `DETACHED_DELTA` padding. Their file names
the download handler `sdke2e/xor-delta:1`, which the suite registers, and has one related file: the
file XOR a 4096-byte source that `SuE2E.psm1` (`Get-SuE2EDeltaSource`) and the suite
(`delta_source_byte()`) both generate, with the base64 SHA-256 of that source as its
`microsoft.sourceFileHash` property. The handler chooses the related file only when the device holds
the source and that property matches. The suite asserts what ran (choice, related or full download,
build, `workflow_ended_fn`) and each report's step extended code.

The `MICROSOFT_DELTA` offer is the unit tests' vectors, `tests/unit/data/su_delta`: its file is
`target.swu`, with the related file `delta.bin` for the download handler `microsoft/delta:1` and
`microsoft.sourceFileHash` the base64 SHA-256 of `source.swu`. The suite registers the reference
handler (`az_iot_su_delta.h`) with a per-run source cache holding `source.swu`, and asserts that only
the related file is downloaded, that the built file matches `target.swu`, and that afterwards the cache
holds `target.swu` in place of `source.swu`.

The device identity is fixed by its certificate, so offers are told apart by compatibility:
each is an update compatible only with `AZ_IOT_E2E_SU_OFFER_MANUFACTURER` and its model. An
onboarding-route offer has its own Azure Device Registry `OnboardingUpdate` job. A regular-route
offer (`Route = 'Regular'` in `SuE2E.psm1`) is the update only: a `SoftwareUpdate` job targets a
group, and a group's membership is computed when it is created, so the device must have registered
first. Once it has, the suite runs
[`scripts/su-e2e-offer.ps1`](../../tests/e2e/scripts/su-e2e-offer.ps1) through
`e2e_su_offer_script.h` (`pwsh` on `PATH`, the Azure CLI logged in): `-Action StageRegular`
(`New-SuE2ERegularOffer`) creates a `RegistryDevice` group whose filter selects that device by name or
external device ID (deleted and created again until the device is a member; reused when it already
lists that device only), then the scenario's `SoftwareUpdate` job on it and one run, and waits until
the run is `Active`. A group takes one `SoftwareUpdate` job, so any other regular-route job on it is
deleted first, waiting until it is gone (at most 5 minutes). Each group created counts toward the
namespace's hourly group membership refreshes: a create refused for that
(`GroupRefreshRateLimited`) is tried again every minute for up to 10 minutes, and an accepted create
then has at least 5 minutes to resolve its members; staging may take up to 20 minutes. ADR fails a run whose update no member of
the group is recorded as compatible with (`UpdateNotCompatibleWithGroup`), and it records a device's
compatibility from that device's update checks: so the device first asks once on the regular route
(answered with no update), and a run failed that way is replaced every 20 s for up to 10 minutes
while ADR catches up. `-Action Check` (`Test-SuE2EOffer`) waits
for the device's result on that job, matched by its ADR resource ID; `-Action RemoveRegular`
(`Remove-SuE2ERegularOffer`), after the scenario whatever its outcome, deletes the job, then the
group, but keeps a sample's group for the next sample on its device. A group per device, and a job
per device and scenario, means a regular-route offer reaches no other device or run. Checks
may be refused or answered empty for a few minutes after the run turns `Active`, so the device asks
every 15 s until offered. A job offers nothing until it has a run, so
each gets one run that starts at once. ADR refuses a run of a job just created or modified
(`JobRunCreationTemporarilyBlocked`, with the time to retry at): measured 60 to 80 minutes for a job
created right after its update was imported, 15 to 30 seconds for a regular-route job on an update
imported earlier. So `New-SuE2EOffers` creates every missing job first, then the runs, waiting until that time
(`New-SuE2EJobRunWhenUnblocked`, at most 120 minutes in all): staging a new set takes about 90
minutes, once. Staging waits until every run is `Active`, then 5 more
minutes (devices got `401000` for about 3 minutes after a run turned `Active`). An onboarding offer
reaches a device once: a device that reported it is not offered it again, so every execution of the
offer suite (one per MQTT adapter) needs its own new device.
[`scripts/SuE2E.psm1`](../../tests/e2e/scripts/SuE2E.psm1) stages them (`New-SuE2EOffers`),
checks each job's per-device result (`Test-SuE2EOffers`) and deletes them
(`Remove-SuE2EOffers`). Since each offer reaches each new device, one staged set can serve many
runs: `New-SuE2EOffers -Reuse` keeps the updates, jobs and `Active` runs that already exist under
its `-RunId`, and only waits for runs it creates (or for what is left of the 5 minutes of a kept run
started less than 5 minutes ago). A reused job may hold several runs, so `Test-SuE2EOffers` looks for
the device in every `Active` run, then in the newest. `Export-SuE2EOfferVariables` sets the offer
variables for a `-RunId` without contacting Azure. `Get-SuE2EFixtureTag` hashes the code that defines the offers;
appended to a reused `-RunId`, a change to that code stages a new set. The set also holds the
`SAMPLE_*` offers of the [software updates samples](#samples), one per sample, under their own
provider (`sdke2es`; the suites' is `sdke2e`): zero-filled files, as the samples synthesize them;
`SAMPLE_SIMULATED_ONBOARDING` on the onboarding route, the others on the regular route, and
`SAMPLE_MULTI_STEP` with three steps, its files 4096, 4097 and 4098 bytes (Device Update refuses an
update whose files share a hash). Device Update allows 25 update names per provider, so before
importing, `New-SuE2EOffers` deletes other runs' sets (jobs, updates, blobs, in every provider),
least recently used first, until the new set fits in each provider. Each staging run overwrites the blob
`sdke2e/used/<tag>` (`Remove-SuE2EOffers` deletes it); a set without one counts as used when imported. A set used in the last 8 h
(longer than a workflow run) is never deleted; if the new set still does not fit, staging fails. With `-Reuse`, a failed import
is treated as done if the update now exists (another run imported it), else retried up to 3 times.
Each REST request is retried on a transient failure (no response; HTTP 408, 429, 500, 502, 503 or
504; another 5xx with a transient error code such as `BadGatewayConnection`), up to 5 attempts,
after `Retry-After` or 2, 4, 8, 16 s (at most 60 s), with a warning per retry; a `401` with
`invalid_token` is retried once with a new token, and other `4xx` are not retried.

CI (Azure Pipelines [`ci-c-e2e-adu.yml`](../../../.azure-pipelines/ci-c-e2e-adu.yml), each step in
[`run-c-e2e-adu.ps1`](../../../.azure-pipelines/scripts/run-c-e2e-adu.ps1)) runs on the shared mqttv5
environment, whose ADR namespace is linked to a Device Update instance, on pull requests to
`releases/public-preview` and its merge queue entries touching `c/` or `.azure-pipelines/`; nightly; manual. Its gate job always
reports. The namespace repair (`e2e-mqttv5-adr-namespace.yml`, above) also restores the Software
Update link. The `offers` job ensures the standing offers (`New-SuE2EOffers -RunId
"s$(Get-SuE2EFixtureTag)" -Reuse`; seconds once staged) and passes their state on. The `e2e_su`
job, on Linux and on Windows (libcurl from vcpkg), installs the delta processor on Linux
([`install-su-delta-processor.sh`](../../eng/install-su-delta-processor.sh)), issues a new device
per suite execution (4: each suite on each adapter) from the enrollment group's CA
(`e2e-shared-device.ps1 -DeviceOnly`), sets the offer variables (`Export-SuE2EOfferVariables`),
runs the suites, then checks the offer devices' job results. The reference `microsoft/delta:1`
handler is POSIX only: on Windows the offer suite skips the `MICROSOFT_DELTA` scenario, and the
check skips its result (`Test-SuE2EOffers -Skip`). The tests run in an Azure CLI task, for the offer
suite's regular-route steps, with `AZ_IOT_E2E_SU_OFFERS_STATE` the staged offers' state.
`Test-SuE2EOffers` checks the onboarding-route offers only. The long Azure CLI tasks renew their
sign-in (`keepAzSessionActive`). Staging also deletes regular-route jobs, then groups (`su-e2e-r-*`),
each created over 8 h ago, which a test killed before its cleanup leaves behind; a failure there is
a warning, not a staging failure (`Remove-SuE2EStaleRegularOffers`): each job holds an `Active`
run, and a namespace allows 50 of those and 100 groups.
Nothing else is deleted per run but the regular-route groups and jobs; offer sets staged by older fixture code are left in place. Inputs: the
Key Vault secrets `E2E-MQTTV5-SHARED-SUBSCRIPTION-ID`, `-RESOURCE-GROUP`, `-LOCATION`,
`-ADR-NAMESPACE`, `-SU-ENDPOINT`, `-SU-STORAGE-ACCOUNT`, `-SU-STORAGE-CONTAINER`, `-GROUP-CA`,
`-ID-SCOPE` and `-DPS-HOST`; no IoT Hub or Event Hubs key. The service connection's principal
calls Azure with Microsoft Entra tokens: it needs **Key Vault Secrets User** on the vault, **Device
Update Administrator** on the Device Update account, **Storage Blob Data Contributor** on the update
storage account and **Contributor** on the environment's resource group (ADR groups and jobs).

Every variable is required; a missing one fails the suite or the scenario that needs it.

| Env var | Meaning |
| --- | --- |
| `AZ_IOT_E2E_SU_DPS_HOST` | DPS global endpoint |
| `AZ_IOT_E2E_SU_ID_SCOPE` | DPS id scope |
| `AZ_IOT_E2E_SU_REG_ID` | registration id the certificate carries |
| `AZ_IOT_E2E_SU_CERT` / `_KEY` | device certificate and key PEM paths |
| `AZ_IOT_E2E_SU_TRUSTED_CA` | CA bundle PEM path |
| `AZ_IOT_E2E_SU_OFFER_*` | offers, as above (set by `New-SuE2EOffers` or `Export-SuE2EOfferVariables`) |
| `AZ_IOT_E2E_SU_OFFERS_STATE` | the offers' state (`New-SuE2EOffers -StatePath`), for the regular-route scenario's `su-e2e-offer.ps1` |
| `AZ_IOT_E2E_SU_SUBSCRIPTION_ID` ... `_STORAGE_CONTAINER` | service configuration of `SuE2E.psm1`, for the same |

`https_proxy`, when set, is used for the MQTT connection; libcurl reads it as well.

Test root keys are pinned in `e2e_su_test_roots.c`. Not yet covered by the suites: multi-step
updates and reboot/resume.

---

## Not run on Windows

Every other e2e suite runs on Linux and on Windows (MSVC; Paho over OpenSSL 4.1.0, az_mqtt over
Schannel), on every pull request and main run of its workflow.

| Suite | Why |
| --- | --- |
| `az_iot_tests_e2e_custody`, `az_iot_tests_e2e_mqttv5_custody` | The device key is in a PKCS#11 token (SoftHSM2) reached through the OpenSSL pkcs11 provider. The provider has no MSVC build (it needs a POSIX `dl` library) and the runner's OpenSSL is an MSVC build. az_mqtt on Windows uses Schannel, which takes no key references. |
| `az_iot_tests_e2e_amqp_transport_sigpipe` | Tests SIGPIPE, which Windows does not have. |
| Samples `authentication/hsm_pkcs11`, `authentication/dps_tpm_tss` | As the custody suite: no pkcs11 provider for MSVC. tpm2-tss and swtpm are not built for Windows. |

---

## Conventions & gotchas

- **Always a real gate, never a skip.** The suite connects the device and
  creates the service facade in cmocka's group setup; if any prerequisite (env
  var, cloud resource, device connect) is missing, group setup returns non-zero
  and the whole suite **fails** with an actionable message. These tests run only
  against real Azure resources (the ci-c-e2e pipeline, or a deliberate local run
  with the e2e-fx config dot-sourced), so there is no "skipped but green" path to
  hide a broken setup.
- **CA bundle without downloads.** [`eng/e2e-trusted-ca.ps1`](../../eng/e2e-trusted-ca.ps1)
  writes it: the OpenSSL system bundle on Linux, the `Root` stores on Windows. Avoid
  fetching roots over the network.
- **TLS state per connection.** The vendored reference transport keeps each
  connection's TLS state (Schannel on Windows, OpenSSL on Linux) in its own
  storage, so service connections can be open at the same time.
- **Resource quotas are hard limits.** Provisioning per matrix leg keeps tests
  isolated but multiplies resource usage; keep the matrix lean and always delete
  the RG.
- **Seconds-scale defensive timeouts.** Every client that can open an mqttv5
  session (`e2e_device.c`, both custody suites) calls
  `e2e_use_short_defensive_timeouts()` (`tests/e2e_defensive_timeout.h`): the
  birth-ack schedule becomes 5/6/8/10 s + 0-5 s jitter instead of minutes, so a
  missed birth-ack recovers inside the connect windows. It uses the internal
  `az_iot_connection_client__set_defensive_timeout_schedule()`; clients that
  do not call it keep the spec's schedule.
- **HTTPS calls without a response are retried when safe.** A connection can
  stall with no response at all. The service facade sends a request again on a
  new connection (3 attempts, 2 s apart) when none of it was sent, or when it is
  idempotent (the DPS and device DELETEs, and the twin GET and desired PATCH;
  20 s per attempt instead of 60 s). This holds for the blocking calls and for
  those driven with `az_iot_e2e_service_request_poll()`, which pause without
  blocking. Each failed attempt is logged with its phase, bytes sent and
  received, and the transport's error.
- **DPS provisioning has its own time budget.** DPS assignment intermittently
  takes from tens of seconds to over 180 s. Connect waits charge time to DPS
  while the client's DPS scope is active, with a budget of 300 s
  (`tests/e2e_connect_clock.h`; `e2e_device_connect_options.dps_timeout_s`
  overrides it), and to the hub otherwise, with the suite's connect timeout.
  Each connect logs both times.

---

## Adding a new scenario

1. **Device side:** in [`e2e_scenarios_test.c`](../../tests/e2e/tests/e2e_scenarios_test.c)
   add a `test_*` function and register it with
   `cmocka_unit_test_teardown(test_*, detach_feature_client)`. Reuse the
   already-connected device from the shared fixture; interleave
   `az_iot_connection_client_do_work` with the service pump until the assertion
   holds or a bounded deadline expires. Attach the test's one feature client in
   the fixture's `client` union and set `attached` to its kind: a failed
   assertion leaves the test early, and the teardown must deinitialize it, or
   the shared connection keeps pointers into the failed test's stack. A
   callback context the SDK may call after that `deinit` (a telemetry send's)
   belongs in the fixture too.
2. **Service side:** if the scenario needs a new cloud operation, add it to the
   [`az_iot_e2e_service`](../../tests/e2e/service/az_iot_e2e_service.h) facade
   (keep all `az_amqp` / HTTP usage inside the `service/*.c` files so tests stay
   transport-agnostic).
3. **Distinct devices for parallelism:** the config generator currently emits a
   single DPS x509 individual enrollment. To run scenarios against different
   devices, provision more via
   `New-AzIotTestEnvironment -DpsX509IndividualEnrollments <N>` and thread the
   extra registration ids/material through.
