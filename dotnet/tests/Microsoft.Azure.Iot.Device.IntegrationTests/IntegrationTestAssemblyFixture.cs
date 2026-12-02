// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using System.Diagnostics;
using Xunit;

[assembly: AssemblyFixture(typeof(Microsoft.Azure.Iot.Device.IntegrationTests.IntegrationTestAssemblyFixture))]

namespace Microsoft.Azure.Iot.Device.IntegrationTests
{
    /// <summary>
    /// Runs once before any test starts.
    /// <list type="bullet">
    /// <item>Sends the SDK's <see cref="Trace"/> messages to each test's output.</item>
    /// <item>Gets the IoT hub service token. <see cref="Microsoft.Azure.Devices.RegistryManager"/> requests tokens
    /// synchronously, so tests starting in parallel would otherwise block the thread-pool threads that the first Azure CLI
    /// token request needs to complete.</item>
    /// <item>When <c>E2E_WARM_UP_DPS</c> is <c>true</c>, waits until Device Provisioning Service assigns devices promptly
    /// (see <see cref="Setup.WarmUpDeviceProvisioningServiceAsync"/>).</item>
    /// </list>
    /// </summary>
    public sealed class IntegrationTestAssemblyFixture : IAsyncLifetime
    {
        private readonly TestOutputTraceListener _traceListener = new();

        public async ValueTask InitializeAsync()
        {
            Trace.Listeners.Add(_traceListener);
            await Setup.CacheIotHubServiceTokenAsync(TestContext.Current.CancellationToken);
            if (string.Equals(Environment.GetEnvironmentVariable("E2E_WARM_UP_DPS"), "true", StringComparison.OrdinalIgnoreCase))
            {
                await Setup.WarmUpDeviceProvisioningServiceAsync(
                    devicesPerRound: 8,
                    cleanRoundsRequired: 3,
                    registrationTimeout: TimeSpan.FromSeconds(20),
                    warmUpTimeout: TimeSpan.FromMinutes(5),
                    TestContext.Current.CancellationToken);
            }
        }

        public ValueTask DisposeAsync()
        {
            Trace.Listeners.Remove(_traceListener);
            _traceListener.Dispose();
            return ValueTask.CompletedTask;
        }
    }
}
