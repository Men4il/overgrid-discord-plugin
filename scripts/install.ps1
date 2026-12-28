param(
    [string]$Config = "Release",
    [switch]$AlsoCopyToDesktopPlugins
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$dllPath = Join-Path $root ("build-" + $Config.ToLower() + "\bin\discord_plugin.dll")
$manifestPath = Join-Path $root "plugin.json"

if (-not (Test-Path $dllPath)) {
    throw "DLL not found at $dllPath. Run scripts\build.ps1 first."
}

$targetDir = Join-Path $env:APPDATA "GridOverlay\plugins\overgrid.discord"
New-Item -ItemType Directory -Force $targetDir | Out-Null
Copy-Item $dllPath (Join-Path $targetDir "discord_plugin.dll") -Force
Copy-Item $manifestPath (Join-Path $targetDir "plugin.json") -Force
Write-Host "Installed to $targetDir" -ForegroundColor Green

if ($AlsoCopyToDesktopPlugins) {
    $deskDir = "C:\Users\andre\Desktop\OvcerGrid\Plugins\overgrid.discord"
    New-Item -ItemType Directory -Force $deskDir | Out-Null
    Copy-Item $dllPath (Join-Path $deskDir "discord_plugin.dll") -Force
    Copy-Item $manifestPath (Join-Path $deskDir "plugin.json") -Force
    Write-Host "Also copied to $deskDir" -ForegroundColor Green
}
