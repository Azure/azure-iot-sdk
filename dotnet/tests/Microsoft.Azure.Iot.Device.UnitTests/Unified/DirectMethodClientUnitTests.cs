// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Google.Protobuf;
using Microsoft.Azure.Iot.Device.Models.DirectMethods;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Unified.Connection;
using Microsoft.Azure.Iot.Device.Unified.DirectMethods;
using System.Text;
using Xunit;

namespace Microsoft.Azure.Iot.Device.UnitTests.Unified
{
    public class DirectMethodClientUnitTests
    {
        private const string DeviceId = "someDeviceId";

        [Fact]
        public async Task Classic_InvokesHandlerAndPublishesResponse()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using DirectMethodClient directMethodClient = new(connection);

            byte[] responseBody = Encoding.UTF8.GetBytes("{\"result\":\"ok\"}");
            DirectMethodRequestReceivedEventArgs? invokedArgs = null;

            directMethodClient.DirectMethodInvokedAsync += (args) =>
            {
                invokedArgs = args;
                return Task.FromResult(new DirectMethodResponse() { Status = 200, Payload = responseBody });
            };

            await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "$iothub/methods/POST/reboot/?$rid=42",
                Payload = Encoding.UTF8.GetBytes("{\"delaySeconds\":0}"),
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            });

            MqttPublish responsePublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.NotNull(invokedArgs);
            Assert.Equal("reboot", invokedArgs!.MethodName);
            Assert.Equal("{\"delaySeconds\":0}", Encoding.UTF8.GetString(invokedArgs.Payload!));

            Assert.Single(connection.PublishedMessages);
            Assert.Equal("$iothub/methods/res/200/?$rid=42", responsePublish.Topic);
            Assert.Equal(responseBody, responsePublish.Payload);
        }

        [Fact]
        public async Task Classic_ResponseWaitingForReconnectionDoesNotBlockReceivedPublishDelivery()
        {
            MockConnectionMqttClient mqttClient = new();
            ConnectionClient connectionClient = new(new() { MqttClient = mqttClient });
            using DirectMethodClient directMethodClient = new(connectionClient);
            directMethodClient.DirectMethodInvokedAsync += _ => Task.FromResult(new DirectMethodResponse() { Status = 200 });
            await connectionClient.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                TestContext.Current.CancellationToken);

            // The connection drops while the response is being sent.
            TaskCompletionSource responseAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mqttClient.OnPublish = _ =>
            {
                mqttClient.SimulateConnectionDroppedBeforeDisconnectCallback();
                responseAttempted.TrySetResult();
                throw new MqttClientNotConnectedException("Connection lost.");
            };

            // MQTTnet raises the disconnect callback, and so reconnects, only once the received publish's handlers
            // return, so a handler that waits for the reconnection never returns.
            Task delivery = Task.Run(() => mqttClient.SimulatePublishReceivedAsync(new MqttPublish()
            {
                Topic = "$iothub/methods/POST/reboot/?$rid=42",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            }), TestContext.Current.CancellationToken);
            await delivery.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            await responseAttempted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            mqttClient.OnPublish = null;
            await mqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.KeepAliveTimeout);

            // The client reconnects, then sends the response.
            using CancellationTokenSource timeout = CancellationTokenSource.CreateLinkedTokenSource(TestContext.Current.CancellationToken);
            timeout.CancelAfter(TimeSpan.FromSeconds(10));
            while (!mqttClient.SentMqttTrafficInOrder.Any(traffic => traffic.Publish?.Topic == "$iothub/methods/res/200/?$rid=42"))
            {
                await Task.Delay(10, timeout.Token);
            }

            Assert.Equal(2, mqttClient.ConnectAttemptCount);
        }

        [Fact]
        public async Task Classic_IgnoresUnrelatedTopics()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using DirectMethodClient directMethodClient = new(connection);

            bool invoked = false;
            directMethodClient.DirectMethodInvokedAsync += (_) =>
            {
                invoked = true;
                return Task.FromResult(new DirectMethodResponse() { Status = 200 });
            };

            await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = $"devices/{DeviceId}/messages/devicebound/irrelevant",
                Payload = Encoding.UTF8.GetBytes("irrelevant"),
            });

            Assert.False(invoked);
            Assert.Empty(connection.PublishedMessages);
        }

        [Fact]
        public async Task MqttV5_AutoAcceptsProbeThenInvokesHandlerAndPublishesResult()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using DirectMethodClient directMethodClient = new(connection);

            byte[] responseBody = Encoding.UTF8.GetBytes("done");
            directMethodClient.DirectMethodInvokedAsync += (_) =>
                Task.FromResult(new DirectMethodResponse() { Status = 200, Payload = responseBody });

            byte[] correlationData = Guid.NewGuid().ToByteArray();

            // The unified client auto-accepts any probe on an MQTT 5 hub since classic hubs have no probe concept.
            var probe = new Probe() { MethodName = "reboot", ResponseTimeoutSeconds = 30 };
            await connection.SimulateReceiveAsync(CreateMqttv5MethodPublish("probe:1", correlationData, probe.ToByteArray()));

            // The probe ack and result are sent in the background.
            MqttPublish probeAckPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Single(connection.PublishedMessages);
            // The device ID is left for the connection client to fill in when it actually sends the publish.
            Assert.Equal($"ih/{Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.DeviceIdPlaceholder}/srv/methods", probeAckPublish.Topic);
            Assert.Equal("probe-ack:1", GetType(probeAckPublish));

            ProbeAck sentProbeAck = ProbeAck.Parser.ParseFrom(probeAckPublish.Payload);
            ByteString readyId = sentProbeAck.Ready.ReadyId;

            var exec = new Exec() { ReadyId = readyId, Params = ByteString.CopyFromUtf8("{}") };
            await connection.SimulateReceiveAsync(CreateMqttv5MethodPublish("exec:1", correlationData, exec.ToByteArray()));

            MqttPublish resultPublish = await connection.WaitForPublishedMessagesAsync(2);
            Assert.Equal(2, connection.PublishedMessages.Count);
            Assert.Equal("result:1", GetType(resultPublish));
            Result result = Result.Parser.ParseFrom(resultPublish.Payload);
            Assert.Equal(200, result.Status);
            Assert.Equal(responseBody, result.Body.ToByteArray());
        }

        [Fact]
        public async Task MqttV5_RejectsProbeAsMethodNotFoundWhenNoHandlerIsSet()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using DirectMethodClient directMethodClient = new(connection);

            var probe = new Probe() { MethodName = "reboot", ResponseTimeoutSeconds = 30 };
            MockMqttPublishReceivedEventArgs args = await connection.SimulateReceiveAsync(CreateMqttv5MethodPublish("probe:1", Guid.NewGuid().ToByteArray(), probe.ToByteArray()));

            Assert.Equal(0, args.AcknowledgeCount);
            MqttPublish probeAckPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Single(connection.PublishedMessages);
            Assert.Equal("probe-ack:1", GetType(probeAckPublish));
            ProbeAck sentProbeAck = ProbeAck.Parser.ParseFrom(probeAckPublish.Payload);
            Assert.Equal(ProbeAck.ResultOneofCase.Rejected, sentProbeAck.ResultCase);
            Assert.Equal(RejectedReason.MethodNotFound, sentProbeAck.Rejected.Reason);
        }

        [Fact]
        public async Task MqttV5_DisposeAndReplace_DetachesPreviousClientFromSharedConnection()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            DirectMethodClient previousClient = new(connection);

            previousClient.Dispose(false);

            using DirectMethodClient replacementClient = new(connection);
            replacementClient.DirectMethodInvokedAsync += _ =>
                Task.FromResult(new DirectMethodResponse() { Status = 200 });

            var probe = new Probe() { MethodName = "reboot", ResponseTimeoutSeconds = 30 };
            await connection.SimulateReceiveAsync(CreateMqttv5MethodPublish("probe:1", Guid.NewGuid().ToByteArray(), probe.ToByteArray()));

            Assert.False(connection.IsDisposed);
            MqttPublish probeAckPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Single(connection.PublishedMessages);
            ProbeAck sentProbeAck = ProbeAck.Parser.ParseFrom(probeAckPublish.Payload);
            Assert.Equal(ProbeAck.ResultOneofCase.Ready, sentProbeAck.ResultCase);
        }

        [Fact]
        public void DirectMethodInvokedAsync_RejectsASecondHandler()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using DirectMethodClient directMethodClient = new(connection);
            Func<DirectMethodRequestReceivedEventArgs, Task<DirectMethodResponse>> handler =
                _ => Task.FromResult(new DirectMethodResponse() { Status = 200 });

            directMethodClient.DirectMethodInvokedAsync += handler;

            Assert.Throws<InvalidOperationException>(() => directMethodClient.DirectMethodInvokedAsync += handler);

            directMethodClient.DirectMethodInvokedAsync -= handler;
            directMethodClient.DirectMethodInvokedAsync += handler;
        }

        private static MqttPublish CreateMqttv5MethodPublish(string type, byte[] correlationData, byte[] payload)
        {
            var publish = new MqttPublish()
            {
                Topic = $"ih/{DeviceId}/dev/methods",
                Payload = payload,
                CorrelationData = correlationData,
                MessageExpiryInterval = 30,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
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
