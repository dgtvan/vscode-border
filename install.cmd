@echo off
rem Installs the build in dist\ for this account and starts it.
rem   install.cmd /quiet            no pause at the end
rem   install.cmd /quiet -NoStart   install without starting it
rem   install.cmd /quiet -Force     kill the app if it doesn't close on request
set "HERE=%~dp0"
set "QUIET="
if /i "%~1"=="/quiet" (
    set "QUIET=1"
    shift
)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%HERE%scripts\install.ps1" %1 %2 %3
set "RESULT=%ERRORLEVEL%"
if not defined QUIET pause
exit /b %RESULT%
