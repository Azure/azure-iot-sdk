// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Events;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using MQTTnet;
using System.Buffers;
using System.Collections.Immutable;
using System.Collections;
using System.Diagnostics.CodeAnalysis;
using System.Diagnostics;
using System.Text;

namespace Microsoft.Azure.Iot.Device.MQTTv5.CustomTopics
{
    // Open questions:
    // Should we allow delayed acks?
    // Does Iot Hub allow sending publishes to self? Would be useful for testing/samples but users probably wouldn't

    /// <summary>
    /// A feature client for publishing to and subscribing to custom (application-defined) MQTT topics.
    /// </summary>
    /// <remarks>
    /// <para>
    /// Any topic or topic filter passed to this client may contain the <see cref="IConnectionClient.DeviceIdPlaceholder"/>
    /// ("{deviceId}") placeholder, for example "foo/{deviceId}/bar". The connection client replaces the placeholder with
    /// this device's current ID each time it actually sends the operation, so an operation that is pending while the device
    /// is re-provisioned and assigned a different device ID is sent with the newly assigned ID.
    /// </para>
    /// <para>
    /// Topics that hold the placeholder are tracked as given (see <see cref="GetSubscribedTopics"/>), and received publishes
    /// are matched against them using this device's current ID. To unsubscribe from such a topic, pass the same placeholder
    /// topic that was subscribed to.
    /// </para>
    /// <para>
    /// To keep using a specific device ID even if the device is later assigned a different one, put that ID in the topic instead of the placeholder.
    /// </para>
    /// <para>
    /// MQTT-level results are returned as-is. A PUBACK, SUBACK or UNSUBACK whose reason code reports a failure (for example,
    /// <see cref="MqttClientSubscribeReasonCode.NotAuthorized"/>) is returned to the caller rather than thrown as an
    /// exception, and the operation is not retried. Connection-level failures are still handled by the connection client:
    /// an operation that cannot be sent because the device is not connected waits for the connection to be re-established
    /// and is then sent. A QoS 1 PUBLISH, SUBSCRIBE or UNSUBSCRIBE interrupted before its acknowledgement arrives is
    /// re-sent after reconnection. See the remarks on each operation for how it behaves in exceptional cases.
    /// </para>
    /// <para>
    /// Subscriptions survive connection loss. Whenever the connection client re-establishes this device's presence on IoT
    /// hub without a resumed session (including after re-provisioning), it re-subscribes to every topic in
    /// <see cref="GetSubscribedTopics"/> along with its own device presence subscriptions (split across as many SUBSCRIBEs as
    /// needed to fit within the largest packet IoT hub accepts), with the QoS each
    /// topic was most recently successfully subscribed to with. Operations that were waiting on the reconnection resume only after that. A
    /// topic that IoT hub rejects upon re-subscribing is no longer tracked as subscribed, unless IoT hub resumed the
    /// previous MQTT session (which still holds it), a subscribe to it is still in flight, or a later subscribe to it has
    /// already been granted. A topic that IoT hub grants upon re-subscribing stays tracked even if a subscribe to it that
    /// was in flight then fails. A topic whose unsubscribe is in
    /// flight is not re-subscribed to, and stops being tracked even if that unsubscribe then fails. While such a
    /// re-subscription is in flight, subscribe and unsubscribe operations on this client wait for it to be acknowledged
    /// (or for its connection to be lost) before they are sent, so that it cannot reach IoT hub after them and undo them.
    /// </para>
    /// </remarks>
    public class CustomTopicsClient : IDisposable, IDevicePresenceSubscriptionSource
    {
        /// <summary>
        /// The longest topic, in UTF-8 bytes, that IoT hub accepts on a custom topic.
        /// </summary>
        public const int MaxTopicLength = 256;

        /// <summary>
        /// The most '/'-separated levels that IoT hub accepts in a custom topic.
        /// </summary>
        public const int MaxTopicLevels = 15;

        /// <summary>
        /// The most received publishes that this client queues for, or is delivering to, the
        /// <see cref="CustomTopicPublishReceivedAsync"/> handlers at once. QoS 0 publishes received while this many are
        /// queued are dropped, and QoS 1 publishes received while this many are queued replace those that were received on
        /// an earlier connection. See <see cref="CustomTopicPublishReceivedAsync"/>.
        /// </summary>
        public const int MaxQueuedPublishDeliveries = 1000;

        // IoT hub reserves this first topic level for its own topics.
        private const string ReservedFirstTopicLevel = "ih";

        // Volatile because it is read by the publish received handler and by in-flight operations on other threads. Only set
        // while holding both _callbackAdmissionLock (so that no handler starts after disposal) and
        // _subscribedCustomTopicsLock (so that no tracked topic update can land after disposal).
        private volatile bool _isDisposed = false;

        // Whether disposal also disposed the connection, in which case deferred acknowledgements are not released.
        private volatile bool _isConnectionDisposed = false;

        private IConnectionClient _connection;

        // A snapshot of the tracked topics, in the order they were first tracked. Immutable so that readers (such as the
        // publish received handler) can safely enumerate it while subscribe/unsubscribe calls concurrently replace it.
        // Writers must hold _subscribedCustomTopicsLock.
        private volatile ImmutableList<string> _subscribedCustomTopics = ImmutableList<string>.Empty;

        // Includes in-flight presence filters even if their original subscribe has stopped tracking them.
        private volatile ImmutableList<string> _receiveMatchingTopics = ImmutableList<string>.Empty;

        private readonly object _subscribedCustomTopicsLock = new();

        // Guards admitting publish handlers to start, and disposing, so that no handler starts once disposal returns. Never
        // held while a handler runs, so that a handler's synchronous part (which may call into, or dispose, another client)
        // never runs while holding any of this client's monitors. Always taken before _subscribedCustomTopicsLock, never after.
        private readonly object _callbackAdmissionLock = new();

        // The publish handlers admitted to start that have not yet returned from their synchronous part. Disposal waits for
        // this to reach zero. Guarded by _callbackAdmissionLock, which is pulsed when it does.
        private int _admittedPublishHandlerCount;

        // How many publish handlers (of any custom topics client) are running their synchronous part on this thread. A
        // disposal from within one does not wait for admitted handlers, which may include that one, or one of another
        // client whose own handler is waiting on this thread.
        [ThreadStatic]
        private static int t_publishHandlerDepth;

        // What this client knows about each tracked topic, and the order the topics were first tracked in. Guarded by
        // _subscribedCustomTopicsLock.
        private readonly Dictionary<string, TrackedTopic> _trackedTopics = new(StringComparer.Ordinal);
        private readonly List<string> _trackedTopicOrder = new();

        // Incremented each time this client admits a subscribe operation to a topic, and each time a SUBACK of this client's
        // own SUBSCRIBE grants a topic, so that the latest of these for any topics can be found. Guarded by
        // _subscribedCustomTopicsLock.
        private long _lastSubscriptionVersion;

        // The connection generation of the latest connection whose fresh session (one that did not resume a previous
        // session) this client's topics were collected to be re-subscribed to upon. A SUBACK or UNSUBACK for an operation
        // sent on an earlier connection says nothing about whether that session holds the subscription. Guarded by
        // _subscribedCustomTopicsLock.
        private long? _collectedFreshSessionGeneration;

        // Incremented each time this client's topics are collected to be re-subscribed to upon a fresh session, so that it
        // identifies the MQTT session that IoT hub currently holds (or last held) for this device. Guarded by
        // _subscribedCustomTopicsLock.
        private long _sessionNumber;

        // Incremented when the hub identity changes, independently of whether its MQTT session is resumed.
        private long _identityGeneration;

        // The device presence SUBSCRIBEs carrying this client's topics that are in flight, each with the grant version of
        // each topic when it was collected, the connection generation if it was collected for a fresh session, and the
        // session number and hub identity generation it was sent to. Guarded by _subscribedCustomTopicsLock.
        private readonly Dictionary<IReadOnlyList<MqttTopicFilter>, (long[] GrantVersions, long? FreshSessionGeneration, long SessionNumber, long IdentityGeneration)> _inFlightPresenceSubscribes = new(ReferenceEqualityComparer.Instance);

        // Completed whenever _inFlightPresenceSubscribes becomes empty. Guarded by _subscribedCustomTopicsLock.
        private TaskCompletionSource _presenceSubscribesSettled = CreateCompletedSource();

        // The unsubscribe currently in flight, if any. Guarded by _subscribedCustomTopicsLock.
        private PendingUnsubscribe? _pendingUnsubscribe;

        // Serializes subscribe/unsubscribe operations end-to-end (request through ack processing) so that the tracked topics
        // are updated in the same order the operations were sent on the wire.
        private readonly SemaphoreSlim _subscriptionOperationLock = new(1, 1);

        // How many times the connection client has given up on its connection (because the application disconnected it,
        // or because of a fault it will not recover from). A subscribe or unsubscribe queued before it gave up is abandoned
        // rather than sent on a connection the application established later.
        private long _connectionAbandonedCount;

        // Why the connection client most recently gave up on its connection
        private volatile Exception? _lastConnectionAbandonedReason;

        private readonly AsyncEvent<MqttPublishReceivedEventArgs> _customTopicPublishReceived = new();

        // Publishes waiting to be delivered to the handlers one at a time, in the order they were received, and whether a
        // delivery loop is running. Guarded by _publishDeliveryLock.
        private readonly object _publishDeliveryLock = new();
        private readonly LinkedList<QueuedPublishDelivery> _queuedPublishDeliveries = new();
        private bool _isDeliveringPublishes;

        // Publishes queued or being delivered to the handlers. Guarded by _publishDeliveryLock.
        private int _queuedPublishDeliveryCount;

        /// <summary>
        /// Raised when a publish matches a subscribed custom topic.
        /// </summary>
        /// <remarks>
        /// <para>
        /// Handlers run off the connection's receive path, one publish at a time in the order the publishes were received,
        /// so they may wait on other operations of this client, including ones that wait for a lost connection to be
        /// re-established. Every handler is invoked and awaited in the order it was added, even if an earlier one throws.
        /// The connection client acknowledges the publish once every handler has finished, even if one throws.
        /// </para>
        /// <para>
        /// If this client is disposed, handlers that have not started are skipped. If it was disposed with
        /// <see cref="Dispose()"/> (which also disposes the connection client), the publishes it had not finished
        /// delivering are not acknowledged, so IoT hub delivers them again on a later connection. If it was disposed with
        /// <see cref="Dispose(bool)"/> passing false, the connection client stays open and may be shared with other feature
        /// clients, so each of those publishes is still acknowledged (once any handler already running on it finishes)
        /// rather than left occupying IoT hub's window of unacknowledged publishes. Those whose handlers were skipped are
        /// then not delivered again.
        /// </para>
        /// <para>
        /// At most <see cref="MaxQueuedPublishDeliveries"/> publishes are queued for, or being delivered to, the handlers
        /// at once. A QoS 0 publish received while the queue is full is dropped (and logged), since IoT hub does not hold
        /// back QoS 0 publishes for slow receivers. A QoS 1 publish is always queued: it is acknowledged only once
        /// delivered, so IoT hub stops sending more once its limit of unacknowledged publishes on a connection is reached.
        /// Since a publish received on a connection that has since been lost can no longer be acknowledged, and IoT hub
        /// delivers it again if it resumes the session, a QoS 1 publish received while the queue is full replaces (and logs)
        /// the oldest queued QoS 1 publish that was received on an earlier connection, if any, which is then not delivered.
        /// So publishes do not accumulate in the queue across reconnections while a handler is slow.
        /// </para>
        /// </remarks>
        public event Func<MqttPublishReceivedEventArgs, Task>? CustomTopicPublishReceivedAsync
        {
            add => _customTopicPublishReceived.Add(value);
            remove => _customTopicPublishReceived.Remove(value);
        }

        /// <summary>
        /// Construct a new <see cref="CustomTopicsClient"/> instance.
        /// </summary>
        /// <param name="connection">The connection client this feature client will use.</param>
        /// <remarks>
        /// The provided connection client does not need to be connected before this constructor is called. However, the provided connection client must be connected prior
        /// to using this feature client.
        /// </remarks>
        public CustomTopicsClient(IConnectionClient connection)
        {
            _connection = connection;
            _connection.PublishReceivedAsync += HandleReceivedMqttPublish;
            _connection.ConnectionAbandoned += HandleConnectionAbandoned;
            _connection.HubIdentityChanged += HandleHubIdentityChanged;

            // Fold this client's subscriptions into the device presence flow so they are re-established upon reconnecting
            (_connection as AbstractConnectionClient)?.AddDevicePresenceSubscriptionSource(this);
        }

        /// <summary>
        /// A point-in-time snapshot of the custom topics this client is currently subscribed to.
        /// </summary>
        /// <remarks>
        /// Topics in a subscribe request that is still in flight are included, since the service may begin delivering
        /// publishes on them before the SUBACK is processed. Topics are reported as they were passed to this client, so any
        /// <see cref="IConnectionClient.DeviceIdPlaceholder"/> they contain is not replaced.
        /// </remarks>
        public IReadOnlyList<string> GetSubscribedTopics => _subscribedCustomTopics;

        /// <summary>
        /// Publish to a custom topic.
        /// </summary>
        /// <param name="publish">
        /// The publish to send. Any <see cref="IConnectionClient.DeviceIdPlaceholder"/> in its topic is replaced with this
        /// device's current ID when it is sent. With the placeholder replaced by the device ID it is sent with, the topic must
        /// not be empty, must not contain the wildcards '+' or '#' or the null character, must not have "ih" as its first
        /// level, and must be at most <see cref="MaxTopicLength"/> UTF-8 bytes and <see cref="MaxTopicLevels"/> levels
        /// long. This is checked again on every attempt to send it, so a topic that becomes invalid because re-provisioning
        /// assigned this device a different ID is rejected rather than sent.
        /// </param>
        /// <param name="cancellationToken">
        /// The cancellation token. This also bounds how long this method waits for a lost connection to be re-established.
        /// </param>
        /// <returns>
        /// The PUBACK, whatever its reason code. For a QoS 0 publish, which IoT hub does not acknowledge, this is a
        /// successful PUBACK created once the PUBLISH has been sent.
        /// </returns>
        /// <remarks>
        /// <para>How this method behaves in exceptional cases:</para>
        /// <list type="bullet">
        /// <item><description>
        /// <b>A temporary disconnection.</b> If this device is not connected to IoT hub when the PUBLISH is about to be
        /// sent (for example, because the connection dropped and is being re-established, or because the device is being
        /// re-provisioned), this method waits until the connection client has re-established this device's presence on IoT
        /// hub, then sends the PUBLISH. Any <see cref="IConnectionClient.DeviceIdPlaceholder"/> is replaced with the
        /// device ID at that time. If the connection drops after a QoS 1 PUBLISH was sent but before its PUBACK arrived,
        /// the PUBLISH is re-sent after reconnection, including after re-provisioning. IoT hub may receive it more than
        /// once. A QoS 0 PUBLISH is not re-sent if the connection drops while it is being sent.
        /// </description></item>
        /// <item><description>
        /// <b>A fatal disconnection.</b> If the connection client hits a fault that it will not recover from (which it
        /// reports through <see cref="AbstractConnectionClient.ConnectionFaultedAsync"/>) while this method waits for the
        /// connection, this method stops waiting. It throws an <see cref="OperationCanceledException"/> whose
        /// <see cref="Exception.InnerException"/> is the <see cref="DeviceException"/> that describes the fault. Calls made
        /// after such a fault fail without waiting, until the application connects the connection client again.
        /// </description></item>
        /// <item><description>
        /// <b>A PUBACK with a failure reason code.</b> The PUBACK is returned as-is. This method does not throw, and the
        /// PUBLISH is not retried. Check <see cref="MqttPublishAck.ReasonCode"/> to find out whether IoT hub accepted it.
        /// </description></item>
        /// <item><description>
        /// <b>A deliberate disconnection by the application.</b> If <see cref="AbstractConnectionClient.DisconnectAsync"/>
        /// has been called before this method is called, this method throws a <see cref="NotSupportedException"/> without
        /// sending anything. If it interrupts a QoS 1 PUBLISH awaiting its PUBACK, or is called while this method waits
        /// for a lost connection to be re-established, this method throws an <see cref="OperationCanceledException"/>.
        /// </description></item>
        /// </list>
        /// </remarks>
        /// <exception cref="ArgumentNullException">Thrown if <paramref name="publish"/> is null.</exception>
        /// <exception cref="ArgumentException">
        /// Thrown, without sending anything, if the topic is not one IoT hub accepts on a custom topic, either when this
        /// method is called or, with the device ID that it would be sent with, when it is about to be sent. See <paramref name="publish"/>.
        /// </exception>
        /// <exception cref="NotSupportedException">
        /// Thrown if the connection client is disconnected and is not trying to reconnect, for example because
        /// <see cref="AbstractConnectionClient.DisconnectAsync"/> was called.
        /// </exception>
        /// <exception cref="MqttClientNotConnectedException">
        /// Thrown if <see cref="AbstractConnectionClient.DisconnectAsync"/> is called just as this operation finds the
        /// connection gone, before it has started waiting for the connection to be re-established.
        /// </exception>
        /// <exception cref="OperationCanceledException">
        /// Thrown if <paramref name="cancellationToken"/> is canceled, the application deliberately disconnects, or the
        /// connection client hits a fault that it will not recover from while this operation waits for the connection. In the latter case, the
        /// <see cref="Exception.InnerException"/> is the <see cref="DeviceException"/> describing that fault.
        /// </exception>
        /// <exception cref="DeviceException">
        /// Thrown if this operation fails for a reason other than an MQTT reason code or a recoverable connection loss.
        /// </exception>
        /// <exception cref="ObjectDisposedException">Thrown if this client has been disposed.</exception>
        public async Task<MqttPublishAck> PublishAsync(MqttPublish publish, CancellationToken cancellationToken = default)
        {
            ObjectDisposedException.ThrowIf(_isDisposed, this);
            ArgumentNullException.ThrowIfNull(publish);
            cancellationToken.ThrowIfCancellationRequested();
            EnsureConnected();
            string topic = publish.Topic;
            if (string.IsNullOrEmpty(topic))
            {
                throw new ArgumentException("The topic must not be empty.", nameof(publish));
            }

            // Fail fast, even while disconnected, on a topic that is invalid with the current device ID. The connection
            // client validates it again on every attempt with the device ID that the attempt is sent with, which differs
            // if this device is re-provisioned and assigned a different ID before the topic is sent.
            ValidateResolvedTopic(topic.Replace(IConnectionClient.DeviceIdPlaceholder, _connection.GetCurrentConnectionContext()!.DeviceId, StringComparison.Ordinal));

            // Unlike other feature clients, this client hands MQTT-level results to the user as-is
            return await _connection.PublishAsync(publish, ValidateResolvedTopic, cancellationToken);
        }

        // Catches locally what IoT hub would refuse anyway, some of it by closing the connection.
        // The exceptions name the caller's publish parameter, which is where the topic came from.
        [SuppressMessage("Usage", "CA2208:Instantiate argument exceptions correctly", Justification = "The topic comes from the public method's publish parameter.")]
        private static void ValidateResolvedTopic(string resolvedTopic)
        {
            const string ParamName = "publish";

            if (string.IsNullOrEmpty(resolvedTopic))
            {
                throw new ArgumentException("The topic must not be empty.", ParamName);
            }

            int firstLevelEnd = resolvedTopic.IndexOf('/');
            string firstLevel = firstLevelEnd < 0 ? resolvedTopic : resolvedTopic[..firstLevelEnd];
            if (firstLevel.Equals(ReservedFirstTopicLevel, StringComparison.Ordinal))
            {
                throw new ArgumentException($"The topic '{resolvedTopic}' must not start with the reserved level '{ReservedFirstTopicLevel}'.", ParamName);
            }

            if (resolvedTopic.AsSpan().IndexOfAny('+', '#') >= 0)
            {
                throw new ArgumentException($"The topic '{resolvedTopic}' must not contain the wildcards '+' or '#'.", ParamName);
            }

            int length = 0;
            ReadOnlySpan<char> remaining = resolvedTopic;
            while (!remaining.IsEmpty)
            {
                if (Rune.DecodeFromUtf16(remaining, out Rune rune, out int consumed) != OperationStatus.Done)
                {
                    throw new ArgumentException("The topic must be valid UTF-16 so that it can be encoded as UTF-8.", ParamName);
                }

                // MQTT forbids U+0000 in topic names.
                if (rune.Value == 0)
                {
                    throw new ArgumentException("The topic must not contain the null character (U+0000).", ParamName);
                }

                length += rune.Utf8SequenceLength;
                remaining = remaining[consumed..];
            }

            if (length > MaxTopicLength)
            {
                throw new ArgumentException($"The topic is {length} UTF-8 bytes long; IoT hub accepts at most {MaxTopicLength}.", ParamName);
            }

            int levels = resolvedTopic.AsSpan().Count('/') + 1;
            if (levels > MaxTopicLevels)
            {
                throw new ArgumentException($"The topic has {levels} levels; IoT hub accepts at most {MaxTopicLevels}.", ParamName);
            }
        }

        /// <summary>
        /// Subscribe to a custom topic.
        /// </summary>
        /// <param name="topic">
        /// The topic filter to subscribe to. Any <see cref="IConnectionClient.DeviceIdPlaceholder"/> in it is replaced with
        /// this device's current ID when it is sent.
        /// </param>
        /// <param name="qos">The maximum QoS level to receive publishes on this topic with.</param>
        /// <param name="cancellationToken">
        /// The cancellation token. This also bounds how long this method waits for a lost connection to be re-established.
        /// </param>
        /// <returns>The reason code IoT hub returned for the topic, whether or not it granted the subscription.</returns>
        /// <remarks>
        /// This behaves exactly as <see cref="SubscribeAsync(MqttSubscribe, CancellationToken)"/> does in exceptional cases:
        /// <inheritdoc cref="SubscribeAsync(MqttSubscribe, CancellationToken)" path="/remarks/list"/>
        /// </remarks>
        /// <inheritdoc cref="SubscribeAsync(MqttSubscribe, CancellationToken)" path="/exception"/>
        /// <exception cref="InvalidOperationException">Thrown if the SUBACK does not hold exactly one reason code.</exception>
        public async Task<MqttClientSubscribeReasonCode> SubscribeAsync(string topic, MqttQualityOfServiceLevel qos, CancellationToken cancellationToken = default)
        {
            MqttSubscribe subscribe = new()
            {
                TopicFilters = new() { { new MqttTopicFilter(topic, qos) } }
            };

            MqttSubscribeAck suback = await SubscribeAsync(subscribe, cancellationToken);
            if (suback.Items.Count != 1)
            {
                throw new InvalidOperationException("IoT Hub returned a suback with an unexpected number of subscriptions granted");
            }

            return suback.Items.First().ReasonCode;
        }

        /// <summary>
        /// Subscribe to one or more custom topics.
        /// </summary>
        /// <param name="subscribe">
        /// The subscribe to send. Any <see cref="IConnectionClient.DeviceIdPlaceholder"/> in its topic filters is replaced
        /// with this device's current ID when it is sent.
        /// </param>
        /// <param name="cancellationToken">
        /// The cancellation token. This also bounds how long this method waits for a lost connection to be re-established,
        /// and for any subscribe or unsubscribe that is already in progress on this client to finish.
        /// </param>
        /// <returns>
        /// The SUBACK, whatever its reason codes. Its topic filters are the ones that were sent, so any placeholder in them
        /// has been replaced.
        /// </returns>
        /// <remarks>
        /// <para>How this method behaves in exceptional cases:</para>
        /// <list type="bullet">
        /// <item><description>
        /// <b>A temporary disconnection.</b> If this device is not connected to IoT hub when the SUBSCRIBE is about to be
        /// sent (for example, because the connection dropped and is being re-established, or because the device is being
        /// re-provisioned), this method waits until the connection client has re-established this device's presence on IoT
        /// hub, then sends the SUBSCRIBE. Any <see cref="IConnectionClient.DeviceIdPlaceholder"/> is replaced with the
        /// device ID at that time. If the connection drops after the SUBSCRIBE was sent but before its SUBACK arrived,
        /// the SUBSCRIBE is re-sent after reconnection, including after re-provisioning.
        /// </description></item>
        /// <item><description>
        /// <b>A fatal disconnection.</b> If the connection client hits a fault that it will not recover from (which it
        /// reports through <see cref="AbstractConnectionClient.ConnectionFaultedAsync"/>) while this method waits for the
        /// connection, this method stops waiting. It throws an <see cref="OperationCanceledException"/> whose
        /// <see cref="Exception.InnerException"/> is the <see cref="DeviceException"/>         that describes the fault, and this
                /// request leaves <see cref="GetSubscribedTopics"/> as it was. Calls made after such a fault fail without waiting, until the
        /// application connects the connection client again.
        /// </description></item>
        /// <item><description>
        /// <b>A SUBACK with a failure reason code.</b> The SUBACK is returned as-is. This method does not throw, and the
        /// SUBSCRIBE is not retried. Check the reason code of each item in <see cref="MqttSubscribeAck.Items"/> to find
        /// out which topics IoT hub granted. Topics that were not granted are not tracked as subscribed (see
        /// <see cref="GetSubscribedTopics"/>), so they are not re-subscribed to when the connection is re-established.
        /// </description></item>
        /// <item><description>
        /// <b>A deliberate disconnection by the application.</b> If <see cref="AbstractConnectionClient.DisconnectAsync"/>
        /// has been called before this method sends the SUBSCRIBE (including while this method waits for an earlier
        /// subscribe or unsubscribe on this client to finish), this method throws a <see cref="NotSupportedException"/>
        /// without sending anything. If the application has connected the connection client again by then, this method
        /// instead throws an <see cref="OperationCanceledException"/> without sending anything, rather than changing the
        /// subscriptions of the new connection. If it interrupts a SUBSCRIBE awaiting its SUBACK, or is called while this method
        /// waits for a lost connection to be re-established, this method throws an <see cref="OperationCanceledException"/>.
        /// In every case where this method throws, this request leaves <see cref="GetSubscribedTopics"/> as it was.
        /// </description></item>
        /// </list>
        /// </remarks>
        /// <exception cref="NotSupportedException">
        /// Thrown if the connection client is disconnected and is not trying to reconnect, for example because
        /// <see cref="AbstractConnectionClient.DisconnectAsync"/> was called.
        /// </exception>
        /// <exception cref="MqttClientNotConnectedException">
        /// Thrown if <see cref="AbstractConnectionClient.DisconnectAsync"/> is called just as this operation finds the
        /// connection gone, before it has started waiting for the connection to be re-established.
        /// </exception>
        /// <exception cref="OperationCanceledException">
        /// Thrown if <paramref name="cancellationToken"/> is canceled, the application deliberately disconnects, or the
        /// connection client hits a fault that it will not recover from while this operation waits for the connection. In the latter case, the
        /// <see cref="Exception.InnerException"/> is the <see cref="DeviceException"/> describing that fault.
        /// </exception>
        /// <exception cref="DeviceException">
        /// Thrown if this operation fails for a reason other than an MQTT reason code or a recoverable connection loss.
        /// </exception>
        /// <exception cref="ObjectDisposedException">Thrown if this client has been disposed.</exception>
        public async Task<MqttSubscribeAck> SubscribeAsync(MqttSubscribe subscribe, CancellationToken cancellationToken = default)
        {
            //TODO probably want some kind of client-side validation of some topic strings, but only if AEG-returned error is too hard for user to interpret

            ObjectDisposedException.ThrowIf(_isDisposed, this);
            ArgumentNullException.ThrowIfNull(subscribe);

            // Validated before any topic is tracked, so that an invalid filter cannot leave an earlier one tracked unsent
            foreach (MqttTopicFilter topicFilter in subscribe.TopicFilters ?? throw new ArgumentException("The topic filters must not be null.", nameof(subscribe)))
            {
                if (topicFilter?.Topic == null)
                {
                    throw new ArgumentException("The topic filters and their topics must not be null.", nameof(subscribe));
                }
            }

            cancellationToken.ThrowIfCancellationRequested();
            EnsureConnected();

            long connectionAbandonedCountWhenQueued = Interlocked.Read(ref _connectionAbandonedCount);
            await _subscriptionOperationLock.WaitAsync(cancellationToken);
            try
            {
                // Track the requested topics before sending the SUBSCRIBE. The service may deliver publishes on a topic as soon
                // as it grants the subscription, which can be before this client processes the SUBACK. Those publishes must
                // still be delivered to the user (and acknowledged) rather than dropped.
                long attemptIdentityGeneration = 0;
                await AdmitSubscriptionOperationAsync(
                    connectionAbandonedCountWhenQueued,
                    () =>
                    {
                        attemptIdentityGeneration = _identityGeneration;
                        foreach (var topicFilter in subscribe.TopicFilters)
                        {
                            TrackedTopic trackedTopic = GetOrAddTrackedTopic(topicFilter.Topic, topicFilter.QualityOfServiceLevel);
                            trackedTopic.PendingSubscribes++;
                            trackedTopic.RequestedQos = topicFilter.QualityOfServiceLevel;
                            trackedTopic.RequestVersion = ++_lastSubscriptionVersion;
                        }
                    },
                    cancellationToken);

                MqttSubscribeAck suback;
                long? attemptGeneration = null;
                try
                {
                    suback = await _connection.SubscribeAsync(subscribe, generation =>
                    {
                        lock (_subscribedCustomTopicsLock)
                        {
                            attemptGeneration = generation;
                            attemptIdentityGeneration = _identityGeneration;
                        }
                    }, cancellationToken);
                }
                catch
                {
                    // Settle the request. A topic that IoT hub granted upon re-subscribing in the meantime stays tracked.
                    UpdateTrackedTopics(() => SettlePendingSubscribes(subscribe));
                    throw;
                }

                UpdateTrackedTopics(() =>
                {
                    SettlePendingSubscribes(subscribe);

                    if (attemptIdentityGeneration != _identityGeneration)
                    {
                        return;
                    }

                    // A SUBSCRIBE sent on a connection older than the latest fresh session was granted by a session that no
                    // longer exists. Whether that fresh session holds the subscription is decided by re-subscribing upon
                    // it, so such a grant is ignored for each topic whose result from that has been applied, and until then
                    // must not supersede it. If that re-subscription is abandoned instead, the topic stays tracked to be
                    // re-subscribed later.
                    bool predatesFreshSession = attemptGeneration < _collectedFreshSessionGeneration;

                    List<string> requestedTopics = subscribe.TopicFilters.Select(topicFilter => topicFilter.Topic).ToList();
                    int index = 0;
                    foreach (var subackItem in suback.Items)
                    {
                        // A topic that was not granted is no longer tracked unless IoT hub already held a subscription to it,
                        // which a rejected SUBSCRIBE does not remove.
                        if (IsGranted(subackItem.ReasonCode))
                        {
                            string trackedTopic = GetTrackedTopic(requestedTopics, suback.Items.Count, index, subackItem.TopicFilter.Topic);
                            MqttTopicFilter? requestedFilter = subscribe.TopicFilters.Count == suback.Items.Count
                                ? subscribe.TopicFilters[index]
                                : subscribe.TopicFilters.FirstOrDefault(topicFilter => topicFilter.Topic == trackedTopic);
                            if (requestedFilter != null)
                            {
                                if (_trackedTopics.TryGetValue(trackedTopic, out TrackedTopic? existing) && attemptGeneration < existing.SettledFreshSessionGeneration)
                                {
                                    Trace.TraceWarning("Ignoring the grant of custom topic {0} by a SUBACK of a SUBSCRIBE sent on a connection whose session has since been replaced.", trackedTopic);
                                    index++;
                                    continue;
                                }

                                // Newer than any re-subscription upon reconnecting that is still in flight, whose result
                                // must then no longer change this topic's tracking.
                                TrackedTopic granted = GetOrAddTrackedTopic(trackedTopic, requestedFilter.QualityOfServiceLevel);
                                granted.IsConfirmed = true;
                                granted.Qos = requestedFilter.QualityOfServiceLevel;
                                if (!predatesFreshSession)
                                {
                                    granted.GrantVersion = ++_lastSubscriptionVersion;
                                    granted.ConfirmedSessionNumber = _sessionNumber;
                                }
                            }
                        }

                        index++;
                    }
                });

                return suback;
            }
            finally
            {
                _subscriptionOperationLock.Release();
            }
        }

        /// <summary>
        /// Unsubscribe from a custom topic.
        /// </summary>
        /// <param name="topic">
        /// The topic filter to unsubscribe from, exactly as it was subscribed to (including any
        /// <see cref="IConnectionClient.DeviceIdPlaceholder"/>). Any placeholder is replaced with this device's current ID
        /// when it is sent.
        /// </param>
        /// <param name="cancellationToken">
        /// The cancellation token. This also bounds how long this method waits for a lost connection to be re-established.
        /// </param>
        /// <returns>The reason code IoT hub returned for the topic, whether or not the unsubscribe succeeded.</returns>
        /// <remarks>
        /// This behaves exactly as <see cref="UnsubscribeAsync(MqttUnsubscribe, CancellationToken)"/> does in exceptional cases:
        /// <inheritdoc cref="UnsubscribeAsync(MqttUnsubscribe, CancellationToken)" path="/remarks/list"/>
        /// </remarks>
        /// <inheritdoc cref="UnsubscribeAsync(MqttUnsubscribe, CancellationToken)" path="/exception"/>
        /// <exception cref="InvalidOperationException">Thrown if the UNSUBACK does not hold exactly one reason code.</exception>
        public async Task<MqttClientUnsubscribeReasonCode> UnsubscribeAsync(string topic, CancellationToken cancellationToken = default)
        {
            MqttUnsubscribe unsubscribe = new(topic);

            var unsuback = await UnsubscribeAsync(unsubscribe, cancellationToken);

            if (unsuback.Items.Count != 1)
            {
                throw new InvalidOperationException("IoT Hub returned a suback with an unexpected number of unsubscriptions granted");
            }

            return unsuback.Items.First().ReasonCode;
        }

        /// <summary>
        /// Unsubscribe from one or more custom topics.
        /// </summary>
        /// <param name="unsubscribe">
        /// The unsubscribe to send. Its topic filters must be exactly as they were subscribed to (including any
        /// <see cref="IConnectionClient.DeviceIdPlaceholder"/>). Any placeholder is replaced with this device's current ID
        /// when it is sent.
        /// </param>
        /// <param name="cancellationToken">
        /// The cancellation token. This also bounds how long this method waits for a lost connection to be re-established,
        /// and for any subscribe or unsubscribe that is already in progress on this client to finish.
        /// </param>
        /// <returns>
        /// The UNSUBACK, whatever its reason codes. Its topic filters are the ones that were sent, so any placeholder in
        /// them has been replaced.
        /// </returns>
        /// <remarks>
        /// <para>How this method behaves in exceptional cases:</para>
        /// <list type="bullet">
        /// <item><description>
        /// <b>A temporary disconnection.</b> If this device is not connected to IoT hub when the UNSUBSCRIBE is about to be
        /// sent (for example, because the connection dropped and is being re-established, or because the device is being
        /// re-provisioned), this method waits until the connection client has re-established this device's presence on IoT
        /// hub, then sends the UNSUBSCRIBE. Any <see cref="IConnectionClient.DeviceIdPlaceholder"/> is replaced with the
        /// device ID at that time. The topics being unsubscribed from are not re-subscribed to upon that reconnection, so
        /// unless IoT hub resumed the previous MQTT session (which still holds them), they stop being tracked as subscribed
        /// (see <see cref="GetSubscribedTopics"/>) whatever the outcome of this method. If the connection drops after the UNSUBSCRIBE was sent but before its UNSUBACK arrived, the
        /// UNSUBSCRIBE is re-sent after reconnection, including after re-provisioning.
        /// </description></item>
        /// <item><description>
        /// <b>A fatal disconnection.</b> If the connection client hits a fault that it will not recover from (which it
        /// reports through <see cref="AbstractConnectionClient.ConnectionFaultedAsync"/>) while this method waits for the
        /// connection, this method stops waiting. It throws an <see cref="OperationCanceledException"/> whose
        /// <see cref="Exception.InnerException"/> is the <see cref="DeviceException"/> that describes the fault. Calls made
        /// after such a fault fail without waiting, until the application connects the connection client again.
        /// </description></item>
        /// <item><description>
        /// <b>An UNSUBACK with a failure reason code.</b> The UNSUBACK is returned as-is. This method does not throw, and
        /// the UNSUBSCRIBE is not retried. Check the reason code of each item in <see cref="MqttUnsubscribeAck.Items"/> to
        /// find out which topics IoT hub unsubscribed this device from. Topics whose reason code is
        /// <see cref="MqttClientUnsubscribeReasonCode.Success"/> or
        /// <see cref="MqttClientUnsubscribeReasonCode.NoSubscriptionExisted"/> stop being tracked as subscribed, along with
        /// any other tracked topic that is the same topic filter once its <see cref="IConnectionClient.DeviceIdPlaceholder"/>
        /// is replaced (for example, both "foo/{deviceId}" and "foo/" followed by this device's ID), since IoT hub holds a
        /// single subscription for them. Any other
        /// topic stays tracked, so it keeps being delivered and is re-subscribed to when the connection is re-established.
        /// </description></item>
        /// <item><description>
        /// <b>A deliberate disconnection by the application.</b> If <see cref="AbstractConnectionClient.DisconnectAsync"/>
        /// has been called before this method sends the UNSUBSCRIBE (including while this method waits for an earlier
        /// subscribe or unsubscribe on this client to finish), this method throws a <see cref="NotSupportedException"/>
        /// without sending anything, and the topics stay tracked as subscribed. If the application has connected the
        /// connection client again by then, this method instead throws an <see cref="OperationCanceledException"/>
        /// without sending anything, rather than changing the subscriptions of the new connection. If it is called while the UNSUBSCRIBE is
        /// awaiting its UNSUBACK, or while this method waits for a lost connection to be re-established, this method
        /// throws an <see cref="OperationCanceledException"/>.
        /// </description></item>
        /// </list>
        /// </remarks>
        /// <exception cref="NotSupportedException">
        /// Thrown if the connection client is disconnected and is not trying to reconnect, for example because
        /// <see cref="AbstractConnectionClient.DisconnectAsync"/> was called.
        /// </exception>
        /// <exception cref="MqttClientNotConnectedException">
        /// Thrown if <see cref="AbstractConnectionClient.DisconnectAsync"/> is called just as this operation finds the
        /// connection gone, before it has started waiting for the connection to be re-established.
        /// </exception>
        /// <exception cref="OperationCanceledException">
        /// Thrown if <paramref name="cancellationToken"/> is canceled, the application deliberately disconnects, or the
        /// connection client hits a fault that it will not recover from while this operation waits for the connection. In the latter case, the
        /// <see cref="Exception.InnerException"/> is the <see cref="DeviceException"/> describing that fault.
        /// </exception>
        /// <exception cref="DeviceException">
        /// Thrown if this operation fails for a reason other than an MQTT reason code or a recoverable connection loss.
        /// </exception>
        /// <exception cref="ObjectDisposedException">Thrown if this client has been disposed.</exception>
        public async Task<MqttUnsubscribeAck> UnsubscribeAsync(MqttUnsubscribe unsubscribe, CancellationToken cancellationToken = default)
        {
            ObjectDisposedException.ThrowIf(_isDisposed, this);
            cancellationToken.ThrowIfCancellationRequested();
            EnsureConnected();

            long connectionAbandonedCountWhenQueued = Interlocked.Read(ref _connectionAbandonedCount);
            await _subscriptionOperationLock.WaitAsync(cancellationToken);
            try
            {
                // Keep tracking the topics until the UNSUBACK so publishes the service sends before then are still delivered.
                // Meanwhile, a reconnection must not re-subscribe to them, or this UNSUBSCRIBE could be undone.
                PendingUnsubscribe pendingUnsubscribe = new(unsubscribe.TopicFilters);
                long attemptIdentityGeneration = 0;
                await AdmitSubscriptionOperationAsync(
                    connectionAbandonedCountWhenQueued,
                    () =>
                    {
                        _pendingUnsubscribe = pendingUnsubscribe;
                        attemptIdentityGeneration = _identityGeneration;
                    },
                    cancellationToken);

                MqttUnsubscribeAck? unsuback = null;
                long? attemptGeneration = null;
                try
                {
                    unsuback = await _connection.UnsubscribeAsync(unsubscribe, generation =>
                    {
                        lock (_subscribedCustomTopicsLock)
                        {
                            if (attemptIdentityGeneration != _identityGeneration)
                            {
                                pendingUnsubscribe.WasSkippedByResubscription = false;
                                _pendingUnsubscribe = pendingUnsubscribe;
                            }

                            attemptGeneration = generation;
                            attemptIdentityGeneration = _identityGeneration;
                        }
                    }, cancellationToken);
                }
                finally
                {
                    // Apply the outcome before clearing the pending marker, under the same lock, so that a reconnection
                    // cannot re-subscribe to a topic that this UNSUBSCRIBE removed and then stop tracking it.
                    lock (_subscribedCustomTopicsLock)
                    {
                        UpdateTrackedTopics(() =>
                        {
                            if (attemptIdentityGeneration != _identityGeneration)
                            {
                                return;
                            }

                            // Topics are matched as IoT hub sees them, with any placeholder replaced, since a different
                            // tracked topic may stand for the same subscription.
                            string? deviceId = _connection.GetCurrentConnectionContext()?.DeviceId;

                            // A reconnection without a resumed session that skipped these topics left them unsubscribed on
                            // the service, whatever the outcome of this UNSUBSCRIBE, so stop tracking them.
                            if (pendingUnsubscribe.WasSkippedByResubscription)
                            {
                                StopTrackingTopicsMatching(pendingUnsubscribe.Topics, deviceId);
                            }

                            if (unsuback == null)
                            {
                                return;
                            }

                            // An UNSUBSCRIBE sent on a connection older than the latest fresh session removed subscriptions
                            // from a session that no longer exists, so its results say nothing about the subscriptions that
                            // were re-subscribed to upon that fresh session (for example, one to a topic its sent topic
                            // filters resolved to with a device ID this device has since been re-provisioned away from).
                            if (attemptGeneration < _collectedFreshSessionGeneration)
                            {
                                Trace.TraceWarning("Ignoring the UNSUBACK of a custom topic UNSUBSCRIBE sent on a connection whose session has since been replaced.");
                                return;
                            }

                            HashSet<string> unsubscribedTopics = new(StringComparer.Ordinal);
                            int index = 0;
                            foreach (var unsubackItem in unsuback.Items)
                            {
                                // NoSubscriptionExisted means the service no longer considers this client subscribed, so stop tracking it too
                                if (unsubackItem.ReasonCode == MqttClientUnsubscribeReasonCode.Success || unsubackItem.ReasonCode == MqttClientUnsubscribeReasonCode.NoSubscriptionExisted)
                                {
                                    unsubscribedTopics.Add(GetTrackedTopic(unsubscribe.TopicFilters, unsuback.Items.Count, index, unsubackItem.TopicFilter));
                                    if (!string.IsNullOrEmpty(unsubackItem.TopicFilter))
                                    {
                                        unsubscribedTopics.Add(unsubackItem.TopicFilter);
                                    }
                                }

                                index++;
                            }

                            StopTrackingTopicsMatching(unsubscribedTopics, deviceId);
                        });

                        _pendingUnsubscribe = null;
                    }
                }

                return unsuback;
            }
            finally
            {
                _subscriptionOperationLock.Release();
            }
        }

        // The connection context survives a disconnect, so IsConnectionTargetSet is what says whether the connection client
        // is still connected or reconnecting. Without it, operations after an explicit disconnect would wait indefinitely.
        private void EnsureConnected()
        {
            if (_connection.GetCurrentConnectionContext() == null || !_connection.IsConnectionTargetSet)
            {
                throw new NotSupportedException("Must be connected before calling this method.");
            }
        }

        /// <summary>
        /// Get the topic, as this client tracks it, that the ack item at <paramref name="index"/> answers.
        /// </summary>
        /// <remarks>
        /// The topic in an ack item is the one that was sent, so any <see cref="IConnectionClient.DeviceIdPlaceholder"/> in
        /// the requested topic has been replaced in it. MQTT acks answer each topic filter in the order it was requested, so
        /// when the ack has one item per requested topic filter, the requested topic at the same index is the tracked one.
        /// </remarks>
        private static string GetTrackedTopic(IReadOnlyList<string> requestedTopics, int ackItemCount, int index, string ackedTopic)
        {
            return requestedTopics.Count == ackItemCount ? requestedTopics[index] : ackedTopic;
        }

        private static bool IsGranted(MqttClientSubscribeReasonCode reasonCode)
        {
            return reasonCode == MqttClientSubscribeReasonCode.GrantedQoS0
                || reasonCode == MqttClientSubscribeReasonCode.GrantedQoS1
                || reasonCode == MqttClientSubscribeReasonCode.GrantedQoS2;
        }

        // Waits for any re-subscription upon reconnecting that is in flight to be acknowledged, so that it cannot reach IoT
        // hub after this operation and undo it, then admits this operation by running admit within UpdateTrackedTopics.
        // Throws if this client was disposed, or the connection client disconnected or gave up on its connection, since
        // this operation was queued.
        private async Task AdmitSubscriptionOperationAsync(long connectionAbandonedCountWhenQueued, Action admit, CancellationToken cancellationToken)
        {
            while (true)
            {
                Task presenceSubscribesSettled;
                lock (_subscribedCustomTopicsLock)
                {
                    // This client may have been disposed, or the connection client disconnected, while waiting for a prior operation to finish
                    ObjectDisposedException.ThrowIf(_isDisposed, this);
                    EnsureConnected();

                    // An operation queued for a connection that the application has since disconnected (and possibly
                    // reconnected) must not change the subscriptions of a later connection.
                    if (Interlocked.Read(ref _connectionAbandonedCount) != connectionAbandonedCountWhenQueued)
                    {
                        // Like operations that were waiting for the connection, carry the fault (if any) that ended it
                        throw new OperationCanceledException(
                            "The connection client was disconnected, or gave up on its connection, while this operation was queued.",
                            _lastConnectionAbandonedReason?.InnerException);
                    }

                    if (_inFlightPresenceSubscribes.Count == 0)
                    {
                        UpdateTrackedTopics(admit);
                        return;
                    }

                    presenceSubscribesSettled = _presenceSubscribesSettled.Task;
                }

                await presenceSubscribesSettled.WaitAsync(cancellationToken);
            }
        }

        private void HandleConnectionAbandoned(Exception reason)
        {
            _lastConnectionAbandonedReason = reason;
            Interlocked.Increment(ref _connectionAbandonedCount);
        }

        private static TaskCompletionSource CreateCompletedSource()
        {
            TaskCompletionSource source = new(TaskCreationOptions.RunContinuationsAsynchronously);
            source.SetResult();
            return source;
        }

        // Must be called under _subscribedCustomTopicsLock, from within UpdateTrackedTopics
        private TrackedTopic GetOrAddTrackedTopic(string topic, MqttQualityOfServiceLevel qos)
        {
            if (!_trackedTopics.TryGetValue(topic, out TrackedTopic? trackedTopic))
            {
                trackedTopic = new TrackedTopic { Qos = qos, RequestedQos = qos };
                _trackedTopics.Add(topic, trackedTopic);
                _trackedTopicOrder.Add(topic);
            }

            return trackedTopic;
        }

        // Must be called under _subscribedCustomTopicsLock, from within UpdateTrackedTopics
        private void SettlePendingSubscribes(MqttSubscribe subscribe)
        {
            foreach (var topicFilter in subscribe.TopicFilters)
            {
                if (_trackedTopics.TryGetValue(topicFilter.Topic, out TrackedTopic? trackedTopic) && trackedTopic.PendingSubscribes > 0)
                {
                    trackedTopic.PendingSubscribes--;
                }
            }
        }

        // Must be called under _subscribedCustomTopicsLock, from within UpdateTrackedTopics. Stops tracking as subscribed
        // every topic that is, or resolves with this device's ID to the same topic filter as, one of the given topics.
        private void StopTrackingTopicsMatching(IEnumerable<string> topics, string? deviceId)
        {
            foreach (string topic in topics)
            {
                string resolvedTopic = ResolveTopic(topic, deviceId);
                foreach (var trackedTopic in _trackedTopics)
                {
                    if (trackedTopic.Key == topic || ResolveTopic(trackedTopic.Key, deviceId) == resolvedTopic)
                    {
                        trackedTopic.Value.IsConfirmed = false;
                    }
                }
            }
        }

        // Must be called under _subscribedCustomTopicsLock
        private bool IsPendingUnsubscribe(string topic, string? deviceId)
        {
            if (_pendingUnsubscribe == null)
            {
                return false;
            }

            if (_pendingUnsubscribe.Topics.Contains(topic))
            {
                return true;
            }

            string resolvedTopic = ResolveTopic(topic, deviceId);
            return _pendingUnsubscribe.Topics.Any(pendingTopic => ResolveTopic(pendingTopic, deviceId) == resolvedTopic);
        }

        private static string ResolveTopic(string topic, string? deviceId)
        {
            return deviceId == null
                ? topic
                : topic.Replace(IConnectionClient.DeviceIdPlaceholder, deviceId, StringComparison.Ordinal);
        }

        private void UpdateTrackedTopics(Action update)
        {
            lock (_subscribedCustomTopicsLock)
            {
                // An operation that was already in flight when this client was disposed must not repopulate the tracked topics
                if (_isDisposed)
                {
                    return;
                }

                update();

                // Forget topics that are neither subscribed to nor being subscribed to
                for (int i = 0; i < _trackedTopicOrder.Count;)
                {
                    if (_trackedTopics[_trackedTopicOrder[i]].IsTracked)
                    {
                        i++;
                    }
                    else
                    {
                        _trackedTopics.Remove(_trackedTopicOrder[i]);
                        _trackedTopicOrder.RemoveAt(i);
                    }
                }

                _subscribedCustomTopics = _trackedTopicOrder.ToImmutableList();
                UpdateReceiveMatchingTopics();
            }
        }

        // Must be called under _subscribedCustomTopicsLock.
        private void UpdateReceiveMatchingTopics()
        {
            _receiveMatchingTopics = _trackedTopicOrder
                .Concat(_inFlightPresenceSubscribes
                    .Where(entry => entry.Value.IdentityGeneration == _identityGeneration)
                    .SelectMany(entry => entry.Key.Select(filter => filter.Topic)))
                .Distinct(StringComparer.Ordinal)
                .ToImmutableList();
        }

        private void HandleHubIdentityChanged()
        {
            lock (_subscribedCustomTopicsLock)
            {
                _identityGeneration++;
                _sessionNumber++;
                _pendingUnsubscribe = null;
                UpdateReceiveMatchingTopics();
            }
        }

        // Must be called under _subscribedCustomTopicsLock
        private void SettlePresenceSubscribe(IReadOnlyList<MqttTopicFilter> topicFilters, out long[]? grantVersions, out long? freshSessionGeneration, out long sessionNumber, out long identityGeneration)
        {
            if (!_inFlightPresenceSubscribes.Remove(topicFilters, out var presenceSubscribe))
            {
                grantVersions = null;
                freshSessionGeneration = null;
                sessionNumber = 0;
                identityGeneration = 0;
                return;
            }

            (grantVersions, freshSessionGeneration, sessionNumber, identityGeneration) = presenceSubscribe;

            if (_inFlightPresenceSubscribes.Count == 0)
            {
                _presenceSubscribesSettled.TrySetResult();
            }
        }

        IReadOnlyList<MqttTopicFilter> IDevicePresenceSubscriptionSource.GetDevicePresenceTopicFilters(bool isSessionPresent)
        {
            lock (_subscribedCustomTopicsLock)
            {
                if (_isDisposed)
                {
                    return Array.Empty<MqttTopicFilter>();
                }

                if (!isSessionPresent)
                {
                    _sessionNumber++;
                }

                long? freshSessionGeneration = isSessionPresent ? null : _connection.ConnectionGeneration;
                if (freshSessionGeneration is long collected && !(collected <= _collectedFreshSessionGeneration))
                {
                    _collectedFreshSessionGeneration = collected;
                }

                string? deviceId = _connection.GetCurrentConnectionContext()?.DeviceId;
                List<string> topics = new();
                foreach (string topic in _trackedTopicOrder)
                {
                    if (IsPendingUnsubscribe(topic, deviceId))
                    {
                        // A resumed session still holds this subscription, so only the UNSUBACK may stop it being tracked.
                        if (!isSessionPresent)
                        {
                            _pendingUnsubscribe!.WasSkippedByResubscription = true;
                        }

                        continue;
                    }

                    topics.Add(topic);
                }

                // A topic whose SUBSCRIBE is in flight is re-subscribed to with the QoS it requests, since that SUBSCRIBE
                // may have been lost with the connection. Topics that resolve to the same topic filter are one subscription
                // on IoT hub, so all of them are re-subscribed to with the QoS of whichever was most recently subscribed to.
                Dictionary<string, (long Version, MqttQualityOfServiceLevel Qos)> latestByResolvedTopic = new(StringComparer.Ordinal);
                foreach (string topic in topics)
                {
                    TrackedTopic trackedTopic = _trackedTopics[topic];
                    (long Version, MqttQualityOfServiceLevel Qos) latest = trackedTopic.PendingSubscribes > 0
                        ? (trackedTopic.RequestVersion, trackedTopic.RequestedQos)
                        : (trackedTopic.GrantVersion, trackedTopic.Qos);
                    string resolvedTopic = ResolveTopic(topic, deviceId);
                    if (!latestByResolvedTopic.TryGetValue(resolvedTopic, out var current) || latest.Version > current.Version)
                    {
                        latestByResolvedTopic[resolvedTopic] = latest;
                    }
                }

                List<MqttTopicFilter> topicFilters = new(topics.Count);
                List<long> grantVersions = new(topics.Count);
                foreach (string topic in topics)
                {
                    topicFilters.Add(new MqttTopicFilter(topic, latestByResolvedTopic[ResolveTopic(topic, deviceId)].Qos));
                    grantVersions.Add(_trackedTopics[topic].GrantVersion);
                }

                if (topicFilters.Count > 0)
                {
                    // Subscribe and unsubscribe operations wait until this is acknowledged (or abandoned)
                    if (_inFlightPresenceSubscribes.Count == 0)
                    {
                        _presenceSubscribesSettled = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
                    }

                    _inFlightPresenceSubscribes[topicFilters] = (grantVersions.ToArray(), freshSessionGeneration, _sessionNumber, _identityGeneration);
                    UpdateReceiveMatchingTopics();
                }

                return topicFilters;
            }
        }

        void IDevicePresenceSubscriptionSource.OnDevicePresenceSubscribeCompleted(IReadOnlyList<MqttTopicFilter> topicFilters, IReadOnlyList<MqttSubscribeAckItem?> results, bool isSessionPresent)
        {
            lock (_subscribedCustomTopicsLock)
            {
                SettlePresenceSubscribe(topicFilters, out long[]? grantVersions, out long? freshSessionGeneration, out long sessionNumber, out long identityGeneration);
                if (grantVersions == null)
                {
                    // Not collected by this client, or this client has since been disposed
                    return;
                }

                if (identityGeneration != _identityGeneration)
                {
                    UpdateReceiveMatchingTopics();
                    return;
                }

                UpdateTrackedTopics(() =>
                {
                    for (int i = 0; i < topicFilters.Count && i < results.Count; i++)
                    {
                        // Not acknowledged, so left as if this re-subscription had been abandoned
                        if (results[i] is not MqttSubscribeAckItem result)
                        {
                            continue;
                        }

                        string topic = topicFilters[i].Topic;
                        _trackedTopics.TryGetValue(topic, out TrackedTopic? trackedTopic);

                        // A subscribe to this topic that was granted after this re-subscription was collected is newer, so
                        // this result must not change the topic's tracking.
                        bool isSuperseded = trackedTopic != null && trackedTopic.GrantVersion != grantVersions[i];

                        if (IsGranted(result.ReasonCode))
                        {
                            if (!isSuperseded)
                            {
                                // Recorded independently of any subscribe to this topic still in flight, which then stays
                                // tracked even if that subscribe fails.
                                trackedTopic ??= GetOrAddTrackedTopic(topic, topicFilters[i].QualityOfServiceLevel);
                                trackedTopic.IsConfirmed = true;
                                trackedTopic.Qos = topicFilters[i].QualityOfServiceLevel;
                                trackedTopic.ConfirmedSessionNumber = sessionNumber;
                            }

                            SettleFreshSession(trackedTopic, freshSessionGeneration);
                            continue;
                        }

                        SettleFreshSession(trackedTopic, freshSessionGeneration);

                        // A rejected replacement SUBSCRIBE does not remove the subscription a resumed session still holds,
                        // so keep tracking the topic to keep delivering and acknowledging its messages. A subscription
                        // granted by an earlier session (for example, one whose own re-subscription was abandoned before
                        // that session was replaced) is not held by the resumed session, though.
                        if (isSessionPresent && trackedTopic?.IsConfirmed == true && trackedTopic.ConfirmedSessionNumber == sessionNumber)
                        {
                            Trace.TraceWarning("IoT hub rejected re-subscribing to custom topic {0} upon reconnecting with reason code {1}. The resumed session's existing subscription to it is kept.", topic, result.ReasonCode);
                            continue;
                        }

                        if (trackedTopic == null)
                        {
                            Trace.TraceWarning("IoT hub rejected re-subscribing to custom topic {0} upon reconnecting with reason code {1}. It is no longer subscribed to.", topic, result.ReasonCode);
                            continue;
                        }

                        if (isSuperseded)
                        {
                            Trace.TraceWarning("IoT hub rejected re-subscribing to custom topic {0} upon reconnecting with reason code {1}. A later subscribe to it was already granted, so it stays subscribed to.", topic, result.ReasonCode);
                            continue;
                        }

                        Trace.TraceWarning("IoT hub rejected re-subscribing to custom topic {0} upon reconnecting with reason code {1}. It is no longer subscribed to unless a subscribe to it in flight is granted.", topic, result.ReasonCode);
                        trackedTopic.IsConfirmed = false;
                    }
                });
            }
        }

        void IDevicePresenceSubscriptionSource.OnDevicePresenceSubscribeAbandoned(IReadOnlyList<MqttTopicFilter> topicFilters)
        {
            lock (_subscribedCustomTopicsLock)
            {
                SettlePresenceSubscribe(topicFilters, out _, out _, out _, out _);
                UpdateReceiveMatchingTopics();
            }
        }

        // Must be called under _subscribedCustomTopicsLock, from within UpdateTrackedTopics. Records that the result of
        // re-subscribing to a topic upon the fresh session of the given connection generation has been applied.
        private static void SettleFreshSession(TrackedTopic? trackedTopic, long? freshSessionGeneration)
        {
            if (trackedTopic != null && freshSessionGeneration is long settled && !(settled <= trackedTopic.SettledFreshSessionGeneration))
            {
                trackedTopic.SettledFreshSessionGeneration = settled;
            }
        }

        // The subscription state of a topic this client tracks. Guarded by _subscribedCustomTopicsLock.
        private sealed class TrackedTopic
        {
            // The number of subscribe operations to this topic in flight
            public int PendingSubscribes { get; set; }

            // Whether IoT hub has granted a subscription to this topic that has not been removed since
            public bool IsConfirmed { get; set; }

            // The QoS that IoT hub most recently granted this topic with, or that it was first requested with
            public MqttQualityOfServiceLevel Qos { get; set; }

            // The QoS that the latest subscribe operation to this topic requested
            public MqttQualityOfServiceLevel RequestedQos { get; set; }

            // Increases every time a subscribe operation to this topic is granted
            public long GrantVersion { get; set; }

            // Increases every time a subscribe operation to this topic is admitted
            public long RequestVersion { get; set; }

            // The session number (see _sessionNumber) of the session that most recently granted this topic, if known
            public long? ConfirmedSessionNumber { get; set; }

            // The connection generation of the latest fresh session upon which the result of re-subscribing to this topic
            // has been applied
            public long? SettledFreshSessionGeneration { get; set; }

            public bool IsTracked => PendingSubscribes > 0 || IsConfirmed;
        }

        // The topics of the unsubscribe currently in flight, and whether a reconnection has skipped re-subscribing to them
        private sealed class PendingUnsubscribe
        {
            public PendingUnsubscribe(IEnumerable<string> topics)
            {
                Topics = new HashSet<string>(topics, StringComparer.Ordinal);
            }

            public HashSet<string> Topics { get; }

            // Guarded by _subscribedCustomTopicsLock
            public bool WasSkippedByResubscription { get; set; }
        }

        /// <summary>
        /// Releases the unmanaged resources used by this client and optionally disposes of the managed resources.
        /// </summary>
        /// <param name="disposing">true to release both managed and unmanaged resources; false to releases only unmanaged resources.</param>
        /// <remarks>
        /// Safe to call multiple times and concurrently with other operations on this client, including from a
        /// <see cref="CustomTopicPublishReceivedAsync"/> handler of this or another client. Once this returns, no new
        /// <see cref="CustomTopicPublishReceivedAsync"/> invocations will start, but invocations already in progress are not
        /// waited on beyond their synchronous part. When called from the synchronous part of a handler, this does not wait
        /// for handlers that were already starting to return from theirs, so one of those may then still start. Subscribe/unsubscribe operations already in flight will complete, but will no longer update
        /// <see cref="GetSubscribedTopics"/>. When <paramref name="disposing"/> is false, the connection client stays open,
        /// so received publishes this client had not finished delivering are acknowledged without being delivered (once
        /// any handler already running on them finishes) rather than being left unacknowledged. When it is true, they are
        /// not acknowledged. See <see cref="CustomTopicPublishReceivedAsync"/>.
        /// </remarks>
        public void Dispose(bool disposing)
        {
            lock (_callbackAdmissionLock)
            {
                bool wasDisposed;
                lock (_subscribedCustomTopicsLock)
                {
                    wasDisposed = _isDisposed;
                    if (!wasDisposed)
                    {
                        // Mark disposed before touching the connection so the publish received handler stops delivering to
                        // the user (and stops acknowledging on a connection that is about to be disposed)
                        _isConnectionDisposed = disposing;
                        _isDisposed = true;
                        _trackedTopics.Clear();
                        _trackedTopicOrder.Clear();
                        _subscribedCustomTopics = ImmutableList<string>.Empty;
                        _receiveMatchingTopics = ImmutableList<string>.Empty;

                        // Operations waiting on a re-subscription fail as disposed rather than wait for it
                        _inFlightPresenceSubscribes.Clear();
                        _presenceSubscribesSettled.TrySetResult();
                    }
                }

                // Handlers admitted before disposal may still be about to start. Waiting releases the lock meanwhile, so
                // they can finish being admitted. Not waited for from within a handler, which may itself be one of them.
                if (t_publishHandlerDepth == 0)
                {
                    while (_admittedPublishHandlerCount > 0)
                    {
                        Monitor.Wait(_callbackAdmissionLock);
                    }
                }

                if (wasDisposed)
                {
                    return;
                }
            }

            (_connection as AbstractConnectionClient)?.RemoveDevicePresenceSubscriptionSource(this);
            _connection.PublishReceivedAsync -= HandleReceivedMqttPublish;
            _connection.ConnectionAbandoned -= HandleConnectionAbandoned;
            _connection.HubIdentityChanged -= HandleHubIdentityChanged;

            if (disposing)
            {
                _connection.Dispose();
            }
        }

        /// <summary>
        /// Releases the unmanaged resources and disposes of the managed resources used by this client 
        /// </summary>
        /// <remarks>
        /// See <see cref="Dispose(bool)"/> for the guarantees this provides relative to concurrent operations.
        /// </remarks>
        public void Dispose()
        {
            Dispose(true);
            GC.SuppressFinalize(this);
        }

        private Task HandleReceivedMqttPublish(MqttPublishReceivedEventArgs args)
        {
            // The connection may still be mid-dispatch of a publish when this client is disposed
            if (_isDisposed)
            {
                return Task.CompletedTask;
            }

            // Subscribed topics may hold the device ID placeholder, which must be matched using this device's current ID
            string? deviceId = _connection.GetCurrentConnectionContext()?.DeviceId;

            // Need matching logic since subscribed topics may include wildcard but the actual sent publish will expand from that wildcard
            // Enumerating the immutable snapshot is safe even if a subscribe/unsubscribe replaces the list concurrently
            foreach (string subscribedCustomTopic in _receiveMatchingTopics)
            {
                string subscribedCustomTopicFilter = subscribedCustomTopic;
                if (subscribedCustomTopic.Contains(IConnectionClient.DeviceIdPlaceholder, StringComparison.Ordinal))
                {
                    if (deviceId == null)
                    {
                        continue;
                    }

                    subscribedCustomTopicFilter = subscribedCustomTopic.Replace(IConnectionClient.DeviceIdPlaceholder, deviceId, StringComparison.Ordinal);
                }

                // Overlapping subscriptions (for example, through wildcards) can match one publish more than once, but the
                // publish is still only exposed to the user once
                if (DoesTopicMatchFilter(args.Publish.Topic, subscribedCustomTopicFilter))
                {
                    if (!_customTopicPublishReceived.HasHandlers)
                    {
                        Trace.TraceError("Received a publish on a custom topic, but user did not setup CustomTopicPublishReceivedAsync to receive it. The publish will be acknowledged and will not be re-delivered.");
                        return Task.CompletedTask;
                    }

                    // Not awaited: the underlying MQTT client reports a lost connection, and so reconnects, only once received
                    // publish handlers return, so a handler waiting here for a reconnection would wait forever. Acknowledged
                    // by the connection layer only once delivered.
                    QueuedPublishDelivery? evicted = null;
                    lock (_publishDeliveryLock)
                    {
                        long? connectionGeneration = _connection.ConnectionGeneration;
                        if (_queuedPublishDeliveryCount >= MaxQueuedPublishDeliveries)
                        {
                            // IoT hub does not hold back QoS 0 publishes for a slow receiver, so bound the queue by dropping
                            // them.
                            if (args.Publish.QualityOfServiceLevel == MqttQualityOfServiceLevel.AtMostOnce)
                            {
                                Trace.TraceWarning("Dropped a QoS 0 publish on custom topic {0} because {1} publishes are already queued for delivery to CustomTopicPublishReceivedAsync.", args.Publish.Topic, MaxQueuedPublishDeliveries);
                                return Task.CompletedTask;
                            }

                            // QoS 1 publishes are bounded on each connection by IoT hub's limit on unacknowledged publishes.
                            // Across connections, make room by evicting one received on an earlier connection, which can no
                            // longer be acknowledged, and which IoT hub delivers again if it resumes the session.
                            for (LinkedListNode<QueuedPublishDelivery>? node = _queuedPublishDeliveries.First; node != null; node = node.Next)
                            {
                                if (node.Value.Args.Publish.QualityOfServiceLevel != MqttQualityOfServiceLevel.AtMostOnce
                                    && node.Value.ConnectionGeneration < connectionGeneration)
                                {
                                    evicted = node.Value;
                                    _queuedPublishDeliveries.Remove(node);
                                    _queuedPublishDeliveryCount--;
                                    Trace.TraceWarning("Dropped a QoS 1 publish on custom topic {0} that was received on a connection that has since been lost, because {1} publishes are already queued for delivery to CustomTopicPublishReceivedAsync. IoT hub delivers it again if it resumed the session.", evicted.Args.Publish.Topic, MaxQueuedPublishDeliveries);
                                    break;
                                }
                            }
                        }

                        _queuedPublishDeliveryCount++;
                        _queuedPublishDeliveries.AddLast(new QueuedPublishDelivery(args, args.DeferAcknowledgement(), connectionGeneration));
                        if (!_isDeliveringPublishes)
                        {
                            _isDeliveringPublishes = true;
                            _ = Task.Run(DeliverQueuedPublishesAsync);
                        }
                    }

                    // Releases this client's hold on the acknowledgement, which does nothing on the connection that was
                    // lost, but lets the connection layer forget it.
                    _ = evicted?.AcknowledgeAsync();

                    // Don't execute message received callback again even if that same message satisfies multiple topic strings
                    break;
                }
            }

            return Task.CompletedTask;
        }

        // Delivers the queued publishes one at a time, in the order they were received, off the underlying MQTT client's
        // receive path, until the queue is empty. Never faults.
        private async Task DeliverQueuedPublishesAsync()
        {
            while (true)
            {
                QueuedPublishDelivery delivery;
                lock (_publishDeliveryLock)
                {
                    if (_queuedPublishDeliveries.First == null)
                    {
                        _isDeliveringPublishes = false;
                        return;
                    }

                    delivery = _queuedPublishDeliveries.First.Value;
                    _queuedPublishDeliveries.RemoveFirst();
                }

                await DeliverPublishAsync(delivery.Args, delivery.AcknowledgeAsync);
            }
        }

        // Delivers a publish to the handlers, then releases its acknowledgement. Skipped once this client is disposed, and
        // then acknowledged only if the connection was not disposed with it. Never faults.
        private async Task DeliverPublishAsync(MqttPublishReceivedEventArgs args, Func<Task> acknowledgeAsync)
        {
            try
            {
                try
                {
                    // Each handler is admitted to start only while this client is not disposed (see InvokePublishHandlerUnlessDisposedAsync)
                    await Task.Run(() => _isDisposed ? Task.CompletedTask : _customTopicPublishReceived.InvokeAsync(args, InvokePublishHandlerUnlessDisposedAsync));
                }
                catch (Exception e)
                {
                    Trace.TraceError("A custom topic publish handler threw an exception. {0}", e);
                }

                // The user's handlers may have run long enough for this client (and possibly the connection) to be disposed
                if (_isDisposed)
                {
                    if (_isConnectionDisposed)
                    {
                        Trace.TraceWarning("Did not acknowledge a custom topic publish because the custom topics client was disposed. IoT hub delivers it again on a later connection.");
                        return;
                    }

                    // The connection stays open, so release the acknowledgement rather than leave the publish occupying
                    // IoT hub's window of unacknowledged publishes for the rest of the connection.
                    Trace.TraceWarning("Acknowledged a custom topic publish that may not have been delivered to every handler because the custom topics client was disposed.");
                }

                // Acknowledged even if a handler threw: a device cannot reject a publish over MQTT, so withholding the
                // acknowledgement would only make IoT hub deliver it again.
                await acknowledgeAsync();
            }
            catch (Exception e)
            {
                Trace.TraceError("Failed to acknowledge a custom topic publish. {0}", e);
            }
            finally
            {
                lock (_publishDeliveryLock)
                {
                    _queuedPublishDeliveryCount--;
                }
            }
        }

        private Task InvokePublishHandlerUnlessDisposedAsync(Func<Task> handler)
        {
            // Later handlers may start after an await, so admit each one under the disposal lock. The handler itself runs
            // outside it, and disposal waits for admitted handlers to return from their synchronous part instead.
            lock (_callbackAdmissionLock)
            {
                if (_isDisposed)
                {
                    return Task.CompletedTask;
                }

                _admittedPublishHandlerCount++;
            }

            t_publishHandlerDepth++;
            try
            {
                return handler();
            }
            finally
            {
                t_publishHandlerDepth--;
                lock (_callbackAdmissionLock)
                {
                    if (--_admittedPublishHandlerCount == 0)
                    {
                        Monitor.PulseAll(_callbackAdmissionLock);
                    }
                }
            }
        }

        // A received publish waiting to be delivered, with the hold on its acknowledgement and the generation of the
        // connection it was received on
        private sealed record QueuedPublishDelivery(MqttPublishReceivedEventArgs Args, Func<Task> AcknowledgeAsync, long? ConnectionGeneration);

        /// <summary>
        /// Checks if the given topic matches the given filter (including accounting for wildcard characters)
        /// </summary>
        private static bool DoesTopicMatchFilter(string topic, string filter)
        {
            return MqttTopicFilterComparer.Compare(topic, filter) == MqttTopicFilterCompareResult.IsMatch;
        }
    }
}
