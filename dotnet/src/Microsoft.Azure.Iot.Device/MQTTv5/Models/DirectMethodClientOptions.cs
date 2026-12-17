// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

namespace Microsoft.Azure.Iot.Device.MQTTv5.Models
{
    /// <summary>
    /// Configures the MQTTv5-only direct method client.
    /// </summary>
    public class DirectMethodClientOptions
    {
        /// <summary>
        /// The default value of <see cref="MaxConcurrentDirectMethods"/>. It matches IoT hub's per-device limit on in-flight
        /// direct method invocations, so by default this device never turns away an invocation that the service would send it.
        /// </summary>
        public const int DefaultMaxConcurrentDirectMethods = 16;

        /// <summary>
        /// The most direct method handlers this device runs at once, across all method names. Must be at least 1.
        /// Defaults to <see cref="DefaultMaxConcurrentDirectMethods"/>.
        /// </summary>
        /// <remarks>
        /// <para>
        /// An invocation counts against this limit while its direct method handler runs. A handler that ignores its
        /// cancellation token keeps its invocation counted until it returns, even after the response timeout has passed.
        /// </para>
        /// <para>
        /// A request that arrives while this many handlers are running is answered with
        /// <see cref="Device.Models.DirectMethods.Outcome.DeviceBusy"/>, so the caller gets an immediate rejection instead of a timeout.
        /// </para>
        /// <para>
        /// This value is read once when the direct method client is constructed.
        /// </para>
        /// </remarks>
        public int MaxConcurrentDirectMethods { get; set; } = DefaultMaxConcurrentDirectMethods;

        /// <summary>
        /// The least response timeout that the direct method handler needs to run. Must not be negative. Defaults to zero.
        /// </summary>
        /// <remarks>
        /// <para>
        /// A request whose response timeout is less than this is answered with
        /// <see cref="Device.Models.DirectMethods.Outcome.InsufficientTime"/> without running the direct method handler.
        /// </para>
        /// <para>
        /// This value is read once when the direct method client is constructed.
        /// </para>
        /// </remarks>
        public TimeSpan MinimumResponseTimeout { get; set; } = TimeSpan.Zero;

        /// <summary>
        /// The time reserved for a direct method's result to travel back to the service before the service's response timeout elapses.
        /// Must not be negative. When null (the default), it is 10% of the invocation's response timeout, clamped between 1 and 10 seconds.
        /// </summary>
        /// <remarks>
        /// <para>
        /// The direct method handler's cancellation token is cancelled this long before the response timeout (measured from when
        /// the request arrived). A result the handler returns after that is still sent, but IoT hub discards a result that
        /// arrives after the response timeout.
        /// </para>
        /// <para>
        /// This value is read once when the direct method client is constructed.
        /// </para>
        /// </remarks>
        public TimeSpan? SafetyMargin { get; set; }
    }
}