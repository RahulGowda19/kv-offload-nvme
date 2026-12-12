@echo off
rem One command for Windows: builds, checks this machine, starts autoswap.
rem   run.cmd                  daily profile
rem   run.cmd gaming           or: coding, llm
rem   run.cmd coding --dry-run
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run.ps1" %*
