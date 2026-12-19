[CmdletBinding()]
param(
    [ValidatePattern('^[A-Za-z][A-Za-z0-9_-]{0,19}$')][string]$Name = 'A11PortTest',
    [Parameter(Mandatory = $true)][string]$StateDirectory
)

$ErrorActionPreference = 'Stop'
$description = 'A11 owned native Windows validation account'
$StateDirectory = [IO.Path]::GetFullPath($StateDirectory)
$credentialPath = Join-Path $StateDirectory 'credential.bin'
$legacyCredentialPath = Join-Path $StateDirectory 'credential.xml'
$recordPath = Join-Path $StateDirectory 'account.json'
Add-Type -AssemblyName System.Security
if (!('A11ValidationAccountRights' -as [type])) {
    Add-Type @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security.Principal;
public static class A11ValidationAccountRights {
    [StructLayout(LayoutKind.Sequential)]
    struct Attributes {
        public uint Length;
        public IntPtr RootDirectory;
        public IntPtr ObjectName;
        public uint Flags;
        public IntPtr SecurityDescriptor;
        public IntPtr SecurityQualityOfService;
    }
    [StructLayout(LayoutKind.Sequential)]
    struct Text {
        public ushort Length;
        public ushort MaximumLength;
        public IntPtr Buffer;
    }
    [DllImport("advapi32.dll")] static extern uint LsaOpenPolicy(IntPtr name, ref Attributes attributes, uint access, out IntPtr policy);
    [DllImport("advapi32.dll")] static extern uint LsaAddAccountRights(IntPtr policy, byte[] sid, Text[] rights, uint count);
    [DllImport("advapi32.dll")] static extern uint LsaClose(IntPtr policy);
    [DllImport("advapi32.dll")] static extern uint LsaNtStatusToWinError(uint status);
    static void Check(uint status) {
        if (status != 0) { throw new Win32Exception((int)LsaNtStatusToWinError(status)); }
    }
    public static void AllowBatchLogon(string accountSid) {
        var attributes = new Attributes { Length = (uint)Marshal.SizeOf(typeof(Attributes)) };
        IntPtr policy;
        Check(LsaOpenPolicy(IntPtr.Zero, ref attributes, 0x810, out policy));
        const string right = "SeBatchLogonRight";
        var text = new Text { Length = (ushort)(right.Length * 2), MaximumLength = (ushort)((right.Length + 1) * 2), Buffer = Marshal.StringToHGlobalUni(right) };
        try {
            var sid = new SecurityIdentifier(accountSid);
            var bytes = new byte[sid.BinaryLength];
            sid.GetBinaryForm(bytes, 0);
            Check(LsaAddAccountRights(policy, bytes, new[] { text }, 1));
        } finally {
            Marshal.FreeHGlobal(text.Buffer);
            LsaClose(policy);
        }
    }
}
'@
}
$existing = Get-LocalUser -Name $Name -ErrorAction SilentlyContinue
if ($existing) {
    if (!(Test-Path $recordPath) -or
        (!(Test-Path $credentialPath) -and !(Test-Path $legacyCredentialPath))) {
        throw "Account $Name exists without this validation run's ownership record."
    }
    $record = Get-Content -Raw $recordPath | ConvertFrom-Json
    if ($existing.SID.Value -ne $record.sid -or $existing.Description -ne $description) {
        throw 'The existing account does not match the validation ownership record.'
    }
    $administrators = Get-LocalGroup -SID 'S-1-5-32-544'
    if (Get-LocalGroupMember -Group $administrators | Where-Object { $_.SID -eq $existing.SID }) {
        throw 'The validation account unexpectedly belongs to Administrators.'
    }
    $users = Get-LocalGroup -SID 'S-1-5-32-545'
    if (!(Get-LocalGroupMember -Group $users | Where-Object { $_.SID -eq $existing.SID })) {
        Add-LocalGroupMember -Group $users -Member $existing
    }
    [A11ValidationAccountRights]::AllowBatchLogon($existing.SID.Value)
    if (Test-Path $credentialPath) {
        $check = [Security.Cryptography.ProtectedData]::Unprotect(
            [IO.File]::ReadAllBytes($credentialPath), $null,
            [Security.Cryptography.DataProtectionScope]::LocalMachine)
        [Array]::Clear($check, 0, $check.Length)
        Write-Output "Validation account $Name already exists ($($existing.SID.Value))."
        return
    }
}
if (!$existing -and (Test-Path $recordPath)) { throw 'A stale validation ownership record exists.' }

New-Item -ItemType Directory -Force $StateDirectory | Out-Null
$identity = [Security.Principal.WindowsIdentity]::GetCurrent().User
$acl = New-Object Security.AccessControl.DirectorySecurity
$acl.SetOwner($identity)
$acl.SetAccessRuleProtection($true, $false)
foreach ($sid in @($identity.Value, 'S-1-5-18', 'S-1-5-32-544')) {
    $principal = New-Object Security.Principal.SecurityIdentifier($sid)
    $rule = New-Object Security.AccessControl.FileSystemAccessRule(
        $principal, 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow')
    $acl.AddAccessRule($rule)
}
Set-Acl -LiteralPath $StateDirectory -AclObject $acl

$bytes = New-Object byte[] 32
$random = [Security.Cryptography.RandomNumberGenerator]::Create()
try { $random.GetBytes($bytes) } finally { $random.Dispose() }
$text = [Convert]::ToBase64String($bytes) + 'aA1!'
$password = ConvertTo-SecureString $text -AsPlainText -Force
$clear = [Text.Encoding]::UTF8.GetBytes($text)
try {
    # Machine protection survives independent SSH logons. The protected directory
    # above limits credential access to this owner, SYSTEM and Administrators.
    $protected = [Security.Cryptography.ProtectedData]::Protect(
        $clear, $null, [Security.Cryptography.DataProtectionScope]::LocalMachine)
} finally {
    [Array]::Clear($clear, 0, $clear.Length)
    [Array]::Clear($bytes, 0, $bytes.Length)
    $text = $null
}
try {
    if ($existing) {
        Set-LocalUser -SID $existing.SID -Password $password
        $account = $existing
    } else {
        $account = New-LocalUser -Name $Name -Password $password -Description $description `
            -FullName 'A11 Windows validation' -AccountExpires (Get-Date).AddDays(7)
        [ordered]@{
            name = $account.Name
            sid = $account.SID.Value
            description = $description
            created_utc = [DateTime]::UtcNow.ToString('o')
        } | ConvertTo-Json | Set-Content -Encoding UTF8 -LiteralPath $recordPath
    }
    [IO.File]::WriteAllBytes($credentialPath, $protected)
    if (Test-Path $legacyCredentialPath) { Remove-Item -LiteralPath $legacyCredentialPath }
    $users = Get-LocalGroup -SID 'S-1-5-32-545'
    if (!(Get-LocalGroupMember -Group $users | Where-Object { $_.SID -eq $account.SID })) {
        Add-LocalGroupMember -Group $users -Member $account
    }
} catch {
    if (!$account) { Remove-Item -LiteralPath $credentialPath -ErrorAction SilentlyContinue }
    throw
}
$administrators = Get-LocalGroup -SID 'S-1-5-32-544'
if (Get-LocalGroupMember -Group $administrators | Where-Object { $_.SID -eq $account.SID }) {
    throw 'The validation account unexpectedly belongs to Administrators.'
}
[A11ValidationAccountRights]::AllowBatchLogon($account.SID.Value)
Write-Output "Provisioned standard validation account $Name ($($account.SID.Value)), expiring $($account.AccountExpires)."
