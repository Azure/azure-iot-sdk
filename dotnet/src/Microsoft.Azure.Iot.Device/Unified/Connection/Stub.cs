// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Events;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Mqtt;
using System;
using System.Collections.Generic;
using System.Text;

namespace Microsoft.Azure.Iot.Device.Unified.Connection
{
    // A stub class that is for converting Unified connection client traffic into MQTTv5 client traffic
    internal class Stub : MQTTv5.Connection.IConnectionClient
    {
        private readonly AsyncEvent<MqttPublishReceivedEventArgs> _publishReceived = new();

        public event Func<MqttPublishReceivedEventArgs, Task> PublishReceivedAsync
        {
            add => _publishReceived.Add(value);
            remove => _publishReceived.Remove(value);
        }

        private readonly Unified.Connection.IConnectionClient _unifiedConnectionClient;

        internal Stub(Unified.Connection.IConnectionClient unifiedConnectionClient)
        {
            _unifiedConnectionClient = unifiedConnectionClient;
            _unifiedConnectionClient.PublishReceivedAsync += ForwardPublishReceivedAsync;
        }

        // Forward received publishes through a stable method reference. Subscribing the 'PublishReceivedAsync' event
        // field directly would capture its (null) backing delegate at construction time, so later subscribers (the
        // underlying MQTTv5 feature clients) would never be invoked.
        private Task ForwardPublishReceivedAsync(MqttPublishReceivedEventArgs args)
        {
            return _publishReceived.InvokeAsync(args);
        }

        public void Dispose()
        {
            _unifiedConnectionClient.PublishReceivedAsync -= ForwardPublishReceivedAsync;
            _unifiedConnectionClient.Dispose();
        }

        public ConnectionContext? GetCurrentConnectionContext()
        {
            return _unifiedConnectionClient.GetCurrentConnectionContext();
        }

        public bool IsConnectionTargetSet => _unifiedConnectionClient.IsConnectionTargetSet;

        Guid? MQTTv5.Connection.IConnectionClient.ConnectionCorrelationId => _unifiedConnectionClient.ConnectionCorrelationId;

        event Action? MQTTv5.Connection.IConnectionClient.ConnectionLost
        {
            add => _unifiedConnectionClient.ConnectionLost += value;
            remove => _unifiedConnectionClient.ConnectionLost -= value;
        }

        event Action<Exception>? MQTTv5.Connection.IConnectionClient.ConnectionAbandoned
        {
            add => _unifiedConnectionClient.ConnectionAbandoned += value;
            remove => _unifiedConnectionClient.ConnectionAbandoned -= value;
        }

        event Action? MQTTv5.Connection.IConnectionClient.DevicePresenceEstablished
        {
            add => _unifiedConnectionClient.DevicePresenceEstablished += value;
            remove => _unifiedConnectionClient.DevicePresenceEstablished -= value;
        }

        event Action? MQTTv5.Connection.IConnectionClient.HubIdentityChanged
        {
            add => _unifiedConnectionClient.HubIdentityChanged += value;
            remove => _unifiedConnectionClient.HubIdentityChanged -= value;
        }

        bool MQTTv5.Connection.IConnectionClient.IsDevicePresenceEstablished => _unifiedConnectionClient.IsDevicePresenceEstablished;

        bool MQTTv5.Connection.IConnectionClient.IsDesiredUpdatesEnabled => _unifiedConnectionClient.IsDesiredUpdatesEnabled;

        Task MQTTv5.Connection.IConnectionClient.RecheckDeviceSubscriptionAsync(CancellationToken cancellationToken) => _unifiedConnectionClient.RecheckDeviceSubscriptionAsync(cancellationToken);

        public Task<MqttPublishAck> PublishAsync(MqttPublish publish, CancellationToken cancellationToken = default)
        {
            return _unifiedConnectionClient.PublishAsync(publish, cancellationToken);
        }

        public Task<MqttSubscribeAck> SubscribeAsync(MqttSubscribe subscribe, CancellationToken cancellationToken = default)
        {
            return _unifiedConnectionClient.SubscribeAsync(subscribe, cancellationToken);
        }

        public Task<MqttUnsubscribeAck> UnsubscribeAsync(MqttUnsubscribe unsubscribe, CancellationToken cancellationToken = default)
        {
            return _unifiedConnectionClient.UnsubscribeAsync(unsubscribe, cancellationToken);
        }
    }
}
