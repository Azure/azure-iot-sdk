// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Authentication;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Mqtt;
using Microsoft.Azure.Iot.Device.Provisioning.Models;

namespace Microsoft.Azure.Iot.Device.UnitTests
{
    /// <summary>
    /// A lightweight fake connection client used to unit test the various feature clients (telemetry, twin, direct
    /// methods) in isolation from the real connection/MQTT layers.
    /// </summary>
    /// <remarks>
    /// It implements both the MQTTv5 and unified <c>IConnectionClient</c> interfaces (which are structurally identical) so
    /// that a single instance can be handed to feature clients from either namespace. Tests control what the "service"
    /// does by inspecting <see cref="PublishedMessages"/>, wiring <see cref="OnPublish"/>, and injecting inbound traffic
    /// with <see cref="SimulateReceiveAsync"/>.
    /// </remarks>
    internal sealed class MockFeatureConnectionClient
        : global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient,
          global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient
    {
        public event Func<MqttPublishReceivedEventArgs, Task>? PublishReceivedAsync;

        /// <summary>The context returned to feature clients. Null simulates a client that has never connected.</summary>
        public ConnectionContext? CurrentConnectionContext { get; set; }

        /// <summary>Whether the connection client is connected or reconnecting. False simulates an explicit disconnect.</summary>
        public bool IsConnectionTargetSet { get; set; } = true;

        /// <summary>The connection correlation ID returned to feature clients. Null simulates a connection client that does not expose it.</summary>
        public Guid? ConnectionCorrelationId { get; set; }

        Guid? global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.ConnectionCorrelationId => ConnectionCorrelationId;

        Guid? global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.ConnectionCorrelationId => ConnectionCorrelationId;

        /// <summary>Whether twin clients process desired patches and get the desired properties upon connecting. False simulates pull mode.</summary>
        public bool IsDesiredUpdatesEnabled { get; set; } = true;

        bool global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.IsDesiredUpdatesEnabled => IsDesiredUpdatesEnabled;

        bool global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.IsDesiredUpdatesEnabled => IsDesiredUpdatesEnabled;

        /// <summary>How many times feature clients asked to recheck the device-bound subscription after a response timed out.</summary>
        public int DeviceSubscriptionRecheckCount => Volatile.Read(ref _deviceSubscriptionRecheckCount);

        private int _deviceSubscriptionRecheckCount;

        Task global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.RecheckDeviceSubscriptionAsync(CancellationToken cancellationToken) => RecheckDeviceSubscription();

        Task global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.RecheckDeviceSubscriptionAsync(CancellationToken cancellationToken) => RecheckDeviceSubscription();

        private Task RecheckDeviceSubscription()
        {
            Interlocked.Increment(ref _deviceSubscriptionRecheckCount);
            return Task.CompletedTask;
        }

        public event Action? ConnectionLost;

        event Action? global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.ConnectionLost
        {
            add => ConnectionLost += value;
            remove => ConnectionLost -= value;
        }

        event Action? global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.ConnectionLost
        {
            add => ConnectionLost += value;
            remove => ConnectionLost -= value;
        }

        /// <summary>Notify feature clients that the connection to IoT hub was lost.</summary>
        public void SimulateConnectionLost()
        {
            IsDevicePresenceEstablished = false;
            lock (PublishedMessages)
            {
                if (_reconnected.Task.IsCompleted)
                {
                    _reconnected = new(TaskCreationOptions.RunContinuationsAsynchronously);
                }
            }

            ConnectionLost?.Invoke();
        }

        /// <summary>
        /// Simulate the application deliberately disconnecting: like the connection client, publishes that wait for the
        /// connection to come back fail with <see cref="OperationCanceledException"/>.
        /// </summary>
        public void SimulateDeliberateDisconnect()
        {
            IsDevicePresenceEstablished = false;
            TaskCompletionSource reconnected;
            lock (PublishedMessages)
            {
                IsConnectionTargetSet = false;
                reconnected = _reconnected;
                _reconnected = new(TaskCreationOptions.RunContinuationsAsynchronously);
            }

            ConnectionAbandoned?.Invoke(new OperationCanceledException("Deliberately disconnected."));
            reconnected.TrySetException(new OperationCanceledException("Deliberately disconnected."));
        }

        public event Action<Exception>? ConnectionAbandoned;

        event Action<Exception>? global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.ConnectionAbandoned
        {
            add => ConnectionAbandoned += value;
            remove => ConnectionAbandoned -= value;
        }

        event Action<Exception>? global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.ConnectionAbandoned
        {
            add => ConnectionAbandoned += value;
            remove => ConnectionAbandoned -= value;
        }

        // Completed while connected. Like the connection client, publishes made after the connection is lost wait for it.
        private TaskCompletionSource _reconnected = CreateCompletedSource();

        private static TaskCompletionSource CreateCompletedSource()
        {
            TaskCompletionSource source = new(TaskCreationOptions.RunContinuationsAsynchronously);
            source.SetResult();
            return source;
        }

        public event Action? DevicePresenceEstablished;

        /// <summary>Whether the device presence flow completed on the current connection.</summary>
        public bool IsDevicePresenceEstablished { get; set; }

        event Action? global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.DevicePresenceEstablished
        {
            add => DevicePresenceEstablished += value;
            remove => DevicePresenceEstablished -= value;
        }

        event Action? global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.DevicePresenceEstablished
        {
            add => DevicePresenceEstablished += value;
            remove => DevicePresenceEstablished -= value;
        }

        bool global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.IsDevicePresenceEstablished => IsDevicePresenceEstablished;

        bool global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.IsDevicePresenceEstablished => IsDevicePresenceEstablished;

        /// <summary>
        /// Simulate the device presence flow completing on a new connection: like the connection client, publishes held
        /// since the connection was lost are sent on the new connection, and feature clients start their per-connection work.
        /// </summary>
        public Guid SimulateDevicePresenceEstablished(Guid? correlationId = null)
        {
            Guid connectionCorrelationId = correlationId ?? Guid.NewGuid();
            ConnectionCorrelationId = connectionCorrelationId;
            IsConnectionTargetSet = true;
            IsDevicePresenceEstablished = true;
            DevicePresenceEstablished?.Invoke();
            ReleaseHeldPublishes();
            return connectionCorrelationId;
        }

        private void ReleaseHeldPublishes()
        {
            TaskCompletionSource reconnected;
            lock (PublishedMessages)
            {
                reconnected = _reconnected;
            }

            reconnected.TrySetResult();
        }


        public event Action? HubIdentityChanged;

        event Action? global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.HubIdentityChanged
        {
            add => HubIdentityChanged += value;
            remove => HubIdentityChanged -= value;
        }

        event Action? global::Microsoft.Azure.Iot.Device.Unified.Connection.IConnectionClient.HubIdentityChanged
        {
            add => HubIdentityChanged += value;
            remove => HubIdentityChanged -= value;
        }

        /// <summary>Notify feature clients that the device is about to connect as a different IoT hub or device ID.</summary>
        public void SimulateHubIdentityChanged()
        {
            HubIdentityChanged?.Invoke();
        }

        /// <summary>Every publish, subscribe and unsubscribe the feature clients sent, in order.</summary>
        public List<MqttPublish> PublishedMessages { get; } = new();

        /// <summary>The cancellation token passed with each publish in <see cref="PublishedMessages"/>, in the same order.</summary>
        public List<CancellationToken> PublishCancellationTokens { get; } = new();

        public List<MqttSubscribe> SubscribedMessages { get; } = new();

        public List<MqttUnsubscribe> UnsubscribedMessages { get; } = new();

        /// <summary>Optional override for how the "service" answers a publish. Defaults to a successful PUBACK.</summary>
        public Func<MqttPublish, Task<MqttPublishAck>>? OnPublish { get; set; }

        /// <summary>Optional override for how the "service" answers a subscribe. Defaults to granting every topic filter.</summary>
        public Func<MqttSubscribe, Task<MqttSubscribeAck>>? OnSubscribe { get; set; }

        /// <summary>Optional override for how the "service" answers an unsubscribe. Defaults to succeeding for every topic filter.</summary>
        public Func<MqttUnsubscribe, Task<MqttUnsubscribeAck>>? OnUnsubscribe { get; set; }

        /// <summary>
        /// Optional hook run as a publish enters <see cref="PublishAsync"/>, before the connection state is checked. Lets a
        /// test hold a publish that a feature client has handed over but that the connection client has not yet admitted.
        /// </summary>
        public Func<MqttPublish, Task>? BeforePublishAdmitted { get; set; }

        public bool IsDisposed { get; private set; }

        public ConnectionContext? GetCurrentConnectionContext() => CurrentConnectionContext;

        public async Task<MqttPublishAck> PublishAsync(MqttPublish publish, CancellationToken cancellationToken = default)
        {
            if (BeforePublishAdmitted != null)
            {
                await BeforePublishAdmitted.Invoke(publish);
            }

            // Like the connection client, a publish whose token is already canceled is never sent.
            cancellationToken.ThrowIfCancellationRequested();

            Task reconnected;
            lock (PublishedMessages)
            {
                // Like the connection client, a publish made after a deliberate disconnect fails rather than waiting.
                if (!IsConnectionTargetSet)
                {
                    throw new OperationCanceledException("Deliberately disconnected.");
                }

                reconnected = _reconnected.Task;
            }

            await reconnected.WaitAsync(cancellationToken);

            // Like the connection client (whose MQTT client checks the token before sending), a publish canceled while
            // waiting is never sent, even if its cancellation callbacks have not run yet (for example, after CancelAsync).
            cancellationToken.ThrowIfCancellationRequested();

            lock (PublishedMessages)
            {
                // Like the connection client, a publish canceled while it waited for the connection is never sent, even when
                // the reconnect completes before the cancellation callbacks have run.
                cancellationToken.ThrowIfCancellationRequested();
                PublishedMessages.Add(publish);
                PublishCancellationTokens.Add(cancellationToken);
            }

            if (OnPublish != null)
            {
                return await OnPublish.Invoke(publish);
            }

            return new MqttPublishAck() { ReasonCode = MqttPublishAckReasonCode.Success };
        }

        /// <summary>
        /// Wait until at least <paramref name="count"/> publishes were sent, for publishes that feature clients send from a
        /// background thread, and return the publish at index <paramref name="count"/> - 1.
        /// </summary>
        public async Task<MqttPublish> WaitForPublishedMessagesAsync(int count)
        {
            using CancellationTokenSource timeout = new(TimeSpan.FromSeconds(10));
            while (true)
            {
                lock (PublishedMessages)
                {
                    if (PublishedMessages.Count >= count)
                    {
                        return PublishedMessages[count - 1];
                    }
                }

                await Task.Delay(10, timeout.Token);
            }
        }

        public async Task<MqttSubscribeAck> SubscribeAsync(MqttSubscribe subscribe, CancellationToken cancellationToken = default)
        {
            SubscribedMessages.Add(subscribe);

            if (OnSubscribe != null)
            {
                return await OnSubscribe.Invoke(subscribe);
            }

            return MqttObjectHelpers.CreateSuccessfulSuback(subscribe);
        }

        /// <summary>The connection generation reported to feature clients, or null to report none.</summary>
        public long? ConnectionGeneration { get; set; }

        long? global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.ConnectionGeneration => ConnectionGeneration;

        Task<MqttSubscribeAck> global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.SubscribeAsync(MqttSubscribe subscribe, Action<long> onSending, CancellationToken cancellationToken)
        {
            if (ConnectionGeneration is long generation)
            {
                onSending(generation);
            }

            return SubscribeAsync(subscribe, cancellationToken);
        }

        Task<MqttUnsubscribeAck> global::Microsoft.Azure.Iot.Device.MQTTv5.Connection.IConnectionClient.UnsubscribeAsync(MqttUnsubscribe unsubscribe, Action<long> onSending, CancellationToken cancellationToken)
        {
            if (ConnectionGeneration is long generation)
            {
                onSending(generation);
            }

            return UnsubscribeAsync(unsubscribe, cancellationToken);
        }

        public async Task<MqttUnsubscribeAck> UnsubscribeAsync(MqttUnsubscribe unsubscribe, CancellationToken cancellationToken = default)
        {
            UnsubscribedMessages.Add(unsubscribe);

            if (OnUnsubscribe != null)
            {
                return await OnUnsubscribe.Invoke(unsubscribe);
            }

            return MqttObjectHelpers.CreateSuccessfulUnsuback(unsubscribe);
        }

        /// <summary>
        /// Deliver an inbound publish to whatever feature clients have subscribed to this connection. Returns the event
        /// args that were delivered so tests can inspect how the publish was acknowledged.
        /// </summary>
        public async Task<MockMqttPublishReceivedEventArgs> SimulateReceiveAsync(MqttPublish publish)
        {
            MockMqttPublishReceivedEventArgs args = new() { Publish = publish };
            await SimulateReceiveAsync(args);
            return args;
        }

        /// <summary>Deliver the given inbound publish event args to whatever feature clients have subscribed to this connection.</summary>
        public async Task SimulateReceiveAsync(MqttPublishReceivedEventArgs args)
        {
            if (AcknowledgesReceivedPublishes && args.Publish.QualityOfServiceLevel != MqttQualityOfServiceLevel.AtMostOnce)
            {
                args.AcknowledgeOnReceivingConnectionAsync = async () =>
                {
                    try
                    {
                        await args.AcknowledgeAsync(CancellationToken.None);
                    }
                    catch (Exception)
                    {
                        // The connection layer never throws from an acknowledgement
                    }
                };
            }

            try
            {
                if (PublishReceivedAsync != null)
                {
                    await PublishReceivedAsync.Invoke(args);
                }
            }
            finally
            {
                if (AcknowledgesReceivedPublishes)
                {
                    await args.ReleaseAcknowledgementHoldAsync();
                }
            }
        }

        /// <summary>
        /// Whether <see cref="SimulateReceiveAsync(MqttPublishReceivedEventArgs)"/> acknowledges QoS 1 or higher publishes
        /// as the connection layer does: once the receive handlers return and every acknowledgement they deferred is released.
        /// </summary>
        public bool AcknowledgesReceivedPublishes { get; init; }

        public void Dispose()
        {
            IsDisposed = true;
        }

        /// <summary>Build a connection context for the given hub generation.</summary>
        public static ConnectionContext CreateConnectionContext(
            IotHubConnectionType connectionProfile,
            string deviceId = "someDeviceId",
            string iotHubHostName = "someHostName")
        {
#pragma warning disable SYSLIB0026 // Mock certificate; no need to load a real one.
            return new ConnectionContext()
            {
                AuthenticationProvider = new X509AuthenticationProvider(new System.Security.Cryptography.X509Certificates.X509Certificate2(), null),
                DeviceId = deviceId,
                IotHubHostName = iotHubHostName,
                ConnectionProfile = connectionProfile,
            };
#pragma warning restore SYSLIB0026
        }
    }
}
