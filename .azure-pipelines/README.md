# Azure Pipelines

These are Azure DevOps Services counterparts of the .NET workflows in
`.github/workflows`, and the C end-to-end tests.

.NET CodeQL analysis, formatting and vulnerable-package checks run only in
GitHub Actions (`.github/workflows/codeql-dotnet.yml`, `ci-dotnet-format.yml`
and `ci-dotnet-vulnerable-packages.yml`). CodeQL runs weekly on Monday at
12:00 UTC; the advisory scan runs daily at 13:00 UTC. Disable or delete any
existing Azure DevOps pipelines for these checks and remove their required-check
or build-validation policies; use the GitHub Actions checks instead. Each of
these workflows ends with a gate job named after the workflow (`codeql-dotnet`,
`ci-dotnet-format`, `ci-dotnet-vulnerable-packages`): the check name for
rulesets to require.

Create a separate Azure Pipeline using **Existing Azure Pipelines YAML file** for
each entry point below. All pipelines also support **Run pipeline**.

| YAML file | Work |
| --- | --- |
| `ci-dotnet-build.yml` | Release build and unit tests on Linux and Windows |
| `ci-dotnet.yml` | Linux/Windows end-to-end tests, including file upload, excluding certificate management and longhaul: on pull requests and merge queue entries against the shared mqttv3 environment of `ci-c-e2e` (without the re-provisioning-after-deletion tests), on `main` and daily at 11:00 UTC against its own |
| `ci-dotnet-e2e-csr.yml` | Certificate-management tests, including file upload with an issued certificate, on Linux/Windows, serialized: on pull requests and merge queue entries against the shared CSR environment of `ci-c-e2e`, on `main` and daily at 11:00 UTC against its own |
| `longhaul-dotnet.yml` | Manual longhaul with duration, OS, success-rate and memory-growth parameters: the MQTTv3 scenario (stage `mqttv3`) and the MQTTv5 scenarios (stage `mqttv5`, one job each), in parallel, each stage on hubs it provisions per run with local authentication disabled |
| `ci-c-e2e.yml` | C end-to-end tests (Linux on OpenSSL 3.0 and 4.1.0, Windows on 4.1.0, one job each running four groups at the same time; the certificate-management (CSR) suites on Linux and Windows; the connecting samples and the CSR samples on Linux and Windows; the ESP32 sample in QEMU; Linux coverage and, outside pull requests and merge queue entries, the coverage combined with the unit tests') against IoT Hubs with local authentication disabled: on pull requests and `main` merge queue entries the shared environments, daily at 11:00 UTC on `main` and 14:00 UTC on `releases/public-preview` its own |
| `ci-c-e2e-adu.yml` | C software updates e2e tests and the `c/samples/software_update/pc` samples (Linux and Windows, each adapter) on the shared MQTTv5 environment's Device Update instance (`c/docs/eng/end-to-end-tests.md`); pull requests to `releases/public-preview` and its merge queue entries, and daily at 15:00 UTC on it. Its service connection principal needs **Key Vault Secrets User** on `sharedKeyVault`, **Device Update Administrator** on the Device Update account, **Storage Blob Data Contributor** on the update storage account and **Contributor** on the environment's resource group (ADR groups and jobs; the offer suite stages its regular-route offer from its test step, an Azure CLI task) |
| `ci-c-e2e-mqttv5.yml` | C MQTTv5 e2e suites (custom topics, twin, connection, telemetry, direct methods, transport, key custody) and the connecting mqttv5 and unified samples on Linux and Windows, each adapter, on the shared MQTTv5 environment (`c/docs/eng/end-to-end-tests.md`); pull requests to `releases/public-preview` and its merge queue entries, and daily at 14:30 UTC on it. Its service connection principal needs **Key Vault Secrets User** on `sharedKeyVault`, **IoT Hub Data Contributor** on the hub and **Azure Event Hubs Data Receiver** on the telemetry Event Hub |
| `cleanup-e2e-resources.yml` | Age-gated cleanup of leaked Azure Pipelines e2e resources; also daily at 02:00 UTC |
| `e2e-mqttv5-adr-namespace.yml` | Keeps the shared MQTTv5 environment's ADR namespace present and linked (`c/docs/eng/end-to-end-tests.md`); every 15 minutes on `releases/public-preview`. Its service connection principal needs **Key Vault Secrets User** on `sharedKeyVault` and **Contributor** on the environment's resource group |

On `releases/public-preview`, these pipelines cover only the classic (MQTTv3) IoT
hub: the e2e and CSR filters exclude tests with trait `Hub=MQTTv5`. MQTTv5 IoT hub
tests run in `ci-dotnet-e2e-mqttv5.yml` (pull requests and merge queue entries against the shared MQTTv5 environment of
`ci-c-e2e-mqttv5`, whose `E2E-MQTTV5-SHARED-IOTHUB-HOSTNAME`, `-DPS-CS`, `-ID-SCOPE` and `-DPS-HOST`
secrets `scripts/run-mqttv5-e2e.ps1` reads; daily at 11:45 UTC on `releases/public-preview` and
manual runs against MQTTv5 resources provisioned per run, a hub and a DPS with local authentication disabled whose
service APIs the tests call with the service connection's Microsoft Entra sign-in; parameter `environment`), and the
MQTTv5 longhaul scenarios in `longhaul-dotnet.yml` (`templates/jobs-e2e-mqttv5.yml`, `suite: longhaul`). The MQTTv5
certificate-management cases run in no pipeline:
the shared MQTTv5 environment has no symmetric-key enrollment group for them.

## Required configuration

1. Connect the GitHub repository to Azure Pipelines, or import it into Azure Repos.
   For GitHub, YAML `pr` triggers validate all target branches, but not draft PRs
   (`drafts: false`): a draft runs once it is marked ready for review. For Azure Repos,
   configure **Build validation** branch policies instead: Azure Repos does not
   implement YAML `pr` triggers. Make the build and
   `ci-dotnet`/`ci-dotnet-e2e-csr`/`ci-c-e2e` pipelines required as appropriate;
   they always report a gate, even for unrelated PRs, and skip their work when a
   PR changes none of their inputs. Do not add a path filter to these required
   pipeline definitions: a required check that never runs blocks the PR. Their CI
   triggers include GitHub's merge queue branches (`gh-readonly-queue/main/*` and
   `gh-readonly-queue/releases/*/*`), new
   branches that a path filter would not trigger; such runs skip their work like a
   PR when their commit changes none of their inputs. Pushes to `main` always run.
   The e2e pipelines need the service connection, which fork PR builds should not
   get (see 4), so fork PRs that change their inputs cannot pass them as-is.
2. Use the Azure Resource Manager service connection named
   `aziotclb service connection`, configured with workload identity federation
   in the `azure-iot-sdks/azure-iot-sdk` project. For another project, change the
   `azureServiceConnection` parameter default in each resource-using entry
   point. Authorize only those pipelines to use it. It must have the same
   resource-provisioning and role-assignment permissions as the GitHub workflows'
   Azure identity (IoT Hub, DPS, and ADR/certificate management for CSR).
   `ci-c-e2e` creates its hub and an Event Hubs namespace with local
   authentication disabled. It grants the service connection's principal
   **IoT Hub Data Contributor** on the hub, **Device Provisioning Service Data
   Contributor** (`dfce44e4-17b7-4bd1-a6d1-04996ec95633`) on the DPS, and **Azure
   Event Hubs Data Receiver** on the Event Hub, and the hub's identity **Azure
   Event Hubs Data Sender**.
   The .NET e2e and longhaul pipelines create their hubs with local
   authentication disabled too, and grant that principal **IoT Hub Data
   Contributor** on them; `ci-dotnet-e2e-mqttv5` and the MQTTv5 stage of `longhaul-dotnet` create their MQTTv5 hub with local
   authentication disabled too and grant it that role on it; their tests call that hub's service API with Microsoft Entra tokens
   (`IOTHUB_HOSTNAME_MQTTV5`); on pull requests `ci-dotnet-e2e-mqttv5` needs the role `ci-c-e2e-mqttv5` needs on the
   shared MQTTv5 hub and **Key Vault Secrets User** on `sharedKeyVault`. So that principal also needs `Microsoft.Authorization/roleAssignments/write` on
   the test resource groups (for example Owner, User Access Administrator, or
   Role Based Access Control Administrator limited to those roles).
   If that permission has a role-definition allowlist condition, include the DPS
   data role in both its request (write) and resource (delete) allowlists, retaining
   the other roles and restrictions. An Owner or User Access Administrator must
   update the delegating assignment; an assignment on a shared DPS does not
   authorize granting the role on a newly provisioned DPS.
   For `ci-c-e2e`, `ci-dotnet` and `ci-dotnet-e2e-csr` pull requests and the ESP32 jobs, it also needs **Key Vault
   Secrets User** on the shared environment's vault (`sharedKeyVault`, default
   `kv-aziotclb`), **IoT Hub Data Contributor** on its hub, **Device Provisioning Service
   Data Contributor** on its DPS and **Azure Event Hubs Data Receiver** on its Event Hub (`c/docs/eng/end-to-end-tests.md`).
   `azureLocation` (default `centraluseuap`) sets the region of the environments
   the pipelines provision; the shared environment's region is fixed.
3. Ensure the organization has Microsoft-hosted parallel-job capacity.
   `ci-c-e2e`, `ci-c-e2e-mqttv5` and `ci-c-e2e-adu`, and every pipeline's change detection and gate jobs, run on the
   Managed DevOps Pool `azure-iot-sdk-c-e2e` instead (`templates/variables-agent-pool.yml`,
   included in each such pipeline's variables), whose images have the aliases
   `ubuntu-24.04`, `ubuntu-latest`, `windows-2025` and `windows-latest`. Authorize
   `ci-c-e2e`, `ci-c-e2e-mqttv5`, `ci-c-e2e-adu`, `ci-dotnet`, `ci-dotnet-build`, `ci-dotnet-e2e-csr`,
   `ci-dotnet-e2e-mqttv5` and `longhaul-dotnet` to use that agent pool beforehand: the pool is named by a variable, so an unauthorized
   pipeline fails instead of asking for permission.
   Longhaul requests three parallel 360-minute jobs (one per scenario), so the agent entitlement must permit that
   duration; Azure DevOps' free private-project hosted jobs are limited to
   60 minutes. Shorten `durationMinutes` to leave time for build/reporting if
   using a shorter job allowance.
4. Restrict resource-using pipelines and service connections to trusted code.
   Do not expose service connections or secret variables to untrusted fork PRs.
   Configure pipeline retention and access to logs/artifacts for test credentials.
   These settings, branch policies and service connections are not created by
   committing YAML.

## Execution and cleanup

The .NET pipelines install .NET 10 explicitly and call the existing .NET build
and test commands. `ci-c-e2e` builds the C e2e tests with
the existing CMake presets; each test job restores OpenSSL 4.1.0 from the pipeline
cache and, on a miss, builds it with `c/eng/install-openssl.sh`. Relevant-change detection skips expensive
checks, provisioning and tests only on unrelated PRs; main, manual and scheduled runs execute them.
A PR is relevant to a pipeline when it changes its source directory (`c/` or
`dotnet/`, except Markdown), `common/` where used, its GitHub workflow, or one of
its `.azure-pipelines/` files: those in its `pipelineFiles` list,
`templates/jobs-detect-changes.yml` and `templates/variables-agent-pool.yml`. When a pipeline starts using another
template or script, add it to that list; detection fails if a listed file is missing.
`ci-dotnet-e2e-mqttv5` keeps its own list in `templates/jobs-e2e-mqttv5.yml`.
Test results appear in Azure Pipelines' Tests tab, coverage in Code Coverage,
and raw results in pipeline artifacts. Longhaul Markdown is also attached to
the run summary.

Provisioning uses a pinned revision of the `Azure/iot-sdks-e2e-fx` PowerShell
module and its configuration renderers, with `-DisableLocalAuth`: the hubs
accept no shared access keys. The .NET hubs, except longhaul's, have file
upload. The .NET test configuration names the hub by host name
(`IOTHUB_HOSTNAME`), with no connection string; the tests run in an `AzureCLI@2`
step on the service connection, and its sign-in issues and renews the
Microsoft Entra tokens of their hub service calls (Azure.Identity
`AzureCliCredential`). Their DPS is created with `-DisableDpsLocalAuth`: its configuration has its
service host name (`IOT_DPS_SERVICE_HOSTNAME`) instead of a connection string, and the tests
manage enrollments with the same credential, at DPS service API version 2026-11-01.
No .NET test reads device telemetry. On pull requests, `ci-dotnet` and
`ci-dotnet-e2e-csr` skip provisioning and take the shared environment's hub, DPS ID scope and DPS
connection string (`ci-dotnet-e2e-csr`: and a bootstrap identity of its CSR groups) from
`scripts/get-c-e2e-access.ps1`, like a `ci-c-e2e` job; `ci-dotnet` skips the tests in category
`ReprovisioningAfterHubDeviceDeletion`: DPS cannot register a device again after its identity is deleted
from the shared hub, which is linked to Azure Device Registry. In `ci-c-e2e`, each test job
passes the service connection's Microsoft Entra tokens to the tests: for
`https://iothubs.azure.net` (`IOTHUB_SERVICE_ACCESS_TOKEN`), for
`https://eventhubs.azure.net` (`IOTHUB_EVENTHUB_ACCESS_TOKEN`) and for
`https://azure-devices-provisioning.net` (`IOT_DPS_SERVICE_ACCESS_TOKEN`). The built-in Event
Hub-compatible endpoint accepts only shared access keys, so device telemetry is
routed to an Event Hub with local authentication disabled, read with that token.
The provisioned DPS has local authentication disabled too (`-DisableDpsLocalAuth`): its
configuration has its service host name (`IOT_DPS_SERVICE_HOSTNAME`) instead of a connection
string, and the TPM tests and sample manage their enrollments with the DPS token.
Devices keep their own credentials. The CSR e2e jobs make no hub or DPS service
calls and take no tokens. The samples jobs run on their own hub, so that their
file-upload watchers do not compete with the e2e tests'
(`scripts/run-c-samples.ps1`). On pull requests, `ci-c-e2e` skips provisioning:
each job reads the shared environment's settings from Key Vault and issues its
own device (`scripts/get-c-e2e-access.ps1`); the CSR samples take a CSR
bootstrap device and the shared hub that its group assigns to. When the CSR
samples provision theirs, Azure Device Registration links that hub and
`az iot hub` then refuses to update it, so its routing is written through Azure
Resource Manager. A provisioned run's
configuration is encrypted before artifact publication; a random AES key is passed to the test job as a secret
output variable. Temporary plaintext configuration and CSR keys are removed
after use. Unlike GitHub Actions, Azure pipeline artifacts do not have a
per-artifact one-day retention setting.

Resource groups use `<workflow-prefix>-Ado-<project-id>-<build-id>`
(`templates/variables-e2e-resource-group.yml`). Teardown takes the name from the
same template, without setup outputs or a checkout, and uses `always()` with a
15-minute cancellation grace period; it queues the deletion and does not wait
for it. The nightly janitor covers canceled agents and asynchronous deletion
failures, including CSR resources, and ignores groups younger than eight hours.
It waits up to an hour for its deletions and fails, with each group's activity
log error, if a group is not deleted. Groups without a parseable `CreatedOn` tag
are stamped on first observation and receive the shared framework's 24-hour
grace period before deletion. Its default prefixes do not touch the GitHub Actions groups.
Queue a new run rather than retrying provisioning after teardown has deleted
that run's resources.

Azure YAML PR triggers support auto-cancellation. There is no direct equivalent
here to GitHub's cancel-in-progress grouping for main/manual runs; those runs
may overlap safely because resource groups are unique per build.
