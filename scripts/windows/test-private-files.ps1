[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$AccountStateDirectory,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [string]$PackageRoot = ''
)

$ErrorActionPreference = 'Stop'
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new privacy-test output directory.' }
$record = Get-Content -Raw (Join-Path $AccountStateDirectory 'account.json') | ConvertFrom-Json
$principal = New-Object Security.Principal.SecurityIdentifier($record.sid)
New-Item -ItemType Directory $OutputDirectory | Out-Null
$acl = Get-Acl -LiteralPath $OutputDirectory
$acl.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule(
    $principal, 'ReadAndExecute', 'ContainerInherit,ObjectInherit', 'None', 'Allow')))
Set-Acl -LiteralPath $OutputDirectory -AclObject $acl
$clientDirectory = Join-Path $OutputDirectory 'client'
New-Item -ItemType Directory $clientDirectory | Out-Null
$clientAcl = Get-Acl -LiteralPath $clientDirectory
$clientAcl.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule(
    $principal, 'Modify', 'ContainerInherit,ObjectInherit', 'None', 'Allow')))
Set-Acl -LiteralPath $clientDirectory -AclObject $clientAcl
$probe = Join-Path $PSScriptRoot 'private_file_probe.py'
if ($PackageRoot) { $env:PYTHONPATH = [IO.Path]::GetFullPath($PackageRoot) }
& $Python $probe owner $OutputDirectory
if ($LASTEXITCODE -ne 0) { throw 'Owner private-file setup failed.' }
$script = Join-Path $OutputDirectory 'client.ps1'
@'
$ErrorActionPreference = 'Stop'
if ('__PACKAGE__') { $env:PYTHONPATH = '__PACKAGE__' }
& '__PYTHON__' '__PROBE__' client '__OUTPUT__'
if ($LASTEXITCODE -ne 0) { throw 'Standard-user private-file check failed.' }
'@.Replace('__PACKAGE__', $PackageRoot.Replace("'", "''")).Replace('__PYTHON__', $Python.Replace("'", "''")).Replace('__PROBE__', $probe.Replace("'", "''")).Replace('__OUTPUT__', $OutputDirectory.Replace("'", "''")) | Set-Content -Encoding UTF8 -LiteralPath $script
& "$PSScriptRoot\run-test.ps1" -Script $script -OutputDirectory "$OutputDirectory\run" -AccountStateDirectory $AccountStateDirectory -TimeoutSeconds 60
& $Python $probe verify $OutputDirectory
if ($LASTEXITCODE -ne 0) { throw 'Cross-account private-file verification failed.' }
Get-Content -Raw (Join-Path $clientDirectory 'result.json')
Write-Output 'PASS standard-user identity, shared-directory public control, and private files in both directions'
