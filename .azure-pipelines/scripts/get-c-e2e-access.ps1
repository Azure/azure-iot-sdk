# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

# Runs in an AzureCLI@2 task of a C e2e or mqttv5 e2e job (steps-c-e2e-access.yml). Sets the
# secret variables hubAccessToken, eventHubsAccessToken and dpsAccessToken: the service
# connection's Microsoft Entra tokens for https://iothubs.azure.net, https://eventhubs.azure.net
# and https://azure-devices-provisioning.net. Not with E2E_CSR but for the CSR samples
# (E2E_SAMPLES_SLOT): the CSR suites make no hub or DPS service calls.
#
# With E2E_SHARED_KEY_VAULT, the job runs on the shared environment: this reads its E2E-SHARED-*
# (with E2E_CSR, E2E-CSR-SHARED-*) secrets from that vault and writes the job's test configuration
# (c/eng/e2e-shared-device.ps1 -EntraAuthentication, or -Csr) to
# E2E_CONFIG_DIRECTORY/set_test_env_vars.ps1, with a new device at index
# E2E_DEVICE_INDEX_OS * 4 + E2E_DEVICE_INDEX_GROUP or, for a samples job, at index E2E_SAMPLES_SLOT
# with consumer group samples-<slot>. With several group indexes (E2E_DEVICE_INDEX_GROUP
# comma-separated, not with E2E_CSR), one device each, in set_test_env_vars_<index>.ps1. The CSR
# samples take both: a CSR bootstrap device, and the hub and Event Hub secrets of E2E-SHARED-*, the
# hub the shared CSR groups assign to. With E2E_CSR, E2E_DOTNET (the .NET CSR suite) takes that hub
# too. Without E2E_CSR, E2E-SHARED-DPS-SERVICE-HOSTNAME (DPS service calls with dpsAccessToken) and
# E2E-SHARED-DPS-CS are optional; one is required. The configuration holds keys:
# import-test-config.ps1 reads and deletes it.

$ErrorActionPreference = 'Stop'
$csr = $env:E2E_CSR -eq 'true'
$samples = [bool]$env:E2E_SAMPLES_SLOT
$dotnet = $env:E2E_DOTNET -eq 'true'

if (-not $csr -or $samples) {
    $resources = @{
        hubAccessToken = 'https://iothubs.azure.net'
        eventHubsAccessToken = 'https://eventhubs.azure.net'
        dpsAccessToken = 'https://azure-devices-provisioning.net'
    }
    foreach ($resource in $resources.GetEnumerator()) {
        $token = az account get-access-token --resource $resource.Value --query accessToken -o tsv --only-show-errors
        if ($LASTEXITCODE -ne 0 -or -not $token) { throw "Could not get an access token for $($resource.Value)." }
        Write-Host "##vso[task.setvariable variable=$($resource.Key);issecret=true]$token"
    }
}

if (-not $env:E2E_SHARED_KEY_VAULT) { return }

$required = @('E2E_RUN_ID', 'E2E_CONFIG_DIRECTORY', 'BUILD_BUILDID')
if (-not $samples) { $required += @('E2E_DEVICE_INDEX_OS', 'E2E_DEVICE_INDEX_GROUP') }
foreach ($name in $required) {
    if (-not (Get-Item "env:$name" -ErrorAction SilentlyContinue).Value) { throw "$name is not set." }
}

$hubNames = @('IOTHUB_HOSTNAME', 'EVENTHUB_KEYLESS_CS', 'EVENTHUB_PARTITION_COUNT') | ForEach-Object { "E2E_SHARED_$_" }
$names = if ($csr) {
    @('GROUP_CA', 'ID_SCOPE', 'DPS_HOST', 'SAS_GROUP_KEY') | ForEach-Object { "E2E_CSR_SHARED_$_" }
    if ($samples -or $dotnet) { $hubNames }
} else {
    $hubNames + (@('GROUP_CA', 'ID_SCOPE', 'SAS_GROUP_KEY') | ForEach-Object { "E2E_SHARED_$_" })
}
$optionalNames = if ($csr) { @() } else { @('E2E_SHARED_DPS_SERVICE_HOSTNAME', 'E2E_SHARED_DPS_CS') }
$errorFile = New-TemporaryFile
foreach ($name in @($names) + $optionalNames) {
    $secret = $name.Replace('_', '-')
    $value = az keyvault secret show --vault-name $env:E2E_SHARED_KEY_VAULT --name $secret --query value -o tsv --only-show-errors 2>$errorFile
    if ($LASTEXITCODE -ne 0 -and $name -in $optionalNames -and (Get-Content -Raw $errorFile) -match 'SecretNotFound') {
        # AzureCLI@2 fails the task on a nonzero exit code left by the last command.
        $global:LASTEXITCODE = 0
        continue
    }
    if ($LASTEXITCODE -ne 0 -or -not $value) { throw "Could not read $secret from $($env:E2E_SHARED_KEY_VAULT): $(Get-Content -Raw $errorFile)" }
    # Masked: the CA key signs devices that the shared enrollment group admits.
    if ($name -match '_(GROUP_CA|SAS_GROUP_KEY|DPS_CS)$') { Write-Host "##vso[task.setsecret]$value" }
    Set-Item "env:$name" $value
}
Remove-Item $errorFile

$outFile = Join-Path $env:E2E_CONFIG_DIRECTORY 'set_test_env_vars.ps1'
if ($samples) {
    # Consumer groups samples-0..samples-7 of the shared Event Hub, one per samples job; the CSR
    # samples (slots 0..3) share samples-0..samples-3 with the others.
    $slot = [int]$env:E2E_SAMPLES_SLOT
    $kind = if ($csr) { 'csr-samples' } else { 'samples' }
    & (Join-Path $PSScriptRoot '../../c/eng/e2e-shared-device.ps1') -EntraAuthentication -Csr:$csr `
        -RegistrationId "ci-ado-$kind-$($env:E2E_RUN_ID)-$slot" -DeviceIndex $slot -ConsumerGroup "samples-$slot" `
        -OutFile $outFile
    return
}
$indexes = @($env:E2E_DEVICE_INDEX_GROUP.Split(',') | ForEach-Object { [int]$env:E2E_DEVICE_INDEX_OS * 4 + [int]$_ })
if ($csr) {
    if ($indexes.Count -ne 1) { throw 'A CSR job takes one device index.' }
    & (Join-Path $PSScriptRoot '../../c/eng/e2e-shared-device.ps1') -Csr -EntraAuthentication:$dotnet `
        -RegistrationId "ci-ado-csr-$($env:E2E_RUN_ID)-$($indexes[0])" -DeviceIndex $indexes[0] -OutFile $outFile
    return
}
foreach ($index in $indexes) {
    # Consumer groups e2e-0..e2e-11 of the shared Event Hub. Event Hubs allows 5 readers per
    # partition and consumer group, and each device's tests read every partition: a run's 15
    # devices use each group at most twice, and consecutive runs start at different groups.
    $consumerGroup = 'e2e-' + (([long]$env:BUILD_BUILDID + $index) % 12)
    $file = if ($indexes.Count -gt 1) { Join-Path $env:E2E_CONFIG_DIRECTORY "set_test_env_vars_$index.ps1" } else { $outFile }
    & (Join-Path $PSScriptRoot '../../c/eng/e2e-shared-device.ps1') -EntraAuthentication `
        -RegistrationId "ci-ado-$($env:E2E_RUN_ID)-$index" -DeviceIndex $index -ConsumerGroup $consumerGroup `
        -OutFile $file
}
