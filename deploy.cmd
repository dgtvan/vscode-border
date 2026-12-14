@echo off
rem Builds, uninstalls and installs VS Code Border for this account: all an update needs.
rem   deploy.cmd /quiet             no pause at the end
rem   deploy.cmd /quiet -Force      kill the app if it doesn't close on request
set "HERE=%~dp0"
set "QUIET="
if /i "%~1"=="/quiet" (
    set "QUIET=1"
    shift
)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%HERE%scripts\deploy.ps1" %1 %2 %3
set "RESULT=%ERRORLEVEL%"
if not defined QUIET pause
exit /b %RESULT%
