# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

# Runs one group of C e2e suites (jobs-c-e2e.yml) on one device of the provisioned or the shared
# environment, then, for the core group on Linux, the PKCS#11 custody suite. The tests use
# Microsoft Entra tokens: IOTHUB_SERVICE_ACCESS_TOKEN for hub service calls,
# IOTHUB_EVENTHUB_ACCESS_TOKEN to read the Event Hub that telemetry is routed to, and
# IOT_DPS_SERVICE_ACCESS_TOKEN for DPS service calls to a DPS without shared access keys.
#
# Group csr runs the certificate-management (CSR) suites, which make no hub service calls: its
# device is a bootstrap identity under the certificate-management X.509 enrollment group
# (IOT_DPS_GROUP_X509_*_<index>), which DPS issues an operational certificate for.
#
# With E2E_GROUPS (JSON: name, groupIndex, tests, testsExclude), runs each group in its own process
# at the same time, on its own device, and prints their output as it comes, each line prefixed with
# its group's name.

param(
    # The plaintext configuration's file name in E2E_CONFIG_DIRECTORY (import-test-config.ps1).
    [string] $ConfigurationFile = 'set_test_env_vars.ps1'
)

$ErrorActionPreference = 'Stop'

if ($env:E2E_GROUPS) {
    # Writes a group's new complete lines (all, with -Final) prefixed with its name. Logging
    # commands (##...) stay unprefixed, so the agent applies them: the group's setsecret ones mask
    # its configuration's secrets before they can appear.
    function Write-GroupOutput([object] $Run, [switch] $Final) {
        foreach ($file in $Run.Files) {
            $stream = [IO.File]::Open($file.Path, 'Open', 'Read', 'ReadWrite')
            try {
                $null = $stream.Seek($file.Offset, 'Begin')
                $bytes = [byte[]]::new($stream.Length - $file.Offset)
                $read = $stream.Read($bytes, 0, $bytes.Length)
            }
            finally { $stream.Dispose() }
            $end = $read
            if (-not $Final) { $end = [Array]::LastIndexOf($bytes, [byte]10, $read - 1) + 1 }
            if ($end -le 0) { continue }
            $file.Offset += $end
            foreach ($line in [Text.Encoding]::UTF8.GetString($bytes, 0, $end).TrimEnd("`n").Split("`n")) {
                $line = $line.TrimEnd("`r")
                if ($line.StartsWith('##')) { Write-Host $line } else { Write-Host "[$($Run.Name)] $line" }
            }
        }
    }

    $groups = @($env:E2E_GROUPS | ConvertFrom-Json)
    Remove-Item env:E2E_GROUPS
    # Unpublished: the output holds the groups' setsecret commands, with their secrets.
    $logDirectory = Join-Path ([IO.Path]::GetTempPath()) ("az-iot-c-e2e-logs-" + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $logDirectory | Out-Null
    try {
        $pwsh = (Get-Process -Id $PID).Path
        $runs = foreach ($group in $groups) {
            # Inherited by the group's process.
            $env:E2E_GROUP = $group.name
            $env:E2E_DEVICE_INDEX_GROUP = $group.groupIndex
            $env:E2E_TESTS = $group.tests
            $env:E2E_TESTS_EXCLUDE = $group.testsExclude
            $index = [int]$env:E2E_DEVICE_INDEX_OS * 4 + [int]$group.groupIndex
            # As get-c-e2e-access.ps1 names them: indexed only for several devices.
            $configurationFile = if ($groups.Count -gt 1) { "set_test_env_vars_$index.ps1" } else { 'set_test_env_vars.ps1' }
            $log = Join-Path $logDirectory $group.name
            $process = Start-Process -FilePath $pwsh -NoNewWindow -PassThru `
                -ArgumentList '-NoProfile', '-File', $PSCommandPath, '-ConfigurationFile', $configurationFile `
                -RedirectStandardOutput "$log.out" -RedirectStandardError "$log.err"
            # Holding the handle keeps ExitCode readable after the process exits.
            $null = $process.Handle
            [pscustomobject]@{
                Name = $group.name
                Process = $process
                Files = @("$log.out", "$log.err") | ForEach-Object { [pscustomobject]@{ Path = $_; Offset = 0L } }
            }
        }
        while ($runs.Process.HasExited -contains $false) {
            foreach ($run in $runs) { Write-GroupOutput $run }
            Start-Sleep -Seconds 1
        }
        foreach ($run in $runs) { Write-GroupOutput $run -Final }
    }
    finally {
        Remove-Item $logDirectory -Recurse -Force -ErrorAction SilentlyContinue
    }
    $failed = @($runs | Where-Object { $_.Process.ExitCode -ne 0 } | ForEach-Object { "$($_.Name) ($($_.Process.ExitCode))" })
    if ($failed) {
        Write-Host "##vso[task.logissue type=error]e2e groups failed: $($failed -join ', ')."
        exit 1
    }
    exit 0
}

$csr = $env:E2E_GROUP -eq 'csr'
$required = @('E2E_PRESET', 'E2E_GROUP', 'E2E_DEVICE_INDEX_OS', 'E2E_DEVICE_INDEX_GROUP', 'E2E_TESTS', 'E2E_RUN_ID',
              'E2E_RESULTS_DIRECTORY')
if (-not $csr) { $required += @('IOTHUB_SERVICE_ACCESS_TOKEN', 'IOTHUB_EVENTHUB_ACCESS_TOKEN', 'IOT_DPS_SERVICE_ACCESS_TOKEN',
                               'E2E_TESTS_EXCLUDE') }
foreach ($name in $required) {
    if (-not (Get-Item "env:$name" -ErrorAction SilentlyContinue).Value) { throw "$name is not set." }
}

& (Join-Path $PSScriptRoot 'import-test-config.ps1') -FileName $ConfigurationFile

$index = [int]$env:E2E_DEVICE_INDEX_OS * 4 + [int]$env:E2E_DEVICE_INDEX_GROUP
$deviceVariables = if ($csr) {
    @('IOT_DPS_GROUP_X509_REGISTRATION_ID', 'IOT_DPS_GROUP_X509_CERTIFICATE', 'IOT_DPS_GROUP_X509_KEY')
} else {
    @('IOT_DPS_INDIVIDUAL_REGISTRATION_ID', 'IOT_DPS_INDIVIDUAL_X509_CERTIFICATE', 'IOT_DPS_INDIVIDUAL_X509_KEY')
}
$registrationId, $certificateBase64, $keyBase64 = foreach ($name in $deviceVariables) {
    (Get-Item "env:$($name)_$index" -ErrorAction SilentlyContinue).Value
}
if (-not $registrationId -or -not $certificateBase64 -or -not $keyBase64) {
    throw "The test configuration has no X.509 device $index ($($deviceVariables[0])_$index)."
}
if (-not $csr -and -not $env:E2E_EVENTHUB_READABLE_AFTER) {
    throw 'The test configuration has no E2E_EVENTHUB_READABLE_AFTER.'
}
if (-not $env:IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY) {
    throw 'The test configuration has no DPS symmetric-key enrollment group (IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY).'
}
Write-Host "e2e device (index $index): $registrationId"

$deviceDirectory = Join-Path ([System.IO.Path]::GetTempPath()) ("az-iot-c-e2e-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $deviceDirectory -Force | Out-Null
$certificatePath = Join-Path $deviceDirectory 'device-cert.pem'
$keyPath = Join-Path $deviceDirectory 'device-key.pem'
[System.IO.File]::WriteAllBytes($certificatePath, [Convert]::FromBase64String($certificateBase64))
[System.IO.File]::WriteAllBytes($keyPath, [Convert]::FromBase64String($keyBase64))

$env:AZ_IOT_DPS_ID_SCOPE = $env:IOT_DPS_ID_SCOPE
$env:AZ_IOT_DPS_REGISTRATION_ID = $registrationId
$env:AZ_IOT_CLIENT_CERT = $certificatePath
$env:AZ_IOT_CLIENT_KEY = $keyPath
$env:AZ_IOT_TRUSTED_CA = & ./c/eng/e2e-trusted-ca.ps1 -Path (Join-Path $deviceDirectory 'trusted-ca.pem')
if ($env:IOT_DPS_GLOBAL_ENDPOINT) { $env:AZ_IOT_DPS_GLOBAL_ENDPOINT = $env:IOT_DPS_GLOBAL_ENDPOINT }
$env:AZ_IOT_DPS_SAS_GROUP_KEY = $env:IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY
$env:AZ_IOT_DPS_SAS_REGISTRATION_ID = if ($csr) { "sas-csr-$($env:E2E_RUN_ID)-$index" } else { "sas-$($env:E2E_RUN_ID)-$index" }
if ($csr) {
    # A self-signed certificate DPS and the hub refuse: the certificate fallback test offers it
    # before the real one. An MSYS openssl would rewrite the "/CN=..." subject into a path.
    $env:AZ_IOT_REJECTED_CLIENT_CERT = Join-Path $deviceDirectory 'rejected-cert.pem'
    $env:AZ_IOT_REJECTED_CLIENT_KEY = Join-Path $deviceDirectory 'rejected-key.pem'
    $env:MSYS2_ARG_CONV_EXCL = '*'
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 1 -subj "/CN=$registrationId" `
        -keyout $env:AZ_IOT_REJECTED_CLIENT_KEY -out $env:AZ_IOT_REJECTED_CLIENT_CERT 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "openssl could not create the rejected certificate ($LASTEXITCODE)." }
    # SDK trace, so a connect or DPS failure shows its reason.
    $env:AZ_IOT_E2E_LOG_LEVEL = 'TRACE'
}
# On a provisioned environment (encrypted configuration), each job reads events on its own consumer
# group (provision.ps1). The shared environment's configuration names one.
if ($env:CONFIG_KEY) { $env:IOTHUB_EVENTHUB_CONSUMER_GROUP = "e2e-$index" }
# Schannel handshake and renegotiation trace of the service harness.
if ($IsWindows) { $env:AZ_AMQP_TLS_DEBUG = '1' }

$buildDirectory = "c/build/$($env:E2E_PRESET)"
$configuration = if ($IsWindows) { @('-C', 'Debug') } else { @() }
$resultsPrefix = Join-Path $env:E2E_RESULTS_DIRECTORY "c-e2e-$($env:AGENT_OS)-$($env:E2E_OPENSSL)-$($env:E2E_GROUP)"
New-Item -ItemType Directory -Path $env:E2E_RESULTS_DIRECTORY -Force | Out-Null

# Until the Event Hubs Data Receiver role applies, reading telemetry is refused (provision.ps1).
if (-not $csr) {
    $wait = [long]$env:E2E_EVENTHUB_READABLE_AFTER - [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
    if ($wait -gt 0) {
        Write-Host "Waiting $wait seconds for the Event Hubs role assignments to apply."
        Start-Sleep -Seconds $wait
    }
}

$exclude = if ($env:E2E_TESTS_EXCLUDE) { @('-E', $env:E2E_TESTS_EXCLUDE) } else { @() }
ctest --test-dir $buildDirectory @configuration -R $env:E2E_TESTS @exclude `
    --verbose --no-tests=error --timeout 900 --output-junit "$resultsPrefix.xml"
$failed = $LASTEXITCODE -ne 0
if ($failed) { Write-Host "##vso[task.logissue type=error]$($env:E2E_GROUP) e2e suites failed ($LASTEXITCODE)." }

# Storage / custody (docs/eng/certificate-management.md): the same device, with its private key in
# a SoftHSM2 token. --keep-key-file: the suites above read the key by path.
if ($IsLinux -and $env:E2E_GROUP -eq 'core') {
    # pkcs11-provider 0.6 (the script's default) does not build on OpenSSL 4.x.
    if ($env:E2E_OPENSSL -ne 'system') { $env:PKCS11_PROVIDER_TAG = 'v1.3.0' }
    # Evaluated, so setup-softhsm.sh sees OPENSSL_MODULES and names the module in its configuration.
    $exports = & bash -c 'set -e; mods="$(c/eng/setup-pkcs11-provider.sh)"; eval "$mods"; echo "$mods"; c/eng/setup-softhsm.sh "$AZ_IOT_CLIENT_KEY" --keep-key-file'
    if ($LASTEXITCODE -ne 0) { throw "PKCS#11 token provisioning failed ($LASTEXITCODE)." }
    foreach ($line in $exports) {
        if ($line -match "^export ([A-Za-z0-9_]+)='(.*)'$") {
            [System.Environment]::SetEnvironmentVariable($Matches[1], $Matches[2])
        }
    }
    Write-Host "--- OPENSSL_CONF = $env:OPENSSL_CONF"
    Get-Content $env:OPENSSL_CONF | Write-Host

    # The provider must be active from the configuration alone, which -provider pkcs11 would mask.
    $providers = & openssl list -providers 2>&1 | Out-String
    Write-Host "--- providers active from configuration:`n$providers"
    if ($LASTEXITCODE -ne 0) { throw "openssl list -providers failed ($LASTEXITCODE)." }
    if ($providers -notmatch '(?m)^\s+pkcs11\s*$') {
        throw 'The pkcs11 provider is not active from OPENSSL_CONF.'
    }

    $env:AZ_IOT_PAHO_TRACE = 'error'
    $env:AZ_IOT_E2E_LOG_LEVEL = 'DEBUG'
    ctest --test-dir $buildDirectory -R e2e_custody --verbose --no-tests=error --timeout 900 `
        --output-junit "$resultsPrefix-custody.xml"
    if ($LASTEXITCODE -ne 0) {
        Write-Host "##vso[task.logissue type=error]Custody e2e failed ($LASTEXITCODE)."
        $failed = $true
    }
}

if ($failed) { exit 1 }
