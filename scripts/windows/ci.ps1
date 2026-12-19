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
    -Architecture $Architecture -Components 'boost openssl curl json uvw nghttp2 portaudio whisper hiredis' -Jobs 4
& "$source\scripts\bootstrap_windows_mxc.ps1" -Prefix $env:A11_DEPS_PREFIX -Architecture $Architecture -ArchiveDirectory $env:A11_ARCHIVE_CACHE -Jobs 4
$git = Join-Path $WorkDirectory "git-$Architecture"
& "$source\scripts\bootstrap_windows_git.ps1" -Prefix $git -Architecture $Architecture
$venv = Join-Path $WorkDirectory "python-$Architecture"
& "$source\scripts\bootstrap_windows_python.ps1" -Python $Python -EnvironmentDirectory $venv `
    -DependencyPrefix $env:A11_DEPS_PREFIX -Architecture $Architecture
$testPython = Join-Path $venv 'Scripts\python.exe'
$preset = "windows-$Architecture-python-dev"
Push-Location $source
try {
    Invoke-Checked { cmake --preset $preset } 'Native Python configuration'
    Invoke-Checked { cmake --build --preset $preset --parallel 4 } 'Native Python build'
    $env:PYTHONPATH = $source
    $assets = Join-Path $WorkDirectory 'audio-test-assets'
    & "$PSScriptRoot\provision-audio-test-assets.ps1" -Python $testPython -Directory $assets |
        Set-Content -Encoding UTF8 "$evidence\audio-assets.json"
    $failures = @()
    try {
        & "$PSScriptRoot\test-native.ps1" -Preset $preset -GitRoot $git -OutputDirectory "$evidence\native"
    } catch { $failures += "Native: $($_.Exception.Message)" }
    try {
        & "$PSScriptRoot\test-python.ps1" -Python $testPython -GitRoot $git `
            -AudioAssetsDirectory $assets -OutputDirectory "$evidence\python" -MachineTrust
    } catch {
        $failures += "Python: $($_.Exception.Message)"
        foreach ($p in @('D:\', 'D:\a', 'D:\a\_temp', $WorkDirectory, $env:TEMP)) {
            if ($p -and (Test-Path -LiteralPath $p)) {
                Write-Host "=== icacls $p ==="
                & icacls $p
            }
        }
        Write-Host "=== git C:\ TEMP probe ==="
        $env:A11_GIT_ROOT = $git
        $env:PATH = "$git\cmd;$git\usr\bin;$env:PATH"
        & $testPython -m pytest -vv "--basetemp=$env:TEMP\a11-git-c-probe" `
            "$source\a11\cli\tests\test_coding_agent.py" -k "test_file_diff_can_read_the_platform_git_toolchain"
        Remove-Item -LiteralPath "$env:TEMP\a11-git-c-probe" -Recurse -Force -ErrorAction SilentlyContinue
    }
    if ($failures.Count) { throw ($failures -join "`n") }
    if ($Package) {
        # Reclaim debug build intermediates before compiling 4 wheel ABIs and
        # the Release C++ SDK so hosted runners stay well within disk limits.
        $devBuild = Join-Path $source "cmake-build-$preset"
        if (Test-Path -LiteralPath $devBuild) {
            Remove-Item -LiteralPath $devBuild -Recurse -Force -ErrorAction SilentlyContinue
        }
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
        Invoke-Checked {
            & $testPython -P "$PSScriptRoot\installed_wheel_probe.py" --package $relocated `
                --source $source --output $installedEvidence
        } 'Relocated installed wheel contracts'
        $env:PYTHONPATH = $source
        $release = "windows-$Architecture-release"
        Invoke-Checked { cmake --preset $release } 'SDK configuration'
        Invoke-Checked { cmake --build --preset $release --parallel 4 } 'SDK build'
        & "$PSScriptRoot\test-native.ps1" -Preset $release -GitRoot $git -OutputDirectory "$evidence\release-native"
        & "$PSScriptRoot\package-sdk.ps1" -BuildDirectory "$source\cmake-build-$release" `
            -OutputDirectory "$WorkDirectory\sdk" -Python $testPython -Architecture $Architecture
    }
} finally { Pop-Location }
