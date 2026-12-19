param(
    [Parameter(Mandatory = $true)][string]$Prefix,
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [ValidateSet('ON', 'OFF')][string]$NoDownload = 'OFF',
    [string]$ArchiveDirectory = '',
    [int]$Jobs = 2
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Prefix = [IO.Path]::GetFullPath($Prefix)
. "$PSScriptRoot\enter_windows_toolchain.ps1" -Architecture $Architecture
$revision = 'd666552e8d88074f337ac522973341221f5f15cb'
$sourceHash = 'e4aea83f10689fb810b1b0df463906dc4b7c857176768c7456ac7311a7155670'
$patch = "$PSScriptRoot\patches\mxc-external-process-enforcement.patch"
$patchHash = (Get-FileHash $patch -Algorithm SHA256).Hash.ToLowerInvariant()
$stamp = "$Prefix\.a11-mxc-1.2.0-$Architecture-rust1.93.0-$patchHash"
if ((Test-Path $stamp) -and (Test-Path "$Prefix\lib\mxc_ffi.lib")) { return }
if (!$ArchiveDirectory) { $ArchiveDirectory = "$Prefix\.archives" }
New-Item -ItemType Directory -Force $ArchiveDirectory,"$Prefix\.build\mxc","$Prefix\lib" | Out-Null

function Get-VerifiedArchive([string]$Url, [string]$Path, [string]$Hash) {
    if (!(Test-Path $Path)) {
        if ($NoDownload -eq 'ON') { throw "Missing offline archive: $Path" }
        New-Item -ItemType Directory -Force ([IO.Path]::GetDirectoryName($Path)) | Out-Null
        Invoke-WebRequest -UseBasicParsing $Url -OutFile "$Path.partial"
        Move-Item -Force "$Path.partial" $Path
    }
    if ((Get-FileHash $Path -Algorithm SHA256).Hash.ToLowerInvariant() -ne $Hash) {
        throw "Dependency checksum mismatch: $Path"
    }
}

$hostTriple = if ([Environment]::GetEnvironmentVariable('PROCESSOR_ARCHITECTURE', 'Machine') -eq 'ARM64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
$targetTriple = if ($Architecture -eq 'arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
$toolchainRoot = $env:A11_WINDOWS_RUST_ROOT
if (!$toolchainRoot) { $toolchainRoot = Join-Path $env:LOCALAPPDATA 'a11\windows-rust' }
$env:RUSTUP_HOME = Join-Path $toolchainRoot 'rustup'
$env:CARGO_HOME = Join-Path $toolchainRoot 'cargo'
$env:PATH = "$env:CARGO_HOME\bin;$env:PATH"
$rustc = "$env:RUSTUP_HOME\toolchains\1.93.0-$hostTriple\bin\rustc.exe"
if (!(Test-Path $rustc)) {
    if ($NoDownload -eq 'ON') { throw "Missing offline Rust 1.93.0 toolchain: $rustc" }
    $rustupHash = if ($hostTriple -eq 'aarch64-pc-windows-msvc') { 'de9f7d29ccd39efa59a3dda3ec363b396e09b92681229b9b8f6aaa4c84285e9c' } else { '88d8258dcf6ae4f7a80c7d1088e1f36fa7025a1cfd1343731b4ee6f385121fc0' }
    $installer = Join-Path $ArchiveDirectory "rustup-1.28.2-$hostTriple\rustup-init.exe"
    Get-VerifiedArchive "https://static.rust-lang.org/rustup/archive/1.28.2/$hostTriple/rustup-init.exe" $installer $rustupHash
    & $installer -y --no-modify-path --profile minimal --default-toolchain 1.93.0 --default-host $hostTriple
    if ($LASTEXITCODE -ne 0) { throw 'Rust toolchain installation failed.' }
}
if (!(Test-Path "$env:RUSTUP_HOME\toolchains\1.93.0-$hostTriple\lib\rustlib\$targetTriple\lib")) {
    if ($NoDownload -eq 'ON') { throw "Missing offline Rust target: $targetTriple" }
    & rustup +1.93.0 target add $targetTriple
    if ($LASTEXITCODE -ne 0) { throw 'Rust target installation failed.' }
}
$archive = Join-Path $ArchiveDirectory "mxc-$revision.tar.gz"
Get-VerifiedArchive "https://codeload.github.com/microsoft/mxc/tar.gz/$revision" $archive $sourceHash
$work = "$Prefix\.build\mxc"
& tar -xzf $archive -C $work
if ($LASTEXITCODE -ne 0) { throw 'MXC extraction failed.' }
$source = "$work\mxc-$revision"
& git -C $source apply --check $patch
if ($LASTEXITCODE -ne 0) { throw 'Pinned MXC external-launch patch does not apply.' }
& git -C $source apply $patch
if ($LASTEXITCODE -ne 0) { throw 'MXC external-launch patch failed.' }
$cargoConfig = "$work\a11-cargo-config.toml"
@'
[env]
MXC_TELEMETRY_COMPONENT_PATH = { value = "", force = true }
'@ | Set-Content -Encoding ASCII $cargoConfig
$savedTelemetry = $env:MXC_TELEMETRY_COMPONENT_PATH
try {
    $env:MXC_TELEMETRY_COMPONENT_PATH = ''
    Push-Location "$source\src"
    try {
        $arguments = @('+1.93.0', 'build', '--locked', '--release', '-p', 'mxc_ffi', '--target', $targetTriple, '-j', "$Jobs", '--config', $cargoConfig)
        if ($NoDownload -eq 'ON') { $arguments += '--offline' }
        & cargo @arguments
        if ($LASTEXITCODE -ne 0) { throw 'MXC static library build failed.' }
    } finally { Pop-Location }
} finally { $env:MXC_TELEMETRY_COMPONENT_PATH = $savedTelemetry }
Copy-Item "$source\src\target\$targetTriple\release\mxc_ffi.lib" "$Prefix\lib\mxc_ffi.lib"
$licenses = "$Prefix\share\licenses\a11\mxc"
New-Item -ItemType Directory -Force $licenses | Out-Null
Copy-Item "$source\LICENSE" "$licenses\LICENSE" -ErrorAction SilentlyContinue
Copy-Item "$source\LICENSE.md" "$licenses\LICENSE.md" -ErrorAction SilentlyContinue
Copy-Item "$source\src\Cargo.lock" "$licenses\Cargo.lock"
Copy-Item $patch "$licenses\external-process-enforcement.patch"
$patchHash | Set-Content -Encoding ASCII $stamp
