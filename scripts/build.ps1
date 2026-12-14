<#
.SYNOPSIS
    Builds VS Code Border into dist\ (release).

.DESCRIPTION
    Follows the App deployment standard v2.4, section 3.1 (https://github.com/dgtvan/local-app-deployment-strategy).
    Builds whatever is in the working directory. Touches nothing outside the repo, and nothing in the data folder.

    dist\ holds what an install ships: the app, the console client (vscb.exe, see docs/CLI.md), the Claude Code
    hook script, the profile icon sets, and config.default.ini -- the template the app copies into its data
    folder the first time it starts, and never again.

    Exit codes: 0 built, 1 error.
#>
$ErrorActionPreference = 'Stop'

$Repo    = Split-Path -Parent $PSScriptRoot
$Src     = Join-Path $Repo 'src'
$Dist    = Join-Path $Repo 'dist'
$ExeName = 'vscode_border.exe'
$CliName = 'vscb.exe'

function Write-Step($text) { Write-Host "==> $text" -ForegroundColor Cyan }

$gxx = (Get-Command g++.exe -ErrorAction SilentlyContinue).Source
if (-not $gxx) {
    $gxx = Get-ChildItem -Path "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter 'g++.exe' -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not $gxx) {
    throw "g++.exe not found on PATH or under WinGet packages. Install a MinGW-w64 toolchain, e.g. 'winget install BrechtSanders.WinLibs.POSIX.UCRT'."
}
$windres = Join-Path (Split-Path $gxx -Parent) 'windres.exe'
if (-not (Test-Path $windres)) { throw "windres.exe not found next to g++.exe at $(Split-Path $gxx -Parent)." }

if (Test-Path $Dist) {
    Write-Step 'Removing the previous build'
    Remove-Item $Dist -Recurse -Force
}
New-Item $Dist -ItemType Directory -Force | Out-Null

# Non-recursive on purpose: src\cli holds the console client's own entry point (its wmain would collide with the
# app's wWinMain), and it is linked separately below.
$sources = Get-ChildItem -Path $Src -Filter '*.cpp' | ForEach-Object { $_.FullName }
$resObj = Join-Path $Dist 'resource.res.o'

Write-Step "Building $ExeName"
& $windres (Join-Path $Src 'resource.rc') -O coff -o $resObj
if ($LASTEXITCODE -ne 0) { throw 'Resource compile failed.' }
& $gxx -O2 -municode -mwindows -std=c++17 -static -static-libgcc -static-libstdc++ `
    @sources $resObj -o (Join-Path $Dist $ExeName) `
    -ldwmapi -lshell32 -lpsapi -luser32 -lgdi32 -lgdiplus -ladvapi32 -lshlwapi -lwinhttp -luserenv -lole32 -luuid
if ($LASTEXITCODE -ne 0) { throw 'Build failed.' }
Remove-Item $resObj -Force

# The console client. Console subsystem, not -mwindows: a GUI-subsystem exe can't write to its caller's stdout in
# a way shells capture or redirect, which is the whole point of it. It links only the two files it needs -- the
# shared wire format and the string helpers -- so nothing of the app's window, drawing or tracking code ends up
# in it.
Write-Step "Building $CliName"
$cliSources = @('cli\main.cpp', 'cli_protocol.cpp', 'text_util.cpp') | ForEach-Object { Join-Path $Src $_ }
& $gxx -O2 -municode -std=c++17 -static -static-libgcc -static-libstdc++ '-Wall' '-Wextra' `
    @cliSources '-I' $Src -o (Join-Path $Dist $CliName) -luser32 -ladvapi32
if ($LASTEXITCODE -ne 0) { throw 'CLI client build failed.' }

# The icon sets config.ini's profile_<n>_icon can name by a relative path (see src/profile_icon.cpp): shipped
# with the build, so an account's icon never depends on the repo still being on the machine.
Copy-Item (Join-Path $Repo 'assets\profile-icons') (Join-Path $Dist 'profile-icons') -Recurse
Copy-Item (Join-Path $Repo 'claude_status_hook.ps1') (Join-Path $Dist 'claude_status_hook.ps1')
Copy-Item (Join-Path $Repo 'config.ini') (Join-Path $Dist 'config.default.ini')

foreach ($name in $ExeName, $CliName, 'claude_status_hook.ps1', 'config.default.ini', 'profile-icons') {
    if (-not (Test-Path (Join-Path $Dist $name))) { throw "Build finished but $name is missing from $Dist." }
}
Write-Host "Built $Dist\$ExeName and $Dist\$CliName" -ForegroundColor Green
