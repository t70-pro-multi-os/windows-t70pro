@echo off
rem Virtual T70: the agent of the base image calls this at every start with
rem the drive of the exchange volume.
mkdir "%~dp0out" 2>nul
powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0steps.ps1" %1 >> "%~dp0out\agent.log" 2>&1
