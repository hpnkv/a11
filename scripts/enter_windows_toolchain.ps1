[CmdletBinding()]
param(
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [string]$LlvmRoot = $env:A11_LLVM_ROOT,
    [ValidatePattern('^\d+\.\d+\.\d+$')][string]$ToolsetVersion = '14.44.35207',
    [ValidatePattern('^\d+\.\d+\.\d+\.\d+$')][string]$WindowsSdkVersion = '10.0.26100.0'
)

$ErrorActionPreference = 'Stop'
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (!(Test-Path $vswhere)) { throw 'Install Visual Studio C++ Build Tools first.' }
$hostArchitecture = if ([Environment]::GetEnvironmentVariable('PROCESSOR_ARCHITECTURE', 'Machine') -eq 'ARM64') { 'arm64' } else { 'x64' }

function Prepend-PathOnce([string]$Directory) {
    if (!$Directory -or !(Test-Path -LiteralPath $Directory)) { return }
    $normalized = $Directory.TrimEnd('\')
    $parts = @($env:PATH -split ';' | Where-Object { $_ -ne '' })
    foreach ($existing in $parts) {
        if ($existing.TrimEnd('\') -ieq $normalized) { return }
    }
    $env:PATH = "$Directory;$env:PATH"
}

$alreadyEntered =
    ($env:VSCMD_ARG_TGT_ARCH -eq $Architecture) -and
    ($env:VSCMD_ARG_HOST_ARCH -eq $hostArchitecture) -and
    ($env:VCToolsVersion -and ($env:VCToolsVersion.TrimEnd('\') -eq $ToolsetVersion)) -and
    ($env:WindowsSDKVersion -and ($env:WindowsSDKVersion.TrimEnd('\') -eq $WindowsSdkVersion))

if (!$alreadyEntered) {
    $instances = & $vswhere -products '*' -all -format json | ConvertFrom-Json
    if ($LASTEXITCODE) { throw 'Visual Studio discovery failed.' }
    $installation = $instances | Sort-Object { [Version]$_.installationVersion } -Descending |
        Where-Object { Test-Path (Join-Path $_.installationPath "VC\Tools\MSVC\$ToolsetVersion\bin\Host$hostArchitecture\$Architecture\cl.exe") } |
        Select-Object -First 1 -ExpandProperty installationPath
    if (!$installation) { throw "Install the v143 $ToolsetVersion C++ tools for host $hostArchitecture and target $Architecture." }
    $developerCommand = Join-Path $installation 'Common7\Tools\VsDevCmd.bat'
    $environmentLines = & $env:ComSpec /d /c "call `"$developerCommand`" -no_logo -arch=$Architecture -host_arch=$hostArchitecture -vcvars_ver=$ToolsetVersion -winsdk=$WindowsSdkVersion && set"
    if ($LASTEXITCODE -ne 0) { throw "VsDevCmd failed: $LASTEXITCODE" }
    foreach ($line in $environmentLines) {
        if ($line -match '^([^=]+)=(.*)$') {
            [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
        }
    }
    if ($env:VSCMD_ARG_TGT_ARCH -ne $Architecture) { throw 'Incorrect target architecture.' }
    if ($env:VCToolsVersion.TrimEnd('\') -ne $ToolsetVersion) { throw 'Incorrect MSVC toolset version.' }
    if ($env:WindowsSDKVersion.TrimEnd('\') -ne $WindowsSdkVersion) { throw 'Incorrect Windows SDK version.' }
    $cmakeTools = Join-Path $installation 'Common7\IDE\CommonExtensions\Microsoft\CMake'
    Prepend-PathOnce (Join-Path $cmakeTools 'Ninja')
    Prepend-PathOnce (Join-Path $cmakeTools 'CMake\bin')
    $gitRoot = (Get-ItemProperty 'HKLM:\SOFTWARE\GitForWindows' -ErrorAction SilentlyContinue).InstallPath
    if (!$gitRoot) { $gitRoot = Join-Path $env:ProgramFiles 'Git' }
    Prepend-PathOnce "$gitRoot\bin"
    Prepend-PathOnce "$gitRoot\cmd"
}
if ($LlvmRoot) {
    Prepend-PathOnce (Join-Path $LlvmRoot 'bin')
}
Write-Host "MSVC $env:VCToolsVersion; SDK $env:WindowsSDKVersion; host $hostArchitecture; target $Architecture"
