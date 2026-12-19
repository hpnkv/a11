[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Executable,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [string]$ComparisonExecutable = '',
    [ValidatePattern('^[a-z_]+$')][string[]]$Suites = @(),
    [ValidateRange(0.001, 1000.0)][double]$Scale = 1,
    [ValidateRange(1, 20)][int]$Trials = 3
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (!('A11.Windows.ProcessResources' -as [type])) {
    Add-Type -Path "$PSScriptRoot\native_waits.cs"
}
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new benchmark evidence directory.' }
New-Item -ItemType Directory $OutputDirectory | Out-Null
$programs = [ordered]@{ primary = (Resolve-Path -LiteralPath $Executable).Path }
if ($ComparisonExecutable) {
    $programs.comparison = (Resolve-Path -LiteralPath $ComparisonExecutable).Path
}
$binaries = [ordered]@{}
foreach ($name in $programs.Keys) {
    $path = $programs[$name]
    $binaries[$name] = [ordered]@{
        executable = $path
        sha256 = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}
$arguments = @('--scale', $Scale.ToString('R', [Globalization.CultureInfo]::InvariantCulture), '--json', 'results.json')
foreach ($suite in $Suites) { $arguments += @('--suite', $suite) }
$measurements = @()
for ($trial = 1; $trial -le $Trials; $trial++) {
    $order = @($programs.Keys)
    if ($trial % 2 -eq 0) { [Array]::Reverse($order) }
    foreach ($name in $order) {
        $directory = Join-Path $OutputDirectory "$name-$trial"
        New-Item -ItemType Directory $directory | Out-Null
        # A relative ASCII JSON filename also works from a Unicode directory.
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $process = Start-Process -FilePath $programs[$name] -ArgumentList $arguments `
            -WorkingDirectory $directory -NoNewWindow -PassThru `
            -RedirectStandardOutput "$directory\benchmark.log" -RedirectStandardError "$directory\benchmark.err"
        try {
            $handle = $process.Handle
            $process.WaitForExit()
            $timer.Stop()
            $code = $process.ExitCode
            if ($null -eq $code) { throw 'The benchmark did not report a numeric exit code.' }
            $peaks = [A11.Windows.ProcessResources]::ReadPeaks($handle)
            $measurements += [ordered]@{
                program = $name; trial = $trial; exitCode = $code
                wallTicks = $timer.ElapsedTicks; frequency = [Diagnostics.Stopwatch]::Frequency
                peakWorkingSetBytes = $peaks[0]; peakCommitBytes = $peaks[1]
            }
        } finally { $process.Dispose() }
        [ordered]@{
            binaries = $binaries; suites = $Suites; scale = $Scale
            measurements = $measurements
        } | ConvertTo-Json -Depth 8 | Set-Content -Encoding UTF8 "$OutputDirectory\invocations.json"
        if ($code) { throw "Benchmark $name trial $trial failed: $code; see $directory" }
        $results = Get-Content -Raw -LiteralPath "$directory\results.json" | ConvertFrom-Json
        if (@($results.results).Count -eq 0) { throw 'The benchmark produced no result rows.' }
        Write-Host "$name trial $trial completed ($(@($results.results).Count) rows)."
    }
}
$global:LASTEXITCODE = 0
