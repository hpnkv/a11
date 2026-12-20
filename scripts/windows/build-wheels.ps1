[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [string]$Prefix = $env:A11_DEPS_PREFIX,
    [ValidateRange(1, 128)][int]$Jobs = 4
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
if ($Architecture -eq 'arm64' -and
    [Environment]::GetEnvironmentVariable('PROCESSOR_ARCHITECTURE', 'Machine') -ne 'ARM64') {
    throw 'ARM64 wheels require an ARM64 Windows host to execute their audits.'
}
Add-Type -Path (Join-Path $PSScriptRoot 'native_waits.cs')
[A11.Windows.TaskProcessTree]::ProtectCurrentProcess()
if (!$Prefix) {
    $Prefix = Join-Path $env:LOCALAPPDATA "a11\wheel-deps-$Architecture"
}
$Prefix = [IO.Path]::GetFullPath($Prefix)
. "$source\scripts\enter_windows_toolchain.ps1" -Architecture $Architecture
$env:A11_DEPS_PREFIX = $Prefix
$env:A11_WHEEL_ARCH = $Architecture
$env:A11_WINDOWS_WHEEL_JOBS = $Jobs.ToString()
$env:CMAKE_BUILD_PARALLEL_LEVEL = $Jobs.ToString()
$triple = if ($Architecture -eq 'arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
$processor = if ($Architecture -eq 'arm64') { 'ARM64' } else { 'AMD64' }
$prefixArgument = $Prefix.Replace('\', '/')
$arguments = @(
    '-DCMAKE_C_COMPILER=clang', '-DCMAKE_CXX_COMPILER=clang++',
    "-DCMAKE_C_COMPILER_TARGET=$triple", "-DCMAKE_CXX_COMPILER_TARGET=$triple",
    '-DCMAKE_SYSTEM_NAME=Windows', "-DCMAKE_SYSTEM_PROCESSOR=$processor",
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL',
    "-DA11_WINDOWS_ARCHITECTURE=$Architecture", '-DBoost_COMPILER=vc143',
    "`"-DA11_DEPS_PREFIX=$prefixArgument`"", "`"-DCMAKE_PREFIX_PATH=$prefixArgument`"",
    "`"-DOPENSSL_ROOT_DIR=$prefixArgument`"", '-DA11_USE_SYSTEM_PYBIND11=OFF',
    '-DA11_REQUIRE_STATIC_DEPS=ON', '-DA11_FETCH_MISSING_DEPS=ON',
    "-DA11_DEPS_JOBS=$Jobs",
    '-DA11_BUILD_FLOW_ACTIONS=ON', '-DA11_BUILD_WEBRTC=ON',
    '-DA11_BUILD_AUDIO=ON', '-DA11_BUILD_REDIS=ON', '-DA11_WITH_OTLP_HTTP=ON',
    '-DA11_SEARCH_GIT=OFF', '-DA11_BUILD_SEARCH_EXAMPLE=OFF'
)
$env:A11_WINDOWS_WHEEL_CMAKE_ARGS = $arguments -join ' '
$stale = @(
    Get-ChildItem -Path (Join-Path $source 'a11\_native*.pyd') -ErrorAction SilentlyContinue
    Get-ChildItem -Path (Join-Path $source 'a11\_windows_console_signal.exe') -ErrorAction SilentlyContinue
    Get-ChildItem -Path (Join-Path $source 'pybind11_abseil\*.pyd') -ErrorAction SilentlyContinue
)
if ($stale.Count -gt 0) {
    throw ("Clean in-tree Python binaries before building wheels: " + (($stale | ForEach-Object { $_.FullName }) -join ', '))
}
$wheelPlat = if ($Architecture -eq 'arm64') { 'win_arm64' } else { 'win_amd64' }
$abis = @('cp311', 'cp312', 'cp313', 'cp314')
$hadPythonPath = Test-Path Env:PYTHONPATH
$savedPythonPath = $env:PYTHONPATH
Remove-Item Env:PYTHONPATH -ErrorAction SilentlyContinue
Push-Location $source
try {
    foreach ($abi in $abis) {
        $selector = "$abi-$wheelPlat"
        $savedPreference = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            & $Python -m cibuildwheel --only $selector --output-dir $OutputDirectory
            $exitCode = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $savedPreference
        }
        if ($exitCode -ne 0) { throw "Windows wheel build or audit failed for ${selector}: $exitCode" }
        $abiBuild = Join-Path $source 'build'
        if (Test-Path -LiteralPath $abiBuild) {
            Remove-Item -LiteralPath $abiBuild -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
} finally {
    Pop-Location
    if ($hadPythonPath) { $env:PYTHONPATH = $savedPythonPath }
}
