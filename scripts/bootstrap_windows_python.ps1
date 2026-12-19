[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$EnvironmentDirectory,
    [string]$SourceDirectory = "$PSScriptRoot\..",
    [string]$Uv = '',
    [string]$DependencyPrefix = '',
    [string]$RustRoot = $env:A11_WINDOWS_RUST_ROOT,
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$SourceDirectory = [IO.Path]::GetFullPath($SourceDirectory)
$EnvironmentDirectory = [IO.Path]::GetFullPath($EnvironmentDirectory)
$version = '0.11.9'
if (!$Uv) {
    $command = Get-Command uv -ErrorAction SilentlyContinue
    if ($command) { $Uv = $command.Source }
}
if (!$Uv) {
    $tool = Join-Path $env:LOCALAPPDATA "a11\windows-tools\uv-$version-$Architecture"
    $Uv = Join-Path $tool 'bin\uv.exe'
    if (!(Test-Path -LiteralPath $Uv)) {
        & $Python -m pip install --only-binary=:all: --target $tool "uv==$version"
        if ($LASTEXITCODE -ne 0) { throw 'Pinned uv installation failed.' }
    }
    if (!(Test-Path -LiteralPath $Uv)) {
        throw "Pinned uv installation contains no executable: $Uv"
    }
}
$actual = & $Uv --version
if ($LASTEXITCODE -ne 0 -or $actual -notmatch '^uv 0\.11\.9(?:\s|$)') {
    throw "Expected uv $version; received $actual"
}
if (!(Test-Path -LiteralPath "$EnvironmentDirectory\pyvenv.cfg")) {
    if ((Test-Path $EnvironmentDirectory) -and (Get-ChildItem -Force $EnvironmentDirectory)) {
        throw 'The environment directory contains files but is not a Python venv.'
    }
    & $Python -m venv $EnvironmentDirectory
    if ($LASTEXITCODE -ne 0) { throw 'Python venv creation failed.' }
}
if ($DependencyPrefix) {
    . "$PSScriptRoot\enter_windows_toolchain.ps1" -Architecture $Architecture
    $env:OPENSSL_DIR = [IO.Path]::GetFullPath($DependencyPrefix)
    $env:OPENSSL_STATIC = '1'
    $env:OPENSSL_NO_VENDOR = '1'
    if (!$RustRoot) { $RustRoot = Join-Path $env:LOCALAPPDATA 'a11\windows-rust' }
    $env:RUSTUP_HOME = Join-Path $RustRoot 'rustup'
    $env:CARGO_HOME = Join-Path $RustRoot 'cargo'
    $env:PATH = "$env:CARGO_HOME\bin;$env:PATH"
    if (!(Test-Path "$env:CARGO_HOME\bin\cargo.exe")) {
        throw 'Provision the pinned native SDK with bootstrap_windows_mxc.ps1 before building Python dependencies.'
    }
}
$env:UV_PROJECT_ENVIRONMENT = $EnvironmentDirectory
$env:UV_LINK_MODE = 'copy'
$stamp = Join-Path $EnvironmentDirectory '.a11-python-copy-install.json'
$arguments = @('sync', '--frozen', '--no-install-project', '--link-mode', 'copy')
if (!(Test-Path -LiteralPath $stamp)) { $arguments += '--reinstall' }
Push-Location $SourceDirectory
try {
    & $Uv @arguments
    if ($LASTEXITCODE -ne 0) { throw 'Locked Python dependency provisioning failed.' }
} finally { Pop-Location }
[ordered]@{
    schema = 1
    python = (& "$EnvironmentDirectory\Scripts\python.exe" -VV)
    uv = $actual
    lock_sha256 = (Get-FileHash "$SourceDirectory\uv.lock" -Algorithm SHA256).Hash.ToLowerInvariant()
    link_mode = 'copy'
} | ConvertTo-Json | Set-Content -Encoding UTF8 -LiteralPath $stamp
