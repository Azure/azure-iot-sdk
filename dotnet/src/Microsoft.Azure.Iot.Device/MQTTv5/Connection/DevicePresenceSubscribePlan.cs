// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Mqtt;
using System.Diagnostics;
using System.Text;

namespace Microsoft.Azure.Iot.Device.MQTTv5.Connection
{
    /// <summary>
    /// The SUBSCRIBE packets that restore this device's presence subscription and its feature clients' topic filters,
    /// each within the largest packet IoT hub accepts.
    /// </summary>
    internal sealed class DevicePresenceSubscribePlan
    {
        // Fixed header type byte, then the packet identifier and an empty properties section in the variable header.
        private const int FixedHeaderTypeSize = 1;
        private const int PacketIdentifierSize = 2;
        private const int EmptyPropertiesSize = 1;

        // Each topic filter is a two byte length-prefixed UTF-8 string followed by a one byte subscription options field.
        private const int TopicFilterOverheadSize = 2 + 1;

        private readonly List<MqttTopicFilter> _featureTopicFilters;

        // For each feature topic filter, the packet it was sent in and its index within that packet, or null if it can't
        // fit in any packet IoT hub accepts.
        private readonly (int Packet, int Index)?[] _placements;

        private DevicePresenceSubscribePlan(List<MqttTopicFilter> featureTopicFilters, List<MqttSubscribe> subscribes, (int Packet, int Index)?[] placements)
        {
            _featureTopicFilters = featureTopicFilters;
            Subscribes = subscribes;
            _placements = placements;
        }

        /// <summary>
        /// The SUBSCRIBE packets to send, in order. The first one always carries the device presence topic filter first.
        /// </summary>
        internal IReadOnlyList<MqttSubscribe> Subscribes { get; }

        /// <summary>
        /// Pack the device presence topic filter and the feature topic filters into as few SUBSCRIBE packets as fit within
        /// <paramref name="maximumPacketSize"/>.
        /// </summary>
        /// <param name="presenceTopicFilter">The device presence topic filter, which is always first in the first packet.</param>
        /// <param name="featureTopicFilters">The feature topic filters to restore, in order.</param>
        /// <param name="maximumPacketSize">The largest packet IoT hub accepts, as given in its CONNACK. Null or 0 means unlimited.</param>
        internal static DevicePresenceSubscribePlan Create(MqttTopicFilter presenceTopicFilter, List<MqttTopicFilter> featureTopicFilters, uint? maximumPacketSize)
        {
            long limit = maximumPacketSize is null or 0 ? long.MaxValue : maximumPacketSize.Value;

            List<MqttSubscribe> subscribes = new();
            MqttSubscribe current = new();
            current.TopicFilters.Add(presenceTopicFilter);
            long currentPayloadSize = GetTopicFilterSize(presenceTopicFilter);
            subscribes.Add(current);

            var placements = new (int Packet, int Index)?[featureTopicFilters.Count];
            for (int i = 0; i < featureTopicFilters.Count; i++)
            {
                MqttTopicFilter topicFilter = featureTopicFilters[i];
                long topicFilterSize = GetTopicFilterSize(topicFilter);
                if (GetPacketSize(currentPayloadSize + topicFilterSize) <= limit)
                {
                    current.TopicFilters.Add(topicFilter);
                    currentPayloadSize += topicFilterSize;
                }
                else if (GetPacketSize(topicFilterSize) <= limit)
                {
                    current = new MqttSubscribe();
                    current.TopicFilters.Add(topicFilter);
                    currentPayloadSize = topicFilterSize;
                    subscribes.Add(current);
                }
                else
                {
                    Trace.TraceWarning(
                        "Topic filter {0} can't be re-subscribed because no SUBSCRIBE carrying it fits within IoT hub's maximum packet size of {1} bytes.",
                        topicFilter.Topic,
                        limit);
                    continue;
                }

                placements[i] = (subscribes.Count - 1, current.TopicFilters.Count - 1);
            }

            return new DevicePresenceSubscribePlan(featureTopicFilters, subscribes, placements);
        }

        /// <summary>
        /// Get the result for each feature topic filter, in the order they were given to <see cref="Create"/>.
        /// </summary>
        /// <param name="subackItems">
        /// The SUBACK items for each packet in <see cref="Subscribes"/> that was acknowledged, in order. If a packet was not
        /// acknowledged, the packets after it are not either, so the result for each topic filter they carry is null.
        /// </param>
        internal IReadOnlyList<MqttSubscribeAckItem?> GetFeatureSubscriptionResults(IReadOnlyList<IReadOnlyCollection<MqttSubscribeAckItem>> subackItems)
        {
            List<List<MqttSubscribeAckItem>> items = subackItems.Select(packetItems => packetItems.ToList()).ToList();
            List<MqttSubscribeAckItem?> results = new(_featureTopicFilters.Count);
            for (int i = 0; i < _featureTopicFilters.Count; i++)
            {
                results.Add(_placements[i] is (int packet, int index)
                    ? packet < items.Count ? items[packet][index] : null
                    : new MqttSubscribeAckItem
                    {
                        ReasonCode = MqttClientSubscribeReasonCode.UnspecifiedError,
                        TopicFilter = _featureTopicFilters[i],
                    });
            }

            return results;
        }

        private static long GetTopicFilterSize(MqttTopicFilter topicFilter)
        {
            return TopicFilterOverheadSize + Encoding.UTF8.GetByteCount(topicFilter.Topic);
        }

        private static long GetPacketSize(long payloadSize)
        {
            long remainingLength = PacketIdentifierSize + EmptyPropertiesSize + payloadSize;
            int remainingLengthSize = remainingLength < 128 ? 1 : remainingLength < 16_384 ? 2 : remainingLength < 2_097_152 ? 3 : 4;
            return FixedHeaderTypeSize + remainingLengthSize + remainingLength;
        }
    }
}
