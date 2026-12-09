POD HD500X (Open) - ASIO driver for Windows 10/11
==================================================

An open, user-mode ASIO driver for the Line 6 POD HD500X. It works with
Windows 11 Memory Integrity (Core Isolation) turned on and needs nothing
from Line 6.

Project page, source code and help:
https://github.com/wagner-buettner/pod-hd500x


Installation (about 5 minutes, done once)
-----------------------------------------

Before you start: if the old Line 6 driver is installed, uninstall it first
(Settings > Apps). Connect the POD HD500X by USB and turn it on.

Step 1 - Give the POD the libusbK driver (with Zadig)

  1. Download Zadig from https://zadig.akeo.ie/ and run it.
  2. Menu Options > check "List All Devices".
  3. In the device list, select the POD HD500X (USB ID 0E41 4159).
  4. In the box to the right of the green arrow, choose "libusbK".
     Do NOT choose WinUSB: it does not work with this driver.
  5. Click "Replace Driver" (or "Install Driver") and wait for it to finish.

Step 2 - Install the ASIO driver

  1. Extract this whole ZIP to a folder.
  2. Close your DAW.
  3. Double-click install.cmd and accept the administrator prompt.
     The installer checks the POD, copies the driver to
     C:\Program Files\PodHD500xOpen and registers it.

Step 3 - Use it

  In your DAW, choose the ASIO driver "POD HD500X (Open)":
  2 inputs, 2 outputs, 48 kHz, buffer sizes 64 to 1024 samples.


Removing
--------

Double-click uninstall.cmd (here, or in C:\Program Files\PodHD500xOpen).
To give the POD back to another driver later, use Windows Device Manager.


Troubleshooting
---------------

- "Error initializing ASIO driver" in the DAW: the POD is off, not
  connected, not bound to libusbK, or another program is using it (only
  one program at a time).
- Log file: %LOCALAPPDATA%\PodHD500xOpen\asio-driver.log
- Rare clicks: Windows itself sometimes pauses for 10-20 ms (power
  management). Set Windows power mode to "Best performance" while
  recording. See the project page for more settings.


License
-------

GNU General Public License v3.0 (LICENSE.txt). Source code:
https://github.com/wagner-buettner/pod-hd500x
Third-party components: THIRD-PARTY-NOTICES.txt.

This project is not affiliated with Line 6, Yamaha Guitar Group or
Steinberg. ASIO is a trademark of Steinberg Media Technologies GmbH.

Author: Wagner Buettner - https://www.linkedin.com/in/wagner-buettner/
