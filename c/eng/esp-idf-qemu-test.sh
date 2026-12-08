#!/usr/bin/env bash
# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.
#
# Runs one ESP32 QEMU e2e test (tests/e2e, AZ_IOT_BUILD_E2E_ESP32_QEMU) on an ESP-IDF build: writes
# the device identity for it (eng/esp-idf-qemu-identity.sh), sets E2E_ESP32_QEMU_COMMAND to boot it
# with that identity (eng/esp-idf-qemu.sh --run), then builds and runs the test. Requires an
# ESP-IDF environment with QEMU, a host C compiler and OpenSSL headers.
#
#   eng/esp-idf-qemu-test.sh <build-dir> <target> <cert.pem> <key.pem> <work-dir> <test>
#
# The test reads its other settings from the environment.
set -euo pipefail

if [ $# -ne 6 ]; then
  echo "usage: $0 <build-dir> <target> <cert.pem> <key.pem> <work-dir> <test>" >&2
  exit 2
fi
build=$(cd "$1" && pwd)
target=$2
cert=$3
key=$4
mkdir -p "$5"
work=$(cd "$5" && pwd)
test=$6
here=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$here")

bash "${here}/esp-idf-qemu-identity.sh" "$build" "$target" "$cert" "$key" "${work}/identity"
efuse=
if [ -f "${work}/identity/qemu_efuse.bin" ]; then
  efuse="QEMU_EFUSE=qemu_efuse.bin "
fi
# From the identity directory: QEMU_FLASH_EXTRA is split on whitespace, so its file is passed
# relative, which keeps a work directory with spaces working.
export E2E_ESP32_QEMU_COMMAND="cd '${work}/identity' && QEMU_FLASH_EXTRA='0xd000 esp_secure_cert.bin' \
${efuse}bash '${here}/esp-idf-qemu.sh' '${build}' ${target} --run"

tests="${work}/tests"
cmake -S "$root" -B "$tests" -G Ninja -DCMAKE_C_COMPILER=gcc -DCMAKE_BUILD_TYPE=Debug \
  -DAZ_IOT_BUILD_TESTS=ON -DAZ_IOT_BUILD_SAMPLES=OFF -DAZ_IOT_WITH_PAHO=OFF \
  -DAZ_IOT_WITH_AZ_MQTT=ON -DAZ_IOT_BUILD_E2E=ON -DAZ_IOT_BUILD_E2E_ESP32_QEMU=ON > /dev/null
cmake --build "$tests" --target "$test" > "${work}/tests-build.log" 2>&1 \
  || { tail -n 60 "${work}/tests-build.log"; exit 1; }
ctest --test-dir "$tests" -R "^${test}\$" --output-on-failure --no-tests=error
