# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

$ErrorActionPreference = 'Stop'
$certificateDirectory = $null
$exitCode = 0
try {
    & (Join-Path $PSScriptRoot 'import-test-config.ps1')

    $env:AZ_IOT_DPS_ID_SCOPE = $env:IOT_DPS_ID_SCOPE
    if ($env:IOT_DPS_GLOBAL_ENDPOINT) { $env:AZ_IOT_DPS_GLOBAL_ENDPOINT = $env:IOT_DPS_GLOBAL_ENDPOINT }
    $testArguments = @('--no-build', '--logger', 'trx')
    # Each project gets its own results directory so the pipeline can publish them as separately named runs.
    $projects = [ordered]@{
        integration = './dotnet/tests/Microsoft.Azure.Iot.Device.IntegrationTests/Microsoft.Azure.Iot.Device.IntegrationTests.csproj'
    }
    # A test that runs longer than the hang timeout aborts the run instead of the job timeout.
    # The console lists every finished test, and the blame sequence file and mini dumps land in
    # the published raw test results, so the hung test and its thread stacks can be identified.
    # The timer also runs before the first test, while IntegrationTestAssemblyFixture gets the
    # service token and, when enabled, warms up DPS.
    $hangDiagnosticArguments = @('--logger', 'console;verbosity=normal', '--blame-hang-dump-type', 'mini')

    switch ($env:E2E_SUITE) {
        'standard' {
            $projects['unit'] = './dotnet/tests/Microsoft.Azure.Iot.Device.UnitTests/Microsoft.Azure.Iot.Device.UnitTests.csproj'
            # Wait for DPS to assign devices promptly before the tests start; see IntegrationTestAssemblyFixture.
            $env:E2E_WARM_UP_DPS = 'true'
            $filter = 'Category!=CertificateManagement&Category!=Longhaul&Hub!=MQTTv5'
            # The shared hub is linked to Azure Device Registry, where DPS fails (409000) to register a
            # device again after its hub identity is deleted. Provisioned (unlinked) environments run them.
            if ($env:E2E_SHARED_ENVIRONMENT -eq 'true') { $filter += '&Category!=ReprovisioningAfterHubDeviceDeletion' }
            $testArguments += @('--filter', $filter)
            # Up to a minute for the token, five for the warm-up and its last round must fit before the first test.
            $testArguments += $hangDiagnosticArguments + @('--blame-hang-timeout', '10m')
            $testArguments += @('--collect', 'XPlat Code Coverage', '--', 'xunit.parallelizeAssembly=true', 'xUnit.DiagnosticMessages=true')
        }
        'csr' {
            $index = $env:DEVICE_INDEX
            # Each job uses its own bootstrap identity, suffixed with its index. Provisioned configurations
            # also alias identity 0 unsuffixed; the jobs must not share it, as each deletes its hub device.
            foreach ($name in @('IOT_DPS_GROUP_X509_REGISTRATION_ID', 'IOT_DPS_GROUP_X509_CERTIFICATE', 'IOT_DPS_GROUP_X509_KEY')) {
                $indexedValue = [Environment]::GetEnvironmentVariable("${name}_$index")
                if ($indexedValue) { [Environment]::SetEnvironmentVariable($name, $indexedValue) }
            }
            $registration = [Environment]::GetEnvironmentVariable("IOT_DPS_INDIVIDUAL_REGISTRATION_ID_$index")
            $certificate = [Environment]::GetEnvironmentVariable("IOT_DPS_INDIVIDUAL_X509_CERTIFICATE_$index")
            $privateKey = [Environment]::GetEnvironmentVariable("IOT_DPS_INDIVIDUAL_X509_KEY_$index")
            if (-not $registration -or -not $certificate -or -not $privateKey) {
                $registration = $env:IOT_DPS_INDIVIDUAL_REGISTRATION_ID
                $certificate = $env:IOT_DPS_INDIVIDUAL_X509_CERTIFICATE
                $privateKey = $env:IOT_DPS_INDIVIDUAL_X509_KEY
            }
            foreach ($name in @('IOT_DPS_GROUP_X509_REGISTRATION_ID', 'IOT_DPS_GROUP_X509_CERTIFICATE',
                    'IOT_DPS_GROUP_X509_KEY', 'IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY')) {
                if (-not [Environment]::GetEnvironmentVariable($name)) { throw "Missing $name in test configuration." }
            }
            # The provisioned environment's individual enrollment; the shared one has none.
            if ($registration -and $certificate -and $privateKey) {
                $certificateDirectory = Join-Path $env:AGENT_TEMPDIRECTORY ([Guid]::NewGuid().ToString('N'))
                New-Item -ItemType Directory $certificateDirectory | Out-Null
                $env:AZ_IOT_DPS_REGISTRATION_ID = $registration
                $env:AZ_IOT_CLIENT_CERT = Join-Path $certificateDirectory 'device-cert.pem'
                $env:AZ_IOT_CLIENT_KEY = Join-Path $certificateDirectory 'device-key.pem'
                $env:AZ_IOT_TRUSTED_CA = Join-Path $certificateDirectory 'trusted-ca.pem'
                [IO.File]::WriteAllBytes($env:AZ_IOT_CLIENT_CERT, [Convert]::FromBase64String($certificate))
                [IO.File]::WriteAllBytes($env:AZ_IOT_CLIENT_KEY, [Convert]::FromBase64String($privateKey))
                if ($IsLinux) {
                    Copy-Item '/etc/ssl/certs/ca-certificates.crt' $env:AZ_IOT_TRUSTED_CA
                }
                else {
                    $bundle = [Text.StringBuilder]::new()
                    foreach ($location in @('LocalMachine', 'CurrentUser')) {
                        $store = [Security.Cryptography.X509Certificates.X509Store]::new('Root', $location)
                        try {
                            $store.Open('ReadOnly')
                            foreach ($cert in $store.Certificates) { [void]$bundle.AppendLine($cert.ExportCertificatePem()) }
                        }
                        finally { $store.Close() }
                    }
                    [IO.File]::WriteAllText($env:AZ_IOT_TRUSTED_CA, $bundle.ToString())
                }
            }
            $testArguments += @('--filter', 'Category=CertificateManagement&Hub!=MQTTv5')
            $testArguments += $hangDiagnosticArguments + @('--blame-hang-timeout', '5m')
            $testArguments += @('--collect', 'XPlat Code Coverage', '--', 'xunit.parallelizeAssembly=true')
        }
        'longhaul' {
            # LONGHAUL_SCENARIO: a LonghaulScenario trait value; *MQTTv5Hub scenarios use the *_MQTTV5 configuration.
            $scenario = $env:LONGHAUL_SCENARIO
            if (-not $scenario) { throw 'Missing LONGHAUL_SCENARIO.' }
            $suffix = if ($scenario -like '*MQTTv5Hub') { '_MQTTV5' } else { '' }
            foreach ($name in @('IOTHUB_HOSTNAME', 'IOT_DPS_ID_SCOPE')) {
                if (-not [Environment]::GetEnvironmentVariable("$name$suffix")) { throw "Missing $name$suffix in test configuration." }
            }
            # A DPS without shared access keys has its service host name in place of a connection string.
            if (-not [Environment]::GetEnvironmentVariable("IOT_DPS_SERVICE_HOSTNAME$suffix") -and
                -not [Environment]::GetEnvironmentVariable("IOT_DPS_CONNECTION_STRING$suffix")) {
                throw "Missing IOT_DPS_SERVICE_HOSTNAME$suffix or IOT_DPS_CONNECTION_STRING$suffix in test configuration."
            }
            # The longhaul device is provisioned once; a stalled assignment fails the whole run. The warm-up
            # registers devices on the MQTTv3 hub's DPS only.
            if (-not $suffix) { $env:E2E_WARM_UP_DPS = 'true' }
            $env:LONGHAUL_OUTPUT_DIRECTORY = Join-Path $env:BUILD_SOURCESDIRECTORY 'longhaul-results'
            New-Item -ItemType Directory -Force $env:LONGHAUL_OUTPUT_DIRECTORY | Out-Null
            # The client's own traces, to diagnose a stall the analysis only shows as failing operations.
            $env:E2E_CLIENT_TRACE_FILE = Join-Path $env:LONGHAUL_OUTPUT_DIRECTORY "$scenario-client-trace.log"
            $testArguments += @('--filter', "Category=Longhaul&LonghaulScenario=$scenario")
            $testArguments += @('--logger', 'console;verbosity=normal', '--', 'xUnit.DiagnosticMessages=true')
        }
        default { throw 'Unknown test suite.' }
    }

    foreach ($entry in $projects.GetEnumerator()) {
        $resultsDirectory = Join-Path $env:COMMON_TESTRESULTSDIRECTORY $entry.Key
        & dotnet test $entry.Value --results-directory $resultsDirectory @testArguments
        if ($LASTEXITCODE -ne 0) { $exitCode = $LASTEXITCODE }
    }
    if ($exitCode -eq 0 -and $env:E2E_SUITE -eq 'longhaul' -and
        -not (Test-Path (Join-Path $env:LONGHAUL_OUTPUT_DIRECTORY "$scenario.json"))) {
        throw 'Longhaul produced no report; the test may have been skipped or the filter matched no tests.'
    }
}
finally {
    if ($certificateDirectory) {
        Remove-Item (Join-Path $certificateDirectory 'device-cert.pem') -Force -ErrorAction SilentlyContinue
        Remove-Item (Join-Path $certificateDirectory 'device-key.pem') -Force -ErrorAction SilentlyContinue
        Remove-Item (Join-Path $certificateDirectory 'trusted-ca.pem') -Force -ErrorAction SilentlyContinue
        Remove-Item $certificateDirectory -Force -ErrorAction SilentlyContinue
    }
}
exit $exitCode
