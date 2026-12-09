# Builds the release ZIP for end users:
#   dist\PodHD500xOpen-<version>.zip
# containing the ASIO driver DLL, the double-click installer/uninstaller,
# README, LICENSE and third-party notices.
#
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1 -Version 1.0.0
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [switch]$SkipBuild
)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent

if (-not $SkipBuild) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "build.ps1")
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
}

$dll = Join-Path $root "build\x64\Release\pod_hd500x_asio.dll"
if (-not (Test-Path $dll)) { throw "Driver DLL not found: $dll (is ASIOSDK\ present?)" }
$libusbLicense = Join-Path $root "build\x64\vcpkg_installed\x64-windows-static\share\libusb\copyright"
if (-not (Test-Path $libusbLicense)) { throw "libusb license not found: $libusbLicense" }

$name = "PodHD500xOpen-$Version"
$dist = Join-Path $root "dist"
$stage = Join-Path $dist $name
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force $stage | Out-Null

Copy-Item $dll $stage
foreach ($f in "install.cmd", "install.ps1", "uninstall.cmd", "uninstall.ps1", "README.txt") {
    Copy-Item (Join-Path $root "installer\$f") $stage
}
Copy-Item (Join-Path $root "LICENSE") (Join-Path $stage "LICENSE.txt")

$notices = @"
Third-party components in pod_hd500x_asio.dll
=============================================

libusb 1.0 (statically linked)
  https://libusb.info - source: https://github.com/libusb/libusb
  License: GNU Lesser General Public License v2.1 (full text below).
  The complete source of this driver is available under GPLv3 at
  https://github.com/wagner-buettner/pod-hd500x, so the combined work can be
  rebuilt with a modified libusb.

Steinberg ASIO SDK 2.3 (interface code compiled into the driver)
  https://www.steinberg.net/developers/
  Used under its GNU General Public License v3 licensing option.
  ASIO is a trademark of Steinberg Media Technologies GmbH.

Runtime requirement (not included): libusbK, installed by Zadig
  https://github.com/mcuee/libusbk - https://zadig.akeo.ie/

-----------------------------------------------------------------------------
libusb license (GNU LGPL v2.1)
-----------------------------------------------------------------------------

"@
$notices + (Get-Content $libusbLicense -Raw) | Set-Content (Join-Path $stage "THIRD-PARTY-NOTICES.txt") -Encoding UTF8

$zip = Join-Path $dist "$name.zip"
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash
Write-Host "Package: $zip"
Write-Host "SHA256:  $hash"
Get-ChildItem $stage | Select-Object Name, Length | Format-Table -AutoSize
