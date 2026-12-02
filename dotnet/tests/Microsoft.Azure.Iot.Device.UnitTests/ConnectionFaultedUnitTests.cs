// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Authentication;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Models.Telemetry;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Provisioning.Models;
using Microsoft.Azure.Iot.Device.Retry;
using Microsoft.Azure.Iot.Device.Unified.Connection;
using Microsoft.Azure.Iot.Device.Unified.Models;
using Microsoft.Azure.Iot.Device.Unified.Telemetry;
using Microsoft.Azure.Iot.Device.Unified.Twin;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using Xunit;

namespace Microsoft.Azure.Iot.Device.UnitTests
{
    /// <summary>
    /// Tests for how <see cref="AbstractConnectionClient"/> reacts to the connection layer giving up on a connection.
    /// </summary>
    public class ConnectionFaultedUnitTests
    {
        private const string GlobalDeviceEndpoint = "global.azure-devices-provisioning.net";
        private const string IdScope = "0ne00000000";
        private const string RegistrationId = "someRegistrationId";
        private const string DeviceId = "someDeviceId";
        private const string FirstAssignedHub = "first-hub.azure-devices.net";
        private const string SecondAssignedHub = "second-hub.azure-devices.net";

        // The prefix of every topic that the Device Provisioning Service registration flow uses.
        private const string ProvisioningTopicPrefix = "$dps/";

        private static readonly TimeSpan s_testTimeout = TimeSpan.FromSeconds(30);
        private static readonly string[] s_expectedBootPasswords = { "boot-1", "boot-2", "boot-3" };

        // How long to wait before concluding that this client did not start doing something it should not do.
        private static readonly TimeSpan s_negativeTestTimeout = TimeSpan.FromSeconds(2);

        [Fact]
        public async Task IdentityFaultReprovisionsAndConnectsToNewlyAssignedHub()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            TaskCompletionSource connectedToSecondHub = new(TaskCreationOptions.RunContinuationsAsynchronously);
            List<string> connectedHostNames = new();
            mockMqttClient.OnConnect = connect =>
            {
                lock (connectedHostNames)
                {
                    connectedHostNames.Add(connect.HostName);
                }

                if (connect.HostName == SecondAssignedHub)
                {
                    connectedToSecondHub.TrySetResult();
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(1, mockDps.RegistrationCount);

            // The hub rejects this device's identity mid-session, which the connection layer reports as a fault rather
            // than retrying it.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            // This client should recover on its own by registering with DPS again and connecting to the hub it is assigned this time.
            await connectedToSecondHub.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(2, mockDps.RegistrationCount);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);

            lock (connectedHostNames)
            {
                Assert.Equal(
                    new[] { GlobalDeviceEndpoint, FirstAssignedHub, GlobalDeviceEndpoint, SecondAssignedHub },
                    connectedHostNames);
            }
        }

        [Theory]
        [InlineData(false)]
        [InlineData(true)]
        public async Task MqttV5SessionSettingsKeepDpsCleanAndResubscribeOnNewHub(bool useUnifiedClient)
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            _ = new MockDeviceProvisioningService(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub)
            {
                TerminalRegistrationResultSelector = registrationCount => new()
                {
                    RegistrationId = RegistrationId,
                    DeviceId = DeviceId,
                    AssignedHub = registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub,
                    Status = ProvisioningRegistrationStatus.Assigned,
                    ConnectionProfile = IotHubConnectionType.Mqttv5,
                },
            };

            List<(string HostName, bool CleanStart, uint SessionExpiryInterval, MqttProtocolVersion ProtocolVersion)> connectSettings = new();
            mockMqttClient.OnConnect = connect =>
            {
                lock (connectSettings)
                {
                    connectSettings.Add((connect.HostName, connect.CleanStart, connect.SessionExpiryInterval, connect.ProtocolVersion));
                }

                return Task.FromResult(new MqttConnectAck() { IsSessionPresent = !connect.CleanStart, ResultCode = MqttConnectReasonCode.Success });
            };

            ConnectionClientOptions options = new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            };
            AbstractConnectionClient connectionClient = useUnifiedClient
                ? new ConnectionClient(options)
                : new Device.MQTTv5.Connection.ConnectionClient(new()
                {
                    MqttClient = mockMqttClient,
                    ConnectionRetryPolicy = options.ConnectionRetryPolicy,
                });
            using IDisposable connectionClientLifetime = (IDisposable)connectionClient;

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            TaskCompletionSource reconnected = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.DevicePresenceFlowCompletedAsync += _ =>
            {
                reconnected.TrySetResult();
                return Task.CompletedTask;
            };

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized)
                .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            await reconnected.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // Hub connections always ask to resume, but a session left on a hub this process had not subscribed on (here
            // the broker claims every hub session is resumed) is re-subscribed. DPS never persists sessions.
            Assert.Equal(
                new[]
                {
                    (GlobalDeviceEndpoint, true, 0u, MqttProtocolVersion.V311),
                    (FirstAssignedHub, false, 3600u, MqttProtocolVersion.V500),
                    (GlobalDeviceEndpoint, true, 0u, MqttProtocolVersion.V311),
                    (SecondAssignedHub, false, 3600u, MqttProtocolVersion.V500),
                },
                connectSettings);
            Assert.Equal(2, mockMqttClient.SentMqttTrafficInOrder.Count(traffic =>
                traffic.Subscribe?.TopicFilters.Any(filter => filter.Topic == $"ih/{DeviceId}/dev/#") == true));
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
        }

        [Fact]
        public async Task ConnectToHubAsyncDoesNotProvisionWhenAReprovisionIsStanding()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == FirstAssignedHub)
                {
                    return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.NotAuthorized });
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ProvisionAndConnectAsync(
                    CreateProvisioningSettings(),
                    CreateAuthenticationProvider(),
                    cancellationToken: TestContext.Current.CancellationToken));

            Assert.Equal(1, mockDps.RegistrationCount);

            // A direct hub connection does not provision: it surfaces the failure to the caller and leaves the
            // registration count untouched, even though the failed provisioning above left a re-provision standing.
            await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ConnectToHubAsync(
                    connectionClient.GetCurrentConnectionContext()!,
                    TestContext.Current.CancellationToken));

            Assert.Equal(1, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task ConnectToHubAsyncThrowsWhenRetryingIsAbandoned()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            mockMqttClient.OnConnect = _ => throw new IOException("Mock connection failure.");

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new AbandonRetryPolicy(),
            });

            await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ConnectToHubAsync(
                    new ConnectionContext()
                    {
                        AuthenticationProvider = CreateAuthenticationProvider(),
                        DeviceId = DeviceId,
                        IotHubHostName = FirstAssignedHub,
                        ConnectionProfile = IotHubConnectionType.Mqttv3,
                    },
                    TestContext.Current.CancellationToken));

            Assert.Equal(0, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task ConnectToHubAsyncDoesNotProvisionWhenTheCachedHubRejectsTheDevice()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            int firstHubConnects = 0;
            mockMqttClient.OnConnect = connect =>
            {
                // The first assigned hub accepts this device's initial connection, but once this device is removed from
                // that hub it rejects the identity on every later connect. The second assigned hub accepts the device.
                if (connect.HostName == FirstAssignedHub)
                {
                    return Interlocked.Increment(ref firstHubConnects) == 1
                        ? Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success })
                        : Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.NotAuthorized });
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            // The device provisions and connects to the first assigned hub.
            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(1, mockDps.RegistrationCount);

            // The application disconnects the device deliberately and then connects it again by hand -- without
            // provisioning -- holding the connection context that provisioning returned.
            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ConnectToHubAsync(connectionContext, TestContext.Current.CancellationToken));

            Assert.Equal(1, mockDps.RegistrationCount);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
            Assert.Equal(FirstAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
        }

        [Fact]
        public async Task DisconnectCancelsProvisioningOverMqtt()
        {
            TaskCompletionSource registrationSent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            using MockConnectionMqttClient mockMqttClient = new();
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            // DPS acknowledges the registration request but never answers it.
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    registrationSent.TrySetResult();
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            Task<ConnectionContext> provisioning = connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            await registrationSent.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            await connectionClient.DisconnectAsync(cancellationToken: TestContext.Current.CancellationToken);

            await Assert.ThrowsAnyAsync<OperationCanceledException>(
                async () => await provisioning.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task ProvisionAndConnectAsyncAfterDisconnectReconnectsToTheCachedHubWithoutProvisioning()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(1, mockDps.RegistrationCount);

            // Like the C client's close(), a deliberate disconnect keeps the IoT hub assignment.
            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);

            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
            Assert.Same(connectionContext, connectionClient.GetCurrentConnectionContext());

            ConnectionContext reconnectedContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Same(connectionContext, reconnectedContext);
            Assert.Equal(FirstAssignedHub, reconnectedContext.IotHubHostName);
            Assert.Equal(1, mockDps.RegistrationCount);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
        }

        [Fact]
        public async Task ReprovisioningRetriesAfterAFailedAttemptUntilItSucceeds()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            int dpsConnectAttempts = 0;
            TaskCompletionSource connectedToSecondHub = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == GlobalDeviceEndpoint)
                {
                    // Reject the first re-provisioning attempt's connection to DPS with an identity fault so that
                    // recovery only completes if that failed attempt is retried rather than abandoned. The first DPS
                    // connect is the initial provisioning and must succeed; the second is the first re-provisioning
                    // attempt, which fails; later attempts succeed.
                    if (Interlocked.Increment(ref dpsConnectAttempts) == 2)
                    {
                        return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.NotAuthorized });
                    }
                }
                else if (connect.HostName == SecondAssignedHub)
                {
                    connectedToSecondHub.TrySetResult();
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(1, mockDps.RegistrationCount);

            // The hub rejects this device's identity, so this client re-provisions. Its first re-provisioning attempt
            // fails, so recovery depends on that attempt being retried rather than the client giving up.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            // This client should recover on its own by registering with DPS again -- retrying past the failed attempt --
            // and connecting to the hub it is assigned.
            await connectedToSecondHub.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);

            // The initial provisioning, the re-provisioning attempt that failed, and the one that finally succeeded.
            Assert.Equal(3, Volatile.Read(ref dpsConnectAttempts));

            // Only the initial provisioning and the successful re-provisioning actually registered; the failed attempt
            // never got past the refused CONNACK.
            Assert.Equal(2, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task EachProvisioningConnectAttemptPresentsFreshBootCredentials()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            List<string> dpsPasswords = new();
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == GlobalDeviceEndpoint)
                {
                    lock (dpsPasswords)
                    {
                        dpsPasswords.Add(Encoding.UTF8.GetString(connect.Password!));

                        // Refuse the first two attempts with a retryable code so that the connection layer retries.
                        if (dpsPasswords.Count <= 2)
                        {
                            return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.ServerUnavailable });
                        }
                    }
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });

            CountingBootAuthenticationProvider authentication = new();

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                authentication,
                cancellationToken: TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(1, mockDps.RegistrationCount);

            // Every attempt, including the retries the connection layer made on its own, asked for new boot credentials
            // rather than replaying the ones minted for the first attempt.
            Assert.Equal(s_expectedBootPasswords, dpsPasswords);
            Assert.Equal(3, authentication.BootCredentialRequests);
        }

        [Theory]
        [InlineData(false)]
        [InlineData(true)]
        public async Task ConnectFailureWrappedByMqttNetIsRetried(bool hasInnerException)
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            int dpsAttempts = 0;
            mockMqttClient.OnConnect = connect =>
            {
                // MQTTnet 5 wraps a failure while exchanging CONNECT/CONNACK, such as the server closing the
                // connection before answering, in its own MqttConnectingFailedException.
                if (connect.HostName == GlobalDeviceEndpoint && Interlocked.Increment(ref dpsAttempts) == 1)
                {
                    throw new MQTTnet.Adapter.MqttConnectingFailedException(
                        "Error while authenticating. Connection closed.",
                        hasInnerException ? new MQTTnet.Exceptions.MqttCommunicationException("Connection closed.") : null!);
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                new PrimaryAndSecondaryAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(2, Volatile.Read(ref dpsAttempts));
        }

        [Theory]
        [InlineData(IotHubConnectionType.Mqttv3, false)]
        [InlineData(IotHubConnectionType.Mqttv5, false)]
        [InlineData(IotHubConnectionType.Mqttv5, true)]
        public async Task RejectedPrimaryCredentialsAreRetriedWithSecondaryCredentialsWithoutReprovisioning(
            IotHubConnectionType connectionProfile, bool useNativeClient)
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub, connectionProfile);

            List<string> connectAttempts = new();
            mockMqttClient.OnConnect = connect =>
            {
                lock (connectAttempts)
                {
                    connectAttempts.Add(ConnectAttempt(connect));
                }

                // Both DPS and the hub have rotated out the primary credentials. MQTTnet 5 returns a refused CONNACK
                // rather than throwing it.
                bool primary = Encoding.UTF8.GetString(connect.Password!).StartsWith("primary", StringComparison.Ordinal);
                return Task.FromResult(new MqttConnectAck() { ResultCode = primary ? MqttConnectReasonCode.NotAuthorized : MqttConnectReasonCode.Success });
            };

            AbstractConnectionClient connectionClient = CreateCredentialFallbackClient(mockMqttClient, useNativeClient);
            using IDisposable connectionClientLifetime = (IDisposable)connectionClient;

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                new PrimaryAndSecondaryAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(1, mockDps.RegistrationCount);
            lock (connectAttempts)
            {
                Assert.Equal(
                    new[]
                    {
                        $"{GlobalDeviceEndpoint}:primary-boot",
                        $"{GlobalDeviceEndpoint}:secondary-boot",
                        $"{FirstAssignedHub}:primary-hub",
                        $"{FirstAssignedHub}:secondary-hub",
                    },
                    connectAttempts);
            }
        }

        [Theory]
        [InlineData(IotHubConnectionType.Mqttv3, false, false)]
        [InlineData(IotHubConnectionType.Mqttv3, false, true)]
        [InlineData(IotHubConnectionType.Mqttv5, false, false)]
        [InlineData(IotHubConnectionType.Mqttv5, false, true)]
        [InlineData(IotHubConnectionType.Mqttv5, true, false)]
        [InlineData(IotHubConnectionType.Mqttv5, true, true)]
        public async Task RegistrationRejectedAsUnauthorizedIsRetriedWithSecondaryBootCredentials(
            IotHubConnectionType connectionProfile, bool useNativeClient, bool dpsRejectsSecondary)
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub, connectionProfile);

            // Like the real service, DPS accepts any CONNECT and only checks the credentials when registering.
            string lastDpsPassword = string.Empty;
            List<string> connectAttempts = new();
            mockMqttClient.OnConnect = connect =>
            {
                lock (connectAttempts)
                {
                    connectAttempts.Add(ConnectAttempt(connect));
                }

                if (connect.HostName == GlobalDeviceEndpoint)
                {
                    Volatile.Write(ref lastDpsPassword, Encoding.UTF8.GetString(connect.Password!));
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };
            mockDps.RejectRegistrationAsUnauthorized = () =>
                Volatile.Read(ref lastDpsPassword) == "primary-boot" || dpsRejectsSecondary;

            AbstractConnectionClient connectionClient = CreateCredentialFallbackClient(mockMqttClient, useNativeClient);
            using IDisposable connectionClientLifetime = (IDisposable)connectionClient;

            Task<ConnectionContext> provisioning = connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                new PrimaryAndSecondaryAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            if (dpsRejectsSecondary)
            {
                DeviceException exception = await Assert.ThrowsAsync<DeviceException>(async () => await provisioning);
                Assert.Equal(ErrorRetryability.IdentityTerminal, exception.Retryability);
                Assert.Equal(0, mockDps.RegistrationCount);
                lock (connectAttempts)
                {
                    Assert.Equal(new[] { $"{GlobalDeviceEndpoint}:primary-boot", $"{GlobalDeviceEndpoint}:secondary-boot" }, connectAttempts);
                }

                return;
            }

            ConnectionContext connectionContext = await provisioning;

            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(1, mockDps.RegistrationCount);
            lock (connectAttempts)
            {
                Assert.Equal(
                    new[]
                    {
                        $"{GlobalDeviceEndpoint}:primary-boot",
                        $"{GlobalDeviceEndpoint}:secondary-boot",
                        $"{FirstAssignedHub}:primary-hub",
                    },
                    connectAttempts);
            }
        }

        [Fact]
        public async Task RegistrationRetryDoesNotReconnectAfterDisconnectDuringDpsTeardown()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);
            mockDps.RejectRegistrationAsUnauthorized = () => true;

            int connectAttemptCount = 0;
            mockMqttClient.OnConnect = _ =>
            {
                Interlocked.Increment(ref connectAttemptCount);
                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            TaskCompletionSource internalDisconnectStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseInternalDisconnect = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int disconnectAttemptCount = 0;
            mockMqttClient.OnDisconnect = async _ =>
            {
                if (Interlocked.Increment(ref disconnectAttemptCount) == 1)
                {
                    internalDisconnectStarted.TrySetResult();
                    await releaseInternalDisconnect.Task;
                }
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });
            Task<ConnectionContext> provisioning = connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                new PrimaryAndSecondaryAuthenticationProvider(),
                forceProvisioning: true,
                cancellationToken: TestContext.Current.CancellationToken);

            try
            {
                await internalDisconnectStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

                // Complete a public disconnect while the registration retry is still waiting for its DPS teardown.
                await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken)
                    .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            }
            finally
            {
                releaseInternalDisconnect.TrySetResult();
            }

            await Assert.ThrowsAnyAsync<OperationCanceledException>(
                async () => await provisioning.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));

            Assert.Equal(1, connectAttemptCount);
            Assert.Equal(0, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task DisconnectDuringTheFinalDpsTeardownDoesNotConnectToTheHub()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            List<string> connectedHostNames = new();
            mockMqttClient.OnConnect = connect =>
            {
                lock (connectedHostNames)
                {
                    connectedHostNames.Add(connect.HostName);
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            // Hold the disconnect that closes the connection to DPS once registration has succeeded.
            TaskCompletionSource dpsTeardownStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseDpsTeardown = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int disconnectAttemptCount = 0;
            mockMqttClient.OnDisconnect = async _ =>
            {
                if (Interlocked.Increment(ref disconnectAttemptCount) == 1)
                {
                    dpsTeardownStarted.TrySetResult();
                    await releaseDpsTeardown.Task;
                }
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });
            Task<ConnectionContext> provisioning = connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            try
            {
                await dpsTeardownStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
                Assert.Equal(1, mockDps.RegistrationCount);

                // Complete a public disconnect while successful provisioning is still waiting for its DPS teardown.
                await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken)
                    .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            }
            finally
            {
                releaseDpsTeardown.TrySetResult();
            }

            await Assert.ThrowsAnyAsync<OperationCanceledException>(
                async () => await provisioning.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));

            lock (connectedHostNames)
            {
                Assert.DoesNotContain(FirstAssignedHub, connectedHostNames);
            }

            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
        }

        [Fact]
        public async Task DisconnectCancelsProvisioningThatIsWaitingForHubOperationsToDrain()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient
                .ProvisionAndConnectAsync(CreateProvisioningSettings(), CreateAuthenticationProvider(), cancellationToken: TestContext.Current.CancellationToken)
                .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // The hub never acknowledges this publish, so it stays in flight for IoT hub.
            Func<MqttPublish, Task<MqttPublishAck>> dpsPublishHandler = mockMqttClient.OnPublish!;
            TaskCompletionSource hubPublishSent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<MqttPublishAck> hubPuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return dpsPublishHandler(publish);
                }

                hubPublishSent.TrySetResult();
                return hubPuback.Task;
            };

            Task<MqttPublishAck> hubPublish = Task.Run(
                () => connectionClient.PublishAsync(new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" }, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);
            await hubPublishSent.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Task<ConnectionContext> provisioning;
            try
            {
                // Provisioning again has to wait for that publish to finish before it may target DPS.
                provisioning = connectionClient.ProvisionAndConnectAsync(
                    CreateProvisioningSettings(),
                    CreateAuthenticationProvider(),
                    forceProvisioning: true,
                    cancellationToken: TestContext.Current.CancellationToken);
                Assert.Equal(ConnectionEndpoint.DeviceProvisioningService, connectionClient.CurrentEndpoint);

                await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken)
                    .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

                // The disconnect cancels provisioning even though the publish is still in flight.
                await Assert.ThrowsAnyAsync<OperationCanceledException>(
                    async () => await provisioning.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));
                Assert.Equal(1, mockDps.RegistrationCount);
            }
            finally
            {
                hubPuback.TrySetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            }

            await hubPublish.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
        }

        [Fact]
        public async Task LateDpsDisconnectCallbackIsNotReportedAsHubConnectionLoss()
        {
            using MockConnectionMqttClient mockMqttClient = new() { RaiseDisconnectCallbackOnClientDisconnect = false };
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            int lateCallbackRaised = 0;
            mockMqttClient.OnConnect = async connect =>
            {
                if (connect.HostName == FirstAssignedHub && Interlocked.Exchange(ref lateCallbackRaised, 1) == 0)
                {
                    // MQTTnet raises the DPS connection's disconnect callback on its own thread, which may run only after
                    // this client has moved on to connecting to the hub.
                    await mockMqttClient.SimulateSpuriousDisconnectCallbackAsync(MqttDisconnectReason.NormalDisconnection);
                }

                return new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success };
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });
            int hubConnectionLostCount = 0;
            connectionClient.HubConnectionLost += () => Interlocked.Increment(ref hubConnectionLostCount);

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(1, lateCallbackRaised);
            Assert.Equal(0, Volatile.Read(ref hubConnectionLostCount));

            // A loss of the hub connection itself is still reported.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy);
            Assert.Equal(1, Volatile.Read(ref hubConnectionLostCount));
        }

        [Theory]
        [InlineData(IotHubConnectionType.Mqttv3, false, false)]
        [InlineData(IotHubConnectionType.Mqttv3, false, true)]
        [InlineData(IotHubConnectionType.Mqttv5, false, false)]
        [InlineData(IotHubConnectionType.Mqttv5, false, true)]
        [InlineData(IotHubConnectionType.Mqttv5, true, false)]
        [InlineData(IotHubConnectionType.Mqttv5, true, true)]
        public async Task MidSessionIdentityFaultTriesSecondaryCredentialsBeforeReprovisioning(
            IotHubConnectionType connectionProfile, bool useNativeClient, bool hubRejectsSecondary)
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub, connectionProfile);

            bool firstHubRejectsPrimary = false;
            List<string> connectAttempts = new();
            TaskCompletionSource recovered = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = connect =>
            {
                string attempt = ConnectAttempt(connect);
                lock (connectAttempts)
                {
                    connectAttempts.Add(attempt);
                }

                bool rejected = attempt == $"{FirstAssignedHub}:primary-hub" && Volatile.Read(ref firstHubRejectsPrimary)
                    || attempt == $"{FirstAssignedHub}:secondary-hub" && hubRejectsSecondary;
                return Task.FromResult(new MqttConnectAck() { ResultCode = rejected ? MqttConnectReasonCode.NotAuthorized : MqttConnectReasonCode.Success });
            };

            AbstractConnectionClient connectionClient = CreateCredentialFallbackClient(mockMqttClient, useNativeClient);
            using IDisposable connectionClientLifetime = (IDisposable)connectionClient;

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                new PrimaryAndSecondaryAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            connectionClient.DevicePresenceFlowCompletedAsync += _ =>
            {
                recovered.TrySetResult();
                return Task.CompletedTask;
            };

            // The hub's primary key is rotated out while the device is connected.
            Volatile.Write(ref firstHubRejectsPrimary, true);
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            await recovered.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            string[] expectedAttempts = hubRejectsSecondary
                ? new[]
                {
                    $"{GlobalDeviceEndpoint}:primary-boot",
                    $"{FirstAssignedHub}:primary-hub",
                    $"{FirstAssignedHub}:secondary-hub",
                    $"{GlobalDeviceEndpoint}:primary-boot",
                    $"{SecondAssignedHub}:primary-hub",
                }
                : new[]
                {
                    $"{GlobalDeviceEndpoint}:primary-boot",
                    $"{FirstAssignedHub}:primary-hub",
                    $"{FirstAssignedHub}:secondary-hub",
                };
            lock (connectAttempts)
            {
                Assert.Equal(expectedAttempts, connectAttempts);
            }

            // Only rejecting both sets of credentials re-provisions the device.
            Assert.Equal(hubRejectsSecondary ? 2 : 1, mockDps.RegistrationCount);
        }

        [Theory]
        [InlineData(IotHubConnectionType.Mqttv3, false, false)]
        [InlineData(IotHubConnectionType.Mqttv3, false, true)]
        [InlineData(IotHubConnectionType.Mqttv5, false, false)]
        [InlineData(IotHubConnectionType.Mqttv5, false, true)]
        [InlineData(IotHubConnectionType.Mqttv5, true, false)]
        [InlineData(IotHubConnectionType.Mqttv5, true, true)]
        public async Task SecondaryCredentialsRejectedLaterFallBackToPrimaryWithoutReprovisioning(
            IotHubConnectionType connectionProfile, bool useNativeClient, bool rejectedMidSession)
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub, connectionProfile);

            // The hub first accepts only the secondary credentials, then only the primary ones once the keys are rotated
            // back while the device is connected with the secondary.
            bool hubAcceptsPrimary = false;
            List<string> connectAttempts = new();
            TaskCompletionSource recovered = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = connect =>
            {
                string attempt = ConnectAttempt(connect);
                lock (connectAttempts)
                {
                    connectAttempts.Add(attempt);
                }

                if (connect.HostName == GlobalDeviceEndpoint)
                {
                    return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
                }

                bool acceptsPrimary = Volatile.Read(ref hubAcceptsPrimary);
                bool accepted = attempt == $"{FirstAssignedHub}:primary-hub" ? acceptsPrimary : !acceptsPrimary;
                return Task.FromResult(new MqttConnectAck() { ResultCode = accepted ? MqttConnectReasonCode.Success : MqttConnectReasonCode.NotAuthorized });
            };

            AbstractConnectionClient connectionClient = CreateCredentialFallbackClient(mockMqttClient, useNativeClient);
            using IDisposable connectionClientLifetime = (IDisposable)connectionClient;

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                new PrimaryAndSecondaryAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            connectionClient.DevicePresenceFlowCompletedAsync += _ =>
            {
                recovered.TrySetResult();
                return Task.CompletedTask;
            };

            Volatile.Write(ref hubAcceptsPrimary, true);

            // Either the hub revokes the secondary credentials of the live session, or the connection is lost for an
            // unrelated reason and the hub refuses the secondary credentials when reconnecting.
            await mockMqttClient.SimulateServerDisconnectAsync(
                rejectedMidSession ? MqttDisconnectReason.NotAuthorized : MqttDisconnectReason.ServerBusy);

            await recovered.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            string[] expectedAttempts = rejectedMidSession
                ? new[]
                {
                    $"{GlobalDeviceEndpoint}:primary-boot",
                    $"{FirstAssignedHub}:primary-hub",
                    $"{FirstAssignedHub}:secondary-hub",
                    $"{FirstAssignedHub}:primary-hub",
                }
                : new[]
                {
                    $"{GlobalDeviceEndpoint}:primary-boot",
                    $"{FirstAssignedHub}:primary-hub",
                    $"{FirstAssignedHub}:secondary-hub",
                    $"{FirstAssignedHub}:secondary-hub",
                    $"{FirstAssignedHub}:primary-hub",
                };
            lock (connectAttempts)
            {
                Assert.Equal(expectedAttempts, connectAttempts);
            }

            Assert.Equal(1, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task TerminalFaultThatIsNotAboutIdentityDoesNotReprovision()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            int connectAttemptsBeforeFault = mockMqttClient.ConnectAttemptCount;

            // This reason is terminal, but it says nothing about this device's identity, so re-provisioning would not fix it.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerMoved);
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(1, mockDps.RegistrationCount);
            Assert.Equal(connectAttemptsBeforeFault, mockMqttClient.ConnectAttemptCount);
        }

        [Fact]
        public async Task TerminalFaultThatIsNotAboutIdentityRaisesConnectionFaultedAsync()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            TaskCompletionSource<ConnectionFaultedEventArgs> connectionFaulted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.ConnectionFaultedAsync += args =>
            {
                connectionFaulted.TrySetResult(args);
                return Task.CompletedTask;
            };

            // This reason is terminal, but it says nothing about this device's identity, so nothing on this client
            // will bring the connection back: the application must be told so that it can connect again itself.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerMoved);

            ConnectionFaultedEventArgs raisedArgs = await connectionFaulted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(ErrorRetryability.Terminal, raisedArgs.Exception.Retryability);
        }

        [Fact]
        public async Task UnrecoverableFaultReleasesAPendingOperationAndRaisesConnectionFaultedAsync()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            // A feature client's publish finds the connection gone, which parks it inside the client waiting for the
            // connection to come back -- this is the internal waiter that the unrecoverable fault must release.
            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                publishAttempted.TrySetResult();
                throw new MqttClientNotConnectedException("mock client not connected exception");
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            TaskCompletionSource<ConnectionFaultedEventArgs> connectionFaulted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.ConnectionFaultedAsync += args =>
            {
                connectionFaulted.TrySetResult(args);
                return Task.CompletedTask;
            };

            // A feature client publishes while the connection is gone, so this operation is left waiting for the client
            // to make the device present again. It runs on its own thread because that wait blocks the thread it is on.
            Task pendingPublish = Task.Run(
                () => connectionClient.PublishAsync(
                    new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" },
                    TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await publishAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // This reason is terminal and says nothing about this device's identity, so nothing on this client will
            // bring the connection back. The single fault must both release the parked publish (an internal waiter) and
            // tell the application the connection is gone for good -- neither may suppress the other.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerMoved);

            await Assert.ThrowsAsync<OperationCanceledException>(() => pendingPublish);

            ConnectionFaultedEventArgs raisedArgs = await connectionFaulted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            Assert.Equal(ErrorRetryability.Terminal, raisedArgs.Exception.Retryability);
        }

        [Fact]
        public async Task ProvisioningThatDoesNotAssignAHubThrowsARetryableFault()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub)
            {
                // DPS completes the registration with a terminal "failed" status and no hub assignment, as it does
                // when the enrollment does not exist yet. There is no hub for this device to connect to.
                TerminalRegistrationResult = new DeviceRegistrationResult()
                {
                    RegistrationId = RegistrationId,
                    Status = ProvisioningRegistrationStatus.Failed,
                    ErrorCode = 401002,
                    ErrorMessage = "Invalid certificate.",
                },
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            // The device was not assigned to a hub, so provisioning must surface as a classified, retryable fault
            // rather than a NullReferenceException from dereferencing the absent assignment. Mirrors the C connection
            // client, which treats a registration that failed or produced no assignment as a transient failure to be
            // retried under the reconnection policy.
            DeviceException exception = await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ProvisionAndConnectAsync(
                    CreateProvisioningSettings(),
                    CreateAuthenticationProvider(),
                    cancellationToken: TestContext.Current.CancellationToken));

            Assert.Equal(ErrorRetryability.Retryable, exception.Retryability);
            Assert.Equal(1, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task ProvisioningThatAssignsWithoutAHubThrowsARetryableFault()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub)
            {
                // DPS reports the registration as "assigned" but omits the hub hostname, so there is nothing for this
                // device to connect to even though the status looks successful.
                TerminalRegistrationResult = new DeviceRegistrationResult()
                {
                    RegistrationId = RegistrationId,
                    DeviceId = DeviceId,
                    AssignedHub = null,
                    Status = ProvisioningRegistrationStatus.Assigned,
                },
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            // An "assigned" result with no hub is unusable, so provisioning must refuse to adopt it and surface a
            // classified, retryable fault rather than connecting with a null hostname. Mirrors the C connection
            // client's reject_assignment, which re-provisions instead of using an assignment that lacks a hub.
            DeviceException exception = await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ProvisionAndConnectAsync(
                    CreateProvisioningSettings(),
                    CreateAuthenticationProvider(),
                    cancellationToken: TestContext.Current.CancellationToken));

            Assert.Equal(ErrorRetryability.Retryable, exception.Retryability);
            Assert.Equal(1, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task ProvisioningThatAssignsWithoutADeviceIdThrowsARetryableFault()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub)
            {
                // DPS reports the registration as "assigned" with a hub but no device id, so this device still cannot
                // build a usable identity to connect with.
                TerminalRegistrationResult = new DeviceRegistrationResult()
                {
                    RegistrationId = RegistrationId,
                    DeviceId = null,
                    AssignedHub = FirstAssignedHub,
                    Status = ProvisioningRegistrationStatus.Assigned,
                },
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            // An "assigned" result with no device id is unusable, so provisioning must refuse to adopt it and surface a
            // classified, retryable fault rather than connecting with a null device id. Mirrors the C connection
            // client's reject_assignment.
            DeviceException exception = await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ProvisionAndConnectAsync(
                    CreateProvisioningSettings(),
                    CreateAuthenticationProvider(),
                    cancellationToken: TestContext.Current.CancellationToken));

            Assert.Equal(ErrorRetryability.Retryable, exception.Retryability);
            Assert.Equal(1, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task ProvisioningThatAssignsANonClassicConnectionProfileThrowsARetryableFault()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub)
            {
                // DPS reports the registration as "assigned" with a hub and device id, but names a connection profile
                // other than "classic", which this SDK does not support.
                TerminalRegistrationResult = new DeviceRegistrationResult()
                {
                    RegistrationId = RegistrationId,
                    DeviceId = DeviceId,
                    AssignedHub = FirstAssignedHub,
                    ConnectionProfile = IotHubConnectionType.Mqttv5,
                    Status = ProvisioningRegistrationStatus.Assigned,
                },
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            // An "assigned" result that names an unsupported (non-"classic") connection profile is unusable, so
            // provisioning must refuse to adopt it and surface a classified, retryable fault rather than connecting
            // with a profile this SDK cannot speak. Mirrors the C connection client's reject_assignment, which
            // re-provisions instead of using an assignment with an unsupported connection profile.
            DeviceException exception = await Assert.ThrowsAsync<DeviceException>(
                async () => await connectionClient.ProvisionAndConnectAsync(
                    CreateProvisioningSettings(),
                    CreateAuthenticationProvider(),
                    cancellationToken: TestContext.Current.CancellationToken));

            Assert.Equal(ErrorRetryability.Retryable, exception.Retryability);
            Assert.Equal(1, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task ConnectionFaultedAsyncIsNotRaisedWhenAnIdentityFaultRecoversOnItsOwn()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            TaskCompletionSource connectedToSecondHub = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == SecondAssignedHub)
                {
                    connectedToSecondHub.TrySetResult();
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            bool connectionFaultedAsyncRaised = false;
            connectionClient.ConnectionFaultedAsync += _ =>
            {
                connectionFaultedAsyncRaised = true;
                return Task.CompletedTask;
            };

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // The hub rejects this device's identity mid-session, but this client recovers on its own by
            // re-provisioning and connecting to the hub it is assigned this time, so the application is never told
            // that the connection is gone for good.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await connectedToSecondHub.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            Assert.False(connectionFaultedAsyncRaised);
        }

        [Fact]
        public async Task ReprovisioningStartedAsyncIsRaisedOnceWhenAnIdentityFaultReprovisions()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            TaskCompletionSource connectedToSecondHub = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == SecondAssignedHub)
                {
                    connectedToSecondHub.TrySetResult();
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            List<ReprovisioningStartedEventArgs> reprovisioningStartedArgs = new();

            // A handler that throws must not stop the other handlers or the re-provisioning itself.
            connectionClient.ReprovisioningStartedAsync += _ => throw new InvalidOperationException("misbehaving handler");
            connectionClient.ReprovisioningStartedAsync += args =>
            {
                lock (reprovisioningStartedArgs)
                {
                    reprovisioningStartedArgs.Add(args);
                }

                return Task.CompletedTask;
            };

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            lock (reprovisioningStartedArgs)
            {
                // The initial provisioning requested by the application is not a re-provisioning.
                Assert.Empty(reprovisioningStartedArgs);
            }

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await connectedToSecondHub.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(2, mockDps.RegistrationCount);
            lock (reprovisioningStartedArgs)
            {
                ReprovisioningStartedEventArgs args = Assert.Single(reprovisioningStartedArgs);
                Assert.Equal(ErrorRetryability.IdentityTerminal, args.Exception.Retryability);
            }
        }
        [Fact]
        public async Task IdentityFaultDoesNotReprovisionADeviceThatWasNeverProvisioned()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            // Connect directly to a hub without provisioning, so this client holds no provisioning inputs it could
            // renew on its own.
            await connectionClient.ConnectToHubAsync(
                new ConnectionContext()
                {
                    AuthenticationProvider = CreateAuthenticationProvider(),
                    DeviceId = DeviceId,
                    IotHubHostName = FirstAssignedHub,
                    ConnectionProfile = IotHubConnectionType.Mqttv3,
                },
                cancellationToken: TestContext.Current.CancellationToken);

            int connectAttemptsBeforeFault = mockMqttClient.ConnectAttemptCount;

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            // This device was connected with credentials the application supplied directly, so there is no registration
            // for this client to renew on its own.
            Assert.Equal(0, mockDps.RegistrationCount);
            Assert.Equal(connectAttemptsBeforeFault, mockMqttClient.ConnectAttemptCount);
        }

        [Fact]
        public async Task IdentityFaultReportedToTheCallerDoesNotReprovision() //TODO huh?
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            // Provisioning succeeds, but the hub it assigns refuses this device's identity on the very first connect.
            mockMqttClient.OnConnect = connect => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = connect.HostName == GlobalDeviceEndpoint
                    ? MqttConnectReasonCode.Success
                    : MqttConnectReasonCode.NotAuthorized,
            });

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            DeviceException exception = await Assert.ThrowsAsync<DeviceException>(
                () => connectionClient.ProvisionAndConnectAsync(
                    CreateProvisioningSettings(),
                    CreateAuthenticationProvider(),
                    cancellationToken: TestContext.Current.CancellationToken));

            Assert.Equal(ErrorRetryability.IdentityTerminal, exception.Retryability);

            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            // The caller was told about the fault and decides what to do, so this client must not also be recovering from it.
            Assert.Equal(1, mockDps.RegistrationCount);
        }

        [Fact]
        public Task PendingPublishIsSentAfterReprovisioningRetriesPastATerminalFault()
        {
            return AssertPendingOperationIsSentAfterReprovisioningRetriesPastATerminalFaultAsync(
                (mockMqttClient, operationAttempted) =>
                {
                    // The registration flow's publishes must keep working. A feature client's first publish finds the
                    // connection gone, which is what makes it wait for this client to re-establish the connection, and
                    // the publish after that is sent normally once it has.
                    Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
                    int featurePublishAttempts = 0;
                    mockMqttClient.OnPublish = publish =>
                    {
                        if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                        {
                            return handleProvisioningPublishAsync.Invoke(publish);
                        }

                        if (Interlocked.Increment(ref featurePublishAttempts) == 1)
                        {
                            operationAttempted.TrySetResult();
                            throw new MqttClientNotConnectedException("mock client not connected exception");
                        }

                        return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
                    };
                },
                (connectionClient, cancellationToken) => connectionClient.PublishAsync(
                    new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" },
                    cancellationToken));
        }

        [Fact]
        public Task PendingSubscribeIsSentAfterReprovisioningRetriesPastATerminalFault()
        {
            return AssertPendingOperationIsSentAfterReprovisioningRetriesPastATerminalFaultAsync(
                (mockMqttClient, operationAttempted) =>
                {
                    // The registration flow's subscribes must keep working. A feature client's first subscribe finds
                    // the connection gone, which is what makes it wait for this client to re-establish the connection,
                    // and the subscribe after that is sent normally once it has.
                    int featureSubscribeAttempts = 0;
                    mockMqttClient.OnSubscribe = subscribe =>
                    {
                        if (subscribe.TopicFilters.Any(topicFilter => topicFilter.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal)))
                        {
                            return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
                        }

                        if (Interlocked.Increment(ref featureSubscribeAttempts) == 1)
                        {
                            operationAttempted.TrySetResult();
                            throw new MqttClientNotConnectedException("mock client not connected exception");
                        }

                        return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
                    };
                },
                (connectionClient, cancellationToken) => connectionClient.SubscribeAsync(
                    new MqttSubscribe($"devices/{DeviceId}/messages/devicebound/#", MqttQualityOfServiceLevel.AtLeastOnce),
                    cancellationToken));
        }

        [Fact]
        public Task PendingUnsubscribeIsSentAfterReprovisioningRetriesPastATerminalFault()
        {
            return AssertPendingOperationIsSentAfterReprovisioningRetriesPastATerminalFaultAsync(
                (mockMqttClient, operationAttempted) =>
                {
                    // The first unsubscribe finds the connection gone, which is what makes it wait for this client to
                    // re-establish the connection, and the unsubscribe after that is sent normally once it has.
                    int featureUnsubscribeAttempts = 0;
                    mockMqttClient.OnUnsubscribe = unsubscribe =>
                    {
                        if (Interlocked.Increment(ref featureUnsubscribeAttempts) == 1)
                        {
                            operationAttempted.TrySetResult();
                            throw new MqttClientNotConnectedException("mock client not connected exception");
                        }

                        return Task.FromResult(MqttObjectHelpers.CreateSuccessfulUnsuback(unsubscribe));
                    };
                },
                (connectionClient, cancellationToken) => connectionClient.UnsubscribeAsync(
                    new MqttUnsubscribe($"devices/{DeviceId}/messages/devicebound/#"),
                    cancellationToken));
        }

        [Fact]
        public async Task IdentityFaultSendsAPendingPublishOnceTheDeviceIsProvisionedAndConnectedAgain()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            string? currentHubHostName = null;
            mockMqttClient.OnConnect = connect =>
            {
                currentHubHostName = connect.HostName;

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            // The registration flow's publishes must keep working. A feature client's first publish finds the connection
            // gone, which is what makes it wait for this client to re-establish the connection, and every publish after
            // that is sent normally.
            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int publishAttempts = 0;
            string? hubThePublishWasSentTo = null;
            MqttPublish? sentPublish = null;

            // How many device presence flows had completed by the time the publish was actually sent. This is captured
            // where the publish reaches the wire rather than where the publish call returns, so that it cannot observe a
            // presence flow that completed after this publish was already on its way.
            int devicePresenceFlowsCompleted = 0;
            int devicePresenceFlowsCompletedWhenPublishWasSent = -1;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                if (Interlocked.Increment(ref publishAttempts) == 1)
                {
                    publishAttempted.TrySetResult();
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                hubThePublishWasSentTo = currentHubHostName;
                sentPublish = publish;
                devicePresenceFlowsCompletedWhenPublishWasSent = Volatile.Read(ref devicePresenceFlowsCompleted);

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // Watch the device presence flow that the reconnection runs. This is attached before the publish is started,
            // so it is invoked before the handler that releases the waiting publish is.
            connectionClient.DevicePresenceFlowCompletedAsync += args =>
            {
                Interlocked.Increment(ref devicePresenceFlowsCompleted);
                return Task.CompletedTask;
            };

            // A feature client, such as the telemetry client, publishes while the connection is gone, so this operation
            // is left waiting for this client to make the device present again. It runs on its own thread because that
            // wait blocks whichever thread the publish was started on.
            var publish = new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" };
            Task<MqttPublishAck> pendingPublish = Task.Run(
                () => connectionClient.PublishAsync(publish, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await publishAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // The hub rejects this device's identity, so this client registers again and connects to the hub it is
            // assigned this time, all while that publish waits.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            // The publish was only waiting for this device to be present again, so it must be sent now that it is.
            MqttPublishAck puback = await pendingPublish.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(MqttPublishAckReasonCode.Success, puback.ReasonCode);
            Assert.Equal(2, publishAttempts);
            Assert.Same(publish, sentPublish);

            // The publish was only released by the device presence flow that the reconnection ran, so that flow must
            // have completed before this publish call finished.
            Assert.Equal(1, Volatile.Read(ref devicePresenceFlowsCompleted));
            Assert.Equal(1, devicePresenceFlowsCompletedWhenPublishWasSent);

            // The one attempt that was actually sent went out over the connection to the newly assigned hub.
            Assert.Equal(SecondAssignedHub, hubThePublishWasSentTo);
            Assert.Equal(2, mockDps.RegistrationCount);
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
        }

        /// <summary>
        /// A feature operation that is pending while this device is re-provisioned to a different device ID must be sent
        /// with the newly assigned device ID in its topic, not the one the device had when the operation was started.
        /// </summary>
        [Theory]
        [InlineData("publish")]
        [InlineData("subscribe")]
        [InlineData("unsubscribe")]
        public async Task PendingOperationIsSentWithDeviceIdAssignedByReprovisioning(string operation)
        {
            const string FirstDeviceId = "firstDeviceId";
            const string SecondDeviceId = "secondDeviceId";
            string topicTemplate = $"devices/{IConnectionClient.DeviceIdPlaceholder}/messages/devicebound/#";

            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub)
            {
                AssignedDeviceIdSelector = registrationCount => registrationCount == 1 ? FirstDeviceId : SecondDeviceId,
            };

            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            // The first attempt finds the connection gone, which makes the operation wait while this device is
            // re-provisioned. Every attempt's topic is recorded as it reaches the wire.
            TaskCompletionSource operationAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            List<string> sentTopics = new();
            void RecordAttempt(string topic)
            {
                lock (sentTopics)
                {
                    sentTopics.Add(topic);
                    if (sentTopics.Count == 1)
                    {
                        operationAttempted.TrySetResult();
                        throw new MqttClientNotConnectedException("mock client not connected exception");
                    }
                }
            }

            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                RecordAttempt(publish.Topic);
                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
            mockMqttClient.OnSubscribe = subscribe =>
            {
                if (!subscribe.TopicFilters.Any(topicFilter => topicFilter.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal)))
                {
                    RecordAttempt(Assert.Single(subscribe.TopicFilters).Topic);
                }

                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
            };
            mockMqttClient.OnUnsubscribe = unsubscribe =>
            {
                RecordAttempt(Assert.Single(unsubscribe.TopicFilters));
                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulUnsuback(unsubscribe));
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(FirstDeviceId, connectionClient.GetCurrentConnectionContext()!.DeviceId);

            MqttPublish publish = new() { Topic = topicTemplate };
            MqttSubscribe subscribe = new(topicTemplate, MqttQualityOfServiceLevel.AtLeastOnce);
            MqttUnsubscribe unsubscribe = new(topicTemplate);
            Task pendingOperation = Task.Run(
                () => operation switch
                {
                    "publish" => connectionClient.PublishAsync(publish, TestContext.Current.CancellationToken),
                    "subscribe" => connectionClient.SubscribeAsync(subscribe, TestContext.Current.CancellationToken),
                    _ => (Task)connectionClient.UnsubscribeAsync(unsubscribe, TestContext.Current.CancellationToken),
                },
                TestContext.Current.CancellationToken);

            await operationAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // The hub rejects this device's identity, so this client re-provisions and is assigned a new device ID.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            await pendingOperation.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(SecondDeviceId, connectionClient.GetCurrentConnectionContext()!.DeviceId);
            lock (sentTopics)
            {
                Assert.Equal(
                    new[] { $"devices/{FirstDeviceId}/messages/devicebound/#", $"devices/{SecondDeviceId}/messages/devicebound/#" },
                    sentTopics);
            }

            // The caller's operation keeps its template so that it could be resolved again.
            Assert.Equal(topicTemplate, publish.Topic);
            Assert.Equal(topicTemplate, Assert.Single(subscribe.TopicFilters).Topic);
            Assert.Equal(topicTemplate, Assert.Single(unsubscribe.TopicFilters));
        }

        /// <summary>
        /// A publish's topic is validated on every attempt with the device ID that attempt resolves, so a topic that only
        /// becomes invalid once re-provisioning assigns a longer device ID is rejected rather than sent.
        /// </summary>
        [Fact]
        public async Task PendingPublishWhoseTopicBecomesInvalidAfterReprovisioningIsRejectedWithoutBeingSent()
        {
            const string FirstDeviceId = "short";
            const string SecondDeviceId = "aMuchLongerDeviceIdAssignedByReprovisioning";
            const int MaxTopicLength = 64;
            string topicTemplate = IConnectionClient.DeviceIdPlaceholder + "/" + new string('x', MaxTopicLength - FirstDeviceId.Length - 1);

            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub)
            {
                AssignedDeviceIdSelector = registrationCount => registrationCount == 1 ? FirstDeviceId : SecondDeviceId,
            };

            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            // The first attempt finds the connection gone, which makes the publish wait while this device is re-provisioned.
            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            List<string> sentTopics = new();
            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                lock (sentTopics)
                {
                    sentTopics.Add(publish.Topic);
                }

                publishAttempted.TrySetResult();
                throw new MqttClientNotConnectedException("mock client not connected exception");
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            List<string> validatedTopics = new();
            void ValidateTopic(string topic)
            {
                lock (validatedTopics)
                {
                    validatedTopics.Add(topic);
                }

                if (Encoding.UTF8.GetByteCount(topic) > MaxTopicLength)
                {
                    throw new ArgumentException("Topic too long.", nameof(topic));
                }
            }

            Task pendingPublish = Task.Run(
                () => connectionClient.PublishAsync(new MqttPublish() { Topic = topicTemplate }, ValidateTopic, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await publishAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // The hub rejects this device's identity, so this client re-provisions and is assigned a longer device ID.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            await Assert.ThrowsAsync<ArgumentException>(() => pendingPublish.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));

            Assert.Equal(SecondDeviceId, connectionClient.GetCurrentConnectionContext()!.DeviceId);
            string firstTopic = $"{FirstDeviceId}/{topicTemplate[(IConnectionClient.DeviceIdPlaceholder.Length + 1)..]}";
            string secondTopic = $"{SecondDeviceId}/{topicTemplate[(IConnectionClient.DeviceIdPlaceholder.Length + 1)..]}";
            lock (validatedTopics)
            {
                Assert.Equal(new[] { firstTopic, secondTopic }, validatedTopics);
            }

            // Only the first attempt, which was valid, reached the wire.
            lock (sentTopics)
            {
                Assert.Equal(firstTopic, Assert.Single(sentTopics));
            }
        }

        /// <summary>
        /// A QoS 1 PUBLISH, SUBSCRIBE or UNSUBSCRIBE to IoT hub whose connection is lost before its acknowledgement
        /// arrives, where the connection can then only be recovered by re-provisioning, must be held until this device
        /// is connected to its newly assigned hub and then sent again there.
        /// </summary>
        [Theory]
        [InlineData("publish", "identityFault", false)]
        [InlineData("subscribe", "identityFault", false)]
        [InlineData("unsubscribe", "identityFault", false)]
        [InlineData("publish", "hubUnreachable", false)]
        [InlineData("subscribe", "hubUnreachable", false)]
        [InlineData("unsubscribe", "hubUnreachable", false)]
        [InlineData("publish", "identityFault", true)]
        [InlineData("subscribe", "identityFault", true)]
        [InlineData("unsubscribe", "identityFault", true)]
        [InlineData("publish", "hubUnreachable", true)]
        [InlineData("subscribe", "hubUnreachable", true)]
        [InlineData("unsubscribe", "hubUnreachable", true)]
        public async Task OperationInterruptedBeforeAckIsHeldUntilReprovisionedAndResentToNewHub(string operation, string trigger, bool isMQTTv5)
        {
            const string FirstDeviceId = "firstDeviceId";
            const string SecondDeviceId = "secondDeviceId";
            string topicTemplate = $"ih/{IConnectionClient.DeviceIdPlaceholder}/srv/custom";
            string firstTopic = $"ih/{FirstDeviceId}/srv/custom";
            string secondTopic = $"ih/{SecondDeviceId}/srv/custom";

            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub)
            {
                TerminalRegistrationResultSelector = registrationCount => new()
                {
                    RegistrationId = RegistrationId,
                    DeviceId = registrationCount == 1 ? FirstDeviceId : SecondDeviceId,
                    AssignedHub = registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub,
                    Status = ProvisioningRegistrationStatus.Assigned,
                    ConnectionProfile = isMQTTv5 ? IotHubConnectionType.Mqttv5 : IotHubConnectionType.Mqttv3,
                },
            };

            TaskCompletionSource reprovisioningRegistrationStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseReprovisioningRegistration = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockDps.RegistrationRequested += async registrationCount =>
            {
                if (registrationCount == 2)
                {
                    reprovisioningRegistrationStarted.TrySetResult();
                    await releaseReprovisioningRegistration.Task;
                }
            };

            string? currentHubHostName = null;
            int firstHubConnects = 0;
            mockMqttClient.OnConnect = connect =>
            {
                // When the hub becomes unreachable, the first hub refuses every reconnect so that only re-provisioning
                // can recover the connection.
                if (trigger == "hubUnreachable"
                    && connect.HostName == FirstAssignedHub
                    && Interlocked.Increment(ref firstHubConnects) > 1)
                {
                    throw new Exception("simulated unreachable hub");
                }

                Volatile.Write(ref currentHubHostName, connect.HostName);
                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            // The first attempt is sent, but the connection drops before it is acknowledged, failing it the way MQTTnet
            // fails every operation still waiting for an acknowledgement. The drop can only be recovered from by
            // re-provisioning. Every attempt records the hub it was sent to.
            List<string?> hubsAttempted = new();
            List<string> topicsAttempted = new();
            Task? disconnection = null;
            void RecordAttempt(string topic)
            {
                lock (hubsAttempted)
                {
                    hubsAttempted.Add(Volatile.Read(ref currentHubHostName));
                    topicsAttempted.Add(topic);
                    if (hubsAttempted.Count == 1)
                    {
                        disconnection = mockMqttClient.SimulateServerDisconnectAsync(
                            trigger == "identityFault" ? MqttDisconnectReason.NotAuthorized : MqttDisconnectReason.ServerBusy);
                        throw new IOException("mock connection reset");
                    }
                }
            }

            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                if (publish.Topic == firstTopic || publish.Topic == secondTopic)
                {
                    RecordAttempt(publish.Topic);
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
            mockMqttClient.OnSubscribe = subscribe =>
            {
                if (subscribe.TopicFilters.Any(topicFilter => topicFilter.Topic == firstTopic || topicFilter.Topic == secondTopic))
                {
                    RecordAttempt(Assert.Single(subscribe.TopicFilters).Topic);
                }

                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
            };
            mockMqttClient.OnUnsubscribe = unsubscribe =>
            {
                RecordAttempt(Assert.Single(unsubscribe.TopicFilters));
                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulUnsuback(unsubscribe));
            };

            using ConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(maxHubConnectAttemptsBeforeReprovision: 3),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Task pendingOperation = Task.Run(
                () => operation switch
                {
                    "publish" => connectionClient.PublishAsync(new MqttPublish() { Topic = topicTemplate, QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce }, TestContext.Current.CancellationToken),
                    "subscribe" => connectionClient.SubscribeAsync(new MqttSubscribe(topicTemplate, MqttQualityOfServiceLevel.AtLeastOnce), TestContext.Current.CancellationToken),
                    _ => (Task)connectionClient.UnsubscribeAsync(new MqttUnsubscribe(topicTemplate), TestContext.Current.CancellationToken),
                },
                TestContext.Current.CancellationToken);

            await reprovisioningRegistrationStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            await disconnection!.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            bool operationRemainedPendingDuringRegistration = !pendingOperation.IsCompleted;
            releaseReprovisioningRegistration.TrySetResult();
            await pendingOperation.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.True(operationRemainedPendingDuringRegistration);
            Assert.Equal(2, mockDps.RegistrationCount);
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
            Assert.Equal(SecondDeviceId, connectionClient.GetCurrentConnectionContext()!.DeviceId);
            lock (hubsAttempted)
            {
                Assert.Equal(new[] { FirstAssignedHub, SecondAssignedHub }, hubsAttempted);
                Assert.Equal(new[] { firstTopic, secondTopic }, topicsAttempted);
            }
        }

        /// <summary>
        /// An operation that has read this device's ID for its topic must not be overtaken by a re-provisioning that
        /// assigns a different ID and connects to a different hub; otherwise the old ID would be sent over the new hub
        /// connection. Re-provisioning must instead wait for that operation, so every topic reaches the wire over a
        /// connection to the hub that assigned the ID in it.
        /// </summary>
        [Theory]
        [InlineData("publish")]
        [InlineData("subscribe")]
        [InlineData("unsubscribe")]
        public async Task ReprovisioningWaitsForOperationThatIsResolvingItsDeviceId(string operation)
        {
            const string FirstDeviceId = "firstDeviceId";
            const string SecondDeviceId = "secondDeviceId";
            string topicTemplate = $"devices/{IConnectionClient.DeviceIdPlaceholder}/messages/devicebound/#";

            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub)
            {
                AssignedDeviceIdSelector = registrationCount => registrationCount == 1 ? FirstDeviceId : SecondDeviceId,
            };

            string? connectedHostName = null;
            mockMqttClient.OnConnect = connect =>
            {
                Volatile.Write(ref connectedHostName, connect.HostName);
                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            // Every feature topic that reaches the wire is recorded along with the host of the connection it was sent
            // over. One that finds the connection gone is not sent, as a real client would refuse it.
            List<(string Topic, string? HostName)> sentTopics = new();
            void RecordAttempt(string topic)
            {
                if (!mockMqttClient.IsConnected())
                {
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                lock (sentTopics)
                {
                    sentTopics.Add((topic, Volatile.Read(ref connectedHostName)));
                }
            }

            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                RecordAttempt(publish.Topic);
                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
            mockMqttClient.OnSubscribe = subscribe =>
            {
                if (!subscribe.TopicFilters.Any(topicFilter => topicFilter.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal)))
                {
                    RecordAttempt(Assert.Single(subscribe.TopicFilters).Topic);
                }

                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
            };
            mockMqttClient.OnUnsubscribe = unsubscribe =>
            {
                RecordAttempt(Assert.Single(unsubscribe.TopicFilters));
                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulUnsuback(unsubscribe));
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(FirstDeviceId, connectionClient.GetCurrentConnectionContext()!.DeviceId);

            // Pause the operation's first attempt at the moment it reads this device's ID.
            TaskCompletionSource deviceIdBeingRead = new(TaskCreationOptions.RunContinuationsAsynchronously);
            using ManualResetEventSlim resumeDeviceIdRead = new(false);
            int deviceIdReadCount = 0;
            connectionClient.BeforeDeviceIdForTopicsRead = () =>
            {
                if (Interlocked.Increment(ref deviceIdReadCount) == 1)
                {
                    deviceIdBeingRead.TrySetResult();
                    resumeDeviceIdRead.Wait(s_testTimeout);
                }
            };

            MqttPublish publish = new() { Topic = topicTemplate };
            MqttSubscribe subscribe = new(topicTemplate, MqttQualityOfServiceLevel.AtLeastOnce);
            MqttUnsubscribe unsubscribe = new(topicTemplate);
            Task pendingOperation = Task.Run(
                () => operation switch
                {
                    "publish" => connectionClient.PublishAsync(publish, TestContext.Current.CancellationToken),
                    "subscribe" => connectionClient.SubscribeAsync(subscribe, TestContext.Current.CancellationToken),
                    _ => (Task)connectionClient.UnsubscribeAsync(unsubscribe, TestContext.Current.CancellationToken),
                },
                TestContext.Current.CancellationToken);

            await deviceIdBeingRead.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // The hub rejects this device's identity, so this client re-provisions and is assigned a new device ID on a
            // new hub. It must not get as far as connecting to Device Provisioning Service while the operation that has
            // read the old device ID could still be sent.
            int connectAttemptsBeforeFault = mockMqttClient.ConnectAttemptCount;
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await Task.Delay(TimeSpan.FromMilliseconds(500), TestContext.Current.CancellationToken);
            Assert.Equal(connectAttemptsBeforeFault, mockMqttClient.ConnectAttemptCount);
            Assert.Equal(FirstAssignedHub, Volatile.Read(ref connectedHostName));

            resumeDeviceIdRead.Set();

            await pendingOperation.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(SecondDeviceId, connectionClient.GetCurrentConnectionContext()!.DeviceId);
            lock (sentTopics)
            {
                Assert.Equal(
                    new (string, string?)[] { ($"devices/{SecondDeviceId}/messages/devicebound/#", SecondAssignedHub) },
                    sentTopics);
            }
        }

        /// <summary>
        /// While re-provisioning, this client is connected to Device Provisioning Service, so the underlying MQTT
        /// connection is up even though the device is not present on any hub. A feature operation started then must
        /// not be sent over that DPS connection; it must wait until the device is present on its hub again.
        /// </summary>
        [Fact]
        public async Task FeatureOperationWhileConnectedToDpsDuringReprovisioningWaitsForHub()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            // Hold the re-provisioning registration open so that this client stays connected to DPS.
            TaskCompletionSource reprovisioningRegistrationStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseReprovisioningRegistration = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockDps.RegistrationRequested += async registrationCount =>
            {
                if (registrationCount == 2)
                {
                    reprovisioningRegistrationStarted.TrySetResult();
                    await releaseReprovisioningRegistration.Task;
                }
            };

            string? currentHostName = null;
            mockMqttClient.OnConnect = connect =>
            {
                currentHostName = connect.HostName;
                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            List<string?> hostsTheTelemetryWasSentTo = new();
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                if (!mockMqttClient.IsConnected())
                {
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                lock (hostsTheTelemetryWasSentTo)
                {
                    hostsTheTelemetryWasSentTo.Add(currentHostName);
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };

            ConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });
            using TelemetryClient telemetryClient = new(connectionClient);

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // The hub rejects this device's identity, so this client re-provisions and is now connected to DPS.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await reprovisioningRegistrationStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(ConnectionEndpoint.DeviceProvisioningService, connectionClient.CurrentEndpoint);
            Assert.True(mockMqttClient.IsConnected());

            Task pendingTelemetry = Task.Run(
                () => telemetryClient.SendTelemetryAsync(new DeviceToCloudTelemetry() { Payload = Encoding.UTF8.GetBytes("hello") }, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            // Give the telemetry a chance to (wrongly) be sent over the DPS connection.
            await Task.WhenAny(pendingTelemetry, Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken));

            lock (hostsTheTelemetryWasSentTo)
            {
                Assert.Empty(hostsTheTelemetryWasSentTo);
            }

            Assert.False(pendingTelemetry.IsCompleted, "The telemetry should be waiting for the device to be present on its hub.");

            // Once re-provisioning finishes and the device is present on its new hub, the telemetry is sent there.
            releaseReprovisioningRegistration.TrySetResult();
            await pendingTelemetry.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            lock (hostsTheTelemetryWasSentTo)
            {
                Assert.Equal(SecondAssignedHub, Assert.Single(hostsTheTelemetryWasSentTo));
            }

            Assert.Equal(2, mockDps.RegistrationCount);
        }

        [Fact]
        public async Task FeatureOperationsDuringReprovisioningBackoffWaitForRecovery()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);
            ReprovisioningRetryDelayPolicy retryPolicy = new(TimeSpan.FromSeconds(2));

            int dpsConnectAttempts = 0;
            string? currentHostName = null;
            mockMqttClient.OnConnect = connect =>
            {
                Volatile.Write(ref currentHostName, connect.HostName);
                int dpsConnectAttempt = connect.HostName == GlobalDeviceEndpoint
                    ? Interlocked.Increment(ref dpsConnectAttempts)
                    : 0;
                return Task.FromResult(new MqttConnectAck()
                {
                    ResultCode = dpsConnectAttempt == 2 ? MqttConnectReasonCode.Banned : MqttConnectReasonCode.Success,
                });
            };

            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            List<string?> hostsFeatureOperationsWereSentTo = new();
            mockMqttClient.OnPublish = async publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return await handleProvisioningPublishAsync.Invoke(publish);
                }

                if (!mockMqttClient.IsConnected())
                {
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                lock (hostsFeatureOperationsWereSentTo)
                {
                    hostsFeatureOperationsWereSentTo.Add(Volatile.Read(ref currentHostName));
                }

                if (publish.Topic.StartsWith("$iothub/twin/GET/", StringComparison.Ordinal))
                {
                    string requestId = publish.Topic[(publish.Topic.IndexOf("$rid=", StringComparison.Ordinal) + "$rid=".Length)..];
                    await mockMqttClient.SimulatePublishReceivedAsync(new MqttPublish()
                    {
                        Topic = $"$iothub/twin/res/200/?$rid={requestId}",
                        Payload = Encoding.UTF8.GetBytes("{\"desired\":{\"$version\":5},\"reported\":{\"$version\":7}}"),
                    });
                }

                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            using ConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = retryPolicy,
            });
            using TelemetryClient telemetryClient = new(connectionClient);
            using TwinClient twinClient = new(connectionClient);

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await retryPolicy.ReprovisioningRetryDelayStarted.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
            Assert.True(connectionClient.IsConnectionTargetSet);

            // The twin client gets the twin upon each connection to an MQTTv3 IoT hub, including the first one.
            lock (hostsFeatureOperationsWereSentTo)
            {
                hostsFeatureOperationsWereSentTo.Clear();
            }

            Task telemetry = Task.Run(
                () => telemetryClient.SendTelemetryAsync(
                    new DeviceToCloudTelemetry() { Payload = Encoding.UTF8.GetBytes("hello") },
                    TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);
            Task twin = Task.Run(
                () => twinClient.GetTwinAsync(TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await Task.Delay(TimeSpan.FromMilliseconds(100), TestContext.Current.CancellationToken);

            Assert.False(telemetry.IsCompleted);
            Assert.False(twin.IsCompleted);

            await Task.WhenAll(telemetry, twin).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(2, mockDps.RegistrationCount);
            lock (hostsFeatureOperationsWereSentTo)
            {
                // The telemetry, the application's get twin request and the twin client's own get twin request upon reconnecting.
                Assert.True(hostsFeatureOperationsWereSentTo.Count >= 2);
                Assert.All(hostsFeatureOperationsWereSentTo, host => Assert.Equal(SecondAssignedHub, host));
            }
        }

        [Fact]
        public async Task ExplicitDisconnectDuringReprovisioningBackoffRejectsFeatureOperations()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);
            ReprovisioningRetryDelayPolicy retryPolicy = new(TimeSpan.FromSeconds(30));
            int dpsConnectAttempts = 0;
            mockMqttClient.OnConnect = connect => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = connect.HostName == GlobalDeviceEndpoint
                    && Interlocked.Increment(ref dpsConnectAttempts) == 2
                    ? MqttConnectReasonCode.Banned
                    : MqttConnectReasonCode.Success,
            });

            using ConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = retryPolicy,
            });
            using TelemetryClient telemetryClient = new(connectionClient);
            using TwinClient twinClient = new(connectionClient);

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(1, mockDps.RegistrationCount);
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await retryPolicy.ReprovisioningRetryDelayStarted.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
            Assert.True(connectionClient.IsConnectionTargetSet);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);

            Assert.False(connectionClient.IsConnectionTargetSet);
            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await telemetryClient.SendTelemetryAsync(
                    new DeviceToCloudTelemetry(),
                    TestContext.Current.CancellationToken));
            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await twinClient.GetTwinAsync(TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task ExplicitDisconnectDuringReprovisioningBackoffReleasesWaitingOperationsAndStopsReprovisioning()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            // Short enough that a re-provisioning loop that survived the disconnect would retry within the negative
            // test timeout below.
            ReprovisioningRetryDelayPolicy retryPolicy = new(TimeSpan.FromMilliseconds(500));
            int dpsConnectAttempts = 0;
            mockMqttClient.OnConnect = connect => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = connect.HostName == GlobalDeviceEndpoint
                    && Interlocked.Increment(ref dpsConnectAttempts) >= 2
                    ? MqttConnectReasonCode.Banned
                    : MqttConnectReasonCode.Success,
            });
            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int featurePublishAttempts = 0;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                if (Interlocked.Increment(ref featurePublishAttempts) == 1)
                {
                    publishAttempted.TrySetResult();
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                if (!mockMqttClient.IsConnected())
                {
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = retryPolicy,
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // This operation waits for the re-provisioning to make the device present again. It runs on its own thread
            // because that wait blocks the thread it is on.
            Task pendingPublish = Task.Run(
                () => connectionClient.PublishAsync(
                    new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" },
                    TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await publishAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            Assert.False(pendingPublish.IsCompleted);

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await retryPolicy.ReprovisioningRetryDelayStarted.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<OperationCanceledException>(() => pendingPublish.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));

            // Re-provisioning has stopped: no further connection is attempted to either DPS or any hub.
            int connectAttemptsAfterDisconnect = mockMqttClient.ConnectAttemptCount;
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);
            Assert.Equal(connectAttemptsAfterDisconnect, mockMqttClient.ConnectAttemptCount);
            Assert.False(mockMqttClient.IsConnected());
            Assert.False(connectionClient.IsConnectionTargetSet);
        }

        [Fact]
        public async Task ExplicitDisconnectWhileWaitingForDpsRegistrationResponseStopsReprovisioning()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);
            TaskCompletionSource reprovisioningRegistrationStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith("$dps/registrations/PUT/", StringComparison.Ordinal))
                {
                    // Return PUBACK but leave the registration-response wait unresolved.
                    reprovisioningRegistrationStarted.TrySetResult();
                    return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
                }

                return handleProvisioningPublishAsync.Invoke(publish);
            };

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await reprovisioningRegistrationStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(ConnectionEndpoint.DeviceProvisioningService, connectionClient.CurrentEndpoint);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken)
                .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.False(mockMqttClient.IsConnected());
            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
        }

        [Theory]
        [InlineData(false)]
        [InlineData(true)]
        public async Task ExplicitDisconnectWhileRecoveryHubSubscriptionIsPendingStopsReprovisioning(bool isMQTTv5)
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            _ = new MockDeviceProvisioningService(mockMqttClient, _ => FirstAssignedHub)
            {
                TerminalRegistrationResultSelector = _ => new()
                {
                    RegistrationId = RegistrationId,
                    DeviceId = DeviceId,
                    AssignedHub = FirstAssignedHub,
                    Status = ProvisioningRegistrationStatus.Assigned,
                    ConnectionProfile = isMQTTv5 ? IotHubConnectionType.Mqttv5 : IotHubConnectionType.Mqttv3,
                },
            };
            TaskCompletionSource recoveryHubSubscriptionStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<MqttSubscribeAck> releaseRecoveryHubSubscription = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            using ConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            int hubSubscriptionCount = 0;
            mockMqttClient.OnSubscribe = async subscribe =>
            {
                if (subscribe.TopicFilters.Any(filter => filter.Topic.StartsWith(isMQTTv5 ? "ih/" : "devices/", StringComparison.Ordinal))
                    && Interlocked.Increment(ref hubSubscriptionCount) == 1)
                {
                    recoveryHubSubscriptionStarted.TrySetResult();
                    return await releaseRecoveryHubSubscription.Task;
                }

                return MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
            };

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await recoveryHubSubscriptionStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken)
                .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.False(mockMqttClient.IsConnected());
            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
        }

        [Fact]
        public async Task ExplicitDisconnectDuringHubReconnectionReleasesWaitingOperationsAndStopsReconnecting()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            // Every reconnection to the hub is refused with a retryable code, so the connection layer keeps retrying it.
            int hubConnectAttempts = 0;
            mockMqttClient.OnConnect = connect => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = connect.HostName == FirstAssignedHub
                    && Interlocked.Increment(ref hubConnectAttempts) >= 2
                    ? MqttConnectReasonCode.ServerUnavailable
                    : MqttConnectReasonCode.Success,
            });

            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int featurePublishAttempts = 0;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                if (Interlocked.Increment(ref featurePublishAttempts) == 1)
                {
                    publishAttempted.TrySetResult();
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                if (!mockMqttClient.IsConnected())
                {
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(TimeSpan.FromMilliseconds(100)),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Task pendingPublish = Task.Run(
                () => connectionClient.PublishAsync(
                    new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" },
                    TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await publishAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy);

            // Let the connection layer make a few reconnection attempts while the publish waits for them.
            bool madeReconnectAttempts = SpinWait.SpinUntil(() => Volatile.Read(ref hubConnectAttempts) >= 3, s_testTimeout);
            Assert.True(madeReconnectAttempts);
            Assert.False(pendingPublish.IsCompleted);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<OperationCanceledException>(() => pendingPublish.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));

            // Reconnection has stopped.
            int connectAttemptsAfterDisconnect = mockMqttClient.ConnectAttemptCount;
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);
            Assert.Equal(connectAttemptsAfterDisconnect, mockMqttClient.ConnectAttemptCount);
            Assert.False(mockMqttClient.IsConnected());
        }

        [Fact]
        public async Task ExplicitDisconnectDuringSuccessfulHubReconnectionDisconnectsLateConnection()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            _ = new MockDeviceProvisioningService(mockMqttClient, _ => FirstAssignedHub);
            TaskCompletionSource reconnectionConnectStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseReconnectionConnect = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource lateConnectionDisconnected = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int hubConnectAttempts = 0;
            int allowLateConnectionCleanup = 0;

            mockMqttClient.OnConnect = async connect =>
            {
                if (connect.HostName == FirstAssignedHub && Interlocked.Increment(ref hubConnectAttempts) == 2)
                {
                    reconnectionConnectStarted.TrySetResult();
                    await releaseReconnectionConnect.Task;
                }

                return new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success };
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            mockMqttClient.OnDisconnect = _ =>
            {
                if (Volatile.Read(ref allowLateConnectionCleanup) != 0)
                {
                    lateConnectionDisconnected.TrySetResult();
                }

                return Task.CompletedTask;
            };

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy);
            await reconnectionConnectStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken)
                .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Volatile.Write(ref allowLateConnectionCleanup, 1);
            releaseReconnectionConnect.TrySetResult();

            await lateConnectionDisconnected.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.False(mockMqttClient.IsConnected());
            Assert.Equal(2, hubConnectAttempts);
        }

        [Fact]
        public async Task ExplicitDisconnectDuringAnInFlightReprovisioningConnectKeepsTheDeviceDisconnected()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            // The re-provisioning attempt's CONNECT to DPS is held in flight until the test lets the broker accept it,
            // which it only does after the application has asked to disconnect.
            TaskCompletionSource reprovisioningConnectStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseReprovisioningConnect = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int dpsConnectAttempts = 0;
            List<string> connectedHostNames = new();
            mockMqttClient.OnConnect = async connect =>
            {
                lock (connectedHostNames)
                {
                    connectedHostNames.Add(connect.HostName);
                }

                if (connect.HostName == GlobalDeviceEndpoint && Interlocked.Increment(ref dpsConnectAttempts) == 2)
                {
                    reprovisioningConnectStarted.TrySetResult();
                    await releaseReprovisioningConnect.Task;
                }

                return new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success };
            };
            Func<MqttPublish, Task<MqttPublishAck>> handleProvisioningPublishAsync = mockMqttClient.OnPublish!;
            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int featurePublishAttempts = 0;
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic.StartsWith(ProvisioningTopicPrefix, StringComparison.Ordinal))
                {
                    return handleProvisioningPublishAsync.Invoke(publish);
                }

                if (Interlocked.Increment(ref featurePublishAttempts) == 1)
                {
                    publishAttempted.TrySetResult();
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                if (!mockMqttClient.IsConnected())
                {
                    throw new MqttClientNotConnectedException("mock client not connected exception");
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Task pendingPublish = Task.Run(
                () => connectionClient.PublishAsync(
                    new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" },
                    TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await publishAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            Assert.False(pendingPublish.IsCompleted);

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await reprovisioningConnectStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Task disconnect = connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);

            // The waiting operation is released straight away, without waiting for the in-flight connect to finish.
            await Assert.ThrowsAsync<OperationCanceledException>(() => pendingPublish.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));

            // An operation started while the disconnect is still in progress fails fast rather than waiting for the
            // recovery that the disconnect is stopping.
            Assert.False(disconnect.IsCompleted);
            await Assert.ThrowsAsync<MqttClientNotConnectedException>(
                () => connectionClient.PublishAsync(
                    new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" },
                    TestContext.Current.CancellationToken).WaitAsync(s_testTimeout, TestContext.Current.CancellationToken));

            releaseReprovisioningConnect.TrySetResult();
            await disconnect.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // The connect that completed after the disconnect was requested did not lead anywhere: the device never
            // connected to a newly assigned hub, and is left disconnected.
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);
            Assert.False(mockMqttClient.IsConnected());
            lock (connectedHostNames)
            {
                Assert.DoesNotContain(SecondAssignedHub, connectedHostNames);
            }

            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
            Assert.False(connectionClient.IsConnectionTargetSet);
        }

        [Fact]
        public async Task DetachedRecoveryHandlerDisconnectWaitsForRecoveryToStop()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            _ = new MockDeviceProvisioningService(mockMqttClient, _ => FirstAssignedHub);
            TaskCompletionSource recoveryHubConnectStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseRecoveryHubConnect = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<Task> disconnectStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int hubConnectAttempts = 0;
            mockMqttClient.OnConnect = async connect =>
            {
                if (connect.HostName == FirstAssignedHub && Interlocked.Increment(ref hubConnectAttempts) == 2)
                {
                    recoveryHubConnectStarted.TrySetResult();
                    await releaseRecoveryHubConnect.Task;
                }

                return new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success };
            };

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            connectionClient.ReprovisioningStartedAsync += args =>
            {
                _ = Task.Run(async () =>
                {
                    await recoveryHubConnectStarted.Task;
                    disconnectStarted.TrySetResult(connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken));
                });

                return Task.CompletedTask;
            };

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await recoveryHubConnectStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Task disconnect = await disconnectStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            try
            {
                Assert.False(disconnect.IsCompleted);
            }
            finally
            {
                releaseRecoveryHubConnect.TrySetResult();
            }

            await disconnect.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.False(mockMqttClient.IsConnected());
            Assert.Equal(ConnectionEndpoint.None, connectionClient.CurrentEndpoint);
        }

        [Fact]
        public async Task ExplicitDisconnectDuringACanceledReprovisioningConnectDoesNotRaiseConnectionFaulted()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            _ = new MockDeviceProvisioningService(mockMqttClient, _ => FirstAssignedHub);
            TaskCompletionSource reprovisioningConnectStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int dpsConnectAttempts = 0;

            mockMqttClient.ConnectingAsync += async (connect, cancellationToken) =>
            {
                if (connect.HostName == GlobalDeviceEndpoint && Interlocked.Increment(ref dpsConnectAttempts) == 2)
                {
                    reprovisioningConnectStarted.TrySetResult();
                    await Task.Delay(Timeout.Infinite, cancellationToken);
                }

                return connect;
            };
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new AbandonRetryPolicy(),
            });
            TaskCompletionSource connectionFaulted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.ConnectionFaultedAsync += _ =>
            {
                connectionFaulted.TrySetResult();
                return Task.CompletedTask;
            };

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            await reprovisioningConnectStarted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken)
                .WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.False(connectionFaulted.Task.IsCompleted);
            Assert.False(mockMqttClient.IsConnected());
        }

        /// <summary>
        /// A feature client operation issued before this client has ever connected -- so nothing is maintaining or
        /// recovering a connection -- must fail fast with the underlying not-connected error rather than block forever
        /// waiting for a reconnection that is never coming.
        /// </summary>
        [Fact]
        public async Task FeatureOperationBeforeConnectingFailsFastInsteadOfHanging()
        {
            using MockConnectionMqttClient mockMqttClient = new();

            // Nothing has connected this client, so the underlying client is not connected and a publish fails this way.
            mockMqttClient.OnPublish = _ => throw new MqttClientNotConnectedException("mock client not connected exception");

            using TestConnectionClient connectionClient = new(new() { MqttClient = mockMqttClient });

            // Run the publish on its own thread: if the fail-fast were missing, the call would block that thread waiting
            // for a reconnection, and the WaitAsync below would time out (failing this test) rather than hang the runner.
            var publish = new MqttPublish() { Topic = $"devices/{DeviceId}/messages/events/" };
            Task<MqttPublishAck> publishTask = Task.Run(
                () => connectionClient.PublishAsync(publish, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<MqttClientNotConnectedException>(
                async () => await publishTask.WaitAsync(s_negativeTestTimeout, TestContext.Current.CancellationToken));
        }

        /// <summary>
        /// Provision and connect a device, start an operation that finds the connection gone and waits for it to come
        /// back, then fault that connection on this device's identity and refuse the first re-provisioning attempt for a
        /// terminal reason. Re-provisioning is persistent (matching the C client's needs_reprovision loop), so it must
        /// retry past that terminal fault rather than give up, and the waiting operation is sent once a later attempt
        /// re-establishes the connection.
        /// </summary>
        /// <param name="failOperationWhileDisconnectedThenSucceed">
        /// Makes the mock report the operation under test as attempted (and failed) while this client is not connected,
        /// then let it succeed after the connection is re-established. It is given the source to signal once that first
        /// attempt has been made.
        /// </param>
        /// <param name="startPendingOperation">Starts the operation under test on the connection client.</param>
        private static async Task AssertPendingOperationIsSentAfterReprovisioningRetriesPastATerminalFaultAsync(
            Action<MockConnectionMqttClient, TaskCompletionSource> failOperationWhileDisconnectedThenSucceed,
            Func<TestConnectionClient, CancellationToken, Task> startPendingOperation)
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            int dpsConnectAttempts = 0;
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName != GlobalDeviceEndpoint)
                {
                    return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
                }

                // The first registration succeeds so that this device gets connected to a hub. The re-provisioning that
                // the identity fault starts is refused once for a terminal reason, which must be retried rather than
                // given up on, and the attempt after that succeeds and assigns the device to a new hub.
                int attempt = Interlocked.Increment(ref dpsConnectAttempts);
                return Task.FromResult(new MqttConnectAck()
                {
                    ResultCode = attempt == 2 ? MqttConnectReasonCode.Banned : MqttConnectReasonCode.Success,
                });
            };

            TaskCompletionSource operationAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            failOperationWhileDisconnectedThenSucceed(mockMqttClient, operationAttempted);

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // A feature client, such as the telemetry client, sends this while the connection is gone, so the operation
            // is left waiting for this client to make the device present again. It runs on its own thread because that
            // wait blocks whichever thread the operation was started on.
            Task pendingOperation = Task.Run(
                () => startPendingOperation(connectionClient, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);

            await operationAttempted.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // The hub rejects this device's identity, so this client starts re-provisioning while that operation waits.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            // The first re-provisioning attempt hit a terminal fault, but re-provisioning is persistent, so a later
            // attempt re-established the connection and the waiting operation was sent rather than canceled.
            await pendingOperation.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(3, Volatile.Read(ref dpsConnectAttempts));
            Assert.Equal(2, mockDps.RegistrationCount);
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
        }

        [Fact]
        public async Task ReprovisioningRetriesPastATerminalFaultWithoutRaisingConnectionFaulted()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            int dpsConnectAttempts = 0;
            TaskCompletionSource connectedToSecondHub = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == SecondAssignedHub)
                {
                    connectedToSecondHub.TrySetResult();
                }

                if (connect.HostName != GlobalDeviceEndpoint)
                {
                    return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
                }

                // The first registration succeeds so that this device gets connected to a hub. The re-provisioning that
                // the identity fault starts is refused once for a terminal reason, which must be retried rather than
                // surfaced to the application, and the attempt after that succeeds and assigns the device to a new hub.
                int attempt = Interlocked.Increment(ref dpsConnectAttempts);
                return Task.FromResult(new MqttConnectAck()
                {
                    ResultCode = attempt == 2 ? MqttConnectReasonCode.Banned : MqttConnectReasonCode.Success,
                });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });

            bool connectionFaultedRaised = false;
            connectionClient.ConnectionFaultedAsync += args =>
            {
                connectionFaultedRaised = true;
                return Task.CompletedTask;
            };

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // The hub rejects this device's identity, so this client starts re-provisioning. The first re-provisioning
            // attempt hits a terminal error of its own, but a terminal fault during re-provisioning must not be surfaced
            // to the application: re-provisioning keeps retrying until it recovers (just like the C client).
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            await connectedToSecondHub.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            // Give any erroneous connection-faulted notification a chance to surface before asserting it never does.
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            Assert.False(connectionFaultedRaised, "A terminal fault during re-provisioning must not be surfaced while re-provisioning keeps retrying.");
            Assert.Equal(3, Volatile.Read(ref dpsConnectAttempts));
            Assert.Equal(2, mockDps.RegistrationCount);
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
        }

        [Fact]
        public async Task ProvisionAndConnectFromRecoveryFaultHandlerStartsANewHubSession()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub)
            {
                TerminalRegistrationResultSelector = registrationCount => registrationCount == 2
                    ? new DeviceRegistrationResult()
                    {
                        RegistrationId = RegistrationId,
                        Status = ProvisioningRegistrationStatus.Failed,
                    }
                    : null,
            };

            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            using ConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new AbandonRetryPolicy(),
            });

            TaskCompletionSource<ConnectionContext> reconnected = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.ConnectionFaultedAsync += async _ =>
            {
                try
                {
                    await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);
                    ConnectionContext context = await connectionClient.ProvisionAndConnectAsync(
                        CreateProvisioningSettings(),
                        CreateAuthenticationProvider(),
                        cancellationToken: TestContext.Current.CancellationToken);
                    reconnected.TrySetResult(context);
                }
                catch (Exception e)
                {
                    reconnected.TrySetException(e);
                }
            };

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // The identity fault starts recovery. Its registration fails permanently, so the fault callback explicitly
            // disconnects and provisions again; that fresh hub session must not inherit recovery's canceled token.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);
            ConnectionContext reconnectedContext = await reconnected.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(2, mockDps.RegistrationCount);
            Assert.Equal(FirstAssignedHub, reconnectedContext.IotHubHostName);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
        }

        [Fact]
        public async Task ReprovisioningBackoffHonorsTheServiceRetryAfterAsAFloor()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub)
            {
                // The first registration succeeds so that this device gets connected to a hub. Every re-provisioning
                // attempt after it (registration 2 and on) completes with a terminal "failed" status, so recovery never
                // succeeds and the delay between consecutive attempts stays observable.
                TerminalRegistrationResultSelector = registrationCount => registrationCount == 1
                    ? null
                    : new DeviceRegistrationResult()
                    {
                        RegistrationId = RegistrationId,
                        Status = ProvisioningRegistrationStatus.Failed,
                    },

                // The service asks to be left alone for a second on each terminal response, which must floor the
                // re-provisioning backoff.
                TerminalRetryAfterSeconds = 1,
            };

            // Record when each re-provisioning registration (registration 2 and on) arrives so that the delay between
            // two consecutive attempts can be measured.
            List<DateTime> reprovisioningRegistrationTimes = new();
            TaskCompletionSource twoReprovisioningAttemptsSeen = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockDps.RegistrationRequested += registrationCount =>
            {
                if (registrationCount >= 2)
                {
                    lock (reprovisioningRegistrationTimes)
                    {
                        reprovisioningRegistrationTimes.Add(DateTime.UtcNow);
                        if (reprovisioningRegistrationTimes.Count == 2)
                        {
                            twoReprovisioningAttemptsSeen.TrySetResult();
                        }
                    }
                }

                return Task.CompletedTask;
            };

            // A policy that retries with no backoff of its own, so any delay between attempts can only come from the
            // service's Retry-After acting as a floor.
            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(1, mockDps.RegistrationCount);

            // The hub rejects this device's identity, so this client starts re-provisioning. Every attempt fails, so the
            // loop keeps retrying; the service asked for a one-second Retry-After, which must floor the policy's zero
            // backoff -- mirroring the C client, where the service's retry-after wins when it is longer than the policy's.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.NotAuthorized);

            await twoReprovisioningAttemptsSeen.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            TimeSpan gapBetweenAttempts;
            lock (reprovisioningRegistrationTimes)
            {
                gapBetweenAttempts = reprovisioningRegistrationTimes[1] - reprovisioningRegistrationTimes[0];
            }

            // Without the floor these attempts would fire back-to-back under the zero-backoff policy; the service's
            // one-second Retry-After forces them at least that far apart (allowing for scheduling slack).
            Assert.True(
                gapBetweenAttempts >= TimeSpan.FromMilliseconds(800),
                $"Expected consecutive re-provisioning attempts to be at least ~1s apart because of the service's Retry-After, but they were {gapBetweenAttempts.TotalMilliseconds:F0}ms apart.");
        }

        [Fact]
        public async Task HubUnreachableForTheConfiguredAttemptsReprovisionsAndConnectsToNewlyAssignedHub()
        {
            const uint threshold = 3;

            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, registrationCount => registrationCount == 1 ? FirstAssignedHub : SecondAssignedHub);

            TaskCompletionSource connectedToSecondHub = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int firstHubConnects = 0;
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == SecondAssignedHub)
                {
                    connectedToSecondHub.TrySetResult();
                    return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
                }

                // The first hub accepts the initial connect so this device is connected, then stops answering -- it
                // was vacated service-side, so every reconnect fails with a retryable transport error rather than a
                // rejection of this device's identity. DPS keeps answering throughout.
                if (connect.HostName == FirstAssignedHub && Interlocked.Increment(ref firstHubConnects) > 1)
                {
                    throw new Exception("simulated unreachable hub");
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(maxHubConnectAttemptsBeforeReprovision: threshold),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // The hub stops answering mid-session for a benign, retryable reason, so the connection layer reconnects
            // rather than faulting. Every reconnect fails, and once the configured number of attempts has been spent,
            // this client re-provisions instead of retrying the unreachable hub forever.
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy);

            await connectedToSecondHub.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);

            Assert.Equal(2, mockDps.RegistrationCount);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
            Assert.Equal(SecondAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
        }

        [Fact]
        public async Task HubUnreachableDoesNotReprovisionWhenTheThresholdIsDisabled()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            int firstHubConnects = 0;
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName == FirstAssignedHub && Interlocked.Increment(ref firstHubConnects) > 1)
                {
                    throw new Exception("simulated unreachable hub");
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                // Zero (the ImmediateRetryPolicy default) disables the fallback, so the hub is retried indefinitely and
                // this device never re-provisions.
                ConnectionRetryPolicy = new ImmediateRetryPolicy(TimeSpan.FromMilliseconds(20)),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy);
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            // The hub has been retried many times over, but with the fallback disabled this device never crosses over
            // to Device Provisioning Service.
            Assert.Equal(1, mockDps.RegistrationCount);
            Assert.True(firstHubConnects > 1, "The connection layer should have kept retrying the unreachable hub.");
        }

        [Fact]
        public async Task HubReachableAgainBeforeTheThresholdDoesNotReprovision()
        {
            const uint threshold = 5;

            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => FirstAssignedHub);

            TaskCompletionSource reconnectedToFirstHub = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int firstHubConnects = 0;
            mockMqttClient.OnConnect = connect =>
            {
                if (connect.HostName != FirstAssignedHub)
                {
                    return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
                }

                // Initial connect succeeds (1), the next two reconnects fail, then the hub answers again (4). Two
                // failures is short of the threshold, so the counter must reset on that success rather than carry over.
                int attempt = Interlocked.Increment(ref firstHubConnects);
                if (attempt == 2 || attempt == 3)
                {
                    throw new Exception("temporarily unreachable hub");
                }

                if (attempt == 4)
                {
                    reconnectedToFirstHub.TrySetResult();
                }

                return Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });
            };

            using TestConnectionClient connectionClient = new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ImmediateRetryPolicy(maxHubConnectAttemptsBeforeReprovision: threshold),
            });

            await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy);

            await reconnectedToFirstHub.Task.WaitAsync(s_testTimeout, TestContext.Current.CancellationToken);
            await Task.Delay(s_negativeTestTimeout, TestContext.Current.CancellationToken);

            // The hub came back within the threshold, so this device reconnected to the same hub without re-provisioning.
            Assert.Equal(1, mockDps.RegistrationCount);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
            Assert.Equal(FirstAssignedHub, connectionClient.GetCurrentConnectionContext()!.IotHubHostName);
        }

        [Fact]
        public async Task ProvisionAndConnectUsesSeededConnectionContextAndSkipsProvisioning()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => SecondAssignedHub);

            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            ConnectionContext seededConnectionContext = new()
            {
                AuthenticationProvider = CreateAuthenticationProvider(),
                DeviceId = DeviceId,
                IotHubHostName = FirstAssignedHub,
                ConnectionProfile = IotHubConnectionType.Mqttv3,
            };

            using TestConnectionClient connectionClient = new(
                new() { MqttClient = mockMqttClient },
                seededConnectionContext);

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // The seeded assignment connected, so this device connected directly without provisioning.
            Assert.Same(seededConnectionContext, connectionContext);
            Assert.Equal(FirstAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(0, mockDps.RegistrationCount);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
        }

        [Fact]
        public async Task ProvisionAndConnectFallsBackToProvisioningWhenSeededContextCannotConnect()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => SecondAssignedHub);

            // The seeded assignment rejects this device's identity; Device Provisioning Service and the newly assigned
            // hub accept it.
            mockMqttClient.OnConnect = connect => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = connect.HostName == FirstAssignedHub
                    ? MqttConnectReasonCode.NotAuthorized
                    : MqttConnectReasonCode.Success,
            });

            ConnectionContext seededConnectionContext = new()
            {
                AuthenticationProvider = CreateAuthenticationProvider(),
                DeviceId = DeviceId,
                IotHubHostName = FirstAssignedHub,
                ConnectionProfile = IotHubConnectionType.Mqttv3,
            };

            using TestConnectionClient connectionClient = new(
                new() { MqttClient = mockMqttClient },
                seededConnectionContext);

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                cancellationToken: TestContext.Current.CancellationToken);

            // The seeded assignment could not connect, so this device provisioned for a fresh one and connected to it.
            Assert.Equal(1, mockDps.RegistrationCount);
            Assert.Equal(SecondAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
        }

        [Fact]
        public async Task ProvisionAndConnectWithForceProvisioningSkipsSeededContext()
        {
            using MockConnectionMqttClient mockMqttClient = new();
            MockDeviceProvisioningService mockDps = new(mockMqttClient, _ => SecondAssignedHub);

            // Every hub, including the seeded assignment, would accept this device; forcing provisioning must still skip
            // the seeded assignment and go straight to Device Provisioning Service.
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck() { ResultCode = MqttConnectReasonCode.Success });

            ConnectionContext seededConnectionContext = new()
            {
                AuthenticationProvider = CreateAuthenticationProvider(),
                DeviceId = DeviceId,
                IotHubHostName = FirstAssignedHub,
                ConnectionProfile = IotHubConnectionType.Mqttv3,
            };

            using TestConnectionClient connectionClient = new(
                new() { MqttClient = mockMqttClient },
                seededConnectionContext);

            ConnectionContext connectionContext = await connectionClient.ProvisionAndConnectAsync(
                CreateProvisioningSettings(),
                CreateAuthenticationProvider(),
                forceProvisioning: true,
                cancellationToken: TestContext.Current.CancellationToken);

            // Provisioning was forced, so this device provisioned and connected to the assigned hub rather than the
            // seeded one, even though the seeded assignment would have connected.
            Assert.Equal(1, mockDps.RegistrationCount);
            Assert.Equal(SecondAssignedHub, connectionContext.IotHubHostName);
            Assert.Equal(ConnectionEndpoint.IotHub, connectionClient.CurrentEndpoint);
        }

        private static AbstractConnectionClient CreateCredentialFallbackClient(MockConnectionMqttClient mqttClient, bool useNativeClient)
        {
            return useNativeClient
                ? new Device.MQTTv5.Connection.ConnectionClient(new()
                {
                    MqttClient = mqttClient,
                    ConnectionRetryPolicy = new ImmediateRetryPolicy(),
                })
                : new ConnectionClient(new()
                {
                    MqttClient = mqttClient,
                    ConnectionRetryPolicy = new ImmediateRetryPolicy(),
                });
        }

        private static ProvisioningSettings CreateProvisioningSettings()
        {
            return new ProvisioningSettings(IdScope)
            {
                RegistrationId = RegistrationId,
                GlobalEndpointAddress = GlobalDeviceEndpoint,
            };
        }

        private static X509AuthenticationProvider CreateAuthenticationProvider()
        {
            using RSA key = RSA.Create(2048);
            var certificateRequest = new CertificateRequest($"CN={RegistrationId}", key, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1);
            X509Certificate2 certificate = certificateRequest.CreateSelfSigned(DateTimeOffset.UtcNow.AddDays(-1), DateTimeOffset.UtcNow.AddDays(1));

            return new X509AuthenticationProvider(certificate, null);
        }

        /// <summary>
        /// A retry policy that retries forever after a fixed (by default zero) delay, so that a test can drive many
        /// reconnection attempts quickly without waiting out the production exponential backoff.
        /// </summary>
        private sealed class ImmediateRetryPolicy : IRetryPolicy
        {
            private readonly TimeSpan _delay;
            private readonly uint _maxHubConnectAttemptsBeforeReprovision;

            public ImmediateRetryPolicy(TimeSpan? delay = null, uint maxHubConnectAttemptsBeforeReprovision = 0)
            {
                _delay = delay ?? TimeSpan.Zero;
                _maxHubConnectAttemptsBeforeReprovision = maxHubConnectAttemptsBeforeReprovision;
            }

            public ImmediateRetryPolicy(uint maxHubConnectAttemptsBeforeReprovision)
                : this(null, maxHubConnectAttemptsBeforeReprovision)
            {
            }

            public RetryGuidance GetRetryGuidance(uint currentRetryCount, Exception? lastException, ConnectionEndpoint connectionEndpoint, out TimeSpan retryDelay)
            {
                retryDelay = _delay;

                if (connectionEndpoint == ConnectionEndpoint.IotHub
                    && _maxHubConnectAttemptsBeforeReprovision > 0
                    && currentRetryCount > _maxHubConnectAttemptsBeforeReprovision)
                {
                    return RetryGuidance.Reprovision;
                }

                return RetryGuidance.Retry;
            }
        }

        /// <summary>
        /// A retry policy that retries immediately, except that it backs off by a fixed delay between re-provisioning
        /// attempts and signals when the first such backoff starts.
        /// </summary>
        private sealed class ReprovisioningRetryDelayPolicy : IRetryPolicy
        {
            private readonly TimeSpan _reprovisioningRetryDelay;
            private readonly TaskCompletionSource _reprovisioningRetryDelayStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);

            public ReprovisioningRetryDelayPolicy(TimeSpan reprovisioningRetryDelay)
            {
                _reprovisioningRetryDelay = reprovisioningRetryDelay;
            }

            public Task ReprovisioningRetryDelayStarted => _reprovisioningRetryDelayStarted.Task;

            public RetryGuidance GetRetryGuidance(uint currentRetryCount, Exception? lastException, ConnectionEndpoint connectionEndpoint, out TimeSpan retryDelay)
            {
                if (connectionEndpoint == ConnectionEndpoint.DeviceProvisioningService)
                {
                    retryDelay = _reprovisioningRetryDelay;
                    _reprovisioningRetryDelayStarted.TrySetResult();
                }
                else
                {
                    retryDelay = TimeSpan.Zero;
                }

                return RetryGuidance.Retry;
            }
        }

        /// Stands in for a SAS-token provider: each request for boot credentials returns a distinct password, so a test
        /// can tell whether a connect attempt presented newly minted credentials or replayed earlier ones.
        /// </summary>
        private sealed class CountingBootAuthenticationProvider : AuthenticationProvider
        {
            private int _bootCredentialRequests;

            public int BootCredentialRequests => Volatile.Read(ref _bootCredentialRequests);

            public override Task<AuthenticationCredentials> GetPrimaryBootAuthenticationCredentialsAsync(CancellationToken cancellationToken = default)
            {
                int request = Interlocked.Increment(ref _bootCredentialRequests);
                return Task.FromResult(new AuthenticationCredentials() { Password = Encoding.UTF8.GetBytes($"boot-{request}") });
            }

            public override Task<AuthenticationCredentials> GetPrimaryOperationalAuthenticationCredentialsAsync(string hostName, string deviceId, IReadOnlyList<string>? issuedClientCertificates, CancellationToken cancellationToken = default)
            {
                return Task.FromResult(new AuthenticationCredentials() { Password = Encoding.UTF8.GetBytes("operational") });
            }

            public override string GetRegistrationId() => RegistrationId;
        }

        /// <summary>
        /// Labels each set of credentials in its password ("primary-hub", "secondary-boot", ...), so a test can tell which
        /// set a connect attempt presented.
        /// </summary>
        private sealed class PrimaryAndSecondaryAuthenticationProvider : AuthenticationProvider
        {
            public override Task<AuthenticationCredentials> GetPrimaryBootAuthenticationCredentialsAsync(CancellationToken cancellationToken = default) => Task.FromResult(Create("primary-boot"));

            public override Task<AuthenticationCredentials?> GetSecondaryBootAuthenticationCredentialsAsync(CancellationToken cancellationToken = default) => Task.FromResult<AuthenticationCredentials?>(Create("secondary-boot"));

            public override Task<AuthenticationCredentials> GetPrimaryOperationalAuthenticationCredentialsAsync(string hostName, string deviceId, IReadOnlyList<string>? issuedClientCertificates, CancellationToken cancellationToken = default)
            {
                return Task.FromResult(Create("primary-hub"));
            }

            public override Task<AuthenticationCredentials?> GetSecondaryOperationalAuthenticationCredentialsAsync(string hostName, string deviceId, IReadOnlyList<string>? issuedClientCertificates, CancellationToken cancellationToken = default)
            {
                return Task.FromResult<AuthenticationCredentials?>(Create("secondary-hub"));
            }

            public override string GetRegistrationId() => RegistrationId;

            private static AuthenticationCredentials Create(string label) => new() { Password = Encoding.UTF8.GetBytes(label) };
        }

        private static string ConnectAttempt(MqttConnect connect) => $"{connect.HostName}:{Encoding.UTF8.GetString(connect.Password!)}";

        /// <summary>
        /// A retry policy that abandons retrying on the very first failure, so that a test can drive a recovery loop to
        /// give up immediately rather than retrying forever under the default indefinite policy.
        /// </summary>
        private sealed class AbandonRetryPolicy : IRetryPolicy
        {
            public RetryGuidance GetRetryGuidance(uint currentRetryCount, Exception? lastException, ConnectionEndpoint connectionEndpoint, out TimeSpan retryDelay)
            {
                retryDelay = TimeSpan.Zero;
                return RetryGuidance.AbandonRetry;
            }
        }

        /// <summary>
        /// The Device Provisioning Service half of the MQTT registration flow: it answers each registration request with
        /// an "assigning" status and each status poll with the hub that the device was assigned.
        /// </summary>
        private sealed class MockDeviceProvisioningService
        {
            private const string RegisterTopicPrefix = "$dps/registrations/PUT/";
            private const string GetOperationStatusTopicPrefix = "$dps/registrations/GET/";
            private const string OperationId = "someOperationId";

            private readonly MockConnectionMqttClient _mqttClient;
            private readonly Func<int, string> _assignedHubSelector;
            private readonly IotHubConnectionType _connectionProfile;

            private int _registrationCount;

            public MockDeviceProvisioningService(
                MockConnectionMqttClient mqttClient,
                Func<int, string> assignedHubSelector,
                IotHubConnectionType connectionProfile = IotHubConnectionType.Mqttv3)
            {
                _mqttClient = mqttClient;
                _assignedHubSelector = assignedHubSelector;
                _connectionProfile = connectionProfile;
                _mqttClient.OnPublish = HandlePublishAsync;
            }

            /// <summary>How many registrations this service has been asked to start.</summary>
            public int RegistrationCount => Volatile.Read(ref _registrationCount);

            /// <summary>
            /// When set, the registration poll completes with this terminal result (for example a "failed" status with
            /// no hub assignment) instead of assigning the device to a hub. Lets a test drive the non-"assigned"
            /// provisioning path.
            /// </summary>
            public DeviceRegistrationResult? TerminalRegistrationResult { get; set; }

            /// <summary>
            /// When set, chooses the terminal registration result for each registration (given the running registration
            /// count), overriding <see cref="TerminalRegistrationResult"/>. Returning null falls back to the default
            /// "assigned" result, so a test can let the first registration succeed and later ones fail.
            /// </summary>
            public Func<int, DeviceRegistrationResult?>? TerminalRegistrationResultSelector { get; set; }

            /// <summary>
            /// When set, chooses the device ID each registration assigns (given the running registration count), so a
            /// test can re-provision this device to a different device ID. Defaults to always assigning the same one.
            /// </summary>
            public Func<int, string>? AssignedDeviceIdSelector { get; set; }

            /// <summary>
            /// When set, the terminal status poll's response topic carries this many seconds as its Retry-After, letting
            /// a test drive the service's retry-after guidance.
            /// </summary>
            public int? TerminalRetryAfterSeconds { get; set; }

            /// <summary>
            /// Raised with the running registration count each time a registration request arrives, before it is
            /// answered, so that a test can hold the flow open.
            /// </summary>
            public event Func<int, Task>? RegistrationRequested;

            /// <summary>
            /// When set and returning true, the registration request is refused with a 401 the way the real service
            /// refuses credentials it does not recognize, after having accepted the CONNECT. Rejected requests are not
            /// counted as registrations.
            /// </summary>
            public Func<bool>? RejectRegistrationAsUnauthorized { get; set; }

            private async Task<MqttPublishAck> HandlePublishAsync(MqttPublish publish)
            {
                if (publish.Topic.StartsWith(RegisterTopicPrefix, StringComparison.Ordinal) && RejectRegistrationAsUnauthorized?.Invoke() == true)
                {
                    await _mqttClient.SimulatePublishReceivedAsync(new MqttPublish()
                    {
                        Topic = "$dps/registrations/res/401/?$rid=1",
                        Payload = Encoding.UTF8.GetBytes("{\"errorCode\":401002,\"message\":\"The device is unauthorized.\"}"),
                    });
                }
                else if (publish.Topic.StartsWith(RegisterTopicPrefix, StringComparison.Ordinal))
                {
                    int registrationCount = Interlocked.Increment(ref _registrationCount);

                    if (RegistrationRequested != null)
                    {
                        await RegistrationRequested.Invoke(registrationCount);
                    }

                    await RespondAsync(new RegistrationOperationStatus()
                    {
                        OperationId = OperationId,
                        Status = ProvisioningRegistrationStatus.Assigning,
                    });
                }
                else if (publish.Topic.StartsWith(GetOperationStatusTopicPrefix, StringComparison.Ordinal))
                {
                    DeviceRegistrationResult registrationState =
                        TerminalRegistrationResultSelector?.Invoke(RegistrationCount)
                        ?? TerminalRegistrationResult
                        ?? new DeviceRegistrationResult()
                        {
                            RegistrationId = RegistrationId,
                            DeviceId = AssignedDeviceIdSelector?.Invoke(RegistrationCount) ?? DeviceId,
                            AssignedHub = _assignedHubSelector(RegistrationCount),
                            ConnectionProfile = _connectionProfile,
                            Status = ProvisioningRegistrationStatus.Assigned,
                        };

                    await RespondAsync(
                        new RegistrationOperationStatus()
                        {
                            OperationId = OperationId,
                            Status = registrationState.Status,
                            RegistrationState = registrationState,
                        },
                        TerminalRetryAfterSeconds);
                }

                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            }

            private Task RespondAsync(RegistrationOperationStatus status, int? retryAfterSeconds = null)
            {
                string topic = retryAfterSeconds is { } seconds
                    ? $"$dps/registrations/res/200/?$rid=1&retry-after={seconds}"
                    : "$dps/registrations/res/200/?$rid=1";

                return _mqttClient.SimulatePublishReceivedAsync(new MqttPublish()
                {
                    Topic = topic,
                    Payload = JsonSerializer.SerializeToUtf8Bytes(status, JsonSerializationSettings.Options),
                });
            }
        }
    }
}
