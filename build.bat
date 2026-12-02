@echo off
chcp 936 >nul
setlocal
set "RC=1"
cd /d "%~dp0"
title CBIN-C 一键编译

echo ============================================
echo   CBIN-C 一键编译
echo ============================================
echo.

where gcc >nul 2>nul
if errorlevel 1 (
    echo [错误] 找不到 gcc，请先把 MinGW 的 bin 目录加入 PATH
    goto :fail
)

tasklist /FI "IMAGENAME eq HEAR.exe" 2>nul | find /I "HEAR.exe" >nul
if not errorlevel 1 (
    echo [锟斤拷锟斤拷] HEAR.exe 锟斤拷锟斤拷锟斤拷锟叫ｏ拷锟斤拷锟饺关憋拷锟劫憋拷锟斤拷
    goto :fail
)

echo [1/2] 编译中（约 20-40 秒，请稍候）...
if not exist dist mkdir dist
gcc app.c collector.c huawei.c build_request_out.c utils.c third_party/cJSON/cJSON.c third_party/mongoose/mongoose.c ^
  -o dist\HEAR.exe ^
  -DCURL_STATICLIB ^
  -Ithird_party/cJSON -Ithird_party/curl/include -Ithird_party/mongoose ^
  third_party/curl/lib/libcurl.a -Lthird_party/curl/lib ^
  -lssl -lcrypto -lnghttp2 -lnghttp3 -lngtcp2 -lngtcp2_crypto_libressl ^
  -lz -lbrotlidec -lbrotlicommon -lzstd -lpsl -lssh2 ^
  -lwldap32 -lsecur32 -liphlpapi -lws2_32 -lcrypt32 -lbcrypt ^
  -lz -lssl -lcrypto ^
  -lshell32 -pthread

set RC=%ERRORLEVEL%
if not "%RC%"=="0" goto :fail

echo.
echo [2/2] 同步资源并检查产物...
copy /Y cacert.pem dist\ >nul
if errorlevel 1 echo [警告] cacert.pem 未同步（根目录缺少源文件）
copy /Y icon.ico dist\ >nul
if errorlevel 1 echo [警告] icon.ico 未同步（根目录缺少源文件）
xcopy /E /I /Y web dist\web >nul
if errorlevel 1 echo [警告] web/ 未同步

if not exist dist\HEAR.exe (
    echo [锟斤拷锟斤拷] gcc 锟斤拷锟斤拷 0锟斤拷锟斤拷没锟斤拷锟斤拷锟斤拷 dist\HEAR.exe
    goto :fail
)

for %%F in (dist\HEAR.exe) do echo     锟斤拷锟斤：dist\HEAR.exe  %%~zF 锟街斤拷  %%~tF
echo.
echo [成功] 编译完成

if /I "%~1"=="--no-pause" goto :done

echo.
choice /C YN /M "锟角凤拷锟斤拷锟斤拷锟斤拷锟斤拷 dist\HEAR.exe"
if errorlevel 2 goto :done
start "" "dist\HEAR.exe"
goto :done

:fail
echo.
echo [失败] 请往上翻，查看 gcc 的具体错误信息
echo.

:done
echo.
echo [EXIT] %RC%
if /I not "%~1"=="--no-pause" pause
endlocal
