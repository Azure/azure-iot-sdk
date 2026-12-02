// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using Xunit;

namespace Microsoft.Azure.Iot.Device.IntegrationTests
{
    /// <summary>
    /// Writes the SDK's <see cref="Trace"/> messages, with a UTC timestamp, to the output of the test that caused them, so
    /// that a failed test's results show what the SDK was doing. Longhaul tests are left out. Every message, including
    /// one passed to <see cref="Write(string?)"/>, becomes its own line.
    /// </summary>
    public sealed class TestOutputTraceListener : TraceListener
    {
        public override void TraceEvent(TraceEventCache? eventCache, string source, TraceEventType eventType, int id, string? message)
        {
            WriteLine($"{eventType}: {message}");
        }

        public override void TraceEvent(TraceEventCache? eventCache, string source, TraceEventType eventType, int id, string? format, params object?[]? args)
        {
            WriteLine($"{eventType}: {(args == null ? format : string.Format(CultureInfo.InvariantCulture, format ?? string.Empty, args))}");
        }

        public override void Write(string? message)
        {
            WriteLine(message);
        }

        public override void WriteLine(string? message)
        {
            // Test output is kept in memory until the test ends, and longhaul tests fail on managed memory growth.
            if (TestContext.Current.Test?.Traits.TryGetValue("Category", out IReadOnlyCollection<string>? categories) == true
                && categories.Contains("Longhaul"))
            {
                return;
            }

            try
            {
                TestContext.Current.TestOutputHelper?.WriteLine($"[{DateTime.UtcNow.ToString("HH:mm:ss.fff", CultureInfo.InvariantCulture)}] {message}");
            }
            catch (InvalidOperationException)
            {
                // The test this message belongs to has already finished.
            }
        }
    }
}
