// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Devices;
using Microsoft.Azure.Iot.Device.MQTTnetAdapter;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.MQTTv5.CustomTopics;
using Microsoft.Azure.Iot.Device.MQTTv5.Telemetry;
using Microsoft.Azure.Iot.Device.Models.Telemetry;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.MqttNetAdapter;
using Microsoft.Azure.Iot.Device.Retry;
using System.Text;
using Xunit;
using ConnectionClientOptions = Microsoft.Azure.Iot.Device.MQTTv5.Models.ConnectionClientOptions;

namespace Microsoft.Azure.Iot.Device.IntegrationTests.MQTTv5
{
    /// <summary>
    /// Mirrors the C SDK's e2e_mqttv5_custom_topic suite. The MQTTv5 hub must have the custom topic templates
    /// e2e/{deviceId}/# and e2e/shared/#. Unlike the C suite, these tests check IoT hub's PUBACK and the health of the
    /// connection only; they do not read routed messages from the hub's events endpoint.
    /// </summary>
    [Trait(Setup.HubTrait, Setup.MQTTv5HubTraitValue)]
    public class CustomTopicsClientIntegrationTests
    {
        private const string DeviceTopicPrefix = "e2e/" + IConnectionClient.DeviceIdPlaceholder;

        // Baseline: telemetry over the same connection is accepted, so a custom topic failure below is about custom
        // topics, not the environment.
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task BaselineTelemetryIsAccepted()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();

            // Not 'using': disposing it the default way would dispose the shared connection client before the device disconnects it.
            TelemetryClient telemetryClient = new(device.Context.ConnectionClient);
            try
            {
                await telemetryClient.SendTelemetryAsync(
                    new DeviceToCloudTelemetry { Payload = CreatePayload("tm") },
                    TestContext.Current.CancellationToken);
            }
            finally
            {
                telemetryClient.Dispose(disposing: false);
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task Qos1ToADeviceTemplateIsAccepted()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();

            MqttPublishAck puback = await device.PublishAsync($"{DeviceTopicPrefix}/telemetry", MqttQualityOfServiceLevel.AtLeastOnce);

            AssertAccepted(puback);
        }

        // IoT hub does not acknowledge QoS 0, so this only checks that the publish is sent and the connection survives it.
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task Qos0ToASharedTemplateIsSent()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            int drops = device.HubDrops;

            MqttPublishAck puback = await device.PublishAsync("e2e/shared/alerts", MqttQualityOfServiceLevel.AtMostOnce);

            AssertAccepted(puback);
            AssertAccepted(await device.PublishAsync($"{DeviceTopicPrefix}/after-qos0", MqttQualityOfServiceLevel.AtLeastOnce));
            Assert.Equal(drops, device.HubDrops);
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task ATopicNoTemplateAllowsIsRefused()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            int drops = device.HubDrops;

            MqttPublishAck puback = await device.PublishAsync("e2e-unlisted/telemetry", MqttQualityOfServiceLevel.AtLeastOnce);

            AssertRefused(puback);
            await device.AssertConnectionUsableAfterRefusalAsync(drops);
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task AnotherDeviceIdIsRefused()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            int drops = device.HubDrops;

            MqttPublishAck puback = await device.PublishAsync(
                $"e2e/not-{IConnectionClient.DeviceIdPlaceholder}/telemetry", MqttQualityOfServiceLevel.AtLeastOnce);

            AssertRefused(puback);
            await device.AssertConnectionUsableAfterRefusalAsync(drops);
        }

        // A refusal leaves the connection usable.
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task PublishingContinuesAfterARefusal()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            int drops = device.HubDrops;

            AssertRefused(await device.PublishAsync("e2e-unlisted/telemetry", MqttQualityOfServiceLevel.AtLeastOnce));
            AssertRefused(await device.PublishAsync(
                $"e2e/not-{IConnectionClient.DeviceIdPlaceholder}/telemetry", MqttQualityOfServiceLevel.AtLeastOnce));

            await device.AssertConnectionUsableAfterRefusalAsync(drops);
        }

        // "{deviceId}" resolves to the hub-assigned device ID (which need not equal the registration ID), and IoT hub
        // accepts the result just as it accepts that device ID written into the topic directly.
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task DeviceIdPlaceholderAndConcreteDeviceIdAreAccepted()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            string deviceId = device.CurrentDeviceId;

            AssertAccepted(await device.PublishAsync($"{DeviceTopicPrefix}/fmt/a-b_c.0", MqttQualityOfServiceLevel.AtLeastOnce));
            AssertAccepted(await device.PublishAsync($"e2e/{deviceId}/fmt/a-b_c.0", MqttQualityOfServiceLevel.AtLeastOnce));
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TopicAtMaxLengthIsAccepted()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            string topic = MakeTopicOfLength(device.CurrentDeviceId, CustomTopicsClient.MaxTopicLength);

            AssertAccepted(await device.PublishAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce));
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TopicAtMaxLevelsIsAccepted()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            string topic = MakeTopicOfLevels(device.CurrentDeviceId, CustomTopicsClient.MaxTopicLevels);

            AssertAccepted(await device.PublishAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce));
        }

        // One byte or one level past the limit is refused by the client without sending anything; the connection stays usable.
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TopicPastLimitsIsRejectedLocally()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            int drops = device.HubDrops;
            string deviceId = device.CurrentDeviceId;

            await Assert.ThrowsAsync<ArgumentException>(() => device.PublishAsync(
                MakeTopicOfLength(deviceId, CustomTopicsClient.MaxTopicLength + 1), MqttQualityOfServiceLevel.AtLeastOnce));
            await Assert.ThrowsAsync<ArgumentException>(() => device.PublishAsync(
                MakeTopicOfLevels(deviceId, CustomTopicsClient.MaxTopicLevels + 1), MqttQualityOfServiceLevel.AtLeastOnce));

            AssertAccepted(await device.PublishAsync($"{DeviceTopicPrefix}/after-limits", MqttQualityOfServiceLevel.AtLeastOnce));
            Assert.Equal(drops, device.HubDrops);
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task UserPropertiesAreAccepted()
        {
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();

            MqttPublishAck puback = await device.PublishAsync(
                $"{DeviceTopicPrefix}/props",
                MqttQualityOfServiceLevel.AtLeastOnce,
                publish =>
                {
                    publish.AddUserProperty("color", "blue");
                    publish.AddUserProperty("with space", "a value with spaces");
                    publish.AddUserProperty("reserved", "a/b+c#d?e=f&g");
                    publish.AddUserProperty("empty", "");
                    publish.AddUserProperty("e2e", "repeated");
                });

            AssertAccepted(puback);
        }

        // After a re-provision, a topic with the placeholder resolves to the newly assigned device ID and is accepted. The
        // enrollment fixes the device ID, so DPS assigns the same one; the unit tests cover a change.
        [Fact(Timeout = Setup.TestTimeoutMilliseconds + Setup.DeviceConnectionTimeoutMilliseconds)]
        public async Task ATopicSentAfterAReprovisionIsAccepted()
        {
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;
            await using CustomTopicsTestDevice device = await CustomTopicsTestDevice.CreateAsync();
            ConnectionClient connectionClient = device.Context.ConnectionClient;
            ConnectionContext initialContext = connectionClient.GetCurrentConnectionContext()!;

            await connectionClient.DisconnectAsync(null, cancellationToken);

            await Assert.ThrowsAsync<NotSupportedException>(() => device.PublishAsync(
                $"{DeviceTopicPrefix}/reprovisioned", MqttQualityOfServiceLevel.AtLeastOnce));

            ConnectionContext reprovisionedContext = await Setup.RetryAroundAuthorizationAsync<ConnectionContext>(
                () => connectionClient.ProvisionAndConnectAsync(
                    Setup.CreateProvisioningSettings(testAgainstClassicHub: false),
                    device.Context.AuthenticationProvider,
                    forceProvisioning: true,
                    cancellationToken: cancellationToken),
                cancellationToken);

            Assert.NotSame(initialContext, reprovisionedContext);
            Assert.Equal(IotHubConnectionType.Mqttv5, reprovisionedContext.ConnectionProfile);

            AssertAccepted(await device.PublishAsync($"{DeviceTopicPrefix}/reprovisioned", MqttQualityOfServiceLevel.AtLeastOnce));
            AssertAccepted(await device.PublishAsync(
                $"e2e/{reprovisionedContext.DeviceId}/reprovisioned", MqttQualityOfServiceLevel.AtLeastOnce));
        }

        [Fact(Timeout = 2 * Setup.TestTimeoutMilliseconds, Skip = "Need test infrastructure to authorize these test custom topics")]
        public async Task TestCustomTopicSubscriptionSurvivesReprovisioningAfterDeviceDeleted()
        {
            // In this test, a device subscribes to a custom topic, then the test deletes that device from the IoT hub's
            // registry. That drops the device's connection and every reconnect attempt fails until the device falls back to
            // DPS and re-provisions. Hub connections never resume a previous MQTT session, so the subscription only survives
            // if the SDK re-subscribes to it as part of re-establishing the device's presence. A second device then publishes
            // to the custom topic, and the recovered device should still receive it.
            CancellationToken cancellationToken = TestContext.Current.CancellationToken;

            // Give the device a fast reconnect cadence and a low re-provision threshold so that, once it can no longer
            // reach its assigned hub, it falls back to DPS well within this test's time budget.
            ConnectionClientOptions receiverOptions = new()
            {
                ConnectionRetryPolicy = new ExponentialBackoffRetryPolicy(uint.MaxValue, TimeSpan.FromSeconds(1), maxHubConnectAttemptsBeforeReprovision: 3),
                ConnectionAttemptTimeout = TimeSpan.FromSeconds(5),
            };

            MQTTv5DeviceTestContext receiverContext = await Setup.CreateConnectedMQTTv5ConnectionClientAsync(null, receiverOptions, cancellationToken: cancellationToken);
            MQTTv5DeviceTestContext? senderContext = null;
            CustomTopicsClient receiverCustomTopicsClient = new(receiverContext.ConnectionClient);
            CustomTopicsClient? senderCustomTopicsClient = null;

            try
            {
                using RegistryManager registryManager = Setup.GetMQTTv5IotHubRegistryManager();

                // This test device provisioned from an individual enrollment whose registration id is also the id it is
                // assigned in the hub, so it keeps the same device id after re-provisioning.
                string receiverDeviceId = receiverContext.DeviceId;

                string expectedPayload = Guid.NewGuid().ToString();
                var publishReceived = new TaskCompletionSource<MqttPublish>(TaskCreationOptions.RunContinuationsAsynchronously);
                receiverCustomTopicsClient.CustomTopicPublishReceivedAsync += args =>
                {
                    if (args.Publish.Payload != null && Encoding.UTF8.GetString(args.Publish.Payload) == expectedPayload)
                    {
                        publishReceived.TrySetResult(args.Publish);
                    }

                    return Task.CompletedTask;
                };

                MqttClientSubscribeReasonCode subackReasonCode = await receiverCustomTopicsClient.SubscribeAsync(
                    $"customtopicstest/{IConnectionClient.DeviceIdPlaceholder}",
                    MqttQualityOfServiceLevel.AtLeastOnce,
                    cancellationToken);
                Assert.True(
                    subackReasonCode == MqttClientSubscribeReasonCode.GrantedQoS0 || subackReasonCode == MqttClientSubscribeReasonCode.GrantedQoS1,
                    $"IoT hub did not grant the custom topic subscription. Reason code: {subackReasonCode}");

                // The device provisioned and connected, so it should be present in the hub's device registry.
                Assert.True(
                    await Setup.WaitUntilAsync(() => Setup.DeviceExistsAsync(registryManager, receiverDeviceId, cancellationToken), TimeSpan.FromSeconds(10), cancellationToken),
                    "The test device was never registered in the IoT hub after provisioning.");

                // Deleting the device from the registry drops its connection and makes every subsequent reconnect attempt
                // fail, which should eventually push the device back to DPS to re-provision.
                await registryManager.RemoveDeviceAsync(receiverDeviceId, cancellationToken);

                // Re-provisioning re-registers the device in the hub's registry, so its reappearance is the signal that the
                // device recovered by re-provisioning rather than just reconnecting to the hub it had been removed from.
                Assert.True(
                    await Setup.WaitUntilAsync(() => Setup.DeviceExistsAsync(registryManager, receiverDeviceId, cancellationToken), TimeSpan.FromSeconds(45), cancellationToken),
                    "The device did not re-provision and reappear in the IoT hub registry after being deleted.");

                // Wait for the device's presence to be fully re-established. Operations wait on the device presence flow
                // when the client is not yet connected, and that flow is where custom topic subscriptions are re-sent, so a
                // successful publish from the recovered device means its custom topic subscription has been re-sent too.
                MqttPublishAck receiverPublishAck = await receiverCustomTopicsClient.PublishAsync(
                    new MqttPublish()
                    {
                        Topic = $"customtopicstest/{IConnectionClient.DeviceIdPlaceholder}/presence",
                        Payload = Encoding.UTF8.GetBytes("presence check"),
                        QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                    },
                    cancellationToken);
                Assert.True(
                    receiverPublishAck.ReasonCode == MqttPublishAckReasonCode.Success || receiverPublishAck.ReasonCode == MqttPublishAckReasonCode.NoMatchingSubscribers,
                    $"The recovered device failed to publish. Reason code: {receiverPublishAck.ReasonCode}");

                // Publish to the receiving device's custom topic from a completely separate device identity (its own device
                // id, certificate and DPS enrollment) so that the receiving device can only get this traffic through its
                // re-established subscription.
                senderContext = await Setup.CreateConnectedMQTTv5ConnectionClientAsync(null, null, cancellationToken: cancellationToken);
                Assert.NotEqual(receiverDeviceId, senderContext.DeviceId);
                senderCustomTopicsClient = new(senderContext.ConnectionClient);

                MqttPublishAck senderPublishAck = await senderCustomTopicsClient.PublishAsync(
                    new MqttPublish()
                    {
                        Topic = $"customtopicstest/{receiverDeviceId}",
                        Payload = Encoding.UTF8.GetBytes(expectedPayload),
                        QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                    },
                    cancellationToken);
                Assert.Equal(MqttPublishAckReasonCode.Success, senderPublishAck.ReasonCode);

                MqttPublish receivedPublish = await publishReceived.Task.WaitAsync(TimeSpan.FromSeconds(30), cancellationToken);
                Assert.Equal($"customtopicstest/{receiverDeviceId}", receivedPublish.Topic);
            }
            finally
            {
                // Dispose the device contexts before any feature clients so that the test device identities can be cleaned
                // up and the MQTT clients disconnected gracefully.
                await receiverContext.DisposeAsync();
                if (senderContext != null)
                {
                    await senderContext.DisposeAsync();
                }

                receiverCustomTopicsClient.Dispose(false);
                senderCustomTopicsClient?.Dispose(false);
            }
        }

        private static void AssertAccepted(MqttPublishAck puback)
        {
            Assert.True(
                puback.ReasonCode == MqttPublishAckReasonCode.Success,
                $"Expected the publish to be accepted, but it was refused with {puback.ReasonCode} (\"{puback.ReasonString}\").");
        }

        // Every refusal IoT hub reports for a topic the device may not publish to is NotAuthorized (0x87).
        private static void AssertRefused(MqttPublishAck puback)
        {
            Assert.Equal(MqttPublishAckReasonCode.NotAuthorized, puback.ReasonCode);
        }

        // Unique per run, since the events endpoint is shared by concurrent runs.
        private static byte[] CreatePayload(string tag)
        {
            return Encoding.UTF8.GetBytes($"{{\"marker\":\"{tag}-{Guid.NewGuid()}\"}}");
        }

        // e2e/<device ID>/len/ padded with 'x' to exactly length bytes.
        private static string MakeTopicOfLength(string deviceId, int length)
        {
            string prefix = $"e2e/{deviceId}/len/";
            Assert.True(Encoding.UTF8.GetByteCount(prefix) < length);
            return prefix + new string('x', length - Encoding.UTF8.GetByteCount(prefix));
        }

        // e2e/<device ID>/l2/l3/... with exactly levels levels.
        private static string MakeTopicOfLevels(string deviceId, int levels)
        {
            StringBuilder topic = new($"e2e/{deviceId}");
            for (int level = 2; level < levels; level++)
            {
                topic.Append("/l").Append(level);
            }

            Assert.Equal(levels, topic.ToString().Split('/').Length);
            return topic.ToString();
        }

        private sealed class CustomTopicsTestDevice : IAsyncDisposable
        {
            // How long after a refused publish IoT hub may still close the connection.
            private static readonly TimeSpan RefusalConnectionLossDelay = TimeSpan.FromSeconds(3);

            private readonly object _connectionStateLock = new();
            private readonly MqttNetClient _mqttClient;
            private int _hubDrops;

            // Whether a connection is up whose loss has not been counted yet.
            private bool _isConnectionUp = true;

            private CustomTopicsTestDevice(MQTTv5DeviceTestContext context, MqttNetClient mqttClient)
            {
                Context = context;
                Client = new CustomTopicsClient(context.ConnectionClient);
                _mqttClient = mqttClient;

                // MQTTnet may raise a lost connection's disconnect callback late, even after the next connection is up, or
                // spuriously. Count each loss once: at its callback if the client is still disconnected, otherwise when
                // the next connection comes up.
                mqttClient.ConnectedAsync += _ =>
                {
                    lock (_connectionStateLock)
                    {
                        if (_isConnectionUp)
                        {
                            _hubDrops++;
                        }

                        _isConnectionUp = true;
                    }

                    return Task.CompletedTask;
                };
                mqttClient.DisconnectedAsync += _ =>
                {
                    lock (_connectionStateLock)
                    {
                        if (_isConnectionUp && !mqttClient.IsConnected())
                        {
                            _hubDrops++;
                            _isConnectionUp = false;
                        }
                    }

                    return Task.CompletedTask;
                };
            }

            public MQTTv5DeviceTestContext Context { get; }

            public CustomTopicsClient Client { get; }

            // Times the connection to IoT hub was lost after the device connected.
            public int HubDrops
            {
                get
                {
                    lock (_connectionStateLock)
                    {
                        return _hubDrops;
                    }
                }
            }

            public string CurrentDeviceId => Context.ConnectionClient.GetCurrentConnectionContext()!.DeviceId;

            public static async Task<CustomTopicsTestDevice> CreateAsync()
            {
                MqttNetClient mqttClient = new();
                MQTTv5DeviceTestContext context = await Setup.CreateConnectedMQTTv5ConnectionClientAsync(
                    null, new ConnectionClientOptions { MqttClient = mqttClient }, cancellationToken: TestContext.Current.CancellationToken);
                return new CustomTopicsTestDevice(context, mqttClient);
            }

            public Task<MqttPublishAck> PublishAsync(string topic, MqttQualityOfServiceLevel qos, Action<MqttPublish>? configure = null)
            {
                MqttPublish publish = new()
                {
                    Topic = topic,
                    Payload = CreatePayload("ct"),
                    QualityOfServiceLevel = qos,
                    ContentType = "application/json",
                };
                publish.AddUserProperty("e2e", "custom-topic");
                configure?.Invoke(publish);
                return Client.PublishAsync(publish, TestContext.Current.CancellationToken);
            }

            /// <summary>
            /// Assert that the connection is usable after a refused publish: a publish to an allowed topic is accepted and
            /// the connection was not lost since <paramref name="dropsBefore"/>. IoT hub sometimes closes the connection about
            /// a second after a refusal, so one loss is tolerated, but only if the device reconnects and a publish sent after
            /// the loss is accepted.
            /// </summary>
            public async Task AssertConnectionUsableAfterRefusalAsync(int dropsBefore)
            {
                // Give such a loss time to be observed, so that the recovery below is checked rather than raced.
                await Task.Delay(RefusalConnectionLossDelay, TestContext.Current.CancellationToken);

                AssertAccepted(await PublishAsync($"{DeviceTopicPrefix}/after-refusal", MqttQualityOfServiceLevel.AtLeastOnce));
                int drops = HubDrops;
                Assert.InRange(drops, dropsBefore, dropsBefore + 1);
                if (drops == dropsBefore)
                {
                    return;
                }

                // Publishes wait out a reconnection, so one accepted after the loss was counted went over the new connection.
                AssertAccepted(await PublishAsync($"{DeviceTopicPrefix}/after-reconnection", MqttQualityOfServiceLevel.AtLeastOnce));
                Assert.True(_mqttClient.IsConnected(), "The device is not connected after the publish that followed the reconnection.");
                Assert.Equal(drops, HubDrops);
            }

            // Dispose the device context before the feature client so that the device identity is cleaned up and the
            // MQTT client disconnected gracefully.
            public async ValueTask DisposeAsync()
            {
                try
                {
                    await Context.DisposeAsync();
                }
                finally
                {
                    Client.Dispose(disposing: false);
                }
            }
        }
    }
}
