// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Authentication;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Retry;
using Xunit;
using Microsoft.Azure.Iot.Device.Unified.Models;

namespace Microsoft.Azure.Iot.Device.UnitTests.MQTTv5
{
    /// <summary>
    /// Tests for recovery and shutdown of the MQTTv5 device presence flow.
    /// </summary>
    /// <remarks>
    /// The device presence flow subscribes to the device topic (there is no birth message). Every failure of that
    /// SUBSCRIBE is expected to tear down the connection with <c>DisconnectAsync(desireReconnection: true)</c>. The
    /// <c>MqttConnectionManager</c> then reconnects on its own and runs the flow again, so a single transient failure is
    /// expected to eventually recover. Because the connection client's <c>ConnectAsync</c> does not complete until device
    /// presence has been established, awaiting it is enough to prove that the client recovered from the injected failure.
    /// </remarks>
    public class DevicePresenceFailureRecoveryTests
    {
        private static ConnectionContext GetMockConnectionContext()
        {
#pragma warning disable SYSLIB0026 // Type or member is obsolete (Mock certificate, don't need to load a real one using typical X509 certificate loader
            return new ConnectionContext()
            {
                AuthenticationProvider = new X509AuthenticationProvider(new System.Security.Cryptography.X509Certificates.X509Certificate2(), null),
                DeviceId = "someDeviceId",
                IotHubHostName = "someHostName",
                ConnectionProfile = IotHubConnectionType.Mqttv5
            };
#pragma warning restore SYSLIB0026 // Type or member is obsolete
        }

        // EnableTwin, EnableDirectMethods and EnableCloudToDeviceMessages only apply to MQTTv3 IoT hubs. MQTTv5 IoT hubs
        // deliver every feature's messages on the one device topic, which is always subscribed to.
        [Theory]
        [InlineData(false, true, true)]
        [InlineData(true, false, true)]
        [InlineData(true, true, false)]
        [InlineData(false, false, false)]
        public async Task UnifiedFeatureOptOutsKeepSharedMqttV5Subscription(
            bool enableTwin, bool enableDirectMethods, bool enableCloudToDeviceMessages)
        {
            using MockConnectionMqttClient mockMqttClient = new();
            ConnectionClientOptions options = new()
            {
                MqttClient = mockMqttClient,
                EnableTwin = enableTwin,
                EnableDirectMethods = enableDirectMethods,
                EnableCloudToDeviceMessages = enableCloudToDeviceMessages,
                ConnectionRetryPolicy = new ExponentialBackoffRetryPolicy(uint.MaxValue, TimeSpan.Zero, useJitter: false),
            };
            using Device.Unified.Connection.ConnectionClient connectionClient = new(options);

            options.EnableTwin = !enableTwin;
            options.EnableDirectMethods = !enableDirectMethods;
            options.EnableCloudToDeviceMessages = !enableCloudToDeviceMessages;

            await connectionClient.ConnectToHubAsync(GetMockConnectionContext(), TestContext.Current.CancellationToken)
                .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            TaskCompletionSource reconnected = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.DevicePresenceFlowCompletedAsync += _ =>
            {
                reconnected.TrySetResult();
                return Task.CompletedTask;
            };
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy)
                .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
            await reconnected.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            MqttSubscribe[] subscribes = mockMqttClient.SentMqttTrafficInOrder
                .Select(traffic => traffic.Subscribe).OfType<MqttSubscribe>().ToArray();
            Assert.Equal(2, subscribes.Length);
            Assert.All(subscribes, subscribe => Assert.Equal("ih/someDeviceId/dev/#", Assert.Single(subscribe.TopicFilters).Topic));
            Assert.DoesNotContain(mockMqttClient.SentMqttTrafficInOrder, traffic => traffic.Publish != null);
        }

        // Twin clients consult the connection client's desired updates setting on every connection, so it is snapshotted
        // when the connection client is created, like the other options.
        [Theory]
        [InlineData(false, false)]
        [InlineData(false, true)]
        [InlineData(true, false)]
        [InlineData(true, true)]
        public void DesiredUpdatesSettingIsSnapshotted(bool useUnifiedClient, bool receiveDesiredPropertyUpdates)
        {
            using MockConnectionMqttClient mockMqttClient = new();
            if (useUnifiedClient)
            {
                ConnectionClientOptions options = new() { MqttClient = mockMqttClient, ReceiveDesiredPropertyUpdates = receiveDesiredPropertyUpdates };
                using Device.Unified.Connection.ConnectionClient connectionClient = new(options);
                options.ReceiveDesiredPropertyUpdates = !receiveDesiredPropertyUpdates;
                Assert.Equal(receiveDesiredPropertyUpdates, ((Device.Unified.Connection.IConnectionClient)connectionClient).IsDesiredUpdatesEnabled);
            }
            else
            {
                Device.MQTTv5.Models.ConnectionClientOptions options = new() { MqttClient = mockMqttClient, ReceiveDesiredPropertyUpdates = receiveDesiredPropertyUpdates };
                using ConnectionClient connectionClient = new(options);
                options.ReceiveDesiredPropertyUpdates = !receiveDesiredPropertyUpdates;
                Assert.Equal(receiveDesiredPropertyUpdates, ((IConnectionClient)connectionClient).IsDesiredUpdatesEnabled);
            }
        }

        [Fact]
        public async Task AnnounceDevicePresenceRecoversWhenSubackIsMalformed()
        {
            // A SUBACK with no items is malformed, so the presence flow disconnects and lets the manager reconnect.
            await RunInitialConnectSubscribeFailureTestAsync(
                (subscribe, attempt) => attempt == 1
                    ? new MqttSubscribeAck() { Items = new List<MqttSubscribeAckItem>() }
                    : null,
                TestContext.Current.CancellationToken);
        }

        [Fact]
        public async Task AnnounceDevicePresenceRecoversWhenSubackReasonCodeIsUnsuccessful()
        {
            // A SUBACK failure reason code means the subscription does not exist, so the presence flow disconnects.
            await RunInitialConnectSubscribeFailureTestAsync(
                (subscribe, attempt) => attempt == 1
                    ? new MqttSubscribeAck()
                    {
                        Items = new List<MqttSubscribeAckItem>()
                        {
                            new MqttSubscribeAckItem()
                            {
                                ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized,
                                TopicFilter = new(subscribe.TopicFilters.First().Topic, MqttQualityOfServiceLevel.AtLeastOnce),
                            }
                        }
                    }
                    : null,
                TestContext.Current.CancellationToken);
        }

        // The broker may grant a QoS other than the requested QoS 1. The subscription still exists, so presence is
        // established on this connection rather than reconnecting forever.
        [Theory]
        [InlineData(MqttClientSubscribeReasonCode.GrantedQoS0)]
        [InlineData(MqttClientSubscribeReasonCode.GrantedQoS2)]
        public async Task AnnounceDevicePresenceAcceptsAnyGrantedQoS(MqttClientSubscribeReasonCode grantedReasonCode)
        {
            using MockConnectionMqttClient mockMqttClient = new();
            using ConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            int disconnectCount = 0;
            mockMqttClient.OnDisconnect = disconnect =>
            {
                Interlocked.Increment(ref disconnectCount);
                return Task.CompletedTask;
            };
            mockMqttClient.OnSubscribe = subscribe => Task.FromResult(new MqttSubscribeAck()
            {
                Items = new List<MqttSubscribeAckItem>()
                {
                    new MqttSubscribeAckItem()
                    {
                        ReasonCode = grantedReasonCode,
                        TopicFilter = new(subscribe.TopicFilters.First().Topic, MqttQualityOfServiceLevel.AtLeastOnce),
                    }
                }
            });

            await connectionClient.ConnectToHubAsync(GetMockConnectionContext(), cancellationToken: TestContext.Current.CancellationToken)
                .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            Assert.Equal(0, Volatile.Read(ref disconnectCount));
            Assert.Equal(1, mockMqttClient.SentMqttTrafficInOrder.Count(traffic => traffic.Subscribe != null));
            Assert.True(connectionClient.IsDevicePresenceEstablished);
        }

        [Fact]
        public async Task AnnounceDevicePresenceRecoversWhenSubscribeThrows()
        {
            // An exception raised while subscribing to the device topic is caught and treated as a failed presence flow.
            await RunInitialConnectSubscribeFailureTestAsync(
                (subscribe, attempt) => attempt == 1
                    ? throw new Exception("mock exception thrown while subscribing to devicebound topic")
                    : null,
                TestContext.Current.CancellationToken);
        }

        [Fact]
        public async Task InitialConnectThrowsWhenPresenceRecoveryRetryIsExhausted()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            mockMqttClient.OnConnect = async (connect) =>
                new MqttConnectAck() { IsSessionPresent = false, ResultCode = MqttConnectReasonCode.Success };
            mockMqttClient.OnSubscribe = async (subscribe) =>
                new MqttSubscribeAck() { Items = new List<MqttSubscribeAckItem>() };

            ConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new NoRetry(),
            });

            await Assert.ThrowsAsync<DeviceException>(() =>
                connectionClient.ConnectToHubAsync(GetMockConnectionContext(), cancellationToken: TestContext.Current.CancellationToken)
                    .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken));
        }

        [Theory]
        [InlineData(false, false)]
        [InlineData(true, false)]
        [InlineData(false, true)]
        [InlineData(true, true)]
        public async Task DisconnectAbandonsPendingPresenceWithoutResettingRecovery(bool useUnifiedClient, bool recoverConnection)
        {
            using MockConnectionMqttClient mockMqttClient = new();
            ConnectionClientOptions options = new() { MqttClient = mockMqttClient };
            AbstractConnectionClient connectionClient = useUnifiedClient
                ? new Device.Unified.Connection.ConnectionClient(options)
                : new ConnectionClient(new() { MqttClient = mockMqttClient });

            TaskCompletionSource stageStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource recoveryCompleted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MqttSubscribe? presenceSubscribe = null;

            try
            {
                await connectionClient.ConnectToHubAsync(GetMockConnectionContext(), TestContext.Current.CancellationToken);
                int presenceCompletions = 0;
                connectionClient.DevicePresenceFlowCompletedAsync += _ =>
                {
                    Interlocked.Increment(ref presenceCompletions);
                    recoveryCompleted.TrySetResult();
                    return Task.CompletedTask;
                };

                mockMqttClient.OnSubscribe = subscribe =>
                {
                    presenceSubscribe ??= subscribe;
                    if (!stageStarted.Task.IsCompleted)
                    {
                        stageStarted.TrySetResult();
                        return pendingSuback.Task;
                    }

                    return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
                };

                Task announcement = connectionClient.HandleConnectedToHubAsync(new()
                {
                    ConnectAck = new() { ResultCode = MqttConnectReasonCode.Success },
                });
                await stageStarted.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

                if (recoverConnection)
                {
                    await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy);
                    await recoveryCompleted.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
                }
                else
                {
                    await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);
                }

                await announcement.WaitAsync(TimeSpan.FromSeconds(5), TestContext.Current.CancellationToken);

                // A late SUBACK for the abandoned flow completes nothing.
                pendingSuback.TrySetResult(MqttObjectHelpers.CreateSuccessfulSuback(presenceSubscribe!));

                Assert.Equal(recoverConnection ? 1 : 0, presenceCompletions);
                Assert.Equal(recoverConnection ? 0 : 1, mockMqttClient.DisconnectRequests.Count);
                Assert.Equal(recoverConnection ? 2 : 1, mockMqttClient.ConnectAttemptCount);
                Assert.Equal(recoverConnection, mockMqttClient.IsConnected());
            }
            finally
            {
                pendingSuback.TrySetCanceled(TestContext.Current.CancellationToken);
                connectionClient.Dispose();
            }
        }

        /// <summary>
        /// Injects a single SUBSCRIBE failure into the very first connect attempt and asserts that the client disconnects,
        /// reconnects on its own, and eventually establishes device presence so that <see cref="ConnectionClient.ConnectAsync"/>
        /// completes.
        /// </summary>
        /// <param name="subscribeInjector">
        /// Receives the subscribe request and the 1-based attempt number. Return a SUBACK (or throw) to fail that attempt, or
        /// return null to send a normal successful SUBACK.
        /// </param>
        private static async Task RunInitialConnectSubscribeFailureTestAsync(
            Func<MqttSubscribe, int, MqttSubscribeAck?> subscribeInjector,
            CancellationToken cancellationToken)
        {
            using MockConnectionMqttClient mockMqttClient = new();
            ConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient
            });

            int connectCount = 0;
            int disconnectCount = 0;
            int subscribeCount = 0;

            // Sessions never resume, so every connect's presence flow sends the SUBSCRIBE that the failure cases target.
            mockMqttClient.OnConnect = async (connect) =>
            {
                Interlocked.Increment(ref connectCount);
                return new MqttConnectAck() { IsSessionPresent = false, ResultCode = MqttConnectReasonCode.Success };
            };

            mockMqttClient.OnDisconnect = async (disconnect) =>
            {
                Interlocked.Increment(ref disconnectCount);
            };

            mockMqttClient.OnSubscribe = async (subscribe) =>
            {
                int attempt = Interlocked.Increment(ref subscribeCount);
                MqttSubscribeAck? injected = subscribeInjector(subscribe, attempt);
                return injected ?? MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
            };

            // ConnectAsync only completes once device presence is established, which requires recovering from the injected
            // failure on the first attempt. A timeout guards against a regression where the failure is not retried.
            await connectionClient.ConnectToHubAsync(GetMockConnectionContext(), cancellationToken: cancellationToken)
                .WaitAsync(TimeSpan.FromSeconds(30), cancellationToken);

            Assert.True(disconnectCount >= 1, $"Expected at least one disconnect from the failed presence flow, but saw {disconnectCount}.");
            Assert.True(connectCount >= 2, $"Expected at least two connects (the initial attempt plus a reconnect after the failed presence flow), but saw {connectCount}.");
            Assert.True(connectionClient.IsDevicePresenceEstablished);
        }
    }
}