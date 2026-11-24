@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0ac4vr\Launch-VR.ps1" -SteamVR
if errorlevel 1 pause
