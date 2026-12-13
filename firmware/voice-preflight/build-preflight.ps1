[CmdletBinding()]
param(
    [ValidateSet('mfn', 'mbf')]
    [string]$Model = 'mfn',

    [string]$BuildRoot = 'E:\Develop\esp32-attendance-voice-check',

    [switch]$PrepareOnly
)

$ErrorActionPreference = 'Stop'
$BuildRoot = [IO.Path]::GetFullPath($BuildRoot)
if ($BuildRoot -notmatch '^[!-~]+$') {
    throw 'Use an ASCII build path without spaces.'
}
$firmware = Split-Path -Parent $PSScriptRoot
$baseline = Join-Path $BuildRoot 'baseline'
New-Item -ItemType Directory -Path $BuildRoot, $baseline -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'CMakeLists.txt') -Destination $BuildRoot -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'sdkconfig.voice.defaults') -Destination $BuildRoot -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'voice-playback.cmake') -Destination $BuildRoot -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'main') -Destination $BuildRoot -Recurse -Force
Copy-Item -LiteralPath (Join-Path $firmware 'main') -Destination $baseline -Recurse -Force
$defaultFiles = @('sdkconfig.defaults', 'sdkconfig.mbf') | ForEach-Object { Join-Path $firmware $_ }
Copy-Item -LiteralPath $defaultFiles -Destination $baseline -Force
Copy-Item -LiteralPath (Join-Path $firmware 'partitions.csv') -Destination $BuildRoot -Force

$manifest = (Get-Content -LiteralPath (Join-Path $firmware 'main\idf_component.yml') -Raw).TrimEnd()
$manifest += [Environment]::NewLine + '  espressif/esp-dl: "3.3.16"' + [Environment]::NewLine
Set-Content -LiteralPath (Join-Path $BuildRoot 'main\idf_component.yml') -Value $manifest -Encoding UTF8
$lockedDeps = Join-Path $PSScriptRoot 'dependencies.lock'
if (Test-Path -LiteralPath $lockedDeps -PathType Leaf) {
    Copy-Item -LiteralPath $lockedDeps -Destination $BuildRoot -Force
}

$ttsManifest = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'esp-sr-tts.json') -Raw | ConvertFrom-Json
$vendorRoot = Join-Path $BuildRoot 'esp-sr-tts'
$sourceRoot = "https://raw.githubusercontent.com/espressif/esp-sr/$($ttsManifest.commit)"
foreach ($asset in $ttsManifest.files.PSObject.Properties) {
    $assetPath = Join-Path $vendorRoot $asset.Name
    if ((Test-Path -LiteralPath $assetPath -PathType Leaf) -and
        (Get-FileHash -LiteralPath $assetPath).Hash -eq $asset.Value) {
        continue
    }
    New-Item -ItemType Directory -Path (Split-Path -Parent $assetPath) -Force | Out-Null
    $pending = "$assetPath.download"
    Invoke-WebRequest -Uri "$sourceRoot/$($asset.Name)" -OutFile $pending -TimeoutSec 60
    if ((Get-FileHash -LiteralPath $pending).Hash -ne $asset.Value) {
        throw "ESP-SR TTS checksum mismatch for $($asset.Name)."
    }
    Move-Item -LiteralPath $pending -Destination $assetPath -Force
}
if ($PrepareOnly) {
    Write-Output "Prepared $BuildRoot"
    return
}

. 'E:\Develop\ESP-IDF\Microsoft.v6.1.1.PowerShell_profile.ps1'
$env:PYTHONUTF8 = '1'
$useMbf = if ($Model -eq 'mbf') { 'ON' } else { 'OFF' }
$idfArgs = @('-B', "build-$Model", '-D', "SDKCONFIG=sdkconfig.$Model.voice.generated",
             '-D', "VOICE_PREFLIGHT_USE_MBF=$useMbf", 'build')
Push-Location -LiteralPath $BuildRoot
try {
    & python.exe "$env:IDF_PATH\tools\idf.py" @idfArgs
    if ($LASTEXITCODE -ne 0) {
        throw "ESP-IDF build failed with exit code $LASTEXITCODE."
    }
} finally {
    Pop-Location
}
