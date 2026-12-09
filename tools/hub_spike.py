"""Spike S1 (EDITOR-PLAN.md): own only the POD's control interface.

Claims interface 1 (bulk EP 0x01 / 0x81) and nothing else: it never claims or
touches interface 0 (audio). It sends the monitor level message every N
seconds and keeps a 64-byte bulk read pending on EP 0x81, printing every
packet with a timestamp and a light header decode. Everything is also written
to diag/spike-YYYYMMDD-HHMMSS.txt.

Used next to `pod-host --no-control` to learn what libusbK allows when two
processes share the POD (see EDITOR-PLAN.md, Phase 1, S1).

    py -m pip install libusb1 libusb-package
    py tools/hub_spike.py [--seconds S] [--monitor-every S] [--monitor PCT]

It only ever sends the monitor level message; it never sends editor commands.
"""

import argparse
import datetime as dt
import os
import struct
import sys
import threading
import time
from pathlib import Path

import libusb_package

VID, PID = 0x0E41, 0x4159
CTRL_IF, EP_CTRL_OUT, EP_CTRL_IN = 1, 0x01, 0x81
PACKET = 64


def load_usb1():
    lib_path = libusb_package.get_library_path()
    if lib_path:
        os.add_dll_directory(os.path.dirname(str(lib_path)))
    import ctypes
    import usb1  # noqa: E402  (import after the DLL path is set)
    if lib_path:
        usb1.loadLibrary(ctypes.WinDLL(str(lib_path)))
    return usb1


def monitor_level_message(level_pct):
    """Port of podhd_set_monitor_level() (Linux sound/usb/line6/podhd.c)."""
    level = max(0.0, min(1.0, level_pct / 100.0))
    header = bytes([0x0C, 0x00, 0x01, 0x00, 0x02, 0x00, 0x04, 0x41,
                    0x04, 0x00, 0x13, 0x00])
    return header + struct.pack("<f", level)


def describe(pkt):
    """Short decode of one bulk packet: [n][0][t][0] header, and for a first
    packet (t=1) word0/word1 of the message (size, address, CMD)."""
    if len(pkt) < 4:
        return "short"
    n, t = pkt[0], pkt[2]
    kind = {1: "first", 4: "cont"}.get(t, f"t={t}")
    s = f"n={n} {kind}"
    if t == 1 and len(pkt) >= 12:
        w0, w1 = struct.unpack_from("<II", pkt, 4)
        words = (w0 & 0xFFFF) + 1
        s += f" words={words} ({words * 4} B) w0={w0:08x} w1={w1:08x} cmd=0x{w1 >> 24:02x}"
        if len(pkt) >= 4 + 4 * 5 and words == 5:
            idx, = struct.unpack_from("<I", pkt, 16)
            val, = struct.unpack_from("<f", pkt, 20)
            s += f" idx={idx} f32={val:.4f} (x255={val * 255:.2f})"
    return s


def find_diag_dir():
    here = Path(__file__).resolve().parent
    for p in [here, *here.parents]:
        if (p / "PROTOCOL.md").exists():
            return p / "diag"
    return Path.cwd() / "diag"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--seconds", type=float, default=0, help="run time (0 = until Ctrl+C)")
    ap.add_argument("--monitor-every", type=float, default=5.0,
                    help="resend the monitor level every S seconds (0 = only once at start, "
                         "negative = never)")
    ap.add_argument("--monitor", type=float, default=100.0, help="monitor level in percent")
    args = ap.parse_args()

    diag = find_diag_dir()
    diag.mkdir(exist_ok=True)
    log_path = diag / f"spike-{dt.datetime.now():%Y%m%d-%H%M%S}.txt"
    log_file = open(log_path, "w", encoding="utf-8")
    t0 = time.perf_counter()
    lock = threading.Lock()

    def log(msg):
        line = f"[{time.perf_counter() - t0:9.3f} s] {msg}"
        with lock:
            print(line, flush=True)
            log_file.write(line + "\n")
            log_file.flush()

    log(f"hub_spike: control interface only; log {log_path}")
    log(f"args: seconds={args.seconds} monitor_every={args.monitor_every} monitor={args.monitor}%")

    usb1 = load_usb1()
    stop = threading.Event()
    with usb1.USBContext() as ctx:
        handle = ctx.openByVendorIDAndProductID(VID, PID)
        if handle is None:
            log("POD HD500X not found or not openable (POD on? libusbK bound?)")
            return 1
        try:
            handle.claimInterface(CTRL_IF)
        except usb1.USBError as e:
            log(f"claim interface 1 FAILED: {e!r}")
            handle.close()
            return 2
        log("claimed interface 1 (interface 0 untouched)")

        stats = {"rx": 0, "rx_bytes": 0, "rx_err": 0, "tx_ok": 0, "tx_fail": 0}

        def reader():
            while not stop.is_set():
                try:
                    data = bytes(handle.bulkRead(EP_CTRL_IN, PACKET, timeout=200))
                except usb1.USBErrorTimeout:
                    continue
                except usb1.USBError as e:
                    stats["rx_err"] += 1
                    log(f"ctrl read error {e!r}")
                    time.sleep(0.2)
                    continue
                stats["rx"] += 1
                stats["rx_bytes"] += len(data)
                if not data:
                    log("ctrl IN 0 bytes (zero-length packet)")
                else:
                    log(f"ctrl IN {len(data):2d} B: {data.hex(' ')}  | {describe(data)}")

        def send_monitor():
            msg = monitor_level_message(args.monitor)
            try:
                n = handle.bulkWrite(EP_CTRL_OUT, msg, timeout=1000)
                stats["tx_ok"] += 1
                log(f"monitor level {args.monitor:.0f}% sent ({n} B)")
            except usb1.USBError as e:
                stats["tx_fail"] += 1
                log(f"monitor level send FAILED: {e!r}")

        th = threading.Thread(target=reader, daemon=True)
        th.start()
        if args.monitor_every >= 0:
            send_monitor()
        next_mon = time.perf_counter() + args.monitor_every if args.monitor_every > 0 else None
        next_stat = time.perf_counter() + 10
        try:
            while True:
                now = time.perf_counter()
                if args.seconds and now - t0 >= args.seconds:
                    break
                if next_mon is not None and now >= next_mon:
                    send_monitor()
                    next_mon += args.monitor_every
                if now >= next_stat:
                    log(f"stats: {stats}")
                    next_stat += 10
                time.sleep(0.02)
        except KeyboardInterrupt:
            log("Ctrl+C")
        stop.set()
        th.join(timeout=1)
        log(f"final stats: {stats}")
        handle.releaseInterface(CTRL_IF)
        handle.close()
    log_file.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
