# Unified twin sample

Keeps a device's copy of its twin in sync with an IoT Hub that uses either MQTTv3 or MQTTv5, and persists that copy to
disk so that it survives restarts. The sample:

- Applies each desired properties update to its local copy, then acknowledges it by reporting the desired version it
  applied (`appliedDesiredVersion`).
- Reports `lastStartedAt` each time it starts.
- Saves the twin to `twin-{deviceId}.json` next to the sample's binaries, and restores it on the next run.

The application code is the same whichever protocol the IoT Hub uses: the SDK orders desired updates, holds and
combines reported properties patches, and re-sends them across reconnects. See [MQTTv3 differences](#mqttv3-differences)
for how the guarantees differ.

## Prerequisites

- The .NET 10 SDK.
- Run [SetupSampleDevice](../../SetupSampleDevice/) as described in the [samples README](../../README.md)
  to create an X.509 enrollment and save the sample credentials.

## Run

From the `dotnet\samples` directory:

```powershell
dotnet run --project Unified\TwinClientSample
```

The sample runs until you press Ctrl+C or its 10-minute timeout expires, then prints the persisted twin.

To see persistence at work:

1. Run the sample, update the device's desired properties from the service side, and watch the device apply them.
2. Stop the sample and update the desired properties again.
3. Run the sample again. The device starts from the twin it persisted, so the SDK only raises the desired properties,
   because they changed while the device was offline.

Delete `twin-{deviceId}.json` to start over. The device then holds no versions, so the SDK raises the whole twin.

## Persisted twin

The SDK keeps the device's copy of its twin as a `TwinState`, but doesn't persist it. The sample saves each snapshot
raised by `TwinClient.TwinStateChanged`, and passes the saved one to the `TwinClient` constructor on the next run. See
the [MQTTv5 twin sample](../../MQTTv5/TwinClientSample/README.md#persisted-twin) for its fields.

## Best practices demonstrated

These are the same as in the [MQTTv5 twin sample](../../MQTTv5/TwinClientSample/README.md#best-practices-demonstrated):

- **Set handlers before connecting**, since the twin may be raised as soon as the device connects.
- **Opt into desired properties updates.** `ConnectionClientOptions.ReceiveDesiredPropertyUpdates` defaults to false,
  in which case IoT hubs that use MQTTv5 send no desired properties updates while the device is connected (the SDK
  only fetches changed desired properties upon connecting). This sample sets it to true. IoT hubs that use MQTTv3
  always send them.
- **Rely on the SDK for ordering.** `DesiredPatchReceived` is only raised for the next desired version. If the SDK
  detects a missed update, it fetches the desired properties and raises `TwinSnapshotReceived` instead.
- **Don't block event handlers.** Handlers call `EnqueueReportedPropertiesUpdate` rather than awaiting
  `UpdateReportedPropertiesAsync`, and outcomes are logged from `ReportedPatchCompleted`.
- **Update reported properties whether or not the device is connected.** The SDK holds patches, in order, and sends
  them once the device has connected and synchronized its twin.
- **Expect patches to be combined.** Patches queued while one is in flight, or while the device isn't connected, are
  combined into one JSON merge patch, so `ReportedPatchCompleted` is raised once per send.

## MQTTv3 differences

MQTTv3 IoT Hubs lack some of the twin features that MQTTv5 IoT Hubs have, so the SDK makes up for them on the device:

- **The SDK gets the full twin upon each connection.** MQTTv3 IoT Hubs can't make reported properties patches
  conditional on their version, so the SDK gets the full twin each time the device connects, and raises `TwinSnapshotReceived` with
  the sections whose versions differ from the device's. Reported properties patches wait for that response, which
  adds a round trip before they are sent, and the whole twin is transferred on each connection.
- **Reported properties patches are at-least-once.** MQTTv3 IoT Hubs can't apply a patch conditionally, so if the
  response to a patch is lost (for example, because the connection dropped), the SDK sends it again and IoT Hub may
  apply it twice. Applying the same merge patch twice leaves the same reported properties, but the reported version
  advances twice. The SDK picks up the resulting reported properties on the next connection.
- **Twin requests use QoS 0.** If IoT Hub doesn't respond, the SDK re-sends the request after a defensive timeout of
  5 to 15 minutes. If IoT Hub throttles or fails the get twin request made upon connecting, reported properties
  patches wait until it is re-sent.
