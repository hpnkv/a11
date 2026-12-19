[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [Parameter(Mandatory = $true)][string]$GitRoot,
    [Parameter(Mandatory = $true)][string]$AudioAssetsDirectory,
    [string]$RedisUrlFile = '',
    [string]$OllamaModel = '',
    [string]$BaseTemp = '',
    [switch]$LiveAudio,
    [switch]$MachineTrust
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$Python = (Resolve-Path -LiteralPath $Python).Path
$GitRoot = (Resolve-Path -LiteralPath $GitRoot).Path
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new Python evidence directory.' }
foreach ($program in @('cmd\git.exe', 'usr\bin\bash.exe', 'usr\bin\cat.exe')) {
    if (!(Test-Path -LiteralPath (Join-Path $GitRoot $program))) {
        throw "The test Git installation is incomplete: $program"
    }
}
if ($MachineTrust) {
    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'MachineTrust requires an administrator token for temporary test roots.'
    }
}
New-Item -ItemType Directory $OutputDirectory | Out-Null
$env:PYTHONPATH = $source
$env:A11_GIT_ROOT = $GitRoot
$env:PATH = "$GitRoot\cmd;$GitRoot\usr\bin;$env:PATH"
$env:A11_FIBER_WATCHDOG = '15'
$env:A11_FIBER_WATCHDOG_ABORT = '0'
$env:A11_AUDIO_LIVE_TEST = if ($LiveAudio) { '1' } else { '' }
$env:A11_TEST_TLS_MACHINE_TRUST = if ($MachineTrust) { '1' } else { '0' }
if ($RedisUrlFile) { $env:A11_TEST_REDIS_URL = (Get-Content -Raw -LiteralPath $RedisUrlFile).Trim() }
if ($OllamaModel) { $env:A11_TEST_OLLAMA_MODEL = $OllamaModel }
$assets = (& "$PSScriptRoot\provision-audio-test-assets.ps1" -Python $Python `
    -Directory $AudioAssetsDirectory -NoDownload ON) | ConvertFrom-Json
$env:A11_TEST_ASR_MODEL = $assets.model
$env:A11_TEST_ASR_VAD_MODEL = $assets.vad_model
$env:A11_TEST_ASR_WAV = $assets.wav
$basetempDir = if ($BaseTemp) { [IO.Path]::GetFullPath($BaseTemp) } else { "$OutputDirectory\tmp" }
$arguments = @(
    '-m', 'pytest', "$source\a11", '-vv',
    '--import-mode=importlib', '-o', 'faulthandler_timeout=30',
    "--basetemp=$basetempDir", '-o', "cache_dir=$OutputDirectory\cache",
    "--junitxml=$OutputDirectory\junit.xml", "--log-file=$OutputDirectory\native-and-python.log",
    '--log-file-level=DEBUG'
)
$quoted = @($arguments | ForEach-Object { '"' + $_ + '"' })
$timer = [Diagnostics.Stopwatch]::StartNew()
Push-Location $source
try {
    $process = Start-Process $Python -ArgumentList $quoted -NoNewWindow -PassThru `
        -RedirectStandardOutput "$OutputDirectory\pytest.log" -RedirectStandardError "$OutputDirectory\pytest.err"
    try {
        $handle = $process.Handle
        if ($handle -eq [IntPtr]::Zero) { throw 'Python has no process handle.' }
        $process.WaitForExit()
        $timer.Stop()
        $exitCode = $process.ExitCode
        if ($null -eq $exitCode) { throw 'Python did not report an exit code.' }
    } finally { $process.Dispose() }
} finally { Pop-Location }
[ordered]@{
    python = $Python; source = $source; gitRoot = $GitRoot
    exitCode = $exitCode; wallTicks = $timer.ElapsedTicks
    frequency = [Diagnostics.Stopwatch]::Frequency
    liveAudio = [bool]$LiveAudio; machineTrust = [bool]$MachineTrust
    redisFixtureProvided = [bool]$env:A11_TEST_REDIS_URL
    ollamaModel = $env:A11_TEST_OLLAMA_MODEL
} | ConvertTo-Json | Set-Content -Encoding UTF8 "$OutputDirectory\invocation.json"
Get-Content -LiteralPath "$OutputDirectory\pytest.log" -Tail 20
if ($exitCode) { throw "Full Python suite exit: $exitCode" }
$global:LASTEXITCODE = 0
