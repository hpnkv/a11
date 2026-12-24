[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Prefix,
    [string]$Components = 'boost',
    [ValidateSet('ON', 'OFF')][string]$NoDownload = 'OFF',
    [string]$ArchiveDirectory = $env:A11_ARCHIVE_CACHE,
    [ValidateSet('fcontext', 'winfib')][string]$ContextBackend = 'fcontext',
    [ValidateSet('arm64', 'x64')][string]$Architecture = 'arm64',
    [ValidateRange(1, 128)][int]$Jobs = 4
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
foreach ($component in ($Components -split '\s+')) {
    if ($component -notin @('boost', 'openssl', 'curl', 'json', 'uvw', 'nghttp2', 'nghttp3', 'ngtcp2', 'portaudio', 'whisper', 'hiredis', 'alsa', 'mimalloc')) {
        throw "Unknown Windows managed dependency: $component"
    }
}
. "$PSScriptRoot\enter_windows_toolchain.ps1" -Architecture $Architecture
$Prefix = [IO.Path]::GetFullPath($Prefix)
$work = Join-Path $Prefix '.build'
New-Item -ItemType Directory -Force $work | Out-Null
if (!$ArchiveDirectory) { $ArchiveDirectory = $work }
$ArchiveDirectory = [IO.Path]::GetFullPath($ArchiveDirectory)
New-Item -ItemType Directory -Force $ArchiveDirectory | Out-Null
$boostVersion = '1.90.0'
$hash = '49551aff3b22cbc5c5a9ed3dbc92f0e23ea50a0f7325b0d198b705e8ee3fc305'
$patchDigest = (Get-FileHash "$PSScriptRoot\patches\boost-context-windows-arm64-fcontext.patch" -Algorithm SHA256).Hash.Substring(0, 16)
$stackPatchDigest = (Get-FileHash "$PSScriptRoot\patches\boost-context-windows-stack-lifecycle.patch" -Algorithm SHA256).Hash.Substring(0, 16)
$stamp = Join-Path $Prefix ".a11-windows-boost-$boostVersion-$Architecture-msvc-$env:VCToolsVersion-md-ttas-$ContextBackend-$patchDigest-$stackPatchDigest-v6"
$hasher = [Security.Cryptography.SHA256]::Create()
try {
    $prefixKey = [BitConverter]::ToString($hasher.ComputeHash(
        [Text.Encoding]::UTF8.GetBytes($Prefix.TrimEnd('\').ToUpperInvariant()))).Replace('-', '')
} finally { $hasher.Dispose() }
# A kernel mutex coordinates builders across interactive and SSH sessions.
$lock = New-Object Threading.Mutex($false, "Global\A11-Dependencies-$prefixKey")
$ownsLock = $false
try {
    try { $ownsLock = $lock.WaitOne([TimeSpan]::FromMinutes(5)) }
    catch [Threading.AbandonedMutexException] { $ownsLock = $true }
    if (!$ownsLock) { throw "Dependency prefix remains locked: $Prefix" }
} catch {
    $lock.Dispose()
    throw
}
try {
    $archive = Join-Path $ArchiveDirectory 'boost_1_90_0.tar.bz2'
    if (!(Test-Path $stamp)) {
        if (!(Test-Path $archive)) {
            if ($NoDownload -eq 'ON') { throw "Missing offline dependency archive: $archive" }
            $partial = "$archive.partial"
            Invoke-WebRequest -UseBasicParsing "https://archives.boost.io/release/$boostVersion/source/boost_1_90_0.tar.bz2" -OutFile $partial
            Move-Item -Force $partial $archive
        }
        if ((Get-FileHash $archive -Algorithm SHA256).Hash.ToLowerInvariant() -ne $hash) {
            throw "Boost checksum mismatch: $archive"
        }
        Push-Location -LiteralPath $work
        try {
            if (!(Test-Path "$work\boost_1_90_0\bootstrap.bat")) {
                & cmake -E tar xf $archive
                if ($LASTEXITCODE -ne 0) { throw "Boost extraction failed: $LASTEXITCODE" }
            }
            # Restore patch inputs from the verified archive when updating policy.
            & cmake -E tar xf $archive -- boost_1_90_0/libs/context/build/Jamfile.v2 boost_1_90_0/libs/context/src/asm/ontop_arm64_aapcs_pe_armasm.asm boost_1_90_0/boost/context/fiber_fcontext.hpp
            if ($LASTEXITCODE -ne 0) { throw 'Boost patch input extraction failed.' }
        } finally { Pop-Location }
        if ($Architecture -eq 'arm64' -and $ContextBackend -eq 'fcontext') {
            $patch = "$PSScriptRoot\patches\boost-context-windows-arm64-fcontext.patch"
            $savedPreference = $ErrorActionPreference
            try {
                $ErrorActionPreference = 'Continue'
                & git -C "$work\boost_1_90_0" apply --check $patch 2>$null
                $canApply = $LASTEXITCODE -eq 0
                if (!$canApply) {
                    & git -C "$work\boost_1_90_0" apply --reverse --check $patch 2>$null
                    if ($LASTEXITCODE -ne 0) { throw 'Pinned ARM64 fcontext patch does not apply.' }
                } else {
                    & git -C "$work\boost_1_90_0" apply $patch
                    if ($LASTEXITCODE -ne 0) { throw 'ARM64 fcontext patch failed.' }
                }
            } finally { $ErrorActionPreference = $savedPreference }
        }
        if ($ContextBackend -eq 'fcontext') {
            $patch = "$PSScriptRoot\patches\boost-context-windows-stack-lifecycle.patch"
            $savedPreference = $ErrorActionPreference
            try {
                $ErrorActionPreference = 'Continue'
                & git -C "$work\boost_1_90_0" apply --check $patch
                if ($LASTEXITCODE) { throw 'Pinned Windows stack-lifecycle patch does not apply.' }
                & git -C "$work\boost_1_90_0" apply $patch
                if ($LASTEXITCODE) { throw 'Windows stack-lifecycle patch failed.' }
            } finally { $ErrorActionPreference = $savedPreference }
        }
        # Preserve timestamps so b2 does not spawn a copy process per header.
        & robocopy "$work\boost_1_90_0\boost" "$Prefix\include\boost-1_90\boost" /E /COPY:DAT /DCOPY:T /MT:8 /NFL /NDL /NJH /NJS /NP /R:1 /W:1
        if ($LASTEXITCODE -ge 8) { throw "Boost header copy failed: $LASTEXITCODE" }
        Push-Location "$work\boost_1_90_0"
        try {
            if (!(Test-Path '.\b2.exe')) {
                & $env:ComSpec /d /c bootstrap.bat vc143
                if ($LASTEXITCODE -ne 0) { throw "Boost bootstrap failed: $LASTEXITCODE" }
            }
            $clExe = (Get-Command cl.exe -CommandType Application | Select-Object -First 1).Source
            if (!$clExe) { throw 'cl.exe is not available in the active MSVC toolchain.' }
            $clJam = $clExe.Replace('\', '/')
            "using msvc : 14.3 : `"$clJam`" : <setup>`"`" ;" | Set-Content -Encoding ASCII -LiteralPath '.\project-config.jam'
            $boostArchitecture = if ($Architecture -eq 'arm64') { 'arm' } else { 'x86' }
            $contextFlags = @("context-impl=$ContextBackend")
            if ($Architecture -eq 'arm64') { $contextFlags += 'abi=aapcs' }
            & .\b2.exe -d0 --abbreviate-paths "-j$Jobs" toolset=msvc-14.3 "architecture=$boostArchitecture" @contextFlags address-model=64 target-os=windows binary-format=pe cxxstd=20 variant=release link=static runtime-link=shared threading=multi define=BOOST_FIBERS_SPINLOCK_TTAS --with-atomic --with-chrono --with-container --with-context --with-date_time --with-fiber --with-filesystem --with-thread "--prefix=$Prefix" install
            if ($LASTEXITCODE -ne 0) { throw "Boost build failed: $LASTEXITCODE" }
        } finally { Pop-Location }
        $licenses = Join-Path $Prefix 'share\licenses\a11'
        New-Item -ItemType Directory -Force $licenses | Out-Null
        Copy-Item "$work\boost_1_90_0\LICENSE_1_0.txt" "$licenses\boost.txt"
        $hash | Set-Content -Encoding ASCII $stamp
    }
    Write-Host "Boost $boostVersion ready in $Prefix ($Architecture, static libraries, dynamic release CRT)."
    if (($Components -split '\s+' | Where-Object { $_ -notin @('boost', 'alsa') }).Count -gt 0) {
        $vcpkgRoot = Join-Path $work 'vcpkg'
        $baseline = '97085b00efdb109e522b6a19ee6261358b3a7b31'
        $features = @()
        if ($Components -match '\b(portaudio|whisper)\b') { $features += 'audio' }
        if ($Components -match '\bhiredis\b') { $features += 'redis' }
        if ($Components -match '\bmimalloc\b') { $features += 'mimalloc' }
        $manifestHash = (Get-FileHash "$PSScriptRoot\windows\vcpkg.json" -Algorithm SHA256).Hash
        $tripletHash = (Get-FileHash "$PSScriptRoot\windows\$Architecture-windows-static-md.cmake" -Algorithm SHA256).Hash
        $adapterHash = (Get-FileHash "$PSScriptRoot\windows\nghttp2Config.cmake" -Algorithm SHA256).Hash
        $provisionerHash = (Get-FileHash $PSCommandPath -Algorithm SHA256).Hash
        $signature = "$baseline|$Architecture|$env:VCToolsVersion|$env:WindowsSDKVersion|$manifestHash|$tripletHash|$adapterHash|$provisionerHash|v1"
        $statePath = Join-Path $Prefix '.a11-windows-vcpkg-state.json'
        $state = $null
        if (Test-Path -LiteralPath $statePath) {
            try { $state = Get-Content -Raw $statePath | ConvertFrom-Json }
            catch { $state = $null }
        }
        $sameConfiguration = $state -and $state.signature -eq $signature
        if ($sameConfiguration) {
            $installFeatures = @(@($state.features) + $features | Sort-Object -Unique)
        } else { $installFeatures = $features }
        $required = @('lib\libcrypto.lib', 'lib\libssl.lib', 'lib\libcurl.lib',
            'lib\libuv.lib', 'lib\uvw.lib', 'lib\nghttp2.lib', 'include\openssl\ssl.h',
            'include\nlohmann\json.hpp', 'include\uvw.hpp',
            'share\uvw\uvwConfig.cmake', 'share\nghttp2\nghttp2Config.cmake')
        if ('audio' -in $installFeatures) { $required += 'lib\portaudio.lib' }
        if ('redis' -in $installFeatures) { $required += 'lib\hiredis.lib' }
        if ('mimalloc' -in $installFeatures) { $required += 'lib\mimalloc.lib' }
        $missing = @($required | Where-Object { !(Test-Path -LiteralPath (Join-Path $Prefix $_) -PathType Leaf) })
        $newFeatures = @($features | Where-Object { $_ -notin @($state.features) })
        if ($sameConfiguration -and !$missing.Count -and !$newFeatures.Count) {
            Write-Host "Pinned vcpkg dependencies already provisioned ($Architecture)."
        } else {
            if (!(Test-Path "$vcpkgRoot\.git")) {
                if ($NoDownload -eq 'ON') { throw 'Offline vcpkg source checkout is missing.' }
                & git clone --filter=blob:none --no-checkout https://github.com/microsoft/vcpkg.git $vcpkgRoot
                if ($LASTEXITCODE -ne 0) { throw "vcpkg clone failed: $LASTEXITCODE" }
                & git -C $vcpkgRoot checkout --detach $baseline
                if ($LASTEXITCODE -ne 0) { throw "vcpkg checkout failed: $LASTEXITCODE" }
            }
            $actual = & git -C $vcpkgRoot rev-parse HEAD
            if ($actual -ne $baseline) { throw "Unexpected vcpkg revision: $actual" }
            if (!(Test-Path "$vcpkgRoot\vcpkg.exe")) {
                if ($NoDownload -eq 'ON') { throw 'Offline vcpkg executable is missing.' }
                & "$vcpkgRoot\bootstrap-vcpkg.bat" -disableMetrics
                if ($LASTEXITCODE -ne 0) { throw "vcpkg bootstrap failed: $LASTEXITCODE" }
            }
            $triplet = "$Architecture-windows-static-md"
            $installed = Join-Path $work 'vcpkg-installed'
            $env:VCPKG_MAX_CONCURRENCY = $Jobs.ToString()
            $arguments = @('install', "--triplet=$triplet", "--x-manifest-root=$PSScriptRoot\windows", "--x-install-root=$installed", "--overlay-triplets=$PSScriptRoot\windows", '--disable-metrics')
            if ($NoDownload -eq 'ON') { $arguments += '--no-downloads' }
            foreach ($feature in $installFeatures) { $arguments += "--x-feature=$feature" }
            & "$vcpkgRoot\vcpkg.exe" @arguments
            if ($LASTEXITCODE -ne 0) { throw "vcpkg install failed: $LASTEXITCODE" }
            & robocopy "$installed\$triplet" $Prefix /E /COPY:DAT /DCOPY:T /MT:8 /NFL /NDL /NJH /NJS /NP /R:1 /W:1 /XD vcpkg
            if ($LASTEXITCODE -ge 8) { throw "Dependency install failed: $LASTEXITCODE" }
            $nghttp2 = Join-Path $Prefix 'share\nghttp2'
            New-Item -ItemType Directory -Force $nghttp2 | Out-Null
            Copy-Item "$PSScriptRoot\windows\nghttp2Config.cmake" $nghttp2
            $uvw = Join-Path $Prefix 'share\uvw\uvwConfig.cmake'
            Add-Content -Encoding ASCII $uvw @'
if(TARGET libuv::uv_a AND NOT TARGET uvw::uv_a)
  add_library(uvw::uv_a ALIAS libuv::uv_a)
endif()
'@
            $baseline | Set-Content -Encoding ASCII (Join-Path $Prefix '.a11-windows-vcpkg-baseline')
            foreach ($file in $required) {
                if (!(Test-Path -LiteralPath (Join-Path $Prefix $file) -PathType Leaf)) {
                    throw "Provisioning omitted a required dependency: $file"
                }
            }
            [ordered]@{ schema = 1; signature = $signature; features = @($installFeatures) } |
                ConvertTo-Json | Set-Content -Encoding UTF8 "$statePath.partial"
            Move-Item -Force "$statePath.partial" $statePath
        }
    }
    foreach ($quic in @(@('nghttp3', '1.20.0'), @('ngtcp2', '1.27.0'))) {
        $name, $version = $quic
        if ($Components -notmatch "\b$name\b") { continue }
        $quicStamp = Join-Path $Prefix ".a11-windows-$name-$version-$Architecture-v1"
        if (Test-Path $quicStamp) { continue }
        $quicArchive = Join-Path $ArchiveDirectory "$name-$version.tar.xz"
        if (!(Test-Path $quicArchive)) {
            if ($NoDownload -eq 'ON') { throw "Missing offline archive: $quicArchive" }
            Invoke-WebRequest -UseBasicParsing "https://github.com/ngtcp2/$name/releases/download/v$version/$name-$version.tar.xz" -OutFile "$quicArchive.partial"
            Move-Item -Force "$quicArchive.partial" $quicArchive
        }
        Push-Location -LiteralPath $work
        try {
            & cmake -E tar xf $quicArchive
            if ($LASTEXITCODE -ne 0) { throw "$name extraction failed." }
        } finally { Pop-Location }
        $quicArgs = @('-DENABLE_LIB_ONLY=ON', '-DENABLE_STATIC_LIB=ON',
            '-DENABLE_SHARED_LIB=OFF', '-DBUILD_TESTING=OFF',
            '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL',
            "-DCMAKE_INSTALL_PREFIX=$Prefix", '-DCMAKE_INSTALL_LIBDIR=lib')
        if ($name -eq 'ngtcp2') {
            $quicOpenSslRoot = $Prefix.Replace('\', '/')
            $quicArgs += @('-DENABLE_OPENSSL=ON', '-DOPENSSL_USE_STATIC_LIBS=ON',
                "-DOPENSSL_ROOT_DIR=$quicOpenSslRoot",
                "-DOPENSSL_INCLUDE_DIR=$quicOpenSslRoot/include",
                "-DOPENSSL_SSL_LIBRARY=$quicOpenSslRoot/lib/libssl.lib",
                "-DOPENSSL_CRYPTO_LIBRARY=$quicOpenSslRoot/lib/libcrypto.lib",
                "-DSSL_EAY=$quicOpenSslRoot/lib/libssl.lib",
                "-DLIB_EAY=$quicOpenSslRoot/lib/libcrypto.lib")
        }
        & cmake -S "$work\$name-$version" -B "$work\$name-build" -G Ninja @quicArgs
        if ($LASTEXITCODE -ne 0) { throw "$name configuration failed." }
        & cmake --build "$work\$name-build" --target install --parallel $Jobs
        if ($LASTEXITCODE -ne 0) { throw "$name build failed." }
        New-Item -ItemType Directory -Force "$Prefix\share\licenses\a11" | Out-Null
        Copy-Item "$work\$name-$version\COPYING" "$Prefix\share\licenses\a11\$name.txt"
        New-Item -ItemType File -Force $quicStamp | Out-Null
    }
    if ($Components -match '\bwhisper\b') {
        & "$PSScriptRoot\windows\build-whisper.ps1" -Prefix $Prefix -ArchiveDirectory $ArchiveDirectory -Architecture $Architecture -Jobs $Jobs -NoDownload $NoDownload
    }
    & cmake "-DA11_RELOCATE_PREFIX=$Prefix" -P "$PSScriptRoot\relocate_cmake_prefix.cmake"
    if ($LASTEXITCODE -ne 0) { throw 'Windows dependency metadata relocation failed.' }
} finally {
    if ($ownsLock) { $lock.ReleaseMutex() }
    $lock.Dispose()
}
