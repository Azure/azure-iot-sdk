// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.Mqtt;
using System;
using System.Collections.Generic;
using System.Text;

namespace Microsoft.Azure.Iot.Device.UnitTests
{
    internal class MockMqttPublishReceivedEventArgs : MqttPublishReceivedEventArgs
    {
        public bool IsAcknowledged => AcknowledgeCount > 0;
        public int AcknowledgeCount { get; private set; }
        public bool AcknowledgeFails { get; init; }
        public bool RejectRepeatedAcknowledgements { get; init; }

        // Runs before the acknowledgement counts as sent, so a test can hold it in flight.
        public Func<Task>? AcknowledgementSending { get; init; }

        public override async Task AcknowledgeAsync(CancellationToken cancellationToken)
        {
            if (AcknowledgementSending != null)
            {
                await AcknowledgementSending();
            }

            AcknowledgeCount++;
            if (AcknowledgeFails || (RejectRepeatedAcknowledgements && AcknowledgeCount > 1))
            {
                throw new InvalidOperationException("Acknowledgment failed.");
            }
        }
    }
}
