// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Xunit;

[assembly: AssemblyFixture(typeof(Microsoft.Azure.Iot.Device.IntegrationTests.IotHubServiceTokenFixture))]

namespace Microsoft.Azure.Iot.Device.IntegrationTests
{
    /// <summary>
    /// Gets the IoT hub service token once before any test starts. <see cref="Microsoft.Azure.Devices.RegistryManager"/>
    /// requests tokens synchronously, so tests starting in parallel would otherwise block the thread-pool threads that the
    /// first Azure CLI token request needs to complete, until that request times out.
    /// </summary>
    public sealed class IotHubServiceTokenFixture : IAsyncLifetime
    {
        public ValueTask InitializeAsync() => Setup.CacheIotHubServiceTokenAsync(TestContext.Current.CancellationToken);

        public ValueTask DisposeAsync() => ValueTask.CompletedTask;
    }
}
