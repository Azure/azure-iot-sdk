// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Google.Protobuf;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.MQTTv5.DirectMethods;
using Microsoft.Azure.Iot.Device.MQTTv5.Models;
using Microsoft.Azure.Iot.Device.Models.DirectMethods;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Models;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Text;
using Xunit;
using UnifiedConnectionClient = Microsoft.Azure.Iot.Device.Unified.Connection.ConnectionClient;
using UnifiedDirectMethodClient = Microsoft.Azure.Iot.Device.Unified.DirectMethods.DirectMethodClient;

namespace Microsoft.Azure.Iot.Device.UnitTests.MQTTv5
{
    public class DirectMethodClientUnitTests
    {
        private const string DeviceId = "someDeviceId";
        private const string IncomingMethodsTopic = "ih/someDeviceId/dev/methods";
        // The device ID is left for the connection client to fill in when it actually sends the publish.
        private const string OutgoingMethodsTopic = "ih/" + IConnectionClient.DeviceIdPlaceholder + "/srv";
        private const int MaxPayloadSize = 128 * 1024;

        [Fact]
        public void DirectMethodInvokedAsync_RejectsMultipleHandlers()
        {
            MockFeatureConnectionClient connection = new();
            using DirectMethodClient directMethodClient = new(connection);
            Func<DirectMethodRequestReceivedEventArgs, Task<DirectMethodResponse>> handler =
                _ => Task.FromResult(new DirectMethodResponse() { Status = 200 });

            Assert.Throws<InvalidOperationException>(() => directMethodClient.DirectMethodInvokedAsync += handler + handler);
            directMethodClient.DirectMethodInvokedAsync += handler;
            Assert.Throws<InvalidOperationException>(() => directMethodClient.DirectMethodInvokedAsync += handler);

            directMethodClient.DirectMethodInvokedAsync -= handler;
            directMethodClient.DirectMethodInvokedAsync += handler;
        }

        [Fact]
        public void Constructor_RejectsInvalidOptions()
        {
            MockFeatureConnectionClient connection = new();

            Assert.Throws<ArgumentOutOfRangeException>(() => new DirectMethodClient(connection, new DirectMethodClientOptions() { MaxConcurrentDirectMethods = 0 }));
            Assert.Throws<ArgumentOutOfRangeException>(() => new DirectMethodClient(connection, new DirectMethodClientOptions() { SafetyMargin = TimeSpan.FromTicks(-1) }));
            Assert.Throws<ArgumentOutOfRangeException>(() => new DirectMethodClient(connection, new DirectMethodClientOptions() { MinimumResponseTimeout = TimeSpan.FromTicks(-1) }));
            Assert.Throws<ArgumentNullException>(() => new DirectMethodClient(connection, null!));
        }

        [Fact]
        public async Task Request_InvokesHandlerAndPublishesExecutedResult()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);

            DirectMethodRequestReceivedEventArgs? received = null;
            directMethodClient.DirectMethodInvokedAsync += args =>
            {
                received = args;
                return Task.FromResult(new DirectMethodResponse() { Status = 201, Payload = Encoding.UTF8.GetBytes("{\"ok\":true}") });
            };

            byte[] correlationData = Guid.NewGuid().ToByteArray();
            MockMqttPublishReceivedEventArgs args = await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", correlationData, payload: "{\"delay\":5}"));

            Assert.NotNull(received);
            Assert.Equal("reboot", received.MethodName);
            Assert.Equal("{\"delay\":5}", Encoding.UTF8.GetString(received.Payload!));

            MqttPublish resultPublish = Assert.Single(connection.PublishedMessages);
            MethodResult result = AssertResult(resultPublish, correlationData, Outcome.Executed);
            Assert.Equal(201, result.Status);
            Assert.Equal("{\"ok\":true}", result.Payload.ToStringUtf8());
        }

        [Fact]
        public async Task Request_WithoutHandler_IsAnsweredWithMethodNotFound()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);

            byte[] correlationData = Guid.NewGuid().ToByteArray();
            await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", correlationData));

            MethodResult result = AssertResult(Assert.Single(connection.PublishedMessages), correlationData, Outcome.MethodNotFound);
            Assert.Equal(0, result.Status);
            Assert.True(result.Payload.IsEmpty);
        }

        // The unified direct method client's handler returns null when the application added no handler of its own.
        [Fact]
        public async Task Request_WhoseHandlerReturnsNull_IsAnsweredWithMethodNotFound()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);
            directMethodClient.DirectMethodInvokedAsync += _ => Task.FromResult<DirectMethodResponse>(null!);

            byte[] correlationData = Guid.NewGuid().ToByteArray();
            await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", correlationData));

            AssertResult(Assert.Single(connection.PublishedMessages), correlationData, Outcome.MethodNotFound);
        }

        [Theory]
        [InlineData(9u, false)]
        [InlineData(10u, true)]
        [InlineData(300u, true)]
        public async Task Request_WithResponseTimeoutBelowTheMinimum_IsAnsweredWithInsufficientTime(uint responseTimeoutSeconds, bool expectExecuted)
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection, new DirectMethodClientOptions() { MinimumResponseTimeout = TimeSpan.FromSeconds(10) });

            bool invoked = false;
            directMethodClient.DirectMethodInvokedAsync += _ =>
            {
                invoked = true;
                return Task.FromResult(new DirectMethodResponse() { Status = 200 });
            };

            byte[] correlationData = Guid.NewGuid().ToByteArray();
            await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", correlationData, responseTimeoutSeconds));

            Assert.Equal(expectExecuted, invoked);
            AssertResult(Assert.Single(connection.PublishedMessages), correlationData, expectExecuted ? Outcome.Executed : Outcome.InsufficientTime);
        }

        [Fact]
        public async Task Request_AtCapacity_IsAnsweredWithDeviceBusyUntilARunningHandlerReturns()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection, new DirectMethodClientOptions() { MaxConcurrentDirectMethods = 2 });

            int started = 0;
            TaskCompletionSource bothStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource handlersCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            directMethodClient.DirectMethodInvokedAsync += async _ =>
            {
                if (Interlocked.Increment(ref started) == 2)
                {
                    bothStarted.TrySetResult();
                }

                await handlersCanFinish.Task;
                return new DirectMethodResponse() { Status = 200 };
            };

            // Running handlers don't hold up the connection's receive path, so later requests are still answered.
            await connection.SimulateReceiveAsync(CreateRequest("first", Guid.NewGuid().ToByteArray()));
            await connection.SimulateReceiveAsync(CreateRequest("second", Guid.NewGuid().ToByteArray()));
            await bothStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            byte[] busyRequest = Guid.NewGuid().ToByteArray();
            await connection.SimulateReceiveAsync(CreateRequest("third", busyRequest));
            AssertResult(await connection.WaitForPublishedMessagesAsync(1), busyRequest, Outcome.DeviceBusy);

            // Running handlers stop counting once they return.
            handlersCanFinish.SetResult();
            await directMethodClient.WhenIdleAsync();
            Assert.Equal(3, connection.PublishedMessages.Count);

            byte[] laterRequest = Guid.NewGuid().ToByteArray();
            await ReceiveAsync(connection, directMethodClient, CreateRequest("fourth", laterRequest));
            AssertResult(connection.PublishedMessages[^1], laterRequest, Outcome.Executed);
        }

        [Theory]
        [InlineData(null, 200)]
        [InlineData(0, 200)]
        [InlineData(MaxPayloadSize, 400)]
        public async Task Response_WithinLimits_IsPublished(int? payloadSize, int status)
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);
            directMethodClient.DirectMethodInvokedAsync += _ => Task.FromResult(new DirectMethodResponse()
            {
                Status = status,
                Payload = payloadSize == null ? null : new byte[payloadSize.Value],
            });

            byte[] correlationData = Guid.NewGuid().ToByteArray();
            await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", correlationData));

            MethodResult result = AssertResult(Assert.Single(connection.PublishedMessages), correlationData, Outcome.Executed);
            Assert.Equal(status, result.Status);
            Assert.Equal(payloadSize ?? 0, result.Payload.Length);
        }

        [Fact]
        public async Task Response_WhosePayloadExceedsTheLimit_IsNotPublished()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);
            directMethodClient.DirectMethodInvokedAsync += _ => Task.FromResult(new DirectMethodResponse()
            {
                Status = 200,
                Payload = new byte[MaxPayloadSize + 1],
            });

            await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", Guid.NewGuid().ToByteArray()));

            Assert.Empty(connection.PublishedMessages);
        }

        [Fact]
        public async Task Request_WhoseHandlerThrows_GetsNoResult()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);
            directMethodClient.DirectMethodInvokedAsync += _ => throw new InvalidOperationException("mock handler failure");

            await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", Guid.NewGuid().ToByteArray()));

            Assert.Empty(connection.PublishedMessages);
        }

        [Fact]
        public async Task DirectMethodTrafficFlowsThroughTheConnectionManager()
        {
            using MockConnectionMqttClient mqttClient = new();
            using UnifiedConnectionClient connectionClient = new(new() { MqttClient = mqttClient });
            UnifiedDirectMethodClient directMethodClient = new(connectionClient);
            try
            {
                directMethodClient.DirectMethodInvokedAsync += _ => Task.FromResult(new DirectMethodResponse() { Status = 200 });

                await connectionClient.ConnectToHubAsync(
                    MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                    TestContext.Current.CancellationToken);

                byte[] correlationData = Guid.NewGuid().ToByteArray();
                MockMqttPublishReceivedEventArgs requestArgs = new()
                {
                    RejectRepeatedAcknowledgements = true,
                    Publish = CreateRequest("reboot", correlationData),
                };
                await mqttClient.SimulatePublishReceivedEventAsync(requestArgs);

                // Requests are sent with QoS 0, so there is nothing to acknowledge.
                Assert.Equal(0, requestArgs.AcknowledgeCount);

                // The result is sent in the background, to this device's ID.
                MqttPublish? resultPublish = null;
                await WaitUntilAsync(() =>
                {
                    resultPublish = mqttClient.SentMqttTrafficInOrder
                        .Select(traffic => traffic.Publish)
                        .OfType<MqttPublish>()
                        .SingleOrDefault(publish => publish.Topic == "ih/" + DeviceId + "/srv");
                    return resultPublish != null;
                });
                Assert.Equal("method-result:1", GetType(resultPublish!));
                Assert.Equal(Outcome.Executed, MethodResult.Parser.ParseFrom(resultPublish!.Payload).Outcome);
            }
            finally
            {
                directMethodClient.Dispose(false);
            }
        }

        [Fact]
        public async Task HandleReceivedMqttPublish_IgnoresUnrelatedTopics()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);

            bool invoked = false;
            directMethodClient.DirectMethodInvokedAsync += (_) =>
            {
                invoked = true;
                return Task.FromResult(new DirectMethodResponse() { Status = 200 });
            };

            MqttPublish otherTopic = CreateRequest("reboot", Guid.NewGuid().ToByteArray());
            otherTopic.Topic = "ih/someDeviceId/dev/twin";
            await ReceiveAsync(connection, directMethodClient, otherTopic);

            MqttPublish otherDevice = CreateRequest("reboot", Guid.NewGuid().ToByteArray());
            otherDevice.Topic = "ih/someOtherDeviceId/dev/methods";
            await ReceiveAsync(connection, directMethodClient, otherDevice);

            Assert.False(invoked);
            Assert.Empty(connection.PublishedMessages);
        }

        // Only method-request:1 is understood. Other types, including the 1.0 protocol's probe and exec, are ignored.
        [Theory]
        [InlineData("method-request:2")]
        [InlineData("method-request")]
        [InlineData("probe:1")]
        [InlineData("exec:1")]
        public async Task Request_OfAnUnsupportedType_IsIgnored(string type)
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);

            bool invoked = false;
            directMethodClient.DirectMethodInvokedAsync += (_) =>
            {
                invoked = true;
                return Task.FromResult(new DirectMethodResponse() { Status = 200 });
            };

            await ReceiveAsync(connection, directMethodClient, CreateRequest("reboot", Guid.NewGuid().ToByteArray(), type: type));

            Assert.False(invoked);
            Assert.Empty(connection.PublishedMessages);
        }

        [Fact]
        public async Task Request_WithMalformedPayload_IsLoggedAndIgnored()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);

            bool invoked = false;
            directMethodClient.DirectMethodInvokedAsync += (_) =>
            {
                invoked = true;
                return Task.FromResult(new DirectMethodResponse() { Status = 200 });
            };

            Guid requestId = Guid.NewGuid();
            // Request Ids are encoded big-endian on the wire.
            byte[] correlationData = requestId.ToByteArray(bigEndian: true);
            MqttPublish request = CreateRequest("reboot", correlationData);

            // Field 1 (method_name) declares 5 bytes of data, but none follow, so this is a truncated protobuf message.
            request.Payload = [0x0A, 0x05];

            using var listener = new CapturingTraceListener(requestId.ToString());
            Trace.Listeners.Add(listener);
            try
            {
                await ReceiveAsync(connection, directMethodClient, request);
            }
            finally
            {
                Trace.Listeners.Remove(listener);
            }

            Assert.Contains(listener.Messages, m => m.Contains("malformed payload", StringComparison.Ordinal));
            Assert.False(invoked);
            Assert.Empty(connection.PublishedMessages);
        }

        // The handler's token is cancelled at the response timeout less the safety margin (by default, 10% of the response
        // timeout, clamped to between 1 and 10 seconds), measured from when the request arrived.
        [Theory]
        [InlineData(10u, null, 9.0)]
        [InlineData(60u, null, 54.0)]
        [InlineData(300u, null, 290.0)]
        [InlineData(60u, 20.0, 40.0)]
        public async Task HandlerToken_IsCancelledAtTheResponseTimeoutLessTheSafetyMargin(uint responseTimeoutSeconds, double? safetyMarginSeconds, double expectedDeadlineSeconds)
        {
            MockFeatureConnectionClient connection = CreateConnection();
            ManualTimeProvider timeProvider = new();
            DirectMethodClientOptions options = new()
            {
                SafetyMargin = safetyMarginSeconds == null ? null : TimeSpan.FromSeconds(safetyMarginSeconds.Value),
            };
            using DirectMethodClient directMethodClient = new(connection, options, timeProvider);

            TaskCompletionSource<CancellationToken> handlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            directMethodClient.DirectMethodInvokedAsync += async args =>
            {
                handlerStarted.SetResult(args.CancellationToken);
                await Task.Delay(Timeout.Infinite, args.CancellationToken);
                return new DirectMethodResponse() { Status = 200 };
            };

            await connection.SimulateReceiveAsync(CreateRequest("reboot", Guid.NewGuid().ToByteArray(), responseTimeoutSeconds));
            CancellationToken handlerToken = await handlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            ManualTimer deadline = Assert.Single(timeProvider.Timers);
            Assert.Equal(TimeSpan.FromSeconds(expectedDeadlineSeconds), deadline.DueTime);
            Assert.False(handlerToken.IsCancellationRequested);

            deadline.Fire();
            await directMethodClient.WhenIdleAsync();

            // The handler gave up with the token, so it has no response to send.
            Assert.True(handlerToken.IsCancellationRequested);
            Assert.Empty(connection.PublishedMessages);
        }

        // The deadline only advises the handler. A handler that ignores it still has its response sent, since IoT hub may
        // still be waiting for it.
        [Fact]
        public async Task Response_ReturnedAfterTheHandlerDeadline_IsStillPublished()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            ManualTimeProvider timeProvider = new();
            using DirectMethodClient directMethodClient = new(connection, new DirectMethodClientOptions(), timeProvider);

            TaskCompletionSource<CancellationToken> handlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource handlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            directMethodClient.DirectMethodInvokedAsync += async args =>
            {
                handlerStarted.SetResult(args.CancellationToken);
                await handlerCanFinish.Task;
                return new DirectMethodResponse() { Status = 200 };
            };

            byte[] correlationData = Guid.NewGuid().ToByteArray();
            await connection.SimulateReceiveAsync(CreateRequest("reboot", correlationData, responseTimeoutSeconds: 30));
            CancellationToken handlerToken = await handlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            timeProvider.Advance(TimeSpan.FromSeconds(28));
            Assert.Single(timeProvider.Timers).Fire();
            Assert.True(handlerToken.IsCancellationRequested);

            handlerCanFinish.SetResult();
            await directMethodClient.WhenIdleAsync();

            AssertResult(Assert.Single(connection.PublishedMessages), correlationData, Outcome.Executed);
        }

        // IoT hub discards a result that arrives after the request's response timeout, so the client stops trying to send it then.
        [Fact]
        public async Task Result_WaitingForReconnection_IsDroppedAtTheResponseTimeout()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            using DirectMethodClient directMethodClient = new(connection);

            connection.SimulateConnectionLost();
            await connection.SimulateReceiveAsync(CreateRequest("reboot", Guid.NewGuid().ToByteArray(), responseTimeoutSeconds: 1));

            await directMethodClient.WhenIdleAsync().WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            connection.SimulateDevicePresenceEstablished();

            Assert.Empty(connection.PublishedMessages);
        }

        [Fact]
        public async Task Dispose_DetachesFromTheConnection()
        {
            MockFeatureConnectionClient connection = CreateConnection();
            DirectMethodClient directMethodClient = new(connection);
            directMethodClient.Dispose(false);

            await connection.SimulateReceiveAsync(CreateRequest("reboot", Guid.NewGuid().ToByteArray()));
            await directMethodClient.WhenIdleAsync();

            Assert.Empty(connection.PublishedMessages);
            Assert.False(connection.IsDisposed);
        }

        private static MockFeatureConnectionClient CreateConnection()
        {
            return new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
        }

        // Delivers a publish and waits for all the work the client started for it in the background.
        private static async Task<MockMqttPublishReceivedEventArgs> ReceiveAsync(MockFeatureConnectionClient connection, DirectMethodClient directMethodClient, MqttPublish publish)
        {
            MockMqttPublishReceivedEventArgs args = await connection.SimulateReceiveAsync(publish);
            await directMethodClient.WhenIdleAsync();
            return args;
        }

        private static MethodResult AssertResult(MqttPublish publish, byte[] correlationData, Outcome expectedOutcome)
        {
            Assert.Equal(OutgoingMethodsTopic, publish.Topic);
            Assert.Equal("method-result:1", GetType(publish));
            Assert.Equal("application/protobuf", publish.ContentType);
            Assert.Equal(MqttQualityOfServiceLevel.AtMostOnce, publish.QualityOfServiceLevel);
            Assert.Equal(correlationData, publish.CorrelationData);

            MethodResult result = MethodResult.Parser.ParseFrom(publish.Payload);
            Assert.Equal(expectedOutcome, result.Outcome);
            return result;
        }

        private static MqttPublish CreateRequest(string methodName, byte[] correlationData, uint responseTimeoutSeconds = 30, string payload = "{}", string type = "method-request:1")
        {
            MethodRequest request = new()
            {
                MethodName = methodName,
                Payload = ByteString.CopyFromUtf8(payload),
                ResponseTimeoutSeconds = responseTimeoutSeconds,
            };

            var publish = new MqttPublish()
            {
                Topic = IncomingMethodsTopic,
                Payload = request.ToByteArray(),
                CorrelationData = correlationData,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            };
            publish.UserProperties.Add(new("type", Encoding.UTF8.GetBytes(type)));
            return publish;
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

        private static string GetType(MqttPublish publish)
        {
            return Assert.Single(publish.UserProperties, p => p.Name == "type").ReadValueAsString();
        }

        // Timers created through this provider only fire when the test says so, and time only moves when the test advances it.
        private sealed class ManualTimeProvider : TimeProvider
        {
            private long _timestamp;

            public ConcurrentQueue<ManualTimer> Timers { get; } = new();

            public override long TimestampFrequency => TimeSpan.TicksPerSecond;

            public override long GetTimestamp()
            {
                long timestamp = Interlocked.Read(ref _timestamp);
                Interlocked.Exchange(ref AfterNextTimestamp, null)?.Invoke();
                return timestamp;
            }

            // Runs once, right after the next timestamp is read, to simulate time passing between two steps of the client's work.
            public Action? AfterNextTimestamp;

            public void Advance(TimeSpan duration) => Interlocked.Add(ref _timestamp, duration.Ticks);

            public override ITimer CreateTimer(TimerCallback callback, object? state, TimeSpan dueTime, TimeSpan period)
            {
                ManualTimer timer = new(callback, state, dueTime);
                Timers.Enqueue(timer);
                return timer;
            }
        }

        private sealed class ManualTimer : ITimer
        {
            private readonly TimerCallback _callback;
            private readonly object? _state;
            private bool _disposed;

            public ManualTimer(TimerCallback callback, object? state, TimeSpan dueTime)
            {
                _callback = callback;
                _state = state;
                DueTime = dueTime;
            }

            public TimeSpan DueTime { get; private set; }

            public bool IsDisposed => _disposed;

            public void Fire()
            {
                if (!_disposed)
                {
                    _callback(_state);
                }
            }

            public bool Change(TimeSpan dueTime, TimeSpan period)
            {
                if (_disposed)
                {
                    return false;
                }

                DueTime = dueTime;
                return true;
            }

            public void Dispose() => _disposed = true;

            public ValueTask DisposeAsync()
            {
                Dispose();
                return ValueTask.CompletedTask;
            }
        }

        // Trace listeners are process-wide, so only keep messages that mention this test's request Id.
        private sealed class CapturingTraceListener : TraceListener
        {
            private readonly string _filter;

            public CapturingTraceListener(string filter)
            {
                _filter = filter;
            }

            public ConcurrentQueue<string> Messages { get; } = new();

            public override void Write(string? message) => Capture(message);

            public override void WriteLine(string? message) => Capture(message);

            public override void TraceEvent(TraceEventCache? eventCache, string source, TraceEventType eventType, int id, string? format, params object?[]? args)
            {
                Capture(args == null || format == null ? format : string.Format(System.Globalization.CultureInfo.InvariantCulture, format, args));
            }

            private void Capture(string? message)
            {
                if (message != null && message.Contains(_filter, StringComparison.Ordinal))
                {
                    Messages.Enqueue(message);
                }
            }
        }
    }
}
