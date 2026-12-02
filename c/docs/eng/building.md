<!-- Copyright (c) Microsoft. All rights reserved.
     Licensed under the MIT license. See LICENSE file in the project root for full license information. -->

# Building, installing and verifying the C SDK

Build options, installation, the hardening applied to every build, and the MQTT adapter
conformance suite. For a first build, see the [samples overview](../../samples/README.md#build).

## Source layout

```
inc/azure/iot/      public headers
src/                core and mqttv3 feature clients
adapters/           MQTT adapters (Paho, az_mqtt), OpenSSL certificate provider,
                    crypto backends (OpenSSL, mbedTLS)
samples/            samples, one README each
tests/              unit, conformance, end-to-end and install tests
platforms/esp32/    ESP-IDF components
platforms/yocto/    Yocto layer
docs/               customer documentation; docs/eng for engineering documentation
cmake/, eng/        build helpers and CI scripts
```

`src/sources.cmake` lists the library sources. `src/CMakeLists.txt` and the
[ESP-IDF component](../../platforms/esp32/README.md) `azure-iot-sdk` both include it, so a
source added there is built by both.

## Install and consume

Building `c/` as the top-level CMake project installs static libraries, headers and the
`azure-iot-sdk` CMake package (`-DAZ_IOT_INSTALL=OFF` disables it). From `c/`:

```sh
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=<prefix>
cmake --build build/release
cmake --install build/release
```

```cmake
find_package(azure-iot-sdk CONFIG REQUIRED COMPONENTS mqttv3 adapter_paho)
target_link_libraries(app PRIVATE azure::iot::mqttv3 azure::iot::adapter_paho)
```

- Components: `core`, `mqttv3`, and each adapter built (`adapter_paho`,
  `adapter_az_mqtt`, `crypto_openssl`, `crypto_mbedtls`,
  `certificate_provider_managed`). An MQTT adapter's header is installed only with the adapter.
- azure-sdk-for-c ships in the package (headers under `include/azure-sdk-for-c`);
  Paho installs its own `eclipse-paho-mqtt-c` package into the same prefix.
- OpenSSL, and mbedTLS for `crypto_mbedtls`, must be findable by the consumer.
- MSVC: the libraries use the static CRT; set
  `CMAKE_MSVC_RUNTIME_LIBRARY` to `MultiThreaded$<$<CONFIG:Debug>:Debug>`.
- `-DBUILD_SHARED_LIBS=ON` builds `core` and `mqttv3` as shared
  libraries. There is no ABI guarantee between releases: rebuild the application
  whenever the library is updated ([struct_versioning.md](../../docs/struct_versioning.md)).

pkg-config (not MSVC): one `azure-iot-sdk-<component>.pc` per component.
Adapters are always static, so pass `--static` when using one; OpenSSL's and
mbedTLS's `.pc` files must be on `PKG_CONFIG_PATH`. With shared libraries
outside the loader's search path, set `LD_LIBRARY_PATH` or an rpath at run time.

```sh
cc app.c $(pkg-config --static --cflags --libs azure-iot-sdk-mqttv3 azure-iot-sdk-adapter_paho)
```

Yocto: [platforms/yocto/meta-azure-iot-sdk](../../platforms/yocto/meta-azure-iot-sdk/README.md) (scarthgap).

[tests/install](../../tests/install/CMakeLists.txt) is a consumer that CI builds against the installed package,
with CMake and with pkg-config alone ([pkg-config-test.sh](../../tests/install/pkg-config-test.sh)).
[tests/subproject](../../tests/subproject/CMakeLists.txt) builds the same sources with this tree added via `add_subdirectory()`.

## Building without Paho

`-DAZ_IOT_WITH_PAHO=OFF -DAZ_IOT_WITH_AZ_MQTT=ON` builds the SDK, its tests and every sample that
connects on the az_mqtt adapter, with no Paho source, header or library
([samples](../../samples/README.md#build)). Without OpenSSL (`AZ_IOT_AZ_MQTT_TLS=mbedtls`,
`AZ_IOT_WITH_CRYPTO_OPENSSL=OFF`, `AZ_IOT_WITH_CERT_PROVIDER_MANAGED=OFF`), the samples that need
OpenSSL are not built. The end-to-end suites run over az_mqtt too
([end-to-end tests](end-to-end-tests.md)). `AZ_IOT_BUILD_E2E` without Paho or az_mqtt, and
`AZ_IOT_BUILD_PKCS11_TESTS` (Paho's key-custody tests) without Paho, fail the configure step, as
do the `AZ_IOT_BUILD_E2E_*` options without `AZ_IOT_BUILD_E2E`.

### Dependency check

`eng/check-dependencies.cmake` fails when a build tree depends on a library it was configured
without (`paho`, `az_mqtt`, `rust_mqtt`, `openssl`, `mbedtls`, `curl`). It checks every first-party
target's sources, include directories, definitions, link inputs and target dependencies (CMake File
API), the headers compiled in (Ninja), the binaries' needed libraries and symbols, fetched copies
under `_deps/`, and optionally an install prefix. CI runs it on every build leg.
`rust_mqtt` remains a forbidden-dependency pattern to guard against reintroducing the removed
adapter. Every PR and main build runs the install matrix, which checks that the build and package
contain no Rust MQTT adapter artifacts and that requesting its CMake component fails.

```sh
cmake -DBUILD_DIR=build/x -DMODE=prepare -P eng/check-dependencies.cmake   # before configuring
cmake -S . -B build/x -G Ninja -DAZ_IOT_WITH_PAHO=OFF -DAZ_IOT_WITH_AZ_MQTT=ON
cmake --build build/x
cmake -DBUILD_DIR=build/x -DFORBID=paho -P eng/check-dependencies.cmake
```

Options: `CONFIG` (multi-config generators), `INSTALL_PREFIX`, `EXPECT_SAMPLES` (adapters every
sample must be built for) and `EXPECT_SAMPLES_EXCEPT`, `EXPECT_FAIL=ON` (a negative control that
must find a violation). Needs a Ninja generator; on Windows, `dumpbin` on `PATH`.

## Build hardening

Builds are hardened by default (`AZ_IOT_ENABLE_HARDENING=ON`); see
[cmake/az_iot_hardening.cmake](../../cmake/az_iot_hardening.cmake).

GCC and Clang:

| Flag | Effect | When |
|---|---|---|
| `-fstack-protector-strong` | Stack canaries | Always |
| `-fstack-clash-protection` | Stack clash probing | Always |
| `-fcf-protection` | Control-flow enforcement (CET) | x86 only |
| `-Wformat -Werror=format-security` | Non-literal format strings are errors | Always |
| `-D_FORTIFY_SOURCE=2` | Checked libc calls | `Release`, `RelWithDebInfo`, `MinSizeRel` |
| PIE, `-z relro -z now` | Position-independent code, read-only relocations | Always |
| `-z noexecstack` | Non-executable stack | Always |

MSVC (`/GS`, `/DYNAMICBASE`, `/NXCOMPAT` and `/HIGHENTROPYVA` are already on by default):

| Flag | Effect | When |
|---|---|---|
| `/guard:cf` | Control Flow Guard | Always |
| `/CETCOMPAT` | CET shadow stack compatible | x64 only |
| `/sdl` | Security-relevant warnings are errors | First-party targets only |

Each flag is probed first and skipped if the toolchain does not support it.

Also on MSVC, independent of `AZ_IOT_ENABLE_HARDENING` (top-level [CMakeLists.txt](../../CMakeLists.txt),
[cmake/compiler_warnings.cmake](../../cmake/compiler_warnings.cmake)), as BinSkim requires:

| Flag | Effect | When |
|---|---|---|
| `/INCREMENTAL:NO`, `/OPT:REF`, `/OPT:ICF` | No incremental linking; unreferenced code removed, identical COMDATs folded | All but `Debug` |
| `/W3` | Warning level for the third-party dependencies (azure-sdk-for-c, Paho), which otherwise build at `/W1`; first-party targets use `/W4` | Always |

**Scope.** The flags apply to the SDK, its samples and tests, and the third-party
dependencies it builds (azure-sdk-for-c, Paho), except `/sdl`, which the dependencies do not build
cleanly with. They are not exported: a parent project that adds this
tree with `add_subdirectory()`/`FetchContent`, or consumes the installed package, keeps
its own flags.

**Turning it off.** It is all or nothing; individual flags cannot be removed through
`CMAKE_C_FLAGS`, because the SDK's flags come later on the command line.

- Command line: `cmake --preset linux-gcc-debug -DAZ_IOT_ENABLE_HARDENING=OFF`
- Parent project, before adding the SDK:
  ```cmake
  set(AZ_IOT_ENABLE_HARDENING OFF)
  add_subdirectory(azure-iot-sdk/c)
  ```
- Personal preset, in an untracked `CMakeUserPresets.json` next to `CMakePresets.json`:
  ```json
  {
    "version": 6,
    "configurePresets": [
      {
        "name": "linux-gcc-debug-relaxed",
        "inherits": "linux-gcc-debug",
        "binaryDir": "${sourceDir}/build/linux-gcc-debug-relaxed",
        "cacheVariables": {
          "AZ_IOT_ENABLE_HARDENING": "OFF",
          "AZ_IOT_WARNINGS_AS_ERRORS": "OFF"
        }
      }
    ]
  }
  ```

`AZ_IOT_WARNINGS_AS_ERRORS=OFF` drops `-Werror`/`/WX` only; `-Werror=format-security`
and `/sdl` belong to hardening. Package builds that inject their own hardening flags (e.g. Debian,
Yocto) can set `AZ_IOT_ENABLE_HARDENING=OFF` to avoid duplicates.

**Verifying.** `eng/check-hardening.sh <build-dir>` fails any ELF executable or shared
library without PIE (executables), RELRO, `BIND_NOW` or a non-executable stack. The stack
protector check is weaker: it covers first-party executables only (not shared libraries),
reports each one without a canary reference, and fails only if none has one; a binary with
no function that needs a canary legitimately has none. On Windows (from a Visual Studio
developer shell, in Git Bash) it uses `dumpbin` and fails any `.exe`/`.dll` without Control
Flow Guard, ASLR or DEP, and, on x64, high entropy VA or CET compatibility. CI runs it on
gcc and clang, static and shared (`hardening-linux` in `ci-c.yml`), and on MSVC, static
and shared (`hardening-windows`).

## GA scope

`main` carries the GA features only; software updates and the MQTT 5 hub clients live on
`releases/public-preview`. [`eng/check-ga-scope.sh`](../../eng/check-ga-scope.sh) fails, listing
`file:line`, when tracked content in `c/`, the C workflows or the C instructions names a non-GA
feature, file names included. Its allowlists, each entry with its reason, keep the preview-only
workflows that must stay on `main` for `workflow_dispatch`, the DPS connection profile value
that `main` rejects and its test, and, for MQTT 5 only, the vendored `deps/az_mqtt`, whose MQTT 5
client the SDK builds without (CMake and ESP-IDF). CI runs it in the `conventions` job of `ci-c.yml`, on every pull request that touches what it scans;
`releases/public-preview` reverts it together with the removals.

```sh
bash eng/check-ga-scope.sh                       # every category
bash eng/check-ga-scope.sh --only su             # one category (see the script header)
bash eng/check-ga-scope.sh --self-test
```

## Race detection

Tests that start threads are registered with `az_iot_add_cmocka_test(<name> RACE ...)`, which
labels them `race` in CTest. [`eng/run-race-detectors.sh`](../../eng/run-race-detectors.sh)
runs each of them under valgrind's helgrind or DRD:

```sh
bash eng/run-race-detectors.sh helgrind   # or drd; optional second argument: build directory
```

Tests run in parallel, `AZ_IOT_RACE_JOBS` (default: CPU count) at a time; valgrind runs a
process's threads one at a time, so each process uses one CPU. Tests also labelled `shardable`
(the Paho conformance suites) are split into `AZ_IOT_RACE_SHARDS` (default 4) processes through
`AZ_IOT_TEST_SHARD=<index>/<count>` ([`tests/support/test_shard.h`](../../tests/support/test_shard.h)),
which runs every `<count>`-th test of the executable starting at `<index>`.
`AZ_IOT_RACE_SHARDS=1 AZ_IOT_RACE_JOBS=1` runs one whole test at a time.

A test fails on any reported error, on its own failure, or when valgrind ends without an
`ERROR SUMMARY`. Logs are written to `<build-dir>/race-logs/<tool>/`, one per process. Each log lists every
suppression used (`-s`). Suppressions live in `eng/sanitizers/{helgrind,drd}.supp`. They may
name third-party code only, and each needs a comment giving its upstream reference;
[`eng/check-race-suppressions.sh`](../../eng/check-race-suppressions.sh) enforces this.
CI runs both tools on every change to `c/` (`race-detector` in `ci-c.yml`), and ThreadSanitizer
over all tests (below).

With `-DAZ_IOT_BUILD_CONFORMANCE_TESTS=ON` the real-stack tests are labelled `race` too: the Paho
conformance suites, `az_iot_reconnect_integration` and `az_iot_paho_teardown_race`. They need the
broker described under the conformance suite below. `az_iot_paho_publish_write_error` (POSIX, bundled Paho) is
labelled `race` too and needs no broker: it is its own server. The tools slow them ~10-50x, so set
`AZ_IOT_TEST_TIMEOUT_SCALE` (1-100, default 1): it multiplies their wait budgets and nothing else.
CI sets 30. Paho 1.3.16 reads and writes some thread flags and thread ids without its own lock;
the entries in `drd.supp` and `helgrind.supp` cover those frames only.

The tools see pthread locks only. The file sink's atomic spin lock is described to them by
`-DAZ_IOT_RACE_ANNOTATIONS=ON` (needs `<valgrind/helgrind.h>`; no effect outside valgrind), which the
CI job sets. Without it, a race-labelled test that logs to a file sink reports false races.

### ThreadSanitizer

The `tsan-linux` job in `ci-c.yml` builds everything, Paho included, with `-fsanitize=thread` and
runs the whole CTest set against the broker, with `AZ_IOT_TEST_TIMEOUT_SCALE=10`. A report fails
the test (`exitcode=66`). TSan understands C11 atomics, so it needs no annotations. Locally:

```sh
cmake --preset linux-gcc-debug -B build/tsan -DAZ_IOT_WITH_AZ_MQTT=ON \
  -DCMAKE_C_FLAGS="-D_GNU_SOURCE -fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread
cmake --build build/tsan
sudo sysctl -w vm.mmap_rnd_bits=28   # TSan refuses the default ASLR entropy on newer kernels
TSAN_OPTIONS=suppressions=$PWD/eng/sanitizers/tsan.supp ctest --test-dir build/tsan
```

Suppressions live in `eng/sanitizers/tsan.supp`. TSan matches a `race:` name in any frame of
either stack, and Paho's threads call into the SDK, so entries name a third-party global variable,
never a function, from a reviewed list in `eng/check-race-suppressions.sh`, and no substring of
SDK code (TSan matches patterns as substrings). The script enforces this.

## MQTT adapter conformance suite

[`tests/conformance/`](../../tests/conformance/) is a reusable test suite that drives an MQTT
adapter only through the `az_iot_mqtt_iface` interface. `az_iot_conformance_paho_v3` runs it
against the bundled Paho adapter. To run it against your own
adapter, see [Bring your own MQTT client](../how_to_byo_mqtt_client.md).

It needs a reachable MQTT broker:

```sh
export AZ_IOT_MQTT_BROKER_HOST=localhost
export AZ_IOT_MQTT_BROKER_PORT=1883
export AZ_IOT_CONFORMANCE_ALLOW_UNPROVEN=1   # no PKCS#11 token: see below
cmake --preset linux-gcc-debug
cmake --build --preset linux-gcc-debug --target az_iot_tests_conformance_capability \
    az_iot_conformance_paho_v3 az_iot_conformance_paho_sign_negative
ctest --preset linux-gcc-debug --output-on-failure -R conformance
```

The tests are registered only with `-DAZ_IOT_BUILD_CONFORMANCE_TESTS=ON`, which the Linux presets
set. Once registered, an unset `AZ_IOT_MQTT_BROKER_HOST` is a failure, not a skip. The Paho
harness declares the key-custody capability; without a PKCS#11 token and certificate to prove it,
the suite fails unless `AZ_IOT_CONFORMANCE_ALLOW_UNPROVEN=1` is set. CI runs an
`eclipse-mosquitto:2` broker.
