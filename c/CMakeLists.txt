# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

cmake_minimum_required(VERSION 3.21)

# The version comes from az_iot_version.h, the single source of truth (non-CMake
# builds such as ESP-IDF compile it directly). project() takes only the numeric
# part; AZ_IOT_VERSION_FULL carries the pre-release label too.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/inc/azure/iot/az_iot_version.h" _az_iot_ver_lines
    REGEX "^#define AZ_IOT_VERSION_(STRING|MAJOR|MINOR|PATCH|PRERELEASE) ")
foreach(_l IN LISTS _az_iot_ver_lines)
    if(_l MATCHES "^#define AZ_IOT_VERSION_([A-Z]+) \"?([^\"]*)\"?$")
        set(_az_iot_ver_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
endforeach()
set(_az_iot_ver_expected "${_az_iot_ver_MAJOR}.${_az_iot_ver_MINOR}.${_az_iot_ver_PATCH}")
if(DEFINED _az_iot_ver_PRERELEASE)
    string(APPEND _az_iot_ver_expected "-${_az_iot_ver_PRERELEASE}")
endif()
# SemVer 2.0.0 without build metadata; keep in sync with eng/check-version.sh.
set(_az_iot_ver_num "(0|[1-9][0-9]*)")
set(_az_iot_ver_id "(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*)")
if(NOT _az_iot_ver_STRING MATCHES
   "^${_az_iot_ver_num}\\.${_az_iot_ver_num}\\.${_az_iot_ver_num}(-${_az_iot_ver_id}(\\.${_az_iot_ver_id})*)?$")
    message(FATAL_ERROR "az_iot_version.h: AZ_IOT_VERSION_STRING \"${_az_iot_ver_STRING}\" "
        "is not a valid SemVer MAJOR.MINOR.PATCH[-PRERELEASE].")
endif()
if(NOT _az_iot_ver_STRING STREQUAL _az_iot_ver_expected)
    message(FATAL_ERROR "az_iot_version.h: AZ_IOT_VERSION_STRING \"${_az_iot_ver_STRING}\" "
        "does not match the component macros (\"${_az_iot_ver_expected}\").")
endif()
set(AZ_IOT_VERSION_FULL "${_az_iot_ver_STRING}")

project(azure-iot-sdk
    VERSION ${_az_iot_ver_MAJOR}.${_az_iot_ver_MINOR}.${_az_iot_ver_PATCH}
    DESCRIPTION "C99 client SDK for Azure IoT Hub (MQTTv3 + MQTTv5)"
    LANGUAGES C
)

# Re-configure when the version header changes.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/inc/azure/iot/az_iot_version.h")

# C99 is the baseline. Overridable (-DCMAKE_C_STANDARD=11|17|23) so CI can
# check forward compatibility with later standards.
if(NOT DEFINED CMAKE_C_STANDARD)
    set(CMAKE_C_STANDARD 99)
endif()
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Keep MSVC C runtime aligned across this project and its dependencies.
# We use /MT[d] (static CRT) to match azure-sdk-for-c and produce self-contained
# binaries with no Visual C++ Redistributable dependency.
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# MSVC optimized builds: no incremental linking, unreferenced code removed and identical
# COMDATs folded (BinSkim BA6001, BA6004, BA6005). CMake's RelWithDebInfo links /INCREMENTAL,
# and /DEBUG turns /OPT:REF and /OPT:ICF off.
if(MSVC)
    foreach(_kind IN ITEMS EXE SHARED MODULE)
        string(REGEX REPLACE "/INCREMENTAL(:YES)?( |$)" "/INCREMENTAL:NO\\2"
            CMAKE_${_kind}_LINKER_FLAGS_RELWITHDEBINFO "${CMAKE_${_kind}_LINKER_FLAGS_RELWITHDEBINFO}")
    endforeach()
    unset(_kind)
    add_link_options("$<$<NOT:$<CONFIG:Debug>>:/OPT:REF;/OPT:ICF>")
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Windows finds DLLs next to the executable: keep them together.
if(WIN32 AND BUILD_SHARED_LIBS AND NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
endif()

include(az_iot_options)
include(az_iot_su_limits)
include(compiler_warnings)
include(az_iot_coverage)
# Before any dependency is added, so dependencies are hardened too.
include(az_iot_hardening)

# azure-sdk-for-c is a mandatory dependency, vendored in deps/azure-sdk-for-c (VENDORED.md).
#   az::core                 — spans, JSON, log, contexts, result codes.
#   az::iot::hub             — MQTTv3 hub MQTT topic build/parse.
#   az::iot::provisioning    — Azure DPS MQTT topic build/parse.
# All three are MQTT-stack-agnostic; we feed their topic strings into our
# adapter. AZ_IOT_USE_INSTALLED_AZURE_SDK_FOR_C uses an installed copy instead.
set(AZ_IOT_AZURE_SDK_FOR_C_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps/azure-sdk-for-c")
if(AZ_IOT_USE_INSTALLED_AZURE_SDK_FOR_C)
    # The vendored version (deps/azure-sdk-for-c/sdk/inc/azure/core/az_version.h), or a later one.
    find_package(azure-sdk-for-c 1.6.0 REQUIRED)
    message(STATUS "Using installed azure-sdk-for-c ${azure-sdk-for-c_VERSION} (${AZURE_SDK_FOR_C_INCLUDE_DIR})")
else()
    # Disable the parts we never use to keep the build small.
    set(AZ_NO_PRECONDITION_CHECKING OFF CACHE BOOL "" FORCE)
    set(WARNINGS_AS_ERRORS         OFF CACHE BOOL "" FORCE)
    set(UNIT_TESTING               OFF CACHE BOOL "" FORCE)
    set(TRANSPORT_CURL             OFF CACHE BOOL "" FORCE)
    if(WIN32)
        set(AZ_PLATFORM_IMPL "WIN32" CACHE STRING "" FORCE)
    elseif(UNIX)
        set(AZ_PLATFORM_IMPL "POSIX" CACHE STRING "" FORCE)
    endif()

    # Always static: az_core and its platform library depend on each other, which
    # CMake allows only between static libraries. Position-independent in a shared
    # build, so it links into our shared libraries.
    set(_az_iot_shared "${BUILD_SHARED_LIBS}")
    set(BUILD_SHARED_LIBS OFF)
    set(_az_iot_pic "${CMAKE_POSITION_INDEPENDENT_CODE}")
    if(_az_iot_shared)
        set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    endif()
    add_subdirectory("${AZ_IOT_AZURE_SDK_FOR_C_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/deps/azure-sdk-for-c")
    set(BUILD_SHARED_LIBS "${_az_iot_shared}")
    set(CMAKE_POSITION_INDEPENDENT_CODE "${_az_iot_pic}")
    unset(_az_iot_shared)
    unset(_az_iot_pic)

    # az_posix.c uses usleep()/useconds_t which require POSIX feature-test macros
    # under glibc on modern Ubuntu. Upstream doesn't set them; inject here.
    if(TARGET az_posix)
        target_compile_definitions(az_posix PRIVATE _DEFAULT_SOURCE _POSIX_C_SOURCE=200809L)
    endif()

    az_iot_apply_dependency_warnings(az_core az_iot_common az_iot_hub az_iot_provisioning az_win32 az_nohttp)

    # Treat azure-sdk-for-c headers as SYSTEM so our strict warnings don't flag
    # upstream code (e.g. legacy "func()" declarations vs -Wstrict-prototypes).
    foreach(_az_tgt IN ITEMS az_core az_iot_common az_iot_hub az_iot_provisioning az_win32 az_posix az_nohttp)
        if(TARGET ${_az_tgt})
            get_target_property(_az_inc ${_az_tgt} INTERFACE_INCLUDE_DIRECTORIES)
            if(_az_inc)
                set_target_properties(${_az_tgt} PROPERTIES
                    INTERFACE_INCLUDE_DIRECTORIES ""
                    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_az_inc}")
                target_include_directories(${_az_tgt} SYSTEM INTERFACE ${_az_inc})
            endif()
        endif()
    endforeach()
endif()

# azure-sdk-for-c uses cmake_minimum_required(3.10) which downgrades CMP0091,
# so MSVC_RUNTIME_LIBRARY is not honored for its targets. Its own
# eng/cmake/global_compile_options.cmake injects raw /MT[d] flags via
# add_compile_options(), which is fine — we now match that choice.

add_subdirectory(src)

if(AZ_IOT_WITH_PAHO)
    add_subdirectory(adapters/paho)
endif()

if(AZ_IOT_WITH_AZ_MQTT)
    add_subdirectory(adapters/az_mqtt)
endif()

if(AZ_IOT_WITH_CRYPTO_OPENSSL)
    add_subdirectory(adapters/crypto_openssl)
endif()

if(AZ_IOT_WITH_CRYPTO_MBEDTLS)
    add_subdirectory(adapters/crypto_mbedtls)
endif()

if(AZ_IOT_WITH_CERT_PROVIDER_MANAGED)
    add_subdirectory(adapters/cert_openssl)
endif()

if(AZ_IOT_WITH_SU_DELTA)
    add_subdirectory(adapters/su/delta)
endif()

if(AZ_IOT_BUILD_SAMPLES)
    add_subdirectory(samples)
endif()

if(AZ_IOT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Declared last so it sees every instrumented target.
az_iot_add_coverage_target()

include(az_iot_install)
