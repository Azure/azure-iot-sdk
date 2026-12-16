// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Google.Protobuf;
using Microsoft.Azure.Iot.Device.Events;
using Microsoft.Azure.Iot.Device.MQTTv5.Connection;
using Microsoft.Azure.Iot.Device.MQTTv5.Models;
using Microsoft.Azure.Iot.Device.Models.DirectMethods;
using Microsoft.Azure.Iot.Device.Mqtt;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Text;

namespace Microsoft.Azure.Iot.Device.MQTTv5.DirectMethods
{
    /// <summary>
    /// A feature client for receiving and responding to direct method requests from IoT Hub.
    /// </summary>
    /// <remarks>
    /// Each request is answered with at most one result: <see cref="Outcome.MethodNotFound"/> if no direct method handler is
    /// added, <see cref="Outcome.InsufficientTime"/> if the request's response timeout is less than
    /// <see cref="DirectMethodClientOptions.MinimumResponseTimeout"/>, <see cref="Outcome.DeviceBusy"/> if
    /// <see cref="DirectMethodClientOptions.MaxConcurrentDirectMethods"/> handlers are already running, or otherwise the
    /// handler's response. Requests and results are sent at most once (QoS 0), so a request lost to a disconnect is never
    /// redelivered, and the caller gets a timeout.
    /// </remarks>
    public class DirectMethodClient : IDisposable
    {
        private const string ProtobufContentType = "application/protobuf";
        private const int MaxResponsePayloadSizeInBytes = 128 * 1024;
        private const string MethodRequestType = "method-request";
        private const string MethodResultType = "method-result:1";

        // The connection client substitutes this device's current ID for the placeholder when it sends each result, so a
        // result still goes to the right topic if the device ID changes (for example, after re-provisioning).
        private const string DirectMethodsResponseTopic = "ih/" + IConnectionClient.DeviceIdPlaceholder + "/srv";
        private const string DirectMethodsRequestTopic = "ih/" + IConnectionClient.DeviceIdPlaceholder + "/dev/methods";

        private static readonly TimeSpan MinimumDefaultSafetyMargin = TimeSpan.FromSeconds(1);
        private static readonly TimeSpan MaximumDefaultSafetyMargin = TimeSpan.FromSeconds(10);

        // The longest due time System.Threading.Timer accepts.
        private const double MaxTimerDueTimeMilliseconds = uint.MaxValue - 1.0;

        // Running method handlers. Never exceeds _maxConcurrentDirectMethods.
        private int _activeDirectMethods;
        private readonly int _maxConcurrentDirectMethods;
        private readonly TimeSpan _minimumResponseTimeout;
        private readonly TimeSpan? _safetyMargin;
        private readonly TimeProvider _timeProvider;

        // Method handlers and result publishes run here rather than on the connection's receive path, so a slow handler or a
        // publish that waits out a reconnect never holds up other inbound messages.
        private readonly ConcurrentDictionary<Task, byte> _backgroundWork = new();
        private readonly CancellationTokenSource _disposalCancellation = new();

        private IConnectionClient _connection;

        private readonly SingleHandlerEvent<Func<DirectMethodRequestReceivedEventArgs, Task<DirectMethodResponse>>> _directMethodInvoked =
            new(nameof(DirectMethodInvokedAsync));

        /// <summary>
        /// An event that executes whenever this device receives a direct method request from IoT hub. After executing the direct method, the device must
        /// provide a direct method response.
        /// </summary>
        /// <remarks>
        /// <para>
        /// Only one handler can be added at a time because only one direct method response can be sent per request. While no
        /// handler is added, requests are answered with <see cref="Outcome.MethodNotFound"/>.
        /// </para>
        /// <para>
        /// The handler runs in the background, so up to <see cref="DirectMethodClientOptions.MaxConcurrentDirectMethods"/> invocations can run at
        /// once without holding up other messages from IoT hub.
        /// </para>
        /// <para>
        /// <see cref="DirectMethodRequestReceivedEventArgs.CancellationToken"/> is cancelled at the request's response timeout minus the safety
        /// margin (see <see cref="DirectMethodClientOptions.SafetyMargin"/>), measured from when the request arrived. The handler's response is
        /// sent even if it returns later, but IoT hub discards a result that arrives after the response timeout. A handler that ignores the token
        /// keeps its invocation counted against <see cref="DirectMethodClientOptions.MaxConcurrentDirectMethods"/> until it returns.
        /// </para>
        /// <para>
        /// Response payloads must not exceed 128 KiB. An oversized response is logged and not sent. No result is sent if the handler throws.
        /// </para>
        /// </remarks>
        /// <exception cref="InvalidOperationException">Thrown when adding a handler while another handler is already added, or adding a multicast delegate.</exception>
        public event Func<DirectMethodRequestReceivedEventArgs, Task<DirectMethodResponse>>? DirectMethodInvokedAsync
        {
            add => _directMethodInvoked.Add(value);
            remove => _directMethodInvoked.Remove(value);
        }

        /// <summary>
        /// Construct a new <see cref="DirectMethodClient"/> instance.
        /// </summary>
        /// <param name="connection">The connection client this feature client will use.</param>
        /// <remarks>
        /// The provided connection client does not need to be connected before this constructor is called. However, the provided connection client must be connected prior
        /// to using this feature client to receive any direct methods.
        /// </remarks>
        /// <example>
        /// The recommended order to instantiate feature clients and the connection client is as follows:
        /// <code>
        /// // Construct all the clients your device will use
        /// ConnectionClient connectionClient = new();
        /// DirectMethodClient directMethodClient = new(connectionClient);
        /// 
        /// //Set all handlers 
        /// directMethodClient.DirectMethodInvokedAsync += SomeDirectMethodHandlingMethod;
        /// 
        /// // Open the connection (and start receiving direct methods)
        /// await connectionClient.ProvisionAndConnectAsync();
        /// </code>
        /// </example>
        public DirectMethodClient(IConnectionClient connection)
            : this(connection, new DirectMethodClientOptions())
        {
        }

        /// <summary>
        /// Construct a new <see cref="DirectMethodClient"/> instance.
        /// </summary>
        /// <param name="connection">The connection client this feature client will use.</param>
        /// <param name="options">The options for this client, such as how many direct method handlers it runs at once.</param>
        /// <exception cref="ArgumentNullException">Thrown if <paramref name="options"/> is null.</exception>
        /// <exception cref="ArgumentOutOfRangeException">
        /// Thrown if <see cref="DirectMethodClientOptions.MaxConcurrentDirectMethods"/> is less than 1, or
        /// <see cref="DirectMethodClientOptions.MinimumResponseTimeout"/> or <see cref="DirectMethodClientOptions.SafetyMargin"/> is negative.
        /// </exception>
        public DirectMethodClient(IConnectionClient connection, DirectMethodClientOptions options)
            : this(connection, options, TimeProvider.System)
        {
        }

        internal DirectMethodClient(IConnectionClient connection, DirectMethodClientOptions options, TimeProvider timeProvider)
        {
            ArgumentNullException.ThrowIfNull(options);
            ArgumentOutOfRangeException.ThrowIfLessThan(options.MaxConcurrentDirectMethods, 1, $"{nameof(options)}.{nameof(options.MaxConcurrentDirectMethods)}");
            ArgumentOutOfRangeException.ThrowIfLessThan(options.MinimumResponseTimeout, TimeSpan.Zero, $"{nameof(options)}.{nameof(options.MinimumResponseTimeout)}");
            if (options.SafetyMargin.HasValue)
            {
                ArgumentOutOfRangeException.ThrowIfLessThan(options.SafetyMargin.Value, TimeSpan.Zero, $"{nameof(options)}.{nameof(options.SafetyMargin)}");
            }

            _maxConcurrentDirectMethods = options.MaxConcurrentDirectMethods;
            _minimumResponseTimeout = options.MinimumResponseTimeout;
            _safetyMargin = options.SafetyMargin;
            _timeProvider = timeProvider;
            _connection = connection;
            _connection.PublishReceivedAsync += HandleReceivedMqttPublish;
        }

        // Completes once every method handler and publish this client started in the background has finished.
        internal async Task WhenIdleAsync()
        {
            while (!_backgroundWork.IsEmpty)
            {
                try
                {
                    await Task.WhenAll(_backgroundWork.Keys);
                }
                catch (Exception)
                {
                    // Background work logs its own failures.
                }
            }
        }

        private Task HandleReceivedMqttPublish(MqttPublishReceivedEventArgs args)
        {
            if (!args.Publish.Topic.StartsWith("ih/", StringComparison.Ordinal) || !args.Publish.Topic.EndsWith("/dev/methods", StringComparison.Ordinal))
            {
                // The publish is not relevant to this client, so ignore it. This check needs to happen prior to checking the deviceId within the topic b/c deviceId is
                // not available until after provisioning finishes and this client may be setup prior to provisioning. This allows this client to ignore DPS
                // publishes without needing to know the deviceId.
                return Task.CompletedTask;
            }

            var currentConnectionContext = _connection.GetCurrentConnectionContext();

            if (currentConnectionContext == null)
            {
                // This should never happen barring some race condition?
                Trace.TraceWarning("Received a direct method request, but the connection was lost. Ignoring it.");
                return Task.CompletedTask;
            }

            if (!args.Publish.Topic.Equals(DirectMethodsRequestTopic.Replace(IConnectionClient.DeviceIdPlaceholder, currentConnectionContext.DeviceId, StringComparison.Ordinal), StringComparison.Ordinal))
            {
                // Message isn't relevant to this device. Ignore it.
                return Task.CompletedTask;
            }

            MqttPublish publish = args.Publish;
            if (!publish.UserProperties.TryGetType(out string? directMethodMessageType, out int? directMethodMessageTypeValue))
            {
                Trace.TraceWarning("Received a direct method message, but it is either missing the message type or the message type is malformed. Ignoring it.");
                return Task.CompletedTask;
            }

            if (!directMethodMessageType.Equals(MethodRequestType, StringComparison.Ordinal))
            {
                Trace.TraceWarning("Received a direct method message of unrecognized type {0}. Ignoring it.", directMethodMessageType);
                return Task.CompletedTask;
            }

            if (directMethodMessageTypeValue != 1)
            {
                // The service may increment the protocol version of these messages over time. For now, there is only the one version, though
                Trace.TraceWarning("Received a direct method message whose type version ({0}) is not supported by this client (supported version: {1}). You may need to upgrade this library's version to handle this kind of message. Ignoring it.", directMethodMessageTypeValue, 1);
                return Task.CompletedTask;
            }

            HandleMethodRequest(publish);
            return Task.CompletedTask;
        }

        private void HandleMethodRequest(MqttPublish publish)
        {
            // The handler's deadline is measured from the moment the request arrived.
            long requestReceivedTimestamp = _timeProvider.GetTimestamp();

            if (!GuidExtensions.TryParseBytes(publish.CorrelationData, out Guid? requestId))
            {
                Trace.TraceWarning("Received a direct method request with a malformed request Id. Ignoring it.");
                return;
            }

            MethodRequest request;
            try
            {
                request = MethodRequest.Parser.ParseFrom(publish.Payload);
            }
            catch (InvalidProtocolBufferException ex)
            {
                Trace.TraceError("Received a direct method request for request Id {0} with a malformed payload. Ignoring it. Error: {1}", requestId.Value, ex.Message);
                return;
            }

            Func<DirectMethodRequestReceivedEventArgs, Task<DirectMethodResponse>>? methodHandler = _directMethodInvoked.Handler;
            if (methodHandler == null)
            {
                Trace.TraceError("Received a request for direct method {0} (request Id {1}), but no direct method handler is added, so answering it with method not found.", request.MethodName, requestId.Value);
                PublishResultInBackground(new MethodResult { Outcome = Outcome.MethodNotFound }, publish.CorrelationData, requestId.Value, request.ResponseTimeoutSeconds);
                return;
            }

            if (TimeSpan.FromSeconds(request.ResponseTimeoutSeconds) < _minimumResponseTimeout)
            {
                Trace.TraceWarning(
                    "Answering a request for direct method {0} (request Id {1}) with insufficient time: its response timeout of {2} s is less than the minimum of {3}.",
                    request.MethodName,
                    requestId.Value,
                    request.ResponseTimeoutSeconds,
                    _minimumResponseTimeout);
                PublishResultInBackground(new MethodResult { Outcome = Outcome.InsufficientTime }, publish.CorrelationData, requestId.Value, request.ResponseTimeoutSeconds);
                return;
            }

            if (!TryReserveCapacity())
            {
                Trace.TraceWarning(
                    "Answering a request for direct method {0} (request Id {1}) with device busy because this client is already running its maximum of {2} concurrent direct methods.",
                    request.MethodName,
                    requestId.Value,
                    _maxConcurrentDirectMethods);
                PublishResultInBackground(new MethodResult { Outcome = Outcome.DeviceBusy }, publish.CorrelationData, requestId.Value, request.ResponseTimeoutSeconds);
                return;
            }

            RunInBackground(() => ExecuteAsync(requestId.Value, request, publish.CorrelationData, methodHandler, requestReceivedTimestamp));
        }

        // Must only be called once this invocation holds a capacity slot, which it releases when the handler returns.
        private async Task ExecuteAsync(
            Guid requestId,
            MethodRequest request,
            byte[]? correlationData,
            Func<DirectMethodRequestReceivedEventArgs, Task<DirectMethodResponse>> methodHandler,
            long requestReceivedTimestamp)
        {
            TimeSpan responseTimeout = TimeSpan.FromSeconds(request.ResponseTimeoutSeconds);
            TimeSpan handlerBudget = responseTimeout - SafetyMargin(request.ResponseTimeoutSeconds) - _timeProvider.GetElapsedTime(requestReceivedTimestamp);
            using CancellationTokenSource executionDeadline = new(
                TimeSpan.FromMilliseconds(Math.Clamp(handlerBudget.TotalMilliseconds, 0, MaxTimerDueTimeMilliseconds)),
                _timeProvider);

            DirectMethodResponse? methodResponse;
            try
            {
                methodResponse = await methodHandler.Invoke(new()
                {
                    MethodName = request.MethodName,
                    Payload = request.Payload.Span.ToArray(),
                    CancellationToken = executionDeadline.Token
                });
            }
            catch (OperationCanceledException) when (executionDeadline.IsCancellationRequested)
            {
                Trace.TraceWarning("The direct method with name {0} (request Id {1}) did not finish before its execution deadline, so no result message will be sent.", request.MethodName, requestId);
                return;
            }
            catch (Exception e)
            {
                Trace.TraceError("The direct method handler for method {0} (request Id {1}) threw, so no result message will be sent. {2}", request.MethodName, requestId, e);
                return;
            }
            finally
            {
                // The invocation stops counting against the capacity limit once the handler returns control, even if it ran past its deadline.
                ReleaseCapacity();
            }

            MethodResult result;
            if (methodResponse == null)
            {
                // The unified direct method client returns null when it has no handler of its own.
                Trace.TraceError("Received a request for direct method {0} (request Id {1}), but no direct method handler is added, so answering it with method not found.", request.MethodName, requestId);
                result = new MethodResult { Outcome = Outcome.MethodNotFound };
            }
            else if (methodResponse.Payload != null && methodResponse.Payload.Length > MaxResponsePayloadSizeInBytes)
            {
                Trace.TraceError("The response to direct method {0} (request Id {1}) has a payload of {2} bytes, which exceeds the 128 KiB limit, so it will not be sent.", request.MethodName, requestId, methodResponse.Payload.Length);
                return;
            }
            else
            {
                result = new MethodResult
                {
                    Outcome = Outcome.Executed,
                    Status = methodResponse.Status,
                    Payload = methodResponse.Payload is null
                        ? ByteString.Empty
                        : ByteString.CopyFrom(methodResponse.Payload)
                };
            }

            // After the response timeout, IoT hub discards the result, so there's no point waiting longer than that to send it.
            TimeSpan remainingResponseTimeout = responseTimeout - _timeProvider.GetElapsedTime(requestReceivedTimestamp);
            await TryPublishResultAsync(result, correlationData, requestId, remainingResponseTimeout);
        }

        private void PublishResultInBackground(MethodResult result, byte[]? correlationData, Guid requestId, uint responseTimeoutSeconds)
        {
            RunInBackground(() => TryPublishResultAsync(result, correlationData, requestId, TimeSpan.FromSeconds(responseTimeoutSeconds)));
        }

        // Publishes the result, giving up once the service's response timeout has passed or this client is disposed.
        private async Task TryPublishResultAsync(MethodResult result, byte[]? correlationData, Guid requestId, TimeSpan expiresAfter)
        {
            if (expiresAfter <= TimeSpan.Zero)
            {
                Trace.TraceWarning("The response timeout for direct method request Id {0} has passed, so its {1} result will not be sent.", requestId, result.Outcome);
                return;
            }

            MqttPublish resultPublish = new()
            {
                Topic = DirectMethodsResponseTopic,
                QualityOfServiceLevel = MqttQualityOfServiceLevel.AtMostOnce,
                Payload = result.ToByteArray(),
                CorrelationData = correlationData,
                ContentType = ProtobufContentType
            };

            resultPublish.UserProperties.Add(new("type", Encoding.UTF8.GetBytes(MethodResultType)));

            using CancellationTokenSource expiry = CancellationTokenSource.CreateLinkedTokenSource(_disposalCancellation.Token);
            expiry.CancelAfter(TimeSpan.FromMilliseconds(Math.Clamp(expiresAfter.TotalMilliseconds, 0, MaxTimerDueTimeMilliseconds)));

            try
            {
                MqttPublishAck puback = await _connection.PublishAsync(resultPublish, expiry.Token);
                if (puback.ReasonCode != MqttPublishAckReasonCode.Success)
                {
                    Trace.TraceError(
                        "Failed to send the direct method result for request Id {0} because the MQTT broker rejected the publish with reason code {1} and reason string {2}",
                        requestId,
                        puback.ReasonCode,
                        puback.ReasonString);
                }
            }
            catch (OperationCanceledException) when (expiry.IsCancellationRequested)
            {
                Trace.TraceWarning("Gave up sending the direct method result for request Id {0} because its response timeout passed, or this client was disposed.", requestId);
            }
            catch (Exception e)
            {
                Trace.TraceError("Failed to send the direct method result for request Id {0}. {1}", requestId, e);
            }
        }

        private void RunInBackground(Func<Task> work)
        {
            Task task = Task.Run(work);
            _backgroundWork.TryAdd(task, 0);
            _ = task.ContinueWith(
                completed =>
                {
                    _backgroundWork.TryRemove(completed, out _);
                    if (completed.IsFaulted)
                    {
                        Trace.TraceError("Direct method background work failed. {0}", completed.Exception);
                    }
                },
                CancellationToken.None,
                TaskContinuationOptions.ExecuteSynchronously,
                TaskScheduler.Default);
        }

        private TimeSpan SafetyMargin(uint responseTimeoutSeconds)
        {
            // safety_margin = clamp(response_timeout_seconds * 0.10, 1s, 10s) unless the application configured its own.
            return _safetyMargin
                ?? TimeSpan.FromSeconds(Math.Clamp(responseTimeoutSeconds * 0.1, MinimumDefaultSafetyMargin.TotalSeconds, MaximumDefaultSafetyMargin.TotalSeconds));
        }

        private bool TryReserveCapacity()
        {
            while (true)
            {
                int active = Volatile.Read(ref _activeDirectMethods);
                if (active >= _maxConcurrentDirectMethods)
                {
                    return false;
                }

                if (Interlocked.CompareExchange(ref _activeDirectMethods, active + 1, active) == active)
                {
                    return true;
                }
            }
        }

        private void ReleaseCapacity()
        {
            Interlocked.Decrement(ref _activeDirectMethods);
        }

        private void DisposeCore()
        {
            _connection.PublishReceivedAsync -= HandleReceivedMqttPublish;
            try
            {
                _disposalCancellation.Cancel();
            }
            catch (ObjectDisposedException)
            {
            }
        }

        /// <summary>
        /// Releases the unmanaged resources used by this client and optionally disposes of the managed resources.
        /// </summary>
        /// <param name="disposing">true to release both managed and unmanaged resources; false to releases only unmanaged resources.</param>
        public void Dispose(bool disposing)
        {
            DisposeCore();
            if (disposing)
            {
                _connection.Dispose();
            }
        }

        /// <summary>
        /// Releases the unmanaged resources and disposes of the managed resources used by this client 
        /// </summary>
        public void Dispose()
        {
            GC.SuppressFinalize(this);
            DisposeCore();
            _connection.Dispose();
        }
    }
}