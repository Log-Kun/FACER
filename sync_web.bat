@echo off
setlocal
cd /d "%~dp0"

if not exist dist mkdir dist
xcopy /E /I /Y web dist\web >nul
if errorlevel 1 (
    echo Failed to sync web assets to dist\web.
    exit /b 1
)

echo Web assets synced to dist\web. No C compilation was performed.
endlocal
