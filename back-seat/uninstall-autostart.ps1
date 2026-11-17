# Removes the back-seat bridge's logon autostart entry.
#
# Only removes the Run-key value written by install-autostart.ps1. A bridge that
# is already running keeps running; stop it by ending its node process.
$ErrorActionPreference = "Stop"

$runKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$valueName = "BackSeatBridge"

$existing = Get-ItemProperty -Path $runKey -Name $valueName -ErrorAction SilentlyContinue
if ($null -eq $existing) {
    Write-Host "No autostart entry named $valueName under $runKey. Nothing to remove."
    return
}

Remove-ItemProperty -Path $runKey -Name $valueName
Write-Host "Removed autostart entry $valueName from $runKey."
Write-Host "A bridge that is currently running is unaffected; end its node process to stop it."
