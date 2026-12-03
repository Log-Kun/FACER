# build.ps1 —— FACER 编译脚本（中文输出，UTF-8 BOM 保存，由 build.bat 转发调用）
#
# 直接用法：
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\build.ps1
#   powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\build.ps1 -NoPause
param(
    [switch]$NoPause,
    [switch]$Run
)

$ErrorActionPreference = 'Continue'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

Write-Host '============================================'
Write-Host '  CBIN-C 一键构建'
Write-Host '============================================'
Write-Host ''

$gcc = (Get-Command gcc.exe -ErrorAction SilentlyContinue)
if (-not $gcc) {
    Write-Host '[错误] 找不到 gcc，请先把 MinGW 的 bin 目录加入 PATH' -ForegroundColor Red
    exit 1
}
Write-Host ("[环境] gcc = {0}" -f $gcc.Source) -ForegroundColor DarkGray

if (Get-Process FACER -ErrorAction SilentlyContinue) {
    Write-Host '[错误] FACER.exe 正在运行，请先关闭 FACER 窗口再编译' -ForegroundColor Red
    exit 1
}

if (-not (Test-Path 'dist')) { New-Item -ItemType Directory -Path 'dist' | Out-Null }

Write-Host '[1/2] 正在编译，约 20-40 秒，请稍候...'
$args = @(
    'app.c', 'huawei.c', 'build_request_out.c', 'utils.c',
    'third_party/cJSON/cJSON.c', 'third_party/mongoose/mongoose.c',
    '-o', 'dist/FACER.exe',
    '-DCURL_STATICLIB',
    '-DMG_MAX_RECV_SIZE=16777216',
    '-Ithird_party/cJSON', '-Ithird_party/curl/include', '-Ithird_party/mongoose',
    'third_party/curl/lib/libcurl.a', '-Lthird_party/curl/lib',
    '-lssl', '-lcrypto', '-lnghttp2', '-lnghttp3', '-lngtcp2', '-lngtcp2_crypto_libressl',
    '-lz', '-lbrotlidec', '-lbrotlicommon', '-lzstd', '-lpsl', '-lssh2',
    '-lwldap32', '-lsecur32', '-liphlpapi', '-lws2_32', '-lcrypt32', '-lbcrypt',
    '-lz', '-lssl', '-lcrypto',
    '-lshell32', '-pthread'
)
& $gcc.Source @args
$rc = $LASTEXITCODE

if ($rc -ne 0) {
    Write-Host ''
    Write-Host '[失败] 编译未通过，请查看上方 gcc 的具体报错' -ForegroundColor Red
    if (-not $NoPause) { Read-Host '按回车退出' | Out-Null }
    exit $rc
}

Write-Host ''
Write-Host '[2/2] 同步静态资源到 dist ...'
Copy-Item 'cacert.pem' 'dist/' -Force -ErrorAction SilentlyContinue
Copy-Item 'icon.ico' 'dist/' -Force -ErrorAction SilentlyContinue
if (Test-Path 'web') {
    robocopy 'web' 'dist/web' /E /NFL /NDL /NJH /NJS /nc /ns /np | Out-Null
}

if (-not (Test-Path 'dist/FACER.exe')) {
    Write-Host '[错误] gcc 返回 0 但没有产出 dist\FACER.exe' -ForegroundColor Red
    exit 1
}

$exe = Get-Item 'dist/FACER.exe'
Write-Host ("     产物：dist\FACER.exe  {0} 字节  {1}" -f $exe.Length, $exe.LastWriteTime)
Write-Host ''
Write-Host '[成功] 编译完成' -ForegroundColor Green

if ($Run) {
    Write-Host ''
    Write-Host '启动 dist\FACER.exe ...'
    Start-Process -FilePath 'dist\FACER.exe' -WorkingDirectory 'dist'
}

if (-not $NoPause) { Read-Host '按回车退出' | Out-Null }
exit 0
