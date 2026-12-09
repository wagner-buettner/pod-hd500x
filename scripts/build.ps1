# Configure and build with CMake presets.
# Uses the vcpkg bundled with Visual Studio 2026 unless VCPKG_ROOT is set.
param([ValidateSet("debug", "release")][string]$Config = "release")
$ErrorActionPreference = "Stop"
if (-not $env:VCPKG_ROOT) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -prerelease -products * -property installationPath
    $env:VCPKG_ROOT = Join-Path $vs "VC\vcpkg"
}
Set-Location (Split-Path $PSScriptRoot -Parent)
cmake --preset x64
if ($LASTEXITCODE) { exit $LASTEXITCODE }
cmake --build --preset $Config
exit $LASTEXITCODE
