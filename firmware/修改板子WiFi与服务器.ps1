[CmdletBinding()]
param(
    [string]$Port = '',
    [string]$Ssid = '',
    [string]$Password = '',
    [string]$ServerUrl = '',
    [string]$DeviceId = '',
    [string]$BindingCode = '',
    [int]$WaitSeconds = 20
)

$ErrorActionPreference = 'Stop'

function Format-ConsoleArg {
    param([Parameter(Mandatory)][string]$Value)
    if ($Value -notmatch '[\s"\\]') {
        return $Value
    }
    $escaped = $Value.Replace('\', '\\').Replace('"', '\"')
    return "`"$escaped`""
}

function Read-SerialChunk {
    param([Parameter(Mandatory)][System.IO.Ports.SerialPort]$Serial)
    $buf = New-Object System.Text.StringBuilder
    while ($true) {
        try {
            $line = $Serial.ReadLine()
            if ($null -ne $line) {
                [void]$buf.AppendLine($line)
            }
        } catch [System.TimeoutException] {
            break
        }
    }
    return $buf.ToString()
}

$ports = [System.IO.Ports.SerialPort]::GetPortNames() | Sort-Object -Unique
if (-not $Port) {
    if ($ports.Count -eq 0) {
        throw '未检测到任何串口（COM 口），请确认已用数据线连接 ESP32-S3 开发板并安装 USB 串口驱动。'
    }
    Write-Host "当前可用串口: $($ports -join ', ')"
    if ($ports.Count -eq 1) {
        $Port = $ports[0]
        Write-Host "自动选择串口: $Port"
    } else {
        $Port = (Read-Host '请输入 ESP32-S3 所在串口号（例如 COM3）').Trim().ToUpperInvariant()
    }
}

if ($Port -notin $ports) {
    throw "串口 $Port 不可用，当前可用串口: $($ports -join ', ')"
}

if (-not $Ssid -and -not $ServerUrl -and -not ($DeviceId -and $BindingCode)) {
    Write-Host ''
    Write-Host '=== 91 号人脸考勤终端 · 现场一键配网（无需 ESP-IDF）==='
    Write-Host '提示：留空某一项表示保持板子原有设置不变。'
    $Ssid = (Read-Host '1. 新的 2.4GHz Wi-Fi 名称（SSID，留空跳过）').Trim()
    if ($Ssid) {
        $Password = (Read-Host '2. Wi-Fi 密码（无密码直接回车）')
    }
    $ServerUrl = (Read-Host '3. 新的服务端地址（例如 http://192.168.1.100:8768 或 https://portal.example.edu/attendance，留空跳过）').Trim()
    $DeviceId = (Read-Host '4. 可选：新设备编号（需重新绑定设备时填写，留空跳过）').Trim()
    if ($DeviceId) {
        $BindingCode = (Read-Host '5. 网页端「设备管理」生成的 10 分钟绑定码').Trim()
    }
}

if (-not $Ssid -and -not $ServerUrl -and -not ($DeviceId -and $BindingCode)) {
    Write-Host '未输入任何修改项，已退出。'
    exit 0
}

$serial = New-Object System.IO.Ports.SerialPort $Port, 115200, 'None', 8, 'One'
$serial.Encoding = [System.Text.UTF8Encoding]::new($false)
$serial.NewLine = "`r"
$serial.ReadTimeout = 400
$serial.WriteTimeout = 2000
$serial.DtrEnable = $false
$serial.RtsEnable = $false

try {
    $serial.Open()
    Start-Sleep -Milliseconds 300
    [void](Read-SerialChunk -Serial $serial)

    Write-Host ''
    Write-Host '[1/4] 打开板端 5 分钟管理窗口...'
    $serial.WriteLine('cam-wifi-open')
    Start-Sleep -Milliseconds 400
    $out = Read-SerialChunk -Serial $serial
    if ($out) { Write-Host $out.TrimEnd() }

    if ($Ssid) {
        Write-Host "[2/4] 正在写入并测试 Wi-Fi: $Ssid ..."
        if ($Password) {
            $cmd = 'cam-set-wifi ' + (Format-ConsoleArg $Ssid) + ' ' + (Format-ConsoleArg $Password)
        } else {
            $cmd = 'cam-set-wifi ' + (Format-ConsoleArg $Ssid)
        }
        $serial.WriteLine($cmd)

        $deadline = (Get-Date).AddSeconds($WaitSeconds)
        $wifiDone = $false
        while ((Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 500
            $chunk = Read-SerialChunk -Serial $serial
            if ($chunk) {
                Write-Host $chunk.TrimEnd()
                if ($chunk -match 'change=saved' -or ($chunk -match 'wifi=online' -and $chunk -match 'change=none')) {
                    Write-Host '>> Wi-Fi 连接成功并已保存到板端 NVS（断电重启仍生效）。'
                    $wifiDone = $true
                    break
                }
                if ($chunk -match 'change=connection_failed' -or $chunk -match 'WIFI_INVALID_PROFILE') {
                    Write-Warning 'Wi-Fi 连接失败，请核对是否为 2.4GHz 频段以及名称/密码是否正确。'
                    $wifiDone = $true
                    break
                }
            }
        }
        if (-not $wifiDone) {
            Write-Warning '等待 Wi-Fi 结果超时，稍后可通过 cam-status 确认连接状态。'
        }
    }

    if ($ServerUrl) {
        Write-Host "[3/4] 正在写入服务端地址: $ServerUrl ..."
        $serial.WriteLine('cam-set-server ' + (Format-ConsoleArg $ServerUrl))
        Start-Sleep -Milliseconds 600
        $out = Read-SerialChunk -Serial $serial
        if ($out) { Write-Host $out.TrimEnd() }
    }

    if ($DeviceId -and $BindingCode) {
        Write-Host "[3.5/4] 正在绑定设备 $DeviceId ..."
        $serial.WriteLine('cam-activate ' + (Format-ConsoleArg $DeviceId) + ' ' + (Format-ConsoleArg $BindingCode))
        Start-Sleep -Milliseconds 2000
        $out = Read-SerialChunk -Serial $serial
        if ($out) { Write-Host $out.TrimEnd() }
    }

    Write-Host '[4/4] 查询最终状态并关闭管理窗口...'
    $serial.WriteLine('cam-status')
    Start-Sleep -Milliseconds 800
    $out = Read-SerialChunk -Serial $serial
    if ($out) { Write-Host $out.TrimEnd() }

    $serial.WriteLine('cam-wifi-close')
    Start-Sleep -Milliseconds 300
    $out = Read-SerialChunk -Serial $serial
    if ($out) { Write-Host $out.TrimEnd() }
} finally {
    if ($serial.IsOpen) {
        $serial.Close()
    }
    $serial.Dispose()
}
