// Unit tests for ctl/ (framing, reassembly, pipe frames, hub JSON). No
// hardware. Run with: ctest --test-dir build/x64 -C Release
#include "pod/control_framing.h"
#include "pod/hub_protocol.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace pod::ctl;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        ++g_checks;                                                                 \
        if (!(cond)) {                                                              \
            ++g_failures;                                                           \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                           \
    } while (0)

Bytes fromHex(const std::string& s) {
    Bytes b;
    for (size_t i = 0; i + 1 < s.size();) {
        if (s[i] == ' ') {
            ++i;
            continue;
        }
        b.push_back(static_cast<uint8_t>(std::stoul(s.substr(i, 2), nullptr, 16)));
        i += 2;
    }
    return b;
}

void put32(Bytes& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

uint32_t f32bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

// Editor-protocol message, same layout as hd500-editor's frame().
Bytes frame(uint8_t cmd, const std::vector<uint32_t>& words, bool fromPedal, size_t bodyBytes = 0) {
    const size_t n = 2 + words.size() + bodyBytes / 4;
    Bytes m;
    if (fromPedal) {
        put32(m, static_cast<uint32_t>((n - 1) | 0x000A0000u | (0x08u << 24)));
        put32(m, (static_cast<uint32_t>(cmd) << 24) | 0x4000u);
    } else {
        put32(m, static_cast<uint32_t>((n - 1) | 0x000A0000u | (0x40u << 24)));
        put32(m, (static_cast<uint32_t>(cmd) << 24) | 0x0801u);
    }
    for (uint32_t w : words) put32(m, w);
    for (size_t i = 0; i < bodyBytes; ++i) m.push_back(static_cast<uint8_t>(i * 7 + 3));
    return m;
}

struct Feed {
    std::vector<Reassembler::Message> msgs;
    std::vector<Reassembler::Drop> drops;
};

Feed feedAll(Reassembler& r, const std::vector<Bytes>& packets, uint64_t t0 = 0) {
    Feed f;
    uint64_t t = t0;
    for (const auto& p : packets) r.feed(p, t++, f.msgs, f.drops);
    return f;
}

void testPacketize() {
    const Bytes msg = frame(0x02, {0xFFFFFFFF}, false, 4096);
    CHECK(msg.size() == 4108);
    const auto pk = packetize(msg);
    CHECK(pk.size() == 69);  // 68 x 60 + 28
    CHECK(pk.front()[0] == 60 && pk.front()[2] == kTypeFirst);
    CHECK(pk[1][2] == kTypeContinue);
    CHECK(pk.back()[0] == 4108 - 68 * 60);
    for (const auto& p : pk) CHECK(validPacket(p));
    Bytes joined;
    for (const auto& p : pk) joined.insert(joined.end(), p.begin() + 4, p.end());
    CHECK(joined == msg);
}

void testRoundTripPresetLoad() {
    const Bytes msg = frame(0x01, {}, true, 4096);
    CHECK(msg.size() == 4104);
    Reassembler r;
    auto f = feedAll(r, packetize(msg));
    CHECK(f.msgs.size() == 1);
    CHECK(f.drops.empty());
    if (!f.msgs.empty()) {
        CHECK(f.msgs[0].data == msg);
        CHECK(f.msgs[0].packets.size() == 69);
    }
    CHECK(r.idle());
}

void testSplitAtEveryOffset() {
    const Bytes msg = frame(0x2D, {0, 3, 1, 0x3F100005, f32bits(0.5f)}, true);
    for (size_t cut = 1; cut < msg.size(); ++cut) {
        Bytes a = {static_cast<uint8_t>(cut), 0, kTypeFirst, 0};
        a.insert(a.end(), msg.begin(), msg.begin() + static_cast<ptrdiff_t>(cut));
        Bytes b = {static_cast<uint8_t>(msg.size() - cut), 0, kTypeContinue, 0};
        b.insert(b.end(), msg.begin() + static_cast<ptrdiff_t>(cut), msg.end());
        Reassembler r;
        auto f = feedAll(r, {a, b});
        CHECK(f.msgs.size() == 1);
        CHECK(f.drops.empty());
        if (f.msgs.size() == 1) CHECK(f.msgs[0].data == msg);
    }
}

void testDriverSamples20261208() {
    // The first 20 "ctrl IN" lines of the ASIO driver log, 2026-12-08.
    const char* lines[] = {
        "0c 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00",
        "08 00 04 00 01 00 00 00 fe fd 7d 3f",
        "14 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00 01 00 00 00 fc fb 7b 3f",
        "0c 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00",
        "08 00 04 00 01 00 00 00 fa f9 79 3f",
        "08 00 01 00 04 00 0a 08 00 40 00 35",
        "0c 00 04 00 00 00 00 00 01 00 00 00 f8 f7 77 3f",
        "10 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00 01 00 00 00",
        "04 00 04 00 f7 f6 76 3f",
        "08 00 01 00 04 00 0a 08 00 40 00 35",
        "0c 00 04 00 00 00 00 00 01 00 00 00 f5 f4 74 3f",
        "08 00 01 00 04 00 0a 08 00 40 00 35",
        "0c 00 04 00 00 00 00 00 01 00 00 00 f3 f2 72 3f",
        "0c 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00",
        "08 00 04 00 01 00 00 00 f2 f1 71 3f",
        "10 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00 01 00 00 00",
        "04 00 04 00 f0 ef 6f 3f",
        "14 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00 01 00 00 00 ed ec 6c 3f",
        "14 00 01 00 04 00 0a 08 00 40 00 35 00 00 00 00 01 00 00 00 ea e9 69 3f",
        "04 00 01 00 04 00 0a 08",
    };
    Reassembler r;
    Feed f;
    for (const char* l : lines) {
        std::vector<Bytes> pk;
        CHECK(splitRead(fromHex(l), pk));
        for (const auto& p : pk) r.feed(p, 0, f.msgs, f.drops);
    }
    CHECK(f.msgs.size() == 11);
    CHECK(f.drops.empty());
    CHECK(!r.idle());  // the last line starts a 12th message
    const int expected[] = {253, 251, 249, 247, 246, 244, 242, 241, 239, 236, 233};
    for (size_t i = 0; i < f.msgs.size() && i < 11; ++i) {
        const auto h = decodeHeader(f.msgs[i].data);
        CHECK(h && h->cmd == 0x35 && h->fromPedal && h->sizeBytes == 20 && h->subsystem == 0x0A);
        float v;
        std::memcpy(&v, f.msgs[i].data.data() + 16, 4);
        CHECK(std::lround(v * 255.0f) == expected[i]);
    }
}

void testSplitRead() {
    const auto pk = packetize(frame(0x01, {}, true, 4096));
    Bytes read;  // a 512-byte driver read: 8 full packets
    for (int i = 0; i < 8; ++i) read.insert(read.end(), pk[i].begin(), pk[i].end());
    std::vector<Bytes> out;
    CHECK(splitRead(read, out));
    CHECK(out.size() == 8);
    out.clear();
    read.pop_back();
    CHECK(!splitRead(read, out));
    out.clear();
    CHECK(!splitRead(Bytes{1, 0}, out));
}

void testGarbage() {
    Reassembler r;
    Feed f;
    r.feed(Bytes{4, 0, 4, 0, 1, 2, 3, 4}, 0, f.msgs, f.drops);  // orphan continuation
    CHECK(f.msgs.empty() && f.drops.size() == 1);
    r.feed(Bytes{4, 0, 9, 0, 1, 2, 3, 4}, 0, f.msgs, f.drops);  // unknown type
    CHECK(f.drops.size() == 2);
    r.feed(Bytes{9, 0, 1, 0, 1, 2}, 0, f.msgs, f.drops);        // length byte mismatch
    CHECK(f.drops.size() == 3);
    Bytes big(65, 0);
    big[0] = 61;
    big[2] = 1;
    r.feed(big, 0, f.msgs, f.drops);                             // longer than 64
    CHECK(f.drops.size() == 4);
    // Declared size far too large: dropped as soon as word0 is known.
    r.feed(Bytes{4, 0, 1, 0, 0xFF, 0xFF, 0x0A, 0x08}, 0, f.msgs, f.drops);
    CHECK(f.drops.size() == 5 && r.idle());
    // A new first packet interrupts an incomplete message.
    const auto pk = packetize(frame(0x01, {}, true, 4096));
    r.feed(pk[0], 0, f.msgs, f.drops);
    const Bytes small = frame(0x27, {41}, true);
    for (const auto& p : packetize(small)) r.feed(p, 1, f.msgs, f.drops);
    CHECK(f.drops.size() == 6);
    CHECK(f.msgs.size() == 1 && f.msgs[0].data == small);
    CHECK(f.msgs.empty() || f.drops.back().bytes == 60);
}

void testTimeout() {
    Reassembler r(400);
    Feed f;
    const auto pk = packetize(frame(0x01, {}, true, 4096));
    r.feed(pk[0], 1000, f.msgs, f.drops);
    CHECK(!r.expire(1399, f.drops));
    CHECK(r.expire(1400, f.drops));
    CHECK(f.drops.size() == 1 && r.idle());
    CHECK(!r.expire(5000, f.drops));
}

void testExtraBytes() {
    // First packet declares 12 bytes but carries 16: message cut, extra reported.
    Bytes p = {16, 0, 1, 0};
    const Bytes m = frame(0x27, {41}, true);
    p.insert(p.end(), m.begin(), m.end());
    p.insert(p.end(), {9, 9, 9, 9});
    Reassembler r;
    Feed f;
    r.feed(p, 0, f.msgs, f.drops);
    CHECK(f.msgs.size() == 1 && f.msgs[0].data == m);
    CHECK(f.drops.size() == 1 && f.drops[0].bytes == 4);
}

void testDecodeHeader() {
    CHECK(!decodeHeader(Bytes{1, 2, 3}));
    const auto mon = monitorLevelPacket(1.0f);
    CHECK(hex(mon) == "0c 00 01 00 02 00 04 41 04 00 13 00 00 00 80 3f");
    CHECK(validPacket(mon));
    const auto h = decodeHeader(std::span(mon).subspan(4));
    CHECK(h && h->word0 == 0x41040002 && h->word1 == 0x00130004 && h->subsystem == 0x04 && h->sizeBytes == 12);
    Reassembler r;
    Feed f;
    r.feed(mon, 0, f.msgs, f.drops);
    CHECK(f.msgs.size() == 1 && f.msgs[0].data.size() == 12);
    CHECK(hex(monitorLevelPacket(-3.0f)).substr(36) == "00 00 00 00");
    CHECK(hex(monitorLevelPacket(std::nanf(""))).substr(36) == "00 00 00 00");
    const auto q = frame(0x00, {0xFFFFFFFF}, false);
    const auto hq = decodeHeader(q);
    CHECK(hq && !hq->fromPedal && hq->cmd == 0x00 && hq->sizeBytes == 12);
}

void testPipeFrames() {
    const auto pk = packetize(frame(0x01, {}, true, 4096));
    Bytes stream;
    for (const auto& p : pk) appendPipeFrame(p, stream);
    // Feed in awkward chunk sizes.
    for (size_t step : {size_t{1}, size_t{3}, size_t{64}, size_t{65}, size_t{1000}, stream.size()}) {
        PipeFrameDecoder d;
        std::vector<Bytes> frames;
        bool ok = true;
        for (size_t o = 0; o < stream.size(); o += step)
            ok &= d.feed(std::span(stream).subspan(o, std::min(step, stream.size() - o)), frames);
        CHECK(ok);
        CHECK(frames == pk);
        CHECK(d.buffered() == 0);
    }
    PipeFrameDecoder bad;
    std::vector<Bytes> frames;
    std::string err;
    CHECK(!bad.feed(Bytes{0}, frames, &err) && !err.empty());
    CHECK(!bad.feed(Bytes{65, 1, 2}, frames, &err));
    PipeFrameDecoder partial;
    CHECK(partial.feed(Bytes{5, 1, 2}, frames));
    CHECK(frames.empty() && partial.buffered() == 3);
}

void testJson() {
    std::string err;
    auto o = parseFlatJson(R"({"op":"hello","client":"asio","version":"1.1.0","id":7})", &err);
    CHECK(o.has_value());
    if (o) {
        CHECK(getString(*o, "op") == std::optional<std::string>("hello"));
        CHECK(getNumber(*o, "id") == std::optional<double>(7));
        CHECK(!getString(*o, "id"));
        CHECK(!getString(*o, "missing"));
    }
    o = parseFlatJson(R"(  { "op" : "monitor", "level": 0.5e0, "on": true, "x": null, "s": "a\"b\\\u00e9\ud83c\udfb8" } )");
    CHECK(o.has_value());
    if (o) {
        CHECK(getNumber(*o, "level") == std::optional<double>(0.5));
        CHECK(getBool(*o, "on") == std::optional<bool>(true));
        CHECK(getString(*o, "s") == std::optional<std::string>("a\"b\\\xC3\xA9\xF0\x9F\x8E\xB8"));
    }
    CHECK(parseFlatJson("{}").has_value());
    for (const char* bad : {"", "[]", "{", "{\"a\":}", "{\"a\":[1]}", "{\"a\":{}}", "{\"a\":1,}",
                            "{\"a\":1} x", "{a:1}", "{\"a\":\"\x01\"}", "{\"a\":01x}", "{\"a\":\"\\ud800\"}",
                            "{\"a\":nan}", "{\"a\":1e999}"}) {
        CHECK(!parseFlatJson(bad).has_value());
    }
    const auto req = parseFlatJson(R"({"op":"status","id":"abc"})");
    JsonWriter w;
    w.boolean("ok", true).id(*req).str("hub", "1.1.0").num("level", 0.25).integer("n", -3).null("e");
    CHECK(w.line() == "{\"ok\":true,\"id\":\"abc\",\"hub\":\"1.1.0\",\"level\":0.25,\"n\":-3,\"e\":null}\n");
    CHECK(jsonEscape("a\"\\\n\x01") == "a\\\"\\\\\\n\\u0001");
    // What we write, we can read back.
    JsonWriter w2;
    w2.str("s", "x\"y\n\x02z").num("v", 1.5);
    std::string line = w2.line();
    line.pop_back();
    const auto back = parseFlatJson(line);
    CHECK(back && getString(*back, "s") == std::optional<std::string>("x\"y\n\x02z"));
}

}  // namespace

int main() {
    const std::pair<const char*, std::function<void()>> tests[] = {
        {"packetize", testPacketize},
        {"round trip PresetLoad", testRoundTripPresetLoad},
        {"split at every offset", testSplitAtEveryOffset},
        {"driver samples 2026-12-08", testDriverSamples20261208},
        {"splitRead", testSplitRead},
        {"garbage", testGarbage},
        {"timeout", testTimeout},
        {"extra bytes", testExtraBytes},
        {"decodeHeader / monitor", testDecodeHeader},
        {"pipe frames", testPipeFrames},
        {"json", testJson},
    };
    for (const auto& [name, fn] : tests) {
        const int before = g_failures;
        fn();
        std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", name);
    }
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
