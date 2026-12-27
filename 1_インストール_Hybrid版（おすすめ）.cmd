@echo off
setlocal EnableExtensions
title NU-DDC Unofficial Driver - Install Hybrid Mode (Recommended)

set "ROOT_DIR=%~dp0"
set "PS_SCRIPT=%ROOT_DIR%scripts\install_or_switch.ps1"
set "NUDDC_CMD_LAUNCHER=1"
set "PS_EXE=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "PS_EXE=%SystemRoot%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"

if not exist "%PS_SCRIPT%" goto :missing_script

"%SystemRoot%\System32\fltmc.exe" >nul 2>&1
if not errorlevel 1 goto :run_elevated
"%PS_EXE%" -NoProfile -ExecutionPolicy Bypass -File "%PS_SCRIPT%" -Edition Hybrid
goto :after_run

:run_elevated
"%PS_EXE%" -NoProfile -ExecutionPolicy Bypass -File "%PS_SCRIPT%" -Edition Hybrid -NoPause

:after_run
set "RC=%ERRORLEVEL%"
echo.
if "%RC%"=="0" echo [OK] Installation complete (Hybrid Mode).
if "%RC%"=="3010" echo [WARN] Staged: please reboot Windows or replug NU-DDC (3010).
if "%RC%"=="1223" echo [WARN] Canceled at UAC prompt (1223).
if not "%RC%"=="0" if not "%RC%"=="3010" if not "%RC%"=="1223" echo [ERROR] Exited with code %RC%.
pause
endlocal & exit /b %RC%

:missing_script
chcp 65001 >nul 2>&1
echo.
echo [ERROR] Script not found: "%PS_SCRIPT%"
echo ZIP ファイルをすべて展開（右クリック→すべて展開）してから実行してください。
echo (If opened directly inside a ZIP archive, right-click the ZIP -^> Extract All first.)
echo.
pause
endlocal & exit /b 1
