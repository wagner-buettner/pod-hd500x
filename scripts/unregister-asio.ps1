# Unregisters and removes the "POD HD500X (Open)" ASIO driver.
# Run from an elevated PowerShell (Run as administrator).
$ErrorActionPreference = "Stop"

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
         ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw "Run this script from an elevated PowerShell (Run as administrator)." }

$dest = Join-Path $env:ProgramFiles "PodHD500xOpen"
$target = Join-Path $dest "pod_hd500x_asio.dll"
if (Test-Path $target) {
    $p = Start-Process regsvr32.exe -ArgumentList "/u", "/s", "`"$target`"" -Wait -PassThru
    if ($p.ExitCode -ne 0) { throw "regsvr32 /u failed with exit code $($p.ExitCode)" }
    try {
        Remove-Item $target -Force
        Remove-Item $dest -Force -ErrorAction SilentlyContinue
    } catch {
        Write-Warning "Unregistered, but $target is in use; delete it after closing the DAW."
    }
} else {
    Write-Warning "$target not found; removing registry keys only."
    Remove-Item "HKLM:\SOFTWARE\ASIO\POD HD500X (Open)" -Recurse -ErrorAction SilentlyContinue
    Remove-Item "HKLM:\SOFTWARE\Classes\CLSID\{B7597D84-C6D3-4B07-BE4D-A17C94338AA0}" -Recurse -ErrorAction SilentlyContinue
}
Write-Host "'POD HD500X (Open)' ASIO driver removed."
