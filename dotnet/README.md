# Azure IoT SDK for .NET

## Contents

This folder contains the source code, tests, and samples for the Azure IoT SDK for .NET

This SDK is intended for use by IoT devices that use Azure IoT Hub and Azure Device Provisioning Service

This SDK does not include any service client code. You can find that [here instead](https://github.com/Azure/azure-iot-sdk-csharp/tree/main/iothub/service)

## NuGet packages

| Package Name                                          | Release Version                                           |
| ---                                                   | ---                                                       |
| Microsoft.Azure.Iot.Device                            | [![NuGet][iothub-device-release]][iothub-device-nuget]    |

## Choose a version

Both releases target **.NET 10.0** and include device connectivity and DPS provisioning in the single
`Microsoft.Azure.Iot.Device` package. They do not include service clients.

| Version | Use when | Samples |
| --- | --- | --- |
| [1.2.0](https://www.nuget.org/packages/Microsoft.Azure.Iot.Device/1.2.0) | Connecting to an MQTTv3 IoT Hub with the Unified API set | [Samples][stable-samples] |
| [2.0.0-preview4](https://www.nuget.org/packages/Microsoft.Azure.Iot.Device/2.0.0-preview4) | Evaluating an MQTTv5 IoT Hub, or using the Unified API set across MQTTv3 and MQTTv5 hubs | [Unified samples][preview-unified-samples], [MQTTv5 samples][preview-mqttv5-samples] |

Pin the package version explicitly:

```shell
dotnet add package Microsoft.Azure.Iot.Device --version 1.2.0
```

For the preview, replace `1.2.0` with `2.0.0-preview4`. The capability matrix below summarizes branch
availability. Release source and sample links are pinned to the commits recorded in the NuGet packages'
repository metadata. Local samples reference the local SDK project; use the pinned source and samples
for published-version details.

## High-level Design notes

Unlike previous incarnations of the Azure IoT Hub and Device Provisioning Service SDKs, this version is designed such that

 - A single ```ConnectionClient``` instance handles all provisioning + connection logic
 - Separate "feature clients" (such as ```TelemetryClient```) use that ```ConnectionClient``` to perform twin/direct methods/telemetry operations

## Capturing logs

See the [logging guide](LOGGING.md) for diagnostic logging configuration, examples, and security considerations.

## MQTTv5 Public Preview Notice

> Please note that all preview APIs are subject to change prior to their formal release

**2.0.0-previewX** versions support connecting to MQTTv5 IoT Hubs, which are also in preview. MQTTv5 hub capabilities are not
available merely by installing the preview package to connect with an MQTTv3 hub.

The preview package includes two API sets:

- **Unified** supports either hub type, selected from the DPS assignment. This API set offers a lowest-common-denominator set of features that are available on both MQTTv3 and MQTTv5 IoT Hubs with some exceptions (see below table)
- **MQTTv5** targets MQTTv5 hubs specifically and offers all features available to MQTTv5 IoT Hubs regardless of availability of that feature on MQTTv3 IoT Hubs.

The `main` branch contains the MQTTv3-only SDK; MQTTv5 implementation and samples live in
`releases/public-preview`. For published-version examples, use the pinned links under
[Choose a version](#choose-a-version), rather than assuming either branch matches a released package.

**Main + preview** means supported in both `main` and `releases/public-preview`. **Preview only**
means supported only in `releases/public-preview`, whose APIs remain subject to change.
**Not supported** means unavailable in either branch, not a delivery commitment.

| Feature | Availability | API / hub limitations |
| --- | --- | --- |
| Device provisioning through DPS | Main + preview | |
| X.509 authentication | Main + preview | |
| Symmetric key / SAS authentication | Main + preview | Unified API with MQTTv3 hubs only |
| MQTTv3 connection to IoT Hub | Main + preview | Unified API only |
| MQTTv5 connection to IoT Hub | Preview only | Unified or MQTTv5 API |
| Device-to-cloud telemetry | Main + preview | |
| Cloud-to-device messages | Main + preview | Unified API with MQTTv3 hubs only |
| Twin GET, reported-property updates, desired-property patches | Main + preview | Opt in to desired-property patches on MQTTv5 hubs |
| Conditional reported-property patches (at most once) | Preview only | Unified or MQTTv5 API with MQTTv5 hubs |
| Direct-method invocation handling | Main + preview | |
| Direct-method concurrency and minimum response timeout options | Preview only | MQTTv5 API with MQTTv5 hubs only |
| Custom-topic publishing | Preview only | MQTTv5 API with MQTTv5 hubs only |
| Custom-topic subscriptions / receiving | Not supported | |
| Certificate issuance through DPS | Main + preview | |
| Certificate signing through IoT Hub | Main + preview | Unified API with MQTTv3 hubs only |
| File-upload SAS URI and completion APIs | Main + preview | Unified API with MQTTv3 hubs only |
| Bring-your-own MQTT client (`IMqttClient`) | Main + preview | |
| Retry, reconnection, and re-provisioning | Main + preview | |
| AMQPS transport | Not supported | |
| HTTPS transport for provisioning / messaging | Not supported | |
| TPM authentication through DPS | Not supported | |
| Software updates via DPS | Not supported | |
| TPM authentication support | Main + preview | *Provision and authenticate with a key held in a TPM through `TpmAuthenticationProvider` and your own `ITpmProvider`. Device Provisioning Service only supports TPM attestation over HTTPS, so the SDK provisions TPM devices over HTTPS. Only works with MQTTv3 IoT Hubs, since TPM authentication uses SAS tokens. See the [TpmAuthenticationSample](./samples/Unified/TpmAuthenticationSample/)

### Capability limitations

- **Custom topics:** `MQTTv5.CustomTopics.CustomTopicsClient.PublishAsync` publishes to application-defined
  topics on an MQTTv5 hub. It does not expose custom-topic subscriptions or receiving. 
  See the [preview4 custom-topic publishing sample][custom-topic-sample].
- **Twins:** On MQTTv5 hubs, desired-property updates are off by default; set
  `ReceiveDesiredPropertyUpdates = true` to receive desired-property patches, in which case the SDK also gets the
  desired properties upon each connection. This option does not change MQTTv3 desired-property patch delivery.
- **Direct methods:** The Unified API handles invocations on either hub type. The MQTTv5 API set's
  `DirectMethodClientOptions` also sets the concurrency limit and the minimum response timeout, past which
  MQTTv5 hubs are told the device is busy or has insufficient time.
- **Certificates:** DPS certificate issuance and IoT Hub certificate signing are separate capabilities.
  Hub-side signing is available only on MQTTv3 hubs.
- **File upload:** `Unified.FileUpload.FileUploadClient` requests an upload SAS URI and reports completion
  over HTTPS for MQTTv3 hubs. File upload operations are not supported on MQTTv5 IoT Hubs currently

[iothub-device-release]: https://img.shields.io/nuget/v/Microsoft.Azure.Iot.Device.svg?style=plastic
[iothub-device-nuget]: https://www.nuget.org/packages/Microsoft.Azure.Iot.Device/
[stable-source]: https://github.com/Azure/azure-iot-sdk/tree/fa63f8e548f217472471cefb97a1cf0908f7f846/dotnet
[stable-samples]: https://github.com/Azure/azure-iot-sdk/tree/fa63f8e548f217472471cefb97a1cf0908f7f846/dotnet/samples/Unified
[preview-source]: https://github.com/Azure/azure-iot-sdk/tree/c2568eae58cd1235ea2e961eb29e77b02dfe70f9/dotnet
[preview-unified-samples]: https://github.com/Azure/azure-iot-sdk/tree/c2568eae58cd1235ea2e961eb29e77b02dfe70f9/dotnet/samples/Unified
[preview-mqttv5-samples]: https://github.com/Azure/azure-iot-sdk/tree/c2568eae58cd1235ea2e961eb29e77b02dfe70f9/dotnet/samples/MQTTv5
[custom-topic-sample]: https://github.com/Azure/azure-iot-sdk/tree/c2568eae58cd1235ea2e961eb29e77b02dfe70f9/dotnet/samples/MQTTv5/CustomTopicSample