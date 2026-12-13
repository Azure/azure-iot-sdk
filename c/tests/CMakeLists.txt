# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

# cmocka unit-test framework, the one azure-sdk-for-c uses. Fetched via FetchContent
# (no vcpkg dependency).
include(FetchContent)

# cmocka's signed release tarball from cmocka.org, pinned by hash; keep it in
# c/cgmanifest.json. Not the git repository: its GitLab home is blocked by the
# network isolation of the official Azure Pipelines build, and its older host,
# git.cryptomilk.org, has failed clones since 2026-08-05.
# Debian's copy of the same tarball (same hash) is tried when cmocka.org fails;
# CMake tries the URLs of the list in order.
# Overridable, so a mirror or a local copy (file://) can be substituted:
#   cmake -DCMOCKA_URL=<url>[;<url>...] ...
set(CMOCKA_URL
    "https://cmocka.org/files/1.1/cmocka-1.1.7.tar.xz;https://deb.debian.org/debian/pool/main/c/cmocka/cmocka_1.1.7.orig.tar.xz"
    CACHE STRING "cmocka release tarball URLs, tried in order")
set(CMOCKA_SHA256 "810570eb0b8d64804331f82b29ff47c790ce9cd6b163e98d47a4807047ecad82" CACHE STRING "SHA-256 of CMOCKA_URL")
# Extracted files get the extraction time, so a changed URL rebuilds cmocka.
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

# cmocka's single `cmocka` target follows BUILD_SHARED_LIBS. Force static here so
# downstream test exes don't need a runtime DLL on Windows. Restore afterward
# so we don't impose this on the rest of the project.
set(_sdk_save_bsl ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)
set(WITH_CMOCKERY_SUPPORT OFF CACHE BOOL "" FORCE)
set(WITH_EXAMPLES         OFF CACHE BOOL "" FORCE)
set(UNIT_TESTING          OFF CACHE BOOL "" FORCE)
set(PICKY_DEVELOPER       OFF CACHE BOOL "" FORCE)

# Suppress deprecation warnings from cmocka's old cmake_minimum_required().
set(_sdk_save_warn_deprecated ${CMAKE_WARN_DEPRECATED})
set(CMAKE_WARN_DEPRECATED OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    cmocka
    URL            ${CMOCKA_URL}
    URL_HASH       SHA256=${CMOCKA_SHA256}
    PATCH_COMMAND  ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/patch_cmocka_symlink.cmake
)
FetchContent_MakeAvailable(cmocka)
# Test-only: keep cmocka's install rules out of the SDK's install.
set_property(DIRECTORY "${cmocka_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)

# Restore settings.
set(CMAKE_WARN_DEPRECATED ${_sdk_save_warn_deprecated} CACHE BOOL "" FORCE)
unset(_sdk_save_warn_deprecated)

set(BUILD_SHARED_LIBS ${_sdk_save_bsl} CACHE BOOL "Build shared libraries" FORCE)
unset(_sdk_save_bsl)

if(TARGET cmocka)
    # cmocka.c needs gnu99 (sigjmp_buf, strdup); without this, the SDK's
    # CMAKE_C_EXTENSIONS OFF makes some CMake versions add -std=c99 after it.
    set_property(TARGET cmocka PROPERTY C_EXTENSIONS ON)
    if(MSVC)
        set_property(TARGET cmocka PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    else()
        # SYSTEM-include only on non-MSVC so our -Werror doesn't flag cmocka.h.
        get_target_property(_cmocka_inc cmocka INTERFACE_INCLUDE_DIRECTORIES)
        if(_cmocka_inc)
            set_target_properties(cmocka PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "")
            target_include_directories(cmocka SYSTEM INTERFACE ${_cmocka_inc})
        endif()
    endif()
endif()

# Helper to register a cmocka-based test executable.
#
# Pass NO_CTEST anywhere in the argument list to build the executable without
# registering it with CTest. That is how a suite opts out of a platform it
# cannot run on: the file still compiles, so the platform's compiler keeps
# checking it, but CTest has no test to run. The alternative -- registering it
# and having it report a skip at run time -- hides the fact that it stopped
# running.
function(az_iot_add_cmocka_test name)
    set(sources "${ARGN}")
    set(register TRUE)
    if("NO_CTEST" IN_LIST sources)
        list(REMOVE_ITEM sources NO_CTEST)
        set(register FALSE)
    endif()
    # RACE: the test starts threads. Labelled "race" so CI runs it under
    # helgrind and DRD (eng/run-race-detectors.sh).
    set(race FALSE)
    if("RACE" IN_LIST sources)
        list(REMOVE_ITEM sources RACE)
        set(race TRUE)
    endif()
    add_executable(${name} ${sources})
    target_link_libraries(${name} PRIVATE az_iot_core cmocka)
    az_iot_apply_warnings(${name})
    if(register)
        add_test(NAME ${name} COMMAND ${name})
        if(race)
            set_tests_properties(${name} PROPERTIES LABELS race)
        endif()
    endif()
    # If cmocka built as a shared lib (e.g. on Windows when something forced
    # BUILD_SHARED_LIBS=ON), copy the DLL next to the test exe.
    if(WIN32 AND TARGET cmocka)
        get_target_property(_cmocka_type cmocka TYPE)
        if(_cmocka_type STREQUAL "SHARED_LIBRARY")
            add_custom_command(TARGET ${name} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:cmocka> $<TARGET_FILE_DIR:${name}>
                VERBATIM)
        endif()
    endif()
endfunction()

# Test-support library: in-memory mqtt_iface mock used by multiple test exes.
add_library(az_iot_test_support STATIC
    support/mock_mqtt_iface.c
    support/test_provider.c
)
target_include_directories(az_iot_test_support PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(az_iot_test_support PUBLIC az_iot_core)
# The mock adapter checks az_iot_mqtt_limits as the real adapters do (internal/mqtt_limits.h).
target_include_directories(az_iot_test_support PRIVATE ${PROJECT_SOURCE_DIR}/src/core)
az_iot_apply_warnings(az_iot_test_support)

az_iot_add_cmocka_test(az_iot_tests_smoke unit/smoke_test.c)
target_include_directories(az_iot_tests_smoke PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
target_link_libraries(az_iot_tests_smoke PRIVATE az_iot_test_support)
az_iot_add_cmocka_test(az_iot_tests_mqtt_iface_contract unit/mqtt_iface_contract_test.c)
target_link_libraries(az_iot_tests_mqtt_iface_contract PRIVATE az_iot_test_support)
az_iot_add_cmocka_test(az_iot_tests_connection_client_workspace unit/connection_client_workspace_test.c)
target_link_libraries(az_iot_tests_connection_client_workspace
    PRIVATE az_iot_test_support az_iot_mqttv3 az_iot_mqttv5)
# MQTT clients built in an application workspace (opts.mqtt_adapter).
az_iot_add_cmocka_test(az_iot_tests_connection_client_mqtt_adapter
    unit/connection_client_mqtt_adapter_test.c)
target_link_libraries(az_iot_tests_connection_client_mqtt_adapter PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_connection_client_mqtt_adapter PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
# Default limits: built in, a user's definition, and a config file, resolved as documented.
foreach(_case DEFAULT OVERRIDE CONFIG_FILE)
    set(_t az_iot_tests_connection_client_config_${_case})
    add_executable(${_t} unit/connection_client_config_test.c)
    target_include_directories(${_t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
    target_link_libraries(${_t} PRIVATE az_iot_core)
    target_compile_definitions(${_t} PRIVATE AZ_IOT_CONNECTION_CLIENT_CONFIG_TEST_${_case})
    az_iot_apply_warnings(${_t})
    add_test(NAME ${_t} COMMAND ${_t})
endforeach()
unset(_case)
unset(_t)
az_iot_add_cmocka_test(az_iot_tests_connection_client unit/connection_client_test.c)
target_link_libraries(az_iot_tests_connection_client PRIVATE az_iot_test_support)
# connection_client_test pulls internal headers (retry_policy.h, connection_client_internal.h)
# to drive RNG seeding and time helpers deterministically.
target_include_directories(az_iot_tests_connection_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_connection_lifecycle unit/connection_lifecycle_test.c)
target_link_libraries(az_iot_tests_connection_lifecycle PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_connection_lifecycle PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_connection_reconnect unit/connection_reconnect_test.c)
target_link_libraries(az_iot_tests_connection_reconnect PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_connection_reconnect PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
# The persistent-subscription registry across Session Present, drops and withdrawals.
az_iot_add_cmocka_test(
    az_iot_tests_connection_subscription_registry unit/connection_subscription_registry_test.c)
target_link_libraries(az_iot_tests_connection_subscription_registry PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_connection_subscription_registry PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
# Recovery after the hub refuses the identity (opts.identity_recovery).
az_iot_add_cmocka_test(az_iot_tests_connection_identity_recovery
    unit/connection_identity_recovery_test.c)
target_link_libraries(az_iot_tests_connection_identity_recovery PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_connection_identity_recovery PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_env unit/env_test.c)
target_include_directories(az_iot_tests_env PRIVATE ${PROJECT_SOURCE_DIR}/src/core)
if(UNIX)
    # setenv()/unsetenv() are POSIX, not C99.
    target_compile_definitions(az_iot_tests_env PRIVATE _POSIX_C_SOURCE=200809L)
endif()
az_iot_add_cmocka_test(az_iot_tests_connection_dps unit/connection_dps_test.c)
target_link_libraries(az_iot_tests_connection_dps PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_connection_dps PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
if(UNIX)
    target_compile_definitions(az_iot_tests_connection_dps PRIVATE _POSIX_C_SOURCE=200809L)
endif()
# Custom DPS registration payload: the request body it produces (alone and
# alongside a CSR) and the payload the assignment returns.
az_iot_add_cmocka_test(az_iot_tests_connection_dps_payload unit/connection_dps_payload_test.c)
target_link_libraries(az_iot_tests_connection_dps_payload PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_connection_dps_payload PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_retry_policy unit/retry_policy_test.c)
target_include_directories(az_iot_tests_retry_policy PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_defensive_timeout unit/defensive_timeout_test.c)
target_include_directories(az_iot_tests_defensive_timeout PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_deadline unit/deadline_test.c)
target_include_directories(az_iot_tests_deadline PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_delivery_tracker unit/delivery_tracker_test.c)
target_link_libraries(az_iot_tests_delivery_tracker PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_delivery_tracker PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_span_writer unit/span_writer_test.c)
target_include_directories(az_iot_tests_span_writer PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_base64 unit/base64_test.c)
target_include_directories(az_iot_tests_base64 PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_json_string unit/json_string_test.c)
target_include_directories(az_iot_tests_json_string PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_log unit/log_test.c)
# support/test_shard.h: AZ_IOT_TEST_SHARD parsing and test selection.
az_iot_add_cmocka_test(az_iot_tests_test_shard unit/test_shard_test.c)
target_include_directories(az_iot_tests_test_shard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(UNIX)
    # setenv()/unsetenv() are POSIX, not C99.
    target_compile_definitions(az_iot_tests_test_shard PRIVATE _POSIX_C_SOURCE=200809L)
endif()
# support/e2e_process.h: a child process for the e2e suites that drive a program (e2e/). Here,
# not in e2e/, so every build compiles it and runs its test, which needs no Azure resources.
add_library(az_iot_e2e_process STATIC support/e2e_process.c)
target_include_directories(az_iot_e2e_process PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
az_iot_apply_warnings(az_iot_e2e_process)
add_executable(az_iot_tests_e2e_process_child unit/e2e_process_test_child.c)
target_include_directories(az_iot_tests_e2e_process_child PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
az_iot_apply_warnings(az_iot_tests_e2e_process_child)
az_iot_add_cmocka_test(az_iot_tests_e2e_process unit/e2e_process_test.c)
target_link_libraries(az_iot_tests_e2e_process PRIVATE az_iot_e2e_process)
target_compile_definitions(az_iot_tests_e2e_process PRIVATE
    "AZ_IOT_E2E_PROCESS_TEST_CHILD=\"$<TARGET_FILE:az_iot_tests_e2e_process_child>\"")
add_dependencies(az_iot_tests_e2e_process az_iot_tests_e2e_process_child)
# e2e/service/e2e_dps_enrollment.h: the enrollment a 409 on a resent DPS enrollment PUT accepts.
# Here, not in e2e/, so every build runs its test, which needs no network.
az_iot_add_cmocka_test(az_iot_tests_e2e_dps_enrollment unit/e2e_dps_enrollment_test.c
    e2e/service/e2e_dps_enrollment.c e2e/service/e2e_json.c)
target_include_directories(az_iot_tests_e2e_dps_enrollment PRIVATE e2e/service)
# Concurrent writers and rotation in the file sink, which documents itself as
# thread-safe. RACE: also run under helgrind and DRD.
az_iot_add_cmocka_test(az_iot_tests_log_file_race RACE unit/log_file_race_test.c)
if(UNIX)
    target_link_libraries(az_iot_tests_log_file_race PRIVATE pthread)
endif()
# Diagnostic surface: the *_to_string helpers, version string, default
# reconnection policy and the built-in stderr sink. Pulls internal headers for
# the role/flavor helpers and the CSR request-id generator, which are internal
# but still shipped code that nothing was exercising.
az_iot_add_cmocka_test(az_iot_tests_diagnostics unit/diagnostics_test.c)
target_include_directories(az_iot_tests_diagnostics PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_dispatch unit/dispatch_test.c)
target_include_directories(az_iot_tests_dispatch PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(
    az_iot_tests_mqttv3_telemetry_client unit/mqttv3_telemetry_client_test.c)
target_link_libraries(
    az_iot_tests_mqttv3_telemetry_client PRIVATE az_iot_test_support az_iot_mqttv3)
az_iot_add_cmocka_test(
    az_iot_tests_mqttv5_telemetry_client unit/mqttv5_telemetry_client_test.c)
target_link_libraries(
    az_iot_tests_mqttv5_telemetry_client PRIVATE az_iot_test_support az_iot_mqttv5)
az_iot_add_cmocka_test(
    az_iot_tests_mqttv5_custom_topic_client unit/mqttv5_custom_topic_client_test.c)
target_link_libraries(
    az_iot_tests_mqttv5_custom_topic_client PRIVATE az_iot_test_support az_iot_mqttv5)
# connection_test_harness.h includes internal headers.
target_include_directories(az_iot_tests_mqttv5_custom_topic_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_mqttv3_c2d_client unit/mqttv3_c2d_client_test.c)
target_link_libraries(az_iot_tests_mqttv3_c2d_client PRIVATE az_iot_test_support az_iot_mqttv3)
target_include_directories(az_iot_tests_mqttv3_c2d_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_mqttv3_direct_method_client unit/mqttv3_direct_method_client_test.c)
target_link_libraries(az_iot_tests_mqttv3_direct_method_client PRIVATE az_iot_test_support az_iot_mqttv3)
target_include_directories(az_iot_tests_mqttv3_direct_method_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
if(UNIX)
    # The slot-reclaim deadline is only observable once a real second has
    # passed, so the suite calls nanosleep().
    target_compile_definitions(az_iot_tests_mqttv3_direct_method_client PRIVATE
        _POSIX_C_SOURCE=200809L)
endif()
# The whole suite again, against the library, at a run-time limit of one in-flight
# invocation (limits.max_in_flight_invocations = 1): proves no test or loop assumes two.
az_iot_add_cmocka_test(az_iot_tests_mqttv3_direct_method_client_tuned
    unit/mqttv3_direct_method_client_test.c)
target_link_libraries(az_iot_tests_mqttv3_direct_method_client_tuned PRIVATE az_iot_test_support az_iot_mqttv3)
target_include_directories(az_iot_tests_mqttv3_direct_method_client_tuned PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
target_compile_definitions(az_iot_tests_mqttv3_direct_method_client_tuned PRIVATE
    TEST_MAX_IN_FLIGHT_INVOCATIONS=1)
if(UNIX)
    target_compile_definitions(az_iot_tests_mqttv3_direct_method_client_tuned PRIVATE
        _POSIX_C_SOURCE=200809L)
endif()
az_iot_add_cmocka_test(az_iot_tests_mqttv5_direct_method_client unit/mqttv5_direct_method_client_test.c)
target_link_libraries(az_iot_tests_mqttv5_direct_method_client PRIVATE az_iot_test_support az_iot_mqttv5)
target_include_directories(az_iot_tests_mqttv5_direct_method_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
if(UNIX)
    # Two MQTTv5 direct-method budgets are only observable once a real second has
    # passed, so the suite calls nanosleep().
    target_compile_definitions(az_iot_tests_mqttv5_direct_method_client PRIVATE
        _POSIX_C_SOURCE=200809L)
endif()
# The whole suite again, against the library, at run-time limits of one concurrent invocation
# and four queued notices: proves the limits reach every pool, loop and admission check, and
# catches anyone reintroducing a hardcoded bound.
az_iot_add_cmocka_test(az_iot_tests_mqttv5_direct_method_client_tuned
    unit/mqttv5_direct_method_client_test.c)
target_link_libraries(az_iot_tests_mqttv5_direct_method_client_tuned PRIVATE az_iot_test_support az_iot_mqttv5)
target_include_directories(az_iot_tests_mqttv5_direct_method_client_tuned PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
target_compile_definitions(az_iot_tests_mqttv5_direct_method_client_tuned PRIVATE
    TEST_MAX_CONCURRENT_INVOCATIONS=1
    TEST_MAX_QUEUED_NOTICES=4)
if(UNIX)
    target_compile_definitions(az_iot_tests_mqttv5_direct_method_client_tuned PRIVATE
        _POSIX_C_SOURCE=200809L)
endif()
# The MQTTv5 direct-method protobuf codec is hand-rolled, so its wire format is
# pinned here against bytes taken from the .proto rather than from itself.
az_iot_add_cmocka_test(
    az_iot_tests_mqttv5_direct_method_codec unit/mqttv5_direct_method_codec_test.c)
target_link_libraries(az_iot_tests_mqttv5_direct_method_codec PRIVATE az_iot_test_support az_iot_mqttv5)
target_include_directories(az_iot_tests_mqttv5_direct_method_codec PRIVATE
    ${PROJECT_SOURCE_DIR}/src/mqttv5)
# The shared proto3 codec, pinned against bytes taken from the protobuf spec
# rather than from itself. The twin and presence clients only exercise the paths
# their own protocols take, so the boundaries are covered here.
az_iot_add_cmocka_test(az_iot_tests_proto3 unit/proto3_test.c)
target_link_libraries(az_iot_tests_proto3 PRIVATE az_iot_test_support az_iot_core)
target_include_directories(az_iot_tests_proto3 PRIVATE ${PROJECT_SOURCE_DIR}/src/core)

az_iot_add_cmocka_test(az_iot_tests_mqttv3_twin_client unit/mqttv3_twin_client_test.c)
target_link_libraries(az_iot_tests_mqttv3_twin_client PRIVATE az_iot_test_support az_iot_mqttv3)
target_include_directories(az_iot_tests_mqttv3_twin_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core)
az_iot_add_cmocka_test(az_iot_tests_mqttv5_twin_client unit/mqttv5_twin_client_test.c)
target_link_libraries(az_iot_tests_mqttv5_twin_client PRIVATE az_iot_test_support az_iot_mqttv5)
target_include_directories(az_iot_tests_mqttv5_twin_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core ${PROJECT_SOURCE_DIR}/src/mqttv5)

az_iot_add_cmocka_test(az_iot_tests_su_client unit/su_client_test.c)
# An application built with a manifest limit that differs from az_iot_core:
# az_iot_su_client_init() must refuse the client. One step more than the SDK build, whatever AZ_IOT_SU_MAX_STEP_COUNT is configured to.
math(EXPR _az_iot_test_su_other_step_count "${AZ_IOT_SU_MAX_STEP_COUNT} + 1")
az_iot_add_cmocka_test(az_iot_tests_su_client_layout_mismatch unit/su_client_layout_mismatch_test.c)
target_compile_definitions(az_iot_tests_su_client_layout_mismatch PRIVATE
    AZ_IOT_TEST_SU_MAX_STEP_COUNT=${_az_iot_test_su_other_step_count}
    AZ_IOT_TEST_SU_EXPECTED_MISMATCH="AZ_IOT_SU_MAX_STEP_COUNT")
# Fixed feature-client sizes and removed count macros: the headers compile included
# twice (built here), and defining any of them, even to its former default, fails on
# its guard (az_iot_tests_fixed_sizes_refuse_overrides builds each such case).
add_library(az_iot_tests_fixed_sizes OBJECT compile/fixed_sizes_test.c)
target_link_libraries(az_iot_tests_fixed_sizes PRIVATE az_iot_core)
az_iot_apply_warnings(az_iot_tests_fixed_sizes)
set(_az_iot_fixed_size_cases "")
foreach(_case
        AZ_IOT_DM_METHOD_NAME_MAX=96 AZ_IOT_DM_METHOD_NAME_MAX=128
        AZ_IOT_DM_RID_MAX=32 AZ_IOT_DM_RID_MAX=64
        AZ_IOT_DM_CORR_DATA_MAX=64 AZ_IOT_DM_CORR_DATA_MAX=128
        AZ_IOT_MQTTV5_DM_TOPIC_MAX=192 AZ_IOT_MQTTV5_DM_TOPIC_MAX=256
        AZ_IOT_LOG_FILE_PATH_MAX=256 AZ_IOT_LOG_FILE_PATH_MAX=512
        AZ_IOT_DM_MAX_INFLIGHT=4 AZ_IOT_DM_MAX_INFLIGHT=1
        AZ_IOT_TWIN_MAX_PENDING=8 AZ_IOT_TWIN_MAX_PENDING=1
        AZ_IOT_MQTTV5_DM_MAX_CONCURRENT=4 AZ_IOT_MQTTV5_DM_NOTICE_QUEUE_MAX=4
        AZ_IOT_MQTTV5_DM_MAX_METHODS=8 AZ_IOT_MQTTV5_DM_RESULT_BODY_MAX=512)
    string(REPLACE "=" "_" _name "${_case}")
    string(TOLOWER "az_iot_tests_fixed_size_${_name}" _name)
    add_library(${_name} OBJECT EXCLUDE_FROM_ALL compile/fixed_sizes_test.c)
    target_link_libraries(${_name} PRIVATE az_iot_core)
    target_compile_definitions(${_name} PRIVATE ${_case})
    list(APPEND _az_iot_fixed_size_cases ${_name})
endforeach()
string(REPLACE ";" "," _az_iot_fixed_size_cases "${_az_iot_fixed_size_cases}")
add_test(NAME az_iot_tests_fixed_sizes_refuse_overrides
    COMMAND ${CMAKE_COMMAND}
        -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG> -DTARGETS=${_az_iot_fixed_size_cases}
        "-DEXPECTED=(is|are) (fixed|removed)" -P ${CMAKE_CURRENT_SOURCE_DIR}/compile/check_build_refused.cmake)
# Builds in the build tree: one at a time with anything else that does.
set_tests_properties(az_iot_tests_fixed_sizes_refuse_overrides PROPERTIES RESOURCE_LOCK build_tree)
unset(_az_iot_fixed_size_cases)

az_iot_add_cmocka_test(az_iot_tests_su_protocol unit/su_protocol_test.c)
az_iot_add_cmocka_test(az_iot_tests_su_manifest unit/su_manifest_test.c)
target_include_directories(az_iot_tests_su_manifest PRIVATE ${PROJECT_SOURCE_DIR}/src/features/su)
az_iot_add_cmocka_test(az_iot_tests_su_detached_manifest unit/su_detached_manifest_test.c)
target_include_directories(az_iot_tests_su_detached_manifest PRIVATE
    ${PROJECT_SOURCE_DIR}/src/features/su)
target_link_libraries(az_iot_tests_su_client PRIVATE az_iot_test_support)
# For az_iot_time_mono_ms: the request deadline is a monotonic instant, so a
# test that exercises it has to speak the same clock.
target_include_directories(az_iot_tests_su_client PRIVATE ${PROJECT_SOURCE_DIR}/src/core)

# The ESP32 OTA software updates hooks over desktop ESP-IDF fakes.
az_iot_add_cmocka_test(az_iot_tests_su_esp32_ota
    unit/su_esp32_ota_test.c
    support/fake_esp_ota.c
    ${PROJECT_SOURCE_DIR}/adapters/su/esp32/az_iot_su_esp32_ota.c)
target_include_directories(az_iot_tests_su_esp32_ota PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/support/fake_esp_ota
    ${CMAKE_CURRENT_SOURCE_DIR}/support
    ${PROJECT_SOURCE_DIR}/adapters/su/esp32)
# Instrumented: the hooks source is shipped; gcovr excludes tests/ (the fakes).
az_iot_apply_coverage(az_iot_tests_su_esp32_ota)

# The channel over a real connection client: what reaches the broker, how a
# response is correlated back, and the paths that can fault provisioning.
az_iot_add_cmocka_test(az_iot_tests_su_channel_dps unit/su_channel_dps_test.c)
target_link_libraries(az_iot_tests_su_channel_dps PRIVATE az_iot_test_support)
target_include_directories(az_iot_tests_su_channel_dps PRIVATE
    ${PROJECT_SOURCE_DIR}/src/core
    ${PROJECT_SOURCE_DIR}/src/features/su/internal)

# Bound precondition hangs while leaving headroom for Valgrind instrumentation.
set_tests_properties(
    az_iot_tests_su_client az_iot_tests_su_protocol
    az_iot_tests_su_channel_dps
    PROPERTIES TIMEOUT 300)

# File upload is HTTPS-only (stateless request-build/response-parse helpers), so
# these tests need neither the mqtt mock nor internal headers. mqttv5 is linked
# only so the profile-pin test can show a released pin admits the other
# generation.
az_iot_add_cmocka_test(az_iot_tests_mqttv3_file_upload unit/mqttv3_file_upload_client_test.c)
target_link_libraries(az_iot_tests_mqttv3_file_upload PRIVATE
    az_iot_mqttv3 az_iot_mqttv5 az_iot_test_support)

az_iot_add_cmocka_test(az_iot_tests_certificate_provider_pem unit/certificate_provider_pem_test.c)

# Non-extractable key custody (D8) through the connection client: the
# key-reference fields and the sign() hook reaching the adapter on BOTH connect
# paths, the v2 gating, and the open-time credential validation.
az_iot_add_cmocka_test(az_iot_tests_connection_key_custody unit/connection_key_custody_test.c)
target_link_libraries(az_iot_tests_connection_key_custody PRIVATE az_iot_test_support)



if(AZ_IOT_WITH_PAHO)
    az_iot_add_cmocka_test(az_iot_tests_paho_adapter unit/paho_adapter_smoke_test.c)
    target_link_libraries(az_iot_tests_paho_adapter PRIVATE az_iot_adapter_paho az_iot_test_support)

    # The Paho adapter's non-extractable key custody (D8). It reaches into the
    # adapter's private header, so it needs the adapter's source directory on
    # the include path, and it needs the same AZ_IOT_PAHO_KEY_CUSTODY definition
    # the adapter was compiled with so the cases match the built behaviour.
    az_iot_add_cmocka_test(az_iot_tests_paho_key_custody unit/paho_key_custody_test.c)
    target_link_libraries(az_iot_tests_paho_key_custody PRIVATE az_iot_adapter_paho)
    target_include_directories(az_iot_tests_paho_key_custody PRIVATE
        ${PROJECT_SOURCE_DIR}/adapters/paho)
    get_target_property(_paho_defs az_iot_adapter_paho COMPILE_DEFINITIONS)
    if(_paho_defs)
        target_compile_definitions(az_iot_tests_paho_key_custody PRIVATE ${_paho_defs})
    endif()

    # Paho 1.3.14+ takes const MQTTProperties* in its getters; the MQTTAsync
    # mock (support/mock_paho_async.c) must match the headers in use.
    include(CheckCSourceCompiles)
    set(CMAKE_REQUIRED_QUIET ON)
    set(CMAKE_REQUIRED_INCLUDES ${AZ_IOT_PAHO_INCLUDE_DIRS})
    # MSVC only warns (C4028) on a parameter that differs from the declaration.
    # Elsewhere, Paho 1.3.16's anonymous unions would fail a -pedantic -Werror
    # build; the tests include those headers as system headers.
    if(MSVC)
        set(CMAKE_REQUIRED_FLAGS "/we4028")
    else()
        set(CMAKE_REQUIRED_FLAGS "-Wno-pedantic")
    endif()
    unset(AZ_IOT_TEST_PAHO_CONST_PROPERTIES CACHE)
    check_c_source_compiles("
        #include <MQTTProperties.h>
        int MQTTProperties_propertyCount(const MQTTProperties* props, enum MQTTPropertyCodes propid)
        { (void)props; (void)propid; return 0; }
        int main(void) { return 0; }"
        AZ_IOT_TEST_PAHO_CONST_PROPERTIES)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_QUIET)
    unset(CMAKE_REQUIRED_FLAGS)
    set(_paho_mock_defs "")
    if(AZ_IOT_TEST_PAHO_CONST_PROPERTIES)
        set(_paho_mock_defs AZ_IOT_TEST_PAHO_CONST_PROPERTIES=1)
    endif()

    # The same custody code against a REAL PKCS#11 token. Built only when a
    # token is going to be supplied (AZ_IOT_TEST_PKCS11_KEY_URI); it fails
    # loudly rather than skipping when the environment is missing.
    if(AZ_IOT_BUILD_PKCS11_TESTS)
        find_package(OpenSSL 3.0 REQUIRED)
        az_iot_add_cmocka_test(az_iot_tests_paho_key_custody_pkcs11
            unit/paho_key_custody_pkcs11_test.c)
        target_link_libraries(az_iot_tests_paho_key_custody_pkcs11 PRIVATE
            az_iot_adapter_paho OpenSSL::SSL OpenSSL::Crypto)
        target_include_directories(az_iot_tests_paho_key_custody_pkcs11 PRIVATE
            ${PROJECT_SOURCE_DIR}/adapters/paho)
        if(_paho_defs)
            target_compile_definitions(az_iot_tests_paho_key_custody_pkcs11 PRIVATE ${_paho_defs})
        endif()
    endif()

    # What connect() does with a key it has already taken custody of when a
    # later step fails. Unlike every other Paho suite this one does NOT link
    # az_iot_adapter_paho: it compiles az_iot_mqtt_paho.c against a mock
    # MQTTAsync and a fake custody module, because the failures it asserts on
    # (a Paho call rejecting the request, an allocation failing) cannot be
    # produced through the real library, and a successful custody prepare()
    # needs a PKCS#11 token. See tests/support/mock_paho_async.h.
    az_iot_add_cmocka_test(az_iot_tests_paho_connect_cleanup
        unit/paho_connect_cleanup_test.c
        support/mock_paho_async.c
        support/fake_paho_key_custody.c
        ${PROJECT_SOURCE_DIR}/adapters/paho/az_iot_mqtt_paho.c)
    target_include_directories(az_iot_tests_paho_connect_cleanup PRIVATE
        ${PROJECT_SOURCE_DIR}/adapters/paho
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_CURRENT_SOURCE_DIR}/support)
    if(AZ_IOT_PAHO_INCLUDE_DIRS)
        target_include_directories(az_iot_tests_paho_connect_cleanup SYSTEM PRIVATE
            ${AZ_IOT_PAHO_INCLUDE_DIRS})
    endif()
    if(_paho_defs)
        target_compile_definitions(az_iot_tests_paho_connect_cleanup PRIVATE ${_paho_defs})
    endif()
    if(_paho_mock_defs)
        target_compile_definitions(az_iot_tests_paho_connect_cleanup PRIVATE ${_paho_mock_defs})
    endif()
    if(WIN32)
        target_link_libraries(az_iot_tests_paho_connect_cleanup PRIVATE ws2_32 crypt32)
    endif()
    if(UNIX)
        target_link_libraries(az_iot_tests_paho_connect_cleanup PRIVATE pthread)
    endif()
    # --wrap is a GNU ld / lld feature. Without it the allocation-failure and
    # freed-credential cases are not registered; every other case still runs.
    if(UNIX AND NOT APPLE)
        target_link_options(az_iot_tests_paho_connect_cleanup PRIVATE -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=free)
        target_compile_definitions(az_iot_tests_paho_connect_cleanup PRIVATE
            AZ_IOT_TEST_WRAP_MALLOC=1)
    endif()
    # Deliberately instrumented, unlike every other test target: the source
    # being measured here is a SHIPPED one (adapters/paho/az_iot_mqtt_paho.c),
    # and these are the only tests that reach its cleanup paths. gcovr excludes
    # tests/, so the doubles compiled alongside it stay out of the report, and
    # gcov merges this object's counters with the library's.
    az_iot_apply_coverage(az_iot_tests_paho_connect_cleanup)

    # Transport selection (TCP vs WebSockets) and the HTTP proxy, asserted on
    # the MQTTAsync options the adapter builds. Same construction as the
    # cleanup suite above and for the same reason: the real library would only
    # answer these questions by opening a socket to the broker.
    az_iot_add_cmocka_test(az_iot_tests_paho_transport_proxy
        unit/paho_transport_proxy_test.c
        support/mock_paho_async.c
        support/fake_paho_key_custody.c
        ${PROJECT_SOURCE_DIR}/adapters/paho/az_iot_mqtt_paho.c)
    target_include_directories(az_iot_tests_paho_transport_proxy PRIVATE
        ${PROJECT_SOURCE_DIR}/adapters/paho
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_CURRENT_SOURCE_DIR}/support)
    if(AZ_IOT_PAHO_INCLUDE_DIRS)
        target_include_directories(az_iot_tests_paho_transport_proxy SYSTEM PRIVATE
            ${AZ_IOT_PAHO_INCLUDE_DIRS})
    endif()
    if(_paho_defs)
        target_compile_definitions(az_iot_tests_paho_transport_proxy PRIVATE ${_paho_defs})
    endif()
    if(_paho_mock_defs)
        target_compile_definitions(az_iot_tests_paho_transport_proxy PRIVATE ${_paho_mock_defs})
    endif()
    if(WIN32)
        target_link_libraries(az_iot_tests_paho_transport_proxy PRIVATE ws2_32 crypt32)
    endif()
    if(UNIX)
        target_link_libraries(az_iot_tests_paho_transport_proxy PRIVATE pthread)
        # setenv() is POSIX, not C99, and these targets build with -std=c99
        # -Werror -- so without this the call is an implicit declaration and the
        # build fails rather than warning. Same reason as az_iot_tests_connection_dps.
        target_compile_definitions(az_iot_tests_paho_transport_proxy PRIVATE
            _POSIX_C_SOURCE=200809L)
    endif()
    az_iot_apply_coverage(az_iot_tests_paho_transport_proxy)

    # Data races in the adapter's event queue: the producer/consumer seam
    # between Paho's callback threads and the application's process_loop().
    #
    # Same construction again -- the mock lets the test BE the Paho thread, so
    # the only concurrency in the binary is the concurrency under test. It
    # runs in the ordinary suite, and RACE also runs it under helgrind and DRD
    # (eng/run-race-detectors.sh), which adjudicate happens-before; memcheck
    # and ASan cannot see a race at all.
    az_iot_add_cmocka_test(az_iot_tests_paho_event_queue_race RACE
        unit/paho_event_queue_race_test.c
        support/mock_paho_async.c
        support/fake_paho_key_custody.c
        ${PROJECT_SOURCE_DIR}/adapters/paho/az_iot_mqtt_paho.c)
    target_compile_definitions(az_iot_tests_paho_event_queue_race PRIVATE
        AZ_IOT_TEST_PAHO_WAIT_HOOK=1)
    target_include_directories(az_iot_tests_paho_event_queue_race PRIVATE
        ${PROJECT_SOURCE_DIR}/adapters/paho
        ${PROJECT_SOURCE_DIR}/src/core
        ${CMAKE_CURRENT_SOURCE_DIR}/support)
    if(AZ_IOT_PAHO_INCLUDE_DIRS)
        target_include_directories(az_iot_tests_paho_event_queue_race SYSTEM PRIVATE
            ${AZ_IOT_PAHO_INCLUDE_DIRS})
    endif()
    if(_paho_defs)
        target_compile_definitions(az_iot_tests_paho_event_queue_race PRIVATE ${_paho_defs})
    endif()
    if(_paho_mock_defs)
        target_compile_definitions(az_iot_tests_paho_event_queue_race PRIVATE ${_paho_mock_defs})
    endif()
    if(WIN32)
        target_link_libraries(az_iot_tests_paho_event_queue_race PRIVATE ws2_32 crypt32)
    endif()
    if(UNIX)
        target_link_libraries(az_iot_tests_paho_event_queue_race PRIVATE pthread)
    endif()
    az_iot_apply_coverage(az_iot_tests_paho_event_queue_race)
endif()

# Crypto backends: the shared known-answer contract suite
# (support/crypto_contract.c), once per backend target that was built. It also
# drives the SDK's composed SHA-256 and HMAC-SHA256 (src/core/crypto.c).
foreach(_backend openssl mbedtls)
    if(TARGET az_iot_crypto_${_backend})
        az_iot_add_cmocka_test(az_iot_tests_crypto_${_backend}
            unit/crypto_${_backend}_test.c support/crypto_contract.c)
        target_link_libraries(az_iot_tests_crypto_${_backend} PRIVATE
            az_iot_crypto_${_backend} az_iot_test_support)
        target_include_directories(az_iot_tests_crypto_${_backend} PRIVATE
            ${PROJECT_SOURCE_DIR}/src/core)

        # SAS authentication over this backend.
        az_iot_add_cmocka_test(az_iot_tests_connection_sas_${_backend} unit/connection_sas_test.c)
        target_link_libraries(az_iot_tests_connection_sas_${_backend} PRIVATE
            az_iot_crypto_${_backend} az_iot_test_support)
        target_include_directories(az_iot_tests_connection_sas_${_backend} PRIVATE
            ${PROJECT_SOURCE_DIR}/src/core)
        string(TOUPPER ${_backend} _backend_upper)
        target_compile_definitions(az_iot_tests_connection_sas_${_backend} PRIVATE
            AZ_IOT_TEST_CRYPTO_${_backend_upper})

        # SAS token helpers over this backend.
        az_iot_add_cmocka_test(az_iot_tests_sas_token_${_backend} unit/sas_token_test.c)
        target_link_libraries(az_iot_tests_sas_token_${_backend} PRIVATE az_iot_crypto_${_backend})
        target_compile_definitions(az_iot_tests_sas_token_${_backend} PRIVATE
            AZ_IOT_TEST_CRYPTO_${_backend_upper})

        # DPS registration with TPM attestation over this backend.
        az_iot_add_cmocka_test(az_iot_tests_dps_tpm_client_${_backend} unit/dps_tpm_client_test.c)
        target_link_libraries(az_iot_tests_dps_tpm_client_${_backend} PRIVATE az_iot_crypto_${_backend})
        target_include_directories(az_iot_tests_dps_tpm_client_${_backend} PRIVATE
            ${PROJECT_SOURCE_DIR}/src/core)
        target_compile_definitions(az_iot_tests_dps_tpm_client_${_backend} PRIVATE
            AZ_IOT_TEST_CRYPTO_${_backend_upper})

        # File upload authorization for SAS-authenticated devices.
        az_iot_add_cmocka_test(az_iot_tests_mqttv3_file_upload_sas_${_backend}
            unit/mqttv3_file_upload_sas_test.c)
        target_link_libraries(az_iot_tests_mqttv3_file_upload_sas_${_backend} PRIVATE
            az_iot_mqttv3 az_iot_crypto_${_backend} az_iot_test_support)
        target_compile_definitions(az_iot_tests_mqttv3_file_upload_sas_${_backend} PRIVATE
            AZ_IOT_TEST_CRYPTO_${_backend_upper})
    endif()
endforeach()

# Managed OpenSSL certificate provider (only when the adapter target was built,
# i.e. OpenSSL 3.0+ was found). Links OpenSSL to decode/verify the CSR.
if(TARGET az_iot_certificate_provider_managed)
    find_package(OpenSSL 3.0 QUIET)
    az_iot_add_cmocka_test(az_iot_tests_certificate_provider_managed
        unit/certificate_provider_managed_test.c)
    target_link_libraries(az_iot_tests_certificate_provider_managed PRIVATE
        az_iot_certificate_provider_managed OpenSSL::Crypto)
    if(WIN32)
        # GetNamedSecurityInfoA and friends, to check the written files' DACLs.
        target_link_libraries(az_iot_tests_certificate_provider_managed PRIVATE advapi32)
    endif()
    # Directory-sync cases wrap fsync(). --wrap is a GNU ld / lld feature;
    # without it those cases are not registered and every other case still runs.
    if(UNIX AND NOT APPLE)
        target_link_options(az_iot_tests_certificate_provider_managed PRIVATE -Wl,--wrap=fsync)
        target_compile_definitions(az_iot_tests_certificate_provider_managed PRIVATE
            AZ_IOT_TEST_WRAP_FSYNC=1)
    endif()
endif()

# Reference microsoft/delta:1 download handler (adapters/su/delta), with a fake delta processor.
# AZ_IOT_SU_DELTA_TEST_LIBRARY (the libadudiffapi.so that eng/install-su-delta-processor.sh
# prints) adds the interop test: the real library rebuilds the committed target vector.
set(AZ_IOT_SU_DELTA_TEST_LIBRARY "" CACHE FILEPATH
    "libadudiffapi.so for the microsoft/delta:1 interop test (needs AZ_IOT_WITH_SU_DELTA)")
if(TARGET az_iot_su_delta)
    # With the samples' delta processor (su_sim.c), run against the handler.
    set(_su_sample_common ${CMAKE_CURRENT_SOURCE_DIR}/../samples/software_update/pc/common)
    az_iot_add_cmocka_test(az_iot_tests_su_delta RACE
        unit/su_delta_test.c
        ${_su_sample_common}/su_sim.c
        ${CMAKE_CURRENT_SOURCE_DIR}/../samples/common/sample_utils.c)
    target_include_directories(az_iot_tests_su_delta PRIVATE
        ${_su_sample_common} ${CMAKE_CURRENT_SOURCE_DIR}/../samples/common)
    target_link_libraries(az_iot_tests_su_delta PRIVATE az_iot_su_delta pthread)
    target_compile_definitions(az_iot_tests_su_delta PRIVATE
        AZ_IOT_TEST_SU_DELTA_WORK_DIRECTORY="${CMAKE_CURRENT_BINARY_DIR}/su_delta_work")
endif()
if(AZ_IOT_SU_DELTA_TEST_LIBRARY)
    # Configured but unusable fails here rather than leaving the test out.
    if(NOT TARGET az_iot_su_delta)
        message(FATAL_ERROR "AZ_IOT_SU_DELTA_TEST_LIBRARY needs -DAZ_IOT_WITH_SU_DELTA=ON.")
    endif()
    if(NOT EXISTS "${AZ_IOT_SU_DELTA_TEST_LIBRARY}")
        message(FATAL_ERROR "AZ_IOT_SU_DELTA_TEST_LIBRARY: ${AZ_IOT_SU_DELTA_TEST_LIBRARY} not found.")
    endif()
    if(NOT TARGET az_iot_crypto_openssl)
        message(FATAL_ERROR "AZ_IOT_SU_DELTA_TEST_LIBRARY needs the OpenSSL crypto backend.")
    endif()
    az_iot_add_cmocka_test(az_iot_tests_su_delta_interop unit/su_delta_test.c)
    target_link_libraries(az_iot_tests_su_delta_interop PRIVATE
        az_iot_su_delta az_iot_crypto_openssl)
    target_compile_definitions(az_iot_tests_su_delta_interop PRIVATE
        AZ_IOT_TEST_SU_DELTA_LIBRARY="${AZ_IOT_SU_DELTA_TEST_LIBRARY}"
        AZ_IOT_TEST_SU_DELTA_VECTORS_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/unit/data/su_delta"
        AZ_IOT_TEST_SU_DELTA_WORK_DIRECTORY="${CMAKE_CURRENT_BINARY_DIR}/su_delta_interop_work")
endif()

# The samples' platform helpers (samples/common/sample_utils.c).
az_iot_add_cmocka_test(az_iot_tests_sample_utils
    unit/sample_utils_test.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../samples/common/sample_utils.c)
target_include_directories(az_iot_tests_sample_utils PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../samples/common)
# With the pipeline hooks compiled in, so their cases run too.
target_compile_definitions(az_iot_tests_sample_utils PRIVATE SAMPLE_PIPELINE_HOOKS)
# Directory-sync cases wrap fsync(). --wrap is a GNU ld / lld feature;
# without it those cases are not registered and every other case still runs.
if(UNIX AND NOT APPLE)
    target_link_options(az_iot_tests_sample_utils PRIVATE -Wl,--wrap=fsync)
    target_compile_definitions(az_iot_tests_sample_utils PRIVATE AZ_IOT_TEST_WRAP_FSYNC=1)
endif()

# The PC Software Update samples' simulated hooks (samples/software_update/pc/common/su_sim.c).
az_iot_add_cmocka_test(az_iot_tests_su_sim
    unit/su_sim_test.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../samples/software_update/pc/common/su_sim.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../samples/common/sample_utils.c)
target_include_directories(az_iot_tests_su_sim PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../samples/software_update/pc/common
    ${CMAKE_CURRENT_SOURCE_DIR}/../samples/common)

# The hand-off queue of samples/unified/multithreaded_telemetry: application
# code that must itself be race-free. RACE: also run under helgrind and DRD.
set(_mt_sample ${CMAKE_CURRENT_SOURCE_DIR}/../samples/unified/multithreaded_telemetry)
az_iot_add_cmocka_test(az_iot_tests_sample_reading_queue RACE
    unit/sample_reading_queue_race_test.c
    ${_mt_sample}/reading_queue.c)
target_include_directories(az_iot_tests_sample_reading_queue PRIVATE ${_mt_sample})
if(UNIX)
    target_link_libraries(az_iot_tests_sample_reading_queue PRIVATE pthread)
endif()

# The samples that run offline: each must exit 0.
foreach(_sample custom_provider_template hsm_sign_callback)
    if(TARGET az_iot_sample_auth_${_sample})
        add_test(NAME az_iot_tests_sample_auth_${_sample} COMMAND az_iot_sample_auth_${_sample})
    endif()
endforeach()
unset(_sample)

# The samples' app-owned certificate provider
# (samples/authentication/custom_certificate_provider), OpenSSL 3.0+.
find_package(OpenSSL 3.0 QUIET)
if(OPENSSL_FOUND)
    set(_sample_common ${CMAKE_CURRENT_SOURCE_DIR}/../samples/common)
    set(_sample_provider
        ${CMAKE_CURRENT_SOURCE_DIR}/../samples/authentication/custom_certificate_provider)
    az_iot_add_cmocka_test(az_iot_tests_sample_cert_provider
        unit/sample_cert_provider_test.c
        ${_sample_provider}/sample_cert_provider.c
        ${_sample_provider}/sample_csr_openssl.c
        ${_sample_common}/sample_utils.c)
    target_include_directories(az_iot_tests_sample_cert_provider PRIVATE
        ${_sample_common} ${_sample_provider})
    target_link_libraries(az_iot_tests_sample_cert_provider PRIVATE OpenSSL::Crypto)

    # Certificate provider contract suite (support/cert_provider_contract.c), run
    # against the PEM, sample and, when built, managed providers.
    az_iot_add_cmocka_test(az_iot_tests_certificate_provider_contract
        unit/certificate_provider_contract_test.c
        support/cert_provider_contract.c
        ${_sample_provider}/sample_cert_provider.c
        ${_sample_provider}/sample_csr_openssl.c
        ${_sample_common}/sample_utils.c)
    target_include_directories(az_iot_tests_certificate_provider_contract PRIVATE
        ${_sample_common} ${_sample_provider})
    target_link_libraries(az_iot_tests_certificate_provider_contract PRIVATE OpenSSL::Crypto)
    if(TARGET az_iot_certificate_provider_managed)
        target_link_libraries(az_iot_tests_certificate_provider_contract PRIVATE
            az_iot_certificate_provider_managed)
        target_compile_definitions(az_iot_tests_certificate_provider_contract PRIVATE
            AZ_IOT_CONTRACT_WITH_MANAGED)
    endif()

    # The ESP32 esp_secure_cert provider over desktop fakes, with the key as a PSA key over the
    # DS context (_ds; _ds_tls13 with TLS 1.3) and as the partition's PEM (_pem).
    foreach(_keys ds ds_tls13 pem)
        set(_t az_iot_tests_certificate_provider_esp_secure_cert_${_keys})
        az_iot_add_cmocka_test(${_t}
            unit/certificate_provider_esp_secure_cert_test.c
            support/cert_provider_contract.c
            support/fake_esp_secure_cert.c
            ${PROJECT_SOURCE_DIR}/adapters/cert_esp_secure_cert/az_iot_certificate_provider_esp_secure_cert.c)
        target_include_directories(${_t} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/support/fake_esp_secure_cert
            ${CMAKE_CURRENT_SOURCE_DIR}/support
            ${PROJECT_SOURCE_DIR}/adapters/cert_esp_secure_cert
            ${PROJECT_SOURCE_DIR}/src/core)
        target_link_libraries(${_t} PRIVATE OpenSSL::Crypto)
        if(_keys MATCHES "^ds")
            target_compile_definitions(${_t} PRIVATE CONFIG_ESP_SECURE_CERT_DS_PERIPHERAL)
        endif()
        if(_keys STREQUAL "ds_tls13")
            target_compile_definitions(${_t} PRIVATE CONFIG_MBEDTLS_SSL_PROTO_TLS1_3)
        endif()
        # Instrumented: the provider source is shipped; gcovr excludes tests/ (the fakes).
        az_iot_apply_coverage(${_t})
    endforeach()
    unset(_t)
    unset(_keys)

    # The samples' simulated TPM, against vectors from swtpm and tpm2-tools.
    if(TARGET az_iot_crypto_openssl)
        az_iot_add_cmocka_test(az_iot_tests_sample_tpm_sim
            unit/sample_tpm_sim_test.c ${_sample_common}/sample_tpm_sim.c
            ${_sample_common}/sample_utils.c)
        target_include_directories(az_iot_tests_sample_tpm_sim PRIVATE ${_sample_common})
        target_link_libraries(az_iot_tests_sample_tpm_sim PRIVATE
            az_iot_crypto_openssl OpenSSL::Crypto)
    endif()

    # The samples' tpm2-tss backend against swtpm, which the test starts.
    find_package(Tss2 QUIET)
    find_program(AZ_IOT_SWTPM swtpm)
    if(Tss2_FOUND AND AZ_IOT_SWTPM AND TARGET OpenSSL::Crypto AND NOT WIN32)
        az_iot_add_cmocka_test(az_iot_tests_sample_tpm_tss
            unit/sample_tpm_tss_test.c ${_sample_common}/sample_tpm_tss.c)
        target_include_directories(az_iot_tests_sample_tpm_tss PRIVATE ${_sample_common})
        target_compile_definitions(az_iot_tests_sample_tpm_tss PRIVATE
            SAMPLE_TPM_TSS_TEST_SWTPM="${AZ_IOT_SWTPM}")
        target_link_libraries(az_iot_tests_sample_tpm_tss PRIVATE Tss2::Esys OpenSSL::Crypto)
    else()
        message(STATUS "az_iot_tests_sample_tpm_tss: tpm2-tss or swtpm not found; not built.")
    endif()
endif()

# ---------------------------------------------------------------------------
# MQTT iface conformance suite.
#
# Reusable test library that operates strictly through az_iot_mqtt_iface.
# Customers can link this library to validate their own MQTT client+adapter
# implementations. Two harness exes are shipped that wire the bundled Paho
# adapter (one per MQTT version) into the suite.
#
# The exes always build; they are registered as CTest tests only when
# AZ_IOT_BUILD_CONFORMANCE_TESTS is on, because they need a reachable broker.
# The address comes from AZ_IOT_MQTT_BROKER_HOST / _PORT, and a missing host is
# now a hard failure rather than a self-skip: a suite that excuses itself at run
# time is one nobody notices has stopped running.
# ---------------------------------------------------------------------------
add_library(az_iot_conformance STATIC
    conformance/az_iot_conformance.c
)
target_include_directories(az_iot_conformance PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/conformance
)
# support/test_env.h, for AZ_IOT_TEST_TIMEOUT_SCALE.
target_include_directories(az_iot_conformance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(az_iot_conformance PUBLIC az_iot_core cmocka az_iot_test_proxy
    az_iot_test_mqtt_server)
# The certificate-validation tests drive TLS through the in-process test proxy,
# which generates and presents the certificates itself, so they need OpenSSL
# rather than a separately provisioned TLS broker. Refuse to configure when the
# option is on but OpenSSL is missing: dropping a mandatory security check is
# exactly the outcome this option exists to make visible.
if(AZ_IOT_BUILD_CONFORMANCE_TESTS_TLS)
    find_package(OpenSSL 3.0 QUIET)
    if(NOT OPENSSL_FOUND)
        message(FATAL_ERROR
            "AZ_IOT_BUILD_CONFORMANCE_TESTS_TLS=ON but OpenSSL 3.0+ was not found. The "
            "certificate-validation tests terminate TLS in the in-process test proxy, which "
            "needs OpenSSL to generate the CA and leaf it presents. Install OpenSSL 3.0+, or "
            "configure with -DAZ_IOT_BUILD_CONFORMANCE_TESTS_TLS=OFF to leave those tests out.")
    endif()
    target_compile_definitions(az_iot_conformance PRIVATE AZ_IOT_CONFORMANCE_WITH_TLS)
endif()
if(UNIX)
    # Enable POSIX (clock_gettime, nanosleep, CLOCK_MONOTONIC).
    target_compile_definitions(az_iot_conformance PRIVATE
        _POSIX_C_SOURCE=200809L
        _DEFAULT_SOURCE)
    target_link_libraries(az_iot_conformance PUBLIC pthread)
endif()
az_iot_apply_warnings(az_iot_conformance)

# The suite's own exit-code contract: a declared capability that was never
# exercised must fail the run. No pipeline can catch a regression in it, since
# every job either supplies a token or sets the opt-out, so it is tested here.
az_iot_add_cmocka_test(
    az_iot_tests_conformance_capability unit/conformance_capability_test.c)
target_link_libraries(az_iot_tests_conformance_capability PRIVATE az_iot_conformance)

# ---------------------------------------------------------------------------
# For-testing TCP passthrough proxy.
#
# In-process proxy that interposes a raw TCP passthrough between an MQTT client
# and a real upstream broker, so connect / reconnect / network-error paths on
# the genuine client + TLS stack become deterministically drivable. Standalone
# (sockets + libc only, no MQTT/core dependency) so it builds on every CI leg.
#
# With OpenSSL it also terminates TLS using a CA and leaf generated at run time,
# which is what lets the certificate-validation tests above run without a
# separately provisioned TLS broker.
# ---------------------------------------------------------------------------
add_library(az_iot_test_proxy STATIC
    conformance/az_iot_test_proxy.c
)
target_include_directories(az_iot_test_proxy PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/conformance
)
# TLS termination needs OpenSSL. Without it the proxy is plaintext-only, and the
# conformance library refuses to configure with
# AZ_IOT_BUILD_CONFORMANCE_TESTS_TLS=ON rather than silently dropping the
# certificate tests.
find_package(OpenSSL 3.0 QUIET)
if(OPENSSL_FOUND)
    target_compile_definitions(az_iot_test_proxy PRIVATE AZ_IOT_TEST_PROXY_TLS)
    target_link_libraries(az_iot_test_proxy PUBLIC OpenSSL::SSL OpenSSL::Crypto)
endif()
if(UNIX)
    # Enable POSIX (getaddrinfo, select, nanosleep, CLOCK_MONOTONIC) under -std=c99.
    target_compile_definitions(az_iot_test_proxy PRIVATE
        _POSIX_C_SOURCE=200809L
        _DEFAULT_SOURCE)
    target_link_libraries(az_iot_test_proxy PUBLIC pthread)
endif()
if(WIN32)
    target_link_libraries(az_iot_test_proxy PUBLIC ws2_32)
endif()
az_iot_apply_warnings(az_iot_test_proxy)

# ---------------------------------------------------------------------------
# Builders for the MQTT packets a broker sends.
#
# The proxy schedules opaque bytes and must stay that way; this is what turns
# "refuse the subscription" into the bytes for the version under test, so no
# test hand-assembles a fixed header. Deliberately a separate target from
# az_iot_test_proxy: linking it there would put protocol knowledge back into
# the layer that exists to be free of it.
#
# Standalone (libc only) -- it encodes MQTT, not anything specific to this SDK.
# ---------------------------------------------------------------------------
add_library(az_iot_test_mqtt_server STATIC
    conformance/az_iot_test_mqtt_server.c
)
target_include_directories(az_iot_test_mqtt_server PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/conformance
)
az_iot_apply_warnings(az_iot_test_mqtt_server)

# Pins the wire format the builders emit. The conformance cases assert client
# behaviour and would still pass if a reason code changed to another refusal,
# so the exact bytes are asserted here instead.
az_iot_add_cmocka_test(az_iot_tests_test_mqtt_server unit/test_mqtt_server_test.c)
target_link_libraries(az_iot_tests_test_mqtt_server PRIVATE az_iot_test_mqtt_server)

if(AZ_IOT_WITH_PAHO)
    add_executable(az_iot_conformance_paho_v3 conformance/paho_v3_main.c)
    target_link_libraries(az_iot_conformance_paho_v3 PRIVATE
        az_iot_conformance az_iot_adapter_paho)
    az_iot_apply_warnings(az_iot_conformance_paho_v3)
    # The harness declares AZ_IOT_CONFORMANCE_CAP_KEY_CUSTODY_URI only in a build
    # where the adapter actually honours a key reference, so it needs the same
    # AZ_IOT_PAHO_KEY_CUSTODY definition the adapter was compiled with.
    if(_paho_defs)
        target_compile_definitions(az_iot_conformance_paho_v3 PRIVATE ${_paho_defs})
    endif()

    add_executable(az_iot_conformance_paho_v5 conformance/paho_v5_main.c)
    target_link_libraries(az_iot_conformance_paho_v5 PRIVATE
        az_iot_conformance az_iot_adapter_paho)
    az_iot_apply_warnings(az_iot_conformance_paho_v5)
    if(_paho_defs)
        target_compile_definitions(az_iot_conformance_paho_v5 PRIVATE ${_paho_defs})
    endif()

    if(AZ_IOT_BUILD_CONFORMANCE_TESTS)
        add_test(NAME az_iot_conformance_paho_v3 COMMAND az_iot_conformance_paho_v3)
        add_test(NAME az_iot_conformance_paho_v5 COMMAND az_iot_conformance_paho_v5)
        # Paho runs its own threads: run under helgrind and DRD too. shardable:
        # honours AZ_IOT_TEST_SHARD (support/test_shard.h), so
        # eng/run-race-detectors.sh splits each across parallel processes.
        set_tests_properties(az_iot_conformance_paho_v3 az_iot_conformance_paho_v5
            PROPERTIES LABELS "race;shardable")
    endif()

    # Negative control for the sign-route custody case. No adapter here
    # implements that route, so the positive case never runs in CI and could be
    # neutered without any pipeline noticing. This declares the capability
    # against an adapter that must refuse it and requires the suite to fail on
    # that case and no other. Needs the TLS cases (the custody case lives there)
    # and OpenSSL, for the throwaway certificate it generates.
    if(AZ_IOT_BUILD_CONFORMANCE_TESTS_TLS)
        find_package(OpenSSL 3.0 REQUIRED)
        add_executable(az_iot_conformance_paho_sign_negative
            conformance/paho_sign_negative_main.c)
        target_link_libraries(az_iot_conformance_paho_sign_negative PRIVATE
            az_iot_conformance az_iot_adapter_paho OpenSSL::SSL OpenSSL::Crypto)
        az_iot_apply_warnings(az_iot_conformance_paho_sign_negative)
        if(UNIX)
            # dup/dup2/fileno/getpid are POSIX: under -std=c99 they are not
            # declared without this, and an implicit declaration is an error
            # here. Same macros az_iot_conformance itself is built with.
            target_compile_definitions(az_iot_conformance_paho_sign_negative PRIVATE
                _POSIX_C_SOURCE=200809L
                _DEFAULT_SOURCE)
        endif()
        if(_paho_defs)
            target_compile_definitions(az_iot_conformance_paho_sign_negative PRIVATE ${_paho_defs})
        endif()
        if(AZ_IOT_BUILD_CONFORMANCE_TESTS)
            add_test(NAME az_iot_conformance_paho_sign_negative
                COMMAND az_iot_conformance_paho_sign_negative)
        endif()
    endif()
endif()

if(AZ_IOT_WITH_AZ_MQTT)
    # The adapter's limits: its az_iot_az_mqtt_config.h, with the same definitions.
    get_target_property(_az_mqtt_adapter_defs az_iot_adapter_az_mqtt COMPILE_DEFINITIONS)
    set(_az_mqtt_size_defs "${_az_mqtt_adapter_defs}")
    list(FILTER _az_mqtt_size_defs INCLUDE REGEX "^AZ_IOT_AZ_MQTT_(CONFIG_FILE|USER_PROPERTIES_|MBEDTLS$)")
    az_iot_add_cmocka_test(az_iot_tests_az_mqtt_adapter unit/az_mqtt_adapter_test.c)
    # Needs a broker, as the conformance suites: registered under the same option.
    az_iot_add_cmocka_test(az_iot_az_mqtt_adapter_broker
        integration/az_mqtt_adapter_broker_test.c NO_CTEST)
    foreach(_t az_iot_tests_az_mqtt_adapter az_iot_az_mqtt_adapter_broker)
        target_link_libraries(${_t} PRIVATE az_iot_adapter_az_mqtt)
        # The adapter's include paths too (evaluated at generation): a config file found there.
        target_include_directories(${_t} PRIVATE ${PROJECT_SOURCE_DIR}/adapters/az_mqtt
            $<TARGET_PROPERTY:az_iot_adapter_az_mqtt,INCLUDE_DIRECTORIES>)
        target_compile_definitions(${_t} PRIVATE ${_az_mqtt_size_defs})
    endforeach()
    # The CONNACK and DISCONNECT Reason String cases build their packets with the test server's.
    target_link_libraries(az_iot_tests_az_mqtt_adapter PRIVATE az_iot_test_mqtt_server)
    if(WIN32)
        # The PUBACK cases run an in-process server.
        target_link_libraries(az_iot_tests_az_mqtt_adapter PRIVATE ws2_32)
    endif()
    if(AZ_IOT_BUILD_CONFORMANCE_TESTS)
        add_test(NAME az_iot_az_mqtt_adapter_broker COMMAND az_iot_az_mqtt_adapter_broker)
    endif()

    # The adapter's clients with a receive buffer larger than their send buffer, against an
    # in-process server.
    az_iot_add_cmocka_test(az_iot_tests_az_mqtt_adapter_sizes unit/az_mqtt_adapter_sizes_test.c)
    target_link_libraries(az_iot_tests_az_mqtt_adapter_sizes PRIVATE
        az_iot_adapter_az_mqtt az_mqttv3 az_mqttv5)
    if(WIN32)
        target_link_libraries(az_iot_tests_az_mqtt_adapter_sizes PRIVATE ws2_32)
    endif()

    # The adapter compiled in, so its az_mqtt callbacks can be called directly.
    az_iot_add_cmocka_test(az_iot_tests_az_mqtt_adapter_ack
        unit/az_mqtt_adapter_ack_test.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt_adapter.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt_v3.c)
    target_include_directories(az_iot_tests_az_mqtt_adapter_ack PRIVATE
        ${PROJECT_SOURCE_DIR}/inc ${PROJECT_SOURCE_DIR}/adapters/az_mqtt ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(az_iot_tests_az_mqtt_adapter_ack PRIVATE az_mqttv3 az_mqttv5)
    if(WIN32)
        target_link_libraries(az_iot_tests_az_mqtt_adapter_ack PRIVATE ws2_32)
    endif()

    # The adapter compiled in as for mbedTLS: a PSA-only credential reaches az_mqtt's TLS options.
    az_iot_add_cmocka_test(az_iot_tests_az_mqtt_adapter_psa
        unit/az_mqtt_adapter_psa_test.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt_adapter.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt_v3.c)
    target_include_directories(az_iot_tests_az_mqtt_adapter_psa PRIVATE
        ${PROJECT_SOURCE_DIR}/inc ${PROJECT_SOURCE_DIR}/adapters/az_mqtt ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(az_iot_tests_az_mqtt_adapter_psa PRIVATE az_mqttv3 az_mqttv5)
    if(WIN32)
        target_link_libraries(az_iot_tests_az_mqtt_adapter_psa PRIVATE ws2_32)
    endif()

    # The adapter building its clients in application memory.
    az_iot_add_cmocka_test(az_iot_tests_az_mqtt_adapter_workspace unit/az_mqtt_adapter_workspace_test.c)
    target_link_libraries(az_iot_tests_az_mqtt_adapter_workspace PRIVATE
        az_iot_adapter_az_mqtt az_mqttv3 az_mqttv5)
    if(WIN32)
        target_link_libraries(az_iot_tests_az_mqtt_adapter_workspace PRIVATE ws2_32)
    endif()
    # The connection client sized for the az_mqtt adapter and its transport (az_mqtt_core).
    target_link_libraries(az_iot_tests_connection_client_mqtt_adapter PRIVATE
        az_iot_adapter_az_mqtt az_mqtt_core)
    target_compile_definitions(az_iot_tests_connection_client_mqtt_adapter PRIVATE
        AZ_IOT_TEST_WITH_AZ_MQTT_ADAPTER)
    if(WIN32)
        target_link_libraries(az_iot_tests_connection_client_mqtt_adapter PRIVATE ws2_32)
    endif()

    # The adapter with no message store (az_iot_mqtt_limits.message_store_size 0).
    az_iot_add_cmocka_test(az_iot_tests_az_mqtt_adapter_no_store unit/az_mqtt_adapter_no_store_test.c)
    target_link_libraries(az_iot_tests_az_mqtt_adapter_no_store PRIVATE
        az_iot_adapter_az_mqtt az_mqttv3 az_mqttv5)
    if(WIN32)
        target_link_libraries(az_iot_tests_az_mqtt_adapter_no_store PRIVATE ws2_32)
    endif()

    # The adapter compiled in, so its copies of connect strings can be inspected.
    az_iot_add_cmocka_test(az_iot_tests_az_mqtt_adapter_release
        unit/az_mqtt_adapter_release_test.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt_adapter.c
        ${PROJECT_SOURCE_DIR}/adapters/az_mqtt/az_iot_mqtt_az_mqtt_v3.c)
    target_include_directories(az_iot_tests_az_mqtt_adapter_release PRIVATE
        ${PROJECT_SOURCE_DIR}/inc ${PROJECT_SOURCE_DIR}/adapters/az_mqtt ${PROJECT_SOURCE_DIR}/src/core)
    target_link_libraries(az_iot_tests_az_mqtt_adapter_release PRIVATE az_mqttv3 az_mqttv5)
    if(WIN32)
        target_link_libraries(az_iot_tests_az_mqtt_adapter_release PRIVATE ws2_32)
    endif()

    # The default, a user's definition and a config file: resolved as documented.
    foreach(_case DEFAULT OVERRIDE CONFIG_FILE)
        set(_t az_iot_tests_az_mqtt_config_${_case})
        add_executable(${_t} unit/az_mqtt_config_test.c)
        target_include_directories(${_t} PRIVATE
            ${PROJECT_SOURCE_DIR}/adapters/az_mqtt ${CMAKE_CURRENT_SOURCE_DIR}/unit)
        target_compile_definitions(${_t} PRIVATE AZ_IOT_AZ_MQTT_CONFIG_TEST_${_case})
        az_iot_apply_warnings(${_t})
        add_test(NAME ${_t} COMMAND ${_t})
    endforeach()
    # The removed footprint, from a compiler flag and from a config file, fails on its guard,
    # which names the replacement.
    set(_az_mqtt_footprint_cases "")
    foreach(_case flag file)
        set(_t az_iot_tests_az_mqtt_config_footprint_${_case})
        add_library(${_t} OBJECT EXCLUDE_FROM_ALL unit/az_mqtt_config_test.c)
        target_include_directories(${_t} PRIVATE
            ${PROJECT_SOURCE_DIR}/adapters/az_mqtt ${CMAKE_CURRENT_SOURCE_DIR}/unit)
        list(APPEND _az_mqtt_footprint_cases ${_t})
    endforeach()
    target_compile_definitions(az_iot_tests_az_mqtt_config_footprint_flag PRIVATE
        AZ_IOT_AZ_MQTT_CONFIG_TEST_DEFAULT
        AZ_IOT_AZ_MQTT_FOOTPRINT=AZ_IOT_AZ_MQTT_FOOTPRINT_CONSTRAINED)
    target_compile_definitions(az_iot_tests_az_mqtt_config_footprint_file PRIVATE
        AZ_IOT_AZ_MQTT_CONFIG_TEST_FOOTPRINT_FILE)
    string(REPLACE ";" "," _az_mqtt_footprint_cases "${_az_mqtt_footprint_cases}")
    add_test(NAME az_iot_tests_az_mqtt_config_refuses_footprint
        COMMAND ${CMAKE_COMMAND}
            -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG> -DTARGETS=${_az_mqtt_footprint_cases}
            "-DEXPECTED=AZ_IOT_AZ_MQTT_FOOTPRINT was removed: define AZ_IOT_AZ_MQTT_USER_PROPERTIES_MAX"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/compile/check_build_refused.cmake)
    # Builds in the build tree: one at a time with anything else that does.
    set_tests_properties(az_iot_tests_az_mqtt_config_refuses_footprint
        PROPERTIES RESOURCE_LOCK build_tree)
    unset(_az_mqtt_footprint_cases)
    unset(_case)
    unset(_az_mqtt_size_defs)

    if("AZ_IOT_AZ_MQTT_MBEDTLS" IN_LIST _az_mqtt_adapter_defs)
        # The harness imports its PSA key with the mbedTLS install az_mqtt found.
        find_package(MbedTLS CONFIG QUIET)
    endif()
    foreach(_v 3 5)
        set(_t az_iot_conformance_az_mqtt_v${_v})
        add_executable(${_t} conformance/az_mqtt_main.c)
        target_link_libraries(${_t} PRIVATE az_iot_conformance az_iot_adapter_az_mqtt)
        target_compile_definitions(${_t} PRIVATE AZ_IOT_CONFORMANCE_AZ_MQTT_V=${_v})
        # The key-reference capability is declared only where the adapter honours it.
        if("AZ_IOT_AZ_MQTT_OPENSSL" IN_LIST _az_mqtt_adapter_defs)
            target_compile_definitions(${_t} PRIVATE AZ_IOT_AZ_MQTT_OPENSSL)
        endif()
        # And the PSA key route where the adapter's backend is mbedTLS.
        if("AZ_IOT_AZ_MQTT_MBEDTLS" IN_LIST _az_mqtt_adapter_defs)
            target_compile_definitions(${_t} PRIVATE AZ_IOT_AZ_MQTT_MBEDTLS)
            if(TARGET MbedTLS::mbedtls)
                target_link_libraries(${_t} PRIVATE MbedTLS::mbedtls)
            else()
                target_include_directories(${_t} SYSTEM PRIVATE ${MBEDTLS_INCLUDE_DIR})
                target_link_libraries(${_t} PRIVATE
                    ${MBEDTLS_SSL_LIB} ${MBEDTLS_X509_LIB} ${MBEDTLS_CRYPTO_LIB})
            endif()
        endif()
        az_iot_apply_warnings(${_t})
        if(AZ_IOT_BUILD_CONFORMANCE_TESTS)
            add_test(NAME ${_t} COMMAND ${_t})
        endif()
    endforeach()
    unset(_t)
    unset(_v)
    unset(_az_mqtt_adapter_defs)
endif()

# ---------------------------------------------------------------------------
# Real-stack reconnect integration test.
#
# Drives the core connection client's reconnect state machine over the GENUINE
# Paho adapter, using the in-process test proxy to induce a real network drop.
# This complements (does not replace) the fast, deterministic mock-based
# connection_client_test.
#
# It needs the same reachable broker the conformance suites need, so it is
# registered under the same option rather than a second knob a job could forget
# to set. Built everywhere regardless, so every compiler keeps checking it.
# ---------------------------------------------------------------------------
if(AZ_IOT_WITH_PAHO)
    az_iot_add_cmocka_test(az_iot_reconnect_integration
        integration/reconnect_real_stack_test.c NO_CTEST)
    target_include_directories(az_iot_reconnect_integration PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/conformance)
    target_link_libraries(az_iot_reconnect_integration PRIVATE
        az_iot_mqttv3 az_iot_adapter_paho az_iot_test_proxy az_iot_test_mqtt_server az_iot_test_support)
    if(UNIX)
        target_compile_definitions(az_iot_reconnect_integration PRIVATE
            _POSIX_C_SOURCE=200809L _DEFAULT_SOURCE)
    endif()
    if(AZ_IOT_BUILD_CONFORMANCE_TESTS)
        add_test(NAME az_iot_reconnect_integration COMMAND az_iot_reconnect_integration)
        set_tests_properties(az_iot_reconnect_integration PROPERTIES LABELS race)
    endif()

    # Teardown under load: disconnect() and destroy() while Paho threads are
    # still busy. Registered with the reconnect test, for the same broker.
    az_iot_add_cmocka_test(az_iot_paho_teardown_race
        integration/paho_teardown_race_test.c NO_CTEST)
    target_link_libraries(az_iot_paho_teardown_race PRIVATE
        az_iot_adapter_paho az_iot_test_support)
    if(AZ_IOT_BUILD_CONFORMANCE_TESTS)
        add_test(NAME az_iot_paho_teardown_race COMMAND az_iot_paho_teardown_race)
        set_tests_properties(az_iot_paho_teardown_race PROPERTIES LABELS race)
    endif()

    # A QoS 1 publish whose write fails: its packet id is reported and Paho frees what it stored
    # for retry once. The test is its own server, so it needs no broker. Built only with the
    # patched bundled Paho (patches/0003): any other Paho frees it twice. POSIX: it shuts down the
    # adapter's socket to fail the write.
    get_property(_az_iot_paho_patched GLOBAL PROPERTY AZ_IOT_PAHO_PATCHED)
    if(UNIX AND _az_iot_paho_patched)
        az_iot_add_cmocka_test(az_iot_paho_publish_write_error
            integration/paho_publish_write_error_test.c RACE)
        target_link_libraries(az_iot_paho_publish_write_error PRIVATE
            az_iot_adapter_paho az_iot_test_mqtt_server az_iot_test_support)
        target_compile_definitions(az_iot_paho_publish_write_error PRIVATE
            _POSIX_C_SOURCE=200809L _DEFAULT_SOURCE)
    endif()
endif()

# Fuzz targets: libFuzzer executables with AZ_IOT_BUILD_FUZZERS, corpus replays otherwise.
add_subdirectory(fuzz)

# The vendored azure-sdk-for-c's own unit tests (deps/azure-sdk-for-c/sdk/tests), from its
# unmodified CMake files. Its root CMakeLists.txt builds them with UNIT_TESTING, which also puts
# its strict warning flags on the libraries the SDK ships, so here they get the variables that
# option sets instead.
if(NOT AZ_IOT_USE_INSTALLED_AZURE_SDK_FOR_C)
    list(APPEND CMAKE_MODULE_PATH "${AZ_IOT_AZURE_SDK_FOR_C_DIR}/cmake-modules")
    set(CMOCKA_LIB cmocka)
    # Not cmocka's cached DEFAULT_C_COMPILE_FLAGS: upstream builds its tests without them.
    set(DEFAULT_C_COMPILE_FLAGS "")
    if(CMAKE_C_COMPILER_ID MATCHES "GNU")
        set(NO_CLOBBERED_WARNING "-Wno-clobbered")
    endif()
    foreach(_pal IN ITEMS az_win32 az_posix az_noplatform)
        if(TARGET ${_pal})
            set(PAL ${_pal})
        endif()
    endforeach()
    # Their cmake_minimum_required predates CMP0091, which would leave them on another MSVC
    # runtime than the libraries and cmocka.
    set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
    foreach(_suite IN ITEMS core iot/adu iot/common iot/hub iot/provisioning)
        add_subdirectory("${AZ_IOT_AZURE_SDK_FOR_C_DIR}/sdk/tests/${_suite}"
            "${CMAKE_CURRENT_BINARY_DIR}/azure-sdk-for-c/${_suite}")
    endforeach()
    unset(CMAKE_POLICY_DEFAULT_CMP0091)
    # Its private headers, which sdk/tests/core finds from CMAKE_SOURCE_DIR (c/ here).
    target_include_directories(az_core_test PRIVATE "${AZ_IOT_AZURE_SDK_FOR_C_DIR}/sdk/src/azure/core")
    # Upstream builds with the compiler's default dialect; its JSON tests use strdup().
    set_target_properties(az_core_test PROPERTIES C_EXTENSIONS ON)
    set(_tests az_core_test az_iot_adu_test az_iot_common_test az_iot_hub_test az_iot_provisioning_test)
    # The libraries' feature switches (PRECONDITIONS, LOGGING) are directory definitions there.
    get_directory_property(_definitions DIRECTORY "${AZ_IOT_AZURE_SDK_FOR_C_DIR}" COMPILE_DEFINITIONS)
    foreach(_test IN LISTS _tests)
        if(_definitions)
            target_compile_definitions(${_test} PRIVATE ${_definitions})
        endif()
        # Upstream registers its tests by bare executable name, which CTest looks up in the
        # test's own directory, not in CMAKE_RUNTIME_OUTPUT_DIRECTORY (Windows shared builds).
        get_target_property(_test_binary_dir ${_test} BINARY_DIR)
        set_target_properties(${_test} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${_test_binary_dir}")
        # Upstream's create_map_file passes ld64's -map to Clang; GNU ld rejects it.
        if(NOT APPLE)
            get_target_property(_link_options ${_test} LINK_OPTIONS)
            list(FILTER _link_options EXCLUDE REGEX "^-Wl,-map,")
            set_target_properties(${_test} PROPERTIES LINK_OPTIONS "${_link_options}")
        endif()
    endforeach()
    # A shared cmocka must sit next to them on Windows. az_iot_add_cmocka_test's POST_BUILD copy
    # only works in the directory that creates the target, so a custom target copies it here.
    if(WIN32 AND TARGET cmocka)
        get_target_property(_cmocka_type cmocka TYPE)
        if(_cmocka_type STREQUAL "SHARED_LIBRARY")
            # Not $<TARGET_FILE_DIR:test>: that would make this target depend on the tests.
            get_property(_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
            set(_config_subdirectory "")
            if(_multi_config)
                set(_config_subdirectory "/$<CONFIG>")
            endif()
            set(_copy_commands "")
            foreach(_test IN LISTS _tests)
                get_target_property(_test_binary_dir ${_test} BINARY_DIR)
                list(APPEND _copy_commands
                    COMMAND ${CMAKE_COMMAND} -E make_directory "${_test_binary_dir}${_config_subdirectory}"
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:cmocka> "${_test_binary_dir}${_config_subdirectory}")
            endforeach()
            add_custom_target(az_copy_cmocka_dll_to_azure_sdk_for_c_tests ${_copy_commands} VERBATIM)
            add_dependencies(az_copy_cmocka_dll_to_azure_sdk_for_c_tests cmocka)
            foreach(_test IN LISTS _tests)
                add_dependencies(${_test} az_copy_cmocka_dll_to_azure_sdk_for_c_tests)
            endforeach()
            unset(_copy_commands)
            unset(_config_subdirectory)
            unset(_multi_config)
        endif()
        unset(_cmocka_type)
    endif()
    unset(_tests)
    unset(_test)
    unset(_test_binary_dir)
    unset(_link_options)
    unset(_definitions)
    unset(_pal)
    unset(_suite)
endif()

# ---------------------------------------------------------------------------
# End-to-end (e2e) test suite.
#
# Built only when AZ_IOT_BUILD_E2E is ON (the e2e CI workflow sets it). The
# in-process cmocka suite (az_iot_tests_e2e) drives real-cloud scenarios against
# an Azure IoT Hub/DPS instance, playing both the device (shipping SDK) and the
# cloud (az_iot_e2e_service facade) halves. It needs Paho or az_mqtt (checked in
# cmake/az_iot_options.cmake); each suite that connects is built for each one.
# ---------------------------------------------------------------------------
if(AZ_IOT_BUILD_E2E)
    add_subdirectory(e2e)
endif()
