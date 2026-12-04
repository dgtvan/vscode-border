# Builds the app and the console client (vscb.exe, see docs/CLI.md).
# OutputName/CliOutputName permit a staged build while the app is running.
# Targets picks which of the two to build: a change to the client alone
# doesn't need the app relinked, and vice versa.
param(
    [ValidatePattern('^[A-Za-z0-9_.-]+\.exe$')]
    [string]$OutputName = 'vscode_border.exe',
    [ValidatePattern('^[A-Za-z0-9_.-]+\.exe$')]
    [string]$CliOutputName = 'vscb.exe',
    [ValidateSet('All', 'App', 'Cli')]
    [string]$Targets = 'All'
)
$ErrorActionPreference = "Stop"

$gxx = (Get-Command g++.exe -ErrorAction SilentlyContinue).Source
if (-not $gxx) {
    $gxx = Get-ChildItem -Path "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter "g++.exe" -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not $gxx) {
    throw "g++.exe not found on PATH or under WinGet packages. Install a MinGW-w64 toolchain, e.g. via 'winget install BrechtSanders.WinLibs.POSIX.UCRT'."
}
$toolsDir = Split-Path $gxx -Parent
$windres = Join-Path $toolsDir "windres.exe"
if (-not (Test-Path $windres)) {
    throw "windres.exe not found next to g++.exe at $toolsDir."
}

$root = $PSScriptRoot
$srcDir = Join-Path $root "src"
# Non-recursive on purpose: src\cli holds the console client's own entry
# point (its wmain would collide with the app's wWinMain), and it is linked
# separately below.
$sources = Get-ChildItem -Path $srcDir -Filter "*.cpp" | ForEach-Object { $_.FullName }
$rc = Join-Path $srcDir "resource.rc"
$outDir = Join-Path $root "bin"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$outExe = Join-Path $outDir $OutputName
$resObj = Join-Path $outDir "resource.res.o"

if ($Targets -ne 'Cli') {
    & $windres $rc -O coff -o $resObj
    if ($LASTEXITCODE -ne 0) {
        throw "Resource compile failed."
    }

    & $gxx -O2 -municode -mwindows -std=c++17 -static -static-libgcc -static-libstdc++ `
        @sources $resObj -o $outExe -ldwmapi -lshell32 -lpsapi -luser32 -lgdi32 -lgdiplus -ladvapi32 -lshlwapi -lwinhttp -luserenv -lole32 -luuid
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed."
    }
    Write-Host "Built: $outExe"
}

# The console client. Console subsystem, not -mwindows: a GUI-subsystem exe
# can't write to its caller's stdout in a way shells capture or redirect,
# which is the whole point of it. It links only the two files it needs --
# the shared wire format and the string helpers -- so nothing of the app's
# window, drawing or tracking code ends up in it.
if ($Targets -ne 'App') {
    $cliOutExe = Join-Path $outDir $CliOutputName
    $cliSources = @('src/cli/main.cpp', 'src/cli_protocol.cpp', 'src/text_util.cpp') |
        ForEach-Object { Join-Path $root $_ }
    & $gxx -O2 -municode -std=c++17 -static -static-libgcc -static-libstdc++ `
        '-Wall' '-Wextra' `
        @cliSources '-I' $srcDir -o $cliOutExe -luser32 -ladvapi32
    if ($LASTEXITCODE -ne 0) {
        throw "CLI client build failed."
    }
    Write-Host "Built: $cliOutExe"
}

$configTemplate = Join-Path $root "config.ini"
$configOut = Join-Path $outDir "config.ini"
if (-not (Test-Path $configOut)) {
    Copy-Item $configTemplate $configOut
    Write-Host "Copied default config.ini to bin\ (edit that copy; it won't be overwritten by future builds)"
}

# Unlike config.ini, this is app logic (not user-editable config) -- always
# overwritten so fixes/format changes reach bin\ without the user needing to
# notice and re-copy it themselves.
Copy-Item (Join-Path $root "claude_status_hook.ps1") (Join-Path $outDir "claude_status_hook.ps1") -Force
