// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Models.CertificateManagement;
using Microsoft.Azure.Iot.Device.Mqtt;
using System.Diagnostics;
using System.Reflection;
using Microsoft.Azure.Iot.Device.Provisioning.Models;
using ConnectionClientOptions = Microsoft.Azure.Iot.Device.MQTTv5.Models.ConnectionClientOptions;

namespace Microsoft.Azure.Iot.Device.MQTTv5.Connection
{
    public class ConnectionClient : AbstractConnectionClient, IConnectionClient
    {
        /// <summary>
        /// The MQTT 5 protocol version that this SDK implements, sent as the "api-version" key of the CONNECT user name.
        /// </summary>
        // TODO: The service has not decided the protocol 2.0 api-version value yet. This is a tentative value
        internal const string ProtocolApiVersion = "2027-01-01";

        /// <summary>
        /// The smallest Maximum Packet Size that the device may announce in its CONNECT. It holds a full direct method request
        /// and a twin GET response with both sections.
        /// </summary>
        internal const uint MinimumMaximumPacketSize = 160 * 1024;

        private readonly bool _receiveDesiredPropertyUpdates;
        private readonly uint _sessionExpiryInterval;

        // Guards CurrentConnectionCorrelationId, _presenceEstablishedCorrelationId and _subscribeRecheck.
        private readonly object _presenceLock = new();

        /// <summary>
        /// The correlation ID sent in the CONNECT user name of the current (or most recent) connection attempt. A new one is
        /// made for each attempt. IoT hub only uses it to correlate logs, but this SDK also uses it to identify the connection.
        /// </summary>
        internal Guid? CurrentConnectionCorrelationId { get; private set; }

        Guid? IConnectionClient.ConnectionCorrelationId => CurrentConnectionCorrelationId;

        // The connection attempt whose device presence flow completed, if it is still the current one.
        private Guid? _presenceEstablishedCorrelationId;

        // Set when a connection skipped its SUBSCRIBE, so that a twin request timeout on it can check the subscription
        // once (see RecheckDeviceSubscriptionAsync). Cleared once that check starts, or when the connection is replaced.
        private SubscribeRecheck? _subscribeRecheck;

        bool IConnectionClient.IsDesiredUpdatesEnabled => _receiveDesiredPropertyUpdates;

        Task<MqttPublishAck> IConnectionClient.PublishAsync(MqttPublish publish, Action<string> validateTopic, CancellationToken cancellationToken)
            => PublishAsync(publish, validateTopic, cancellationToken);

        long? IConnectionClient.ConnectionGeneration => ManagedMqttConnection.ConnectionGeneration;

        Task<MqttSubscribeAck> IConnectionClient.SubscribeAsync(MqttSubscribe subscribe, Action<long> onSending, CancellationToken cancellationToken)
            => SubscribeAsync(subscribe, onSending, cancellationToken);

        Task<MqttUnsubscribeAck> IConnectionClient.UnsubscribeAsync(MqttUnsubscribe unsubscribe, Action<long> onSending, CancellationToken cancellationToken)
            => UnsubscribeAsync(unsubscribe, onSending, cancellationToken);

        event Action? IConnectionClient.ConnectionLost
        {
            add => HubConnectionLost += value;
            remove => HubConnectionLost -= value;
        }

        private event Action<Exception>? ConnectionAbandoned;

        event Action<Exception>? IConnectionClient.ConnectionAbandoned
        {
            add => ConnectionAbandoned += value;
            remove => ConnectionAbandoned -= value;
        }

        private event Action? HubIdentityChanged;

        event Action? IConnectionClient.HubIdentityChanged
        {
            add => HubIdentityChanged += value;
            remove => HubIdentityChanged -= value;
        }

        /// <summary>
        /// Raised once the device presence flow completes on a connection (the device topic is subscribed, or the SUBSCRIBE
        /// was skipped), before <see cref="AbstractConnectionClient.DevicePresenceFlowCompletedAsync"/>.
        /// </summary>
        internal event Action? DevicePresenceEstablished;

        event Action? IConnectionClient.DevicePresenceEstablished
        {
            add => DevicePresenceEstablished += value;
            remove => DevicePresenceEstablished -= value;
        }

        bool IConnectionClient.IsDevicePresenceEstablished => IsDevicePresenceEstablished;

        internal bool IsDevicePresenceEstablished
        {
            get
            {
                lock (_presenceLock)
                {
                    return _presenceEstablishedCorrelationId != null && _presenceEstablishedCorrelationId == CurrentConnectionCorrelationId;
                }
            }
        }

        Task IConnectionClient.RecheckDeviceSubscriptionAsync(CancellationToken cancellationToken) => RecheckDeviceSubscriptionAsync(cancellationToken);

        public ConnectionClient(ConnectionClientOptions? options = null, ConnectionContext? connectionContext = null)
            : base((options ?? new ConnectionClientOptions()).ToCommonOptions(), connectionContext)
        {
            options ??= new ConnectionClientOptions();
            _receiveDesiredPropertyUpdates = options.ReceiveDesiredPropertyUpdates;
            _sessionExpiryInterval = options.SessionExpiryInterval;
            DeliberatelyDisconnected += () => ConnectionAbandoned?.Invoke(new OperationCanceledException(
                "Operation canceled because the connection client was deliberately disconnected while this operation was waiting for the connection to be re-established."));
            UnrecoverablyFaulted += () => ConnectionAbandoned?.Invoke(CreateUnrecoverablyFaultedException());
            HubConnectionLost += MarkDevicePresenceLost;
        }

        // Keep the session for the interval requested at CONNECT rather than the generic DISCONNECT default.
        internal override uint DefaultDisconnectSessionExpiryInterval => _sessionExpiryInterval;

        internal override void HandleHubIdentityChanged()
        {
            HubIdentityChanged?.Invoke();
        }

        /// <summary>
        /// Forget that the device presence flow completed on the current connection, for example because it was lost.
        /// </summary>
        internal void MarkDevicePresenceLost()
        {
            lock (_presenceLock)
            {
                _presenceEstablishedCorrelationId = null;
                _subscribeRecheck = null;
            }
        }

        public override Task HandleConnectedToHubAsync(MqttClientConnectedEventArgs args)
        {
            Debug.Assert(CurrentConnectionContext != null);

            return AnnounceDevicePresenceAsync(ManagedMqttConnection, CurrentConnectionContext.DeviceId, args, this);
        }

        /// <summary>
        /// Run the device presence flow on the provided connection: subscribe to the device and feature topics unless the
        /// resumed session is known to still hold the subscriptions, then raise <see cref="DevicePresenceEstablished"/> and
        /// <see cref="AbstractConnectionClient.DevicePresenceFlowCompletedAsync"/>. There is no birth message: IoT hub
        /// learns that the device is present from its connect event.
        /// </summary>
        /// <remarks>
        /// The connection and device id are supplied by the caller rather than read from this client's own state so
        /// that the unified connection client can run this same flow on the connection that it owns when it is
        /// connected to an MQTTv5 hub. Likewise, <paramref name="presenceOwner"/> owns the presence subscription state,
        /// feature subscription sources and recovery lifetime.
        /// </remarks>
        internal async Task AnnounceDevicePresenceAsync(MqttConnectionManager connection, string deviceId, MqttClientConnectedEventArgs args, AbstractConnectionClient presenceOwner)
        {
            // The unified client's nested MQTTv5 client runs this flow on its owner's connection and recovery lifetime.
            using CancellationTokenSource presenceCancellation = CancellationTokenSource.CreateLinkedTokenSource(
                connection.ConnectionLifetimeCancellationToken,
                presenceOwner.CurrentReprovisioningCancellationToken);

            Task HandleConnectionLostAsync(MqttClientDisconnectedEventArgs _)
            {
                try
                {
                    presenceCancellation.Cancel();
                }
                catch (ObjectDisposedException)
                {
                    // A disconnect dispatch may have captured this handler before the announcement completed.
                }

                return Task.CompletedTask;
            }

            connection.DisconnectedAsync += HandleConnectionLostAsync;
            try
            {
                await AnnounceDevicePresenceCoreAsync(connection, deviceId, args, presenceOwner, presenceCancellation.Token);
            }
            catch (OperationCanceledException) when (presenceCancellation.IsCancellationRequested)
            {
                // The connection layer owns recovery; an abandoned announcement must not restart it.
            }
            finally
            {
                connection.DisconnectedAsync -= HandleConnectionLostAsync;
            }
        }

        private async Task AnnounceDevicePresenceCoreAsync(MqttConnectionManager connection, string deviceId, MqttClientConnectedEventArgs args, AbstractConnectionClient presenceOwner, CancellationToken cancellationToken)
        {
            cancellationToken.ThrowIfCancellationRequested();
            var connack = args.ConnectAck;

            // Read this connection's per-attempt state before the first await. The connection layer raises ConnectedAsync
            // (and the handlers run synchronously up to here) before it can start another CONNECT attempt, whose
            // ConnectingAsync would replace the correlation ID and the subscribed snapshot.
            Debug.Assert(CurrentConnectionCorrelationId != null);
            Guid connectCorrelationId = CurrentConnectionCorrelationId!.Value;
            bool elideSubscribe = presenceOwner.TryElideDevicePresenceSubscribe(connack);

            // Subscribe-elide: skip the SUBSCRIBE only when the resumed session is known to still hold the subscriptions.
            if (!elideSubscribe
                && !await TryRestoreDeviceSubscriptionsAsync(connection, deviceId, presenceOwner, connack, cancellationToken))
            {
                return;
            }

            cancellationToken.ThrowIfCancellationRequested();
            lock (_presenceLock)
            {
                if (CurrentConnectionCorrelationId != connectCorrelationId)
                {
                    // A newer connection attempt already replaced this one.
                    return;
                }

                _presenceEstablishedCorrelationId = connectCorrelationId;
                _subscribeRecheck = elideSubscribe
                    ? new SubscribeRecheck(connectCorrelationId, connection, deviceId, presenceOwner, connack)
                    : null;
            }

            Trace.TraceInformation("Device presence established for connection {0}.", connectCorrelationId);
            RaiseDevicePresenceEstablished();
            await RaiseDevicePresenceFlowCompletedAsync(new());
        }

        private void RaiseDevicePresenceEstablished()
        {
            Action? handlers = DevicePresenceEstablished;
            foreach (Action handler in handlers?.GetInvocationList().Cast<Action>() ?? Enumerable.Empty<Action>())
            {
                try
                {
                    handler();
                }
                catch (Exception e)
                {
                    Trace.TraceWarning("A device presence established handler threw and was ignored. {0}", e);
                }
            }
        }

        private async Task<bool> TryRestoreDeviceSubscriptionsAsync(
            MqttConnectionManager connection,
            string deviceId,
            AbstractConnectionClient presenceOwner,
            MqttConnectAck connack,
            CancellationToken cancellationToken)
        {
            // Write-ahead clear: if the batch does not finish, the next connection subscribes again even if it resumes.
            presenceOwner.ClearDevicePresenceSubscribed();
            IReadOnlyList<DevicePresenceSubscriptionRequest> featureSubscriptions = Array.Empty<DevicePresenceSubscriptionRequest>();
            DevicePresenceSubscribePlan? plan = null;
            List<IReadOnlyCollection<MqttSubscribeAckItem>> subackItems = new();
            try
            {
                var suback = await connection.BuildAndSubscribeAsync(
                    ConnectionEndpoint.IotHub,
                    () =>
                    {
                        // Snapshot live custom subscriptions at send time. The device wildcard covers system topics,
                        // including twin responses, desired patches and direct methods.
                        featureSubscriptions = presenceOwner.CollectDevicePresenceSubscriptions(connack.IsSessionPresent);
                        List<MqttTopicFilter> featureTopicFilters = featureSubscriptions
                            .SelectMany(request => request.TopicFilters)
                            .Select(filter => new MqttTopicFilter(
                                filter.Topic.Replace(IConnectionClient.DeviceIdPlaceholder, deviceId, StringComparison.Ordinal),
                                filter.QualityOfServiceLevel))
                            .ToList();
                        plan = DevicePresenceSubscribePlan.Create(
                            new MqttTopicFilter($"ih/{deviceId}/dev/#", MqttQualityOfServiceLevel.AtLeastOnce),
                            featureTopicFilters,
                            connack.MaximumPacketSize);
                        return plan.Subscribes[0];
                    },
                    // A rejected custom filter must not fail the whole presence flow.
                    throwOnSubackErrorCode: false,
                    cancellationToken);

                cancellationToken.ThrowIfCancellationRequested();

                MqttSubscribeAckItem? presenceSuback = suback.Items.FirstOrDefault();
                if (presenceSuback == null || suback.Items.Count != plan!.Subscribes[0].TopicFilters.Count)
                {
                    Trace.TraceWarning("Received malformed SUBACK on devicebound SUBSCRIBE. Attempting connection again...");
                    await connection.DisconnectAsync(true, CreateNormalDisconnect(), cancellationToken);
                    return false;
                }

                subackItems.Add(suback.Items);

                // Any granted QoS means the subscription exists. Rejecting a downgraded grant would only make the device
                // reconnect forever to a broker that always grants the same QoS.
                if (presenceSuback.ReasonCode is not (MqttClientSubscribeReasonCode.GrantedQoS0
                    or MqttClientSubscribeReasonCode.GrantedQoS1
                    or MqttClientSubscribeReasonCode.GrantedQoS2))
                {
                    Trace.TraceWarning("Received SUBACK on device presence SUBSCRIBE with unsuccessful result code: {0}.", presenceSuback.ReasonCode);
                    await connection.DisconnectAsync(true, CreateNormalDisconnect(), cancellationToken);
                    return false;
                }

                if (presenceSuback.ReasonCode != MqttClientSubscribeReasonCode.GrantedQoS1)
                {
                    Trace.TraceWarning("Device presence SUBSCRIBE requested QoS 1 but was granted {0}.", presenceSuback.ReasonCode);
                }

                for (int i = 1; i < plan.Subscribes.Count; i++)
                {
                    MqttSubscribe additionalSubscribe = plan.Subscribes[i];
                    MqttSubscribeAck additionalSuback = await connection.BuildAndSubscribeAsync(
                        ConnectionEndpoint.IotHub,
                        () => additionalSubscribe,
                        throwOnSubackErrorCode: false,
                        cancellationToken);

                    cancellationToken.ThrowIfCancellationRequested();
                    if (additionalSuback.Items.Count != additionalSubscribe.TopicFilters.Count)
                    {
                        Trace.TraceWarning("Received malformed SUBACK on device presence SUBSCRIBE. Attempting connection again...");
                        await connection.DisconnectAsync(true, CreateNormalDisconnect(), cancellationToken);
                        return false;
                    }

                    subackItems.Add(additionalSuback.Items);
                }

                presenceOwner.MarkDevicePresenceSubscribed();
                return true;
            }
            catch (Exception e) when (!cancellationToken.IsCancellationRequested)
            {
                Trace.TraceWarning("Exception thrown while subscribing to devicebound topic. Attempting connection again... {0}", e);
                await connection.DisconnectAsync(true, CreateNormalDisconnect(), cancellationToken);
                return false;
            }
            finally
            {
                // Release each source once the batch settles, preserving grants from packets acknowledged before a failure.
                if (plan != null && subackItems.Count > 0)
                {
                    ReportDevicePresenceSubscriptionResults(featureSubscriptions, plan.GetFeatureSubscriptionResults(subackItems), connack.IsSessionPresent);
                }
                else
                {
                    ReportDevicePresenceSubscriptionsAbandoned(featureSubscriptions);
                }
            }
        }

        /// <summary>
        /// Called when a twin request on the current connection timed out. If the connection skipped its SUBSCRIBE because the
        /// resumed session was expected to hold it, the subscription may be missing, so subscribe again, at most once per
        /// connection. Completes once the device topic is (again) subscribed, or immediately if there is nothing to check.
        /// </summary>
        internal async Task RecheckDeviceSubscriptionAsync(CancellationToken cancellationToken)
        {
            SubscribeRecheck? recheck;
            lock (_presenceLock)
            {
                recheck = _subscribeRecheck;
                if (recheck == null || recheck.ConnectionCorrelationId != CurrentConnectionCorrelationId)
                {
                    return;
                }

                _subscribeRecheck = null;
            }

            Trace.TraceWarning("A twin request timed out on a connection that skipped its SUBSCRIBE. Restoring device subscriptions.");
            using CancellationTokenSource linked = CancellationTokenSource.CreateLinkedTokenSource(
                recheck.Connection.ConnectionLifetimeCancellationToken,
                recheck.PresenceOwner.CurrentReprovisioningCancellationToken,
                cancellationToken);
            try
            {
                await TryRestoreDeviceSubscriptionsAsync(recheck.Connection, recheck.DeviceId, recheck.PresenceOwner, recheck.ConnectAck, linked.Token);
            }
            catch (Exception e) when (e is OperationCanceledException || e is ObjectDisposedException)
            {
                // The connection was lost, so the next one subscribes again if it needs to.
            }
        }

        // What a connection that skipped its SUBSCRIBE needs to subscribe again.
        private sealed record SubscribeRecheck(
            Guid ConnectionCorrelationId,
            MqttConnectionManager Connection,
            string DeviceId,
            AbstractConnectionClient PresenceOwner,
            MqttConnectAck ConnectAck);

        internal override MqttConnect IotHubMqttConnectOverride(MqttConnect connect)
        {
            Guid connectionCorrelationId = Guid.NewGuid();
            lock (_presenceLock)
            {
                // Unique per connection attempt, not per successful connection.
                CurrentConnectionCorrelationId = connectionCorrelationId;
                _presenceEstablishedCorrelationId = null;
                _subscribeRecheck = null;
            }

            // The service's auth webhook expects exactly 32 lowercase hex characters.
            string correlationId = Convert.ToHexStringLower(connectionCorrelationId.ToByteArray(bigEndian: true));
            Trace.TraceInformation("Connecting to IoT hub with correlation ID {0}", correlationId);

            // Should look something like "correlationId=4f3c2a1b9d8e47f0a1b2c3d4e5f60718&api-version=2027-01-01&clientVersion=csharp%2F1.42.0"
            string username = $"correlationId={Uri.EscapeDataString(correlationId)}"
                + $"&api-version={Uri.EscapeDataString(ProtocolApiVersion)}"
                + $"&clientVersion={Uri.EscapeDataString($"csharp/{GetPackageVersion()}")}";

            connect.WebsocketUri = BuildWebSocketUri(connect.HostName, connect.WebsocketPort, MqttV5HubWebSocketPath);
            connect.Username = username;
            connect.ProtocolVersion = MqttProtocolVersion.V500;
            connect.SessionExpiryInterval = _sessionExpiryInterval;

            // 0 leaves it unset. A smaller limit would make the broker silently drop direct method requests and twin responses.
            if (connect.MaximumPacketSize != 0 && connect.MaximumPacketSize < MinimumMaximumPacketSize)
            {
                connect.MaximumPacketSize = MinimumMaximumPacketSize;
            }

            return connect;
        }

        /// <summary>
        /// Send a certificate signing request to IoT hub
        /// </summary>
        /// <param name="request">The certificates to have IoT hub sign.</param>
        /// <param name="cancellationToken">The cancellation token</param>
        /// <returns>A set of tasks. One that completes when IoT hub accepts the request (and starts signing), one that completes when IoT hub completes the signing, and one that completes if any step in the process fails.</returns>
        public async Task<CertificateSigningOperation> SendCertificateSigningRequestAsync(IotHubCertificateSigningRequest request, CancellationToken cancellationToken = default)
        {
            ObjectDisposedException.ThrowIf(_isDisposed, this);

            throw new NotImplementedException("Not a supported feature on Gen 2 Hubs yet");
        }

        private static string GetPackageVersion()
        {
            return typeof(ConnectionClient).GetTypeInfo().Assembly.GetName().Version!.ToString(3);
        }

        internal override bool DoesClientSupportHubType(ConnectionProfile connectionProfile)
        {
            return connectionProfile == ConnectionProfile.MqttV5;
        }
    }
}
