// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license
// information.

/* SPDX-License-Identifier: MIT */
/* The firmware's own software update id. This is what the device reports as its
 * installedUpdateId; its version is also what an offered update is compared with.
 *
 * Raise the version (SU_UPDATE_VERSION in menuconfig) for each update image, and import the
 * image under the same version, so the device reports what it runs. */
#ifndef SU_VERSION_H
#define SU_VERSION_H

#include "sdkconfig.h"

#define SU_UPDATE_PROVIDER "Contoso"
#define SU_UPDATE_NAME "ESP32-SU"
#define SU_UPDATE_VERSION CONFIG_SU_UPDATE_VERSION

#endif /* SU_VERSION_H */
