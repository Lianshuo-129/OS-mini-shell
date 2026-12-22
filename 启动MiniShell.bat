@echo off
chcp 65001 >nul
title OS-mini-shell  [Operating System project]
wsl.exe bash -lc "cd /mnt/c/Users/31367/Desktop/OS-mini-shell && make -s && ./msh"
echo.
echo [OS-mini-shell exited] press any key to close
pause >nul
