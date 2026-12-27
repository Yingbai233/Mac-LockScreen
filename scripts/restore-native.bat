@echo off
rem Mac-LockScreen emergency restore: switch back to the native Windows lock screen (asks for elevation)
net session >nul 2>&1
if errorlevel 1 (
  echo Requesting administrator privileges...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0restore-native.ps1"
pause
