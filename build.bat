@echo off
rem build.bat -- ASCII only. All logic and Chinese output live in build.ps1
rem (cmd.exe parses .bat with the OEM code page, so Chinese text here would break).
setlocal
cd /d "%~dp0"
set "ARGS="
if /I "%~1"=="--no-pause" set "ARGS=-NoPause"
if /I "%~1"=="--run" set "ARGS=-Run"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %ARGS%
exit /b %ERRORLEVEL%
