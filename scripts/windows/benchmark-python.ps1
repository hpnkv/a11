[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [string]$PackageDirectory = '',
    [ValidatePattern('^[a-z_]+$')][string[]]$Suites = @(),
    [string]$Peer = '',
    [ValidateRange(0.001, 1000.0)][double]$Scale = 1,
    [ValidateRange(1, 20)][int]$Trials = 1
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$Python = (Resolve-Path -LiteralPath $Python).Path
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new Python benchmark directory.' }
New-Item -ItemType Directory $OutputDirectory | Out-Null
if (!('A11.Windows.ProcessResources' -as [type])) { Add-Type -Path "$PSScriptRoot\native_waits.cs" }
$savedPath = $env:PYTHONPATH
$savedSafePath = $env:PYTHONSAFEPATH
$savedPeer = $env:A11_BENCH_PEER
try {
    $env:PYTHONSAFEPATH = '1'
    $env:PYTHONPATH = $source
    if ($PackageDirectory) {
        $PackageDirectory = (Resolve-Path -LiteralPath $PackageDirectory).Path
        $env:PYTHONPATH = "$PackageDirectory;$source"
    }
    $env:A11_BENCH_PEER = $Peer
    $probe = 'import json,sys,a11._native;print(json.dumps(dict(python=sys.executable,native=a11._native.__file__)))'
    $identity = & $Python -P -c $probe | ConvertFrom-Json
    if ($LASTEXITCODE) { throw 'Cannot identify the benchmark runtime.' }
    if ($PackageDirectory -and ![IO.Path]::GetFullPath($identity.native).StartsWith(
        $PackageDirectory.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw 'The benchmark imported a native extension outside the installed package.'
    }
    $nativeHash = (Get-FileHash -LiteralPath $identity.native -Algorithm SHA256).Hash.ToLowerInvariant()
    $measurements = @()
    for ($trial = 1; $trial -le $Trials; $trial++) {
        $directory = Join-Path $OutputDirectory "trial-$trial"
        New-Item -ItemType Directory $directory | Out-Null
        $arguments = @('-P', '-u', '-m', 'bench', '--scale',
            $Scale.ToString('R', [Globalization.CultureInfo]::InvariantCulture),
            '--json', 'results.json')
        foreach ($suite in $Suites) { $arguments += @('--suite', $suite) }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $process = Start-Process $Python -ArgumentList $arguments -WorkingDirectory $directory `
            -NoNewWindow -PassThru -RedirectStandardOutput "$directory\benchmark.log" `
            -RedirectStandardError "$directory\benchmark.err"
        try {
            $handle = $process.Handle
            if ($handle -eq [IntPtr]::Zero) { throw 'Python has no process handle.' }
            $process.WaitForExit()
            $timer.Stop()
            $code = $process.ExitCode
            if ($null -eq $code) { throw 'Python did not report a numeric exit code.' }
            $peaks = [A11.Windows.ProcessResources]::ReadPeaks($handle)
        } finally { $process.Dispose() }
        $log = Get-Content -LiteralPath "$directory\benchmark.log"
        $failures = @($log | Where-Object { $_ -match '^\s*(FAIL |HUNG |LOST |PARTIAL |SUITE TIMEOUT )' } | ForEach-Object { [string]$_ })
        $skips = @($log | Where-Object { $_ -match '^\s*skip ' } | ForEach-Object { [string]$_ })
        $rows = 0
        if (Test-Path -LiteralPath "$directory\results.json") {
            $results = Get-Content -Raw -LiteralPath "$directory\results.json" | ConvertFrom-Json
            $rows = @($results.results).Count
        }
        $measurements += [ordered]@{
            trial = $trial; exitCode = $code; rows = $rows
            wallTicks = $timer.ElapsedTicks; frequency = [Diagnostics.Stopwatch]::Frequency
            launcherPeakWorkingSetBytes = $peaks[0]; launcherPeakCommitBytes = $peaks[1]
            failures = $failures; skips = $skips
        }
        [ordered]@{
            python = $identity.python; nativeExtension = $identity.native; nativeSha256 = $nativeHash
            installedPackage = $PackageDirectory; suites = $Suites; scale = $Scale; peer = $Peer
            measurements = $measurements
        } | ConvertTo-Json -Depth 8 | Set-Content -Encoding UTF8 "$OutputDirectory\invocations.json"
        if ($code -or $failures.Count -or !$rows) { throw "Python benchmark trial $trial failed; see $directory" }
        Write-Host "Python benchmark trial $trial completed ($rows rows, $($skips.Count) skips)."
    }
} finally {
    $env:PYTHONPATH = $savedPath
    $env:PYTHONSAFEPATH = $savedSafePath
    $env:A11_BENCH_PEER = $savedPeer
}
$global:LASTEXITCODE = 0
