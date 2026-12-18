# SPDX-License-Identifier: Apache-2.0
param([Parameter(Mandatory)][string]$WorkRoot)
$ErrorActionPreference = 'Stop'
$source = Split-Path -Parent $PSScriptRoot
$work = Join-Path $WorkRoot ("sdk-" + [guid]::NewGuid().ToString("N"))
$build = Join-Path $work 'build'
$install = Join-Path $work 'install'
$opts = @('-S',$source,'-B',$build,'-DBUILD_HTTPD=OFF','-DCMAKE_BUILD_TYPE=Release')
if ($IsWindows) { $opts += @('-A','x64') }
cmake @opts
if ($LASTEXITCODE) { throw 'Configure failed' }
cmake --build $build --config Release
if ($LASTEXITCODE) { throw 'Build failed' }
ctest --test-dir $build --output-on-failure -C Release
if ($LASTEXITCODE) { throw 'Cache tests failed' }
cmake --install $build --config Release --prefix $install
if ($LASTEXITCODE) { throw 'SDK staging failed' }
if ($env:GITHUB_OUTPUT) { "sdk=$install" | Out-File -Encoding utf8 -Append $env:GITHUB_OUTPUT }
else { Write-Output $install }
