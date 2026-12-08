<!--
Copyright (c) Microsoft. All rights reserved.
Licensed under the MIT license. See LICENSE file in the project root for full license information.
-->

# Software Updates Sample - Simulated Regular Install on PC

This sample runs the **entire** software updates on-device workflow end-to-end
against a real service, but with **simulated** download/install hooks so it is
safe to run on a dev box or in CI — it never touches real firmware.

## Sample features
- Target Platforms: **Linux** and **Windows**.
- Shows regular updates only (requestSoftwareUpdates), for a device that has
  registered and so has a device record. For a day-0 device, see
  [simulated_onboarding](../simulated_onboarding/README.md).
- Checks at startup, again after each applied update recorded as installed until there is none, and
  every `AZ_IOT_SU_POLL_INTERVAL_S` (default 4 h)
- Reports the applied update as installed, so the next check asks for what
  comes after it
- Simulated download and install steps
- Requires Azure Device Provisioning service
- Requires an Azure IoT Hub service

### What is real vs. simulated

The simulated hooks are shared with the onboarding sample, in
[../common/su_sim.c](../common/su_sim.c).

| Concern | Behavior |
|---|---|
| Connection, update request/response, manifest receipt, status reporting | **Real** (Paho MQTT adapter, real DPS endpoint) |
| Manifest JWS signature verification | **Real** (OpenSSL crypto backend, real root keys) |
| `download_fn` | **Simulated** — synthesizes deterministic (zero-filled) payload bytes of the manifest-declared size, also written to `SU_SIM_FILE_DIR` when set; serves `SU_SIM_DETACHED_MANIFEST_FILE` for a [mini manifest](#mini-manifests) |
| `read_file_fn` | **Simulated** — serves the same deterministic bytes back (or the detached manifest file) so core can run the **real** streaming SHA-256 hash check |
| `install_fn` / `apply_fn` / `backup_fn` / `restore_fn` | **Simulated** — log only; optional forced failure or reboot |
| `is_installed_fn` | Reports "already installed" for a manifest whose update id equals the installed one; the workflow then ends as skipped |
| `persist_workflow_state_fn` / `load_workflow_state_fn` | Read/write the resume blob to a file so `resume()` can be exercised; written atomically and durably (`sample_file_write_atomically()`), so a crash leaves the previous blob, never a partial one |

The simulated update payload is **zero-filled** on purpose: the device synthesizes
the same zero bytes the import manifest declares, so the **real** per-file SHA-256
check passes. Random content would not match.

An update must declare `compatibility` matching the first two rows to be
offered (see [main.c](main.c)):

| Property | Value | Overridden by | Matched? |
|---|---|---|---|
| Manufacturer | `Contoso` | `AZ_IOT_SU_MANUFACTURER` | yes |
| Model | `SU-Sim` | `AZ_IOT_SU_MODEL` | yes |
| Installed update id | `{ provider: Contoso, name: SU-Sim, version: 1.0.0 }` | `AZ_IOT_SU_INSTALLED_PROVIDER` / `_NAME` / `_VERSION` | no — sent on every check; replaced after a successful update |

The sample prints what it reported at startup, so a mismatch is visible rather
than silent.

### Mini manifests

When an update's manifest is over 4,096 bytes, Device Update sends a mini manifest: the full
manifest is in a detached manifest file, which the client downloads first, in
`VerifyingManifest`. Its content cannot be synthesized, so the sample serves
`SU_SIM_DETACHED_MANIFEST_FILE`, a copy of that file. Without it the download fails, and the
sample prints the file's URL. Save it, restart the sample and retry the deployment:

```bash
curl -o ./detached_manifest.json '<URL printed by the sample>'
SU_SIM_DETACHED_MANIFEST_FILE=./detached_manifest.json ./az_iot_sample_simulated_regular
```

[http_download](../http_download/README.md) downloads it for real.

## Service requirements
- Azure Device Provisioning service
- Azure IoT Hub, linked to the device's enrollment
- Azure Device Update service

### Why is an IoT Hub required?

The regular route is served only for a device with a device record, and
registration is what creates it. So the sample does not set
`dps.provision_only`: it registers through DPS and connects to its assigned hub.

The update checks and status reports still run on the provisioning session, not
the hub session. The first check is asked before the device registers, on the
first provisioning session; later ones run on a provisioning session the SDK
reopens on demand.

On a device that has never registered, the first check is rejected
(`INVALID_REQUEST`, no device record). The sample prints that, registers, and
the next check succeeds.

## Configure

The sample [reads](../../../common/sample_utils.c) these environment variables:

| Variable | Required | Meaning |
|---|---|---|
| `AZ_IOT_DPS_ID_SCOPE` | yes | DPS ID scope |
| `AZ_IOT_DPS_REGISTRATION_ID` | yes | Registration id / device id |
| `AZ_IOT_CLIENT_CERT` | yes | Path to the device certificate PEM |
| `AZ_IOT_CLIENT_KEY` | yes | Path to the device private key PEM. A key file is for development; see [Production keys](../../../../docs/connecting.md#production-keys) |
| `AZ_IOT_TRUSTED_CA` | yes | Trusted CA bundle, e.g. `/etc/ssl/certs/ca-certificates.crt` |
| `AZ_IOT_DPS_GLOBAL_ENDPOINT` | no | The provisioning endpoint to use. Unset means the SDK default, `global.azure-devices-provisioning.net`; set it when your environment uses a different one. Leaving it unset for an environment that needs it fails as a repeating `TCP/TLS connect failure` against the default host. |

**Matched against a deployed update.** These are the device's *compatibility
properties*. A value that does not match the imported update is answered
"nothing for me", which looks exactly like "nothing deployed", so the sample
prints what it reported at startup. It sends no custom compatibility
properties; configure them in [main.c](main.c) if the imported update
requires them.

| Variable | Default |
|---|---|
| `AZ_IOT_SU_MANUFACTURER` | `Contoso` |
| `AZ_IOT_SU_MODEL` | `SU-Sim` |

**Installed.** The update id installed at startup. It is sent on every check,
which is how the service knows what to offer next, and an offered update with
this id is skipped as already installed. After an update succeeds the sample
replaces it, in memory only: a restart starts from these values again.

| Variable | Default |
|---|---|
| `AZ_IOT_SU_INSTALLED_PROVIDER` | `Contoso` |
| `AZ_IOT_SU_INSTALLED_NAME` | `SU-Sim` |
| `AZ_IOT_SU_INSTALLED_VERSION` | `1.0.0` |

```bash
export AZ_IOT_DPS_ID_SCOPE='<id-scope>'
export AZ_IOT_DPS_REGISTRATION_ID='<registration-id>'
export AZ_IOT_CLIENT_CERT="$PWD/device-cert.pem"
export AZ_IOT_CLIENT_KEY="$PWD/device-key.pem"
export AZ_IOT_TRUSTED_CA='/etc/ssl/certs/ca-certificates.crt'
# Only when your provisioning service is not on the default global endpoint:
# export AZ_IOT_DPS_GLOBAL_ENDPOINT='<dps-global-endpoint>'
```

PowerShell:

```powershell
$env:AZ_IOT_DPS_ID_SCOPE        = '<id-scope>'
$env:AZ_IOT_DPS_REGISTRATION_ID = '<registration-id>'
$env:AZ_IOT_CLIENT_CERT         = "$PWD\device-cert.pem"
$env:AZ_IOT_CLIENT_KEY          = "$PWD\device-key.pem"
$env:AZ_IOT_TRUSTED_CA          = "$PWD\ca.pem"
# Only when your provisioning service is not on the default global endpoint:
# $env:AZ_IOT_DPS_GLOBAL_ENDPOINT = '<dps-global-endpoint>'
```

> Manifest signatures are verified against Microsoft's root keys: the sample uses
> `az_iot_su_microsoft_root_keys()`, Microsoft's published software updates production roots
> compiled into the SDK — see [Root keys](#root-keys) below.

### Simulation knobs

Set them in the shell that runs the sample. `SU_SIM_FAIL_STEP`, `SU_SIM_HASH_MISMATCH`, `SU_SIM_REBOOT`, `SU_SIM_DELAY_MS` and `AZ_IOT_PAHO_TRACE` are off by default; the other defaults are in the table:

| Variable | Effect |
|---|---|
| `SU_SIM_FAIL_STEP=<n>` | Force `install_fn` to fail at 1-based step *n* (exercises per-step result accumulation + reverse-order rollback) |
| `SU_SIM_HASH_MISMATCH=1` | Corrupt the synthesized payload to drive the per-file hash-verification failure path |
| `SU_SIM_REBOOT=1` | `install_fn` returns `REBOOT_REQUIRED`; the sample **exits** once the state is persisted (while the write fails the client retries it; if it gives up, the update is rolled back and reported FAILED). Re-run it (without this knob) to `resume()` and finish the workflow; that run skips the startup check (a new workflow would supersede the resumed one); the next poll asks |
| `SU_SIM_DELAY_MS=<ms>` | Per-download delay so progress is observable |
| `SU_SIM_STATE_FILE=<path>` | Resume blob path (default `./su_sim_regular_state.blob`, distinct from the onboarding sample's) |
| `SU_SIM_FILE_DIR=<dir>` | Existing directory: the simulated download also writes the synthesized files there, named by file id. Registers the delta handler; see [Delta updates](#delta-updates) |
| `SU_SIM_DELTA_CACHE_DIR=<dir>` | The delta handler's source cache (default `./su_sim_source_cache`) |
| `SU_SIM_DETACHED_MANIFEST_FILE=<path>` | Copy of a mini manifest's detached manifest file; see [Mini manifests](#mini-manifests) |
| `AZ_IOT_SU_POLL_INTERVAL_S=<s>` | Seconds between update checks (default `14400`, 4 h); `0` checks only at startup and after an applied update. Checks and reports from all devices share the provisioning service's request budget, which plans for one check per device every 4 hours, so keep short intervals for testing. A check not answered within half the interval (at most 120 s) is abandoned and asked again at the next poll |
| `AZ_IOT_SU_LOG_LEVEL=<lvl>` | SDK log level: `trace`, `debug`, `info` (default), `warn`, `error`, `off`. The SDK's `su:` and `dps:` protocol lines are emitted at `debug` |
| `AZ_IOT_PAHO_TRACE=<level>` | Enable the Paho MQTT library's trace logging (`error`, `protocol`, `min`, `medium`, `max`; any other value means `min`). The lines are logged at `TRACE` by the `paho` component, so also set `AZ_IOT_SU_LOG_LEVEL=trace`. Use this to diagnose `connection lost: (unknown)` — the trace reveals the underlying cause (socket error, server `DISCONNECT`, keep-alive timeout, etc.) |

```bash
# Force step 1 install to fail -> reverse-order rollback, failure reported.
SU_SIM_FAIL_STEP=1 ./az_iot_sample_simulated_regular

# Drive a payload hash mismatch -> download verification failure.
SU_SIM_HASH_MISMATCH=1 ./az_iot_sample_simulated_regular

# Require a reboot at install -> persist + exit; re-run to resume() and finish.
SU_SIM_REBOOT=1 ./az_iot_sample_simulated_regular
./az_iot_sample_simulated_regular            # resumes from the persisted blob
```

### Delta updates

In a Linux build with the reference `microsoft/delta:1` download handler
(`-DAZ_IOT_WITH_SU_DELTA=ON`, on in the Linux presets) and `SU_SIM_FILE_DIR` set, the sample
registers that handler ([software updates design](../../../../docs/eng/software-updates.md#82-delta-updates-the-reference-microsoftdelta1-handler))
with a simulated delta processor, `simulate_delta_apply()`, which copies the source. Import:

1. a first update (e.g. version 1.1.0) with one zero-filled file, the delta's source, whose
   `downloadHandler` is `microsoft/delta:1` (no related files needed);
2. a second update (e.g. 1.2.0) whose file has `downloadHandler` `microsoft/delta:1` and a
   zero-filled related file with the properties `microsoft.sourceFileHash` (the first file's
   base64 SHA-256) and `microsoft.sourceFileHashAlgorithm` `sha256`.

The first update is downloaded in full and its file moved into the source cache when it
succeeds: the client calls a handler on success only when a file of the update names it, so an
update with no `microsoft/delta:1` file leaves the cache as it is. For the second one, the SDK downloads the related file, the handler "rebuilds" the
file from it and the cached source, and the SDK checks the rebuilt file's hash. As
`read_file_fn` serves synthesized bytes, that check passes whatever the copy holds; with the real
processor it checks the rebuilt bytes. Without the cached source, the full file is downloaded.

```bash
mkdir -p ./su_sim_files
SU_SIM_FILE_DIR=./su_sim_files ./az_iot_sample_simulated_regular
```

### Root keys

The software updates client verifies the manifest's JWS signature against one or more RSA root public
keys. The sample calls `az_iot_su_microsoft_root_keys()` — Microsoft's published
Software updates production roots, compiled into the SDK (`src/features/su/su_root_keys_microsoft.c`)
— so manifests signed under those roots can be verified. A manifest signed
under a different key (including a preview or test issuer) fails verification;
this sample does not download roots dynamically. To trust another issuer,
validate its public key out of band, build a corresponding `az_iot_su_root_key`
array, and pass it to `az_iot_su_client_init()` instead. Do not bypass
signature verification.

## Build and run

The sample target is `az_iot_sample_software_update_simulated_regular` (built
when a crypto backend is available: OpenSSL, or mbedTLS without it — on by
default).

### Prerequisites

The build fetches Paho MQTT automatically (azure-sdk-for-c is in the repository), so you only need a toolchain, CMake, and OpenSSL on the host.

**Linux** (Debian/Ubuntu package names shown; adjust for your distro):

```bash
sudo apt-get update
sudo apt-get install -y \
    git build-essential cmake ninja-build \
    libssl-dev ca-certificates pkg-config
sudo update-ca-certificates   # populates /etc/ssl/certs/ca-certificates.crt
```

- A C compiler — **GCC** (`build-essential`) or **Clang**.
- **CMake 3.21+** and **Ninja** (the `linux-gcc-debug` preset uses the Ninja generator).
- **OpenSSL 3.0+** development headers (`libssl-dev`) for the OpenSSL crypto backend.
- **Git** to clone the repo and let CMake fetch dependencies.

**Windows:**

- **[Visual Studio 2022](https://visualstudio.microsoft.com/vs/)** with the
  *Desktop development with C++* workload (provides the MSVC compiler the
  `windows-msvc-debug` preset targets). The
  **[Build Tools for Visual Studio 2022](https://visualstudio.microsoft.com/downloads/#build-tools-for-visual-studio-2022)**
  are sufficient if you don't need the IDE.
- **[CMake 3.21+](https://cmake.org/download/)** — bundled with Visual Studio, or
  install standalone and ensure `cmake` is on `PATH`.
- **OpenSSL 3.0+** — install [OpenSSL for Windows](https://slproweb.com/products/Win32OpenSSL.html)
  (or vcpkg; see [Build tools](../../../README.md#build-tools)) so CMake's `find_package(OpenSSL 3.0)`
  succeeds. Without it the OpenSSL crypto backend — and therefore this sample — is
  skipped.
- **Git** to clone the repo and let CMake fetch dependencies.

Run the commands from a *Developer PowerShell for VS 2022* (or any shell where the
MSVC environment is available).

### Build

Run these from the repository's `c/` directory.

On Linux:

```bash
cmake --preset linux-gcc-debug
cmake --build --preset linux-gcc-debug --target az_iot_sample_software_update_simulated_regular

# Set the environment variables above, then run the binary:
./build/linux-gcc-debug/samples/software_update/az_iot_sample_simulated_regular
```

With az_mqtt (`-DAZ_IOT_WITH_AZ_MQTT=ON`), target `az_iot_sample_software_update_simulated_regular_az_mqtt` builds the same sample in
`az_mqtt/` next to that binary ([adapters](../../../README.md#build)).

On Windows (the same sources, the simulation knobs work identically):

```powershell
cmake --preset windows-msvc-debug
cmake --build --preset windows-msvc-debug --target az_iot_sample_software_update_simulated_regular

# Set the environment variables above in this shell, then run the binary:
./build/windows-msvc-debug/samples/software_update/Debug/az_iot_sample_simulated_regular.exe
```

<details>
<summary>Example: build and run inside a Docker container</summary>

```bash
# Start a container and copy in the SDK plus the device credentials.
docker run -it --name su-sample ubuntu:24.04 bash

# --- inside the container ---
apt-get update
apt-get install -y git build-essential cmake ninja-build libssl-dev \
    ca-certificates pkg-config
update-ca-certificates   # populates /etc/ssl/certs/ca-certificates.crt

git clone -b releases/public-preview https://github.com/Azure/azure-iot-sdk.git
cd azure-iot-sdk/c
cmake --preset linux-gcc-debug
cmake --build --preset linux-gcc-debug --target az_iot_sample_software_update_simulated_regular
```

In a separate host shell, copy the device certificate and key into the build
directory so `$PWD`-relative paths resolve, then run it:

```bash
docker cp device-cert.pem su-sample:/azure-iot-sdk/c/build/linux-gcc-debug/samples/software_update/
docker cp device-key.pem  su-sample:/azure-iot-sdk/c/build/linux-gcc-debug/samples/software_update/

# --- back inside the container ---
cd /azure-iot-sdk/c/build/linux-gcc-debug/samples/software_update
# export the variables from "Configure", then:
./az_iot_sample_simulated_regular
```

> The container needs outbound network access to clone the repo, fetch Paho MQTT,
> and reach your DPS.

</details>

Leave it running. It asks for an update on its first provisioning session,
registers, connects to its hub, and then asks again after each applied update
and every `AZ_IOT_SU_POLL_INTERVAL_S` — see
[Why is an IoT Hub required?](#why-is-an-iot-hub-required).

### When an update is offered

A deployment created while the sample runs is picked up at the next check, at
most `AZ_IOT_SU_POLL_INTERVAL_S` later. No check is made while a deployment is in
flight.

If an update is waiting, the sample verifies the manifest signature, runs the
simulated download/install/apply workflow and reports the result, all on stdout.
On success it prints `Update applied. Installed: <provider>/<name>/<version>`,
sends that id on later checks, and checks again at once, so a chain of
updates is applied without waiting for the next poll.

**A 200 response carrying no `updateMetadata` means "nothing for me on this
route" — it is not an error.** An update is only offered on the route that matches
the job type: an `OnboardingUpdate` job is served **only** on the onboarding
route, so it is never offered to this sample, which asks on the regular route.

## How it ends

It runs until interrupted (Ctrl-C), like the long-lived agent it stands in for,
and exits 0. It stops early and exits non-zero only if a lifecycle settles at
`Faulted`, which it prints first. An abandoned update check is printed, and the
next poll asks again.

It also exits 0 after a simulated reboot request (`SU_SIM_REBOOT`), once the workflow
state is persisted, and exits 1 at startup when configuration or initialization fails.

> Its output is block-buffered when piped or redirected, so a run that is killed
> rather than interrupted can lose it. Prefix with `stdbuf -oL -eL` when
> capturing to a file.

## Expected output

At startup, with the defaults (SDK log lines omitted):

```
Matched against a deployed update: manufacturer=Contoso model=SU-Sim
Installed: Contoso/SU-Sim/1.0.0
Checking for updates every 60 s.
Provisioning: AZ_IOT_CONN_STATE_IDLE -> AZ_IOT_CONN_STATE_SETTING_UP (AZ_IOT_OK)
...
Hub: AZ_IOT_CONN_STATE_CONNECTING -> AZ_IOT_CONN_STATE_CONNECTED (AZ_IOT_OK)
Hub connection up. Running (Ctrl-C to exit)...
```

When an update is offered (excerpt):

```
Update workflow: Idle -> ManifestReceived
...
  [download] file 1/1 (<size> bytes) [simulated]
...
  [install] step 0 [simulated]
...
  [apply]   step 0 [simulated]
...
Update applied. Installed: <provider>/<name>/<version>
Deployment workflow complete.
```

The workflow states and steps depend on the imported update.

## Troubleshooting

| Symptom | Likely cause |
| --- | --- |
| `Required env var <NAME> not set.`, exit 1 | A required variable is missing. |
| `<NAME> is too long (max <n> characters).` or `Device properties are invalid or too long ...`, exit 1 | An `AZ_IOT_SU_*` identity value is too long. |
| `update check abandoned: ...`, then `A device that has never registered has no device record yet ...` | Expected on a device's first run: the regular route needs a device record. The sample registers and the next check succeeds. |
| No update offered, no error | Nothing is deployed, the deployment is an `OnboardingUpdate` job (served only on the onboarding route), or `AZ_IOT_SU_MANUFACTURER` / `AZ_IOT_SU_MODEL` do not match the update's compatibility. |
| `Update workflow: ... -> Failed` | A manifest signature not under the Microsoft root keys (see [Root keys](#root-keys)), a payload hash mismatch, or an install failure; `SU_SIM_FAIL_STEP` and `SU_SIM_HASH_MISMATCH` force the last two. |
| `[download] downloads are simulated: save the file at that URL ...` | The update has a mini manifest; see [Mini manifests](#mini-manifests). |
| Repeating `TCP/TLS connect failure` | DPS or the hub is unreachable (network, proxy, `AZ_IOT_DPS_GLOBAL_ENDPOINT`), or server certificate validation fails (`AZ_IOT_TRUSTED_CA`). |
| `connection lost: (unknown)` | Set `AZ_IOT_PAHO_TRACE=protocol` and `AZ_IOT_SU_LOG_LEVEL=trace` to see the cause. |
| `The connection faulted and will not recover on its own.`, exit 1 | A connection lifecycle settled at `Faulted`; see the SDK log lines before it. |

## Verified in CI

The pipeline `ci-c-e2e-adu` runs this sample on Linux and Windows with each MQTT adapter against
a regular-route offer, deployed to its device once it has registered, and requires that the service record the update as succeeded for the device: see
[Software updates samples](../../../../docs/eng/end-to-end-tests.md#software-updates-samples). That
build has the pipeline hooks (`AZ_IOT_BUILD_SAMPLES_WITH_PIPELINE_HOOKS=ON`), so the sample stops once
the update's final report is settled; in a build without them it runs as
described above.

## Where to look in `main.c`

| What | Code |
| --- | --- |
| Connection client: registers and connects to the hub | `initialize_connection_client()` |
| Device properties and root keys | `fill_device_properties()`, `az_iot_su_microsoft_root_keys()`, `az_iot_su_client_init()` |
| Simulated platform hooks | `hooks.*_fn` in `main()`, implemented in [`su_sim.c`](../common/su_sim.c) |
| Update checks and polling | `az_iot_su_client_request_update()` before `open()` and in the main loop |
| Workflow and abandoned-operation events | `on_su_event()` |
| Report the applied update as installed | `az_iot_su_client_update_device_properties()` in the main loop |
| Resume after a simulated reboot | `az_iot_su_client_resume()` |

Design background: [software-updates.md](../../../../docs/eng/software-updates.md).
