// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Microsoft.Azure.Iot.Device.MQTTv5.DirectMethods;
using Microsoft.Azure.Iot.Device.MQTTv5.Models;
using Xunit;
using Microsoft.Azure.Iot.Device.IntegrationTests.Models;
using Microsoft.Azure.Devices;
using Microsoft.Azure.Devices.Common.Exceptions;
using Microsoft.Azure.Iot.Device.Models.DirectMethods;

namespace Microsoft.Azure.Iot.Device.IntegrationTests.MQTTv5
{
    [Trait(Setup.HubTrait, Setup.MQTTv5HubTraitValue)]
    public class DirectMethodClientIntegrationTests
    {
        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task TestDirectMethods()
        {
            string expectedDirectMethodName = "someDirectMethod-" + Guid.NewGuid().ToString();
            uint expectedResponseTimeout = 20;
            uint expectedConnectTimeout = 20;

            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateConnectedMQTTv5ConnectionClientAsync(null, null, cancellationToken: TestContext.Current.CancellationToken);
            using DirectMethodClient directMethodClient = new DirectMethodClient(testDeviceContext.ConnectionClient);

            try
            {
                ServiceClient serviceClient = Setup.GetMQTTv5IotHubServiceClient();
                var directMethodInvocation = new CloudToDeviceMethod(expectedDirectMethodName, TimeSpan.FromSeconds(expectedResponseTimeout), TimeSpan.FromSeconds(expectedConnectTimeout));
                SimpleDirectMethodPayload expectedRequestPayload = new()
                {
                    SomeInt = 5,
                    SomeString = Guid.NewGuid().ToString(),
                };

                SimpleDirectMethodPayload expectedResponsePayload = new()
                {
                    SomeInt = 6,
                    SomeString = Guid.NewGuid().ToString(),
                };

                directMethodInvocation.SetPayloadJson(expectedRequestPayload.ToJson());

                int actualDirectMethodRequestsReceivedCount = 0;

                TaskCompletionSource<DirectMethodRequestReceivedEventArgs> DirectMethodReceivedTcs = new();
                directMethodClient.DirectMethodInvokedAsync += (args) =>
                {
                    if (args.MethodName.Equals(expectedDirectMethodName, StringComparison.Ordinal))
                    {
                        if (args.Payload == null)
                        {
                            return Task.FromResult(new DirectMethodResponse() { Status = 400 }); // Unexpected request payload shape
                        }

                        var requestPayload = SimpleDirectMethodPayload.FromJsonBytes(args.Payload);

                        if (requestPayload.SomeString != null && requestPayload.SomeString.Equals(expectedRequestPayload.SomeString, StringComparison.Ordinal) && requestPayload.SomeInt == expectedRequestPayload.SomeInt)
                        {
                            actualDirectMethodRequestsReceivedCount++;
                            DirectMethodResponse response = new()
                            {
                                Status = 200,
                                Payload = expectedResponsePayload.ToJsonByteArray(), // Echo back the request payload
                            };

                            DirectMethodReceivedTcs.TrySetResult(args);

                            return Task.FromResult(response);
                        }
                        else
                        {
                            return Task.FromResult(new DirectMethodResponse() { Status = 400 }); // Unexpected request payload shape
                        }
                    }
                    else
                    {
                        return Task.FromResult(new DirectMethodResponse() { Status = 404 }); // unexpected direct method name
                    }
                };

                var directMethodResponse = await serviceClient.InvokeDeviceMethodAsync(testDeviceContext.DeviceId, directMethodInvocation, TestContext.Current.CancellationToken);

                // The direct method request received by the device is validated in the callback itself, so no assertions needed here other than that the TCS completed.
                var receivedDirectMethod = await DirectMethodReceivedTcs.Task.WaitAsync(TestContext.Current.CancellationToken);

                // Validate the direct method response that was received by the service client
                Assert.Equal(200, directMethodResponse.Status);
                Assert.NotNull(directMethodResponse.GetPayloadAsJson());
                SimpleDirectMethodPayload responsePayload = SimpleDirectMethodPayload.FromJson(directMethodResponse.GetPayloadAsJson());
                Assert.Equal(expectedResponsePayload.SomeInt, responsePayload.SomeInt);
                Assert.Equal(expectedResponsePayload.SomeString, responsePayload.SomeString);
                Assert.Equal(1, actualDirectMethodRequestsReceivedCount);
            }
            finally
            {
                await testDeviceContext.DisposeAsync(); // Dispose this before any feature clients so that the test device identity can be cleaned up and the MQTT client disconnected gracefully
            }
        }

        [Fact(Timeout = Setup.TestTimeoutMilliseconds)]
        public async Task RejectsDirectMethodWithInsufficientTime() // Send one DM with too short a response timeout, then another with enough, and check that the device's DM callback only sees the second
        {
            string expectedDirectMethod1Name = "someDirectMethod-" + Guid.NewGuid().ToString();
            string expectedDirectMethod2Name = "someDirectMethod-" + Guid.NewGuid().ToString();
            uint minimumResponseTimeout = 30;
            uint insufficientResponseTimeout = 10;
            uint expectedResponseTimeout = 40;
            uint expectedConnectTimeout = 10;

            MQTTv5DeviceTestContext testDeviceContext = await Setup.CreateConnectedMQTTv5ConnectionClientAsync(null, null, cancellationToken: TestContext.Current.CancellationToken);
            using DirectMethodClient directMethodClient = new DirectMethodClient(
                testDeviceContext.ConnectionClient,
                new DirectMethodClientOptions { MinimumResponseTimeout = TimeSpan.FromSeconds(minimumResponseTimeout) });

            try
            {
                ServiceClient serviceClient = Setup.GetMQTTv5IotHubServiceClient();
                var directMethod1Invocation = new CloudToDeviceMethod(expectedDirectMethod1Name, TimeSpan.FromSeconds(insufficientResponseTimeout), TimeSpan.FromSeconds(expectedConnectTimeout));
                var directMethod2Invocation = new CloudToDeviceMethod(expectedDirectMethod2Name, TimeSpan.FromSeconds(expectedResponseTimeout), TimeSpan.FromSeconds(expectedConnectTimeout));
                SimpleDirectMethodPayload expectedRequest1Payload = new()
                {
                    SomeInt = 5,
                    SomeString = Guid.NewGuid().ToString(),
                };

                SimpleDirectMethodPayload expectedRequest2Payload = new()
                {
                    SomeInt = 7,
                    SomeString = Guid.NewGuid().ToString(),
                };

                SimpleDirectMethodPayload expectedResponsePayload = new()
                {
                    SomeInt = 6,
                    SomeString = Guid.NewGuid().ToString(),
                };

                directMethod1Invocation.SetPayloadJson(expectedRequest1Payload.ToJson());
                directMethod2Invocation.SetPayloadJson(expectedRequest2Payload.ToJson());

                int actualDirectMethodRequestsReceivedCount = 0;
                int unexpectedDirectMethodRequestsReceivedCount = 0;

                TaskCompletionSource<DirectMethodRequestReceivedEventArgs> DirectMethodReceivedTcs = new();
                directMethodClient.DirectMethodInvokedAsync += (args) =>
                {
                    if (args.MethodName.Equals(expectedDirectMethod1Name, StringComparison.Ordinal))
                    {
                        Interlocked.Increment(ref unexpectedDirectMethodRequestsReceivedCount);
                        return Task.FromResult(new DirectMethodResponse() { Status = 429 }); // This shouldn't be reached during the test since this direct method's response timeout is too short
                    }
                    else if (args.MethodName.Equals(expectedDirectMethod2Name, StringComparison.Ordinal))
                    {
                        if (args.Payload == null)
                        {
                            return Task.FromResult(new DirectMethodResponse() { Status = 400 }); // Unexpected request payload shape
                        }

                        var requestPayload = SimpleDirectMethodPayload.FromJsonBytes(args.Payload);

                        if (requestPayload.SomeString != null && requestPayload.SomeString.Equals(expectedRequest2Payload.SomeString, StringComparison.Ordinal) && requestPayload.SomeInt == expectedRequest2Payload.SomeInt)
                        {
                            actualDirectMethodRequestsReceivedCount++;
                            DirectMethodResponse response = new()
                            {
                                Status = 200,
                                Payload = expectedResponsePayload.ToJsonByteArray(), // Echo back the request payload
                            };

                            DirectMethodReceivedTcs.TrySetResult(args);

                            return Task.FromResult(response);
                        }
                        else
                        {
                            return Task.FromResult(new DirectMethodResponse() { Status = 400 }); // Unexpected request payload shape
                        }
                    }
                    else
                    {
                        return Task.FromResult(new DirectMethodResponse() { Status = 404 }); // unexpected direct method name
                    }
                };

                await Assert.ThrowsAnyAsync<IotHubException>(
                    () => serviceClient.InvokeDeviceMethodAsync(testDeviceContext.DeviceId, directMethod1Invocation, TestContext.Current.CancellationToken));

                var directMethod2Response = await serviceClient.InvokeDeviceMethodAsync(testDeviceContext.DeviceId, directMethod2Invocation, TestContext.Current.CancellationToken);

                // The direct method request received by the device is validated in the callback itself, so no assertions needed here other than that the TCS completed.
                var receivedDirectMethod = await DirectMethodReceivedTcs.Task.WaitAsync(TestContext.Current.CancellationToken);

                // Validate the direct method response that was received by the service client
                Assert.Equal(200, directMethod2Response.Status);
                Assert.NotNull(directMethod2Response.GetPayloadAsJson());
                SimpleDirectMethodPayload responsePayload = SimpleDirectMethodPayload.FromJson(directMethod2Response.GetPayloadAsJson());
                Assert.Equal(expectedResponsePayload.SomeInt, responsePayload.SomeInt);
                Assert.Equal(expectedResponsePayload.SomeString, responsePayload.SomeString);
                Assert.Equal(1, actualDirectMethodRequestsReceivedCount);
                Assert.Equal(0, unexpectedDirectMethodRequestsReceivedCount);
            }
            finally
            {
                await testDeviceContext.DisposeAsync(); // Dispose this before any feature clients so that the test device identity can be cleaned up and the MQTT client disconnected gracefully
            }
        }
    }
}
