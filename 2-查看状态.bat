@echo off
chcp 65001 >nul
title WSL Status
echo ===== wsl --status =====
wsl --status
echo.
echo ===== wsl -l -v =====
wsl -l -v
echo.
echo (copy the text above and send it back if you are stuck)
pause >nul
