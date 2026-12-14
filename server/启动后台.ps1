[CmdletBinding()]
param(
    [switch]$Demo,
    [string]$BindHost = '0.0.0.0',
    [int]$Port = 8768,
    [string]$DataDir = '',
    [string]$RootPath = ''
)

$ErrorActionPreference = 'Stop'
$ServerRoot = $PSScriptRoot
$VenvPython = Join-Path $ServerRoot '.venv\Scripts\python.exe'

if (-not (Test-Path -LiteralPath $VenvPython -PathType Leaf)) {
    Write-Host '[1/2] 未检测到 .venv，正在创建 Python 虚拟环境并安装依赖...'
    $PyLauncher = Get-Command py -ErrorAction SilentlyContinue
    if ($PyLauncher) {
        & $PyLauncher.Source -3 -m venv (Join-Path $ServerRoot '.venv')
    } else {
        python -m venv (Join-Path $ServerRoot '.venv')
    }
    if ($LASTEXITCODE -ne 0) { throw '创建 Python 虚拟环境失败，请先安装 Python 3.11+。' }
    & $VenvPython -m pip install -r (Join-Path $ServerRoot 'requirements.txt')
    if ($LASTEXITCODE -ne 0) { throw '安装 Python 依赖失败。' }
}

$env:PYTHONUTF8 = '1'
$env:PYTHONDONTWRITEBYTECODE = '1'
if ($DataDir) { $env:ATTENDANCE_DATA_DIR = $DataDir }
if ($RootPath) { $env:ATTENDANCE_ROOT_PATH = $RootPath }

Set-Location -LiteralPath $ServerRoot

if ($Demo) {
    Write-Host '正在以本机演示模式启动（仅监听 127.0.0.1，演示口令 demo-admin）...'
    & $VenvPython -B -m attendance_server --demo --host 127.0.0.1 --port $Port
    exit $LASTEXITCODE
}

$LanIps = @()
try {
    $LanIps = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object {
            $_.IPAddress -notlike '127.*' -and
            $_.IPAddress -notlike '169.254.*' -and
            $_.InterfaceAlias -notlike '*Loopback*' -and
            $_.InterfaceAlias -notlike '*vEthernet*'
        } |
        Select-Object -ExpandProperty IPAddress -Unique
} catch {}

if (-not $env:ATTENDANCE_ALLOWED_HOSTS) {
    $Hosts = @('localhost', '127.0.0.1') + $LanIps
    $env:ATTENDANCE_ALLOWED_HOSTS = ($Hosts | Select-Object -Unique) -join ','
}

$LocalData = if ($env:ATTENDANCE_DATA_DIR) { $env:ATTENDANCE_DATA_DIR } else { Join-Path $ServerRoot 'data' }
$PasswordFile = Join-Path $LocalData 'admin-password.txt'
if (-not $env:ATTENDANCE_ADMIN_PASSWORD -and -not (Test-Path -LiteralPath $PasswordFile -PathType Leaf)) {
    $AdminSecret = Read-Host '请设置网页管理员口令' -AsSecureString
    $env:ATTENDANCE_ADMIN_PASSWORD = [System.Net.NetworkCredential]::new('', $AdminSecret).Password
}
if (-not $env:ATTENDANCE_QUERY_TOKEN -or $env:ATTENDANCE_QUERY_TOKEN.Length -lt 16) {
    $env:ATTENDANCE_QUERY_TOKEN = Read-Host '请设置只读查询令牌（至少 16 位字符，且与管理员口令不同）'
}

Write-Host ''
Write-Host "本机访问地址: http://127.0.0.1:$Port$RootPath"
foreach ($ip in $LanIps) {
    Write-Host "局域网访问 / 板端 SERVER_URL 地址: http://${ip}:$Port$RootPath"
}
Write-Host "允许的 Host 白名单: $($env:ATTENDANCE_ALLOWED_HOSTS)"
Write-Host '按 Ctrl+C 可停止服务。'
Write-Host ''

& $VenvPython -B -m attendance_server --host $BindHost --port $Port
exit $LASTEXITCODE
