// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Google.Protobuf;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.MQTTv5.Twin;
using Microsoft.Azure.Iot.Device.Models.Twin;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Models;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using Xunit;

namespace Microsoft.Azure.Iot.Device.UnitTests.MQTTv5
{
    public class TwinClientUnitTests
    {
        private static readonly int[] s_expectedTwoAttempts = { 1, 2 };

        private const string DeviceId = "someDeviceId";
        // The device ID is left for the connection client to fill in when it actually sends the publish.
        private const string OutgoingTwinTopic = "ih/" + IConnectionClient.DeviceIdPlaceholder + "/srv";
        private const string IncomingTwinTopic = "ih/someDeviceId/dev/twin";

        [Fact]
        public async Task GetTwinAsync_ThrowsWhenPubackRejectsRequest()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnPublish = _ => Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.NotAuthorized }),
            };
            using TwinClient twinClient = new(connection);

            // No twin response ever arrives, so without the PUBACK check this would wait until the timeout.
            await Assert.ThrowsAsync<Exceptions.DeviceException>(
                () => twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_ThrowsWhenPubackRejectsRequest()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 1);
            connection.OnPublish = _ => Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.NotAuthorized });

            ReportedPatchRequest patch = new() { ReportedProperties = new JsonObject() { ["temperature"] = 25 } };

            await Assert.ThrowsAsync<Exceptions.DeviceException>(
                () => twinClient.UpdateReportedPropertiesAsync(patch, TestContext.Current.CancellationToken).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_PublishesGetRequestAndReturnsResponse()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            // When the client publishes its get request, respond with a matching get-response message.
            connection.OnPublish += async (publish) =>
            {
                var response = new TwinGetResponse()
                {
                    DesiredVersion = 5,
                    ReportedVersion = 7,
                    DesiredPayload = ByteString.CopyFromUtf8("{\"fanSpeed\":10}"),
                    ReportedPayload = ByteString.CopyFromUtf8("{\"temperature\":21}"),
                };

                await connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray()));
                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            DeviceTwin twin = await twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);

            MqttPublish getPublish = Assert.Single(connection.PublishedMessages);
            Assert.Equal(OutgoingTwinTopic, getPublish.Topic);
            Assert.Equal("twin-get:1", GetType(getPublish));

            Assert.Equal(5ul, twin.DesiredVersion);
            Assert.Equal(7ul, twin.ReportedVersion);
            Assert.Equal(10, (int)twin.Desired!["fanSpeed"]!);
            Assert.Equal(21, (int)twin.Reported!["temperature"]!);
        }

        [Theory]
        [InlineData(true, false, Sections.Reported)]
        [InlineData(false, true, Sections.Desired)]
        [InlineData(true, true, Sections.Both)]
        public async Task GetTwinAsync_RequestsSelectedSections(
            bool getReported,
            bool getDesired,
            Sections expectedSections)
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
                    DesiredVersion = 5,
                    ReportedVersion = 7,
                };
                if (getDesired)
                {
                    response.DesiredPayload = ByteString.CopyFromUtf8("{\"fanSpeed\":10}");
                }
                if (getReported)
                {
                    response.ReportedPayload = ByteString.CopyFromUtf8("{\"temperature\":21}");
                }

                await connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray()));
                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            DeviceTwin twin = await twinClient.GetTwinAsync(
                getReported,
                getDesired,
                cancellationToken: TestContext.Current.CancellationToken);

            TwinGet request = TwinGet.Parser.ParseFrom(Assert.Single(connection.PublishedMessages).Payload);
            Assert.Equal(expectedSections, request.Sections);
            Assert.Equal(getDesired, twin.Desired is not null);
            Assert.Equal(getReported, twin.Reported is not null);
        }

        [Theory]
        [InlineData(true, false)]
        [InlineData(false, true)]
        public async Task GetTwinAsync_FiltersUnrequestedSectionReturnedByService(
            bool getReported,
            bool getDesired)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            connection.OnPublish += async publish =>
            {
                var response = new TwinGetResponse
                {
                    DesiredVersion = 5,
                    ReportedVersion = 7,
                    DesiredPayload = ByteString.CopyFromUtf8("{\"fanSpeed\":10}"),
                    ReportedPayload = ByteString.CopyFromUtf8("{\"temperature\":21}"),
                };

                await connection.SimulateReceiveAsync(
                    CreateInboundTwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray()));
                return new MqttPublishAck { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            DeviceTwin twin = await twinClient.GetTwinAsync(
                getReported,
                getDesired,
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Equal(getDesired, twin.Desired is not null);
            Assert.Equal(getReported, twin.Reported is not null);
        }

        [Fact]
        public async Task GetTwinAsync_AllowsConditionalResponseWithoutPayloads()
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
                    DesiredVersion = 5,
                    ReportedVersion = 7,
                };

                await connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray()));
                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            DeviceTwin twin = await twinClient.GetTwinAsync(
                ifNotMatchReported: 7,
                ifNotMatchDesired: 5,
                cancellationToken: TestContext.Current.CancellationToken);

            Assert.Null(twin.Desired);
            Assert.Null(twin.Reported);
            Assert.Equal(5ul, twin.DesiredVersion);
            Assert.Equal(7ul, twin.ReportedVersion);
        }

        [Fact]
        public async Task GetTwinAsync_RejectsRequestWithoutSections()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            await Assert.ThrowsAsync<ArgumentException>(
                () => twinClient.GetTwinAsync(
                    getReported: false,
                    getDesired: false,
                    cancellationToken: TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_PublishesPatchAndReturnsResponse()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            connection.OnPublish = async (publish) =>
            {
                if (GetType(publish) == "twin-get:1")
                {
                    var getResponse = new TwinGetResponse() { DesiredVersion = 3, ReportedVersion = 11 };
                    await connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-get-response:1", publish.CorrelationData!, getResponse.ToByteArray()));
                }
                else
                {
                    var response = new ReportedPatchResponse()
                    {
                        Result = Result.Ok,
                        Version = 12,
                    };

                    await connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-reported-patch-response:1", publish.CorrelationData!, response.ToByteArray()));
                }

                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            ReportedPatchRequest patch = new()
            {
                ReportedProperties = new JsonObject() { ["temperature"] = 25 },
            };

            ReportedPatchResponse response = await twinClient.UpdateReportedPropertiesAsync(patch, TestContext.Current.CancellationToken);

            // This device doesn't know IoT hub's version of the reported properties yet, and a patch must never carry an
            // if-match of 0, so it gets the version first (twin protocol §4.5 rule 3). Only the version is needed.
            Assert.Equal(2, connection.PublishedMessages.Count);
            MqttPublish getPublish = connection.PublishedMessages[0];
            Assert.Equal("twin-get:1", GetType(getPublish));
            Assert.Equal(Sections.Unspecified, TwinGet.Parser.ParseFrom(getPublish.Payload).Sections);

            MqttPublish patchPublish = connection.PublishedMessages[1];
            Assert.Equal(OutgoingTwinTopic, patchPublish.Topic);
            Assert.Equal("twin-reported-patch:1", GetType(patchPublish));
            (ulong ifMatch, JsonObject sentPatch) = ParseReportedPatch(patchPublish);
            Assert.Equal(11ul, ifMatch);
            Assert.Equal(25, (int)sentPatch["temperature"]!);

            Assert.Equal(Result.Ok, response.Result);
            Assert.Equal(12ul, response.Version);
        }

        [Fact]
        public async Task DesiredPatchReceived_RaisedOnInboundDesiredPatch()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            DesiredPatchReceivedEventArgs? received = null;
            twinClient.DesiredPatchReceived += (args) => received = args;

            var desiredPatch = new DesiredPatch()
            {
                Version = 1,
                Payload = ByteString.CopyFromUtf8("{\"fanSpeed\":40}"),
            };

            await connection.SimulateReceiveAsync(CreateInboundTwinPublish("desired-patch:1", Guid.NewGuid().ToByteArray(), desiredPatch.ToByteArray()));

            Assert.NotNull(received);
            Assert.Equal(1ul, received!.DesiredPropertiesVersion);
            Assert.Equal(40, (int)received.DesiredProperties["fanSpeed"]!);
        }

        [Fact]
        public async Task HandleReceivedMqttPublish_IgnoresUnrelatedTopics()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            bool eventRaised = false;
            twinClient.DesiredPatchReceived += (_) => eventRaised = true;

            await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "ih/someDeviceId/dev/methods",
                Payload = Encoding.UTF8.GetBytes("irrelevant"),
            });

            Assert.False(eventRaised);
        }

        [Fact]
        public async Task GetTwinAsync_RetriesWithNewIdAfterTimeoutAndDropsStaleResponses()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);
            List<int> attempts = new();
            twinClient.GetTwinTimeoutSchedule = attempt =>
            {
                lock (attempts)
                {
                    attempts.Add(attempt);
                }

                return attempt == 1 ? TimeSpan.FromMilliseconds(50) : Timeout.InfiniteTimeSpan;
            };

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            await WaitUntilAsync(() => connection.PublishedMessages.Count == 2);

            MqttPublish firstAttempt = connection.PublishedMessages[0];
            MqttPublish secondAttempt = connection.PublishedMessages[1];
            Assert.NotEqual(firstAttempt.CorrelationData, secondAttempt.CorrelationData);
            Assert.Equal(TwinGet.Parser.ParseFrom(firstAttempt.Payload), TwinGet.Parser.ParseFrom(secondAttempt.Payload));

            // The response to the first attempt is stale, so only the response to the latest attempt completes the request.
            await ReceiveGetResponseAsync(connection, firstAttempt, 1, "{\"fanSpeed\":1}");
            Assert.False(getTask.IsCompleted);
            await ReceiveGetResponseAsync(connection, secondAttempt, 2, "{\"fanSpeed\":2}");

            DeviceTwin twin = await getTask;
            Assert.Equal(2ul, twin.DesiredVersion);
            Assert.Equal(s_expectedTwoAttempts, attempts);
        }

        [Fact]
        public async Task GetTwinAsync_ConcurrentCallsTheInFlightRequestCoversShareItAndEachGetsWhatItAskedFor()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);
            using CancellationTokenSource cancelledCaller = new();

            Task<DeviceTwin> first = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            Task<DeviceTwin> cancelled = twinClient.GetTwinAsync(getReported: false, cancellationToken: cancelledCaller.Token);
            Task<DeviceTwin> second = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            Task<DeviceTwin> unchanged = twinClient.GetTwinAsync(getReported: false, ifNotMatchDesired: 3, cancellationToken: TestContext.Current.CancellationToken);

            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Equal(0ul, TwinGet.Parser.ParseFrom(getPublish.Payload).IfNotMatchDesired);

            // One caller giving up doesn't abandon the request for the others.
            cancelledCaller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => cancelled);

            await ReceiveGetResponseAsync(connection, getPublish, 3, "{\"fanSpeed\":3}");
            DeviceTwin firstTwin = await first;
            DeviceTwin secondTwin = await second;
            Assert.Equal(3, (int)firstTwin.Desired!["fanSpeed"]!);
            Assert.Equal(3, (int)secondTwin.Desired!["fanSpeed"]!);
            Assert.NotSame(firstTwin.Desired, secondTwin.Desired);

            // The shared response is filtered by each call's if-not-match version, as if IoT hub had answered it alone.
            DeviceTwin unchangedTwin = await unchanged;
            Assert.Null(unchangedTwin.Desired);
            Assert.Equal(3ul, unchangedTwin.DesiredVersion);

            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.Single(connection.PublishedMessages);

            // Once the shared request completes, a new call sends a new request.
            Task<DeviceTwin> later = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            await ReceiveGetResponseAsync(connection, await connection.WaitForPublishedMessagesAsync(2), 5, "{\"fanSpeed\":5}");
            Assert.Equal(5ul, (await later).DesiredVersion);
        }

        [Fact]
        public async Task GetTwinAsync_CallsTheInFlightRequestDoesNotCoverAreCombinedIntoOneNextRequest()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);
            using CancellationTokenSource conflictingCaller = new();

            Task<DeviceTwin> active = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            MqttPublish activePublish = await connection.WaitForPublishedMessagesAsync(1);

            Task<DeviceTwin> reportedOnly = twinClient.GetTwinAsync(getDesired: false, cancellationToken: TestContext.Current.CancellationToken);
            Task<DeviceTwin> both = twinClient.GetTwinAsync(ifNotMatchDesired: 5, cancellationToken: TestContext.Current.CancellationToken);
            Task<DeviceTwin> conflicting = twinClient.GetTwinAsync(ifNotMatchDesired: 7, cancellationToken: conflictingCaller.Token);

            // The combined request is recomputed when a caller gives up, so its if-not-match version is no longer in conflict.
            conflictingCaller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => conflicting);

            await ReceiveGetResponseAsync(connection, activePublish, 4, "{\"fanSpeed\":4}");
            Assert.Equal(4ul, (await active).DesiredVersion);

            MqttPublish nextPublish = await connection.WaitForPublishedMessagesAsync(2);
            TwinGet nextGet = TwinGet.Parser.ParseFrom(nextPublish.Payload);
            Assert.Equal(Sections.Both, nextGet.Sections);
            Assert.Equal(5ul, nextGet.IfNotMatchDesired);
            Assert.Equal(0ul, nextGet.IfNotMatchReported);

            await ReceiveGetResponseAsync(connection, nextPublish, 6, "{\"fanSpeed\":6}", 2, "{\"temperature\":20}");
            DeviceTwin reportedOnlyTwin = await reportedOnly;
            Assert.Null(reportedOnlyTwin.Desired);
            Assert.Equal(20, (int)reportedOnlyTwin.Reported!["temperature"]!);
            DeviceTwin bothTwin = await both;
            Assert.Equal(6, (int)bothTwin.Desired!["fanSpeed"]!);
            Assert.Equal(20, (int)bothTwin.Reported!["temperature"]!);

            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_ConflictingIfNotMatchVersionsAreCombinedIntoAnUnconditionalRequest()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);

            Task<DeviceTwin> active = twinClient.GetTwinAsync(getDesired: false, cancellationToken: TestContext.Current.CancellationToken);
            MqttPublish activePublish = await connection.WaitForPublishedMessagesAsync(1);
            Task<DeviceTwin> five = twinClient.GetTwinAsync(getReported: false, ifNotMatchDesired: 5, cancellationToken: TestContext.Current.CancellationToken);
            Task<DeviceTwin> seven = twinClient.GetTwinAsync(getReported: false, ifNotMatchDesired: 7, cancellationToken: TestContext.Current.CancellationToken);

            await ReceiveGetResponseAsync(connection, activePublish, 1, "{}", 1, "{}");
            await active;

            MqttPublish nextPublish = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal(0ul, TwinGet.Parser.ParseFrom(nextPublish.Payload).IfNotMatchDesired);

            await ReceiveGetResponseAsync(connection, nextPublish, 7, "{\"fanSpeed\":7}");
            Assert.Equal(7, (int)(await five).Desired!["fanSpeed"]!);
            Assert.Null((await seven).Desired);
        }

        [Fact]
        public async Task DesiredResync_SharesTheApplicationsGetTwinRequest()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 5, "{\"fanSpeed\":50}");

            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 7, "{\"fanSpeed\":70}");
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);

            await ReceiveGetResponseAsync(connection, getPublish, 7, "{\"fanSpeed\":70}", 1, "{}");

            Assert.Equal(7ul, (await getTask).DesiredVersion);
            Assert.Equal(7ul, Assert.Single(snapshotVersions));
            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.Single(connection.PublishedMessages);
        }

        [Fact]
        public async Task DesiredResync_SharingAGetAnsweredBeforeTheProbedVersion_RequestsTheDesiredPropertiesAgain()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 5, "{\"fanSpeed\":50}");

            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 7, payload: null);

            // IoT hub answered the shared GET before it had the probed version.
            await ReceiveGetResponseAsync(connection, getPublish, 6, "{\"fanSpeed\":60}");
            Assert.Equal(6ul, (await getTask).DesiredVersion);
            Assert.Empty(snapshotVersions);

            MqttPublish resyncPublish = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal(Sections.Desired, TwinGet.Parser.ParseFrom(resyncPublish.Payload).Sections);
            await ReceiveGetResponseAsync(connection, resyncPublish, 7, "{\"fanSpeed\":70}");
            Assert.Equal(7ul, Assert.Single(snapshotVersions));
        }

        [Fact]
        public async Task GetTwinAsync_QueuedRequestIsSentOnceTheActiveOneFails()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);
            using CancellationTokenSource abandonedCaller = new();

            // IoT hub rejects the active request once the others are queued behind it.
            TaskCompletionSource<MqttPublishAck> activeRejected = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = publish => connection.PublishedMessages.Count == 1
                ? activeRejected.Task
                : Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });

            Task<DeviceTwin> active = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            Task<DeviceTwin> abandoned = twinClient.GetTwinAsync(getDesired: false, cancellationToken: abandonedCaller.Token);
            Task<DeviceTwin> queued = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(1);

            // A queued request whose callers all give up is never sent.
            abandonedCaller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => abandoned);

            activeRejected.SetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.NotAuthorized });
            await Assert.ThrowsAsync<DeviceException>(() => active);

            MqttPublish queuedPublish = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal(Sections.Both, TwinGet.Parser.ParseFrom(queuedPublish.Payload).Sections);
            await ReceiveGetResponseAsync(connection, queuedPublish, 6, "{}");
            Assert.Equal(6ul, (await queued).DesiredVersion);

            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_QueuedRequestIsSentOnceTheActiveOneIsAbandoned()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;
            using CancellationTokenSource abandonedCaller = new();

            Task<DeviceTwin> abandoned = twinClient.GetTwinAsync(getReported: false, cancellationToken: abandonedCaller.Token);
            MqttPublish abandonedPublish = await connection.WaitForPublishedMessagesAsync(1);
            Task<DeviceTwin> queued = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);

            // Once the active request's only caller gives up, the queued one is sent without waiting for a response or timeout.
            abandonedCaller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => abandoned);
            MqttPublish queuedPublish = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal(Sections.Both, TwinGet.Parser.ParseFrom(queuedPublish.Payload).Sections);

            // A late response to the abandoned request doesn't complete the queued one.
            await ReceiveGetResponseAsync(connection, abandonedPublish, 9, "{\"fanSpeed\":9}");
            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.False(queued.IsCompleted);

            await ReceiveGetResponseAsync(connection, queuedPublish, 6, "{}");
            Assert.Equal(6ul, (await queued).DesiredVersion);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_StopsRetryingOnceNoCallerIsWaiting()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => TimeSpan.FromMilliseconds(50);
            using CancellationTokenSource caller = new();

            // The request is sent off the calling thread, so wait for it before giving up on the response.
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: caller.Token);
            await connection.WaitForPublishedMessagesAsync(1);
            caller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => getTask);

            await Task.Delay(300, TestContext.Current.CancellationToken);
            Assert.Single(connection.PublishedMessages);
        }

        [Fact]
        public async Task GetTwinAsync_ConnectionLossBeforeTheRequestIsSentDoesNotFailIt()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            TaskCompletionSource<MqttPublishAck> sent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = _ => sent.Task;
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            // The connection client holds the request until it has reconnected.
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            connection.SimulateConnectionLost();
            Assert.False(getTask.IsCompleted);

            connection.ConnectionCorrelationId = Guid.NewGuid();
            sent.SetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            await ReceiveGetResponseAsync(connection, getPublish, 5, "{}");
            Assert.Equal(5ul, (await getTask).DesiredVersion);
            Assert.Single(connection.PublishedMessages);
        }

        [Fact]
        public async Task GetTwinAsync_ConnectionLossWhileTheRequestIsBeingSentResendsIt()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            TaskCompletionSource<MqttPublishAck> sent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = _ => sent.Task;
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            // The request goes out on a connection that is lost before the publish returns.
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            MqttPublish firstAttempt = await connection.WaitForPublishedMessagesAsync(1);
            TaskCompletionSource resendHeld = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.BeforePublishAdmitted = _ =>
            {
                resendHeld.TrySetResult();
                return Task.CompletedTask;
            };
            connection.SimulateConnectionLost();
            sent.SetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });

            // The resend waits for the device to reconnect.
            await resendHeld.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.False(getTask.IsCompleted);

            connection.SimulateDevicePresenceEstablished();
            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal("twin-get:1", GetType(resent));
            Assert.NotEqual(firstAttempt.CorrelationData, resent.CorrelationData);

            await ReceiveGetResponseAsync(connection, resent, 5, "{}");
            Assert.Equal(5ul, (await getTask).DesiredVersion);
        }

        [Fact]
        public async Task GetTwinAsync_ConnectionLossAfterTheRequestIsSentResendsIt()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            MqttPublish firstAttempt = await connection.WaitForPublishedMessagesAsync(1);
            connection.SimulateConnectionLost();
            Assert.False(getTask.IsCompleted);
            Assert.Single(connection.PublishedMessages);

            // The request is sent again once the device has reconnected, and a late response to the lost one is dropped.
            connection.SimulateDevicePresenceEstablished();
            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal("twin-get:1", GetType(resent));
            Assert.NotEqual(firstAttempt.CorrelationData, resent.CorrelationData);
            await ReceiveGetResponseAsync(connection, firstAttempt, 1, "{}");
            Assert.False(getTask.IsCompleted);

            await ReceiveGetResponseAsync(connection, resent, 5, "{}");
            Assert.Equal(5ul, (await getTask).DesiredVersion);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_DisconnectingWhileWaitingToResendFailsIt()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(1);
            connection.SimulateConnectionLost();
            Assert.False(getTask.IsCompleted);

            connection.SimulateDeliberateDisconnect();

            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_DisconnectingBeforeAQueuedResendIsAdmittedFailsItAndNeverSendsIt()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            await connection.WaitForPublishedMessagesAsync(1);

            // The resend is queued, but held before the connection client gets to check the connection state.
            TaskCompletionSource<byte[]?> resendQueued = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource releaseResend = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.BeforePublishAdmitted = async publish =>
            {
                if (resendQueued.TrySetResult(publish.CorrelationData))
                {
                    await releaseResend.Task;
                }
            };
            connection.SimulateConnectionLost();
            await resendQueued.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            connection.SimulateDeliberateDisconnect();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));

            // The application connects again before the queued resend gets going, which must not send it.
            connection.SimulateDevicePresenceEstablished();
            releaseResend.SetResult();
            await Task.Delay(100, TestContext.Current.CancellationToken);
            // Only the connect sync's desired GET follows the original request.
            Assert.Single(connection.PublishedMessages, p => TwinGet.Parser.ParseFrom(p.Payload).Sections == Sections.Both);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_CombinesPatchesMadeWhileOneIsInFlight()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 1);

            Task<ReportedPatchResponse> first = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            Task<ReportedPatchResponse> second = UpdateReportedAsync(twinClient, "{\"temperature\":2,\"fan\":{\"speed\":1}}");
            Task<ReportedPatchResponse> third = UpdateReportedAsync(twinClient, "{\"temperature\":null,\"fan\":{\"mode\":\"auto\"}}");
            Task<ReportedPatchResponse> fourth = UpdateReportedAsync(twinClient, "{\"fan\":null}");

            // Merging into a property that an earlier patch removed can't be expressed in the same merge patch.
            Task<ReportedPatchResponse> fifth = UpdateReportedAsync(twinClient, "{\"fan\":{\"speed\":3}}");
            Assert.Single(connection.PublishedMessages);

            await RespondToReportedPatchAsync(connection, connection.PublishedMessages[0], Result.Ok, 2);
            Assert.Equal(2ul, (await first).Version);

            (ulong ifMatch, JsonObject combined) = ParseReportedPatch(connection.PublishedMessages[1]);
            Assert.Equal(2ul, ifMatch);
            Assert.Equal("{\"temperature\":null,\"fan\":null}", combined.ToJsonString());

            await RespondToReportedPatchAsync(connection, connection.PublishedMessages[1], Result.Ok, 3);
            Assert.Equal(3ul, (await second).Version);
            Assert.Equal(3ul, (await third).Version);
            Assert.Equal(3ul, (await fourth).Version);
            Assert.False(fifth.IsCompleted);

            (ifMatch, JsonObject last) = ParseReportedPatch(connection.PublishedMessages[2]);
            Assert.Equal(3ul, ifMatch);
            Assert.Equal("{\"fan\":{\"speed\":3}}", last.ToJsonString());
        }

        // Twin protocol §4.5 rules 6 and 7.
        [Fact]
        public async Task UpdateReportedPropertiesAsync_VersionMismatch_ActsOnIoTHubsVersion()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 2);

            Task<ReportedPatchResponse> patch = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            MqttPublish firstAttempt = await connection.WaitForPublishedMessagesAsync(1);

            // IoT hub's version is the patch's if-match, so IoT hub didn't apply it: the same patch is sent again.
            await RespondToReportedPatchAsync(connection, firstAttempt, Result.VersionMismatch, 2);
            MqttPublish secondAttempt = await connection.WaitForPublishedMessagesAsync(2);
            Assert.NotEqual(firstAttempt.CorrelationData, secondAttempt.CorrelationData);
            Assert.Equal(ReportedPatch.Parser.ParseFrom(firstAttempt.Payload), ReportedPatch.Parser.ParseFrom(secondAttempt.Payload));

            // IoT hub couldn't read its version, so the device gets the reported properties, which show the patch wasn't applied.
            await RespondToReportedPatchAsync(connection, secondAttempt, Result.VersionMismatch, 0);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(3);
            Assert.Equal("twin-get:1", GetType(getPublish));
            Assert.Equal(Sections.Reported, TwinGet.Parser.ParseFrom(getPublish.Payload).Sections);
            await ReceiveGetResponseAsync(connection, getPublish, 1, "{}", 2, "{}");
            MqttPublish thirdAttempt = await connection.WaitForPublishedMessagesAsync(4);
            Assert.Equal(ReportedPatch.Parser.ParseFrom(firstAttempt.Payload), ReportedPatch.Parser.ParseFrom(thirdAttempt.Payload));

            // IoT hub's version moved on without this patch, so the device gets the reported properties and makes the patch again.
            await RespondToReportedPatchAsync(connection, thirdAttempt, Result.VersionMismatch, 7);
            getPublish = await connection.WaitForPublishedMessagesAsync(5);
            Assert.Equal(Sections.Reported, TwinGet.Parser.ParseFrom(getPublish.Payload).Sections);
            await ReceiveGetResponseAsync(connection, getPublish, 1, "{}", 7, "{}");
            MqttPublish remade = await connection.WaitForPublishedMessagesAsync(6);
            (ulong ifMatch, JsonObject remadePatch) = ParseReportedPatch(remade);
            Assert.Equal(7ul, ifMatch);
            Assert.Equal("{\"temperature\":1}", remadePatch.ToJsonString());
            Assert.False(patch.IsCompleted);

            // IoT hub's version follows the if-match, so it applied the patch and the OK was lost.
            await RespondToReportedPatchAsync(connection, remade, Result.VersionMismatch, 8);
            ReportedPatchResponse response = await patch;
            Assert.Equal(Result.Ok, response.Result);
            Assert.Equal(8ul, response.Version);
            Assert.Equal(6, connection.PublishedMessages.Count);
        }
        [Fact]
        public async Task UpdateReportedPropertiesAsync_RejectedPatch_IsReturnedAndNextPatchIsSent()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 1);

            Task<ReportedPatchResponse> tooLarge = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            Task<ReportedPatchResponse> next = UpdateReportedAsync(twinClient, "{\"temperature\":2}");

            await RespondToReportedPatchAsync(connection, connection.PublishedMessages[0], Result.PayloadTooLarge, 1);
            Assert.Equal(Result.PayloadTooLarge, (await tooLarge).Result);

            Assert.Equal(2, (int)ParseReportedPatch(connection.PublishedMessages[1]).Patch["temperature"]!);
            await RespondToReportedPatchAsync(connection, connection.PublishedMessages[1], Result.Ok, 2);
            Assert.Equal(Result.Ok, (await next).Result);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_TimesOut_IsSentAgainWithNewIdAndDropsStaleResponse()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 1);
            List<int> attempts = new();
            twinClient.ReportedPatchTimeoutSchedule = attempt =>
            {
                lock (attempts)
                {
                    attempts.Add(attempt);
                }

                return attempt == 1 ? TimeSpan.FromMilliseconds(50) : Timeout.InfiniteTimeSpan;
            };

            Task<ReportedPatchResponse> patch = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            await WaitUntilAsync(() => connection.PublishedMessages.Count == 2);

            MqttPublish firstAttempt = connection.PublishedMessages[0];
            MqttPublish secondAttempt = connection.PublishedMessages[1];
            Assert.NotEqual(firstAttempt.CorrelationData, secondAttempt.CorrelationData);
            Assert.Equal(ReportedPatch.Parser.ParseFrom(firstAttempt.Payload), ReportedPatch.Parser.ParseFrom(secondAttempt.Payload));

            await RespondToReportedPatchAsync(connection, firstAttempt, Result.Ok, 1);
            Assert.False(patch.IsCompleted);
            await RespondToReportedPatchAsync(connection, secondAttempt, Result.Ok, 2);

            Assert.Equal(2ul, (await patch).Version);
            Assert.Equal(s_expectedTwoAttempts, attempts);

            // The device may have skipped subscribing on this connection, so it checks its subscription before sending again.
            Assert.Equal(1, connection.DeviceSubscriptionRecheckCount);
        }

        // Twin protocol §4.7: the unacknowledged patch is sent again unchanged on the next connection, so IoT hub applies it at
        // most once. A late response from the previous connection is dropped.
        [Fact]
        public async Task UpdateReportedPropertiesAsync_ConnectionLost_IsSentAgainUnchangedOnceReconnected()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 2);

            Task<ReportedPatchResponse> patch = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            MqttPublish firstAttempt = Assert.Single(connection.PublishedMessages);

            connection.SimulateConnectionLost();
            connection.ConnectionCorrelationId = Guid.NewGuid();
            await ConnectAsync(connection, 1, reportedVersion: 2);
            MqttPublish secondAttempt = await connection.WaitForPublishedMessagesAsync(2);
            Assert.NotEqual(firstAttempt.CorrelationData, secondAttempt.CorrelationData);
            Assert.Equal(ReportedPatch.Parser.ParseFrom(firstAttempt.Payload), ReportedPatch.Parser.ParseFrom(secondAttempt.Payload));

            await RespondToReportedPatchAsync(connection, firstAttempt, Result.Ok, 3);
            Assert.False(patch.IsCompleted);

            await RespondToReportedPatchAsync(connection, secondAttempt, Result.Ok, 3);
            Assert.Equal(3ul, (await patch).Version);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        // Twin protocol §4.5 rule 6: the connect sync's GET shows that IoT hub applied the patch before the connection was lost.
        [Fact]
        public async Task UpdateReportedPropertiesAsync_ConnectionLost_IsResolvedByTheConnectSyncsReportedVersion()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 2);

            Task<ReportedPatchResponse> patch = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            Assert.Single(connection.PublishedMessages);

            connection.SimulateConnectionLost();
            connection.ConnectionCorrelationId = Guid.NewGuid();
            await ConnectAsync(connection, 1, reportedVersion: 3);

            ReportedPatchResponse response = await patch.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.Equal(Result.Ok, response.Result);
            Assert.Equal(3ul, response.Version);
        }
        [Fact]
        public async Task UpdateReportedPropertiesAsync_CancelledBeforeBeingSent_IsDiscarded()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, reportedVersion: 1);
            using CancellationTokenSource caller = new();

            Task<ReportedPatchResponse> first = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            Task<ReportedPatchResponse> cancelled = twinClient.UpdateReportedPropertiesAsync(
                new() { ReportedProperties = new JsonObject() { ["temperature"] = 2 } },
                caller.Token);
            caller.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => cancelled);

            await RespondToReportedPatchAsync(connection, connection.PublishedMessages[0], Result.Ok, 2);
            await first;
            Assert.Single(connection.PublishedMessages);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_Dispose_FailsPendingPatches()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            TwinClient twinClient = new(connection);

            Task<ReportedPatchResponse> inFlight = UpdateReportedAsync(twinClient, "{\"temperature\":1}");
            Task<ReportedPatchResponse> queued = UpdateReportedAsync(twinClient, "{\"temperature\":2}");
            twinClient.Dispose();

            await Assert.ThrowsAsync<ObjectDisposedException>(() => inFlight);
            await Assert.ThrowsAsync<ObjectDisposedException>(() => queued);
        }

        [Fact]
        public async Task GetTwinAsync_ConnectionClientConnectionLossResendsOutstandingRequestOnceReconnected()
        {
            using MockConnectionMqttClient mqttClient = new();
            List<MqttPublish> getPublishes = new();
            mqttClient.OnPublish = publish =>
            {
                // Like the MQTTnet adapter, a publish made while disconnected is reported as not connected.
                if (!mqttClient.IsConnected())
                {
                    throw new MqttClientNotConnectedException("Not connected.");
                }

                if (publish.UserProperties.Any(p => p.Name == "type" && p.ReadValueAsString() == "twin-get:1"))
                {
                    lock (getPublishes)
                    {
                        getPublishes.Add(publish);
                    }
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                TestContext.Current.CancellationToken);
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            await WaitUntilAsync(() => { lock (getPublishes) { return getPublishes.Count == 1; } });

            await mqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy)
                .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
            await WaitUntilAsync(() => { lock (getPublishes) { return getPublishes.Count >= 2; } });
            Assert.False(getTask.IsCompleted);
            Assert.NotEqual(getPublishes[0].CorrelationData, getPublishes[1].CorrelationData);

            var response = new TwinGetResponse() { DesiredVersion = 5, DesiredPayload = ByteString.CopyFromUtf8("{}") };
            await mqttClient.SimulatePublishReceivedAsync(CreateInboundTwinPublish("twin-get-response:1", getPublishes[1].CorrelationData, response.ToByteArray()));
            Assert.Equal(5ul, (await getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken)).DesiredVersion);
        }

        [Fact]
        public async Task GetTwinAsync_ConnectionClientDisconnectAfterConnectionLossFailsOutstandingRequest()
        {
            using MockConnectionMqttClient mqttClient = new();
            mqttClient.OnPublish = _ => mqttClient.IsConnected()
                ? Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success })
                : throw new MqttClientNotConnectedException("Not connected.");
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                TestContext.Current.CancellationToken);
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            await mqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerBusy)
                .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
            Assert.False(getTask.IsCompleted);

            await connection.DisconnectAsync(null, TestContext.Current.CancellationToken);
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_ThrowsWhenDisconnected()
        {
            MockFeatureConnectionClient connection = new();
            using TwinClient twinClient = new(connection);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_ThrowsAfterDisconnect()
        {
            using MockConnectionMqttClient mqttClient = new();
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                TestContext.Current.CancellationToken);
            using TwinClient twinClient = new(connection);

            await connection.DisconnectAsync(null, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task GetTwinAsync_Dispose_FailsCallWaitingForTheNextRequestWhileOnlyTheResyncWaitsForTheActiveOne()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 5, "{}");
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 7, payload: null);
            await connection.WaitForPublishedMessagesAsync(1);

            Task<DeviceTwin> queued = twinClient.GetTwinAsync(getDesired: false, cancellationToken: TestContext.Current.CancellationToken);
            twinClient.Dispose();

            await Assert.ThrowsAsync<ObjectDisposedException>(() => queued);
        }

        [Fact]
        public async Task GetTwinAsync_ThrowsAfterDispose()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            TwinClient twinClient = new(connection);
            twinClient.Dispose();

            await Assert.ThrowsAsync<ObjectDisposedException>(
                async () => await twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken));
        }

        [Theory]
        [InlineData(5ul)] // Matches this device's view
        [InlineData(4ul)] // Stale
        public async Task DesiredProbe_NotAheadOfLocalVersion_IsDropped(ulong probeVersion)
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 5, "{\"fanSpeed\":40}");

            int eventCount = 0;
            twinClient.DesiredPatchReceived += _ => eventCount++;
            twinClient.TwinSnapshotReceived += _ => eventCount++;

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, probeVersion, payload: null);

            Assert.Equal(0, eventCount);
            Assert.Empty(connection.PublishedMessages);
        }

        [Theory]
        [InlineData("desired-patch:1")]

        public async Task MalformedConnectionScopedMessage_IsDropped(string type)
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 5, "{\"fanSpeed\":40}");

            int eventCount = 0;
            twinClient.DesiredPatchReceived += _ => eventCount++;
            twinClient.TwinSnapshotReceived += _ => eventCount++;

            await connection.SimulateReceiveAsync(CreateInboundTwinPublish(type, connectionCorrelationId.ToByteArray(bigEndian: true), new byte[] { 0xFF, 0xFF, 0xFF }));

            Assert.Equal(0, eventCount);
            Assert.Empty(connection.PublishedMessages);
            Assert.Equal(5ul, twinClient.GetTwinState().DesiredVersion);

            // Later messages are still processed.
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 6, "{\"fanSpeed\":60}");
            Assert.Equal(1, eventCount);
        }

        [Fact]
        public async Task DesiredProbe_AheadOfLocalVersion_ResyncsAndDeliversSnapshotThenBufferedPatches()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 5, "{\"fanSpeed\":40}");

            List<object> received = new();
            twinClient.DesiredPatchReceived += args => received.Add(args);
            twinClient.TwinSnapshotReceived += args => received.Add(args);

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 7, payload: null);

            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Equal(OutgoingTwinTopic, getPublish.Topic);
            Assert.Equal("twin-get:1", GetType(getPublish));
            Assert.Equal(Sections.Desired, TwinGet.Parser.ParseFrom(getPublish.Payload).Sections);

            // While resyncing, patches are buffered and probes are dropped.
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 8, "{\"fanSpeed\":80}");
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 8, payload: null);
            Assert.Empty(received);
            Assert.Single(connection.PublishedMessages);

            await ReceiveGetResponseAsync(connection, getPublish, 7, "{\"fanSpeed\":70}");

            Assert.Collection(
                received,
                snapshot =>
                {
                    var twinSnapshot = Assert.IsType<TwinSnapshotReceivedEventArgs>(snapshot);
                    Assert.Equal(7ul, twinSnapshot.Desired!.PropertiesVersion);
                    Assert.Equal(70, (int)twinSnapshot.Desired.Properties["fanSpeed"]!);
                    Assert.Null(twinSnapshot.Reported);
                },
                patch =>
                {
                    var desiredPatch = Assert.IsType<DesiredPatchReceivedEventArgs>(patch);
                    Assert.Equal(8ul, desiredPatch.DesiredPropertiesVersion);
                    Assert.Equal(80, (int)desiredPatch.DesiredProperties["fanSpeed"]!);
                });

            // Back to idle, so the next patch is delivered right away.
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 9, "{\"fanSpeed\":90}");
            Assert.Equal(9ul, Assert.IsType<DesiredPatchReceivedEventArgs>(received.Last()).DesiredPropertiesVersion);
        }

        [Fact]
        public async Task DesiredPatchGap_ResyncsAndDrainsOnlyPatchesNewerThanSnapshot()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, "{}");

            List<ulong> patchVersions = new();
            List<ulong> snapshotVersions = new();
            twinClient.DesiredPatchReceived += args => patchVersions.Add(args.DesiredPropertiesVersion);
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 3, "{\"a\":3}");
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 4, "{\"a\":4}");

            await ReceiveGetResponseAsync(connection, getPublish, 3, "{\"a\":3}");

            Assert.Equal(3ul, Assert.Single(snapshotVersions));
            Assert.Equal(4ul, Assert.Single(patchVersions));
        }

        [Fact]
        public async Task DesiredPatchGap_ResyncResponseAfterTheConnectionChangedIsDroppedAndResendsTheCallsSharingIt()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;
            await ConnectAsync(connection, 1, "{}");
            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 3, "{\"a\":3}");
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            connection.ConnectionCorrelationId = Guid.NewGuid();

            await ReceiveGetResponseAsync(connection, getPublish, 3, "{\"a\":3}", reportedVersion: 9, reportedPayload: "{}");

            Assert.Null(twinClient.AuthoritativeDesiredPropertiesVersion);
            Assert.Null(twinClient.AuthoritativeReportedPropertiesVersion);
            Assert.False(getTask.IsCompleted);
            Assert.Empty(snapshotVersions);

            // Rather than adopting the replaced connection's twin, the call's request is sent again on the new connection.
            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(2);
            Assert.NotEqual(getPublish.CorrelationData, resent.CorrelationData);
            await ReceiveGetResponseAsync(connection, resent, 4, "{\"a\":4}");
            Assert.Equal(4ul, (await getTask).DesiredVersion);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_SharedGetResponseFromAReplacedConnectionResendsTheCallAfterAPatchOnTheNewConnectionReplacedTheResync()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;
            await ConnectAsync(connection, 1, "{}");
            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);

            // The resync's timeout is scheduled once its GET counts as sent.
            TaskCompletionSource resyncGetSent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            twinClient.DesiredResyncTimeoutSchedule = _ =>
            {
                resyncGetSent.TrySetResult();
                return TimeSpan.FromHours(1);
            };

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 3, "{\"a\":3}");
            MqttPublish resyncGet = await connection.WaitForPublishedMessagesAsync(1);
            await resyncGetSent.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);

            // A patch on the next connection replaces the resync before the previous connection's response is handled.
            Guid newCorrelationId = Guid.NewGuid();
            connection.ConnectionCorrelationId = newCorrelationId;
            await ReceiveDesiredPatchAsync(connection, newCorrelationId, 5, "{\"a\":5}");
            await ReceiveGetResponseAsync(connection, resyncGet, 3, "{\"a\":3}");

            Assert.False(getTask.IsCompleted);
            Assert.Empty(snapshotVersions);

            // The new connection's resync gets a GET of its own, which the call's resent request shares.
            MqttPublish newResyncGet = await connection.WaitForPublishedMessagesAsync(2);
            Assert.NotEqual(resyncGet.CorrelationData, newResyncGet.CorrelationData);
            await ReceiveGetResponseAsync(connection, newResyncGet, 5, "{\"a\":5}");
            Assert.Equal(5ul, Assert.Single(snapshotVersions));
            Assert.Equal(5ul, (await getTask).DesiredVersion);
            Assert.Equal(2, connection.PublishedMessages.Count);
        }

        [Fact]
        public async Task GetTwinAsync_ResponseHandledAfterItsConnectionWasReplacedResendsTheCallEvenBeforeThePublishReturned()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            twinClient.GetTwinTimeoutSchedule = _ => Timeout.InfiniteTimeSpan;

            // The response arrives before the publish returns, so the GET hasn't counted as sent when it is handled.
            TaskCompletionSource<MqttPublishAck> sent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connection.OnPublish = _ => sent.Task;
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(cancellationToken: TestContext.Current.CancellationToken);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);

            // The device reconnects after the response arrived, but before it is checked against the connection.
            twinClient.GetTwinResponseReceived = () => connection.ConnectionCorrelationId = Guid.NewGuid();
            await ReceiveGetResponseAsync(connection, getPublish, 1, "{}", reportedVersion: 7, reportedPayload: "{\"temperature\":20}");

            Assert.False(getTask.IsCompleted);
            Assert.NotEqual(7ul, twinClient.GetTwinState().ReportedVersion);
            twinClient.GetTwinResponseReceived = null;
            sent.SetResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });

            MqttPublish resent = await connection.WaitForPublishedMessagesAsync(2);
            Assert.NotEqual(getPublish.CorrelationData, resent.CorrelationData);
            await ReceiveGetResponseAsync(connection, resent, 1, "{}", reportedVersion: 8, reportedPayload: "{\"temperature\":21}");
            Assert.Equal(8ul, (await getTask).ReportedVersion);
            Assert.Equal(8ul, twinClient.GetTwinState().ReportedVersion);
        }

        [Fact]
        public async Task GetTwinAsync_SharingTheResyncGet_FailsWhenABufferedPatchIsMalformed()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 5, "{}");

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 7, "{\"a\":7}");
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);
            Task<DeviceTwin> getTask = twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 8, "not json");

            await Assert.ThrowsAnyAsync<JsonException>(() => ReceiveGetResponseAsync(connection, getPublish, 7, "{\"a\":7}"));

            Assert.Single(connection.PublishedMessages);
            await Assert.ThrowsAnyAsync<JsonException>(() => getTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task DesiredResyncBufferOverflow_RequestsDesiredPropertiesAgain()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);

            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 2, payload: null);
            MqttPublish firstGet = await connection.WaitForPublishedMessagesAsync(1);

            for (ulong version = 3; version < 3 + TwinClient.DesiredResyncBufferCapacity + 1; version++)
            {
                await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, version, "{}");
            }

            await connection.WaitForPublishedMessagesAsync(2);
            MqttPublish secondGet = connection.PublishedMessages[1];
            Assert.Equal("twin-get:1", GetType(secondGet));
            Assert.NotEqual(firstGet.CorrelationData, secondGet.CorrelationData);

            await ReceiveGetResponseAsync(connection, firstGet, 2, "{}");
            Assert.Empty(snapshotVersions);

            await ReceiveGetResponseAsync(connection, secondGet, 11, "{}");
            Assert.Equal(11ul, Assert.Single(snapshotVersions));
        }

        [Fact]
        public async Task DesiredResyncGet_TimesOut_IsSentAgainWithNewCorrelationData()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            using SemaphoreSlim getPublished = new(0);
            connection.OnPublish = publish =>
            {
                getPublished.Release();
                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };

            // The timeout is scheduled once the publish returns, so the test waits for the second schedule rather than the publish.
            List<int> timedOutAttempts = new();
            TaskCompletionSource secondAttemptScheduled = new(TaskCreationOptions.RunContinuationsAsynchronously);
            twinClient.DesiredResyncTimeoutSchedule = attempt =>
            {
                lock (timedOutAttempts)
                {
                    timedOutAttempts.Add(attempt);
                }

                if (attempt == 2)
                {
                    secondAttemptScheduled.TrySetResult();
                }

                return attempt == 1 ? TimeSpan.FromMilliseconds(10) : TimeSpan.FromHours(1);
            };

            List<ulong> snapshotVersions = new();
            twinClient.TwinSnapshotReceived += args => snapshotVersions.Add(args.Desired!.PropertiesVersion);

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 3, payload: null);
            Assert.True(await getPublished.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
            Assert.True(await getPublished.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
            await secondAttemptScheduled.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            lock (timedOutAttempts)
            {
                Assert.Equal(s_expectedTwoAttempts, timedOutAttempts);
            }
            Assert.NotEqual(connection.PublishedMessages[0].CorrelationData, connection.PublishedMessages[1].CorrelationData);

            // Only the response to the latest attempt is applied.
            await ReceiveGetResponseAsync(connection, connection.PublishedMessages[0], 3, "{}");
            await ReceiveGetResponseAsync(connection, connection.PublishedMessages[1], 3, "{}");
            Assert.Equal(3ul, Assert.Single(snapshotVersions));
        }

        [Fact]
        public async Task DesiredResync_IsDiscardedOnNewConnection()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);

            bool eventRaised = false;
            twinClient.TwinSnapshotReceived += _ => eventRaised = true;

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 3, payload: null);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);

            connection.ConnectionCorrelationId = Guid.NewGuid();
            await ReceiveGetResponseAsync(connection, getPublish, 3, "{}");

            Assert.False(eventRaised);
        }

        [Fact]
        public async Task DesiredResync_IsDiscardedWhenConnectionIsLost()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);

            bool eventRaised = false;
            twinClient.TwinSnapshotReceived += _ => eventRaised = true;

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 3, payload: null);
            MqttPublish getPublish = await connection.WaitForPublishedMessagesAsync(1);

            // Even before the device reconnects (with the same correlation ID, as seen by this client), the resync is abandoned.
            connection.SimulateConnectionLost();
            await ReceiveGetResponseAsync(connection, getPublish, 3, "{}");

            Assert.False(eventRaised);
        }

        [Fact]
        public async Task GetTwinAsync_WithDesiredPayload_AdvancesLocalDesiredVersion()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            connection.OnPublish = async publish =>
            {
                var response = new TwinGetResponse()
                {
                    DesiredVersion = 5,
                    DesiredPayload = ByteString.CopyFromUtf8("{}"),
                };
                await connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray()));
                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            await twinClient.GetTwinAsync(getReported: false, cancellationToken: TestContext.Current.CancellationToken);
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 5, payload: null);

            // The probe matched the version the application fetched, so no resync GET was sent.
            Assert.Single(connection.PublishedMessages);
        }

        [Fact]
        public async Task RestoredDesiredVersion_NextPatchIsDeliveredWithoutResync()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection, new TwinState() { DesiredVersion = 5 });

            DesiredPatchReceivedEventArgs? received = null;
            twinClient.DesiredPatchReceived += args => received = args;

            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 5, payload: null);
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 6, "{\"fanSpeed\":60}");

            Assert.Empty(connection.PublishedMessages);
            Assert.Equal(6ul, received!.DesiredPropertiesVersion);
            Assert.Equal(6ul, twinClient.GetTwinState().DesiredVersion);
        }

        [Fact]
        public async Task ReportedPatchOk_RecordsReportedVersionOnlyWhenDeviceHeldPreviousVersion()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection, new TwinState() { ReportedVersion = 3 });
            await ConnectAsync(connection, 1, reportedVersion: 3);

            ulong nextResponseVersion = 0;
            connection.OnPublish = async publish =>
            {
                var response = new ReportedPatchResponse() { Result = Result.Ok, Version = nextResponseVersion };
                await connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-reported-patch-response:1", publish.CorrelationData!, response.ToByteArray()));
                return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
            };

            nextResponseVersion = 4;
            await twinClient.UpdateReportedPropertiesAsync(new() { ReportedProperties = new JsonObject() }, TestContext.Current.CancellationToken);
            Assert.Equal(4ul, twinClient.GetTwinState().ReportedVersion);

            // Version 5 was written by someone else, so this device doesn't hold the reported properties at version 6 in full.
            nextResponseVersion = 6;
            await twinClient.UpdateReportedPropertiesAsync(new() { ReportedProperties = new JsonObject() }, TestContext.Current.CancellationToken);
            Assert.Equal(0ul, twinClient.GetTwinState().ReportedVersion);
        }

        [Fact]
        public async Task HubIdentityChanged_DiscardsCopyOfTwinAndKeepsPendingPatches()
        {
            (MockFeatureConnectionClient connection, _) = CreateConnectionWithCorrelationId();
            TwinState restored = new()
            {
                DesiredVersion = 5,
                Desired = new JsonObject() { ["mode"] = "eco" },
                ReportedVersion = 3,
                Reported = new JsonObject() { ["temperature"] = 20 },
                PendingReportedPatches = [new JsonObject() { ["temperature"] = 21 }],
            };
            using TwinClient twinClient = new(connection, restored);
            TwinState? raised = null;
            twinClient.TwinStateChanged += state => raised = state;

            connection.SimulateHubIdentityChanged();

            TwinState state = twinClient.GetTwinState();
            Assert.Equal(0ul, state.DesiredVersion);
            Assert.Empty(state.Desired);
            Assert.Equal(0ul, state.ReportedVersion);
            Assert.Empty(state.Reported);
            Assert.Equal(21, (int)Assert.Single(state.PendingReportedPatches)["temperature"]!);
            Assert.Equal(0ul, raised!.DesiredVersion);

            // The connect sync fetches the new identity's desired properties in full.
            await ConnectAsync(connection, 5, "{\"mode\":\"cool\"}");
            Assert.Equal("cool", (string)twinClient.GetTwinState().Desired["mode"]!);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_BeforeConnecting_IsSentOnceConnected()
        {
            MockFeatureConnectionClient connection = new() { IsConnectionTargetSet = false };
            using TwinClient twinClient = new(connection);

            Task<ReportedPatchResponse> first = UpdateReportedAsync(twinClient, "{\"a\":1}");
            Task<ReportedPatchResponse> second = UpdateReportedAsync(twinClient, "{\"b\":2}");
            Assert.False(first.IsCompleted);
            Assert.Empty(connection.PublishedMessages);

            Guid connectionCorrelationId = Guid.NewGuid();
            connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId);
            connection.IsConnectionTargetSet = true;
            connection.ConnectionCorrelationId = connectionCorrelationId;
            await ConnectAsync(connection, 1, reportedVersion: 4);

            await WaitUntilAsync(() => connection.PublishedMessages.Count == 1);
            MqttPublish patchPublish = connection.PublishedMessages[0];
            (ulong ifMatch, JsonObject patch) = ParseReportedPatch(patchPublish);
            Assert.Equal(4ul, ifMatch);
            Assert.Equal("{\"a\":1,\"b\":2}", patch.ToJsonString());

            await RespondToReportedPatchAsync(connection, patchPublish, Result.Ok, 5);
            Assert.Equal(5ul, (await first).Version);
            Assert.Equal(5ul, (await second).Version);
        }

        [Fact]
        public async Task UpdateReportedPropertiesAsync_AfterDisconnect_IsSentOnceReconnected()
        {
            List<MqttPublish> patchPublishes = new();
            using MockConnectionMqttClient mqttClient = new();
            mqttClient.OnPublish = publish =>
            {
                string? type = publish.UserProperties.FirstOrDefault(p => p.Name == "type")?.ReadValueAsString();
                if (type == "twin-reported-patch:1")
                {
                    lock (patchPublishes)
                    {
                        patchPublishes.Add(publish);
                    }
                }
                else if (type == "twin-get:1")
                {
                    // Answers each connect sync's GET, which reveals IoT hub's version of the reported properties.
                    var response = new TwinGetResponse() { DesiredVersion = 1, DesiredPayload = ByteString.CopyFromUtf8("{}"), ReportedVersion = 4 };
                    _ = Task.Run(() => mqttClient.SimulatePublishReceivedAsync(CreateInboundTwinPublish("twin-get-response:1", publish.CorrelationData!, response.ToByteArray())));
                }

                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            };
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            using TwinClient twinClient = new(connection);
            ConnectionContext context = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId);
            await connection.ConnectToHubAsync(context, TestContext.Current.CancellationToken);
            await connection.DisconnectAsync(null, TestContext.Current.CancellationToken);

            Task<ReportedPatchResponse> update = UpdateReportedAsync(twinClient, "{\"a\":1}");
            Assert.False(update.IsCompleted);
            lock (patchPublishes)
            {
                Assert.Empty(patchPublishes);
            }

            await connection.ConnectToHubAsync(context, TestContext.Current.CancellationToken);

            await WaitUntilAsync(() => { lock (patchPublishes) { return patchPublishes.Count == 1; } });
            MqttPublish patchPublish = patchPublishes[0];
            Assert.Equal(4ul, ParseReportedPatch(patchPublish).IfMatch);

            var response = new ReportedPatchResponse() { Result = Result.Ok, Version = 5 };
            await mqttClient.SimulatePublishReceivedAsync(CreateInboundTwinPublish("twin-reported-patch-response:1", patchPublish.CorrelationData!, response.ToByteArray()));
            Assert.Equal(5ul, (await update).Version);
        }

        [Fact]
        public async Task Constructor_WithTwinState_RestoresVersionsAndSendsPendingPatchesOnceConnected()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            TwinState initialState = JsonSerializer.Deserialize<TwinState>(
                "{\"DesiredVersion\":3,\"Desired\":{\"d\":1},\"ReportedVersion\":4,\"Reported\":{\"a\":0,\"c\":3},\"PendingReportedPatches\":[{\"a\":1},{\"b\":2}]}")!;
            using TwinClient twinClient = new(connection, initialState);
            List<string> events = new();
            TwinState? latestState = null;
            twinClient.ReportedPatchCompleted += args => events.Add($"completed {args.Patch.ToJsonString()} {args.Response?.Result}");
            twinClient.TwinStateChanged += state =>
            {
                events.Add("state");
                latestState = state;
            };

            Assert.Equal(3ul, twinClient.GetTwinState().DesiredVersion);
            Assert.Equal(4ul, twinClient.GetTwinState().ReportedVersion);
            Assert.Equal(2, twinClient.GetTwinState().PendingReportedPatches.Count);
            Assert.Empty(connection.PublishedMessages);

            // IoT hub's desired properties match the restored ones, so they are kept.
            await ConnectAsync(connection, 3, "{\"d\":1}", reportedVersion: 4);
            await WaitUntilAsync(() => connection.PublishedMessages.Count == 1);
            MqttPublish patchPublish = connection.PublishedMessages[0];
            (ulong ifMatch, JsonObject patch) = ParseReportedPatch(patchPublish);
            Assert.Equal(4ul, ifMatch);
            Assert.Equal("{\"a\":1,\"b\":2}", patch.ToJsonString());

            await RespondToReportedPatchAsync(connection, patchPublish, Result.Ok, 5);

            Assert.Equal(["completed {\"a\":1,\"b\":2} Ok", "state"], events);
            Assert.NotNull(latestState);
            Assert.Equal(3ul, latestState.DesiredVersion);
            Assert.Equal("{\"d\":1}", latestState.Desired.ToJsonString());
            Assert.Equal(5ul, latestState.ReportedVersion);
            Assert.Equal("{\"a\":1,\"c\":3,\"b\":2}", latestState.Reported.ToJsonString());
            Assert.Empty(latestState.PendingReportedPatches);
        }

        [Fact]
        public async Task TwinState_TracksDesiredChangesAndOnlyAppliedReportedPatches()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            using TwinClient twinClient = new(connection);
            await ConnectAsync(connection, 1, "{\"x\":{\"y\":1,\"z\":2}}", reportedVersion: 2);
            Task<DeviceTwin> reportedGet = twinClient.GetTwinAsync(getDesired: false, cancellationToken: TestContext.Current.CancellationToken);
            await ReceiveGetResponseAsync(connection, await connection.WaitForPublishedMessagesAsync(1), 1, "{}", 2, "{\"r\":1}");
            await reportedGet;
            await ReceiveDesiredPatchAsync(connection, connectionCorrelationId, 2, "{\"x\":{\"y\":null,\"w\":3}}");

            Task<ReportedPatchResponse> rejected = UpdateReportedAsync(twinClient, "{\"bad\":1}");
            await WaitUntilAsync(() => connection.PublishedMessages.Count(p => GetType(p) == "twin-reported-patch:1") == 1);
            await RespondToReportedPatchAsync(connection, connection.PublishedMessages.Last(p => GetType(p) == "twin-reported-patch:1"), Result.PayloadTooLarge, 2);
            await rejected;

            Task<ReportedPatchResponse> applied = UpdateReportedAsync(twinClient, "{\"r\":null,\"s\":2}");
            await WaitUntilAsync(() => connection.PublishedMessages.Count(p => GetType(p) == "twin-reported-patch:1") == 2);
            await RespondToReportedPatchAsync(connection, connection.PublishedMessages.Last(p => GetType(p) == "twin-reported-patch:1"), Result.Ok, 3);
            await applied;

            TwinState state = twinClient.GetTwinState();
            Assert.Equal(2ul, state.DesiredVersion);
            Assert.Equal("{\"x\":{\"z\":2,\"w\":3}}", state.Desired.ToJsonString());
            Assert.Equal(3ul, state.ReportedVersion);
            Assert.Equal("{\"s\":2}", state.Reported.ToJsonString());
            Assert.Empty(state.PendingReportedPatches);
        }

        [Fact]
        public async Task EnqueueReportedPropertiesUpdate_PersistsPatchBeforeReturningAndRaisesSendFailure()
        {
            (MockFeatureConnectionClient connection, Guid connectionCorrelationId) = CreateConnectionWithCorrelationId();
            connection.OnPublish = publish => GetType(publish) == "twin-reported-patch:1"
                ? throw new InvalidOperationException("send failed")
                : Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
            using TwinClient twinClient = new(connection);
            List<TwinState> states = new();
            ReportedPatchCompletedEventArgs? completion = null;
            twinClient.TwinStateChanged += states.Add;
            twinClient.ReportedPatchCompleted += args => completion = args;

            twinClient.EnqueueReportedPropertiesUpdate(JsonNode.Parse("{\"a\":1}")!.AsObject());

            Assert.Equal("{\"a\":1}", Assert.Single(Assert.Single(states).PendingReportedPatches).ToJsonString());

            await ConnectAsync(connection, 1, reportedVersion: 4);
            await WaitUntilAsync(() => completion != null);
            Assert.Equal("{\"a\":1}", completion!.Patch.ToJsonString());
            Assert.Null(completion.Response);
            Assert.IsType<InvalidOperationException>(completion.Error);
            await WaitUntilAsync(() => states.Last().PendingReportedPatches.Count == 0);
        }

        private static (MockFeatureConnectionClient, Guid) CreateConnectionWithCorrelationId()
        {
            Guid connectionCorrelationId = Guid.NewGuid();
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                ConnectionCorrelationId = connectionCorrelationId,
            };
            return (connection, connectionCorrelationId);
        }

        private static Task ReceiveDesiredPatchAsync(MockFeatureConnectionClient connection, Guid connectionCorrelationId, ulong version, string? payload)
        {
            var patch = new DesiredPatch() { Version = version };
            if (payload != null)
            {
                patch.Payload = ByteString.CopyFromUtf8(payload);
            }

            return connection.SimulateReceiveAsync(CreateInboundTwinPublish("desired-patch:1", connectionCorrelationId.ToByteArray(bigEndian: true), patch.ToByteArray()));
        }

        // Simulates the device presence flow completing on the connection's current correlation ID, and answers the connect sync's GET
        // of the desired properties. The GET is then removed from the published messages, so tests only see what follows.
        private static async Task ConnectAsync(MockFeatureConnectionClient connection, ulong desiredVersion, string desiredPayload = "{}", ulong reportedVersion = 1)
        {
            int before;
            lock (connection.PublishedMessages)
            {
                before = connection.PublishedMessages.Count;
            }

            connection.SimulateDevicePresenceEstablished(connection.ConnectionCorrelationId);

            MqttPublish? getPublish = null;
            await WaitUntilAsync(() =>
            {
                lock (connection.PublishedMessages)
                {
                    getPublish = connection.PublishedMessages.Skip(before).FirstOrDefault(publish => GetType(publish) == "twin-get:1");
                    return getPublish != null;
                }
            });

            Assert.Equal(Sections.Desired, TwinGet.Parser.ParseFrom(getPublish!.Payload).Sections);
            await ReceiveGetResponseAsync(connection, getPublish, desiredVersion, desiredPayload, reportedVersion);

            lock (connection.PublishedMessages)
            {
                int index = connection.PublishedMessages.IndexOf(getPublish);
                connection.PublishedMessages.RemoveAt(index);
                connection.PublishCancellationTokens.RemoveAt(index);
            }
        }
        private static async Task WaitUntilAsync(Func<bool> condition)
        {
            using CancellationTokenSource timeout = CancellationTokenSource.CreateLinkedTokenSource(TestContext.Current.CancellationToken);
            timeout.CancelAfter(TimeSpan.FromSeconds(10));
            while (!condition())
            {
                await Task.Delay(10, timeout.Token);
            }
        }

        private static Task ReceiveGetResponseAsync(
            MockFeatureConnectionClient connection,
            MqttPublish getPublish,
            ulong desiredVersion,
            string desiredPayload,
            ulong reportedVersion = 0,
            string? reportedPayload = null)
        {
            var response = new TwinGetResponse()
            {
                DesiredVersion = desiredVersion,
                DesiredPayload = ByteString.CopyFromUtf8(desiredPayload),
                ReportedVersion = reportedVersion,
            };

            if (reportedPayload != null)
            {
                response.ReportedPayload = ByteString.CopyFromUtf8(reportedPayload);
            }

            return connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-get-response:1", getPublish.CorrelationData!, response.ToByteArray()));
        }

        private static Task<ReportedPatchResponse> UpdateReportedAsync(TwinClient twinClient, string patch)
        {
            return twinClient.UpdateReportedPropertiesAsync(
                new() { ReportedProperties = JsonNode.Parse(patch)!.AsObject() },
                TestContext.Current.CancellationToken);
        }

        private static (ulong IfMatch, JsonObject Patch) ParseReportedPatch(MqttPublish publish)
        {
            ReportedPatch patch = ReportedPatch.Parser.ParseFrom(publish.Payload);
            return (patch.IfMatch, JsonNode.Parse(patch.Payload.ToStringUtf8())!.AsObject());
        }

        private static Task RespondToReportedPatchAsync(MockFeatureConnectionClient connection, MqttPublish patchPublish, Result result, ulong version)
        {
            var response = new ReportedPatchResponse() { Result = result, Version = version };
            return connection.SimulateReceiveAsync(CreateInboundTwinPublish("twin-reported-patch-response:1", patchPublish.CorrelationData!, response.ToByteArray()));
        }

        private static MqttPublish CreateInboundTwinPublish(string type, byte[]? correlationData, byte[] payload)
        {
            var publish = new MqttPublish()
            {
                Topic = IncomingTwinTopic,
                Payload = payload,
                CorrelationData = correlationData,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            };
            publish.UserProperties.Add(new("type", Encoding.UTF8.GetBytes(type)));
            return publish;
        }

        private static string GetType(MqttPublish publish)
        {
            return Assert.Single(publish.UserProperties, p => p.Name == "type").ReadValueAsString();
        }
    }
}
