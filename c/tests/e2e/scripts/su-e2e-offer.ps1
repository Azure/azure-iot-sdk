# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

#Requires -Version 7.0

<#
.SYNOPSIS
    One service-side step of a software updates offer, for a test that drives a device
    (tests/e2e_su_offer_test.c, tests/e2e_samples_test.c through e2e_su_offer_script.c).

.DESCRIPTION
    StageRegular   offers -Scenario's regular-route update to the registered device
                   -RegistrationId (New-SuE2ERegularOffer), recorded in -OfferPath.
    Check          fails unless the service recorded -Scenario's expected result for the
                   device (Test-SuE2EOffer); -OfferPath for a regular-route scenario.
    RemoveRegular  deletes what StageRegular recorded in -OfferPath (Remove-SuE2ERegularOffer).

    -StatePath (default AZ_IOT_E2E_SU_OFFERS_STATE) is the offers state New-SuE2EOffers wrote.
    The service configuration and Azure CLI login are SuE2E.psm1's.
#>
param(
    [Parameter(Mandatory)][ValidateSet('StageRegular', 'Check', 'RemoveRegular')][string]$Action,
    [string]$Scenario,
    [string]$RegistrationId,
    [string]$OfferPath,
    [string]$StatePath = $env:AZ_IOT_E2E_SU_OFFERS_STATE
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Import-Module (Join-Path $PSScriptRoot 'SuE2E.psm1')

function Assert-Argument([string]$Name, [string]$Value) {
    if (-not $Value) { throw "$Action needs -$Name." }
}

switch ($Action) {
    'StageRegular' {
        'Scenario', 'RegistrationId', 'OfferPath', 'StatePath' | ForEach-Object { Assert-Argument $_ (Get-Variable $_ -ValueOnly) }
        New-SuE2ERegularOffer -StatePath $StatePath -Scenario $Scenario -RegistrationId $RegistrationId -OfferPath $OfferPath
    }
    'Check' {
        'Scenario', 'RegistrationId', 'StatePath' | ForEach-Object { Assert-Argument $_ (Get-Variable $_ -ValueOnly) }
        if (-not (Test-SuE2EOffer -StatePath $StatePath -Scenario $Scenario -RegistrationId $RegistrationId -OfferPath $OfferPath)) {
            throw "Unexpected job result for $Scenario on $RegistrationId."
        }
    }
    'RemoveRegular' {
        Assert-Argument 'OfferPath' $OfferPath
        Remove-SuE2ERegularOffer -OfferPath $OfferPath
    }
}
