# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

<#
.SYNOPSIS
One step of the C software updates e2e pipeline (ci-c-e2e-adu.yml), on the shared MQTTv5 environment.

.DESCRIPTION
The service side is c/tests/e2e/scripts/SuE2E.psm1. Every step runs in an AzureCLI@2 task: it
reads the environment from the E2E-MQTTV5-SHARED-* secrets of Key Vault E2E_SHARED_KEY_VAULT and
calls Azure as the service connection's principal.
  StageOffers   stages (or reuses) the standing offers into SU_OFFERS_STATE.
  IssueDevices  issues the leg's four devices (c/eng/e2e-shared-device.ps1) into E2E_SU_DEVICES and
                sets the pipeline variables the later steps read.
  RunTests      runs each adapter's two suites, each on its own device, with JUnit results in
                E2E_RESULTS_DIRECTORY. The offer suite stages, checks and deletes its regular-route
                offer itself (c/tests/e2e/scripts/su-e2e-offer.ps1), with SU_OFFERS_STATE.
  CheckResults  checks what the service recorded for each offer suite's device (onboarding route).
  IssueSampleDevices  issues the software updates samples' devices into E2E_SU_DEVICES (one for
                the onboarding sample, one the regular-route samples share) and sets the pipeline
                variables RunSamples and RemoveSampleGroup read.
  RunSamples    runs the software updates samples of the E2E_SAMPLES_ADAPTER build (CTest label
                samples_su), each test staging, checking and deleting its own offer, with JUnit
                results in E2E_RESULTS_DIRECTORY.
  RemoveSampleGroup  deletes the ADR group the regular-route samples' device kept across them.
#>
param(
    [Parameter(Mandatory)][ValidateSet('StageOffers', 'IssueDevices', 'RunTests', 'CheckResults', 'IssueSampleDevices', 'RunSamples', 'RemoveSampleGroup')]
    [string]$Step
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Import-Module (Join-Path $PSScriptRoot '../../c/tests/e2e/scripts/SuE2E.psm1')
# Standing offers, staged once per version of the code that defines them.
$runId = "s$(Get-SuE2EFixtureTag)"
# Device name -> its suite and adapter.
$devices = [ordered]@{
    'paho'          = @{ Suite = 'su'; Adapter = 'paho' }
    'paho-offer'    = @{ Suite = 'su_offer'; Adapter = 'paho' }
    'az-mqtt'       = @{ Suite = 'su'; Adapter = 'az_mqtt' }
    'az-mqtt-offer' = @{ Suite = 'su_offer'; Adapter = 'az_mqtt' }
}

function Get-SharedValue([string]$Name, [switch]$Secret) {
    $vaultSecret = "E2E-MQTTV5-SHARED-$Name"
    $value = az keyvault secret show --vault-name $env:E2E_SHARED_KEY_VAULT --name $vaultSecret --query value -o tsv --only-show-errors
    if ($LASTEXITCODE -ne 0 -or -not $value) { throw "Could not read $vaultSecret from $($env:E2E_SHARED_KEY_VAULT)." }
    if ($Secret) { Write-Host "##vso[task.setsecret]$value" }
    return $value
}

# The AZ_IOT_E2E_SU_* configuration SuE2E.psm1 reads.
function Set-SuE2EServiceConfiguration {
    $names = [ordered]@{
        SUBSCRIPTION_ID = 'SUBSCRIPTION-ID'; RESOURCE_GROUP = 'RESOURCE-GROUP'; LOCATION = 'LOCATION'
        ADR_NAMESPACE = 'ADR-NAMESPACE'; ADU_ENDPOINT = 'SU-ENDPOINT'
        STORAGE_ACCOUNT = 'SU-STORAGE-ACCOUNT'; STORAGE_CONTAINER = 'SU-STORAGE-CONTAINER'
    }
    foreach ($name in $names.Keys) { Set-Item "env:AZ_IOT_E2E_SU_$name" (Get-SharedValue $names[$name]) }
}

function Get-DeviceVariable([string]$Device) { 'SU_REG_ID_' + $Device.Replace('-', '_').ToUpperInvariant() }

# Registration ID suffixes of the software updates samples' devices: registration_suffix of the
# software_update_* entries of c/tests/e2e/tests/e2e_samples_test.c. The regular-route samples
# share su-reg: one ADR group for them all, as each group created counts toward the namespace's
# hourly limit.
$sampleDevices = 'su-onb', 'su-reg'

# Reads the mqttv5 environment's DPS and enrollment group CA (the devices' issuer).
function Set-SharedDpsConfiguration {
    $env:E2E_MQTTV5_SHARED_GROUP_CA = Get-SharedValue GROUP-CA -Secret
    $env:E2E_MQTTV5_SHARED_ID_SCOPE = Get-SharedValue ID-SCOPE
    $env:E2E_MQTTV5_SHARED_DPS_HOST = Get-SharedValue DPS-HOST
}

# Issues the device -RegistrationId from the shared enrollment group's CA into -CertPath and -KeyPath.
function New-SharedDevice([string]$RegistrationId, [string]$CertPath, [string]$KeyPath) {
    $config = Join-Path (Split-Path $CertPath) "$RegistrationId.ps1"
    & (Join-Path $PSScriptRoot '../../c/eng/e2e-shared-device.ps1') -Prefix E2E_MQTTV5_SHARED `
        -DeviceOnly -RegistrationId $RegistrationId -OutFile $config
    . $config
    [IO.File]::WriteAllBytes($CertPath, [Convert]::FromBase64String($env:IOT_DPS_INDIVIDUAL_X509_CERTIFICATE_0))
    [IO.File]::WriteAllBytes($KeyPath, [Convert]::FromBase64String($env:IOT_DPS_INDIVIDUAL_X509_KEY_0))
    Remove-Item $config
    if (-not $IsWindows) { chmod 600 $KeyPath }
}

# Creates the devices directory -Path, private to this user.
function New-DevicesDirectory([string]$Path) {
    New-Item -ItemType Directory -Force -Path $Path | Out-Null
    if (-not $IsWindows) { chmod 700 $Path }
}

switch ($Step) {
    'StageOffers' {
        Set-SuE2EServiceConfiguration
        New-Item -ItemType Directory -Force -Path (Split-Path $env:SU_OFFERS_STATE) | Out-Null
        New-SuE2EOffers -RunId $runId -StatePath $env:SU_OFFERS_STATE -Reuse
    }
    'IssueDevices' {
        # GROUP_CA signs devices that the shared enrollment group admits.
        Set-SharedDpsConfiguration
        $directory = $env:E2E_SU_DEVICES
        New-DevicesDirectory $directory
        # A new device per suite execution: an offer reaches a device once, and the offer suite
        # starts from a device with no registration.
        foreach ($device in $devices.Keys) {
            $registrationId = "ci-ado-su-$device-$($env:E2E_RUN_ID)-$($env:E2E_OS_TAG)"
            New-SharedDevice $registrationId (Join-Path $directory "$device-cert.pem") (Join-Path $directory "$device-key.pem")
            Write-Host "##vso[task.setvariable variable=$(Get-DeviceVariable $device)]$registrationId"
        }
        $trustedCa = & (Join-Path $PSScriptRoot '../../c/eng/e2e-trusted-ca.ps1') -Path (Join-Path $directory 'trusted-ca.pem')
        Write-Host "##vso[task.setvariable variable=AZ_IOT_E2E_SU_TRUSTED_CA]$trustedCa"
        Write-Host "##vso[task.setvariable variable=AZ_IOT_E2E_SU_ID_SCOPE]$($env:E2E_MQTTV5_SHARED_ID_SCOPE)"
        Write-Host "##vso[task.setvariable variable=AZ_IOT_E2E_SU_DPS_HOST]$($env:E2E_MQTTV5_SHARED_DPS_HOST)"
    }
    'RunTests' {
        # For su-e2e-offer.ps1, which the offer suite runs.
        Set-SuE2EServiceConfiguration
        $env:AZ_IOT_E2E_SU_OFFERS_STATE = $env:SU_OFFERS_STATE
        Export-SuE2EOfferVariables -RunId $runId
        New-Item -ItemType Directory -Force -Path $env:E2E_RESULTS_DIRECTORY | Out-Null
        # e2e_su: 10 min. e2e_su_offer: 84.5 min, 11 onboarding offers x (90 s check + 300 s
        # workflow), plus the scenarios without an offer and setup; and 30 min for the regular
        # route (register, stage, ask until offered, workflow, service check, delete).
        $timeouts = @{ su = 600; su_offer = 6870 }
        $failed = @()
        foreach ($device in $devices.Keys) {
            $suite = $devices[$device]
            $test = "az_iot_tests_e2e_$($suite.Suite)$(if ($suite.Adapter -eq 'az_mqtt') { '_az_mqtt' })"
            $env:AZ_IOT_E2E_SU_REG_ID = [Environment]::GetEnvironmentVariable((Get-DeviceVariable $device))
            if (-not $env:AZ_IOT_E2E_SU_REG_ID) { throw "No device $device; run IssueDevices first." }
            $env:AZ_IOT_E2E_SU_CERT = Join-Path $env:E2E_SU_DEVICES "$device-cert.pem"
            $env:AZ_IOT_E2E_SU_KEY = Join-Path $env:E2E_SU_DEVICES "$device-key.pem"
            ctest --test-dir "c/build/$($env:E2E_PRESET)" -C Debug -R "^$test$" --verbose --no-tests=error `
                --timeout $timeouts[$suite.Suite] --output-junit (Join-Path $env:E2E_RESULTS_DIRECTORY "$test-$($env:E2E_OS_TAG).xml")
            if ($LASTEXITCODE -ne 0) { $failed += $test }
        }
        if ($failed) { throw "Failed: $($failed -join ', ')." }
    }
    'CheckResults' {
        Set-SuE2EServiceConfiguration
        # The reference microsoft/delta:1 handler is POSIX only.
        $skip = if ($IsWindows) { @('MICROSOFT_DELTA') } else { @() }
        $failed = @()
        foreach ($device in 'paho-offer', 'az-mqtt-offer') {
            $registrationId = [Environment]::GetEnvironmentVariable((Get-DeviceVariable $device))
            if (-not $registrationId) { throw "No device $device; run IssueDevices first." }
            Write-Host "== $registrationId"
            try { Test-SuE2EOffers -StatePath $env:SU_OFFERS_STATE -RegistrationId $registrationId -Skip $skip }
            catch { Write-Host "##vso[task.logissue type=error]$registrationId`: $_"; $failed += $registrationId }
        }
        if ($failed) { throw "Unexpected job results for $($failed -join ', ')." }
    }
    'IssueSampleDevices' {
        Set-SharedDpsConfiguration
        $directory = $env:E2E_SU_DEVICES
        New-DevicesDirectory $directory
        # The leg's registration ID; each sample's device is <it>-<suffix>, new per run and leg.
        $leg = "ci-ado-sus-$($env:E2E_RUN_ID)-$($env:E2E_OS_TAG)"
        foreach ($suffix in $sampleDevices) {
            $registrationId = "$leg-$suffix"
            New-SharedDevice $registrationId (Join-Path $directory "$registrationId-cert.pem") (Join-Path $directory "$registrationId-key.pem")
        }
        $trustedCa = & (Join-Path $PSScriptRoot '../../c/eng/e2e-trusted-ca.ps1') -Path (Join-Path $directory 'trusted-ca.pem')
        Write-Host "##vso[task.setvariable variable=AZ_IOT_DPS_REGISTRATION_ID]$leg"
        Write-Host "##vso[task.setvariable variable=AZ_IOT_SAMPLES_E2E_DEVICE_DIRECTORY]$directory"
        Write-Host "##vso[task.setvariable variable=AZ_IOT_TRUSTED_CA]$trustedCa"
        Write-Host "##vso[task.setvariable variable=AZ_IOT_DPS_ID_SCOPE]$($env:E2E_MQTTV5_SHARED_ID_SCOPE)"
        Write-Host "##vso[task.setvariable variable=AZ_IOT_DPS_GLOBAL_ENDPOINT]$($env:E2E_MQTTV5_SHARED_DPS_HOST)"
    }
    'RunSamples' {
        if (-not $env:AZ_IOT_DPS_REGISTRATION_ID) { throw 'No sample devices; run IssueSampleDevices first.' }
        # For su-e2e-offer.ps1, which each sample's test runs.
        Set-SuE2EServiceConfiguration
        $env:AZ_IOT_E2E_SU_OFFERS_STATE = $env:SU_OFFERS_STATE
        Export-SuE2EOfferVariables -RunId $runId
        New-Item -ItemType Directory -Force -Path $env:E2E_RESULTS_DIRECTORY | Out-Null
        # At most 3 at a time: each holds an ADR job run while it runs, and a namespace allows 50.
        ctest --test-dir "c/build/$($env:E2E_PRESET)" -C Debug -L samples_su -R "_$($env:E2E_SAMPLES_ADAPTER)$" `
            -j 3 --output-on-failure --no-tests=error `
            --output-junit (Join-Path $env:E2E_RESULTS_DIRECTORY "samples-su-$($env:E2E_OS_TAG).xml")
        if ($LASTEXITCODE -ne 0) { throw "Software updates samples failed ($LASTEXITCODE)." }
    }
    'RemoveSampleGroup' {
        # Not set: the devices were not issued, so no group was made.
        if (-not $env:AZ_IOT_DPS_REGISTRATION_ID) { return }
        Set-SuE2EServiceConfiguration
        Remove-SuE2EDeviceGroup -RegistrationId "$($env:AZ_IOT_DPS_REGISTRATION_ID)-su-reg"
    }
}
