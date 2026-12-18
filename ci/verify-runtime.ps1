# SPDX-License-Identifier: Apache-2.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Root,
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][ValidateSet('Unsigned','Signed')][string]$Mode,
    [ValidatePattern('^[a-fA-F0-9]{64}$')][string]$SignerSha256
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$component = '(?:0|[1-9][0-9]{0,4})'
$core = $Version.Split('-')[0]
if ($Version -cnotmatch "^$component\.$component\.$component(?:-rc[1-9][0-9]{0,5})?\z" -or
    ([int[]]$core.Split('.') -gt 65535)) {
    throw 'Expected X.Y.Z or X.Y.Z-rcN with 16-bit version fields.'
}
if (!$IsWindows) { throw 'Run on Windows under PowerShell 7.' }
if ($Mode -eq 'Signed' -and !$SignerSha256) { throw 'An independently verified signing identity is required.' }
$paths = @('Release/modules/mod_repcache.so','Release/bin/repcache.dll','Release/bin/repcache-pair.exe')
$expected = $paths + @('LICENSE','NOTICE')
$base = (Resolve-Path -LiteralPath $Root).Path
$files = Get-ChildItem -Force -LiteralPath $base -Recurse -File | ForEach-Object {
    [IO.Path]::GetRelativePath($base,$_.FullName).Replace('\','/')
}
if (Compare-Object -CaseSensitive $expected $files) { throw 'Unexpected runtime contents.' }
foreach ($relative in $paths) {
    $path = Join-Path $base $relative
    $metadata = [Diagnostics.FileVersionInfo]::GetVersionInfo($path)
    $file = $metadata.FileMajorPart, $metadata.FileMinorPart, $metadata.FileBuildPart, $metadata.FilePrivatePart
    $product = $metadata.ProductMajorPart, $metadata.ProductMinorPart, $metadata.ProductBuildPart, $metadata.ProductPrivatePart
    if ($metadata.ProductName -cne 'mod_repcache' -or
        $metadata.CompanyName -cne 'RepCache Contributors' -or
        ($file -join '.') -cne "$core.0" -or ($product -join '.') -cne "$core.0" -or
        $metadata.FileVersion -cne "$core.0" -or $metadata.ProductVersion -cne $Version -or
        $metadata.IsPreRelease -ne $Version.Contains('-rc') -or
        $metadata.OriginalFilename -cne [IO.Path]::GetFileName($path) -or $metadata.IsDebug) {
        throw "Incorrect release metadata for $relative"
    }
    $signature = Get-AuthenticodeSignature -LiteralPath $path
    if ($Mode -eq 'Signed') {
        if ($signature.Status -ne 'Valid' -or $signature.SignatureType -ne 'Authenticode' -or
            !$signature.SignerCertificate -or !$signature.TimeStamperCertificate -or
            $signature.SignerCertificate.GetCertHashString([Security.Cryptography.HashAlgorithmName]::SHA256) -ne $SignerSha256) {
            throw "Invalid signer, signature or timestamp for $relative"
        }
        & signtool.exe verify /pa /all /tw $path | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "Authenticode verification failed for $relative" }
    } elseif ($signature.Status -ne 'NotSigned') {
        throw "Expected unsigned input for $relative"
    }
    Write-Host "Verified $Mode runtime metadata for $relative"
}
