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
        if ($Architecture -eq 'arm64') {
            try {
                Write-Host "=== PSEC cwd diagnostic (D:, C: outside TEMP, C: TEMP) ==="
                $env:A11_GIT_ROOT = $git
                $env:PATH = "$git\cmd;$git\usr\bin;$env:PATH"
                $probeDir = Join-Path $WorkDirectory 'psec-probe'
                New-Item -ItemType Directory -Force $probeDir | Out-Null
                $probeC = Join-Path $probeDir 'probe.c'
                $probeExe = Join-Path $probeDir 'probe.exe'
                $probePy = Join-Path $probeDir 'probe.py'
                @'
#include <windows.h>
#include <stdio.h>
int main(void) {
  wchar_t cwd[1024], lng[1024], fin[1024];
  DWORD n1 = GetCurrentDirectoryW(1024, cwd);
  printf("GetCurrentDirectoryW=%lu err=%lu val=%ls\n", n1, GetLastError(), cwd);
  SetLastError(0);
  HANDLE h = CreateFileW(cwd, 0, FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  printf("CreateFileW(cwd,0)=%p err=%lu\n", h, GetLastError());
  if (h != INVALID_HANDLE_VALUE) {
    SetLastError(0);
    DWORD n3 = GetFinalPathNameByHandleW(h, fin, 1024, 0);
    printf("GetFinalPathNameByHandleW=%lu err=%lu val=%ls\n", n3, GetLastError(), n3 ? fin : L"");
    CloseHandle(h);
  }
  SetLastError(0);
  DWORD n2 = GetLongPathNameW(cwd, lng, 1024);
  printf("GetLongPathNameW=%lu err=%lu val=%ls\n", n2, GetLastError(), n2 ? lng : L"");
  return 0;
}
'@ | Set-Content -Encoding ASCII $probeC
                & clang $probeC -o $probeExe
                @"
import asyncio, os, pathlib, a11
from a11 import flow
async def run_one(label, repo):
    repo.mkdir(parents=True, exist_ok=True)
    reg = a11.ActionRegistry()
    flow.register_standard_actions(reg, [str(repo)], allow_write=True, allow_run=True, require_sandbox=True, inherit_environment=False, max_seconds=30, current_directory=str(repo), unrestricted=False)
    act = a11.Action(reg.get_schema('spawn_process')).bind_registry(reg).bind_handler(reg.get_handler('spawn_process')).run()
    await act['program'].finalize(r'$probeExe')
    await act['arguments'].finalize([])
    await act['options'].finalize({'cwd': str(repo), 'clear_environment': True, 'environment': {'SystemRoot': os.environ['SystemRoot'], 'LOCALAPPDATA': os.environ['LOCALAPPDATA'], 'TEMP': os.environ['TEMP'], 'TMP': os.environ['TMP']}, 'omit': ['stdout', 'stderr']})
    await act['stdin'].close(); await act['control_events'].close()
    print('---', label, repo)
    async for line in act['stdout_lines']: print('  OUT:', line)
    async for line in act['stderr_lines']: print('  ERR:', line)
    print('  EXIT:', await act['exit_code'].consume(allow_none=True))
    await act.wait()
async def main():
    await run_one('D_outside_temp', pathlib.Path(r'$probeDir\denied_parent\repo'))
    await run_one('C_outside_temp', pathlib.Path(r'C:\a11-psec-probe\denied_parent\repo'))
    await run_one('C_inside_temp', pathlib.Path(os.environ['TEMP']) / 'a11-psec-probe' / 'repo')
asyncio.run(main())
"@ | Set-Content -Encoding UTF8 $probePy
                & $testPython $probePy
                & $testPython -m pytest -vv "--basetemp=C:\a11-git-c-outside-temp" `
                    "$source\a11\cli\tests\test_coding_agent.py" -k "test_file_diff_can_read_the_platform_git_toolchain"
                Remove-Item -LiteralPath 'C:\a11-psec-probe','C:\a11-git-c-outside-temp',"$env:TEMP\a11-psec-probe" -Recurse -Force -ErrorAction SilentlyContinue
            } catch { Write-Host "Probe error: $_" }
        }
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
