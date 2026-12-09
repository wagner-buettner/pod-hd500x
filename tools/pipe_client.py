"""Read-only end-to-end check of pod-hub's named pipes (Phase 2).

    py tools/pipe_client.py                 # current preset name via the Control pipe
    py tools/pipe_client.py --status        # Hub pipe: hello + status
    py tools/pipe_client.py --listen 30     # print pedal notifications for 30 s
    py tools/pipe_client.py --suffix .test  # pipes of a hub started with --suffix .test

Control pipe framing: [u8 len][one USB packet], both directions. The query
sent is PresetQuery (CMD 0x00) for the edit buffer, the same read-only request
hd500-editor sends on connect; nothing is written to the pedal.

Python 3 standard library only.
"""

import argparse
import ctypes
import json
import msvcrt
import struct
import sys
import time
from ctypes import wintypes
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pod_ctl_decode as dec  # noqa: E402

PIPE = r"\\.\pipe\PodHD500xOpen."


def frame(cmd, words):
    """Editor-protocol message from the host (same layout as hd500-editor)."""
    n = 2 + len(words)
    w0 = (n - 1) | 0x000A0000 | (0x40 << 24)
    w1 = (cmd << 24) | (0x08 << 8) | 0x01
    return struct.pack("<II", w0, w1) + b"".join(struct.pack("<I", w) for w in words)


def packetize(msg, chunk=60):
    out, t = [], 1
    for o in range(0, len(msg), chunk):
        p = msg[o:o + chunk]
        out.append(bytes([len(p), 0, t, 0]) + p)
        t = 4
    return out


_k32 = ctypes.WinDLL("kernel32", use_last_error=True)
_k32.PeekNamedPipe.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p,
                               ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]
_k32.PeekNamedPipe.restype = wintypes.BOOL


class Pipe:
    """Client end of a byte pipe. A blocking read on a synchronous pipe
    handle would also block writes on it, so reads only take what
    PeekNamedPipe says is there."""

    def __init__(self, name):
        self.f = open(name, "r+b", buffering=0)
        self.h = msvcrt.get_osfhandle(self.f.fileno())

    def read_available(self, timeout):
        end = time.monotonic() + timeout
        avail = wintypes.DWORD(0)
        while True:
            if not _k32.PeekNamedPipe(self.h, None, 0, None, ctypes.byref(avail), None):
                raise ConnectionError(f"hub closed the pipe (error {ctypes.get_last_error()})")
            if avail.value:
                return self.f.read(avail.value)
            if time.monotonic() >= end:
                return b""
            time.sleep(0.005)

    def write(self, data):
        self.f.write(data)

    def close(self):
        self.f.close()


class ControlPipe(Pipe):
    def __init__(self, suffix):
        super().__init__(PIPE + "Control" + suffix)
        self.buf = b""
        self.asm = dec.Reassembler("IN")
        self.ready = []

    def send(self, message):
        self.write(b"".join(bytes([len(p)]) + p for p in packetize(message)))

    def wait(self, pred, timeout):
        end = time.monotonic() + timeout
        while True:
            while self.ready:
                m = self.ready.pop(0)
                if m.complete and pred(m):
                    return m
            left = end - time.monotonic()
            if left <= 0:
                return None
            self.buf += self.read_available(min(left, 0.2))
            while self.buf and len(self.buf) > self.buf[0]:
                n = self.buf[0]
                pkt, self.buf = self.buf[1:1 + n], self.buf[1 + n:]
                for t, payload, truncated in dec.split_packets(pkt):
                    self.ready.extend(self.asm.feed("", t, payload, truncated))


def hub_request(suffix, requests, timeout=3.0):
    p = Pipe(PIPE + "Hub" + suffix)
    try:
        out, buf = [], b""
        for i, r in enumerate(requests, 1):
            p.write((json.dumps(dict(r, id=i)) + "\n").encode())
            end = time.monotonic() + timeout
            while b"\n" not in buf:
                if time.monotonic() > end:
                    raise TimeoutError("no reply from the hub")
                buf += p.read_available(0.2)
            line, buf = buf.split(b"\n", 1)
            out.append(json.loads(line))
        return out
    finally:
        p.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--suffix", default="", help="pipe name suffix (pod-hub --suffix)")
    ap.add_argument("--status", action="store_true", help="Hub pipe: hello + status")
    ap.add_argument("--listen", type=float, default=0, help="print notifications for S seconds")
    args = ap.parse_args()

    if args.status:
        for reply in hub_request(args.suffix, [{"op": "hello", "client": "pipe_client.py", "version": "0"},
                                               {"op": "status"}]):
            print(json.dumps(reply))
        return 0

    pipe = ControlPipe(args.suffix)
    if args.listen:
        end = time.monotonic() + args.listen
        while time.monotonic() < end:
            m = pipe.wait(lambda m: True, end - time.monotonic())
            if m:
                print(dec.format_message(m))
        return 0

    t0 = time.monotonic()
    pipe.send(frame(0x00, [0xFFFFFFFF]))  # PresetQuery, edit buffer
    m = pipe.wait(lambda m: m.cmd == 0x01, 3.0)
    if not m:
        print("no PresetLoad reply within 3 s")
        return 1
    name = m.data[8:24].decode("latin1").rstrip("\0 ")
    print(f"current preset: {name!r} ({len(m.data)} bytes, {1000 * (time.monotonic() - t0):.0f} ms)")
    return 0 if len(m.data) == 4104 else 1


if __name__ == "__main__":
    sys.exit(main())
