# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

#Requires -Version 7.0
# ARM deployment follows eng/scripts/New-AzureIoTGen2TestEnvironment.ps1 in
# azure-iot-sdks/azure-iot-sdk at da20156ed6c1768a89148b2e090431543d3c2a33.
# Tests create their own individual X.509 enrollments; no shared CA is needed. The certificate-management
# tests use a symmetric-key group linked to an ADR certificate policy (ensure-mqttv5-certificate-signing.ps1).
$ErrorActionPreference = 'Stop'
$arm = 'https://management.azure.com'
$hubApi = '2026-10-01-preview'
$dpsApi = '2026-11-02-preview'
$adrApi = '2026-11-02-preview'
# The DPS is created and checked at this version: older ones drop properties.disableLocalAuth.
$dpsLocalAuthApi = '2026-11-01'
$dpsServiceApi = '2026-11-01'
$dpsDataContributorRoleId = 'dfce44e4-17b7-4bd1-a6d1-04996ec95633'

function Protect-Secrets([string]$Text) {
    $Text = $Text -replace '(?i)("(?:primaryKey|secondaryKey|accessToken)"\s*:\s*")[^"]*', '$1<redacted>'
    $Text = $Text -replace '(?i)(SharedAccessKey\s*=\s*)[^;"\s]+', '$1<redacted>'
    $Text -replace '(?i)(\bsig=)[^&"\s]+', '$1<redacted>'
}

function Invoke-AzureJson([string[]]$Arguments, [switch]$Sensitive) {
    $output = ((& az @Arguments 2>&1) | Out-String).Trim()
    if ($LASTEXITCODE -ne 0) {
        $detail = if ($Sensitive) { 'response withheld' } else { Protect-Secrets $output }
        throw "Azure command '$($Arguments[0..1] -join ' ')' failed (exit $LASTEXITCODE): $detail"
    }
    if ($output) { $output | ConvertFrom-Json -Depth 50 }
}

function Invoke-Arm([string]$Method, [string]$Url, $Body, [switch]$Sensitive) {
    $arguments = @('rest', '--method', $Method, '--url', $Url, '--only-show-errors', '-o', 'json')
    $file = $null
    try {
        if ($null -ne $Body) {
            $file = New-TemporaryFile
            $Body | ConvertTo-Json -Depth 20 -Compress | Set-Content -LiteralPath $file -Encoding utf8NoBOM
            $arguments += @('--headers', 'Content-Type=application/json', '--body', "@$file")
        }
        Invoke-AzureJson $arguments -Sensitive:$Sensitive
    }
    finally {
        if ($file) { Remove-Item -LiteralPath $file -Force -ErrorAction SilentlyContinue }
    }
}

function Wait-Resource([string]$Url, [string]$Name, [int]$Minutes) {
    $deadline = [DateTime]::UtcNow.AddMinutes($Minutes)
    do {
        $resource = Invoke-Arm get $Url -Sensitive
        $state = $resource.properties.provisioningState
        if ($state -in 'Failed', 'Canceled') { throw "$Name provisioning $state." }
        if ($state -eq 'Succeeded' -and $resource.properties.state -eq 'Active') { return $resource }
        if ([DateTime]::UtcNow -ge $deadline) { throw "$Name did not become active within $Minutes minutes." }
        Write-Host "Waiting for $Name ($state / $($resource.properties.state))."
        Start-Sleep -Seconds 20
    } while ($true)
}

foreach ($name in 'E2E_LOCATION', 'E2E_RUN_ID', 'E2E_CONFIG_DIRECTORY') {
    if (-not [Environment]::GetEnvironmentVariable($name)) { throw "Missing $name." }
}
if ($env:E2E_RUN_ID -notmatch '^[a-fA-F0-9-]{36}-[0-9]+$') { throw 'Invalid E2E_RUN_ID.' }
& (Join-Path $PSScriptRoot 'cache-entra-access-tokens.ps1')
$account = Invoke-AzureJson @('account', 'show', '--only-show-errors', '-o', 'json')
$subscription = $account.id
# Probe each type with a list call: `az provider show` omits preview api-versions that ARM still serves.
foreach ($check in @(
        @('Microsoft.Devices/IotHubs', $hubApi),
        @('Microsoft.Devices/provisioningServices', $dpsApi),
        @('Microsoft.Devices/provisioningServices', $dpsLocalAuthApi),
        @('Microsoft.DeviceRegistry/namespaces', $adrApi))) {
    try { [void](Invoke-Arm get "$arm/subscriptions/$subscription/providers/$($check[0])?api-version=$($check[1])") }
    catch { throw "$($check[0]) api-version $($check[1]) is not available; check provider registration and preview access. $($_.Exception.Message)" }
}

$resourceGroup = "DotnetMqttv5E2E-Ado-$env:E2E_RUN_ID"
$suffix = [Guid]::NewGuid().ToString('N').Substring(0, 16)
$hubName = "dotnet-mqttv5-hub-$suffix"
$dpsName = "dotnet-mqttv5-dps-$suffix"
$namespaceName = "dotnet-mqttv5-adr-$suffix"
$scope = "/subscriptions/$subscription/resourceGroups/$resourceGroup"
$hubUrl = "$arm$scope/providers/Microsoft.Devices/IotHubs/${hubName}?api-version=$hubApi"
$dpsUrl = "$arm$scope/providers/Microsoft.Devices/provisioningServices/${dpsName}?api-version=$dpsApi"
$dpsLocalAuthUrl = "$arm$scope/providers/Microsoft.Devices/provisioningServices/${dpsName}?api-version=$dpsLocalAuthApi"
$exists = Invoke-AzureJson @('group', 'exists', '--name', $resourceGroup, '--only-show-errors', '-o', 'json')
if ($exists) { throw "Resource group $resourceGroup already exists; queue a new run instead of retrying setup." }
[void](Invoke-AzureJson @('group', 'create', '--name', $resourceGroup, '--location', $env:E2E_LOCATION,
        '--tags', 'purpose=dotnet-mqttv5-e2e', "CreatedOn=$([DateTime]::UtcNow.ToString('o'))",
        "project=$env:SYSTEM_TEAMPROJECTID", '--only-show-errors', '-o', 'json'))

# DPS starts first to fail early on subscription quota and provision alongside the hub.
[void](Invoke-Arm put $dpsLocalAuthUrl @{
        location = $env:E2E_LOCATION
        sku = @{ name = 'S1'; capacity = 1 }
        identity = @{ type = 'SystemAssigned' }
        # No shared access keys: enrollments are managed with Microsoft Entra tokens.
        properties = @{ disableLocalAuth = $true }
    })
[void](Invoke-Arm put $hubUrl @{
        location = $env:E2E_LOCATION
        sku = @{ name = 'S1'; capacity = 1 }
        identity = @{ type = 'SystemAssigned' }
        properties = @{
            connectionProfile = 'MqttV5'
            # No shared access keys: the tests call the hub with Microsoft Entra tokens.
            disableLocalAuth = $true
            routing = @{ routes = @(@{
                        name = 'device-messages-to-events'; source = 'DeviceMessages'; condition = 'true'
                        endpointNames = @('events'); isEnabled = $true
                    }) }
            mqttV5Settings = @{ topicGroups = @(@{
                        topicGroupId = 'e2e'; topicTemplates = @('e2e/{deviceId}/#', 'e2e/shared/#')
                    }) }
        }
    })
# Hub creation has taken over 30 minutes in some regions.
$hub = Wait-Resource $hubUrl 'MQTTv5 hub' 60
[void](Wait-Resource $dpsUrl 'DPS' 15)
if ($hub.properties.connectionProfile -ine 'MqttV5') { throw 'Created hub is not MQTTv5.' }

# The tests and the certificate-signing setup call the hub's and the DPS's service APIs with this pipeline's
# Microsoft Entra sign-in, not a shared access key.
$hubHostName = $hub.properties.serviceHostName
$dpsServiceHostName = (Invoke-Arm get $dpsLocalAuthUrl -Sensitive).properties.serviceOperationsHostName
$tokenPayload = (Invoke-AzureJson @('account', 'get-access-token', '--only-show-errors', '-o', 'json') -Sensitive).accessToken.Split('.')[1]
$tokenPayload = $tokenPayload.Replace('-', '+').Replace('_', '/')
$tokenPayload = $tokenPayload.PadRight($tokenPayload.Length + (4 - $tokenPayload.Length % 4) % 4, '=')
$principalId = ([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($tokenPayload)) | ConvertFrom-Json).oid
$principalType = if ($account.user.type -eq 'user') { 'User' } else { 'ServicePrincipal' }
foreach ($grant in @(
        @('IoT Hub Data Contributor', "$scope/providers/Microsoft.Devices/IotHubs/$hubName"),
        @($dpsDataContributorRoleId, "$scope/providers/Microsoft.Devices/provisioningServices/$dpsName"))) {
    [void](Invoke-AzureJson @('role', 'assignment', 'create', '--assignee-object-id', $principalId,
            '--assignee-principal-type', $principalType, '--role', $grant[0],
            '--scope', $grant[1], '--only-show-errors', '-o', 'json'))
}
# Resources that do not exist: 404 means the call was authorized. A role assignment reaches the service's nodes at
# different times, so require several authorized answers in a row.
$probes = @(
    @{ Name = "IoT Hub Data Contributor on $hubName"; Resource = 'https://iothubs.azure.net'
        Uri = "https://$hubHostName/devices/$([Guid]::NewGuid())?api-version=2021-04-12" },
    @{ Name = "Device Provisioning Service Data Contributor on $dpsName"; Resource = 'https://azure-devices-provisioning.net'
        Uri = "https://$dpsServiceHostName/enrollmentGroups/$([Guid]::NewGuid())?api-version=$dpsServiceApi" })
$deadline = [DateTime]::UtcNow.AddMinutes(15)
foreach ($probe in $probes) {
    $authorizedInARow = 0
    while ($authorizedInARow -lt 3) {
        $token = (Invoke-AzureJson @('account', 'get-access-token', '--resource', $probe.Resource,
                '--only-show-errors', '-o', 'json') -Sensitive).accessToken
        $response = Invoke-WebRequest -Uri $probe.Uri -Headers @{ Authorization = "Bearer $token" } -SkipHttpErrorCheck
        if ($response.StatusCode -in 200, 404) {
            $authorizedInARow++
            if ($authorizedInARow -lt 3) { Start-Sleep -Seconds 10 }
            continue
        }
        $authorizedInARow = 0
        if ([DateTime]::UtcNow -ge $deadline) {
            throw "$($probe.Name) still refuses the pipeline's Microsoft Entra sign-in (HTTP $($response.StatusCode))."
        }
        Write-Host "Waiting for $($probe.Name) to apply (HTTP $($response.StatusCode))."
        Start-Sleep -Seconds 20
    }
}
$token = $null

# The existing helper also creates fresh namespaces and handles RBAC replication.
$linkScript = Join-Path $PSScriptRoot '../../c/eng/e2e-mqttv5-adr-namespace.ps1'
& $linkScript -SubscriptionId $subscription -ResourceGroup $resourceGroup -HubName $hubName `
    -DpsName $dpsName -NamespaceName $namespaceName -HubApiVersion $hubApi `
    -DpsApiVersion $dpsApi -AdrApiVersion $adrApi
# The certificate-management tests provision through a symmetric-key group whose devices DPS issues certificates to.
$groupKey = & (Join-Path $PSScriptRoot 'ensure-mqttv5-certificate-signing.ps1') -SubscriptionId $subscription `
    -ResourceGroup $resourceGroup -DpsName $dpsName -NamespaceName $namespaceName `
    -AdrApiVersion $adrApi -DpsApiVersion $dpsApi -AuthenticateWithEntraId
if ($groupKey -isnot [string] -or -not $groupKey) { throw 'Certificate-signing setup did not return the enrollment group key.' }

$hub = Invoke-Arm get $hubUrl -Sensitive
# Read after every write of the DPS, at the version that reports disableLocalAuth.
$dps = Invoke-Arm get $dpsLocalAuthUrl -Sensitive
$group = @($hub.properties.mqttV5Settings.topicGroups | Where-Object topicGroupId -EQ 'e2e')
if ($group.Count -ne 1 -or
    (Compare-Object @($group[0].topicTemplates) @('e2e/{deviceId}/#', 'e2e/shared/#'))) {
    throw 'Hub does not report the required custom-topic templates after ADR linking.'
}
if ($hub.properties.disableLocalAuth -ne $true) {
    throw "Hub $hubName does not report local authentication disabled after ADR linking."
}
Write-Host "Hub $hubName has local authentication disabled."
if ($dps.properties.disableLocalAuth -ne $true) {
    throw "DPS $dpsName does not report local authentication disabled at api-version $dpsLocalAuthApi."
}
Write-Host "DPS $dpsName has local authentication disabled."
if (-not $hub.properties.serviceHostName -or
    -not $dps.properties.serviceOperationsHostName -or -not $dps.properties.deviceProvisioningHostName -or
    -not $dps.properties.idScope) {
    throw 'Provisioned environment is missing service endpoints.'
}

$config = @{
    IOTHUB_HOSTNAME_MQTTV5 = $hubHostName
    IOT_DPS_SERVICE_HOSTNAME_MQTTV5 = $dps.properties.serviceOperationsHostName
    IOT_DPS_ID_SCOPE_MQTTV5 = $dps.properties.idScope
    IOT_DPS_GLOBAL_ENDPOINT_MQTTV5 = $dps.properties.deviceProvisioningHostName
    IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY_MQTTV5 = $groupKey
}
New-Item -ItemType Directory -Force $env:E2E_CONFIG_DIRECTORY | Out-Null
$configPath = Join-Path $env:E2E_CONFIG_DIRECTORY 'set_test_env_vars.ps1'
try {
    Set-Content $configPath ($config.GetEnumerator() |
        ForEach-Object { "`$env:{0} = '{1}'" -f $_.Key, $_.Value.Replace("'", "''") })
    & (Join-Path $PSScriptRoot 'protect-test-config.ps1') -Path $configPath
}
finally {
    Remove-Item $configPath -Force -ErrorAction SilentlyContinue
}
