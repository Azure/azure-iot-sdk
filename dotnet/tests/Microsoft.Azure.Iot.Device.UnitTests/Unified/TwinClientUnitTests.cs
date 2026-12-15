// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Google.Protobuf;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.Models.Twin;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Unified.Connection;
using System.Text;
using System.Text.Json.Nodes;
using Xunit;
using TwinClient = Microsoft.Azure.Iot.Device.Unified.Twin.TwinClient;

namespace Microsoft.Azure.Iot.Device.UnitTests.Unified
{
    public class TwinClientUnitTests
    {
        private const string DeviceId = "someDeviceId";
        private const string ClassicGetTopicPrefix = "$iothub/twin/GET/?$rid=";
        private const string ClassicReportedPatchTopicPrefix = "$iothub/twin/PATCH/properties/reported/?$rid=";
        private static readonly string[] s_expectedSnapshotThenPatchEvents = { "snapshot:3", "patch:4" };
        private static readonly string[] s_expectedSnapshotThenCompletionEvents = { "snapshot", "completed" };
        private static readonly string[] s_expectedResyncThenPatchEvents = { "snapshot:2", "patch:3" };

        [Fact]
        public async Task GetTwinAsync_Classic_PublishesGetAndReturnsResponse()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);

            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.StartsWith(ClassicGetTopicPrefix, getPublish.Topic);
            Assert.Equal(MqttQualityOfServiceLevel.AtMostOnce, getPublish.QualityOfServiceLevel);
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(5, "{\"fanSpeed\":10}", 7, "{\"temperature\":21}"));

            DeviceTwin twin = await getTask;
            Assert.Equal(5ul, twin.DesiredVersion);
            Assert.Equal(7ul, twin.ReportedVersion);
            Assert.Equal("{\"fanSpeed\":10}", twin.Desired!.ToJsonString());
            Assert.Equal("{\"temperature\":21}", twin.Reported!.ToJsonString());
        }

        [Theory]
        [InlineData(429, ErrorRetryability.Retryable)]
        [InlineData(503, ErrorRetryability.Retryable)]
        [InlineData(404, ErrorRetryability.Terminal)]
        public async Task GetTwinAsync_Classic_ThrowsWhenIoTHubRejectsTheRequest(int status, ErrorRetryability expectedRetryability)
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await RespondClassicAsync(connection, await connection.WaitForPublishedMessagesAsync(1), status);

            DeviceException exception = await Assert.ThrowsAsync<DeviceException>(() => getTask);
            Assert.Equal(expectedRetryability, exception.Retryability);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_ConnectionLossBeforeTheRequestIsSentDoesNotFailIt()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TaskCompletionSource<MqttPublishAck> sent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = _ => sent.Task;
            using TwinClient twinClient = new(connection);

            // The connection client holds the request until it has reconnected.
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            connection.SimulateConnectionLost();
            Assert.False(getTask.IsCompleted);

            connection.ConnectionCorrelationId = Guid.NewGuid();
            sent.SetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(5, "{}", 7, "{}"));
            Assert.Equal(5ul, (await getTask).DesiredVersion);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_ConnectionLossWhileTheRequestIsBeingSentResendsIt()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TaskCompletionSource<MqttPublishAck> sent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = _ => sent.Task;
            using TwinClient twinClient = new(connection);

            // The request goes out on a connection that is lost before the publish returns.
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            MqttPublish firstAttempt = await connection.WaitForPublishedMessagesAsync(1);
            connection.SimulateConnectionLost();
            sent.SetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            Assert.False(getTask.IsCompleted);

            connection.SimulateDevicePresenceEstablished();
            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(2);
            Assert.StartsWith(ClassicGetTopicPrefix, resent.Topic);
            Assert.NotEqual(firstAttempt.Topic, resent.Topic);

            await RespondClassicAsync(connection, resent, 200, payload: ClassicTwin(5, "{}", 7, "{}"));
            Assert.Equal(5ul, (await getTask).DesiredVersion);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_ConnectionLossAfterTheRequestIsSentResendsIt()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            MqttPublish firstAttempt = await connection.WaitForPublishedMessagesAsync(1);
            connection.SimulateConnectionLost();
            Assert.False(getTask.IsCompleted);
            Assert.Single(connection.PublishedMessages);

            // The request is sent again once the device has reconnected, and a late response to the lost one is dropped.
            connection.SimulateDevicePresenceEstablished();
            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(2);
            Assert.StartsWith(ClassicGetTopicPrefix, resent.Topic);
            Assert.NotEqual(firstAttempt.Topic, resent.Topic);
            await RespondClassicAsync(connection, firstAttempt, 200, payload: ClassicTwin(1, "{}", 1, "{}"));
            Assert.False(getTask.IsCompleted);

            await RespondClassicAsync(connection, resent, 200, payload: ClassicTwin(5, "{}", 7, "{}"));
            Assert.Equal(5ul, (await getTask).DesiredVersion);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Theory]
        [InlineData(false)]
        [InlineData(true)]
        public async Task GetTwinAsync_Classic_ResendAfterReassignmentToAnMqttv5HubUsesTheMqttv5Protocol(bool isSharingTheDesiredResync)
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            int publishCount = 0;
            if (isSharingTheDesiredResync)
            {
                // The call joins a desired-only resync GET, which an MQTTv3 IoT hub answers with the full twin anyway.
                await CompleteConnectSyncAsync(connection, desiredVersion: 1);
                publishCount = connection.PublishedMessages.Count;
                await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"fanSpeed\":3}");
            }

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(publishCount + 1);
            TaskCompletionSource resendBuilt = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.BeforePublishAdmitted = publish =>
            {
                resendBuilt.TrySetResult();
                return Task.CompletedTask;
            };
            connection.SimulateConnectionLost();

            // The resend was built for the classic IoT hub and is held until the device reconnects.
            await resendBuilt.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            connection.BeforePublishAdmitted = null;

            // Re-provisioning assigns the device to an MQTTv5 IoT hub before it reconnects.
            connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId);
            connection.SimulateHubIdentityChanged();
            connection.SimulateDevicePresenceEstablished();

            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(publishCount + 2);
            Assert.Equal($"ih/{IConnectionClient.DeviceIdPlaceholder}/srv", resent.Topic);
            Assert.Equal(Sections.Both, TwinGet.Parser.ParseFrom(resent.Payload).Sections);
            TwinGetResponse response = new() { DesiredVersion = 5, DesiredPayload = ByteString.CopyFromUtf8("{}"), ReportedVersion = 7, ReportedPayload = ByteString.CopyFromUtf8("{}") };
            await connection.SimulateReceiveAsync(CreateInboundMqttv5TwinPublish("twin-get-response:1", resent.CorrelationData!, response.ToByteArray()));
            DeviceTwin twin = await getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.Equal(5ul, twin.DesiredVersion);
            Assert.NotNull(twin.Reported);
            Assert.Equal(publishCount + 2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_DisconnectingWhileWaitingToResendFailsIt()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(1);
            connection.SimulateConnectionLost();
            Assert.False(getTask.IsCompleted);

            connection.SimulateDeliberateDisconnect();

            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_Classic_DisconnectingBeforeAQueuedResendIsAdmittedFailsItAndNeverSendsIt()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(1);

            // The resend is queued, but held before the connection client gets to check the connection state.
            TaskCompletionSource<string> resendQueued = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseResend = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.BeforePublishAdmitted = async publish =>
            {
                if (resendQueued.TrySetResult(publish.Topic))
                {
                    await releaseResend.Task;
                }
            };
            connection.SimulateConnectionLost();
            await resendQueued.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            connection.SimulateDeliberateDisconnect();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));

            // The application connects again before the queued resend gets going, which must not send it. (Connecting starts
            // a GET of its own, which is expected.)
            connection.SimulateDevicePresenceEstablished();
            releaseResend.SetResult();
            await connection.WaitForPublishedMessagesAsync(2);
            await Task.Delay(100, TestContext.Current.CancellationToken);
            string resendTopic = await resendQueued.Task;
            lock (connection.PublishedMessages)
            {
                Assert.DoesNotContain(connection.PublishedMessages, publish => publish.Topic == resendTopic);
            }
        }

        [Fact]
        public async Task GetTwinAsync_Classic_CancellingStopsWaitingWhileTheRequestIsHeldForReconnection()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using ManualResetEventSlim reconnected = new();

            // Like the connection client while reconnecting, the publish blocks the thread that sends it.
            connection.OnPublish = _ =>
            {
                reconnected.Wait(TimeSpan.FromSeconds(10));
                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
            using TwinClient twinClient = new(connection);
            using CancellationTokenSource cancellation = new();

            Task<DeviceTwin> getTask = Task.Run(() => twinClient.GetTwinAsync(cancellation.Token), TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(1);
            cancellation.Cancel();

            try
            {
                await Assert.ThrowsAnyAsync<OperationCanceledException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(5), TestContext.Current.CancellationToken));
            }
            finally
            {
                reconnected.Set();
            }
        }

        [Fact]
        public async Task ConnectSync_Classic_GetsTwinAndRaisesTwinSnapshotBeforeSendingHeldPatches()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            List<TwinSnapshotReceivedEventArgs> snapshots = new();
            twinClient.TwinSnapshotReceived += snapshots.Add;

            // Patches made before the device connects are held and coalesced.
            twinClient.EnqueueReportedPropertiesUpdate(new JsonObject() { ["a"] = 1 });
            Task<ReportedPatchResponse> patchTask = twinClient.UpdateReportedPropertiesAsync(new JsonObject() { ["b"] = 2 }, TestContext.Current.CancellationToken);
            Assert.Empty(connection.PublishedMessages);

            connection.SimulateDevicePresenceEstablished();

            // The patches wait for the connect sync to complete.
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Single(connection.PublishedMessages);
            Assert.StartsWith(ClassicGetTopicPrefix, getPublish.Topic);

            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(3, "{\"fanSpeed\":1}", 5, "{\"x\":1}"));

            TwinSnapshotReceivedEventArgs twinSnapshot = Assert.Single(snapshots);
            Assert.Equal(3ul, twinSnapshot.Desired!.PropertiesVersion);
            Assert.Equal("{\"fanSpeed\":1}", twinSnapshot.Desired.Properties.ToJsonString());
            Assert.Equal(5ul, twinSnapshot.Reported!.PropertiesVersion);
            Assert.Equal("{\"x\":1}", twinSnapshot.Reported.Properties.ToJsonString());

            Assert.Equal(2, connection.PublishedMessages.Count);
            MqttPublish patchPublish = connection.PublishedMessages[1];
            Assert.StartsWith(ClassicReportedPatchTopicPrefix, patchPublish.Topic);
            Assert.Equal("{\"a\":1,\"b\":2}", Encoding.UTF8.GetString(patchPublish.Payload));

            await RespondClassicAsync(connection, patchPublish, 204, version: 6);

            ReportedPatchResponse response = await patchTask;
            Assert.Equal(Result.Ok, response.Result);
            Assert.Equal(6ul, response.Version);
            TwinState state = twinClient.GetTwinState();
            Assert.Equal(6ul, state.ReportedVersion);
            Assert.Equal("{\"x\":1,\"a\":1,\"b\":2}", state.Reported.ToJsonString());
            Assert.Equal(3ul, state.DesiredVersion);
            Assert.Empty(state.PendingReportedPatches);
        }

        [Fact]
        public async Task ConnectSync_Classic_StartsWhenTheTwinClientIsCreatedAfterPresenceIsEstablished()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            connection.IsDevicePresenceEstablished = true;

            using TwinClient twinClient = new(connection);

            Assert.StartsWith(ClassicGetTopicPrefix, (await connection.WaitForPublishedMessagesAsync(1)).Topic);
        }

        [Fact]
        public async Task ConnectSync_Classic_SendsTheGetOffThePresenceThreadAndCancelsItWhenTheConnectionIsLost()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using ManualResetEventSlim presenceHandlersReturned = new();
            TaskCompletionSource<bool> sentAfterPresenceHandlersReturned = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<MqttPublishAck> sent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = _ =>
            {
                // The connection client raises the presence event while holding the lock that reconnecting needs, so a GET that
                // waits for a reconnection on that thread would never be released.
                sentAfterPresenceHandlersReturned.TrySetResult(presenceHandlersReturned.Wait(TimeSpan.FromSeconds(5)));
                return sent.Task;
            };
            using TwinClient twinClient = new(connection);

            connection.SimulateDevicePresenceEstablished();
            presenceHandlersReturned.Set();

            Assert.True(await sentAfterPresenceHandlersReturned.Task);
            await connection.WaitForPublishedMessagesAsync(1);
            CancellationToken getCancellation = connection.PublishCancellationTokens[0];
            Assert.False(getCancellation.IsCancellationRequested);

            connection.SimulateConnectionLost();

            Assert.True(getCancellation.IsCancellationRequested);
        }

        [Fact]
        public async Task ConnectSync_Classic_BuffersDesiredPatchesUntilTheTwinArrives()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            List<string> events = new();
            twinClient.TwinSnapshotReceived += args => events.Add($"snapshot:{args.Desired?.PropertiesVersion}");
            twinClient.DesiredPatchReceived += args => events.Add($"patch:{args.DesiredPropertiesVersion}");

            connection.SimulateDevicePresenceEstablished();
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);

            await ReceiveClassicDesiredPatchAsync(connection, 4, "{\"fanSpeed\":4}");
            Assert.Empty(events);

            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3}", 1, "{}"));

            Assert.Equal(s_expectedSnapshotThenPatchEvents, events);
            Assert.Equal("{\"fanSpeed\":4}", twinClient.GetTwinState().Desired.ToJsonString());
        }

        [Fact]
        public async Task ConnectSync_Classic_ThrowingHandlerDoesNotStopLaterDeliveriesOrHeldPatches()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            twinClient.TwinSnapshotReceived += _ => throw new InvalidOperationException("Application bug");
            List<ulong> patchVersions = new();
            twinClient.DesiredPatchReceived += args => patchVersions.Add(args.DesiredPropertiesVersion);
            twinClient.EnqueueReportedPropertiesUpdate(new JsonObject() { ["a"] = 1 });

            connection.SimulateDevicePresenceEstablished();
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            await ReceiveClassicDesiredPatchAsync(connection, 4, "{\"fanSpeed\":4}");
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3}", 1, "{}"));

            Assert.Equal(4ul, Assert.Single(patchVersions));
            Assert.StartsWith(ClassicReportedPatchTopicPrefix, connection.PublishedMessages.Last().Topic);
        }

        [Fact]
        public async Task ConnectSync_Classic_CoalescesPatchesMadeByItsHandlersWithHeldPatches()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            List<string> events = new();
            twinClient.TwinSnapshotReceived += args =>
            {
                events.Add("snapshot");
                twinClient.EnqueueReportedPropertiesUpdate(new JsonObject() { ["ack"] = args.Desired!.PropertiesVersion });
            };
            twinClient.ReportedPatchCompleted += _ => events.Add("completed");
            twinClient.EnqueueReportedPropertiesUpdate(new JsonObject() { ["a"] = 1 });

            // IoT hub responds to each reported patch before its publish returns.
            connection.OnPublish = async publish =>
            {
                if (publish.Topic.StartsWith(ClassicReportedPatchTopicPrefix, StringComparison.Ordinal))
                {
                    await RespondClassicAsync(connection, publish, 204, version: 6);
                }

                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            await CompleteConnectSyncAsync(connection, desiredVersion: 3, reportedVersion: 5);

            MqttPublish patchPublish = Assert.Single(connection.PublishedMessages, publish => publish.Topic.StartsWith(ClassicReportedPatchTopicPrefix, StringComparison.Ordinal));
            Assert.Equal("{\"a\":1,\"ack\":3}", Encoding.UTF8.GetString(patchPublish.Payload));
            Assert.Equal(s_expectedSnapshotThenCompletionEvents, events);
        }

        [Fact]
        public async Task DesiredPatchReceived_Classic_RaisedForTheNextVersionWithVersionStripped()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1);

            DesiredPatchReceivedEventArgs? received = null;
            twinClient.DesiredPatchReceived += (args) => received = args;

            await ReceiveClassicDesiredPatchAsync(connection, 2, "{\"fanSpeed\":40}");

            Assert.NotNull(received);
            Assert.Equal(2ul, received!.DesiredPropertiesVersion);
            Assert.Equal("{\"fanSpeed\":40}", received.DesiredProperties.ToJsonString());
        }

        [Fact]
        public async Task DesiredPatchReceived_Classic_GapStartsResync()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1);
            List<TwinSnapshotReceivedEventArgs> snapshots = new();
            twinClient.TwinSnapshotReceived += snapshots.Add;
            int patchCount = 0;
            twinClient.DesiredPatchReceived += _ => patchCount++;
            int publishCount = connection.PublishedMessages.Count;

            await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"fanSpeed\":3}");

            Assert.Equal(0, patchCount);
            MqttPublish resyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 1);
            Assert.Single(connection.PublishedMessages.Skip(publishCount));
            Assert.StartsWith(ClassicGetTopicPrefix, resyncGet.Topic);

            await RespondClassicAsync(connection, resyncGet, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3,\"mode\":\"eco\"}", 1, "{}"));

            TwinSnapshotReceivedEventArgs twinSnapshot = Assert.Single(snapshots);
            Assert.Equal(3ul, twinSnapshot.Desired!.PropertiesVersion);
            Assert.Null(twinSnapshot.Reported);
            Assert.Equal(0, patchCount);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_ConcurrentCallsShareOneRequestAndEachGetItsOwnCopy()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);

            Task<DeviceTwin> first = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            Task<DeviceTwin> second = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);

            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(5, "{\"fanSpeed\":10}", 7, "{}"));

            DeviceTwin firstTwin = await first;
            DeviceTwin secondTwin = await second;
            Assert.Single(connection.PublishedMessages);
            Assert.Equal(5ul, firstTwin.DesiredVersion);
            Assert.Equal(5ul, secondTwin.DesiredVersion);
            firstTwin.Desired!["fanSpeed"] = 99;
            Assert.Equal("{\"fanSpeed\":10}", secondTwin.Desired!.ToJsonString());
        }

        [Fact]
        public async Task GetTwinAsync_Classic_SharesTheDesiredResyncRequest()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1);
            int publishCount = connection.PublishedMessages.Count;
            await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"fanSpeed\":3}");
            MqttPublish resyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 1);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await RespondClassicAsync(connection, resyncGet, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3}", 1, "{}"));

            DeviceTwin twin = await getTask;
            Assert.Equal(3ul, twin.DesiredVersion);
            Assert.Equal(publishCount + 1, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_DisposeFailsPendingCalls()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TwinClient twinClient = new(connection);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(1);
            twinClient.Dispose();

            await Assert.ThrowsAsync<ObjectDisposedException>(() => getTask);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_RejectedGetSharedWithTheResyncFailsTheCallAndTheResyncRetriesAfterItsTimeout()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1);
            twinClient.DesiredResyncTimeoutSchedule = attempt => attempt == 1 ? TimeSpan.FromSeconds(1) : TimeSpan.FromHours(1);
            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);
            List<ulong> patchVersions = new();
            twinClient.DesiredPatchReceived += args => patchVersions.Add(args.DesiredPropertiesVersion);
            int publishCount = connection.PublishedMessages.Count;

            await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"fanSpeed\":3}");
            MqttPublish resyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 1);
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await RespondClassicAsync(connection, resyncGet, 429);

            await Assert.ThrowsAsync<DeviceException>(() => getTask);
            Assert.Equal(publishCount + 1, connection.PublishedMessages.Count);
            Assert.Empty(snapshotVersions);

            // The resync is sent again once its timeout elapses, without another call needing a GET.
            MqttPublish retry = await connection.WaitForPublishedMessagesAsync(publishCount + 2);
            Assert.StartsWith(ClassicGetTopicPrefix, retry.Topic);
            Assert.NotEqual(ExtractRid(resyncGet.Topic), ExtractRid(retry.Topic));
            await RespondClassicAsync(connection, retry, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3}", 1, "{}"));

            Assert.Equal(3ul, Assert.Single(snapshotVersions));
            await ReceiveClassicDesiredPatchAsync(connection, 4, "{\"fanSpeed\":4}");
            Assert.Equal(4ul, Assert.Single(patchVersions));
            Assert.Equal(publishCount + 2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task ConnectSync_Classic_CancelsTheAttemptOfAGetThatIsStillHeldForReconnection()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TaskCompletionSource<MqttPublishAck> held = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource heldPublishStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int publishes = 0;
            connection.OnPublish = _ =>
            {
                if (Interlocked.Increment(ref publishes) == 1)
                {
                    heldPublishStarted.TrySetResult();
                    return held.Task;
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
            using TwinClient twinClient = new(connection);

            // The connection client holds the application's GET until the device has reconnected. The publish is recorded
            // before OnPublish runs, so wait for OnPublish to make sure that the held publish is the application's GET.
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            await heldPublishStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            connection.SimulateConnectionLost();
            connection.ConnectionCorrelationId = Guid.NewGuid();
            connection.SimulateDevicePresenceEstablished();

            // The connect sync sends a new attempt, so the held one must never be sent as well.
            MqttPublish connectSyncGet = await connection.WaitForPublishedMessagesAsync(2);
            Assert.True(connection.PublishCancellationTokens[0].IsCancellationRequested);
            Assert.False(connection.PublishCancellationTokens[1].IsCancellationRequested);
            held.TrySetCanceled(connection.PublishCancellationTokens[0]);

            await RespondClassicAsync(connection, connectSyncGet, 200, payload: ClassicTwin(5, "{}", 7, "{}"));
            Assert.Equal(5ul, (await getTask).DesiredVersion);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_CancellingOneOfTheSharingCallsDoesNotAffectTheOther()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            using CancellationTokenSource cancelledCaller = new();

            Task<DeviceTwin> cancelled = twinClient.GetTwinAsync(cancelledCaller.Token);
            Task<DeviceTwin> remaining = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);

            cancelledCaller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => cancelled);
            Assert.False(connection.PublishCancellationTokens[0].IsCancellationRequested);

            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(5, "{}", 7, "{}"));
            Assert.Equal(5ul, (await remaining).DesiredVersion);
            Assert.Single(connection.PublishedMessages);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_CancellingTheOnlyCallSharingTheDesiredResyncDoesNotAffectTheResync()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1);
            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);
            using CancellationTokenSource cancelledCaller = new();
            int publishCount = connection.PublishedMessages.Count;

            await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"fanSpeed\":3}");
            MqttPublish resyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 1);
            Task<DeviceTwin> cancelled = twinClient.GetTwinAsync(cancelledCaller.Token);

            cancelledCaller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => cancelled);
            Assert.False(connection.PublishCancellationTokens[publishCount].IsCancellationRequested);

            await RespondClassicAsync(connection, resyncGet, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3}", 1, "{}"));
            Assert.Equal(3ul, Assert.Single(snapshotVersions));
            Assert.Equal(publishCount + 1, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_SharedResyncResponseAfterTheConnectionChangedResendsTheCall()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1);
            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);
            int publishCount = connection.PublishedMessages.Count;

            await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"fanSpeed\":3}");
            MqttPublish resyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 1);
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            connection.ConnectionCorrelationId = Guid.NewGuid();

            await RespondClassicAsync(connection, resyncGet, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3}", 1, "{}"));
            Assert.False(getTask.IsCompleted);
            Assert.Empty(snapshotVersions);

            // The call's request is sent again on the new connection.
            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(publishCount + 2);
            await RespondClassicAsync(connection, resent, 200, payload: ClassicTwin(4, "{\"fanSpeed\":4}", 1, "{}"));
            Assert.Equal(4ul, (await getTask).DesiredVersion);
            Assert.Equal(publishCount + 2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_SharedGetResponseFromAReplacedConnectionResendsTheCallAfterAPatchOnTheNewConnectionReplacedTheResync()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1);
            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);
            int publishCount = connection.PublishedMessages.Count;

            // The resync's timeout is scheduled once its GET counts as sent.
            TaskCompletionSource resyncGetSent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            twinClient.DesiredResyncTimeoutSchedule = _ =>
            {
                resyncGetSent.TrySetResult();
                return TimeSpan.FromHours(1);
            };

            await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"fanSpeed\":3}");
            MqttPublish resyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 1);
            await resyncGetSent.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);

            // A patch on the next connection replaces the resync before the previous connection's response is handled.
            connection.ConnectionCorrelationId = Guid.NewGuid();
            await ReceiveClassicDesiredPatchAsync(connection, 5, "{\"fanSpeed\":5}");
            await RespondClassicAsync(connection, resyncGet, 200, payload: ClassicTwin(3, "{\"fanSpeed\":3}", 1, "{}"));

            Assert.False(getTask.IsCompleted);
            Assert.Empty(snapshotVersions);

            // The new connection's resync gets a GET of its own, which the call's resent request shares.
            MqttPublish newResyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 2);
            await RespondClassicAsync(connection, newResyncGet, 200, payload: ClassicTwin(5, "{\"fanSpeed\":5}", 1, "{}"));
            Assert.Equal(5ul, Assert.Single(snapshotVersions));
            Assert.Equal(5ul, (await getTask).DesiredVersion);
            Assert.Equal(publishCount + 2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_ResponseHandledAfterItsConnectionWasReplacedResendsTheCallEvenBeforeThePublishReturned()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1, reportedVersion: 1);
            int publishCount = connection.PublishedMessages.Count;

            // The response arrives before the publish returns, so the GET hasn't counted as sent when it is handled.
            TaskCompletionSource<MqttPublishAck> sent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = _ => sent.Task;
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(publishCount + 1);

            // The device reconnects after the response arrived, but before it is checked against the connection.
            twinClient.GetTwinResponseReceived = () => connection.ConnectionCorrelationId = Guid.NewGuid();
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(1, "{}", 7, "{\"temperature\":20}"));

            Assert.False(getTask.IsCompleted);
            Assert.Equal(1ul, twinClient.GetTwinState().ReportedVersion);
            twinClient.GetTwinResponseReceived = null;
            sent.SetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });

            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(publishCount + 2);
            await RespondClassicAsync(connection, resent, 200, payload: ClassicTwin(1, "{}", 8, "{\"temperature\":21}"));
            Assert.Equal(8ul, (await getTask).ReportedVersion);
            Assert.Equal(8ul, twinClient.GetTwinState().ReportedVersion);
        }

        [Fact]
        public async Task GetTwinAsync_Classic_DisconnectAndReconnectWhileAResponseIsHandledFailsTheCallInsteadOfResendingIt()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1, reportedVersion: 1);
            int publishCount = connection.PublishedMessages.Count;

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(publishCount + 1);

            // The application disconnects and connects again after the response took the call from its GET, but before the
            // response is checked against the connection.
            twinClient.GetTwinResponseReceived = () =>
            {
                connection.SimulateDeliberateDisconnect();
                connection.SimulateDevicePresenceEstablished();
            };
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(1, "{}", 7, "{\"temperature\":20}"));
            twinClient.GetTwinResponseReceived = null;

            await Assert.ThrowsAsync<OperationCanceledException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task ConnectSync_Classic_StartsFromTheVersionsThatAResponseFromThePreviousConnectionApplied()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, desiredVersion: 1, reportedVersion: 1);
            List<TwinSnapshotReceivedEventArgs> snapshots = new();
            twinClient.TwinSnapshotReceived += snapshots.Add;
            int publishCount = connection.PublishedMessages.Count;

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(publishCount + 1);

            // Pause the response once its connection was found current, but before it is applied.
            using ManualResetEventSlim releaseResponse = new();
            TaskCompletionSource responseChecked = new(TaskCreationOptions.RunContinuationsAsynchronously);
            twinClient.GetTwinResponseConnectionChecked = () =>
            {
                responseChecked.TrySetResult();
                releaseResponse.Wait(TimeSpan.FromSeconds(10));
            };
            Task responding = Task.Run(
                () => RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(1, "{}", 7, "{\"temperature\":20}")),
                TestContext.Current.CancellationToken);
            await responseChecked.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            // The device reconnects meanwhile, so the connect sync waits for the response to be applied.
            Task connectSync = Task.Run(() => connection.SimulateDevicePresenceEstablished(), TestContext.Current.CancellationToken);
            await Task.Delay(200, TestContext.Current.CancellationToken);
            Assert.False(connectSync.IsCompleted);

            releaseResponse.Set();
            await responding;
            await connectSync;
            Assert.Equal(7ul, (await getTask).ReportedVersion);

            // The connect sync started from reported version 7, so it adopts IoT hub's different reported properties at that
            // version. Had it started from version 1, it would keep the response's copy instead.
            MqttPublish connectSyncGet = await connection.WaitForPublishedMessagesAsync(publishCount + 2);
            await RespondClassicAsync(connection, connectSyncGet, 200, payload: ClassicTwin(1, "{}", 7, "{\"temperature\":21}"));
            TwinSnapshotReceivedEventArgs twinSnapshot = Assert.Single(snapshots);
            Assert.Equal(7ul, twinSnapshot.Reported!.PropertiesVersion);
            Assert.Equal(21, (int)twinSnapshot.Reported.Properties!["temperature"]!);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_Classic_ResentAfterTheNextConnectSyncWhenTheConnectionIsLost()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, reportedVersion: 2);

            Task<ReportedPatchResponse> patchTask = twinClient.UpdateReportedPropertiesAsync(new JsonObject() { ["a"] = 1 }, TestContext.Current.CancellationToken);
            MqttPublish firstAttempt = connection.PublishedMessages.Last();
            Assert.StartsWith(ClassicReportedPatchTopicPrefix, firstAttempt.Topic);

            connection.SimulateConnectionLost();
            int publishCount = connection.PublishedMessages.Count;
            twinClient.EnqueueReportedPropertiesUpdate(new JsonObject() { ["b"] = 2 });
            Assert.Equal(publishCount, connection.PublishedMessages.Count);

            // IoT hub applied the first attempt before the connection was lost.
            await CompleteConnectSyncAsync(connection, reportedVersion: 3, reportedPayload: "{\"a\":1}");

            MqttPublish secondAttempt = connection.PublishedMessages.Last();
            Assert.StartsWith(ClassicReportedPatchTopicPrefix, secondAttempt.Topic);
            Assert.NotEqual(firstAttempt.Topic, secondAttempt.Topic);
            Assert.Equal("{\"a\":1,\"b\":2}", Encoding.UTF8.GetString(secondAttempt.Payload));

            // A late response to the first attempt is dropped.
            await RespondClassicAsync(connection, firstAttempt, 204, version: 3);
            Assert.False(patchTask.IsCompleted);

            await RespondClassicAsync(connection, secondAttempt, 204, version: 4);
            Assert.Equal(4ul, (await patchTask).Version);
            TwinState state = twinClient.GetTwinState();
            Assert.Equal(4ul, state.ReportedVersion);
            Assert.Equal("{\"a\":1,\"b\":2}", state.Reported.ToJsonString());
        }

        [Theory]
        [InlineData(200, Result.Ok)]
        [InlineData(400, Result.PayloadInvalid)]
        [InlineData(413, Result.PayloadTooLarge)]
        [InlineData(429, Result.InternalError)]
        [InlineData(500, Result.InternalError)]
        public async Task UpdateReportedPropertiesAsync_Classic_MapsTheResponseStatus(int status, Result expectedResult)
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection);
            List<ReportedPatchCompletedEventArgs> completions = new();
            twinClient.ReportedPatchCompleted += completions.Add;

            Task<ReportedPatchResponse> patchTask = twinClient.UpdateReportedPropertiesAsync(new JsonObject() { ["a"] = 1 }, TestContext.Current.CancellationToken);
            await RespondClassicAsync(connection, connection.PublishedMessages.Last(), status, version: 2);

            Assert.Equal(expectedResult, (await patchTask).Result);
            Assert.Equal(expectedResult, Assert.Single(completions).Response!.Result);
            Assert.Empty(twinClient.GetTwinState().PendingReportedPatches);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_Classic_CancellingAfterTheConnectionIsLostKeepsASentPatch()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection);
            using CancellationTokenSource cancellation = new();

            Task<ReportedPatchResponse> patchTask = twinClient.UpdateReportedPropertiesAsync(new JsonObject() { ["a"] = 1 }, cancellation.Token);
            Assert.StartsWith(ClassicReportedPatchTopicPrefix, (await connection.WaitForPublishedMessagesAsync(2)).Topic);

            // IoT hub may have applied the patch before the connection was lost, so it must still be sent again.
            connection.SimulateConnectionLost();
            cancellation.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => patchTask);
            Assert.Single(twinClient.GetTwinState().PendingReportedPatches);

            await CompleteConnectSyncAsync(connection);
            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(4);
            Assert.StartsWith(ClassicReportedPatchTopicPrefix, resent.Topic);
            Assert.Equal("{\"a\":1}", Encoding.UTF8.GetString(resent.Payload));
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_Classic_DoesNotCombinePatchesBeyondTheSizeLimit()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            string large = new('x', 20 * 1024);
            twinClient.EnqueueReportedPropertiesUpdate(new JsonObject() { ["a"] = large });
            twinClient.EnqueueReportedPropertiesUpdate(new JsonObject() { ["b"] = large });

            await CompleteConnectSyncAsync(connection);

            MqttPublish first = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal(new JsonObject() { ["a"] = large }.ToJsonString(), Encoding.UTF8.GetString(first.Payload));
            await RespondClassicAsync(connection, first, 204, version: 2);

            MqttPublish second = await connection.WaitForPublishedMessagesAsync(3);
            Assert.Equal(new JsonObject() { ["b"] = large }.ToJsonString(), Encoding.UTF8.GetString(second.Payload));
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_Classic_VersionGapLeavesTheReportedPropertiesIncomplete()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection, reportedVersion: 2);

            Task<ReportedPatchResponse> patchTask = twinClient.UpdateReportedPropertiesAsync(new JsonObject() { ["a"] = 1 }, TestContext.Current.CancellationToken);
            await RespondClassicAsync(connection, connection.PublishedMessages.Last(), 204, version: 4);

            Assert.Equal(Result.Ok, (await patchTask).Result);
            Assert.Equal(0ul, twinClient.GetTwinState().ReportedVersion);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_Classic_TransientPublishFailureKeepsThePatchPending()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            using TwinClient twinClient = new(connection);
            await CompleteConnectSyncAsync(connection);
            List<ReportedPatchCompletedEventArgs> completions = new();
            twinClient.ReportedPatchCompleted += completions.Add;

            // For example, the connection dropped while the QoS 0 request was being written.
            connection.OnPublish = _ => Task.FromException<MqttPublishAck>(new DeviceException("Transport failure") { Retryability = ErrorRetryability.Retryable, IsContained = true });
            Task<ReportedPatchResponse> patchTask = twinClient.UpdateReportedPropertiesAsync(new JsonObject() { ["a"] = 1 }, TestContext.Current.CancellationToken);

            Assert.False(patchTask.IsCompleted);
            Assert.Empty(completions);
            Assert.Single(twinClient.GetTwinState().PendingReportedPatches);

            connection.OnPublish = null;
            connection.SimulateConnectionLost();
            await CompleteConnectSyncAsync(connection);

            MqttPublish resent = connection.PublishedMessages.Last();
            Assert.StartsWith(ClassicReportedPatchTopicPrefix, resent.Topic);
            Assert.Equal("{\"a\":1}", Encoding.UTF8.GetString(resent.Payload));
            await RespondClassicAsync(connection, resent, 204, version: 2);
            Assert.Equal(Result.Ok, (await patchTask).Result);
        }

        [Fact]
        public async Task ConnectSync_Classic_DoesNotRaiseTwinSnapshotWhenTheRestoredStateIsCurrent()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TwinState initialState = new()
            {
                DesiredVersion = 5,
                Desired = new JsonObject() { ["fanSpeed"] = 5 },
                ReportedVersion = 7,
                Reported = new JsonObject() { ["x"] = 7 },
                PendingReportedPatches = [new JsonObject() { ["a"] = 1 }],
            };
            using TwinClient twinClient = new(connection, initialState);
            int snapshotCount = 0;
            twinClient.TwinSnapshotReceived += _ => snapshotCount++;

            await CompleteConnectSyncAsync(connection, desiredVersion: 5, desiredPayload: "{\"fanSpeed\":5}", reportedVersion: 7, reportedPayload: "{\"x\":7}");

            Assert.Equal(0, snapshotCount);
            MqttPublish patchPublish = connection.PublishedMessages.Last();
            Assert.Equal("{\"a\":1}", Encoding.UTF8.GetString(patchPublish.Payload));
        }

        [Fact]
        public async Task ConnectSync_Classic_AdoptsIoTHubsTwinWhenTheRestoredStateIsNewer()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TwinState initialState = new()
            {
                DesiredVersion = 9,
                Desired = new JsonObject() { ["fanSpeed"] = 9 },
                ReportedVersion = 9,
                Reported = new JsonObject() { ["x"] = 9 },
            };
            using TwinClient twinClient = new(connection, initialState);
            List<TwinSnapshotReceivedEventArgs> snapshots = new();
            twinClient.TwinSnapshotReceived += snapshots.Add;

            await CompleteConnectSyncAsync(connection, desiredVersion: 2, desiredPayload: "{\"fanSpeed\":2}", reportedVersion: 3, reportedPayload: "{\"x\":3}");

            TwinSnapshotReceivedEventArgs twinSnapshot = Assert.Single(snapshots);
            Assert.Equal(2ul, twinSnapshot.Desired!.PropertiesVersion);
            Assert.Equal(3ul, twinSnapshot.Reported!.PropertiesVersion);
            TwinState state = twinClient.GetTwinState();
            Assert.Equal(2ul, state.DesiredVersion);
            Assert.Equal("{\"fanSpeed\":2}", state.Desired.ToJsonString());
            Assert.Equal(3ul, state.ReportedVersion);
            Assert.Equal("{\"x\":3}", state.Reported.ToJsonString());
        }

        [Fact]
        public async Task ConnectSync_Classic_AdoptsIoTHubsTwinWhenTheRestoredStateHasTheSameVersionsButDifferentProperties()
        {
            // For example, the device was re-provisioned to another hub, where its new twin happens to have the same versions.
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TwinState initialState = new()
            {
                DesiredVersion = 2,
                Desired = new JsonObject() { ["fanSpeed"] = 9 },
                ReportedVersion = 2,
                Reported = new JsonObject() { ["x"] = 9 },
            };
            using TwinClient twinClient = new(connection, initialState);
            List<TwinSnapshotReceivedEventArgs> snapshots = new();
            twinClient.TwinSnapshotReceived += snapshots.Add;

            await CompleteConnectSyncAsync(connection, desiredVersion: 2, desiredPayload: "{\"fanSpeed\":2}", reportedVersion: 2, reportedPayload: "{\"x\":2}");

            TwinSnapshotReceivedEventArgs twinSnapshot = Assert.Single(snapshots);
            Assert.Equal("{\"fanSpeed\":2}", twinSnapshot.Desired!.Properties.ToJsonString());
            Assert.Equal("{\"x\":2}", twinSnapshot.Reported!.Properties.ToJsonString());
            TwinState state = twinClient.GetTwinState();
            Assert.Equal(2ul, state.DesiredVersion);
            Assert.Equal("{\"fanSpeed\":2}", state.Desired.ToJsonString());
            Assert.Equal(2ul, state.ReportedVersion);
            Assert.Equal("{\"x\":2}", state.Reported.ToJsonString());
        }

        [Fact]
        public async Task ConnectSync_Classic_AppliesPatchesReceivedBeforeTheResponseWhenTheRestoredVersionIsNewer()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TwinState initialState = new()
            {
                DesiredVersion = 9,
                Desired = new JsonObject() { ["fanSpeed"] = 9 },
            };
            using TwinClient twinClient = new(connection, initialState);
            List<string> events = new();
            twinClient.TwinSnapshotReceived += args => events.Add($"snapshot:{args.Desired?.PropertiesVersion}");
            twinClient.DesiredPatchReceived += args => events.Add($"patch:{args.DesiredPropertiesVersion}");

            connection.SimulateDevicePresenceEstablished();
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);

            // Patch 3 looks obsolete next to the restored version 9, until IoT hub's twin shows that version 9 isn't valid.
            await ReceiveClassicDesiredPatchAsync(connection, 3, "{\"mode\":\"eco\"}");
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(2, "{\"fanSpeed\":2}", 1, "{}"));

            Assert.Equal(s_expectedResyncThenPatchEvents, events);
            TwinState state = twinClient.GetTwinState();
            Assert.Equal(3ul, state.DesiredVersion);
            Assert.Equal("{\"fanSpeed\":2,\"mode\":\"eco\"}", state.Desired.ToJsonString());
        }

        [Fact]
        public async Task GetTwinAsync_MqttV5_DelegatesToMqttv5Path()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            connection.OnPublish += async (publish) =>
            {
                var response = new TwinGetResponse()
                {
                    DesiredVersion = 1,
                    ReportedVersion = 2,
                    DesiredPayload = ByteString.CopyFromUtf8("{\"fanSpeed\":10}"),
                    ReportedPayload = ByteString.CopyFromUtf8("{\"temperature\":21}"),
                };

                await connection.SimulateReceiveAsync(CreateInboundMqttv5TwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray()));
                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            DeviceTwin twin = await twinClient.GetTwinAsync(TestContext.Current.CancellationToken);

            MqttPublish getPublish = Assert.Single(connection.PublishedMessages);
            // The device ID is left for the connection client to fill in when it actually sends the publish.
            Assert.Equal($"ih/{IConnectionClient.DeviceIdPlaceholder}/srv", getPublish.Topic);
            Assert.Equal(1ul, twin.DesiredVersion);
            Assert.Equal(2ul, twin.ReportedVersion);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_MqttV5_SendsConditionalPatchOnceDevicePresenceIsEstablished()
        {
            Guid connectionCorrelationId = Guid.NewGuid();
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                ConnectionCorrelationId = connectionCorrelationId,
            };
            AnswerMqttv5TwinGets(connection, desiredVersion: 1, desiredPayload: "{}", reportedVersion: 2);
            using TwinClient twinClient = new(connection);

            Task<ReportedPatchResponse> patchTask = twinClient.UpdateReportedPropertiesAsync(new JsonObject() { ["temperature"] = 25 }, TestContext.Current.CancellationToken);
            Assert.Empty(connection.PublishedMessages);

            connection.SimulateDevicePresenceEstablished(connectionCorrelationId);

            MqttPublish patchPublish = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal("twin-reported-patch:1", GetMqttv5Type(patchPublish));
            ReportedPatch patch = ReportedPatch.Parser.ParseFrom(patchPublish.Payload);
            Assert.Equal(2ul, patch.IfMatch);
            Assert.Equal("{\"temperature\":25}", patch.Payload.ToStringUtf8());

            var response = new ReportedPatchResponse() { Result = Result.Ok, Version = 3 };
            await connection.SimulateReceiveAsync(CreateInboundMqttv5TwinPublish("twin-reported-patch-response:1", patchPublish.CorrelationData!, response.ToByteArray()));
            Assert.Equal(3ul, (await patchTask).Version);
        }

        [Fact]
        public async Task TwinSnapshotReceived_MqttV5_IsRaisedWithTheDesiredPropertiesFetchedOnConnect()
        {
            Guid connectionCorrelationId = Guid.NewGuid();
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                ConnectionCorrelationId = connectionCorrelationId,
            };
            AnswerMqttv5TwinGets(connection, desiredVersion: 4, desiredPayload: "{\"fanSpeed\":40}", reportedVersion: 1);
            using TwinClient twinClient = new(connection);
            TaskCompletionSource<TwinSnapshotReceivedEventArgs> received = new(TaskCreationOptions.RunContinuationsAsynchronously);
            twinClient.TwinSnapshotReceived += args => received.TrySetResult(args);

            connection.SimulateDevicePresenceEstablished(connectionCorrelationId);

            TwinSnapshotReceivedEventArgs args = await received.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.Equal(4ul, args.Desired!.PropertiesVersion);
            Assert.Equal(40, (int)args.Desired.Properties["fanSpeed"]!);
        }

        // Answers every MQTTv5 twin GET with the given twin.
        private static void AnswerMqttv5TwinGets(MockFeatureConnectionClient connection, ulong desiredVersion, string desiredPayload, ulong reportedVersion)
        {
            connection.OnPublish = publish =>
            {
                if (GetMqttv5Type(publish) == "twin-get:1")
                {
                    var response = new TwinGetResponse()
                    {
                        DesiredVersion = desiredVersion,
                        DesiredPayload = ByteString.CopyFromUtf8(desiredPayload),
                        ReportedVersion = reportedVersion,
                    };
                    _ = Task.Run(() => connection.SimulateReceiveAsync(CreateInboundMqttv5TwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray())));
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
        }

        private static string? GetMqttv5Type(MqttPublish publish)
        {
            return publish.UserProperties.FirstOrDefault(p => p.Name == "type")?.ReadValueAsString();
        }
        [Fact]
        public async Task GetTwinAsync_ThrowsWhenDisconnected()
        {
            MockFeatureConnectionClient connection = new();
            using TwinClient twinClient = new(connection);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await twinClient.GetTwinAsync(TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_ThrowsAfterDisconnect()
        {
            using MockConnectionMqttClient mqttClient = new();
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                TestContext.Current.CancellationToken);
            using TwinClient twinClient = new(connection);

            await connection.DisconnectAsync(null, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await twinClient.GetTwinAsync(TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_ThrowsAfterDispose()
        {
            MockFeatureConnectionClient connection = CreateClassicConnection();
            TwinClient twinClient = new(connection);
            twinClient.Dispose();

            await Assert.ThrowsAsync<ObjectDisposedException>(
                async () => await twinClient.GetTwinAsync(TestContext.Current.CancellationToken));
            Assert.True(connection.IsDisposed);
        }

        // Like the unified connection client, the mock exposes a connection correlation ID even before the first connection to IoT hub,
        // so that reported patches are held until the connect sync completes.
        private static MockFeatureConnectionClient CreateClassicConnection()
        {
            return new MockFeatureConnectionClient()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                ConnectionCorrelationId = Guid.NewGuid(),
            };
        }

        private static async Task CompleteConnectSyncAsync(
            MockFeatureConnectionClient connection,
            ulong desiredVersion = 1,
            string desiredPayload = "{}",
            ulong reportedVersion = 1,
            string reportedPayload = "{}")
        {
            int publishCount = connection.PublishedMessages.Count;
            connection.SimulateDevicePresenceEstablished();
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(publishCount + 1);
            Assert.StartsWith(ClassicGetTopicPrefix, getPublish.Topic);
            await RespondClassicAsync(connection, getPublish, 200, payload: ClassicTwin(desiredVersion, desiredPayload, reportedVersion, reportedPayload));
        }

        private static string ClassicTwin(ulong desiredVersion, string desiredPayload, ulong reportedVersion, string reportedPayload)
        {
            JsonObject desired = JsonNode.Parse(desiredPayload)!.AsObject();
            desired["$version"] = desiredVersion;
            JsonObject reported = JsonNode.Parse(reportedPayload)!.AsObject();
            reported["$version"] = reportedVersion;
            return new JsonObject() { ["desired"] = desired, ["reported"] = reported }.ToJsonString();
        }

        private static Task RespondClassicAsync(MockFeatureConnectionClient connection, MqttPublish request, int status, string? payload = null, ulong? version = null)
        {
            string topic = $"$iothub/twin/res/{status}/?$rid={ExtractRid(request.Topic)}";
            if (version != null)
            {
                topic += $"&$version={version}";
            }

            return connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = topic,
                Payload = payload == null ? Array.Empty<byte>() : Encoding.UTF8.GetBytes(payload),
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            });
        }

        private static Task ReceiveClassicDesiredPatchAsync(MockFeatureConnectionClient connection, ulong version, string payload)
        {
            JsonObject patch = JsonNode.Parse(payload)!.AsObject();
            patch["$version"] = version;
            return connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = $"$iothub/twin/PATCH/properties/desired/?$version={version}",
                Payload = Encoding.UTF8.GetBytes(patch.ToJsonString()),
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            });
        }

        private static string ExtractRid(string topic)
        {
            int index = topic.IndexOf("$rid=", StringComparison.Ordinal);
            string rest = topic.Substring(index + "$rid=".Length);
            int ampersand = rest.IndexOf('&');
            return ampersand >= 0 ? rest.Substring(0, ampersand) : rest;
        }

        private static MqttPublish CreateInboundMqttv5TwinPublish(string type, byte[] correlationData, byte[] payload)
        {
            var publish = new MqttPublish()
            {
                Topic = $"ih/{DeviceId}/dev/twin",
                Payload = payload,
                CorrelationData = correlationData,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            };
            publish.UserProperties.Add(new("type", Encoding.UTF8.GetBytes(type)));
            return publish;
        }
    }
}
