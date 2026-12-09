"""Decode POD HD500X control-channel traffic (interface 1, EP 0x01 / 0x81).

Reads text logs and prints the reassembled messages. Accepted lines (the
format is detected per line; anything else is ignored):

- ASIO driver log:  `23:22:43.485 ctrl IN 16 bytes: 0c 00 01 00 ...`
- pod-host log:     `[9.284 s] ctrl IN 24 bytes: 14 00 01 00 ...`
- hub_spike log:    `[  5.280 s] ctrl IN 24 B: 14 00 ... | n=20 first ...`
- hub trace:        `<time> IN|OUT <client> <hex>` (Phase 2 format)
- raw hex:          a line of hex bytes only, optionally prefixed `IN` or `OUT`

A line may hold several USB packets back to back (the driver reads 512 bytes
at a time): each packet is `[n][0][t][0]` + n data bytes, `t = 1` first packet
of a message, `t = 4` continuation. The pedal splits messages at arbitrary
byte offsets (a first packet can carry only word0), so messages are rebuilt
from the byte stream: a `t = 1` packet starts one, `(word0 & 0xFFFF) + 1`
words give its size.

Usage:
    py tools/pod_ctl_decode.py [--hex] [--summary] [--cmd 0x35] [FILE ...]
    (no FILE: read stdin)

Python 3 standard library only. See PROTOCOL.md for the protocol notes.
"""

import argparse
import re
import struct
import sys
from collections import Counter
from dataclasses import dataclass, field

# Command bytes (word1 >> 24). Names from hd500-editor core/protocol.mjs (MIT),
# plus our own findings (PROTOCOL.md).
CMD_NAMES = {
    0x00: "PRESET_QUERY",
    0x01: "PRESET_LOAD",
    0x02: "PRESET_SET",
    0x03: "PRESET_SET_ACK",
    0x11: "MODEL",
    0x13: "BYPASS",
    0x16: "SETUP",
    0x20: "STATUS_SET",
    0x21: "STATUS_QUERY",
    0x22: "STATUS_RESP",
    0x23: "ALERT",
    0x27: "PRESET_SELECTED",
    0x28: "SET_QUERY",
    0x29: "SET_LOAD",
    0x2A: "SET_NAME",
    0x2B: "SET_NAME_ACK",
    0x2C: "SET_SELECTED",
    0x2D: "PARAM",
    0x2E: "PARAM_HEEL",
    0x2F: "PARAM_TOE",
    0x35: "EXP_POSITION",   # ours: expression pedal position (PROTOCOL.md)
    0x36: "PRESET_SAVED",
}

PACKET_HEADER = 4
IDLE_GAP_NOTE = "incomplete"

HEX_BYTES = r"(?:[0-9a-fA-F]{2}(?:\s+|$))+"
RE_DRIVER = re.compile(r"^(?P<time>\d\d:\d\d:\d\d\.\d+)\s+ctrl (?P<dir>IN|OUT) \d+ bytes:\s*(?P<hex>" + HEX_BYTES + ")")
RE_PODHOST = re.compile(r"^\[\s*(?P<time>[\d.]+) s\]\s+ctrl (?P<dir>IN|OUT)\s+\d+ (?:bytes|B):\s*(?P<hex>[0-9a-fA-F ]+?)\s*(?:\||$)")
RE_TRACE = re.compile(r"^(?P<time>\S+)\s+(?P<dir>IN|OUT)\s+(?P<client>\S+)\s+(?P<hex>" + HEX_BYTES + r")\s*$")
RE_RAW = re.compile(r"^(?:(?P<dir>IN|OUT)\s+)?(?P<hex>" + HEX_BYTES + r")\s*$")


@dataclass
class Message:
    direction: str            # "IN" (pedal to host) or "OUT"
    data: bytes               # the reassembled message (word0 onwards)
    time: str = ""
    complete: bool = True
    notes: list = field(default_factory=list)

    @property
    def word0(self):
        return struct.unpack_from("<I", self.data, 0)[0] if len(self.data) >= 4 else None

    @property
    def word1(self):
        return struct.unpack_from("<I", self.data, 4)[0] if len(self.data) >= 8 else None

    @property
    def cmd(self):
        return self.data[7] if len(self.data) >= 8 else None

    def words(self, start=2):
        n = len(self.data) // 4
        return [struct.unpack_from("<I", self.data, 4 * i)[0] for i in range(start, n)]


def parse_line(line):
    """Returns (time, direction, packet bytes) or None for lines without traffic."""
    line = line.rstrip("\r\n")
    for rx in (RE_DRIVER, RE_PODHOST, RE_TRACE, RE_RAW):
        m = rx.match(line.strip())
        if m:
            d = m.groupdict()
            try:
                data = bytes.fromhex(d["hex"])
            except ValueError:
                return None
            if not data:
                return None
            return d.get("time") or "", d.get("dir") or "IN", data
    return None


def split_packets(blob):
    """Splits one read (one or more packets back to back) into (t, payload)."""
    out, o = [], 0
    while o + PACKET_HEADER <= len(blob):
        n, t = blob[o], blob[o + 2]
        payload = blob[o + PACKET_HEADER:o + PACKET_HEADER + n]
        out.append((t, payload, len(payload) < n))
        o += PACKET_HEADER + n
    if o < len(blob):
        out.append((None, blob[o:], True))
    return out


class Reassembler:
    """Per-direction message reassembly over the packet stream."""

    def __init__(self, direction):
        self.direction = direction
        self.cur = None
        self.time = ""
        self.orphans = 0

    def expected(self):
        if self.cur is None or len(self.cur) < 4:
            return None
        w0 = struct.unpack_from("<I", self.cur, 0)[0]
        return ((w0 & 0xFFFF) + 1) * 4

    def feed(self, time, t, payload, truncated=False):
        done = []
        if t == 1:
            if self.cur is not None:
                done.append(self._flush(complete=False, note="interrupted by a new first packet"))
            self.cur = bytearray(payload)
            self.time = time
        elif t == 4:
            if self.cur is None:
                self.orphans += 1
                done.append(Message(self.direction, bytes(payload), time, False,
                                    ["continuation without a first packet"]))
                return done
            self.cur += payload
        else:
            done.append(Message(self.direction, bytes(payload), time, False,
                                [f"unknown packet type t={t}"]))
            return done
        exp = self.expected()
        if exp is not None and len(self.cur) >= exp:
            extra = bytes(self.cur[exp:])
            self.cur = self.cur[:exp]
            msg = self._flush(complete=True)
            if extra:
                msg.notes.append(f"{len(extra)} bytes past the declared size")
            done.append(msg)
        elif truncated:
            done.append(self._flush(complete=False, note="packet truncated in the log"))
        return done

    def _flush(self, complete, note=None):
        msg = Message(self.direction, bytes(self.cur), self.time, complete, [note] if note else [])
        self.cur = None
        return msg

    def finish(self):
        if self.cur is not None:
            return [self._flush(complete=False, note="log ended inside a message")]
        return []


def decode_stream(lines):
    """Yields Message objects from log lines, in order."""
    asm = {"IN": Reassembler("IN"), "OUT": Reassembler("OUT")}
    for line in lines:
        parsed = parse_line(line)
        if not parsed:
            continue
        time, direction, blob = parsed
        for t, payload, truncated in split_packets(blob):
            yield from asm[direction].feed(time, t, payload, truncated)
    for r in asm.values():
        yield from r.finish()


def f32(u):
    return struct.unpack("<f", struct.pack("<I", u))[0]


def k255(v):
    k = v * 255.0
    return f"{round(k)}/255" if abs(k - round(k)) < 1e-3 else f"{v:.4f}"


def is_monitor(msg):
    """Monitor level message (subsystem 0x04, not the editor protocol)."""
    return len(msg.data) >= 12 and msg.word0 == 0x41040002 and msg.word1 == 0x00130004


def describe(msg):
    """Human-readable summary of one message."""
    d = msg.data
    if len(d) < 8:
        return f"short message ({len(d)} B)"
    w0, w1 = msg.word0, msg.word1
    size = ((w0 & 0xFFFF) + 1) * 4
    if is_monitor(msg):
        level = struct.unpack_from("<f", d, 8)[0]
        return f"MONITOR_LEVEL level={level:.3f}"
    sub = (w0 >> 16) & 0xFF
    if sub != 0x0A:
        return f"unknown subsystem w0={w0:08x} w1={w1:08x}"
    # Pedal -> host: w1 low half 0x4000 for notifications, 0x40cc for replies
    # (cc = the client byte of the request, 0x01 for editors).
    from_pedal = (w0 >> 24) == 0x08 and (w1 & 0xFF00) == 0x4000
    to_pedal = (w0 >> 24) == 0x40 and (w1 & 0xFF00) == 0x0800
    if from_pedal:
        addr = "pedal->host" + (f" (reply to client {w1 & 0xFF})" if w1 & 0xFF else "")
    elif to_pedal:
        addr = "host->pedal"
    else:
        addr = f"addr w0={w0 >> 24:02x} w1={w1 & 0xFFFF:04x}"
    cmd = msg.cmd
    name = CMD_NAMES.get(cmd, "?")
    head = f"{name} (0x{cmd:02x}) {addr} {size} B"
    w = msg.words()
    detail = ""
    try:
        if cmd == 0x35 and len(w) >= 3:
            detail = f"exp={w[1]} value={k255(f32(w[2]))}"
        elif cmd in (0x2D, 0x2E, 0x2F) and len(w) >= 5:
            detail = f"block={w[1]} w2={w[2]} param=0x{w[3]:08x} value={f32(w[4]):.4f}"
        elif cmd == 0x13 and len(w) >= 3:
            detail = f"block={w[1]} on={w[2]}"
        elif cmd == 0x11 and len(w) >= 3:
            detail = f"block={w[1]} model=0x{w[2]:x}"
        elif cmd == 0x16 and len(w) >= 3:
            vt = w[1]
            val = (f"{f32(w[3]):.4f}" if vt == 1 else str(w[3])) if len(w) >= 4 else "?"
            detail = f"setting=0x{w[2]:x} vtype={vt} value={val}"
        elif cmd in (0x27, 0x2C) and len(w) >= 1:
            detail = f"{'preset' if cmd == 0x27 else 'set'}={w[0]}"
        elif cmd == 0x22 and len(w) >= 3:
            detail = f"status id={w[1]} value={w[2]}"
        elif cmd in (0x20,) and len(w) >= 3:
            detail = f"status id={w[1]} value={w[2]}"
        elif cmd in (0x21, 0x28) and len(w) >= 1:
            detail = f"id={w[0]}"
        elif cmd == 0x00 and len(w) >= 1:
            detail = "edit buffer" if w[0] == 0xFFFFFFFF else f"set={w[0] >> 16} preset={w[0] & 0xFFFF}"
        elif cmd == 0x01 and len(d) >= 8 + 16:
            body = d[8:]
            name_s = body[:16].decode("latin1").rstrip("\0 ")
            detail = f"name={name_s!r} body={len(body)} B"
        elif cmd == 0x02 and len(w) >= 1:
            detail = "edit buffer" if w[0] == 0xFFFFFFFF else f"set={w[0] >> 16} preset={w[0] & 0xFFFF}"
        elif cmd in (0x03, 0x2B) and len(w) >= 1:
            detail = f"status={w[0]}"
        elif cmd in (0x29, 0x36) and len(d) > 12:
            detail = f"name={d[12:28].decode('latin1').rstrip(chr(0) + ' ')!r}"
        elif w:
            detail = "words " + " ".join(f"{x:08x}" for x in w[:8]) + (" ..." if len(w) > 8 else "")
    except (struct.error, IndexError):
        detail = "(payload too short)"
    return f"{head} {detail}".rstrip()


def format_message(msg, show_hex=False):
    t = f"[{msg.time}] " if msg.time else ""
    if msg.complete:
        text = describe(msg)
    else:
        text = f"INCOMPLETE {len(msg.data)} B"
        if len(msg.data) >= 8:
            text += f" ({describe(msg)})"
    if msg.notes:
        text += "  ! " + "; ".join(msg.notes)
    line = f"{t}{msg.direction:<3} {text}"
    if show_hex:
        line += "\n      " + msg.data.hex(" ")
    return line


def main(argv=None):
    ap = argparse.ArgumentParser(description="Decode POD HD500X control traffic from logs.")
    ap.add_argument("files", nargs="*", help="log files (default: stdin)")
    ap.add_argument("--hex", action="store_true", help="also print each message in hex")
    ap.add_argument("--summary", action="store_true", help="print only counts per command")
    ap.add_argument("--cmd", type=lambda s: int(s, 0), help="show only this command byte")
    args = ap.parse_args(argv)

    def messages():
        # One reassembly per file: a message never continues into the next file.
        if not args.files:
            yield from decode_stream(sys.stdin)
        for f in args.files:
            with open(f, encoding="utf-8", errors="replace") as fh:
                yield from decode_stream(fh)

    counts, incomplete = Counter(), 0
    for msg in messages():
        if not msg.complete:
            incomplete += 1
        if args.cmd is not None and msg.cmd != args.cmd:
            continue
        if msg.cmd is None:
            key = f"{msg.direction} ?"
        elif is_monitor(msg):
            key = f"{msg.direction} MONITOR_LEVEL"
        elif len(msg.data) >= 4 and ((msg.word0 >> 16) & 0xFF) != 0x0A:
            key = f"{msg.direction} other subsystem w0={msg.word0:08x}"
        else:
            key = f"{msg.direction} 0x{msg.cmd:02x} {CMD_NAMES.get(msg.cmd, '?')}"
        if msg.complete:
            counts[key] += 1
        if not args.summary:
            print(format_message(msg, args.hex))
    if args.summary or counts:
        print(f"--- {sum(counts.values())} complete messages, {incomplete} incomplete", file=sys.stderr)
        for k, n in sorted(counts.items()):
            print(f"{n:6d}  {k}", file=sys.stderr if not args.summary else sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
