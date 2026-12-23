@echo off
title RiiStore Server + Auto-Update Bot
cd /d "%~dp0"
if not exist ".venv\Scripts\python.exe" (
    echo Creating Python venv and installing dependencies...
    python -m venv .venv
    .venv\Scripts\pip.exe install -r requirements.txt
)
echo.
echo === RiiStore Server (http://127.0.0.1:8095) ===
echo Auto-update bot polls every 60 seconds for version="auto" apps.
echo.
.venv\Scripts\python.exe server\server.py
pause
