@echo off
rem SPDX-License-Identifier: AGPL-3.0-only
rem Double-click to start the input overlay. Finds the USB-serial adapter itself.
rem To log presses:      start_overlay.bat --log inputs.csv
rem To try it unwired:   start_overlay.bat --demo
cd /d "%~dp0"
py -c "import serial" >nul 2>&1 || (echo Installing pyserial... & py -m pip install pyserial)
py spy_server.py %*
echo.
pause
