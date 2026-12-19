[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^windows-(arm64|x64)-(foundations|debug|python-dev|release|fibers-release|winfib-release)$')]
    [string]$Preset,
    [Parameter(Mandatory = $true)][string]$GitRoot,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [string]$TestsRegex = ''
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$GitRoot = (Resolve-Path -LiteralPath $GitRoot).Path
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new native evidence directory.' }
foreach ($program in @('cmd\git.exe', 'usr\bin\sh.exe', 'usr\bin\cat.exe')) {
    if (!(Test-Path -LiteralPath (Join-Path $GitRoot $program))) {
        throw "The test Git installation is incomplete: $program"
    }
}
New-Item -ItemType Directory $OutputDirectory | Out-Null
$env:A11_GIT_ROOT = $GitRoot
$env:A11_FIBER_WATCHDOG = '15'
$env:A11_FIBER_WATCHDOG_ABORT = '0'
$ctest = (Get-Command ctest.exe -CommandType Application | Select-Object -First 1).Source
$arguments = @('--preset', $Preset, '--parallel', '1', '--output-on-failure',
    '--output-junit', "$OutputDirectory\junit.xml")
if ($TestsRegex) { $arguments += @('--tests-regex', $TestsRegex) }
$quoted = @($arguments | ForEach-Object { '"' + $_ + '"' })
$timer = [Diagnostics.Stopwatch]::StartNew()
Push-Location $source
try {
    $process = Start-Process $ctest -ArgumentList $quoted -NoNewWindow -PassThru `
        -RedirectStandardOutput "$OutputDirectory\ctest.log" -RedirectStandardError "$OutputDirectory\ctest.err"
    try {
        $handle = $process.Handle
        if ($handle -eq [IntPtr]::Zero) { throw 'CTest has no process handle.' }
        $process.WaitForExit()
        $timer.Stop()
        $exitCode = $process.ExitCode
        if ($null -eq $exitCode) { throw 'CTest did not report an exit code.' }
    } finally { $process.Dispose() }
} finally { Pop-Location }
[ordered]@{
    preset = $Preset; gitRoot = $GitRoot; ctest = $ctest; exitCode = $exitCode
    wallTicks = $timer.ElapsedTicks; frequency = [Diagnostics.Stopwatch]::Frequency
} | ConvertTo-Json | Set-Content -Encoding UTF8 "$OutputDirectory\invocation.json"
Get-Content -LiteralPath "$OutputDirectory\ctest.log" -Tail 20
if ($exitCode) { throw "Native suite exit: $exitCode" }
$global:LASTEXITCODE = 0
