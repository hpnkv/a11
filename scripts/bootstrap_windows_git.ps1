[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Prefix,
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [string]$ArchiveDirectory = $env:A11_ARCHIVE_CACHE,
    [ValidateSet('ON', 'OFF')][string]$NoDownload = 'OFF'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
# This release contains the upstream MSYS AppContainer and ASLR fixes. Older
# winget-stable Git builds cannot initialize Bash inside native confinement.
$version = '2.98.0-rc0'
$target = if ($Architecture -eq 'arm64') { 'arm64' } else { '64-bit' }
$hash = if ($Architecture -eq 'arm64') {
    '9322a267d121d855433e1031a5194afcf327f77cadf53a8faf85ccd5b9e80971'
} else {
    'fc8b99722345eb6919713b455cd9054776f173f58c1304775f50936bb119cd99'
}
$Prefix = [IO.Path]::GetFullPath($Prefix)
$stamp = Join-Path $Prefix '.a11-git.json'
if (Test-Path $stamp) {
    $record = Get-Content -Raw $stamp | ConvertFrom-Json
    if ($record.sha256 -ne $hash -or $record.architecture -ne $Architecture) {
        throw 'Use a separate prefix for each pinned Git version and architecture.'
    }
} else {
    if ((Test-Path $Prefix) -and (Get-ChildItem -Force $Prefix)) {
        throw 'Refusing to overwrite an existing Git installation.'
    }
    if (!$ArchiveDirectory) { $ArchiveDirectory = Join-Path $env:LOCALAPPDATA 'a11\archives' }
    New-Item -ItemType Directory -Force $ArchiveDirectory | Out-Null
    $name = "PortableGit-$version-$target.7z.exe"
    $archive = Join-Path ([IO.Path]::GetFullPath($ArchiveDirectory)) $name
    if (!(Test-Path $archive)) {
        if ($NoDownload -eq 'ON') { throw "Missing offline Git archive: $archive" }
        Invoke-WebRequest -UseBasicParsing "https://github.com/git-for-windows/git/releases/download/v$version.windows.1/$name" -OutFile "$archive.partial"
        Move-Item -LiteralPath "$archive.partial" -Destination $archive
    }
    if ((Get-FileHash $archive -Algorithm SHA256).Hash.ToLowerInvariant() -ne $hash) {
        throw 'Portable Git checksum mismatch.'
    }
    $staging = "$Prefix.partial-" + [Guid]::NewGuid().ToString('N')
    try {
        # The self-extractor is a GUI executable; PowerShell's call operator
        # need not wait for it or set LASTEXITCODE.
        $extracted = Start-Process -FilePath $archive -ArgumentList @('-y', "-o`"$staging`"") -Wait -PassThru
        if ($extracted.ExitCode -ne 0) { throw "Portable Git extraction failed: $($extracted.ExitCode)" }
        if (!(Test-Path "$staging\cmd\git.exe") -or !(Test-Path "$staging\usr\bin\bash.exe")) {
            throw 'Portable Git archive has an unexpected layout.'
        }
        if (Test-Path $Prefix) { Remove-Item -LiteralPath $Prefix }
        Move-Item -LiteralPath $staging -Destination $Prefix
    } finally {
        if (Test-Path $staging) { Remove-Item -LiteralPath $staging -Recurse -Force }
    }
    [ordered]@{ version = $version; architecture = $Architecture; sha256 = $hash } |
        ConvertTo-Json | Set-Content -Encoding UTF8 -LiteralPath $stamp
}
& "$Prefix\cmd\git.exe" --version
if ($LASTEXITCODE -ne 0) { throw 'Provisioned Git did not start.' }
if (!(Test-Path "$Prefix\usr\bin\bash.exe")) { throw 'Provisioned Git has no Bash runtime.' }
$env:A11_GIT_ROOT = $Prefix
$env:PATH = "$Prefix\cmd;$env:PATH"
