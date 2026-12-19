[CmdletBinding()]
param([Parameter(Mandatory = $true)][string]$OutputDirectory)

$ErrorActionPreference = 'Stop'
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new test output directory.' }
New-Item -ItemType Directory $OutputDirectory | Out-Null

# Run callbacks and publishers on native threads, as the scheduled-task runner
# does. Cover publication on both sides of entering the wait and reusing a
# waiter after a deadline, without timing-based readiness assumptions.
$checks = @'
public static class A11NotificationChecks {
    public static void Run(string root) {
        for (int iteration = 0; iteration < 64; ++iteration) {
            string directory = Path.Combine(root, iteration.ToString());
            Directory.CreateDirectory(directory);
            string partial = Path.Combine(directory, "result.partial.json");
            string result = Path.Combine(directory, "result.json");
            using (A11.Windows.ResultWaiter waiter = new A11.Windows.ResultWaiter(directory, "result.json")) {
                File.WriteAllText(partial, "{\"status\":\"passed\"}");
                if (iteration % 2 == 0) {
                    File.Move(partial, result);
                    if (!waiter.Wait(0)) throw new Exception("Lost early publication");
                } else {
                    if (waiter.Wait(1)) throw new Exception("Reported unpublished result");
                    Exception failure = null;
                    Thread producer = new Thread(delegate() {
                        try { File.Move(partial, result); }
                        catch (Exception error) { failure = error; }
                    });
                    producer.Start();
                    bool published = waiter.Wait(5000);
                    producer.Join();
                    if (failure != null) throw failure;
                    if (!published) throw new Exception("Lost concurrent publication");
                }
                if (File.ReadAllText(result) != "{\"status\":\"passed\"}") {
                    throw new Exception("Observed incomplete publication");
                }
            }
        }
    }
}
'@
Add-Type -TypeDefinition ((Get-Content -Raw "$PSScriptRoot\native_waits.cs") + $checks)
[A11NotificationChecks]::Run($OutputDirectory)

$process = Start-Process $env:ComSpec -ArgumentList '/d /c exit 0' -PassThru -WindowStyle Hidden
try {
    $handle = $process.Handle
    $process.WaitForExit()
    $peaks = [A11.Windows.ProcessResources]::ReadPeaks($handle)
    if ($process.ExitCode -ne 0 -or $peaks[0] -eq 0 -or $peaks[1] -eq 0) {
        throw 'Process exit/resource accounting failed.'
    }
    [ordered]@{ peakWorkingSetBytes = $peaks[0]; peakCommitBytes = $peaks[1] } | ConvertTo-Json
} finally { $process.Dispose() }
Write-Output 'PASS atomic result notifications, early publication, deadlines, and kernel peak counters after exit'
