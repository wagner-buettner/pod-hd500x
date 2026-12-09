# Removes the "POD HD500X (Open)" ASIO driver.
# Started by uninstall.cmd (double-click). Asks for administrator rights itself.
$ErrorActionPreference = "Stop"

function Test-Admin {
    ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
    ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

if (-not (Test-Admin)) {
    $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    try {
        Start-Process powershell.exe -Verb RunAs -ArgumentList $argList -Wait
    } catch {
        Write-Host "Administrator rights are required to remove an ASIO driver." -ForegroundColor Red
        Read-Host "Press Enter to close"
    }
    exit
}

$ok = $true
try {
    Write-Host "POD HD500X (Open) ASIO driver - uninstaller" -ForegroundColor Cyan
    Write-Host ""
    $dest = Join-Path $env:ProgramFiles "PodHD500xOpen"
    $target = Join-Path $dest "pod_hd500x_asio.dll"
    if (Test-Path $target) {
        $p = Start-Process regsvr32.exe -ArgumentList "/u", "/s", "`"$target`"" -Wait -PassThru
        if ($p.ExitCode -ne 0) { throw "regsvr32 /u failed with exit code $($p.ExitCode)." }
    }
    # Remove leftovers even if the DLL is already gone.
    Remove-Item "HKLM:\SOFTWARE\ASIO\POD HD500X (Open)" -Recurse -ErrorAction SilentlyContinue
    Remove-Item "HKLM:\SOFTWARE\Classes\CLSID\{B7597D84-C6D3-4B07-BE4D-A17C94338AA0}" -Recurse -ErrorAction SilentlyContinue
    try {
        if (Test-Path $target) { Remove-Item $target -Force }
    } catch {
        Write-Host "The driver is unregistered, but $target is still in use." -ForegroundColor Yellow
        Write-Host "Close your DAW and delete the folder $dest manually." -ForegroundColor Yellow
    }
    # The uninstaller may be running from $dest: remove the folder after this window closes.
    if ((Test-Path $dest) -and -not (Test-Path $target)) {
        Start-Process cmd.exe -ArgumentList "/c timeout /t 2 >nul & rmdir /s /q `"$dest`"" -WindowStyle Hidden
    }
    Write-Host "'POD HD500X (Open)' ASIO driver removed." -ForegroundColor Green
    Write-Host "Settings under HKCU\Software\PodHD500xOpen and the log in %LOCALAPPDATA%\PodHD500xOpen were kept."
} catch {
    $ok = $false
    Write-Host ""
    Write-Host "Uninstall failed: $($_.Exception.Message)" -ForegroundColor Red
}
Write-Host ""
Read-Host "Press Enter to close"
if (-not $ok) { exit 1 }
