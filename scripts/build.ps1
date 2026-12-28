param(
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$vsPath = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
if (-not $vsPath) {
    throw "Visual Studio 2022 not found."
}

$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
$cmake = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$ninja = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

$buildDir = Join-Path $root ("build-" + $Config.ToLower())
$distDir = Join-Path $root "dist"

if ($Clean -and (Test-Path $buildDir)) {
    Remove-Item -Recurse -Force $buildDir
}

$cmd = "chcp 65001 >nul && set VSLANG=1033 && `"$vcvars`" && `"$cmake`" -S `"$root`" -B `"$buildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$ninja`" -DCMAKE_BUILD_TYPE=$Config && `"$cmake`" --build `"$buildDir`" --clean-first"
cmd.exe /c $cmd
if ($LASTEXITCODE -ne 0) {
    throw "Build failed with exit code $LASTEXITCODE"
}

New-Item -ItemType Directory -Force $distDir | Out-Null
$dllPath = Join-Path $buildDir "bin\discord_plugin.dll"
$manifestPath = Join-Path $root "plugin.json"

$stageDir = Join-Path $distDir "stage"
if (Test-Path $stageDir) { Remove-Item -Recurse -Force $stageDir }
New-Item -ItemType Directory -Force $stageDir | Out-Null

Copy-Item $dllPath $stageDir -Force
Copy-Item $manifestPath $stageDir -Force

$pkgVersion = (Get-Content $manifestPath -Raw | ConvertFrom-Json).version
$pkgPath = Join-Path $distDir "overgrid-discord-$pkgVersion.goplugin"
if (Test-Path $pkgPath) { Remove-Item -Force $pkgPath }

Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($stageDir, $pkgPath, [System.IO.Compression.CompressionLevel]::Optimal, $false)

$dllInfo = Get-Item $dllPath
$pkgInfo = Get-Item $pkgPath
Write-Host "Built successfully:" -ForegroundColor Green
Write-Host ("  DLL:      {0} ({1:N0} bytes)" -f $dllInfo.FullName, $dllInfo.Length)
Write-Host ("  Package:  {0} ({1:N0} bytes)" -f $pkgInfo.FullName, $pkgInfo.Length)
