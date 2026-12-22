// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Authentication;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.MQTTv5.CustomTopics;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Retry;
using System.Text;
using Xunit;

namespace Microsoft.Azure.Iot.Device.UnitTests.MQTTv5
{
    public class CustomTopicsClientUnitTests
    {
        private const string DeviceId = "someDeviceId";

        // If a user subscribes using two topic filters like "foo/bar/#" and "foo/#", and this client receives a publish with topic string "foo/bar/foo", then this client should still only execute the CustomTopicPublishReceivedAsync callback once.
        // Additionally, this custom topic client should only attempt to acknowledge the underlying MQTT publish once
        [Fact]
        public async Task UserReceivesPublishThatSatisfiesMultipleSubscribedTopicsShouldOnlyReceiveCallbackOnce()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            List<MqttPublish> receivedPublishes = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += args =>
            {
                receivedPublishes.Add(args.Publish);
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync("foo/bar/#", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("foo/#", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            Assert.Equal(2, connection.SubscribedMessages.Count);
            Assert.Equal("foo/bar/#", Assert.Single(connection.SubscribedMessages[0].TopicFilters).Topic);
            Assert.Equal("foo/#", Assert.Single(connection.SubscribedMessages[1].TopicFilters).Topic);
            Assert.Equal(["foo/bar/#", "foo/#"], customTopicsClient.GetSubscribedTopics);

            MqttPublish publish = new()
            {
                Topic = "foo/bar/foo",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                Payload = Encoding.UTF8.GetBytes("hello"),
            };

            MockMqttPublishReceivedEventArgs deliveredArgs = await connection.SimulateReceiveAsync(publish);
            await WaitForAcknowledgementAsync(deliveredArgs);

            MqttPublish receivedPublish = Assert.Single(receivedPublishes);
            Assert.Same(publish, receivedPublish);
            Assert.Equal(1, deliveredArgs.AcknowledgeCount);
        }

        // Overlapping subscriptions can also come from a "{deviceId}" placeholder filter (resolved only when matching) and
        // single-level wildcards. MQTT 5 additionally lets the service send a separate copy of the publish for each matching
        // subscription, so each copy must reach the user exactly once and be acknowledged at most once.
        [Fact]
        public async Task EachCopyOfPublishMatchingOverlappingPlaceholderAndWildcardTopicsIsDeliveredAndAcknowledgedOnce()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            List<MqttPublish> receivedPublishes = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += args =>
            {
                receivedPublishes.Add(args.Publish);
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync($"commands/{IConnectionClient.DeviceIdPlaceholder}/+", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("commands/+/reboot", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("commands/#", MqttQualityOfServiceLevel.AtMostOnce, TestContext.Current.CancellationToken);

            MqttPublish firstCopy = new()
            {
                Topic = $"commands/{DeviceId}/reboot",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                Payload = Encoding.UTF8.GetBytes("reboot"),
            };
            MqttPublish secondCopy = new()
            {
                Topic = firstCopy.Topic,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
                Payload = firstCopy.Payload,
            };

            MockMqttPublishReceivedEventArgs firstDelivery = await connection.SimulateReceiveAsync(firstCopy);
            MockMqttPublishReceivedEventArgs secondDelivery = await connection.SimulateReceiveAsync(secondCopy);
            await WaitUntilAsync(() => receivedPublishes.Count == 2);
            await WaitForAcknowledgementAsync(firstDelivery);

            Assert.Equal(2, receivedPublishes.Count);
            Assert.Same(firstCopy, receivedPublishes[0]);
            Assert.Same(secondCopy, receivedPublishes[1]);
            Assert.Equal(1, firstDelivery.AcknowledgeCount);

            // IoT hub does not expect a QoS 0 publish to be acknowledged
            Assert.Equal(0, secondDelivery.AcknowledgeCount);
        }

        // If a user subscribes to multiple topics at once, and only some of them are successful, this client should still track those topics as subscribed. This client should also still receive and delegate publishes to those topics to the user
        [Fact]
        public async Task SubscribeAsyncAllowsPartialSuccessCase()
        {
            const string grantedTopic = "granted/topic";
            const string rejectedTopic = "rejected/topic";

            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
                OnSubscribe = subscribe =>
                {
                    List<MqttSubscribeAckItem> items = new();
                    foreach (MqttTopicFilter filter in subscribe.TopicFilters)
                    {
                        items.Add(new MqttSubscribeAckItem()
                        {
                            ReasonCode = filter.Topic == rejectedTopic
                                ? MqttClientSubscribeReasonCode.NotAuthorized
                                : MqttClientSubscribeReasonCode.GrantedQoS1,
                            TopicFilter = new(filter.Topic, filter.QualityOfServiceLevel),
                        });
                    }

                    return Task.FromResult(new MqttSubscribeAck() { Items = items });
                },
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            List<MqttPublish> receivedPublishes = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += args =>
            {
                receivedPublishes.Add(args.Publish);
                return Task.CompletedTask;
            };

            MqttSubscribe subscribe = new()
            {
                TopicFilters = new()
                {
                    new MqttTopicFilter(grantedTopic, MqttQualityOfServiceLevel.AtLeastOnce),
                    new MqttTopicFilter(rejectedTopic, MqttQualityOfServiceLevel.AtLeastOnce),
                },
            };

            MqttSubscribeAck suback = await customTopicsClient.SubscribeAsync(subscribe, TestContext.Current.CancellationToken);

            // The partial failure is surfaced to the user as-is rather than thrown
            Assert.Equal(2, suback.Items.Count);
            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, suback.Items.Single(i => i.TopicFilter.Topic == grantedTopic).ReasonCode);
            Assert.Equal(MqttClientSubscribeReasonCode.NotAuthorized, suback.Items.Single(i => i.TopicFilter.Topic == rejectedTopic).ReasonCode);

            MqttSubscribe sentSubscribe = Assert.Single(connection.SubscribedMessages);
            Assert.Equal([grantedTopic, rejectedTopic], sentSubscribe.TopicFilters.Select(f => f.Topic));

            Assert.Equal(grantedTopic, Assert.Single(customTopicsClient.GetSubscribedTopics));

            MqttPublish grantedPublish = new()
            {
                Topic = grantedTopic,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                Payload = Encoding.UTF8.GetBytes("granted"),
            };
            MockMqttPublishReceivedEventArgs grantedArgs = await connection.SimulateReceiveAsync(grantedPublish);
            await WaitForAcknowledgementAsync(grantedArgs);

            Assert.Same(grantedPublish, Assert.Single(receivedPublishes));
            Assert.Equal(1, grantedArgs.AcknowledgeCount);

            // Publishes on the rejected topic are not this client's to handle, so they are not delegated, and this client
            // does not hold back their acknowledgement
            MockMqttPublishReceivedEventArgs rejectedArgs = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = rejectedTopic,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                Payload = Encoding.UTF8.GetBytes("rejected"),
            });

            Assert.Single(receivedPublishes);
            Assert.Equal(1, rejectedArgs.AcknowledgeCount);
        }

        // Unsubscribing (via either overload) should send the UNSUBSCRIBE, stop tracking the topic, and stop delegating publishes on it to the user
        [Fact]
        public async Task UnsubscribeAsyncStopsTrackingAndDelegatingTopics()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            List<MqttPublish> receivedPublishes = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += args =>
            {
                receivedPublishes.Add(args.Publish);
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("b", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("c", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            MqttClientUnsubscribeReasonCode reasonCode = await customTopicsClient.UnsubscribeAsync("a", TestContext.Current.CancellationToken);
            Assert.Equal(MqttClientUnsubscribeReasonCode.Success, reasonCode);
            Assert.Equal(["b", "c"], customTopicsClient.GetSubscribedTopics);

            MqttUnsubscribe multiUnsubscribe = new();
            multiUnsubscribe.TopicFilters.Add("b");
            multiUnsubscribe.TopicFilters.Add("c");
            MqttUnsubscribeAck unsuback = await customTopicsClient.UnsubscribeAsync(multiUnsubscribe, TestContext.Current.CancellationToken);
            Assert.Equal(2, unsuback.Items.Count);
            Assert.Empty(customTopicsClient.GetSubscribedTopics);

            Assert.Equal(2, connection.UnsubscribedMessages.Count);
            Assert.Equal(["a"], connection.UnsubscribedMessages[0].TopicFilters);
            Assert.Equal(["b", "c"], connection.UnsubscribedMessages[1].TopicFilters);

            MockMqttPublishReceivedEventArgs args = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "a",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });

            // Not delegated, and its acknowledgement is not held back by this client
            Assert.Empty(receivedPublishes);
            Assert.Equal(1, args.AcknowledgeCount);
        }

        // Subscribes and unsubscribes may complete on other threads while inbound publishes are being matched against the
        // tracked topics. None of these should corrupt the tracked topics or throw due to concurrent modification.
        [Fact]
        public async Task ConcurrentSubscriptionChangesAndReceivesAreThreadSafe()
        {
            const int iterations = 2000;

            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            int callbackCount = 0;
            customTopicsClient.CustomTopicPublishReceivedAsync += _ =>
            {
                Interlocked.Increment(ref callbackCount);
                return Task.CompletedTask;
            };

            // Always subscribed, so every publish below should be delivered exactly once
            await customTopicsClient.SubscribeAsync("stable/#", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            Task churn = Task.Run(async () =>
            {
                for (int i = 0; i < iterations; i++)
                {
                    await customTopicsClient.SubscribeAsync($"churn/{i}", MqttQualityOfServiceLevel.AtLeastOnce);
                    await customTopicsClient.UnsubscribeAsync($"churn/{i}");
                }
            }, TestContext.Current.CancellationToken);

            Task receive = Task.Run(async () =>
            {
                for (int i = 0; i < iterations; i++)
                {
                    await connection.SimulateReceiveAsync(new MqttPublish()
                    {
                        Topic = "stable/topic",
                        QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                    });

                    // Matches nothing, so the full tracked topic list is enumerated while it is being churned
                    await connection.SimulateReceiveAsync(new MqttPublish()
                    {
                        Topic = "unmatched/topic",
                        QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                    });
                }
            }, TestContext.Current.CancellationToken);

            await Task.WhenAll(churn, receive);
            await WaitUntilAsync(() => Volatile.Read(ref callbackCount) == iterations);

            Assert.Equal(iterations, callbackCount);
            Assert.Equal(["stable/#"], customTopicsClient.GetSubscribedTopics);
        }

        // An unsubscribe issued while a subscribe for the same topic is in flight must not be sent (or applied to the tracked
        // topics) until the subscribe completes; otherwise the tracked topics can disagree with the service's view.
        [Fact]
        public async Task SubscribeAndUnsubscribeOperationsAreSerialized()
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            Task<MqttClientUnsubscribeReasonCode> unsubscribeTask = customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken);

            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.False(unsubscribeTask.IsCompleted);
            Assert.Empty(connection.UnsubscribedMessages);

            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(Assert.Single(connection.SubscribedMessages)));

            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, await subscribeTask);
            Assert.Equal(MqttClientUnsubscribeReasonCode.Success, await unsubscribeTask);
            Assert.Single(connection.UnsubscribedMessages);
            Assert.Empty(customTopicsClient.GetSubscribedTopics);
        }

        [Fact]
        public async Task OperationsThrowAfterDisconnect()
        {
            using MockConnectionMqttClient mqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connection = new(new() { MqttClient = mqttClient });
            await connection.ConnectToHubAsync(
                MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                TestContext.Current.CancellationToken);
            using CustomTopicsClient customTopicsClient = new(connection);

            await connection.DisconnectAsync(null, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await customTopicsClient.PublishAsync(new MqttPublish() { Topic = "topic" }, TestContext.Current.CancellationToken));
            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken));
            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken));
            Assert.Empty(customTopicsClient.GetSubscribedTopics);
        }

        [Fact]
        public async Task OperationsThrowWhenNeverConnected()
        {
            MockFeatureConnectionClient connection = new();
            using CustomTopicsClient customTopicsClient = new(connection);

            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await customTopicsClient.PublishAsync(new MqttPublish() { Topic = "topic" }, TestContext.Current.CancellationToken));
            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken));
            await Assert.ThrowsAsync<NotSupportedException>(
                async () => await customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken));
            Assert.Empty(connection.PublishedMessages);
            Assert.Empty(connection.SubscribedMessages);
            Assert.Empty(connection.UnsubscribedMessages);
        }

        // A subscription operation queued behind another must not be sent if the connection client is explicitly
        // disconnected while it waits, since it would otherwise wait indefinitely for a reconnect that never comes.
        [Fact]
        public async Task QueuedSubscriptionOperationThrowsIfDisconnectedWhileWaiting()
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            Task<MqttClientSubscribeReasonCode> queuedSubscribeTask = customTopicsClient.SubscribeAsync("other", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            Task<MqttClientUnsubscribeReasonCode> queuedUnsubscribeTask = customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken);

            connection.IsConnectionTargetSet = false;
            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(Assert.Single(connection.SubscribedMessages)));

            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, await subscribeTask);
            await Assert.ThrowsAsync<NotSupportedException>(async () => await queuedSubscribeTask);
            await Assert.ThrowsAsync<NotSupportedException>(async () => await queuedUnsubscribeTask);
            Assert.Single(connection.SubscribedMessages);
            Assert.Empty(connection.UnsubscribedMessages);
        }

        // The service may deliver a publish on a newly granted topic before this client processes the SUBACK. That publish
        // must still be delivered to the user and acknowledged rather than dropped.
        [Fact]
        public async Task PublishReceivedBeforeSubackIsProcessedIsDelivered()
        {
            MockMqttPublishReceivedEventArgs? earlyArgs = null;
            MockFeatureConnectionClient connection = null!;
            connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
                OnSubscribe = async subscribe =>
                {
                    earlyArgs = await connection.SimulateReceiveAsync(new MqttPublish()
                    {
                        Topic = "early/topic",
                        QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
                    });

                    return MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
                },
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            List<MqttPublish> receivedPublishes = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += args =>
            {
                receivedPublishes.Add(args.Publish);
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync("early/#", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            Assert.NotNull(earlyArgs);
            await WaitForAcknowledgementAsync(earlyArgs);

            Assert.Equal("early/topic", Assert.Single(receivedPublishes).Topic);
            Assert.NotNull(earlyArgs);
            Assert.Equal(1, earlyArgs.AcknowledgeCount);
            Assert.Equal(["early/#"], customTopicsClient.GetSubscribedTopics);
        }

        // Topics are tracked optimistically while a subscribe is in flight, so a subscribe that fails must roll them back
        // without disturbing a pre-existing subscription to the same topic.
        [Fact]
        public async Task FailedSubscribeRollsBackOptimisticallyTrackedTopics()
        {
            bool failSubscribe = false;
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = subscribe => failSubscribe
                    ? throw new InvalidOperationException("simulated failure")
                    : Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe)),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            await customTopicsClient.SubscribeAsync("existing", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            failSubscribe = true;
            MqttSubscribe subscribe = new()
            {
                TopicFilters = new()
                {
                    new MqttTopicFilter("existing", MqttQualityOfServiceLevel.AtLeastOnce),
                    new MqttTopicFilter("new", MqttQualityOfServiceLevel.AtLeastOnce),
                },
            };
            await Assert.ThrowsAsync<InvalidOperationException>(() => customTopicsClient.SubscribeAsync(subscribe, TestContext.Current.CancellationToken));

            Assert.Equal(["existing"], customTopicsClient.GetSubscribedTopics);
        }

        // Re-subscribing upon reconnecting may reject a topic whose SUBSCRIBE is still in flight. The topic stays tracked
        // while that SUBSCRIBE is in flight, and if it is then granted, with the QoS it was granted with.
        [Fact]
        public async Task GrantedSubscribeTracksTopicRejectedByResubscriptionWhileInFlight()
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtMostOnce, TestContext.Current.CancellationToken);

            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            Assert.Equal("topic", Assert.Single(presenceTopicFilters).Topic);
            source.OnDevicePresenceSubscribeCompleted(
                presenceTopicFilters,
                [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized, TopicFilter = presenceTopicFilters[0] }],
                isSessionPresent: false);
            Assert.Equal(["topic"], customTopicsClient.GetSubscribedTopics);

            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(Assert.Single(connection.SubscribedMessages)));
            await subscribeTask;

            Assert.Equal(["topic"], customTopicsClient.GetSubscribedTopics);
            IReadOnlyList<MqttTopicFilter> resubscribedTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            MqttTopicFilter resubscribedTopicFilter = Assert.Single(resubscribedTopicFilters);
            Assert.Equal(("topic", MqttQualityOfServiceLevel.AtMostOnce), (resubscribedTopicFilter.Topic, resubscribedTopicFilter.QualityOfServiceLevel));
            source.OnDevicePresenceSubscribeAbandoned(resubscribedTopicFilters);
        }

        // A SUBACK can be processed after the connection it came on was lost. If a fresh session (one that did not resume
        // the session that granted it) has since been established, and re-subscribing to the topic upon it was rejected,
        // that stale grant must not mark the topic as subscribed. A grant from the fresh session's own connection still does.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task GrantFromConnectionOlderThanFreshSessionDoesNotTrackTopicRejectedUponIt(bool subscribeSentOnOlderConnection)
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
                ConnectionGeneration = subscribeSentOnOlderConnection ? 0 : 1,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            MqttSubscribe sentSubscribe = Assert.Single(connection.SubscribedMessages);

            connection.ConnectionGeneration = 1;
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            source.OnDevicePresenceSubscribeCompleted(
                presenceTopicFilters,
                [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized, TopicFilter = presenceTopicFilters[0] }],
                isSessionPresent: false);

            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(sentSubscribe));
            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, await subscribeTask);

            Assert.Equal(subscribeSentOnOlderConnection ? Array.Empty<string>() : ["topic"], customTopicsClient.GetSubscribedTopics);
        }

        // Until the fresh session's re-subscription result is applied, a grant from an older connection is recorded without
        // superseding it: a rejection still stops tracking the topic, but if the re-subscription is abandoned, the topic stays
        // tracked so that it is re-subscribed to on a later connection.
        [Theory]
        [InlineData(false, false)]
        [InlineData(false, true)]
        [InlineData(true, true)]
        [InlineData(true, false)]
        public async Task GrantFromConnectionOlderThanUnsettledFreshSessionDoesNotSupersedeItsResult(bool resubscriptionAbandoned, bool grantProcessedFirst)
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
                ConnectionGeneration = 0,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            MqttSubscribe sentSubscribe = Assert.Single(connection.SubscribedMessages);

            connection.ConnectionGeneration = 1;
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);

            async Task SettleResubscriptionAsync()
            {
                if (resubscriptionAbandoned)
                {
                    source.OnDevicePresenceSubscribeAbandoned(presenceTopicFilters);
                }
                else
                {
                    source.OnDevicePresenceSubscribeCompleted(
                        presenceTopicFilters,
                        [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized, TopicFilter = presenceTopicFilters[0] }],
                        isSessionPresent: false);
                }

                await Task.Yield();
            }

            if (!grantProcessedFirst)
            {
                await SettleResubscriptionAsync();
            }

            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(sentSubscribe));
            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, await subscribeTask);

            if (grantProcessedFirst)
            {
                await SettleResubscriptionAsync();
            }

            Assert.Equal(resubscriptionAbandoned ? ["topic"] : Array.Empty<string>(), customTopicsClient.GetSubscribedTopics);
        }

        // MQTT replaces an existing subscription to the same topic filter, so subscribing to it again must not track it twice,
        // and the QoS it is re-subscribed to with upon reconnecting is the most recently granted one.
        [Fact]
        public async Task RepeatedSubscribesToTheSameTopicAreTrackedOnce()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("b", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtMostOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync(
                new MqttSubscribe()
                {
                    TopicFilters = new()
                    {
                        new MqttTopicFilter("b", MqttQualityOfServiceLevel.AtLeastOnce),
                        new MqttTopicFilter("b", MqttQualityOfServiceLevel.AtLeastOnce),
                    },
                },
                TestContext.Current.CancellationToken);

            Assert.Equal(["a", "b"], customTopicsClient.GetSubscribedTopics);
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            Assert.Equal(
                new (string, MqttQualityOfServiceLevel)[] { ("a", MqttQualityOfServiceLevel.AtMostOnce), ("b", MqttQualityOfServiceLevel.AtLeastOnce) },
                presenceTopicFilters.Select(topicFilter => (topicFilter.Topic, topicFilter.QualityOfServiceLevel)));
            source.OnDevicePresenceSubscribeAbandoned(presenceTopicFilters);

            await customTopicsClient.UnsubscribeAsync("a", TestContext.Current.CancellationToken);
            Assert.Equal(["b"], customTopicsClient.GetSubscribedTopics);
        }

        // A placeholder topic and a literal topic that resolve to the same topic filter are one subscription on IoT hub, whose
        // QoS is the one most recently subscribed with. Re-subscribing to both must not downgrade it to the QoS of whichever
        // was tracked first, including when the latest subscribe is still in flight.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task AliasedTopicsAreResubscribedWithTheMostRecentlySubscribedQos(bool latestSubscribeInFlight)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            const string placeholderTopic = "foo/{deviceId}";
            const string literalTopic = "foo/" + DeviceId;
            await customTopicsClient.SubscribeAsync(placeholderTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync(literalTopic, MqttQualityOfServiceLevel.AtMostOnce, TestContext.Current.CancellationToken);

            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            if (latestSubscribeInFlight)
            {
                connection.OnSubscribe = _ => pendingSuback.Task;
            }

            Task<MqttClientSubscribeReasonCode> latestSubscribeTask = customTopicsClient.SubscribeAsync(placeholderTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            if (!latestSubscribeInFlight)
            {
                await latestSubscribeTask;
            }

            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            Assert.Equal(
                new (string, MqttQualityOfServiceLevel)[] { (placeholderTopic, MqttQualityOfServiceLevel.AtLeastOnce), (literalTopic, MqttQualityOfServiceLevel.AtLeastOnce) },
                presenceTopicFilters.Select(topicFilter => (topicFilter.Topic, topicFilter.QualityOfServiceLevel)));
            source.OnDevicePresenceSubscribeAbandoned(presenceTopicFilters);

            pendingSuback.TrySetResult(MqttObjectHelpers.CreateSuccessfulSuback(connection.SubscribedMessages[^1]));
            await latestSubscribeTask;
        }

        // A re-subscription upon reconnecting that is still in flight could reach IoT hub after a later unsubscribe (or
        // subscribe) and undo it, so subscription operations wait for it to be acknowledged or abandoned before being sent.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task SubscriptionOperationsWaitForInFlightResubscription(bool resubscriptionCompletes)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);

            Task<MqttClientUnsubscribeReasonCode> unsubscribeTask = customTopicsClient.UnsubscribeAsync("a", TestContext.Current.CancellationToken);
            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("b", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await Task.Delay(100, TestContext.Current.CancellationToken);
            Assert.Empty(connection.UnsubscribedMessages);
            Assert.Single(connection.SubscribedMessages);

            if (resubscriptionCompletes)
            {
                source.OnDevicePresenceSubscribeCompleted(
                    presenceTopicFilters,
                    [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.GrantedQoS1, TopicFilter = presenceTopicFilters[0] }],
                    isSessionPresent: false);
            }
            else
            {
                source.OnDevicePresenceSubscribeAbandoned(presenceTopicFilters);
            }

            Assert.Equal(MqttClientUnsubscribeReasonCode.Success, await unsubscribeTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, await subscribeTask.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
            Assert.Single(connection.UnsubscribedMessages);
            Assert.Equal(["b"], customTopicsClient.GetSubscribedTopics);
        }

        // A re-subscription upon reconnecting that IoT hub grants is a subscription in its own right, so the topic must stay
        // tracked even if a subscribe to it that was in flight then fails, whichever of the two completes first.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task GrantedResubscriptionKeepsTopicTrackedWhenInFlightSubscribeFails(bool resubscriptionCompletesFirst)
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            Assert.Equal("topic", Assert.Single(presenceTopicFilters).Topic);

            void CompleteResubscription() => source.OnDevicePresenceSubscribeCompleted(
                presenceTopicFilters,
                [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.GrantedQoS1, TopicFilter = presenceTopicFilters[0] }],
                isSessionPresent: false);

            if (resubscriptionCompletesFirst)
            {
                CompleteResubscription();
            }

            pendingSuback.SetException(new InvalidOperationException("simulated failure"));
            await Assert.ThrowsAsync<InvalidOperationException>(() => subscribeTask);

            if (!resubscriptionCompletesFirst)
            {
                Assert.Empty(customTopicsClient.GetSubscribedTopics);
                CompleteResubscription();
            }

            Assert.Equal(["topic"], customTopicsClient.GetSubscribedTopics);
        }

        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task PendingRestorationMatchesPublishesAfterSubscribeFails(bool abandonRestoration)
        {
            const string topic = "topic/" + IConnectionClient.DeviceIdPlaceholder + "/#";
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
                OnSubscribe = _ => pendingSuback.Task,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;
            List<MqttPublish> received = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += args =>
            {
                received.Add(args.Publish);
                return Task.CompletedTask;
            };

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            IReadOnlyList<MqttTopicFilter> filters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            pendingSuback.SetException(new InvalidOperationException("simulated failure"));
            await Assert.ThrowsAsync<InvalidOperationException>(() => subscribeTask);
            Assert.Empty(customTopicsClient.GetSubscribedTopics);

            MockMqttPublishReceivedEventArgs publish = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = $"topic/{DeviceId}/value",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });
            await WaitForAcknowledgementAsync(publish);
            Assert.Single(received);

            if (abandonRestoration)
            {
                source.OnDevicePresenceSubscribeAbandoned(filters);
            }
            else
            {
                source.OnDevicePresenceSubscribeCompleted(filters,
                    [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized, TopicFilter = filters[0] }],
                    isSessionPresent: false);
            }

            await connection.SimulateReceiveAsync(new MqttPublish() { Topic = $"topic/{DeviceId}/value" });
            Assert.Single(received);
        }

        // A subscribe that IoT hub granted after a re-subscription upon reconnecting was sent is newer, so that
        // re-subscription being rejected later must not stop the topic being tracked.
        [Fact]
        public async Task LateRejectedResubscriptionDoesNotUndoNewerGrant()
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);

            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(Assert.Single(connection.SubscribedMessages)));
            await subscribeTask;

            source.OnDevicePresenceSubscribeCompleted(
                presenceTopicFilters,
                [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized, TopicFilter = presenceTopicFilters[0] }],
                isSessionPresent: false);

            Assert.Equal(["topic"], customTopicsClient.GetSubscribedTopics);
        }

        // A topic with the device ID placeholder and the same topic with this device's ID are a single subscription on IoT
        // hub, so unsubscribing from either must stop tracking both.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task CollidingPlaceholderAndLiteralTopicsAreUnsubscribedTogether(bool unsubscribePlaceholder)
        {
            const string placeholderTopic = "foo/" + IConnectionClient.DeviceIdPlaceholder;
            const string literalTopic = "foo/" + DeviceId;
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            await customTopicsClient.SubscribeAsync(placeholderTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync(literalTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("other", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            await customTopicsClient.UnsubscribeAsync(unsubscribePlaceholder ? placeholderTopic : literalTopic, TestContext.Current.CancellationToken);

            Assert.Equal(["other"], customTopicsClient.GetSubscribedTopics);
        }

        // An operation queued for a connection that the application then disconnected must not run on the connection the
        // application opens next, which may be meant to have different subscriptions.
        [Fact]
        public async Task QueuedSubscriptionOperationThrowsIfDisconnectedAndReconnectedWhileWaiting()
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            Task<MqttClientSubscribeReasonCode> queuedSubscribeTask = customTopicsClient.SubscribeAsync("other", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            Task<MqttClientUnsubscribeReasonCode> queuedUnsubscribeTask = customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken);

            connection.SimulateDeliberateDisconnect();
            connection.SimulateReconnected();
            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(Assert.Single(connection.SubscribedMessages)));

            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, await subscribeTask);
            await Assert.ThrowsAsync<OperationCanceledException>(async () => await queuedSubscribeTask);
            await Assert.ThrowsAsync<OperationCanceledException>(async () => await queuedUnsubscribeTask);
            Assert.Single(connection.SubscribedMessages);
            Assert.Empty(connection.UnsubscribedMessages);

            // Operations started on the new connection run on it
            Assert.Equal(MqttClientUnsubscribeReasonCode.Success, await customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken));
        }

        // Topics may hold the device ID placeholder, which the connection client replaces when it sends the operation (so the
        // acks report the replaced topics). This client must keep tracking the topics as the user gave them, roll back the
        // right ones, and match received publishes using whatever this device's ID currently is.
        [Fact]
        public async Task DeviceIdPlaceholderTopicsAreTrackedAsGivenAndMatchedWithCurrentDeviceId()
        {
            const string grantedTopic = "granted/" + IConnectionClient.DeviceIdPlaceholder;
            const string rejectedTopic = "rejected/" + IConnectionClient.DeviceIdPlaceholder;

            MockFeatureConnectionClient connection = null!;
            connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
                OnSubscribe = subscribe => Task.FromResult(new MqttSubscribeAck()
                {
                    Items = subscribe.TopicFilters.Select(filter => new MqttSubscribeAckItem()
                    {
                        ReasonCode = filter.Topic == rejectedTopic
                            ? MqttClientSubscribeReasonCode.NotAuthorized
                            : MqttClientSubscribeReasonCode.GrantedQoS1,
                        TopicFilter = new(ResolveDeviceId(filter.Topic, connection), filter.QualityOfServiceLevel),
                    }).ToList(),
                }),
                OnUnsubscribe = unsubscribe => Task.FromResult(new MqttUnsubscribeAck()
                {
                    Items = unsubscribe.TopicFilters.Select(filter => new MqttUnsubscribeAckItem()
                    {
                        ReasonCode = MqttClientUnsubscribeReasonCode.Success,
                        TopicFilter = ResolveDeviceId(filter, connection),
                    }).ToList(),
                }),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            List<MqttPublish> receivedPublishes = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += args =>
            {
                receivedPublishes.Add(args.Publish);
                return Task.CompletedTask;
            };

            MqttSubscribe subscribe = new()
            {
                TopicFilters = new()
                {
                    new MqttTopicFilter(grantedTopic, MqttQualityOfServiceLevel.AtLeastOnce),
                    new MqttTopicFilter(rejectedTopic, MqttQualityOfServiceLevel.AtLeastOnce),
                },
            };
            await customTopicsClient.SubscribeAsync(subscribe, TestContext.Current.CancellationToken);

            // The placeholder is left for the connection client to fill in, and only the rejected topic is rolled back
            Assert.Equal([grantedTopic, rejectedTopic], Assert.Single(connection.SubscribedMessages).TopicFilters.Select(f => f.Topic));
            Assert.Equal([grantedTopic], customTopicsClient.GetSubscribedTopics);

            MockMqttPublishReceivedEventArgs otherDeviceArgs = await connection.SimulateReceiveAsync(new MqttPublish() { Topic = "granted/otherDeviceId" });
            Assert.Empty(receivedPublishes);
            Assert.Equal(1, otherDeviceArgs.AcknowledgeCount);

            MockMqttPublishReceivedEventArgs thisDeviceArgs = await connection.SimulateReceiveAsync(new MqttPublish() { Topic = $"granted/{DeviceId}" });
            await WaitForAcknowledgementAsync(thisDeviceArgs);
            Assert.Single(receivedPublishes);
            Assert.Equal(1, thisDeviceArgs.AcknowledgeCount);

            // Re-provisioning assigned this device a different ID
            connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, "newDeviceId");

            await connection.SimulateReceiveAsync(new MqttPublish() { Topic = $"granted/{DeviceId}" });
            Assert.Single(receivedPublishes);

            await WaitForAcknowledgementAsync(await connection.SimulateReceiveAsync(new MqttPublish() { Topic = "granted/newDeviceId" }));
            Assert.Equal(2, receivedPublishes.Count);

            await customTopicsClient.UnsubscribeAsync(grantedTopic, TestContext.Current.CancellationToken);
            Assert.Equal(grantedTopic, Assert.Single(Assert.Single(connection.UnsubscribedMessages).TopicFilters));
            Assert.Empty(customTopicsClient.GetSubscribedTopics);
        }

        private static string ResolveDeviceId(string topic, MockFeatureConnectionClient connection)
        {
            return topic.Replace(IConnectionClient.DeviceIdPlaceholder, connection.CurrentConnectionContext!.DeviceId, StringComparison.Ordinal);
        }

        // When multiple handlers are attached to CustomTopicPublishReceivedAsync, all of them must run and complete before
        // the publish is acknowledged. They run off the receive path, so that a handler waiting on an operation that waits
        // for a lost connection to be re-established cannot stop the underlying MQTT client from reporting that loss.
        [Fact]
        public async Task AllPublishReceivedHandlersCompleteOffTheReceivePathBeforeAcknowledgement()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            TaskCompletionSource firstHandlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource firstHandlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            bool secondHandlerRan = false;

            customTopicsClient.CustomTopicPublishReceivedAsync += async args =>
            {
                firstHandlerStarted.SetResult();
                await firstHandlerCanFinish.Task;
            };
            customTopicsClient.CustomTopicPublishReceivedAsync += _ =>
            {
                secondHandlerRan = true;
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce },
            };

            try
            {
                // The receive path returns while the handler is still running
                await connection.SimulateReceiveAsync(args).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await firstHandlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);

                Assert.False(secondHandlerRan);
                Assert.Equal(0, args.AcknowledgeCount);
            }
            finally
            {
                firstHandlerCanFinish.TrySetResult();
            }

            await WaitForAcknowledgementAsync(args);

            Assert.True(secondHandlerRan);
            Assert.Equal(1, args.AcknowledgeCount);
        }

        // Publishes reach the handlers one at a time, in the order they were received, and none is acknowledged before its
        // handlers finish.
        [Fact]
        public async Task PublishesAreDeliveredInOrderAndAcknowledgedOnlyOnceTheirHandlersFinish()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            TaskCompletionSource firstHandlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource firstHandlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            List<string> receivedTopics = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += async args =>
            {
                lock (receivedTopics)
                {
                    receivedTopics.Add(args.Publish.Topic);
                }

                if (args.Publish.Topic == "topic/1")
                {
                    firstHandlerStarted.SetResult();
                    await firstHandlerCanFinish.Task;
                }
            };

            await customTopicsClient.SubscribeAsync("topic/#", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            MockMqttPublishReceivedEventArgs first = await connection.SimulateReceiveAsync(new MqttPublish() { Topic = "topic/1" });
            MockMqttPublishReceivedEventArgs second = await connection.SimulateReceiveAsync(new MqttPublish() { Topic = "topic/2" });
            try
            {
                await firstHandlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                await Task.Delay(100, TestContext.Current.CancellationToken);

                lock (receivedTopics)
                {
                    Assert.Equal(["topic/1"], receivedTopics);
                }

                Assert.Equal(0, first.AcknowledgeCount);
                Assert.Equal(0, second.AcknowledgeCount);
            }
            finally
            {
                firstHandlerCanFinish.TrySetResult();
            }

            await WaitForAcknowledgementAsync(first);
            await WaitForAcknowledgementAsync(second);

            Assert.Equal(["topic/1", "topic/2"], receivedTopics);
            Assert.Equal(1, first.AcknowledgeCount);
            Assert.Equal(1, second.AcknowledgeCount);
        }

        // A device cannot reject a publish over MQTT, so a failing handler does not stop later handlers from running, and the
        // publish is still acknowledged once they all finish.
        [Theory]
        [InlineData(false)]
        [InlineData(true)]
        public async Task FailingPublishHandlersStillAwaitLaterHandlersBeforeAcknowledging(bool multipleFailures)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            TaskCompletionSource lastHandlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource lastHandlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            customTopicsClient.CustomTopicPublishReceivedAsync += _ => throw new InvalidOperationException("first handler failed");
            customTopicsClient.CustomTopicPublishReceivedAsync += _ =>
                multipleFailures ? Task.FromException(new TimeoutException("second handler failed")) : Task.CompletedTask;
            customTopicsClient.CustomTopicPublishReceivedAsync += async _ =>
            {
                lastHandlerStarted.SetResult();
                await lastHandlerCanFinish.Task;
            };
            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            MockMqttPublishReceivedEventArgs args = new()
            {
                Publish = new() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce },
            };

            // The handler failures are not surfaced on the receive path
            await connection.SimulateReceiveAsync(args).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            try
            {
                await lastHandlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
                Assert.Equal(0, args.AcknowledgeCount);
            }
            finally
            {
                lastHandlerCanFinish.TrySetResult();
            }

            await WaitForAcknowledgementAsync(args);
            Assert.Equal(1, args.AcknowledgeCount);
        }

        // If this client is disposed while the user's handler is still running, the publish must not be acknowledged on the
        // (now disposed) connection afterwards, and no further publishes should be delivered. Dispose must also be idempotent.
        [Fact]
        public async Task DisposeDuringPublishHandlingSkipsAcknowledgementAndStopsDelivery()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            CustomTopicsClient customTopicsClient = new(connection);

            TaskCompletionSource handlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource handlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int callbackCount = 0;
            bool secondHandlerRan = false;
            customTopicsClient.CustomTopicPublishReceivedAsync += async _ =>
            {
                Interlocked.Increment(ref callbackCount);
                handlerStarted.TrySetResult();
                await handlerCanFinish.Task;
            };
            customTopicsClient.CustomTopicPublishReceivedAsync += _ =>
            {
                secondHandlerRan = true;
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            MockMqttPublishReceivedEventArgs inFlightArgs = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });

            // Waits behind the in-flight publish, and is not delivered once this client is disposed
            MockMqttPublishReceivedEventArgs pendingArgs = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });

            try
            {
                await handlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                customTopicsClient.Dispose();
                customTopicsClient.Dispose();
            }
            finally
            {
                handlerCanFinish.TrySetResult();
            }

            await Task.Delay(100, TestContext.Current.CancellationToken);

            Assert.Equal(0, inFlightArgs.AcknowledgeCount);
            Assert.Equal(0, pendingArgs.AcknowledgeCount);
            Assert.False(secondHandlerRan);
            Assert.True(connection.IsDisposed);
            Assert.Empty(customTopicsClient.GetSubscribedTopics);

            await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });
            await Task.Delay(100, TestContext.Current.CancellationToken);

            Assert.Equal(1, callbackCount);
        }

        // Disposing only this client leaves the connection open, so publishes it had not finished delivering must still be
        // acknowledged rather than left occupying IoT hub's window of unacknowledged publishes, but no handler may start.
        [Fact]
        public async Task DisposeWithoutDisposingConnectionAcknowledgesUndeliveredPublishes()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            CustomTopicsClient customTopicsClient = new(connection);

            TaskCompletionSource handlerStarted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource handlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int callbackCount = 0;
            bool secondHandlerRan = false;
            customTopicsClient.CustomTopicPublishReceivedAsync += async _ =>
            {
                Interlocked.Increment(ref callbackCount);
                handlerStarted.TrySetResult();
                await handlerCanFinish.Task;
            };
            customTopicsClient.CustomTopicPublishReceivedAsync += _ =>
            {
                secondHandlerRan = true;
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            MockMqttPublishReceivedEventArgs inFlightArgs = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });
            MockMqttPublishReceivedEventArgs pendingArgs = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });

            try
            {
                await handlerStarted.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                customTopicsClient.Dispose(disposing: false);

                // The handler already running is not cut short
                await Task.Delay(100, TestContext.Current.CancellationToken);
                Assert.False(inFlightArgs.IsAcknowledged);
            }
            finally
            {
                handlerCanFinish.TrySetResult();
            }

            await WaitForAcknowledgementAsync(inFlightArgs);
            await WaitForAcknowledgementAsync(pendingArgs);

            Assert.Equal(1, inFlightArgs.AcknowledgeCount);
            Assert.Equal(1, pendingArgs.AcknowledgeCount);
            Assert.Equal(1, callbackCount);
            Assert.False(secondHandlerRan);
            Assert.False(connection.IsDisposed);
        }

        // The delivery queue is bounded: QoS 0 publishes received while it is full are dropped, while QoS 1 publishes, which
        // IoT hub stops sending once enough are unacknowledged, are always queued.
        [Fact]
        public async Task QosZeroPublishesAreDroppedWhileTheDeliveryQueueIsFull()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            TaskCompletionSource handlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            int qos0Deliveries = 0;
            int qos1Deliveries = 0;
            customTopicsClient.CustomTopicPublishReceivedAsync += async args =>
            {
                await handlerCanFinish.Task;
                if (args.Publish.QualityOfServiceLevel == MqttQualityOfServiceLevel.AtMostOnce)
                {
                    Interlocked.Increment(ref qos0Deliveries);
                }
                else
                {
                    Interlocked.Increment(ref qos1Deliveries);
                }
            };

            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            for (int i = 0; i < CustomTopicsClient.MaxQueuedPublishDeliveries + 5; i++)
            {
                await connection.SimulateReceiveAsync(new MqttPublish()
                {
                    Topic = "topic",
                    QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
                });
            }

            MockMqttPublishReceivedEventArgs qos1Args = await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            });

            handlerCanFinish.SetResult();
            await WaitForAcknowledgementAsync(qos1Args);

            Assert.Equal(CustomTopicsClient.MaxQueuedPublishDeliveries, qos0Deliveries);
            Assert.Equal(1, qos1Deliveries);

            // Once the queue drains, QoS 0 publishes are delivered again
            await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            });
            await WaitUntilAsync(() => Volatile.Read(ref qos0Deliveries) == CustomTopicsClient.MaxQueuedPublishDeliveries + 1);
        }

        private static Task WaitForAcknowledgementAsync(MockMqttPublishReceivedEventArgs args)
        {
            return WaitUntilAsync(() => args.IsAcknowledged);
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

        // Every topic filter is validated before any is tracked, so that an invalid one cannot leave an earlier one tracked
        // (and re-subscribed to upon reconnecting) without its SUBSCRIBE ever being sent.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task SubscribeWithANullTopicFilterIsRejectedWithoutTrackingAnyTopic(bool nullTopic)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            MqttSubscribe subscribe = new()
            {
                TopicFilters = new()
                {
                    new MqttTopicFilter("valid", MqttQualityOfServiceLevel.AtLeastOnce),
                    nullTopic ? new MqttTopicFilter(null!, MqttQualityOfServiceLevel.AtLeastOnce) : null!,
                },
            };
            await Assert.ThrowsAsync<ArgumentException>(() => customTopicsClient.SubscribeAsync(subscribe, TestContext.Current.CancellationToken));

            await customTopicsClient.SubscribeAsync("other", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            Assert.Equal(["other"], customTopicsClient.GetSubscribedTopics);
            Assert.Equal("other", Assert.Single(Assert.Single(connection.SubscribedMessages).TopicFilters).Topic);
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
            Assert.Equal("other", Assert.Single(presenceTopicFilters).Topic);
            source.OnDevicePresenceSubscribeAbandoned(presenceTopicFilters);
        }

        // A resumed session keeps the subscriptions it granted, so re-subscribing to a topic upon resuming it may be rejected
        // without the topic being lost. But if the session that granted the topic was replaced by a fresh one whose
        // re-subscription was abandoned, the session resumed later never held the topic, so a rejection stops tracking it.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task TopicRejectedUponResumingASessionThatNeverGrantedItIsNoLongerTracked(bool freshSessionAbandonedFirst)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                ConnectionGeneration = 0,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            if (freshSessionAbandonedFirst)
            {
                connection.ConnectionGeneration = 1;
                source.OnDevicePresenceSubscribeAbandoned(source.GetDevicePresenceTopicFilters(isSessionPresent: false));
            }

            connection.ConnectionGeneration = 2;
            IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: true);
            source.OnDevicePresenceSubscribeCompleted(
                presenceTopicFilters,
                [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized, TopicFilter = presenceTopicFilters[0] }],
                isSessionPresent: true);

            Assert.Equal(freshSessionAbandonedFirst ? Array.Empty<string>() : ["topic"], customTopicsClient.GetSubscribedTopics);
        }

        [Theory]
        [InlineData(MqttClientSubscribeReasonCode.NotAuthorized)]
        [InlineData(MqttClientSubscribeReasonCode.GrantedQoS1)]
        public async Task ResumedSessionOnDifferentIdentityDoesNotKeepOldConfirmation(MqttClientSubscribeReasonCode result)
        {
            const string topic = "topic/" + IConnectionClient.DeviceIdPlaceholder;
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                ConnectionGeneration = 0,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;
            await customTopicsClient.SubscribeAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            IReadOnlyList<MqttTopicFilter> oldFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: true);

            connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, "newDeviceId");
            connection.SimulateHubIdentityChanged();
            connection.ConnectionGeneration = 1;
            IReadOnlyList<MqttTopicFilter> newFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: true);
            Assert.Equal(topic, Assert.Single(newFilters).Topic);
            source.OnDevicePresenceSubscribeCompleted(newFilters,
                [new MqttSubscribeAckItem() { ReasonCode = result, TopicFilter = newFilters[0] }],
                isSessionPresent: true);
            source.OnDevicePresenceSubscribeCompleted(oldFilters,
                [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.GrantedQoS1, TopicFilter = oldFilters[0] }],
                isSessionPresent: true);

            Assert.Equal(result == MqttClientSubscribeReasonCode.GrantedQoS1 ? [topic] : Array.Empty<string>(), customTopicsClient.GetSubscribedTopics);
        }

        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task OldIdentityAcknowledgementDoesNotChangeNewIdentitySubscriptions(bool subscribe)
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<MqttUnsubscribeAck> pendingUnsuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                ConnectionGeneration = 0,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;
            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            connection.OnSubscribe = _ => pendingSuback.Task;
            connection.OnUnsubscribe = _ => pendingUnsuback.Task;
            Task operation = subscribe
                ? customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken)
                : customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken);

            connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, "newDeviceId");
            connection.SimulateHubIdentityChanged();
            connection.ConnectionGeneration = 1;
            IReadOnlyList<MqttTopicFilter> filters = source.GetDevicePresenceTopicFilters(isSessionPresent: true);
            source.OnDevicePresenceSubscribeCompleted(filters,
                [new MqttSubscribeAckItem()
                {
                    ReasonCode = subscribe ? MqttClientSubscribeReasonCode.NotAuthorized : MqttClientSubscribeReasonCode.GrantedQoS1,
                    TopicFilter = filters[0],
                }],
                isSessionPresent: true);

            if (subscribe)
            {
                pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(connection.SubscribedMessages.Last()));
            }
            else
            {
                pendingUnsuback.SetResult(MqttObjectHelpers.CreateSuccessfulUnsuback(Assert.Single(connection.UnsubscribedMessages)));
            }

            await operation;
            Assert.Equal(subscribe ? Array.Empty<string>() : ["topic"], customTopicsClient.GetSubscribedTopics);
        }

        // A restoration split across several SUBSCRIBEs may have some of them acknowledged before a later one fails. The
        // acknowledged ones are reported, once every SUBSCRIBE has settled, with no result for the topics of the others.
        [Fact]
        public async Task AcknowledgedPartOfASplitResubscriptionIsReportedWhenALaterPartFails()
        {
            const uint maximumPacketSize = 60;
            MqttTopicFilter[] topicFilters = Enumerable.Range(0, 6)
                .Select(i => new MqttTopicFilter($"custom/topic/{i:D2}", MqttQualityOfServiceLevel.AtLeastOnce))
                .ToArray();

            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            RecordingPresenceSubscriptionSource source = new(topicFilters);
            connectionClient.AddDevicePresenceSubscriptionSource(source);

            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = MqttConnectReasonCode.Success,
                MaximumPacketSize = maximumPacketSize,
            });

            // The SUBSCRIBE carrying the last topic fails the first time, so the connection client reconnects again
            int failedSubscribes = 0;
            mockMqttClient.OnSubscribe = subscribe =>
            {
                if (subscribe.TopicFilters.Any(topicFilter => topicFilter.Topic == topicFilters[^1].Topic)
                    && Interlocked.Increment(ref failedSubscribes) == 1)
                {
                    throw new IOException("mock subscribe failure");
                }

                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
            };

            TaskCompletionSource presenceCompleted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.DevicePresenceFlowCompletedAsync += _ =>
            {
                presenceCompleted.TrySetResult();
                return Task.CompletedTask;
            };

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ImplementationSpecificError, new Exception("mock exception"))
                .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
            await presenceCompleted.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
            await WaitUntilAsync(() => source.Reports.Count >= 2);

            IReadOnlyList<MqttSubscribeAckItem?>?[] reports = source.Reports.ToArray();
            IReadOnlyList<MqttSubscribeAckItem?> partial = Assert.IsAssignableFrom<IReadOnlyList<MqttSubscribeAckItem?>>(reports[0]);
            Assert.Equal(topicFilters.Length, partial.Count);
            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, partial[0]?.ReasonCode);
            Assert.Null(partial[^1]);

            IReadOnlyList<MqttSubscribeAckItem?> complete = Assert.IsAssignableFrom<IReadOnlyList<MqttSubscribeAckItem?>>(reports[1]);
            Assert.All(complete, result => Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, result?.ReasonCode));
        }

        // Records how each re-subscription of its topic filters ended: with the results, or with null if abandoned
        private sealed class RecordingPresenceSubscriptionSource : IDevicePresenceSubscriptionSource
        {
            private readonly IReadOnlyList<MqttTopicFilter> _topicFilters;

            public RecordingPresenceSubscriptionSource(IReadOnlyList<MqttTopicFilter> topicFilters)
            {
                _topicFilters = topicFilters;
            }

            public System.Collections.Concurrent.ConcurrentQueue<IReadOnlyList<MqttSubscribeAckItem?>?> Reports { get; } = new();

            public IReadOnlyList<MqttTopicFilter> GetDevicePresenceTopicFilters(bool isSessionPresent) => _topicFilters;

            public void OnDevicePresenceSubscribeCompleted(IReadOnlyList<MqttTopicFilter> topicFilters, IReadOnlyList<MqttSubscribeAckItem?> results, bool isSessionPresent)
                => Reports.Enqueue(results.ToList());

            public void OnDevicePresenceSubscribeAbandoned(IReadOnlyList<MqttTopicFilter> topicFilters)
                => Reports.Enqueue(null);
        }

        // An UNSUBACK can be processed after a fresh session has replaced the session it came from. If this device was
        // re-provisioned with a different ID meanwhile, a literal topic with its old ID was re-subscribed to upon that fresh
        // session, and the UNSUBACK of the placeholder topic (sent with the old ID) must not stop tracking it.
        [Theory]
        [InlineData(true)]
        [InlineData(false)]
        public async Task UnsubackFromAReplacedSessionDoesNotStopTrackingTopicsRestoredUponTheFreshSession(bool sessionReplaced)
        {
            const string placeholderTopic = "foo/" + IConnectionClient.DeviceIdPlaceholder;
            const string literalTopic = "foo/" + DeviceId;
            TaskCompletionSource<MqttUnsubscribeAck> pendingUnsuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnUnsubscribe = _ => pendingUnsuback.Task,
                ConnectionGeneration = 0,
            };
            using CustomTopicsClient customTopicsClient = new(connection);
            IDevicePresenceSubscriptionSource source = customTopicsClient;

            await customTopicsClient.SubscribeAsync(placeholderTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync(literalTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            Task<MqttClientUnsubscribeReasonCode> unsubscribeTask = customTopicsClient.UnsubscribeAsync(placeholderTopic, TestContext.Current.CancellationToken);

            if (sessionReplaced)
            {
                // Re-provisioned with a different ID, then connected with a fresh session
                connection.CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, "someOtherDeviceId");
                connection.ConnectionGeneration = 1;
                IReadOnlyList<MqttTopicFilter> presenceTopicFilters = source.GetDevicePresenceTopicFilters(isSessionPresent: false);
                Assert.Equal(literalTopic, Assert.Single(presenceTopicFilters).Topic);
                source.OnDevicePresenceSubscribeCompleted(
                    presenceTopicFilters,
                    [new MqttSubscribeAckItem() { ReasonCode = MqttClientSubscribeReasonCode.GrantedQoS1, TopicFilter = presenceTopicFilters[0] }],
                    isSessionPresent: false);
            }

            pendingUnsuback.SetResult(new MqttUnsubscribeAck()
            {
                Items = [new MqttUnsubscribeAckItem() { ReasonCode = MqttClientUnsubscribeReasonCode.Success, TopicFilter = literalTopic }],
            });
            Assert.Equal(MqttClientUnsubscribeReasonCode.Success, await unsubscribeTask);

            Assert.Equal(sessionReplaced ? [literalTopic] : Array.Empty<string>(), customTopicsClient.GetSubscribedTopics);
        }

        // QoS 1 publishes received on a connection that has since been lost can no longer be acknowledged, and IoT hub
        // delivers them again if it resumes the session, so while a handler is slow they must not accumulate in the queue
        // across reconnections. Once the queue is full, they make room for those received on the current connection.
        [Fact]
        public async Task QosOnePublishesFromALostConnectionAreEvictedWhileTheDeliveryQueueIsFull()
        {
            const int receivedOnCurrentConnection = 5;
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                AcknowledgesReceivedPublishes = true,
                ConnectionGeneration = 0,
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            TaskCompletionSource handlerCanFinish = new(TaskCreationOptions.RunContinuationsAsynchronously);
            System.Collections.Concurrent.ConcurrentBag<MqttPublish> delivered = new();
            customTopicsClient.CustomTopicPublishReceivedAsync += async args =>
            {
                await handlerCanFinish.Task;
                delivered.Add(args.Publish);
            };

            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            for (int i = 0; i < CustomTopicsClient.MaxQueuedPublishDeliveries; i++)
            {
                await connection.SimulateReceiveAsync(new MqttPublish() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce });
            }

            connection.ConnectionGeneration = 1;
            List<MqttPublish> currentPublishes = new();
            for (int i = 0; i < receivedOnCurrentConnection; i++)
            {
                MqttPublish publish = new() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce };
                currentPublishes.Add(publish);
                await connection.SimulateReceiveAsync(publish);
            }

            handlerCanFinish.SetResult();
            await WaitUntilAsync(() => currentPublishes.All(publish => delivered.Contains(publish)));
            await Task.Delay(100, TestContext.Current.CancellationToken);

            Assert.Equal(CustomTopicsClient.MaxQueuedPublishDeliveries, delivered.Count);
        }

        [Fact]
        public async Task DisposeWaitsForCallbackAdmissionToFinish()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            CustomTopicsClient customTopicsClient = new(connection);
            using ManualResetEventSlim callbackCanReturn = new();
            using ManualResetEventSlim callbackStarted = new();

            customTopicsClient.CustomTopicPublishReceivedAsync += _ =>
            {
                callbackStarted.Set();
                callbackCanReturn.Wait(TestContext.Current.CancellationToken);
                return Task.CompletedTask;
            };

            await customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            Task receiveTask = Task.Run(async () => await connection.SimulateReceiveAsync(new MqttPublish()
            {
                Topic = "topic",
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce,
            }), TestContext.Current.CancellationToken);

            Assert.True(callbackStarted.Wait(TimeSpan.FromSeconds(5), TestContext.Current.CancellationToken));

            using ManualResetEventSlim disposeStarted = new();
            Task disposeTask = Task.Run(() =>
            {
                disposeStarted.Set();
                customTopicsClient.Dispose();
            }, TestContext.Current.CancellationToken);
            try
            {
                Assert.True(disposeStarted.Wait(TimeSpan.FromSeconds(5), TestContext.Current.CancellationToken));
                await Task.Delay(100, TestContext.Current.CancellationToken);
                Assert.False(disposeTask.IsCompleted);
            }
            finally
            {
                callbackCanReturn.Set();
            }

            await Task.WhenAll(receiveTask, disposeTask);
        }

        // A publish handler may call into another custom topics client (on another connection) whose own handler, running
        // at the same time, calls back into this one. Neither may wait for the other's handler to return.
        [Fact]
        public async Task HandlersCallingIntoEachOthersClientsDoNotDeadlock()
        {
            MockFeatureConnectionClient connection1 = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            MockFeatureConnectionClient connection2 = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            // Disposed only once the handlers have returned, since disposing waits for any handler being admitted
            CustomTopicsClient client1 = new(connection1);
            CustomTopicsClient client2 = new(connection2);
            await client1.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await client2.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            using CountdownEvent handlersStarted = new(2);
            TaskCompletionSource<Task> crossSubscribe1 = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<Task> crossSubscribe2 = new(TaskCreationOptions.RunContinuationsAsynchronously);
            Func<CustomTopicsClient, TaskCompletionSource<Task>, Func<MqttPublishReceivedEventArgs, Task>> createHandler = (other, crossSubscribe) => _ =>
            {
                // Both handlers are inside their client's callback admission before either calls into the other client
                handlersStarted.Signal();
                handlersStarted.Wait(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                Task subscribe = other.SubscribeAsync("other", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
                crossSubscribe.SetResult(subscribe);
                return subscribe;
            };
            client1.CustomTopicPublishReceivedAsync += createHandler(client2, crossSubscribe1);
            client2.CustomTopicPublishReceivedAsync += createHandler(client1, crossSubscribe2);

            await Task.WhenAll(
                connection1.SimulateReceiveAsync(new MqttPublish() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce }),
                connection2.SimulateReceiveAsync(new MqttPublish() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce }));

            Task bothCrossSubscribes = Task.WhenAll(await crossSubscribe1.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken),
                await crossSubscribe2.Task.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken));
            await bothCrossSubscribes.WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.Equal(["topic", "other"], client1.GetSubscribedTopics);
            Assert.Equal(["topic", "other"], client2.GetSubscribedTopics);

            client1.Dispose();
            client2.Dispose();
        }

        // A publish handler may dispose another custom topics client (on another connection) whose own handler, running at
        // the same time, disposes this one. Neither disposal may wait for the other's handler to return.
        [Fact]
        public async Task HandlersDisposingEachOthersClientsDoNotDeadlock()
        {
            MockFeatureConnectionClient connection1 = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            MockFeatureConnectionClient connection2 = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            CustomTopicsClient client1 = new(connection1);
            CustomTopicsClient client2 = new(connection2);
            await client1.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await client2.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            using CountdownEvent handlersStarted = new(2);
            TaskCompletionSource crossDispose1 = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource crossDispose2 = new(TaskCreationOptions.RunContinuationsAsynchronously);
            Func<CustomTopicsClient, TaskCompletionSource, Func<MqttPublishReceivedEventArgs, Task>> createHandler = (other, crossDispose) => _ =>
            {
                // Both handlers are running before either disposes the other client
                handlersStarted.Signal();
                handlersStarted.Wait(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
                other.Dispose(disposing: false);
                crossDispose.SetResult();
                return Task.CompletedTask;
            };
            client1.CustomTopicPublishReceivedAsync += createHandler(client2, crossDispose1);
            client2.CustomTopicPublishReceivedAsync += createHandler(client1, crossDispose2);

            await Task.WhenAll(
                connection1.SimulateReceiveAsync(new MqttPublish() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce }),
                connection2.SimulateReceiveAsync(new MqttPublish() { Topic = "topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce }));

            await Task.WhenAll(crossDispose1.Task, crossDispose2.Task).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
            Assert.Empty(client1.GetSubscribedTopics);
            Assert.Empty(client2.GetSubscribedTopics);
            Assert.False(connection1.IsDisposed);
            Assert.False(connection2.IsDisposed);

            // Disposing again, now outside any handler, returns rather than waiting
            await Task.Run(() =>
            {
                client1.Dispose();
                client2.Dispose();
            }, TestContext.Current.CancellationToken).WaitAsync(TimeSpan.FromSeconds(10), TestContext.Current.CancellationToken);
        }

        // A subscribe already in flight when this client is disposed must not repopulate the tracked topics when it completes,
        // and operations still waiting their turn must fail with ObjectDisposedException instead of using the connection.
        [Fact]
        public async Task DisposeDuringSubscriptionOperationsDoesNotTrackTopicsAndFailsQueuedOperations()
        {
            TaskCompletionSource<MqttSubscribeAck> pendingSuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => pendingSuback.Task,
            };
            CustomTopicsClient customTopicsClient = new(connection);

            Task<MqttClientSubscribeReasonCode> subscribeTask = customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            Task<MqttClientUnsubscribeReasonCode> queuedUnsubscribeTask = customTopicsClient.UnsubscribeAsync("other", TestContext.Current.CancellationToken);

            customTopicsClient.Dispose();

            pendingSuback.SetResult(MqttObjectHelpers.CreateSuccessfulSuback(Assert.Single(connection.SubscribedMessages)));

            Assert.Equal(MqttClientSubscribeReasonCode.GrantedQoS1, await subscribeTask);
            await Assert.ThrowsAsync<ObjectDisposedException>(() => queuedUnsubscribeTask);

            Assert.Empty(customTopicsClient.GetSubscribedTopics);
            Assert.Empty(connection.UnsubscribedMessages);
        }

        public static TheoryData<string> InvalidTopics => new()
        {
            "",
            "ih",
            "ih/someDeviceId/telemetry",
            "custom/+/topic",
            "custom/#",
            new string('x', CustomTopicsClient.MaxTopicLength + 1),
            // Two bytes per character: one byte over the limit.
            "custom/" + new string('\u00E9', (CustomTopicsClient.MaxTopicLength - 6) / 2),
            string.Join('/', Enumerable.Repeat("l", CustomTopicsClient.MaxTopicLevels + 1)),
            // Within the limit as given, but not once "{deviceId}" (10 bytes) becomes "someDeviceId" (12 bytes).
            IConnectionClient.DeviceIdPlaceholder + "/" + new string('x', CustomTopicsClient.MaxTopicLength - 11 - 1),
        };

        [Theory]
        [MemberData(nameof(InvalidTopics))]
        public async Task InvalidTopicIsRejectedLocally(string topic)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            await Assert.ThrowsAsync<ArgumentException>(
                () => customTopicsClient.PublishAsync(new MqttPublish() { Topic = topic }, TestContext.Current.CancellationToken));
            Assert.Empty(connection.PublishedMessages);
        }

        // Not theory data: xUnit's serialization of theory data replaces a lone surrogate.
        [Fact]
        public async Task TopicThatCannotBeSentAsAnMqttTopicIsRejectedLocally()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            // A lone surrogate cannot be encoded as UTF-8, and MQTT forbids U+0000 in topic names.
            foreach (string topic in new[] { "custom/\uD800", "custom/\0", "\0" })
            {
                await Assert.ThrowsAsync<ArgumentException>(
                    () => customTopicsClient.PublishAsync(new MqttPublish() { Topic = topic }, TestContext.Current.CancellationToken));
            }

            Assert.Empty(connection.PublishedMessages);
        }

        public static TheoryData<string> TopicsAtTheLimits => new()
        {
            "ihx/topic",
            "custom/ih",
            new string('x', CustomTopicsClient.MaxTopicLength),
            "custom/" + new string('\u00E9', (CustomTopicsClient.MaxTopicLength - 7) / 2) + "x",
            string.Join('/', Enumerable.Repeat("l", CustomTopicsClient.MaxTopicLevels)),
            IConnectionClient.DeviceIdPlaceholder + "/" + new string('x', CustomTopicsClient.MaxTopicLength - 12 - 1),
        };

        [Theory]
        [MemberData(nameof(TopicsAtTheLimits))]
        public async Task TopicAtTheLimitsIsSent(string topic)
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            await customTopicsClient.PublishAsync(new MqttPublish() { Topic = topic }, TestContext.Current.CancellationToken);

            Assert.Equal(topic, Assert.Single(connection.PublishedMessages).Topic);
        }

        private static ConnectionClient CreateReconnectingConnectionClient(MockConnectionMqttClient mockMqttClient)
        {
            return new(new()
            {
                MqttClient = mockMqttClient,
                ConnectionRetryPolicy = new ExponentialBackoffRetryPolicy(uint.MaxValue, TimeSpan.Zero, useJitter: false),
            });
        }

        private static ConnectionContext CreateHubConnectionContext()
        {
#pragma warning disable SYSLIB0026 // Mock certificate, no need to load a real one
            return new ConnectionContext()
            {
                AuthenticationProvider = new X509AuthenticationProvider(new System.Security.Cryptography.X509Certificates.X509Certificate2(), null),
                DeviceId = DeviceId,
                IotHubHostName = "someHostName",
                ConnectionProfile = IotHubConnectionType.Mqttv5,
            };
#pragma warning restore SYSLIB0026
        }

        // Lose the connection and wait for the connection client to re-establish this device's presence, returning the
        // device presence SUBSCRIBE sent on the new connection.
        private static async Task<MqttSubscribe> ReconnectAndGetPresenceSubscribeAsync(MockConnectionMqttClient mockMqttClient, ConnectionClient connectionClient)
        {
            TaskCompletionSource presenceCompleted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            Func<DevicePresenceFlowCompletedArgs, Task> onPresenceCompleted = _ =>
            {
                presenceCompleted.TrySetResult();
                return Task.CompletedTask;
            };
            connectionClient.DevicePresenceFlowCompletedAsync += onPresenceCompleted;

            int trafficCountBeforeReconnect;
            lock (mockMqttClient.SentMqttTrafficInOrder)
            {
                trafficCountBeforeReconnect = mockMqttClient.SentMqttTrafficInOrder.Count;
            }

            try
            {
                await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ImplementationSpecificError, new Exception("mock exception"))
                    .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
                await presenceCompleted.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
            }
            finally
            {
                connectionClient.DevicePresenceFlowCompletedAsync -= onPresenceCompleted;
            }

            lock (mockMqttClient.SentMqttTrafficInOrder)
            {
                return mockMqttClient.SentMqttTrafficInOrder
                    .Skip(trafficCountBeforeReconnect)
                    .Select(traffic => traffic.Subscribe)
                    .OfType<MqttSubscribe>()
                    .Single(subscribe => subscribe.TopicFilters.Any(topicFilter => topicFilter.Topic == $"ih/{DeviceId}/dev/#"));
            }
        }

        // Custom topic subscriptions are lost with the session, so they must be re-subscribed to (with their QoS and the
        // device's current ID) in the device presence SUBSCRIBE. A topic the service then rejects must stop being tracked
        // without failing the presence flow.
        [Fact]
        public async Task SubscribedTopicsAreResubscribedInDevicePresenceSubscribeUponReconnecting()
        {
            const string placeholderTopic = "foo/{deviceId}/bar";
            const string rejectedTopic = "rejected/topic";

            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            await customTopicsClient.SubscribeAsync(placeholderTopic, MqttQualityOfServiceLevel.AtMostOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("baz/#", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync(rejectedTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            mockMqttClient.OnSubscribe = subscribe =>
            {
                MqttSubscribeAck suback = MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
                foreach (MqttSubscribeAckItem item in suback.Items.Where(item => item.TopicFilter.Topic == rejectedTopic))
                {
                    item.ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized;
                }

                return Task.FromResult(suback);
            };

            MqttSubscribe presenceSubscribe = await ReconnectAndGetPresenceSubscribeAsync(mockMqttClient, connectionClient);

            Assert.Equal(
                new (string, MqttQualityOfServiceLevel)[]
                {
                    ($"ih/{DeviceId}/dev/#", MqttQualityOfServiceLevel.AtLeastOnce),
                    ($"foo/{DeviceId}/bar", MqttQualityOfServiceLevel.AtMostOnce),
                    ("baz/#", MqttQualityOfServiceLevel.AtLeastOnce),
                    (rejectedTopic, MqttQualityOfServiceLevel.AtLeastOnce),
                },
                presenceSubscribe.TopicFilters.Select(topicFilter => (topicFilter.Topic, topicFilter.QualityOfServiceLevel)));

            Assert.Equal([placeholderTopic, "baz/#"], customTopicsClient.GetSubscribedTopics);
            Assert.Empty(mockMqttClient.DisconnectRequests);
        }

        // Custom topics restored upon reconnecting must not make the device presence SUBSCRIBE larger than the largest
        // packet IoT hub accepts, which would only make the device reconnect forever. They are split across as many
        // SUBSCRIBEs as needed, and a topic that cannot fit in any is reported as rejected.
        [Fact]
        public async Task ResubscriptionUponReconnectingIsSplitToFitIoTHubsMaximumPacketSize()
        {
            const uint maximumPacketSize = 60;
            string[] topics = Enumerable.Range(0, 6).Select(i => $"custom/topic/{i:D2}").ToArray();
            string oversizedTopic = "custom/" + new string('x', 60);

            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);
            foreach (string topic in topics.Append(oversizedTopic))
            {
                await customTopicsClient.SubscribeAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            }

            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = MqttConnectReasonCode.Success,
                MaximumPacketSize = maximumPacketSize,
            });

            int trafficCountBeforeReconnect;
            lock (mockMqttClient.SentMqttTrafficInOrder)
            {
                trafficCountBeforeReconnect = mockMqttClient.SentMqttTrafficInOrder.Count;
            }

            await ReconnectAndGetPresenceSubscribeAsync(mockMqttClient, connectionClient);

            List<MqttSubscribe> subscribes;
            lock (mockMqttClient.SentMqttTrafficInOrder)
            {
                subscribes = mockMqttClient.SentMqttTrafficInOrder
                    .Skip(trafficCountBeforeReconnect)
                    .Select(traffic => traffic.Subscribe)
                    .OfType<MqttSubscribe>()
                    .ToList();
            }

            Assert.True(subscribes.Count > 1);
            Assert.Equal($"ih/{DeviceId}/dev/#", subscribes[0].TopicFilters[0].Topic);
            Assert.All(subscribes, subscribe => Assert.InRange(GetEncodedSize(subscribe), 0, maximumPacketSize));
            Assert.Equal(topics, subscribes.SelectMany(subscribe => subscribe.TopicFilters).Skip(1).Select(topicFilter => topicFilter.Topic));
            Assert.Equal(topics, customTopicsClient.GetSubscribedTopics);
            Assert.Empty(mockMqttClient.DisconnectRequests);
        }

        // The size of the SUBSCRIBE packet MQTTnet sends for the given SUBSCRIBE
        private static long GetEncodedSize(MqttSubscribe subscribe)
        {
            MQTTnet.Formatter.MqttPacketFormatterAdapter formatter = new(MQTTnet.Formatter.MqttProtocolVersion.V500, new MQTTnet.Formatter.MqttBufferWriter(4096, 65535));
            MQTTnet.Packets.MqttSubscribePacket packet = new()
            {
                PacketIdentifier = 1,
                TopicFilters = subscribe.TopicFilters
                    .Select(topicFilter => new MQTTnet.Packets.MqttTopicFilter()
                    {
                        Topic = topicFilter.Topic,
                        QualityOfServiceLevel = (MQTTnet.Protocol.MqttQualityOfServiceLevel)topicFilter.QualityOfServiceLevel,
                    })
                    .ToList(),
            };
            return formatter.Encode(packet).Length;
        }

        // When a failed CONNECT leaves the resumed session's subscriptions unknown, the topics are re-subscribed to, but a
        // rejected replacement SUBSCRIBE does not remove the subscription the session still holds, so it stays tracked.
        [Fact]
        public async Task TopicRejectedUponReconnectingWithResumedSessionStaysTracked()
        {
            const string rejectedTopic = "rejected/topic";

            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync(rejectedTopic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            // The first reconnection attempt fails, so the resumed session of the next one is not known to hold the subscriptions
            int connectAttempts = 0;
            mockMqttClient.OnConnect = _ => Interlocked.Increment(ref connectAttempts) == 1
                ? throw new IOException("mock connect failure")
                : Task.FromResult(new MqttConnectAck() { IsSessionPresent = true, ResultCode = MqttConnectReasonCode.Success });

            mockMqttClient.OnSubscribe = subscribe =>
            {
                MqttSubscribeAck suback = MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
                foreach (MqttSubscribeAckItem item in suback.Items.Where(item => item.TopicFilter.Topic == rejectedTopic))
                {
                    item.ReasonCode = MqttClientSubscribeReasonCode.NotAuthorized;
                }

                return Task.FromResult(suback);
            };

            MqttSubscribe presenceSubscribe = await ReconnectAndGetPresenceSubscribeAsync(mockMqttClient, connectionClient);

            Assert.True(connectAttempts >= 2);
            Assert.Equal(new[] { $"ih/{DeviceId}/dev/#", "a", rejectedTopic }, presenceSubscribe.TopicFilters.Select(topicFilter => topicFilter.Topic));
            Assert.Equal(["a", rejectedTopic], customTopicsClient.GetSubscribedTopics);
            Assert.Empty(mockMqttClient.DisconnectRequests);
        }

        // A reconnection while an unsubscribe is in flight must not re-subscribe to its topic (which could undo the
        // unsubscribe), and since the service then no longer has that subscription, it stops being tracked even if the
        // unsubscribe fails.
        [Fact]
        public async Task TopicWithPendingUnsubscribeIsNotResubscribedUponReconnecting()
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("b", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            TaskCompletionSource unsubscribeSent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<MqttUnsubscribeAck> pendingUnsuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnUnsubscribe = _ =>
            {
                unsubscribeSent.TrySetResult();
                return pendingUnsuback.Task;
            };

            Task<MqttClientUnsubscribeReasonCode> unsubscribeTask = customTopicsClient.UnsubscribeAsync("a", TestContext.Current.CancellationToken);
            await unsubscribeSent.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            MqttSubscribe presenceSubscribe = await ReconnectAndGetPresenceSubscribeAsync(mockMqttClient, connectionClient);

            Assert.Equal(new[] { $"ih/{DeviceId}/dev/#", "b" }, presenceSubscribe.TopicFilters.Select(topicFilter => topicFilter.Topic));

            pendingUnsuback.SetException(new Exception("mock unsubscribe failure"));
            await Assert.ThrowsAnyAsync<Exception>(() => unsubscribeTask);

            Assert.Equal(["b"], customTopicsClient.GetSubscribedTopics);
        }

        // Subscription operations wait for a re-subscription upon reconnecting to be acknowledged, so one whose SUBSCRIBE
        // fails must still release them rather than block them forever.
        [Fact]
        public async Task FailedResubscriptionUponReconnectingDoesNotBlockLaterOperations()
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            // The first device presence SUBSCRIBE upon reconnecting fails, so the connection client reconnects again
            int presenceSubscribeAttempts = 0;
            mockMqttClient.OnSubscribe = subscribe =>
            {
                if (subscribe.TopicFilters.Any(topicFilter => topicFilter.Topic == $"ih/{DeviceId}/dev/#")
                    && Interlocked.Increment(ref presenceSubscribeAttempts) == 1)
                {
                    throw new IOException("mock subscribe failure");
                }

                return Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(subscribe));
            };

            TaskCompletionSource presenceCompleted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            connectionClient.DevicePresenceFlowCompletedAsync += _ =>
            {
                presenceCompleted.TrySetResult();
                return Task.CompletedTask;
            };

            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ImplementationSpecificError, new Exception("mock exception"))
                .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
            await presenceCompleted.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            Assert.True(presenceSubscribeAttempts >= 2);
            Assert.Equal(
                MqttClientUnsubscribeReasonCode.Success,
                await customTopicsClient.UnsubscribeAsync("a", TestContext.Current.CancellationToken).WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken));
            Assert.Empty(customTopicsClient.GetSubscribedTopics);
        }

        // Once disposed, a custom topics client must no longer add its topics to the device presence SUBSCRIBE
        [Fact]
        public async Task DisposedClientTopicsAreNotResubscribedUponReconnecting()
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("a", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            customTopicsClient.Dispose(disposing: false);

            MqttSubscribe presenceSubscribe = await ReconnectAndGetPresenceSubscribeAsync(mockMqttClient, connectionClient);

            Assert.Equal($"ih/{DeviceId}/dev/#", Assert.Single(presenceSubscribe.TopicFilters).Topic);
        }

        // Unlike other feature clients' operations, a custom topic operation's MQTT-level failure is the user's to
        // interpret, so it is returned as-is rather than thrown, and tracking reflects what the service actually granted.
        [Fact]
        public async Task ErrorReasonCodesAreReturnedAsIsRatherThanThrown()
        {
            const string topic = "custom/topic";

            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            await customTopicsClient.SubscribeAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            mockMqttClient.OnPublish = publish => Task.FromResult(new MqttPublishAck()
            {
                ReasonCode = publish.Topic == topic ? MqttPublishAckReasonCode.NotAuthorized : MqttPublishAckReasonCode.Success,
            });
            mockMqttClient.OnSubscribe = subscribe =>
            {
                MqttSubscribeAck suback = MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
                foreach (MqttSubscribeAckItem item in suback.Items)
                {
                    item.ReasonCode = MqttClientSubscribeReasonCode.TopicFilterInvalid;
                }

                return Task.FromResult(suback);
            };
            mockMqttClient.OnUnsubscribe = unsubscribe =>
            {
                MqttUnsubscribeAck unsuback = MqttObjectHelpers.CreateSuccessfulUnsuback(unsubscribe);
                foreach (MqttUnsubscribeAckItem item in unsuback.Items)
                {
                    item.ReasonCode = MqttClientUnsubscribeReasonCode.NotAuthorized;
                }

                return Task.FromResult(unsuback);
            };

            MqttPublishAck puback = await customTopicsClient.PublishAsync(
                new MqttPublish() { Topic = topic, QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce },
                TestContext.Current.CancellationToken);
            Assert.Equal(MqttPublishAckReasonCode.NotAuthorized, puback.ReasonCode);

            Assert.Equal(
                MqttClientSubscribeReasonCode.TopicFilterInvalid,
                await customTopicsClient.SubscribeAsync("invalid/topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken));

            Assert.Equal(
                MqttClientUnsubscribeReasonCode.NotAuthorized,
                await customTopicsClient.UnsubscribeAsync(topic, TestContext.Current.CancellationToken));

            Assert.Equal([topic], customTopicsClient.GetSubscribedTopics);
        }

        // Connection-level failures are still the SDK's to handle: an operation the connection loss interrupts is re-sent
        // once the device is present again, and only the eventual MQTT-level result is returned.
        [Theory]
        [InlineData("publish")]
        [InlineData("subscribe")]
        [InlineData("unsubscribe")]
        public async Task OperationInterruptedByConnectionLossIsResentAndItsErrorReasonCodeReturned(string operation)
        {
            const string topic = "custom/topic";

            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);
            if (operation == "unsubscribe")
            {
                await customTopicsClient.SubscribeAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);
            }

            // Resume the session so that the interrupted operation is retried separately from the birth SUBSCRIBE.
            mockMqttClient.OnConnect = _ => Task.FromResult(new MqttConnectAck()
            {
                ResultCode = MqttConnectReasonCode.Success,
                IsSessionPresent = true,
            });

            int operationAttempts = 0;
            void LoseConnectionOnFirstAttempt()
            {
                if (Interlocked.Increment(ref operationAttempts) == 1)
                {
                    _ = mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ImplementationSpecificError, new IOException("mock connection reset"));
                    throw new IOException("mock connection reset");
                }
            }

            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic != topic)
                {
                    return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
                }

                LoseConnectionOnFirstAttempt();
                return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.QuotaExceeded });
            };
            mockMqttClient.OnSubscribe = subscribe =>
            {
                LoseConnectionOnFirstAttempt();
                MqttSubscribeAck suback = MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
                foreach (MqttSubscribeAckItem item in suback.Items)
                {
                    item.ReasonCode = MqttClientSubscribeReasonCode.TopicFilterInvalid;
                }

                return Task.FromResult(suback);
            };
            mockMqttClient.OnUnsubscribe = unsubscribe =>
            {
                LoseConnectionOnFirstAttempt();
                MqttUnsubscribeAck unsuback = MqttObjectHelpers.CreateSuccessfulUnsuback(unsubscribe);
                foreach (MqttUnsubscribeAckItem item in unsuback.Items)
                {
                    item.ReasonCode = MqttClientUnsubscribeReasonCode.NotAuthorized;
                }

                return Task.FromResult(unsuback);
            };

            switch (operation)
            {
                case "publish":
                    MqttPublishAck puback = await customTopicsClient
                        .PublishAsync(new MqttPublish() { Topic = topic, QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce }, TestContext.Current.CancellationToken)
                        .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);
                    Assert.Equal(MqttPublishAckReasonCode.QuotaExceeded, puback.ReasonCode);
                    break;
                case "subscribe":
                    Assert.Equal(
                        MqttClientSubscribeReasonCode.TopicFilterInvalid,
                        await customTopicsClient.SubscribeAsync(topic, MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken)
                            .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken));
                    break;
                default:
                    Assert.Equal(
                        MqttClientUnsubscribeReasonCode.NotAuthorized,
                        await customTopicsClient.UnsubscribeAsync(topic, TestContext.Current.CancellationToken)
                            .WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken));
                    break;
            }

            Assert.Equal(2, operationAttempts);
            Assert.Equal(operation == "unsubscribe" ? new[] { topic } : Array.Empty<string>(), customTopicsClient.GetSubscribedTopics);
        }

        // A transport exception without a reported connection loss fails only the operation and leaves tracked topics unchanged.
        [Fact]
        public async Task OperationFailuresWithoutConnectionLossThrowRetryableDeviceExceptionWithoutBeingResent()
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);
            await customTopicsClient.SubscribeAsync("existing", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken);

            // MQTTnet fails an operation awaiting its ack with this exception when the connection drops
            int publishAttempts = 0, subscribeAttempts = 0, unsubscribeAttempts = 0;
            Exception connectionDropped = new MQTTnet.Exceptions.MqttClientDisconnectedException(new Exception("mock connection loss"));
            mockMqttClient.OnPublish = publish =>
            {
                if (publish.Topic != "custom/topic")
                {
                    return Task.FromResult(new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success });
                }

                Interlocked.Increment(ref publishAttempts);
                throw connectionDropped;
            };
            mockMqttClient.OnSubscribe = _ =>
            {
                Interlocked.Increment(ref subscribeAttempts);
                throw connectionDropped;
            };
            mockMqttClient.OnUnsubscribe = _ =>
            {
                Interlocked.Increment(ref unsubscribeAttempts);
                throw connectionDropped;
            };

            DeviceException publishException = await Assert.ThrowsAsync<DeviceException>(() => customTopicsClient.PublishAsync(
                new MqttPublish() { Topic = "custom/topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce },
                TestContext.Current.CancellationToken));

            MqttSubscribe subscribe = new()
            {
                TopicFilters = new()
                {
                    new MqttTopicFilter("existing", MqttQualityOfServiceLevel.AtLeastOnce),
                    new MqttTopicFilter("new", MqttQualityOfServiceLevel.AtLeastOnce),
                },
            };
            DeviceException subscribeException = await Assert.ThrowsAsync<DeviceException>(
                () => customTopicsClient.SubscribeAsync(subscribe, TestContext.Current.CancellationToken));
            Assert.Equal(["existing"], customTopicsClient.GetSubscribedTopics);

            DeviceException unsubscribeException = await Assert.ThrowsAsync<DeviceException>(
                () => customTopicsClient.UnsubscribeAsync("existing", TestContext.Current.CancellationToken));
            Assert.Equal(["existing"], customTopicsClient.GetSubscribedTopics);

            Assert.All(
                new[] { publishException, subscribeException, unsubscribeException },
                exception => Assert.Equal(ErrorRetryability.Retryable, exception.Retryability));
            Assert.Equal(1, publishAttempts);
            Assert.Equal(1, subscribeAttempts);
            Assert.Equal(1, unsubscribeAttempts);
        }

        // A deliberate disconnect abandons an operation interrupted before its acknowledgement arrives.
        [Fact]
        public async Task DeliberateDisconnectWhileAwaitingAckCancelsOperation()
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            TaskCompletionSource publishSent = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource<MqttPublishAck> pendingPuback = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnPublish = _ =>
            {
                publishSent.TrySetResult();
                return pendingPuback.Task;
            };

            // MQTTnet fails every operation awaiting its ack when the client disconnects
            mockMqttClient.OnDisconnect = _ =>
            {
                pendingPuback.TrySetException(new MQTTnet.Exceptions.MqttClientDisconnectedException(null));
                return Task.CompletedTask;
            };

            Task<MqttPublishAck> publishTask = customTopicsClient.PublishAsync(
                new MqttPublish() { Topic = "custom/topic", QualityOfServiceLevel = MqttQualityOfServiceLevel.AtLeastOnce },
                TestContext.Current.CancellationToken);
            await publishSent.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<OperationCanceledException>(() => publishTask.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken));
        }

        // An operation waiting for the connection must stop waiting once the connection client hits a fault it will not
        // recover from, report that fault as the inner exception, and leave the tracked topics as they were.
        [Fact]
        public async Task UnrecoverableFaultWhileWaitingForConnectionThrowsOperationCanceledWithTheFault()
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            // The operations find the connection gone, so they wait for it to be re-established
            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            TaskCompletionSource subscribeAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnPublish = _ =>
            {
                publishAttempted.TrySetResult();
                throw new MqttClientNotConnectedException("mock client not connected exception");
            };
            mockMqttClient.OnSubscribe = _ =>
            {
                subscribeAttempted.TrySetResult();
                throw new MqttClientNotConnectedException("mock client not connected exception");
            };

            // Run on their own threads because waiting for the connection blocks the thread
            Task<MqttPublishAck> publishTask = Task.Run(
                () => customTopicsClient.PublishAsync(new MqttPublish() { Topic = "custom/topic" }, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);
            Task<MqttClientSubscribeReasonCode> subscribeTask = Task.Run(
                () => customTopicsClient.SubscribeAsync("custom/topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken),
                TestContext.Current.CancellationToken);
            await Task.WhenAll(publishAttempted.Task, subscribeAttempted.Task).WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            // Terminal, and not about this device's identity, so nothing will bring the connection back
            await mockMqttClient.SimulateServerDisconnectAsync(MqttDisconnectReason.ServerMoved);

            foreach (Task operation in new Task[] { publishTask, subscribeTask })
            {
                OperationCanceledException exception = await Assert.ThrowsAsync<OperationCanceledException>(
                    () => operation.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken));
                DeviceException fault = Assert.IsType<DeviceException>(exception.InnerException);
                Assert.Equal(ErrorRetryability.Terminal, fault.Retryability);
            }

            Assert.Empty(customTopicsClient.GetSubscribedTopics);
        }

        // DisconnectAsync releases an operation waiting for the connection without requiring caller cancellation.
        [Fact]
        public async Task DeliberateDisconnectCancelsOperationWaitingForConnection()
        {
            using MockConnectionMqttClient mockMqttClient = new() { AutoRespondToBirth = true };
            using ConnectionClient connectionClient = CreateReconnectingConnectionClient(mockMqttClient);
            using CustomTopicsClient customTopicsClient = new(connectionClient);

            await connectionClient.ConnectToHubAsync(CreateHubConnectionContext(), TestContext.Current.CancellationToken);

            TaskCompletionSource publishAttempted = new(TaskCreationOptions.RunContinuationsAsynchronously);
            mockMqttClient.OnPublish = _ =>
            {
                publishAttempted.TrySetResult();
                throw new MqttClientNotConnectedException("mock client not connected exception");
            };

            using CancellationTokenSource operationCancellation = CancellationTokenSource.CreateLinkedTokenSource(TestContext.Current.CancellationToken);
            Task<MqttPublishAck> publishTask = Task.Run(
                () => customTopicsClient.PublishAsync(new MqttPublish() { Topic = "custom/topic" }, operationCancellation.Token),
                TestContext.Current.CancellationToken);
            await publishAttempted.Task.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken);

            // There is no hook for when the operation starts waiting, so give it time to get there after its failed
            // attempt. A disconnect that lands before then fails the operation fast instead.
            await Task.Delay(TimeSpan.FromMilliseconds(500), TestContext.Current.CancellationToken);

            await connectionClient.DisconnectAsync(null, TestContext.Current.CancellationToken);

            await Assert.ThrowsAsync<OperationCanceledException>(() => publishTask.WaitAsync(TimeSpan.FromSeconds(30), TestContext.Current.CancellationToken));
            Assert.False(operationCancellation.IsCancellationRequested);
        }

        // The single-topic overloads return the one reason code they asked for, so an ack holding any other number of
        // reason codes cannot be interpreted.
        [Fact]
        public async Task SingleTopicOperationsThrowIfAckDoesNotHoldExactlyOneReasonCode()
        {
            MockFeatureConnectionClient connection = new()
            {
                CurrentConnectionContext = MockFeatureConnectionClient.CreateConnectionContext(IotHubConnectionType.Mqttv5, DeviceId),
                OnSubscribe = _ => Task.FromResult(MqttObjectHelpers.CreateSuccessfulSuback(new MqttSubscribe())),
                OnUnsubscribe = _ => Task.FromResult(MqttObjectHelpers.CreateSuccessfulUnsuback(new MqttUnsubscribe())),
            };
            using CustomTopicsClient customTopicsClient = new(connection);

            await Assert.ThrowsAsync<InvalidOperationException>(
                () => customTopicsClient.SubscribeAsync("topic", MqttQualityOfServiceLevel.AtLeastOnce, TestContext.Current.CancellationToken));
            await Assert.ThrowsAsync<InvalidOperationException>(
                () => customTopicsClient.UnsubscribeAsync("topic", TestContext.Current.CancellationToken));
        }
    }
}
