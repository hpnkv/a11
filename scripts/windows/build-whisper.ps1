# Called by bootstrap_windows_deps.ps1 while it owns the dependency-prefix lock.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Prefix,
    [Parameter(Mandatory = $true)][string]$ArchiveDirectory,
    [ValidateSet('arm64', 'x64')][string]$Architecture,
    [ValidateRange(1, 128)][int]$Jobs = 4,
    [ValidateSet('ON', 'OFF')][string]$NoDownload = 'OFF'
)

$ErrorActionPreference = 'Stop'
# The upstream package config validates its binary directory even for static
# library-only builds, which do not install any executable there.
New-Item -ItemType Directory -Force (Join-Path $Prefix 'bin') | Out-Null
$version = '1.9.2'
$digest = 'a6abd064fcca8b85e794d205abf328c522e9451db43a3eadc178b883b7d0e9cd'
$patch = Join-Path $PSScriptRoot '..\patches\whisper-windows-utf16-paths.patch'
$patchDigest = (Get-FileHash $patch -Algorithm SHA256).Hash.Substring(0, 16)
$vadPatch = Join-Path $PSScriptRoot '..\patches\whisper-vad-threads.patch'
$vadPatchDigest = (Get-FileHash $vadPatch -Algorithm SHA256).Hash.Substring(0, 16)
$compilerVersion = '21.1.8'
$clang = if ($env:A11_LLVM_ROOT) {
    Join-Path $env:A11_LLVM_ROOT 'bin\clang.exe'
} else { (Get-Command clang.exe -ErrorAction Stop).Source }
$clangxx = Join-Path (Split-Path $clang) 'clang++.exe'
$compilerLines = @(& $clang --version)
$compiler = if ($compilerLines.Count -gt 0) { [string]$compilerLines[0] } else { '' }
if ($LASTEXITCODE -ne 0 -or $compiler -notmatch 'clang version 21\.1\.8(?:\s|$)') {
    throw "Whisper provisioning requires LLVM $compilerVersion; received $compiler"
}
$stamp = Join-Path $Prefix ".a11-windows-whisper-$version-$Architecture-clang-$compilerVersion-static-md-$patchDigest-$vadPatchDigest-v3"
if ((Test-Path $stamp) -and (Get-Content -Raw $stamp).Trim() -eq $digest -and
    (Test-Path "$Prefix\lib\ggml-cpu.lib") -and
    (Test-Path "$Prefix\lib\cmake\whisper\whisper-config.cmake")) {
    Write-Host "Whisper $version CPU backend already provisioned ($Architecture)."
    return
}
$archive = Join-Path $ArchiveDirectory "whisper-$version.tar.gz"
if (!(Test-Path $archive)) {
    if ($NoDownload -eq 'ON') { throw "Missing offline dependency archive: $archive" }
    $partial = "$archive.partial-$PID"
    try {
        Invoke-WebRequest -UseBasicParsing "https://github.com/ggml-org/whisper.cpp/archive/refs/tags/v$version.tar.gz" -OutFile $partial
        if ((Get-FileHash $partial -Algorithm SHA256).Hash.ToLowerInvariant() -ne $digest) {
            throw 'Whisper archive checksum mismatch.'
        }
        Move-Item -Force $partial $archive
    } finally {
        if (Test-Path $partial) { Remove-Item $partial }
    }
}
if ((Get-FileHash $archive -Algorithm SHA256).Hash.ToLowerInvariant() -ne $digest) {
    throw "Whisper checksum mismatch: $archive"
}
$work = Join-Path $Prefix '.build'
$source = Join-Path $work "whisper.cpp-$version"
if (!(Test-Path "$source\CMakeLists.txt")) {
    & tar -xf $archive -C $work
    if ($LASTEXITCODE -ne 0) { throw 'Whisper archive extraction failed.' }
}
# Recreate patch inputs from the verified archive when updating build policy.
& tar -xf $archive -C $work "whisper.cpp-$version/src/whisper.cpp"
if ($LASTEXITCODE -ne 0) { throw 'Whisper patch input extraction failed.' }
foreach ($patchFile in @($patch, $vadPatch)) {
    & git -C $source apply --check $patchFile
    if ($LASTEXITCODE -ne 0) { throw "Pinned Whisper patch does not apply: $patchFile" }
    & git -C $source apply $patchFile
    if ($LASTEXITCODE -ne 0) { throw "Whisper patch failed: $patchFile" }
}
$build = Join-Path $work "whisper-$version-$Architecture-clang"
$triple = if ($Architecture -eq 'arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
$processor = if ($Architecture -eq 'arm64') { 'ARM64' } else { 'AMD64' }
# The vcpkg MSVC ARM64 port omits every CPU backend. Build the same pinned
# source as the POSIX provisioner with Clang and a mandatory static CPU backend.
$arguments = @(
    '--fresh', '-S', $source, '-B', $build, '-G', 'Ninja',
    "-DCMAKE_C_COMPILER=$clang", "-DCMAKE_CXX_COMPILER=$clangxx",
    "-DCMAKE_C_COMPILER_TARGET=$triple", "-DCMAKE_CXX_COMPILER_TARGET=$triple",
    '-DCMAKE_SYSTEM_NAME=Windows', "-DCMAKE_SYSTEM_PROCESSOR=$processor",
    '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL',
    "-DCMAKE_INSTALL_PREFIX=$Prefix", '-DCMAKE_INSTALL_LIBDIR=lib',
    '-DBUILD_SHARED_LIBS=OFF', '-DWHISPER_BUILD_TESTS=OFF',
    '-DWHISPER_BUILD_EXAMPLES=OFF', '-DWHISPER_BUILD_SERVER=OFF',
    '-DWHISPER_CURL=OFF', '-DWHISPER_COREML=OFF', '-DWHISPER_OPENVINO=OFF',
    '-DGGML_CPU=ON', '-DGGML_BLAS=OFF', '-DGGML_METAL=OFF',
    '-DGGML_BUILD_TESTS=OFF', '-DGGML_BUILD_EXAMPLES=OFF', '-DGGML_NATIVE=OFF',
    '-DGGML_OPENMP=OFF', '-DGGML_BACKEND_DL=OFF', '-DGGML_CCACHE=OFF'
)
& cmake @arguments
if ($LASTEXITCODE -ne 0) { throw 'Whisper configure failed.' }
& cmake --build $build --target install --parallel $Jobs
if ($LASTEXITCODE -ne 0) { throw 'Whisper build/install failed.' }
if (!(Test-Path "$Prefix\lib\ggml-cpu.lib")) {
    throw 'Whisper installation contains no CPU backend.'
}
if (!(Test-Path "$Prefix\lib\cmake\whisper\whisper-config.cmake")) {
    throw 'Whisper installation contains no package configuration.'
}
# Remove the superseded vcpkg package metadata; existing CMake caches must find
# this installation instead of the old backend-free package in share/.
foreach ($package in @('whisper', 'ggml')) {
    $obsolete = Join-Path $Prefix "share\$package"
    if (Test-Path $obsolete) { Remove-Item -Recurse -Force $obsolete }
}
$licenses = Join-Path $Prefix 'share\licenses\a11'
New-Item -ItemType Directory -Force $licenses | Out-Null
Copy-Item "$source\LICENSE" "$licenses\whisper.txt"
$digest | Set-Content -Encoding ASCII $stamp
Write-Host "Whisper $version ready with its static CPU backend ($Architecture)."
