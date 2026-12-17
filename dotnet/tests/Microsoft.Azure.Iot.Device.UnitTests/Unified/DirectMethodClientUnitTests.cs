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
        public async Task MqttV5_InvokesHandlerAndPublishesResult()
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
            await connection.SimulateReceiveAsync(CreateMqttv5MethodRequest(correlationData));

            // The result is sent in the background.
            MqttPublish resultPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Single(connection.PublishedMessages);
            // The device ID is left for the connection client to fill in when it actually sends the publish.
            Assert.Equal($"ih/{Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.DeviceIdPlaceholder}/srv", resultPublish.Topic);
            Assert.Equal("method-result:1", GetType(resultPublish));
            Assert.Equal(correlationData, resultPublish.CorrelationData);
            MethodResult result = MethodResult.Parser.ParseFrom(resultPublish.Payload);
            Assert.Equal(Outcome.Executed, result.Outcome);
            Assert.Equal(200, result.Status);
            Assert.Equal(responseBody, result.Payload.ToByteArray());
        }

        [Fact]
        public async Task MqttV5_AnswersMethodNotFoundWhenNoHandlerIsSet()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using DirectMethodClient directMethodClient = new(connection);

            await connection.SimulateReceiveAsync(CreateMqttv5MethodRequest(Guid.NewGuid().ToByteArray()));

            MqttPublish resultPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Single(connection.PublishedMessages);
            Assert.Equal("method-result:1", GetType(resultPublish));
            Assert.Equal(Outcome.MethodNotFound, MethodResult.Parser.ParseFrom(resultPublish.Payload).Outcome);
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

            await connection.SimulateReceiveAsync(CreateMqttv5MethodRequest(Guid.NewGuid().ToByteArray()));

            Assert.False(connection.IsDisposed);
            MqttPublish resultPublish = await connection.WaitForPublishedMessagesAsync(1);
            Assert.Single(connection.PublishedMessages);
            Assert.Equal(Outcome.Executed, MethodResult.Parser.ParseFrom(resultPublish.Payload).Outcome);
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

        private static MqttPublish CreateMqttv5MethodRequest(byte[] correlationData)
        {
            MethodRequest request = new()
            {
                MethodName = "reboot",
                Payload = ByteString.CopyFromUtf8("{}"),
                ResponseTimeoutSeconds = 30,
            };

            var publish = new MqttPublish()
            {
                Topic = $"ih/{DeviceId}/dev/methods",
                Payload = request.ToByteArray(),
                CorrelationData = correlationData,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            };
            publish.UserProperties.Add(new("type", Encoding.UTF8.GetBytes("method-request:1")));
            return publish;
        }

        private static string GetType(MqttPublish publish)
        {
            return Assert.Single(publish.UserProperties, p => p.Name == "type").ReadValueAsString();
        }
    }
}
