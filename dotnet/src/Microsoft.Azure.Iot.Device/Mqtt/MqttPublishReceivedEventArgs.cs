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
        /// throws, and once every handler that deferred the acknowledgement released it. Receive handlers must not
        /// acknowledge the publish themselves.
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

        // One hold for the receive dispatch, plus one for each deferral not yet released. Acknowledged when it reaches zero.
        private int _acknowledgementHoldCount = 1;

        /// <summary>
        /// Acknowledges this publish on the connection it was received on, and not at all once that connection was
        /// replaced. Never throws. Set by the connection layer before dispatch, for QoS 1 or higher publishes only.
        /// </summary>
        internal Func<Task>? AcknowledgeOnReceivingConnectionAsync { get; set; }

        /// <summary>
        /// Holds back the acknowledgement of this publish until the returned function is called. Call before the receive
        /// handler returns.
        /// </summary>
        /// <returns>
        /// The function that releases this hold. The publish is acknowledged once the receive dispatch and every hold are
        /// released. Calls after the first do nothing. Never throws.
        /// </returns>
        internal Func<Task> DeferAcknowledgement()
        {
            Interlocked.Increment(ref _acknowledgementHoldCount);
            int isReleased = 0;
            return () => Interlocked.Exchange(ref isReleased, 1) == 0 ? ReleaseAcknowledgementHoldAsync() : Task.CompletedTask;
        }

        /// <summary>
        /// Releases one hold on the acknowledgement of this publish, and acknowledges it if that was the last hold. Called
        /// once by the connection layer when the receive dispatch finishes. Never throws.
        /// </summary>
        internal Task ReleaseAcknowledgementHoldAsync()
        {
            return Interlocked.Decrement(ref _acknowledgementHoldCount) == 0 && AcknowledgeOnReceivingConnectionAsync != null
                ? AcknowledgeOnReceivingConnectionAsync()
                : Task.CompletedTask;
        }
    }
}
