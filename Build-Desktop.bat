@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Build-Desktop.ps1" %*
exit /b %ERRORLEVEL%
