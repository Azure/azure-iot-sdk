# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

#Requires -Version 7.0

<#
.SYNOPSIS
    Service side of the software updates e2e suite: stages the offers the
    device suite consumes, checks what the service recorded, and cleans up.

.DESCRIPTION
    One offer per scenario. Each is an imported update whose compatibility is
    unique to the offer set and the scenario. An onboarding-route offer also
    has an Azure Device Registry OnboardingUpdate job, scheduled with one run,
    which serves every compatible device. A regular-route offer is the update
    only: New-SuE2ERegularOffer targets it at one registered device, with a
    group whose only member is that device and a SoftwareUpdate job on that
    group, and Remove-SuE2ERegularOffer deletes both. So scenarios never see
    each other's offers, and a regular-route offer reaches no other device.

    Calls the published REST APIs (api-version 2026-11-02-preview):
      - Device Update data plane: updates:import, updates/operations, updates DELETE
      - Microsoft.DeviceRegistry: namespaces/groups, groups/listMembers,
        namespaces/jobs, jobs/runs, runs/listResults
    Tokens and blob uploads go through the Azure CLI, which must be logged in.

    Configuration, all required:
      AZ_IOT_E2E_SU_SUBSCRIPTION_ID   subscription of the environment
      AZ_IOT_E2E_SU_RESOURCE_GROUP    its resource group
      AZ_IOT_E2E_SU_LOCATION          location of the ADR namespace
      AZ_IOT_E2E_SU_ADR_NAMESPACE     ADR namespace linked to the update instance
      AZ_IOT_E2E_SU_ADU_ENDPOINT      Device Update data-plane host name
      AZ_IOT_E2E_SU_STORAGE_ACCOUNT   storage the update files are imported from
      AZ_IOT_E2E_SU_STORAGE_CONTAINER container in it
    Optional:
      AZ_IOT_E2E_SU_ARM_ENDPOINT      ARM endpoint for requests (may be regional);
                                      default https://management.azure.com. Tokens
                                      are always for https://management.azure.com/.

.EXAMPLE
    Import-Module ./SuE2E.psm1
    New-SuE2EOffers -RunId $env:GITHUB_RUN_ID -StatePath ./su-offers.json   # -Reuse keeps what exists
    # ... run ctest -R e2e_su ...
    Test-SuE2EOffers -StatePath ./su-offers.json -RegistrationId $env:AZ_IOT_E2E_SU_REG_ID
    # A regular-route offer, once the device has registered (su-e2e-offer.ps1 wraps these):
    New-SuE2ERegularOffer -StatePath ./su-offers.json -Scenario REGULAR -RegistrationId $id -OfferPath ./regular.json
    Test-SuE2EOffer -StatePath ./su-offers.json -Scenario REGULAR -RegistrationId $id -OfferPath ./regular.json
    Remove-SuE2ERegularOffer -OfferPath ./regular.json
    Remove-SuE2EOffers -StatePath ./su-offers.json
#>

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$script:ApiVersion = '2026-11-02-preview'
$script:AduScope = 'https://api.adu.microsoft.com/'
# Token audience for Azure Resource Manager. Fixed: a regional ARM endpoint
# (AZ_IOT_E2E_SU_ARM_ENDPOINT) serves requests but is not a token audience.
$script:ArmScope = 'https://management.azure.com/'

# Download handler id the test delta offers name; e2e_su_offer_test.c registers
# a handler with this id (E2E_SU_TEST_DELTA_HANDLER_ID).
$script:TestDeltaHandlerId = 'sdke2e/xor-delta:1'
# Id of the reference handler (AZ_IOT_SU_DELTA_DOWNLOAD_HANDLER_ID), and its test
# vectors, shared with the unit tests: target.swu = source.swu + delta.bin.
$script:MicrosoftDeltaHandlerId = 'microsoft/delta:1'
$script:DeltaVectorsDir = Join-Path $PSScriptRoot '../../unit/data/su_delta'
# Device Update limit on the update names of one provider (Standard SKU).
$script:MaxUpdateNamesPerProvider = 25
# Update providers: the device suites' offers, and the samples' (their own provider, so their names
# do not count toward the suites' limit).
$script:SuiteProvider = 'sdke2e'
$script:SampleProvider = 'sdke2es'
# Blob a standing offer set's RunId is appended to, overwritten by each run that uses the set.
$script:OfferSetUseMarkerPrefix = 'sdke2e/used/'
# Hours a run of ci-c-e2e-adu.yml may use the offer set it staged (offers job, then e2e_su job):
# a set used more recently is never deleted to make room.
$script:OfferSetInUseHours = 8

# Scenario name -> device-suite variable holding its model, and the per-device
# job result status the service is expected to record once the suite has run.
# Delta = 'Test' or 'Microsoft': the update's file names the test or the
# reference download handler and has a related file (see Import-SuE2EUpdate);
# absent: a plain one-file update.
# Route = 'Regular': offered on the regular route (requestSoftwareUpdates), to one registered
# device at a time (New-SuE2ERegularOffer); absent: the onboarding route, an OnboardingUpdate job.
# Sample = $true: consumed by a sample (tests/e2e_samples_test.c), not by the device suites, under
# $script:SampleProvider; zero-filled files, as the samples synthesize (samples/software_update/pc/
# common/su_sim.c). Steps: the update's steps, one file each (default 1).
$script:Scenarios = [ordered]@{
    REAL              = @{ Short = 'real'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL'; Expected = 'Succeeded' }
    INSTALL_FAILURE   = @{ Short = 'fail'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_INSTALL_FAILURE'; Expected = 'Failed' }
    # A SKIPPED report is recorded as Succeeded (measured).
    ALREADY_INSTALLED = @{ Short = 'skip'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_ALREADY_INSTALLED'; Expected = 'Succeeded' }
    UNTRUSTED         = @{ Short = 'untrusted'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_UNTRUSTED'; Expected = 'Failed' }
    LIBRARY_MODE      = @{ Short = 'lib'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_LIBRARY_MODE'; Expected = 'Succeeded' }
    # Alike but for the model: a device sees an offer once. The DELTA device
    # holds the source and builds the file from the related file; the
    # DELTA_NO_SOURCE device does not, and downloads the file in full.
    DELTA             = @{ Short = 'delta'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_DELTA'; Expected = 'Succeeded'; Delta = 'Test' }
    DELTA_NO_SOURCE   = @{ Short = 'nosrc'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_DELTA_NO_SOURCE'; Expected = 'Succeeded'; Delta = 'Test' }
    # The reference microsoft/delta:1 handler and the real delta processor.
    MICROSOFT_DELTA   = @{ Short = 'msdelta'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_MICROSOFT_DELTA'; Expected = 'Succeeded'; Delta = 'Microsoft' }
    # Detached = $true: an update manifest over 4,096 bytes, which the service offers as a
    # signed mini manifest (see Import-SuE2EUpdate); managed and library mode.
    DETACHED              = @{ Short = 'mini'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_DETACHED'; Expected = 'Succeeded'; Detached = $true }
    DETACHED_LIBRARY_MODE = @{ Short = 'minilib'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_DETACHED_LIBRARY_MODE'; Expected = 'Succeeded'; Detached = $true }
    # A mini manifest whose full manifest is a delta update (test handler), managed client.
    DETACHED_DELTA        = @{ Short = 'minidelta'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_DETACHED_DELTA'; Expected = 'Succeeded'; Delta = 'Test'; Detached = $true }
    # The regular route: a plain update, offered to the suite's device once it has registered.
    REGULAR               = @{ Short = 'reg'; Variable = 'AZ_IOT_E2E_SU_OFFER_MODEL_REGULAR'; Expected = 'Succeeded'; Route = 'Regular' }
    # One per software_update/pc sample.
    SAMPLE_SIMULATED_ONBOARDING = @{ Short = 'sonb'; Variable = 'AZ_IOT_E2E_SU_SAMPLE_MODEL_SIMULATED_ONBOARDING'; Expected = 'Succeeded'; Sample = $true }
    SAMPLE_SIMULATED_REGULAR    = @{ Short = 'sreg'; Variable = 'AZ_IOT_E2E_SU_SAMPLE_MODEL_SIMULATED_REGULAR'; Expected = 'Succeeded'; Sample = $true; Route = 'Regular' }
    # Downloads the imported files for real.
    SAMPLE_HTTP_DOWNLOAD        = @{ Short = 'shttp'; Variable = 'AZ_IOT_E2E_SU_SAMPLE_MODEL_HTTP_DOWNLOAD'; Expected = 'Succeeded'; Sample = $true; Route = 'Regular' }
    SAMPLE_LIBRARY_MODE         = @{ Short = 'slib'; Variable = 'AZ_IOT_E2E_SU_SAMPLE_MODEL_LIBRARY_MODE'; Expected = 'Succeeded'; Sample = $true; Route = 'Regular' }
    SAMPLE_MULTI_STEP           = @{ Short = 'smulti'; Variable = 'AZ_IOT_E2E_SU_SAMPLE_MODEL_MULTI_STEP'; Expected = 'Succeeded'; Sample = $true; Route = 'Regular'; Steps = 3 }
    SAMPLE_REBOOT_RESUME        = @{ Short = 'sboot'; Variable = 'AZ_IOT_E2E_SU_SAMPLE_MODEL_REBOOT_RESUME'; Expected = 'Succeeded'; Sample = $true; Route = 'Regular' }
}

# The update provider of -Scenario's offer.
function Get-SuE2EScenarioProvider([string]$Scenario) {
    return $script:Scenarios[$Scenario]['Sample'] ? $script:SampleProvider : $script:SuiteProvider
}

# Whether -Scenario's offer is on the regular route.
function Test-SuE2ERegularScenario([string]$Scenario) {
    return $script:Scenarios[$Scenario]['Route'] -eq 'Regular'
}

# Steps of -Scenario's update.
function Get-SuE2EScenarioStepCount([string]$Scenario) {
    $steps = $script:Scenarios[$Scenario]['Steps']
    return $steps ? [int]$steps : 1
}

function Get-SuE2EConfig {
    $names = 'SUBSCRIPTION_ID', 'RESOURCE_GROUP', 'LOCATION', 'ADR_NAMESPACE', 'ADU_ENDPOINT',
    'STORAGE_ACCOUNT', 'STORAGE_CONTAINER'
    $config = @{}
    $missing = @()
    foreach ($n in $names) {
        $v = [Environment]::GetEnvironmentVariable("AZ_IOT_E2E_SU_$n")
        if ([string]::IsNullOrEmpty($v)) { $missing += "AZ_IOT_E2E_SU_$n" } else { $config[$n] = $v }
    }
    if ($missing) { throw "Missing configuration: $($missing -join ', ')" }
    $arm = $env:AZ_IOT_E2E_SU_ARM_ENDPOINT
    $config.ARM_ENDPOINT = if ($arm) { $arm.TrimEnd('/') } else { 'https://management.azure.com' }
    return $config
}

function Get-SuE2EToken([string]$Resource) {
    $token = az account get-access-token --resource $Resource --query accessToken -o tsv
    if ($LASTEXITCODE -ne 0 -or -not $token) { throw "Could not get a token for $Resource" }
    return $token
}

# HTTP statuses retried as transient: timeout, throttling, server or gateway failure.
$script:TransientStatusCodes = 408, 429, 500, 502, 503, 504
# ARM and data-plane error codes (error.code) retried as transient on any other 5xx.
$script:TransientErrorCodes = 'BadGateway', 'BadGatewayConnection', 'GatewayTimeout', 'InternalServerError',
'RequestTimeout', 'ServerBusy', 'ServerTimeout', 'ServiceUnavailable', 'TooManyRequests'

<#
.SYNOPSIS
    Seconds to wait before retrying a request that failed with -ErrorRecord
    on attempt -Attempt, or $null when the failure is not transient.

.DESCRIPTION
    Transient: no response (the connection failed, was reset while the
    response was read, or timed out), a status in
    $script:TransientStatusCodes, or another 5xx whose error.code is in
    $script:TransientErrorCodes. Other 4xx are not. The wait is Retry-After
    when the response has it, else -BackoffSeconds doubled per attempt; both
    are capped at -MaxDelaySeconds.
#>
function Get-SuE2ETransientRetryDelay {
    param(
        [Parameter(Mandatory)][System.Management.Automation.ErrorRecord]$ErrorRecord,
        [Parameter(Mandatory)][int]$Attempt,
        [int]$BackoffSeconds = 2,
        [int]$MaxDelaySeconds = 60
    )
    $r = $ErrorRecord.Exception.PSObject.Properties['Response'] ? $ErrorRecord.Exception.Response : $null
    if (-not $r) {
        # A connection failure, a connection reset while reading the body (IOException), or a
        # client-side timeout (TaskCanceledException over TimeoutException).
        $e = $ErrorRecord.Exception
        $timedOut = $e -is [System.TimeoutException] -or $e.InnerException -is [System.TimeoutException]
        $connectionLost = $e -is [System.Net.Http.HttpRequestException] -or $e -is [System.IO.IOException]
        if (-not $connectionLost -and -not $timedOut) { return $null }
    }
    elseif ([int]$r.StatusCode -notin $script:TransientStatusCodes) {
        if ([int]$r.StatusCode -lt 500) { return $null }
        $code = try { ($ErrorRecord.ErrorDetails.Message | ConvertFrom-Json -AsHashtable).error.code } catch { $null }
        if ($code -notin $script:TransientErrorCodes) { return $null }
    }
    $delay = $BackoffSeconds * [math]::Pow(2, $Attempt - 1)
    $after = if ($r) { $r.Headers.RetryAfter } else { $null }
    if ($after -and $null -ne $after.Delta) { $delay = $after.Delta.TotalSeconds }
    elseif ($after -and $null -ne $after.Date) { $delay = ($after.Date - [DateTimeOffset]::UtcNow).TotalSeconds }
    return [int][math]::Ceiling([math]::Min([math]::Max($delay, 0), $MaxDelaySeconds))
}

<#
.SYNOPSIS
    Sends one request with a token for -Resource fetched for each attempt.

.DESCRIPTION
    A 401 invalid_token (a token replaced as it expired) is retried once,
    after -RetrySeconds, with a new token. A transient failure (see
    Get-SuE2ETransientRetryDelay) is retried after its delay, up to
    -Attempts requests in all. Anything else is thrown at once.
#>
function Invoke-SuE2ERest {
    param(
        [Parameter(Mandatory)][string]$Method,
        [Parameter(Mandatory)][string]$Uri,
        [Parameter(Mandatory)][string]$Resource,
        [object]$Body,
        [int]$RetrySeconds = 30,
        [int]$Attempts = 5
    )
    $params = @{
        Method                  = $Method
        Uri                     = $Uri
        ContentType             = 'application/json'
        ResponseHeadersVariable = 'headers'
        StatusCodeVariable      = 'status'
    }
    if ($null -ne $Body) { $params.Body = ($Body | ConvertTo-Json -Depth 20) }
    $request = "$Method $($Uri -replace '\?.*')"
    $tokenRenewed = $false
    for ($attempt = 1; ; $attempt++) {
        $params.Headers = @{ Authorization = "Bearer $(Get-SuE2EToken $Resource)" }
        try {
            $response = Invoke-RestMethod @params
            return [pscustomobject]@{ Status = $status; Headers = $headers; Body = $response }
        }
        catch {
            if ($attempt -ge $Attempts) { throw }
            $r = $_.Exception.PSObject.Properties['Response'] ? $_.Exception.Response : $null
            $invalidToken = $r -and [int]$r.StatusCode -eq 401 -and "$($r.Headers.WwwAuthenticate)" -match 'invalid_token'
            if ($invalidToken -and -not $tokenRenewed) {
                $tokenRenewed = $true
                Write-Warning "401 invalid_token on $request; retrying with a new token"
                Start-Sleep -Seconds $RetrySeconds
                continue
            }
            $delay = Get-SuE2ETransientRetryDelay -ErrorRecord $_ -Attempt $attempt
            if ($null -eq $delay) { throw }
            $received = if ($r) { [int]$r.StatusCode } else { 'no response' }
            # One line, bounded: a gateway may answer with a whole HTML page.
            $reason = ("$_" -replace '\s+', ' ').Trim()
            if ($reason.Length -gt 300) { $reason = "$($reason.Substring(0, 300))..." }
            Write-Warning "$received on $request (attempt $attempt of $Attempts): $reason; retrying in $delay s"
            Start-Sleep -Seconds $delay
        }
    }
}

# GET that returns the body, or $null on 404.
function Get-SuE2EResource([string]$Uri, [string]$Resource) {
    try { return (Invoke-SuE2ERest -Method Get -Uri $Uri -Resource $Resource).Body }
    catch {
        $r = $_.Exception.PSObject.Properties['Response'] ? $_.Exception.Response : $null
        if ($r -and [int]$r.StatusCode -eq 404) { return $null }
        throw
    }
}

# Storage blob name Import-SuE2EUpdate gives one of an update's files.
function Get-SuE2EUpdateBlobName([string]$Provider, [string]$Name, [string]$Version, [string]$FileName) {
    return "$Provider/$Name/$Version/$FileName"
}

# Payload files of an update of -Model with -StepCount steps, one per step.
function Get-SuE2EUpdatePayloadNames([string]$Model, [int]$StepCount = 1) {
    if ($StepCount -eq 1) { return "$Model.bin" }
    return 1..$StepCount | ForEach-Object { "$Model-step$_.bin" }
}

# Files Import-SuE2EUpdate uploads for an update of -Model, payloads first.
function Get-SuE2EUpdateFileNames([string]$Model, [string]$Delta, [int]$StepCount = 1) {
    $names = @(Get-SuE2EUpdatePayloadNames $Model $StepCount)
    if ($Delta) { $names += "$Model.delta" }
    return $names + "$Model.importmanifest.json"
}

# Source the test delta offers' related file is made from. e2e_su_offer_test.c
# generates the same bytes (delta_source_byte()).
function Get-SuE2EDeltaSource {
    $bytes = [byte[]]::new(4096)
    for ($i = 0; $i -lt $bytes.Length; $i++) { $bytes[$i] = ($i * 31 + 7) % 256 }
    return ,$bytes
}

<#
.SYNOPSIS
    Waits for the long-running operation a response started, if it started
    one; throws unless it ends in success.
#>
function Wait-SuE2EOperation {
    param(
        [Parameter(Mandatory)][object]$Response,
        [Parameter(Mandatory)][string]$Resource,
        [Parameter(Mandatory)][string]$BaseUri,
        [int]$Minutes = 5
    )
    if ($Response.Status -ne 202) { return }
    $h = $Response.Headers
    $status = $null
    foreach ($name in 'Azure-AsyncOperation', 'Operation-Location') {
        if ($h -and $h.ContainsKey($name)) { $status = @($h[$name])[0]; break }
    }
    $location = if ($h -and $h.ContainsKey('Location')) { @($h['Location'])[0] } else { $null }
    $uri = if ($status) { $status } else { $location }
    if (-not $uri) { return }
    if ($uri -notmatch '^https?://') { $uri = "$BaseUri$uri" }

    $deadline = (Get-Date).AddMinutes($Minutes)
    while ($true) {
        $r = Invoke-SuE2ERest -Method Get -Uri $uri -Resource $Resource
        if ($status) {
            # Status monitor: the body carries the state.
            $state = $r.Body.status
            if ($state -eq 'Succeeded') { return }
            if ($state -in 'Failed', 'Canceled') { throw "Operation $state`: $($r.Body | ConvertTo-Json -Depth 10 -Compress)" }
        }
        elseif ($r.Status -ne 202) {
            return # Location: anything but 202 is the final answer.
        }
        if ((Get-Date) -gt $deadline) { throw "Operation did not finish in $Minutes min: $uri" }
        Start-Sleep -Seconds 5
    }
}

function Get-SuE2EJobsUri([hashtable]$Config) {
    return "$(Get-SuE2ENamespaceUri $Config)/jobs"
}

function Get-SuE2EGroupsUri([hashtable]$Config) {
    return "$(Get-SuE2ENamespaceUri $Config)/groups"
}

# A group's ARM resource ID: its URI without the endpoint.
function Get-SuE2EGroupResourceId([hashtable]$Config, [string]$GroupName) {
    return "$(Get-SuE2EGroupsUri $Config)/$GroupName" -replace '^https?://[^/]+', ''
}

function Get-SuE2ENamespaceUri([hashtable]$Config) {
    return "$($Config.ARM_ENDPOINT)/subscriptions/$($Config.SUBSCRIPTION_ID)/resourceGroups/" +
    "$($Config.RESOURCE_GROUP)/providers/Microsoft.DeviceRegistry/namespaces/$($Config.ADR_NAMESPACE)"
}

<#
.SYNOPSIS
    Imports an update compatible with exactly one manufacturer/model pair, and
    waits for the import to finish. It has -StepCount steps, one file each,
    each step microsoft/swupdate:1. With -Delta (one step only), the file
    names a download handler and has one related file, with the hash of the
    source it is made from as its microsoft.sourceFileHash property:
      Test       the test handler; the file is random, the related file is the
                 file XOR Get-SuE2EDeltaSource.
      Microsoft  microsoft/delta:1; the file is target.swu, the related file
                 delta.bin, the source source.swu ($script:DeltaVectorsDir).
    Files are random, so the device's hash check is meaningful; with
    -ZeroFilled, zero bytes, as the samples synthesize them, each file one
    byte longer than the one before (distinct hashes). With -Detached,
    the first step's handler properties are padded until the update manifest
    the service generates is well over 4,096 bytes (about 6.5 KB), so the
    service offers a signed mini manifest that names it as a detached file.
#>
function Import-SuE2EUpdate {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$Provider,
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][string]$Version,
        [Parameter(Mandatory)][string]$Manufacturer,
        [Parameter(Mandatory)][string]$Model,
        [Parameter(Mandatory)][string]$WorkDir,
        [ValidateSet('', 'Test', 'Microsoft')][string]$Delta = '',
        [switch]$Detached,
        [ValidateRange(1, 10)][int]$StepCount = 1,
        [switch]$ZeroFilled,
        # Receives each uploaded blob name as soon as it exists, for cleanup.
        [Parameter(Mandatory)][AllowEmptyCollection()][System.Collections.Generic.List[string]]$Blobs,
        # Called after each upload, so the caller can persist $Blobs at once.
        [scriptblock]$OnChange = {}
    )
    if ($Delta -and ($StepCount -ne 1 -or $ZeroFilled)) { throw 'A delta update has one random file.' }
    New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null

    $files = @()
    $payloadFiles = @()
    $steps = @()
    foreach ($fileName in Get-SuE2EUpdatePayloadNames $Model $StepCount) {
        if ($Delta -eq 'Microsoft') {
            # The target vector its delta rebuilds.
            $bytes = [System.IO.File]::ReadAllBytes((Join-Path $script:DeltaVectorsDir 'target.swu'))
        }
        else {
            # One byte more per file: Device Update refuses an update whose files share a hash, as
            # zero-filled files of one size would.
            $bytes = [byte[]]::new(4096 + $files.Count)
            if (-not $ZeroFilled) { [System.Security.Cryptography.RandomNumberGenerator]::Fill($bytes) }
        }
        $files += Join-Path $WorkDir $fileName
        [System.IO.File]::WriteAllBytes($files[-1], $bytes)
        $payloadFiles += [ordered]@{
            filename    = $fileName
            sizeInBytes = $bytes.Length
            hashes      = @{ sha256 = [Convert]::ToBase64String([System.Security.Cryptography.SHA256]::HashData($bytes)) }
        }
        $handlerProperties = [ordered]@{ installedCriteria = $Version }
        if ($Detached -and -not $steps) {
            # Kept in the update manifest, unlike unknown import manifest fields, which the service drops.
            for ($i = 0; $i -lt 12; $i++) { $handlerProperties["sdke2ePadding$i"] = 'p' * 500 }
        }
        $steps += [ordered]@{
            handler           = 'microsoft/swupdate:1'
            files             = @($fileName)
            handlerProperties = $handlerProperties
        }
    }
    $payloadFile = $payloadFiles[0]
    if ($Delta -eq 'Microsoft') {
        $source = [System.IO.File]::ReadAllBytes((Join-Path $script:DeltaVectorsDir 'source.swu'))
        $deltaBytes = [System.IO.File]::ReadAllBytes((Join-Path $script:DeltaVectorsDir 'delta.bin'))
        $handlerId = $script:MicrosoftDeltaHandlerId
    }
    elseif ($Delta -eq 'Test') {
        $source = Get-SuE2EDeltaSource
        $deltaBytes = [byte[]]::new($bytes.Length)
        for ($i = 0; $i -lt $bytes.Length; $i++) { $deltaBytes[$i] = $bytes[$i] -bxor $source[$i % $source.Length] }
        $handlerId = $script:TestDeltaHandlerId
    }
    if ($Delta) {
        $files += Join-Path $WorkDir "$Model.delta"
        [System.IO.File]::WriteAllBytes($files[-1], $deltaBytes)
        $payloadFile.relatedFiles = @([ordered]@{
                filename    = "$Model.delta"
                sizeInBytes = $deltaBytes.Length
                hashes      = @{ sha256 = [Convert]::ToBase64String([System.Security.Cryptography.SHA256]::HashData($deltaBytes)) }
                properties  = [ordered]@{
                    'microsoft.sourceFileHashAlgorithm' = 'sha256'
                    'microsoft.sourceFileHash'          = [Convert]::ToBase64String([System.Security.Cryptography.SHA256]::HashData($source))
                }
            })
        $payloadFile.downloadHandler = @{ id = $handlerId }
    }

    $manifest = [ordered]@{
        updateId        = [ordered]@{ provider = $Provider; name = $Name; version = $Version }
        compatibility   = @([ordered]@{ manufacturer = $Manufacturer; model = $Model })
        instructions    = @{ steps = $steps }
        files           = $payloadFiles
        createdDateTime = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
        manifestVersion = '5.0'
    }
    $manifestPath = Join-Path $WorkDir "$Model.importmanifest.json"
    $manifestText = $manifest | ConvertTo-Json -Depth 20
    [System.IO.File]::WriteAllText($manifestPath, $manifestText)
    $manifestBytes = [System.IO.File]::ReadAllBytes($manifestPath)

    $urls = @{}
    foreach ($file in $files + $manifestPath) {
        $blob = Get-SuE2EUpdateBlobName $Provider $Name $Version (Split-Path -Leaf $file)
        az storage blob upload --auth-mode login --account-name $Config.STORAGE_ACCOUNT `
            --container-name $Config.STORAGE_CONTAINER --name $blob --file $file --overwrite --only-show-errors | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "Upload of $blob failed" }
        if (-not $Blobs.Contains($blob)) { $Blobs.Add($blob) }
        & $OnChange
        $expiry = (Get-Date).ToUniversalTime().AddHours(6).ToString('yyyy-MM-ddTHH:mmZ')
        $url = az storage blob generate-sas --auth-mode login --as-user --account-name $Config.STORAGE_ACCOUNT `
            --container-name $Config.STORAGE_CONTAINER --name $blob --permissions r --expiry $expiry --full-uri -o tsv
        if ($LASTEXITCODE -ne 0 -or -not $url) { throw "SAS for $blob failed" }
        $urls[$file] = $url
    }

    $body = @{
        importUpdateInput = @(@{
                importManifest = @{
                    url         = $urls[$manifestPath]
                    sizeInBytes = $manifestBytes.Length
                    hashes      = @{ sha256 = [Convert]::ToBase64String([System.Security.Cryptography.SHA256]::HashData($manifestBytes)) }
                }
                files          = @($files | ForEach-Object { @{ fileName = (Split-Path -Leaf $_); url = $urls[$_] } })
            })
    }
    $base = "https://$($Config.ADU_ENDPOINT)"
    $r = Invoke-SuE2ERest -Method Post -Uri "$base/updates:import?api-version=$script:ApiVersion" -Resource $script:AduScope -Body $body
    $operation = @($r.Headers['Operation-Location'])[0]
    if (-not $operation) { throw 'Import returned no Operation-Location' }
    if ($operation -notmatch '^https?://') { $operation = "$base$operation" }

    $deadline = (Get-Date).AddMinutes(10)
    while ($true) {
        $op = (Invoke-SuE2ERest -Method Get -Uri $operation -Resource $script:AduScope).Body
        if ($op.status -eq 'Succeeded') { break }
        if ($op.status -eq 'Failed') { throw "Import of $Provider/$Name/$Version failed: $($op | ConvertTo-Json -Depth 10 -Compress)" }
        if ((Get-Date) -gt $deadline) { throw "Import of $Provider/$Name/$Version did not finish in time" }
        Start-Sleep -Seconds 10
    }
    return "updates/providers/$Provider/names/$Name/versions/$Version"
}

<#
.SYNOPSIS
    Creates a job that offers -UpdateResourceId and schedules one run of it,
    which starts now. Returns the run name. A job offers nothing until it has a
    run.

.DESCRIPTION
    OnboardingUpdate: every compatible device, on the onboarding route.
    SoftwareUpdate: the compatible devices of the group -TargetResourceId, on
    the regular route.
#>
function New-SuE2EJob {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$JobName,
        [Parameter(Mandatory)][string]$UpdateResourceId,
        [ValidateSet('OnboardingUpdate', 'SoftwareUpdate')][string]$JobType = 'OnboardingUpdate',
        [string]$TargetResourceId
    )
    $uri = "$(Get-SuE2EJobsUri $Config)/$($JobName)?api-version=$script:ApiVersion"
    $properties = [ordered]@{
        jobType     = $JobType
        description = 'Software updates e2e offer.'
        definition  = @{ schedulingType = 'Continuous'; updateResourceId = $UpdateResourceId }
    }
    if ($JobType -eq 'SoftwareUpdate') {
        if (-not $TargetResourceId) { throw 'A SoftwareUpdate job needs -TargetResourceId.' }
        $properties.target = @{ resourceId = $TargetResourceId }
    }
    $body = @{ location = $Config.LOCATION; properties = $properties }
    Invoke-SuE2ERest -Method Put -Uri $uri -Resource $script:ArmScope -Body $body | Out-Null

    $deadline = (Get-Date).AddMinutes(5)
    while ($true) {
        $job = (Invoke-SuE2ERest -Method Get -Uri $uri -Resource $script:ArmScope).Body
        $state = $job.properties.provisioningState
        if ($state -eq 'Succeeded') { break }
        if ($state -in 'Failed', 'Canceled') { throw "Job $JobName provisioning $state" }
        if ((Get-Date) -gt $deadline) { throw "Job $JobName did not provision in time" }
        Start-Sleep -Seconds 10
    }

    return New-SuE2EJobRun -Config $Config -JobName $JobName
}

<#
.SYNOPSIS
    Schedules a run of a job that starts now (no scheduledTime) and returns its
    name.
#>
function New-SuE2EJobRun {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$JobName
    )
    # The suffix keeps calls within the same second apart.
    $run = "run-$((Get-Date).ToUniversalTime().ToString('yyyyMMddHHmmss'))-$([guid]::NewGuid().ToString('N').Substring(0, 8))"
    $runUri = "$(Get-SuE2EJobsUri $Config)/$JobName/runs/$($run)?api-version=$script:ApiVersion"
    Invoke-SuE2ERest -Method Put -Uri $runUri -Resource $script:ArmScope -Body @{ properties = @{} } | Out-Null
    return $run
}

# Longest wait for ADR to record a device's compatibility after its update check (New-SuE2ERegularOffer).
$script:CompatibilityRecordMinutes = 10
# Longest wait for a job's run to be accepted (New-SuE2EJobRunWhenUnblocked).
$script:RunCreationBlockMaxMinutes = 120

<#
.SYNOPSIS
    When -ErrorRecord is ADR's JobRunCreationTemporarilyBlocked, the time it
    names ("retry run creation at or after ..."); otherwise $null.

.DESCRIPTION
    ADR refuses a run of a job just created or modified (measured: 60 to 80
    minutes for a job created right after its update was imported, 15 to 30
    seconds for one on an update imported earlier).
#>
function Get-SuE2EJobRunBlockedUntil([System.Management.Automation.ErrorRecord]$ErrorRecord) {
    $details = if ($ErrorRecord.ErrorDetails) { $ErrorRecord.ErrorDetails.Message } else { $null }
    $serviceError = try { ($details | ConvertFrom-Json -AsHashtable).error } catch { $null }
    if (-not $serviceError -or $serviceError['code'] -ne 'JobRunCreationTemporarilyBlocked') { return $null }
    $until = [DateTimeOffset]::MinValue
    if ("$($serviceError['message'])" -match 'at or after (\S+?)\.?$' -and [DateTimeOffset]::TryParse($Matches[1], [ref]$until)) {
        return $until.UtcDateTime
    }
    # No time given: try again in a minute.
    return (Get-Date).ToUniversalTime().AddMinutes(1)
}

<#
.SYNOPSIS
    New-SuE2EJobRun, waiting out JobRunCreationTemporarilyBlocked (up to
    $script:RunCreationBlockMaxMinutes in all). Returns the run name.
#>
function New-SuE2EJobRunWhenUnblocked {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$JobName
    )
    $deadline = (Get-Date).ToUniversalTime().AddMinutes($script:RunCreationBlockMaxMinutes)
    while ($true) {
        try { return New-SuE2EJobRun -Config $Config -JobName $JobName }
        catch {
            $until = Get-SuE2EJobRunBlockedUntil $_
            # Also when ADR keeps refusing past the time it named.
            if (-not $until -or $until -gt $deadline -or (Get-Date).ToUniversalTime() -ge $deadline) { throw }
            $seconds = [math]::Max(5, [math]::Ceiling(($until - (Get-Date).ToUniversalTime()).TotalSeconds) + 15)
            Write-Host "Job $JobName`: run creation blocked until $($until.ToString('o')); waiting $seconds s"
            Start-Sleep -Seconds $seconds
        }
    }
}

# StrictMode-safe read of a run's properties.<Name>, or $null.
function Get-SuE2ERunProperty([object]$Run, [string]$Name) {
    if (-not $Run.PSObject.Properties['properties']) { return $null }
    $p = $Run.properties.PSObject.Properties[$Name]
    if ($p) { return $p.Value }
    return $null
}

# The job's runs, newest startTime first (none: empty).
function Get-SuE2EJobRuns([hashtable]$Config, [string]$JobName) {
    $runs = @()
    $uri = "$(Get-SuE2EJobsUri $Config)/$JobName/runs?api-version=$script:ApiVersion"
    while ($uri) {
        $page = Get-SuE2EResource $uri $script:ArmScope
        if (-not $page) { break }
        $runs += @($page.value)
        # Paged by nextLink.
        $uri = if ($page.PSObject.Properties['nextLink']) { $page.nextLink } else { $null }
    }
    return @($runs | Sort-Object {
        $t = Get-SuE2ERunProperty $_ 'startTime'
        if ($t) { ([datetime]$t).ToUniversalTime() } else { [datetime]::MinValue }
    } -Descending)
}

# The newest Active run of the job, or $null.
function Get-SuE2EActiveRun([hashtable]$Config, [string]$JobName) {
    return Get-SuE2EJobRuns $Config $JobName | Where-Object { (Get-SuE2ERunProperty $_ 'status') -eq 'Active' } |
        Select-Object -First 1
}

<#
.SYNOPSIS
    Waits until every job's run is Active, then -GraceSeconds more: devices
    were measured to get 401000 for about 3 min after a run turned Active.
#>
function Wait-SuE2EJobRuns {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][hashtable[]]$Runs,   # @{ Job; Run }
        [int]$Minutes = 10,
        [int]$GraceSeconds = 300
    )
    $deadline = (Get-Date).AddMinutes($Minutes)
    foreach ($r in $Runs) {
        $uri = "$(Get-SuE2EJobsUri $Config)/$($r.Job)/runs/$($r.Run)?api-version=$script:ApiVersion"
        while ($true) {
            $p = (Invoke-SuE2ERest -Method Get -Uri $uri -Resource $script:ArmScope).Body.properties
            $status = if ($p.PSObject.Properties['status']) { $p.status } else { '<none>' }
            if ($status -eq 'Active') { break }
            # Failed carries error (code, message); Canceled, cancellationReason.
            if ($status -in 'Failed', 'Canceled', 'Completed') { throw "Run $($r.Job)/$($r.Run) is $status`: $($p | ConvertTo-Json -Depth 10 -Compress)" }
            if ((Get-Date) -gt $deadline) { throw "Run $($r.Job)/$($r.Run) not Active in $Minutes min (status $status)" }
            Start-Sleep -Seconds 10
        }
    }
    Start-Sleep -Seconds $GraceSeconds
}

<#
.SYNOPSIS
    Returns the result entry the newest run of a job holds for one device, or
    $null when it holds none.

.DESCRIPTION
    An onboarding device's entry carries its registration ID as
    resourceExternalId; a registered device's carries its ADR device as
    resourceId: one of -ResourceIds, or one named after the registration ID.
#>
function Get-SuE2EDeviceResult {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$JobName,
        [Parameter(Mandatory)][string]$RegistrationId,
        [string[]]$ResourceIds = @()
    )
    $job = "$(Get-SuE2EJobsUri $Config)/$JobName"
    # A Continuous job records results on its runs (measured for onboarding). A
    # reused job may hold several, so every Active run is searched, newest
    # first, then the newest run whatever its status.
    $all = @(Get-SuE2EJobRuns $Config $JobName)
    if (-not $all) { return $null }
    $candidates = @($all | Where-Object { (Get-SuE2ERunProperty $_ 'status') -eq 'Active' })
    if ($all[0].name -notin @($candidates | ForEach-Object name)) { $candidates += $all[0] }
    foreach ($run in $candidates) {
        $uri = "$job/runs/$($run.name)/listResults?api-version=$script:ApiVersion"
        $body = @{}
        while ($true) {
            $page = (Invoke-SuE2ERest -Method Post -Uri $uri -Resource $script:ArmScope -Body $body).Body
            # A device that registered may also be recorded under its ADR device, named after it.
            $hit = @($page.value) | Where-Object {
                ($_.PSObject.Properties['resourceExternalId'] -and $_.resourceExternalId -eq $RegistrationId) -or
                ($_.PSObject.Properties['resourceId'] -and
                ($_.resourceId -in $ResourceIds -or $_.resourceId -like "*/registryDevices/$RegistrationId"))
            } | Select-Object -First 1
            if ($hit) { return $hit }
            # Paged by a skipToken sent back in the next request body.
            $next = if ($page.PSObject.Properties['skipToken']) { $page.skipToken } else { $null }
            if (-not $next) { break }
            $body = @{ skipToken = $next }
        }
    }
    return $null
}

# The resource IDs of the members of the group at -GroupUri (no query string).
function Get-SuE2EGroupMembers([string]$GroupUri) {
    $page = (Invoke-SuE2ERest -Method Post -Uri "$GroupUri/listMembers?api-version=$script:ApiVersion" -Resource $script:ArmScope -Body @{}).Body
    # An empty group's answer may leave members out.
    return , @(if ($page -and $page.PSObject.Properties['members']) { $page.members | ForEach-Object { $_.id } })
}

# ADR limits: a resource name, and a group's query filter.
$script:MaxAdrNameLength = 63
$script:MaxGroupFilterLength = 255
# Minutes an accepted group create has, at least, to resolve its members (New-SuE2EDeviceGroup).
$script:GroupMembershipMinutes = 5

<#
.SYNOPSIS
    Creates a RegistryDevice group whose only member is the registered device
    -RegistrationId, waits for its membership, and returns the members'
    resource IDs.

.DESCRIPTION
    The filter selects the device by name or external device ID, both its
    registration ID; by external device ID only when the ID is longer than an
    ADR name can be (63), which keeps the filter within ADR's 255 characters.
    Membership is computed when the group is created (manual
    refreshes are at least an hour apart), so a group created before the
    device's ADR record exists stays empty: it is deleted and created again
    until the device is a member, for at most -Minutes. Each create counts
    toward the namespace's hourly membership refreshes: a group that already
    lists only the device (kept by its earlier scenario) is reused, and a
    create refused for that limit (GroupRefreshRateLimited) is tried again
    every minute within -Minutes. Each accepted create then has at least
    $script:GroupMembershipMinutes to resolve its members, even past -Minutes.
#>
function New-SuE2EDeviceGroup {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$GroupName,
        [Parameter(Mandatory)][ValidatePattern('^[A-Za-z0-9._:-]{1,128}$')][string]$RegistrationId,
        [int]$Minutes = 10
    )
    $uri = "$(Get-SuE2EGroupsUri $Config)/$GroupName"
    # At most 40 + 2 x 63 or 27 + 128 characters.
    $filter = "WHERE externalDeviceId = '$RegistrationId'"
    if ($RegistrationId.Length -le $script:MaxAdrNameLength) { $filter = "WHERE name = '$RegistrationId' OR externalDeviceId = '$RegistrationId'" }
    if ($filter.Length -gt $script:MaxGroupFilterLength) { throw "The group filter for $RegistrationId is over $script:MaxGroupFilterLength characters" }
    $body = @{
        location   = $Config.LOCATION
        properties = [ordered]@{
            description = 'Software updates e2e regular-route offer.'
            groupType   = 'RegistryDevice'
            queryFilter = $filter
        }
    }
    $deadline = (Get-Date).AddMinutes($Minutes)
    $group = Get-SuE2EResource "$($uri)?api-version=$script:ApiVersion" $script:ArmScope
    if ($group -and $group.properties.queryFilter -eq $filter -and
        $group.properties.PSObject.Properties['membershipState'] -and $group.properties.membershipState -eq 'Ready') {
        $members = Get-SuE2EGroupMembers $uri
        if ($members.Count -eq 1) {
            Write-Host "Group $GroupName reused: $($members -join ', ')"
            return , $members
        }
    }
    while ($true) {
        try {
            Invoke-SuE2ERest -Method Put -Uri "$($uri)?api-version=$script:ApiVersion" -Resource $script:ArmScope -Body $body | Out-Null
        }
        catch {
            if ("$_" -notmatch 'GroupRefreshRateLimited' -or (Get-Date) -gt $deadline) { throw }
            Write-Host "Group $GroupName`: the namespace's hourly group refreshes are used up; trying again in 60 s"
            Start-Sleep -Seconds 60
            continue
        }
        $readyBy = (Get-Date).AddMinutes($script:GroupMembershipMinutes)
        if ($readyBy -lt $deadline) { $readyBy = $deadline }
        while ($true) {
            $p = (Invoke-SuE2ERest -Method Get -Uri "$($uri)?api-version=$script:ApiVersion" -Resource $script:ArmScope).Body.properties
            $state = if ($p.PSObject.Properties['membershipState']) { $p.membershipState } else { '<none>' }
            if ($state -eq 'Ready') { break }
            if ($state -eq 'FailedToResolveMembers') { throw "Group $GroupName failed to resolve its members" }
            if ((Get-Date) -gt $readyBy) { throw "Group $GroupName not Ready by $($readyBy.ToString('u')) (membershipState $state)" }
            Start-Sleep -Seconds 5
        }
        $members = Get-SuE2EGroupMembers $uri
        if ($members) {
            Write-Host "Group $GroupName`: $($members -join ', ')"
            # The filter matches by name or external device ID, which two devices can share between
            # them: the offer must reach this device only. The caller deletes the group.
            if ($members.Count -gt 1) { throw "Group $GroupName has $($members.Count) members; it must have only $RegistrationId" }
            return , $members
        }
        $r = Invoke-SuE2ERest -Method Delete -Uri "$($uri)?api-version=$script:ApiVersion" -Resource $script:ArmScope
        Wait-SuE2EOperation -Response $r -Resource $script:ArmScope -BaseUri $Config.ARM_ENDPOINT
        if ((Get-Date) -gt $deadline) { throw "Device $RegistrationId is in no group after $Minutes min: has it registered?" }
        Write-Host "Group $GroupName has no member yet; creating it again"
        Start-Sleep -Seconds 20
    }
}

# Prefix of the groups and jobs of regular-route offers (Get-SuE2ERegularOfferName).
$script:RegularOfferPrefix = 'su-e2e-r-'
# Hours after which a regular-route job or group counts as left behind: longer than a workflow run.
$script:RegularOfferStaleHours = 8

<#
.SYNOPSIS
    Deletes the regular-route jobs, then groups, left behind: a test killed
    before its cleanup leaves its offer, an Active run counts toward the
    namespace's limit of 50, and a group toward its limit of 100.

.DESCRIPTION
    A job or group is deleted only when its creation time is known and over
    $script:RegularOfferStaleHours ago. A failure is a warning: staging goes
    on, and the next staging tries again.
#>
function Remove-SuE2EStaleRegularOffers {
    param([Parameter(Mandatory)][hashtable]$Config)
    $before = (Get-Date).ToUniversalTime().AddHours(-$script:RegularOfferStaleHours)
    try {
        # Kind -> names of the stale ones.
        $stale = [ordered]@{ Job = @(); Group = @() }
        foreach ($kind in 'Job', 'Group') {
            $uri = "$($kind -eq 'Job' ? (Get-SuE2EJobsUri $Config) : (Get-SuE2EGroupsUri $Config))?api-version=$script:ApiVersion"
            while ($uri) {
                $page = (Invoke-SuE2ERest -Method Get -Uri $uri -Resource $script:ArmScope).Body
                foreach ($item in @($page.value)) {
                    if (-not $item.name.StartsWith($script:RegularOfferPrefix)) { continue }
                    $created = $null
                    if ($item.PSObject.Properties['systemData'] -and $item.systemData.PSObject.Properties['createdAt'] -and $item.systemData.createdAt) {
                        $created = ([datetime]$item.systemData.createdAt).ToUniversalTime()
                    }
                    if ($null -ne $created -and $created -lt $before) { $stale[$kind] += $item.name }
                }
                $uri = if ($page.PSObject.Properties['nextLink'] -and $page.nextLink) { $page.nextLink } else { $null }
            }
        }
        $items = @(foreach ($kind in $stale.Keys) { foreach ($name in $stale[$kind] | Sort-Object) { @{ $kind = $name } } })
        if (-not $items) { return }
        Write-Warning "Deleting regular-route items left behind: jobs $($stale.Job -join ', '); groups $($stale.Group -join ', ')"
        # Jobs first: a group with an active run cannot be deleted.
        Remove-SuE2EOfferItems -Config $Config -Offers $items
    }
    catch {
        Write-Warning "Regular-route offers left behind were not all deleted: $_"
    }
}

# Name of -RegistrationId's group (and, given -Scenario, of that scenario's job on it): a valid ADR
# name of 3-63 characters, unique to the device (and scenario). The readable part is the
# registration ID (and the scenario's Short) with the characters ADR names refuse replaced, so it
# can be shared by two IDs; the hash of the whole tells them apart.
function Get-SuE2ERegularOfferName([string]$RegistrationId, [string]$Scenario) {
    if ($Scenario) { $RegistrationId = "$RegistrationId-$($script:Scenarios[$Scenario].Short)" }
    $hash = [Convert]::ToHexString([System.Security.Cryptography.SHA256]::HashData(
            [Text.Encoding]::UTF8.GetBytes($RegistrationId))).Substring(0, 12).ToLowerInvariant()
    $readable = $RegistrationId.ToLowerInvariant() -replace '[^a-z0-9-]', '-'
    # Prefix, readable part, '-', hash: at most 63.
    $room = 63 - $script:RegularOfferPrefix.Length - 1 - $hash.Length
    if ($readable.Length -gt $room) { $readable = $readable.Substring(0, $room) }
    return "$script:RegularOfferPrefix$readable-$hash"
}

<#
.SYNOPSIS
    Offers -Scenario's regular-route update, staged by New-SuE2EOffers in
    -StatePath, to the registered device -RegistrationId: a group of that
    device only (New-SuE2EDeviceGroup; reused when an earlier scenario on the
    device kept it), and the scenario's SoftwareUpdate job on it with one run,
    waited for until Active. Records them in -OfferPath, before each remote
    call, for Test-SuE2EOffer and Remove-SuE2ERegularOffer.

.DESCRIPTION
    The device must have checked for updates on the regular route first: ADR
    starts a run only when a member is recorded as compatible with the update.
    Devices may be refused for a few minutes after a run turns Active, so the
    device asks again until it is offered the update.
#>
function New-SuE2ERegularOffer {
    param(
        [Parameter(Mandatory)][string]$StatePath,
        [Parameter(Mandatory)][string]$Scenario,
        [Parameter(Mandatory)][string]$RegistrationId,
        [Parameter(Mandatory)][string]$OfferPath
    )
    if (-not (Test-SuE2ERegularScenario $Scenario)) { throw "$Scenario is not a regular-route scenario" }
    $config = Get-SuE2EConfig
    $state = Get-Content -Raw -Path $StatePath | ConvertFrom-Json -AsHashtable
    $update = $state.Offers[$Scenario].Update
    $groupName = Get-SuE2ERegularOfferName $RegistrationId
    $name = Get-SuE2ERegularOfferName $RegistrationId $Scenario
    $offer = [ordered]@{ Scenario = $Scenario; RegistrationId = $RegistrationId; Group = $groupName; Job = $null; Run = $null; Members = @() }
    $save = { $offer | ConvertTo-Json -Depth 5 | Set-Content -Path $OfferPath }
    & $save
    $offer.Members = New-SuE2EDeviceGroup -Config $config -GroupName $groupName -RegistrationId $RegistrationId
    $group = Get-SuE2EGroupResourceId $config $groupName
    # A group takes one SoftwareUpdate job: one an earlier scenario on the device left must go first.
    Remove-SuE2EGroupJobs -Config $config -GroupResourceId $group -Except $name
    $offer.Job = $name
    & $save
    try {
        $offer.Run = New-SuE2EJob -Config $config -JobName $name -UpdateResourceId $update -JobType SoftwareUpdate `
            -TargetResourceId $group
    }
    catch {
        if (-not (Get-SuE2EJobRunBlockedUntil $_)) { throw }
        # A new job's run is refused for a short while (measured: 15 to 30 s).
        $offer.Run = New-SuE2EJobRunWhenUnblocked -Config $config -JobName $name
    }
    & $save
    # ADR fails a run whose update no member is recorded as compatible with: it records a device's
    # compatibility from the device's update checks, a moment after one. So a run failed for that
    # (UpdateNotCompatibleWithGroup) is replaced, until $script:CompatibilityRecordMinutes.
    $deadline = (Get-Date).AddMinutes($script:CompatibilityRecordMinutes)
    while ($true) {
        try {
            Wait-SuE2EJobRuns -Config $config -Runs @(@{ Job = $name; Run = $offer.Run }) -GraceSeconds 0
            break
        }
        catch {
            if ("$_" -notmatch 'UpdateNotCompatibleWithGroup' -or (Get-Date) -gt $deadline) { throw }
            Write-Host "$Scenario`: no member of $name recorded as compatible yet; new run in 20 s"
            Start-Sleep -Seconds 20
            $offer.Run = New-SuE2EJobRunWhenUnblocked -Config $config -JobName $name
            & $save
        }
    }
    Write-Host "$Scenario`: $update offered to $RegistrationId (job $name, run $($offer.Run))"
}

<#
.SYNOPSIS
    Deletes the job and group of a regular-route offer New-SuE2ERegularOffer
    recorded in -OfferPath, and the record. Nothing when there is no record.

.DESCRIPTION
    A sample's group is kept: a leg's regular-route samples share a device,
    so the next sample reuses it, and Remove-SuE2EDeviceGroup deletes it
    after the last.
#>
function Remove-SuE2ERegularOffer {
    param([Parameter(Mandatory)][string]$OfferPath)
    if (-not (Test-Path $OfferPath)) { return }
    $offer = Get-Content -Raw -Path $OfferPath | ConvertFrom-Json -AsHashtable
    $items = @{ Job = $offer.Job }
    if (-not $script:Scenarios[$offer.Scenario]['Sample']) { $items.Group = $offer.Group }
    Remove-SuE2EOfferItems -Config (Get-SuE2EConfig) -Offers @($items)
    Remove-Item -Path $OfferPath
}

<#
.SYNOPSIS
    Deletes the regular-route jobs that target the group -GroupResourceId, but
    -Except, and waits until none is listed, for at most -Minutes.
#>
function Remove-SuE2EGroupJobs {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$GroupResourceId,
        [string]$Except,
        [int]$Minutes = 5
    )
    $deadline = (Get-Date).AddMinutes($Minutes)
    while ($true) {
        $jobs = @()
        $uri = "$(Get-SuE2EJobsUri $Config)?api-version=$script:ApiVersion"
        while ($uri) {
            $page = (Invoke-SuE2ERest -Method Get -Uri $uri -Resource $script:ArmScope).Body
            foreach ($job in @($page.value)) {
                if (-not $job.name.StartsWith($script:RegularOfferPrefix) -or $job.name -eq $Except) { continue }
                $p = $job.properties
                $target = if ($p.PSObject.Properties['target'] -and $p.target) { $p.target.resourceId } else { $null }
                # ARM IDs compare without case, as -eq does.
                if ($target -eq $GroupResourceId) { $jobs += $job.name }
            }
            $uri = if ($page.PSObject.Properties['nextLink'] -and $page.nextLink) { $page.nextLink } else { $null }
        }
        if (-not $jobs) { return }
        if ((Get-Date) -gt $deadline) { throw "Jobs $($jobs -join ', ') still target $GroupResourceId after $Minutes min" }
        Write-Host "Deleting job(s) $($jobs -join ', ') on $GroupResourceId"
        # Not awaited: the listing above waits, within -Minutes. A job being deleted may still be
        # listed, or refuse another delete.
        foreach ($job in $jobs) {
            try {
                Invoke-SuE2ERest -Method Delete -Resource $script:ArmScope `
                    -Uri "$(Get-SuE2EJobsUri $Config)/$($job)?api-version=$script:ApiVersion" | Out-Null
            }
            catch { Write-Host "Job $job not deleted yet: $_" }
        }
        Start-Sleep -Seconds 10
    }
}

<#
.SYNOPSIS
    Deletes the regular-route group of the device -RegistrationId, after the
    jobs on it. Nothing when there is none.

.DESCRIPTION
    For a group New-SuE2ERegularOffer kept for a sample's device, once no
    other sample is to use the device.
#>
function Remove-SuE2EDeviceGroup {
    param([Parameter(Mandatory)][string]$RegistrationId)
    $config = Get-SuE2EConfig
    $name = Get-SuE2ERegularOfferName $RegistrationId
    Remove-SuE2EGroupJobs -Config $config -GroupResourceId (Get-SuE2EGroupResourceId $config $name)
    Remove-SuE2EOfferItems -Config $config -Offers @(@{ Group = $name })
}

<#
.SYNOPSIS
    Names of the offers staged under -RunId: the manufacturer, and per scenario
    its model, update and job. No remote call.
#>
function Get-SuE2EOfferNames {
    param([Parameter(Mandatory)][string]$RunId)
    $tag = ($RunId -replace '[^A-Za-z0-9]', '').ToLowerInvariant()
    $offers = [ordered]@{}
    foreach ($scenario in $script:Scenarios.Keys) {
        # Short names: the whole offer must fit the client's 4 KiB request buffer.
        $short = $script:Scenarios[$scenario].Short
        $model = "e2e-$tag-$short"
        $offers[$scenario] = [ordered]@{
            Model  = $model
            Update = "updates/providers/$(Get-SuE2EScenarioProvider $scenario)/names/$model/versions/1.0.0"
            # Onboarding route only: a regular-route offer's job is per device.
            Job    = (Test-SuE2ERegularScenario $scenario) ? $null : "su-e2e-$tag-$short"
        }
    }
    return [ordered]@{ Manufacturer = "e2e$tag"; Offers = $offers }
}

<#
.SYNOPSIS
    Short hash of the code that defines the staged offers (names, update
    content, job). Appended to a reused -RunId, a fixture change stages a new
    offer set instead of reusing one staged by older code.
#>
function Get-SuE2EFixtureTag {
    $text = ('Get-SuE2EOfferNames', 'Get-SuE2EScenarioProvider', 'Get-SuE2EUpdatePayloadNames', 'Get-SuE2EUpdateFileNames',
        'Get-SuE2EDeltaSource', 'Import-SuE2EUpdate', 'New-SuE2EJob', 'New-SuE2EJobRun' |
            ForEach-Object { (Get-Command -Module SuE2E -Name $_).Definition }) -join "`n"
    $text += $script:TestDeltaHandlerId + $script:MicrosoftDeltaHandlerId + $script:SuiteProvider + $script:SampleProvider
    # The reference offer's content.
    $text += ('source.swu', 'target.swu', 'delta.bin' | ForEach-Object {
            [Convert]::ToHexString([System.Security.Cryptography.SHA256]::HashData(
                    [System.IO.File]::ReadAllBytes((Join-Path $script:DeltaVectorsDir $_))))
        }) -join ','
    $text += ($script:Scenarios.Keys | ForEach-Object {
            $s = $script:Scenarios[$_]
            "$_=$($s.Short)/$($s['Delta'])/$($s['Detached'])/$($s['Route'])/$($s['Sample'])/$($s['Steps'])"
        }) -join ','
    $hash = [System.Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes(($text -replace "`r`n", "`n")))
    return [Convert]::ToHexString($hash).Substring(0, 8).ToLowerInvariant()
}

<#
.SYNOPSIS
    Exports the variables the device suites read for the offers staged under
    -RunId (also to $env:GITHUB_ENV when set): per scenario its model. No remote call.
#>
function Export-SuE2EOfferVariables {
    param([Parameter(Mandatory)][string]$RunId)
    $names = Get-SuE2EOfferNames -RunId $RunId
    $exports = [ordered]@{ AZ_IOT_E2E_SU_OFFER_MANUFACTURER = $names.Manufacturer }
    foreach ($scenario in $names.Offers.Keys) {
        $s = $script:Scenarios[$scenario]
        $exports[$s.Variable] = $names.Offers[$scenario].Model
    }
    foreach ($k in $exports.Keys) {
        Set-Item -Path "env:$k" -Value $exports[$k]
        if ($env:GITHUB_ENV) { Add-Content -Path $env:GITHUB_ENV -Value "$k=$($exports[$k])" }
    }
}

<#
.SYNOPSIS
    Stages one offer per scenario, records them in -StatePath, and exports the
    variables the device suites read (also to $env:GITHUB_ENV when set).

.DESCRIPTION
    With -Reuse, offers already staged under -RunId are kept: an existing
    update is not imported again, an existing job is not recreated, and a job
    with an Active run gets no new run. A run another stager scheduled first
    is waited for like a new one. Only new runs are waited for. An offer
    reaches each device once, so reused offers serve any number of new devices.
#>
function New-SuE2EOffers {
    param(
        [Parameter(Mandatory)][string]$RunId,
        [Parameter(Mandatory)][string]$StatePath,
        [string]$WorkDir = (Join-Path ([System.IO.Path]::GetTempPath()) "su-e2e-$RunId"),
        # Wait after the runs turn Active; see Wait-SuE2EJobRuns.
        [int]$GraceSeconds = 300,
        [switch]$Reuse
    )
    $config = Get-SuE2EConfig
    $names = Get-SuE2EOfferNames -RunId $RunId
    $manufacturer = $names.Manufacturer
    $runs = @()
    # Scenarios whose job exists but whose run ADR refused for now: scheduled after every job.
    $blocked = @()
    $graceUntil = [datetime]::MinValue
    $state = [ordered]@{ Manufacturer = $manufacturer; Offers = [ordered]@{} }

    # A concurrent stager of the same job scheduled a run after our lookup (JobRunAlreadyActive):
    # that run, waited for like ours. Rethrows any other error.
    $runOfAnotherStager = {
        param([System.Management.Automation.ErrorRecord]$ErrorRecord, [string]$Job)
        if (-not $Reuse -or "$ErrorRecord" -notmatch 'JobRunAlreadyActive') { throw $ErrorRecord }
        $other = Get-SuE2EJobRuns $config $Job |
            Where-Object { (Get-SuE2ERunProperty $_ 'status') -notin 'Failed', 'Canceled', 'Completed' } |
            Select-Object -First 1
        if (-not $other) { throw $ErrorRecord }
        $other.name
    }

    # Saved before every remote call, so a run killed mid-step still leaves
    # Remove-SuE2EOffers everything it may have created.
    $save = { $state | ConvertTo-Json -Depth 5 | Set-Content -Path $StatePath }

    # With -Reuse every offer may already exist, so all names are recorded
    # before the first lookup; cleanup skips what does not exist.
    foreach ($scenario in $names.Offers.Keys) {
        $n = $names.Offers[$scenario]
        $blobs = [System.Collections.Generic.List[string]]::new()
        if ($Reuse) {
            foreach ($file in Get-SuE2EUpdateFileNames $n.Model $script:Scenarios[$scenario]['Delta'] (Get-SuE2EScenarioStepCount $scenario)) {
                $blobs.Add((Get-SuE2EUpdateBlobName (Get-SuE2EScenarioProvider $scenario) $n.Model '1.0.0' $file))
            }
        }
        $state.Offers[$scenario] = [ordered]@{
            Model  = $n.Model
            Blobs  = $blobs
            Update = $n.Update
            Job    = $Reuse ? $n.Job : $null
            Run    = $null
            Route  = (Test-SuE2ERegularScenario $scenario) ? 'Regular' : 'Onboarding'
        }
    }
    # Marks this set as used now, keyed by its tag as pruning groups sets. Recorded with the first
    # offer, so Remove-SuE2EOffers deletes it.
    $marker = $script:OfferSetUseMarkerPrefix + (@($names.Offers.Values)[0].Model -split '-')[1]
    @($state.Offers.Values)[0].Blobs.Add($marker)
    & $save
    az storage blob upload --auth-mode login --account-name $config.STORAGE_ACCOUNT --container-name $config.STORAGE_CONTAINER `
        --name $marker --data (Get-Date -AsUTC -Format o) --overwrite --only-show-errors | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Upload of $marker failed" }
    # First: a leftover job may reference an update pruning deletes.
    Remove-SuE2EStaleRegularOffers -Config $config
    Remove-SuE2EOfferSetsToFit -Config $config -RunId $RunId

    foreach ($scenario in $names.Offers.Keys) {
        $n = $names.Offers[$scenario]
        $offer = $state.Offers[$scenario]

        $updateUri = "https://$($config.ADU_ENDPOINT)/$($n.Update)?api-version=$script:ApiVersion"
        if ($Reuse -and (Get-SuE2EResource $updateUri $script:AduScope)) {
            Write-Host "$scenario`: update $($n.Model) kept"
        }
        else {
            # Concurrent stagers of one -RunId overwrite each other's blobs, so
            # an import can fail while another succeeds: re-check, then retry.
            for ($attempt = 1; ; $attempt++) {
                try {
                    [void](Import-SuE2EUpdate -Config $config -Provider (Get-SuE2EScenarioProvider $scenario) -Name $n.Model `
                            -Version '1.0.0' -Manufacturer $manufacturer -Model $n.Model -WorkDir $WorkDir `
                            -Delta "$($script:Scenarios[$scenario]['Delta'])" -Detached:([bool]$script:Scenarios[$scenario]['Detached']) `
                            -StepCount (Get-SuE2EScenarioStepCount $scenario) -ZeroFilled:([bool]$script:Scenarios[$scenario]['Sample']) `
                            -Blobs $offer.Blobs -OnChange $save)
                    break
                }
                catch {
                    if (-not $Reuse) { throw }
                    if (Get-SuE2EResource $updateUri $script:AduScope) {
                        Write-Host "$scenario`: update $($n.Model) imported by another run"
                        break
                    }
                    if ($attempt -ge 3) { throw }
                    Write-Warning "$scenario`: import attempt $attempt failed, retrying: $_"
                }
            }
        }

        # A regular-route offer is the update only; New-SuE2ERegularOffer targets it at a device.
        if (-not $n.Job) { continue }
        $offer.Job = $n.Job
        & $save
        $jobUri = "$(Get-SuE2EJobsUri $config)/$($n.Job)?api-version=$script:ApiVersion"
        $job = if ($Reuse) { Get-SuE2EResource $jobUri $script:ArmScope } else { $null }
        try {
            if ($job -and $job.properties.provisioningState -eq 'Succeeded') {
                $active = Get-SuE2EActiveRun $config $n.Job
                if ($active) {
                    $offer.Run = $active.name
                    Write-Host "$scenario`: job $($n.Job) kept, run $($offer.Run) Active"
                    # Another run may have just created it: wait out what is left of its grace.
                    $started = Get-SuE2ERunProperty $active 'startTime'
                    if ($started) {
                        $until = ([datetime]$started).ToUniversalTime().AddSeconds($GraceSeconds)
                        if ($until -gt $graceUntil) { $graceUntil = $until }
                    }
                }
                else { $offer.Run = New-SuE2EJobRun -Config $config -JobName $n.Job; $runs += @{ Job = $n.Job; Run = $offer.Run } }
            }
            else {
                $offer.Run = New-SuE2EJob -Config $config -JobName $n.Job -UpdateResourceId $n.Update
                $runs += @{ Job = $n.Job; Run = $offer.Run }
            }
        }
        catch {
            if (Get-SuE2EJobRunBlockedUntil $_) {
                Write-Host "$scenario`: job $($n.Job) has no run yet: ADR refuses one for now"
                $blocked += $scenario
            }
            else {
                $offer.Run = & $runOfAnotherStager $_ $n.Job
                Write-Host "$scenario`: job $($n.Job) run $($offer.Run) scheduled by another run"
                $runs += @{ Job = $n.Job; Run = $offer.Run }
            }
        }
        & $save
    }
    foreach ($scenario in $blocked) {
        $offer = $state.Offers[$scenario]
        try { $offer.Run = New-SuE2EJobRunWhenUnblocked -Config $config -JobName $offer.Job }
        catch {
            $offer.Run = & $runOfAnotherStager $_ $offer.Job
            Write-Host "$scenario`: job $($offer.Job) run $($offer.Run) scheduled by another run"
        }
        $runs += @{ Job = $offer.Job; Run = $offer.Run }
        & $save
    }
    if ($runs.Count) { Wait-SuE2EJobRuns -Config $config -Runs $runs -GraceSeconds $GraceSeconds }
    else {
        # Measured after every lookup, so their time counts toward the grace.
        $left = [math]::Ceiling(($graceUntil - (Get-Date).ToUniversalTime()).TotalSeconds)
        if ($left -gt 0) {
            Write-Host "Waiting $left s: a kept run started less than $GraceSeconds s ago"
            Start-Sleep -Seconds $left
        }
    }
    Export-SuE2EOfferVariables -RunId $RunId
}

<#
.SYNOPSIS
    Waits until the service records a result for the device -RegistrationId on
    -Scenario's job, at most -Minutes, and returns whether it is the expected
    one (printed).

.DESCRIPTION
    The job of an onboarding-route scenario is in -StatePath (New-SuE2EOffers);
    that of a regular-route one in -OfferPath (New-SuE2ERegularOffer). Results
    are projected asynchronously, so absent or InProgress is waited out.
#>
function Test-SuE2EOffer {
    param(
        [Parameter(Mandatory)][string]$StatePath,
        [Parameter(Mandatory)][string]$Scenario,
        [Parameter(Mandatory)][string]$RegistrationId,
        [string]$OfferPath,
        [int]$Minutes = 10,
        [hashtable]$Config = (Get-SuE2EConfig)
    )
    $job = $null
    $resourceIds = @()
    if (Test-SuE2ERegularScenario $Scenario) {
        if ($OfferPath -and (Test-Path $OfferPath)) {
            $offer = Get-Content -Raw -Path $OfferPath | ConvertFrom-Json -AsHashtable
            $job = $offer.Job
            $resourceIds = @($offer.Members)
        }
    }
    else {
        $offer = (Get-Content -Raw -Path $StatePath | ConvertFrom-Json -AsHashtable).Offers[$Scenario]
        if ($offer) { $job = $offer.Job }
    }
    $expected = $script:Scenarios[$Scenario].Expected
    $deadline = (Get-Date).AddMinutes($Minutes)
    while ($true) {
        $result = if ($job) {
            Get-SuE2EDeviceResult -Config $Config -JobName $job -RegistrationId $RegistrationId -ResourceIds $resourceIds
        }
        $actual = if ($result -and $result.PSObject.Properties['status']) { $result.status } else { '<none>' }
        if ($actual -notin '<none>', 'InProgress' -or (Get-Date) -gt $deadline) { break }
        Start-Sleep -Seconds 15
    }
    Write-Host "$Scenario`: job result $actual (expected $expected)"
    if ($actual -ne $expected -and $result) { Write-Host ($result | ConvertTo-Json -Depth 10 -Compress) }
    return $actual -eq $expected
}

<#
.SYNOPSIS
    Fails unless the service recorded the expected per-device status for every
    onboarding-route offer of the device suites (Test-SuE2EOffer).
#>
function Test-SuE2EOffers {
    param(
        [Parameter(Mandatory)][string]$StatePath,
        [Parameter(Mandatory)][string]$RegistrationId,
        # Scenarios the device does not run (MICROSOFT_DELTA off POSIX).
        [string[]]$Skip = @(),
        # For all the results together.
        [int]$Minutes = 10
    )
    $config = Get-SuE2EConfig
    $deadline = (Get-Date).AddMinutes($Minutes)
    $failures = @()
    foreach ($scenario in $script:Scenarios.Keys) {
        # The suites check their regular-route offer themselves; samples, theirs.
        if ($scenario -in $Skip -or (Test-SuE2ERegularScenario $scenario) -or $script:Scenarios[$scenario]['Sample']) { continue }
        $left = [math]::Max(0, ($deadline - (Get-Date)).TotalMinutes)
        if (-not (Test-SuE2EOffer -StatePath $StatePath -Scenario $scenario -RegistrationId $RegistrationId -Minutes $left -Config $config)) {
            $failures += $scenario
        }
    }
    if ($failures) { throw "Unexpected job results: $($failures -join ', ')" }
}

<#
.SYNOPSIS
    Makes room for the offers of -RunId under each provider's update name
    limit by deleting other runs' offer sets (jobs, updates, blobs), least
    recently used first. Deletes nothing while the offers fit.

.DESCRIPTION
    Standing offer sets are kept for reuse, so each fixture change leaves one
    behind; a provider holds at most $script:MaxUpdateNamesPerProvider names.
    A run still using an evicted set fails; the next run stages it again.
#>
function Remove-SuE2EOfferSetsToFit {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][string]$RunId
    )
    $offerNames = (Get-SuE2EOfferNames -RunId $RunId).Offers
    $wanted = @($offerNames.Values | ForEach-Object { $_.Model })
    $providers = @($script:Scenarios.Keys | ForEach-Object { Get-SuE2EScenarioProvider $_ } | Sort-Object -Unique)
    $base = "https://$($Config.ADU_ENDPOINT)"
    $updates = @()
    $uri = "$base/updates?api-version=$script:ApiVersion"
    while ($uri) {
        $page = (Invoke-SuE2ERest -Method Get -Uri $uri -Resource $script:AduScope).Body
        $updates += @($page.value | Where-Object { $_.updateId.provider -in $providers })
        $uri = if ($page.PSObject.Properties['nextLink'] -and $page.nextLink) { $page.nextLink } else { $null }
        if ($uri -and $uri -notmatch '^https?://') { $uri = "$base$uri" }
    }
    # Per provider: names it would hold with -RunId's offers, past the limit.
    $excess = @{}
    foreach ($provider in $providers) {
        $names = @($updates | Where-Object { $_.updateId.provider -eq $provider } | ForEach-Object { $_.updateId.name } | Sort-Object -Unique)
        $mine = @($offerNames.Keys | Where-Object { (Get-SuE2EScenarioProvider $_) -eq $provider } | ForEach-Object { $offerNames[$_].Model })
        $excess[$provider] = $names.Count + @($mine | Where-Object { $_ -notin $names }).Count - $script:MaxUpdateNamesPerProvider
    }
    $over = { @($excess.Keys | Where-Object { $excess[$_] -gt 0 }) }
    if (-not (& $over)) { return }

    $lastUse = @{}
    $markers = az storage blob list --auth-mode login --account-name $Config.STORAGE_ACCOUNT --container-name $Config.STORAGE_CONTAINER `
        --prefix $script:OfferSetUseMarkerPrefix --query '[].{name:name, modified:properties.lastModified}' -o json
    if ($LASTEXITCODE -ne 0) { throw 'Listing the offer set use markers failed' }
    foreach ($marker in @($markers | ConvertFrom-Json)) {
        $lastUse[$marker.name.Substring($script:OfferSetUseMarkerPrefix.Length)] = ([datetime]$marker.modified).ToUniversalTime()
    }
    # Other sets: models e2e-<tag>-<short> (Get-SuE2EOfferNames) of another tag, in any provider,
    # last used (use marker, else import) before a run that may still use them began; least
    # recently used first.
    $idleBefore = (Get-Date).ToUniversalTime().AddHours(-$script:OfferSetInUseHours)
    $sets = @($updates | Where-Object { $_.updateId.name -notin $wanted -and $_.updateId.name -match '^e2e-[a-z0-9]+-[a-z]+$' } |
            Group-Object { ($_.updateId.name -split '-')[1] } | ForEach-Object {
                $used = if ($lastUse.ContainsKey($_.Name)) { $lastUse[$_.Name] } else {
                    ($_.Group | ForEach-Object {
                        if ($_.PSObject.Properties['importedDateTime']) { ([datetime]$_.importedDateTime).ToUniversalTime() } else { [datetime]::MinValue }
                    } | Measure-Object -Maximum).Maximum
                }
                $_ | Add-Member -NotePropertyName LastUse -NotePropertyValue $used -PassThru
            } | Where-Object { $_.LastUse -lt $idleBefore } | Sort-Object LastUse)
    foreach ($set in $sets) {
        $overNow = & $over
        if (-not $overNow) { break }
        # Only a set that holds names of a provider over its limit makes room.
        if (-not @($set.Group | Where-Object { $_.updateId.provider -in $overNow })) { continue }
        $offers = @($set.Group | ForEach-Object {
                $id = $_.updateId
                $blobs = @(az storage blob list --auth-mode login --account-name $Config.STORAGE_ACCOUNT `
                        --container-name $Config.STORAGE_CONTAINER --prefix "$($id.provider)/$($id.name)/" --query '[].name' -o tsv)
                if ($LASTEXITCODE -ne 0) { throw "Listing the blobs of $($id.name) failed" }
                # A regular-route offer has no standing job: its deletion finds none.
                @{ Job = "su-$($id.name)"; Update = "updates/providers/$($id.provider)/names/$($id.name)/versions/$($id.version)"; Blobs = $blobs }
            })
        $offers[0].Blobs = @($offers[0].Blobs) + "$script:OfferSetUseMarkerPrefix$($set.Name)"
        $setNames = @($set.Group | ForEach-Object { "$($_.updateId.provider)/$($_.updateId.name)" } | Sort-Object -Unique)
        Write-Warning "Provider(s) $($overNow -join ', ') over the update name limit: deleting offer set '$($set.Name)' ($($setNames -join ', '))"
        Remove-SuE2EOfferItems -Config $Config -Offers $offers
        foreach ($name in $setNames) { $excess[($name -split '/')[0]]-- }
    }
    $overNow = & $over
    if ($overNow) {
        throw "Provider(s) $($overNow -join ', ') over the limit of $script:MaxUpdateNamesPerProvider update names after deleting the offer sets unused for $script:OfferSetInUseHours h"
    }
}

<#
.SYNOPSIS
    Deletes the jobs and updates recorded in -StatePath. Best effort: every
    item is attempted, and the first error is rethrown at the end.
#>
function Remove-SuE2EOffers {
    param([Parameter(Mandatory)][string]$StatePath)
    if (-not (Test-Path $StatePath)) { return }
    $state = Get-Content -Raw -Path $StatePath | ConvertFrom-Json -AsHashtable
    Remove-SuE2EOfferItems -Config (Get-SuE2EConfig) -Offers @($state.Offers.Values)
}

<#
.SYNOPSIS
    Deletes each offer's job, group, update and blobs (-Offers: @{ Job; Group; Update; Blobs },
    each optional).
    Best effort, as Remove-SuE2EOffers.
#>
function Remove-SuE2EOfferItems {
    param(
        [Parameter(Mandatory)][hashtable]$Config,
        [Parameter(Mandatory)][AllowEmptyCollection()][object[]]$Offers
    )
    $firstError = $null
    foreach ($offer in $Offers) {
        # Each item separately, so one failure does not strand the others.
        $items = @()
        if ($offer['Job']) { $items += , @('Job', $offer['Job']) }
        # After its job: a group with an active run cannot be deleted.
        if ($offer['Group']) { $items += , @('Group', $offer['Group']) }
        if ($offer['Update']) { $items += , @('Update', $offer['Update']) }
        foreach ($blob in @($offer['Blobs'] | Where-Object { $_ })) { $items += , @('Blob', $blob) }
        foreach ($item in $items) {
            $kind, $name = $item
            try {
                switch ($kind) {
                    'Job' {
                        # Awaited: the update it references is deleted next.
                        $r = Invoke-SuE2ERest -Method Delete -Resource $script:ArmScope `
                            -Uri "$(Get-SuE2EJobsUri $config)/$($name)?api-version=$script:ApiVersion"
                        Wait-SuE2EOperation -Response $r -Resource $script:ArmScope -BaseUri $config.ARM_ENDPOINT
                    }
                    'Group' {
                        $r = Invoke-SuE2ERest -Method Delete -Resource $script:ArmScope `
                            -Uri "$(Get-SuE2EGroupsUri $config)/$($name)?api-version=$script:ApiVersion"
                        Wait-SuE2EOperation -Response $r -Resource $script:ArmScope -BaseUri $config.ARM_ENDPOINT
                    }
                    'Update' {
                        $r = Invoke-SuE2ERest -Method Delete -Resource $script:AduScope `
                            -Uri "https://$($config.ADU_ENDPOINT)/$($name)?api-version=$script:ApiVersion"
                        Wait-SuE2EOperation -Response $r -Resource $script:AduScope -BaseUri "https://$($config.ADU_ENDPOINT)"
                    }
                    'Blob' {
                        # Recorded for a reused update, so it may be gone already.
                        $exists = az storage blob exists --auth-mode login --account-name $config.STORAGE_ACCOUNT `
                            --container-name $config.STORAGE_CONTAINER --name $name --query exists -o tsv
                        if ($LASTEXITCODE -ne 0) { throw "Existence check of blob $name failed" }
                        if ($exists -ne 'true') { continue }
                        az storage blob delete --auth-mode login --account-name $config.STORAGE_ACCOUNT `
                            --container-name $config.STORAGE_CONTAINER --name $name --only-show-errors | Out-Null
                        if ($LASTEXITCODE -ne 0) { throw "Delete of blob $name failed" }
                    }
                }
            }
            catch {
                # Recorded before it was created, so it may never have existed.
                $code = $_.Exception.PSObject.Properties['Response'] ? $_.Exception.Response.StatusCode : $null
                if ($code -eq [System.Net.HttpStatusCode]::NotFound) { continue }
                Write-Warning "Cleanup of $kind $name failed: $_"
                if (-not $firstError) { $firstError = $_ }
            }
        }
    }
    if ($firstError) { throw $firstError }
}

Export-ModuleMember -Function New-SuE2EOffers, Test-SuE2EOffers, Test-SuE2EOffer, Remove-SuE2EOffers, Import-SuE2EUpdate,
New-SuE2EJob, New-SuE2EJobRun, Wait-SuE2EJobRuns, Get-SuE2EDeviceResult, Get-SuE2EOfferNames,
Export-SuE2EOfferVariables, Get-SuE2EFixtureTag, New-SuE2EDeviceGroup, New-SuE2ERegularOffer, Remove-SuE2ERegularOffer,
Remove-SuE2EDeviceGroup
