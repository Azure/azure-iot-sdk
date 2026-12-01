<!-- Copyright (c) Microsoft. All rights reserved.
     Licensed under the MIT license. See LICENSE file in the project root for full license information. -->

# Azure IoT C SDK

| Pipeline | Status |
| --- | --- |
| ci-c-e2e-adu | [![ci-c-e2e-adu](https://dev.azure.com/azure-iot-sdks/azure-iot-sdk/_apis/build/status%2FAEG%20IoT%20SDKs%2Fci-c-e2e-adu?branchName=releases%2Fpublic-preview)](https://dev.azure.com/azure-iot-sdks/azure-iot-sdk/_build/latest?definitionId=576&branchName=releases%2Fpublic-preview) |
| ci-c-e2e-mqttv5 | [![ci-c-e2e-mqttv5](https://dev.azure.com/azure-iot-sdks/azure-iot-sdk/_apis/build/status%2FAEG%20IoT%20SDKs%2Fci-c-e2e-mqttv5?branchName=releases%2Fpublic-preview)](https://dev.azure.com/azure-iot-sdks/azure-iot-sdk/_build/latest?definitionId=577&branchName=releases%2Fpublic-preview) |
| ci-c-e2e | [![ci-c-e2e](https://dev.azure.com/azure-iot-sdks/azure-iot-sdk/_apis/build/status%2FAEG%20IoT%20SDKs%2Fci-c-e2e?branchName=main)](https://dev.azure.com/azure-iot-sdks/azure-iot-sdk/_build/latest?definitionId=569&branchName=main) |

A C99 device SDK for Azure IoT Hub and the Azure IoT Hub Device Provisioning Service (DPS),
built for constrained and embedded devices.

> Version 1.0.0. See the [changelog](CHANGELOG.md).

## Table of Contents

- [Features](#features)
- [Getting Started](#getting-started)
  - [Getting the SDK](#getting-the-sdk)
  - [Quickstart](#quickstart)
  - [Samples](#samples)
- [Documentation](#documentation)
- [Platforms and Porting](#platforms-and-porting)
- [Getting Help](#getting-help)
- [Contributing](#contributing)
  - [Reporting Security Issues](#reporting-security-issues)
  - [License](#license)

## Features

- **IoT Hub mqttv3:** MQTT 3.1.1. DPS tells the device which connection profile it was assigned;
  one this SDK does not support fails the connection.
- **X.509 authentication:** certificates from files, certificates issued by DPS from a CSR,
  renewal over IoT Hub, and private keys held in a PKCS#11 token or TPM.
- **DPS TPM attestation:** registration over HTTPS with any HTTPS stack and TPM software stack
  ([connecting](docs/connecting.md#authentication)).
- **Resilient connections:** reconnection with backoff, re-provisioning, WebSockets and HTTP
  proxy support.
- **Embedded-friendly API:** single-threaded: call the SDK from one thread, or serialize the calls
  ([architecture](docs/architecture.md)). Callbacks run on that thread, and the connection and
  feature clients do no dynamic allocation.
- **Pluggable MQTT:** Eclipse Paho C by default; az_mqtt (single-threaded, no background
  thread) with `AZ_IOT_WITH_AZ_MQTT=ON`; or bring your own MQTT client through a small adapter
  interface.

Device features:

| Feature | mqttv3 |
| --- | --- |
| Telemetry | Yes |
| Device twin | Yes |
| Direct methods | Yes |
| Cloud-to-device messages | Yes |
| File upload | Yes |
| Certificate renewal over IoT Hub | Yes |

## Getting Started

### Getting the SDK

Build it from source. Add `c/` to your CMake project with `add_subdirectory()` or `FetchContent`,
or install it and use `find_package(azure-iot-sdk)`. See
[Building and installing](docs/eng/building.md#install-and-consume).

### Quickstart

On Linux, with the [build tools](samples/README.md#build-tools) installed (a C compiler, CMake
3.25+, Ninja, OpenSSL 3 development files), from this directory:

```sh
cmake --preset linux-gcc-debug
cmake --build --preset linux-gcc-debug --target az_iot_sample_unified_telemetry
./build/linux-gcc-debug/samples/unified/az_iot_sample_telemetry
```

The sample needs a DPS enrollment for the device and five environment variables. The
[telemetry sample](samples/unified/telemetry/README.md) explains both.

### Samples

The [samples overview](samples/README.md) lists every sample, with Windows build steps. Each
sample has its own README.

## Documentation

| I want to... | Read |
| --- | --- |
| Understand how the SDK fits together | [Architecture](docs/architecture.md) |
| Connect a device: states, provisioning, reconnection, proxies, certificates | [Connecting a device](docs/connecting.md) |
| Know what a telemetry send guarantees: completion, offline, reconnect, QoS | [Sending telemetry](docs/telemetry.md) |
| Set build options, buffer limits, logging and other settings | [Client configuration](docs/client-configuration.md) |
| Collect logs for troubleshooting or support | [Logging](docs/logging.md) |
| Use my own MQTT client library | [Bring your own MQTT client](docs/how_to_byo_mqtt_client.md) |
| Know which third-party libraries the SDK uses, and their known issues | [Dependencies](docs/dependencies.md) |
| Know what stays compatible between releases | [Struct versioning](docs/struct_versioning.md) |
| Install the SDK, consume it from CMake or pkg-config, or harden builds | [Building and installing](docs/eng/building.md) |
| Read the design and engineering notes | [docs/eng](docs/eng/) |

API reference: the public headers in [inc/azure/iot](inc/azure/iot/); each function is documented
in its header.

## Platforms and Porting

- CI builds and tests the SDK on Linux (GCC, Clang) and Windows (MSVC), and builds it in strict
  C99, C11, C17 and C23 modes.
- [ESP-IDF components](platforms/esp32/README.md) build the SDK for ESP32; CI builds them for
  esp32, esp32c3, esp32s3 and esp32c6.
- A [Yocto layer](platforms/yocto/meta-azure-iot-sdk/README.md) (scarthgap) builds the libraries,
  headers, CMake package and pkg-config files.
- To port to another platform, supply an MQTT adapter
  ([Bring your own MQTT client](docs/how_to_byo_mqtt_client.md)).

## Getting Help

To get help, or to post a suggestion or comment, please file a
[GitHub issue](https://github.com/Azure/azure-iot-sdk/issues/new).

## Contributing

See [Contributing](../README.md#contributing).

### Reporting Security Issues

Please do not report security vulnerabilities through public GitHub issues. See
[SECURITY.md](../SECURITY.md).

### License

Licensed under the [MIT](../LICENSE) license.
