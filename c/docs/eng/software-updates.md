# Software updates client

Design of the software updates feature client (`az_iot_su.h`): the device contract it speaks, the
engine, the public API, the crypto and platform hooks, and how it is tested. To use it, start with
the [Software Update guide](../software-update.md).

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD", "SHOULD NOT", "RECOMMENDED", "MAY", and "OPTIONAL" in this document are to be interpreted as described in [RFC 2119](https://datatracker.ietf.org/doc/html/rfc2119).

> **Status:** implemented. Delivery and reporting go through the `az_iot_su_channel` vtable; the
> only channel runs over the device's DPS session (§2). Gaps are listed in §11. Where the update
> checks sit in the connection lifecycle is in
> [connection-c.md §7](connection-c.md#7-software-updates-onboarding-and-renewal-partly-implemented).

## 1. Overview

The `su_client` is a **feature client** in the azure-iot-sdk SDK that implements the on-device side of the Azure Device Update protocol. It is layered into a transport-independent engine (manifest parsing, signature verification, root keys, payload integrity, the download → backup → install → apply → restore state machine, reboot/resume persistence) plus an **`az_iot_su_channel`** vtable that carries delivery and reporting. The only channel is **Software updates** — the device-initiated pull protocol fronted by the DPS gateway (§2).

### Requirements

- The software updates client MUST implement the software updates workflow state machine (Idle → Download → Install → Apply, with Backup/Restore on failure).
- The software updates engine MUST NOT depend on any transport type. Delivery and reporting MUST be reached only through the `az_iot_su_channel` vtable, so the engine is testable against a fake channel and the gateway is a channel parameter rather than a constant.
- The software updates client MUST verify update manifests cryptographically (JWS signature chain, SHA-256 payload hashes) before proceeding with any download.
- The software updates client MUST provide **platform abstraction hooks** so customers can plug their own download, install, apply, backup, and restore routines.
- Pre-built platform adapters live in `adapters/su/`, not in core `src/` (ESP32 today).
- The implementation MUST remain C99, single-threaded (callback-driven via `do_work()`), with no hidden allocations on the hot path — consistent with the existing SDK philosophy.
- The software updates client MUST report update state and results to the cloud. The wire shape is channel-specific: `reportUpdateStatus` (§2). The engine emits a structured result; the channel serializes it.
- The software updates client MUST support multi-step (composite) updates — the manifest MAY contain multiple instruction steps, each with its own handler type and file set.
- The SDK MUST be usable as an **agent core library**: in **library mode** the client keeps the channel (checks, retries, reporting) and the verification, and hands each verified update to the application, which downloads, installs and reports on its own and needs no platform hooks (§5.3). Transport-free primitives MUST expose the same verified parse and report builder without a client.

### Non-goals

- Diagnostics/log-upload interface.
- Peer-to-peer download acceleration (Delivery Optimization).
- adu-shell or privilege escalation (we assume the application has sufficient privileges).
- Component-level targeting (component enumerators).
- Proxy/nested updates (IoT Edge parent proxying updates to leaf devices).
- Reference steps with detached manifests (`"type": "reference"` + `detachedManifestFileId`):
  refused with `AZ_IOT_SU_MANIFEST_ERROR_REFERENCE_STEP`. Mini (detached) update manifests are
  supported (Detached Manifests, §4).

---

## 2. Device contract

The device checks for updates and reports results through **DPS**, reusing its DPS credential
(X.509) and session. DPS passes each request through to the update service and returns its answer;
it keeps no per-device state. The device never talks to the update service directly, and there is
no subscription and no unsolicited offer: the device asks. The SDK has no polling cadence; the
application decides when to check (§11).

API version: `2026-11-02-preview`. Public REST definition:
[device.json](https://github.com/Azure/azure-rest-api-specs/blob/main/specification/deviceprovisioningservices/data-plane/DeviceProvisioningServices/preview/2026-11-02-preview/device.json).

### Operations

| Operation | DPS `{operation}` (MQTT topic) | When |
| --- | --- | --- |
| `requestOnboardingUpdates` | `iotdps-get-onboarding-deviceupdate` | **Before** registration: a day-zero device that has no device record yet. |
| `requestSoftwareUpdates` | `iotdps-get-deviceupdate` | **After** registration (operational). |
| `reportUpdateStatus` | `iotdps-report-deviceupdatestatus` | After an install attempt, on either route. Required. |

The first column is the service operation name used in this document; the second is what the SDK
puts on the wire. The device selects the route by which operation it calls. The SDK sends them over
the device's DPS MQTT session:

```
PUBLISH   $dps/registrations/POST/{operation}/?$rid={request_id}
SUBSCRIBE $dps/registrations/res/#
```

The same operations exist as HTTPS POSTs on the DPS device endpoint
(`/{idScope}/registrations/{registrationId}/{operation}?api-version=...`); the SDK does not use them.

### Onboarding flow

```mermaid
sequenceDiagram
    participant Dev as Device (SDK)
    participant DPS as DPS
    participant SVC as Update service
    Note over Dev,DPS: registration held
    Dev->>DPS: requestOnboardingUpdates (agentInfo, installedUpdateId)
    DPS->>SVC: pass-through
    SVC-->>DPS: serviceConfiguration [+ updateMetadata]
    DPS-->>Dev: 200 (no updateMetadata = no update)
    Note over Dev,DPS: hold released on this verdict
    Dev->>DPS: Register (unchanged)
    DPS-->>Dev: IoT Hub assignment
    opt update was offered
      Dev->>Dev: verify signature, download fileUrls, install
      Dev->>DPS: reportUpdateStatus (workflowId, result)
      DPS-->>Dev: 200
    end
```

- The check must not block provisioning. A verdict that will not be repeated (success, or a
  fatal or proceed error) releases registration at once. A retryable failure (e.g. 503) keeps
  registration held until the check is answered or `dps_hold_timeout_ms` (default
  `AZ_IOT_DPS_HOLD_TIMEOUT_MS`, 60 s) expires; then the device registers anyway.
- Registration is held for the check, not for an install. Follow-up checks the application
  requests (e.g. to chain onboarding updates) do not hold registration.
- The hub connection waits for the check: while the channel still has work on the provisioning
  session when the device registers, the session is kept and the hub session starts only once the
  channel lets go, on the assignment just obtained (no second registration).
- Onboarding progress is recorded on the onboarding update job, not on a device record, since the
  device has none yet.

The operational route uses `requestSoftwareUpdates` with the same shapes, when the application
asks.

### One MQTT session at a time

The SDK runs one MQTT session at a time, so the provisioning session and the hub session never
overlap. After registration, each check or status report made while the hub is connected:

1. ends the hub session as planned: feature clients see an ordinary session end
   (`AZ_IOT_CONNECTION_SESSION_END_PLANNED`) and the application sees `HUB:RETRY_PENDING` with reason
   `AZ_IOT_OK` (and `is_credential_renewal` false), not a failure;
2. opens a provisioning session and runs the operation on it, then any operation the engine issues
   next on the same session;
3. closes the provisioning session once the channel has no work left, and the hub reconnects to its
   assignment without registering again. Feature clients resume as after any reconnect.

These ends count toward no reconnection backoff or `max_hub_connect_attempts_before_reprovision`.
How long the hub waits is bounded, because the hub session is down while the provisioning session
runs. An update check waits at most its request timeout (default
`AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS`, 120 s); a timeout of 0 is refused with
`AZ_IOT_ERR_INVALID_ARG`, so no check can hold the hub indefinitely. When it ends unanswered or
unaccepted, or a check of the other kind replaces it before it is accepted, the channel stops asking
for a session for it. An expired check is given up before the channel's tick, so the hub session is
not ended for it, and `az_iot_connection_client_do_work()` waits no longer than a check's deadline.
A publish the adapter refuses pauses the channel's publishing (1 s doubling to 60 s per refusal in a
row) and, without other work, releases the session, so the hub session resumes meanwhile. A first
refusal as too large does not pause, so the report sent again at once without its details still goes
out. A provisioning session opened for an operation that is not ready (no SUBACK) within 120 s ends
as failed: the hub session resumes, and the next attempt waits out the reconnection policy. A
request the channel sent -- a status report, or an update check within its request timeout -- waits
at most `AZ_IOT_SU_CHANNEL_RESPONSE_TIMEOUT_MS` (default 120 s) for its answer, and
`az_iot_connection_client_do_work()` waits no longer than that; past it the session is released and
the request is sent again on the retry backoff (1 s doubling to 60 s, ±20%), as is a report queued
before or after the timeout. A request lost with its session keeps the channel's interest while the
engine retries it, so the connection client's pacing of provisioning sessions still applies. A very
large request timeout is still a bound, but a long one: a check the service cannot answer (no device
record, no linked hub) keeps ending the hub session until it expires, each attempt for up to 120 s
and repeated on the backoff, so telemetry, twin and methods go offline again and again. An
application that must not lose the hub during a check schedules checks when that is acceptable.

### Request (both fetches)

- `agentInfo`: `{ agentSdkVersion, agentProfile, compatibilityProperties }`. `agentProfile` is an
  opaque capability id; `compatibilityProperties` is 1–5 key/value pairs. The service combines
  them into the device class. Required unless a still-current `agentInfoEtag` is sent; onboarding
  always requires it.
- `installedUpdateId`: `{ provider, name, version }` of the installed update, or `null`/absent
  when nothing is installed. Sent on both routes: an unprovisioned device may already hold an
  update (applied before registration completed, or preinstalled), and the service uses it to
  withhold an offer for what is installed. The SDK omits the key when nothing is installed.
- `agentInfoEtag`, `serviceConfigEtag`: optional; let the service skip unchanged data.

### Response

- `serviceConfiguration.rootKeyDownloadUrl`: the root-key package for signature verification.
  Omitted only when the sent `serviceConfigEtag` matches; a missing or stale ETag gets the current
  configuration in the 200 response, not an error.
- `serviceConfigEtag`, `agentInfoEtag`: always present per the contract; the SDK tolerates their
  absence. The SDK persists them only inside a persisted record (workflow, terminal or retry; §4
  Persistence), so after a restart with no record the next check carries no ETags and gets a full response.
- `updateMetadata`: `{ workflowId, updateManifest, updateManifestSignature, fileUrls }`, present
  only when an update applies. **Omitted means "no update"** (HTTP 200, not an error).

### Report

`{ workflowId, installedUpdateId, installResult }`, where `installResult` is
`{ outcome, failureOrigin, resultCode, extendedResultCodes, resultDetails, stepResults }`:

- `outcome`: `IN_PROGRESS`, `SUCCEEDED`, `FAILED` or `SKIPPED`. `CANCELED` is set by the service
  only.
- `extendedResultCodes`: comma-separated unsigned hex int32, no `0x` prefix, no fixed width (e.g.
  `0` or `80000001,0`); never empty. `az_iot_su_build_report()` refuses any other form.
- `stepResults`: `{ step_0, step_1, … }`, each with `outcome`, `failureOrigin`, `resultCode`,
  `extendedResultCodes` and optional `resultDetails`. Omitted from in-progress reports. The service
  makes it optional (any subset of steps; keys naming no step are dropped). The managed client
  sends one per manifest step in terminal reports; library mode sends what the application gives
  (§5.3).

Reporting is **idempotent on `workflowId`**. A different terminal outcome for the same workflow is
rejected with `409 REPORT_CONFLICT`; an accepted duplicate is **200 with no body**, not 409.
`SUCCEEDED` and `SKIPPED` are absorbing; `FAILED` and `CANCELED` are not: `IN_PROGRESS` after
`FAILED` for the same `workflowId` is a retry (see below), not a conflict.
A conflict (`REPORT_CONFLICT`, or an untyped `409000` on a report) stops replay and raises
`AZ_IOT_SU_EVENT_OPERATION_ABANDONED` with the service diagnosis. The client then checks for
updates once, as the service asks: on the route the application last requested (regular if
none), with `AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS`, unless a check is already queued or in
flight. Its answer arrives as for any check. This is the only check the SDK starts itself; it
does not change the application's polling cadence.

### Failed-workflow retries

While a deployment still applies and its update is not installed, the service re-offers a workflow
whose outcome is not `SUCCEEDED` or `SKIPPED`, with the same `workflowId` and `updateMetadata`, on
both fetches and without limit. The response carries no retry time. The device MUST retry a
`FAILED` workflow (apply again, report under the same id), MUST NOT give up because an earlier
attempt failed, and MUST wait between attempts at the same id: at least 1 h after the first
failure, at least doubling per consecutive failure, capped at 24 h. It MUST NOT apply an early
re-offer, SHOULD add jitter and SHOULD keep the wait across restarts.

Only `FAILED` is retried; the client never reports `CANCELED`. After the n-th consecutive failure it waits
min(1 h × 2ⁿ⁻¹, 24 h) plus a uniform jitter of up to 10% of that (1 h, 2 h, 4 h, 8 h, 16 h, 24 h,
24 h, …); there is no attempt limit. A re-offer before the wait elapses is not started and raises
`AZ_IOT_SU_EVENT_UPDATE_RETRY_WAIT` with `retry_after_ms`. A due re-offer starts a new attempt from
ManifestReceived under the same id, unless the previous attempt's terminal report is not yet
settled: then it raises `AZ_IOT_SU_EVENT_UPDATE_DEFERRED` (`AZ_IOT_ERR_BUSY`). Success or skip, or
another `workflowId`, resets the count; fetches, "no update" answers and report acknowledgements do
not. The wait runs on the monotonic clock; it is also stored with a Unix deadline (from the
connection client's `unix_time` source) in the persisted record, so it survives a restart (see
§4 Persistence). It is an `az_iot_retry_policy` with `AZ_IOT_RETRY_JITTER_ADDITIVE`, kept in an
`az_iot_retry_state`, separate from the transient fetch/report backoff below.

### Trust

- `updateManifestSignature` is a nested JWS (RS256), verified against the root-key package: root
  key → SJWK signing key → manifest hash. Root-key rotation and `disabledSigningKeys` revocation
  are part of the package format.
- `fileUrls` are **not** covered by the signature. Payload integrity comes from the per-file hashes
  inside the signed manifest.
- After verification and before any step runs, every file id a step names must be in the manifest
  `files` and have a `fileUrls` entry. Otherwise the workflow fails (reported as an internal
  failure, `AZ_IOT_ERR_PROTOCOL`) with nothing downloaded or installed, and library mode never
  offers it to the application. `az_iot_su_parse_update_request()` returns
  `AZ_IOT_ERR_INVALID_ARG`.
- Binding the account id into the signature is not supported: the service returns no `accountId`.

### Errors

Act on the machine-readable code, never on the HTTP status. The SDK reads `info.aduErrorCode`,
else `message`, and the numeric `errorCode`; it does not read a nested `error.code`.
Exception: a failure whose body carries no code (empty or unparseable) is classified by its
status alone -- 429 throttled,
500/502/503/504 retryable, anything else fatal -- and the missing code is reported as 0.

| Case | Code / status | Device action |
| --- | --- | --- |
| No update | 200, `updateMetadata` omitted | Nothing to apply. Not an error. |
| Update service not linked, or linked without access to the device's namespace | 409 `UPDATE_ACCOUNT_NOT_LINKED` / `UPDATE_ACCOUNT_ACCESS_DENIED` | Stop retrying and expose abandonment for operator action; do not block provisioning. |
| Device not fully provisioned (regular fetch only) | 409 `DEVICE_NOT_PROVISIONED` | Stop retrying and expose abandonment; a later scheduled check succeeds once the device is provisioned. |
| Device-class limit reached | 400 `MAX_DEVICE_CLASSES_EXCEEDED` | Stop retrying and expose abandonment for operator action. |
| Conflicting report | 409 `REPORT_CONFLICT` | Stop replay; report abandonment, not delivery. The client checks for updates once. |
| Unknown workflow | 400 `UNKNOWN_WORKFLOW_ID` | Stop reporting the same workflow; report abandonment. |
| Agent info stale or unknown | 400 `OUTDATED_AGENT_INFO` / `UNKNOWN_AGENT_INFO_VERSION` | Resend the full `agentInfo` and retry. |
| Throttled | 429 + `Retry-After` | Wait, then retry. |
| Transient upstream failure | 503 `UPSTREAM_UNAVAILABLE` | Report: use backoff, never shorter than a valid delay; keep the owed report. Check: with a valid delay, use backoff never shorter than it; without one, end the check (abandonment event, DPS hold released) and leave the retry to the next scheduled check. |
| Internal server error | 500 `INTERNAL_SERVER_ERROR` | Use backoff, never shorter than a valid delay; keep the fetch deadline and owed report. |
| Bad request, auth, disabled | 400 / 401 / 403 `FORBIDDEN` | Fix the request or credentials; do not retry unchanged. |

**The device is the only retrier**: DPS makes one attempt per hop. A retryable failure with no
`Retry-After`, and any 5xx, is retried after a jittered exponential backoff (1 s doubling to 60 s,
±20%), reset by any accepted operation; it counts against the request timeout. A `Retry-After` on
a 5xx is set by DPS, not the update service, so it is only a floor: the longer of it and the
backoff applies. A report is retried until the service accepts it or rejects it permanently; a
rejected report is dropped. While that backoff
runs, a newer report waits for it and the latest state is sent when it ends. A lost DPS
session is retried up to `AZ_IOT_SU_CHANNEL_MAX_SESSION_RETRIES` (4) times; the next consecutive
loss abandons the report for this process (`AZ_IOT_SU_EVENT_OPERATION_ABANDONED`). A terminal
report stays owed (and stored, with persistence) and is re-sent on the next
`az_iot_su_client_update_device_properties()` call or update check, or after a restart and
`az_iot_su_client_resume()`. An update check waits for an owed terminal report's verdict, so the
service sees the outcome before it is asked for the next update. After a SUCCEEDED workflow, the
client adopts the applied update ID as installed, so later checks carry it; new device properties
do not re-send a settled terminal report. An in-progress report is not replayed; the next reporting point sends
the then-current state.

At the DPS MQTT boundary, the body is flat (`errorCode`, `message`, optional
`info.aduErrorCode`, `trackingId`), not the service's nested HTTP error envelope.
A recognized string wins over numeric/status fallback. An **untyped** shared numeric `409000`
is `PROCEED` on a fetch (it must not block provisioning) and a conflict on a report (stop
replay, then check for updates once): an identical report is a 200, so a 409 never means the
report was recorded. See the [local error coverage matrix](test-coverage.md#device-update-error-response-catalog).

---

## 3. Architecture

The application drives the engine, which reaches the network only through the channel vtable and
the platform hooks.

```mermaid
flowchart TB
    MAIN2["main / do_work loop"] --> CORE["engine<br/>state machine · verify · persistence"]
    CORE --> CH["az_iot_su_channel (vtable)"]
    CH --> V2["Software updates channel<br/>iotdps-get-onboarding-deviceupdate · iotdps-get-deviceupdate ·<br/>iotdps-report-deviceupdatestatus<br/>over the device's DPS connection"]
    CH --> FAKE["test fake channel"]
    CORE --> AZ["azure-sdk-for-c<br/>JSON reader · request/result types"]
    CORE --> HK["platform hooks"]
    CORE --> CR["crypto backend<br/>(connection client)"]
```

---

## 4. State Machine

```mermaid
stateDiagram-v2
    [*] --> Idle

    Idle --> ManifestReceived : updateMetadata offered
    ManifestReceived --> VerifyingManifest : begin JWS verification
    VerifyingManifest --> InstalledCheck : manifest valid
    VerifyingManifest --> Failed : invalid signature / revoked key

    InstalledCheck --> DownloadStarted : not installed
    InstalledCheck --> Idle : already installed (reports SKIPPED)

    DownloadStarted --> DownloadStarted : IN_PROGRESS (next chunk / next file)
    DownloadStarted --> DownloadComplete : all files for current step downloaded
    DownloadStarted --> Failed : download error

    DownloadComplete --> BackupStarted : backup_fn called
    BackupStarted --> BackupComplete : backup_fn returns success
    BackupStarted --> Failed : backup error

    BackupComplete --> InstallStarted : install_fn called
    InstallStarted --> InstallStarted : IN_PROGRESS (chunked install)
    InstallStarted --> InstallComplete : install_fn returns success
    InstallStarted --> RestoreStarted : install error

    InstallComplete --> ApplyStarted : apply_fn called
    ApplyStarted --> ApplyStarted : IN_PROGRESS (chunked apply)
    ApplyStarted --> DownloadStarted : more steps remain (next step)
    ApplyStarted --> Idle : last step done (reports installedUpdateId)
    ApplyStarted --> RestoreStarted : apply error

    RestoreStarted --> Idle : restore complete (reports failure)
    Failed --> Idle : error reported to cloud
    Idle --> ManifestReceived : same workflowId after FAILED, retry wait elapsed

    VerifyingManifest --> Delegated : library_mode, manifest valid (UPDATE_AVAILABLE)
    Delegated --> Idle : terminal az_iot_su_client_report_status()

    DownloadStarted --> ManifestReceived : new workflowId (replacement, before the first install_fn call)
    InstallStarted --> ManifestReceived : new workflowId (replacement, before the first install_fn call)
```

### Already-Installed Check

After verifying the manifest signature, the client MUST call `is_installed_fn`:

- If already installed: the client MUST report a `SKIPPED` outcome and return to Idle without downloading.
- Otherwise: the client MUST transition to DownloadStarted.

A customer-provided `accept_deployment_fn` hook MAY be added to allow application-level rejection (e.g., battery too low, critical operation in progress).

### Download & Verification Gating

Verification MUST be **two-staged** and MUST gate the transition into Install. A
payload MUST NOT be installed before both stages pass.

**Stage 1 — Manifest authenticity (before any download).** In
`VerifyingManifest`, the client MUST verify the update manifest's JWS signature
chain *before* it trusts any field in the manifest — including the file hashes.
Core parses the JWS and SJWK, resolves the root key by `kid`, and calls the
`verify_rs256` crypto primitive for each of the two signature checks (see §6).
If verification fails (bad signature, unknown/revoked/`disabled` key, or `alg`
≠ `RS256`), the client MUST transition directly to `Failed` with source =
manifest verification (see result-code mapping below) and MUST NOT download
anything.

**Stage 2 — Payload integrity (per file, after download).** Each downloaded file
MUST be hash-verified against the `hashes[]` entry from the (now-trusted)
manifest before the file is eligible for Install:

1. After `download_fn`, core streams the file back through `read_file_fn` and
   the backend's SHA-256 (`sha256_init` → `sha256_update` → `sha256_final`).
2. The client MUST compare the computed SHA-256 against the manifest's
   `hash_value` (base64) for that file. The comparison MUST be constant-time.
3. On mismatch, the client MUST treat the file as a download failure: it MUST
   discard the file and transition to `Failed` (the deployment does not proceed
   to Backup/Install). It MUST NOT retry indefinitely within a single workflow.
   A file built by a download handler is downloaded in full instead (Delta Downloads
   below).
4. `DownloadStarted → DownloadComplete` occurs only after **every** file for the
   current step has passed hash verification.

Only when Stage 1 (once per deployment) and Stage 2 (every file) both pass does
the state machine advance to `BackupStarted`/`InstallStarted`. This ordering —
authenticate the manifest, *then* trust its hashes, *then* verify payloads — is
mandatory; verifying payload hashes from an unverified manifest provides no
security.

### Detached Manifests

When the full manifest exceeds 4,096 UTF-8 bytes, Device Update sends a signed **mini manifest**
instead: `updateId`, `detachedManifestFileId` and one `files` entry with that id (size and
SHA-256), no `instructions`. That **detached manifest file** is exactly
`{"updateManifest":"<serialized full manifest>"}`, unsigned, bound by the size and SHA-256 in the
signed mini manifest; its URL is in `fileUrls` with the step files (matched by id).

Within `VerifyingManifest`, once the mini manifest verifies and parses, the managed client:

1. checks the mini manifest has exactly one `files` entry, its `detachedManifestFileId`;
2. finds its URL in `fileUrls`;
3. requires `read_file_fn`;
4. checks the file fits the space `max_update_size` leaves after the request (logs both sizes);
5. calls `download_fn` for it (`file_index` 0, `file_count` 1; `IN_PROGRESS` is re-entered);
6. reads it with `read_file_fn` into the request buffer, after the request;
7. checks its size and SHA-256, unwraps and decodes it in place, and parses the full manifest;
8. checks the full manifest has the mini manifest's `updateId`, is not itself a mini manifest,
   has steps and no reference step, and that each step file has a URL.

The full manifest then replaces the mini manifest: `is_installed_fn`, the steps and the reports
use it. Any failure fails the workflow with its `AZ_IOT_SU_MANIFEST_ERROR_DETACHED_*` sub-code
(a `download_fn` failure with `AZ_IOT_SU_FACILITY_DOWNLOAD`) before any step runs. The file stays
in the request buffer, so a persisted record carries it and resume does not download it again.
The service does not see a separate state.

Library mode hands the mini manifest over as it is (`UPDATE_AVAILABLE`,
`az_iot_su_manifest_is_detached()`, no steps) and keeps it: the client holds no detached
manifest state. The application downloads the detached manifest file from `fileUrls` into its
own memory and gets the full manifest with `az_iot_su_parse_detached_manifest()`, which runs
checks 1, 7 and 8; the full manifest's spans point into that memory. It runs and reports the
full manifest's steps. `az_iot_su_parse_update_request()` returns mini manifests too, for the
same call. The managed client and `az_iot_su_parse_detached_manifest()` share one
implementation of these checks.

### Delta Downloads (Download Handlers)

A manifest file MAY name a download handler (`downloadHandler.id`, e.g. `microsoft/delta:1`) and
list related files (e.g. deltas from earlier versions). The application registers
`az_iot_su_download_handler` entries at init (§5.1). In DownloadStarted, for each file whose
`download_handler_id` is set while at least one handler is registered, the client runs these
phases, each in its own `do_work()` call while a hook returns `AZ_IOT_SU_RESULT_IN_PROGRESS`
and in the same call otherwise. After a fallback the full download starts on the next `do_work()`,
so `download_fn` is called at most once per call:

1. **Choose.** The handler with the file's id gets `choose_related_file_fn` and picks one of the
   file's related files (not called when the file has none).
2. **Download related.** `download_fn` downloads the chosen related file from its `fileUrls` URL,
   with the file's position in the step as `file_index`; core checks its SHA-256 against the
   related file's signed hash with `read_file_fn`.
3. **Build.** `build_file_from_related_fn` builds the file from the related file.
4. **Verify.** Core checks the built file's SHA-256 against the file's signed hash with
   `read_file_fn`, as for a downloaded file.

```mermaid
flowchart LR
    F[file names a handler] --> H{handler registered?}
    H -- no --> X[full download]
    H -- yes --> C[choose_related_file_fn] --> D[download_fn related] --> RH{related hash ok?}
    RH -- yes --> B[build_file_from_related_fn] --> BH{built hash ok?}
    BH -- yes --> N[next file]
    C -. failure .-> X
    D -. failure .-> X
    RH -- no --> X
    B -. failure .-> X
    BH -- no --> X
    X --> FH{hash ok?}
    FH -- yes --> N
    FH -- no --> FAIL[Failed: facility 0x2 / 0x3]
```

A file that cannot be built is logged (`WARNING`) and downloaded in full, then verified as usual.
Its step keeps the first fallback's facility `0xA` code, and when its details are still empty and
fit, a short text such as `full download: build from related file failed`. A step that succeeds
reports outcome `SUCCEEDED`, failure origin `NOT_APPLICABLE` and result code `700` with that code;
the overall result carries the first step's. If the full download fails too, the step fails with
facility `0x2` (or `0x3`) as any download does. A file built from a related file reports no
extended code.

| Sub-code | Name | Cause | Details |
|---|---|---|---|
| `0x1` | `NO_HANDLER` | handlers are registered, none has the file's id | `full download: no download handler` |
| `0x2` | `NO_SOURCE` | no related file, `choose_related_file_fn` failed, or chose an index out of range | `full download: no source` |
| `0x3` | `RELATED_DOWNLOAD` | no URL for the related file, or `download_fn` failed | `full download: related file download failed` |
| `0x4` | `RELATED_HASH` | related file SHA-256 ≠ its signed hash | `full download: related file hash mismatch` |
| `0x5` | `BUILD` | `build_file_from_related_fn` failed | `full download: build from related file failed` |
| `0x6` | `BUILT_HASH` | built file SHA-256 ≠ the file's signed hash | `full download: built file hash mismatch` |

With no handler registered, or for a file naming none, files are downloaded in full with no code,
as before. When a workflow whose manifest verified and parsed ends (just before its terminal
report), each registered handler with a `workflow_ended_fn` whose id a manifest file names is
called once, in registration order, with the outcome: `SUCCEEDED`, `FAILED` or `SKIPPED`, whether
its files were built or downloaded in full. The handler releases what it holds for the workflow
and, on `SUCCEEDED`, may keep the files as sources for later updates. A new workflow that replaces
the current one (§4 Cancellation) drops a file being built as it drops a download, and the handler
is called with `CANCELED` and the replaced workflow's manifest; the client never reports
`CANCELED`. The persisted
record (§4 Persistence) keeps no phase: a step resumed after a reboot starts its files again from
**Choose**. Library mode (§5.3) refuses download handlers and runs none of this.

### Device Properties on the Wire

Device properties reach the service on **every update check**: manufacturer, model and custom
properties as `agentInfo.compatibilityProperties`, and `installedUpdateId` on both routes when
set (omitted when nothing is installed). There is no unsolicited report: status reports are keyed on
`workflowId`, so a device with no workflow has nothing to report.

#### Device-Properties Model

The application supplies device properties as a **plain struct** that the library
**deep-copies** into its own cache. There is no callback and no shared ownership.
The design (full API in [§5.2](#52-device-properties-api)):

1. **Caller-owned struct, library-owned cache.** At `init` the application passes
   an `az_iot_su_device_properties` (manufacturer, model, installedUpdateId,
   and an array of custom properties) plus a cache buffer. The library
   **deep-copies** every string into the cache; after `init` returns the
   application MAY mutate or free its own struct.
2. **No exposure of azure-sdk-for-c types.** The library MUST NOT expose
   azure-sdk-for-c's device-properties type.
3. **Cache reused for every request.** Every update check and status report
   reads from the cache; the application MUST NOT be invoked mid-`do_work`.
4. **Runtime update.** `az_iot_su_client_update_device_properties()`
   deep-copies a new struct into the cache and refreshes the channel's copy; the
   **next** update check carries it. With a workflow active, its status is
   re-reported on the next `do_work()`.

**Threading.** This follows the SDK-wide single-threaded contract: `init`,
`update_device_properties`, and `do_work` MUST run on the same thread or be
externally serialized (e.g. one mutex guarding all SDK calls). The deep-copy
gives clean **ownership** (no dangling pointer into caller memory), not
cross-thread safety. The SDK is single-threaded; callers serialize access.

### Duplicate vs. Replacement Detection

`workflowId` is the sole deployment identity; the service re-offers a workflow until it is
superseded. The client MUST distinguish:

| Condition | Meaning | Behavior |
|-----------|---------|----------|
| New `workflowId`, before the first `install_fn` call, or once the workflow ended (Idle / Failed) | **Replacement** | MUST restart from ManifestReceived with the new deployment |
| New `workflowId`, from the first `install_fn` call until the workflow ends, or after a last apply that returned `REBOOT_REQUIRED` until re-initialization (the reboot) | **Deferred** | MUST NOT process; the current workflow runs to its end; raises `AZ_IOT_SU_EVENT_UPDATE_DEFERRED` (`AZ_IOT_ERR_BUSY`) on each delivery. The application requests an update again later |
| Same `workflowId` (whatever the manifest bytes) while it runs, or after it `SUCCEEDED` or was `SKIPPED` | **Duplicate** | MUST ignore; raises `AZ_IOT_SU_EVENT_UPDATE_DUPLICATE` on each delivery |
| Same `workflowId` after it `FAILED`, before its retry wait elapses | **Retry wait** | MUST NOT process; raises `AZ_IOT_SU_EVENT_UPDATE_RETRY_WAIT` (`retry_after_ms`) on each delivery |
| Same `workflowId` after it `FAILED`, wait elapsed | **Retry** | MUST restart from ManifestReceived under the same id, keeping the failure count; deferred (`AZ_IOT_SU_EVENT_UPDATE_DEFERRED`, `AZ_IOT_ERR_BUSY`) while the previous attempt's terminal report is not settled |
| `workflowId` longer than `AZ_IOT_SU_WORKFLOW_ID_SIZE` | **Refused** | MUST NOT process; raises `AZ_IOT_SU_EVENT_UPDATE_REFUSED` (`AZ_IOT_ERR_NOT_ENOUGH_SPACE`). Not truncated: reports correlate on the exact id |
| Payload that cannot be decoded (not JSON, required field missing or mistyped, invalid escape) | **Refused** | MUST NOT process; raises `AZ_IOT_SU_EVENT_UPDATE_REFUSED` (`AZ_IOT_ERR_PROTOCOL`) |
| Payload over `max_update_size`, or a string or file count over its limit | **Refused** | MUST NOT process; raises `AZ_IOT_SU_EVENT_UPDATE_REFUSED` (`AZ_IOT_ERR_NOT_ENOUGH_SPACE`) |

A refused update whose `workflowId` is known (decodable, at most
`AZ_IOT_SU_WORKFLOW_ID_SIZE` bytes, and not the active workflow's) is reported
`FAILED` with facility `0xB`, so the service and its deployment record the
failure instead of an offer left unanswered. As for any `FAILED` workflow, the
service keeps re-offering it (Failed-workflow retries above); each re-offer is
refused again, and not reported again once the service accepted the report.
The report is sent from `do_work`, before any update check, and raises
`REPORT_ACCEPTED` or `OPERATION_ABANDONED` as any terminal report does, but no
`WORKFLOW_COMPLETED`. It is sent again after the backoff on a retryable verdict
or at once when the service asks for the agent information; a conflict queues
one update check. Only the last refusal is kept, a newly accepted workflow
drops it, and it is not persisted: a redelivery after a restart is refused and
reported again. The `workflowId` is read from the root object whatever the
order or validity of the other properties.

A deployment is validated as a whole, so from its first `install_fn` call it is
not interleaved with another: a partly applied or not yet activated deployment
is neither dropped (no `restore_fn`, no report) nor mixed with a newer one.
`az_iot_su_client_config_options::replacement_policy` selects this:
`AZ_IOT_SU_REPLACEMENT_DEFER` (default) as above. `AZ_IOT_SU_REPLACEMENT_ROLLBACK`
(roll back with `restore_fn`, report FAILED with facility `0x9`, then start the
new workflow) is declared but not yet supported: `az_iot_su_client_init()`
returns `AZ_IOT_ERR_NOT_SUPPORTED`.

### Result-Code Mapping

The state mapping above tells the service *what phase* the agent is in; the
**result codes** tell it *how the last action ended*. Every report carries an
`az_iot_su_client_install_result` (and per-step `az_iot_su_step_result`), each with a
`result_code` (high-level) and `extended_result_code` (diagnostic). The client
MUST populate them as follows.

**`result_code`.** The service contract reads a positive value as success and a
non-positive one as failure; the value is diagnostic only. The client MUST report:

| Outcome | `result_code` |
|---|---|
| Step/overall success | `700` |
| Any failure | `-facility` (see below), e.g. `-5` for an Install failure |

**`extended_result_code`.** A 32-bit diagnostic value the client MUST compose so
the failing layer and raw cause are recoverable from the cloud report. The SDK
defines a structured layout:

```
 bits 31..28 : facility  (which phase/layer failed)
 bits 27..00 : code       (the hook's raw int32 result, truncated, or an SDK sub-code)
```

| Facility (bits 31..28) | Meaning | Set when |
|---|---|---|
| `0x1` | Manifest / JWS verification | `verify_rs256` failed, `kid` unresolved/`disabled`, or `alg` ≠ `RS256` |
| `0x2` | Download (transport) | `download_fn` returned `AZ_IOT_SU_RESULT_FAILURE` |
| `0x3` | Hash mismatch | computed SHA-256 ≠ manifest hash |
| `0x4` | Backup | `backup_fn` failed |
| `0x5` | Install | `install_fn` failed |
| `0x6` | Apply | `apply_fn` failed |
| `0x7` | Restore | `restore_fn` failed (rollback itself failed) |
| `0x8` | Persist | `persist_workflow_state_fn` kept failing at a reboot boundary (`AZ_IOT_SU_PERSIST_MAX_ATTEMPTS`); low bits carry its last return value |
| `0x9` | Superseded | reserved for `AZ_IOT_SU_REPLACEMENT_ROLLBACK` (not yet supported) |
| `0xA` | Delta | a file naming a download handler was downloaded in full (sub-codes in Delta Downloads above); reported on a `SUCCEEDED` step |
| `0xB` | Refused | a delivered update was not processed (Duplicate vs. Replacement Detection above); sub-code `1` (`TOO_LARGE`) over a limit, `2` (`MALFORMED`) undecodable; result code `-11`, origin agent core |
| `0xF` | Internal / client | parser, state, or buffer error inside the software updates client |

The low 28 bits MUST carry the originating hook's raw return value (or an SDK
sub-code for internal failures) so a device-side failure can be diagnosed from
the cloud without on-device logs. When a failure has no meaningful sub-code, the
low bits MUST be `0`.

Facility `0x1` sub-codes (`AZ_IOT_SU_MANIFEST_ERROR_*`) say why verification or validation failed:

| Sub-code | Name | Cause |
|---|---|---|
| `0x1` | `CRYPTO` | backend fault: no `verify_rs256`, SHA-256 failed, or `verify_rs256` failed with other than `AZ_IOT_ERR_AUTH`/`AZ_IOT_ERR_INVALID_ARG` |
| `0x2` | `MALFORMED` | signature, `sjwk` or signing key missing, not a 3-part token, or not valid base64/JSON |
| `0x3` | `TOO_LARGE` | a decoded part exceeds the scratch or its field limit |
| `0x4` | `ALG` | `alg` ≠ `RS256` |
| `0x5` | `UNKNOWN_KID` | `kid` matches no enabled root key |
| `0x6` | `ROOT_SIGNATURE` | `sjwk` rejected by the root key (`verify_rs256`: `AZ_IOT_ERR_AUTH` or `AZ_IOT_ERR_INVALID_ARG`) |
| `0x7` | `SIGNATURE` | manifest rejected by the `sjwk` signing key (as for `0x6`) |
| `0x8` | `HASH` | manifest SHA-256 ≠ signed hash |
| `0x9` | | not used |
| `0xA` | `NO_STEPS` | verified manifest has no step |
| `0xB` | `REFERENCE_STEP` | verified manifest has a `"type": "reference"` step, not supported |
| `0xC` | `DETACHED_FILE_ENTRY` | mini manifest `files` is not exactly its detached manifest file |
| `0xD` | `DETACHED_FILE_URL` | no `fileUrls` entry for the detached manifest file |
| `0xE` | `DETACHED_FILE_NO_READER` | no `read_file_fn` to read the detached manifest file |
| `0xF` | `DETACHED_FILE_TOO_LARGE` | detached manifest file over the space `max_update_size` leaves after the request (both logged) |
| `0x10` | `DETACHED_FILE_READ` | `read_file_fn` failed on the detached manifest file |
| `0x11` | `DETACHED_FILE_HASH` | detached manifest file size or SHA-256 differs from the mini manifest's |
| `0x12` | `DETACHED_FILE_INVALID` | detached manifest file is not `{"updateManifest":"..."}` with a valid manifest whose step files have URLs |
| `0x13` | `DETACHED_UPDATE_ID` | full manifest `updateId` differs from the mini manifest's |
| `0x14` | `DETACHED_NESTED` | full manifest is itself a mini manifest |
| `0x15` | `UPDATE_ID_TOO_LARGE` | `updateId` (provider, name, version, a NUL after each) over `AZ_IOT_SU_APPLIED_UPDATE_ID_SIZE`, so it could not be reported installed; checked before any download |

Entering Failed raises `AZ_IOT_SU_EVENT_WORKFLOW_STATE_CHANGED` with
`extended_result_code` (the first failed step's code, else the overall one) and
`reason`: `AZ_IOT_ERR_AUTH` for facility `0x1`/`0x3` (`0x1` sub-code `CRYPTO`:
`AZ_IOT_ERR_INTERNAL`; `REFERENCE_STEP`, `DETACHED_FILE_NO_READER`:
`AZ_IOT_ERR_NOT_SUPPORTED`; `NO_STEPS`, `DETACHED_FILE_ENTRY`, `DETACHED_FILE_URL`,
`DETACHED_FILE_INVALID`, `DETACHED_UPDATE_ID`, `DETACHED_NESTED`: `AZ_IOT_ERR_PROTOCOL`;
`DETACHED_FILE_TOO_LARGE`, `UPDATE_ID_TOO_LARGE`: `AZ_IOT_ERR_NOT_ENOUGH_SPACE`;
`DETACHED_FILE_READ`: `AZ_IOT_ERR_INTERNAL`), `AZ_IOT_ERR_PROTOCOL` for `0xF`,
`AZ_IOT_ERR_INTERNAL` otherwise.

**`result_details`.** OPTIONAL free-form string (the service allows 1024 characters). When set,
it MUST be a copy into a client-owned buffer (no pointer into hook-owned memory), consistent with
the no-shared-ownership rule used elsewhere. Per step, the application sets it with
`az_iot_su_client_set_step_result_details()`, from a hook or between `do_work()` calls, once the
manifest is verified (`is_installed_fn` included) and until the workflow ends. The text is copied into the workspace
(`az_iot_su_limits::result_details_size` bytes per step, default 128; a longer one is refused with
`AZ_IOT_ERR_NOT_ENOUGH_SPACE`), persisted with the step's result, and reported with the terminal
result. A change made while the workflow waits for a reboot rewrites the saved record from a later
`do_work()`, which holds the workflow until the write succeeds. A failed write raises
`AZ_IOT_SU_EVENT_PERSIST_FAILED` and is retried; until `AZ_IOT_SU_EVENT_PERSIST_RECOVERED`, a reboot
restores the previous details. A report that does not fit `max_message_size` is sent without step or overall details. The terminal
`AZ_IOT_SU_EVENT_REPORT_ACCEPTED` carries a copy of the report as sent, kept when it was handed to
the channel. The client sets no details itself.

### Multi-Step Support

The update manifest v5 `instructions.steps[]` array MAY contain multiple steps, each with its own handler type and file set. The state machine MUST iterate through steps sequentially:

1. For step N: the client MUST Download all files → Backup → Install → Apply.
2. If Apply succeeds and more steps remain: the client MUST advance to step N+1 and loop back to Download.
3. If any step fails: the client MUST Restore (rolling back from step N backward to step 0).
4. Terminal per-step results MUST be reported via `az_iot_su_step_result`.

#### Per-Step Result Accumulation

The client MUST maintain an `az_iot_su_step_result` for every manifest step,
indexed by step number. As the machine progresses:

- Before execution, a step is `SKIPPED` / `NOT_APPLICABLE` with zero result
  codes. This becomes the terminal state for steps not reached after a failure.
- On successful Apply, the step becomes `SUCCEEDED` / `NOT_APPLICABLE`, result
  code `700`, extended result code `0`.
- On failure, the step becomes `FAILED` / `AGENT_CORE` with the failing phase's
  `result_code` + composed `extended_result_code` (see Result-Code Mapping), and
  no further steps MUST be started.
- The **overall** `result_code`/`extended_result_code` MUST mirror the *first*
  failing step (the root cause), not a later rollback outcome.
- `step_results_count` MUST equal the number of manifest steps for terminal
  reports (managed client; library mode reports the application's count, §5.3).
- `resultDetails` per step: only what the application set (see Result-Code Mapping).
- The terminal report, step results included, is handed to observers on
  `AZ_IOT_SU_EVENT_REPORT_ACCEPTED` (`event->report`, terminal acceptance only).

#### Partial-Failure Rollback

When step N fails after steps `0..N-1` already applied, the client MUST roll back
**in reverse order** (`restore_fn` for step N-1, N-2, …, 0), so the device is
returned to its pre-deployment state:

1. Rollback MUST invoke `restore_fn` only for steps that had a successful
   `backup_fn` (steps whose Backup never ran MUST be skipped).
2. If a `restore_fn` itself fails, the client MUST record facility `0x7`
   (Restore) in the overall `extended_result_code` but MUST continue attempting
   to restore the remaining earlier steps (best-effort rollback).
3. After rollback completes (or is best-effort exhausted), the client MUST report
   the terminal `Failed` state with the accumulated step results, then return to
   `Idle`.
4. `installedUpdateId` MUST remain the **pre-deployment** value after a failed
   deployment + rollback (the new update is not installed).

### State reporting to cloud

Workflow transitions produce a status report. The engine hands the channel a structured result
(see Result-Code Mapping); the software updates channel sends it as `reportUpdateStatus` (`iotdps-report-deviceupdatestatus`):

```json
{
  "workflowId": "<workflowId from updateMetadata>",
  "installedUpdateId": { "provider": "...", "name": "...", "version": "..." },
  "installResult": {
    "outcome": "IN_PROGRESS",
    "failureOrigin": "NOT_APPLICABLE",
    "resultCode": 1,
    "extendedResultCodes": "0"
  }
}
```

In-progress reports omit `installResult.stepResults`, even after some steps
have completed. Terminal reports include the map when the manifest has steps,
keyed `step_0`, `step_1`, …; every entry carries `outcome`, `failureOrigin`,
`resultCode`, and `extendedResultCodes` (plus optional `resultDetails`). Field
rules are in §2.

### Cancellation

The device has no cancel path. A cancel is service-side: the service stops offering the
deployment, and a device that already has it finishes it; its `SUCCEEDED` or `FAILED` report
replaces the service's `CANCELED`. A new `workflowId` replaces the in-progress workflow only
before its first `install_fn` call; later it is deferred (see Duplicate vs. Replacement
Detection).

### Reboot coordination

If `install_fn` or `apply_fn` returns `AZ_IOT_SU_RESULT_REBOOT_REQUIRED`:

1. The client MUST report state to the cloud and MUST persist workflow progress to non-volatile storage via the customer-provided `persist_workflow_state_fn`: after `install_fn`, the step's Apply; after `apply_fn`, the next step's start (after the last step, the terminal record below).
2. The application MUST reboot the device after the client persists state. Until it does, a new `workflowId` is deferred.
3. On startup, the application MUST call `az_iot_su_client_resume()`, which reads persisted state and continues the workflow from the appropriate phase.

When a workflow ends (succeeded, failed, skipped), the client stores a
**terminal record** holding the unsent terminal report before sending it, and
retires it once the channel's verdict is final: accepted or refused by the
service. After a `FAILED` workflow it is replaced by a **retry record**
instead, so the retry wait survives a restart. A report abandoned for
want of a session is kept, so
it is re-sent after the next boot. Retiring a permanently rejected record, including
`REPORT_CONFLICT`, stops replay; it is not evidence of delivery. A new `workflowId` replaces
it, unless the last apply returned `REBOOT_REQUIRED` and the client has not been
re-initialized since: then the new workflow is deferred.

### Persistence & Resume Blob Format

`persist_workflow_state_fn` / `load_workflow_state_fn` exchange an **opaque, self-contained byte
blob** that the core serializes and the platform merely stores verbatim (file,
NVS partition, EEPROM, …). The platform MUST NOT interpret it; the format is
internal and may change between SDK versions. Library mode never calls these hooks (§5.3).

- **Atomic and durable** — `persist_workflow_state_fn` MUST replace the stored record
  atomically, and the record MUST be durable when it returns: after a power loss either the old
  or the new record survives, never a mix. A torn record fails the CRC check and is treated as
  nothing to resume, which loses the workflow and any owed terminal report. A zero-length write
  erases the record and MUST succeed when nothing is stored. Usual implementations:
  - file: write a unique temporary file, `fsync()` it, `rename()` it over the record, `fsync()`
    the directory;
  - ESP-IDF NVS: `nvs_set_blob()` then `nvs_commit()`.
- **Size** — at most `AZ_IOT_SU_STATE_BLOB_MAX_SIZE(max_update_size, result_details_size, max_related_files)` bytes; size storage for it.
  `load_workflow_state_fn` returns non-zero for a stored record larger than its capacity.
- **Resume capacity** — a record resumes only on a client whose limits can hold it: its update
  copy in `max_update_size`, each step's details in `result_details_size`, its download URLs in
  `AZ_IOT_SU_FILE_URL_CAPACITY(max_related_files)` and its steps in `AZ_IOT_SU_MAX_STEP_COUNT`.
  Otherwise it is ignored like a missing record. Do not lower these limits in a firmware update
  while a workflow may be stored.
- **In place** — a workflow record is serialized around the update copy in the workspace: its
  header just before it, its trailer just after. A terminal record has no request and is built
  in a separate workspace part, so a newer update copy is never overwritten. `resume()` loads
  the record in place, so it returns `AZ_IOT_ERR_BUSY` while a workflow is in progress.
- **Versioned** — magic `"SUCP"` and a `u16` format version (currently 4). A
  record of any other magic or version (versions 1 to 3 included) is ignored. Any layout change
  bumps the version. All integers are little-endian.
- **Integrity-checked** — a CRC-32 over the rest of the blob, stored in its last four bytes; a record with extra bytes after it is ignored.
- **Contents** — workflow state, step/file position, flags (have-request,
  report-owed, retry record), the raw request buffer (manifest, workflow id, and a mini
  manifest's detached manifest file with the offset and length of its full manifest),
  the latched outcome, the overall and per-step results, the download URLs, the
  active workflow id, the applied update id, opaque channel state (the DPS
  channel's `agentInfoEtag` / `serviceConfigEtag`), and the retry schedule
  (consecutive failures, seconds of wait left when written, Unix deadline or 0
  when unknown).
- **Terminal record** — report-owed set, state Idle, no request: only what the
  terminal report needs.
- **Retry record** — retry flag set, state Idle, no request, nothing owed: a
  `FAILED` workflow whose report is settled, kept for its retry schedule.

The byte layout is documented next to the serializer in
`src/features/su/su_client.c`; it is not a public contract.

#### Resume semantics (`az_iot_su_client_resume()`)

1. Call `load_workflow_state_fn`. If it reports no state (including an empty record), or
   `magic`/`version`/`crc32` fail validation, or the record exceeds this client's limits
   (resume capacity above), `resume()` is a **no-op** returning
   success — the agent starts clean and waits for the next update offer. A
   valid record is refused with `AZ_IOT_ERR_NOT_SUPPORTED` when
   `persist_workflow_state_fn` is NULL (it could never be cleared), and with
   `AZ_IOT_ERR_INVALID_ARG` when its URLs do not cover the remaining steps; the
   latter is cleared.
2. A terminal record restores the workflow id, outcome, results, applied update
   id and channel state; the client stays Idle and re-sends the report from
   `do_work()`. A retry record restores the same with nothing owed. Otherwise
   core rehydrates `current_request`, `current_step`, `current_file`, the
   overall and per-step results and channel state. Every record restores the
   retry schedule: the wait left is the Unix deadline minus the current Unix
   time when both are known (a time before 2024-01-01 is unknown), else the
   wait left when the record was written; at most 24 h plus jitter.
3. **Replacement check** — when the next offer arrives, core compares its
   `workflowId` against the persisted one. The same id is a duplicate and is
   ignored, unless it `FAILED`: then it is a retry, held
   until the restored wait elapses. A different id is deferred while the
   resumed workflow runs (it resumes past `install_fn`) and replaces a
   restored terminal or retry record.
4. **Re-entry point** — `resume()` MUST re-enter at a *phase boundary*, never
   mid-hook (hooks are not assumed re-entrant across reboot):
   - persisted `state` ∈ {`INSTALL_*`} ⇒ re-enter at the start of **Apply** for
     `current_step` (install completed before the reboot it requested).
   - persisted `state` ∈ {`APPLY_*`} ⇒ verify via `is_installed_fn`; if installed,
     advance to the next step (or finish), else treat as step failure → rollback.
   - any earlier phase (download/backup) ⇒ re-enter at the **start of that step**
     (Download), re-downloading any partially fetched file; partial download
     progress is intentionally **not** trusted across reboot.
5. When the workflow returns to Idle, core replaces the stored blob with the
   terminal record; once the report is final it clears it (a zero-length
   `persist_workflow_state_fn` write), or after `FAILED` replaces it with
   the retry record, which a retry attempt's own records, its success or a new
   workflow then replace or clear. So a later boot does not replay a finished
   workflow. An early re-offer writes nothing. If the terminal record cannot be
   written, the stale blob is cleared instead. A failed checkpoint write before
   a requested reboot holds the workflow at that boundary (`INSTALL_COMPLETE`,
   or the next step's `DOWNLOAD_STARTED`); if the clear on supersede fails, the
   new workflow waits. Moving past a step whose checkpoint is stored refreshes
   it to the next step.
6. **Write failures.** A failed `persist_workflow_state_fn` write raises
   `AZ_IOT_SU_EVENT_PERSIST_FAILED` (first failure, `persist_retrying` true) and
   is retried from `do_work()` after 1 s, 2 s, 4 s, … (at most 60 s). A tracked
   success raises `AZ_IOT_SU_EVENT_PERSIST_RECOVERED` and resets the count; the
   best-effort erase of a stale record after a failed terminal-record write is
   not tracked (no event, no count). After
   `AZ_IOT_SU_PERSIST_MAX_ATTEMPTS` (default 5) consecutive failures the event
   is raised again with `persist_retrying` false and retries stop (with a
   limit of 1, the first event already carries `persist_retrying` false):
   - a held reboot boundary fails the workflow: `restore_fn` rolls it back and
     it is reported FAILED with facility `0x8` on the step. With no
     `restore_fn`, the overall extended result is facility `0x7` sub-code 0:
     nothing was undone. When a restore fails, it carries facility `0x7` with
     that hook's return value; earlier steps are still restored, so the
     rollback may be partial. Either way the device may still boot the
     installed update;
   - an unsent terminal report is no longer stored (it is still sent);
   - a held new workflow proceeds.

   A write needed later is still attempted once; a tracked success resets the count.
   While a workflow is held at a reboot boundary, a new `workflowId` is deferred.
   While a failure is outstanding the application MUST NOT reboot for
   `REBOOT_REQUIRED`: nothing would resume.

> Persisting after **every** phase is OPTIONAL; the only MUST is to persist before
> a reboot the agent itself requested (`REBOOT_REQUIRED`). Persisting at more
> boundaries only widens how much progress survives an *unexpected* power loss.

---

## 5. Public API Surface

### 5.1 Header: `inc/azure/iot/az_iot_su.h`

> The header defines the manifest types, and includes azure-sdk-for-c's Device Update
> client header for the request and install-result types it re-exports under
> `az_iot_su_*` names.

```c
#ifndef AZ_IOT_SU_H
#define AZ_IOT_SU_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "az_iot_result.h"
#include "az_iot_connection_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- Result codes -------------------------------------------------------- */

#define AZ_IOT_SU_RESULT_SUCCESS           0
#define AZ_IOT_SU_RESULT_IN_PROGRESS       1
#define AZ_IOT_SU_RESULT_REBOOT_REQUIRED   2
#define AZ_IOT_SU_RESULT_ALREADY_INSTALLED 3
#define AZ_IOT_SU_RESULT_FAILURE          -1

/* --- State enum ---------------------------------------------------------- */

typedef enum az_iot_su_state
{
    AZ_IOT_SU_STATE_IDLE = 0,
    AZ_IOT_SU_STATE_MANIFEST_RECEIVED,
    AZ_IOT_SU_STATE_VERIFYING_MANIFEST,
    AZ_IOT_SU_STATE_DOWNLOAD_STARTED,
    AZ_IOT_SU_STATE_DOWNLOAD_COMPLETE,
    AZ_IOT_SU_STATE_BACKUP_STARTED,
    AZ_IOT_SU_STATE_BACKUP_COMPLETE,
    AZ_IOT_SU_STATE_INSTALL_STARTED,
    AZ_IOT_SU_STATE_INSTALL_COMPLETE,
    AZ_IOT_SU_STATE_APPLY_STARTED,
    AZ_IOT_SU_STATE_RESTORE_STARTED,
    AZ_IOT_SU_STATE_FAILED,
    AZ_IOT_SU_STATE_DELEGATED,      /* library mode: the application owns the update */
} az_iot_su_state;

/* --- Platform hooks (vtable) --------------------------------------------- */

typedef struct az_iot_su_platform_hooks
{
    /**
     * Download one file. Called once per file, once per do_work iteration.
     * MUST return AZ_IOT_SU_RESULT_IN_PROGRESS to continue on next do_work;
     * MUST return AZ_IOT_SU_RESULT_SUCCESS when complete.
     * The hook MUST verify the file hash (helpers provided).
     */
    int32_t (*download_fn)(
        const az_iot_su_client_update_manifest_file* file,
        const az_span download_url,
        uint32_t file_index,
        uint32_t file_count,
        void* user_ctx);

    /**
     * Install the previously-downloaded update payload for one step.
     * MAY return AZ_IOT_SU_RESULT_IN_PROGRESS for chunked install.
     * MAY return AZ_IOT_SU_RESULT_REBOOT_REQUIRED.
     */
    int32_t (*install_fn)(
        const az_iot_su_client_update_manifest* manifest,
        uint32_t step_index,
        void* user_ctx);

    /**
     * Apply (activate) the installed update for one step.
     * MAY return AZ_IOT_SU_RESULT_REBOOT_REQUIRED.
     */
    int32_t (*apply_fn)(
        const az_iot_su_client_update_manifest* manifest,
        uint32_t step_index,
        void* user_ctx);

    /**
     * Backup current state before installing. OPTIONAL (MAY be NULL).
     */
    int32_t (*backup_fn)(
        const az_iot_su_client_update_manifest* manifest,
        uint32_t step_index,
        void* user_ctx);

    /**
     * Restore previous state on failure. OPTIONAL (MAY be NULL).
     */
    int32_t (*restore_fn)(
        const az_iot_su_client_update_manifest* manifest,
        uint32_t step_index,
        void* user_ctx);

    /**
     * Check if the update described by manifest is already installed.
     * MUST return AZ_IOT_SU_RESULT_ALREADY_INSTALLED if so.
     */
    int32_t (*is_installed_fn)(
        const az_iot_su_client_update_manifest* manifest,
        void* user_ctx);

    /**
     * Persist workflow state to non-volatile storage (for reboot survival).
     * OPTIONAL — REQUIRED only if reboot is possible during update.
     * MUST replace the record atomically and durably (§4 Persistence).
     * state_blob_len == 0 means erase the stored record.
     */
    int32_t (*persist_workflow_state_fn)(
        const uint8_t* state_blob,
        size_t state_blob_len,
        void* user_ctx);

    /**
     * Load previously-persisted workflow state. Returns 0 and fills
     * state_blob/len on success; returns non-zero if no state persisted.
     */
    int32_t (*load_workflow_state_fn)(
        uint8_t* state_blob,
        size_t state_blob_capacity,
        size_t* state_blob_len,
        void* user_ctx);

    void* user_ctx;
} az_iot_su_platform_hooks;

/* --- Download handlers (OPTIONAL) ---------------------------------------- */

/**
 * Produces a file from a related file (e.g. a delta) instead of downloading
 * it in full, for files whose manifest downloadHandler id equals `id`
 * (1 to AZ_IOT_SU_MAX_DOWNLOAD_HANDLER_ID_SIZE = 64 printable ASCII characters,
 * the import manifest's limit). Registered through
 * az_iot_su_client_config_options::download_handlers. Core verifies the
 * related and the built file with read_file_fn, and downloads the file in full
 * whenever a handler cannot produce it (§4 Delta Downloads). download_fn and
 * read_file_fn also get the related file, with the file's position in the step
 * as file_index.
 */
typedef struct az_iot_su_download_handler
{
    const char* id;
    int32_t (*choose_related_file_fn)(
        const az_iot_su_client_update_manifest* manifest,
        const az_iot_su_client_update_manifest_file* file,
        uint32_t* out_related_file_index,
        void* user_ctx);
    int32_t (*build_file_from_related_fn)(
        const az_iot_su_client_update_manifest_file* file,
        const az_iot_su_client_update_manifest_file* related_file,
        uint32_t file_index,
        void* user_ctx);
    /* OPTIONAL: once a workflow with a file naming the handler ends (before
     * its terminal report), with its outcome; CANCELED when replaced. */
    void (*workflow_ended_fn)(
        const az_iot_su_client_update_manifest* manifest,
        az_iot_su_outcome outcome,
        void* user_ctx);
    void* user_ctx;
} az_iot_su_download_handler;

/* --- Crypto (REQUIRED, from the connection client) ----------------------- */

/**
 * Software updates take SHA-256 and RS256 verification from the connection
 * client's crypto backend (az_iot_connection_client_options::crypto, declared
 * in az_iot_crypto.h). The core links no crypto library.
 *
 * The backend is PURE CRYPTOGRAPHIC PRIMITIVES only: SHA-256 (init / update /
 * final) and verify_rs256. It does not parse JWS, decode base64url, resolve
 * keys, or enforce revocation; core does all of that (see §6). Software updates
 * need verify_rs256, which is optional for other features.
 *
 * Shipped backends: az_iot_crypto_openssl(), az_iot_crypto_mbedtls().
 */

/* --- Root key store (owned and managed by software updates core) ---------------------- */

/**
 * An RSA root public key trusted to sign Signed JWKs (SJWKs). Root keys are
 * managed by software updates core — NOT by the crypto backend — so that key resolution by
 * `kid` and revocation policy are written once, in portable code.
 *
 * All fields are caller-owned. Core stores the pointers (no deep copy of key
 * bytes); the arrays MUST outlive the client. Keys may be compiled-in
 * constants (see az_iot_su_microsoft_root_keys()) or loaded at runtime.
 */
typedef struct az_iot_su_root_key
{
    const char*    kid;           /* JWK key id, matched against the SJWK header `kid`. */
    const uint8_t* modulus;       /* big-endian RSA modulus (n). */
    size_t         modulus_len;
    const uint8_t* exponent;      /* big-endian RSA exponent (e). */
    size_t         exponent_len;
    bool           disabled;      /* true = revoked/disabled; rejected during resolution.
                                     Kept in the list only for auditability. */
} az_iot_su_root_key;

/* --- Device properties (plain struct, deep-copied by the client) --------- */

typedef struct az_iot_su_update_id_info
{
    const char* provider;
    const char* name;
    const char* version;
} az_iot_su_update_id_info;

typedef struct az_iot_su_custom_property
{
    const char* name;
    const char* value;
} az_iot_su_custom_property;

/**
 * Device properties supplied by the application. All fields are caller-owned;
 * the client DEEP-COPIES them into its cache buffer at init() and on
 * update_device_properties(). After those calls return, the application MAY
 * mutate or free this struct and the arrays/strings it points to.
 */
typedef struct az_iot_su_device_properties
{
    const char*                         manufacturer;
    const char*                         model;
    az_iot_su_update_id_info           installed_update_id;
    const az_iot_su_custom_property* custom_properties;       /* caller's array, MAY be NULL */
    size_t                              custom_properties_count;
} az_iot_su_device_properties;

/* --- Client struct -------------------------------------------------------- */

typedef struct az_iot_su_client
{
    struct
    {
        az_iot_su_channel channel;   /* software updates channel bound to the connection client */
        az_iot_su_platform_hooks hooks;
        const az_iot_crypto* crypto; /* the connection client's backend */
        /* Root-key store, in the workspace (limits.max_root_keys entries). Key bytes
         * reference caller arrays; see §7. */
        az_iot_su_root_key* root_keys;
        size_t root_key_count;
        az_iot_su_state state;
        az_iot_su_client_update_request current_request;
        az_iot_su_client_update_manifest current_manifest;
        uint32_t current_step;
        uint32_t current_file;
        /* Parts of the application's workspace: update copy and its persisted
         * record, terminal record, scratch, message body, device-property cache. */
        uint8_t* request_buffer;
        uint8_t* persist_blob;
        uint8_t* terminal_blob;
        uint8_t* scratch;
        uint8_t* device_properties_buffer;
        bool device_properties_report_pending;
        /* Connection-state observer / detach safety (see §16). */
        bool detached;
    } _internal;
} az_iot_su_client;

/* --- Lifecycle ----------------------------------------------------------- */

/**
 * Configuration for az_iot_su_client_init(). Zero-initialize via
 * az_iot_su_client_config_options_default() and set the required fields:
 *   hooks:   platform operations (download/install/apply/...). See §6.
 *     Required unless library_mode.
 *   library_mode: hand each verified update to the application
 *     (UPDATE_AVAILABLE) instead of installing it; it reports with
 *     az_iot_su_client_report_status(). No hook is called, nothing is
 *     persisted, root_keys is required. See §5.3.
 *   root_keys / root_key_count: caller-owned RSA root public keys that anchor
 *     manifest trust (see §7). Core copies the small descriptor array into its
 *     fixed store (the key BYTES are referenced, not copied, so they MUST
 *     outlive the client), capped at limits.max_root_keys. For
 *     Microsoft-signed updates, pass az_iot_su_microsoft_root_keys().
 *   device_properties: caller-owned device properties, DEEP-COPIED into the cache.
 *     May be mutated/freed by the caller after init returns.
 *   limits: sizes of the workspace parts (az_iot_su_limits_default()).
 *   workspace / workspace_size: the client's memory, at least
 *     az_iot_su_workspace_size(&limits) bytes. No hidden allocation; it MUST
 *     outlive the client.
 *   replacement_policy: what a new workflow id does to a workflow that may not
 *     be replaced. AZ_IOT_SU_REPLACEMENT_DEFER (default) or
 *     AZ_IOT_SU_REPLACEMENT_ROLLBACK (not yet supported).
 *   download_handlers / download_handler_count: az_iot_su_download_handler
 *     entries with distinct ids, referenced (they MUST outlive the client).
 *     Need hooks->read_file_fn; refused in library_mode.
 */
typedef struct az_iot_su_client_config_options
{
    const az_iot_su_platform_hooks*    hooks;
    bool                                library_mode;
    const az_iot_su_root_key*          root_keys;
    size_t                              root_key_count;
    const az_iot_su_device_properties* device_properties;
    az_iot_su_limits                    limits;
    uint8_t*                            workspace;
    size_t                              workspace_size;
    az_iot_su_replacement_policy        replacement_policy;
    const az_iot_su_download_handler*  download_handlers;
    size_t                              download_handler_count;
} az_iot_su_client_config_options;

az_iot_su_client_config_options az_iot_su_client_config_options_default(void);

/* One observer registry, discriminated by event kind, matching the connection
 * client's add/remove seam so an application learns one pattern for the whole
 * SDK. Every observer receives every event; read `kind` first.
 *
 *   WORKFLOW_STATE_CHANGED -- the deployment moved. Otherwise observable only
 *     by polling az_iot_su_client_get_state(). Entering FAILED carries why
 *     (`reason`, `extended_result_code`).
 *   OPERATION_ABANDONED    -- an operation reached a verdict that stops the
 *     CLIENT re-arming it. It does NOT mean the application may not ask again;
 *     that is the intended response, which is why the event carries the route:
 *     a lost status report is not a lost update check, and the onboarding and
 *     regular fetches are asked for separately.
 *   PERSIST_FAILED / PERSIST_RECOVERED -- persist_workflow_state_fn started / stopped
 *     failing; PERSIST_FAILED again when the client gives up (see
 *     AZ_IOT_SU_PERSIST_MAX_ATTEMPTS).
 *   UPDATE_REFUSED         -- a delivered update was not processed because it
 *     does not fit a compile-time limit (workflow id or request buffer) or
 *     cannot be decoded. Reported FAILED when its workflow id is known.
 *   UPDATE_DEFERRED        -- a delivered update with a new workflow id was not
 *     started: the current workflow has changed the device, or a reboot its
 *     last apply asked for is owed; or a due retry waits for the failed
 *     attempt's report to settle.
 *   NO_UPDATE              -- an update check was answered with no update.
 *   UPDATE_DUPLICATE       -- a delivered update repeats the current workflow
 *     id, or a SUCCEEDED / SKIPPED one, and was ignored.
 *   REPORT_ACCEPTED        -- the service accepted a status report;
 *     `report_terminal` marks the workflow's final one, and `report` carries it.
 *   UPDATE_RETRY_WAIT      -- a FAILED workflow was offered again
 *     before its retry wait elapsed; `retry_after_ms` is the time left.
 *   WORKFLOW_COMPLETED     -- the terminal report is settled (accepted, or
 *     retired by the service); raised once, after that verdict's event, with
 *     `report` and `reason`. Not for a report kept after a lost session.
 *   UPDATE_AVAILABLE       -- library mode: a verified update is with the
 *     application (state DELEGATED). `request` and `manifest` stay valid until
 *     the workflow ends.
 *
 * Abandonment is raised from on_channel_result()'s no-re-arm branch, which IS
 * the definition of "the client will not retry this". Deriving both from one
 * condition is deliberate: a second list in the channel would be free to drift
 * away from the engine's. It covers PROCEED as well as FATAL -- PROCEED is an
 * update account the service cannot use, a refusal that otherwise reads
 * exactly like "no update available".
 *
 * The event carries the service diagnosis (numeric `errorCode`, the
 * best-effort error TEXT from `message`, and `trackingId`), because the
 * classification alone collapses failures needing different operator
 * responses, and trackingId is what a support request needs.
 *
 * `message` is TEXT, not a stable identifier: it usually carries the
 * originating code ("INVALID_REQUEST", "UNKNOWN_WORKFLOW_ID"), which is what
 * the classifier matches on defensively, but the same field is sometimes free
 * prose ("Deserialization error."). Applications branch on `code` and on the
 * event's `reason`. */
az_iot_result az_iot_su_client_add_observer(
    az_iot_su_client* client,
    az_iot_su_observer_callback cb,
    void* user_ctx);

az_iot_result az_iot_su_client_remove_observer(
    az_iot_su_client* client,
    az_iot_su_observer_callback cb,
    void* user_ctx);

/**
 * Initialize the software updates client. `connection` is the connection client whose DPS
 * session carries the software updates channel; `options` carries the rest (hooks,
 * crypto, trust store, device properties + caller cache). Returns
 * AZ_IOT_ERR_INVALID_ARG if a required field is NULL, replacement_policy is
 * not an az_iot_su_replacement_policy value or a download handler is
 * invalid, AZ_IOT_ERR_NOT_SUPPORTED if
 * replacement_policy is AZ_IOT_SU_REPLACEMENT_ROLLBACK, or
 * AZ_IOT_ERR_NOT_ENOUGH_SPACE if root_key_count > limits.max_root_keys or
 * the buffer is too small for device_properties. Inline: it passes the
 * application's az_iot_su_client_layout (sizeof(az_iot_su_client) and the
 * manifest limits that size it) to
 * az_iot_su_client_init_checked(), which returns AZ_IOT_ERR_INVALID_ARG
 * without touching the client if any field differs from the SDK build.
 */
static inline az_iot_result az_iot_su_client_init(
    az_iot_su_client* client,
    az_iot_connection_client* connection,
    const az_iot_su_client_config_options* options);

/**
 * Return Microsoft's compiled-in software updates root public keys (const, static storage).
 * Convenience for the common case; equivalent to passing your own array to
 * az_iot_su_client_init(). Pointer and count reference static data.
 */
const az_iot_su_root_key* az_iot_su_microsoft_root_keys(size_t* out_count);

void az_iot_su_client_deinit(az_iot_su_client* client);

/**
 * Resume a workflow after device reboot. The application MUST call this during startup.
 * If no persisted state exists, this is a no-op.
 */
az_iot_result az_iot_su_client_resume(az_iot_su_client* client);

/* --- Runtime ------------------------------------------------------------- */

/**
 * Drive the software updates state machine. The application MUST call this from its do_work loop.
 * Non-blocking: MUST process at most one chunk of work per invocation.
 */
az_iot_result az_iot_su_client_do_work(az_iot_su_client* client);

/**
 * Get the current software updates agent state.
 */
az_iot_su_state az_iot_su_client_get_state(const az_iot_su_client* client);

/**
 * The update being worked on, in either mode: the request (workflowId, unescaped
 * manifest text, signature, file URLs) from MANIFEST_RECEIVED until Idle or a
 * replacing workflow, and the parsed manifest once verified (not in FAILED).
 * NOT_FOUND when Idle.
 */
az_iot_result az_iot_su_client_get_current_update(
    const az_iot_su_client* client,
    const az_iot_su_client_update_request** out_request,
    const az_iot_su_client_update_manifest** out_manifest);

/**
 * Library mode: report the delegated update's progress or end. Terminal
 * outcomes carry 0 to AZ_IOT_SU_MAX_STEP_COUNT step results, step_<i> being
 * step_results[i]. Validated, then copied;
 * sent like any report and retried when refused. See §5.3.
 */
az_iot_result az_iot_su_client_report_status(
    az_iot_su_client* client,
    const az_iot_su_step_result* overall_result,
    const az_iot_su_step_result* step_results,
    int32_t step_results_count);

/**
 * PENDING while storage is behind what resume() needs (a write failing or
 * retried), whether or not a reboot was asked for; else READY if a hook asked
 * for a reboot, NONE if not. Checked after each do_work() and before a
 * planned exit; a FAILED workflow needs no reboot.
 */
az_iot_su_reboot_state az_iot_su_client_get_reboot_state(const az_iot_su_client* client);

/**
 * Ask for an ONBOARDING update -- the day-0/pre-registration route. Needs no
 * device record. Sends installedUpdateId when set, like the regular route.
 *
 * The application chooses the route: it is the only party that knows whether
 * it has a device record, because it persists its provisioning result across
 * boots. The service cannot be probed for it either -- "no device record" and
 * "malformed request" share one error code.
 *
 * Asynchronous: records the request; the NEXT do_work() issues it, retrying on
 * a later tick if the channel is not ready.
 *
 * timeout_ms bounds the whole wait in WALL-CLOCK terms and must be greater
 * than 0 (0 returns AZ_IOT_ERR_INVALID_ARG): the hub session is down while a
 * check runs. AZ_IOT_SU_REQUEST_DEFAULT_TIMEOUT_MS (120000) is the default for a caller
 * with no policy of its own. The bound covers the retries before the channel
 * accepts the check AND the wait for its answer after. On expiry the request
 * is dropped (the channel stops waiting, so a late answer is ignored) and
 * OPERATION_ABANDONED is raised with AZ_IOT_ERR_TIMEOUT. Per call, not a compile-time constant: a boot-time
 * onboarding probe and a nightly poll do not share a deadline.
 *
 * Time spent obeying a service-requested delay COUNTS against it. Excluding it
 * would move the deadline the caller set, and the caller plans around that
 * deadline. A delay that cannot fit ends the request at once -- waiting buys
 * nothing, since the channel refuses for its whole duration -- and the event
 * carries service_error.retry_after_ms so the application can schedule its own
 * next attempt.
 */
az_iot_result az_iot_su_client_request_onboarding_update(
    az_iot_su_client* client, uint32_t timeout_ms);

/**
 * Ask for a REGULAR (software) update -- the operational route. Requires a
 * provisioned device with a device record, and sends installedUpdateId, which
 * is how the service knows what to offer next. Same asynchronous contract.
 */
az_iot_result az_iot_su_client_request_update(az_iot_su_client* client, uint32_t timeout_ms);

/**
 * Replace the cached device properties; after success the caller MAY mutate or
 * free device_properties. No I/O or update check is scheduled. The application explicitly
 * requests an onboarding or regular check to transmit compatibility properties.
 * Also marks a workflow-status report pending; without a recorded workflow it
 * sends nothing. Status reports do not carry compatibility properties. Returns
 * AZ_IOT_ERR_NOT_ENOUGH_SPACE if the cache buffer is too small.
 *
 * Single-threaded contract: MUST be called on the do_work thread or be
 * externally serialized with do_work().
 */
az_iot_result az_iot_su_client_update_device_properties(
    az_iot_su_client* client,
    const az_iot_su_device_properties* device_properties);

#ifdef __cplusplus
}
#endif
#endif /* AZ_IOT_SU_CLIENT_H */
```

### 5.2 Device-Properties API

> **Current managed software updates cache:** strings are deep-copied into the caller's byte
> buffer; typed property/custom-property descriptors live in the client, so the
> buffer has no alignment requirement. Replacement validates the entire snapshot
> and the channel's escaped request before committing either cache. Failure preserves
> the previous accepted properties. The specified 1-5 compatibility KVP limit includes
> supplied manufacturer/model keys, not `agentProfile`; an installed ID must be absent
> or a complete nonempty triple.
> The application explicitly requests each check and chooses its route. The
> property setter refreshes the caches, but does not itself queue a fetch.

Device properties are supplied as a **plain struct** that the client
**deep-copies** into a caller-provided cache buffer. There is no callback and no
shared ownership: once `init` (or `update_device_properties`) returns, the
application owns its struct outright and may mutate or free it.

- At `init` the application passes `az_iot_su_device_properties` plus a cache
  buffer. The client MUST copy every string into the cache.
- The channel serializes compatibility properties into `agentInfo` on an explicit
  update check; the regular route also carries the cached installed ID.
- `update_device_properties()` re-copies a new struct. To publish its compatibility
  properties, the application calls `request_onboarding_update()` or `request_update()`.
  The setter's pending workflow-status report is distinct and cannot replace that
  fetch. Property-revision freshness and installed-ID promotion remain follow-ups.

```c
/* Build the struct on the stack; strings are caller-owned. */
static const az_iot_su_custom_property custom[] = {
    { "region", "westus2" },
};
az_iot_su_device_properties properties = {
    .manufacturer = "Contoso",
    .model        = "Thermostat-9000",
    .installed_update_id = { .provider = "Contoso", .name = "Thermostat", .version = "1.0.0" },
    .custom_properties = custom,
    .custom_properties_count = 1,
};

static uint8_t su_workspace[AZ_IOT_SU_WORKSPACE_DEFAULT_SIZE];
size_t root_key_count;
const az_iot_su_root_key* root_keys = az_iot_su_microsoft_root_keys(&root_key_count);
az_iot_su_client_config_options su_opts = az_iot_su_client_config_options_default();
su_opts.hooks = &hooks;
su_opts.root_keys = root_keys;
su_opts.root_key_count = root_key_count;
su_opts.device_properties = &properties;
su_opts.workspace = su_workspace; /* limits: az_iot_su_limits_default() */
su_opts.workspace_size = sizeof(su_workspace);
az_iot_su_client_init(&su, &conn, &su_opts);
/* `properties` and its strings may now be freed/reused; the client holds a deep copy. */

/* Later, when firmware version or a custom property changes at runtime: */
properties.installed_update_id.version = "1.1.0";
az_iot_su_client_update_device_properties(&su, &properties); /* carried by the next update check */
```

Device properties on the wire, end to end:

```mermaid
sequenceDiagram
    participant App
    participant SU as su_client
    participant Ch as software updates channel
    participant DPS

    Note over SU: init() deep-copies device_properties into the cache and the channel
    App->>SU: request_onboarding_update()
    SU->>Ch: request_update(onboarding)
    Ch->>DPS: update check { agentInfo }
    DPS-->>Ch: 200 { serviceConfiguration, updateMetadata? }
    Ch-->>SU: updateMetadata (when an update applies)

    Note over App: firmware/custom property changed at runtime
    App->>SU: update_device_properties(&properties)
    SU->>Ch: set_device_properties (next update check carries it)
```

### 5.3 Library mode and transport-free primitives

> Lets a consumer run its **own** software updates agent (in the spirit of
> [Azure/iot-hub-device-update](https://github.com/Azure/iot-hub-device-update))
> on the SDK's channel, parse, trust and report code, without the SDK's install
> state machine.

**Library mode (`az_iot_su_client_config_options.library_mode`).** The client keeps the
channel: update checks, ETags, retries, `Retry-After`, request timeouts and report delivery are
unchanged. It stops after verification:

```mermaid
sequenceDiagram
    participant App
    participant SU as su_client (library mode)
    participant Ch as software updates channel

    App->>SU: request_update() / request_onboarding_update()
    SU->>Ch: fetch
    Ch-->>SU: updateMetadata
    Note over SU: parse + JWS/RS256 verification
    SU-->>App: WORKFLOW_STATE_CHANGED (DELEGATED), UPDATE_AVAILABLE {request, manifest}
    opt az_iot_su_manifest_is_detached(manifest)
        Note over App: download the detached manifest file
        App->>App: az_iot_su_parse_detached_manifest(mini, request, file)
        Note over App: size, SHA-256, unwrap, parse, updateId, in app memory
    end
    loop application-owned download / install / apply
        App->>SU: report_status(IN_PROGRESS)
        SU->>Ch: reportUpdateStatus
    end
    App->>SU: report_status(SUCCEEDED | FAILED | SKIPPED, 0..AZ_IOT_SU_MAX_STEP_COUNT step results)
    SU->>Ch: reportUpdateStatus (stepResults step_0 .. step_n-1, as given)
    Note over SU: back to Idle
```

- `hooks` is optional and never called. `crypto` and `root_keys` are required: nothing is handed
  over unverified. A verification failure is reported FAILED by the SDK and not handed over.
- It reuses the managed engine: the same `do_work()` path, duplicate / replacement / retry
  detection, report pacing and resend. The only additions are the `DELEGATED` state, the
  `UPDATE_AVAILABLE` event and `az_iot_su_client_report_status()`.
- `request` / `manifest` are client-owned and valid until the workflow ends. While one is
  delegated, a different workflow id raises `UPDATE_DEFERRED`; the same id is a duplicate. A
  workflow id longer than `AZ_IOT_SU_WORKFLOW_ID_SIZE` is refused, as in the managed client.
- `az_iot_su_client_report_status()` validates before it changes anything, copies the result, and
  returns to Idle on a terminal outcome. A terminal report carries the step results the
  application gives, 0 to `AZ_IOT_SU_MAX_STEP_COUNT` and none `IN_PROGRESS`, reported as given:
  `step_<i>` is entry i, the index of the step in the manifest the application runs. The Device
  Update device API makes `stepResults` optional (any subset; recommended on failure) and the
  service drops keys naming no step, so the count is not checked against the manifest's steps.
  The managed client still reports one per manifest step. A FAILED result code is never positive
  (a positive code reads as success to the service); `CANCELED` is the service's and is refused;
  details are bounded by `result_details_size`. On SUCCEEDED the manifest's update id
  becomes the installed one. Step details go through the same path as
  `az_iot_su_client_set_step_result_details()`.
- Overall `result_details` are sent with the report they come with; the engine's terminal record
  keeps no overall details, so a resent terminal report and `WORKFLOW_COMPLETED` do not carry them.
- No `is_installed_fn`: the application checks whether an offered update is already installed
  and reports it `SKIPPED`.
- Mini manifests: `UPDATE_AVAILABLE` carries the mini manifest (no steps,
  `az_iot_su_manifest_is_detached()`); the application downloads the file named by
  `detached_manifest_file_id` and calls `az_iot_su_parse_detached_manifest()` into its own
  storage. The client keeps the mini manifest (Detached Manifests, §4).
- No persistence: a restart forgets a delegated update and the service offers it again; an
  application that reboots mid-update owns its resume. The service's own limits still apply: an
  update that outlives the DPS session hold (§2) is reported after the session renews. The
  application keeps the installed update id across restarts and passes it in
  `device_properties` at init.
- Delta updates: the manifest handed to the application carries each file's related files
  (`related_files`, up to `az_iot_su_limits::max_related_files`), `download_handler_id` and
  `properties`, and the request carries their `fileUrls`. The application's own handler applies the
  delta; the report contract does not change. The client's download handlers (§4 Delta Downloads)
  are refused in library mode.

```c
az_iot_su_client_config_options opts = az_iot_su_client_config_options_default();
opts.library_mode = true;          /* hooks may stay NULL */
opts.root_keys = az_iot_su_microsoft_root_keys(&opts.root_key_count);
/* ... crypto, device properties, workspace ... */
az_iot_su_client_init(&su, &connection, &opts);
az_iot_su_client_add_observer(&su, on_su_event, app);

/* on AZ_IOT_SU_EVENT_UPDATE_AVAILABLE: if az_iot_su_manifest_is_detached(manifest),
 * download that file and get the full manifest with az_iot_su_parse_detached_manifest()
 * into application storage; then download event->request->file_urls, check each with
 * az_iot_su_verify_file_hash(), install, then report the outcome with 0 to
 * AZ_IOT_SU_MAX_STEP_COUNT step results (steps[i] is step_<i>): */
az_iot_su_step_result done = { .outcome = AZ_IOT_SU_OUTCOME_SUCCEEDED };
az_iot_su_client_report_status(&su, &done, steps, steps_count);
```

The [library_mode sample](../../samples/software_update/pc/library_mode/README.md) runs this flow
end to end.

**Transport-free primitives.** No client, channel or transport: spans and structs only, no hidden
allocation, fail-closed. Both modes share their cores, so there is a single verified copy of the
security-critical path.

```c
/* --- Library mode: validate + parse → filled struct ---------------------- */

/**
 * Verify (JWS/RS256 signature + root-key trust + alg/kid) AND parse a deployment
 * payload into filled structs. Fail-closed: out_request/out_manifest are valid
 * only on AZ_IOT_OK. The manifest is unescaped in place, so spans inside the
 * outputs reference `request_json`, which the caller owns and MUST keep alive
 * (and stable) for as long as the structs are used. No heap, no network.
 *
 *   request_json: the `updateMetadata` object (workflowId, updateManifest,
 *     updateManifestSignature, fileUrls), exactly as the service sends it.
 *     Mutated in place (manifest string unescaped); pass a writable buffer.
 *   crypto: a backend with verify_rs256 (az_iot_su_client_init() takes the
 *     connection client's). root_keys: as az_iot_su_client_init().
 *
 * Returns AZ_IOT_OK (verified parse), AZ_IOT_ERR_NOT_FOUND
 * (no workflowId), AZ_IOT_ERR_INVALID_ARG (bad args or
 * malformed JSON), AZ_IOT_ERR_AUTH (signature/trust verification failed) or
 * AZ_IOT_ERR_INTERNAL (crypto backend fault).
 */
az_iot_result az_iot_su_parse_update_request(
    az_span request_json,
    const az_iot_crypto* crypto,
    const az_iot_su_root_key* root_keys,
    size_t root_key_count,
    const az_iot_su_update_request_storage* storage, /* file URL and related file arrays */
    az_iot_su_client_update_request* out_request,
    az_iot_su_client_update_manifest* out_manifest);

/**
 * Verify only: the trust chain az_iot_su_parse_update_request() checks, over the
 * unescaped manifest text (request->update_manifest) and its signature. Nothing
 * is parsed. AZ_IOT_ERR_AUTH on rejection, AZ_IOT_ERR_INTERNAL on a backend
 * fault; *out_error (optional) is the AZ_IOT_SU_MANIFEST_ERROR_* reason.
 */
az_iot_result az_iot_su_verify_manifest(
    az_span manifest,
    az_span signature,
    const az_iot_crypto* crypto,
    const az_iot_su_root_key* root_keys,
    size_t root_key_count,
    uint32_t* out_error);

/** Whether a parsed manifest is a mini manifest (non-empty detached_manifest_file_id). */
bool az_iot_su_manifest_is_detached(const az_iot_su_client_update_manifest* manifest);

/**
 * The full manifest of a mini manifest (from az_iot_su_parse_update_request()
 * or library mode's UPDATE_AVAILABLE), from its detached manifest file: size,
 * SHA-256, `{"updateManifest":"..."}`, updateId and no nesting are checked; the
 * file is decoded in place, and the outputs reference it. Fail-closed;
 * *out_error is the AZ_IOT_SU_MANIFEST_ERROR_* reason. out_manifest may be
 * mini_manifest when that is the caller's.
 */
az_iot_result az_iot_su_parse_detached_manifest(
    const az_iot_su_client_update_manifest* mini_manifest,
    const az_iot_su_client_update_request* request, /* its fileUrls */
    az_span detached_manifest_file,
    const az_iot_crypto* crypto,
    az_iot_su_client_update_manifest_file* related_files,
    size_t max_related_files,
    az_iot_su_client_update_manifest* out_manifest,
    uint32_t* out_error);

/**
 * Streaming SHA-256 integrity check for one file, callable from the consumer's
 * own download loop (payload bytes are not present at parse time). read_chunk is
 * invoked repeatedly until it reports the end of the file.
 */
az_iot_result az_iot_su_verify_file_hash(
    const az_iot_su_client_update_manifest_file* file,
    const az_iot_crypto* crypto,
    int32_t (*read_chunk)(size_t offset, uint8_t* buf, size_t cap, size_t* out_read, void* ctx),
    void* read_ctx);

/**
 * Decode a manifest string the parser keeps escaped, such as a file id
 * (`f\u0031` is `f1`), before using it as a name or comparing it.
 */
az_iot_result az_iot_su_decode_manifest_string(az_span escaped, az_span out, az_span* out_decoded);

/**
 * Build the reportUpdateStatus request body for a report, without a client or
 * a channel: the body the managed client and library mode send. Invalid reports
 * (empty workflow id, incomplete installed update id, outcome / failure-origin
 * mismatch) are INVALID_ARG; a body that does not fit is NOT_ENOUGH_SPACE.
 */
az_iot_result az_iot_su_build_report(
    const az_iot_su_report* report,
    uint8_t* out_json,
    size_t out_size,
    size_t* out_len);
```

**Boundaries (consumer-owned in library mode).** Core provides channel, parse, trust, integrity
and report formatting only. Step/content-handler dispatch (switch on the manifest `handler`
string), component enumeration, delta/`relatedFiles` download handlers, diagnostics/log upload,
and privilege separation (`adu-shell`) remain the agent author's responsibility.

---

## 6. Cryptographic Verification — Pluggable Backend

### Design Decision: No Built-in Crypto Backend

The core software updates library (`src/features/su/`) MUST NOT link any crypto library (no mbedTLS, no OpenSSL). All cryptographic operations MUST go through the connection client's `az_iot_crypto` backend (`az_iot_connection_client_options::crypto`), which every feature that needs crypto shares. Rationale:

1. **Portability** — Different platforms use different crypto stacks (mbedTLS on ESP32, OpenSSL on Linux, WolfSSL on some RTOS, hardware crypto on secure MCUs). Linking any one forces an unwanted dependency on all others.
2. **HSM support** — Customers with hardware security modules need their crypto to route through PKCS#11 or vendor APIs. A hooks-only model naturally supports this.
3. **Binary size** — Embedded targets (ESP32) cannot afford unused crypto code. The customer links only what they need.
4. **One backend per device** — The backend is set once on the connection client and shared, so a device cannot end up with two crypto libraries for two features.

### Design Decision: The Backend Is Pure Primitives; Core Owns the Orchestration

A naïve design would expose a single `verify_jws_fn(jws_token, len)` and make the
adapter do everything: JWS compact parsing, base64url decoding, SJWK extraction,
JWK parsing, root-key resolution by `kid`, revocation enforcement, **and** the
signature math. That is the wrong split:

- It forces **every** backend (mbedTLS, OpenSSL, HSM) to re-implement the same
  security-sensitive, non-cryptographic parsing — duplicated and error-prone.
- It scatters **root-key management and revocation policy** across adapters,
  when that logic is platform-independent.

Instead, the backend is reduced to **pure primitives** — `verify_rs256` plus
incremental SHA-256 (the SDK composes one-shot SHA-256 from it) — and **Software
updates core owns all orchestration**:

| Responsibility | Owner |
|----------------|-------|
| JWS compact parsing, base64url decode | **core** (uses `az::core` base64/JSON it already links; base64 through `az_iot_base64_decode()`) |
| SJWK extraction, JWK `n`/`e` parsing | **core** |
| Root-key store, `kid` resolution | **core** (see §7) |
| Revocation enforcement (disabled kids) | **core** |
| `alg` validation (MUST be `RS256`) | **core** |
| Root Key Package verify/apply | **core** (not implemented; see §11) |
| RSA-PKCS1-v1_5/SHA-256 signature math | **backend** (`verify_rs256`) |
| SHA-256 digest | **backend** (`sha256_*`) |

Consequences: backends are tiny and identical in shape ("RSA verify + SHA-256");
the security-critical parsing and policy are written and reviewed once; an HSM
backend still works because verification uses only **public** keys.

#### Which algorithm? RS256, enforced from the wire

Software updates manifests are signed with **RS256** (RSASSA-PKCS1-v1_5 over SHA-256). This is
established two ways, and the doc/contract reflect both:

1. **Runtime assertion** — every JWS protected header (both the SJWK header and
   the manifest JWS header) carries `"alg":"RS256"`. Core MUST read `alg` and
   **reject** any token whose `alg` is not exactly `RS256`. The algorithm is
   therefore validated from the wire, never assumed.
2. **Contract** — the function is named and documented `verify_rs256`, so a
   backend knows precisely which primitive to implement. Supporting a future
   algorithm (e.g. ES256) would add a new optional function **and** a new
   accepted `alg` value in core — existing backends are unaffected.

### Pre-built Crypto Backends

We ship ready-to-use `az_iot_crypto` backends. Because root keys live in core, a
backend takes **no key material** — it only provides the primitives:

| Backend | Location | Crypto Library | Target |
|---------|----------|---------------|--------|
| mbedTLS | `adapters/crypto_mbedtls/` | mbedTLS 3.6 LTS or 4.1+ (PSA Crypto) | ESP32, constrained Linux |
| OpenSSL | `adapters/crypto_openssl/` | OpenSSL 3.0+ | Linux, general-purpose |

```c
copts.crypto = az_iot_crypto_mbedtls(); /* adapters/crypto_mbedtls/az_iot_crypto_mbedtls.h */
```

### Manifest Signature (JWS) Verification Flow

The manifest is protected by a **two-level** signature chain. Core performs every
parsing and resolution step and calls `verify_rs256` only for the two
signature checks (the green "verify" edges):

```mermaid
graph TD
    RK["Root key store (core; kid-indexed, §7)"]
    H1["1. core: parse manifest JWS header,<br/>assert alg=RS256, read sjwk + kid"]
    H1 -->|"resolve kid → root key (reject if disabled/unknown)"| RK
    RK -->|"verify_rs256(root key, sjwk signed bytes, sjwk sig)"| SJWK["2. SJWK verified → parse signing key (n,e)"]
    SJWK -->|"verify_rs256(signing key, manifest signed bytes, manifest sig)"| M["3. Manifest JWS verified"]
    M -->|"core: SHA-256(manifest body) == hash in updateManifestSignature"| BIND["4. Manifest bound to deployment"]
    BIND --> F["5. Per-file SHA-256 hashes now trusted (§ Payload Hash Verification)"]
```

Worked sequence inside core (`verify_jws` is internal, not a hook):

1. Split the manifest JWS into `header.payload.signature`; base64url-decode the
   header; parse JSON. Assert `alg == "RS256"`; read the embedded `sjwk` (a JWS
   itself) and the `kid` it references.
2. Resolve `kid` against the root-key store. If not found, or the matching key
   is `disabled`, fail with `0x1` (manifest verification).
3. Split the `sjwk` into its own `header.payload.signature`; reconstruct its
   signed bytes (`base64url(header) + "." + base64url(payload)`); call
   `verify_rs256(root.modulus, root.exponent, sjwk_signed, sjwk_sig)`. On
   failure → `0x1`.
4. Parse the now-trusted SJWK payload as a JWK; base64url-decode `n` and `e` to
   get the **signing key**.
5. Reconstruct the manifest's signed bytes; call `verify_rs256(signing.n,
   signing.e, manifest_signed, manifest_sig)`. On failure → `0x1`.
6. The manifest JSON is now trusted. Core computes `SHA-256` over the manifest
   body and compares it to the hash in `updateManifestSignature` from the
   `updateMetadata` offer, binding the signed manifest to *this* deployment.

Only after all six steps succeed does core trust any field in the manifest —
including the per-file `sha256` hashes used below.

### Payload Hash Verification

Each file's SHA-256 hash (from the now-trusted manifest) MUST be verified after
download. Core streams the file back through `read_file_fn` and the backend's
SHA-256, with the state in a caller-owned context (no allocation):

```c
az_iot_sha256_ctx hash_ctx;
crypto->sha256_init(crypto, &hash_ctx);
while (chunk = read_next_chunk()) {
    crypto->sha256_update(crypto, &hash_ctx, chunk.data, chunk.len);
}
uint8_t computed[AZ_IOT_SHA256_SIZE];
crypto->sha256_final(crypto, &hash_ctx, computed); /* also releases hash_ctx */
// core compares computed vs the manifest hash; mismatch aborts the download.
```

---

## 7. Root Key Provisioning & Rotation

### Industry Approaches

| System | Key Provisioning Strategy |
|--------|--------------------------|
| **TUF (The Update Framework)** | Offline root keys sign a `root.json` metadata file that lists trusted intermediate keys + expiry. Root rotation = publish new `root.json` signed by threshold of old keys. |
| **Android Verified Boot** | Root of trust in hardware fuses (OTP). Key rotation via chained vbmeta images (each signed by previous key). |
| **MCUboot (Zephyr)** | Signing key hash burned into bootloader image at manufacturing time. Key rotation requires bootloader update. |
| **Software updates Reference Agent** | Root public keys hardcoded in agent binary. Root Key Packages (self-signed JWS) deliver new keys + revocation lists. |

### Our Approach: Compiled-in + Runtime-loadable (Both), Core-owned Store

The root-key store lives in **Software updates core**, not in the crypto backend (see §6). Its
capacity is the run-time limit `az_iot_su_limits::max_root_keys` (default
`AZ_IOT_SU_DEFAULT_MAX_ROOT_KEYS`, 8).

`az_iot_su_client_init` accepts an `az_iot_su_root_key[]` and copies the
descriptors into the workspace (key bytes are referenced, not copied). `init` returns `AZ_IOT_ERR_NOT_ENOUGH_SPACE` if more
keys are supplied than the store can hold.

**Compiled-in keys:**
- Core ships Microsoft software updates root public keys as `const` data, returned by
  `az_iot_su_microsoft_root_keys()`.
- These serve as the "trust on first use" baseline for new devices.

**Runtime-loadable keys:**
- The caller MAY instead pass its own `az_iot_su_root_key[]` at `init`,
  enabling: (a) loading keys from a config file or NVS, (b) provisioning keys at
  manufacturing, (c) private deployment keys.

### Stale devices

A device that sits unpowered for a long time may boot with root keys that have since been rotated
or revoked. The root-key store is fixed at `init` and changes only with firmware; runtime root-key
package rotation is not implemented (§11).

---

## 8. Platform Adapters — In `adapters/su/`, Not in `src/`

### Design Decision

Platform-specific code (Linux libcurl downloads, ESP32 OTA partition writes, etc.) MUST reside in `adapters/su/`, NOT in `src/features/su/`. The core library MUST remain maximally abstract.

**Rationale:**

1. **Consistency with existing pattern** — MQTT adapters live in `adapters/paho/` and `adapters/az_mqtt/`, not in `src/core/`. Platform-specific software updates code MUST follow the same convention.

2. **Clean dependency graph** — `src/features/su/` MUST depend only on `az_iot_connection_client` (through the software updates channel), `azure-sdk-for-c` (JSON reader, request and install-result types), and the hooks vtable. It MUST NOT depend on libcurl, ESP-IDF, or OS-specific headers. This makes it compilable and testable on any platform including host-only unit tests.

3. **Customer freedom** — Customers who bring their own platform MUST NOT be forced to build/link our Linux or ESP32 code. They implement the hooks and never touch `adapters/su/`.

4. **Sample code clarity** — Samples in `samples/` pick an adapter and wire it to the core. The sample IS the integration point, not the library.

5. **Build system simplicity** — Platform adapters MUST be OPTIONAL CMake targets. There MUST NOT be platform `#ifdef` conditionals in the core.

### What goes where

| Location | Contains | Links to |
|----------|----------|----------|
| `src/features/su/` | Engine, software updates channel, wire codec, report assembly, Microsoft root keys | `az_iot_connection_client`, `azure-sdk-for-c` |
| `adapters/crypto_mbedtls/` | `az_iot_crypto`: `verify_rs256`, `sha256_*` using mbedTLS | mbedTLS |
| `adapters/crypto_openssl/` | `az_iot_crypto`: `verify_rs256`, `sha256_*` using OpenSSL | OpenSSL |
| `adapters/su/esp32/` | ESP32 platform hooks (download, OTA install, persistence); ESP-IDF component in `platforms/esp32/components` | ESP-IDF |
| `adapters/su/delta/` | The reference `microsoft/delta:1` download handler, POSIX (§8.2) | `libdl`; the delta processor at run time |
| `samples/software_update/` | Samples that wire a crypto backend, platform hooks and the main loop | All of the above |

There is no Linux platform adapter; the PC samples implement their own hooks.

### 8.1 Samples

| Sample | Shows |
|--------|-------|
| [`pc/simulated_onboarding`](../../samples/software_update/pc/simulated_onboarding/README.md) | The onboarding route on a device with no IoT Hub (`dps.provision_only`), with simulated install. |
| [`pc/simulated_regular`](../../samples/software_update/pc/simulated_regular/README.md) | The operational route, polled, on a registered device, with simulated install. |
| [`pc/http_download`](../../samples/software_update/pc/http_download/README.md) | The application-owned download: libcurl, non-blocking, through the connection's proxy; real hash check; chunked simulated install. |
| [`pc/multi_step`](../../samples/software_update/pc/multi_step/README.md) | A multi-step update: per-step backup/install/apply/restore, reverse rollback, device failure codes, `az_iot_su_client_set_step_result_details()` and the final report from `REPORT_ACCEPTED`. |
| [`esp32`](../../samples/software_update/esp32/README.md) | A real OTA install on ESP32: onboarding route until registered, operational after. |

The PC samples verify manifests for real (OpenSSL, Microsoft root keys) and simulate download and
install; their READMEs list the simulation knobs.

Built with `AZ_IOT_WITH_SU_DELTA`, `pc/http_download` registers the delta handler (§8.2) with the
real delta processor, and `pc/simulated_regular` registers it with a simulated processor when
`SU_SIM_FILE_DIR` is set. The ESP32 sample registers no handler.

### 8.2 Delta updates: the reference `microsoft/delta:1` handler

`adapters/su/delta/` implements the `microsoft/delta:1` download handler of the Device Update
reference agent as an `az_iot_su_download_handler`. It rebuilds an update file from a delta
related file and the file of an earlier update, the *source*, kept in a source cache.

| | |
|---|---|
| Build | `-DAZ_IOT_WITH_SU_DELTA=ON` (default OFF; ON in the Linux presets). POSIX only: configuring it elsewhere fails. |
| Target, header | `azure::iot::su_delta`, `az_iot_su_delta.h`; pkg-config `azure-iot-sdk-su_delta` |
| Links | `az_iot_core` and `libdl`. Not the delta processor: it is loaded at run time. |

```c
az_iot_su_delta_handler_options az_iot_su_delta_handler_options_default(void);
az_iot_result az_iot_su_delta_handler_init(az_iot_su_delta_handler*, const az_iot_su_delta_handler_options*);
az_iot_su_download_handler az_iot_su_delta_handler_get_download_handler(az_iot_su_delta_handler*);
az_iot_result az_iot_su_delta_handler_get_source_cache_path(const az_iot_su_delta_handler*,
    az_span provider, az_span hash_algorithm, az_span hash, char* path, size_t path_size);
void az_iot_su_delta_handler_deinit(az_iot_su_delta_handler*);
```

| Option | Default | Meaning |
|---|---|---|
| `get_file_path_fn` | required | Where the application's `download_fn` stores a file (below) |
| `source_cache_directory` | `/var/lib/adu/sdc` | Source cache; created when needed |
| `apply_delta_fn` | `NULL`: `libadudiffapi` | Delta processor |
| `library_path` | `libadudiffapi.so` | The default processor's library, for `dlopen()` |
| `user_ctx` | `NULL` | Passed to `get_file_path_fn` and `apply_delta_fn` |

**Flow.** For a manifest file whose `downloadHandler` is `microsoft/delta:1`:

1. `choose_related_file_fn` picks the first related file whose source is in the cache. The
   related file's `properties` name the source: `microsoft.sourceFileHash` (base64) and
   `microsoft.sourceFileHashAlgorithm` (e.g. `sha256`).
2. The client downloads that related file with `download_fn` and checks its hash.
3. `build_file_from_related_fn` applies the delta to the source and writes the update file.
4. The client checks the built file's hash with `read_file_fn`, as for a downloaded file.
5. When the workflow ends, `workflow_ended_fn` unlocks the source and removes an unfinished
   build; if it succeeded, it also stores the update's files in the cache.

The client downloads the full file instead when the handler declines or fails, or a hash does not
match.

**Storage contract.** The handler works on files, where the application's hooks keep them:
`get_file_path_fn(file, file_index, ...)` returns the path at which `download_fn` stores `file`
and `read_file_fn` reads it. It is called for related files too, with the owning file's index as
`download_fn` gets. The handler reads the delta at the related file's path and writes the built
file at the update file's path, which may be the same. Files of several steps may share a path,
e.g. with storage by slot only: the handler caches only the last one downloaded there. The samples
use their download path: `SAMPLE_DOWNLOAD_PREFIX<file id>` in `pc/http_download`,
`SU_SIM_FILE_DIR/<file id>` in `pc/simulated_regular`.

**Source cache.** The reference agent's layout, so both can share a cache:
`<directory>/<provider>/<algorithm>-<hash>`. In `<provider>` and `<algorithm>`, characters other
than letters, digits and `-` become `_`; in the base64 hash, `+`, `/` and `=` become `_2B`, `_2F`
and `_3D`.

- When a workflow succeeds, and a file of the update names `microsoft/delta:1` (the client calls a
  handler on success only then), each file of the update with a SHA-256 hash is moved (renamed, or copied
  across file systems) from its `get_file_path_fn` path into the cache. It replaces the entry
  there, which may hold other bytes, unless a handler builds from it. Without that file (e.g.
  already moved), an entry of the file's size counts as stored.
- Then every other entry of the update's provider is removed: the cache keeps the latest update
  per provider, the sources of its next delta. Entries a handler builds from are kept.
- Handlers sharing the cache, in one process or several, store and evict a provider's entries one
  at a time, holding a lock on its directory: a success waits while another handler's runs.
- So the first update of a device is a full download, and seeds the cache when a file of it names
  `microsoft/delta:1`, related files or not. To make it a delta, or without that name, seed the
  cache with the factory image at `az_iot_su_delta_handler_get_source_cache_path()`.
- Failing to store an entry is logged; it does not fail the workflow, whose result is already
  reported.

**Delta processor.** The default is `libadudiffapi.so` from
[Azure/iot-hub-device-update-delta](https://github.com/Azure/iot-hub-device-update-delta),
`dlopen()`ed on first use through its C API (`adu_diff_apply_create_session()`,
`adu_diff_apply()`...).

- When it cannot be loaded, or lacks a symbol, `choose_related_file_fn` logs a warning and
  declines, so every file is downloaded in full.
- It does not check that the source is the expected file. A wrong source builds a wrong file,
  which the built file's hash check rejects.
- On failure it leaves a partial file: the handler removes it.
- It runs inside `az_iot_su_client_do_work()` and blocks it until the file is built. An
  application that cannot block that long sets `apply_delta_fn` to run the processor elsewhere,
  returning `AZ_IOT_SU_RESULT_IN_PROGRESS` until it is done.

**Platforms.** POSIX (Linux). The published processor package is Linux x86_64 and needs glibc 2.34
or later. ESP32 and Windows register no handler: their files are always downloaded in full.

**Tests and CI.**

| Test | What |
|---|---|
| `az_iot_tests_su_delta` | Unit: cache path encoding, lookup, store and eviction; the rebuild through a fake `apply_delta_fn` and the samples' `simulate_delta_apply`, with partial target cleanup and a delta at the target's path; files of several steps at one path; a stored entry is refreshed from the application's file unless built from; handlers sharing a cache keep their own build files, do not evict a source being built from or an entry stored again since opened, and store and evict a provider's entries one at a time; a missing library or symbol declines. |
| `az_iot_tests_su_delta_interop` | The real `libadudiffapi.so` rebuilds the committed `target.swu` from `source.swu` and `delta.bin` (SHA-256 checked); a truncated delta fails and leaves no target. |

- The vectors are in `tests/unit/data/su_delta/`, with `SHA256SUMS`. They are regenerated, byte for
  byte, by `tests/support/gen_su_delta_vectors.sh` with the pinned DiffGenTool.
- The interop test is built only when `-DAZ_IOT_SU_DELTA_TEST_LIBRARY=<path>` is set. Configuring
  fails when that file is missing or the handler is not built.
- [`eng/install-su-delta-processor.sh`](../../eng/install-su-delta-processor.sh) downloads the
  pinned `.deb` package, checks its SHA-256 and extracts it with `dpkg-deb -x` (no root). It
  prints the library path.
- The composite action
  [`install-su-delta-processor`](../../../.github/actions/install-su-delta-processor/action.yml)
  runs it with the package cached under its SHA-256.
- `ci-c.yml` uses it in the Linux legs of the build job and in the coverage job. The build job
  fails if the interop test is not registered.

---

## 9. Source Layout

```
inc/azure/iot/az_iot_su.h        public API
src/features/su/
├── su_client.c                  engine: state machine, step dispatch, persistence
├── su_channel_dps.c             software updates channel over the DPS session
├── su_detached_manifest.c       detached manifest file: verify, unwrap, parse
├── su_protocol.c                request/response codec
├── su_report.c                  structured result for the channel
├── su_root_keys_microsoft.c     compiled-in Microsoft root keys
└── internal/                    internal headers
adapters/su/{crypto_mbedtls,crypto_openssl,esp32}/
adapters/su/delta/               reference microsoft/delta:1 download handler (§8.2)
tests/unit/su_*_test.c           unit tests against a fake channel
tests/e2e/                       software updates e2e suites (see §15)
```

The sources compile into the `az_iot_core` target.

---

## 10. Integration with Existing SDK

### 10.1 software updates Update Flow

```mermaid
sequenceDiagram
    participant App
    participant SU as az_iot_su_client
    participant Ch as software updates channel
    participant DPS
    participant Hook as Platform Hook
    participant Crypto as Crypto backend

    App->>SU: request_onboarding_update() / request_update()
    SU->>Ch: request_update(route)
    Ch->>DPS: update check { agentInfo, installedUpdateId? }
    DPS-->>Ch: 200 { updateMetadata }
    Ch-->>SU: updateMetadata
    SU->>SU: parse, dedupe on workflowId
    SU->>SU: az_iot_su__parse_update_manifest() (ManifestReceived)
    SU->>Crypto: verify_rs256(root_key, sjwk_signature) (VerifyingManifest)
    SU->>Crypto: verify_rs256(signing_key, manifest_signature)
    loop For each step
        SU->>Hook: download_fn(file) [chunked]
        SU->>Hook: backup_fn(step)
        SU->>Hook: install_fn(step) [chunked]
        SU->>Hook: apply_fn(step)
    end
    SU->>Ch: report(workflowId, installResult)
    Ch->>DPS: reportUpdateStatus
```

### 10.2 do_work Integration

```c
while (running)
{
    az_iot_connection_client_do_work(&conn);   /* pumps MQTT */
    az_iot_su_client_do_work(&su);           /* drives software updates state machine (non-blocking) */
    /* Application can do other work here */
    platform_sleep_ms(100);
}
```

Operations MUST NOT be long-blocking. Each `do_work` invocation MUST process at most one chunk of work (one download chunk, one install step, etc.), then return control to the application. This allows the device to:
- Keep the MQTT connection alive (ping).
- Service other clients on the same connection.
- Service watchdog timers.
- Handle sensor readings or user interactions.

## 11. Not yet implemented

- **Root-key package download.** `rootKeyDownloadUrl` is parsed but not fetched. The root-key store
  is fixed at `init` (compiled-in Microsoft defaults or caller-supplied keys) and changes only with
  firmware.
- **Runtime root-key rotation**, threshold-signature continuity across key rollover, and a
  persisted runtime key store.
- **SDK-driven checks.** The application requests update checks and picks their route; the SDK
  runs no polling cadence or post-install re-check of its own. The one exception is the single
  check after a conflicting report (§2).
- **An operational channel over the IoT Hub connection.** Both routes run over DPS.
- **A reusable conformance suite** for customer platform hooks and crypto backends.
- **Library-mode persistence.** A delegated update is not stored: after a restart the service
  offers it again.

---

## 12. Security Considerations

| Concern | Requirement |
|---------|------------|
| Manifest tampering | Core MUST parse JWS/SJWK, enforce `alg == RS256`, and verify both signatures via `verify_rs256` before any download |
| Payload corruption/MITM | The client MUST verify SHA-256 hashes (streaming) from the signed manifest |
| Key compromise | v1 MUST support per-root disable/revocation in the in-memory key store; runtime Root Key Package rotation is not implemented (§11) |
| Privilege escalation | The SDK MUST NOT assume root; privilege management is the platform hook's responsibility |
| Rollback attacks | `is_installed_fn` MUST perform version comparison; the service controls deployment targeting |
| Memory safety | The core state machine MUST NOT perform dynamic allocation; all buffers MUST be caller-provided or static |
| Crypto side-channels | Crypto MUST be delegated to well-audited libraries through the crypto backend; HSM support MUST be possible |
| Supply chain (compromised adapter) | The core library MUST contain no cryptographic primitive (it only composes HMAC from the backend's SHA-256) — attack surface limited to what customer explicitly links |

---

## 13. Resolved Design Decisions

| # | Question | Decision |
|---|----------|----------|
| 1 | Chunked vs blocking download | **Both.** `download_fn` MUST return `IN_PROGRESS` for chunked (re-invoked next do_work) or `SUCCESS` for blocking completion. Adapters MAY choose their model. |
| 2 | Root key provisioning | **Both compiled-in and runtime-loadable, core-owned.** Core ships Microsoft defaults (`az_iot_su_microsoft_root_keys()`), callers MAY override at `init`. Runtime Root Key Package rotation is not implemented (§11). |
| 3 | Manifest algorithm | **RS256 only (v1).** Core MUST reject any JWS with `alg != RS256`; the crypto backend MUST implement `verify_rs256`. |
| 4 | Manifest version | **v5 only.** The client MUST support manifest v5. Earlier versions MUST NOT be supported. |
| 5 | Multi-file handling | **Per-file.** `download_fn` MUST be called at most once per do_work (for a file, or the related file a download handler chose), with `file_index`/`file_count` for progress awareness. Operations MUST NOT be long-blocking. |
| 6 | Thread safety | **Single-threaded.** The software updates client MUST NOT use internal locks or threads. Applications that need concurrency MUST wrap externally. |

---

## 14. The azure-sdk-for-c dependency

`azure-sdk-for-c` (vendored in `c/deps/azure-sdk-for-c`) provides the JSON reader and base64 decoder the engine
builds on. The request, manifest and install-result types are the SDK's own (`az_iot_su.h`);
nothing of its Device Update client module is used.

azure-sdk-for-c is archived: it takes no upstream fixes, so the SDK owns what it needs to change.

**What azure-sdk-for-c does NOT provide:**
- State machine / workflow orchestration.
- JWS signature verification.
- Any network I/O (download, MQTT).
- Platform hooks for install/apply/backup/restore.

### Manifest parsing: SDK-owned

The SDK parses the update manifest itself (`src/features/su/su_manifest.c`,
`az_iot_su__parse_update_manifest()`) on the azure-sdk-for-c JSON reader, into the
`az_iot_su_client_update_manifest` types `az_iot_su.h` defines. Owning it lets the SDK accept what
the service sends without an upstream release:

- unknown members are skipped at every level (top level, `updateId`, `instructions`, steps,
  `handlerProperties`, files), so a service-side addition does not fail parsing;
- file `mimeType`, `properties` (unparsed object text), `downloadHandler` id and `relatedFiles`
  (delta updates) are kept. Up to `az_iot_su_limits::max_related_files` related files are kept;
  more are left out with a `WARNING` log, and a related file keeps at most
  `AZ_IOT_SU_MAX_FILE_HASH_COUNT` hashes, so neither refuses the update;
- a known member of the wrong type, or malformed JSON, fails with `AZ_IOT_ERR_INVALID_ARG`.

We own:

1. **Manifest parsing** — one pass, bounded by the manifest limits below.
2. **State machine** — orchestrating the Download → Backup → Install → Apply → (Restore) lifecycle.
3. **JWS verification** — via the connection client's crypto backend.
4. **Channel integration** — carrying an update manifest in and a structured report out, through the `az_iot_su_channel` vtable; the software updates channel serializes both.
5. **Platform hooks** — the vtable for download, install, apply, etc.

### What azure-sdk-for-c Provides (Sufficient As-Is)

| Capability | Assessment |
|-----------|------------|
| `az_json_reader` | Used by the manifest parser and the wire codec |
| Reported-property JSON formatting (agent state + per-step results) | Not used; `az_iot_su_build_report()` and the channel build the `reportUpdateStatus` body |
| Service property acknowledgement formatting (ACCEPT/REJECT) | Not used (device twin only) |
| `az_json_string_unescape()` for manifest string unescaping | Not used: it stops at `\u` escapes. The SDK decodes JSON strings with `az_iot_json_string_decode()` (`src/core/json_string.c`) |
| `az_base64_url_decode()` / `az_base64_decode()` for JWS segments | Used through `az_iot_base64_decode()` (`src/core/base64.c`), which first rejects characters outside the alphabet (az_core left-shifts a negative value on them), misplaced padding and nonzero trailing bits, and decodes in blocks so the output may overwrite the input |
| `az_iot_hub_client_properties_writer_*` for PnP component wrapping | Not used (device twin only) |

### Manifest Limits

Device Update allows 10 files and 10 steps per update. The manifest arrays are sized by
`AZ_IOT_SU_MAX_STEP_COUNT`, `AZ_IOT_SU_MAX_FILE_COUNT` and `AZ_IOT_SU_MAX_FILE_COUNT_PER_STEP`
(default 10, 10 and the file count; `cmake/az_iot_su_limits.cmake`), and the hashes of a file by
`AZ_IOT_SU_MAX_FILE_HASH_COUNT` (2; manifests carry one `sha256`). They are set as public
definitions on `az_iot_core`, its installed CMake package and its pkg-config file;
`az_iot_su_client_init()` refuses an application built with other values.

The request's `file_urls` hold `AZ_IOT_SU_FILE_URL_CAPACITY(max_related_files)` entries, one per file,
one for a detached manifest file and one per related file, in the workspace (or the caller's
`az_iot_su_update_request_storage`).

The parser counts steps, files, files of a step and hashes of a file past their limits (entries
past a limit are still type-checked but not stored), logs each exceeded limit, and fails the
workflow (reported) or returns `AZ_IOT_ERR_NOT_ENOUGH_SPACE` from
`az_iot_su_parse_update_request()`. More `fileUrls` than `AZ_IOT_SU_FILE_URL_CAPACITY()` refuses the
update before processing (`AZ_IOT_SU_EVENT_UPDATE_REFUSED`, `AZ_IOT_ERR_NOT_ENOUGH_SPACE`).

The largest status report grows 117 bytes per step, so `AZ_IOT_SU_MIN_MESSAGE_SIZE` is
2176 + 128 × `AZ_IOT_SU_MAX_STEP_COUNT` (3456 by default; the base fits a 128-byte workflow id, fully
escaped). Memory cost of the default limits against 2/2 on 64-bit: `az_iot_su_client` 8264 bytes
(4104), default workspace 96480 (89504), parsed manifest
4048 (656). See [client-configuration.md](../client-configuration.md#software-updates-manifest-limits).

### Not Parsed (Matches Our Non-Goals)

| Feature | Parser | Our Position |
|---------|--------|---------------|
| Reference steps (`"type": "reference"`) | Not recognized (`type` skipped) | Non-Goal |
| Delta updates (`relatedFiles`, `downloadHandler`) | Kept (`related_files`, `download_handler_id`, `properties`) | Managed client: registered download handlers build files from related files, with a full-download fallback (§4 Delta Downloads); library mode hands them to the application's own handler |
| `mimeType` field | Must be a string; kept as `mime_type` | Not used by the SDK |

### Additional Functionality We Build (Not in azure-sdk-for-c)

| Feature | Responsibility |
|---------|---------------|
| Workflow state machine & orchestration | Our `su_client.c` |
| JWS signature verification | Our `su_client.c` (parsing/orchestration) + the backend's `verify_rs256` (RSA math) |
| SHA-256 hash computation & verification | Our `su_client.c` (compare) + the backend's `sha256_*` (digest) |
| Root key store, `kid` resolution & revocation | Our `su_client.c` (core-owned; runtime rotation not implemented, §11) |
| File download (HTTP/HTTPS) | Platform adapter hooks |
| Install/Apply/Backup/Restore execution | Platform adapter hooks |
| Update check, delivery & status reporting | Our `su_channel_dps.c` (software updates over the DPS session) |
| `agentInfo` / `installedUpdateId` on each update check | Our `su_channel_dps.c` |
| Duplicate vs. replacement detection (by `workflowId`) | Our `su_client.c` |
| Reboot coordination & state persistence | Our `su_client.c` + platform hooks |

---

## 15. Tests

Every external effect is a hook, so the engine is tested on the host with no network.

| Layer | Where | What |
| --- | --- | --- |
| Unit | `tests/unit/su_client_test.c` | The engine against a fake channel, scripted platform hooks and a mock crypto backend: state transitions, multi-step updates, rollback, signature and hash failures, persistence and resume, device properties. |
| Unit | `tests/unit/su_channel_dps_test.c`, `tests/unit/su_protocol_test.c` | The DPS channel against the connection client, and the wire codec. |
| Crypto backends | `tests/unit/crypto_mbedtls_test.c`, `tests/unit/crypto_openssl_test.c` | Known-answer RS256, SHA-256 and HMAC-SHA256 vectors through the real library (`tests/support/crypto_contract.c`). |
| Delta handler | `tests/unit/su_delta_test.c` | The `microsoft/delta:1` handler, and its interop with the real delta processor (§8.2). |
| End to end | `tests/e2e/tests/e2e_su_test.c`, `tests/e2e/tests/e2e_su_offer_test.c` | The DPS channel and offered updates against the real service. Built with `-DAZ_IOT_BUILD_E2E_SU=ON`. See [end-to-end-tests.md](end-to-end-tests.md#software-updates-e2e). |

Unit and crypto-adapter tests run on every CI build. The end-to-end suites run in their own
Azure Pipelines pipeline ([`ci-c-e2e-adu.yml`](../../../.azure-pipelines/ci-c-e2e-adu.yml)): on pull
requests, nightly and manually.

Suites never skip themselves at run time: a missing prerequisite fails the suite, and an optional
suite is excluded at build time.

---

## 16. Connection integration

The client relies on the connection client's observer registry, scopes and shared provisioning
sessions ([connection-state-and-error-propagation.md](connection-state-and-error-propagation.md)):

- The channel registers a feature-client state observer and acts only on the `DPS` scope, so it
  works whatever the hub state and under `dps.provision_only`.
- It holds registration for the onboarding check, and holds the provisioning session only while it
  has work for it. The hub session waits meanwhile (see [One MQTT session at a time](#one-mqtt-session-at-a-time)).
  The connection client paces re-establishing a failed session.
- It survives `close()` → `open()`. Device properties travel on each update check, so there is no
  re-report on reconnect.

---

## 17. References

- [connection-c.md §7](connection-c.md#7-software-updates-onboarding-and-renewal-partly-implemented) — where the update checks sit in the connection lifecycle
- [Azure Device Update documentation](https://learn.microsoft.com/azure/iot-hub-device-update/)
- [Device Update reference agent (iot-hub-device-update)](https://github.com/Azure/iot-hub-device-update)
- [Update Manifest v5 schema](https://learn.microsoft.com/azure/iot-hub-device-update/update-manifest)
- [JWS (RFC 7515)](https://datatracker.ietf.org/doc/html/rfc7515)
- [The Update Framework (TUF)](https://theupdateframework.io/) — key rotation and trust model reference
- [architecture.md](../architecture.md) — this SDK's overall architecture
