"""
POD HD500X full-duplex test (libusbK + libusb).

  - Plays a 440 Hz sine (or silence) to the POD on EP 0x02 with
    frame-accurate packet sizes.
  - Captures the guitar from EP 0x86 into a WAV file at the same time.
  - OUT packet sizes follow the IN packet sizes ("implicit feedback"),
    so playback stays locked to the POD's own clock.

Requires the POD to be bound to libusbK (Zadig). WinUSB cannot send
variable-sized isochronous OUT packets.

Usage:
    py pod_duplex.py                 # 10 s, 440 Hz at -20 dBFS
    py pod_duplex.py --seconds 20 --freq 220 --level -26
    py pod_duplex.py --silence       # duplex with silent playback

TURN THE VOLUME DOWN before the first run.
"""

import argparse
import collections
import datetime as dt
import math
import os
import struct
import sys
import time
import wave

import libusb_package

VID, PID = 0x0E41, 0x4159
AUDIO_IF, AUDIO_ALT = 0, 1
EP_AUDIO_IN, EP_AUDIO_OUT = 0x86, 0x02
RATE, CHANNELS, SAMPLE_BYTES = 48000, 2, 3
FRAME_BYTES = CHANNELS * SAMPLE_BYTES
NOMINAL_FRAMES = RATE // 8000                  # 6 frames per microframe
PACKETS_PER_TRANSFER = 64
TRANSFERS_IN_FLIGHT = 4
FULL_SCALE = 8388608.0
MAX_FEEDBACK_BACKLOG = 8 * PACKETS_PER_TRANSFER
CTRL_IF, EP_CTRL_OUT, EP_CTRL_IN = 1, 0x01, 0x81


def monitor_level_message(level_pct):
    """Port of podhd_set_monitor_level() (Linux sound/usb/line6/podhd.c).

    16-byte chunked message on the bulk control endpoint; the last four
    bytes are the level as a little-endian float32 between 0.0 and 1.0.
    """
    level = max(0.0, min(1.0, level_pct / 100.0))
    header = bytes([0x0C, 0x00, 0x01, 0x00, 0x02, 0x00, 0x04, 0x41,
                    0x04, 0x00, 0x13, 0x00])
    return header + struct.pack("<f", level)


def drain_ctrl(handle, usb1, log, label, tries=5):
    for _ in range(tries):
        try:
            data = handle.bulkRead(EP_CTRL_IN, 512, timeout=200)
        except usb1.USBErrorTimeout:
            continue
        except usb1.USBError as e:
            log(f"  {label}: ctrl read error {e}")
            return
        log(f"  {label}: ctrl IN {len(data):3d} bytes: {bytes(data).hex(' ')}")


def load_usb1():
    lib_path = libusb_package.get_library_path()
    if lib_path:
        os.add_dll_directory(os.path.dirname(str(lib_path)))
    import ctypes
    import usb1  # noqa: E402
    if lib_path:
        loader = ctypes.WinDLL if os.name == "nt" else ctypes.CDLL
        usb1.loadLibrary(loader(str(lib_path)))
    return usb1


def s24(b0, b1, b2):
    v = b0 | (b1 << 8) | (b2 << 16)
    return v - (1 << 24) if v & 0x800000 else v


class SineSource:
    """Continuous-phase stereo sine, 24-bit little-endian frames."""

    def __init__(self, freq, level_db, silent):
        self.step = 2 * math.pi * freq / RATE
        self.amp = 0 if silent else int(FULL_SCALE * 10 ** (level_db / 20))
        self.phase = 0.0
        self.frames_out = 0

    def frames(self, n):
        out = bytearray(n * FRAME_BYTES)
        for i in range(n):
            v = int(self.amp * math.sin(self.phase)) & 0xFFFFFF
            b = struct.pack("<I", v)[:3]
            j = i * FRAME_BYTES
            out[j:j + 3] = b
            out[j + 3:j + 6] = b
            self.phase += self.step
            if self.phase > 2 * math.pi:
                self.phase -= 2 * math.pi
        self.frames_out += n
        return bytes(out)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seconds", type=float, default=10.0)
    parser.add_argument("--freq", type=float, default=440.0)
    parser.add_argument("--level", type=float, default=-20.0,
                        help="tone level in dBFS (default -20)")
    parser.add_argument("--silence", action="store_true")
    parser.add_argument("--monitor", type=float, default=100.0,
                        help="monitor level 0-100 sent before streaming "
                             "(-1 = do not send)")
    args = parser.parse_args()

    usb1 = load_usb1()

    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.join(here, "diag")
    os.makedirs(out_dir, exist_ok=True)
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    wav_path = os.path.join(out_dir, f"duplex-{stamp}.wav")
    log_file = open(os.path.join(out_dir, f"duplex-{stamp}.txt"), "w",
                    encoding="utf-8")

    def log(*a):
        line = " ".join(str(x) for x in a)
        print(line)
        log_file.write(line + "\n")
        log_file.flush()

    tone = "silence" if args.silence else f"{args.freq:.0f} Hz @ {args.level:.0f} dBFS"
    log(f"Duplex test: playback {tone}, {args.seconds:.0f} s")

    src = SineSource(args.freq, args.level, args.silence)
    feedback = collections.deque()       # frames per IN packet, for OUT sizing
    chunks = []
    running = {"on": True}
    st = {
        "in_packets": 0, "in_frames": 0, "in_empty": 0, "in_err": 0,
        "out_transfers": 0, "out_err": 0, "out_frames": 0,
        "fb_used": 0, "fb_default": 0, "fb_dropped": 0,
        "peak_l": 0, "peak_r": 0, "out_sizes": collections.Counter(),
    }

    def next_out_sizes():
        sizes = []
        for _ in range(PACKETS_PER_TRANSFER):
            if feedback:
                sizes.append(feedback.popleft())
                st["fb_used"] += 1
            else:
                sizes.append(NOMINAL_FRAMES)
                st["fb_default"] += 1
        return sizes

    def fill_out(transfer):
        frames_per_packet = next_out_sizes()
        payload = src.frames(sum(frames_per_packet))
        transfer.setIsochronous(
            EP_AUDIO_OUT, payload, callback=on_out,
            iso_transfer_length_list=[f * FRAME_BYTES for f in frames_per_packet])
        for f in frames_per_packet:
            st["out_sizes"][f] += 1
        st["out_frames"] += sum(frames_per_packet)

    def on_in(transfer):
        status = transfer.getStatus()
        if status == usb1.TRANSFER_COMPLETED:
            for pkt_status, buf in transfer.iterISO():
                st["in_packets"] += 1
                if pkt_status != 0:
                    st["in_err"] += 1
                    continue
                n = len(buf) - len(buf) % FRAME_BYTES
                if n == 0:
                    st["in_empty"] += 1
                    continue
                frames = n // FRAME_BYTES
                st["in_frames"] += frames
                feedback.append(frames)
                data = bytes(buf[:n])
                chunks.append(data)
                for i in range(0, n, FRAME_BYTES):
                    st["peak_l"] = max(st["peak_l"],
                                       abs(s24(data[i], data[i + 1], data[i + 2])))
                    st["peak_r"] = max(st["peak_r"],
                                       abs(s24(data[i + 3], data[i + 4], data[i + 5])))
            while len(feedback) > MAX_FEEDBACK_BACKLOG:
                feedback.popleft()
                st["fb_dropped"] += 1
        elif status != usb1.TRANSFER_CANCELLED:
            st["in_err"] += 1
            log(f"IN transfer status {status}")
        if running["on"]:
            try:
                transfer.submit()
            except usb1.USBError as e:
                log(f"IN resubmit failed: {e}")

    def on_out(transfer):
        status = transfer.getStatus()
        if status == usb1.TRANSFER_COMPLETED:
            st["out_transfers"] += 1
        elif status != usb1.TRANSFER_CANCELLED:
            st["out_err"] += 1
            log(f"OUT transfer status {status}")
        if running["on"]:
            try:
                fill_out(transfer)
                transfer.submit()
            except usb1.USBError as e:
                log(f"OUT resubmit failed: {e}")

    with usb1.USBContext() as ctx:
        handle = ctx.openByVendorIDAndProductID(VID, PID, skip_on_error=True)
        if handle is None:
            log("POD HD500X not found (libusbK bound and POD on?).")
            sys.exit(1)

        in_packet = None
        for setting in handle.getDevice().iterSettings():
            if (setting.getNumber() == AUDIO_IF
                    and setting.getAlternateSetting() == AUDIO_ALT):
                for e in setting.iterEndpoints():
                    if e.getAddress() == EP_AUDIO_IN:
                        in_packet = e.getMaxPacketSize()
        handle.claimInterface(AUDIO_IF)
        handle.setInterfaceAltSetting(AUDIO_IF, AUDIO_ALT)

        if args.monitor >= 0:
            handle.claimInterface(CTRL_IF)
            drain_ctrl(handle, usb1, log, "before", tries=2)
            msg = monitor_level_message(args.monitor)
            try:
                n = handle.bulkWrite(EP_CTRL_OUT, msg, timeout=1000)
                log(f"Monitor level {args.monitor:.0f}% sent "
                    f"({n} bytes): {msg.hex(' ')}")
            except usb1.USBError as e:
                log(f"Monitor level message failed: {e}")
            drain_ctrl(handle, usb1, log, "after")

        transfers = []
        for _ in range(TRANSFERS_IN_FLIGHT):
            t = handle.getTransfer(iso_packets=PACKETS_PER_TRANSFER)
            t.setIsochronous(
                EP_AUDIO_IN, in_packet * PACKETS_PER_TRANSFER, callback=on_in,
                iso_transfer_length_list=[in_packet] * PACKETS_PER_TRANSFER)
            transfers.append(t)
        for _ in range(TRANSFERS_IN_FLIGHT):
            t = handle.getTransfer(iso_packets=PACKETS_PER_TRANSFER)
            fill_out(t)
            transfers.append(t)

        t0 = time.monotonic()
        try:
            for t in transfers:
                t.submit()
        except usb1.USBError as e:
            log(f"Submit failed: {e}")
            log("If this is INVALID_PARAM, the POD is probably still on WinUSB.")
            sys.exit(1)

        log("Streaming... play your guitar and listen for the tone on the POD.")
        last = t0
        try:
            while time.monotonic() - t0 < args.seconds:
                ctx.handleEventsTimeout(tv=0.1)
                now = time.monotonic()
                if now - last >= 1.0:
                    last = now
                    log(f"  t={now - t0:4.1f}s in_frames={st['in_frames']} "
                        f"out_frames={st['out_frames']} backlog={len(feedback)} "
                        f"peakL={st['peak_l'] / FULL_SCALE:.3f} "
                        f"peakR={st['peak_r'] / FULL_SCALE:.3f}")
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
            if args.monitor >= 0:
                handle.releaseInterface(CTRL_IF)
        except usb1.USBError:
            pass
        elapsed = time.monotonic() - t0

    audio = b"".join(chunks)
    with wave.open(wav_path, "wb") as w:
        w.setnchannels(CHANNELS)
        w.setsampwidth(SAMPLE_BYTES)
        w.setframerate(RATE)
        w.writeframes(audio)

    log("\n=== Summary ===")
    log(f"Elapsed: {elapsed:.2f} s")
    log(f"IN : packets={st['in_packets']} frames={st['in_frames']} "
        f"empty={st['in_empty']} errors={st['in_err']} "
        f"=> {st['in_frames'] / elapsed:.0f} Hz")
    log(f"OUT: transfers={st['out_transfers']} frames={st['out_frames']} "
        f"errors={st['out_err']} => {st['out_frames'] / elapsed:.0f} Hz")
    log(f"OUT packet sizes (frames): {dict(sorted(st['out_sizes'].items()))}")
    log(f"Feedback: used={st['fb_used']} default={st['fb_default']} "
        f"dropped={st['fb_dropped']}")
    log(f"Capture peak L={st['peak_l'] / FULL_SCALE:.3f} "
        f"R={st['peak_r'] / FULL_SCALE:.3f}")
    log(f"WAV: {wav_path}")
    log_file.close()


if __name__ == "__main__":
    main()
