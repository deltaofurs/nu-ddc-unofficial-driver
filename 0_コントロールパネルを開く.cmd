@echo off
setlocal EnableExtensions
set "ROOT_DIR=%~dp0"
set "GUI_EXE=%ROOT_DIR%gui\NuddcPanel.exe"
if exist "%GUI_EXE%" goto :launch_gui

set "ZIP_CHECK=%ROOT_DIR:.zip\=%"
if /I not "%ZIP_CHECK%"=="%ROOT_DIR%" goto :zip_preview_error

if defined ProgramW6432 if exist "%ProgramW6432%\NUDDC_Unofficial\NuddcPanel.exe" goto :fallback_installed_w64
if exist "%ProgramFiles%\NUDDC_Unofficial\NuddcPanel.exe" goto :fallback_installed
if exist "C:\Program Files\NUDDC_Unofficial\NuddcPanel.exe" goto :fallback_installed_c
goto :missing_gui

:fallback_installed_w64
set "GUI_EXE=%ProgramW6432%\NUDDC_Unofficial\NuddcPanel.exe"
goto :launch_gui

:fallback_installed
set "GUI_EXE=%ProgramFiles%\NUDDC_Unofficial\NuddcPanel.exe"
goto :launch_gui

:fallback_installed_c
set "GUI_EXE=C:\Program Files\NUDDC_Unofficial\NuddcPanel.exe"
goto :launch_gui

:launch_gui
start "" "%GUI_EXE%"
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" goto :launch_failed
endlocal & exit /b 0

:launch_failed
chcp 65001 >nul 2>&1
echo.
echo [ERROR] NuddcPanel.exe の起動に失敗しました (code %RC%): "%GUI_EXE%"
echo (Failed to launch NuddcPanel.exe with exit code %RC%.)
echo.
pause
endlocal & exit /b %RC%

:zip_preview_error
chcp 65001 >nul 2>&1
echo.
echo [ERROR] ZIP ファイルの中から直接開かれています。
echo ZIP ファイルをすべて展開（右クリック→すべて展開）してから実行してください。
echo (Do not run directly inside a ZIP archive. Right-click the ZIP -^> Extract All first.)
echo.
pause
endlocal & exit /b 1

:missing_gui
chcp 65001 >nul 2>&1
echo.
echo [ERROR] NuddcPanel.exe not found: "%GUI_EXE%"
echo ZIP ファイルをすべて展開（右クリック→すべて展開）してから実行してください。
echo (If opened from a ZIP archive, extract all files first before running.)
echo.
pause
endlocal & exit /b 1
