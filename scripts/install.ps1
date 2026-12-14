<#
.SYNOPSIS
    Installs the build in dist\ for the current account.

.DESCRIPTION
    Follows the App deployment standard v2.4, section 3.2 (https://github.com/dgtvan/local-app-deployment-strategy).
    Copies dist\ to %LOCALAPPDATA%\VanDang\VSCodeBorder\app, starts it at sign-in (HKCU Run) and from the Start
    Menu, and starts it. VS Code Border is a resident app (standard 1.4): it has to be running to draw the borders
    and the hub, so it starts at sign-in.

    It does no app initialization -- the data folder, config.ini and the Claude Code hook entries are the app's own
    job at startup -- and it never touches the data folder. Re-running it is safe.

    Exit codes: 0 installed (and started unless -NoStart), 1 error, 3 refused because the app is busy (it is
    restarting VS Code windows) or didn't answer the close request.

.PARAMETER NoStart
    Don't start the app after installing.

.PARAMETER Force
    Kill the app if it doesn't close on request.
#>
param([switch]$NoStart, [switch]$Force)

$ErrorActionPreference = 'Stop'

$AppId     = 'VSCodeBorder'
$AppName   = 'VS Code Border'
$ExeName   = 'vscode_border.exe'
$Publisher = 'VanDang'
$Dist      = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist'
$Root      = Join-Path $env:LOCALAPPDATA "$Publisher\$AppId"
$AppDir    = Join-Path $Root 'app'
$DataDir   = Join-Path $Root 'data'
$ExePath   = Join-Path $AppDir $ExeName
$Launch    = "`"$ExePath`" --data-dir `"$DataDir`""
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

# 1. Build present
if (-not (Test-Path (Join-Path $Dist $ExeName))) {
    Write-Host "No build in $Dist. Run build.cmd first." -ForegroundColor Red
    exit 1
}

# 2. Prerequisites: none. Both executables are statically linked (see scripts\build.ps1), so there is no runtime
#    to provision, and the app needs no dependencies or components outside app\.

# 3. Stop
Stop-App

# 4. Copy. The guard makes sure a wrong path can never mirror over the data folder.
if (-not $AppDir.TrimEnd('\').EndsWith("\$Publisher\$AppId\app", [StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to install into $AppDir (it must end in \$Publisher\$AppId\app)."
}
Write-Step "Installing to $AppDir"
New-Item $AppDir -ItemType Directory -Force | Out-Null
& robocopy $Dist $AppDir /MIR /R:5 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
if ($LASTEXITCODE -ge 8) { throw "Copying the build failed (robocopy exit code $LASTEXITCODE)." }

# 5. Register
Write-Step 'Registering start at sign-in and the Start Menu shortcut'
Set-ItemProperty $RunKey -Name $AppId -Value $Launch

$shell = New-Object -ComObject WScript.Shell
$link = $shell.CreateShortcut($Shortcut)
$link.TargetPath = $ExePath
$link.Arguments = "--data-dir `"$DataDir`""
$link.WorkingDirectory = $AppDir
$link.Description = 'Draws a colored border around every VS Code window, with a project hub above the taskbar'
$link.Save()

# 6. Entries from earlier install methods. The app used to run straight out of the repo's bin\ folder, registered
#    by install-autostart.ps1 under the name below; its data is left where it is (see README.md, "Moving data from
#    an older install").
Remove-ItemProperty $RunKey -Name 'VSCodeBorderApp' -ErrorAction SilentlyContinue
Unregister-ScheduledTask -TaskName $AppId -Confirm:$false -ErrorAction SilentlyContinue
Remove-Item (Join-Path ([Environment]::GetFolderPath('Startup')) "$AppName.lnk") -Force -ErrorAction SilentlyContinue
Remove-Item "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\$AppId" -Recurse -Force -ErrorAction SilentlyContinue
$legacyAppDir = Join-Path $env:LOCALAPPDATA "$AppId\app"
if (Test-Path $legacyAppDir) {
    Write-Step "Removing the old install in $legacyAppDir"
    Remove-Item $legacyAppDir -Recurse -Force
}

# 7. Start
if ($NoStart) {
    Write-Host "Installed to $AppDir (not started). It starts at sign-in or from the Start Menu." -ForegroundColor Green
    exit 0
}
Write-Step "Starting $AppName"
Start-Process $ExePath -ArgumentList '--data-dir', "`"$DataDir`"" -WorkingDirectory $AppDir
Write-Host "Installed to $AppDir. $AppName is in the system tray and starts at sign-in." -ForegroundColor Green
