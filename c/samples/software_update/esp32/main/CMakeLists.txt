# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

set(su_sample_sources "app_main.c")
set(su_sample_include_dirs ".")
# e2e tests only (SU_TRUST_TEST_ROOT_KEYS): the Device Update test root keys.
if(CONFIG_SU_TRUST_TEST_ROOT_KEYS)
    list(APPEND su_sample_sources "${CMAKE_CURRENT_LIST_DIR}/../../../../tests/e2e/tests/e2e_su_test_roots.c")
    list(APPEND su_sample_include_dirs "${CMAKE_CURRENT_LIST_DIR}/../../../../tests/e2e/tests")
endif()

idf_component_register(
    SRCS
        ${su_sample_sources}
    INCLUDE_DIRS
        ${su_sample_include_dirs}
    EMBED_TXTFILES
        "certs/trusted_ca.pem"
    REQUIRES
        azure-iot-sdk                      # SDK (core, mqttv3, mqttv5, software updates)
        azure-iot-sdk-crypto-mbedtls       # crypto backend
        azure-iot-sdk-software-update-ota  # OTA platform hooks
        azure-iot-sdk-az-mqtt              # MQTT adapter
        azure-iot-sdk-certificate-provider-esp-secure-cert  # device identity
        nvs_flash                          # Wi-Fi, update check route
        esp_netif
        esp_event
        protocol_examples_common           # example_connect(): Wi-Fi, or Ethernet in QEMU
)
