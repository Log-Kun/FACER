# sync_server.ps1 -- 把 WSL 里正在跑的服务端代码同步回仓库的 server/
#
# 服务端真实运行在 WSL /home/syc/FACER-server（依赖 3DDFA-V3 上游代码与权重，
# 不进仓库）。改完代码、重启验证通过后跑这个脚本，再 git add server 提交。
# start_bridge.sh 不参与同步：它本来就在仓库里，WSL 通过 /mnt/d 直接执行。
#
# 用法：powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\sync_server.ps1

param(
    [string]$Distro = 'Ubuntu-22.04',
    [string]$SrcDir = '/home/syc/FACER-server'
)

$ErrorActionPreference = 'Stop'
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }
$dst = Join-Path $PSScriptRoot 'server'
$unc = "\\wsl.localhost\$Distro" + ($SrcDir -replace '/', '\')

$files = @(
    'bridge.py', 'config.py', 'recon.py', 'retouch.py', 'skin.py',
    'FACER_ARCH.md', 'README_DEPLOY.md', 'requirements.txt'
)

if (-not (Test-Path $unc)) {
    Write-Host "[错误] 访问不到 $unc，确认 $Distro 正在运行" -ForegroundColor Red
    exit 1
}

$changed = 0
foreach ($f in $files) {
    $s = Join-Path $unc $f
    if (-not (Test-Path $s)) {
        Write-Host "[跳过] $f 不存在" -ForegroundColor Yellow
        continue
    }
    $d = Join-Path $dst $f
    $same = (Test-Path $d) -and ((Get-FileHash $s).Hash -eq (Get-FileHash $d).Hash)
    Copy-Item $s $d -Force
    if ($same) {
        Write-Host "  同 $f" -ForegroundColor DarkGray
    } else {
        Write-Host "  改 $f" -ForegroundColor Green
        $changed++
    }
}

Write-Host ''
if ($changed -gt 0) {
    Write-Host "同步完成，$changed 个文件有变化。下一步：git add server && git commit" -ForegroundColor Cyan
} else {
    Write-Host '同步完成，服务端与仓库一致。' -ForegroundColor Green
}