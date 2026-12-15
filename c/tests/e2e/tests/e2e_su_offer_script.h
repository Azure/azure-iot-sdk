// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */

/**
 * @file e2e_su_offer_script.h
 * @brief Service-side steps of a software updates offer, for a test that drives a device: runs
 *        tests/e2e/scripts/su-e2e-offer.ps1 with pwsh (PATH), which needs the Azure CLI logged in
 *        and the AZ_IOT_E2E_SU_* service configuration of tests/e2e/scripts/SuE2E.psm1.
 */

#ifndef E2E_SU_OFFER_SCRIPT_H
#define E2E_SU_OFFER_SCRIPT_H

#include <stdbool.h>

/** @brief Called about every 50 ms while the script runs, with its context. */
typedef void (*e2e_su_offer_script_pump)(void* context);

/**
 * @brief Runs su-e2e-offer.ps1 -Action @p action, its output echoed, for at most @p timeout_s.
 *
 * @param[in] action          StageRegular, Check or RemoveRegular.
 * @param[in] scenario        -Scenario, a SuE2E.psm1 scenario; NULL to omit.
 * @param[in] registration_id -RegistrationId, the device's; NULL to omit.
 * @param[in] offer_path      -OfferPath, the regular-route offer's record; NULL to omit.
 * @param[in] timeout_s       Longest run; the script is stopped after it.
 * @param[in] pump            Keeps the caller's clients going meanwhile; may be NULL.
 * @param[in] context         Passed to @p pump.
 * @return true when the script exited with 0.
 */
bool e2e_su_offer_script_run(
    const char* action,
    const char* scenario,
    const char* registration_id,
    const char* offer_path,
    int timeout_s,
    e2e_su_offer_script_pump pump,
    void* context);

#endif /* E2E_SU_OFFER_SCRIPT_H */
