# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

# Gets an access token for each Microsoft Entra resource that provisioning calls, so the Azure CLI caches it.
# Run it first in an AzureCLI@2 task signed in with workload identity federation. The task's federated token
# expires minutes after each sign-in, and keepAzSessionActive renews it only every 8 minutes. The CLI keeps
# serving cached access tokens (valid about an hour) in between, but a first token request for another
# resource in that gap fails with AADSTS700024.
$ErrorActionPreference = 'Stop'
$resources = @(
    # 'az rest' in the AzIotSdkTest module (Invoke-AzRest) and the module's own REST calls.
    @('--resource', 'https://management.azure.com/'),
    @('--resource', 'https://management.azure.com'),
    # IoT Hub and DPS service APIs: 'az iot ... --auth-type login' and Microsoft Entra REST calls.
    @('--resource', 'https://iothubs.azure.net'),
    @('--resource', 'https://azure-devices-provisioning.net'),
    # 'az role assignment list --assignee' looks the principal up in Microsoft Graph.
    @('--resource-type', 'ms-graph'))
foreach ($resource in $resources) {
    az account get-access-token @resource --only-show-errors -o none
    if ($LASTEXITCODE -ne 0) { throw "Could not get a Microsoft Entra access token ($($resource -join ' '))." }
}
