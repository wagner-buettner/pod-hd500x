#include "pod/control_framing.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace pod::ctl {

namespace {

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

std::vector<Bytes> packetize(std::span<const uint8_t> message, size_t chunk) {
    if (chunk == 0 || chunk > kMaxPacket - kPacketHeader) chunk = kChunk;
    std::vector<Bytes> out;
    uint8_t type = kTypeFirst;
    for (size_t o = 0; o < message.size(); o += chunk) {
        const size_t n = std::min(chunk, message.size() - o);
        Bytes p;
        p.reserve(kPacketHeader + n);
        p.push_back(static_cast<uint8_t>(n));
        p.push_back(0);
        p.push_back(type);
        p.push_back(0);
        p.insert(p.end(), message.begin() + static_cast<ptrdiff_t>(o),
                 message.begin() + static_cast<ptrdiff_t>(o + n));
        out.push_back(std::move(p));
        type = kTypeContinue;
    }
    return out;
}

bool splitRead(std::span<const uint8_t> read, std::vector<Bytes>& packets) {
    size_t o = 0;
    while (o < read.size()) {
        if (read.size() - o < kPacketHeader) return false;
        const size_t n = read[o];
        if (o + kPacketHeader + n > read.size()) return false;
        packets.emplace_back(read.begin() + static_cast<ptrdiff_t>(o),
                             read.begin() + static_cast<ptrdiff_t>(o + kPacketHeader + n));
        o += kPacketHeader + n;
    }
    return true;
}

bool validPacket(std::span<const uint8_t> p, std::string* why) {
    auto fail = [&](const char* s) {
        if (why) *why = s;
        return false;
    };
    if (p.size() < kPacketHeader) return fail("shorter than the 4-byte header");
    if (p.size() > kMaxPacket) return fail("longer than 64 bytes");
    if (p[0] != p.size() - kPacketHeader) return fail("length byte does not match the packet");
    if (p[2] != kTypeFirst && p[2] != kTypeContinue) return fail("unknown packet type");
    return true;
}

std::optional<Header> decodeHeader(std::span<const uint8_t> m) {
    if (m.size() < 8) return std::nullopt;
    Header h;
    h.word0 = le32(m.data());
    h.word1 = le32(m.data() + 4);
    h.sizeBytes = (static_cast<size_t>(h.word0 & 0xFFFF) + 1) * 4;
    h.cmd = static_cast<uint8_t>(h.word1 >> 24);
    h.subsystem = static_cast<uint8_t>((h.word0 >> 16) & 0xFF);
    h.fromPedal = (h.word0 >> 24) == 0x08;
    return h;
}

void Reassembler::reset() {
    active_ = false;
    cur_.clear();
    packets_.clear();
}

void Reassembler::dropCurrent(const char* reason, std::vector<Drop>& drops) {
    if (active_) drops.push_back({reason, cur_.size()});
    reset();
}

void Reassembler::feed(std::span<const uint8_t> packet, uint64_t nowMs, std::vector<Message>& out,
                       std::vector<Drop>& drops) {
    std::string why;
    if (!validPacket(packet, &why)) {
        drops.push_back({"invalid packet: " + why, packet.size()});
        return;
    }
    const auto data = packet.subspan(kPacketHeader);
    if (packet[2] == kTypeFirst) {
        if (active_) dropCurrent("incomplete message interrupted by a new first packet", drops);
        active_ = true;
        cur_.assign(data.begin(), data.end());
        packets_.assign(1, Bytes(packet.begin(), packet.end()));
    } else {
        if (!active_) {
            drops.push_back({"continuation packet without a first packet", data.size()});
            return;
        }
        cur_.insert(cur_.end(), data.begin(), data.end());
        packets_.emplace_back(packet.begin(), packet.end());
    }
    lastMs_ = nowMs;
    if (cur_.size() < 4) return;
    const size_t size = (static_cast<size_t>(le32(cur_.data()) & 0xFFFF) + 1) * 4;
    if (size < 8 || size > kMaxMessage) {
        dropCurrent("declared message size out of range", drops);
        return;
    }
    if (cur_.size() < size) return;
    Message m;
    if (cur_.size() > size) {
        drops.push_back({"bytes past the declared message size", cur_.size() - size});
        cur_.resize(size);
    }
    m.data = std::move(cur_);
    m.packets = std::move(packets_);
    out.push_back(std::move(m));
    reset();
}

bool Reassembler::expire(uint64_t nowMs, std::vector<Drop>& drops) {
    if (!active_ || nowMs - lastMs_ < timeoutMs_) return false;
    dropCurrent("incomplete message timed out", drops);
    return true;
}

bool PipeFrameDecoder::feed(std::span<const uint8_t> chunk, std::vector<Bytes>& frames,
                            std::string* error) {
    buf_.insert(buf_.end(), chunk.begin(), chunk.end());
    size_t o = 0;
    while (o < buf_.size()) {
        const size_t len = buf_[o];
        if (len == 0 || len > kMaxPacket) {
            if (error) *error = "pipe frame length " + std::to_string(len) + " out of range";
            buf_.clear();
            return false;
        }
        if (buf_.size() - o - 1 < len) break;
        frames.emplace_back(buf_.begin() + static_cast<ptrdiff_t>(o + 1),
                            buf_.begin() + static_cast<ptrdiff_t>(o + 1 + len));
        o += 1 + len;
    }
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(o));
    return true;
}

void appendPipeFrame(std::span<const uint8_t> packet, Bytes& out) {
    out.push_back(static_cast<uint8_t>(packet.size()));
    out.insert(out.end(), packet.begin(), packet.end());
}

Bytes monitorLevelPacket(float level01) {
    if (!(level01 >= 0.0f)) level01 = 0.0f;  // also catches NaN
    if (level01 > 1.0f) level01 = 1.0f;
    Bytes p = {0x0C, 0x00, 0x01, 0x00, 0x02, 0x00, 0x04, 0x41, 0x04, 0x00, 0x13, 0x00, 0, 0, 0, 0};
    std::memcpy(p.data() + 12, &level01, 4);
    return p;
}

std::string hex(std::span<const uint8_t> bytes) {
    std::string s;
    s.reserve(bytes.size() * 3);
    char b[4];
    for (size_t i = 0; i < bytes.size(); ++i) {
        std::snprintf(b, sizeof b, i ? " %02x" : "%02x", bytes[i]);
        s += b;
    }
    return s;
}

}  // namespace pod::ctl
