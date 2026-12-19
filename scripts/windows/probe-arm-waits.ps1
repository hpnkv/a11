[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Executable,
    [Parameter(Mandatory = $true)][string]$EvidenceDirectory
)
$ErrorActionPreference = 'Stop'
$Executable = (Resolve-Path -LiteralPath $Executable).Path
$EvidenceDirectory = [IO.Path]::GetFullPath($EvidenceDirectory)
if (Test-Path -LiteralPath $EvidenceDirectory) { throw 'Use a new evidence directory.' }
New-Item -ItemType Directory $EvidenceDirectory | Out-Null
$output = Join-Path $EvidenceDirectory 'probe.txt'
$errors = Join-Path $EvidenceDirectory 'probe.err'
$process = Start-Process $Executable -PassThru -RedirectStandardOutput $output -RedirectStandardError $errors
try {
    $nativeHandle = $process.Handle
    if (!$process.WaitForExit(5000)) {
        $process.Kill()
        $process.WaitForExit()
        throw "Instruction probe exceeded its external five-second deadline: $output"
    }
    $process.WaitForExit()
    Get-Content -LiteralPath $output
    if ($process.ExitCode -ne 0) { throw "Instruction probe process exit: $($process.ExitCode)" }
} finally { $process.Dispose() }
