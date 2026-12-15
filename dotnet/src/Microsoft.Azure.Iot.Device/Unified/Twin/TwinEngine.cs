// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Google.Protobuf;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.MQTTv5;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Models.Twin;
using Microsoft.Azure.Iot.Device.Mqtt;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace Microsoft.Azure.Iot.Device.Unified.Twin
{
    /// <summary>
    /// The engine behind the unified <see cref="TwinClient"/> and the MQTTv5 <see cref="MQTTv5.Twin.TwinClient"/>, which keeps
    /// this device's copy of its twin in sync with IoT hub.
    /// </summary>
    /// <remarks>
    /// See TwinEngine.Classic.cs for how MQTTv3 IoT hubs differ.
    /// </remarks>
    internal sealed partial class TwinEngine : IDisposable
    {
        private bool _isDisposed = false;

        private const string ProtobufContentType = "application/protobuf";

        private IConnectionClient _connection;

        // The connection client substitutes this device's current ID for the placeholder when it sends each request, so a
        // pending request still goes to the right topic if the device ID changes (for example, after re-provisioning).
        private const string Mqttv5HubOutgoingTwinPublishTopic = "ih/" + IConnectionClient.DeviceIdPlaceholder + "/srv";
        private const string Mqttv5HubIncomingTwinPublishTopic = "ih/" + IConnectionClient.DeviceIdPlaceholder + "/dev/twin";

        // Guards _activeGetTwinFetch, _nextGetTwinFetch, _getTwinLostConnectionCorrelationId, _getTwinAbandonment, _createGetTwinAbandonedException
        // and the state of each GetTwinFetch. It may be
        // taken while holding _desiredStateLock, but never the other way around.
        private readonly object _getTwinLock = new();

        // The one GET request that may be out to IoT hub, as the twin protocol recommends. It serves the application's get twin
        // calls and this client's desired properties resync alike. Calls whose request it covers share its response.
        private GetTwinFetch? _activeGetTwinFetch;

        // The calls (and resync) that the active GET doesn't cover, combined into the one GET that is sent once the active one ends.
        private GetTwinFetch? _nextGetTwinFetch;

        // The connection correlation ID of the latest connection that was lost, as far as GET requests know.
        private Guid? _getTwinLostConnectionCorrelationId;

        // Counts the times that every pending GET was abandoned (see AbandonAllGetTwinFetches). Calls that a response detached
        // from their GET are no longer tracked by it, so this tells whether they were meant to be abandoned meanwhile, and
        // _createGetTwinAbandonedException creates the exception that the latest abandonment failed calls with.
        private long _getTwinAbandonment;
        private Func<Exception>? _createGetTwinAbandonedException;

        // What a desired properties resync requests: the desired properties in full. It doesn't use this device's version as an
        // if-not-match version, since the connect sync compares IoT hub's desired properties with this device's copy (see
        // ResetLocalDesiredVersionIfInvalid).
        private static readonly GetTwinRequest s_desiredResyncGetTwinRequest = new(GetDesired: true, GetReported: false, IfNotMatchDesired: 0, IfNotMatchReported: 0);

        // Guards the reported patch state below.
        private readonly object _reportedPatchLock = new();

        // The application's reported property patches that IoT hub hasn't applied yet, in the order they were made. These
        // survive disconnects. The unacknowledged patch (if any) carries a prefix of them, combined into one patch.
        private readonly List<PendingReportedPatch> _pendingReportedPatches = new();

        // The one reported patch that was sent but whose outcome is not known yet, if any. Its if-match and payload never
        // change: every attempt (including those after a reconnect) sends it as is. It survives disconnects.
        private UnacknowledgedReportedPatch? _unacknowledgedPatch;

        // The one attempt to send the unacknowledged patch that is in flight, if any.
        private ReportedPatchAttempt? _reportedPatchAttempt;

        // The defensive timeout attempt (starting at 1) for the next reported patch attempt. It escalates each time an attempt
        // times out, and resets once a response arrives or the connection is lost.
        private int _reportedPatchTimeoutAttempt = 1;

        // The last version of the reported properties that this device knows IoT hub has (R_local in the twin protocol), or 0
        // if it is not known. New reported patches are conditional on it. Unlike _localReportedVersion, it doesn't imply that
        // this device holds the reported properties. It survives disconnects.
        private ulong _lastKnownReportedVersion;

        // Whether the unacknowledged patch (or the next patch) waits for a GET to reveal IoT hub's version of the reported
        // properties before it may be sent.
        private bool _isAwaitingReportedGet;

        // Whether that GET must include the reported section (twin protocol §4.5 rules 6 and 7). Otherwise, it only needs IoT
        // hub's version, which every GET response carries.
        private bool _isReportedSectionNeeded;

        // Whether this client has a GET for the reported properties out (or waiting to be sent) on its own behalf.
        private bool _isReportedGetRequested;

        // The connection on which this client started its features (for MQTTv5 IoT hubs, once the device presence flow
        // completed; for MQTTv3 IoT hubs, once the connect sync completed). Reported patches are only sent on it.
        private Guid? _featuresStartedConnectionCorrelationId;

        // The connection correlation ID of the latest connection that was lost. Reported patches must not be sent on it again, since they
        // would carry if-match versions from before the connection was lost.
        private Guid? _lostConnectionCorrelationId;

        // The maximum number of desired patches buffered while resyncing the desired properties.
        internal const int DesiredResyncBufferCapacity = 8;

        // The largest reported properties patch that combining patches can produce. IoT hub limits the reported properties to
        // 32 KiB, so a larger patch may be rejected even if each patch it combines would be accepted on its own.
        internal const int MaxCoalescedReportedPatchSize = 32 * 1024;

        // Guards the device's view of the desired properties (the desired section state machine).
        private readonly object _desiredStateLock = new();

        // The version of the desired properties that this device has most recently observed. 0 means the device has not
        // observed the desired properties yet. Unlike the resync state, this survives disconnects.
        private ulong _localDesiredVersion;

        // Guards _localReportedVersion.
        private readonly object _reportedStateLock = new();

        // The version of the reported properties that this device holds in full. 0 means the device does not hold them.
        private ulong _localReportedVersion;

        // Guards this device's copy of its twin, which TwinState snapshots are made from. Writes to _localDesiredVersion and
        // _localReportedVersion also take it, so that each version always matches its properties. It is always taken last.
        private readonly object _twinStateLock = new();

        // The desired properties as of _localDesiredVersion.
        private JsonObject _desiredProperties = new();

        // The reported properties that IoT hub has applied, as of _localReportedVersion.
        private JsonObject _reportedProperties = new();

        // Whether this device's copy of its twin (including its pending reported patches) changed since TwinStateChanged was last raised.
        private bool _isTwinStateChanged;

        // Guarded by _reportedPatchLock. The ReportedPatchCompleted events that are yet to be raised, in order.
        private readonly Queue<ReportedPatchCompletedEventArgs> _reportedPatchCompletions = new();

        // Held while raising TwinStateChanged and ReportedPatchCompleted, so that they are raised one at a time, in order.
        private readonly object _twinEventsLock = new();

        // Non-null while this client is resyncing its desired properties with IoT hub.
        private DesiredResync? _desiredResync;

        // Guards _authoritativeVersions.
        private readonly object _authoritativeVersionsLock = new();

        // The latest versions of the twin sections that IoT hub has revealed on the current connection.
        private AuthoritativeVersions? _authoritativeVersions;

        /// <summary>
        /// How long to wait for the response to the given attempt (starting at 1) of a desired properties resync GET
        /// request before sending it again.
        /// </summary>
        internal Func<int, TimeSpan> DesiredResyncTimeoutSchedule { get; set; } = DefensiveTimeoutSchedule.GetTimeout;

        /// <summary>
        /// For tests. Invoked while holding _desiredStateLock, once a get twin response's connection was checked and before
        /// the response is applied.
        /// </summary>
        internal Action? GetTwinResponseConnectionChecked { get; set; }

        /// <summary>
        /// For tests. Invoked once a get twin response was matched to the outstanding GET, before its connection is checked.
        /// </summary>
        internal Action? GetTwinResponseReceived { get; set; }

        /// <summary>
        /// How long to wait for the response to the given attempt (starting at 1) of an application's get twin request
        /// before sending it again.
        /// </summary>
        internal Func<int, TimeSpan> GetTwinTimeoutSchedule { get; set; } = DefensiveTimeoutSchedule.GetTimeout;

        /// <summary>
        /// How long to wait for the response to the given consecutive attempt (starting at 1) of a reported properties patch
        /// before sending it again.
        /// </summary>
        internal Func<int, TimeSpan> ReportedPatchTimeoutSchedule { get; set; } = DefensiveTimeoutSchedule.GetTimeout;

        /// <summary>
        /// An event that executes whenever this client receives a desired properties update from IoT hub.
        /// </summary>
        /// <remarks>
        /// Patches are only raised in version order, each exactly one version newer than the desired properties this client
        /// last observed. If a patch is missed, this client fetches the full desired properties from IoT hub and raises
        /// <see cref="TwinSnapshotReceived"/> with them instead, followed by any newer patches.
        /// When connected to an IoT hub that uses MQTTv5, desired properties patches are only processed if the connection
        /// client's ReceiveDesiredPropertyUpdates option is enabled. In that case, this client also fetches the desired
        /// properties upon each connection, so that changes made while the device was disconnected are not missed.
        /// Otherwise, this event is never raised, and desired properties changes are only seen by getting the twin.
        /// </remarks>
        public event Action<DesiredPatchReceivedEventArgs>? DesiredPatchReceived;

        /// <summary>
        /// An event that executes whenever this client fetches a newer snapshot of the twin from IoT hub on its own behalf.
        /// </summary>
        /// <remarks>
        /// This is raised when this client synchronizes the twin upon connecting (for IoT hubs that use MQTTv3, always; for
        /// IoT hubs that use MQTTv5, only if desired properties updates are enabled), and when it resynchronizes its desired
        /// properties with IoT hub (for example, after missing a desired properties patch). Each section is only included if
        /// it is newer than (or, upon connecting, differs from) this device's copy.
        /// </remarks>
        public event Action<TwinSnapshotReceivedEventArgs>? TwinSnapshotReceived;

        /// <summary>
        /// An event that executes whenever this device's copy of its twin changes, with a snapshot of it to persist.
        /// </summary>
        /// <remarks>
        /// <para>
        /// The SDK doesn't persist the twin. An application that persists each snapshot, and passes the latest one to
        /// <see cref="TwinEngine(IConnectionClient, TwinState?)"/> when it starts again, only receives the twin sections that
        /// changed while it was stopped, and its reported properties patches that IoT hub hadn't applied are sent again.
        /// </para>
        /// <para>
        /// Snapshots are raised one at a time, in the order the changes were made, so the latest one raised is always the
        /// latest state. Changes made by a handler of this event (or of <see cref="ReportedPatchCompleted"/>) are raised once
        /// that handler returns. The snapshot belongs to the handler, which may keep it.
        /// </para>
        /// </remarks>
        public event Action<TwinState>? TwinStateChanged;

        /// <summary>
        /// An event that executes whenever IoT hub responds to a reported properties patch that this client sent, or the patch
        /// couldn't be sent. Raised in the order the patches were sent.
        /// </summary>
        /// <remarks>
        /// Unlike awaiting <see cref="UpdateReportedPropertiesCoreAsync"/>, this is raised for every patch, including those made by
        /// <see cref="EnqueueReportedPropertiesUpdate"/> or restored from a <see cref="TwinState"/>.
        /// </remarks>
        public event Action<ReportedPatchCompletedEventArgs>? ReportedPatchCompleted;

        /// <summary>
        /// The latest version of the desired properties that IoT hub has revealed on the current connection, or null if it
        /// hasn't revealed one yet.
        /// </summary>
        /// <remarks>
        /// IoT hub reveals its version of the desired properties in every desired properties patch and get twin response.
        /// This value is reset whenever the device reconnects.
        /// </remarks>
        public ulong? AuthoritativeDesiredPropertiesVersion => GetAuthoritativeVersion(desired: true);

        /// <summary>
        /// The latest version of the reported properties that IoT hub has revealed on the current connection, or null if it
        /// hasn't revealed one yet.
        /// </summary>
        /// <remarks>
        /// IoT hub reveals its version of the reported properties in every get twin response and reported properties update
        /// response. This value is reset whenever the device reconnects.
        /// </remarks>
        public ulong? AuthoritativeReportedPropertiesVersion => GetAuthoritativeVersion(desired: false);

        /// <summary>
        /// Construct a new <see cref="TwinEngine"/> instance that starts from a copy of the twin that the application persisted.
        /// </summary>
        /// <param name="connection">The connection client this engine will use. It must not be connected yet.</param>
        /// <param name="initialState">
        /// The latest snapshot raised by <see cref="TwinStateChanged"/> before the application last stopped, or null if the
        /// device holds no copy of its twin.
        /// </param>
        /// <remarks>
        /// Reported properties patches are held until the device connects. The connect sync upon connecting only raises the
        /// twin sections that differ from <paramref name="initialState"/>. Its pending reported properties patches are sent, in order, before any made
        /// afterwards. Their outcomes are raised by <see cref="ReportedPatchCompleted"/>. If the device later connects as a
        /// different IoT hub or device ID than the one it last connected as (or that the connection client was constructed
        /// with), the desired and reported properties are discarded, since they belong to the previous identity.
        /// </remarks>
        public TwinEngine(IConnectionClient connection, TwinState? initialState)
        {
            _connection = connection;
            if (initialState != null)
            {
                _localDesiredVersion = initialState.DesiredVersion;
                _desiredProperties = initialState.Desired.DeepClone().AsObject();
                _localReportedVersion = initialState.ReportedVersion;
                _reportedProperties = initialState.Reported.DeepClone().AsObject();

                // A restored pending patch may already have been sent (and applied) before the application stopped, against a
                // version that wasn't persisted. Its if-match can't be rebuilt, so IoT hub's version is fetched before it is sent.
                // Reapplying a JSON merge patch that IoT hub already applied leaves the same result.
                _lastKnownReportedVersion = initialState.PendingReportedPatches.Count == 0 ? initialState.ReportedVersion : 0;
                foreach (JsonObject patch in initialState.PendingReportedPatches)
                {
                    _pendingReportedPatches.Add(new PendingReportedPatch(patch.DeepClone().AsObject(), hasWaiter: false));
                }
            }

            _connection.PublishReceivedAsync += HandleReceivedMqttPublish;
            _connection.ConnectionLost += HandleConnectionLost;
            _connection.ConnectionAbandoned += HandleConnectionAbandoned;
            _connection.DevicePresenceEstablished += HandleDevicePresenceEstablished;
            _connection.HubIdentityChanged += HandleHubIdentityChanged;

            if (_connection.IsDevicePresenceEstablished)
            {
                // This client missed the start of the current connection, so catch up with it now.
                HandleDevicePresenceEstablished();
            }
        }

        /// <summary>
        /// Get a snapshot of this device's copy of its twin, as last raised by <see cref="TwinStateChanged"/> (or changed since).
        /// </summary>
        public TwinState GetTwinState()
        {
            lock (_reportedPatchLock)
            {
                lock (_twinStateLock)
                {
                    return CreateTwinState();
                }
            }
        }


        /// <summary>
        /// Get the full twin, or some conditional set of the twin properties.
        /// </summary>
        /// <param name="getReported">Request the service to include the reported properties in the returned twin.</param>
        /// <param name="getDesired">Request the service to include the desired properties in the returned twin.</param>
        /// <param name="ifNotMatchReported">
        /// If provided (non-zero), and the version equals the version of the reported properties held by the service, then the
        /// service will not include the reported properties in the returned twin. The returned twin still includes their version.
        /// </param>
        /// <param name="ifNotMatchDesired">
        /// If provided (non-zero), and the version equals the version of the desired properties held by the service, then the
        /// service will not include the desired properties in the returned twin. The returned twin still includes their version.
        /// </param>
        /// <param name="cancellationToken">The cancellation token.</param>
        /// <returns>The returned twin.</returns>
        /// <remarks>
        /// <para>
        /// Only IoT hubs that use MQTTv5 will actually respond to the getReported/getDesired/ifNotMatch flags as this feature is unsupported in older IoT hubs. 
        /// However, this SDK will parse the twin that the service returns to filter out unrequested sections to mimic the behavior of MQTTv5 IoT hubs.
        /// </para>
        /// <para>
        /// This client has at most one GET request out to IoT hub at a time, which it shares with its own desired properties
        /// resync (and, for MQTTv3 IoT hubs, the GET it sends upon connecting). A call whose sections and if-not-match versions
        /// that request covers shares its response. Other concurrent calls are combined into the one request sent after it,
        /// which asks for every section any of them asked for (and only keeps an if-not-match version that they all agree on).
        /// Each call's twin only includes the sections that it asked for and that its own if-not-match versions don't exclude.
        /// If IoT hub doesn't respond within a defensive timeout (5 to 15 minutes, growing with each attempt), the request is
        /// sent again.
        /// </para>
        /// </remarks>
        /// <exception cref="ArgumentException">Thrown when neither desired nor reported properties are requested.</exception>
        /// <exception cref="DeviceException">
        /// Thrown if this get twin request could not be sent. If the connection to IoT hub is lost before the response arrives
        /// (or the request is made while the device is reconnecting), the request is sent again once the device has
        /// reconnected, so this only fails if the device never reconnects.
        /// </exception>
        /// <exception cref="OperationCanceledException">
        /// Thrown if the connection client is deliberately disconnected, or faults unrecoverably, while this request waits to be
        /// sent again.
        /// </exception>
        public async Task<DeviceTwin> GetTwinAsync(bool getReported = true, bool getDesired = true, ulong ifNotMatchReported = 0, ulong ifNotMatchDesired = 0, CancellationToken cancellationToken = default)
        {
            ObjectDisposedException.ThrowIf(_isDisposed, typeof(TwinClient));
            if (!getReported && !getDesired)
            {
                throw new ArgumentException("At least one twin section must be requested.");
            }

            return await GetTwinCoreAsync(getReported, getDesired, ifNotMatchReported, ifNotMatchDesired, cancellationToken).ConfigureAwait(false);
        }

        // Unlike GetTwinAsync, also gets only IoT hub's versions of the twin sections if no section is requested.
        private async Task<DeviceTwin> GetTwinCoreAsync(bool getReported, bool getDesired, ulong ifNotMatchReported, ulong ifNotMatchDesired, CancellationToken cancellationToken)
        {
            EnsureConnected();

            GetTwinWaiter waiter = new(new GetTwinRequest(getDesired, getReported, ifNotMatchDesired, ifNotMatchReported));
            lock (_getTwinLock)
            {
                ObjectDisposedException.ThrowIf(_isDisposed, typeof(TwinClient));
                AddToGetTwinFetch(waiter.Request, waiter, null, isNewAttemptRequired: false);
            }

            try
            {
                return await waiter.Response.Task.WaitAsync(cancellationToken).ConfigureAwait(false);
            }
            finally
            {
                if (!waiter.Response.Task.IsCompleted)
                {
                    lock (_getTwinLock)
                    {
                        waiter.IsAbandoned = true;
                        RemoveGetTwinWaiter(waiter);
                    }
                }
            }
        }

        /// <summary>
        /// Update this device's reported properties.
        /// </summary>
        /// <param name="reportedProperties">The patch of the reported properties to send to IoT hub</param>
        /// <param name="cancellationToken">
        /// The cancellation token. Cancelling stops waiting for the response. The patch is discarded if this client hasn't
        /// started sending it yet. Otherwise, IoT hub may already have applied it, so it stays pending until IoT hub responds.
        /// </param>
        /// <returns>
        /// IoT hub's response to the patch that carried these changes: <see cref="Result.Ok"/> with the new version of the
        /// reported properties, or the reason why IoT hub rejected the changes.
        /// </returns>
        /// <remarks>
        /// <para>
        /// This client sends one reported properties patch at a time, and makes it conditional on IoT hub's current version
        /// of the reported properties so that IoT hub applies each change at most once. Patches made while another patch is
        /// in flight (or while the device is reconnecting) are combined, in order, into the next patch that this client sends,
        /// so they share its response. Patches that can't be combined into one JSON merge patch (such as one that removes a
        /// property followed by one that sets some of that property's children), or whose combination would exceed 32 KiB,
        /// are sent one after another.
        /// </para>
        /// <para>
        /// If IoT hub's version of the reported properties has moved on (for example, because IoT hub applied an earlier attempt
        /// whose response was lost), this client sends the patch again against IoT hub's version. If IoT hub doesn't respond
        /// within a defensive timeout (5 to 15 minutes, growing with each attempt), the patch is sent again. If the
        /// connection is lost, the patch is sent again once the device has reconnected and IoT hub has acknowledged its presence.
        /// </para>
        /// <para>
        /// The device doesn't need to be connected to call this method. Patches made before the device connects (or while it is
        /// disconnected) are held, in order, and sent once the device has connected and IoT hub has acknowledged its presence.
        /// Patches are only discarded if <paramref name="cancellationToken"/> is cancelled before this client starts sending
        /// them, or if this
        /// client is disposed.
        /// </para>
        /// </remarks>
        /// <exception cref="DeviceException">Thrown if the patch could not be sent.</exception>
        /// <exception cref="ObjectDisposedException">Thrown if this client is disposed before IoT hub responds.</exception>
        internal async Task<ReportedPatchResponse> UpdateReportedPropertiesCoreAsync(JsonObject reportedProperties, CancellationToken cancellationToken)
        {
            ObjectDisposedException.ThrowIf(_isDisposed, typeof(TwinClient));
            ArgumentNullException.ThrowIfNull(reportedProperties);
            cancellationToken.ThrowIfCancellationRequested();

            PendingReportedPatch pendingPatch = AddPendingReportedPatch(reportedProperties, hasWaiter: true);

            try
            {
                return await pendingPatch.Response!.Task.WaitAsync(cancellationToken).ConfigureAwait(false);
            }
            catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
            {
                lock (_reportedPatchLock)
                {
                    // A patch that any attempt carried may already be applied, even if that attempt ended (for example, the
                    // connection was lost before its response arrived), so it stays until IoT hub responds to it.
                    if (!pendingPatch.IsSendStarted && _pendingReportedPatches.Remove(pendingPatch))
                    {
                        MarkTwinStateChanged();
                    }
                }

                RaiseTwinEvents();
                throw;
            }
        }

        /// <summary>
        /// Queue an update to this device's reported properties, without waiting for IoT hub to apply it.
        /// </summary>
        /// <param name="reportedProperties">The patch of the reported properties to send to IoT hub.</param>
        /// <remarks>
        /// <para>
        /// The patch is sent exactly as by <see cref="UpdateReportedPropertiesCoreAsync"/>, including when the device isn't
        /// connected yet, and it is sent after every patch made before it. Its outcome is raised by
        /// <see cref="ReportedPatchCompleted"/>.
        /// </para>
        /// <para>
        /// The patch is part of the <see cref="TwinState"/> raised by <see cref="TwinStateChanged"/> before this method returns,
        /// so an application that persists that state doesn't lose the patch if it stops before IoT hub applies it.
        /// </para>
        /// </remarks>
        public void EnqueueReportedPropertiesUpdate(JsonObject reportedProperties)
        {
            ObjectDisposedException.ThrowIf(_isDisposed, typeof(TwinClient));
            ArgumentNullException.ThrowIfNull(reportedProperties);
            AddPendingReportedPatch(reportedProperties, hasWaiter: false);
        }

        private PendingReportedPatch AddPendingReportedPatch(JsonObject reportedProperties, bool hasWaiter)
        {
            // Copy the patch so that later changes the application makes to it don't affect what is sent.
            PendingReportedPatch pendingPatch = new(reportedProperties.DeepClone().AsObject(), hasWaiter);
            ReportedPatchAttempt? attempt;
            lock (_reportedPatchLock)
            {
                ObjectDisposedException.ThrowIf(_isDisposed, typeof(TwinClient));
                _pendingReportedPatches.Add(pendingPatch);
                MarkTwinStateChanged();
                attempt = TryStartReportedPatchAttempt();
            }

            RaiseTwinEvents();
            SendReportedPatchAttempt(attempt);
            return pendingPatch;
        }

        // Must be called while holding _reportedPatchLock. Starts the next attempt to send the unacknowledged patch (making it
        // from the pending patches first, if there is none), unless an attempt is already in flight, there is nothing to send,
        // the device isn't connected, this client hasn't started its features on the current connection yet, or IoT hub's
        // version of the reported properties must be fetched first (see RequestReportedGetIfNeeded).
        private ReportedPatchAttempt? TryStartReportedPatchAttempt()
        {
            if (_isDisposed || _reportedPatchAttempt != null || !IsConnected())
            {
                return null;
            }

            // Patches are sent once this client started its features on the current connection (for MQTTv3 IoT hubs, once
            // the connect sync completed). Connection clients that don't expose a connection correlation ID have no such start.
            Guid? connectionCorrelationId = _connection.ConnectionCorrelationId;
            if (connectionCorrelationId != null && (connectionCorrelationId == _lostConnectionCorrelationId || _featuresStartedConnectionCorrelationId != connectionCorrelationId))
            {
                return null;
            }

            // MQTTv3 IoT hubs don't support if-match.
            bool isClassic = IsClassicConnection();
            if (!isClassic && _unacknowledgedPatch != null && _unacknowledgedPatch.IfMatch == 0)
            {
                // The patch was made for an MQTTv3 IoT hub, but the device now connects to an MQTTv5 one (for example, after
                // re-provisioning), so it is made again with an if-match.
                _unacknowledgedPatch = null;
            }

            if (_unacknowledgedPatch == null)
            {
                if (_pendingReportedPatches.Count == 0)
                {
                    return null;
                }

                // IoT hub's versions are never 0, and it never applies a patch with an if-match of 0, so the version is fetched first.
                if (!isClassic && _lastKnownReportedVersion == 0)
                {
                    _isAwaitingReportedGet = true;
                }

                if (!isClassic && _isAwaitingReportedGet)
                {
                    return null;
                }

                _unacknowledgedPatch = CreateUnacknowledgedPatch(isClassic ? 0 : _lastKnownReportedVersion);
            }
            else if (!isClassic && _isAwaitingReportedGet)
            {
                return null;
            }

            UnacknowledgedReportedPatch patch = _unacknowledgedPatch;
            ReportedPatchAttempt attempt = new(Guid.NewGuid(), patch);
            attempt.Timer = new System.Threading.Timer(
                _ => _ = HandleReportedPatchTimeoutAsync(attempt),
                null,
                ReportedPatchTimeoutSchedule(_reportedPatchTimeoutAttempt),
                Timeout.InfiniteTimeSpan);
            _reportedPatchAttempt = attempt;
            return attempt;
        }

        // Must be called while holding _reportedPatchLock. Combines a prefix of the pending patches into one patch, which stays
        // unchanged until its outcome is known.
        private UnacknowledgedReportedPatch CreateUnacknowledgedPatch(ulong ifMatch)
        {
            JsonObject payload = _pendingReportedPatches[0].Patch.DeepClone().AsObject();
            byte[] payloadBytes = JsonSerializer.SerializeToUtf8Bytes(payload);
            int patchCount = 1;
            while (patchCount < _pendingReportedPatches.Count)
            {
                JsonObject combined = payload.DeepClone().AsObject();
                if (!TryCombineMergePatches(combined, _pendingReportedPatches[patchCount].Patch))
                {
                    break;
                }

                // Patches that IoT hub would accept one at a time could be rejected as one that is too large, so the rest are
                // sent separately.
                byte[] combinedBytes = JsonSerializer.SerializeToUtf8Bytes(combined);
                if (combinedBytes.Length > MaxCoalescedReportedPatchSize)
                {
                    break;
                }

                payload = combined;
                payloadBytes = combinedBytes;
                patchCount++;
            }

            UnacknowledgedReportedPatch patch = new(ifMatch, _pendingReportedPatches.GetRange(0, patchCount), payloadBytes);
            foreach (PendingReportedPatch pendingPatch in patch.Patches)
            {
                pendingPatch.IsSendStarted = true;
            }

            return patch;
        }

        // Must be called while holding _reportedPatchLock. The unacknowledged patch stays unless the caller resolves it.
        private void EndReportedPatchAttempt(ReportedPatchAttempt attempt)
        {
            _reportedPatchAttempt = null;
            attempt.Timer?.Dispose();

            // Callbacks registered on this token run asynchronously so that they never run while holding the lock.
            _ = attempt.Cancellation.CancelAsync();
        }

        // Combines a JSON merge patch (RFC 7396) into another, in place, so that it has the same effect as applying both in order.
        // Returns false if no single merge patch has that effect. The first patch may be partially modified in that case.
        private static bool TryCombineMergePatches(JsonObject first, JsonObject second)
        {
            foreach (KeyValuePair<string, JsonNode?> property in second)
            {
                if (property.Value is JsonObject secondChild)
                {
                    if (!first.TryGetPropertyValue(property.Key, out JsonNode? firstValue))
                    {
                        first[property.Key] = secondChild.DeepClone();
                    }
                    else if (firstValue is JsonObject firstChild)
                    {
                        if (!TryCombineMergePatches(firstChild, secondChild))
                        {
                            return false;
                        }
                    }
                    else
                    {
                        // The first patch replaces or removes this property, and the second merges into what the first left. If
                        // the property was an object to begin with, a single merge patch would merge into that object instead.
                        return false;
                    }
                }
                else
                {
                    first[property.Key] = property.Value?.DeepClone();
                }
            }

            return true;
        }

        private void SendReportedPatchAttempt(ReportedPatchAttempt? attempt)
        {
            if (attempt != null)
            {
                _ = PublishReportedPatchAttemptAsync(attempt);
            }

            RequestReportedGetIfNeeded();
        }

        // Fetches IoT hub's version of the reported properties if the next reported patch waits for it. The response is handled
        // by HandleGetTwinResponseAsync like any other (see ApplyReportedVersionFromGet). Must be called without holding any of
        // this client's locks.
        private void RequestReportedGetIfNeeded()
        {
            bool getReported;
            lock (_reportedPatchLock)
            {
                if (_isDisposed || !_isAwaitingReportedGet || _isReportedGetRequested || !IsConnected() || IsClassicConnection())
                {
                    return;
                }

                Guid? connectionCorrelationId = _connection.ConnectionCorrelationId;
                if (connectionCorrelationId != null && (connectionCorrelationId == _lostConnectionCorrelationId || _featuresStartedConnectionCorrelationId != connectionCorrelationId))
                {
                    return;
                }

                _isReportedGetRequested = true;
                getReported = _isReportedSectionNeeded;
            }

            _ = FetchReportedVersionAsync(getReported);
        }

        private async Task FetchReportedVersionAsync(bool getReported)
        {
            try
            {
                // Every GET response carries IoT hub's version of the reported properties (twin protocol §4.4 rule 5), so unless
                // the reported section is needed, this joins a GET that is already in flight (for example, the connect sync's)
                // rather than sending another one.
                Trace.TraceInformation("Getting IoT hub's version of the reported properties before sending a reported properties patch.");
                await GetTwinCoreAsync(getReported, getDesired: false, 0, 0, CancellationToken.None).ConfigureAwait(false);
            }
            catch (Exception e)
            {
                // The GET is requested again once this client starts its features on the next connection.
                Trace.TraceWarning("Failed to get IoT hub's version of the reported properties: {0}", e);
                lock (_reportedPatchLock)
                {
                    _isReportedGetRequested = false;
                }

                return;
            }

            lock (_reportedPatchLock)
            {
                _isReportedGetRequested = false;
            }

            // The response may have led to a patch attempt that IoT hub already answered with a VERSION_MISMATCH that needs
            // another GET, while this one still counted as requested.
            RequestReportedGetIfNeeded();
        }

        private async Task PublishReportedPatchAttemptAsync(ReportedPatchAttempt attempt)
        {
            MqttPublish publish = IsClassicConnection() ? CreateClassicReportedPatchPublish(attempt) : CreateReportedPatchPublish(attempt);

            try
            {
                Trace.TraceInformation("Publishing 'PatchReported' request on topic " + publish.Topic);

                // The connection client returns the PUBACK as-is, so a rejected request must be surfaced here.
                MqttPublishAck puback = await _connection.PublishAsync(publish, attempt.Cancellation.Token);
                MqttAckValidator.ThrowIfPubackHasErrorCode(puback);
            }
            catch (OperationCanceledException) when (attempt.Cancellation.IsCancellationRequested)
            {
                // The attempt already ended (for example, the connection was lost), so it must not be sent.
            }
            catch (Exception e) when (IsTransientPublishFailure(e))
            {
                // For example, the connection dropped while this QoS 0 request was being written, possibly before this client
                // learns that the connection was lost. Like a request that IoT hub never received, the attempt stays in flight:
                // it is sent again after the next connect sync once the connection loss arrives, or when it times out otherwise.
                Trace.TraceWarning("Failed to publish a reported properties patch. It will be sent again: {0}", e);
            }
            catch (Exception e)
            {
                ReportedPatchAttempt? nextAttempt;
                lock (_reportedPatchLock)
                {
                    if (_reportedPatchAttempt != attempt)
                    {
                        return;
                    }

                    EndReportedPatchAttempt(attempt);
                    _unacknowledgedPatch = null;
                    _pendingReportedPatches.RemoveRange(0, attempt.Patches.Count);
                    MarkTwinStateChanged();
                    _reportedPatchCompletions.Enqueue(new ReportedPatchCompletedEventArgs() { Patch = ParsePatchPayload(attempt.Payload), Error = e });
                    nextAttempt = TryStartReportedPatchAttempt();
                }

                foreach (PendingReportedPatch pendingPatch in attempt.Patches)
                {
                    pendingPatch.Response?.TrySetException(e);
                }

                RaiseTwinEvents();

                SendReportedPatchAttempt(nextAttempt);
            }
        }

        private static bool IsTransientPublishFailure(Exception e)
        {
            return e is MqttClientNotConnectedException or OperationCanceledException
                || (e is DeviceException deviceException && deviceException.Retryability == ErrorRetryability.Retryable);
        }

        private MqttPublish CreateReportedPatchPublish(ReportedPatchAttempt attempt)
        {
            MqttPublish publish = new MqttPublish()
            {
                Topic = Mqttv5HubOutgoingTwinPublishTopic,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
                CorrelationData = attempt.PatchId.ToByteArray(bigEndian: true),
                Payload = new ReportedPatch()
                {
                    IfMatch = attempt.IfMatch,
                    Payload = ByteString.CopyFrom(attempt.Payload),
                }.ToByteArray(),
                ContentType = ProtobufContentType,
            };

            publish.UserProperties.Add(new("type", Encoding.UTF8.GetBytes("twin-reported-patch:1")));
            return publish;
        }

        private async Task HandleReportedPatchTimeoutAsync(ReportedPatchAttempt attempt)
        {
            lock (_reportedPatchLock)
            {
                if (_isDisposed || _reportedPatchAttempt != attempt)
                {
                    return;
                }
            }

            // If the device skipped subscribing on this connection, the subscription may be missing, which is why no response came.
            await RecheckDeviceSubscriptionAsync().ConfigureAwait(false);

            ReportedPatchAttempt? nextAttempt;
            lock (_reportedPatchLock)
            {
                if (_isDisposed || _reportedPatchAttempt != attempt)
                {
                    return;
                }

                EndReportedPatchAttempt(attempt);
                _reportedPatchTimeoutAttempt++;
                nextAttempt = TryStartReportedPatchAttempt();
            }

            Trace.TraceWarning("Timed out waiting for the response to a reported properties patch. Sending it again.");
            SendReportedPatchAttempt(nextAttempt);
        }

        private async Task RecheckDeviceSubscriptionAsync()
        {
            if (IsClassicConnection())
            {
                return;
            }

            try
            {
                await _connection.RecheckDeviceSubscriptionAsync(CancellationToken.None).ConfigureAwait(false);
            }
            catch (Exception e)
            {
                // For example, the connection was lost meanwhile. The request is sent again anyway.
                Trace.TraceWarning("Failed to check this device's subscription: {0}", e);
            }
        }

        private void HandleReportedPatchResponse(Guid patchId, ReportedPatchResponse response)
        {
            ReportedPatchAttempt? nextAttempt;
            List<PendingReportedPatch>? resolvedPatches = null;
            lock (_reportedPatchLock)
            {
                ReportedPatchAttempt? attempt = _reportedPatchAttempt;
                if (attempt == null || attempt.PatchId != patchId)
                {
                    // A response to an earlier attempt. The latest attempt carries the same patch.
                    Trace.TraceInformation("Dropping a reported properties patch response that does not match the reported properties patch in flight.");
                    return;
                }

                // Whatever the result, the response carries IoT hub's current version of the reported properties (or 0 if unknown).
                RecordAuthoritativeVersions(_connection.ConnectionCorrelationId, 0, response.Version);
                _reportedPatchTimeoutAttempt = 1;
                UnacknowledgedReportedPatch patch = attempt.Patch;
                bool isClassic = IsClassicConnection();

                switch (response.Result)
                {
                    case Result.Ok:
                        resolvedPatches = ResolveUnacknowledgedPatch(patch, response);
                        break;

                    case Result.VersionMismatch when !isClassic && response.Version == 0:
                        // IoT hub couldn't read its version, so the patch's outcome is found from a GET (twin protocol §4.5 rule 7).
                        Trace.TraceInformation("IoT hub couldn't tell its version of the reported properties. Getting it before sending the reported properties patch again.");
                        EndReportedPatchAttempt(attempt);
                        _isAwaitingReportedGet = true;
                        _isReportedSectionNeeded = true;
                        break;

                    case Result.VersionMismatch when !isClassic:
                        EndReportedPatchAttempt(attempt);
                        resolvedPatches = ApplyReportedVersionToUnacknowledgedPatch(response.Version, isFromGet: false);
                        break;

                    case Result.PayloadInvalid:
                    case Result.PayloadTooLarge:
                    case Result.VersionMismatch:
                        // IoT hub didn't apply the patch, and sending it again would fail the same way.
                        resolvedPatches = ResolveUnacknowledgedPatch(patch, response);
                        break;

                    default:
                        if (isClassic)
                        {
                            // MQTTv3 IoT hubs report each failure as final.
                            resolvedPatches = ResolveUnacknowledgedPatch(patch, response);
                        }
                        else
                        {
                            // INTERNAL_ERROR, THROTTLED, or a result this client doesn't know: the outcome is unknown, so the same
                            // patch is sent again once this attempt times out (twin protocol §4.5 rules 8 and 11).
                            Trace.TraceWarning("IoT hub responded to a reported properties patch with {0}. Sending it again once it times out.", response.Result);
                        }

                        break;
                }

                nextAttempt = TryStartReportedPatchAttempt();
            }

            CompleteResolvedPatches(resolvedPatches);
            SendReportedPatchAttempt(nextAttempt);
        }

        // Must be called while holding _reportedPatchLock. IoT hub revealed its version of the reported properties, either in a
        // VERSION_MISMATCH response to the unacknowledged patch or in a get twin response (twin protocol §4.4 rule 5 and §4.5
        // rule 6). Returns the pending patches that were resolved, if any.
        private List<PendingReportedPatch>? ApplyReportedVersionToUnacknowledgedPatch(ulong version, bool isFromGet)
        {
            if (version == 0)
            {
                return null;
            }

            bool wasAwaitingGet = _isAwaitingReportedGet;
            if (isFromGet)
            {
                _isAwaitingReportedGet = false;
                _isReportedSectionNeeded = false;
            }

            UnacknowledgedReportedPatch? patch = _unacknowledgedPatch;
            if (patch == null)
            {
                // A GET that this client requested replaces its version, since the reported properties may have been recreated
                // with a lower version. Otherwise, the GET may have been read before a patch that this device already knows of.
                _lastKnownReportedVersion = wasAwaitingGet && isFromGet ? version : Math.Max(_lastKnownReportedVersion, version);
                return null;
            }

            if (version == patch.IfMatch)
            {
                // IoT hub didn't apply the patch, so it is sent again as is (if no attempt is in flight already).
                return null;
            }

            if (version == patch.IfMatch + 1)
            {
                // IoT hub applied the patch, but its OK response was lost.
                Trace.TraceInformation("IoT hub already applied the reported properties patch at version {0}.", version);
                return ResolveUnacknowledgedPatch(patch, new ReportedPatchResponse() { Result = Result.Ok, Version = version });
            }

            // IoT hub's version moved on without this patch (for example, the device was deleted and created again), so the
            // patch is made again, along with any newer pending changes, against IoT hub's version.
            if (_reportedPatchAttempt != null)
            {
                EndReportedPatchAttempt(_reportedPatchAttempt);
            }

            _unacknowledgedPatch = null;
            if (isFromGet)
            {
                Trace.TraceWarning("IoT hub's version of the reported properties is {0}, which doesn't follow the reported properties patch's if-match {1}. Making the patch again.", version, patch.IfMatch);
                _lastKnownReportedVersion = version;
            }
            else
            {
                Trace.TraceWarning("IoT hub's version of the reported properties is {0}, which doesn't follow the reported properties patch's if-match {1}. Getting it before making the patch again.", version, patch.IfMatch);
                _isAwaitingReportedGet = true;
                _isReportedSectionNeeded = true;
            }

            return null;
        }

        // Must be called while holding _reportedPatchLock. The unacknowledged patch's outcome is known, so its pending patches are
        // removed and their completion is queued. Returns them, so that their waiters can be completed outside of the lock.
        private List<PendingReportedPatch> ResolveUnacknowledgedPatch(UnacknowledgedReportedPatch patch, ReportedPatchResponse response)
        {
            if (_reportedPatchAttempt != null)
            {
                EndReportedPatchAttempt(_reportedPatchAttempt);
            }

            _unacknowledgedPatch = null;
            _pendingReportedPatches.RemoveRange(0, patch.Patches.Count);
            if (response.Version != 0 && !IsClassicConnection())
            {
                _lastKnownReportedVersion = response.Version;
            }

            if (response.Result == Result.Ok)
            {
                lock (_reportedStateLock)
                {
                    lock (_twinStateLock)
                    {
                        // IoT hub applied these patches in order, so this device's copy of the reported properties has them too.
                        foreach (PendingReportedPatch pendingPatch in patch.Patches)
                        {
                            ApplyMergePatch(_reportedProperties, pendingPatch.Patch);
                        }
                    }

                    // Only the device writes its reported properties, so if it held the version before this patch, it now holds
                    // them in full at the patched version. If it already holds this version or a newer one (for example, from a
                    // get twin response that arrived first), its copy already has this patch. Otherwise, it can't tell which
                    // version its copy matches, so it no longer holds them in full. The next get twin request (or, for MQTTv3, the
                    // next connect sync) brings its copy up to date.
                    if (_localReportedVersion != 0 && response.Version == _localReportedVersion + 1)
                    {
                        AdvanceLocalReportedVersion(response.Version);
                    }
                    else if (_localReportedVersion != 0 && (response.Version == 0 || response.Version > _localReportedVersion + 1))
                    {
                        SetLocalReportedState(0, null);
                    }
                }
            }

            MarkTwinStateChanged();
            _reportedPatchCompletions.Enqueue(new ReportedPatchCompletedEventArgs() { Patch = ParsePatchPayload(patch.Payload), Response = response });
            foreach (PendingReportedPatch pendingPatch in patch.Patches)
            {
                pendingPatch.ResolvedResponse = response;
            }

            return patch.Patches;
        }

        // Must be called without holding any of this client's locks.
        private void CompleteResolvedPatches(List<PendingReportedPatch>? resolvedPatches)
        {
            if (resolvedPatches != null)
            {
                foreach (PendingReportedPatch pendingPatch in resolvedPatches)
                {
                    pendingPatch.Response?.TrySetResult(pendingPatch.ResolvedResponse!);
                }
            }

            RaiseTwinEvents();
        }

        // Applies IoT hub's version of the reported properties from a get twin response to the reported patch state.
        private void ApplyReportedVersionFromGet(ulong reportedVersion)
        {
            ReportedPatchAttempt? nextAttempt;
            List<PendingReportedPatch>? resolvedPatches;
            lock (_reportedPatchLock)
            {
                if (_isDisposed)
                {
                    return;
                }

                resolvedPatches = ApplyReportedVersionToUnacknowledgedPatch(reportedVersion, isFromGet: true);
                nextAttempt = TryStartReportedPatchAttempt();
            }

            CompleteResolvedPatches(resolvedPatches);
            SendReportedPatchAttempt(nextAttempt);
        }

        private static JsonObject ParsePatchPayload(byte[] payload)
        {
            return JsonNode.Parse(payload)!.AsObject();
        }
        // Must be called while holding _getTwinLock. Adds a call (or the desired properties resync) to the active GET if that GET
        // covers its request, and otherwise to the next GET. If isNewAttemptRequired, the active GET is sent again (now covering
        // this request too) even if an earlier attempt covers it, since the response to that attempt may never arrive.
        private void AddToGetTwinFetch(GetTwinRequest request, GetTwinWaiter? waiter, DesiredResync? resync, bool isNewAttemptRequired)
        {
            GetTwinFetch? active = _activeGetTwinFetch;
            if (active == null)
            {
                active = new GetTwinFetch(request);
                AttachToGetTwinFetch(active, waiter, resync);
                _activeGetTwinFetch = active;
                StartGetTwinAttempt(active);
            }
            else if (active.IsFailed || isNewAttemptRequired)
            {
                // A failed GET only waits for its timeout so that the resync isn't retried in a tight loop, so a new call
                // retries it straight away.
                active.Request = CombineGetTwinRequests(active.Request, request);
                AttachToGetTwinFetch(active, waiter, resync);
                StartGetTwinAttempt(active);
            }
            else if (CoversGetTwinRequest(active.Request, request))
            {
                AttachToGetTwinFetch(active, waiter, resync);
            }
            else
            {
                if (_nextGetTwinFetch == null)
                {
                    _nextGetTwinFetch = new GetTwinFetch(request);
                }
                else
                {
                    _nextGetTwinFetch.Request = CombineGetTwinRequests(_nextGetTwinFetch.Request, request);
                }

                AttachToGetTwinFetch(_nextGetTwinFetch, waiter, resync);
            }
        }

        private static void AttachToGetTwinFetch(GetTwinFetch fetch, GetTwinWaiter? waiter, DesiredResync? resync)
        {
            if (waiter != null)
            {
                waiter.Fetch = fetch;
                fetch.Waiters.Add(waiter);
            }

            if (resync != null)
            {
                fetch.Resync = resync;
            }
        }

        // Whether the response to a GET with fetchRequest also answers request. MQTTv3 IoT hubs always return the full twin.
        private bool CoversGetTwinRequest(GetTwinRequest fetchRequest, GetTwinRequest request)
        {
            return IsClassicConnection()
                || (CoversSection(fetchRequest.GetDesired, fetchRequest.IfNotMatchDesired, request.GetDesired, request.IfNotMatchDesired)
                    && CoversSection(fetchRequest.GetReported, fetchRequest.IfNotMatchReported, request.GetReported, request.IfNotMatchReported));

            // IoT hub returns a section's properties for an if-not-match version of 0, and for any other version that doesn't match.
            static bool CoversSection(bool fetchGets, ulong fetchIfNotMatch, bool gets, ulong ifNotMatch)
            {
                return !gets || (fetchGets && (fetchIfNotMatch == 0 || fetchIfNotMatch == ifNotMatch));
            }
        }

        // The request whose response answers both requests: it asks for every section that either asks for, with an
        // if-not-match version only where both ask for that section with the same one.
        private static GetTwinRequest CombineGetTwinRequests(GetTwinRequest first, GetTwinRequest second)
        {
            return new GetTwinRequest(
                first.GetDesired || second.GetDesired,
                first.GetReported || second.GetReported,
                CombineIfNotMatch(first.GetDesired, first.IfNotMatchDesired, second.GetDesired, second.IfNotMatchDesired),
                CombineIfNotMatch(first.GetReported, first.IfNotMatchReported, second.GetReported, second.IfNotMatchReported));

            static ulong CombineIfNotMatch(bool firstGets, ulong firstIfNotMatch, bool secondGets, ulong secondIfNotMatch)
            {
                if (!firstGets || !secondGets)
                {
                    return firstGets ? firstIfNotMatch : secondGets ? secondIfNotMatch : 0;
                }

                return firstIfNotMatch == secondIfNotMatch ? firstIfNotMatch : 0;
            }
        }

        // Must be called while holding _getTwinLock. A call stopped waiting for its response.
        private void RemoveGetTwinWaiter(GetTwinWaiter waiter)
        {
            GetTwinFetch? fetch = waiter.Fetch;
            if (fetch != null && fetch.Waiters.Remove(waiter))
            {
                waiter.Fetch = null;
                UpdateGetTwinFetchAfterRemoval(fetch);
            }
        }

        // Must be called while holding _desiredStateLock. The resync no longer needs a GET.
        private void DetachDesiredResyncFromGetTwinFetch(DesiredResync resync)
        {
            lock (_getTwinLock)
            {
                foreach (GetTwinFetch? fetch in new[] { _activeGetTwinFetch, _nextGetTwinFetch })
                {
                    if (fetch != null && fetch.Resync == resync)
                    {
                        fetch.Resync = null;
                        UpdateGetTwinFetchAfterRemoval(fetch);
                        return;
                    }
                }
            }
        }

        // Must be called while holding _getTwinLock, once a call or the resync no longer waits for this GET. A GET that nobody
        // needs is stopped (or never sent), and a GET that isn't sent yet only asks for what is still needed.
        private void UpdateGetTwinFetchAfterRemoval(GetTwinFetch fetch)
        {
            if (fetch.IsEnded)
            {
                return;
            }

            if (fetch.Waiters.Count == 0 && fetch.Resync == null)
            {
                EndGetTwinFetch(fetch);
            }
            else if (fetch == _nextGetTwinFetch)
            {
                fetch.Request = GetRequestOfWaiters(fetch)!.Value;
            }
        }

        // Must be called while holding _getTwinLock. The request that covers what each of the GET's waiters (and the resync)
        // asked for, or null if nobody waits for it.
        private static GetTwinRequest? GetRequestOfWaiters(GetTwinFetch fetch)
        {
            GetTwinRequest? request = fetch.Resync != null ? s_desiredResyncGetTwinRequest : null;
            foreach (GetTwinWaiter remaining in fetch.Waiters)
            {
                request = request == null ? remaining.Request : CombineGetTwinRequests(request.Value, remaining.Request);
            }

            return request;
        }

        // Must be called while holding _getTwinLock. Sends the first attempt of the active GET, or a new attempt (with a new ID,
        // so that responses to earlier attempts are dropped). A new attempt also carries everything waiting for the next GET.
        private void StartGetTwinAttempt(GetTwinFetch fetch)
        {
            if (fetch.IsEnded)
            {
                return;
            }

            GetTwinFetch? next = _nextGetTwinFetch;
            if (next != null && fetch == _activeGetTwinFetch)
            {
                _nextGetTwinFetch = null;
                fetch.Request = CombineGetTwinRequests(fetch.Request, next.Request);
                foreach (GetTwinWaiter waiter in next.Waiters)
                {
                    AttachToGetTwinFetch(fetch, waiter, null);
                }

                AttachToGetTwinFetch(fetch, null, next.Resync);
            }

            Guid getId = Guid.NewGuid();
            fetch.GetId = getId;
            fetch.IsFailed = false;
            fetch.Timer?.Dispose();
            fetch.Timer = null;
            GetTwinRequest request = fetch.Request;

            // An earlier attempt that is still waiting to be sent (for example, held until the device reconnects) is superseded
            // by this one, so it must never be sent.
            RetireGetTwinAttempt(fetch);
            CancellationTokenSource attemptCancellation = CancellationTokenSource.CreateLinkedTokenSource(fetch.Cancellation.Token);
            CancellationToken attemptCancellationToken = attemptCancellation.Token;
            fetch.AttemptCancellation = attemptCancellation;

            // The connection client may hold the publish until the device has reconnected, so it is sent off this thread. That
            // way, a caller can stop waiting for the response, and the publish is never sent while holding a lock.
            fetch.AttemptPublish = Task.Run(() => PublishGetTwinAsync(fetch, getId, request, attemptCancellationToken));
        }

        private async Task PublishGetTwinAsync(GetTwinFetch fetch, Guid getId, GetTwinRequest request, CancellationToken attemptCancellationToken)
        {
            // While the desired properties are resyncing, every GET must include them (twin protocol §4.3 rule 3), so that its
            // response can't leave this device's view of them behind.
            bool getDesired = request.GetDesired || Volatile.Read(ref _desiredResync) != null;
            MqttPublish publish = IsClassicConnection()
                ? CreateClassicGetTwinPublish(getId)
                : CreateGetTwinPublish(
                    getId,
                    request.GetReported ? getDesired ? Sections.Both : Sections.Reported : getDesired ? Sections.Desired : Sections.Unspecified,
                    request.GetDesired ? request.IfNotMatchDesired : 0,
                    request.IfNotMatchReported);

            try
            {
                lock (_getTwinLock)
                {
                    // The GET ended, or a newer attempt superseded this one, before this attempt got to be sent.
                    if (fetch.IsEnded || fetch.GetId != getId)
                    {
                        return;
                    }
                }

                Trace.TraceInformation("Publishing 'GetTwin' request on topic " + publish.Topic);

                // The connection client returns the PUBACK as-is, so a rejected request must be surfaced here.
                MqttPublishAck puback = await _connection.PublishAsync(publish, attemptCancellationToken);
                MqttAckValidator.ThrowIfPubackHasErrorCode(puback);
                lock (_getTwinLock)
                {
                    // For example, the response already arrived.
                    if (fetch.IsEnded || fetch.GetId != getId)
                    {
                        return;
                    }

                    // The request went out on the current connection or an earlier one. If the current one was already lost,
                    // HandleConnectionLost may have run before this attempt counted as sent, so its response can never arrive.
                    Guid? connectionCorrelationId = _connection.ConnectionCorrelationId;
                    if (connectionCorrelationId == null || connectionCorrelationId != _getTwinLostConnectionCorrelationId)
                    {
                        fetch.SentGetId = getId;
                        fetch.SentConnectionCorrelationId = connectionCorrelationId;

                        // Only once sent, so that a request that is waiting for the device to reconnect isn't sent again.
                        ArmGetTwinTimer(fetch, getId);
                        return;
                    }

                    ResendGetTwinFetchAfterConnectionLoss(fetch);
                }
            }
            catch (OperationCanceledException) when (attemptCancellationToken.IsCancellationRequested)
            {
                // The GET already ended, or a newer attempt superseded this one.
            }
            catch (Exception e)
            {
                Trace.TraceWarning("Failed to publish a get twin request: {0}", e);
                FailGetTwinFetchAttempt(getId, e);
            }
        }

        // Must be called while holding _getTwinLock. Cancels the latest attempt (if any), so that it is never sent if it is still
        // waiting to be, and then disposes its cancellation source, which unregisters it from the GET's cancellation. That waits
        // until the cancellation callbacks have run and the attempt's publish has finished, since either may still use it.
        private static void RetireGetTwinAttempt(GetTwinFetch fetch)
        {
            CancellationTokenSource? attemptCancellation = fetch.AttemptCancellation;
            if (attemptCancellation == null)
            {
                return;
            }

            fetch.AttemptCancellation = null;
            Task cancelled = attemptCancellation.CancelAsync();
            Task published = fetch.AttemptPublish;
            _ = Task.WhenAll(cancelled, published).ContinueWith(
                _ => attemptCancellation.Dispose(),
                CancellationToken.None,
                TaskContinuationOptions.ExecuteSynchronously,
                TaskScheduler.Default);
        }

        // Must be called while holding _getTwinLock.
        private void ArmGetTwinTimer(GetTwinFetch fetch, Guid getId)
        {
            fetch.Timer?.Dispose();
            TimeSpan timeout = fetch.Resync != null ? DesiredResyncTimeoutSchedule(fetch.Attempt) : GetTwinTimeoutSchedule(fetch.Attempt);
            fetch.Timer = new System.Threading.Timer(
                _ => _ = HandleGetTwinTimeoutAsync(fetch, getId),
                null,
                timeout,
                Timeout.InfiniteTimeSpan);
        }

        private async Task HandleGetTwinTimeoutAsync(GetTwinFetch fetch, Guid getId)
        {
            lock (_getTwinLock)
            {
                if (_isDisposed || fetch.IsEnded || fetch.GetId != getId)
                {
                    return;
                }
            }

            // If the device skipped subscribing on this connection, the subscription may be missing, which is why no response came.
            await RecheckDeviceSubscriptionAsync().ConfigureAwait(false);

            DesiredResync? resync;
            lock (_getTwinLock)
            {
                if (_isDisposed || fetch.IsEnded || fetch.GetId != getId)
                {
                    return;
                }

                resync = fetch.Resync;
            }

            if (resync != null)
            {
                // A resync doesn't outlive its connection. _desiredStateLock must be taken before _getTwinLock.
                lock (_desiredStateLock)
                {
                    DiscardDesiredResyncFromPreviousConnection(_connection.ConnectionCorrelationId);
                }
            }

            lock (_getTwinLock)
            {
                if (_isDisposed || fetch.IsEnded || fetch.GetId != getId)
                {
                    return;
                }

                Trace.TraceWarning("Timed out waiting for the response to a get twin request. Sending it again.");
                fetch.Attempt++;
                StartGetTwinAttempt(fetch);
            }
        }

        // The latest attempt of the active GET failed (for example, IoT hub rejected it), so the calls waiting for it fail. If the
        // resync is waiting for it too, it is sent again once it times out, or sooner if another call needs a GET meanwhile.
        private void FailGetTwinFetchAttempt(Guid getId, Exception exception)
        {
            List<GetTwinWaiter> failed;
            lock (_getTwinLock)
            {
                GetTwinFetch? fetch = _activeGetTwinFetch;
                if (fetch == null || fetch.GetId != getId)
                {
                    return;
                }

                failed = TakeGetTwinWaiters(fetch);
                if (fetch.Resync == null)
                {
                    EndGetTwinFetch(fetch);
                }
                else if (_nextGetTwinFetch != null)
                {
                    StartGetTwinAttempt(fetch);
                }
                else
                {
                    fetch.IsFailed = true;
                    if (fetch.Timer == null)
                    {
                        ArmGetTwinTimer(fetch, getId);
                    }
                }
            }

            foreach (GetTwinWaiter waiter in failed)
            {
                waiter.Response.TrySetException(exception);
            }
        }

        // Must be called while holding _getTwinLock.
        private static List<GetTwinWaiter> TakeGetTwinWaiters(GetTwinFetch fetch)
        {
            List<GetTwinWaiter> waiters = new(fetch.Waiters);
            fetch.Waiters.Clear();
            foreach (GetTwinWaiter waiter in waiters)
            {
                waiter.Fetch = null;
            }

            return waiters;
        }

        // Must be called while holding _getTwinLock. Once the active GET ends, the next one is sent.
        private void EndGetTwinFetch(GetTwinFetch fetch)
        {
            if (fetch.IsEnded)
            {
                return;
            }

            fetch.IsEnded = true;
            fetch.Timer?.Dispose();

            // Callbacks registered on these tokens run asynchronously so that they never run while holding the lock.
            _ = fetch.Cancellation.CancelAsync();
            RetireGetTwinAttempt(fetch);

            if (_nextGetTwinFetch == fetch)
            {
                _nextGetTwinFetch = null;
            }

            if (_activeGetTwinFetch == fetch)
            {
                // Once disposed, the next GET is never sent; it is left for AbandonAllGetTwinFetches to fail its waiters.
                if (_isDisposed)
                {
                    _activeGetTwinFetch = null;
                    return;
                }

                _activeGetTwinFetch = _nextGetTwinFetch;
                _nextGetTwinFetch = null;
                if (_activeGetTwinFetch != null)
                {
                    StartGetTwinAttempt(_activeGetTwinFetch);
                }
            }
        }

        // Ends the active GET if its latest attempt has this ID, and returns who was waiting for its response.
        private bool TryTakeGetTwinFetch(
            Guid getId,
            [System.Diagnostics.CodeAnalysis.NotNullWhen(true)] out List<GetTwinWaiter>? waiters,
            out DesiredResync? resync,
            out bool isSent,
            out Guid? sentConnectionCorrelationId,
            out long abandonment)
        {
            lock (_getTwinLock)
            {
                abandonment = _getTwinAbandonment;
                GetTwinFetch? fetch = _activeGetTwinFetch;
                if (fetch == null || fetch.GetId != getId)
                {
                    waiters = null;
                    resync = null;
                    isSent = false;
                    sentConnectionCorrelationId = null;
                    return false;
                }

                waiters = TakeGetTwinWaiters(fetch);
                resync = fetch.Resync;
                isSent = fetch.SentGetId == getId;
                sentConnectionCorrelationId = fetch.SentConnectionCorrelationId;
                EndGetTwinFetch(fetch);
                return true;
            }
        }

        // Delivers the response to the active GET whose latest attempt has this ID (if any) to the resync and the calls waiting for it.
        private async Task HandleGetTwinResponseAsync(Guid getId, TwinGetResponse response, bool isClassic, Guid? receivedConnectionCorrelationId)
        {
            JsonObject? desired;
            JsonObject? reported;
            try
            {
                desired = response.HasDesiredPayload ? ParseSectionPayload(response.DesiredPayload) : null;
                reported = response.HasReportedPayload ? ParseSectionPayload(response.ReportedPayload) : null;
            }
            catch (JsonException e)
            {
                Trace.TraceWarning("Received a get twin response with a malformed twin section: {0}", e);
                FailGetTwinFetchAttempt(getId, e);
                return;
            }

            if (!TryTakeGetTwinFetch(getId, out List<GetTwinWaiter>? waiters, out DesiredResync? resync, out bool isSent, out Guid? sentConnectionCorrelationId, out long abandonment))
            {
                Trace.TraceInformation("Dropping a get twin response that does not match the outstanding get twin request.");
                return;
            }

            GetTwinResponseReceived?.Invoke();

            // A response that is handled once the connection that it arrived on, that its GET was sent on, or (for a resync's GET)
            // that the resync started on was replaced, for example by one as a different identity, describes a twin that this
            // device may no longer have. It is dropped, and the calls sharing it send their request again on the current
            // connection, as if the connection had been lost before it arrived. The connection is checked and the response applied while holding _desiredStateLock, which a new
            // connection's connect sync also holds while it replaces the resync and records the versions it starts from, so the
            // two never interleave.
            DesiredStateOutcome outcome = new();
            bool isFromReplacedConnection;
            try
            {
                lock (_desiredStateLock)
                {
                    Guid? connectionCorrelationId = _connection.ConnectionCorrelationId;
                    isFromReplacedConnection = receivedConnectionCorrelationId != connectionCorrelationId
                        || (isSent && sentConnectionCorrelationId != connectionCorrelationId)
                        || (resync != null && resync.ConnectionCorrelationId != connectionCorrelationId);
                    if (isFromReplacedConnection)
                    {
                        DiscardDesiredResyncFromPreviousConnection(connectionCorrelationId);
                        if (resync != null && resync == _desiredResync)
                        {
                            // A resync of the current connection (for example, one that a desired patch on it started) had joined
                            // this GET, so it needs a GET of its own.
                            RequestDesiredResyncGet(resync, isNewAttemptRequired: false);
                        }
                    }
                    else
                    {
                        GetTwinResponseConnectionChecked?.Invoke();
                        RecordAuthoritativeVersions(connectionCorrelationId, response.DesiredVersion, response.ReportedVersion);

                        // The resync goes first, since it may find this device's copy of the twin invalid (see ResetLocalDesiredVersionIfInvalid).
                        if (resync != null)
                        {
                            ApplyDesiredResyncGetResponse(resync, response, desired, outcome);
                        }

                        if (resync == null && desired != null && _desiredResync != null)
                        {
                            // Every GET sent while resyncing includes the desired properties, so this one answers the resync too
                            // (twin protocol §4.3 rule 4).
                            ApplyDesiredResyncGetResponse(_desiredResync, response, desired, outcome);
                        }

                        if (desired != null && waiters.Any(waiter => waiter.Request.GetDesired))
                        {
                            // The application fetched the desired properties, so this device's view of them is now at least this
                            // version (twin protocol §4.4 rule 4).
                            AdvanceLocalDesiredVersion(response.DesiredVersion, desired, isPatch: false);
                        }

                        if (reported != null && waiters.Any(waiter => waiter.Request.GetReported))
                        {
                            AdvanceLocalReportedVersion(response.ReportedVersion, reported);
                        }
                    }
                }
            }
            catch (Exception e)
            {
                // These calls are no longer attached to any GET, so nothing else would complete them (for example, when a
                // malformed patch that the resync buffered fails to parse).
                foreach (GetTwinWaiter waiter in waiters)
                {
                    waiter.Response.TrySetException(e);
                }

                throw;
            }

            if (isFromReplacedConnection)
            {
                Trace.TraceInformation("Dropping a get twin response that arrived after the connection it was requested on was replaced. Sending the request again.");
                ResendGetTwinRequests(waiters, abandonment);
                return;
            }

            if (!isClassic)
            {
                // Before completing the calls, so that the reported patch that waited for this GET is made first.
                ApplyReportedVersionFromGet(response.ReportedVersion);
            }

            foreach (GetTwinWaiter waiter in waiters)
            {
                GetTwinRequest request = waiter.Request;
                waiter.Response.TrySetResult(new DeviceTwin()
                {
                    Desired = IsSectionIncluded(request.GetDesired, request.IfNotMatchDesired, response.DesiredVersion, desired)
                        ? desired!.DeepClone().AsObject()
                        : null,
                    Reported = IsSectionIncluded(request.GetReported, request.IfNotMatchReported, response.ReportedVersion, reported)
                        ? reported!.DeepClone().AsObject()
                        : null,
                    DesiredVersion = response.DesiredVersion,
                    ReportedVersion = response.ReportedVersion,
                });
            }

            await CompleteAsync(outcome);

            // Each call only gets the sections it asked for, without those its if-not-match versions exclude, as if IoT hub had
            // answered its request alone. MQTTv3 IoT hubs don't support if-not-match, so this client applies it for them.
            bool IsSectionIncluded(bool isRequested, ulong ifNotMatch, ulong version, JsonObject? properties)
            {
                return isRequested
                    && properties != null
                    && (ifNotMatch == 0 || (isClassic ? ifNotMatch < version : ifNotMatch != version));
            }
        }

        // The response that these calls waited for was dropped since its connection was replaced, so they wait for a new GET
        // instead, which goes out on the current connection (or the next one). If every pending GET was abandoned since these
        // calls were detached from theirs (abandonment is the count at that time), they fail as the abandonment failed the others.
        private void ResendGetTwinRequests(List<GetTwinWaiter> waiters, long abandonment)
        {
            List<GetTwinWaiter> failed = new();
            Func<Exception> createException = () => new ObjectDisposedException(nameof(TwinClient));
            lock (_getTwinLock)
            {
                bool wasAbandoned = _getTwinAbandonment != abandonment;
                if (wasAbandoned)
                {
                    createException = _createGetTwinAbandonedException!;
                }

                foreach (GetTwinWaiter waiter in waiters)
                {
                    if (waiter.IsAbandoned || waiter.Response.Task.IsCompleted)
                    {
                        continue;
                    }

                    if (_isDisposed || wasAbandoned)
                    {
                        failed.Add(waiter);
                    }
                    else
                    {
                        AddToGetTwinFetch(waiter.Request, waiter, null, isNewAttemptRequired: false);
                    }
                }
            }

            foreach (GetTwinWaiter waiter in failed)
            {
                waiter.Response.TrySetException(createException());
            }
        }

        // Twin exchanges can't outlive the connection they were sent on, since IoT hub never sends their responses on a later one.
        private void HandleConnectionLost()
        {
            // A GET that is still waiting to be sent (for example, one made while reconnecting) is sent on the next connection
            // instead. So is a GET whose response the lost connection took with it, if any call still waits for it. The resync
            // (if any) ends along with the connection.
            lock (_getTwinLock)
            {
                _getTwinLostConnectionCorrelationId = _connection.ConnectionCorrelationId;
                GetTwinFetch? active = _activeGetTwinFetch;
                if (active != null && active.GetId != null && active.SentGetId == active.GetId)
                {
                    ResendGetTwinFetchAfterConnectionLoss(active);
                }
            }

            // The unacknowledged patch and the pending patches are kept, and the unacknowledged patch is sent again, unchanged, once
            // this client starts its features on the next connection (twin protocol §4.7). A classic IoT hub's patches carry no
            // if-match, so there the patch is made again instead, combining any patches made in the meantime.
            ReportedPatchAttempt? nextAttempt;
            lock (_reportedPatchLock)
            {
                _lostConnectionCorrelationId = _connection.ConnectionCorrelationId;
                if (_reportedPatchAttempt != null)
                {
                    EndReportedPatchAttempt(_reportedPatchAttempt);
                }

                if (IsClassicConnection())
                {
                    _unacknowledgedPatch = null;
                }

                _reportedPatchTimeoutAttempt = 1;
                nextAttempt = TryStartReportedPatchAttempt();
            }

            SendReportedPatchAttempt(nextAttempt);

            lock (_desiredStateLock)
            {
                CancelDesiredResync();
            }
        }

        // The device's copy of its twin belongs to the identity it came from, so it is discarded before the device announces
        // its presence as a different identity. The connect sync (if any) then fetches the new identity's twin in full. Pending
        // reported properties patches are kept and made again against the new identity's version of the reported properties.
        private void HandleHubIdentityChanged()
        {
            if (_isDisposed)
            {
                return;
            }

            Trace.TraceInformation("This device is connecting as a different identity, so discarding its copy of the twin.");
            lock (_desiredStateLock)
            {
                CancelDesiredResync();
                lock (_twinStateLock)
                {
                    _localDesiredVersion = 0;
                    _desiredProperties = new JsonObject();
                    _isTwinStateChanged = true;
                }
            }

            lock (_reportedStateLock)
            {
                SetLocalReportedState(0, new JsonObject());
            }

            lock (_reportedPatchLock)
            {
                // The unacknowledged patch's if-match is a version of the previous identity's reported properties.
                if (_reportedPatchAttempt != null)
                {
                    EndReportedPatchAttempt(_reportedPatchAttempt);
                }

                _unacknowledgedPatch = null;
                _lastKnownReportedVersion = 0;
                _isAwaitingReportedGet = false;
                _isReportedSectionNeeded = false;
            }

            // A GET attempt still waiting to be sent was built for the previous IoT hub, which may use a different protocol (for
            // example, after re-provisioning from an MQTTv3 IoT hub to an MQTTv5 one). The connection context already
            // describes the new IoT hub, so a new attempt is built for it instead. Calls that joined a GET on an MQTTv3 IoT hub
            // weren't combined into its request (that IoT hub always returns the full twin), so the request is rebuilt from them.
            lock (_getTwinLock)
            {
                GetTwinFetch? active = _activeGetTwinFetch;
                if (active != null && active.GetId != null && active.SentGetId != active.GetId)
                {
                    active.Request = GetRequestOfWaiters(active) ?? active.Request;
                    StartGetTwinAttempt(active);
                }
            }

            RaiseTwinEvents();
        }

        // Must be called while holding _getTwinLock. The latest attempt of this GET went out on a connection that was lost, so its
        // response can never arrive. If any call still waits for it, a new attempt is sent once the device has reconnected (the
        // connection client holds it until then, and fails it if the application disconnects or the client faults meanwhile).
        // Otherwise, the GET only served the resync, which ends along with the connection.
        private void ResendGetTwinFetchAfterConnectionLoss(GetTwinFetch fetch)
        {
            if (fetch.Waiters.Count == 0)
            {
                EndGetTwinFetch(fetch);
                return;
            }

            Trace.TraceInformation("The connection to IoT hub was lost before the response to a get twin request arrived. Sending it again once reconnected.");
            fetch.SentGetId = null;
            fetch.SentConnectionCorrelationId = null;
            fetch.Attempt = 1;
            StartGetTwinAttempt(fetch);
        }

        // Nothing will bring the connection back unless the application connects again, so a GET waiting to be sent (or sent
        // again) once reconnected must fail now. Otherwise, an attempt that is queued but not yet handed to the connection
        // client could fail with an unrelated error, or be sent on a connection the application makes later.
        private void HandleConnectionAbandoned(Exception exception)
        {
            AbandonAllGetTwinFetches(() => exception);
        }

        private void AbandonAllGetTwinFetches(Func<Exception> createException)
        {
            List<GetTwinWaiter> abandoned = new();
            lock (_getTwinLock)
            {
                _getTwinAbandonment++;
                _createGetTwinAbandonedException = createException;

                // The next GET first, so that ending the active one doesn't send it.
                foreach (GetTwinFetch? fetch in new[] { _nextGetTwinFetch, _activeGetTwinFetch })
                {
                    if (fetch != null)
                    {
                        abandoned.AddRange(TakeGetTwinWaiters(fetch));
                        EndGetTwinFetch(fetch);
                    }
                }
            }

            foreach (GetTwinWaiter waiter in abandoned)
            {
                waiter.Response.TrySetException(createException());
            }
        }

        private void EnsureConnected()
        {
            if (!IsConnected())
            {
                throw new NotSupportedException("Must be connected before calling this method.");
            }
        }

        private bool IsConnected()
        {
            return _connection.GetCurrentConnectionContext() != null && _connection.IsConnectionTargetSet;
        }

        private async Task HandleReceivedMqttPublish(MqttPublishReceivedEventArgs args)
        {
            try
            {
                await HandleReceivedMqttPublishCoreAsync(args);
            }
            finally
            {
                RaiseTwinEvents();
            }
        }

        private async Task HandleReceivedMqttPublishCoreAsync(MqttPublishReceivedEventArgs args)
        {
            // The connection that the publish arrived on, read before a reconnect can get to replace it.
            Guid? receivedConnectionCorrelationId = _connection.ConnectionCorrelationId;
            if (args.Publish.Topic.StartsWith(ClassicTwinTopicPrefix, StringComparison.Ordinal))
            {
                await HandleReceivedClassicPublishAsync(args.Publish, receivedConnectionCorrelationId);
                return;
            }

            if (!args.Publish.Topic.StartsWith("ih/", StringComparison.Ordinal) || !args.Publish.Topic.EndsWith("/dev/twin", StringComparison.Ordinal))
            {
                // The publish is not relevant to this client, so ignore it. This check needs to happen prior to checking the deviceId within the topic b/c deviceId is
                // not available until after provisioning finishes and this client may be setup prior to provisioning. This allows this client to ignore DPS
                // publishes without needing to know the deviceId.
                return;
            }

            var connectionContext = _connection.GetCurrentConnectionContext();

            if (connectionContext == null)
            {
                // Should never happen?
                Trace.TraceWarning("Cannot handle a received MQTT message while disconnected");
                return;
            }

            if (!args.Publish.Topic.Equals(Mqttv5HubIncomingTwinPublishTopic.Replace(IConnectionClient.DeviceIdPlaceholder, connectionContext.DeviceId, StringComparison.Ordinal), StringComparison.Ordinal))
            {
                // This message wasn't for this device so ignore it
                return;
            }

            if (!args.Publish.UserProperties.TryGetType(out string? type, out int? typeVersion))
            {
                Trace.TraceWarning("Received a twin message, but it is either missing the message type or the message type is malformed. Ignoring it.");
                return;
            }

            if (typeVersion != 1)
            {
                // The service may increment the protocol version of these messages over time. For now, there is only the one version, though
                Trace.TraceWarning("Received a twin message whose type version ({0}) is not supported by this client (supported version: {1}). You may need to upgrade this library's version to handle this kind of message. Ignoring it.", typeVersion, 1);
                return;
            }

            if (type.Equals("twin-get-response", StringComparison.Ordinal))
            {
                if (!GuidExtensions.TryParseBytes(args.Publish.CorrelationData, out Guid? getResponseCorrelationData))
                {
                    Trace.TraceWarning("Received a get twin response with missing or malformed correlation data. Ignoring it.");
                    return;
                }

                TwinGetResponse twinGetResponse;
                try
                {
                    twinGetResponse = TwinGetResponse.Parser.ParseFrom(args.Publish.PayloadAsReadOnlySequence);
                }
                catch (InvalidProtocolBufferException e)
                {
                    // If this was the response to an outstanding request, the request is sent again once it times out.
                    Trace.TraceWarning("Received a malformed get twin response. Ignoring it: {0}", e);
                    return;
                }

                await HandleGetTwinResponseAsync(getResponseCorrelationData.Value, twinGetResponse, isClassic: false, receivedConnectionCorrelationId);
            }
            else if (type.Equals("twin-reported-patch-response", StringComparison.Ordinal))
            {
                if (!GuidExtensions.TryParseBytes(args.Publish.CorrelationData, out Guid? patchId))
                {
                    Trace.TraceWarning("Dropping a reported properties patch response without a valid correlation ID.");
                    return;
                }

                ReportedPatchResponse reportedPatchResponse;
                try
                {
                    reportedPatchResponse = ReportedPatchResponse.Parser.ParseFrom(args.Publish.PayloadAsReadOnlySequence);
                }
                catch (InvalidProtocolBufferException e)
                {
                    // The patch is sent again once its response times out.
                    Trace.TraceWarning("Dropping a malformed reported properties patch response: {0}", e);
                    return;
                }

                HandleReportedPatchResponse(patchId.Value, reportedPatchResponse);
            }
            else if (type.Equals("desired-patch", StringComparison.Ordinal))
            {
                if (!_connection.IsDesiredUpdatesEnabled)
                {
                    // Desired properties updates are disabled, so the device ignores desired patches (twin protocol §4.1).
                    return;
                }

                DesiredPatch receivedDesiredPatch;
                try
                {
                    receivedDesiredPatch = DesiredPatch.Parser.ParseFrom(args.Publish.PayloadAsReadOnlySequence);
                }
                catch (InvalidProtocolBufferException e)
                {
                    // If this was a patch, the next one reveals the gap and resyncs the desired properties.
                    Trace.TraceWarning("Dropping a malformed desired properties patch: {0}", e);
                    return;
                }

                // Desired patches carry no correlation data. IoT hub only sends them for the current session, so they belong to
                // the connection that they arrived on.
                Guid? connectionCorrelationId = receivedConnectionCorrelationId;
                RecordAuthoritativeVersions(connectionCorrelationId, receivedDesiredPatch.Version, 0);

                DesiredStateOutcome outcome = new();
                lock (_desiredStateLock)
                {
                    if (connectionCorrelationId != _connection.ConnectionCorrelationId)
                    {
                        // The connection that this patch arrived on was replaced meanwhile.
                        return;
                    }

                    DiscardDesiredResyncFromPreviousConnection(connectionCorrelationId);
                    ProcessDesiredPatch(receivedDesiredPatch, connectionCorrelationId, outcome);
                }

                await CompleteAsync(outcome);
            }
        }

        private void RecordAuthoritativeVersions(Guid? connectionCorrelationId, ulong desiredVersion, ulong reportedVersion)
        {
            lock (_authoritativeVersionsLock)
            {
                if (_authoritativeVersions == null || _authoritativeVersions.ConnectionCorrelationId != connectionCorrelationId)
                {
                    _authoritativeVersions = new AuthoritativeVersions(connectionCorrelationId);
                }

                // IoT hub's versions never decrease, so an older one is from a message that IoT hub sent earlier.
                _authoritativeVersions.Desired = Math.Max(_authoritativeVersions.Desired, desiredVersion);
                _authoritativeVersions.Reported = Math.Max(_authoritativeVersions.Reported, reportedVersion);
            }
        }

        private ulong? GetAuthoritativeVersion(bool desired)
        {
            lock (_authoritativeVersionsLock)
            {
                if (_authoritativeVersions == null || _authoritativeVersions.ConnectionCorrelationId != _connection.ConnectionCorrelationId)
                {
                    return null;
                }

                ulong version = desired ? _authoritativeVersions.Desired : _authoritativeVersions.Reported;

                // IoT hub's versions are never 0, so 0 means IoT hub has not revealed this section's version yet.
                return version == 0 ? null : version;
            }
        }
        // Must be called while holding _desiredStateLock.
        private void ProcessDesiredPatch(DesiredPatch patch, Guid? connectionCorrelationId, DesiredStateOutcome outcome)
        {
            if (_desiredResync != null)
            {
                if (!patch.HasPayload)
                {
                    // A version probe. The resync's GET may have been sent before IoT hub had this version (since the resync may
                    // share the application's GET), so the resync only ends once it has observed at least this version.
                    _desiredResync.MinimumDesiredVersion = Math.Max(_desiredResync.MinimumDesiredVersion, patch.Version);
                    return;
                }

                // Until the connect sync's response arrives, this device's version may not be valid (see
                // ResetLocalDesiredVersionIfInvalid), so patches that look obsolete are buffered too. Those that are still obsolete
                // once the response is adopted are dropped then.
                bool mayResetLocalVersion = _desiredResync.IsConnectSync && _localDesiredVersion == _desiredResync.DesiredVersionAtStart;
                if (patch.Version <= _localDesiredVersion && !mayResetLocalVersion)
                {
                    return;
                }

                if (_desiredResync.Buffer.Count >= DesiredResyncBufferCapacity)
                {
                    // The response to a new GET will include every patch buffered so far (and this one), so they can be dropped.
                    Trace.TraceWarning("Too many desired property patches were received while resyncing the desired properties. Requesting the desired properties again.");
                    _desiredResync.Buffer.Clear();
                    RequestDesiredResyncGet(_desiredResync, isNewAttemptRequired: true);
                    return;
                }

                _desiredResync.Buffer.Add(patch);
                return;
            }

            if (!patch.HasPayload)
            {
                // A version probe from IoT hub.
                if (patch.Version > _localDesiredVersion)
                {
                    Trace.TraceInformation("Received a desired properties version probe with version {0}, but this device has only observed version {1}. Resyncing the desired properties.", patch.Version, _localDesiredVersion);
                    StartDesiredResync(connectionCorrelationId, null, patch.Version);
                }

                // Otherwise, this device is already up to date (or the probe is stale), so drop it.
                return;
            }

            if (patch.Version <= _localDesiredVersion)
            {
                Trace.TraceInformation("Dropping desired property patch with version {0} because this device has already observed version {1}.", patch.Version, _localDesiredVersion);
                return;
            }

            if (patch.Version > _localDesiredVersion + 1)
            {
                Trace.TraceInformation("Received desired property patch with version {0}, but this device has only observed version {1}. Resyncing the desired properties.", patch.Version, _localDesiredVersion);
                StartDesiredResync(connectionCorrelationId, patch, 0);
                return;
            }

            JsonObject desiredProperties = ParseSectionPayload(patch.Payload);
            AdvanceLocalDesiredVersion(patch.Version, desiredProperties, isPatch: true);
            outcome.Deliveries.Add(new DesiredPatchReceivedEventArgs()
            {
                DesiredProperties = desiredProperties,
                DesiredPropertiesVersion = patch.Version,
            });
        }

        // Must be called while holding _desiredStateLock. Returns null if the snapshot is not newer than this device's view.
        private TwinSnapshotSection? TryApplyDesiredSnapshot(ulong version, JsonObject desiredProperties)
        {
            if (version <= _localDesiredVersion)
            {
                return null;
            }

            AdvanceLocalDesiredVersion(version, desiredProperties, isPatch: false);
            return new TwinSnapshotSection()
            {
                Properties = desiredProperties,
                PropertiesVersion = version,
            };
        }

        // Must be called while holding _desiredStateLock. The properties are either the desired properties in full at this version,
        // or (if isPatch) the patch that takes them from the previous version to this one.
        private void AdvanceLocalDesiredVersion(ulong version, JsonObject properties, bool isPatch)
        {
            if (version > _localDesiredVersion)
            {
                lock (_twinStateLock)
                {
                    _localDesiredVersion = version;
                    if (isPatch)
                    {
                        ApplyMergePatch(_desiredProperties, properties);
                    }
                    else
                    {
                        _desiredProperties = properties.DeepClone().AsObject();
                    }

                    _isTwinStateChanged = true;
                }
            }
        }

        // The properties, if any, are the reported properties in full at this version. Otherwise, the caller already updated them.
        private void AdvanceLocalReportedVersion(ulong version, JsonObject? properties = null)
        {
            lock (_reportedStateLock)
            {
                if (version > _localReportedVersion)
                {
                    SetLocalReportedState(version, properties);
                }
            }
        }

        // Must be called while holding _reportedStateLock.
        private void SetLocalReportedState(ulong version, JsonObject? properties)
        {
            lock (_twinStateLock)
            {
                _localReportedVersion = version;
                if (properties != null)
                {
                    _reportedProperties = properties.DeepClone().AsObject();
                }

                _isTwinStateChanged = true;
            }
        }

        private void MarkTwinStateChanged()
        {
            lock (_twinStateLock)
            {
                _isTwinStateChanged = true;
            }
        }

        // Must be called while holding _reportedPatchLock and _twinStateLock, so that the pending patches and the properties match.
        private TwinState CreateTwinState()
        {
            return new TwinState()
            {
                DesiredVersion = _localDesiredVersion,
                Desired = _desiredProperties.DeepClone().AsObject(),
                ReportedVersion = _localReportedVersion,
                Reported = _reportedProperties.DeepClone().AsObject(),
                PendingReportedPatches = _pendingReportedPatches.Select(pendingPatch => pendingPatch.Patch.DeepClone().AsObject()).ToList(),
            };
        }

        // Applies a JSON merge patch (RFC 7396) to the target, in place.
        private static void ApplyMergePatch(JsonObject target, JsonObject patch)
        {
            foreach (KeyValuePair<string, JsonNode?> property in patch)
            {
                if (property.Value == null)
                {
                    target.Remove(property.Key);
                }
                else if (property.Value is JsonObject patchObject)
                {
                    if (target[property.Key] is not JsonObject targetObject)
                    {
                        targetObject = new JsonObject();
                        target[property.Key] = targetObject;
                    }

                    ApplyMergePatch(targetObject, patchObject);
                }
                else
                {
                    target[property.Key] = property.Value.DeepClone();
                }
            }
        }

        // Raises the twin events that are due, one at a time and in order. Must be called without holding any of this client's
        // other locks, so that handlers can call back into this client. If called from a handler, the outer call raises them.
        private void RaiseTwinEvents()
        {
            if (Monitor.IsEntered(_twinEventsLock))
            {
                return;
            }

            lock (_twinEventsLock)
            {
                while (!_isDisposed)
                {
                    ReportedPatchCompletedEventArgs? completion = null;
                    TwinState? state = null;
                    lock (_reportedPatchLock)
                    {
                        if (!_reportedPatchCompletions.TryDequeue(out completion))
                        {
                            lock (_twinStateLock)
                            {
                                if (_isTwinStateChanged)
                                {
                                    _isTwinStateChanged = false;
                                    state = CreateTwinState();
                                }
                            }
                        }
                    }

                    try
                    {
                        if (completion != null)
                        {
                            ReportedPatchCompleted?.Invoke(completion);
                        }
                        else if (state != null)
                        {
                            TwinStateChanged?.Invoke(state);
                        }
                        else
                        {
                            return;
                        }
                    }
                    catch (Exception e)
                    {
                        Trace.TraceWarning("A twin event handler threw an exception: {0}", e);
                    }
                }
            }
        }

        // Must be called while holding _desiredStateLock.
        private void StartDesiredResync(Guid? connectionCorrelationId, DesiredPatch? firstBufferedPatch, ulong minimumDesiredVersion)
        {
            _desiredResync = new DesiredResync(connectionCorrelationId) { MinimumDesiredVersion = minimumDesiredVersion };
            if (firstBufferedPatch != null)
            {
                _desiredResync.Buffer.Add(firstBufferedPatch);
            }

            RequestDesiredResyncGet(_desiredResync, isNewAttemptRequired: false);
        }

        // Must be called while holding _desiredStateLock. Ends the resync (if any) and applies its buffered patches that are newer than this device's view.
        private void ResolveDesiredResync(Guid? connectionCorrelationId, DesiredStateOutcome outcome)
        {
            DesiredResync? resync = _desiredResync;
            if (resync == null)
            {
                return;
            }

            CancelDesiredResync();

            // If there is a gap in the buffered patches, this starts a new resync that buffers the rest of them.
            foreach (DesiredPatch bufferedPatch in resync.Buffer.OrderBy(patch => patch.Version))
            {
                ProcessDesiredPatch(bufferedPatch, connectionCorrelationId, outcome);
            }
        }

        // Must be called while holding _desiredStateLock. The resync shares the one GET request to IoT hub with the application's
        // get twin calls: it waits for the active GET if that returns the desired properties in full, and otherwise for the next.
        // If isNewAttemptRequired, the GET it waits for is sent again (for example, because earlier attempts may not reach this
        // client), unless it isn't sent yet.
        private void RequestDesiredResyncGet(DesiredResync resync, bool isNewAttemptRequired)
        {
            lock (_getTwinLock)
            {
                if (_isDisposed || _nextGetTwinFetch?.Resync == resync)
                {
                    return;
                }

                if (_activeGetTwinFetch?.Resync == resync)
                {
                    if (isNewAttemptRequired)
                    {
                        StartGetTwinAttempt(_activeGetTwinFetch);
                    }

                    return;
                }

                AddToGetTwinFetch(s_desiredResyncGetTwinRequest, null, resync, isNewAttemptRequired);
            }
        }

        // Must be called while holding _desiredStateLock.
        private void CancelDesiredResync()
        {
            if (_desiredResync != null)
            {
                DetachDesiredResyncFromGetTwinFetch(_desiredResync);
                _desiredResync = null;
            }
        }

        // Must be called while holding _desiredStateLock. A resync does not survive a disconnect, since its GET response cannot arrive on a later connection.
        private void DiscardDesiredResyncFromPreviousConnection(Guid? connectionCorrelationId)
        {
            if (_desiredResync != null && _desiredResync.ConnectionCorrelationId != connectionCorrelationId)
            {
                CancelDesiredResync();
            }
        }

        // Applies the response to a GET that the resync waited for, unless the resync already ended (for example, the connection
        // it started on was lost).
        private void ApplyDesiredResyncGetResponse(DesiredResync resync, TwinGetResponse response, JsonObject? desired, DesiredStateOutcome outcome)
        {
            DesiredResync? connectSync = null;
            TwinSnapshotReceivedEventArgs connectSyncSnapshot = new();
            lock (_desiredStateLock)
            {
                Guid? connectionCorrelationId = _connection.ConnectionCorrelationId;
                DiscardDesiredResyncFromPreviousConnection(connectionCorrelationId);

                if (_desiredResync != resync)
                {
                    return;
                }

                ulong latestBufferedVersion = resync.Buffer.Count == 0 ? 0 : resync.Buffer.Max(patch => patch.Version);
                if (Math.Max(response.DesiredVersion, latestBufferedVersion) < resync.MinimumDesiredVersion)
                {
                    // The shared GET was answered before IoT hub had the version that this resync waits for, and no buffered patch
                    // reaches it either.
                    RequestDesiredResyncGet(resync, isNewAttemptRequired: false);
                    return;
                }

                if (resync.IsConnectSync)
                {
                    connectSync = resync;
                    ResetLocalDesiredVersionIfInvalid(connectSync, response);
                }

                TwinSnapshotSection? snapshot = desired != null
                    ? TryApplyDesiredSnapshot(response.DesiredVersion, desired)
                    : null;

                if (snapshot != null)
                {
                    connectSyncSnapshot.Desired = snapshot;
                    outcome.Deliveries.Add(connectSyncSnapshot);
                }

                ResolveDesiredResync(connectionCorrelationId, outcome);
            }

            if (connectSync != null)
            {
                CompleteClassicConnectSync(connectSync, response, connectSyncSnapshot, outcome);
            }
        }

        // Raises the events that the desired section state machine decided on, outside of _desiredStateLock.
        private Task CompleteAsync(DesiredStateOutcome outcome)
        {
            foreach (EventArgs delivery in outcome.Deliveries)
            {
                try
                {
                    if (delivery is DesiredPatchReceivedEventArgs desiredPatchArgs)
                    {
                        DesiredPatchReceived?.Invoke(desiredPatchArgs);
                    }
                    else if (delivery is TwinSnapshotReceivedEventArgs twinSnapshotArgs)
                    {
                        TwinSnapshotReceived?.Invoke(twinSnapshotArgs);
                    }
                }
                catch (Exception e)
                {
                    Trace.TraceWarning("A twin event handler threw an exception: {0}", e);
                }
            }

            // Only after the connect sync's events, so that the patches their handlers make are coalesced with the held ones.
            if (outcome.CompletedConnectSync != null)
            {
                StartSendingReportedPatchesAfterConnectSync(outcome.CompletedConnectSync);
            }

            return Task.CompletedTask;
        }

        private static JsonObject ParseSectionPayload(ByteString payload)
        {
            return payload.IsEmpty
                ? new JsonObject()
                : JsonNode.Parse(payload.Span) as JsonObject ?? throw new JsonException("A twin section's payload is not a JSON object.");
        }

        private static MqttPublish CreateGetTwinPublish(Guid getId, Sections sections, ulong ifNotMatchDesired, ulong ifNotMatchReported)
        {
            MqttPublish publish = new MqttPublish()
            {
                Topic = Mqttv5HubOutgoingTwinPublishTopic,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
                CorrelationData = getId.ToByteArray(bigEndian: true),
                Payload = new TwinGet()
                {
                    Sections = sections,
                    IfNotMatchDesired = ifNotMatchDesired,
                    IfNotMatchReported = ifNotMatchReported,
                }.ToByteArray(),
                ContentType = ProtobufContentType,
            };

            publish.UserProperties.Add(new("type", Encoding.UTF8.GetBytes("twin-get:1")));
            return publish;
        }

        private sealed class DesiredResync(Guid? connectionCorrelationId)
        {
            public Guid? ConnectionCorrelationId { get; } = connectionCorrelationId;

            public List<DesiredPatch> Buffer { get; } = new();

            // The resync only ends once it observes at least this version of the desired properties, which IoT hub announced.
            public ulong MinimumDesiredVersion { get; set; }

            // Whether this is the GET that this client sends upon connecting (for MQTTv5 IoT hubs, only if desired properties
            // updates are enabled), which adopts IoT hub's twin even if this device's copy claims to be newer.
            public bool IsConnectSync { get; set; }

            // This device's versions of the twin sections when the connect sync started.
            public ulong DesiredVersionAtStart { get; set; }

            public ulong ReportedVersionAtStart { get; set; }
        }

        private sealed class AuthoritativeVersions(Guid? connectionCorrelationId)
        {
            public Guid? ConnectionCorrelationId { get; } = connectionCorrelationId;

            public ulong Desired { get; set; }

            public ulong Reported { get; set; }
        }

        private sealed class DesiredStateOutcome
        {
            public List<EventArgs> Deliveries { get; } = new();

            // The connect sync that completed, after whose deliveries this client starts sending reported properties patches.
            public DesiredResync? CompletedConnectSync { get; set; }
        }

        private readonly record struct GetTwinRequest(bool GetDesired, bool GetReported, ulong IfNotMatchDesired, ulong IfNotMatchReported);

        // An application's get twin call, waiting for the response to a GET.
        private sealed class GetTwinWaiter(GetTwinRequest request)
        {
            public GetTwinRequest Request { get; } = request;

            public TaskCompletionSource<DeviceTwin> Response { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);

            // Guarded by _getTwinLock. The GET this call waits for, if it still waits.
            public GetTwinFetch? Fetch { get; set; }

            // Guarded by _getTwinLock. Whether the call stopped waiting (for example, it was cancelled).
            public bool IsAbandoned { get; set; }
        }

        // A GET request to IoT hub (sent, or waiting to be sent), and who waits for its response. Guarded by _getTwinLock.
        private sealed class GetTwinFetch(GetTwinRequest request)
        {
            // What this GET asks for, which covers what each of its waiters (and the resync) asked for.
            public GetTwinRequest Request { get; set; } = request;

            public List<GetTwinWaiter> Waiters { get; } = new();

            // The desired properties resync waiting for this GET, if any.
            public DesiredResync? Resync { get; set; }

            // Cancelled when the GET ends, so that an attempt still waiting to be sent is never sent.
            public CancellationTokenSource Cancellation { get; } = new();

            // Cancelled when a newer attempt starts (or the GET ends), so that a superseded attempt still waiting to be sent is
            // never sent.
            public CancellationTokenSource? AttemptCancellation { get; set; }

            // Sends the latest attempt.
            public Task AttemptPublish { get; set; } = Task.CompletedTask;

            // The ID of the latest attempt.
            public Guid? GetId { get; set; }

            // The ID of the latest attempt that was sent. Only sent attempts can lose their response to a connection loss.
            public Guid? SentGetId { get; set; }

            // The connection that the attempt with SentGetId was sent on.
            public Guid? SentConnectionCorrelationId { get; set; }

            public int Attempt { get; set; } = 1;

            // Whether the latest attempt failed, in which case this GET only waits for its timeout to be sent again for the resync.
            public bool IsFailed { get; set; }

            public bool IsEnded { get; set; }

            public System.Threading.Timer? Timer { get; set; }
        }

        // A reported properties patch that the application made, which is pending until IoT hub responds to an attempt carrying it.
        private sealed class PendingReportedPatch(JsonObject patch, bool hasWaiter)
        {
            public JsonObject Patch { get; } = patch;

            // Guarded by _reportedPatchLock. Whether any attempt carried this patch, in which case IoT hub may have applied it.
            public bool IsSendStarted { get; set; }

            // Null if nobody awaits this patch, so that its failure isn't an unobserved exception.
            public TaskCompletionSource<ReportedPatchResponse>? Response { get; } = hasWaiter ? new(TaskCreationOptions.RunContinuationsAsynchronously) : null;

            // Guarded by _reportedPatchLock. IoT hub's response to the patch that carried this one, once known.
            public ReportedPatchResponse? ResolvedResponse { get; set; }
        }

        // A prefix of the pending reported patches, combined into one patch, that was sent but whose outcome is not known yet. Its
        // if-match and payload never change (twin protocol §4.5 rule 4).
        private sealed class UnacknowledgedReportedPatch(ulong ifMatch, List<PendingReportedPatch> patches, byte[] payload)
        {
            public ulong IfMatch { get; } = ifMatch;

            public List<PendingReportedPatch> Patches { get; } = patches;

            public byte[] Payload { get; } = payload;
        }

        // One attempt to send the unacknowledged patch, with its own correlation ID.
        private sealed class ReportedPatchAttempt(Guid patchId, UnacknowledgedReportedPatch patch)
        {
            public Guid PatchId { get; } = patchId;

            public UnacknowledgedReportedPatch Patch { get; } = patch;

            public ulong IfMatch => Patch.IfMatch;

            public List<PendingReportedPatch> Patches => Patch.Patches;

            public byte[] Payload => Patch.Payload;

            // Cancelled when the attempt ends, so that an attempt still waiting to be sent is never sent.
            public CancellationTokenSource Cancellation { get; } = new();

            public System.Threading.Timer? Timer { get; set; }
        }

        private void ReleaseResources()
        {
            _isDisposed = true;
            _connection.PublishReceivedAsync -= HandleReceivedMqttPublish;
            _connection.ConnectionLost -= HandleConnectionLost;
            _connection.ConnectionAbandoned -= HandleConnectionAbandoned;
            _connection.DevicePresenceEstablished -= HandleDevicePresenceEstablished;
            _connection.HubIdentityChanged -= HandleHubIdentityChanged;
            lock (_desiredStateLock)
            {
                CancelDesiredResync();
            }

            List<PendingReportedPatch> pendingPatches;
            lock (_reportedPatchLock)
            {
                if (_reportedPatchAttempt != null)
                {
                    EndReportedPatchAttempt(_reportedPatchAttempt);
                }

                pendingPatches = new(_pendingReportedPatches);
                _pendingReportedPatches.Clear();
            }

            foreach (PendingReportedPatch pendingPatch in pendingPatches)
            {
                pendingPatch.Response?.TrySetException(new ObjectDisposedException(nameof(TwinClient)));
            }

            AbandonAllGetTwinFetches(() => new ObjectDisposedException(nameof(TwinClient)));
        }

        /// <summary>
        /// Releases the unmanaged resources used by this client and optionally disposes of the managed resources.
        /// </summary>
        /// <param name="disposing">true to release both managed and unmanaged resources; false to releases only unmanaged resources.</param>
        public void Dispose(bool disposing)
        {
            ReleaseResources();
            if (disposing)
            {
                _connection.Dispose();
            }
            _isDisposed = true;
        }

        /// <summary>
        /// Releases the unmanaged resources and disposes of the managed resources used by this client 
        /// </summary>
        public void Dispose()
        {
            ReleaseResources();
            _connection.Dispose();
            _isDisposed = true;
        }
    }
}
