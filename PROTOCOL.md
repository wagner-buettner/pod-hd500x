# POD HD500X USB protocol notes

Verified on 2026-12-08 against a real POD HD500X (firmware bytes `40 10 04`)
on Windows 11 with Memory Integrity enabled, using libusbK + libusb from Python.
Reference implementation: Linux `sound/usb/line6/podhd.c`, `driver.c`, `pcm.c`.

## Device

| Item | Value |
|---|---|
| VID / PID | `0x0E41` / `0x4159` |
| USB speed | High speed (USB 2.0), 8000 microframes/s |
| Device class | `0xFF` (vendor specific), one configuration, 2 interfaces |
| Windows driver | **libusbK** via Zadig (WinUSB cannot send variable-sized iso OUT packets) |

## Interfaces and endpoints

| Interface | Alt | Endpoint | Type | Max packet | Use |
|---|---|---|---|---|---|
| 0 | 0 | none | | | idle |
| 0 | 1 | `0x02` OUT | isochronous, interval 1 | 46 | playback (host to POD) |
| 0 | 1 | `0x86` IN | isochronous, interval 1 | 46 | capture (POD to host) |
| 1 | 0 | `0x01` OUT | bulk | 64 | control messages |
| 1 | 0 | `0x81` IN | bulk | 64 | control messages |

## Audio format

- 48 kHz only, stereo, signed 24-bit little endian packed (`S24_3LE`), 6 bytes per frame.
- One iso packet per microframe; usually 6 frames (36 bytes), sometimes 5 or 7
  (the POD runs on its own clock and adapts packet sizes).

## Streaming rules (learned the hard way)

1. Select interface 0 alt 1 (`SET_INTERFACE`).
2. **The POD only sends capture data while it receives a playback stream.**
   Without OUT packets, IN packets go empty after about 250 ms.
3. Size OUT packets from the frame counts of received IN packets (implicit
   feedback). This kept the streams locked with zero errors.
4. **Send the monitor level message before streaming**, otherwise playback is
   silent on the POD outputs and headphones.
5. **The POD mutes USB playback after about 60 s of continuous digital
   silence** (all-zero OUT samples) and stays muted when audio resumes. It
   sends no message on EP 0x81 when this happens. A DAW with a stopped transport
   streams zeros, so this shows up as "playback is silent in the DAW".
   Verified 2026-12-08 with pod-host: 70 s of zeros, then a tone.
   - Resending the monitor level message every 5 s during the silence kept
     the tone audible. Its log shows the resends. The ASIO driver does this by
     default (`MonitorResendSec`=5).
   - ±1 LSB dither on every sample (−138 dBFS) seemed to work in pod-host, but
     that run is not certain. Dither alone did NOT help in Reaper: about 110 s
     idle, then playback at a −18 dBFS peak stayed mute. Dither remains on
     (`Dither`=1) but is not the fix.

   Resending it once at stream start does not unmute it. A continuous tone is
   never muted.
6. **Keep a bulk read pending on EP 0x81 while streaming** (confirmed
   2026-12-08 in Reaper). With no reader on 0x81, the monitor level resend
   worked once and then timed out on every attempt (`LIBUSB_ERROR_TIMEOUT` on
   EP 0x01), and Reaper stayed muted. With a reader thread (pod-host, and the
   driver since ddcb8bb), every resend succeeds and Reaper plays back after
   more than 60 s idle. The resends themselves get no data reply on 0x81
   (maybe zero-length packets, which `readControl` cannot tell from a timeout).
   Working setup: a reader on 0x81 plus a monitor level resend every 5 s.

### Unsolicited messages on EP 0x81 (first seen 2026-12-08)

While Reaper streamed, the POD sent a burst of messages on 0x81 within ~120 ms,
with no host request. The user was most likely turning a knob or volume control
on the device. Examples (hex):

```
0c 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00
08 00 04 00 01 00 00 00 fe fd 7d 3f
14 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00 01 00 00 00 fc fb 7b 3f
04 00 04 00 f7 f6 76 3f
```

- The first u16 LE looks like the payload length (0x0c = 12 bytes after the
  4-byte header, 0x14 = 20, 0x04 = 4).
- Messages seem to be split and concatenated at arbitrary points. These look
  like fragments of one byte stream, not separate messages.
- `0a 08 00 40 00 35` repeats in every message; it may be a parameter id.
- The trailing float32 LE falls step by step: 0.992 → 0.984 → … → 0.914.

To be decoded in phase 2.

### Preset change on the pedal pushes the whole preset (seen 2026-12-09)

During a Reaper session the user changed preset on the pedal. With no host
request, the driver's 0x81 reader logged (reads are 512 bytes, so several USB
packets are concatenated per line):

```
08 00 01 00 01 00 0a 08 00 40 00 23                       CMD 0x23, no payload
0c 00 01 00 02 00 0a 08 00 40 00 2c 05 00 00 00          CMD 0x2C, value 5
0c 00 01 00 02 00 0a 08 00 40 00 27 29 00 00 00          CMD 0x27, value 0x29 (41)
3c 00 01 00 01 04 0a 08 00 40 00 01 <16-char name> ...   CMD 0x01 PresetLoad, continued in t=4 packets
```

- `word0` of the PresetLoad = `0x080A0401`: 0x402 words = 4104 bytes, matching
  the 8-byte header + 4096-byte preset body described by hd500-editor.
- The body starts with the 16-character preset name (space padded).
- 0x23 / 0x2C / 0x27 are notification commands in hd500-editor's table; the
  0x27 value 41 is likely the preset index, 0x2C the setlist (to confirm in
  Phase 1 S3).
- The whole burst took about 105 ms and did not disturb audio.

## Sharing the device between processes (Phase 1 S1, 2026-12-09)

Tools: `pod-host --no-control` (audio only, interface 1 not claimed) and
`tools/hub_spike.py` (python-libusb1 on libusbK, claims interface 1 only,
sends the monitor level, 64-byte reads on 0x81).

- Each process works alone: `hub_spike` claims interface 1 and sends the
  monitor level without errors with no audio stream; `pod-host --no-control`
  streams cleanly without interface 1.
- **(b) libusbK does not enforce exclusive interface claims.** A second
  process claims interface 1 without error while another holds it, in both
  orders, and both can write the monitor level message.
- **Two readers on EP 0x81 break each other.** Spike first, then a normal
  `pod-host`: pod-host's 100 ms drain read on 0x81 timed out and it called
  `UsbK_AbortPipe(0x81)`. That aborted the spike's pending read in the other
  process (`USBErrorIO`), and pod-host itself then blocked forever in
  `UsbK_GetOverlappedResult(..., bWait=TRUE)` (reproduced 3 times; killed
  after 8-30 s). The reverse order (pod-host first) did not hang in a
  20 s run. Consequences:
  - exactly one process may own interface 1; the named semaphore must guard
    it, since libusbK will not;
  - `bulkIo` must never wait without a bound after an abort (to fix in
    Phase 2: bounded wait, then `CancelIoEx`, and report an error).
- **(a) Split ownership works for audio.** `hub_spike` (monitor level every
  5 s, 33 sends, 0 failures) plus `pod-host --no-control --seconds 150
  --delay 70`: the tone was audible after 70 s of digital silence and stayed
  stable (user, by ear). Audio stats were clean (0 underruns, 0 starvations,
  0 late OUT). So the monitor level message works from any process; the
  audio process does not need interface 1.
- **(c) EP 0x81 packets are not broadcast.** With `pod-host` (512-byte reads)
  and `hub_spike` (64-byte reads) both reading while the EXP pedal moved,
  each packet went to exactly one reader, whichever request was queued
  first: 1008 / 852 reads, interleaved (longest run of one reader: 5). A
  message can therefore be split across two processes. In this order too,
  pod-host's control thread hung after an abort ~39 s in (the spike read got
  `USBErrorIO` at the same moment); audio kept streaming cleanly, and the
  process hung at exit while joining that thread.
- **(d) The control channel works without any audio stream**: 927 packets
  in 60 s, 12 monitor sends, 0 errors, interface 0 never claimed.
- **(e) Monitor resends have no visible side effect**: one send per second
  for 60 s, twice; no change on the display, LEDs or sound (user), no reply
  on 0x81, 0 failures.
- Short reads: a 512-byte read returns at the end of each short packet, so
  pod-host's reads also carried exactly one packet (max 24 bytes) here.
  Full 64-byte packets (PresetLoad) concatenate in one read, as seen in the
  driver log.

### hd500-editor in direct USB mode (S2, 2026-12-09)

- hd500-editor 0.2.17 (node `usb` 2.14, libusb) connects directly through
  the libusbK binding: claims interface 1, clears halt on 0x01/0x81, and on
  close releases it and **resets the USB port**.
- First audio open right after the editor closed (port reset ~10 s earlier):
  pod-host's open and monitor message succeeded, then **all 64 IN iso
  transfers failed at once** (30 ms, "POD disconnected"). A second run ~20 s
  later streamed normally. Seen once; not yet reproduced. To check in
  Phase 3 (a DAW opening the driver right after an editor exits): retry the
  stream start once, or reset pipe 0x86 at open.

### Editor protocol, our observations (S1 (d), 2026-12-09)

Decoder: `py tools/pod_ctl_decode.py [--summary] [--hex] LOG...` reads driver
logs, pod-host logs, hub_spike logs, hub traces or raw hex and prints the
reassembled messages (tests: `py -I -m unittest discover -s tests`).

Unsolicited messages with the spike alone (no audio), firmware 2.62. All have
`word0 = 0x080A00xx` and `word1 = (CMD << 24) | 0x4000`.

- **CMD 0x35 = expression pedal position (confirmed).** Payload `0, idx,
  f32`; idx 1 while EXP 1 is active, then idx 2 after a toe-switch click,
  back to 1 after another click; values are k/255 and cover the whole range
  0-255 (heel 0, toe 255). Not in hd500-editor's command table.
- **Setting `0x1C` (CMD 0x16, vtype 0) follows the toe switch**: value 1
  when the click made EXP 2 active, 0 when it went back to EXP 1. Likely the
  "active EXP" state. hd500-editor treats `0x1C` as a save signal
  (`SAVE_SIGNAL`, "also seen when saving"); worth reporting upstream once
  confirmed.
- **Toe-switch click** (also switches the active EXP): one burst within
  ~20 ms: `0x16` (setting by id), `0x13` (bypass: block index 4 then 11,
  state 1/0), `0x2D`, `0x2E`, `0x2F` (parameter value, heel and toe for that
  block: `0x3F100001`-style ids, heel 0.0, toe 1.0).
- **Amp knob on the pedal**: a stream of `0x2D` (7 words: `0, block, 1,
  param id 0x3F100005, f32 value`), one message per knob step.
- **Preset change on the pedal**: `0x23`, `0x2C` (5), `0x27` (preset
  number), then `0x01` PresetLoad with the whole preset (see above).
- **Front-panel controls, one group at a time (S3, 2026-12-09, preset
  User 1 11B, hub_spike only, no audio):**
  - FS1-FS4: one `0x13` BYPASS per press, nothing else. In this preset
    FS1-FS4 toggled blocks 4, 5, 6, 7 (the mapping comes from the preset's
    footswitch assignments).
  - TAP (8 taps at two tempos): **no message at all**.
  - Amp DRIVE knob: `0x2D` on block 0, param `0x3F100003`; BASS: param
    `0x3F100000`; about 40-60 messages per second of turning, values 0.0-1.0.
    The ids match hd500-editor's catalog (Bass `…00`, Mid `…01`, Treble
    `…02`, Drive `…03`, Presence `…04`, Volume `…05`).
  - MASTER knob: **no message** (global output level, not a preset
    parameter).
- **Open question:** in one 75 s recording right after hd500-editor had
  closed (and reset the USB port), the pedal sent nothing at all during a
  session where the user was asked to operate FS, TAP and knobs (not
  confirmed that the actions happened in that window). After a read-only `STATUS_QUERY` (set
  and preset ids, answered normally with `0x22`) the next recordings were
  normal. Possibly the pedal sends no notifications after a port reset until
  a host request arrives. Not reproduced yet; relevant for the hub (send one
  query after open?).
- Replies to host requests carry the client byte back: `STATUS_RESP` w1 =
  `0x22004001` (notifications: `…4000`).
- **The pedal splits messages at arbitrary byte offsets across packets.** A
  first packet (`t=1`) may carry only 4 data bytes (word0), with word1 in
  the next `t=4` packet. Reassembly must work on the byte stream, using `t=1` as the message
  start and `(word0 & 0xFFFF) + 1` words as the length.

## Control channel (bulk `0x01` / `0x81`, interface 1)

Chunked messages. Known message, from Linux `podhd_set_monitor_level()`:

```
0c 00  chunk length 0x0c (excluding first word)
01 00  first chunk in message
02 00  message size: 2 x 4-byte words
04 41  unknown
04 00 13 00  unknown (parameter id?)
xx xx xx xx  monitor level, float32 LE, 0.0 - 1.0  (1.0 = 00 00 80 3f)
```

The POD sent nothing on `0x81` before or after this message.
The editor protocol (presets, parameters) still needs to be captured from the
original HD500X Edit.

## Vendor control requests (endpoint 0, all read-only so far)

| bmRequestType | bRequest | wValue | wIndex | Length | Meaning |
|---|---|---|---|---|---|
| `0x40` then `0xC0` | `0x67` | `0x0011` | 0 | 3 | firmware bytes |
| `0x40` | `0x67` | `(len << 8) \| 0x21` | address | 0 | start memory read |
| `0xC0` | `0x67` | `0x0012` | 0 | 1 | poll read length (`0xFF` = not ready) |
| `0xC0` | `0x67` | `0x0013` | 0 | len | read data |

Address `0x80D0`, 4 bytes = serial number (LE u32). Addresses `0xF000`-`0xF080`
return `0xFF`. None of these are needed for audio.

## Windows / libusb streaming findings (C++ engine, 2026-12-08)

- **Startup:** the POD answers the first ~30 IN packets with 0 bytes until it
  has received some OUT packets. Do not mirror those as 0-frame OUT packets
  (that would starve it forever); send nominal 6-frame packets of silence
  until the first IN audio arrives.
- **Late IN submission returns empty packets, not errors.** When an IN
  transfer is (re)submitted after its microframes have passed, libusbK
  completes it with status OK and `actual_length = 0` for every packet.
  Seen as bursts of whole empty transfers (30-100 ms) with only 4-8 x 1 ms
  IN transfers in flight. With 64 x 1 ms IN transfers in flight: none in
  60 s. Queue depth on IN costs no latency (each transfer still completes
  after 1 ms), so keep it deep.
- **libusb's IOCP thread:** libusb's Windows backend delivers every
  completion through its own `windows_iocp_thread` (normal priority), which
  then wakes the event-handling thread. The engine raises it to
  `THREAD_PRIORITY_TIME_CRITICAL` right after `libusb_init_context`
  (identified as a new thread whose start address lies in our module).
- **Gap handling:** once streaming, an empty or failed IN packet is replaced
  by 6 frames of silence in the capture stream and a 6-frame OUT packet, so
  capture and playback stay frame-aligned (no drift).
- OUT depth adds output latency: `outTransfers x packets / 8` ms (8 x 1 ms
  tested clean).

### USB completion stalls: caused by libusb, solved by the usbk backend (2026-12-09)

Two 5-minute silent pod-host runs back to back, same settings (8 packets per
transfer, IN 64 / OUT 8):

| Backend | Seconds with a completion gap >= 5 ms | Max gap | OUT starvations | IN gap frames |
|---|---|---|---|---|
| libusb (libusb 1.0.30 on libusbK) | 20 | 38.5 ms | 19 | 1404 |
| usbk (libusbK.dll direct, events) | 1 | 16.6 ms | 2 | 36 |

- The one usbk stall (t=297 s) was system-wide: the MMCSS timer probe woke
  16.1 ms late in the same second. The libusb run also stalled at exactly
  t=297 s, and the two runs started 5 minutes apart, so this looks like a
  periodic Windows activity every ~5 minutes. It is not a USB problem.
- Per-transfer start frames (`KISO_CONTEXT.StartFrame`) go up by 1 for each
  8-packet (1 ms) transfer. Completions normally arrive 0-2 frames after the
  transfer ends.
- **Start-frame continuity does NOT detect OUT starvation.** A late ASAP
  transfer is still scheduled right after the previous one, with no jump in
  StartFrame. No error is visible either: `KISO_PACKET.Status` keeps only the
  low 16 bits of the USBD status, and ErrorCount/UrbHdrStatus stayed 0 in
  every late case seen. The reliable detector is the **OUT margin**: start
  frame of the resubmitted OUT transfer minus the current frame at resubmit
  (`late` / `margin` in pod-host, `out_late` / `min_margin` in the driver
  log). With a 2 ms OUT queue it counted 6 late transfers in 60 s, against
  4 completion-gap starvations, in the same seconds.
- Re-measured with the margin detector (usbk, OUT 8, 5 min, silent):
  0 stalls >= 5 ms after startup, 0 starvations, 0 late OUT transfers.
  Margin was 7 frames in 290 of 299 seconds and never below 3.
- The stalls were therefore in libusb's completion path (its IOCP thread and
  event handling), not in the kernel USB stack or the libusbK driver.
- Still open: rare system-wide pauses of 13-25 ms. One was seen in pod-host
  together with a late timer probe, and two in a row in Reaper after 8 min
  at 64 frames. An 8 ms OUT queue cannot ride them out. `OutTransfers` 16 or
  24 would, at a cost of 8 or 16 ms of extra output latency.
- usbk is now the default (`pod-host --backend`, ASIO `Backend` DWORD 1);
  libusb remains available as a fallback.
- Rare bus errors still occur: once in 5 minutes, 6 IN and 6 OUT packets
  failed in the same second. Gap filling covers them.

### Remaining stalls are system-wide pauses (2026-12-09)

The ASIO driver now runs the same MMCSS 1 ms timer probe as pod-host
(`syslate_ms` in the stats). Reaper session at 64 frames, usbk backend: every
USB completion stall matched the probe's lateness in the same 10 s report:
7.1/5.8, 21.8/20.9, 13.3/13.3 and 9.9/9.8 ms (USB gap / probe late). The
21.8 ms pause is the one click heard by ear (about 65 s into playback).

- The whole system (both MMCSS threads) stops for 5-22 ms. The usual cause is
  DPC/ISR latency in another driver (GPU, Wi-Fi, ACPI, storage). Nothing in
  the USB path causes it.
- In Reaper this happens every 30-60 s while it plays and redraws. In
  pod-host (no UI) it happened about once in 5 minutes. A GPU driver reacting
  to Reaper's UI is a likely suspect (unconfirmed).
- Mitigation without finding the driver: more output buffering (ring
  prefill `SafetyFrames` or `OutTransfers`). It has to exceed the longest
  pause, so about +20 ms of output latency. Root cause: identify the driver
  with a DPC latency tool (e.g. LatencyMon).
- LatencyMon 7.40 on this machine (i7-14700HX laptop), about 6 minutes with
  Reaper playing:
  - highest DPC 2.2 ms (ntoskrnl) and 1.4 ms (Wdf01000, the KMDF runtime that
    hosts the USB stack); highest interrupt-to-process latency 0.94 ms;
  - no third-party driver stands out (NVIDIA under 0.01 ms).

  So no single long DPC explains 10-22 ms pauses. During that run the driver
  log showed only one pause (8 ms in about 7 minutes), against one every
  30-60 s before. LatencyMon keeps the CPUs busy, which hints at power
  management (core parking or idle states on the hybrid CPU). Unconfirmed.

### USB completion stalls (original notes, libusb backend)

- About 1-3 times per minute **all** iso completions (IN and OUT) stop for
  7-30 ms, then arrive in a burst. Measured with QPC in the libusb callbacks
  (`pod-host` columns `gapms in/out`).
- A parallel MMCSS thread on a 1 ms high-resolution waitable timer never woke
  more than ~1.8 ms late during the same runs, so the CPU/scheduler is fine:
  the stall is in the USB completion path (kernel USB stack, libusbK, or
  libusb's IOCP delivery thread).
- IN is unaffected (64 x 1 ms transfers queued). OUT starves when the stall
  exceeds the OUT queue (`outStarvations`): 5/min with 4 x 1 ms, ~1/min with
  8 x 1 ms. Each starvation is a short dropout on the POD outputs.
- Next experiment: drive libusbK directly (`IsoReadPipe`/`IsoWritePipe` with
  our own overlapped events, no libusb IOCP thread) and compare.
