[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$Directory,
    [ValidateSet('ON', 'OFF')][string]$NoDownload = 'OFF'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Directory = [IO.Path]::GetFullPath($Directory)
New-Item -ItemType Directory -Force $Directory | Out-Null
# Use the installed native catalogue for the model URL, filename and digest.
$lookup = @'
import json
from a11 import _native
def describe(model):
    return {'filename': model.filename, 'url': model.url, 'sha1': model.sha1}
print(json.dumps({'asr': describe(_native.lookup_asr_model('tiny.en')), 'vad': describe(_native.lookup_vad_model('silero-v5.1.2'))}))
'@
$modelJson = & $Python -c $lookup
if ($LASTEXITCODE -ne 0) { throw 'The Python environment has no native audio model catalogue.' }
$catalogue = $modelJson | ConvertFrom-Json
$model = $catalogue.asr
$vad = $catalogue.vad

function Get-VerifiedAsset([string]$Name, [string]$Uri, [string]$Algorithm, [string]$Digest) {
    $path = Join-Path $Directory $Name
    if (Test-Path -LiteralPath $path) {
        if ((Get-FileHash -LiteralPath $path -Algorithm $Algorithm).Hash.ToLowerInvariant() -ne $Digest) {
            throw "Audio fixture checksum mismatch: $path"
        }
        return $path
    }
    if ($NoDownload -eq 'ON') { throw "Missing offline audio fixture: $path" }
    $partial = "$path.partial-$PID"
    try {
        Invoke-WebRequest -UseBasicParsing $Uri -OutFile $partial
        if ((Get-FileHash -LiteralPath $partial -Algorithm $Algorithm).Hash.ToLowerInvariant() -ne $Digest) {
            throw "Downloaded audio fixture checksum mismatch: $Name"
        }
        Move-Item -LiteralPath $partial -Destination $path
    } finally {
        if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial }
    }
    return $path
}

$modelPath = Get-VerifiedAsset $model.filename $model.url 'SHA1' $model.sha1
$vadPath = Get-VerifiedAsset $vad.filename $vad.url 'SHA1' $vad.sha1
$sampleDigest = '59dfb9a4acb36fe2a2affc14bacbee2920ff435cb13cc314a08c13f66ba7860e'
$sampleUrl = 'https://raw.githubusercontent.com/ggml-org/whisper.cpp/v1.9.2/samples/jfk.wav'
$samplePath = Get-VerifiedAsset 'jfk.wav' $sampleUrl 'SHA256' $sampleDigest
[ordered]@{
    schema = 1
    model = $modelPath
    wav = $samplePath
    vad_model = $vadPath
    model_sha1 = $model.sha1
    wav_sha256 = $sampleDigest
    vad_sha1 = $vad.sha1
} | ConvertTo-Json
