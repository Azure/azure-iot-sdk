// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using System.Globalization;
using System.Net;
using System.Net.Http.Headers;
using System.Security.Cryptography;
using System.Text;
using Azure.Core;
using Microsoft.Azure.Devices.Provisioning.Service;
using Newtonsoft.Json;

namespace Microsoft.Azure.Iot.Device.IntegrationTests
{
    /// <summary>
    /// Creates, replaces and deletes individual enrollments through the Device Provisioning Service API. Authorizes with
    /// a Microsoft Entra token, for a DPS without shared access keys, or with a SAS token from a DPS connection string.
    /// </summary>
    /// <remarks>
    /// <see cref="ProvisioningServiceClient"/> 1.x takes only a connection string.
    /// </remarks>
    internal sealed class DeviceProvisioningServiceEnrollmentClient
    {
        // Accepts Microsoft Entra tokens and links enrollments to ADR certificate policies.
        private const string ApiVersion = "2026-11-01";

        private static readonly TokenRequestContext s_tokenRequest = new(["https://azure-devices-provisioning.net/.default"]);

        private static readonly HttpClient s_httpClient = new();

        // As ProvisioningServiceClient: date strings are kept as they are.
        private static readonly JsonSerializerSettings s_jsonSettings = new() { DateParseHandling = DateParseHandling.None };

        private readonly string _hostName;
        private readonly TokenCredential? _credential;
        private readonly string? _sharedAccessKeyName;
        private readonly string? _sharedAccessKey;

        private DeviceProvisioningServiceEnrollmentClient(string hostName, TokenCredential? credential, string? sharedAccessKeyName, string? sharedAccessKey)
        {
            _hostName = hostName;
            _credential = credential;
            _sharedAccessKeyName = sharedAccessKeyName;
            _sharedAccessKey = sharedAccessKey;
        }

        /// <summary>
        /// Creates a client of the DPS at <paramref name="hostName"/> that authorizes with <paramref name="credential"/>.
        /// </summary>
        public static DeviceProvisioningServiceEnrollmentClient CreateWithCredential(string hostName, TokenCredential credential)
        {
            return new DeviceProvisioningServiceEnrollmentClient(hostName, credential, null, null);
        }

        /// <summary>
        /// Creates a client of the DPS of <paramref name="connectionString"/> that authorizes with its shared access key.
        /// </summary>
        public static DeviceProvisioningServiceEnrollmentClient CreateFromConnectionString(string connectionString)
        {
            Dictionary<string, string> parts = connectionString
                .Split(';', StringSplitOptions.RemoveEmptyEntries)
                .Select(part => part.Split('=', 2))
                .ToDictionary(part => part[0], part => part.Length > 1 ? part[1] : string.Empty, StringComparer.OrdinalIgnoreCase);
            return parts.TryGetValue("HostName", out string? hostName)
                && parts.TryGetValue("SharedAccessKeyName", out string? keyName)
                && parts.TryGetValue("SharedAccessKey", out string? key)
                ? new DeviceProvisioningServiceEnrollmentClient(hostName, null, keyName, key)
                : throw new ArgumentException("The DPS connection string needs HostName, SharedAccessKeyName and SharedAccessKey.", nameof(connectionString));
        }

        /// <summary>
        /// Creates <paramref name="enrollment"/>, or replaces the enrollment with its registration ID.
        /// </summary>
        public Task CreateOrUpdateIndividualEnrollmentAsync(IndividualEnrollment enrollment, CancellationToken cancellationToken = default)
        {
            ArgumentNullException.ThrowIfNull(enrollment);
            return CreateOrUpdateIndividualEnrollmentAsync(enrollment.RegistrationId, JsonConvert.SerializeObject(enrollment, s_jsonSettings), cancellationToken);
        }

        /// <summary>
        /// Creates, or replaces, the individual enrollment of <paramref name="registrationId"/> from its JSON
        /// <paramref name="enrollmentJson"/>, for enrollment properties <see cref="IndividualEnrollment"/> lacks.
        /// </summary>
        public async Task CreateOrUpdateIndividualEnrollmentAsync(string registrationId, string enrollmentJson, CancellationToken cancellationToken = default)
        {
            using HttpRequestMessage request = await CreateRequestAsync(HttpMethod.Put, registrationId, cancellationToken).ConfigureAwait(false);
            request.Content = new StringContent(enrollmentJson, Encoding.UTF8, "application/json");
            await SendAsync(request, cancellationToken).ConfigureAwait(false);
        }

        /// <summary>
        /// Deletes the individual enrollment of <paramref name="registrationId"/>; fails if there is none.
        /// </summary>
        public async Task DeleteIndividualEnrollmentAsync(string registrationId, CancellationToken cancellationToken = default)
        {
            using HttpRequestMessage request = await CreateRequestAsync(HttpMethod.Delete, registrationId, cancellationToken).ConfigureAwait(false);
            await SendAsync(request, cancellationToken).ConfigureAwait(false);
        }

        private async Task<HttpRequestMessage> CreateRequestAsync(HttpMethod method, string registrationId, CancellationToken cancellationToken)
        {
            string authorization = _credential != null
                ? $"Bearer {(await _credential.GetTokenAsync(s_tokenRequest, cancellationToken).ConfigureAwait(false)).Token}"
                : CreateSharedAccessSignature();
            HttpRequestMessage request = new(method, $"https://{_hostName}/enrollments/{Uri.EscapeDataString(registrationId)}?api-version={ApiVersion}");
            request.Headers.TryAddWithoutValidation("Authorization", authorization);
            request.Headers.Accept.Add(new MediaTypeWithQualityHeaderValue("application/json"));
            return request;
        }

        private static async Task SendAsync(HttpRequestMessage request, CancellationToken cancellationToken)
        {
            using HttpResponseMessage response = await s_httpClient.SendAsync(request, cancellationToken).ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                string error = await response.Content.ReadAsStringAsync(cancellationToken).ConfigureAwait(false);
                throw new HttpRequestException(
                    $"DPS {request.Method} {request.RequestUri?.AbsolutePath} failed with {(int)response.StatusCode}: {error}",
                    null,
                    response.StatusCode);
            }
        }

        private string CreateSharedAccessSignature()
        {
            string expiresOn = DateTimeOffset.UtcNow.AddHours(1).ToUnixTimeSeconds().ToString(CultureInfo.InvariantCulture);
            string audience = WebUtility.UrlEncode(_hostName);
            using HMACSHA256 hmac = new(Convert.FromBase64String(_sharedAccessKey!));
            string signature = Convert.ToBase64String(hmac.ComputeHash(Encoding.UTF8.GetBytes($"{audience}\n{expiresOn}")));
            return $"SharedAccessSignature sr={audience}&sig={WebUtility.UrlEncode(signature)}&se={expiresOn}&skn={WebUtility.UrlEncode(_sharedAccessKeyName)}";
        }
    }
}
