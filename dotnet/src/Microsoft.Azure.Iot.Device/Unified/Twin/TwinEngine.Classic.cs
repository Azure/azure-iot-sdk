// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Google.Protobuf;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Models.Twin;
using Microsoft.Azure.Iot.Device.Mqtt;
using System.Collections.Specialized;
using System.Diagnostics;
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using System.Web;

namespace Microsoft.Azure.Iot.Device.Unified.Twin
{
    // Support for MQTTv3 IoT hubs, which use different topics and payloads, and lack several features that this engine relies
    // on for MQTTv5 IoT hubs:
    //
    // - Once the device presence flow completes on each connection, this client GETs the full twin (the "connect sync"),
    //   raises TwinSnapshotReceived with the sections that changed, and only then sends reported properties patches. The connect
    //   sync is a desired properties resync, so desired patches received meanwhile are buffered and applied after it. (For
    //   MQTTv5 IoT hubs, the connect sync only GETs the desired properties, and only if desired properties updates are enabled.)
    // - Reported properties patches can't be conditional (there is no if-match), so a patch whose response is lost is applied
    //   again when it is resent. Patches are therefore applied at least once, rather than at most once.
    // - There is no connection correlation ID on the wire, so the connection client identifies each connection with a local one.
    // - GET requests can't select sections or be conditional, so this client filters the full twin that IoT hub returns.
    // - Responses carry HTTP-like status codes, which this client maps onto the MQTTv5 results.
    internal sealed partial class TwinEngine
    {
        private const string ClassicTwinTopicPrefix = "$iothub/twin/";
        private const string ClassicTwinResponseTopic = "$iothub/twin/res/";
        private const string ClassicTwinDesiredPropertiesPatchTopic = "$iothub/twin/PATCH/properties/desired/";
        private const string ClassicTwinGetTopicFormat = "$iothub/twin/GET/?$rid={0}";
        private const string ClassicTwinReportedPropertiesPatchTopicFormat = "$iothub/twin/PATCH/properties/reported/?$rid={0}";
        private const string ClassicRequestIdKey = "$rid";
        private const string ClassicVersionKey = "$version";

        // For example, "$iothub/twin/res/204/?$rid=efc34c73-79ce-4054-9985-0cdf40a3c794&$version=2".
        private static readonly Regex s_classicResponseTopicRegex = new(@"^\$iothub/twin/res/(\d+)/\?(.*)$", RegexOptions.Compiled);

        // Guarded by _desiredStateLock. The connection on which this client last started a connect sync.
        private Guid? _classicConnectSyncConnectionCorrelationId;

        private bool IsClassicConnection()
        {
            return _connection.GetCurrentConnectionContext()?.ConnectionProfile == IotHubConnectionType.Mqttv3;
        }

        // Starts this client's features on a new connection, once the connection client's device presence flow completes (for
        // MQTTv5 IoT hubs, once it subscribed, or skipped subscribing, after the CONNACK).
        private void HandleDevicePresenceEstablished()
        {
            if (_isDisposed)
            {
                return;
            }

            if (!IsClassicConnection() && !_connection.IsDesiredUpdatesEnabled)
            {
                // There is no connect sync (twin protocol §4.1), so the unacknowledged reported patch (if any) is sent again now.
                StartReportedPatchesOnConnection(_connection.ConnectionCorrelationId);
                return;
            }

            Guid? connectionCorrelationId = _connection.ConnectionCorrelationId;
            lock (_desiredStateLock)
            {
                if (_isDisposed || (connectionCorrelationId != null && _classicConnectSyncConnectionCorrelationId == connectionCorrelationId))
                {
                    // This client already started the connect sync for this connection.
                    return;
                }

                _classicConnectSyncConnectionCorrelationId = connectionCorrelationId;
                DiscardDesiredResyncFromPreviousConnection(connectionCorrelationId);
                if (_desiredResync == null)
                {
                    _desiredResync = new DesiredResync(connectionCorrelationId);
                }

                _desiredResync.IsConnectSync = true;
                _desiredResync.DesiredVersionAtStart = _localDesiredVersion;
                lock (_reportedStateLock)
                {
                    // While holding _desiredStateLock, so that a get twin response from the previous connection is either applied
                    // before this or dropped (see HandleGetTwinResponseAsync).
                    _desiredResync.ReportedVersionAtStart = _localReportedVersion;
                }

                // A GET sent on this connection (for the resync that a desired patch started, or for an application's call)
                // may have been sent before the device subscribed to the responses, so send a new one. The GET is sent off
                // this thread, since the connection client raises this while it holds the lock that reconnecting needs.
                RequestDesiredResyncGet(_desiredResync, isNewAttemptRequired: true);
            }

            if (IsClassicConnection())
            {
                Trace.TraceInformation("Connected to an MQTTv3 IoT hub, so getting the twin before sending any reported properties patches.");
            }
            else
            {
                // MQTTv5 IoT hubs support conditional patches, so the unacknowledged reported patch (if any) is sent again now
                // (twin protocol §4.7), alongside the desired GET (twin protocol §4.2).
                Trace.TraceInformation("Connected to an MQTTv5 IoT hub with desired properties updates enabled, so getting the desired properties.");
                StartReportedPatchesOnConnection(connectionCorrelationId);
            }
        }

        // Must be called while holding _desiredStateLock. IoT hub's versions never decrease, so if this device held a newer version
        // of the desired properties than IoT hub when connecting, or the same version with different properties, the copy it holds
        // is not valid (for example, the application restored the wrong version, the twin was recreated, or the device was
        // re-provisioned to another hub or device ID). This device then adopts IoT hub's desired properties instead. If this
        // device's version changed since connecting, it came from IoT hub on this connection, so it is kept.
        private void ResetLocalDesiredVersionIfInvalid(DesiredResync connectSync, TwinGetResponse response)
        {
            if (response.HasDesiredPayload
                && _localDesiredVersion != 0
                && _localDesiredVersion == connectSync.DesiredVersionAtStart
                && (response.DesiredVersion < _localDesiredVersion
                    || (response.DesiredVersion == _localDesiredVersion
                        && !JsonNode.DeepEquals(ParseSectionPayload(response.DesiredPayload), _desiredProperties))))
            {
                Trace.TraceWarning("This device held version {0} of the desired properties, which doesn't match IoT hub's version {1}. Adopting version {1}.", _localDesiredVersion, response.DesiredVersion);
                lock (_twinStateLock)
                {
                    _localDesiredVersion = 0;
                    _isTwinStateChanged = true;
                }
            }
        }

        // Adopts the reported section of the connect sync's response, if it differs from this device's copy. The connect sync's
        // twin snapshot (if raised) carries the adopted section. Reported properties patches are sent once its events are raised.
        private void CompleteClassicConnectSync(DesiredResync connectSync, TwinGetResponse response, TwinSnapshotReceivedEventArgs twinSnapshot, DesiredStateOutcome outcome)
        {
            if (response.HasReportedPayload)
            {
                JsonObject reportedProperties = ParseSectionPayload(response.ReportedPayload);
                bool isAdopted = false;
                lock (_reportedStateLock)
                {
                    if (response.ReportedVersion > _localReportedVersion)
                    {
                        AdvanceLocalReportedVersion(response.ReportedVersion, reportedProperties);
                        isAdopted = true;
                    }
                    else if (_localReportedVersion == connectSync.ReportedVersionAtStart
                        && (response.ReportedVersion < _localReportedVersion
                            || (response.ReportedVersion == _localReportedVersion && !JsonNode.DeepEquals(reportedProperties, _reportedProperties))))
                    {
                        // As for the desired properties, this device's copy is not valid (see ResetLocalDesiredVersionIfInvalid).
                        Trace.TraceWarning("This device held version {0} of the reported properties, which doesn't match IoT hub's version {1}. Adopting version {1}.", _localReportedVersion, response.ReportedVersion);
                        SetLocalReportedState(response.ReportedVersion, reportedProperties);
                        isAdopted = true;
                    }
                }

                if (isAdopted)
                {
                    twinSnapshot.Reported = new TwinSnapshotSection()
                    {
                        Properties = reportedProperties,
                        PropertiesVersion = response.ReportedVersion,
                    };

                    if (twinSnapshot.Desired == null)
                    {
                        outcome.Deliveries.Insert(0, twinSnapshot);
                    }
                }
            }

            outcome.CompletedConnectSync = connectSync;
        }

        // IoT hub's version of the reported properties is now known, and this device's copy is up to date, so patches can be sent.
        private void StartSendingReportedPatchesAfterConnectSync(DesiredResync connectSync)
        {
            StartReportedPatchesOnConnection(connectSync.ConnectionCorrelationId);
        }

        // Starts sending reported properties patches on this connection (if it is still the current one).
        private void StartReportedPatchesOnConnection(Guid? connectionCorrelationId)
        {
            ReportedPatchAttempt? nextAttempt = null;
            lock (_reportedPatchLock)
            {
                if (connectionCorrelationId == _connection.ConnectionCorrelationId)
                {
                    _featuresStartedConnectionCorrelationId = connectionCorrelationId;
                    nextAttempt = TryStartReportedPatchAttempt();
                }
            }

            SendReportedPatchAttempt(nextAttempt);
        }

        private static MqttPublish CreateClassicGetTwinPublish(Guid getId)
        {
            return new MqttPublish()
            {
                Topic = string.Format(CultureInfo.InvariantCulture, ClassicTwinGetTopicFormat, getId),
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
            };
        }

        private static MqttPublish CreateClassicReportedPatchPublish(ReportedPatchAttempt attempt)
        {
            // MQTTv3 IoT hubs don't support if-match, so this patch is unconditional.
            return new MqttPublish()
            {
                Topic = string.Format(CultureInfo.InvariantCulture, ClassicTwinReportedPropertiesPatchTopicFormat, attempt.PatchId),
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
                Payload = attempt.Payload,
            };
        }

        private async Task HandleReceivedClassicPublishAsync(MqttPublish publish, Guid? receivedConnectionCorrelationId)
        {
            if (!IsClassicConnection())
            {
                return;
            }

            if (publish.Topic.StartsWith(ClassicTwinResponseTopic, StringComparison.Ordinal))
            {
                await HandleReceivedClassicResponseAsync(publish, receivedConnectionCorrelationId);
            }
            else if (publish.Topic.StartsWith(ClassicTwinDesiredPropertiesPatchTopic, StringComparison.Ordinal))
            {
                await HandleReceivedClassicDesiredPatchAsync(publish);
            }
        }

        private async Task HandleReceivedClassicResponseAsync(MqttPublish publish, Guid? receivedConnectionCorrelationId)
        {
            Match match = s_classicResponseTopicRegex.Match(publish.Topic);
            if (!match.Success
                || !int.TryParse(match.Groups[1].Value, NumberStyles.None, CultureInfo.InvariantCulture, out int status))
            {
                Trace.TraceWarning("Dropping a twin response with a malformed topic: {0}", publish.Topic);
                return;
            }

            NameValueCollection query = HttpUtility.ParseQueryString(match.Groups[2].Value);
            if (!Guid.TryParse(query.Get(ClassicRequestIdKey), out Guid requestId))
            {
                Trace.TraceWarning("Dropping a twin response without a valid request ID: {0}", publish.Topic);
                return;
            }

            bool isGetResponse;
            lock (_getTwinLock)
            {
                isGetResponse = _activeGetTwinFetch?.GetId == requestId;
            }

            if (isGetResponse)
            {
                await HandleClassicGetTwinResponseAsync(requestId, status, publish, receivedConnectionCorrelationId);
                return;
            }

            bool isReportedPatchResponse;
            lock (_reportedPatchLock)
            {
                isReportedPatchResponse = _reportedPatchAttempt?.PatchId == requestId;
            }

            if (isReportedPatchResponse)
            {
                _ = ulong.TryParse(query.Get(ClassicVersionKey), NumberStyles.None, CultureInfo.InvariantCulture, out ulong version);
                HandleReportedPatchResponse(requestId, new ReportedPatchResponse()
                {
                    Result = MapClassicReportedPatchStatus(status),
                    Version = version,
                });
                return;
            }

            // For example, the response to an earlier attempt of a GET or reported properties patch.
            Trace.TraceInformation("Dropping a twin response that does not match any outstanding twin request.");
        }

        private async Task HandleClassicGetTwinResponseAsync(Guid requestId, int status, MqttPublish publish, Guid? receivedConnectionCorrelationId)
        {
            if (!IsClassicSuccessStatus(status))
            {
                Trace.TraceWarning("IoT hub rejected a get twin request with status {0}.", status);
                FailGetTwinFetchAttempt(requestId, new DeviceException($"IoT hub rejected the get twin request with status {status}.")
                {
                    Retryability = IsClassicRetryableStatus(status) ? ErrorRetryability.Retryable : ErrorRetryability.Terminal,
                    IsContained = true,
                });
                return;
            }

            if (!TryParseClassicTwin(publish, out TwinGetResponse? response))
            {
                FailGetTwinFetchAttempt(requestId, new DeviceException("IoT hub returned a malformed twin.")
                {
                    Retryability = ErrorRetryability.Retryable,
                    IsContained = true,
                });
                return;
            }

            await HandleGetTwinResponseAsync(requestId, response, isClassic: true, receivedConnectionCorrelationId);
        }

        private async Task HandleReceivedClassicDesiredPatchAsync(MqttPublish publish)
        {
            JsonObject patch;
            ulong version;
            try
            {
                patch = JsonNode.Parse(publish.Payload ?? Array.Empty<byte>())!.AsObject();
                version = TakeClassicVersion(patch);
            }
            catch (Exception e) when (e is JsonException or InvalidOperationException or FormatException or NullReferenceException)
            {
                // A desired patch that is never processed leaves a gap, so the next patch starts a resync.
                Trace.TraceWarning("Dropping a malformed desired properties patch: {0}", e);
                return;
            }

            if (version == 0)
            {
                Trace.TraceWarning("Dropping a desired properties patch without a version.");
                return;
            }

            DesiredPatch desiredPatch = new()
            {
                Version = version,
                Payload = ByteString.CopyFrom(JsonSerializer.SerializeToUtf8Bytes(patch)),
            };

            Guid? connectionCorrelationId = _connection.ConnectionCorrelationId;
            RecordAuthoritativeVersions(connectionCorrelationId, version, 0);

            DesiredStateOutcome outcome = new();
            lock (_desiredStateLock)
            {
                DiscardDesiredResyncFromPreviousConnection(connectionCorrelationId);
                ProcessDesiredPatch(desiredPatch, connectionCorrelationId, outcome);
            }

            await CompleteAsync(outcome);
        }

        // Converts the full twin that an MQTTv3 IoT hub returns, such as {"desired":{"$version":1},"reported":{"$version":1}},
        // into the response that an MQTTv5 IoT hub would return for both sections.
        private static bool TryParseClassicTwin(MqttPublish publish, [System.Diagnostics.CodeAnalysis.NotNullWhen(true)] out TwinGetResponse? response)
        {
            try
            {
                JsonObject twin = JsonNode.Parse(publish.Payload ?? Array.Empty<byte>())!.AsObject();
                JsonObject desired = twin["desired"]?.AsObject() ?? new JsonObject();
                JsonObject reported = twin["reported"]?.AsObject() ?? new JsonObject();
                response = new TwinGetResponse()
                {
                    DesiredVersion = TakeClassicVersion(desired),
                    ReportedVersion = TakeClassicVersion(reported),
                    DesiredPayload = ByteString.CopyFrom(JsonSerializer.SerializeToUtf8Bytes(desired)),
                    ReportedPayload = ByteString.CopyFrom(JsonSerializer.SerializeToUtf8Bytes(reported)),
                };
                return true;
            }
            catch (Exception e) when (e is JsonException or InvalidOperationException or FormatException or NullReferenceException)
            {
                // If this was the response to an outstanding resync, the request is sent again once it times out.
                Trace.TraceWarning("Received a malformed get twin response. Ignoring it: {0}", e);
                response = null;
                return false;
            }
        }

        // Removes the "$version" property that MQTTv3 IoT hubs add to each twin section, and returns it (or 0 if it is absent).
        private static ulong TakeClassicVersion(JsonObject section)
        {
            ulong version = section[ClassicVersionKey]?.GetValue<ulong>() ?? 0;
            section.Remove(ClassicVersionKey);
            return version;
        }

        private static bool IsClassicSuccessStatus(int status)
        {
            return status >= 200 && status < 300;
        }

        private static bool IsClassicRetryableStatus(int status)
        {
            return status == 429 || status >= 500;
        }

        private static Result MapClassicReportedPatchStatus(int status)
        {
            return status switch
            {
                _ when IsClassicSuccessStatus(status) => Result.Ok,
                400 => Result.PayloadInvalid,
                413 => Result.PayloadTooLarge,
                _ => Result.InternalError,
            };
        }
    }
}
