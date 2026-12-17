# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

#Requires -Version 7.0
<#
.SYNOPSIS
Ensures an mqttv5 environment's DPS issues device certificates: an ADR certificate policy and a
symmetric-key enrollment group that references it. Returns the group's primary key.

.DESCRIPTION
For an ADR namespace already linked to the hub and DPS (c/eng/e2e-mqttv5-adr-namespace.ps1),
creates what is missing of:
  namespaces/<ns>/certificateAuthorities/<ca>-root                         self-managed root
  namespaces/<ns>/certificateAuthorities/<ca>                              issuing CA
  namespaces/<ns>/certificateAuthorities/<ca>/certificatePolicies/<policy> leaf issuance
then pushes the namespace to the DPS data plane (tags-only update) and writes the enrollment group
over the DPS service API. An existing group keeps its keys. The .NET mqttv5 certificate-management
tests read the key as IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY_MQTTV5.

provision-mqttv5.ps1 runs it for each provisioned environment. For the shared environment, run it
once with -KeyVaultName to store the key as secret E2E-MQTTV5-SHARED-SAS-GROUP-KEY instead of
returning it.

Requires `az` signed in with Contributor on the resource group. With -AuthenticateWithEntraId, the DPS service
API is called with that sign-in, which also needs Device Provisioning Service Data Contributor on the DPS;
otherwise it is called with the DPS's provisioningserviceowner shared access key.
#>
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(Mandatory)][string]$SubscriptionId,
    [Parameter(Mandatory)][string]$ResourceGroup,
    [Parameter(Mandatory)][string]$DpsName,
    [Parameter(Mandatory)][string]$NamespaceName,
    # The version the namespace was linked with.
    [string]$AdrApiVersion = '2026-11-02-preview',
    [string]$DpsApiVersion = '2026-11-02-preview',
    [string]$DpsEnrollmentApiVersion = '2026-11-01',
    [string]$CertificateAuthorityName = 'e2e',
    [string]$CertificatePolicyName = 'e2e-csr',
    [string]$EnrollmentGroupId = 'e2e-csr-sas',
    # Stores the key in this vault as E2E-MQTTV5-SHARED-SAS-GROUP-KEY rather than returning it.
    [string]$KeyVaultName = '',
    # For a DPS with local authentication disabled.
    [switch]$AuthenticateWithEntraId
)

$ErrorActionPreference = 'Stop'
$arm = 'https://management.azure.com'
$scope = "/subscriptions/$SubscriptionId/resourceGroups/$ResourceGroup"
$namespaceId = "$scope/providers/Microsoft.DeviceRegistry/namespaces/$NamespaceName"
$dpsUrl = "$arm$scope/providers/Microsoft.Devices/provisioningServices/${DpsName}?api-version=$DpsApiVersion"

# Returns $null on 404. Response bodies are not logged: DPS reads carry keys.
function Invoke-Arm([string]$Method, [string]$Url, $Body) {
    $arguments = @('rest', '--method', $Method, '--url', $Url, '--only-show-errors', '-o', 'json')
    $file = $null
    try {
        if ($null -ne $Body) {
            $file = New-TemporaryFile
            $Body | ConvertTo-Json -Depth 20 -Compress | Set-Content -LiteralPath $file -Encoding utf8NoBOM
            $arguments += @('--headers', 'Content-Type=application/json', '--body', "@$file")
        }
        $output = ((& az @arguments 2>&1) | Out-String).Trim()
        if ($LASTEXITCODE -ne 0) {
            if ($Method -eq 'get' -and $output -match 'ResourceNotFound|\(NotFound\)|Not Found') { return $null }
            $output = $output -replace '(?i)("(?:primaryKey|secondaryKey|accessToken)"\s*:\s*")[^"]*', '$1<redacted>'
            throw "ARM $($Method.ToUpper()) $($Url -replace '\?.*') failed: $output"
        }
        if ($output) { $output | ConvertFrom-Json -Depth 50 }
    }
    finally {
        if ($file) { Remove-Item -LiteralPath $file -Force -ErrorAction SilentlyContinue }
    }
}

function Wait-Succeeded([string]$Url, [string]$Name, [int]$Minutes = 10) {
    $deadline = [DateTime]::UtcNow.AddMinutes($Minutes)
    while ($true) {
        $state = (Invoke-Arm get $Url).properties.provisioningState
        if ($state -eq 'Succeeded') { return }
        if ($state -in 'Failed', 'Canceled') { throw "$Name provisioning $state." }
        if ([DateTime]::UtcNow -ge $deadline) { throw "$Name did not succeed within $Minutes minutes ($state)." }
        Write-Host "Waiting for $Name ($state)."
        Start-Sleep -Seconds 15
    }
}

# Creates the ADR resource at Url unless it exists.
function Set-AdrResource([string]$Url, [string]$Name, [hashtable]$Properties) {
    $existing = Invoke-Arm get $Url
    if ($existing -and $existing.properties.provisioningState -eq 'Succeeded') { return }
    if (-not $existing) {
        Write-Host "Creating $Name."
        [void](Invoke-Arm put $Url @{ location = $location; properties = $Properties })
    }
    Wait-Succeeded $Url $Name
}

$namespace = Invoke-Arm get "$arm${namespaceId}?api-version=$AdrApiVersion"
if (-not $namespace) { throw "ADR namespace $NamespaceName does not exist." }
$location = $namespace.location
$rootName = "$CertificateAuthorityName-root"
$authorities = "$arm$namespaceId/certificateAuthorities"

# A certificate policy must hang off an issuing CA; ADR syncs that CA to the linked hub.
Set-AdrResource "$authorities/${rootName}?api-version=$AdrApiVersion" 'ADR root certificate authority' @{
    certificateAuthorityType = 'Root'; keyType = 'ECC'
}
Set-AdrResource "$authorities/${CertificateAuthorityName}?api-version=$AdrApiVersion" 'ADR issuing certificate authority' @{
    certificateAuthorityType = 'ICA'; keyType = 'ECC'
    issuer = @{ issuerType = 'Microsoft'; certificateAuthorityResourceId = "$namespaceId/certificateAuthorities/$rootName" }
}
Set-AdrResource "$authorities/$CertificateAuthorityName/certificatePolicies/${CertificatePolicyName}?api-version=$AdrApiVersion" 'ADR certificate policy' @{
    certificate = @{ validityPeriodInDays = 30 }
}

# Without this push the DPS data plane may not know the namespace yet (enrollment writes fail 400004).
$dps = Invoke-Arm get $dpsUrl
$tags = @{}
if ($dps.tags) { $dps.tags.PSObject.Properties | ForEach-Object { $tags[$_.Name] = $_.Value } }
$marker = [Guid]::NewGuid().ToString('N')
$tags['adrCertificatePolicySync'] = $marker
[void](Invoke-Arm patch $dpsUrl @{ tags = $tags })
$deadline = [DateTime]::UtcNow.AddMinutes(10)
do {
    $dps = Invoke-Arm get $dpsUrl
    # Succeeded is also the state before the update; require the new marker.
    if ($dps.tags.adrCertificatePolicySync -eq $marker -and $dps.properties.provisioningState -eq 'Succeeded') { break }
    if ([DateTime]::UtcNow -ge $deadline) { throw "DPS $DpsName did not apply the update within 10 minutes." }
    Write-Host "Waiting for DPS update ($($dps.properties.provisioningState))."
    Start-Sleep -Seconds 15
} while ($true)

$serviceHost = $dps.properties.serviceOperationsHostName
if (-not $serviceHost) { throw "Could not read the service endpoint of DPS $DpsName." }
if (-not $AuthenticateWithEntraId) {
    $keys = Invoke-Arm post "$arm$scope/providers/Microsoft.Devices/provisioningServices/$DpsName/listkeys?api-version=$DpsApiVersion"
    $dpsKey = ($keys.value | Where-Object keyName -EQ 'provisioningserviceowner').primaryKey
    if (-not $dpsKey) { throw "Could not read the service key of DPS $DpsName." }
}

function Get-DpsServiceAuthorization {
    if ($AuthenticateWithEntraId) {
        $token = ((& az account get-access-token --resource https://azure-devices-provisioning.net --query accessToken -o tsv --only-show-errors) | Out-String).Trim()
        if ($LASTEXITCODE -ne 0 -or -not $token) { throw 'Could not get a Microsoft Entra token for the DPS service API.' }
        return "Bearer $token"
    }
    $expiry = [DateTimeOffset]::UtcNow.AddMinutes(30).ToUnixTimeSeconds()
    $resource = [Uri]::EscapeDataString($serviceHost.ToLowerInvariant())
    $hmac = [Security.Cryptography.HMACSHA256]::new([Convert]::FromBase64String($dpsKey))
    try { $signature = [Convert]::ToBase64String($hmac.ComputeHash([Text.Encoding]::UTF8.GetBytes("$resource`n$expiry"))) }
    finally { $hmac.Dispose() }
    "SharedAccessSignature sr=$resource&sig=$([Uri]::EscapeDataString($signature))&se=$expiry&skn=provisioningserviceowner"
}

function Invoke-DpsService([string]$Method, $Body) {
    $request = @{
        Method = $Method
        Uri = "https://$serviceHost/enrollmentGroups/$([Uri]::EscapeDataString($EnrollmentGroupId))?api-version=$DpsEnrollmentApiVersion"
        Headers = @{ Authorization = Get-DpsServiceAuthorization }
        SkipHttpErrorCheck = $true
    }
    if ($null -ne $Body) {
        $request.ContentType = 'application/json'
        $request.Body = $Body | ConvertTo-Json -Depth 10 -Compress
    }
    Invoke-WebRequest @request
}

$response = Invoke-DpsService Get
if ($response.StatusCode -notin 200, 404) { throw "Could not read enrollment group $EnrollmentGroupId (HTTP $($response.StatusCode))." }
$group = if ($response.StatusCode -eq 200) { $response.Content | ConvertFrom-Json -Depth 20 }
$primaryKey = $group.attestation.symmetricKey.primaryKey
$ready = $group -and $primaryKey -and $group.provisioningStatus -eq 'enabled' -and $group.namespaceName -eq $NamespaceName -and
    $group.certificateAuthorityName -eq $CertificateAuthorityName -and $group.certificatePolicyName -eq $CertificatePolicyName
if (-not $ready) {
    if (-not $primaryKey) {
        $primaryKey = [Convert]::ToBase64String([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
        $secondaryKey = [Convert]::ToBase64String([Security.Cryptography.RandomNumberGenerator]::GetBytes(32))
    }
    else { $secondaryKey = $group.attestation.symmetricKey.secondaryKey }
    $body = @{
        enrollmentGroupId = $EnrollmentGroupId
        attestation = @{ type = 'symmetricKey'; symmetricKey = @{ primaryKey = $primaryKey; secondaryKey = $secondaryKey } }
        provisioningStatus = 'enabled'
        namespaceName = $NamespaceName
        certificateAuthorityName = $CertificateAuthorityName
        certificatePolicyName = $CertificatePolicyName
    }
    if ($group.etag) { $body.etag = $group.etag }
    # 403000: the DPS identity's ADR grant has not replicated yet; 400004: the data plane has not
    # picked up the namespace yet. Both clear on their own.
    for ($attempt = 1; ; $attempt++) {
        Write-Host "Writing enrollment group $EnrollmentGroupId (attempt $attempt)."
        $response = Invoke-DpsService Put $body
        if ($response.StatusCode -eq 200) { break }
        $errorCode = try { ($response.Content | ConvertFrom-Json).errorCode } catch { $null }
        if ($attempt -ge 10 -or "$errorCode" -notmatch '^(403000|400004)$') {
            throw "Could not write enrollment group $EnrollmentGroupId (HTTP $($response.StatusCode), errorCode $errorCode)."
        }
        Start-Sleep -Seconds (15 * $attempt)
    }
}
Write-Host "Enrollment group $EnrollmentGroupId issues certificates from $NamespaceName/$CertificateAuthorityName/$CertificatePolicyName."

if ($KeyVaultName) {
    $file = New-TemporaryFile
    try {
        Set-Content -LiteralPath $file -Value $primaryKey -NoNewline -Encoding utf8NoBOM
        [void](az keyvault secret set --vault-name $KeyVaultName --name E2E-MQTTV5-SHARED-SAS-GROUP-KEY --file $file --only-show-errors -o none)
        if ($LASTEXITCODE -ne 0) { throw "Could not store E2E-MQTTV5-SHARED-SAS-GROUP-KEY in $KeyVaultName." }
    }
    finally { Remove-Item -LiteralPath $file -Force -ErrorAction SilentlyContinue }
    Write-Host "Stored the group key in $KeyVaultName as E2E-MQTTV5-SHARED-SAS-GROUP-KEY."
    return
}
$primaryKey
