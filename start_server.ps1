# start_server.ps1 —— 一键启动 3D 服务端（WSL 里的 3DDFA bridge + WSL 里的 cpolar 隧道）
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\start_server.ps1
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\start_server.ps1 -Rebuild   # 强制重建隧道并刷新地址
#
# 做完这三件事（无 token，服务端已去除鉴权）：
#   1. 确保 WSL 的 Ubuntu-22.04 在跑，/home/syc/FACER-server 的 bridge.py 监听 127.0.0.1:5003
#   2. 确保 WSL 里的 cpolar（/home/syc/cpolar）有一条 http 隧道指向 127.0.0.1:5003
#   3. 把公网地址写进 D:\Desktop\FACER\dist\face_server.json（token 恒为空）

param(
    [string]$Distro = 'Ubuntu-22.04',
    [string]$BridgeDir = '/home/syc/FACER-server',
    [int]$Port = 5003,
    [string]$Cpolar = '/home/syc/cpolar',
    [string]$JsonPath = 'D:\Desktop\FACER\dist\face_server.json',
    [string]$LogPath = '/home/syc/cpolar_tunnel.log',
    [int]$WaitSeconds = 45,
    [switch]$Rebuild
)

$ErrorActionPreference = 'Continue'

function Get-Code([string]$u, [int]$t = 12) {
    return [string](& curl.exe -s -o NUL -w '%{http_code}' --max-time $t "$u/api/health" 2>$null)
}
function Wsl([string]$cmd) {
    return (& wsl.exe -d $Distro -u syc -- bash -lc $cmd 2>&1) -join "`n"
}

Write-Host '========== 3D 服务启动 ==========' -ForegroundColor Cyan

# ---------- 1. WSL 里的 bridge（无 token，监听 127.0.0.1） ----------
$health = Wsl "curl -s -m 4 http://127.0.0.1:$Port/api/health"
if ($health -match '"ready":true' -or $health -match '"ok":true') {
    Write-Host '[3D] WSL 里的 bridge 已在运行'
}
if (-not $health -or $health -notmatch '"ok":true') {
    Write-Host '[3D] 启动 WSL 里的 bridge（加载模型约 15 秒）...'
    Wsl "pkill -f '[f]acer_bridge' || true ; sleep 1" | Out-Null
    $cmd = "cd $BridgeDir && " +
           "nohup .venv/bin/python bridge.py --host 127.0.0.1 --port $Port " +
           '> /tmp/bridge.log 2>&1 & sleep 12; curl -s -m 5 http://127.0.0.1:' + $Port + '/api/health'
    $health = Wsl $cmd
    if ($health -notmatch '"ok":true') {
        $tail = Wsl 'tail -20 /tmp/bridge.log'
        Write-Host "[3D] 启动失败，日志：`n$tail" -ForegroundColor Red
        exit 1
    }
    Write-Host '[3D] bridge 就绪'
}
Write-Host ("[3D] 本机状态：{0}" -f $health.Trim())

# ---------- 2. WSL 里的 cpolar（-region=cn） ----------
$old = ''
if (Test-Path $JsonPath) { try { $old = [string](Get-Content $JsonPath -Raw | ConvertFrom-Json).server } catch { } }

$url = ''
if (-not $Rebuild -and $old -and (Get-Code $old) -eq '200') {
    $url = $old
    Write-Host '[隧道] 现有地址可用，复用' -ForegroundColor Green
} else {
    Write-Host '[隧道] 启动 WSL 里的 cpolar ...'
    Wsl "pkill -f '[c]polar' || true ; sleep 1 ; rm -f $LogPath" | Out-Null
    $launch = "setsid $Cpolar http $Port -region=cn -log=$LogPath -log-level=INFO " +
              ">$LogPath.stdout 2>&1 < /dev/null &"
    Wsl $launch | Out-Null
    $deadline = (Get-Date).AddSeconds($WaitSeconds)
    Write-Host ("[隧道] 等待 cpolar 分配地址（最多 {0} 秒）..." -f $WaitSeconds)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds 1
        $m = Wsl "grep -oE 'https://[a-z0-9.]+\.cpolar\.(cn|top|com)' $LogPath 2>/dev/null | tail -1"
        if ($m) { $url = $m.Trim(); break }
    }
    if (-not $url) { Write-Host "[隧道] 等了 $WaitSeconds 秒没拿到地址，看日志 $LogPath" -ForegroundColor Red; exit 1 }
}

# ---------- 3. 写回 JSON（无 token） ----------
$json = ([ordered]@{ server = $url; token = '' } | ConvertTo-Json -Compress)
[System.IO.File]::WriteAllText($JsonPath, $json, (New-Object System.Text.UTF8Encoding($false)))
$code = Get-Code $url

Write-Host ''
Write-Host '========== 就绪 ==========' -ForegroundColor Green
Write-Host ("  公网地址 : {0}   (health HTTP {1})" -f $url, $code)
Write-Host ("  配置文件 : {0}" -f $JsonPath)
Write-Host ''
Write-Host '客户端：重启 FACER 即可（会自动读这个 json）。' -ForegroundColor Cyan
Write-Host '分发给别人：把 dist\face_server.json 发过去，覆盖到对方 exe 同目录后重启 FACER。'
