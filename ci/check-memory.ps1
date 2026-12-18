$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'Visual Studio tools unavailable' }
$runtime = Get-ChildItem "$vs\VC\Tools\MSVC\*\bin\Hostx64\x64\clang_rt.asan_dynamic-x86_64.dll" |
    Sort-Object FullName -Descending | Select-Object -First 1
if (!$runtime) { throw 'AddressSanitizer runtime unavailable' }
$env:PATH = "$($runtime.DirectoryName);C:\Apache24\bin;$env:PATH"
cmake -S . -B build/asan -A x64 -DCMAKE_PREFIX_PATH=C:/Apache24 -DREPCACHE_ASAN=ON
if ($LASTEXITCODE) { throw 'Cannot configure sanitizer build' }
cmake --build build/asan --config Release --target check_map --parallel
if ($LASTEXITCODE) { throw 'Cannot compile sanitizer build' }
& .\build\asan\Release\check_map.exe
if ($LASTEXITCODE) { throw 'Sanitizer test failed' }
