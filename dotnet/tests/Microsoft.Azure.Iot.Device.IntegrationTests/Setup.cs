// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Azure.Core;
using Azure.Identity;
using Microsoft.Azure.Iot.Device.IntegrationTests.MQTTv5;
using Microsoft.Azure.Iot.Device.IntegrationTests.Unified;
using Microsoft.Azure.Iot.Device.Models;
using Microsoft.Azure.Iot.Device.Models.Twin;
using Microsoft.Azure.Iot.Device.Unified.Connection;
using Microsoft.Azure.Devices.Provisioning.Service;
using Microsoft.Azure.Devices.Shared;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using Microsoft.Azure.Devices;
using System.Text.Json;
using Xunit;
using Microsoft.Azure.Iot.Device.Authentication;
using Microsoft.Azure.Iot.Device.Exceptions;
using Microsoft.Azure.Iot.Device.Unified.Models;

namespace Microsoft.Azure.Iot.Device.IntegrationTests
{
    public class Setup
    {
        // Test trait marking tests that run against the MQTTv5 IoT hub and its DPS. CI runs these in
        // ci-dotnet-e2e-mqttv5 and all other e2e tests in ci-dotnet, so each pipeline only needs its own hub's config.
        public const string HubTrait = "Hub";

        public const string MQTTv5HubTraitValue = "MQTTv5";

        // Read on use rather than at type initialization so that a run targeting one hub does not need the other's config.
        public static string MQTTv3IotHubHostName => GetRequiredEnvironmentVariable("IOTHUB_HOSTNAME");

        public static string MQTTv5IotHubHostName => GetRequiredEnvironmentVariable("IOTHUB_HOSTNAME_MQTTV5");

        // A DPS without shared access keys has IOT_DPS_SERVICE_HOSTNAME instead of IOT_DPS_CONNECTION_STRING.
        public static string? DpsServiceHostName => Environment.GetEnvironmentVariable("IOT_DPS_SERVICE_HOSTNAME");

        public static string? MQTTv5DpsServiceHostName => Environment.GetEnvironmentVariable("IOT_DPS_SERVICE_HOSTNAME_MQTTV5");

        public static string DpsConnectionString => GetRequiredEnvironmentVariable("IOT_DPS_CONNECTION_STRING");

        public static string DpsIdScope => GetRequiredEnvironmentVariable("IOT_DPS_ID_SCOPE");

        public static string MQTTv5DpsConnectionString => GetRequiredEnvironmentVariable("IOT_DPS_CONNECTION_STRING_MQTTV5");

        public static string MQTTv5DpsIdScope => GetRequiredEnvironmentVariable("IOT_DPS_ID_SCOPE_MQTTV5");

        // Optional; a DPS instance may not be reachable through the public global endpoint.
        public static string? DpsGlobalEndpoint => Environment.GetEnvironmentVariable("IOT_DPS_GLOBAL_ENDPOINT");

        public static string? MQTTv5DpsGlobalEndpoint => Environment.GetEnvironmentVariable("IOT_DPS_GLOBAL_ENDPOINT_MQTTV5");

        public const string TestCertificatesPassword = "some fake password";

        private static string GetRequiredEnvironmentVariable(string name)
        {
            string? value = Environment.GetEnvironmentVariable(name);
            return string.IsNullOrWhiteSpace(value)
                ? throw new InvalidOperationException($"Missing required environment variable '{name}'.")
                : value;
        }

        // IoT hub service calls use Microsoft Entra ID: the test hubs accept no shared access policy keys. So do DPS service
        // calls when the DPS has none. The Azure CLI sign-in (in CI, the AzureCLI@2 task's) issues and renews the tokens.
        private static readonly TokenCredential s_serviceCredential = new CachedTokenCredential(
            new AzureCliCredential(new AzureCliCredentialOptions { ProcessTimeout = TimeSpan.FromMinutes(1) }));

        // The scope the IoT hub service clients request their tokens for.
        private static readonly TokenRequestContext s_iotHubServiceTokenRequest = new(["https://iothubs.azure.net/.default"]);

        /// <summary>
        /// Gets the IoT hub service token into the shared cache. <see cref="IntegrationTestAssemblyFixture"/> calls this before any test starts.
        /// </summary>
        public static async ValueTask CacheIotHubServiceTokenAsync(CancellationToken cancellationToken)
        {
            await s_serviceCredential.GetTokenAsync(s_iotHubServiceTokenRequest, cancellationToken);
        }

        /// <summary>
        /// Provisions rounds of devices at once, alternating X.509 and symmetric key enrollments, until
        /// <paramref name="cleanRoundsRequired"/> rounds in a row have every device assigned and connected within
        /// <paramref name="registrationTimeout"/>. Throws if that has not happened after <paramref name="warmUpTimeout"/>.
        /// </summary>
        /// <remarks>
        /// A Device Provisioning Service that assigns devices to its IoT hub through its own identity can leave some of
        /// its first registrations in the "assigning" state for minutes, past any test's timeout, while others are
        /// assigned in seconds. A stalled registration is abandoned.
        /// </remarks>
        public static async ValueTask WarmUpDeviceProvisioningServiceAsync(
            int devicesPerRound,
            int cleanRoundsRequired,
            TimeSpan registrationTimeout,
            TimeSpan warmUpTimeout,
            CancellationToken cancellationToken)
        {
            DateTime deadline = DateTime.UtcNow + warmUpTimeout;
            int cleanRounds = 0;
            for (int round = 1; cleanRounds < cleanRoundsRequired; round++)
            {
                if (DateTime.UtcNow >= deadline)
                {
                    throw new TimeoutException(
                        $"Device Provisioning Service did not assign every device within {registrationTimeout} in {cleanRoundsRequired} rounds in a row for {warmUpTimeout}.");
                }

                bool[] assigned = await Task.WhenAll(Enumerable.Range(0, devicesPerRound).Select(async device =>
                {
                    using var registrationCancellation = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
                    registrationCancellation.CancelAfter(registrationTimeout);
                    try
                    {
                        await using UnifiedDeviceTestContext context = device % 2 == 0
                            ? await CreateConnectedUnifiedConnectionClientAsync(testAgainstClassicHub: true, cancellationToken: registrationCancellation.Token)
                            : await CreateConnectedUnifiedConnectionClientWithSymmetricKeyAsync(cancellationToken: registrationCancellation.Token);
                        return true;
                    }
                    // The client can wrap the cancellation, for example while connecting, so any failure after this
                    // registration's deadline counts as a stall.
                    catch (Exception) when (registrationCancellation.IsCancellationRequested && !cancellationToken.IsCancellationRequested)
                    {
                        return false;
                    }
                }));

                int assignedCount = assigned.Count(isAssigned => isAssigned);
                cleanRounds = assignedCount == devicesPerRound ? cleanRounds + 1 : 0;
                TestContext.Current.SendDiagnosticMessage(
                    "Device Provisioning Service warm-up round {0} at {1:HH:mm:ss}: {2} of {3} devices assigned within {4}.",
                    round, DateTime.UtcNow, assignedCount, devicesPerRound, registrationTimeout);
            }
        }

        public static ServiceClient GetMQTTv3IotHubServiceClient() => ServiceClient.Create(MQTTv3IotHubHostName, s_serviceCredential);

        public static RegistryManager GetMQTTv3IotHubRegistryManager() => RegistryManager.Create(MQTTv3IotHubHostName, s_serviceCredential);

        public static ServiceClient GetMQTTv5IotHubServiceClient() => ServiceClient.Create(MQTTv5IotHubHostName, s_serviceCredential);

        public static RegistryManager GetMQTTv5IotHubRegistryManager() => RegistryManager.Create(MQTTv5IotHubHostName, s_serviceCredential);

        public static string GetDpsIdScope(bool testAgainstClassicHub) => testAgainstClassicHub ? DpsIdScope : MQTTv5DpsIdScope;

        public static ProvisioningSettings CreateProvisioningSettings(bool testAgainstClassicHub)
        {
            ProvisioningSettings provisioningSettings = new(GetDpsIdScope(testAgainstClassicHub));
            string? globalEndpoint = testAgainstClassicHub ? DpsGlobalEndpoint : MQTTv5DpsGlobalEndpoint;
            if (!string.IsNullOrWhiteSpace(globalEndpoint))
            {
                provisioningSettings.GlobalEndpointAddress = globalEndpoint;
            }

            return provisioningSettings;
        }

        /// <summary>
        /// Creates the DPS enrollment client: with Microsoft Entra ID when IOT_DPS_SERVICE_HOSTNAME is set, else with the
        /// shared access key of IOT_DPS_CONNECTION_STRING. MQTTv5 uses the corresponding _MQTTV5 variables.
        /// </summary>
        internal static DeviceProvisioningServiceEnrollmentClient CreateDpsEnrollmentClient(bool testAgainstClassicHub = true)
        {
            string? serviceHostName = testAgainstClassicHub ? DpsServiceHostName : MQTTv5DpsServiceHostName;
            return string.IsNullOrWhiteSpace(serviceHostName)
                ? DeviceProvisioningServiceEnrollmentClient.CreateFromConnectionString(testAgainstClassicHub ? DpsConnectionString : MQTTv5DpsConnectionString)
                : DeviceProvisioningServiceEnrollmentClient.CreateWithCredential(serviceHostName, s_serviceCredential);
        }

        /// <summary>
        /// Time Device Provisioning Service may take to assign a device. The test instances intermittently answer
        /// "assigning" for one to three minutes before they assign.
        /// </summary>
        public const int DeviceProvisioningAssignmentTimeoutMilliseconds = 180 * 1000;

        /// <summary>
        /// Time a test may take for its own work, besides one device assignment.
        /// </summary>
        public const int TestOperationsTimeoutMilliseconds = 60 * 1000;

        /// <summary>
        /// Longest an MQTTv5 device waits for IoT hub's birth-ack before it reconnects: the device presence spec's first
        /// birth-ack timeout (5 minutes) plus its maximum jitter (5 minutes).
        /// </summary>
        public const int BirthAckRecoveryTimeoutMilliseconds = 10 * 60 * 1000;

        /// <summary>
        /// Time for one device assignment plus the test's own work on that connection. A test that provisions or
        /// connects again adds this once more to <see cref="TestTimeoutMilliseconds"/>.
        /// </summary>
        public const int DeviceConnectionTimeoutMilliseconds = DeviceProvisioningAssignmentTimeoutMilliseconds + TestOperationsTimeoutMilliseconds;

        /// <summary>
        /// Test timeout: one device connection and one birth-ack recovery, so neither a slow assignment nor a missing
        /// birth-ack fails the test.
        /// </summary>
        public const int TestTimeoutMilliseconds = DeviceConnectionTimeoutMilliseconds + BirthAckRecoveryTimeoutMilliseconds;

        public static async Task<MQTTv5DeviceTestContext> CreateProvisionableMQTTv5DeviceAsync(DeviceTwin? initialTwin, Device.MQTTv5.Models.ConnectionClientOptions? options = null, CancellationToken cancellationToken = default)
        {
            DeviceProvisioningServiceEnrollmentClient provisioningServiceClient = CreateDpsEnrollmentClient(testAgainstClassicHub: false);

            string deviceId = Guid.NewGuid().ToString();
            string registrationId = deviceId;
            string certId = Guid.NewGuid().ToString();
            string certPath = $"./{certId}.cer";
            string pfxPath = $"./{certId}.pfx";
            CreateTestCertificates(pfxPath, certPath, deviceId);

            X509Certificate2 certificate = X509CertificateLoader.LoadCertificateFromFile(certPath);
            X509Certificate2 pfx = X509CertificateLoader.LoadPkcs12FromFile(pfxPath, TestCertificatesPassword);

            // Create individual enrollment for the test device to provision from
            Attestation attestation = X509Attestation.CreateFromClientCertificates(certificate);
            TwinCollection initialDesiredProperties = initialTwin == null
                ? new()
                : new(JsonSerializer.Serialize(initialTwin.Desired));
            IndividualEnrollment individualEnrollment = new(registrationId, attestation)
            {
                InitialTwinState = new(new(), initialDesiredProperties)
            };
            // Cache the client-side object; the service response carries certificate metadata only.
            await provisioningServiceClient.CreateOrUpdateIndividualEnrollmentAsync(individualEnrollment, cancellationToken);

            X509AuthenticationProvider x509AuthenticationProvider = new(pfx, null);

            Device.MQTTv5.Connection.ConnectionClient connectionClient = new(options);

            return new MQTTv5DeviceTestContext()
            {
                ConnectionClient = connectionClient,
                DeviceId = deviceId,
                ConnectionProfile = IotHubConnectionType.Mqttv5,
                AuthenticationProvider = x509AuthenticationProvider,
                IndividualEnrollment = individualEnrollment,
            };
        }

        // Skip DPS registration + provisioning. Just create a device identity on the IoT hub
        public static async Task<MQTTv5DeviceTestContext> CreateMQTTv5DeviceOnDirectlyOnHubAsync(Device.MQTTv5.Models.ConnectionClientOptions? options = null, CancellationToken cancellationToken = default)
        {
            string deviceId = Guid.NewGuid().ToString();
            string registrationId = deviceId;
            string certId = Guid.NewGuid().ToString();
            string certPath = $"./{certId}.cer";
            string pfxPath = $"./{certId}.pfx";
            CreateTestCertificates(pfxPath, certPath, deviceId);

            X509Certificate2 certificate = X509CertificateLoader.LoadCertificateFromFile(certPath);
            X509Certificate2 pfx = X509CertificateLoader.LoadPkcs12FromFile(pfxPath, TestCertificatesPassword);

            Devices.Device device = new(deviceId)
            {
                Authentication = new AuthenticationMechanism()
                {
                    X509Thumbprint = new()
                    {
                        PrimaryThumbprint = certificate.Thumbprint
                    }
                }
            };

            await GetMQTTv5IotHubRegistryManager().AddDeviceAsync(device, cancellationToken);

            X509AuthenticationProvider x509AuthenticationProvider = new(pfx, null);

            Device.MQTTv5.Connection.ConnectionClient connectionClient = new(options);

            return new MQTTv5DeviceTestContext()
            {
                ConnectionClient = connectionClient,
                DeviceId = deviceId,
                ConnectionProfile = IotHubConnectionType.Mqttv5,
                AuthenticationProvider = x509AuthenticationProvider,
            };
        }

        public static async Task<MQTTv5DeviceTestContext> CreateConnectedMQTTv5ConnectionClientAsync(DeviceTwin? initialTwin, Device.MQTTv5.Models.ConnectionClientOptions? options = null, TimeSpan? certificateValidity = null, CancellationToken cancellationToken = default)
        {
            DeviceProvisioningServiceEnrollmentClient provisioningServiceClient = CreateDpsEnrollmentClient(testAgainstClassicHub: false);

            string deviceId = Guid.NewGuid().ToString();
            string registrationId = deviceId;
            string certId = Guid.NewGuid().ToString();
            string certPath = $"./{certId}.cer";
            string pfxPath = $"./{certId}.pfx";
            CreateTestCertificates(pfxPath, certPath, deviceId, certificateValidity);

            X509Certificate2 certificate = X509CertificateLoader.LoadCertificateFromFile(certPath);
            X509Certificate2 pfx = X509CertificateLoader.LoadPkcs12FromFile(pfxPath, TestCertificatesPassword);

            // Create individual enrollment for the test device to provision from
            Attestation attestation = X509Attestation.CreateFromClientCertificates(certificate);
            IndividualEnrollment individualEnrollment = new(registrationId, attestation);
            await provisioningServiceClient.CreateOrUpdateIndividualEnrollmentAsync(individualEnrollment, cancellationToken);

            X509AuthenticationProvider x509AuthenticationProvider = new(pfx, null);

            Device.MQTTv5.Connection.ConnectionClient connectionClient = new(options);
            ProvisioningSettings provisioningSettings = CreateProvisioningSettings(testAgainstClassicHub: false);

            try
            {
                ConnectionContext connectionContext = await RetryAroundAuthorizationAsync<ConnectionContext>(
                    async () => await connectionClient.ProvisionAndConnectAsync(provisioningSettings, x509AuthenticationProvider, cancellationToken: cancellationToken),
                    cancellationToken);

                return new MQTTv5DeviceTestContext()
                {
                    ConnectionClient = connectionClient,
                    DeviceId = connectionContext!.DeviceId,
                    ConnectionProfile = connectionContext!.ConnectionProfile,
                    AuthenticationProvider = x509AuthenticationProvider,
                    IndividualEnrollment = individualEnrollment,
                };
            }
            catch
            {
                // DPS may have assigned the device before connecting to the hub failed.
                try
                {
                    await MQTTv5DeviceTestContext.CleanupAsync(
                        connectionClient, connectionClient.GetCurrentConnectionContext()?.DeviceId ?? deviceId, individualEnrollment);
                }
                catch
                {
                    // Keep the original failure.
                }
                throw;
            }
        }

        public static async Task<UnifiedDeviceTestContext> CreateConnectedUnifiedConnectionClientAsync(bool testAgainstClassicHub, ConnectionClientOptions? options = null, TimeSpan? certificateValidity = null, CancellationToken cancellationToken = default)
        {
            DeviceProvisioningServiceEnrollmentClient provisioningServiceClient = CreateDpsEnrollmentClient(testAgainstClassicHub);

            string deviceId = Guid.NewGuid().ToString();
            string registrationId = deviceId;
            string certId = Guid.NewGuid().ToString();
            string certPath = $"./{certId}.cer";
            string pfxPath = $"./{certId}.pfx";
            CreateTestCertificates(pfxPath, certPath, deviceId, certificateValidity);

            X509Certificate2 certificate = X509CertificateLoader.LoadCertificateFromFile(certPath);
            X509Certificate2 pfx = X509CertificateLoader.LoadPkcs12FromFile(pfxPath, TestCertificatesPassword);

            // Create individual enrollment for the test device to provision from. The object built here is cached
            // (rather than the one the service returns from the create call) because the service response carries only
            // the certificate's metadata (thumbprint/subject), not the certificate body. Re-creating an enrollment from
            // that metadata-only object would register an enrollment that rejects this device's certificate with a 401
            // "Invalid certificate", so a test that deletes and restores the enrollment must restore this full-certificate
            // copy instead.
            Attestation attestation = X509Attestation.CreateFromClientCertificates(certificate);
            IndividualEnrollment individualEnrollment = new(registrationId, attestation);
            await provisioningServiceClient.CreateOrUpdateIndividualEnrollmentAsync(individualEnrollment, cancellationToken);

            X509AuthenticationProvider x509AuthenticationProvider = new(pfx, null);

            ConnectionClient connectionClient = new(options);
            ProvisioningSettings provisioningSettings = CreateProvisioningSettings(testAgainstClassicHub);

            try
            {
                ConnectionContext connectionContext = await RetryAroundAuthorizationAsync<ConnectionContext>(
                    async () => await connectionClient.ProvisionAndConnectAsync(provisioningSettings, x509AuthenticationProvider, cancellationToken: cancellationToken),
                    cancellationToken);

                return new UnifiedDeviceTestContext()
                {
                    ConnectionClient = connectionClient,
                    ConnectionContext = connectionContext!,
                    TestAgainstClassicHub = testAgainstClassicHub,
                    AuthenticationProvider = x509AuthenticationProvider,
                    IndividualEnrollment = individualEnrollment,
                };
            }
            catch
            {
                await UnifiedDeviceTestContext.CleanupAsync(
                    connectionClient, connectionClient.GetCurrentConnectionContext(), individualEnrollment, testAgainstClassicHub);
                throw;
            }
        }

        public static async Task<UnifiedDeviceTestContext> CreateConnectedUnifiedConnectionClientWithCertificateSigningAsync(bool testAgainstClassicHub, ConnectionClientOptions? options = null, CancellationToken cancellationToken = default)
        {
            DeviceProvisioningServiceEnrollmentClient provisioningServiceClient = CreateDpsEnrollmentClient(testAgainstClassicHub);

            string registrationId = Environment.GetEnvironmentVariable("IOT_DPS_INDIVIDUAL_REGISTRATION_ID") ?? throw new Exception("TODO");
            string deviceId = registrationId;
            string certificatePem = Environment.GetEnvironmentVariable("IOT_DPS_INDIVIDUAL_X509_CERTIFICATE") ?? throw new Exception("TODO");
            string pfxPem = Environment.GetEnvironmentVariable("IOT_DPS_INDIVIDUAL_X509_KEY") ?? throw new Exception("TODO");

            Assert.False(string.IsNullOrWhiteSpace(certificatePem));
            Assert.False(string.IsNullOrWhiteSpace(pfxPem));

            byte[] certificateBytes = Convert.FromBase64String(certificatePem);
            byte[] pfxBytes = Convert.FromBase64String(pfxPem);

            X509Certificate2 certificate = X509CertificateLoader.LoadCertificate(certificateBytes);
            X509Certificate2 pfx = X509CertificateLoader.LoadPkcs12(pfxBytes, null);

            // Create individual enrollment for the test device to provision from. See the note in
            // CreateConnectedUnifiedConnectionClientAsync: the cached enrollment must hold the full certificate body,
            // which the object the create call returns does not, so the client-side object is cached instead.
            Attestation attestation = X509Attestation.CreateFromClientCertificates(certificate);
            IndividualEnrollment individualEnrollment = new(registrationId, attestation);
            await provisioningServiceClient.CreateOrUpdateIndividualEnrollmentAsync(individualEnrollment, cancellationToken);

            X509AuthenticationProvider x509AuthenticationProvider = new(pfx, null);

            var (csrBase64, privateKey) = CertificateUtilities.GenerateCsrAndPrivateKey(registrationId, CertificateUtilities.CsrAlgorithm.RSA);

            ConnectionClient connectionClient = new(options);
            ProvisioningSettings provisioningSettings = CreateProvisioningSettings(testAgainstClassicHub);
            provisioningSettings.CertificateSigningRequest = new(privateKey, csrBase64);

            ConnectionContext connectionContext = await RetryAroundAuthorizationAsync<ConnectionContext>(
                async () => await connectionClient.ProvisionAndConnectAsync(provisioningSettings, x509AuthenticationProvider, cancellationToken: cancellationToken),
                cancellationToken);

            return new UnifiedDeviceTestContext()
            {
                ConnectionClient = connectionClient,
                ConnectionContext = connectionContext!,
                TestAgainstClassicHub = testAgainstClassicHub,
                PrivateKeyPem = pfxPem,
                AuthenticationProvider = x509AuthenticationProvider,
                IndividualEnrollment = individualEnrollment,
            };
        }

        /// <summary>
        /// Creates a symmetric-key device using an individual enrollment, or the configured certificate-management
        /// enrollment group when a CSR private key is supplied. The caller owns the private key.
        /// </summary>
        /// <param name="initialTwinState">
        /// The initial twin of the individual enrollment, which DPS applies to the device it creates in IoT hub. Not supported
        /// with <paramref name="issuedCertificatePrivateKey"/>, whose shared enrollment group this helper doesn't own.
        /// </param>
        /// <param name="beforeConnect">
        /// Called with the connection client before it provisions and connects, for example to construct feature clients
        /// so that no event raised upon connecting is missed.
        /// </param>
        public static async Task<UnifiedDeviceTestContext> CreateConnectedUnifiedConnectionClientWithSymmetricKeyAsync(
            bool testAgainstClassicHub = true,
            ConnectionClientOptions? options = null,
            AsymmetricAlgorithm? issuedCertificatePrivateKey = null,
            Microsoft.Azure.Devices.Provisioning.Service.TwinState? initialTwinState = null,
            Action<ConnectionClient>? beforeConnect = null,
            CancellationToken cancellationToken = default)
        {
            if (issuedCertificatePrivateKey != null && initialTwinState != null)
            {
                throw new ArgumentException("An initial twin needs an individual enrollment, which certificate signing doesn't use.", nameof(initialTwinState));
            }

            string registrationId = Guid.NewGuid().ToString();
            byte[] symmetricKey;
            IndividualEnrollment? individualEnrollment = null;
            if (issuedCertificatePrivateKey != null)
            {
                string groupKeyVariable = testAgainstClassicHub
                    ? "IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY"
                    : "IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY_MQTTV5";
                // The primary key of a symmetric-key enrollment group linked to a certificate policy.
                string groupKey = GetRequiredEnvironmentVariable(groupKeyVariable);

                using HMACSHA256 hmac = new(Convert.FromBase64String(groupKey));
                symmetricKey = hmac.ComputeHash(System.Text.Encoding.UTF8.GetBytes(registrationId));
            }
            else
            {
                DeviceProvisioningServiceEnrollmentClient provisioningServiceClient = CreateDpsEnrollmentClient(testAgainstClassicHub);
                symmetricKey = RandomNumberGenerator.GetBytes(32);
                string encodedSymmetricKey = Convert.ToBase64String(symmetricKey);
                Attestation attestation = new SymmetricKeyAttestation(encodedSymmetricKey, encodedSymmetricKey);
                individualEnrollment = new(registrationId, attestation)
                {
                    InitialTwinState = initialTwinState,
                };
                await provisioningServiceClient.CreateOrUpdateIndividualEnrollmentAsync(individualEnrollment, cancellationToken);
            }

            string idScope = GetDpsIdScope(testAgainstClassicHub);
            SymmetricKeyAuthenticationProvider authentication = issuedCertificatePrivateKey == null
                ? new(registrationId, idScope, symmetricKey, null)
                : new(registrationId, idScope, symmetricKey, null, issuedCertificatePrivateKey);

            ConnectionClient connectionClient = new(options);
            ProvisioningSettings provisioningSettings = CreateProvisioningSettings(testAgainstClassicHub);
            provisioningSettings.CertificateSigningRequest = issuedCertificatePrivateKey == null
                ? null
                : new(issuedCertificatePrivateKey, CertificateUtilities.GenerateCsrWithPrivateKey(registrationId, issuedCertificatePrivateKey));

            try
            {
                beforeConnect?.Invoke(connectionClient);

                ConnectionContext connectionContext = await RetryAroundAuthorizationAsync<ConnectionContext>(
                    async () => await connectionClient.ProvisionAndConnectAsync(provisioningSettings, authentication, cancellationToken: cancellationToken),
                    cancellationToken);

                return new UnifiedDeviceTestContext()
                {
                    ConnectionClient = connectionClient,
                    ConnectionContext = connectionContext,
                    TestAgainstClassicHub = testAgainstClassicHub,
                    AuthenticationProvider = authentication,
                    IndividualEnrollment = individualEnrollment,
                };
            }
            catch
            {
                await UnifiedDeviceTestContext.CleanupAsync(
                    connectionClient, connectionClient.GetCurrentConnectionContext(), individualEnrollment, testAgainstClassicHub);
                throw;
            }
        }

        public static void CreateTestCertificates(string pfxPath, string certPath, string deviceId, TimeSpan? validity = null)
        {
            var ecdsa = ECDsa.Create(); // generate asymmetric key pair
            var rsa = RSA.Create();
            var req = new CertificateRequest($"cn={deviceId}, O=TEST, C=US", rsa, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1);
            var cert = req.CreateSelfSigned(DateTimeOffset.Now, DateTimeOffset.Now.Add(validity ?? TimeSpan.FromHours(1)));

            // Create PFX (PKCS #12) with private key
            File.WriteAllBytes(pfxPath, cert.Export(X509ContentType.Pfx, TestCertificatesPassword));

            // Create Base 64 encoded CER (public key only)
            File.WriteAllText(certPath,
                "-----BEGIN CERTIFICATE-----\r\n"
                + Convert.ToBase64String(cert.Export(X509ContentType.Cert), Base64FormattingOptions.InsertLineBreaks)
                + "\r\n-----END CERTIFICATE-----");
        }

        /// <summary>
        /// Attempts a task makes before a failure the SDK marks retryable is rethrown.
        /// </summary>
        private const int RetryableFailureMaxAttempts = 3;

        /// <summary>
        /// Delay before a task is retried after a failure the SDK marks retryable.
        /// </summary>
        private static readonly TimeSpan RetryableFailureDelay = TimeSpan.FromSeconds(10);

        // This basic retry logic covers the issue where a device is created on the Hub side, but it still 
        // rejects the connection for authorization reasons. Usually, after a few seconds, the device is ready to 
        // authorize the newly created device.
        // It also retries, a bounded number of times, a failure the SDK marks retryable, such as Device Provisioning
        // Service answering 'failed' while Azure Device Registry is briefly unavailable. A device would retry it under
        // its reconnection policy; a test that provisions directly gets it thrown instead.
        public static async Task<T> RetryAroundAuthorizationAsync<T>(Func<Task<T>> taskToRetry, CancellationToken cancellationToken)
        {
            int retryableFailures = 0;
            while (true)
            {
                try
                {
                    return await taskToRetry.Invoke();
                }
                catch (Exception e) when (e.Message.Contains("NotAuthorized"))
                {
                    System.Diagnostics.Trace.TraceWarning("Retrying after an authorization failure: {0}", e.Message);
                    await Task.Delay(TimeSpan.FromSeconds(1), cancellationToken);
                }
                catch (DeviceException e) when (e.Retryability == ErrorRetryability.Retryable && ++retryableFailures < RetryableFailureMaxAttempts)
                {
                    System.Diagnostics.Trace.TraceWarning("Retrying after retryable failure {0} of {1}: {2}", retryableFailures, RetryableFailureMaxAttempts, e.Message);
                    await Task.Delay(RetryableFailureDelay, cancellationToken);
                }
            }
        }

        /// <inheritdoc cref="RetryAroundAuthorizationAsync{T}(Func{Task{T}}, CancellationToken)"/>
        public static Task RetryAroundAuthorizationAsync(Func<Task> taskToRetry, CancellationToken cancellationToken)
        {
            return RetryAroundAuthorizationAsync<bool>(async () =>
            {
                await taskToRetry.Invoke();
                return true;
            }, cancellationToken);
        }

        // Polls a condition until it becomes true or the timeout elapses.
        public static async Task<bool> WaitUntilAsync(Func<Task<bool>> condition, TimeSpan timeout, CancellationToken cancellationToken)
        {
            DateTime deadline = DateTime.UtcNow + timeout;
            while (DateTime.UtcNow < deadline)
            {
                cancellationToken.ThrowIfCancellationRequested();

                if (await condition())
                {
                    return true;
                }

                await Task.Delay(TimeSpan.FromSeconds(2), cancellationToken);
            }

            return false;
        }

        public static async Task<bool> DeviceExistsAsync(RegistryManager registryManager, string deviceId, CancellationToken cancellationToken)
        {
            try
            {
                return await registryManager.GetDeviceAsync(deviceId, cancellationToken) != null;
            }
            catch
            {
                // Treat any failure to read the device (including a not-found response) as the device not being present.
                return false;
            }
        }
    }
}
