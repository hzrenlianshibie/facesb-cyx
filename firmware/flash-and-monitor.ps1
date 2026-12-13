[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('^COM[1-9][0-9]*$')]
    [string]$Port,

    [ValidateSet('mfn', 'mbf')]
    [string]$Model = 'mfn',

    [ValidateSet(115200, 460800)]
    [int]$FlashBaud = 460800,

    [switch]$MonitorOnly
)

$ErrorActionPreference = 'Stop'
$idfPython = 'E:\Develop\ESP-IDF\tools\python\v6.1.1\venv\Scripts\python.exe'
if (-not (Test-Path -LiteralPath $idfPython -PathType Leaf)) {
    throw 'The ESP-IDF 6.1.1 Python environment was not found at the expected installation path.'
}

$availablePorts = [System.IO.Ports.SerialPort]::GetPortNames()
if ($Port -notin $availablePorts) {
    throw "Serial port $Port is unavailable. Detected ports are $($availablePorts -join ', ')."
}

if (-not $MonitorOnly) {
    $releaseDirectory = Join-Path $PSScriptRoot "release\$($Model.ToLowerInvariant())"
    if (-not (Test-Path -LiteralPath (Join-Path $releaseDirectory 'flash_args') -PathType Leaf)) {
        throw "Firmware files are missing for model $Model."
    }
    Push-Location -LiteralPath $releaseDirectory
    try {
        & $idfPython -m esptool --chip esp32s3 --port $Port --baud $FlashBaud write-flash '@flash_args'
        if ($LASTEXITCODE -ne 0) {
            throw "Flashing failed with exit code $LASTEXITCODE."
        }
    } finally {
        Pop-Location
    }
}

Push-Location -LiteralPath $PSScriptRoot
try {
    $monitorArgs = @('--target', 'esp32s3', '--port', $Port, '--baud', '115200', '--eol', 'cr',
                     '--no-reset', '--disable-address-decoding', '--save-log')
    & $idfPython -m esp_idf_monitor @monitorArgs
} finally {
    Pop-Location
}
