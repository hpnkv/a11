[CmdletBinding()]
param(
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [ValidateSet('ON', 'OFF')][string]$NoDownload = 'OFF'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$installer = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
$vswhere = Join-Path $installer 'vswhere.exe'
if (!(Test-Path -LiteralPath $vswhere)) {
    throw 'Install Visual Studio 2022 or later with C++ Build Tools before provisioning the pinned components.'
}
$instances = & $vswhere -products '*' -all -format json | ConvertFrom-Json
if ($LASTEXITCODE) { throw 'Visual Studio discovery failed.' }
$hostArchitecture = if ([Environment]::GetEnvironmentVariable('PROCESSOR_ARCHITECTURE', 'Machine') -eq 'ARM64') { 'arm64' } else { 'x64' }
$toolset = '14.44.35207'
$sdkVersion = '10.0.26100.0'
$sdkRoot = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots' -ErrorAction SilentlyContinue).KitsRoot10
$sdkReady = $sdkRoot -and (Test-Path -LiteralPath "$sdkRoot\Include\$sdkVersion\um\Windows.h") -and
    (Test-Path -LiteralPath "$sdkRoot\Lib\$sdkVersion\um\$Architecture\kernel32.lib") -and
    (Test-Path -LiteralPath "$sdkRoot\Lib\$sdkVersion\ucrt\$Architecture\ucrt.lib")
$ordered = @($instances | Sort-Object { [Version]$_.installationVersion } -Descending)
$ready = $ordered | Where-Object {
    Test-Path -LiteralPath (Join-Path $_.installationPath "VC\Tools\MSVC\$toolset\bin\Host$hostArchitecture\$Architecture\cl.exe")
} | Select-Object -First 1
if (!$ready -or !$sdkReady) {
    if ($NoDownload -eq 'ON') { throw "Missing offline MSVC $toolset or Windows SDK $sdkVersion ($hostArchitecture/$Architecture)." }
    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Adding Visual Studio components requires an administrator PowerShell.'
    }
    $instance = $ordered | Where-Object { [Version]$_.installationVersion -ge [Version]'17.14' } | Select-Object -First 1
    if (!$instance) { throw 'Visual Studio 17.14 or later is required for the pinned v143 components.' }
    $component = if ($Architecture -eq 'arm64') { 'ARM64' } else { 'x86.x64' }
    $arguments = @('modify', '--installPath', ('"' + $instance.installationPath + '"'),
        '--add', "Microsoft.VisualStudio.Component.VC.14.44.17.14.$component",
        '--add', 'Microsoft.VisualStudio.Component.Windows11SDK.26100',
        '--quiet', '--norestart')
    # setup.exe does not accept the bootstrapper's --wait argument. Retain
    # its process handle and wait for completion through the process API.
    $process = Start-Process (Join-Path $installer 'setup.exe') -ArgumentList $arguments `
        -WorkingDirectory $env:TEMP -PassThru
    try {
        $handle = $process.Handle
        if ($handle -eq [IntPtr]::Zero) { throw 'Visual Studio setup has no process handle.' }
        $process.WaitForExit()
        $code = $process.ExitCode
        if ($null -eq $code) { throw 'Visual Studio setup did not report an exit code.' }
        if ($code -eq 3010) { throw 'The pinned Visual Studio components require a reboot before building.' }
        if ($code) { throw "Visual Studio component provisioning failed: $code" }
    } finally { $process.Dispose() }
}
. "$PSScriptRoot\enter_windows_toolchain.ps1" -Architecture $Architecture
