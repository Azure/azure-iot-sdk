// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.Models.Telemetry;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Unified.Connection;
using Microsoft.Azure.Iot.Device.Unified.Telemetry;
using System.Text;
using Xunit;

namespace Microsoft.Azure.Iot.Device.UnitTests.Unified
{
    public class TelemetryClientUnitTests
    {
        private const string DeviceId = "someDeviceId";

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_DecodesPropertiesAndDeliversPayload()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += received.HandleAsync;
            byte[] payload = Encoding.UTF8.GetBytes("hello");
            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new MqttPublish
                {
                    Topic = $"devices/{DeviceId}/messages/devicebound/"
                        + "%24.mid=message%2F1&%24.cid=correlation%201&%24.ct=application%2Fjson&%24.ce=utf-8"
                        + "&custom%20key=value%26with%3Ddelimiters&empty=&flag&equals=a=b&plus=%2B",
                    Payload = payload,
                    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                },
            };

            await connection.SimulateReceiveAsync(args);

            CloudToDeviceTelemetry message = Assert.Single(await received.WaitForMessagesAsync(1));
            Assert.Equal(payload, message.Payload);
            Assert.Equal("message/1", message.MessageId);
            Assert.Equal("correlation 1", message.CorrelationId);
            Assert.Equal("application/json", message.ContentType);
            Assert.Equal("utf-8", message.ContentEncoding);
            Assert.Equal(5, message.UserProperties.Count);
            Assert.Equal("value&with=delimiters", message.UserProperties["custom key"]);
            Assert.Equal("", message.UserProperties["empty"]);
            Assert.Equal("", message.UserProperties["flag"]);
            Assert.Equal("a=b", message.UserProperties["equals"]);
            Assert.Equal("+", message.UserProperties["plus"]);
            Assert.False(args.IsAcknowledged);
        }

        [Theory]
        [InlineData("")]
        [InlineData("$.mid=message-1&$.cid=correlation-1&$.ct=text%2Fplain&$.ce=utf-8")]
        public async Task CloudToDeviceTelemetryReceivedAsync_HandlesOptionalPropertyBag(string propertyBag)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += received.HandleAsync;
            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new MqttPublish
                {
                    Topic = $"devices/{DeviceId}/messages/devicebound/{propertyBag}",
                    Payload = Array.Empty<byte>(),
                    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                },
            };

            await connection.SimulateReceiveAsync(args);

            CloudToDeviceTelemetry message = Assert.Single(await received.WaitForMessagesAsync(1));
            Assert.Empty(message.Payload);
            Assert.Equal(propertyBag.Length == 0 ? null : "message-1", message.MessageId);
            Assert.Equal(propertyBag.Length == 0 ? null : "correlation-1", message.CorrelationId);
            Assert.Equal(propertyBag.Length == 0 ? null : "text/plain", message.ContentType);
            Assert.Equal(propertyBag.Length == 0 ? null : "utf-8", message.ContentEncoding);
            Assert.Empty(message.UserProperties);
            Assert.False(args.IsAcknowledged);
        }

        [Theory]
        [InlineData("$dps/registrations/res/200/?$rid=1", false)]
        [InlineData("$iothub/twin/res/200/?$rid=1", true)]
        [InlineData("other/someDeviceId/messages/devicebound/", true)]
        [InlineData("devices/someDeviceId/messages/events/", true)]
        [InlineData("devices/anotherDevice/messages/devicebound/", true)]
        [InlineData("devices/someDeviceIdSuffix/messages/devicebound/", true)]
        [InlineData("devices/someDeviceId/messages/devicebound/", false)]
        public async Task CloudToDeviceTelemetryReceivedAsync_IgnoresUnrelatedOrDisconnectedPublishes(string topic, bool connected)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = connected
                    ? MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId)
                    : null,
            };
            using TelemetryClient telemetryClient = new(connection);
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += received.HandleAsync;
            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new MqttPublish { Topic = topic, QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce },
            };

            await connection.SimulateReceiveAsync(args);

            // Messages are delivered in order, so once a later message is delivered, an ignored one can no longer be.
            connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId);
            await connection.SimulateReceiveAsync(new MqttPublish
            {
                Topic = $"devices/{DeviceId}/messages/devicebound/",
                Payload = Encoding.UTF8.GetBytes("later"),
            });
            CloudToDeviceTelemetry message = Assert.Single(await received.WaitForMessagesAsync(1));
            Assert.Equal(Encoding.UTF8.GetBytes("later"), message.Payload);
            Assert.False(args.IsAcknowledged);
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_UsesCurrentDeviceIdAfterConnectionChanges()
        {
            MockFeatureConnectionClient connection = new();
            using TelemetryClient telemetryClient = new(connection);
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += received.HandleAsync;

            foreach (string deviceId in new[] { DeviceId, "reassignedDeviceId" })
            {
                connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, deviceId);
                await connection.SimulateReceiveAsync(new MqttPublish
                {
                    Topic = $"devices/{deviceId}/messages/devicebound/",
                    Payload = Encoding.UTF8.GetBytes(deviceId),
                });
            }

            await connection.SimulateReceiveAsync(new MqttPublish { Topic = $"devices/{DeviceId}/messages/devicebound/" });
            await connection.SimulateReceiveAsync(new MqttPublish
            {
                Topic = "devices/reassignedDeviceId/messages/devicebound/",
                Payload = Encoding.UTF8.GetBytes("later"),
            });

            Assert.Collection(await received.WaitForMessagesAsync(3),
                message => Assert.Equal(Encoding.UTF8.GetBytes(DeviceId), message.Payload),
                message => Assert.Equal(Encoding.UTF8.GetBytes("reassignedDeviceId"), message.Payload),
                message => Assert.Equal(Encoding.UTF8.GetBytes("later"), message.Payload));
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_DeliversOffReceivePathWithoutAcknowledging()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);
            TaskCompletionSource handlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource completeHandler = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource handlerCompleted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += async _ =>
            {
                handlerStarted.SetResult();
                await completeHandler.Task;
                handlerCompleted.SetResult();
            };
            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new MqttPublish
                {
                    Topic = $"devices/{DeviceId}/messages/devicebound/",
                    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                },
            };

            try
            {
                // The receive path returns while the handler is still running.
                await connection.SimulateReceiveAsync(args).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await handlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                Assert.False(handlerCompleted.Task.IsCompleted);
            }
            finally
            {
                completeHandler.TrySetResult();
            }

            await handlerCompleted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.False(args.IsAcknowledged);
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_DeliversMessagesOneAtATimeInOrder()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);
            TaskCompletionSource firstHandlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource completeFirstHandler = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource secondHandlerRan = new(TaskCreationOptions.RunContinuationsAsynchronously);
            bool secondHandlerRanForFirstMessage = false;
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += async message =>
            {
                if (message.MessageId == "1")
                {
                    firstHandlerStarted.SetResult();
                    await completeFirstHandler.Task;
                }
            };
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += message =>
            {
                secondHandlerRanForFirstMessage |= message.MessageId == "1";
                return received.HandleAsync(message);
            };

            try
            {
                // The receive path returns while the first message's handlers are still running.
                for (int messageId = 1; messageId <= 3; messageId++)
                {
                    await connection.SimulateReceiveAsync(new MqttPublish { Topic = $"devices/{DeviceId}/messages/devicebound/%24.mid={messageId}" })
                        .WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                }

                await firstHandlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await Task.Delay(100, TestContext.Current.CancellationToken);
                Assert.False(secondHandlerRanForFirstMessage);
                Assert.Empty(await received.WaitForMessagesAsync(0));
            }
            finally
            {
                completeFirstHandler.TrySetResult();
            }

            Assert.Equal(["1", "2", "3"], (await received.WaitForMessagesAsync(3)).Select(message => message.MessageId));
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_HandlerFailureDoesNotStopLaterDeliveries()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += message => message.MessageId == "1"
                ? Task.FromException(new InvalidOperationException("Handler failed."))
                : Task.CompletedTask;
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += received.HandleAsync;

            await connection.SimulateReceiveAsync(new MqttPublish { Topic = $"devices/{DeviceId}/messages/devicebound/%24.mid=1" });
            await connection.SimulateReceiveAsync(new MqttPublish { Topic = $"devices/{DeviceId}/messages/devicebound/%24.mid=2" });

            Assert.Equal(["1", "2"], (await received.WaitForMessagesAsync(2)).Select(message => message.MessageId));
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_HandlerWaitingForReconnectionDoesNotBlockReceivedPublishDelivery()
        {
            MockConnectionMqttClient mqttClient = new();
            ConnectionClient connectionClient = new(new() { MqttClient = mqttClient });
            using TelemetryClient telemetryClient = new(connectionClient);
            TaskCompletionSource handlerCompleted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += async message =>
            {
                await telemetryClient.SendTelemetryAsync(new DeviceToCloudTelemetry() { Payload = message.Payload });
                handlerCompleted.SetResult();
            };
            await connectionClient.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                TestContext.Current.CancellationToken);

            // The connection drops while the handler is sending telemetry.
            TaskCompletionSource sendAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mqttClient.OnPublish = _ =>
            {
                mqttClient.SimulateConnectionDroppedBeforeDisconnectCallback();
                sendAttempted.TrySetResult();
                throw new MqttClientNotConnectedException("Connection lost.");
            };

            // MQTTnet raises the disconnect callback, and so reconnects, only once the received publish's handlers
            // return, so a handler that waits for the reconnection never returns.
            Task delivery = Task.Run(() => mqttClient.SimulatePublishReceivedAsync(new MqttPublish()
            {
                Topic = $"devices/{DeviceId}/messages/devicebound/",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            }), TestContext.Current.CancellationToken);
            await delivery.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            await sendAttempted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

            mqttClient.OnPublish = null;
            await mqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.KeepAliveTimeout);

            // The client reconnects, then the handler's telemetry is sent.
            await handlerCompleted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.Equal(2, mqttClient.ConnectAttemptCount);
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_IgnoresMessagesWithoutHandler()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);
            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new MqttPublish
                {
                    Topic = $"devices/{DeviceId}/messages/devicebound/",
                    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                },
            };

            await connection.SimulateReceiveAsync(args);

            Assert.False(args.IsAcknowledged);
        }

        [Fact]
        public async Task CloudToDeviceMessagesWithoutHandlerAreAcknowledgedOnReceipt()
        {
            using MockConnectionMqttClient mqttClient = new();
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            using TelemetryClient telemetryClient = new(connection);
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                TestContext.Current.CancellationToken);
            MockMqttPublishReceivedEventArgs args = CreateCloudToDeviceMessageArgs("1");

            await mqttClient.SimulatePublishReceivedEventAsync(args);

            Assert.Equal(1, args.AcknowledgeCount);
        }

        [Theory]
        [InlineData(false)]
        [InlineData(true)]
        public async Task CloudToDeviceMessagesAreAcknowledgedOnlyOnceTheirHandlersFinish(bool handlerThrows)
        {
            using MockConnectionMqttClient mqttClient = new();
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            using TelemetryClient telemetryClient = new(connection);
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                TestContext.Current.CancellationToken);
            TaskCompletionSource firstHandlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource completeFirstHandler = new(TaskCreationOptions.RunContinuationsAsynchronously);
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += async message =>
            {
                if (message.MessageId == "1")
                {
                    firstHandlerStarted.SetResult();
                    await completeFirstHandler.Task;
                }

                if (handlerThrows)
                {
                    throw new InvalidOperationException("Handler failed.");
                }
            };
            MockMqttPublishReceivedEventArgs first = CreateCloudToDeviceMessageArgs("1");
            MockMqttPublishReceivedEventArgs second = CreateCloudToDeviceMessageArgs("2");

            try
            {
                // While a handler runs, neither its message nor the ones waiting behind it are acknowledged, so IoT hub
                // stops sending once the device's queue is full.
                await mqttClient.SimulatePublishReceivedEventAsync(first).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await mqttClient.SimulatePublishReceivedEventAsync(second).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await firstHandlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                Assert.Equal(0, first.AcknowledgeCount);
                Assert.Equal(0, second.AcknowledgeCount);
            }
            finally
            {
                completeFirstHandler.TrySetResult();
            }

            await WaitForAcknowledgementAsync(first);
            await WaitForAcknowledgementAsync(second);
            Assert.Equal(1, first.AcknowledgeCount);
            Assert.Equal(1, second.AcknowledgeCount);
        }

        [Fact]
        public async Task CloudToDeviceMessageStillPendingAtDisposeIsNotAcknowledged()
        {
            using MockConnectionMqttClient mqttClient = new();
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            TelemetryClient telemetryClient = new(connection);
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                TestContext.Current.CancellationToken);
            TaskCompletionSource firstHandlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource completeFirstHandler = new(TaskCreationOptions.RunContinuationsAsynchronously);
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += async message =>
            {
                if (message.MessageId == "1")
                {
                    firstHandlerStarted.SetResult();
                    await completeFirstHandler.Task;
                }

                await received.HandleAsync(message);
            };
            MockMqttPublishReceivedEventArgs second = CreateCloudToDeviceMessageArgs("2");

            try
            {
                await mqttClient.SimulatePublishReceivedEventAsync(CreateCloudToDeviceMessageArgs("1"));
                await firstHandlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await mqttClient.SimulatePublishReceivedEventAsync(second);
                telemetryClient.Dispose();
            }
            finally
            {
                completeFirstHandler.TrySetResult();
            }

            // IoT hub delivers the message again on a later connection.
            await received.WaitForMessagesAsync(1);
            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.Equal(0, second.AcknowledgeCount);
        }

        private static MockMqttPublishReceivedEventArgs CreateCloudToDeviceMessageArgs(string messageId)
        {
            return new()
            {
                Publish = new()
                {
                    Topic = $"devices/{DeviceId}/messages/devicebound/%24.mid={messageId}",
                    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                },
            };
        }

        private static async Task WaitForAcknowledgementAsync(MockMqttPublishReceivedEventArgs args)
        {
            using CancellationTokenSource timeout = CancellationTokenSource.CreateLinkedTokenSource(TestContext.Current.CancellationToken);
            timeout.CancelAfter(TimeSpan.FromSeconds(10));
            while (!args.IsAcknowledged)
            {
                await Task.Delay(10, timeout.Token);
            }
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_UnsubscribesOnDispose()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            TelemetryClient telemetryClient = new(connection);
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += received.HandleAsync;
            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new MqttPublish { Topic = $"devices/{DeviceId}/messages/devicebound/" },
            };
            telemetryClient.Dispose();

            await connection.SimulateReceiveAsync(args);

            Assert.Empty(await received.WaitForMessagesAsync(0));
            Assert.False(args.IsAcknowledged);
        }

        [Fact]
        public async Task CloudToDeviceTelemetryReceivedAsync_DoesNotDeliverPendingMessagesAfterDispose()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            TelemetryClient telemetryClient = new(connection);
            TaskCompletionSource firstHandlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource completeFirstHandler = new(TaskCreationOptions.RunContinuationsAsynchronously);
            CloudToDeviceMessageCollector received = new();
            telemetryClient.CloudToDeviceTelemetryReceivedAsync += async message =>
            {
                if (message.MessageId == "1")
                {
                    firstHandlerStarted.SetResult();
                    await completeFirstHandler.Task;
                }

                await received.HandleAsync(message);
            };

            try
            {
                await connection.SimulateReceiveAsync(new MqttPublish { Topic = $"devices/{DeviceId}/messages/devicebound/%24.mid=1" });
                await firstHandlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await connection.SimulateReceiveAsync(new MqttPublish { Topic = $"devices/{DeviceId}/messages/devicebound/%24.mid=2" });
                telemetryClient.Dispose();
            }
            finally
            {
                completeFirstHandler.TrySetResult();
            }

            Assert.Equal(["1"], (await received.WaitForMessagesAsync(1)).Select(message => message.MessageId));
            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.Single(await received.WaitForMessagesAsync(0));
        }

        [Fact]
        public async Task SendTelemetryAsync_Classic_PublishesToEventsTopicWithPropertyBag()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);

            DeviceToCloudTelemetry message = new()
            {
                Payload = Encoding.UTF8.GetBytes("hello"),
                MessageId = "message-1",
                CorrelationId = "correlation-1",
                ContentType = "application/json",
                ContentEncoding = "utf-8",
            };
            message.UserProperties.Add("customKey", "custom value");

            await telemetryClient.SendTelemetryAsync(message, TestContext.Current.CancellationToken);

            MqttPublish publish = Assert.Single(connection.PublishedMessages);
            // The device ID is left for the connection client to fill in when it actually sends the publish.
            Assert.StartsWith($"devices/{IConnectionClient.DeviceIdPlaceholder}/messages/events/", publish.Topic);
            Assert.Equal(MqttQualityOfServiceLevel.AtLeastOnce, publish.QualityOfServiceLevel);
            Assert.Equal(Encoding.UTF8.GetBytes("hello"), publish.Payload);

            // Classic hubs carry all message properties URL-encoded in the topic string.
            Assert.Contains($"&{TelemetryClient.MessagePropertyMessageId}=message-1", publish.Topic);
            Assert.Contains($"&{TelemetryClient.MessagePropertyCorrelationId}=correlation-1", publish.Topic);
            Assert.Contains($"&{TelemetryClient.MessagePropertyContentType}={Uri.EscapeDataString("application/json")}", publish.Topic);
            Assert.Contains($"&{TelemetryClient.MessagePropertyContentEncoding}=utf-8", publish.Topic);
            Assert.Contains($"&customKey={Uri.EscapeDataString("custom value")}", publish.Topic);
        }

        [Fact]
        public async Task SendTelemetryAsync_MqttV5_PublishesToMqttv5Topic()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);

            DeviceToCloudTelemetry message = new()
            {
                Payload = Encoding.UTF8.GetBytes("hello"),
                MessageId = "message-1",
            };

            await telemetryClient.SendTelemetryAsync(message, TestContext.Current.CancellationToken);

            MqttPublish publish = Assert.Single(connection.PublishedMessages);
            // The device ID is left for the connection client to fill in when it actually sends the publish.
            Assert.Equal($"ih/{IConnectionClient.DeviceIdPlaceholder}/srv/telemetry", publish.Topic);
            Assert.Equal(Encoding.UTF8.GetBytes("hello"), publish.Payload);
            Assert.Contains(publish.UserProperties, p => p.Name == TelemetryClient.MessagePropertyMessageId && p.ReadValueAsString() == "message-1");
        }

        [Fact]
        public async Task SendTelemetryAsync_Classic_ThrowsWhenMessageTooLarge()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            using TelemetryClient telemetryClient = new(connection);

            DeviceToCloudTelemetry message = new()
            {
                Payload = new byte[255001],
            };

            await Assert.ThrowsAsync<MessageTooLargeException>(
                async () => await telemetryClient.SendTelemetryAsync(message, TestContext.Current.CancellationToken));

            Assert.Empty(connection.PublishedMessages);
        }

        [Fact]
        public async Task SendTelemetryAsync_ThrowsWhenDisconnected()
        {
            MockFeatureConnectionClient connection = new();
            using TelemetryClient telemetryClient = new(connection);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await telemetryClient.SendTelemetryAsync(new DeviceToCloudTelemetry(), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task SendTelemetryAsync_ThrowsAfterDisconnect()
        {
            MockConnectionMqttClient mqttClient = new();
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
                TestContext.Current.CancellationToken);
            using TelemetryClient telemetryClient = new(connection);

            await connection.DisconnectAsync(null, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await telemetryClient.SendTelemetryAsync(new DeviceToCloudTelemetry(), TestContext.Current.CancellationToken));
        }

        [Fact]
        public async Task SendTelemetryAsync_ThrowsAfterDispose()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv3, DeviceId),
            };
            TelemetryClient telemetryClient = new(connection);
            telemetryClient.Dispose();

            await Assert.ThrowsAsync<ObjectDisposedException>(
                async () => await telemetryClient.SendTelemetryAsync(new DeviceToCloudTelemetry(), TestContext.Current.CancellationToken));
        }

        // Collects the cloud-to-device messages delivered to a handler, which runs off the receive path.
        private sealed class CloudToDeviceMessageCollector
        {
            private readonly List<CloudToDeviceTelemetry> _messages = new();
            private readonly SemaphoreSlim _delivered = new(0);

            public Task HandleAsync(CloudToDeviceTelemetry message)
            {
                lock (_messages)
                {
                    _messages.Add(message);
                }

                _delivered.Release();
                return Task.CompletedTask;
            }

            // Wait for the given number of further deliveries, then get every message delivered so far.
            public async Task<List<CloudToDeviceTelemetry>> WaitForMessagesAsync(int count)
            {
                for (int i = 0; i < count; i++)
                {
                    Assert.True(await _delivered.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
                }

                lock (_messages)
                {
                    return new(_messages);
                }
            }
        }
    }
}
