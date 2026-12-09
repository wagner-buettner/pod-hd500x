# Installs the "POD HD500X (Open)" ASIO driver from this folder.
# Started by install.cmd (double-click). Asks for administrator rights itself.
$ErrorActionPreference = "Stop"

function Test-Admin {
    ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
    ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

if (-not (Test-Admin)) {
    # Relaunch elevated and wait; the elevated window shows the result.
    $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    try {
        Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait
    } catch {
        Write-Host "Administrator rights are required to install an ASIO driver." -ForegroundColor Red
        Read-Host "Press Enter to close"
    }
    exit
}

$ok = $true
try {
    Write-Host "POD HD500X (Open) ASIO driver - installer" -ForegroundColor Cyan
    Write-Host ""

    $dll = Join-Path $PSScriptRoot "pod_hd500x_asio.dll"
    if (-not (Test-Path $dll)) { throw "pod_hd500x_asio.dll not found next to this script. Extract the whole ZIP first." }

    # 1. libusbK (installed by Zadig) and the POD's current driver.
    $libusbK = Join-Path $env:windir "System32\libusbK.dll"
    $pod = Get-PnpDevice -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -like "USB\VID_0E41&PID_4159*" } | Select-Object -First 1
    $service = $null
    if ($pod) {
        $service = (Get-PnpDeviceProperty -InstanceId $pod.InstanceId -KeyName DEVPKEY_Device_Service `
                    -ErrorAction SilentlyContinue).Data
    }
    if (-not (Test-Path $libusbK)) {
        Write-Host "WARNING: libusbK is not installed. Bind the POD to libusbK with Zadig" -ForegroundColor Yellow
        Write-Host "         (see README.txt), otherwise the driver cannot reach the POD." -ForegroundColor Yellow
    } elseif (-not $pod) {
        Write-Host "Note: no POD HD500X has been seen on this PC yet. Connect it and bind it to" -ForegroundColor Yellow
        Write-Host "      libusbK with Zadig (see README.txt) before using the driver." -ForegroundColor Yellow
    } elseif ($service -ne "libusbK") {
        Write-Host "WARNING: the POD HD500X uses the driver '$service', not libusbK." -ForegroundColor Yellow
        Write-Host "         Replace it with libusbK using Zadig (see README.txt)." -ForegroundColor Yellow
    } else {
        Write-Host "POD HD500X found and bound to libusbK." -ForegroundColor Green
    }
    Write-Host ""

    # 2. Copy the DLL to Program Files and register it.
    $dest = Join-Path $env:ProgramFiles "PodHD500xOpen"
    New-Item -ItemType Directory -Force $dest | Out-Null
    $target = Join-Path $dest "pod_hd500x_asio.dll"
    try {
        Copy-Item $dll $target -Force
    } catch {
        throw "Cannot replace $target. Close your DAW (and any program using the ASIO driver) and run the installer again."
    }
    Unblock-File $target -ErrorAction SilentlyContinue
    Copy-Item (Join-Path $PSScriptRoot "uninstall.ps1") $dest -Force -ErrorAction SilentlyContinue
    Copy-Item (Join-Path $PSScriptRoot "uninstall.cmd") $dest -Force -ErrorAction SilentlyContinue

    $p = Start-Process regsvr32.exe -ArgumentList "/s", "`"$target`"" -Wait -PassThru
    if ($p.ExitCode -ne 0) { throw "regsvr32 failed with exit code $($p.ExitCode)." }
    if (-not (Test-Path "HKLM:\SOFTWARE\ASIO\POD HD500X (Open)")) { throw "Registration did not create the ASIO entry." }

    Write-Host "Installed: $target" -ForegroundColor Green
    Write-Host ""
    Write-Host "Next: open your DAW and choose the ASIO driver 'POD HD500X (Open)'."
    Write-Host "To remove it later, run uninstall.cmd (also copied to $dest)."
} catch {
    $ok = $false
    Write-Host ""
    Write-Host "Installation failed: $($_.Exception.Message)" -ForegroundColor Red
}
Write-Host ""
Read-Host "Press Enter to close"
if (-not $ok) { exit 1 }
