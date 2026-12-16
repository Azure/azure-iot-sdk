// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.MQTTv5.Twin;
using Microsoft.Azure.Iot.Device.IntegrationTests.MQTTv5;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Models.Twin;
using System.Text.Json.Nodes;
using System.Threading.Channels;
using Xunit;
using Microsoft.Azure.Devices;
using ServiceTwin = Microsoft.Azure.Devices.Shared.Twin;

namespace Microsoft.Azure.Iot.Device.IntegrationTests.MQTTv5
{
    [Trait(Setup.HubTrait, Setup.MQTTv5HubTraitValue)]
    public class TwinClientIntegrationTests
    {
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TestTwin()
        {
            DeviceTwin initialTwin = new()
            {
                Desired = new JsonObject(),
                DesiredVersion = 5,
            };

            string expectedInitialDesiredPropertyKey = Guid.NewGuid().ToString();
            string expectedInitialDesiredPropertyValue = Guid.NewGuid().ToString();
            initialTwin.Desired[expectedInitialDesiredPropertyKey] = expectedInitialDesiredPropertyValue;

            // Want to defer connecting until TwinClient is set up to consume the desired properties it gets upon connecting
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateProvisionableMQTTv5DeviceAsync(initialTwin, DesiredUpdatesOptions(), TestContext.Current.CancellationToken);

            try
            {
                string deviceId = testDeviceContext.DeviceId;

                RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();

                ProvisioningSettings provisioningSettings = Setup.CreateProvisioningSettings(testAgainstClassicHub: false);

                TwinClient twinClient = new(testDeviceContext.ConnectionClient);
                TaskCompletionSource<TwinSnapshotReceivedEventArgs> twinSnapshotTcs = new();
                twinClient.TwinSnapshotReceived += (args) =>
                {
                    twinSnapshotTcs.TrySetResult(args);
                };

                TaskCompletionSource<DesiredPatchReceivedEventArgs> onDesiredPropertiesUpdateReceived = new();
                int desiredPatchesReceived = 0;
                twinClient.DesiredPatchReceived += (args) =>
                {
                    desiredPatchesReceived++;
                    onDesiredPropertiesUpdateReceived.TrySetResult(args);
                };

                ConnectionContext connectionContext = await Setup.RetryAroundAuthorizationAsync<ConnectionContext>(
                    async () => await testDeviceContext.ConnectionClient.ProvisionAndConnectAsync(provisioningSettings, testDeviceContext.AuthenticationProvider, cancellationToken: TestContext.Current.CancellationToken),
                    TestContext.Current.CancellationToken);

                try
                {
                    var twinSnapshotArgs = await twinSnapshotTcs.Task.WaitAsync(TestContext.Current.CancellationToken);
                    Assert.NotNull(twinSnapshotArgs.Desired);
                    Assert.True(twinSnapshotArgs.Desired.Properties.ContainsKey(expectedInitialDesiredPropertyKey));
                    Assert.Equal(expectedInitialDesiredPropertyValue, twinSnapshotArgs.Desired.Properties[expectedInitialDesiredPropertyKey]!.GetValue<string>());
                }
                catch (TimeoutException)
                {
                    Assert.Fail("Timed out waiting for the desired properties to be received upon connecting");
                }

                var getTwinResponse = await twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
                Assert.NotNull(getTwinResponse.Desired);
                Assert.NotNull(getTwinResponse.Reported);
                Assert.True(getTwinResponse.Desired.ContainsKey(expectedInitialDesiredPropertyKey));
                Assert.Equal(expectedInitialDesiredPropertyValue, (string)getTwinResponse.Desired[expectedInitialDesiredPropertyKey]!);
                Assert.Empty(getTwinResponse.Reported);

                string expectedDesiredPropertyKey = Guid.NewGuid().ToString();
                string expectedDesiredPropertyValue = Guid.NewGuid().ToString();

                var twin = await registryManager.GetTwinAsync(deviceId, TestContext.Current.CancellationToken);

                twin.Properties.Desired[expectedDesiredPropertyKey] = expectedDesiredPropertyValue;
                await registryManager.UpdateTwinAsync(deviceId, twin, twin.ETag, TestContext.Current.CancellationToken);

                DesiredPatchReceivedEventArgs receivedDesiredPropertyUpdate = await onDesiredPropertiesUpdateReceived.Task.WaitAsync(TestContext.Current.CancellationToken);
                Assert.True(receivedDesiredPropertyUpdate.DesiredProperties.ContainsKey(expectedDesiredPropertyKey));
                Assert.Equal(expectedDesiredPropertyValue, (string)receivedDesiredPropertyUpdate.DesiredProperties[expectedDesiredPropertyKey]!);

                // Get the twin again from the device side, this time looking for the updated desired property
                getTwinResponse = await twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
                Assert.True(getTwinResponse.Desired!.ContainsKey(expectedDesiredPropertyKey));
                Assert.Equal(expectedDesiredPropertyValue, (string)getTwinResponse.Desired[expectedDesiredPropertyKey]!);

                string expectedReportedPropertyKey = Guid.NewGuid().ToString();
                string expectedReportedPropertyValue = Guid.NewGuid().ToString();

                getTwinResponse.Reported![expectedReportedPropertyKey] = expectedReportedPropertyValue;
                ReportedPatchRequest reportedPatchRequest = new()
                {
                    ReportedProperties = new JsonObject(),
                };

                reportedPatchRequest.ReportedProperties[expectedReportedPropertyKey] = expectedReportedPropertyValue;

                var updateReportedPropertiesResponse = await twinClient.UpdateReportedPropertiesAsync(reportedPatchRequest, TestContext.Current.CancellationToken);
                Assert.Equal(Result.Ok, updateReportedPropertiesResponse.Result);
                Assert.Equal((ulong)2, updateReportedPropertiesResponse.Version);

                // Check that only one desired property patch was received during this test
                Assert.Equal(1, desiredPatchesReceived);

                // Check from the service side that the reported properties were received
                twin = await registryManager.GetTwinAsync(deviceId, TestContext.Current.CancellationToken);
                Assert.True(twin.Properties.Reported.Contains(expectedReportedPropertyKey));
                Assert.Equal(expectedReportedPropertyValue, (string)twin.Properties.Reported[expectedReportedPropertyKey]);
            }
            finally
            {
                await testDeviceContext.DisposeAsync(); // Dispose this before any feature clients so that the test device identity can be cleaned up and the MQTT client disconnected gracefully
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TestIfNotMatchFiltering()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateConnectedMQTTv5ConnectionClientAsync(null, cancellationToken: cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient);
            await using (testDeviceContext)
            {
                DeviceTwin full = await twinClient.GetTwinAsync(cancellationToken: cancellationToken);
                Assert.NotNull(full.Desired);
                Assert.NotNull(full.Reported);
                Assert.True(full.DesiredVersion > 0);
                Assert.True(full.ReportedVersion > 0);

                DeviceTwin unchanged = await twinClient.GetTwinAsync(
                    ifNotMatchDesired: full.DesiredVersion!.Value,
                    ifNotMatchReported: full.ReportedVersion!.Value,
                    cancellationToken: cancellationToken);

                Assert.Null(unchanged.Desired);
                Assert.Null(unchanged.Reported);
                Assert.Equal(full.DesiredVersion, unchanged.DesiredVersion);
                Assert.Equal(full.ReportedVersion, unchanged.ReportedVersion);

                DeviceTwin newer = await twinClient.GetTwinAsync(
                    ifNotMatchDesired: full.DesiredVersion!.Value - 1,
                    ifNotMatchReported: full.ReportedVersion!.Value - 1,
                    cancellationToken: cancellationToken);

                Assert.NotNull(newer.Desired);
                Assert.NotNull(newer.Reported);
                Assert.Equal(full.DesiredVersion, newer.DesiredVersion);
                Assert.Equal(full.ReportedVersion, newer.ReportedVersion);
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TestReportedPatchesAreConditionalOnTrackedVersionAndCombined()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateConnectedMQTTv5ConnectionClientAsync(null, cancellationToken: cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient);
            await using (testDeviceContext)
            {
                // The first patch waits for a GET of IoT hub's version of the reported properties, and each patch is made
                // conditional on the version from that GET or the previous response, so sequential patches are all accepted.
                string propertyName = Guid.NewGuid().ToString();
                var first = await twinClient.UpdateReportedPropertiesAsync(
                    new() { ReportedProperties = new JsonObject { [propertyName] = "first" } }, cancellationToken);
                Assert.Equal(Result.Ok, first.Result);
                Assert.Equal(first.Version, twinClient.AuthoritativeReportedPropertiesVersion);

                var second = await twinClient.UpdateReportedPropertiesAsync(
                    new() { ReportedProperties = new JsonObject { [propertyName] = "second" } }, cancellationToken);
                Assert.Equal(Result.Ok, second.Result);
                Assert.Equal(first.Version + 1, second.Version);

                // Patches made while one is in flight are combined into the next patch, in order.
                string otherPropertyName = Guid.NewGuid().ToString();
                ReportedPatchResponse[] concurrent = await Task.WhenAll(
                    twinClient.UpdateReportedPropertiesAsync(new() { ReportedProperties = new JsonObject { [propertyName] = "third" } }, cancellationToken),
                    twinClient.UpdateReportedPropertiesAsync(new() { ReportedProperties = new JsonObject { [propertyName] = "fourth" } }, cancellationToken),
                    twinClient.UpdateReportedPropertiesAsync(new() { ReportedProperties = new JsonObject { [otherPropertyName] = "other" } }, cancellationToken));
                Assert.All(concurrent, response => Assert.Equal(Result.Ok, response.Result));
                ulong latestVersion = concurrent.Max(response => response.Version);
                Assert.True(latestVersion <= second.Version + 2);
                Assert.Equal(latestVersion, twinClient.AuthoritativeReportedPropertiesVersion);

                DeviceTwin twin = await twinClient.GetTwinAsync(cancellationToken: cancellationToken);
                Assert.NotNull(twin.Reported);
                Assert.Equal("fourth", twin.Reported[propertyName]!.GetValue<string>());
                Assert.Equal("other", twin.Reported[otherPropertyName]!.GetValue<string>());
                Assert.Equal(latestVersion, twin.ReportedVersion);
            }
        }
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TestDesiredPatchesAfterTwinSnapshotAreDeliveredInVersionOrder()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            using RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateProvisionableMQTTv5DeviceAsync(null, DesiredUpdatesOptions(), cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient);
            await using (testDeviceContext)
            {
                TwinEventRecorder events = new(twinClient);
                await ConnectAsync(testDeviceContext, cancellationToken);
                ulong snapshotVersion = (await events.NextAsync<TwinSnapshotReceivedEventArgs>(cancellationToken)).Desired!.PropertiesVersion;

                List<(string Key, string Value)> updates = new();
                for (int i = 0; i < 3; i++)
                {
                    updates.Add(await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken));
                }

                // Each patch is exactly one version newer than the last, so no resync is needed.
                for (int i = 0; i < updates.Count; i++)
                {
                    DesiredPatchReceivedEventArgs patch = await events.NextAsync<DesiredPatchReceivedEventArgs>(cancellationToken);
                    Assert.Equal(snapshotVersion + (ulong)i + 1, patch.DesiredPropertiesVersion);
                    Assert.Equal(updates[i].Value, patch.DesiredProperties[updates[i].Key]!.GetValue<string>());
                }
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TestTwinClientCreatedAfterConnectingGetsDesiredProperties()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            using RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateProvisionableMQTTv5DeviceAsync(null, DesiredUpdatesOptions(), cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient);
            await using (testDeviceContext)
            {
                TwinEventRecorder events = new(twinClient);
                await ConnectAsync(testDeviceContext, cancellationToken);
                ulong snapshotVersion = (await events.NextAsync<TwinSnapshotReceivedEventArgs>(cancellationToken)).Desired!.PropertiesVersion;

                // This twin client is created on an established connection, so it gets the desired properties itself, as it
                // would upon connecting, and then receives the next patch as normal.
                TwinClient lateTwinClient = new(testDeviceContext.ConnectionClient);
                try
                {
                    TwinEventRecorder lateEvents = new(lateTwinClient);

                    TwinSnapshotReceivedEventArgs snapshot = await lateEvents.NextAsync<TwinSnapshotReceivedEventArgs>(cancellationToken);
                    Assert.Null(snapshot.Reported);
                    Assert.NotNull(snapshot.Desired);
                    Assert.Equal(snapshotVersion, snapshot.Desired.PropertiesVersion);

                    (string key, string value) = await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken);

                    DesiredPatchReceivedEventArgs patch = await events.NextAsync<DesiredPatchReceivedEventArgs>(cancellationToken);
                    Assert.Equal(snapshotVersion + 1, patch.DesiredPropertiesVersion);

                    DesiredPatchReceivedEventArgs latePatch = await lateEvents.NextAsync<DesiredPatchReceivedEventArgs>(cancellationToken);
                    Assert.Equal(snapshotVersion + 1, latePatch.DesiredPropertiesVersion);
                    Assert.Equal(value, latePatch.DesiredProperties[key]!.GetValue<string>());
                }
                finally
                {
                    // Don't dispose the shared connection client along with this twin client.
                    lateTwinClient.Dispose(false);
                }
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds + Setup.DeviceConnectionTimeoutMilliseconds)]
        public async Task TestReconnectAfterMissingDesiredUpdateDeliversNewerSnapshot()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            using RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateProvisionableMQTTv5DeviceAsync(null, DesiredUpdatesOptions(), cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient);
            await using (testDeviceContext)
            {
                TwinEventRecorder events = new(twinClient);
                await ConnectAsync(testDeviceContext, cancellationToken);
                ulong snapshotVersion = (await events.NextAsync<TwinSnapshotReceivedEventArgs>(cancellationToken)).Desired!.PropertiesVersion;

                await testDeviceContext.ConnectionClient.DisconnectAsync(null, cancellationToken);
                (string missedKey, string missedValue) = await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken);
                await ConnectAsync(testDeviceContext, cancellationToken);

                TwinSnapshotReceivedEventArgs twinSnapshot = await events.NextAsync<TwinSnapshotReceivedEventArgs>(cancellationToken);
                Assert.NotNull(twinSnapshot.Desired);
                Assert.Equal(snapshotVersion + 1, twinSnapshot.Desired.PropertiesVersion);
                Assert.Equal(missedValue, twinSnapshot.Desired.Properties[missedKey]!.GetValue<string>());

                (string key, string value) = await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken);

                DesiredPatchReceivedEventArgs patch = await events.NextAsync<DesiredPatchReceivedEventArgs>(cancellationToken);
                Assert.Equal(snapshotVersion + 2, patch.DesiredPropertiesVersion);
                Assert.Equal(value, patch.DesiredProperties[key]!.GetValue<string>());
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds + Setup.DeviceConnectionTimeoutMilliseconds)]
        public async Task TestReconnectWithUnchangedDesiredPropertiesRaisesNoSnapshot()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            using RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateProvisionableMQTTv5DeviceAsync(null, DesiredUpdatesOptions(), cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient);
            await using (testDeviceContext)
            {
                TwinEventRecorder events = new(twinClient);
                await ConnectAsync(testDeviceContext, cancellationToken);
                TwinSnapshotReceivedEventArgs firstSnapshot = await events.NextAsync<TwinSnapshotReceivedEventArgs>(cancellationToken);
                ulong snapshotVersion = firstSnapshot.Desired!.PropertiesVersion;

                await testDeviceContext.ConnectionClient.DisconnectAsync(null, cancellationToken);
                await ConnectAsync(testDeviceContext, cancellationToken);

                // Upon reconnecting, the twin client gets the desired properties again, and finds that IoT hub has the same ones.
                Assert.Equal(snapshotVersion, await WaitForAuthoritativeDesiredVersionAsync(twinClient, cancellationToken));

                // Since the desired properties didn't change, no snapshot is raised, so the next event is the next patch.
                (string key, string value) = await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken);

                DesiredPatchReceivedEventArgs patch = await events.NextAsync<DesiredPatchReceivedEventArgs>(cancellationToken);
                Assert.Equal(snapshotVersion + 1, patch.DesiredPropertiesVersion);
                Assert.Equal(value, patch.DesiredProperties[key]!.GetValue<string>());
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TestRestoredDesiredVersionNewerThanHubResyncsDesiredProperties()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            using RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateProvisionableMQTTv5DeviceAsync(
                null,
                DesiredUpdatesOptions(),
                cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient, new TwinState() { DesiredVersion = 1000 });
            await using (testDeviceContext)
            {
                TwinEventRecorder events = new(twinClient);
                await ConnectAsync(testDeviceContext, cancellationToken);

                // The desired properties GET upon connecting reveals that the restored version is not valid, so the client adopts
                // IoT hub's desired properties instead.
                TwinSnapshotSection? desired;
                do
                {
                    desired = (await events.NextAsync<TwinSnapshotReceivedEventArgs>(cancellationToken)).Desired;
                }
                while (desired == null);

                Assert.Equal(twinClient.AuthoritativeDesiredPropertiesVersion, desired.PropertiesVersion);

                (string key, string value) = await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken);

                DesiredPatchReceivedEventArgs patch = await events.NextAsync<DesiredPatchReceivedEventArgs>(cancellationToken);
                Assert.Equal(desired.PropertiesVersion + 1, patch.DesiredPropertiesVersion);
                Assert.Equal(value, patch.DesiredProperties[key]!.GetValue<string>());
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds + Setup.DeviceConnectionTimeoutMilliseconds)]
        public async Task TestPullModeGetsNoDesiredPropertiesOnConnectAndReceivesNoPatches()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            using RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();

            string initialKey = Guid.NewGuid().ToString();
            string initialValue = Guid.NewGuid().ToString();
            DeviceTwin initialTwin = new() { Desired = new JsonObject { [initialKey] = initialValue } };

            // The default options don't ask for desired patches (pull mode).
            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateProvisionableMQTTv5DeviceAsync(initialTwin, null, cancellationToken);
            using TwinClient twinClient = new(testDeviceContext.ConnectionClient);
            await using (testDeviceContext)
            {
                TwinEventRecorder events = new(twinClient);
                await ConnectAsync(testDeviceContext, cancellationToken);

                // In pull mode, the twin client doesn't get the desired properties upon connecting, and IoT hub's desired
                // patches are ignored, so no events are raised, even once the desired properties change.
                await AssertNoEventsAsync(events, cancellationToken);
                (string key, string value) = await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken);
                await AssertNoEventsAsync(events, cancellationToken);

                // The changes are visible by getting the twin.
                DeviceTwin twin = await twinClient.GetTwinAsync(cancellationToken: cancellationToken);
                Assert.NotNull(twin.Desired);
                Assert.Equal(initialValue, twin.Desired[initialKey]!.GetValue<string>());
                Assert.Equal(value, twin.Desired[key]!.GetValue<string>());
                Assert.Equal(twin.DesiredVersion, await WaitForAuthoritativeDesiredVersionAsync(twinClient, cancellationToken));

                // Reconnecting doesn't get the desired properties either.
                await UpdateDesiredPropertyAsync(registryManager, testDeviceContext.DeviceId, cancellationToken);
                await testDeviceContext.ConnectionClient.DisconnectAsync(null, cancellationToken);
                await ConnectAsync(testDeviceContext, cancellationToken);
                await AssertNoEventsAsync(events, cancellationToken);
            }
        }

        // Gets the desired properties upon connecting, and receives each desired patch while connected.
        private static Device.MQTTv5.Models.ConnectionClientOptions DesiredUpdatesOptions() => new()
        {
            ReceiveDesiredPropertyUpdates = true,
        };

        private static async Task AssertNoEventsAsync(TwinEventRecorder events, CancellationToken cancellationToken)
        {
            await Assert.ThrowsAnyAsync<OperationCanceledException>(async () =>
            {
                using CancellationTokenSource quietPeriod = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
                quietPeriod.CancelAfter(TimeSpan.FromSeconds(10));
                await events.NextAsync<EventArgs>(quietPeriod.Token);
            });
        }

        private static async Task<ulong> WaitForAuthoritativeDesiredVersionAsync(TwinClient twinClient, CancellationToken cancellationToken)
        {
            // The twin client handles the GET response independently of the connection client, so it may do so slightly later.
            ulong? version;
            while ((version = twinClient.AuthoritativeDesiredPropertiesVersion) == null)
            {
                await Task.Delay(TimeSpan.FromMilliseconds(100), cancellationToken);
            }

            return version.Value;
        }

        private static Task<ConnectionContext> ConnectAsync(MQTTv5DeviceTestContext testDeviceContext, CancellationToken cancellationToken)
        {
            return Setup.RetryAroundAuthorizationAsync<ConnectionContext>(
                () => testDeviceContext.ConnectionClient.ProvisionAndConnectAsync(
                    Setup.CreateProvisioningSettings(testAgainstClassicHub: false), testDeviceContext.AuthenticationProvider, cancellationToken: cancellationToken),
                cancellationToken);
        }

        // Each update increments the desired properties version by one.
        private static async Task<(string Key, string Value)> UpdateDesiredPropertyAsync(RegistryManager registryManager, string deviceId, CancellationToken cancellationToken)
        {
            string key = Guid.NewGuid().ToString();
            string value = Guid.NewGuid().ToString();
            ServiceTwin patch = new();
            patch.Properties.Desired[key] = value;
            await registryManager.UpdateTwinAsync(deviceId, patch, "*", cancellationToken);
            return (key, value);
        }

        // Records the desired patch and twin snapshot events a twin client raises, in the order it raises them.
        private sealed class TwinEventRecorder
        {
            private readonly Channel<EventArgs> _events = Channel.CreateUnbounded<EventArgs>();

            public TwinEventRecorder(TwinClient twinClient)
            {
                twinClient.DesiredPatchReceived += args => _events.Writer.TryWrite(args);
                twinClient.TwinSnapshotReceived += args => _events.Writer.TryWrite(args);
            }

            public async Task<T> NextAsync<T>(CancellationToken cancellationToken) where T : EventArgs
            {
                return Assert.IsType<T>(await _events.Reader.ReadAsync(cancellationToken));
            }
        }
    }
}
