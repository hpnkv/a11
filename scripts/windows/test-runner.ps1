[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [string]$AccountStateDirectory = '',
    [string]$NativePreset = '',
    [string]$GitRoot = ''
)

$ErrorActionPreference = 'Stop'
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new evidence directory.' }
New-Item -ItemType Directory $OutputDirectory | Out-Null
$options = @{}
if ($AccountStateDirectory) {
    $options.AccountStateDirectory = $AccountStateDirectory
    $options.InteractiveAccount = $true
}

$success = Join-Path $OutputDirectory 'success.ps1'
'Write-Output "visible desktop runner success"' | Set-Content -Encoding UTF8 $success
& "$PSScriptRoot\run-test.ps1" -Script $success -OutputDirectory "$OutputDirectory\success" -CaptureScreen @options

$failure = Join-Path $OutputDirectory 'failure.ps1'
'exit 7' | Set-Content -Encoding UTF8 $failure
$rejected = $false
try {
    & "$PSScriptRoot\run-test.ps1" -Script $failure -OutputDirectory "$OutputDirectory\failure" @options
} catch { $rejected = $true }
$result = Get-Content -Raw "$OutputDirectory\failure\result.json" | ConvertFrom-Json
if (!$rejected -or $result.status -ne 'failed' -or $result.error -notmatch 'exit code: 7') {
    throw 'The runner did not propagate exit code 7.'
}

if ($NativePreset) {
    if (!$GitRoot) { throw 'NativePreset requires GitRoot.' }
    $otherTools = Join-Path $OutputDirectory 'other-tools'
    New-Item -ItemType Directory $otherTools | Out-Null
    '@exit /b 97' | Set-Content -Encoding ASCII (Join-Path $otherTools 'ctest.cmd')
    $native = Join-Path $OutputDirectory 'native-failure.ps1'
    $nativeBody = @'
$env:PATH = '__OTHER_TOOLS__;' + $env:PATH
if (@(Get-Command ctest -CommandType Application).Count -lt 2) {
    throw 'The native runner regression requires multiple CTest candidates.'
}
& '__HELPER__' -Preset '__PRESET__' -GitRoot '__GIT__' -OutputDirectory '__OUTPUT__' -TestsRegex '^A11RunnerMissingTest-[0-9a-f]{32}$'
'@
    $nativeBody.Replace('__HELPER__', "$PSScriptRoot\test-native.ps1".Replace("'", "''")).
        Replace('__OTHER_TOOLS__', $otherTools.Replace("'", "''")).
        Replace('__PRESET__', $NativePreset.Replace("'", "''")).
        Replace('__GIT__', $GitRoot.Replace("'", "''")).
        Replace('__OUTPUT__', "$OutputDirectory\native-failure\evidence".Replace("'", "''")) |
        Set-Content -Encoding UTF8 $native
    $rejected = $false
    try {
        & "$PSScriptRoot\run-test.ps1" -Script $native -OutputDirectory "$OutputDirectory\native-failure" @options
    } catch { $rejected = $true }
    $result = Get-Content -Raw "$OutputDirectory\native-failure\result.json" | ConvertFrom-Json
    $invocation = Get-Content -Raw "$OutputDirectory\native-failure\evidence\invocation.json" | ConvertFrom-Json
    if (!$rejected -or $result.status -ne 'failed' -or $invocation.exitCode -ne 8) {
        throw 'The native runner did not propagate the actual CTest failure.'
    }
}

$timeout = Join-Path $OutputDirectory 'timeout.ps1'
$timeoutBody = @'
$command = '[Threading.ManualResetEvent]::new($false).WaitOne()'
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($command))
$child = Start-Process (Join-Path $PSHOME 'powershell.exe') -ArgumentList '-NoProfile', '-EncodedCommand', $encoded -PassThru
try {
    [ordered]@{ pid = $child.Id; startedUtc = $child.StartTime.ToUniversalTime().ToString('o') } |
        ConvertTo-Json | Set-Content -Encoding UTF8 '__CHILD__'
    $child.WaitForExit()
} finally { $child.Dispose() }
'@
$timeoutBody.Replace('__CHILD__', "$OutputDirectory\timeout\child.json".Replace("'", "''")) |
    Set-Content -Encoding UTF8 $timeout
$rejected = $false
try {
    & "$PSScriptRoot\run-test.ps1" -Script $timeout -OutputDirectory "$OutputDirectory\timeout" -TimeoutSeconds 15 @options
} catch { $rejected = $true }
if (!$rejected) { throw 'The runner accepted a timed-out process tree.' }
$record = Get-Content -Raw "$OutputDirectory\timeout\child.json" | ConvertFrom-Json
$survivor = Get-Process -Id $record.pid -ErrorAction SilentlyContinue
if ($survivor) {
    try {
        if ($survivor.StartTime.ToUniversalTime().ToString('o') -eq $record.startedUtc) {
            $cleanup = [Diagnostics.Stopwatch]::StartNew()
            if (!$survivor.WaitForExit(5000)) {
                $survivor.Kill()
                $survivor.WaitForExit()
                throw 'A descendant survived the runner timeout.'
            }
            $cleanup.Stop()
            [ordered]@{ waitTicks = $cleanup.ElapsedTicks; frequency = [Diagnostics.Stopwatch]::Frequency } |
                ConvertTo-Json | Set-Content -Encoding UTF8 "$OutputDirectory\cleanup.json"
        }
    } finally { $survivor.Dispose() }
}
Write-Output 'PASS visible success, failure propagation, and timeout process-tree cleanup'
$global:LASTEXITCODE = 0
