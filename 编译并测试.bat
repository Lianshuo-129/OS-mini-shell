@echo off
chcp 65001 >nul
title OS-mini-shell tests
wsl.exe bash -lc "cd /mnt/c/Users/31367/Desktop/OS-mini-shell && make && bash tests/run_tests.sh"
echo.
echo [tests finished] press any key to close
pause >nul
