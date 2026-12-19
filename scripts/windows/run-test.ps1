[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Script,
    [Parameter(Mandatory = $true)][string]$OutputDirectory,
    [ValidateRange(5, 86400)][int]$TimeoutSeconds = 300,
    [switch]$Elevated,
    [switch]$CaptureScreen,
    [string]$AccountStateDirectory = '',
    [switch]$InteractiveAccount
)

$ErrorActionPreference = 'Stop'
if ($InteractiveAccount -and !$AccountStateDirectory) {
    throw 'InteractiveAccount requires an owned standard-user account.'
}
if (!('A11.Windows.ResultWaiter' -as [type])) {
    Add-Type -Path "$PSScriptRoot\native_waits.cs"
}
$Script = (Resolve-Path $Script).Path
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path (Join-Path $OutputDirectory 'result.json')) {
    throw 'Use a new output directory; existing evidence is never overwritten.'
}
New-Item -ItemType Directory -Force $OutputDirectory | Out-Null
$identity = [Security.Principal.WindowsIdentity]::GetCurrent().Name
$accountSid = ''
$credential = $null
if ($AccountStateDirectory) {
    if ($Elevated -or ($CaptureScreen -and !$InteractiveAccount)) {
        throw 'A clean-account task requires a standard token; screenshots require InteractiveAccount.'
    }
    $record = Get-Content -Raw (Join-Path $AccountStateDirectory 'account.json') | ConvertFrom-Json
    $account = Get-LocalUser -SID $record.sid
    if ($account.Description -ne 'A11 owned native Windows validation account' -or $account.Name -ne $record.name) {
        throw 'The validation account does not match its ownership record.'
    }
    $administrators = Get-LocalGroup -SID 'S-1-5-32-544'
    if (Get-LocalGroupMember -Group $administrators | Where-Object { $_.SID -eq $account.SID }) {
        throw 'The clean-account task requires a standard user.'
    }
    Add-Type -AssemblyName System.Security
    $clear = [Security.Cryptography.ProtectedData]::Unprotect(
        [IO.File]::ReadAllBytes((Join-Path $AccountStateDirectory 'credential.bin')),
        $null, [Security.Cryptography.DataProtectionScope]::LocalMachine)
    try {
        $password = ConvertTo-SecureString ([Text.Encoding]::UTF8.GetString($clear)) -AsPlainText -Force
        $credential = New-Object Management.Automation.PSCredential("$env:COMPUTERNAME\$($account.Name)", $password)
    } finally { [Array]::Clear($clear, 0, $clear.Length) }
    $identity = $credential.UserName
    $accountSid = $account.SID.Value
    $acl = Get-Acl -LiteralPath $OutputDirectory
    $rule = New-Object Security.AccessControl.FileSystemAccessRule(
        $account.SID, 'Modify', 'ContainerInherit,ObjectInherit', 'None', 'Allow')
    $acl.AddAccessRule($rule)
    Set-Acl -LiteralPath $OutputDirectory -AclObject $acl
}
$kind = if ($credential) { 'User' } else { 'Desktop' }
$taskName = "A11-$kind-" + [Guid]::NewGuid().ToString('N')
$wrapper = Join-Path $OutputDirectory 'run.ps1'
$template = @'
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$outputDirectory = '__OUTPUT__'
$result = [ordered]@{
    schema = 1
    script = '__SCRIPT__'
    user = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    userSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    userProfile = $env:USERPROFILE
    session = (Get-Process -Id $PID).SessionId
    pid = $PID
    priorityClass = (Get-Process -Id $PID).PriorityClass.ToString()
    startedUtc = [DateTime]::UtcNow.ToString('o')
    status = 'failed'
}
Start-Transcript -Path (Join-Path $outputDirectory 'transcript.txt') | Out-Null
try {
    Add-Type -Path '__NATIVE_WAITS__'
    [A11.Windows.TaskProcessTree]::ProtectCurrentProcess()
    [A11.Windows.ProcessResources]::SuppressCrashDialogs()
    if ($result.priorityClass -ne 'Normal') { throw 'Validation requires normal application process priority.' }
    $result.memoryPriority = [A11.Windows.ProcessResources]::CurrentMemoryPriority()
    if ($result.memoryPriority -ne 5) { throw 'Validation requires normal application memory priority.' }
    if (__DESKTOP__ -and $result.session -eq 0) { throw 'Desktop tests require an interactive session.' }
    if ('__ACCOUNT_SID__') {
        if ($result.userSid -ne '__ACCOUNT_SID__') { throw 'The test is running under another account.' }
        $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
        if ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
            throw 'The clean-account test has an administrator token.'
        }
    }
    $global:LASTEXITCODE = 0
    & '__SCRIPT__'
    if ($LASTEXITCODE -ne 0) { throw "Script exit code: $LASTEXITCODE" }
    $result.status = 'passed'
} catch {
    $result.error = $_.ToString()
    Write-Output ($_ | Out-String)
} finally {
    if (__SCREEN__) {
        try {
            Add-Type -AssemblyName System.Windows.Forms
            Add-Type -AssemblyName System.Drawing
            $bounds = [Windows.Forms.SystemInformation]::VirtualScreen
            $bitmap = New-Object Drawing.Bitmap($bounds.Width, $bounds.Height)
            $graphics = [Drawing.Graphics]::FromImage($bitmap)
            try {
                $graphics.CopyFromScreen($bounds.Location, [Drawing.Point]::Empty, $bounds.Size)
                $bitmap.Save((Join-Path $outputDirectory 'desktop.png'), [Drawing.Imaging.ImageFormat]::Png)
            } finally {
                $graphics.Dispose()
                $bitmap.Dispose()
            }
        } catch {
            $result.screenshotError = $_.ToString()
            $result.status = 'failed'
        }
    }
    $result.finishedUtc = [DateTime]::UtcNow.ToString('o')
    Stop-Transcript | Out-Null
    $result | ConvertTo-Json -Depth 5 | Set-Content -Encoding UTF8 (Join-Path $outputDirectory 'result.partial.json')
    Move-Item (Join-Path $outputDirectory 'result.partial.json') (Join-Path $outputDirectory 'result.json')
}
if ($result.status -ne 'passed') { exit 1 }
'@
$text = $template.Replace('__OUTPUT__', $OutputDirectory.Replace("'", "''")).Replace('__SCRIPT__', $Script.Replace("'", "''")).Replace('__SCREEN__', $(if ($CaptureScreen) { '$true' } else { '$false' })).Replace('__DESKTOP__', $(if ($credential -and !$InteractiveAccount) { '$false' } else { '$true' })).Replace('__ACCOUNT_SID__', $accountSid)
$text = $text.Replace('__NATIVE_WAITS__', (Join-Path $PSScriptRoot 'native_waits.cs').Replace("'", "''"))
$text | Set-Content -Encoding UTF8 $wrapper
$entryPoint = $wrapper
if ($InteractiveAccount) {
    $entryPoint = Join-Path $OutputDirectory 'launch-account.ps1'
    $launcher = @'
$ErrorActionPreference = 'Stop'
Add-Type -Path '__NATIVE_WAITS__', '__CLEAN_ACCOUNT__'
Add-Type -AssemblyName System.Security
$clear = [Security.Cryptography.ProtectedData]::Unprotect(
    [IO.File]::ReadAllBytes('__CREDENTIAL__'), $null,
    [Security.Cryptography.DataProtectionScope]::LocalMachine)
$password = New-Object Security.SecureString
try {
    $characters = [Text.Encoding]::UTF8.GetChars($clear)
    try {
        foreach ($character in $characters) { $password.AppendChar($character) }
    } finally { [Array]::Clear($characters, 0, $characters.Length) }
    $password.MakeReadOnly()
    $code = [A11.Windows.CleanAccount]::Run('__USER__', '__DOMAIN__',
        $password, '__POWERSHELL__', '__WRAPPER__', '__DIRECTORY__')
    exit $code
} finally {
    [Array]::Clear($clear, 0, $clear.Length)
    $password.Dispose()
}
'@
    $replacements = @{
        '__NATIVE_WAITS__' = Join-Path $PSScriptRoot 'native_waits.cs'
        '__CLEAN_ACCOUNT__' = Join-Path $PSScriptRoot 'clean_account.cs'
        '__CREDENTIAL__' = [IO.Path]::GetFullPath((Join-Path $AccountStateDirectory 'credential.bin'))
        '__USER__' = $account.Name
        '__DOMAIN__' = $env:COMPUTERNAME
        '__POWERSHELL__' = Join-Path $PSHOME 'powershell.exe'
        '__WRAPPER__' = $wrapper
        '__DIRECTORY__' = Split-Path $Script
    }
    foreach ($key in $replacements.Keys) {
        $launcher = $launcher.Replace($key, $replacements[$key].Replace("'", "''"))
    }
    $launcher | Set-Content -Encoding UTF8 $entryPoint
    $launcherAcl = New-Object Security.AccessControl.FileSecurity
    $launcherAcl.SetAccessRuleProtection($true, $false)
    $launcherAcl.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule(
        [Security.Principal.WindowsIdentity]::GetCurrent().User, 'FullControl', 'Allow')))
    Set-Acl -LiteralPath $entryPoint -AclObject $launcherAcl
}
$action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument "-NoProfile -ExecutionPolicy Bypass -File `"$entryPoint`"" -WorkingDirectory (Split-Path $Script)
$level = if ($Elevated) { 'Highest' } else { 'Limited' }
$taskIdentity = if ($InteractiveAccount) { [Security.Principal.WindowsIdentity]::GetCurrent().Name } else { $identity }
$principal = New-ScheduledTaskPrincipal -UserId $taskIdentity -LogonType Interactive -RunLevel $level
# Task Scheduler defaults to background CPU, I/O and memory priority (7).
# Interactive validation uses ordinary application priority, never a boost.
$settings = New-ScheduledTaskSettingsSet -Priority 4 -ExecutionTimeLimit (New-TimeSpan -Seconds $TimeoutSeconds) -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
if ($credential -and !$InteractiveAccount) {
    Register-ScheduledTask -TaskName $taskName -Action $action -User $identity -Password ($credential.GetNetworkCredential().Password) -RunLevel Limited -Settings $settings | Out-Null
} else {
    Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings | Out-Null
}
$waiter = $null
try {
    $waiter = New-Object A11.Windows.ResultWaiter($OutputDirectory, 'result.json')
    Start-ScheduledTask -TaskName $taskName
    $resultPath = Join-Path $OutputDirectory 'result.json'
    if (!$waiter.Wait($TimeoutSeconds * 1000)) {
        $info = Get-ScheduledTaskInfo -TaskName $taskName
        $state = (Get-ScheduledTask -TaskName $taskName).State
        if ($state -eq 'Ready' -and
            $info.LastTaskResult -notin @(0x41301, 0x41303, 0x41325)) {
            throw ('Windows task exited without a result: 0x{0:X8}; evidence: {1}' -f $info.LastTaskResult, $OutputDirectory)
        }
        throw "Windows test task timed out; evidence: $OutputDirectory"
    }
    $result = Get-Content -Raw $resultPath | ConvertFrom-Json
    $result | ConvertTo-Json -Depth 5
    if ($result.status -ne 'passed') { throw "Windows test task failed; evidence: $OutputDirectory" }
} finally {
    if ($waiter) { $waiter.Dispose() }
    Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
    if ($credential) { $credential.Password.Dispose() }
}
