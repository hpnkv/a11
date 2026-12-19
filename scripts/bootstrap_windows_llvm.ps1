[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Prefix,
    [string]$ArchiveDirectory = $env:A11_ARCHIVE_CACHE,
    [ValidateSet('ON', 'OFF')][string]$NoDownload = 'OFF'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Prefix = [IO.Path]::GetFullPath($Prefix)
$version = '21.1.8'
$hostArchitecture = if ([Environment]::GetEnvironmentVariable('PROCESSOR_ARCHITECTURE', 'Machine') -eq 'ARM64') { 'arm64' } else { 'x64' }
$target = if ($hostArchitecture -eq 'arm64') { 'aarch64' } else { 'x86_64' }
$hash = if ($hostArchitecture -eq 'arm64') {
    'f214b1226d8de005b5f691dd29d9dfea2b49e22d0de445429916173dbb626f7f'
} else {
    '749d22f565fcd5718dbed06512572d0e5353b502c03fe1f7f17ee8b8aca21a47'
}
$required = @('clang.exe', 'clang++.exe', 'clang-cl.exe', 'lld-link.exe', 'llvm-lib.exe',
    'llvm-ar.exe', 'llvm-ranlib.exe', 'llvm-objdump.exe',
    'llvm-nm.exe', 'llvm-readobj.exe', 'clang-format.exe', 'clang-tidy.exe',
    'llvm-symbolizer.exe', 'lldb.exe')
$missing = @($required | Where-Object { !(Test-Path (Join-Path $Prefix "bin\$_")) })
$installed = $false
if ($missing.Count) {
    if ((Test-Path -LiteralPath $Prefix) -and (Get-ChildItem -Force -LiteralPath $Prefix)) {
        throw "Use a new LLVM prefix; the existing directory lacks: $($missing -join ', ')"
    }
    if (!$ArchiveDirectory) { $ArchiveDirectory = Join-Path $env:LOCALAPPDATA 'a11\archives' }
    New-Item -ItemType Directory -Force $ArchiveDirectory | Out-Null
    $name = "clang+llvm-$version-$target-pc-windows-msvc.tar.xz"
    $archive = Join-Path ([IO.Path]::GetFullPath($ArchiveDirectory)) $name
    if (!(Test-Path -LiteralPath $archive)) {
        if ($NoDownload -eq 'ON') { throw "Missing offline LLVM archive: $archive" }
        & "$env:SystemRoot\System32\curl.exe" --fail --silent --show-error --location --retry 3 `
            "https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/$name" --output "$archive.partial"
        if ($LASTEXITCODE) { throw "LLVM download failed: $LASTEXITCODE" }
        Move-Item -LiteralPath "$archive.partial" -Destination $archive
    }
    if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant() -ne $hash) {
        throw 'LLVM archive checksum mismatch.'
    }
    $staging = "$Prefix.partial-" + [Guid]::NewGuid().ToString('N')
    New-Item -ItemType Directory -Force $staging | Out-Null
    try {
        $stem = $name.Substring(0, $name.Length - '.tar.xz'.Length)
        $entries = @("$stem/bin", "$stem/lib/clang", "$stem/lib/site-packages/lldb")
        # Use CMake's bundled libarchive (which links liblzma statically and
        # handles Unicode Windows paths directly) rather than Windows inbox
        # tar.exe, whose Server 2022 build lacks native .tar.xz support.
        $cmakeCmd = Get-Command cmake -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        $cmakeExe = if ($cmakeCmd) { $cmakeCmd.Source } else { $null }
        if (!$cmakeExe) {
            $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
            if (Test-Path -LiteralPath $vswhere) {
                $vsPath = & $vswhere -products '*' -latest -property installationPath
                $candidate = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
                if (Test-Path -LiteralPath $candidate) { $cmakeExe = $candidate }
            }
        }
        if (!$cmakeExe) { throw 'CMake is required to extract the pinned LLVM .tar.xz archive.' }
        Push-Location -LiteralPath $staging
        try {
            & $cmakeExe -E tar xf $archive -- @entries
            if ($LASTEXITCODE -ne 0) { throw "LLVM extraction failed: $LASTEXITCODE" }
        } finally { Pop-Location }
        $extractedRoot = Join-Path $staging $stem
        Get-ChildItem -LiteralPath (Join-Path $extractedRoot 'bin') -Filter '*.exe' |
            Where-Object { $_.Name -notin $required } |
            Remove-Item -Force -ErrorAction SilentlyContinue
        foreach ($program in $required) {
            if (!(Test-Path -LiteralPath (Join-Path $extractedRoot "bin\$program"))) {
                throw "LLVM archive does not supply $program"
            }
        }
        $license = Join-Path $PSScriptRoot 'windows\llvm-LICENSE.TXT'
        $licenseText = [IO.File]::ReadAllText($license).Replace("`r`n", "`n")
        $licenseBytes = [Text.Encoding]::UTF8.GetBytes($licenseText)
        $sha256 = [Security.Cryptography.SHA256]::Create()
        try {
            $licenseDigest = ([BitConverter]::ToString($sha256.ComputeHash($licenseBytes))).Replace('-', '').ToLowerInvariant()
        } finally {
            $sha256.Dispose()
        }
        if ($licenseDigest -ne '8d85c1057d742e597985c7d4e6320b015a9139385cff4cbae06ffc0ebe89afee') {
            throw 'The pinned LLVM 21.1.8 license changed.'
        }
        [IO.File]::WriteAllBytes((Join-Path $extractedRoot 'LICENSE.TXT'), $licenseBytes)
        if (Test-Path -LiteralPath $Prefix) { Remove-Item -LiteralPath $Prefix }
        Move-Item -LiteralPath $extractedRoot -Destination $Prefix
    } finally {
        if (Test-Path -LiteralPath $staging) { Remove-Item -LiteralPath $staging -Recurse -Force }
    }
    $installed = $true
}
foreach ($program in $required) {
    if (!(Test-Path -LiteralPath (Join-Path $Prefix "bin\$program"))) {
        throw "LLVM provisioning did not supply $program"
    }
}
# The pinned LLDB binary imports python311.dll on ARM64 and python310.dll on
# x64 (matching upstream LLVM 21.1.8 Windows release builds). Its private
# debugger runtime follows the LLVM host architecture; it does not select A11's
# wheel Python.
$pythonVersion = if ($hostArchitecture -eq 'arm64') { '3.11.9' } else { '3.10.11' }
$pythonTag = if ($hostArchitecture -eq 'arm64') { 'python311' } else { 'python310' }
$pythonArchitecture = if ($hostArchitecture -eq 'arm64') { 'arm64' } else { 'amd64' }
$pythonHash = if ($hostArchitecture -eq 'arm64') {
    '1a6dae49d15320270a7141f93b574ff7686a7a526efa65e63ddbebf9b409929a'
} else {
    '608619f8619075629c9c69f361352a0da6ed7e62f83a0e19c63e0ea32eb7629d'
}
$pythonRoot = Join-Path $Prefix 'python'
if (!(Test-Path -LiteralPath "$pythonRoot\$pythonTag.dll")) {
    if (Test-Path -LiteralPath $pythonRoot) { throw 'The private LLDB Python directory is incomplete.' }
    if (!$ArchiveDirectory) { $ArchiveDirectory = Join-Path $env:LOCALAPPDATA 'a11\archives' }
    New-Item -ItemType Directory -Force $ArchiveDirectory | Out-Null
    $pythonName = "python-$pythonVersion-embed-$pythonArchitecture.zip"
    $pythonArchive = Join-Path ([IO.Path]::GetFullPath($ArchiveDirectory)) $pythonName
    if (!(Test-Path -LiteralPath $pythonArchive)) {
        if ($NoDownload -eq 'ON') { throw "Missing offline LLDB Python archive: $pythonArchive" }
        & "$env:SystemRoot\System32\curl.exe" --fail --silent --show-error --location --retry 3 `
            "https://www.python.org/ftp/python/$pythonVersion/$pythonName" --output "$pythonArchive.partial"
        if ($LASTEXITCODE) { throw "LLDB Python download failed: $LASTEXITCODE" }
        Move-Item -LiteralPath "$pythonArchive.partial" -Destination $pythonArchive
    }
    if ((Get-FileHash -LiteralPath $pythonArchive -Algorithm SHA256).Hash.ToLowerInvariant() -ne $pythonHash) {
        throw 'LLDB Python archive checksum mismatch.'
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $pythonStaging = "$pythonRoot.partial-" + [Guid]::NewGuid().ToString('N')
    try {
        [IO.Compression.ZipFile]::ExtractToDirectory($pythonArchive, $pythonStaging)
        @("$pythonTag.zip", '.', '..\lib\site-packages') |
            Set-Content -Encoding ASCII -LiteralPath "$pythonStaging\$pythonTag._pth"
        Move-Item -LiteralPath $pythonStaging -Destination $pythonRoot
    } finally {
        if (Test-Path -LiteralPath $pythonStaging) { Remove-Item -LiteralPath $pythonStaging -Recurse -Force }
    }
}
$pythonDll = Join-Path $Prefix "bin\$pythonTag.dll"
$privatePythonHash = (Get-FileHash -LiteralPath "$pythonRoot\$pythonTag.dll" -Algorithm SHA256).Hash
if (Test-Path -LiteralPath $pythonDll) {
    if ((Get-FileHash -LiteralPath $pythonDll -Algorithm SHA256).Hash -ne $privatePythonHash) {
        throw "The LLVM directory contains a different $pythonTag.dll."
    }
} else {
    Copy-Item -LiteralPath "$pythonRoot\$pythonTag.dll" -Destination $pythonDll
}
# Resolve LLDB's matching Python DLL beside liblldb without putting a second
# python.exe on PATH or letting a cross-target Python DLL win loader search.
@("..\python\$pythonTag.zip", '..\python', '..\lib\site-packages') |
    Set-Content -Encoding ASCII -LiteralPath "$Prefix\bin\$pythonTag._pth"
$env:PATH = "$Prefix\bin;$env:PATH"
& "$Prefix\bin\lldb.exe" --version
if ($LASTEXITCODE) {
    $lldbCode = $LASTEXITCODE
    $lldbHex = [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$lldbCode), 0)
    Write-Host ("LLDB exit code: $lldbCode (0x{0:X8})" -f $lldbHex)
    if (Test-Path -LiteralPath "$Prefix\bin\llvm-readobj.exe") {
        foreach ($bin in @("$Prefix\bin\lldb.exe", "$Prefix\bin\liblldb.dll")) {
            if (Test-Path -LiteralPath $bin) {
                Write-Host "=== COFF imports: $bin ==="
                & "$Prefix\bin\llvm-readobj.exe" --coff-imports $bin | Select-String -Pattern '^\s*Name:'
            }
        }
    }
    throw "The pinned LLDB runtime did not start (exit $lldbCode)."
}
$actual = & "$Prefix\bin\clang.exe" --version
if ($LASTEXITCODE -or ($actual -join "`n") -notmatch 'clang version 21\.1\.8(?:\s|$)') {
    throw "Expected LLVM $version; received $actual"
}
if (($actual -join "`n") -notmatch "Target: $target-pc-windows-msvc") {
    throw 'LLVM does not match the native host architecture.'
}
$binaries = [ordered]@{}
foreach ($program in $required) {
    $binaries[$program] = (Get-FileHash -LiteralPath (Join-Path $Prefix "bin\$program") -Algorithm SHA256).Hash.ToLowerInvariant()
}
[ordered]@{
    version = $version; architecture = $hostArchitecture
    installedThisRunFromVerifiedArchive = $installed
    expectedArchiveSha256 = $hash; binarySha256 = $binaries
    lldbPythonVersion = $pythonVersion; lldbPythonArchiveSha256 = $pythonHash
    lldbPythonDllSha256 = (Get-FileHash -LiteralPath "$pythonRoot\$pythonTag.dll" -Algorithm SHA256).Hash.ToLowerInvariant()
    clang = ($actual -join "`n")
} | ConvertTo-Json | Set-Content -Encoding UTF8 (Join-Path $Prefix '.a11-llvm.json')
$env:A11_LLVM_ROOT = $Prefix
Write-Host "LLVM $version ready in $Prefix (host $hostArchitecture)."
