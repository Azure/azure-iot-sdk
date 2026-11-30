// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Azure.Core;
using Azure.Identity;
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
using Microsoft.Azure.Iot.Device.Unified.Models;

namespace Microsoft.Azure.Iot.Device.IntegrationTests
{
    public class Setup
    {
        // Read on use rather than at type initialization so that a missing variable fails only the tests that need it.
        public static string MQTTv3IotHubHostName => GetRequiredEnvironmentVariable("IOTHUB_HOSTNAME");

        public static string DpsConnectionString => GetRequiredEnvironmentVariable("IOT_DPS_CONNECTION_STRING");

        public static string DpsIdScope => GetRequiredEnvironmentVariable("IOT_DPS_ID_SCOPE");

        public const string TestCertificatesPassword = "some fake password";

        private static string GetRequiredEnvironmentVariable(string name)
        {
            string? value = Environment.GetEnvironmentVariable(name);
            return string.IsNullOrWhiteSpace(value)
                ? throw new InvalidOperationException($"Missing required environment variable '{name}'.")
                : value;
        }

        /// <summary>
        /// The Microsoft Entra credential of the IoT hub service clients: the Azure CLI's signed-in principal, which
        /// needs IoT Hub Data Contributor on the hub. The hubs the pipelines create accept no shared access keys.
        /// </summary>
        private static readonly TokenCredential s_iotHubServiceCredential = new CachedTokenCredential(
            new AzureCliCredential(new AzureCliCredentialOptions { ProcessTimeout = TimeSpan.FromMinutes(1) }));

        public static ServiceClient GetMQTTv3IotHubServiceClient() => ServiceClient.Create(MQTTv3IotHubHostName, s_iotHubServiceCredential);

        public static RegistryManager GetMQTTv3IotHubRegistryManager() => RegistryManager.Create(MQTTv3IotHubHostName, s_iotHubServiceCredential);

        public static ProvisioningServiceClient GetDpsHubServiceClient() => ProvisioningServiceClient.CreateFromConnectionString(DpsConnectionString);

        /// <summary>
        /// Shares each token among all service clients until shortly before it expires, so that parallel tests do not
        /// each start the Azure CLI to get one.
        /// </summary>
        private sealed class CachedTokenCredential(TokenCredential credential) : TokenCredential
        {
            private static readonly TimeSpan s_refreshBeforeExpiry = TimeSpan.FromMinutes(5);
            private readonly Dictionary<string, AccessToken> _tokensByScopes = [];
            private readonly SemaphoreSlim _lock = new(1, 1);

            public override AccessToken GetToken(TokenRequestContext requestContext, CancellationToken cancellationToken)
            {
                _lock.Wait(cancellationToken);
                try
                {
                    return TryGetCachedToken(requestContext, out AccessToken token)
                        ? token
                        : CacheToken(requestContext, credential.GetToken(requestContext, cancellationToken));
                }
                finally
                {
                    _lock.Release();
                }
            }

            public override async ValueTask<AccessToken> GetTokenAsync(TokenRequestContext requestContext, CancellationToken cancellationToken)
            {
                await _lock.WaitAsync(cancellationToken).ConfigureAwait(false);
                try
                {
                    return TryGetCachedToken(requestContext, out AccessToken token)
                        ? token
                        : CacheToken(requestContext, await credential.GetTokenAsync(requestContext, cancellationToken).ConfigureAwait(false));
                }
                finally
                {
                    _lock.Release();
                }
            }

            private bool TryGetCachedToken(TokenRequestContext requestContext, out AccessToken token)
                => _tokensByScopes.TryGetValue(string.Join(" ", requestContext.Scopes), out token)
                    && token.ExpiresOn - DateTimeOffset.UtcNow >= s_refreshBeforeExpiry;

            private AccessToken CacheToken(TokenRequestContext requestContext, AccessToken token)
                => _tokensByScopes[string.Join(" ", requestContext.Scopes)] = token;
        }


        public const int TestTimeoutMilliseconds = 60 * 1000;

        public static async Task<UnifiedDeviceTestContext> CreateConnectedUnifiedConnectionClientAsync(bool testAgainstClassicHub, ConnectionClientOptions? options = null, TimeSpan? certificateValidity = null, CancellationToken cancellationToken = default)
        {
            if (!testAgainstClassicHub)
            {
                Assert.Skip("No MQTTv5 hub to test against yet");
            }

            using ProvisioningServiceClient provisioningServiceClient = GetDpsHubServiceClient();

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
            ProvisioningSettings provisioningSettings = new(DpsIdScope);

            try
            {
                ConnectionContext connectionContext = await RetryAroundAuthorizationAsync<ConnectionContext>(
                    async () => await connectionClient.ProvisionAndConnectAsync(provisioningSettings, x509AuthenticationProvider, cancellationToken: cancellationToken),
                    cancellationToken);

                return new UnifiedDeviceTestContext()
                {
                    ConnectionClient = connectionClient,
                    ConnectionContext = connectionContext!,
                    AuthenticationProvider = x509AuthenticationProvider,
                    IndividualEnrollment = individualEnrollment,
                };
            }
            catch
            {
                await UnifiedDeviceTestContext.CleanupAsync(
                    connectionClient, connectionClient.GetCurrentConnectionContext(), individualEnrollment);
                throw;
            }
        }

        public static async Task<UnifiedDeviceTestContext> CreateConnectedUnifiedConnectionClientWithCertificateSigningAsync(bool testAgainstClassicHub, ConnectionClientOptions? options = null, CancellationToken cancellationToken = default)
        {
            if (!testAgainstClassicHub)
            {
                Assert.Skip("No MQTTv5 hub to test against yet");
            }

            using ProvisioningServiceClient provisioningServiceClient = GetDpsHubServiceClient();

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
            ProvisioningSettings provisioningSettings = new(DpsIdScope)
            {
                CertificateSigningRequest = new(privateKey, csrBase64)
            };

            ConnectionContext connectionContext = await RetryAroundAuthorizationAsync<ConnectionContext>(
                async () => await connectionClient.ProvisionAndConnectAsync(provisioningSettings, x509AuthenticationProvider, cancellationToken: cancellationToken),
                cancellationToken);

            return new UnifiedDeviceTestContext()
            {
                ConnectionClient = connectionClient,
                ConnectionContext = connectionContext!,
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
                // Certificate signing needs a symmetric-key enrollment group linked to a certificate policy.
                string groupKey = GetRequiredEnvironmentVariable("IOT_DPS_SYMM_KEY_GROUP_PRIMARY_KEY");

                using HMACSHA256 hmac = new(Convert.FromBase64String(groupKey));
                symmetricKey = hmac.ComputeHash(System.Text.Encoding.UTF8.GetBytes(registrationId));
            }
            else
            {
                using ProvisioningServiceClient provisioningServiceClient = GetDpsHubServiceClient();
                symmetricKey = RandomNumberGenerator.GetBytes(32);
                string encodedSymmetricKey = Convert.ToBase64String(symmetricKey);
                Attestation attestation = new SymmetricKeyAttestation(encodedSymmetricKey, encodedSymmetricKey);
                individualEnrollment = new(registrationId, attestation)
                {
                    InitialTwinState = initialTwinState,
                };
                await provisioningServiceClient.CreateOrUpdateIndividualEnrollmentAsync(individualEnrollment, cancellationToken);
            }

            SymmetricKeyAuthenticationProvider authentication = issuedCertificatePrivateKey == null
                ? new(registrationId, DpsIdScope, symmetricKey, null)
                : new(registrationId, DpsIdScope, symmetricKey, null, issuedCertificatePrivateKey);

            ConnectionClient connectionClient = new(options);
            ProvisioningSettings provisioningSettings = new(DpsIdScope)
            {
                CertificateSigningRequest = issuedCertificatePrivateKey == null
                    ? null
                    : new(issuedCertificatePrivateKey, CertificateUtilities.GenerateCsrWithPrivateKey(registrationId, issuedCertificatePrivateKey)),
            };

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
                    AuthenticationProvider = authentication,
                    IndividualEnrollment = individualEnrollment,
                };
            }
            catch
            {
                await UnifiedDeviceTestContext.CleanupAsync(
                    connectionClient, connectionClient.GetCurrentConnectionContext(), individualEnrollment);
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

        // This basic retry logic covers the issue where a device is created on the Hub side, but it still 
        // rejects the connection for authorization reasons. Usually, after a few seconds, the device is ready to 
        // authorize the newly created device.
        public static async Task<T> RetryAroundAuthorizationAsync<T>(Func<Task<T>> taskToRetry, CancellationToken cancellationToken)
        {
            while (true)
            {
                try
                {
                    return await taskToRetry.Invoke();
                }
                catch (Exception e)
                {
                    if (e.Message.Contains("NotAuthorized"))
                    {
                        await Task.Delay(TimeSpan.FromSeconds(1), cancellationToken);
                    }
                    else
                    {
                        throw;
                    }
                }
            }
        }


        // This basic retry logic covers the issue where a device is created on the Hub side, but it still 
        // rejects the connection for authorization reasons. Usually, after a few seconds, the device is ready to 
        // authorize the newly created device.
        public static async Task RetryAroundAuthorizationAsync(Func<Task> taskToRetry, CancellationToken cancellationToken)
        {
            while (true)
            {
                try
                {
                    await taskToRetry.Invoke();
                    return;
                }
                catch (Exception e)
                {
                    if (e.Message.Contains("NotAuthorized"))
                    {
                        await Task.Delay(TimeSpan.FromSeconds(1), cancellationToken);
                    }
                    else
                    {
                        throw;
                    }
                }
            }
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
