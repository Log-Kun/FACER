@echo off
chcp 936 >nul
setlocal
set "RC=1"
cd /d "%~dp0"
title CBIN-C һ������

echo ============================================
echo   CBIN-C һ������
echo ============================================
echo.

where gcc >nul 2>nul
if errorlevel 1 (
    echo [����] �Ҳ��� gcc�����Ȱ� MinGW �� bin Ŀ¼���� PATH
    goto :fail
)

tasklist /FI "IMAGENAME eq FACER.exe" 2>nul | find /I "FACER.exe" >nul
if not errorlevel 1 (
    echo [����] FACER.exe �������У����ȹر��ٱ���
    goto :fail
)

echo [1/2] �����У�Լ 20-40 �룬���Ժ�...
if not exist dist mkdir dist
gcc app.c huawei.c build_request_out.c utils.c third_party/cJSON/cJSON.c third_party/mongoose/mongoose.c ^
  -o dist\FACER.exe ^
  -DCURL_STATICLIB ^
  -DMG_MAX_RECV_SIZE=16777216 ^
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
echo [2/2] ͬ����Դ��������...
copy /Y cacert.pem dist\ >nul
if errorlevel 1 echo [����] cacert.pem δͬ������Ŀ¼ȱ��Դ�ļ���
copy /Y icon.ico dist\ >nul
if errorlevel 1 echo [����] icon.ico δͬ������Ŀ¼ȱ��Դ�ļ���
xcopy /E /I /Y web dist\web >nul
if errorlevel 1 echo [����] web/ δͬ��

if not exist dist\FACER.exe (
    echo [����] gcc ���� 0����û������ dist\FACER.exe
    goto :fail
)

for %%F in (dist\FACER.exe) do echo     ���dist\FACER.exe  %%~zF �ֽ�  %%~tF
echo.
echo [�ɹ�] �������

if /I "%~1"=="--no-pause" goto :done

echo.
choice /C YN /M "�Ƿ��������� dist\FACER.exe"
if errorlevel 2 goto :done
start "" "dist\FACER.exe"
goto :done

:fail
echo.
echo [ʧ��] �����Ϸ����鿴 gcc �ľ��������Ϣ
echo.

:done
echo.
echo [EXIT] %RC%
if /I not "%~1"=="--no-pause" pause
endlocal
