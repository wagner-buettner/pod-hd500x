# Installs and registers the "POD HD500X (Open)" ASIO driver.
# Run from an elevated PowerShell (Run as administrator).
# Copies the DLL to "C:\Program Files\PodHD500xOpen" so rebuilding or cleaning
# build/ does not break the registered driver, then runs regsvr32.
param([string]$Dll = "$PSScriptRoot\..\build\x64\Release\pod_hd500x_asio.dll")
$ErrorActionPreference = "Stop"

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
         ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw "Run this script from an elevated PowerShell (Run as administrator)." }
if (-not (Test-Path $Dll)) { throw "DLL not found: $Dll (build first: scripts\build.ps1)" }

$dest = Join-Path $env:ProgramFiles "PodHD500xOpen"
New-Item -ItemType Directory -Force $dest | Out-Null
$target = Join-Path $dest "pod_hd500x_asio.dll"
try {
    Copy-Item $Dll $target -Force
} catch {
    throw "Cannot overwrite $target - close every program that uses the ASIO driver (DAW) and retry."
}

$p = Start-Process regsvr32.exe -ArgumentList "/s", "`"$target`"" -Wait -PassThru
if ($p.ExitCode -ne 0) { throw "regsvr32 failed with exit code $($p.ExitCode)" }

$key = "HKLM:\SOFTWARE\ASIO\POD HD500X (Open)"
if (-not (Test-Path $key)) { throw "Registration did not create $key" }
$clsid = (Get-ItemProperty $key).CLSID
$server = (Get-ItemProperty "HKLM:\SOFTWARE\Classes\CLSID\$clsid\InprocServer32").'(default)'
Write-Host "Registered 'POD HD500X (Open)' CLSID $clsid"
Write-Host "InprocServer32: $server"
