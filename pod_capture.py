"""
POD HD500X audio streaming proof of concept (user mode, WinUSB + libusb).

v2: adds optional playback stream (silence on EP 0x02) and the vendor
init sequence used by the Linux snd-usb-line6 driver, to find out why
the POD stops sending audio after ~250 ms.

Requirements (run once):
    py -m pip install libusb1 libusb-package

Usage:
    py pod_capture.py                    # capture only (baseline)
    py pod_capture.py --out              # capture + silent playback stream
    py pod_capture.py --init             # vendor init, then capture
    py pod_capture.py --init --out       # both
    py pod_capture.py --seconds 20 ...

Play your guitar while it records.
"""

import argparse
import datetime as dt
import os
import sys
import time
import wave

import libusb_package

VID, PID = 0x0E41, 0x4159
AUDIO_IF, AUDIO_ALT = 0, 1
EP_AUDIO_IN, EP_AUDIO_OUT = 0x86, 0x02
RATE, CHANNELS, SAMPLE_BYTES = 48000, 2, 3
FRAME_BYTES = CHANNELS * SAMPLE_BYTES          # 6 bytes per stereo frame
PACKETS_PER_TRANSFER = 64
TRANSFERS_IN_FLIGHT = 4
FULL_SCALE = 8388608.0

VENDOR_OUT = 0x40   # vendor | device | host-to-device
VENDOR_IN = 0xC0    # vendor | device | device-to-host
STD_OUT = 0x00      # standard | device | host-to-device
REQ_LINE6 = 0x67
REQ_SET_FEATURE = 0x03


def load_usb1():
    lib_path = libusb_package.get_library_path()
    if lib_path:
        os.add_dll_directory(os.path.dirname(str(lib_path)))
    import ctypes
    import usb1  # noqa: E402  (import after DLL path is set)
    if lib_path:
        loader = ctypes.WinDLL if os.name == "nt" else ctypes.CDLL
        usb1.loadLibrary(loader(str(lib_path)))
    return usb1


def s24(b0, b1, b2):
    v = b0 | (b1 << 8) | (b2 << 16)
    return v - (1 << 24) if v & 0x800000 else v


def line6_read_data(handle, address, length, log):
    """Port of line6_read_data() from sound/usb/line6/driver.c (read-only)."""
    handle.controlWrite(VENDOR_OUT, REQ_LINE6, (length << 8) | 0x21,
                        address, b"", timeout=1000)
    got = 0xFF
    for _ in range(20):
        time.sleep(0.002)
        got = handle.controlRead(VENDOR_IN, REQ_LINE6, 0x0012, 0, 1,
                                 timeout=1000)[0]
        if got != 0xFF:
            break
    if got == 0xFF:
        log(f"    read 0x{address:04X}: timeout waiting for length")
        return None
    if got != length:
        log(f"    read 0x{address:04X}: length mismatch "
            f"(expected {length}, got {got})")
        return None
    return handle.controlRead(VENDOR_IN, REQ_LINE6, 0x0013, 0, length,
                              timeout=1000)


def vendor_init(handle, log):
    """Port of podhd_dev_start() + serial read. Every step is logged."""
    log("Vendor init:")
    try:
        handle.controlWrite(VENDOR_OUT, REQ_LINE6, 0x11, 0, b"", timeout=1000)
        fw = handle.controlRead(VENDOR_IN, REQ_LINE6, 0x11, 0, 3, timeout=1000)
        log(f"  firmware bytes: {bytes(fw).hex(' ')} "
            f"(=> {fw[0]}.{fw[1]:02d}.{fw[2]:02d}?)")
    except Exception as e:  # noqa: BLE001
        log(f"  firmware query failed: {e}")

    try:
        serial = line6_read_data(handle, 0x80D0, 4, log)
        if serial is not None:
            log(f"  serial bytes: {bytes(serial).hex(' ')} "
                f"(= {int.from_bytes(bytes(serial), 'little')})")
    except Exception as e:  # noqa: BLE001
        log(f"  serial read failed: {e}")

    for i in range(17):
        addr = 0xF000 + 0x08 * i
        try:
            data = line6_read_data(handle, addr, 8, log)
            if data is not None:
                log(f"  0x{addr:04X}: {bytes(data).hex(' ')}")
        except Exception as e:  # noqa: BLE001
            log(f"  0x{addr:04X}: failed: {e}")
            break

    try:
        handle.controlWrite(STD_OUT, REQ_SET_FEATURE, 1, 0, b"", timeout=1000)
        log("  SET_FEATURE(1) ok")
    except Exception as e:  # noqa: BLE001
        log(f"  SET_FEATURE(1) failed: {e}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seconds", type=float, default=10.0)
    parser.add_argument("--out", action="store_true",
                        help="also stream silence to the POD (EP 0x02)")
    parser.add_argument("--out-packet", type=int, default=0,
                        help="OUT bytes per microframe (default: endpoint max "
                             "packet, required by WinUSB)")
    parser.add_argument("--init", action="store_true",
                        help="run the Line 6 vendor init sequence first")
    args = parser.parse_args()

    usb1 = load_usb1()

    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.join(here, "diag")
    os.makedirs(out_dir, exist_ok=True)
    mode = "cap" + ("-out" if args.out else "") + ("-init" if args.init else "")
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    wav_path = os.path.join(out_dir, f"capture-{stamp}-{mode}.wav")
    log_path = os.path.join(out_dir, f"capture-{stamp}-{mode}.txt")
    log_file = open(log_path, "w", encoding="utf-8")

    def log(*a):
        line = " ".join(str(x) for x in a)
        print(line)
        log_file.write(line + "\n")
        log_file.flush()

    log(f"Mode: {mode}")
    stats = {
        "transfers": 0, "packets": 0, "empty": 0, "errors": 0,
        "bytes": 0, "odd_sizes": 0, "peak_l": 0, "peak_r": 0,
        "sizes": {}, "first_data": None, "last_data": None,
        "first_signal": None, "out_transfers": 0, "out_errors": 0,
    }
    chunks = []
    running = {"on": True}
    t0_box = {"t0": None}

    with usb1.USBContext() as ctx:
        handle = ctx.openByVendorIDAndProductID(VID, PID, skip_on_error=True)
        if handle is None:
            log("POD HD500X not found (is WinUSB bound and the POD on?).")
            sys.exit(1)

        ep_in = ep_out = None
        for setting in handle.getDevice().iterSettings():
            if (setting.getNumber() == AUDIO_IF
                    and setting.getAlternateSetting() == AUDIO_ALT):
                for e in setting.iterEndpoints():
                    if e.getAddress() == EP_AUDIO_IN:
                        ep_in = e
                    elif e.getAddress() == EP_AUDIO_OUT:
                        ep_out = e
        if ep_in is None:
            log("Audio endpoint 0x86 not found in interface 0 alt 1.")
            sys.exit(1)
        in_packet = ep_in.getMaxPacketSize()

        handle.claimInterface(AUDIO_IF)
        if args.init:
            vendor_init(handle, log)
        handle.setInterfaceAltSetting(AUDIO_IF, AUDIO_ALT)
        log(f"Interface {AUDIO_IF} alt {AUDIO_ALT} selected. Capturing "
            f"{args.seconds:.0f} s... play your guitar now.")

        def rel():
            return time.monotonic() - t0_box["t0"]

        def on_in(transfer):
            status = transfer.getStatus()
            if status == usb1.TRANSFER_COMPLETED:
                stats["transfers"] += 1
                for pkt_status, buf in transfer.iterISO():
                    stats["packets"] += 1
                    if pkt_status != 0:
                        stats["errors"] += 1
                        continue
                    n = len(buf)
                    stats["sizes"][n] = stats["sizes"].get(n, 0) + 1
                    if n == 0:
                        stats["empty"] += 1
                        continue
                    if stats["first_data"] is None:
                        stats["first_data"] = rel()
                    stats["last_data"] = rel()
                    if n % FRAME_BYTES:
                        stats["odd_sizes"] += 1
                    data = bytes(buf[: n - n % FRAME_BYTES])
                    stats["bytes"] += len(data)
                    chunks.append(data)
                    for i in range(0, len(data), FRAME_BYTES):
                        l = abs(s24(data[i], data[i + 1], data[i + 2]))
                        r = abs(s24(data[i + 3], data[i + 4], data[i + 5]))
                        if (l or r) and stats["first_signal"] is None:
                            stats["first_signal"] = rel()
                        stats["peak_l"] = max(stats["peak_l"], l)
                        stats["peak_r"] = max(stats["peak_r"], r)
            elif status != usb1.TRANSFER_CANCELLED:
                stats["errors"] += 1
                log(f"IN transfer status {status}")
            if running["on"]:
                try:
                    transfer.submit()
                except usb1.USBError as e:
                    log(f"IN resubmit failed: {e}")

        def on_out(transfer):
            status = transfer.getStatus()
            if status == usb1.TRANSFER_COMPLETED:
                stats["out_transfers"] += 1
            elif status != usb1.TRANSFER_CANCELLED:
                stats["out_errors"] += 1
                log(f"OUT transfer status {status}")
            if running["on"]:
                try:
                    transfer.submit()
                except usb1.USBError as e:
                    log(f"OUT resubmit failed: {e}")

        transfers = []
        for _ in range(TRANSFERS_IN_FLIGHT):
            t = handle.getTransfer(iso_packets=PACKETS_PER_TRANSFER)
            t.setIsochronous(
                EP_AUDIO_IN, in_packet * PACKETS_PER_TRANSFER,
                callback=on_in,
                iso_transfer_length_list=[in_packet] * PACKETS_PER_TRANSFER)
            transfers.append(t)
        if args.out:
            out_packet = args.out_packet or ep_out.getMaxPacketSize()
            log(f"OUT: {out_packet} bytes of silence per microframe on "
                f"EP 0x{EP_AUDIO_OUT:02X}")
            silence = bytearray(out_packet * PACKETS_PER_TRANSFER)
            for _ in range(TRANSFERS_IN_FLIGHT):
                t = handle.getTransfer(iso_packets=PACKETS_PER_TRANSFER)
                t.setIsochronous(
                    EP_AUDIO_OUT, silence, callback=on_out,
                    iso_transfer_length_list=[out_packet]
                    * PACKETS_PER_TRANSFER)
                transfers.append(t)

        t0_box["t0"] = time.monotonic()
        try:
            for t in transfers:
                t.submit()
        except usb1.USBError as e:
            log(f"Submit failed: {e}")
            sys.exit(1)

        t0 = t0_box["t0"]
        last = t0
        try:
            while time.monotonic() - t0 < args.seconds:
                ctx.handleEventsTimeout(tv=0.1)
                now = time.monotonic()
                if now - last >= 1.0:
                    last = now
                    log(f"  t={now - t0:4.1f}s packets={stats['packets']} "
                        f"bytes={stats['bytes']} out={stats['out_transfers']} "
                        f"peakL={stats['peak_l'] / FULL_SCALE:.3f} "
                        f"peakR={stats['peak_r'] / FULL_SCALE:.3f}")
        except KeyboardInterrupt:
            pass

        running["on"] = False
        for t in transfers:
            try:
                t.cancel()
            except usb1.USBError:
                pass
        end = time.monotonic() + 1.0
        while time.monotonic() < end and any(t.isSubmitted() for t in transfers):
            ctx.handleEventsTimeout(tv=0.1)

        try:
            handle.setInterfaceAltSetting(AUDIO_IF, 0)
            handle.releaseInterface(AUDIO_IF)
        except usb1.USBError:
            pass
        elapsed = time.monotonic() - t0

    audio = b"".join(chunks)
    with wave.open(wav_path, "wb") as w:
        w.setnchannels(CHANNELS)
        w.setsampwidth(SAMPLE_BYTES)
        w.setframerate(RATE)
        w.writeframes(audio)

    def fmt(v):
        return "never" if v is None else f"{v:.3f} s"

    frames = len(audio) // FRAME_BYTES
    log("\n=== Summary ===")
    log(f"Mode: {mode}   elapsed: {elapsed:.2f} s")
    log(f"IN transfers: {stats['transfers']}  packets: {stats['packets']}  "
        f"empty: {stats['empty']}  errors: {stats['errors']}  "
        f"sizes not multiple of 6: {stats['odd_sizes']}")
    if args.out:
        log(f"OUT transfers: {stats['out_transfers']}  "
            f"errors: {stats['out_errors']}")
    log(f"Packet sizes seen: {dict(sorted(stats['sizes'].items()))}")
    log(f"First data: {fmt(stats['first_data'])}  "
        f"last data: {fmt(stats['last_data'])}  "
        f"first non-zero sample: {fmt(stats['first_signal'])}")
    log(f"Audio bytes: {len(audio)}  frames: {frames}  "
        f"=> {frames / elapsed:.0f} Hz over whole run (target {RATE})")
    log(f"Peak L: {stats['peak_l'] / FULL_SCALE:.3f}  "
        f"Peak R: {stats['peak_r'] / FULL_SCALE:.3f}  (1.000 = full scale)")
    log(f"WAV: {wav_path}")
    log_file.close()


if __name__ == "__main__":
    main()
