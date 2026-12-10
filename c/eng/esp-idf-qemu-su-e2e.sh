#!/usr/bin/env bash
# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.
#
# A software update of the ESP32 software updates sample in QEMU (az_iot_tests_e2e_esp32_su_qemu),
# in two steps around staging the update, which needs the image built first:
#
#   eng/esp-idf-qemu-su-e2e.sh build <target> <work-dir>
#       builds the sample's qemu firmware for <target> twice, with the device's DPS settings and
#       compatibility, trusting the test root keys too: at the sample's version (1.0.0), and at E2E_ESP32_SU_UPDATE_VERSION, whose
#       app image it copies to <work-dir>/update.bin for the offer.
#   eng/esp-idf-qemu-su-e2e.sh run <target> <cert.pem> <key.pem> <work-dir>
#       runs the test on the first build (eng/esp-idf-qemu-test.sh), once the update is offered.
#
# Requires an ESP-IDF environment with QEMU; run also a host C compiler and OpenSSL headers.
# Environment: E2E_ESP32_SU_UPDATE_VERSION; build also E2E_ESP32_DEVICE_ID (the DPS registration
# id), IOT_DPS_ID_SCOPE, optional IOT_DPS_GLOBAL_ENDPOINT, E2E_ESP32_SU_MANUFACTURER and
# E2E_ESP32_SU_MODEL.
set -euo pipefail

usage() {
  echo "usage: $0 build <target> <work-dir> | run <target> <cert.pem> <key.pem> <work-dir>" >&2
  exit 2
}
[ $# -ge 1 ] || usage
: "${E2E_ESP32_SU_UPDATE_VERSION:?}"
here=$(cd "$(dirname "$0")" && pwd)
sample="$(dirname "$here")/samples/software_update/esp32"

case "$1" in
  build)
    [ $# -eq 3 ] || usage
    : "${E2E_ESP32_DEVICE_ID:?}" "${IOT_DPS_ID_SCOPE:?}" "${E2E_ESP32_SU_MANUFACTURER:?}"
    : "${E2E_ESP32_SU_MODEL:?}"
    target=$2
    mkdir -p "$3"
    work=$(cd "$3" && pwd)
    if [ "$E2E_ESP32_SU_UPDATE_VERSION" = 1.0.0 ]; then
      echo "E2E_ESP32_SU_UPDATE_VERSION must differ from the sample's 1.0.0" >&2
      exit 2
    fi
    {
      printf 'CONFIG_SU_DPS_ID_SCOPE="%s"\n' "$IOT_DPS_ID_SCOPE"
      printf 'CONFIG_SU_DPS_REGISTRATION_ID="%s"\n' "$E2E_ESP32_DEVICE_ID"
      if [ -n "${IOT_DPS_GLOBAL_ENDPOINT:-}" ]; then
        printf 'CONFIG_SU_DPS_GLOBAL_ENDPOINT="%s"\n' "$IOT_DPS_GLOBAL_ENDPOINT"
      fi
      printf 'CONFIG_SU_DEVICE_MANUFACTURER="%s"\n' "$E2E_ESP32_SU_MANUFACTURER"
      printf 'CONFIG_SU_DEVICE_MODEL="%s"\n' "$E2E_ESP32_SU_MODEL"
      # As the offer suite: the service may sign with a test root.
      echo 'CONFIG_SU_TRUST_TEST_ROOT_KEYS=y'
    } > "${work}/sdkconfig.e2e"
    SDKCONFIG_EXTRA="${work}/sdkconfig.e2e" bash "${here}/esp-idf-build.sh" \
      "$sample" "$target" qemu "${work}/installed"
    {
      cat "${work}/sdkconfig.e2e"
      printf 'CONFIG_SU_UPDATE_VERSION="%s"\n' "$E2E_ESP32_SU_UPDATE_VERSION"
    } > "${work}/sdkconfig.update"
    SDKCONFIG_EXTRA="${work}/sdkconfig.update" bash "${here}/esp-idf-build.sh" \
      "$sample" "$target" qemu "${work}/update"
    cp "${work}/update/software_update-esp32-${target}-qemu/build/su_esp32.bin" "${work}/update.bin"
    # Only the image is needed: hosted agents are short of disk.
    rm -rf "${work}/update"
    ls -l "${work}/update.bin"
    ;;
  run)
    [ $# -eq 5 ] || usage
    target=$2
    work=$(cd "$5" && pwd)
    exec bash "${here}/esp-idf-qemu-test.sh" \
      "${work}/installed/software_update-esp32-${target}-qemu/build" "$target" "$3" "$4" "$work" \
      az_iot_tests_e2e_esp32_su_qemu
    ;;
  *) usage ;;
esac
