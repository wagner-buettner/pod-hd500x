"""Tests for tools/pod_ctl_decode.py (no hardware).

    py -I -m unittest discover -s tests -p "test_*.py"
"""

import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import pod_ctl_decode as d  # noqa: E402

FIX = ROOT / "tests" / "fixtures"


def decode_file(name):
    with open(FIX / name, encoding="utf-8") as fh:
        return list(d.decode_stream(fh))


def packetize(msg, chunk=60, first=1):
    """Same framing as the pedal and hd500-editor: [n][0][t][0] + data."""
    out, t = [], first
    for o in range(0, len(msg), chunk):
        p = msg[o:o + chunk]
        out.append(bytes([len(p), 0, t, 0]) + p)
        t = 4
    return out


def frame(cmd, words, from_pedal=False, body=b""):
    n = 2 + len(words) + len(body) // 4
    if from_pedal:
        w0, w1 = (n - 1) | 0x000A0000 | (0x08 << 24), (cmd << 24) | 0x4000
    else:
        w0, w1 = (n - 1) | 0x000A0000 | (0x40 << 24), (cmd << 24) | 0x0801
    return struct.pack("<II", w0, w1) + b"".join(struct.pack("<I", w) for w in words) + body


class DriverLogSamples(unittest.TestCase):
    """The first 20 `ctrl IN` lines the ASIO driver logged on 2026-12-08."""

    def setUp(self):
        self.msgs = decode_file("ctrl-20261208-driver-exp.txt")

    def test_counts(self):
        complete = [m for m in self.msgs if m.complete]
        self.assertEqual(len(complete), 11)
        # The log stops after the first packet of a 12th message.
        self.assertEqual([m.complete for m in self.msgs].count(False), 1)
        self.assertFalse(self.msgs[-1].complete)

    def test_all_exp_position_from_pedal(self):
        for m in (m for m in self.msgs if m.complete):
            self.assertEqual(m.cmd, 0x35)
            self.assertEqual(m.word0, 0x080A0004)
            self.assertEqual(m.word1, 0x35004000)
            self.assertEqual(len(m.data), 20)

    def test_values_are_k_over_255_and_fall(self):
        vals = []
        for m in (m for m in self.msgs if m.complete):
            w = m.words()
            self.assertEqual(w[1], 1)              # EXP 1
            k = d.f32(w[2]) * 255
            self.assertAlmostEqual(k, round(k), places=3)
            vals.append(round(k))
        self.assertEqual(vals, [253, 251, 249, 247, 246, 244, 242, 241, 239, 236, 233])

    def test_describe(self):
        self.assertIn("EXP_POSITION (0x35) pedal->host 20 B exp=1 value=253/255",
                      d.describe(self.msgs[0]))


class SpikeSamples(unittest.TestCase):
    """Toe-switch burst and an amp knob turn, logged by hub_spike (S1 (d))."""

    def test_commands(self):
        msgs = decode_file("ctrl-20261209-spike-toe-knob.txt")
        self.assertTrue(all(m.complete for m in msgs))
        self.assertEqual([m.cmd for m in msgs], [0x16, 0x13, 0x2D, 0x2E, 0x2F, 0x2D, 0x2D, 0x2D])
        heel, toe = msgs[3].words(), msgs[4].words()
        self.assertEqual((heel[1], heel[3], d.f32(heel[4])), (4, 0x3F100001, 0.0))
        self.assertEqual((toe[1], toe[3], d.f32(toe[4])), (4, 0x3F100001, 1.0))
        knob = [round(d.f32(m.words()[4]), 4) for m in msgs[5:]]
        self.assertEqual(knob, [0.717, 0.713, 0.7041])


class Framing(unittest.TestCase):
    def feed(self, packets, direction="IN"):
        lines = [f"{direction} " + p.hex(" ") for p in packets]
        return list(d.decode_stream(lines))

    def test_monitor_level_message(self):
        msg = bytes.fromhex("0c 00 01 00 02 00 04 41 04 00 13 00 00 00 80 3f")
        out = self.feed([msg], "OUT")
        self.assertEqual(len(out), 1)
        self.assertTrue(out[0].complete)
        self.assertEqual(d.describe(out[0]), "MONITOR_LEVEL level=1.000")

    def test_preset_load_4104_bytes(self):
        body = b"Test Preset     " + bytes(4096 - 16)
        msg = frame(0x01, [], from_pedal=True, body=body)
        self.assertEqual(len(msg), 4104)
        out = self.feed(packetize(msg))
        self.assertEqual(len(out), 1)
        self.assertTrue(out[0].complete)
        self.assertEqual(out[0].data, msg)
        self.assertIn("name='Test Preset' body=4096 B", d.describe(out[0]))

    def test_concatenated_packets_in_one_read(self):
        # The driver reads 512 bytes: several full 64-byte packets per line.
        msg = frame(0x01, [], from_pedal=True, body=bytes(4096))
        pk = packetize(msg)
        lines = [" ".join(p.hex(" ") for p in pk[i:i + 8]) for i in range(0, len(pk), 8)]
        out = list(d.decode_stream(lines))
        self.assertEqual(len(out), 1)
        self.assertEqual(out[0].data, msg)

    def test_split_at_every_offset(self):
        msg = frame(0x2D, [0, 3, 1, 0x3F100005, struct.unpack("<I", struct.pack("<f", 0.5))[0]],
                    from_pedal=True)
        for cut in range(1, len(msg)):
            a, b = msg[:cut], msg[cut:]
            pk = [bytes([len(a), 0, 1, 0]) + a, bytes([len(b), 0, 4, 0]) + b]
            out = self.feed(pk)
            self.assertEqual(len(out), 1, cut)
            self.assertTrue(out[0].complete, cut)
            self.assertEqual(out[0].data, msg, cut)

    def test_two_messages_back_to_back(self):
        m1 = frame(0x27, [41], from_pedal=True)
        m2 = frame(0x2C, [5], from_pedal=True)
        out = self.feed(packetize(m1) + packetize(m2))
        self.assertEqual([m.cmd for m in out], [0x27, 0x2C])
        self.assertIn("preset=41", d.describe(out[0]))
        self.assertIn("set=5", d.describe(out[1]))

    def test_host_query_direction(self):
        q = frame(0x00, [0xFFFFFFFF])
        out = self.feed(packetize(q), "OUT")
        self.assertIn("PRESET_QUERY (0x00) host->pedal 12 B edit buffer", d.describe(out[0]))

    def test_reply_to_host_request(self):
        # Seen through pod-hub 2026-12-09: STATUS_RESP for id 9 (set) = 5.
        pkt = bytes.fromhex("14 00 01 00 04 00 0a 08 01 40 00 22 00 00 00 00 09 00 00 00 05 00 00 00")
        out = self.feed([pkt])
        self.assertEqual(d.describe(out[0]),
                         "STATUS_RESP (0x22) pedal->host (reply to client 1) 20 B status id=9 value=5")

    def test_garbage(self):
        out = self.feed([bytes([4, 0, 4, 0, 1, 2, 3, 4])])          # orphan continuation
        self.assertEqual(len(out), 1)
        self.assertFalse(out[0].complete)
        out = self.feed([bytes([60, 0, 1, 0, 1, 2])])                # truncated packet
        self.assertFalse(out[-1].complete)
        out = self.feed([bytes([4, 0, 9, 0, 1, 2, 3, 4])])          # unknown packet type
        self.assertFalse(out[0].complete)
        self.assertEqual(list(d.decode_stream(["hello world", "", "t=  1s in= 4"])), [])

    def test_line_formats(self):
        pkt = "14 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00 01 00 00 00 fc fb 7b 3f"
        lines = [
            f"23:22:43.516 ctrl IN 24 bytes: {pkt}",
            f"[9.284 s] ctrl IN 24 bytes: {pkt}",
            f"[    5.280 s] ctrl IN 24 B: {pkt}  | n=20 first words=5",
            f"123456789 IN 3 {pkt}",
            pkt,
        ]
        for line in lines:
            out = list(d.decode_stream([line]))
            self.assertEqual(len(out), 1, line)
            self.assertEqual(out[0].cmd, 0x35, line)


if __name__ == "__main__":
    unittest.main()
