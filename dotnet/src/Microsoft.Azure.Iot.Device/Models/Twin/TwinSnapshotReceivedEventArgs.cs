// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using System;
using System.Collections.Generic;
using System.Text;
using System.Text.Json;

namespace Microsoft.Azure.Iot.Device.Models.Twin
{
    public class TwinSnapshotReceivedEventArgs : EventArgs
    {
        public TwinSnapshotSection? Desired { get; set; }

        public TwinSnapshotSection? Reported { get; set; }
    }
}
