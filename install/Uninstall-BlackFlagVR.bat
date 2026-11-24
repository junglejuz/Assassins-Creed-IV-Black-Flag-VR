@echo off
REM Assassin's Creed IV Black Flag VR uninstaller (lives in the game folder after installing).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Uninstall-BlackFlagVR.ps1" %*
pause
if not exist "%~dp0Uninstall-BlackFlagVR.ps1" (goto) 2>nul & del "%~f0"
