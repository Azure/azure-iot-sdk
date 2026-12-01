# Copyright (c) Microsoft. All rights reserved.
# Licensed under the MIT license. See LICENSE file in the project root for full license information.

# Encrypts the test configuration script at -Path into E2E_CONFIG_DIRECTORY/test-config.encrypted, which
# import-test-config.ps1 decrypts, and passes the random AES key as the secret output variable configKey.
# Pipeline artifacts have run-level retention, not GitHub's per-artifact one-day TTL: transport only ciphertext.
# AES-GCM, not SecureString: ConvertTo-SecureString caps input at 64 KiB, and the C config is larger.
# The file is nonce (12 bytes), tag (16 bytes), then ciphertext.
param([Parameter(Mandatory)][string]$Path)
$ErrorActionPreference = 'Stop'
$key = [Security.Cryptography.RandomNumberGenerator]::GetBytes(32)
$plaintext = [IO.File]::ReadAllBytes($Path)
$nonce = [Security.Cryptography.RandomNumberGenerator]::GetBytes(12)
$tag = [byte[]]::new(16)
$ciphertext = [byte[]]::new($plaintext.Length)
$aes = [Security.Cryptography.AesGcm]::new($key, 16)
try { $aes.Encrypt($nonce, $plaintext, $ciphertext, $tag) } finally { $aes.Dispose() }
$encrypted = [byte[]]::new(28 + $ciphertext.Length)
[Array]::Copy($nonce, 0, $encrypted, 0, 12)
[Array]::Copy($tag, 0, $encrypted, 12, 16)
[Array]::Copy($ciphertext, 0, $encrypted, 28, $ciphertext.Length)
[IO.File]::WriteAllBytes((Join-Path $env:E2E_CONFIG_DIRECTORY 'test-config.encrypted'), $encrypted)
$encodedKey = [Convert]::ToBase64String($key)
Write-Host "##vso[task.setvariable variable=configKey;isOutput=true;issecret=true]$encodedKey"
