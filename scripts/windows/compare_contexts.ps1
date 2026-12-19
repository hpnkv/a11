[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$EvidenceDirectory,
    [ValidateRange(1, 10)][int]$Trials = 3
)
$ErrorActionPreference = 'Stop'
if (!('A11.Windows.ProcessResources' -as [type])) {
    Add-Type -Path "$PSScriptRoot\native_waits.cs"
}
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$EvidenceDirectory = [IO.Path]::GetFullPath($EvidenceDirectory)
New-Item -ItemType Directory -Force $EvidenceDirectory | Out-Null
. "$source\scripts\enter_windows_toolchain.ps1" -Architecture arm64
if (!$env:A11_DEPS_PREFIX) { throw 'Set A11_DEPS_PREFIX to the ARM64 dependency prefix.' }
$results = @()
Push-Location $source
try {
    foreach ($backend in @('fcontext', 'winfib')) {
        $preset = if ($backend -eq 'fcontext') { 'windows-arm64-fibers-release' } else { 'windows-arm64-winfib-release' }
        $log = Join-Path $EvidenceDirectory "$backend-build.log"
        & $env:ComSpec /d /c "cmake --preset $preset > `"$log`" 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "Configure failed: $log" }
        & $env:ComSpec /d /c "cmake --build --preset $preset --target all fiber_introspect_bench fiber_context_bench >> `"$log`" 2>&1"
        if ($LASTEXITCODE -ne 0) { throw "Build failed: $log" }
        $testLog = Join-Path $EvidenceDirectory "$backend-tests.log"
        $junit = Join-Path $EvidenceDirectory "$backend-junit.xml"
        & $env:ComSpec /d /c "ctest --preset $preset --test-output-size-passed 1048576 --output-junit `"$junit`" > `"$testLog`" 2>&1"
        $testExit = $LASTEXITCODE
        $executable = Join-Path $source "cmake-build-$preset\cpp\thread\fiber_introspect_bench.exe"
        foreach ($trial in 1..$Trials) {
            $stdout = Join-Path $EvidenceDirectory "$backend-bench-$trial.txt"
            $stderr = Join-Path $EvidenceDirectory "$backend-bench-$trial.err"
            $timer = [Diagnostics.Stopwatch]::StartNew()
            $process = Start-Process $executable -PassThru -RedirectStandardOutput $stdout -RedirectStandardError $stderr
            try {
                # Retain the native handle through process exit and accounting.
                $nativeHandle = $process.Handle
                $process.WaitForExit()
                $timer.Stop()
                $peaks = [A11.Windows.ProcessResources]::ReadPeaks($nativeHandle)
                $results += [ordered]@{
                    backend = $backend; trial = $trial; testExit = $testExit
                    exitCode = $process.ExitCode; wallMilliseconds = $timer.Elapsed.TotalMilliseconds
                    peakWorkingSetBytes = $peaks[0]; peakCommitBytes = $peaks[1]
                    stdout = $stdout; stderr = $stderr
                }
                $results | ConvertTo-Json -Depth 5 | Set-Content -Encoding UTF8 (Join-Path $EvidenceDirectory 'results.json')
                if ($process.ExitCode -ne 0) { throw "Benchmark failed: $stderr" }
            } finally { $process.Dispose() }
        }
        $rawExecutable = Join-Path $source "cmake-build-$preset\cpp\thread\fiber_context_bench.exe"
        & $rawExecutable | Set-Content -Encoding UTF8 (Join-Path $EvidenceDirectory "$backend-raw.txt")
        if ($LASTEXITCODE -ne 0) { throw "Raw context benchmark failed: $backend" }
        if ($testExit -ne 0) { throw "Backend tests failed: $testLog" }
    }
} finally { Pop-Location }
