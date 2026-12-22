@echo off
chcp 65001 >nul
title Install Ubuntu for WSL
echo =====================================================
echo  Step 1: install Ubuntu for WSL (needs admin rights)
echo  A UAC dialog will pop up - click YES / "Yes".
echo  Then wait until it says the operation completed.
echo =====================================================
echo.
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process powershell -Verb RunAs -ArgumentList '-NoExit','-Command','wsl --install -d Ubuntu --no-launch'"
echo.
echo Launched in a new admin window.
echo After it finishes: REBOOT the PC, then search "Ubuntu" in start menu.
echo.
pause >nul
