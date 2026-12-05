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

# 统一的退出出口：保证双击运行时窗口一定停住，不会一闪而过
function Exit-With([int]$code) {
    if (-not $NoPause) { Read-Host '按回车退出' | Out-Null }
    exit $code
}

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

Write-Host '============================================'
Write-Host '  CBIN-C 一键构建'
Write-Host '============================================'
Write-Host ''

$gcc = (Get-Command gcc.exe -ErrorAction SilentlyContinue)
if (-not $gcc) {
    Write-Host '[错误] 找不到 gcc，请先把 MinGW 的 bin 目录加入 PATH' -ForegroundColor Red
    Exit-With 1
}
Write-Host ("[环境] gcc = {0}" -f $gcc.Source) -ForegroundColor DarkGray

$running = Get-Process FACER -ErrorAction SilentlyContinue
if ($running) {
    Write-Host '[提示] FACER.exe 正在运行，先自动关闭 ...' -ForegroundColor Yellow
    $running | Stop-Process -Force -ErrorAction SilentlyContinue
    for ($i = 0; $i -lt 25; $i++) {
        Start-Sleep -Milliseconds 200
        if (-not (Get-Process FACER -ErrorAction SilentlyContinue)) { break }
    }
    if (Get-Process FACER -ErrorAction SilentlyContinue) {
        Write-Host '[错误] 无法自动关闭 FACER.exe，请手动结束该进程后重试' -ForegroundColor Red
        Exit-With 1
    }
    Write-Host '[提示] 已关闭，继续编译' -ForegroundColor DarkGray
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
    '-lshell32', '-pthread',
    # 静态链接 mingw 运行时（libwinpthread / libgcc / libstdc++）：
    # 不加这三项，exe 会依赖 libwinpthread-1.dll，分发到没装 MinGW 的机器就报"缺少 DLL"
    '-static', '-static-libgcc', '-static-libstdc++'
)
& $gcc.Source @args
$rc = $LASTEXITCODE

if ($rc -ne 0) {
    Write-Host ''
    Write-Host '[失败] 编译未通过，请查看上方 gcc 的具体报错' -ForegroundColor Red
    Exit-With $rc
}

Write-Host ''
Write-Host '[2/2] 同步静态资源到 dist ...'
Copy-Item 'cacert.pem' 'dist/' -Force -ErrorAction SilentlyContinue
# dist\web 是前端的唯一源（原 web\ 已删除），构建不再覆盖它

if (-not (Test-Path 'dist/FACER.exe')) {
    Write-Host '[错误] gcc 返回 0 但没有产出 dist\FACER.exe' -ForegroundColor Red
    Exit-With 1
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

Exit-With 0
