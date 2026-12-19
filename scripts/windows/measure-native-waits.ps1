[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Executable,
    [Parameter(Mandatory = $true)][string]$EvidenceDirectory,
    [ValidateRange(1, 10)][int]$Trials = 3,
    [switch]$Trace
)
$ErrorActionPreference = 'Stop'
$Executable = (Resolve-Path -LiteralPath $Executable).Path
$EvidenceDirectory = [IO.Path]::GetFullPath($EvidenceDirectory)
if (Test-Path -LiteralPath $EvidenceDirectory) { throw 'Use a new evidence directory.' }
New-Item -ItemType Directory $EvidenceDirectory | Out-Null
$traceInstance = 'A11NativeWaits-' + [Guid]::NewGuid().ToString('N')
$recording = $false
$policies = @(
    @{ name = 'default'; arguments = @('--request_timer_resolution=false', '--honor_timer_resolution=false') },
    @{ name = 'period'; arguments = @('--request_timer_resolution=true', '--honor_timer_resolution=false') },
    @{ name = 'honor'; arguments = @('--request_timer_resolution=false', '--honor_timer_resolution=true') },
    @{ name = 'period-honor'; arguments = @('--request_timer_resolution=true', '--honor_timer_resolution=true') }
)
try {
    if ($Trace) {
        $profile = Join-Path $PSScriptRoot 'native-waits.wprp'
        & wpr.exe -start "${profile}!A11NativeWaits" -filemode -instancename $traceInstance
        if ($LASTEXITCODE -ne 0) { throw 'Start owned ETW recording failed.' }
        $recording = $true
        $traceInstance | Set-Content (Join-Path $EvidenceDirectory 'trace-instance.txt')
    }
    foreach ($trial in 1..$Trials) {
        # Reverse order on alternate trials to expose order-dependent effects.
        $order = if ($trial % 2) { 0..3 } else { 3..0 }
        foreach ($index in $order) {
            $policy = $policies[$index]
            $stem = Join-Path $EvidenceDirectory "$($policy.name)-$trial"
            $process = Start-Process -FilePath $Executable -ArgumentList $policy.arguments -PassThru -RedirectStandardOutput "$stem.jsonl" -RedirectStandardError "$stem.err"
            try {
                # Retain the kernel process handle for exit status after waiting.
                $nativeHandle = $process.Handle
                if (!$process.WaitForExit(30000)) {
                    $process.Kill()
                    $process.WaitForExit()
                    throw "Native wait benchmark exceeded 30 seconds: $stem"
                }
                # Complete redirected output delivery after the timed exit wait.
                $process.WaitForExit()
                if ($process.ExitCode -ne 0) { throw "Native wait benchmark failed: $stem.err" }
            } finally { $process.Dispose() }
            Write-Output "Completed $($policy.name), trial $trial"
        }
    }
} finally {
    if ($recording) {
        & wpr.exe -stop (Join-Path $EvidenceDirectory 'native-waits.etl') -instancename $traceInstance
        if ($LASTEXITCODE -ne 0) { throw "Stop owned ETW recording failed: $traceInstance" }
    }
}
