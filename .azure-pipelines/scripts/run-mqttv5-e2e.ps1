# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
if ($env:E2E_SHARED_KEY_VAULT) {
    # The shared MQTTv5 environment of ci-c-e2e-mqttv5; this AzureCLI@2 task's sign-in reads it.
    foreach ($entry in @{ IOTHUB_HOSTNAME_MQTTV5 = 'IOTHUB-HOSTNAME'; IOT_DPS_CONNECTION_STRING_MQTTV5 = 'DPS-CS'
            IOT_DPS_ID_SCOPE_MQTTV5 = 'ID-SCOPE'; IOT_DPS_GLOBAL_ENDPOINT_MQTTV5 = 'DPS-HOST'
            # Set up by ensure-mqttv5-certificate-signing.ps1 -KeyVaultName.
            IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY_MQTTV5 = 'SAS-GROUP-KEY' }.GetEnumerator()) {
        $secret = "E2E-MQTTV5-SHARED-$($entry.Value)"
        $value = az keyvault secret show --vault-name $env:E2E_SHARED_KEY_VAULT --name $secret --query value -o tsv --only-show-errors
        if ($LASTEXITCODE -ne 0 -or -not $value) { throw "Could not read $secret from $($env:E2E_SHARED_KEY_VAULT)." }
        if ($entry.Value -in 'DPS-CS', 'SAS-GROUP-KEY') {
            Write-Host "##vso[task.setsecret]$value"
            if ($value -match 'SharedAccessKey=([^;]+)') { Write-Host "##vso[task.setsecret]$($Matches[1])" }
        }
        [Environment]::SetEnvironmentVariable($entry.Key, $value)
    }
}
else {
    & (Join-Path $PSScriptRoot 'import-test-config.ps1')
}
foreach ($name in @('IOTHUB_HOSTNAME_MQTTV5',
    'IOT_DPS_ID_SCOPE_MQTTV5', 'IOT_DPS_GLOBAL_ENDPOINT_MQTTV5', 'IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY_MQTTV5')) {
    if ([string]::IsNullOrWhiteSpace([Environment]::GetEnvironmentVariable($name))) {
        throw "Missing $name in test configuration."
    }
}
# A provisioned DPS has local authentication disabled and is reached with Microsoft Entra ID; the shared one with its key.
if ([string]::IsNullOrWhiteSpace($env:IOT_DPS_SERVICE_HOSTNAME_MQTTV5) -and
    [string]::IsNullOrWhiteSpace($env:IOT_DPS_CONNECTION_STRING_MQTTV5)) {
    throw 'Missing IOT_DPS_SERVICE_HOSTNAME_MQTTV5 or IOT_DPS_CONNECTION_STRING_MQTTV5 in test configuration.'
}
$results = Join-Path $env:COMMON_TESTRESULTSDIRECTORY 'mqttv5'
$null = New-Item -ItemType Directory -Force -Path $results
# Published with the raw test results, to diagnose failures from the client's side.
$env:E2E_CLIENT_TRACE_FILE = Join-Path $results 'client-trace.log'
$project = Join-Path $PSScriptRoot '../../dotnet/tests/Microsoft.Azure.Iot.Device.IntegrationTests/Microsoft.Azure.Iot.Device.IntegrationTests.csproj'
& dotnet test $project --no-build `
    --filter 'Hub=MQTTv5&Category!=Longhaul' `
    --logger 'trx;LogFileName=test-results.trx' --results-directory $results `
    -- xunit.parallelizeAssembly=true
if ($LASTEXITCODE -ne 0) { throw "MQTTv5 integration tests failed (exit $LASTEXITCODE)." }
$reportPath = Join-Path $results 'test-results.trx'
if (-not (Test-Path -LiteralPath $reportPath)) { throw 'MQTTv5 tests produced no TRX report.' }
[xml]$report = Get-Content -LiteralPath $reportPath -Raw
if ([int]$report.TestRun.ResultSummary.Counters.executed -lt 1) {
    throw 'No MQTTv5 tests executed; check the filter and test prerequisites.'
}
