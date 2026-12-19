[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$BuildDirectory,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [Parameter(Mandatory = $true)][string]$Python,
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [ValidateRange(1, 128)][int]$Jobs = 4
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$BuildDirectory = (Resolve-Path -LiteralPath $BuildDirectory).Path
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new SDK package directory.' }
New-Item -ItemType Directory $OutputDirectory | Out-Null
. "$source\scripts\enter_windows_toolchain.ps1" -Architecture $Architecture
if (!('A11.Windows.TaskProcessTree' -as [type])) {
    Add-Type -Path "$PSScriptRoot\native_waits.cs"
}
[A11.Windows.TaskProcessTree]::ProtectCurrentProcess()
$cache = Get-Content -LiteralPath "$BuildDirectory\CMakeCache.txt"
$versionLine = @($cache | Where-Object { $_ -match '^CMAKE_PROJECT_VERSION:STATIC=' })
if ($versionLine.Count -ne 1) { throw 'The SDK build has no unique project version.' }
$version = $versionLine[0].Split('=', 2)[1]
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw 'Invalid SDK build version.' }
$stage = Join-Path $OutputDirectory 'stage'
$prefix = Join-Path $OutputDirectory 'relocated SDK'
foreach ($component in @('Unspecified', 'flow-tools')) {
    & cmake --install $BuildDirectory --prefix $stage --component $component
    if ($LASTEXITCODE) { throw "SDK installation failed: $component" }
}
Move-Item -LiteralPath $stage -Destination $prefix
& "$PSScriptRoot\smoke-cmake-install.ps1" -InstalledPrefix $prefix `
    -OutputDirectory "$OutputDirectory\consumer-check" -Architecture $Architecture -Jobs $Jobs
$re2 = Join-Path $OutputDirectory 'consumer-check\re2-headers'
if (Test-Path -LiteralPath $re2) {
    Move-Item -LiteralPath $re2 -Destination "$prefix\include\re2"
}
& $Python "$PSScriptRoot\audit-sdk.py" --prefix $prefix --architecture $Architecture `
    --forbidden-prefix $BuildDirectory --forbidden-prefix "$env:A11_DEPS_PREFIX"
if ($LASTEXITCODE) { throw 'SDK artifact audit failed.' }
$archive = Join-Path $OutputDirectory "a11-cpp-$version-windows-$Architecture.zip"
Push-Location $prefix
try {
    & cmake -E tar cf $archive --format=zip .
    if ($LASTEXITCODE) { throw 'SDK archive creation failed.' }
} finally { Pop-Location }
[ordered]@{
    version = $version; architecture = $Architecture; archive = $archive
    bytes = (Get-Item -LiteralPath $archive).Length
    sha256 = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant()
    status = 'passed'
} | ConvertTo-Json | Set-Content -Encoding UTF8 "$OutputDirectory\artifact.json"
Get-Content -LiteralPath "$OutputDirectory\artifact.json"
$global:LASTEXITCODE = 0
