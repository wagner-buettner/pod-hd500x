<#
.SYNOPSIS
  Starts hd500-editor so that it talks to the POD through pod-hub's named pipe
  instead of opening the USB device itself.

.DESCRIPTION
  1. Starts pod-hub.exe (in its own minimized window) unless its Control pipe
     already exists.
  2. Sets HD500_CTRL_SOCK=\\.\pipe\PodHD500xOpen.Control. hd500-editor's
     transport then connects to the pipe (the same framing as its macOS audio
     daemon) and never touches USB: no pipe resets, no USB port reset on close.
  3. Runs hd500-editor's local server (node app/server.mjs) in this window and
     prints its address (http://127.0.0.1:5230).

  Never let hd500-editor's driver assistant switch the POD to WinUSB: the
  ASIO driver needs libusbK (see docs and PROTOCOL.md).

.PARAMETER EditorDir
  hd500-editor clone (default: ..\hd500-editor next to this repository).

.PARAMETER HubExe
  pod-hub.exe to start (default: the build tree, then C:\Program Files\PodHD500xOpen).

.PARAMETER Trace
  Start pod-hub with --trace (records every control packet in diag\).
#>
param(
    [string]$EditorDir,
    [string]$HubExe,
    [switch]$Trace
)
$ErrorActionPreference = "Stop"
$repo = Split-Path $PSScriptRoot -Parent
$pipeName = "PodHD500xOpen.Control"
$pipe = "\\.\pipe\$pipeName"

function Test-HubPipe { [System.IO.Directory]::GetFiles("\\.\pipe\") -contains $pipe }

if (-not $EditorDir) { $EditorDir = Join-Path (Split-Path $repo -Parent) "hd500-editor" }
if (-not (Test-Path (Join-Path $EditorDir "app\server.mjs"))) {
    throw "hd500-editor not found in $EditorDir (use -EditorDir)."
}
$node = Get-Command node -ErrorAction SilentlyContinue
if (-not $node -and (Test-Path "C:\Program Files\nodejs\node.exe")) { $node = Get-Item "C:\Program Files\nodejs\node.exe" }
if (-not $node) { throw "Node.js (>= 22) not found." }
$nodePath = if ($node -is [System.Management.Automation.CommandInfo]) { $node.Source } else { $node.FullName }

if (Test-HubPipe) {
    Write-Host "pod-hub already running ($pipe)."
} else {
    if (-not $HubExe) {
        foreach ($c in @((Join-Path $repo "build\x64\Release\pod-hub.exe"),
                         "C:\Program Files\PodHD500xOpen\pod-hub.exe")) {
            if (Test-Path $c) { $HubExe = $c; break }
        }
    }
    if (-not $HubExe -or -not (Test-Path $HubExe)) { throw "pod-hub.exe not found (use -HubExe)." }
    $hubArgs = @()
    if ($Trace) { $hubArgs += "--trace" }
    Write-Host "Starting $HubExe $hubArgs"
    if ($hubArgs.Count) {
        Start-Process -FilePath $HubExe -ArgumentList $hubArgs -WindowStyle Minimized | Out-Null
    } else {
        Start-Process -FilePath $HubExe -WindowStyle Minimized | Out-Null
    }
    $deadline = (Get-Date).AddSeconds(10)
    while (-not (Test-HubPipe)) {
        if ((Get-Date) -gt $deadline) {
            throw "pod-hub did not create $pipe within 10 s (another owner? see %LOCALAPPDATA%\PodHD500xOpen\hub.log)."
        }
        Start-Sleep -Milliseconds 200
    }
    Write-Host "pod-hub is running."
}

$env:HD500_CTRL_SOCK = $pipe
Write-Host "HD500_CTRL_SOCK=$pipe"
Write-Host "Starting hd500-editor: open http://127.0.0.1:5230 (Ctrl+C stops the editor; pod-hub keeps running)."
Push-Location $EditorDir
try { & $nodePath app/server.mjs } finally { Pop-Location }
