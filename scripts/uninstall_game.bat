@echo off
powershell -NoProfile -STA -ExecutionPolicy Bypass -File "%~dp0install_game.ps1" -Uninstall %*
echo.
pause
