# refresh_endpoint.ps1 —— 检查/重建 cpolar 隧道，并把地址写进 dist\face_server.json
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\refresh_endpoint.ps1
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\refresh_endpoint.ps1 -Force   # 强制重建隧道
#
# 逻辑：
#   1. 先试当前 face_server.json 里的地址，health 能通就直接说"不用改"，什么都不动
#   2. 不通（或加了 -Force）就重启 cpolar，解析新域名，写回 json（保留 token）
#   3. 最后打印地址/口令，并把新 json 指给别人用

param(
    [int]$Port = 5003,
    [string]$Cpolar = 'D:\cpolar\portable\cpolar.exe',
    [string]$JsonPath = 'D:\Desktop\FACER\dist\face_server.json',
    [string]$LogPath = 'D:\cpolar\portable\tunnel.log',
    [int]$WaitSeconds = 45,
    [int]$TimeoutSec = 12,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
function CurlCode([string]$u, [int]$t) {
    $code = & curl.exe -s -o NUL -w '%{http_code}' --max-time $t "$u/api/health" 2>$null
    return [string]$code
}

# ---- 0. 读旧配置
$token = ''
$old = ''
if (Test-Path $JsonPath) {
    try {
        $j = Get-Content $JsonPath -Raw | ConvertFrom-Json
        $token = [string]$j.token
        $old = [string]$j.server
    } catch { }
}

# ---- 1. 能用就别折腾
if (-not $Force -and $old) {
    if ((CurlCode $old $TimeoutSec) -eq '200') {
        Write-Host ''
        Write-Host '当前隧道可用，不需要更新：' -ForegroundColor Green
        Write-Host ("  地址 : {0}" -f $old)
        Write-Host ("  口令 : {0}" -f $(if ($token) { $token } else { '(未设置)' }))
        Write-Host ''
        Write-Host '如需强制重建，加 -Force。'
        exit 0
    }
    Write-Host ("当前地址不可用（{0}），开始重建隧道..." -f $old) -ForegroundColor Yellow
}

if (-not (Test-Path $Cpolar)) { throw "找不到 cpolar：$Cpolar" }

# ---- 2. 重启 cpolar（用 cmd start /b 脱离当前进程树，避免被连带结束）
Get-Process cpolar -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 900
Remove-Item $LogPath -ErrorAction SilentlyContinue
$cmdLine = 'start "" /b "{0}" http {1} -log stdout -log-level info > "{2}" 2>&1' -f $Cpolar, $Port, $LogPath
& cmd.exe /c $cmdLine | Out-Null

# ---- 3. 等地址出现
$url = ''
for ($i = 0; $i -lt $WaitSeconds; $i++) {
    Start-Sleep -Seconds 1
    if (Test-Path $LogPath) {
        $m = Select-String -Path $LogPath -Pattern 'Tunnel established at (https://[^\s"]+)' -AllMatches -ErrorAction SilentlyContinue |
             Select-Object -Last 1
        if ($m) { $url = [string]$m.Matches[0].Groups[1].Value; break }
    }
}
if (-not $url) { throw "等了 $WaitSeconds 秒没拿到地址，看日志：$LogPath" }

# ---- 4. 写回（UTF-8 无 BOM，C 那边已兼容 BOM）
$json = (@{ server = $url; token = $token } | ConvertTo-Json -Compress)
[System.IO.File]::WriteAllText($JsonPath, $json, (New-Object System.Text.UTF8Encoding($false)))

# ---- 5. 验一下
$code = CurlCode $url $TimeoutSec

Write-Host ''
Write-Host '==== 3D 服务地址已更新 ====' -ForegroundColor Green
Write-Host ("  地址 : {0}" -f $url)
Write-Host ("  口令 : {0}" -f $(if ($token) { $token } else { '(未设置)' }))
Write-Host ("  health: HTTP {0}" -f $code)
Write-Host ("  文件 : {0}" -f $JsonPath)
Write-Host ''
Write-Host '把 dist\face_server.json 发给其他人，覆盖到他们 FACER.exe 同目录后重启 FACER。' -ForegroundColor Cyan
Write-Host '本机只需重启 FACER，它会重新读 json；3D 服务本身（WSL 里的 bridge）不用动。'
