[CmdletBinding()]
param(
    [string]$BuildDirectory = '',
    [string]$InstalledPrefix = '',
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [ValidateRange(1, 128)][int]$Jobs = 4
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
if ([bool]$BuildDirectory -eq [bool]$InstalledPrefix) {
    throw 'Select either a build to install or an existing installed SDK.'
}
if ($BuildDirectory) { $BuildDirectory = (Resolve-Path -LiteralPath $BuildDirectory).Path }
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new SDK evidence directory.' }
New-Item -ItemType Directory $OutputDirectory | Out-Null
. "$source\scripts\enter_windows_toolchain.ps1" -Architecture $Architecture
$stage = Join-Path $OutputDirectory 'stage'
$prefix = Join-Path $OutputDirectory 'relocated SDK'
if ($InstalledPrefix) { $prefix = (Resolve-Path -LiteralPath $InstalledPrefix).Path }

function Invoke-CMake([string[]]$Arguments) {
    $ErrorActionPreference = 'Continue'
    & cmake @Arguments
    if ($LASTEXITCODE -ne 0) { throw "CMake failed: $($Arguments -join ' ')" }
}

if ($BuildDirectory) {
    foreach ($component in @('Unspecified', 'flow-tools')) {
        Invoke-CMake @('--install', $BuildDirectory, '--prefix', $stage, '--component', $component)
    }
    foreach ($cache in @('.build', '.archives', '.cache', 'build', 'tools', 'Program Files')) {
        if (Test-Path -LiteralPath (Join-Path $stage "lib\a11\deps\$cache")) {
            throw "The SDK contains dependency build inputs: $cache"
        }
    }
    $metadata = @(Get-ChildItem -LiteralPath $stage -Recurse -File |
        Where-Object { $_.Extension -in @('.cmake', '.pc') })
    $timestamps = @{}
    foreach ($file in $metadata) { $timestamps[$file.FullName] = $file.LastWriteTimeUtc.Ticks }
    Invoke-CMake @('--install', $BuildDirectory, '--prefix', $stage, '--component', 'Unspecified')
    foreach ($file in $metadata) {
        if ((Get-Item -LiteralPath $file.FullName).LastWriteTimeUtc.Ticks -ne $timestamps[$file.FullName]) {
            throw "Repeated installation changed metadata: $($file.FullName)"
        }
    }
    Move-Item -LiteralPath $stage -Destination $prefix
}
$triple = if ($Architecture -eq 'arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
$processor = if ($Architecture -eq 'arm64') { 'ARM64' } else { 'AMD64' }
$common = @(
    '-S', "$source\cpp\tests\install_smoke", '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_CXX_COMPILER=clang++',
    "-DCMAKE_CXX_COMPILER_TARGET=$triple", '-DCMAKE_SYSTEM_NAME=Windows',
    "-DCMAKE_SYSTEM_PROCESSOR=$processor", '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL',
    '-DCMAKE_MAP_IMPORTED_CONFIG_RELEASE=Release;RelWithDebInfo;MinSizeRel;Debug;', '-DBoost_COMPILER=vc143',
    "-DCMAKE_PREFIX_PATH=$prefix", "-DCMAKE_IGNORE_PREFIX_PATH=$env:A11_DEPS_PREFIX",
    "-DA11_SMOKE_FORBIDDEN_PREFIX=$env:A11_DEPS_PREFIX",
    '-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF', '-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF',
    '-DCMAKE_FIND_USE_CMAKE_ENVIRONMENT_PATH=OFF'
)
Invoke-CMake ($common + @('-B', "$OutputDirectory\consumer"))
$re2 = Join-Path $prefix 'include\re2'
if (Test-Path -LiteralPath $re2) {
    Move-Item -LiteralPath $re2 -Destination (Join-Path $OutputDirectory 're2-headers')
}
try {
    Invoke-CMake @('--build', "$OutputDirectory\consumer", '--parallel', $Jobs.ToString())
    & ctest --test-dir "$OutputDirectory\consumer" --output-on-failure --output-junit "$OutputDirectory\consumer.xml"
    if ($LASTEXITCODE -ne 0) { throw 'Relocated SDK consumer failed.' }
} finally {
    $hiddenRe2 = Join-Path $OutputDirectory 're2-headers'
    if (Test-Path -LiteralPath $hiddenRe2) {
        Move-Item -LiteralPath $hiddenRe2 -Destination $re2
    }
}
$core = @('-B', "$OutputDirectory\core", '-DA11_SMOKE_COMPONENTS=core')
foreach ($package in @('Boost', 're2', 'uvw', 'OpenSSL', 'CURL',
        'opentelemetry-cpp', 'portaudio', 'whisper', 'LibDataChannel')) {
    $core += "-DCMAKE_DISABLE_FIND_PACKAGE_$package=TRUE"
}
Invoke-CMake ($common + $core)
Invoke-CMake @('--build', "$OutputDirectory\core", '--parallel', $Jobs.ToString())
& ctest --test-dir "$OutputDirectory\core" --output-on-failure --output-junit "$OutputDirectory\core.xml"
if ($LASTEXITCODE -ne 0) { throw 'Isolated core consumer failed.' }
$savedPreference = $ErrorActionPreference
try {
    $ErrorActionPreference = 'Continue'
    & cmake @common -B "$OutputDirectory\unavailable" -DA11_SMOKE_COMPONENTS=unavailable *> "$OutputDirectory\unavailable.log"
    $unavailableExit = $LASTEXITCODE
} finally { $ErrorActionPreference = $savedPreference }
if ($unavailableExit -eq 0 -or
        !(Select-String -Quiet -LiteralPath "$OutputDirectory\unavailable.log" -SimpleMatch 'A11 component is unavailable: unavailable')) {
    throw 'Unavailable component discovery did not fail with its status.'
}
[ordered]@{ architecture = $Architecture; prefix = $prefix; status = 'passed'; installedByThisRun = [bool]$BuildDirectory } |
    ConvertTo-Json | Set-Content -Encoding UTF8 "$OutputDirectory\result.json"
$global:LASTEXITCODE = 0
