@echo off
rem Removes VS Code Border for this account. The data folder is kept.
rem   uninstall.cmd /quiet          no pause at the end
rem   uninstall.cmd /quiet -Force   kill the app if it doesn't close on request
set "HERE=%~dp0"
set "QUIET="
if /i "%~1"=="/quiet" (
    set "QUIET=1"
    shift
)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%HERE%scripts\uninstall.ps1" %1 %2 %3
set "RESULT=%ERRORLEVEL%"
if not defined QUIET pause
exit /b %RESULT%
