@echo off
REM Assassin's Creed IV Black Flag VR installer: runs Install-BlackFlagVR.ps1 from this folder.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Install-BlackFlagVR.ps1" %*
pause
