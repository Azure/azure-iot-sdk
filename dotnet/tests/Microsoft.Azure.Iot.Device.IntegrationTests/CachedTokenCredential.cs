// Copyright (c) Microsoft. All rights reserved. Licensed under the MIT license.
// See LICENSE file in the project root for full license information.

using Azure.Core;

namespace Microsoft.Azure.Iot.Device.IntegrationTests
{
    /// <summary>
    /// Shares one access token among all the service clients the tests create, and gets a new one from the inner
    /// credential only when it is about to expire. The IoT hub service clients cache tokens per client instance at most,
    /// and each <see cref="Azure.Identity.AzureCliCredential"/> request starts an Azure CLI process.
    /// </summary>
    internal sealed class CachedTokenCredential : TokenCredential
    {
        // The service clients ask again for a token that expires within 10 minutes.
        private static readonly TimeSpan s_refreshBeforeExpiry = TimeSpan.FromMinutes(10);

        private readonly TokenCredential _innerCredential;
        private readonly SemaphoreSlim _refreshLock = new(1, 1);
        private readonly Dictionary<string, AccessToken> _tokensByScopes = new(StringComparer.Ordinal);

        public CachedTokenCredential(TokenCredential innerCredential)
        {
            _innerCredential = innerCredential;
        }

        public override AccessToken GetToken(TokenRequestContext requestContext, CancellationToken cancellationToken)
        {
            _refreshLock.Wait(cancellationToken);
            try
            {
                return TryGetCachedToken(requestContext, out AccessToken token)
                    ? token
                    : CacheToken(requestContext, _innerCredential.GetToken(requestContext, cancellationToken));
            }
            finally
            {
                _refreshLock.Release();
            }
        }

        public override async ValueTask<AccessToken> GetTokenAsync(TokenRequestContext requestContext, CancellationToken cancellationToken)
        {
            await _refreshLock.WaitAsync(cancellationToken).ConfigureAwait(false);
            try
            {
                return TryGetCachedToken(requestContext, out AccessToken token)
                    ? token
                    : CacheToken(requestContext, await _innerCredential.GetTokenAsync(requestContext, cancellationToken).ConfigureAwait(false));
            }
            finally
            {
                _refreshLock.Release();
            }
        }

        private bool TryGetCachedToken(TokenRequestContext requestContext, out AccessToken token)
        {
            return _tokensByScopes.TryGetValue(string.Join(' ', requestContext.Scopes), out token)
                && token.ExpiresOn - DateTimeOffset.UtcNow > s_refreshBeforeExpiry;
        }

        private AccessToken CacheToken(TokenRequestContext requestContext, AccessToken token)
        {
            _tokensByScopes[string.Join(' ', requestContext.Scopes)] = token;
            return token;
        }
    }
}
