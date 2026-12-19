[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$Wheel,
    [Parameter(Mandatory = $true)][string]$AccountStateDirectory,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [Parameter(Mandatory = $true)][string]$GitRoot,
    [Parameter(Mandatory = $true)][string]$Ripgrep,
    [Parameter(Mandatory = $true)][string]$AudioAssetsDirectory
)

$ErrorActionPreference = 'Stop'
$source = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$Python = (Resolve-Path -LiteralPath $Python).Path
$Wheel = (Resolve-Path -LiteralPath $Wheel).Path
$GitRoot = (Resolve-Path -LiteralPath $GitRoot).Path
$Ripgrep = (Resolve-Path -LiteralPath $Ripgrep).Path
$AudioAssetsDirectory = (Resolve-Path -LiteralPath $AudioAssetsDirectory).Path
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new wheel validation directory.' }
New-Item -ItemType Directory $OutputDirectory | Out-Null
$wheelCopy = Join-Path $OutputDirectory ([IO.Path]::GetFileName($Wheel))
Copy-Item -LiteralPath $Wheel -Destination $wheelCopy
$digest = (Get-FileHash -LiteralPath $Wheel -Algorithm SHA256).Hash
if ((Get-FileHash -LiteralPath $wheelCopy -Algorithm SHA256).Hash -ne $digest) {
    throw 'The validation artifact copy changed bytes.'
}
$account = Get-Content -Raw (Join-Path $AccountStateDirectory 'account.json') | ConvertFrom-Json
$sid = New-Object Security.Principal.SecurityIdentifier($account.sid)
$acl = Get-Acl -LiteralPath $wheelCopy
$acl.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule($sid, 'Read', 'Allow')))
Set-Acl -LiteralPath $wheelCopy -AclObject $acl
[ordered]@{ wheel = [IO.Path]::GetFileName($Wheel); sha256 = $digest.ToLowerInvariant() } |
    ConvertTo-Json | Set-Content -Encoding UTF8 "$OutputDirectory\artifact.json"
$Wheel = $wheelCopy
$tools = Join-Path $OutputDirectory 'tools'
New-Item -ItemType Directory $tools | Out-Null
$rgCopy = Join-Path $tools 'rg.exe'
Copy-Item -LiteralPath $Ripgrep -Destination $rgCopy
$acl = Get-Acl -LiteralPath $rgCopy
$acl.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule($sid, 'ReadAndExecute', 'Allow')))
Set-Acl -LiteralPath $rgCopy -AclObject $acl
$script = Join-Path $OutputDirectory 'validate.ps1'
$body = @'
$ErrorActionPreference = 'Stop'
$env:PYTHONSAFEPATH = ''
$env:PYTHONPATH = ''
$env:PIP_DISABLE_PIP_VERSION_CHECK = '1'
$env:PATH = '__TOOLS__;__GIT__\cmd;' + $env:PATH
$env:A11_GIT_ROOT = '__GIT__'
$env:A11_FIBER_WATCHDOG = '15'
$env:A11_FIBER_WATCHDOG_ABORT = '0'
Set-Location '__OUTPUT__'
function Invoke-Python([string[]]$Arguments, [string]$Name) {
    $quoted = @($Arguments | ForEach-Object { '"' + $_ + '"' })
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $process = Start-Process '__PYTHON__' -ArgumentList $quoted -NoNewWindow -PassThru `
        -RedirectStandardOutput "__OUTPUT__\$Name.log" -RedirectStandardError "__OUTPUT__\$Name.err"
    try {
        $handle = $process.Handle
        $process.WaitForExit()
        $timer.Stop()
        $peaks = [A11.Windows.ProcessResources]::ReadPeaks($handle)
        [ordered]@{
            exitCode = $process.ExitCode; wallTicks = $timer.ElapsedTicks
            frequency = [Diagnostics.Stopwatch]::Frequency
            launcherPeakWorkingSetBytes = $peaks[0]; launcherPeakCommitBytes = $peaks[1]
        } | ConvertTo-Json | Set-Content -Encoding UTF8 "__OUTPUT__\$Name.json"
        if ($process.ExitCode) { throw "Installed package step failed: $Name" }
    } finally { $process.Dispose() }
}
Invoke-Python @('-m', 'pip', 'install', '--no-index', '--no-deps', '--target', '__OUTPUT__\stage', '__WHEEL__') 'install'
$package = Join-Path '__OUTPUT__' 'relocated A11 日本語'
Move-Item -LiteralPath '__OUTPUT__\stage' -Destination $package
$env:PYTHONPATH = $package
$assetsJson = & '__SOURCE__\scripts\windows\provision-audio-test-assets.ps1' -Python '__PYTHON__' -Directory '__ASSETS__' -NoDownload ON
$assets = $assetsJson | ConvertFrom-Json
$env:A11_TEST_ASR_MODEL = $assets.model
$env:A11_TEST_ASR_WAV = $assets.wav
$env:A11_TEST_ASR_VAD_MODEL = $assets.vad_model
Invoke-Python @('-P', '__PROBE__', '--package', $package, '--source', '__SOURCE__', '--output', '__OUTPUT__') 'pytest'
'@
$replacements = @{
    '__PYTHON__' = $Python
    '__WHEEL__' = $Wheel
    '__OUTPUT__' = Join-Path $OutputDirectory 'desktop'
    '__SOURCE__' = $source
    '__PROBE__' = Join-Path $PSScriptRoot 'installed_wheel_probe.py'
    '__GIT__' = $GitRoot
    '__TOOLS__' = $tools
    '__ASSETS__' = $AudioAssetsDirectory
}
foreach ($key in $replacements.Keys) {
    $body = $body.Replace($key, $replacements[$key].Replace("'", "''"))
}
$body | Set-Content -Encoding UTF8 $script
& "$PSScriptRoot\run-test.ps1" -Script $script -OutputDirectory "$OutputDirectory\desktop" `
    -AccountStateDirectory $AccountStateDirectory -InteractiveAccount -CaptureScreen -TimeoutSeconds 300
