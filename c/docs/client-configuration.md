<!-- Copyright (c) Microsoft. All rights reserved.
     Licensed under the MIT license. See LICENSE file in the project root for full license information. -->

# Client configuration

What can be configured in the C SDK, and where: CMake options and header limits at compile time,
option structs, setters, logging and environment variables at run time.

## Compile time

### CMake options

Set with `-D<OPTION>=<value>` on the configure command, or with `set()` in a parent project before
it adds `c/`.

| Option | Default | Effect |
| --- | --- | --- |
| `AZ_IOT_WITH_PAHO` | `ON` | Build the Eclipse Paho C MQTT adapter. The samples need it. |
| `AZ_IOT_PAHO_KEY_CUSTODY` | `ON` | Let the Paho adapter use private keys held in hardware (key reference URI). Needs OpenSSL 3.0+; off without it. |
| `AZ_IOT_WITH_CERT_PROVIDER_MANAGED` | `ON` | Build the OpenSSL managed certificate provider (CSR and key handling). Built only when OpenSSL 3.0+ is found. |
| `AZ_IOT_WITH_CRYPTO_OPENSSL` | `ON` | Build the OpenSSL crypto backend, `az_iot_crypto_openssl()`. Built only when OpenSSL 3.0+ is found. |
| `AZ_IOT_WITH_CRYPTO_MBEDTLS` | `ON` | Build the mbedTLS crypto backend, `az_iot_crypto_mbedtls()`. Built only when mbedTLS 3.6 LTS or 4.1+ is found. |
| `AZ_IOT_WITH_AZ_MQTT` | `OFF` | Build the az_mqtt MQTT adapter (`az_iot_adapter_az_mqtt.h`) and the bundled `deps/az_mqtt` client. |
| `AZ_IOT_AZ_MQTT_TLS` | `openssl` | TLS backend of the az_mqtt adapter: `openssl` (3.0+, with key references) or `mbedtls`. Windows uses Schannel. |
| `AZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX`, `AZ_IOT_AZ_MQTT_CONFIG_FILE` | empty | The az_mqtt adapter's one compile-time limit, MQTT 5 user properties on CONNECT, or a header that defines it. Empty: 16. Each is also a compile-time macro, so builds without CMake can set them. Buffer sizes are run-time values. See [az_mqtt adapter limits](#az_mqtt-adapter-limits). |
| `AZ_IOT_WITH_SU_DELTA` | `OFF` (`ON` in the Linux presets) | Build the reference `microsoft/delta:1` software updates download handler (`az_iot_su_delta.h`), POSIX only. See [delta updates](eng/software-updates.md#82-delta-updates-the-reference-microsoftdelta1-handler). |
| `AZ_IOT_SU_DELTA_TEST_LIBRARY` | empty | Path of `libadudiffapi.so`: also builds the handler's interop test with it. Configuring fails when the file is missing. |
| `AZ_IOT_BUILD_SAMPLES` | `ON` | Build the samples. |
| `AZ_IOT_BUILD_SAMPLES_WITH_PIPELINE_HOOKS` | `OFF` | Compile the samples' CI pipeline hooks in. See [Pipeline hooks](../samples/README.md#pipeline-hooks). |
| `AZ_IOT_BUILD_TESTS` | `OFF` | Build the unit tests (the presets turn it on). |
| `AZ_IOT_INSTALL` | `ON` when `c/` is the top-level project | Generate install rules and the `azure-iot-sdk` CMake package. |
| `BUILD_SHARED_LIBS` | `OFF` | Build `core`, `mqttv3` and `mqttv5` as shared libraries. Adapters are always static. See [Struct versioning](struct_versioning.md). |
| `AZ_IOT_WARNINGS_AS_ERRORS` | `ON` | Treat compiler warnings as errors. |
| `AZ_IOT_ENABLE_HARDENING` | `ON` | Hardened compiler and linker flags: stack protector, FORTIFY, PIE and RELRO on GCC and Clang; `/guard:cf`, `/CETCOMPAT` and `/sdl` on MSVC. |
| `PAHO_C_TAG`, `PAHO_C_REPO` | `v1.3.16`, GitHub | Version and source of Eclipse Paho C, fetched at configure time. |
| `AZ_IOT_USE_INSTALLED_AZURE_SDK_FOR_C` | `OFF` | Use an installed azure-sdk-for-c 1.6.0+ instead of the vendored copy in `deps/azure-sdk-for-c`. See [Installed dependencies](#installed-dependencies). |
| `AZ_IOT_USE_INSTALLED_PAHO` | `OFF` | Use an installed Eclipse Paho C 1.3.14+ (`eclipse-paho-mqtt-c` CMake package) instead of fetching it. See [Installed dependencies](#installed-dependencies). |
| `AZ_IOT_SU_MAX_STEP_COUNT`, `AZ_IOT_SU_MAX_FILE_COUNT`, `AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP` | 10, 10, empty (the file count) | Software updates manifest limits; the defaults accept every manifest Device Update accepts. See [Software updates manifest limits](#software-updates-manifest-limits). |

Options for the test suites, coverage and static analysis are described in [docs/eng](eng/).

### Installed dependencies

azure-sdk-for-c (vendored in `deps/azure-sdk-for-c`) and Eclipse Paho C (fetched) are built from
source by default. Versions and known
issues: [Dependencies](dependencies.md). To use installed
copies instead (e.g. from vcpkg or a package feed), turn on `AZ_IOT_USE_INSTALLED_AZURE_SDK_FOR_C`
and/or `AZ_IOT_USE_INSTALLED_PAHO` and put their prefixes on `CMAKE_PREFIX_PATH`:

- azure-sdk-for-c ships no CMake package. [Findazure-sdk-for-c.cmake](../cmake/Findazure-sdk-for-c.cmake)
  looks for `azure/core/az_version.h` under `include` or `include/azure-sdk-for-c`, and for the
  `az_core`, `az_iot_common`, `az_iot_hub`, `az_iot_provisioning` and platform (`az_posix`,
  `az_win32` or `az_noplatform`) libraries under `lib`. Debug builds link libraries of the same
  names from `debug/lib` (vcpkg layout) when present. Consumers of the installed SDK need exactly the
  azure-sdk-for-c version it was built with.
  [eng/install-deps.sh](../eng/install-deps.sh) (POSIX) builds such a prefix from the vendored copy,
  and Paho's from the pinned commit.
- Paho is found with `find_package(eclipse-paho-mqtt-c CONFIG)`; its static, SSL-capable target
  is preferred. With vcpkg, add the `installed-paho` feature:
  `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake -DVCPKG_MANIFEST_FEATURES=installed-paho -DAZ_IOT_USE_INSTALLED_PAHO=ON`.
  On Windows, use a static triplet (e.g. `x64-windows-static`) to match the SDK's static C runtime;
  with Ninja, also set `-DVCPKG_APPLOCAL_DEPS=OFF` (no DLLs to copy; parallel copy steps can collide).

`c/vcpkg.json` pins its port versions with `builtin-baseline`. An installed dependency is not
copied into the `azure-iot-sdk` package: its config file finds it again, so consumers need the
dependency's prefix on `CMAKE_PREFIX_PATH` too. With MSVC, installed libraries must use the
static C runtime (`/MT`, `/MTd` for Debug), as the SDK does.

### az_mqtt adapter limits

Buffer sizes and requests in flight are run-time values, `az_iot_mqtt_limits` (see
[Clients in application memory](#clients-in-application-memory)). The removed
`AZ_IOT_AZ_MQTT_SEND_BUFFER_SIZE`, `AZ_IOT_AZ_MQTT_RECEIVE_BUFFER_SIZE`,
`AZ_IOT_AZ_MQTT_INFLIGHT_MAX` and `AZ_IOT_AZ_MQTT_MESSAGE_STORAGE_SIZE` fail the build when
defined, and so does setting one of the first three as a CMake option. The removed footprint
(`AZ_IOT_AZ_MQTT_FOOTPRINT`, macro or CMake option) fails the build too: set
`AZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX` instead (`DEFAULT` was 16, `CONSTRAINED` 4).

The one compile-time limit is in [az_iot_az_mqtt_config.h](../adapters/az_mqtt/az_iot_az_mqtt_config.h):

| Macro | Default | Effect |
| --- | --- | --- |
| `AZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX` | 16 | MQTT 5 user properties on CONNECT; more is refused. PUBLISH user properties are not limited (sent and received in place). |

Override it with a compiler `-D`, in the file named by `AZ_IOT_AZ_MQTT_CONFIG_FILE`, or with CMake
(which passes each option only when set). The value applies where the adapter sources are compiled;
defining it only for the application has no effect. Without CMake, compile the adapter with it:

```sh
cc -DAZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX=6 ...
cc -DAZ_IOT_AZ_MQTT_CONFIG_FILE='"my_az_mqtt_config.h"' ...   # a header on the include path
```

With CMake: `-DAZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX=<n>` or `-DAZ_IOT_AZ_MQTT_CONFIG_FILE=<header>`
(an absolute path, or a name on the include path). The ESP32 component sets it from Kconfig
(`CONFIG_AZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX`, default 4).

#### Clients in application memory

`az_iot_az_mqtt_get_adapter()` builds clients in a workspace the application provides (static,
stack or heap), with no allocation by the adapter, sized by `az_iot_mqtt_limits`:

| Field | Meaning |
| --- | --- |
| `send_buffer_size` | Largest outgoing packet. A larger connect or publish fails. |
| `receive_buffer_size` | Largest incoming packet; MQTT 5: the Maximum Packet Size advertised (az_mqtt; Paho advertises none), and the server drops larger messages. The mqttv5 hub requires 160 KiB or more, which holds a full direct method request and a twin GET response with both sections; with less, larger ones never arrive and time out. MQTT 3.1.1: a larger packet ends the session. |
| `max_in_flight_messages` | QoS 1 exchanges at once (the SDK uses no QoS 2), 1-32767; MQTT 5: the Receive Maximum advertised. |
| `message_store_size` | Copies of unacknowledged QoS 1 PUBLISH the adapter keeps while a session outlives the connection (at least one packet of `send_buffer_size` plus 18 bytes); never resent (see [Message store](#message-store)). 0: clean sessions only. The connection client's `init()` returns `AZ_IOT_ERR_INVALID_ARG` unless `session_continuity` is `AZ_IOT_SESSION_CONTINUITY_CLEAN` or `dps.provision_only` is set; used without the connection client, a connect with `clean_start` false (MQTT 5: and `session_expiry_seconds` > 0) returns `AZ_IOT_ERR_NOT_SUPPORTED`. |
| `connect_strings_size` | Copies a connect makes of its strings (host, credentials, TLS paths or PEM, proxy, will, user properties), one NUL each. |

IoT Hub limits: device-to-cloud messages 256 KB, direct method payloads 128 KB, cloud-to-device
messages 64 KB, twin documents 32 KB. Size the buffers for the messages the device sends and
receives.

- `az_iot_az_mqtt_get_workspace_size(&limits)`: the exact size, for the largest of the MQTT 3.1.1
  and MQTT 5 clients, with this build's TLS backend.
- `AZ_IOT_AZ_MQTT_WORKSPACE_SIZE(send, receive, in_flight, store, connect_strings, max_tls_state)`:
  a constant-expression bound for static arrays. `max_tls_state` must be at least the TLS backend's
  state (measured: OpenSSL 560 B, mbedTLS 4.2-4.6 KB, Schannel about 197 KB).
- `init()` returns `AZ_IOT_ERR_NOT_ENOUGH_SPACE` if the workspace is too small and logs the size
  needed. A connect whose string copies do not fit `connect_strings_size` returns the same.
- The client's `destroy()` wipes the whole workspace (credentials included) and frees nothing.
- `AZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX` stays a compile-time value.

The Paho adapter has the same descriptor (`az_iot_paho_get_adapter()`; bound
`AZ_IOT_PAHO_WORKSPACE_SIZE`). Its workspace holds only the adapter's state: Paho allocates its
own internals and sizes its own buffers, so the limits are only checked (the ranges az_mqtt accepts).
The adapter allocates its queued events, including the completion event of each publish, which
`publish()` allocates before sending.

### Limits in the public headers

Buffer sizes, pool sizes and default timeouts are `#define`s that you can override at compile
time, for example `-DAZ_IOT_DEFAULT_KEEP_ALIVE_SECONDS=120`. Connection client and feature client
entry counts are run-time limits instead (below). The sizes are fixed when compiled: they size
arrays inside caller-allocated structs, or buffers inside the SDK. Constants listed as fixed
cannot be overridden: defining one before including the headers is a compile error.

**Set every override for the whole build, with the same value for the SDK and the application.**

- Most of these size members of public structs. The application and the SDK each compile those
  structs from the headers, so different values give the two different layouts.
- The others are only read by SDK source files. Setting them for the application alone has no
  effect.
- Ways to apply one value to both:
  - The SDK built inside your project (`add_subdirectory()` or `FetchContent`): call
    `add_compile_definitions(AZ_IOT_DEFAULT_KEEP_ALIVE_SECONDS=120)` before adding `c/`. Directory-level
    definitions apply to the SDK's targets and to yours.
  - An installed SDK: build the SDK with the definition (for example in `CMAKE_C_FLAGS`), and
    compile the application with the same one. The installed CMake package does not carry it.
- After changing a value, rebuild the SDK and the application. See
  [Struct versioning](struct_versioning.md).

When a limit is exceeded:

- by an application call: the call fails with an `az_iot_result` (usually
  `AZ_IOT_ERR_NOT_ENOUGH_SPACE` or `AZ_IOT_ERR_NOT_SUPPORTED`);
- by data from the service: depends on the limit. Usually the message, or the part that does not
  fit, is dropped with a `WARN` log; for some limits the operation it belongs to fails
  (provisioning, a software update).

The tables state each outcome that is not a failed call or a dropped message.

#### Connection client ([az_iot_connection_client.h](../inc/azure/iot/az_iot_connection_client.h))

Entry counts are run-time values in `az_iot_connection_client_options::limits`
(`az_iot_connection_client_limits`); 0 selects the default. The entries live in
`options.workspace` (static, stack or heap), owned by the client until `deinit()`, which wipes it:

- `az_iot_connection_client_get_workspace_size(&limits)`: bytes needed, any alignment.
- `AZ_IOT_CONNECTION_CLIENT_WORKSPACE_SIZE(...)`: the same as a constant expression, for static
  arrays. `AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE`: the same for the defaults.
- The workspace is required: `init()` fails with `AZ_IOT_ERR_INVALID_ARG` when it is NULL, and
  with `AZ_IOT_ERR_NOT_ENOUGH_SPACE` when it is too small; both log the size needed.
- Defining one of the former macros (`AZ_IOT_MAX_PENDING_PUBACKS`, `AZ_IOT_DPS_HOST_BUF`, ...)
  before including the header is a compile error.

The client builds each session's MQTT client with `options.mqtt_adapter` (for example
`az_iot_az_mqtt_get_adapter()`) in `options.mqtt_workspace`, sized for `options.mqtt_limits`
(see [Clients in application memory](#clients-in-application-memory)). All three are required:
`init()` fails with `AZ_IOT_ERR_INVALID_ARG` when `mqtt_adapter` is NULL.

- Size `mqtt_workspace` with the adapter's `get_workspace_size(&mqtt_limits)`
  (`az_iot_az_mqtt_get_workspace_size()`, `az_iot_paho_get_workspace_size()`), or for a static
  array with `AZ_IOT_AZ_MQTT_WORKSPACE_SIZE(...)` or `AZ_IOT_PAHO_WORKSPACE_SIZE`. Any alignment.
- `init()` fails with `AZ_IOT_ERR_INVALID_ARG` when the limits are invalid (the adapter's size is
  0) or the workspace is NULL, and with `AZ_IOT_ERR_NOT_ENOUGH_SPACE` when it is too small; the
  last two log the size needed. `deinit()` wipes it.
- `init()` also fails with `AZ_IOT_ERR_INVALID_ARG`, and logs why, when the adapter's optional
  `validate_limits_for_session_usage()` refuses the limits for the hub session: whether it
  outlives its connection (see below). az_mqtt implements it; Paho does not.
- `mqtt_workspace` and `workspace` must be disjoint (adjacent is fine): `init()` fails with
  `AZ_IOT_ERR_INVALID_ARG` when they share a byte, before it changes the client.
- The hub session resumes its MQTT session unless `session_continuity` is
  `AZ_IOT_SESSION_CONTINUITY_CLEAN`. az_mqtt then needs a `message_store_size` of at least
  `send_buffer_size` plus its 18-byte per-message overhead; with 0, `init()` fails with
  `AZ_IOT_ERR_INVALID_ARG`. That minimum holds one full-size unacknowledged QoS 1 publish; while
  it awaits its PUBACK, a publish that does not fit returns `AZ_IOT_ERR_BUSY`. Sizing:
  [Message store](#message-store).
- It holds one MQTT client at a time, which is enough because the client runs
  [one MQTT session at a time](connecting.md#one-mqtt-session-at-a-time): the provisioning session
  and the hub session never overlap.

```c
/* The last argument bounds the TLS backend's state: 8 KB covers OpenSSL and mbedTLS; Schannel
 * (Windows) needs about 197 KB. */
static uint8_t mqtt_workspace[AZ_IOT_AZ_MQTT_WORKSPACE_SIZE(4096, 4096, 8, 8192, 4096, 8192)];
opts.mqtt_adapter = az_iot_az_mqtt_get_adapter();
opts.mqtt_limits = (az_iot_mqtt_limits){ .send_buffer_size = 4096,
                                         .receive_buffer_size = 4096,
                                         .max_in_flight_messages = 8,
                                         .message_store_size = 8192,
                                         .connect_strings_size = 4096 };
opts.mqtt_workspace = mqtt_workspace;
opts.mqtt_workspace_size = sizeof(mqtt_workspace);
```

The defaults are compile-time values
([az_iot_connection_client_config.h](../inc/azure/iot/az_iot_connection_client_config.h)):
`AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_<LIMIT>`, for example
`AZ_IOT_CONNECTION_CLIENT_DEFAULT_MAX_PENDING_PUBLISHES`. Set them as definitions, in a header
named by `AZ_IOT_CONNECTION_CLIENT_CONFIG_FILE` (as written in a quoted `#include`), or with the
CMake options of the same names, which also apply them to targets linking `az_iot_core`. An
installed SDK exports the numeric options but not the config file: compile the application with
the same header. The values do not change the layout of `az_iot_connection_client`: if the SDK
and the application use different values, `init()` refuses a static workspace too small for the
SDK's.

```c
static uint8_t workspace[AZ_IOT_CONNECTION_CLIENT_DEFAULT_WORKSPACE_SIZE];
opts.workspace = workspace;
opts.workspace_size = sizeof(workspace);
```

| Limit | Default | Bounds |
| --- | --- | --- |
| `max_pending_publishes` | 16 | QoS 1 publishes awaiting an acknowledgement with a completion callback, across all feature clients. When the caller's pool is full, nothing is sent and the call returns `AZ_IOT_ERR_BUSY`; retry once an acknowledgement arrives. See [In-flight QoS 1 publishes](#in-flight-qos-1-publishes). At most 65535. |
| `max_publish_reservations` | 2 | Feature clients holding a reservation of `max_pending_publishes`; an mqttv5 direct method client takes one; certificate renewal takes one when `opts.csr_payload_buffer` is set. At most 254. |
| `max_persistent_subscriptions` | 8 | Topic filters re-subscribed on every session. MQTT 3.1.1 feature clients use up to 4, certificate renewal 1; mqttv5 feature clients use none. See [Sizing the limits](#sizing-the-limits). At most 255. |
| `max_feature_observers` | 10 | Feature-client observers of connection state, session end, publish completion and the `do_work()` tick. See [Sizing the limits](#sizing-the-limits). |
| `max_application_state_observers` | 4 | Connection-state observers the application can register. |
| `max_feature_clients` | 8 | Feature clients attached to one connection client. |
| `max_inbound_handlers` | 8 | Inbound topic handlers. |

##### Sizing the limits

The defaults hold every feature client with room to spare. To use less memory, set each limit to
what the device uses. Each feature client takes these entries when attached or, for some of its
topics, when a hub session starts:

| Feature client | `max_pending_publishes` reserved | `max_publish_reservations` | `max_persistent_subscriptions` | `max_feature_observers` | `max_feature_clients` | `max_inbound_handlers` |
| --- | --- | --- | --- | --- | --- | --- |
| mqttv3 C2D | | | 1 | | 1 | 1 |
| mqttv3 direct methods | | | 1 | 1 | | 1 |
| mqttv3 twin | | | 2 | 1 | | 2 |
| mqttv5 direct methods | `AZ_IOT_MQTTV5_DM_RESERVED_PUBACKS(max_concurrent_invocations)` (8) | 1 | | 2 | 1 | 1 |
| mqttv5 twin | | | | 2 | 1 | 1 |
| Hub certificate renewal (`csr_payload_buffer` set) | 1 | 1 | 1 | | | 1 |
| Software updates, DPS channel | | | | 1 | | |

Certificate renewal reserves its slot at `init()` and takes its subscription and handler on the
first `az_iot_connection_client_send_csr()`. Telemetry, file upload and mqttv5 custom topics take
none. `max_pending_publishes` also needs one slot per QoS 1 publish the application keeps in
flight with a completion callback, and `max_application_state_observers` one per observer it adds.
Each limit is at least 1.

Examples, checked by `connection_client_workspace_test.c` (sizes on a 64-bit build; the defaults
take 3,903 bytes):

```c
/* MQTT 3.1.1: telemetry (4 publishes in flight), C2D, direct methods, twin. 1,631 bytes. */
opts.limits = (az_iot_connection_client_limits){ .max_pending_publishes = 4,
                                                 .max_publish_reservations = 1,
                                                 .max_persistent_subscriptions = 4,
                                                 .max_feature_observers = 2,
                                                 .max_application_state_observers = 1,
                                                 .max_feature_clients = 1,
                                                 .max_inbound_handlers = 4 };

/* MQTT 5: telemetry (4 publishes in flight), direct methods, twin. The direct method client
 * reserves AZ_IOT_MQTTV5_DM_RESERVED_PUBACKS(4) (8, for the default max_concurrent_invocations):
 * 1,263 bytes. */
opts.limits = (az_iot_connection_client_limits){
  .max_pending_publishes = AZ_IOT_MQTTV5_DM_RESERVED_PUBACKS(4) + 4,
  .max_publish_reservations = 1,
  .max_persistent_subscriptions = 1,
  .max_feature_observers = 4,
  .max_application_state_observers = 1,
  .max_feature_clients = 2,
  .max_inbound_handlers = 2,
};

static uint8_t workspace[AZ_IOT_CONNECTION_CLIENT_WORKSPACE_SIZE(
    AZ_IOT_MQTTV5_DM_RESERVED_PUBACKS(4) + 4, 1, 1, 4, 1, 2, 2)];
opts.workspace = workspace;
opts.workspace_size = sizeof(workspace);
```

A limit too small for a feature client makes its `init()` fail. For the topics bound when a hub
session starts, a direct hub connection fails `open()`; with DPS, `open()` succeeds and each hub
session attempt after assignment fails, reported through the hub connection state and retried
under `reconnection_policy`. For certificate renewal, the first `send_csr()` fails.

Fixed sizes:

| Constant | Value | Bounds |
| --- | --- | --- |
| `AZ_IOT_CONNECTION_CLIENT_PUBLISH_COMPLETION_OBSERVERS` | 2 | Feature clients told after each hub PUBACK, to retry publishes held for adapter capacity. The mqttv5 direct method client uses one. |
| `AZ_IOT_PERSISTENT_SUB_TOPIC_MAX` | 128 | Length of one persistent topic filter. |
| `AZ_IOT_DPS_HOST_BUF` | 128 | Assigned IoT Hub host name, terminator included. A longer one fails the provisioning attempt with `AZ_IOT_ERR_NOT_SUPPORTED`. |
| `AZ_IOT_DPS_DEVICE_ID_BUF` | 128 | Assigned device ID, terminator included. A longer one fails the provisioning attempt with `AZ_IOT_ERR_NOT_SUPPORTED`. |
| `AZ_IOT_DPS_OPERATION_ID_MAX` | 64 | DPS operation ID. A longer one fails the provisioning attempt with `AZ_IOT_ERR_NOT_SUPPORTED`. |
| `AZ_IOT_CONNECTION_PROFILE_RAW_BUF` | 64 | Connection profile string returned by DPS. A longer value is reported truncated and fails the connection with `AZ_IOT_ERR_CONNECTION_PROFILE_UNSUPPORTED`. |
| `AZ_IOT_MQTT_USERNAME_BUF` | 256 | MQTT user name. |

Compile-time macros, only read by SDK source files:

| Macro | Default | Bounds |
| --- | --- | --- |
| `AZ_IOT_DPS_TOPIC_BUF` | 256 | DPS publish topic. |
| `AZ_IOT_DPS_REGISTRATION_PAYLOAD_MAX` | 512 | Custom registration payload that `AZ_IOT_DPS_REGISTRATION_BODY_STORAGE()` leaves room for. Application-side only; you can also size the buffer yourself. |
| `AZ_IOT_HUB_MQTT_V5_API_VERSION` | `"2026-12-10"` | `api-version` the mqttv5 CONNECT `userName` sends: the hub protocol version. Override only to test against a hub that expects another version. |

Defaults used when the matching option is left at 0:

| Macro | Default | Used for |
| --- | --- | --- |
| `AZ_IOT_DEFAULT_KEEP_ALIVE_SECONDS` | 30 | `keep_alive_seconds` |
| `AZ_IOT_DEFAULT_CONNECT_TIMEOUT_SECONDS` | 30 | `connect_timeout_seconds` |
| `AZ_IOT_DEFAULT_SUBSCRIPTION_ACK_TIMEOUT_SECONDS` | 60 | `subscription_ack_timeout_seconds` (also the mqttv5 `ih/{device_id}/dev/#` SUBACK) |
| `AZ_IOT_DEFAULT_SESSION_EXPIRY_SECONDS` | 3600 | `session_expiry_seconds` (mqttv5) |
| `AZ_IOT_DEFAULT_MAX_UNCONFIRMED_DELIVERY_TIMEOUT_MS` | 300000 | `max_unconfirmed_delivery_timeout_ms`: how long an SDK message with no Message Expiry is kept for confirmation or resend (mqttv5 direct method results and notices); cannot be disabled |
| `AZ_IOT_DEFAULT_CSR_RESPONSE_TIMEOUT_MS` | 120000 | `csr_response_timeout_ms`: how long a certificate renewal waits for a terminal response, restarted by a `202` |
| `AZ_IOT_DEFAULT_DPS_RESPONSE_TIMEOUT_MS` | 30000 | `dps_response_timeout_ms`: how long a DPS registration or status query waits for a response; an unanswered one is sent once more, then the DPS session ends with `AZ_IOT_ERR_TIMEOUT` and the reconnection policy applies |
| `AZ_IOT_DPS_HOLD_TIMEOUT_MS` | 60000 | `dps_hold_timeout_ms` |
| `AZ_IOT_DEFAULT_MAX_HUB_CONNECT_ATTEMPTS_BEFORE_REPROVISION` | 50 | `dps.max_hub_connect_attempts_before_reprovision`, set by `az_iot_connection_client_options_default()` |
| `AZ_IOT_DEFAULT_IDENTITY_RECOVERY_INITIAL_DELAY_MS` | 300000 | `identity_recovery.policy.initial_delay_ms`, set by `az_iot_connection_client_options_default()` |
| `AZ_IOT_DEFAULT_IDENTITY_RECOVERY_MAX_DELAY_MS` | 3600000 | `identity_recovery.policy.max_delay_ms`, set by `az_iot_connection_client_options_default()` |
| `AZ_IOT_DEFAULT_IDENTITY_RECOVERY_JITTER_PCT` | 25 | `identity_recovery.policy.jitter_pct`, set by `az_iot_connection_client_options_default()` |
| `AZ_IOT_DEFAULT_IDENTITY_RECOVERY_AFTER_ASSIGNMENT_INITIAL_DELAY_MS` | 5000 | `identity_recovery.after_assignment_policy.initial_delay_ms`, set by `az_iot_connection_client_options_default()` |
| `AZ_IOT_DEFAULT_IDENTITY_RECOVERY_AFTER_ASSIGNMENT_MAX_DELAY_MS` | 15000 | `identity_recovery.after_assignment_policy.max_delay_ms`, set by `az_iot_connection_client_options_default()` |
| `AZ_IOT_DEFAULT_IDENTITY_RECOVERY_AFTER_ASSIGNMENT_MAX_ATTEMPTS` | 4 | `identity_recovery.after_assignment_policy.max_attempts`, set by `az_iot_connection_client_options_default()` |
| `AZ_IOT_DEFAULT_IDENTITY_RECOVERY_AFTER_ASSIGNMENT_JITTER_PCT` | 20 | `identity_recovery.after_assignment_policy.jitter_pct`, set by `az_iot_connection_client_options_default()` |

#### Feature clients ([az_iot_message.h](../inc/azure/iot/az_iot_message.h) and the client headers)

Run-time limits are fields of a client's init options (`limits`, from `<client>_options_default()`);
0 selects the default. The
entries live in the options' `workspace` (static, stack or heap), owned by the client until
`deinit()`, which wipes it:

- `<client>_get_workspace_size(&limits)`: bytes needed, any alignment.
- `<CLIENT>_WORKSPACE_SIZE(...)`: the same as a constant expression, for static arrays (pass the
  defaults written out in place of 0). `<CLIENT>_DEFAULT_WORKSPACE_SIZE`: the same for the
  defaults.
- `init()` fails with `AZ_IOT_ERR_INVALID_ARG` when the options or the workspace are NULL or a
  limit is above its maximum, and with `AZ_IOT_ERR_NOT_ENOUGH_SPACE` when the workspace is too
  small; each logs an `ERROR`, the workspace errors with the size needed.
- The defaults are compile-time values (`<CLIENT>_DEFAULT_MAX_<LIMIT>`, `#define` before including
  the header). They do not change the layout of the client struct: if the SDK and the application
  use different values, `init()` refuses a workspace too small for the SDK's.

| Client (limits struct) | Limit | Default | Bounds |
| --- | --- | --- | --- |
| mqttv3 direct methods (`az_iot_mqttv3_direct_method_client_limits`) | `max_in_flight_invocations` | 4 | Invocations held, at most 1024. When all are held, a new invocation is dropped with a `WARN` log and gets no response. |
| mqttv5 direct methods (`az_iot_mqttv5_direct_method_client_limits`) | `max_concurrent_invocations` | 4 | Invocations probed or awaiting an answer, at most 255. A probe past it is refused `DEVICE_BUSY`. The client reserves `AZ_IOT_MQTTV5_DM_RESERVED_PUBACKS()` (twice this) `max_pending_publishes` slots. |
| | `max_methods` | 8 | Method names one client can declare, at most 1024. |
| | `max_queued_notices` | `max_concurrent_invocations` | Probe rejections and abandons kept until their PUBACK, to be published again after a reconnect, at most 1024. Past it, one is sent untracked while `CONNECTED` and dropped otherwise. |
| | `max_result_body_size` | 512 | Result body bytes, at most 131072 (the IoT Hub direct method payload limit). The client holds one result buffer per concurrent invocation, so a result can wait for `CONNECTED` and be published again if its PUBACK is lost with the connection. A larger body is refused with `AZ_IOT_ERR_NOT_ENOUGH_SPACE`. |
| mqttv3 and mqttv5 twin (`az_iot_twin_client_limits`) | `max_pending_requests` | 8 | Twin requests awaiting their answer, at most 1024: mqttv3 GETs and reported patches; mqttv5 application GETs only (one reported patch is held besides, and another returns `AZ_IOT_ERR_BUSY` until it is acknowledged). A request past it is refused with `AZ_IOT_ERR_NOT_SUPPORTED`. |

```c
/* mqttv3 direct methods, one invocation at a time. */
static uint8_t methods_workspace[AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_WORKSPACE_SIZE(1)];
az_iot_mqttv3_direct_method_client_options methods_options
    = az_iot_mqttv3_direct_method_client_options_default();
methods_options.limits.max_in_flight_invocations = 1;
methods_options.workspace = methods_workspace;
methods_options.workspace_size = sizeof(methods_workspace);
result = az_iot_mqttv3_direct_method_client_init(&methods, &connection, &methods_options);
```

Defining the removed `AZ_IOT_DM_MAX_INFLIGHT`, `AZ_IOT_TWIN_MAX_PENDING`,
`AZ_IOT_MQTTV5_DM_MAX_CONCURRENT`, `AZ_IOT_MQTTV5_DM_MAX_METHODS`,
`AZ_IOT_MQTTV5_DM_NOTICE_QUEUE_MAX` or `AZ_IOT_MQTTV5_DM_RESULT_BODY_MAX` is a compile error.

| Macro | Default | Bounds |
| --- | --- | --- |
| `AZ_IOT_TWIN_CLIENT_DEFAULT_MAX_PENDING_REQUESTS` | 8 | Default `az_iot_twin_client_limits::max_pending_requests`, 1-1024. |
| `AZ_IOT_MQTTV3_DIRECT_METHOD_CLIENT_DEFAULT_MAX_IN_FLIGHT_INVOCATIONS` | 4 | Default `az_iot_mqttv3_direct_method_client_limits::max_in_flight_invocations`, 1-1024. |
| `AZ_IOT_MQTTV3_DM_RESPONSE_TIMEOUT_SECONDS` | 300 | Default for `az_iot_mqttv3_direct_method_client_set_response_timeout()`. |
| `AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_CONCURRENT_INVOCATIONS` | 4 | Default `az_iot_mqttv5_direct_method_client_limits::max_concurrent_invocations`, 1-255. |
| `AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_METHODS` | 8 | Default `max_methods`, 1-1024. |
| `AZ_IOT_MQTTV5_DIRECT_METHOD_CLIENT_DEFAULT_MAX_RESULT_BODY_SIZE` | 512 | Default `max_result_body_size`, 1-131072. |
| `AZ_IOT_FILE_UPLOAD_BODY_MAX` | 512 | File-upload request body; bounds the blob name (about 495 bytes once JSON-escaped). |
| `AZ_IOT_FILE_UPLOAD_URL_MAX` | 512 | File-upload request URL. |
| `AZ_IOT_FILE_UPLOAD_SAS_URI_MAX` | 2048 | Blob SAS URI. |
| `AZ_IOT_FILE_UPLOAD_CORR_ID_MAX` | 192 | File-upload correlation ID. |
| `AZ_IOT_FILE_UPLOAD_AUTHORIZATION_MAX` | 1024 | Hub SAS token passed to the file-upload HTTP hook; at least `AZ_IOT_SAS_TOKEN_SIZE()` of the hub host and device ID lengths (267 bytes together by default). |

Fixed sizes:

| Constant | Value | Bounds |
| --- | --- | --- |
| `AZ_IOT_DM_METHOD_NAME_MAX` | 96 | Direct-method name, terminator included. |
| `AZ_IOT_DM_RID_MAX` | 32 | mqttv3 request ID, terminator included. |
| `AZ_IOT_DM_CORR_DATA_MAX` | 64 | mqttv5 correlation data. |
| `AZ_IOT_MQTTV5_DM_TOPIC_MAX` | 192 | mqttv5 direct-method topic, terminator included. |

#### Software updates ([az_iot_su.h](../inc/azure/iot/az_iot_su.h))

Only the manifest limits (`AZ_IOT_SU_MAX_STEP_COUNT`, `AZ_IOT_SU_MAX_FILE_COUNT`,
`AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP`, see below) change the layout of `az_iot_su_client`, which the
application allocates. `az_iot_su_client_init()` returns `AZ_IOT_ERR_INVALID_ARG`, with an `ERROR`
log, when `sizeof(az_iot_su_client)` or any of them differs between the application and SDK builds.
The macros in this table only set defaults. `AZ_IOT_SU_WORKFLOW_ID_SIZE` (128) and
`AZ_IOT_SU_RETRY_TIMESTAMP_SIZE` (64) are fixed; defining them, or the removed
`AZ_IOT_SU_MAX_ROOT_KEYS`, `AZ_IOT_MAX_SU_OBSERVERS` and `AZ_IOT_SU_MAX_WORKFLOW_ID_LEN`, is a compile
error.

| Macro | Default | Bounds |
| --- | --- | --- |
| `AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS` | 8 | Default `az_iot_su_limits::max_root_keys`. |
| `AZ_IOT_SU_DEFAULT_MAX_OBSERVERS` | 4 | Default `az_iot_su_limits::max_observers`. |
| `AZ_IOT_SU_DEFAULT_MAX_RELATED_FILES` | 40 | Default `az_iot_su_limits::max_related_files`: four for each of ten files. |
| `AZ_IOT_SU_DEFAULT_MAX_UPDATE_SIZE` | 65536 | Default `az_iot_su_limits::max_update_size`. |
| `AZ_IOT_SU_DEFAULT_MAX_MESSAGE_SIZE` | `AZ_IOT_SU_MIN_MESSAGE_SIZE` (3456) | Default `az_iot_su_limits::max_message_size`. |
| `AZ_IOT_SU_DEFAULT_RESULT_DETAILS_SIZE` | 128 | Default `az_iot_su_limits::result_details_size`. |
| `AZ_IOT_SU_VERIFY_SCRATCH_SIZE` | 8192 | Stack used by `az_iot_su_verify_manifest()` (and so `az_iot_su_parse_update_request()`) for the decoded signature (JWS header with the signing key, and the signatures), and the default `az_iot_su_limits::scratch_size`. A signature that does not fit fails with `AZ_IOT_ERR_AUTH` and an `ERROR` log naming the part that is too large. |
| `AZ_IOT_SU_WORKFLOW_ID_SIZE` (fixed) | 128 | Workflow ID kept for reporting, duplicate detection and persistence. A deployment with a longer ID is refused: nothing is processed or reported, and `AZ_IOT_SU_EVENT_UPDATE_REFUSED` is raised with `AZ_IOT_ERR_NOT_ENOUGH_SPACE`. |
| `AZ_IOT_SU_RETRY_TIMESTAMP_SIZE` (fixed) | 64 | Copy of the deployment's `retryTimestamp` (ISO-8601, about 28 characters; not persisted). A longer one is treated as absent. |
| `AZ_IOT_SU_PERSIST_MAX_ATTEMPTS` | 5 | Consecutive failed state writes before the client stops retrying (1 to `0xFFFFFFFF`). |
| `AZ_IOT_SU_DEVICE_PROPERTIES_BUFFER_SIZE` | 512 | Default `az_iot_su_limits::device_properties_size`; `az_iot_su_device_properties_buffer_size()` gives the exact size. |
| `AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE` | 192 | Installed or applied update ID (provider, name, version), NUL terminators included. Not overridable. |

The software updates client's variable-size memory is not set by macros. The application passes one
`workspace` buffer at `az_iot_su_client_init()`, sized with `az_iot_su_workspace_size()` (or
`AZ_IOT_SU_WORKSPACE_SIZE()` for static allocation) from `az_iot_su_limits`:

| Limit | Default | Bounds |
| --- | --- | --- |
| `max_update_size` | 65536 | Copy of the update metadata (manifest, signature and file URLs); a one-file offer is about 5 KiB. A larger one is refused and reported failed: `AZ_IOT_SU_EVENT_UPDATE_REFUSED` with `AZ_IOT_ERR_NOT_ENOUGH_SPACE`. With a mini manifest, its detached manifest file is stored after the metadata, so both must fit; else the workflow fails with `AZ_IOT_SU_MANIFEST_ERROR_DETACHED_FILE_TOO_LARGE` and an `ERROR` log of both sizes. Also bounds the persisted state, `AZ_IOT_SU_STATE_BLOB_MAX_SIZE(max_update_size, result_details_size, max_related_files)`. |
| `scratch_size` | 8192 | Signature verification and string decoding. A signature part that does not fit fails verification; a file URL that does not fit is refused with `AZ_IOT_ERR_NOT_ENOUGH_SPACE`. |
| `max_message_size` | 3456 | Update-check and status-report bodies. At least `AZ_IOT_SU_MIN_MESSAGE_SIZE` (2176 plus 128 per `AZ_IOT_SU_MAX_STEP_COUNT`; 3456 by default), which fits the largest status report the client builds, so no report is refused for its size. |
| `device_properties_size` | 512 | Device-property strings (UTF-8 bytes, NUL terminators included), the only limit on compatibility properties besides their count. Size it with `az_iot_su_device_properties_buffer_size()` of the largest set the application will pass, including later `az_iot_su_client_update_device_properties()` calls; a set that does not fit is refused with `AZ_IOT_ERR_NOT_ENOUGH_SPACE` and an `ERROR` log of the bytes needed. Counted twice, plus `AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE`: the client's copy and the update check's, which may also carry the applied update ID. |
| `max_root_keys` | 8 | Root keys `root_keys` may hold; more fail `az_iot_su_client_init()` with `AZ_IOT_ERR_NOT_ENOUGH_SPACE`. At most `AZ_IOT_SU_MAX_LIMIT_COUNT` (1024). |
| `max_observers` | 4 | Observers `az_iot_su_client_add_observer()` can register; one more returns `AZ_IOT_ERR_NOT_ENOUGH_SPACE`. At most `AZ_IOT_SU_MAX_LIMIT_COUNT` (1024). |
| `max_related_files` | 40 | Related files (`relatedFiles`, e.g. delta updates) kept from a manifest, across all its files; more are left out with a `WARNING` log, so their files are downloaded in full. Also allows as many more `fileUrls`: the request holds `AZ_IOT_SU_FILE_URL_CAPACITY(max_related_files)` (`AZ_IOT_SU_MAX_FILE_COUNT` plus one for a detached manifest file plus this). Each costs `sizeof(az_iot_su_client_update_manifest_file)` + `sizeof(az_iot_su_client_file_url)` + 16 persisted bytes (216 on 64-bit). 0 keeps none. At most `AZ_IOT_SU_MAX_LIMIT_COUNT` (1024). |
| `result_details_size` | 128 | `resultDetails` kept per step (`az_iot_su_client_set_step_result_details()`); at most 1024. Counted five times per step: the details, both persisted records and two copies of the reports sent. |

The workspace also holds `2 * AZ_IOT_SU_PERSIST_OVERHEAD` bytes for the persisted-state records,
`AZ_IOT_SU_MAX_FILE_COUNT` + 1 file URLs, and up to `sizeof(az_iot_su_workspace_alignment) - 1` bytes to
align the root keys, observers, related files and file URLs. These values do not change the layout
of `az_iot_su_client`.

#### Software updates manifest limits

`AZ_IOT_SU_MAX_STEP_COUNT`, `AZ_IOT_SU_MAX_FILE_COUNT` and `AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP` bound
an update: steps in its manifest, files in its manifest and (with `max_related_files`) `fileUrls`,
and files one step references. The defaults (10, 10, 10) are the Device Update limits, so no update
it accepts is refused for its step or file count. An update over a limit is not installed and the
limit is named in an `ERROR` log:

- more `fileUrls` than `AZ_IOT_SU_FILE_URL_CAPACITY(max_related_files)`: refused and reported
  failed, `AZ_IOT_SU_EVENT_UPDATE_REFUSED` with `AZ_IOT_ERR_NOT_ENOUGH_SPACE`;
- a manifest over a limit, or with more than 2 hashes for a file: the workflow fails after
  manifest verification and is reported failed. `az_iot_su_parse_update_request()` returns
  `AZ_IOT_ERR_NOT_ENOUGH_SPACE`.

They size the manifest and request structures `az_iot_su_client` embeds, so the SDK and the
application must be built with the same values. Set them as CMake options of the SDK build; it
applies them to `az_iot_core` as public compile definitions, which reach the application through the
`azure::iot::core` target and the `azure-iot-sdk-core` pkg-config file. `az_iot_su_client_init()`
refuses an application built with values that differ from the SDK's.

Smaller values save memory on constrained devices, for example
`-DAZ_IOT_SU_MAX_STEP_COUNT=2 -DAZ_IOT_SU_MAX_FILE_COUNT=2`. Sizes on a 64-bit build:

| | 2 steps, 2 files | 10 steps, 10 files (default) |
| --- | --- | --- |
| `az_iot_su_client` | 4080 | 8240 |
| Default workspace (`AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE`) | 89424 | 96400 |
| `az_iot_su_client_update_manifest` (also on the stack of `az_iot_su_parse_update_request()`) | 656 | 4048 |
| `AZ_IOT_SU_MIN_MESSAGE_SIZE` | 2432 | 3456 |

#### Dispatch and logging

| Macro | Default | Bounds |
| --- | --- | --- |
| `AZ_IOT_DISPATCH_PREFIX_MAX` | 128 | Topic prefix of one handler. Fixed. |
| `AZ_IOT_LOG_MESSAGE_MAX` | 384 | One formatted log message, terminator included. Longer messages are truncated and end in `...`. |
| `AZ_IOT_LOG_FILE_PATH_MAX` | 256 | Log file path for the file sink, terminator included. Fixed. |
| `AZ_IOT_LOG_FILE_DEFAULT_MAX_BYTES` | 1 MiB | Default size at which the file sink rotates. |
| `AZ_IOT_LOG_FILE_DEFAULT_MAX_FILES` | 3 | Default number of rotated log files kept. |

#### In-flight QoS 1 publishes

A QoS 1 publish sent with a completion callback holds one `max_pending_publishes` slot until
its acknowledgement arrives or the session ends. A feature client may reserve slots for its own
publishes at init; the rest form a shared pool. Neither side uses the other's slots. A reservation
is granted only when usable at once: if tracked publishes in flight occupy its slots, it fails with
`AZ_IOT_ERR_BUSY`; retry once they are acknowledged.

| Feature client | QoS 1 publishes | Own bound | Slots |
| --- | --- | --- | --- |
| mqttv3 and mqttv5 telemetry `send` | 1 per call | Only the shared pool | Shared pool; the callback is required. |
| mqttv5 direct methods | Probe ack, result, abandon | `max_concurrent_invocations` invocations. Not bounded: refused probes are also acknowledged, and refused probes past `max_queued_notices` are sent untracked. A result keeps its slot until acknowledged. | Reserves `2 × max_concurrent_invocations` at init; init fails with `AZ_IOT_ERR_NOT_ENOUGH_SPACE` if they do not fit, or `AZ_IOT_ERR_BUSY` as above. Probe acks and results never go untracked: when all are in use they wait for the next PUBACK. Probe rejections and abandons leave one slot free per invocation that could still need one, and past that are sent untracked. |
| Certificate renewal | 1 request | 1 operation at a time | Reserves 1 at init when `opts.csr_payload_buffer` is set. Cancel, timeout and a session end give it back at once. |

Not counted: twin and mqttv3 direct methods (QoS 0, bounded by `max_pending_requests` and
`max_in_flight_invocations`), and the provisioning session (DPS registration, software updates).

With the defaults, telemetry gets all 16 slots, 8 when an mqttv5 direct method client is
attached, and one fewer when `opts.csr_payload_buffer` is set. To size it, add the telemetry sends you keep in flight to the reservations. A slot is
16 bytes on 32-bit targets and 32 bytes on 64-bit targets; a reservation entry is 8 or 16 bytes.

#### Message store

On a session that outlives the connection (the hub session, unless `session_continuity` is
`AZ_IOT_SESSION_CONTINUITY_CLEAN`), az_mqtt keeps a copy of each unacknowledged QoS 1 publish in
`message_store_size`: its encoded size plus 18 bytes
(`AZ_MQTT_INFLIGHT_MESSAGE_OVERHEAD`), until its PUBACK. A publish that does not fit returns
`AZ_IOT_ERR_BUSY`; retry after a PUBACK. The default, `send_buffer_size + 18`, holds one full-size
publish, so a second QoS 1 publish in flight can already return `AZ_IOT_ERR_BUSY`.

Size it for the QoS 1 publishes you keep in flight: the sum of their encoded sizes plus 18 bytes
each, and never below the minimum of `send_buffer_size + 18` (a nonzero store below that fails
`init()`, and the workspace size query returns 0). How many are in flight is bounded by
`max_in_flight_messages`, and for publishes with a completion callback by
`max_pending_publishes` (above).

0 reserves no store and allows only clean sessions: with `session_continuity` other than
`AZ_IOT_SESSION_CONTINUITY_CLEAN`, `init()` fails with `AZ_IOT_ERR_INVALID_ARG` and logs that
`message_store_size` 0 allows only clean sessions. DPS sessions are always clean, so a
`dps.provision_only` client, which never connects to a hub, is accepted. Paho ignores
`message_store_size`.

The SDK never resends these copies: each session gets a new MQTT client, and unacknowledged
publishes complete with `AZ_IOT_ERR_NOT_CONNECTED` for the layer above to retry
([Connecting](connecting.md#resumed-sessions-and-retries)).

## Run time

### Option structs

Most structs configure a client once, at `init()`; `az_iot_mqttv5_twin_get_options` is passed per
request. Start from the `_default()` function where one exists: a zero-initialized struct is not
always the same thing.

| Struct | Configures | Reference |
| --- | --- | --- |
| `az_iot_connection_client_options` (`az_iot_connection_client_options_default()`) | DPS or direct hub connection, certificates, crypto backend, reconnection and identity recovery policies, timeouts, WebSockets, HTTP proxy, MQTT session terms, Last Will, mqttv5 twin push | [Connecting a device](connecting.md), [az_iot_connection_client.h](../inc/azure/iot/az_iot_connection_client.h) |
| `az_iot_retry_policy` (`az_iot_connection_client_get_default_retry_policy()`, `_get_disabled_retry_policy()`, `_get_fixed_interval_retry_policy()`) | Backoff and retry limit | [Connecting a device](connecting.md#reconnection), [az_iot_retry_policy.h](../inc/azure/iot/az_iot_retry_policy.h) |
| `az_iot_certificate_provider_pem_options` (`az_iot_certificate_provider_pem_options_default()`) | Certificate, key and CA files | [az_iot_certificate_provider_pem.h](../inc/azure/iot/az_iot_certificate_provider_pem.h) |
| `az_iot_certificate_provider_managed_options` | Bootstrap and operational certificate and key files, key type (EC P-256, EC P-384 or RSA 2048) | [az_iot_certificate_provider_managed.h](../adapters/cert_openssl/az_iot_certificate_provider_managed.h), [sample](../samples/authentication/dps_csr_managed/README.md) |
| `az_iot_mqttv3_direct_method_client_options` (`az_iot_mqttv3_direct_method_client_options_default()`) | Invocations held, and the workspace that holds them | [Feature clients](#feature-clients-az_iot_messageh-and-the-client-headers), [az_iot_direct_method_client.h](../inc/azure/iot/mqttv3/az_iot_direct_method_client.h) |
| `az_iot_mqttv5_direct_method_client_options` (`az_iot_mqttv5_direct_method_client_options_default()`) | Invocations, declared methods, queued notices and result size, and the workspace that holds them | [Feature clients](#feature-clients-az_iot_messageh-and-the-client-headers), [az_iot_direct_method_client.h](../inc/azure/iot/mqttv5/az_iot_direct_method_client.h) |
| `az_iot_mqttv3_twin_client_options`, `az_iot_mqttv5_twin_client_options` (`az_iot_mqttv3_twin_client_options_default()`, `az_iot_mqttv5_twin_client_options_default()`) | Twin requests held, and the workspace that holds them; mqttv5: desired updates (`desired_updates`, off by default) and the buffer for desired patches that arrive while the desired state is fetched (`desired_patch_buffer`, sized with `AZ_IOT_MQTTV5_TWIN_DESIRED_PATCH_BUFFER_SIZE()`) | [Feature clients](#feature-clients-az_iot_messageh-and-the-client-headers), [mqttv3](../inc/azure/iot/mqttv3/az_iot_twin_client.h), [mqttv5](../inc/azure/iot/mqttv5/az_iot_twin_client.h) |
| `az_iot_su_client_config_options` (`az_iot_su_client_config_options_default()`) | Platform hooks, root keys, device properties, replacement policy. Crypto comes from the connection client. | [az_iot_su.h](../inc/azure/iot/az_iot_su.h), [samples](../samples/software_update/pc/simulated_onboarding/README.md) |
| `az_iot_mqttv5_twin_get_options` (`az_iot_mqttv5_twin_get_options_default()`) | Per request to `az_iot_mqttv5_twin_client_get_with_options()`: sections to fetch, and versions to skip if unchanged | [az_iot_twin_client.h](../inc/azure/iot/mqttv5/az_iot_twin_client.h) |

### Setters on feature clients

| Function | Configures | Default |
| --- | --- | --- |
| `az_iot_mqttv3_direct_method_client_set_response_timeout()` | How long an unanswered mqttv3 invocation is held | 300 s |
| `az_iot_mqttv5_direct_method_client_register_method()` | A method the device answers, and the time it needs | none declared |
| `az_iot_mqttv5_direct_method_client_set_probe_handler()` | Whether to accept an invocation before its arguments arrive | accept when timing and capacity allow |
| `az_iot_mqttv5_twin_client_set_request_timeout()`, `az_iot_mqttv3_twin_client_set_request_timeout()` | How long a twin request may wait for its answer, from the call | 60 s |
| `az_iot_mqttv5_twin_client_set_encode_buffer()` | Buffer reported patches are encoded into | required before patching |
| `az_iot_mqttv3_file_upload_client_init()` (`http_transport`) | The HTTP client used for the IoT Hub file-upload calls | required |

### Logging

The SDK logs through one process-wide sink. It logs nothing until you install one.

```c
az_iot_log_sink sink = az_iot_log_stderr_sink(AZ_IOT_LOG_LEVEL_INFO); /* or your own callback */
az_iot_log_set_global_sink(&sink);
```

Levels: `TRACE`, `DEBUG`, `INFO`, `WARN`, `ERROR`, `OFF`. A custom sink is an
`az_iot_log_sink` with your callback, a context pointer and a minimum level. A rotating
file sink is built in (`az_iot_log_file_sink_open()`,
[az_iot_log_file.h](../inc/azure/iot/az_iot_log_file.h)). See [Logging](logging.md) for the
line format, component prefixes and what to collect for support, and
[az_iot_log.h](../inc/azure/iot/az_iot_log.h).

### Environment variables

Supported environment variables. The samples read their own; each sample's README lists them.

| Variable | Read by | Effect |
| --- | --- | --- |
| `AZ_IOT_PAHO_TRACE` | Paho adapter | Turns on Paho's trace and detailed OpenSSL errors on a failed TLS handshake. Values, least to most verbose: `error`, `protocol`, `minimum` (or `min`), `medium`, `maximum` (or `max`); any other non-empty value means `minimum`. The trace is logged at `TRACE`, so set the log sink to `AZ_IOT_LOG_LEVEL_TRACE` to see it. Proxy credentials are redacted. |
| `TMPDIR` | Paho adapter, key custody (not Windows) | Directory for the short-lived key-reference file. Default `/tmp`. |
| `PAHO_C_CLIENT_USE_HTTP_PROXY` | Eclipse Paho C | `TRUE` lets Paho read `http_proxy` / `https_proxy` when the connection options set no proxy. See [Dependencies](dependencies.md#proxy-from-the-environment-is-opt-in). |
| `http_proxy`, `https_proxy`, `no_proxy` | Eclipse Paho C | HTTP proxy used when the connection options set none and `PAHO_C_CLIENT_USE_HTTP_PROXY=TRUE`. Lowercase only; `https_proxy` needs an `http://` or `https://` scheme. Set `proxy` in the connection options to avoid this; see [Connecting a device](connecting.md#network-websockets-and-proxies). |
