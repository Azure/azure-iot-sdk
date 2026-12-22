# azure-sdk-for-c (vendored)

Azure SDK for Embedded C: az_core (spans, JSON, logging), az_iot hub and provisioning, and their
platform layers. Its repository, [Azure/azure-sdk-for-c](https://github.com/Azure/azure-sdk-for-c),
is archived.

- Source: azure-sdk-for-c commit `19d99b758986eed912112786cc17ae6523bb24a5` (main, after 1.5.0;
  `AZ_SDK_VERSION_STRING` `1.6.0-beta.1`). Files are unmodified, except the root `CMakeLists.txt`
  and the changes listed under [Changes](#changes).
- Imported: `LICENSE`, `NOTICE.txt`, `sdk/inc/`, `sdk/src/` (core, iot, platform), the unit tests
  `sdk/tests/core/` and `sdk/tests/iot/`, and the CMake files they need: `cmake-modules/`
  (`AddCMockaTest`, `CheckAndIncludeCodeCov`, `CodeCoverage`, `CreateCodeCoverageTargets`,
  `create_map_file`) and `eng/cmake/global_compile_options.cmake`.
- Root `CMakeLists.txt`: upstream's without the vcpkg integration (`AzureVcpkg`), the samples and
  the `TRANSPORT_PAHO` option, which only selected samples. Other options, targets (`az_core`,
  `az_iot_common`, `az_iot_hub`, `az_iot_provisioning`, `az_iot_adu`, the platform libraries) and
  aliases (`az::core`, `az::iot::*`) are upstream's, so `add_subdirectory()` of this folder works
  as it did with the upstream repository.
- Not imported: samples, docs, `eng/` (CI, scripts, `eng/common`) other than the file above, vcpkg
  files, the other `cmake-modules`, and the repository files (README, CHANGELOG, CI).

In [Azure/azure-iot-sdk](https://github.com/Azure/azure-iot-sdk) this folder is
`c/deps/azure-sdk-for-c`. It is built by `c/CMakeLists.txt` unless
`AZ_IOT_USE_INSTALLED_AZURE_SDK_FOR_C` is on, and by the ESP-IDF component
`c/platforms/esp32/components/azure-sdk-for-c`. The upstream unit tests are built and run with the
SDK's (`AZ_IOT_BUILD_TESTS`, see `c/tests/CMakeLists.txt`).

## Branch `deps/azure-sdk-for-c`

Branch [`deps/azure-sdk-for-c`](https://github.com/Azure/azure-iot-sdk/tree/deps/azure-sdk-for-c)
holds this folder as its root, the layout of the upstream repository, for projects that used the
upstream repository as a git submodule:

```
[submodule "azure-sdk-for-c"]
	path = <path>
	url = https://github.com/Azure/azure-iot-sdk.git
	branch = deps/azure-sdk-for-c
	shallow = true
```

The workflow `.github/workflows/mirror-azure-sdk-for-c.yml` updates it from `main` with
`git subtree split` whenever this folder changes. Its history only moves forward: it is never
force-pushed or rewritten, so submodule commits recorded elsewhere stay reachable.

## Updating

Change files here only to fix the SDK; record each change in this file.

## Changes

- `az_span_atod` (and so `az_json_token_get_double`) returns `AZ_ERROR_UNEXPECTED_CHAR` for input
  longer than 99 characters, instead of failing a precondition with preconditions on, or parsing
  with an invalid `sscanf` format with preconditions off.
