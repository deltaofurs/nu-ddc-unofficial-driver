@echo off
setlocal EnableExtensions
chcp 65001 >nul 2>&1
title NU-DDC Unofficial Driver - Status Check and Diagnostics

set "ROOT_DIR=%~dp0"
set "CTL_EXE="
if exist "%ROOT_DIR%drivers\hybrid\nuddc-ctl.exe" set "CTL_EXE=%ROOT_DIR%drivers\hybrid\nuddc-ctl.exe"
if not defined CTL_EXE if exist "%ROOT_DIR%drivers\direct\nuddc-ctl.exe" set "CTL_EXE=%ROOT_DIR%drivers\direct\nuddc-ctl.exe"
if not defined CTL_EXE if exist "%ROOT_DIR%build\vs2022-x64\bin\Release\nuddc-ctl.exe" set "CTL_EXE=%ROOT_DIR%build\vs2022-x64\bin\Release\nuddc-ctl.exe"
if not defined CTL_EXE if defined ProgramW6432 if exist "%ProgramW6432%\NUDDC_Unofficial\nuddc-ctl.exe" set "CTL_EXE=%ProgramW6432%\NUDDC_Unofficial\nuddc-ctl.exe"
if not defined CTL_EXE if exist "%ProgramFiles%\NUDDC_Unofficial\nuddc-ctl.exe" set "CTL_EXE=%ProgramFiles%\NUDDC_Unofficial\nuddc-ctl.exe"
if not defined CTL_EXE if exist "C:\Program Files\NUDDC_Unofficial\nuddc-ctl.exe" set "CTL_EXE=C:\Program Files\NUDDC_Unofficial\nuddc-ctl.exe"

if not defined CTL_EXE goto :missing_ctl

echo [INFO] Using: "%CTL_EXE%"
set "RC=0"
echo.
echo === [1/2] nuddc-ctl caps ===
"%CTL_EXE%" caps
if not "%ERRORLEVEL%"=="0" set "RC=1"
echo.
echo === [2/2] nuddc-ctl diag ===
"%CTL_EXE%" diag
if not "%ERRORLEVEL%"=="0" set "RC=1"
echo.
pause
endlocal & exit /b %RC%

:missing_ctl
chcp 65001 >nul 2>&1
echo.
echo [ERROR] nuddc-ctl.exe not found.
echo ZIP ファイルをすべて展開（右クリック→すべて展開）してから実行してください。
echo (If opened directly inside a ZIP archive, right-click the ZIP -^> Extract All first.)
echo.
pause
endlocal & exit /b 1
