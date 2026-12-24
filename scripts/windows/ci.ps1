[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][ValidateSet('arm64', 'x64')][string]$Architecture,
    [Parameter(Mandatory = $true)][string]$WorkDirectory,
    [Parameter(Mandatory = $true)][string]$Python,
    [switch]$Package
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$WorkDirectory = [IO.Path]::GetFullPath($WorkDirectory)
$Python = (Resolve-Path -LiteralPath $Python).Path
$env:A11_LLVM_ROOT = Join-Path $WorkDirectory 'llvm-21.1.8'
$env:A11_DEPS_PREFIX = Join-Path $WorkDirectory "deps-$Architecture"
$env:A11_WINDOWS_RUST_ROOT = Join-Path $WorkDirectory 'rust'
$env:A11_ARCHIVE_CACHE = Join-Path $WorkDirectory 'archives'
$env:A11_PYTHON_ROOT = Split-Path $Python
$evidence = Join-Path $WorkDirectory 'evidence'
New-Item -ItemType Directory -Force $evidence | Out-Null
Write-Host ("Host OS: " + [Environment]::OSVersion.VersionString)
Get-Volume | Where-Object { $_.DriveLetter } | ForEach-Object {
    Write-Host ("Volume $($_.DriveLetter): FS=$($_.FileSystemType) Label=$($_.FileSystemLabel)")
}
$workItem = Get-Item -LiteralPath $WorkDirectory
Write-Host ("WorkDirectory: $($workItem.FullName) LinkType=$($workItem.LinkType) Target=$($workItem.Target)")

function Invoke-Checked([scriptblock]$Command, [string]$Description) {
    & $Command
    if ($LASTEXITCODE) { throw "$Description failed: $LASTEXITCODE" }
}

& "$source\scripts\bootstrap_windows_msvc.ps1" -Architecture $Architecture
& "$source\scripts\bootstrap_windows_llvm.ps1" -Prefix $env:A11_LLVM_ROOT
. "$source\scripts\enter_windows_toolchain.ps1" -Architecture $Architecture
& "$source\scripts\bootstrap_windows_deps.ps1" -Prefix $env:A11_DEPS_PREFIX `
    -Architecture $Architecture -Components 'boost openssl curl json uvw nghttp2 nghttp3 ngtcp2 portaudio whisper hiredis' -Jobs 4
& "$source\scripts\bootstrap_windows_mxc.ps1" -Prefix $env:A11_DEPS_PREFIX -Architecture $Architecture -ArchiveDirectory $env:A11_ARCHIVE_CACHE -Jobs 4
$git = Join-Path $WorkDirectory "git-$Architecture"
& "$source\scripts\bootstrap_windows_git.ps1" -Prefix $git -Architecture $Architecture
$venv = Join-Path $WorkDirectory "python-$Architecture"
& "$source\scripts\bootstrap_windows_python.ps1" -Python $Python -EnvironmentDirectory $venv `
    -DependencyPrefix $env:A11_DEPS_PREFIX -Architecture $Architecture
$testPython = Join-Path $venv 'Scripts\python.exe'
$preset = "windows-$Architecture-python-dev"
$pytestBase = Join-Path "$env:SystemDrive\" ("a11-ci-tmp-" + [Guid]::NewGuid().ToString('N').Substring(0, 8))
Push-Location $source
try {
    Invoke-Checked { cmake --preset $preset } 'Native Python configuration'
    Invoke-Checked { cmake --build --preset $preset --parallel 4 } 'Native Python build'
    $env:PYTHONPATH = $source
    $assets = Join-Path $WorkDirectory 'audio-test-assets'
    & "$PSScriptRoot\provision-audio-test-assets.ps1" -Python $testPython -Directory $assets |
        Set-Content -Encoding UTF8 "$evidence\audio-assets.json"
    # On Windows 11 25H2 (NT 10.0.26200), PSEC rejects GetFinalPathNameByHandleW
    # on non-SystemDrive volumes such as GitHub's D:\ Temp disk. Place pytest's
    # basetemp on SystemDrive outside %TEMP% so parent-directory denial remains
    # strictly enforced while Git's mingw_getcwd works on SystemDrive.
    New-Item -ItemType Directory -Force $pytestBase | Out-Null
    $failures = @()
    try {
        & "$PSScriptRoot\test-native.ps1" -Preset $preset -GitRoot $git -OutputDirectory "$evidence\native"
    } catch { $failures += "Native: $($_.Exception.Message)" }
    try {
        & "$PSScriptRoot\test-python.ps1" -Python $testPython -GitRoot $git `
            -AudioAssetsDirectory $assets -OutputDirectory "$evidence\python" `
            -BaseTemp "$pytestBase\python" -MachineTrust
    } catch { $failures += "Python: $($_.Exception.Message)" }
    if ($failures.Count) { throw ($failures -join "`n") }
    if ($Package) {
        # Reclaim debug build intermediates and remove in-tree editable binaries
        # before compiling 4 wheel ABIs and the Release C++ SDK so hosted runners
        # stay within disk limits and wheels never bundle dev-build binaries.
        $devBuild = Join-Path $source "cmake-build-$preset"
        if (Test-Path -LiteralPath $devBuild) {
            Remove-Item -LiteralPath $devBuild -Recurse -Force -ErrorAction SilentlyContinue
        }
        foreach ($pattern in @(
            (Join-Path $source 'a11\_native*.pyd'),
            (Join-Path $source 'a11\_native*.pdb'),
            (Join-Path $source 'a11\_native*.lib'),
            (Join-Path $source 'a11\_native*.exp'),
            (Join-Path $source 'a11\*.dll'),
            (Join-Path $source 'a11\_windows_console_signal.*'),
            (Join-Path $source 'pybind11_abseil\*.pyd'),
            (Join-Path $source 'pybind11_abseil\*.pdb'),
            (Join-Path $source 'pybind11_abseil\*.lib'),
            (Join-Path $source 'pybind11_abseil\*.exp'),
            (Join-Path $source 'pybind11_abseil\*.dll')
        )) {
            Get-ChildItem -Path $pattern -ErrorAction SilentlyContinue | Remove-Item -Force
        }
        $libexec = Join-Path $source 'a11\libexec'
        if (Test-Path -LiteralPath $libexec) {
            Remove-Item -LiteralPath $libexec -Recurse -Force -ErrorAction SilentlyContinue
        }
        Remove-Item Env:PYTHONPATH -ErrorAction SilentlyContinue
        Invoke-Checked { & $testPython -m pip install 'cibuildwheel==4.1.1' } 'Wheel builder installation'
        & "$PSScriptRoot\build-wheels.ps1" -Python $testPython -Architecture $Architecture `
            -OutputDirectory "$WorkDirectory\wheelhouse"
        $wheel = @(Get-ChildItem "$WorkDirectory\wheelhouse\*-cp314-cp314-*.whl")
        if ($wheel.Count -ne 1) { throw 'Expected one CPython 3.14 wheel for installed contract tests.' }
        $installed = Join-Path $WorkDirectory 'installed-wheel'
        Invoke-Checked {
            & $testPython -m pip install --no-index --no-deps --target $installed $wheel[0].FullName
        } 'Wheel installation'
        $relocated = Join-Path $WorkDirectory ('relocated A11 ' + [char]0x96EA)
        Move-Item -LiteralPath $installed -Destination $relocated
        $env:PYTHONPATH = $relocated
        $installedEvidence = Join-Path $evidence 'installed-wheel'
        New-Item -ItemType Directory $installedEvidence | Out-Null
        Push-Location $installedEvidence
        try {
            Invoke-Checked {
                & $testPython -P "$PSScriptRoot\installed_wheel_probe.py" --package $relocated `
                    --source $source --output $installedEvidence --basetemp "$pytestBase\installed-wheel"
            } 'Relocated installed wheel contracts'
        } finally { Pop-Location }
        $env:PYTHONPATH = $source
        $release = "windows-$Architecture-release"
        Invoke-Checked { cmake --preset $release } 'SDK configuration'
        Invoke-Checked { cmake --build --preset $release --parallel 4 } 'SDK build'
        & "$PSScriptRoot\test-native.ps1" -Preset $release -GitRoot $git -OutputDirectory "$evidence\release-native"
        & "$PSScriptRoot\package-sdk.ps1" -BuildDirectory "$source\cmake-build-$release" `
            -OutputDirectory "$WorkDirectory\sdk" -Python $testPython -Architecture $Architecture
    }
} finally {
    Remove-Item -LiteralPath $pytestBase -Recurse -Force -ErrorAction SilentlyContinue
    Pop-Location
}
