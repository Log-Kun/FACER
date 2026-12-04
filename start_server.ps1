# start_server.ps1 —— 一键启动 3D 服务端（WSL 里的 3DDFA bridge + Windows 上的 cpolar 隧道）
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\start_server.ps1
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\start_server.ps1 -Rebuild   # 强制重建隧道并刷新地址
#
# 做完这三件事：
#   1. 确保 WSL 的 Ubuntu-22.04 在跑，/home/syc/3DDFA-V3 的 facer_bridge.py 监听 5003（带 token）
#   2. 确保 cpolar 有一条 http 隧道指向 127.0.0.1:5003
#   3. 把公网地址写进 D:\Desktop\FACER\dist\face_server.json（token 保留）

param(
    [string]$Distro = 'Ubuntu-22.04',
    [string]$BridgeDir = '/home/syc/3DDFA-V3',
    [int]$Port = 5003,
    [string]$Cpolar = 'D:\cpolar\portable\cpolar.exe',
    [string]$JsonPath = 'D:\Desktop\FACER\dist\face_server.json',
    [string]$LogPath = 'D:\cpolar\portable\tunnel.log',
    [string]$TokenFile = 'D:\Desktop\FACER\.face_token',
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

# ---------- 1. token ----------
$token = ''
if (Test-Path $TokenFile) { $token = (Get-Content $TokenFile -Raw).Trim() }
elseif (Test-Path $JsonPath) { try { $token = [string](Get-Content $JsonPath -Raw | ConvertFrom-Json).token } catch { } }
if (-not $token) {
    $bytes = New-Object byte[] 24
    [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
    $token = ($bytes | ForEach-Object { $_.ToString('x2') }) -join ''
    [System.IO.File]::WriteAllText($TokenFile, $token, (New-Object System.Text.UTF8Encoding($false)))
    Write-Host "[口令] 生成新 token 并写入 $TokenFile"
} else {
    Write-Host "[口令] 复用已有 token"
}

# ---------- 2. WSL 里的 bridge ----------
$health = Wsl "curl -s -m 4 http://127.0.0.1:$Port/api/health"
if ($health -match '"ready":true' -or $health -match '"ok":true') {
    Write-Host '[3D] WSL 里的 bridge 已在运行'
    if ($health -notmatch '"token_required":true') {
        Write-Host '[3D] 但当前没设口令，按需重启以启用鉴权...' -ForegroundColor Yellow
        $health = ''
    }
}
if (-not $health) {
    Write-Host '[3D] 启动 WSL 里的 bridge（加载模型约 15 秒）...'
    # 先单独清理旧进程：必须与后面的 nohup 分开调用，否则 pkill -f 会匹配到
    # 含 "facer_bridge.py" 字样的 bash 自身，把正在执行的 shell 杀掉
    Wsl "pkill -f '[f]acer_bridge' || true ; sleep 1" | Out-Null
    $cmd = "cd $BridgeDir && " +
           "nohup .venv/bin/python facer_bridge.py --host 0.0.0.0 --port $Port --token $token " +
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

# ---------- 3. cpolar ----------
$old = ''
if (Test-Path $JsonPath) { try { $old = [string](Get-Content $JsonPath -Raw | ConvertFrom-Json).server } catch { } }

$url = ''
if (-not $Rebuild -and $old -and (Get-Code $old) -eq '200') {
    $url = $old
    Write-Host '[隧道] 现有地址可用，复用' -ForegroundColor Green
} else {
    Write-Host '[隧道] 启动 cpolar ...'
    if (-not (Test-Path $Cpolar)) { Write-Host "[隧道] 找不到 $Cpolar" -ForegroundColor Red; exit 1 }
    Get-Process cpolar -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 900
    Remove-Item $LogPath -ErrorAction SilentlyContinue
    # 注意：不要用 `cmd /c start /b ... > log` + PowerShell 管道——
    # 子进程会继承管道的写端，cmd 退出后 PowerShell 仍在等句柄关闭，表现为「卡住」。
    # 让 cpolar 自己写日志文件（-log <file>），并用 Start-Process 脱离当前进程树。
    Start-Process -FilePath $Cpolar `
                  -ArgumentList @('http', "$Port", '-log', $LogPath, '-log-level', 'info') `
                  -WindowStyle Hidden | Out-Null
    $deadline = (Get-Date).AddSeconds($WaitSeconds)
    Write-Host ("[隧道] 等待 cpolar 分配地址（最多 {0} 秒）..." -f $WaitSeconds)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds 1
        if (Test-Path $LogPath) {
            $m = Select-String -Path $LogPath -Pattern 'Tunnel established at (https://[^\s"]+)' -AllMatches -ErrorAction SilentlyContinue |
                 Select-Object -Last 1
            if ($m) { $url = [string]$m.Matches[0].Groups[1].Value; break }
        }
    }
    if (-not $url) { Write-Host "[隧道] 等了 $WaitSeconds 秒没拿到地址，看日志 $LogPath" -ForegroundColor Red; exit 1 }
}

# ---------- 4. 写回 JSON ----------
$json = ([ordered]@{ server = $url; token = $token } | ConvertTo-Json -Compress)
[System.IO.File]::WriteAllText($JsonPath, $json, (New-Object System.Text.UTF8Encoding($false)))
$code = Get-Code $url

Write-Host ''
Write-Host '========== 就绪 ==========' -ForegroundColor Green
Write-Host ("  公网地址 : {0}   (health HTTP {1})" -f $url, $code)
Write-Host ("  口令     : {0}" -f $token)
Write-Host ("  配置文件 : {0}" -f $JsonPath)
Write-Host ''
Write-Host '客户端：重启 FACER 即可（会自动读这个 json）。' -ForegroundColor Cyan
Write-Host '分发给别人：把 dist\face_server.json 发过去，覆盖到对方 exe 同目录后重启 FACER。'
