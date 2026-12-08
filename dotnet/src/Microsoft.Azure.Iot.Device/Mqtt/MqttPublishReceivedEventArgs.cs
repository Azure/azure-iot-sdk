// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

namespace Microsoft.Azure.Iot.Device.Mqtt
{
    public abstract class MqttPublishReceivedEventArgs : EventArgs
    {
        /// <summary>
        /// The MQTT publish that was received by this client.
        /// </summary>
        /// <remarks>
        /// The connection layer acknowledges QoS 1 or higher publishes once the receive handlers return, even if one
        /// throws. Receive handlers must not acknowledge the publish themselves.
        /// </remarks>
        public required MqttPublish Publish { get; set; }

        /// <summary>
        ///     Gets or sets the reason code which will be sent to the server in the ACK packet.
        /// </summary>
        public MqttPublishAckReasonCode ReasonCode { get; set; }

        /// <summary>
        ///     Gets or sets the reason string which will be sent to the server in the ACK packet.
        /// </summary>
        public string? ResponseReasonString { get; set; }

        /// <summary>
        ///     Gets or sets the user properties which will be sent to the server in the ACK packet etc.
        /// </summary>
        public List<MqttUserProperty> ResponseUserProperties { get; } = new();

        /// <summary>
        /// Acknowledges this publish using the underlying MQTT client. Called by the connection layer, not receive handlers.
        /// </summary>
        public abstract Task AcknowledgeAsync(CancellationToken cancellationToken);

        /// <summary>
        /// Whether a receive handler took over acknowledging this publish with <see cref="DeferAcknowledgement"/>.
        /// </summary>
        internal bool IsAcknowledgementDeferred { get; private set; }

        /// <summary>
        /// Acknowledges this publish unless the connection it was received on was lost since. Never throws. Set by the
        /// connection layer before dispatch, for QoS 1 or higher publishes only.
        /// </summary>
        internal Func<Task>? AcknowledgeUnlessConnectionLostAsync { get; set; }

        /// <summary>
        /// Takes over acknowledging this publish from the connection layer, which then does not acknowledge it once the
        /// receive handlers return. Call before the receive handler returns.
        /// </summary>
        /// <returns>
        /// The function that acknowledges this publish. It does nothing if the connection the publish was received on was
        /// lost since, or if the publish needs no acknowledgement, and never throws.
        /// </returns>
        internal Func<Task> DeferAcknowledgement()
        {
            IsAcknowledgementDeferred = true;
            return AcknowledgeUnlessConnectionLostAsync ?? (() => Task.CompletedTask);
        }
    }
}
