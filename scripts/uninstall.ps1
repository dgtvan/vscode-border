<#
.SYNOPSIS
    Removes VS Code Border for the current account.

.DESCRIPTION
    Follows the App deployment standard v2.4, section 3.3 (https://github.com/dgtvan/local-app-deployment-strategy).
    Stops the app, removes the start-at-sign-in entry, the Start Menu shortcut and
    %LOCALAPPDATA%\VanDang\VSCodeBorder\app. Settings, aliases, notes, favourites and logs
    (%LOCALAPPDATA%\VanDang\VSCodeBorder\data) are never deleted. Succeeds and does nothing when the app isn't
    installed.

    Exit codes: 0 removed, 1 error, 3 refused because the app is busy (it is restarting VS Code windows) or didn't
    answer the close request.

.PARAMETER NoDataWarning
    Don't print where the data was kept (used by deploy.ps1, which installs again right away).

.PARAMETER Force
    Kill the app if it doesn't close on request.
#>
param([switch]$NoDataWarning, [switch]$Force)

$ErrorActionPreference = 'Stop'

$AppId     = 'VSCodeBorder'
$AppName   = 'VS Code Border'
$ExeName   = 'vscode_border.exe'
$Publisher = 'VanDang'
$Root      = Join-Path $env:LOCALAPPDATA "$Publisher\$AppId"
$AppDir    = Join-Path $Root 'app'
$DataDir   = Join-Path $Root 'data'
$RunKey    = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$Shortcut  = Join-Path ([Environment]::GetFolderPath('Programs')) "$AppName.lnk"

function Write-Step($text) { Write-Host "==> $text" -ForegroundColor Cyan }

# Standard section 3.5: ask the app to close, and let it refuse while it is busy.
function Stop-App {
    $own = @(Get-CimInstance Win32_Process -Filter "Name = '$ExeName'" | Where-Object {
        (Invoke-CimMethod -InputObject $_ -MethodName GetOwner).User -eq $env:USERNAME
    })
    if ($own.Count -eq 0) { return }

    Write-Step "Asking $AppName to close"
    $refused = $null
    try {
        $refused = [Threading.EventWaitHandle]::OpenExisting("Local\$AppId-ExitRefused")
        $null = $refused.Reset()
        $exit = [Threading.EventWaitHandle]::OpenExisting("Local\$AppId-Exit")
        $null = $exit.Set()
        $exit.Dispose()
    } catch {
        # An app built before this contract existed has no close events; it counts as not answering.
    }
    $answer = 'none'
    $deadline = (Get-Date).AddSeconds(10)
    while ((Get-Date) -lt $deadline) {
        if (-not (Get-Process -Id $own.ProcessId -ErrorAction SilentlyContinue)) { $answer = 'closed'; break }
        if ($refused -and $refused.WaitOne(250)) { $answer = 'refused'; break }
        if (-not $refused) { Start-Sleep -Milliseconds 250 }
    }
    if ($refused) { $refused.Dispose() }
    if ($answer -eq 'closed') { return }

    if (-not $Force) {
        if ($answer -eq 'refused') {
            Write-Host "$AppName is busy (it is restarting VS Code windows). Let it finish, then run this again, or use -Force." -ForegroundColor Yellow
        } else {
            Write-Host "$AppName did not answer the close request within 10 s. Exit it from the tray menu, then run this again, or use -Force." -ForegroundColor Yellow
        }
        exit 3
    }

    Write-Step "Closing $AppName (-Force)"
    $own | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
    Wait-Process -Id $own.ProcessId -Timeout 15 -ErrorAction SilentlyContinue
}

# 1. Stop
Stop-App

# 2. Registration, including entries from earlier install methods
Remove-ItemProperty $RunKey -Name $AppId -ErrorAction SilentlyContinue
Remove-ItemProperty $RunKey -Name 'VSCodeBorderApp' -ErrorAction SilentlyContinue
Remove-Item $Shortcut -Force -ErrorAction SilentlyContinue
Unregister-ScheduledTask -TaskName $AppId -Confirm:$false -ErrorAction SilentlyContinue
Remove-Item (Join-Path ([Environment]::GetFolderPath('Startup')) "$AppName.lnk") -Force -ErrorAction SilentlyContinue

# 3. App folder, then the app's and the publisher's folders when nothing else is left in them
if (Test-Path $AppDir) {
    Write-Step "Removing $AppDir"
    Remove-Item $AppDir -Recurse -Force
}
foreach ($dir in $Root, (Split-Path -Parent $Root)) {
    if ((Test-Path $dir) -and -not (Get-ChildItem $dir -Force)) { Remove-Item $dir -Force }
}

# 4. Data is kept
if (-not $NoDataWarning) {
    Write-Host "$AppName has been uninstalled." -ForegroundColor Green
    if (Test-Path $DataDir) {
        Write-Host "WARNING: $AppName data was kept in $DataDir" -ForegroundColor Yellow
        Write-Host "         Delete that folder yourself if you no longer need it." -ForegroundColor Yellow
    }
    # The app writes its own Claude Code hook entries and removes them itself when the AI status indicator is
    # turned off (see README.md). This script never edits another program's settings, so entries installed by the
    # app outlive it; the app folder they point at is gone, so they do nothing.
    $manifest = Join-Path $DataDir 'claude_hooks_installed.ini'
    if (Test-Path $manifest) {
        Write-Host "NOTE: Claude Code hook entries this app installed are still in the settings.json files listed" -ForegroundColor Yellow
        Write-Host "      in $manifest -- harmless, but remove them by hand if you want them gone." -ForegroundColor Yellow
    }
}
