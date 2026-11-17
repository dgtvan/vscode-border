# Builds the app; OutputName permits a staged build while the app is running.
param(
    [ValidatePattern('^[A-Za-z0-9_.-]+\.exe$')]
    [string]$OutputName = 'vscode_border.exe'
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
$sources = Get-ChildItem -Path $srcDir -Filter "*.cpp" | ForEach-Object { $_.FullName }
$rc = Join-Path $srcDir "resource.rc"
$outDir = Join-Path $root "bin"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$outExe = Join-Path $outDir $OutputName
$resObj = Join-Path $outDir "resource.res.o"

& $windres $rc -O coff -o $resObj
if ($LASTEXITCODE -ne 0) {
    throw "Resource compile failed."
}

& $gxx -O2 -municode -mwindows -std=c++17 -static -static-libgcc -static-libstdc++ `
    @sources $resObj -o $outExe -ldwmapi -lshell32 -lpsapi -luser32 -lgdi32 -lgdiplus -ladvapi32 -lshlwapi -lwinhttp -luserenv -lole32 -luuid
if ($LASTEXITCODE -ne 0) {
    throw "Build failed."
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

# back-seat (back_seat.h): the app launches the bridge from next to the exe, so
# the bridge and its hook script deploy into bin\ like the status hook above --
# app logic, always overwritten. config.json is the exception: it holds the bot
# token, so it is seeded from the example once and then left alone, exactly like
# config.ini. bin\ is gitignored, which keeps the token out of the repo.
$backSeatSrc = Join-Path $root "back-seat"
$backSeatOut = Join-Path $outDir "back-seat"
New-Item -ItemType Directory -Force -Path $backSeatOut | Out-Null
foreach ($sub in @("bridge", "hooks")) {
    $from = Join-Path $backSeatSrc $sub
    $to = Join-Path $backSeatOut $sub
    if (Test-Path $to) { Remove-Item $to -Recurse -Force }
    Copy-Item $from $to -Recurse -Force
}
$backSeatConfig = Join-Path $backSeatOut "config.json"
if (-not (Test-Path $backSeatConfig)) {
    Copy-Item (Join-Path $backSeatSrc "config.example.json") $backSeatConfig
    Write-Host "Copied back-seat config.example.json to bin\back-seat\config.json (fill in your bot token there)"
}

Write-Host "Built: $outExe"
