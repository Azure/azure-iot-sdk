# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

SUMMARY = "Azure IoT SDK C library"
DESCRIPTION = "C99 client library for Azure IoT Hub (mqttv3, mqttv5) and DPS: static \
libraries, headers, CMake package and pkg-config files."
SECTION = "libs"

# The library is MIT. It bundles azure-sdk-for-c (MIT) and Eclipse Paho MQTT C
# (EPL-2.0 or EDL-1.0).
LICENSE = "MIT & (EPL-2.0 | EDL-1.0)"
LIC_FILES_CHKSUM = " \
    file://../LICENSE;md5=383e8100f32a37cb8ab324979b03d266 \
    file://deps/azure-sdk-for-c/LICENSE;md5=2fad5f5ca21999718a06030e56ab52c8 \
    file://${WORKDIR}/deps/paho.mqtt.c/epl-v20;md5=d9fc0efef5228704e7f5b37f27192723 \
    file://${WORKDIR}/deps/paho.mqtt.c/edl-v10;md5=3adfcc70f5aeb7a44f3f9b495aa1fbf3 \
"

require azure-iot-sdk-src.inc

# CMake fetches Paho at configure time; Yocto fetches it here instead. Keep the
# revision in step with PAHO_C_TAG (c/adapters/paho/CMakeLists.txt).
# azure-sdk-for-c is vendored in the source tree (c/deps/azure-sdk-for-c).
SRC_URI += " \
    git://github.com/eclipse/paho.mqtt.c.git;protocol=https;nobranch=1;name=paho;destsuffix=deps/paho.mqtt.c \
"
# v1.3.16
SRCREV_paho = "4a939ddb01eea581a32fd6f0adcfee51b91d2601"
SRCREV_FORMAT = "sdk_paho"

S = "${WORKDIR}/git/c"

inherit cmake pkgconfig

DEPENDS = "openssl"

PACKAGECONFIG ??= "paho crypto-openssl certificate-provider-managed"
PACKAGECONFIG[paho] = "-DAZ_IOT_WITH_PAHO=ON,-DAZ_IOT_WITH_PAHO=OFF"
PACKAGECONFIG[crypto-openssl] = "-DAZ_IOT_WITH_CRYPTO_OPENSSL=ON,-DAZ_IOT_WITH_CRYPTO_OPENSSL=OFF"
# mbedTLS 3.6 LTS or 4.1+ (meta-oe).
PACKAGECONFIG[mbedtls] = "-DAZ_IOT_WITH_CRYPTO_MBEDTLS=ON,-DAZ_IOT_WITH_CRYPTO_MBEDTLS=OFF,mbedtls"
PACKAGECONFIG[certificate-provider-managed] = "-DAZ_IOT_WITH_CERT_PROVIDER_MANAGED=ON,-DAZ_IOT_WITH_CERT_PROVIDER_MANAGED=OFF"

EXTRA_OECMAKE = " \
    -DAZ_IOT_INSTALL=ON \
    -DAZ_IOT_BUILD_TESTS=OFF \
    -DAZ_IOT_BUILD_SAMPLES=OFF \
    -DAZ_IOT_WARNINGS_AS_ERRORS=OFF \
    -DFETCHCONTENT_SOURCE_DIR_PAHO_MQTT_C=${WORKDIR}/deps/paho.mqtt.c \
"

# Paho's sources are outside ${S}: keep their build paths out of the output.
DEBUG_PREFIX_MAP:append = " \
    -fmacro-prefix-map=${WORKDIR}/deps=${TARGET_DBGSRC_DIR}/deps \
    -fdebug-prefix-map=${WORKDIR}/deps=${TARGET_DBGSRC_DIR}/deps \
"

# Components the selected PACKAGECONFIG must produce. An adapter whose
# dependency is not found is otherwise skipped by CMake without an error.
AZ_IOT_SDK_COMPONENTS = "core mqttv3 mqttv5 \
    ${@bb.utils.contains('PACKAGECONFIG', 'paho', 'adapter_paho', '', d)} \
    ${@bb.utils.contains('PACKAGECONFIG', 'crypto-openssl', 'crypto_openssl', '', d)} \
    ${@bb.utils.contains('PACKAGECONFIG', 'mbedtls', 'crypto_mbedtls', '', d)} \
    ${@bb.utils.contains('PACKAGECONFIG', 'certificate-provider-managed', 'certificate_provider_managed', '', d)} \
"

do_install:append() {
    for c in ${AZ_IOT_SDK_COMPONENTS}; do
        if [ ! -f ${D}${libdir}/pkgconfig/azure-iot-sdk-$c.pc ]; then
            bbfatal "azure-iot-sdk component '$c' was not built"
        fi
    done
}

# Static libraries only: the runtime package is empty, and the libraries,
# headers, CMake package and .pc files go to -staticdev and -dev.
ALLOW_EMPTY:${PN} = "1"
# Static consumers link these too; pkg-config Requires.private is not scanned.
RDEPENDS:${PN}-dev += "openssl-dev ${@bb.utils.contains('PACKAGECONFIG', 'mbedtls', 'mbedtls-dev', '', d)}"
