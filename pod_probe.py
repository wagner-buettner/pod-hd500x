"""
POD HD500X probe (read-only).

1. Dumps the USB descriptors (interfaces, alt settings, endpoints).
2. Listens on the control/interrupt IN endpoint and logs every packet,
   so we can see what the POD sends when you change presets or turn knobs.

Nothing is written to the device except a standard SET_INTERFACE on the
control interface. Safe to run: worst case it errors out in user mode.

Requirements (run once):
    py -m pip install pyusb libusb-package

Prerequisite: WinUSB bound to the POD HD500X (via Zadig).

Usage:
    py pod_probe.py            # descriptors + 30 s listen
    py pod_probe.py --listen 60
"""

import argparse
import datetime as dt
import os
import sys
import time

import usb.core
import usb.util
import libusb_package

VID, PID = 0x0E41, 0x4159
EP_TYPES = {0: "control", 1: "isochronous", 2: "bulk", 3: "interrupt"}


class Tee:
    def __init__(self, path):
        self.f = open(path, "w", encoding="utf-8")

    def __call__(self, *args):
        line = " ".join(str(a) for a in args)
        print(line)
        self.f.write(line + "\n")
        self.f.flush()


def dump_descriptors(dev, log):
    log(f"Device: VID={dev.idVendor:04X} PID={dev.idProduct:04X} "
        f"bcdUSB={dev.bcdUSB:04X} bcdDevice={dev.bcdDevice:04X} "
        f"class={dev.bDeviceClass:02X} speed={dev.speed}")
    for field, label in (("iManufacturer", "Manufacturer"),
                         ("iProduct", "Product"),
                         ("iSerialNumber", "Serial")):
        idx = getattr(dev, field)
        if idx:
            try:
                log(f"  {label}: {usb.util.get_string(dev, idx)}")
            except Exception as e:  # noqa: BLE001
                log(f"  {label}: <error {e}>")

    for cfg in dev:
        log(f"Configuration {cfg.bConfigurationValue}: "
            f"{cfg.bNumInterfaces} interfaces, maxPower={cfg.bMaxPower * 2} mA")
        for intf in cfg:
            log(f"  Interface {intf.bInterfaceNumber} alt {intf.bAlternateSetting}: "
                f"class={intf.bInterfaceClass:02X} sub={intf.bInterfaceSubClass:02X} "
                f"proto={intf.bInterfaceProtocol:02X} endpoints={intf.bNumEndpoints}")
            for ep in intf:
                addr = ep.bEndpointAddress
                direction = "IN " if addr & 0x80 else "OUT"
                etype = EP_TYPES[ep.bmAttributes & 0x03]
                log(f"    EP 0x{addr:02X} {direction} {etype:<11} "
                    f"maxPacket={ep.wMaxPacketSize} interval={ep.bInterval}")


def find_ctrl_in_endpoint(dev):
    """Prefer interrupt/bulk IN endpoints that are not isochronous (audio)."""
    for cfg in dev:
        for intf in cfg:
            for ep in intf:
                addr = ep.bEndpointAddress
                etype = ep.bmAttributes & 0x03
                if addr & 0x80 and etype in (2, 3):
                    return intf.bInterfaceNumber, intf.bAlternateSetting, ep
    return None


def listen(dev, seconds, log):
    found = find_ctrl_in_endpoint(dev)
    if not found:
        log("No interrupt/bulk IN endpoint found; skipping listen.")
        return
    ifnum, alt, ep = found
    log(f"\nListening on EP 0x{ep.bEndpointAddress:02X} "
        f"(interface {ifnum} alt {alt}) for {seconds} s.")
    log("Now: change presets, turn knobs, press footswitches, move the pedal.\n")

    try:
        usb.util.claim_interface(dev, ifnum)
        if alt:
            dev.set_interface_altsetting(interface=ifnum, alternate_setting=alt)
    except Exception as e:  # noqa: BLE001
        log(f"Could not claim/set interface {ifnum}: {e}")
        return

    end = time.monotonic() + seconds
    count = 0
    while time.monotonic() < end:
        try:
            data = dev.read(ep.bEndpointAddress, ep.wMaxPacketSize, timeout=500)
        except usb.core.USBTimeoutError:
            continue
        except usb.core.USBError as e:
            log(f"USB error: {e}")
            time.sleep(0.2)
            continue
        count += 1
        ts = dt.datetime.now().strftime("%H:%M:%S.%f")[:-3]
        log(f"{ts} len={len(data):3d}  {bytes(data).hex(' ')}")
    log(f"\nDone. {count} packets received.")
    usb.util.release_interface(dev, ifnum)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--listen", type=int, default=30,
                        help="seconds to listen on the control endpoint (0 = skip)")
    args = parser.parse_args()

    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.join(here, "diag")
    os.makedirs(out_dir, exist_ok=True)
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    log = Tee(os.path.join(out_dir, f"probe-{stamp}.txt"))

    backend = libusb_package.get_libusb1_backend()
    dev = usb.core.find(idVendor=VID, idProduct=PID, backend=backend)
    if dev is None:
        log("POD HD500X not found. Is it connected and is WinUSB bound (Zadig)?")
        sys.exit(1)

    dump_descriptors(dev, log)
    if args.listen > 0:
        listen(dev, args.listen, log)
    log(f"\nLog saved to {log.f.name}")


if __name__ == "__main__":
    main()
