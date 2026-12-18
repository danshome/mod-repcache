# SPDX-License-Identifier: Apache-2.0
# Adapted from mod_ja4 build tooling by the mod_repcache contributors.
# Modified the extraction checks for the module test environment.
$ErrorActionPreference = 'Stop'
$base = 'https://www.apachelounge.com'
# Apache Lounge keeps only its current release online, so find the
# newest Win64 zip on the download page instead of pinning a name.
# curl.exe, not Invoke-WebRequest: Apache Lounge redirects PowerShell's
# user agent away.  --proto =https refuses any redirect off https.
$page = (curl.exe -fsSL --proto '=https' --proto-redir '=https' "$base/download/") -join "`n"
if ($LASTEXITCODE -ne 0) { throw 'Could not read the Apache Lounge download page' }
$found = [regex]::Matches($page, 'href="(/download/VS\d+/binaries/(httpd-2\.4\.(\d+)-(\d+)-Win64-VS\d+\.zip))"')
if ($found.Count -eq 0) { throw 'No Win64 httpd zip on the Apache Lounge download page' }
$best = $found | Sort-Object { [int]$_.Groups[3].Value }, { [int]$_.Groups[4].Value } | Select-Object -Last 1
$url  = $base + $best.Groups[1].Value
$name = $best.Groups[2].Value
Write-Host "Apache Lounge build: $name"
curl.exe -fsSL --proto '=https' --proto-redir '=https' -o httpd.zip $url
if ($LASTEXITCODE -ne 0) { throw "Download failed: $url" }
curl.exe -fsSL --proto '=https' --proto-redir '=https' -o httpd.zip.txt "$url.txt"
if ($LASTEXITCODE -ne 0) { throw "Download failed: $url.txt" }
$sums = Get-Content -Raw httpd.zip.txt
$want = [regex]::Match($sums, 'SHA256-Checksum for: ' + [regex]::Escape($name) + ':\s*([0-9A-Fa-f]{64})').Groups[1].Value
if (-not $want) { throw "No SHA256 checksum published for $name" }
$got = (Get-FileHash httpd.zip -Algorithm SHA256).Hash
if ($got -ne $want.ToUpper()) { throw "SHA256 mismatch for ${name}: got $got, expected $want" }
7z x httpd.zip -oC:\ | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Apache extraction failed' }
if (-not (Test-Path C:\Apache24\bin\httpd.exe)) { throw 'C:\Apache24\bin\httpd.exe missing after unzip' }
$security = "$base/download/VS18/modules/mod_security-2.9.16-win64-VS18.zip"
curl.exe -fsSL --proto '=https' --proto-redir '=https' -o security.zip $security
if ($LASTEXITCODE -or (Get-FileHash security.zip).Hash -ne '2a2279626299db69411d3a2250f6afbb8933fd0e214b83e4707d4d8225de2d88') {
    throw 'ModSecurity package verification failed'
}
Expand-Archive -LiteralPath security.zip -DestinationPath security
Copy-Item security/mod_security/mod_security2.so C:\Apache24\modules
Copy-Item security/mod_security/yajl.dll C:\Apache24\bin
"APACHE_LOUNGE=$($name -replace '\.zip$','')" | Out-File -Append -Encoding utf8 $env:GITHUB_ENV
