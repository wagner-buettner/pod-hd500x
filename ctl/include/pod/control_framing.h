// Control-channel framing for the POD HD500X (interface 1, bulk EP 0x01/0x81).
// Pure C++20, no Windows dependencies, unit-tested in tests/.
//
// USB packet: [n][0][t][0] + n data bytes (n <= 60), t = 1 for the first
// packet of a message, t = 4 for continuations. A message is a sequence of
// little-endian 32-bit words; word0 & 0xFFFF = size in words - 1. The pedal
// splits messages at arbitrary byte offsets (a first packet may carry only
// word0), so reassembly works on the byte stream. See PROTOCOL.md.
//
// Pipe frame (\\.\pipe\PodHD500xOpen.Control, both directions): [u8 len]
// followed by len bytes = exactly one USB packet including its header. The
// same framing as hd500-editor's daemon socket.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pod::ctl {

using Bytes = std::vector<uint8_t>;

constexpr size_t kPacketHeader = 4;
constexpr size_t kMaxPacket = 64;   // full-speed bulk packet of the POD
constexpr size_t kChunk = 60;       // data bytes per packet (HD500 drops bigger ones)
constexpr uint8_t kTypeFirst = 1;
constexpr uint8_t kTypeContinue = 4;
constexpr size_t kMaxMessage = 8192;  // largest real message: PresetSet, 4104 bytes

// Splits a message into packets of at most `chunk` data bytes.
std::vector<Bytes> packetize(std::span<const uint8_t> message, size_t chunk = kChunk);

// Splits one bulk read (one packet, or several back to back when the read
// buffer is larger than a packet) into packets. Returns false if the bytes do
// not form whole packets.
bool splitRead(std::span<const uint8_t> read, std::vector<Bytes>& packets);

// Basic validity of one packet: header present, known type, n consistent
// with the packet length.
bool validPacket(std::span<const uint8_t> packet, std::string* why = nullptr);

struct Header {
    uint32_t word0 = 0;
    uint32_t word1 = 0;
    size_t sizeBytes = 0;   // declared message size ((word0 & 0xFFFF) + 1) * 4
    uint8_t cmd = 0;        // word1 >> 24
    uint8_t subsystem = 0;  // (word0 >> 16) & 0xFF: 0x0A editor protocol, 0x04 monitor level
    bool fromPedal = false; // address bytes swapped (pedal -> host)
};
// Needs at least 8 bytes.
std::optional<Header> decodeHeader(std::span<const uint8_t> message);

// Message reassembly from a packet stream. Keeps the raw packets too, so a
// relay can forward a client's message exactly as the client chunked it.
class Reassembler {
public:
    struct Message {
        Bytes data;                  // word0 onwards, exactly sizeBytes long
        std::vector<Bytes> packets;  // the packets it arrived in
    };
    struct Drop {
        std::string reason;
        size_t bytes = 0;
    };

    explicit Reassembler(uint32_t timeoutMs = 400) : timeoutMs_(timeoutMs) {}

    // Feeds one packet (with header) received at `nowMs`. Complete messages
    // go to `out`, discarded partial data to `drops`.
    void feed(std::span<const uint8_t> packet, uint64_t nowMs, std::vector<Message>& out,
              std::vector<Drop>& drops);
    // Drops a partial message older than the timeout. Returns true if one was dropped.
    bool expire(uint64_t nowMs, std::vector<Drop>& drops);
    bool idle() const { return !active_; }
    void reset();

private:
    void dropCurrent(const char* reason, std::vector<Drop>& drops);
    uint32_t timeoutMs_;
    bool active_ = false;
    Bytes cur_;
    std::vector<Bytes> packets_;
    uint64_t lastMs_ = 0;
};

// Byte-stream decoder for pipe frames ([len][len bytes]). Feed arbitrary
// chunks of the stream; whole frames come out. A frame with len == 0 or
// len > kMaxPacket is a protocol error (the stream cannot be resynchronised).
class PipeFrameDecoder {
public:
    // Returns false on a protocol error (sets `error`).
    bool feed(std::span<const uint8_t> chunk, std::vector<Bytes>& frames, std::string* error = nullptr);
    size_t buffered() const { return buf_.size(); }

private:
    Bytes buf_;
};

// Appends the pipe frame for one packet to `out`.
void appendPipeFrame(std::span<const uint8_t> packet, Bytes& out);

// Monitor level message (see PROTOCOL.md), already one 16-byte packet.
Bytes monitorLevelPacket(float level01);

std::string hex(std::span<const uint8_t> bytes);

}  // namespace pod::ctl
