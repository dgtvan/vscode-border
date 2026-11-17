# Registers the back-seat bridge to launch automatically at user logon.
#
# Mechanism: adds a value under the per-user Run key
#   HKCU\Software\Microsoft\Windows\CurrentVersion\Run
# named "BackSeatBridge", pointing at bridge-hidden.vbs, which starts node with
# no console window. This matches the app's own autostart -- no admin rights, no
# scheduled task, no service.
#
# The bridge needs config.json to exist; run bridge\preflight.js first to check
# the Telegram side before relying on it at logon.
$ErrorActionPreference = "Stop"

$root = $PSScriptRoot
$launcher = Join-Path $root "bridge-hidden.vbs"
if (-not (Test-Path $launcher)) {
    throw "bridge-hidden.vbs not found at $launcher."
}
if (-not (Test-Path (Join-Path $root "config.json"))) {
    throw "No config.json in $root. Copy config.example.json to config.json and fill it in (see README.md)."
}
if (-not (Get-Command node -ErrorAction SilentlyContinue)) {
    throw "node was not found on PATH. The bridge needs Node 20 or newer."
}

$runKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$valueName = "BackSeatBridge"
Set-ItemProperty -Path $runKey -Name $valueName -Value "wscript.exe `"$launcher`""

Write-Host "Registered autostart:"
Write-Host "  Key:   $runKey"
Write-Host "  Value: $valueName = wscript.exe `"$launcher`""
Write-Host ""
Write-Host "It will launch automatically at your next logon. To start it now:"
Write-Host "  Start-Process wscript.exe -ArgumentList '`"$launcher`"'"
Write-Host ""
Write-Host "Starting a second bridge does nothing: it finds the port taken and exits."
Write-Host "To remove autostart later, run uninstall-autostart.ps1."
