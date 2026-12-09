# POD HD500X Open Driver

An open, user-mode ASIO driver for the **Line 6 POD HD500X** on Windows 11,
written from scratch on top of **libusbK**.

Created by **Wagner Buettner**:
[LinkedIn](https://www.linkedin.com/in/wagner-buettner/).

**[Download the driver (latest release)](https://github.com/wagner-buettner/pod-hd500x/releases/latest)**.
Installing takes about 5 minutes; see [Quick start](#quick-start).

## Why this project exists

The POD HD500X is a great guitar multi-effects processor and USB audio
interface. Its Windows driver, however, was never updated for current
Windows versions:

- The official Line 6 driver is an old kernel-mode driver. On Windows 10 it
  became unreliable. On **Windows 11** it is blocked by **Memory Integrity**
  (Core Isolation / HVCI), which is on by default on new machines.
- Forcing it to load means turning off a core Windows security feature. Even
  then, the old kernel driver can crash the system with blue screens.
- Line 6 has no updated driver for the HD500X, so on a modern PC the unit
  can no longer work as an audio interface.

This project gives the POD HD500X a working driver on modern Windows. It
needs **no kernel code of its own**: it uses the signed, generic libusbK
driver and does everything else in user mode. Memory Integrity can stay on,
and nothing from Line 6 has to be installed.

**With this driver, POD HD500X owners can use their unit again on Windows 11
as a low-latency ASIO audio interface:** record, monitor and play back in
any ASIO host (tested with Reaper), at buffer sizes down to 64 frames.

> **Status:** works on the author's machine (Windows 11, Reaper 7). Tested
> with one POD HD500X only. Use at your own risk. Reports from other users
> and setups are welcome.

## Quick start

For users who just want to use the POD HD500X on Windows 10/11. No building
needed.

1. If the old Line 6 driver is installed, uninstall it. Connect the POD by
   USB and turn it on.
2. **Bind the POD to libusbK with [Zadig](https://zadig.akeo.ie/):**
   - menu *Options*: check *List All Devices*;
   - select the POD HD500X (USB ID `0E41 4159`);
   - choose **libusbK** as the target driver (not WinUSB);
   - click *Replace Driver*.
3. **Download** `PodHD500xOpen-<version>.zip` from the
   [latest release](https://github.com/wagner-buettner/pod-hd500x/releases/latest)
   and extract it.
4. Close your DAW, then **double-click `install.cmd`** and accept the
   administrator prompt. It checks that the POD is on libusbK, then copies
   and registers the driver.
5. In your DAW, choose the ASIO driver **POD HD500X (Open)**.

To remove it, double-click `uninstall.cmd`. A copy is also kept in
`C:\Program Files\PodHD500xOpen`.

## Features

- ASIO driver **"POD HD500X (Open)"**: 2 inputs / 2 outputs, 48 kHz,
  24-bit, buffer sizes 64-1024 frames.
- Full duplex with implicit feedback: playback follows the POD's own clock,
  so there is no drift.
- Hot-unplug handling: the driver asks the host to reset when the POD goes
  away and reopens cleanly when it comes back.
- Two USB backends: `usbk` (default; libusbK.dll called directly) and
  `libusb` (libusb 1.0 on top of libusbK).
- Diagnostics: per-10-second statistics in a log file. They show USB stalls,
  late playback transfers and system-wide pauses.
- Console tools: `pod-host` (full-duplex test with metrics and WAV capture),
  `asio-test` (minimal ASIO host), `usb-smoke` (device check).

The USB protocol findings (endpoints, monitor level message, streaming
rules, quirks) are documented in [PROTOCOL.md](PROTOCOL.md).

## Requirements

- Windows 10/11 x64.
- A POD HD500X bound to the **libusbK** driver with
  [Zadig](https://zadig.akeo.ie/). **WinUSB does not work**: it cannot send
  variable-sized isochronous OUT packets.
- Do not install the Line 6 driver on the same machine.
- To build: Visual Studio 2022 or newer with the C++ workload, CMake, and the
  vcpkg that ships with Visual Studio (libusb is fetched in manifest mode).
- The **Steinberg ASIO SDK 2.3**, downloaded separately (see below). It is
  not part of this repository.

## Building

1. Download the ASIO SDK from Steinberg
   (<https://www.steinberg.net/developers/> or
   <https://github.com/steinbergmedia/asiosdk>) and extract it so that
   `ASIOSDK/common/asio.h` exists in the repository root. Without the SDK only
   the USB engine and console tools are built.
2. Build:

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build.ps1
   ```

   Outputs go to `build\x64\Release\`.

## Installing a driver you built yourself

From an elevated PowerShell in the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\register-asio.ps1
```

This copies the DLL to `C:\Program Files\PodHD500xOpen` and registers it.
Close your DAW first. To remove it, run `scripts\unregister-asio.ps1`.

To build the release ZIP (driver + double-click installer + notices):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package.ps1 -Version 1.0.0
```

In the DAW, choose the ASIO driver **POD HD500X (Open)**.

## Settings and log

Settings are DWORD values under `HKCU\Software\PodHD500xOpen\Asio`. The
driver reads them when it loads.

| Value | Default | Meaning |
|---|---|---|
| `Backend` | 1 | 1 = usbk (libusbK.dll direct), 0 = libusb |
| `InTransfers` | 64 | capture transfers in flight (no latency cost) |
| `OutTransfers` | 8 | playback transfers in flight, 1 ms each (output latency) |
| `SafetyFrames` | 64 | extra playback cushion (output latency) |
| `PreferredBuffer` | 128 | preferred ASIO buffer size |
| `MonitorResendSec` | 5 | resend the monitor level message every N s (0 = off) |
| `Dither` | 1 | ±1 LSB on the output |

Log file: `%LOCALAPPDATA%\PodHD500xOpen\asio-driver.log`.

If you hear rare clicks, check `syslate_ms` in the log. When it matches the
USB gap, Windows itself paused (see PROTOCOL.md). In that case, set the
power mode to *Best performance*, or raise `SafetyFrames` (for example to
1024, which adds about 21 ms of output latency).

## Python experiments

`pod_probe.py`, `pod_capture.py` and `pod_duplex.py` are the original
protocol experiments. They need `pip install pyusb libusb-package`.

## Disclaimer

This is an independent project. It is not affiliated with, endorsed by or
supported by Line 6, Yamaha Guitar Group or Steinberg. "Line 6" and
"POD" are trademarks of their respective owners. ASIO is a trademark and
software of Steinberg Media Technologies GmbH.

## Author

**Wagner Buettner**:
[linkedin.com/in/wagner-buettner](https://www.linkedin.com/in/wagner-buettner/)

Bug reports and test results from other POD HD500X owners are welcome in the
[issues](https://github.com/wagner-buettner/pod-hd500x/issues).

## License

GNU General Public License v3.0, see [LICENSE](LICENSE). The ASIO driver is
built against the Steinberg ASIO SDK under its GPLv3 licensing option.
