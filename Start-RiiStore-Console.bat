@echo off
title RiiStore Admin Console
cd /d "%~dp0"
if not exist ".venv\Scripts\python.exe" (
    echo Creating Python venv and installing dependencies...
    python -m venv .venv
    .venv\Scripts\pip.exe install -r requirements.txt
)
.venv\Scripts\python.exe server\console.py
pause
