// asio-test: minimal ASIO host for the POD HD500X (Open) driver.
//
// Loads the driver DLL directly (no registry needed), runs it for a few
// seconds with a 440 Hz tone on the outputs, records the inputs to
// diag/asio-test-<stamp>.wav and checks the callback timing.
//
//   asio-test [--dll PATH] [--buffer N] [--seconds S] [--output-ready] [--time-info]
//             [--level DB] [--silence] [--delay S]
//   --delay S: play silence for S seconds, then the tone (tests muting after silence)
#include <windows.h>
#include <objbase.h>

#include "asiosys.h"
#include "asio.h"
#include "iasiodrv.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// {B7597D84-C6D3-4B07-BE4D-A17C94338AA0}
constexpr CLSID kClsid = {0xb7597d84, 0xc6d3, 0x4b07,
                          {0xbe, 0x4d, 0xa1, 0x7c, 0x94, 0x33, 0x8a, 0xa0}};

IASIO* g_drv = nullptr;
long g_bs = 0;
bool g_useOutputReady = false;
bool g_timeInfo = false;
ASIOBufferInfo g_buf[4];
double g_phase = 0.0, g_step = 0.0, g_amp = 0.0;
long long g_delayFrames = 0, g_framesOut = 0;
std::vector<uint8_t> g_rec;
std::atomic<long> g_switches{0};
std::atomic<long> g_latChanged{0}, g_reset{0};
LARGE_INTEGER g_qpf, g_last;
double g_maxGapMs = 0.0, g_sumGapMs = 0.0;
int g_peakL = 0, g_peakR = 0;
long long g_posErrors = 0, g_lastPos = -1;

inline int32_t rd24(const uint8_t* p) {
    int32_t v = p[0] | (p[1] << 8) | (p[2] << 16);
    return (v & 0x800000) ? v - (1 << 24) : v;
}
inline void wr24(uint8_t* p, int32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
}

void process(long index) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_switches.load() > 0) {
        const double ms = (now.QuadPart - g_last.QuadPart) * 1000.0 / g_qpf.QuadPart;
        g_maxGapMs = std::max(g_maxGapMs, ms);
        g_sumGapMs += ms;
    }
    g_last = now;

    const uint8_t* inL = static_cast<uint8_t*>(g_buf[0].buffers[index]);
    const uint8_t* inR = static_cast<uint8_t*>(g_buf[1].buffers[index]);
    uint8_t* outL = static_cast<uint8_t*>(g_buf[2].buffers[index]);
    uint8_t* outR = static_cast<uint8_t*>(g_buf[3].buffers[index]);
    for (long f = 0; f < g_bs; ++f) {
        const int32_t l = rd24(inL + f * 3), r = rd24(inR + f * 3);
        g_peakL = std::max(g_peakL, std::abs(l));
        g_peakR = std::max(g_peakR, std::abs(r));
        uint8_t fr[6];
        wr24(fr, l);
        wr24(fr + 3, r);
        g_rec.insert(g_rec.end(), fr, fr + 6);

        const double amp = g_framesOut++ < g_delayFrames ? 0.0 : g_amp;
        const int32_t v = static_cast<int32_t>(std::lround(amp * std::sin(g_phase)));
        wr24(outL + f * 3, v);
        wr24(outR + f * 3, v);
        g_phase += g_step;
        if (g_phase > 6.283185307179586) g_phase -= 6.283185307179586;
    }
    g_switches.fetch_add(1);
    if (g_useOutputReady) g_drv->outputReady();
}

void cbBufferSwitch(long index, ASIOBool) { process(index); }

ASIOTime* cbBufferSwitchTimeInfo(ASIOTime* t, long index, ASIOBool) {
    const long long pos = (static_cast<long long>(t->timeInfo.samplePosition.hi) << 32) |
                          t->timeInfo.samplePosition.lo;
    if (g_lastPos >= 0 && pos != g_lastPos + g_bs) ++g_posErrors;
    g_lastPos = pos;
    process(index);
    return t;
}

void cbSampleRateDidChange(ASIOSampleRate) {}

long cbAsioMessage(long selector, long value, void*, double*) {
    switch (selector) {
        case kAsioSelectorSupported:
            return (value == kAsioEngineVersion || value == kAsioResetRequest ||
                    value == kAsioLatenciesChanged ||
                    (value == kAsioSupportsTimeInfo && g_timeInfo))
                       ? 1
                       : 0;
        case kAsioEngineVersion:
            return 2;
        case kAsioSupportsTimeInfo:
            return g_timeInfo ? 1 : 0;
        case kAsioLatenciesChanged:
            ++g_latChanged;
            return 1;
        case kAsioResetRequest:
            ++g_reset;
            return 1;
        default:
            return 0;
    }
}

bool writeWav(const fs::path& path, const std::vector<uint8_t>& pcm) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
    std::fwrite("RIFF", 1, 4, f);
    u32(36 + static_cast<uint32_t>(pcm.size()));
    std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16);
    u16(1);
    u16(2);
    u32(48000);
    u32(48000 * 6);
    u16(6);
    u16(24);
    std::fwrite("data", 1, 4, f);
    u32(static_cast<uint32_t>(pcm.size()));
    std::fwrite(pcm.data(), 1, pcm.size(), f);
    return std::fclose(f) == 0;
}

fs::path exeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

fs::path diagDir() {
    for (fs::path p = exeDir(); p.has_relative_path(); p = p.parent_path())
        if (fs::exists(p / "PROTOCOL.md")) return p / "diag";
    return fs::current_path() / "diag";
}

}  // namespace

int main(int argc, char** argv) {
    fs::path dll = exeDir() / "pod_hd500x_asio.dll";
    long bs = 128;
    double seconds = 10.0, levelDb = -20.0;
    bool silence = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? argv[++i] : (std::exit(1), ""); };
        if (a == "--dll") dll = next();
        else if (a == "--buffer") bs = std::atol(next());
        else if (a == "--seconds") seconds = std::atof(next());
        else if (a == "--output-ready") g_useOutputReady = true;
        else if (a == "--time-info") g_timeInfo = true;
        else if (a == "--level") levelDb = std::atof(next());
        else if (a == "--silence") silence = true;
        else if (a == "--delay") g_delayFrames = static_cast<long long>(std::atof(next()) * 48000);
        else {
            std::printf("usage: asio-test [--dll PATH] [--buffer N] [--seconds S] "
                        "[--output-ready] [--time-info] [--level DB] [--silence]\n");
            return 1;
        }
    }

    CoInitialize(nullptr);
    HMODULE mod = LoadLibraryW(dll.c_str());
    if (!mod) {
        std::printf("cannot load %s (error %lu)\n", dll.string().c_str(), GetLastError());
        return 1;
    }
    using GetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    auto getClassObject =
        reinterpret_cast<GetClassObjectFn>(GetProcAddress(mod, "DllGetClassObject"));
    IClassFactory* factory = nullptr;
    if (!getClassObject || FAILED(getClassObject(kClsid, IID_IClassFactory,
                                                 reinterpret_cast<void**>(&factory)))) {
        std::printf("DllGetClassObject failed\n");
        return 1;
    }
    // Like real hosts: ask for the CLSID as the interface id.
    HRESULT hr = factory->CreateInstance(nullptr, kClsid, reinterpret_cast<void**>(&g_drv));
    factory->Release();
    if (FAILED(hr) || !g_drv) {
        std::printf("CreateInstance failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return 1;
    }

    char name[32] = "", err[124] = "";
    g_drv->getDriverName(name);
    std::printf("driver: %s v%ld\n", name, g_drv->getDriverVersion());
    if (!g_drv->init(GetConsoleWindow())) {
        g_drv->getErrorMessage(err);
        std::printf("init failed: %s\n", err);
        g_drv->Release();
        return 2;
    }
    long nin = 0, nout = 0, mn = 0, mx = 0, pref = 0, gran = 0;
    g_drv->getChannels(&nin, &nout);
    g_drv->getBufferSize(&mn, &mx, &pref, &gran);
    ASIOSampleRate sr = 0;
    g_drv->getSampleRate(&sr);
    std::printf("channels in %ld / out %ld, buffer min %ld max %ld pref %ld gran %ld, rate %.0f, "
                "can 44100: %s\n",
                nin, nout, mn, mx, pref, gran, sr,
                g_drv->canSampleRate(44100.0) == ASE_OK ? "yes" : "no");
    for (int io = 1; io >= 0; --io) {
        for (long c = 0; c < 2; ++c) {
            ASIOChannelInfo ci{};
            ci.channel = c;
            ci.isInput = io;
            g_drv->getChannelInfo(&ci);
            std::printf("  %-12s type %ld\n", ci.name, ci.type);
        }
    }

    g_bs = bs;
    for (int k = 0; k < 4; ++k) {
        g_buf[k].isInput = k < 2 ? ASIOTrue : ASIOFalse;
        g_buf[k].channelNum = k % 2;
    }
    static ASIOCallbacks cbs = {cbBufferSwitch, cbSampleRateDidChange, cbAsioMessage,
                                cbBufferSwitchTimeInfo};
    if (g_drv->createBuffers(g_buf, 4, bs, &cbs) != ASE_OK) {
        g_drv->getErrorMessage(err);
        std::printf("createBuffers failed: %s\n", err);
        g_drv->Release();
        return 3;
    }
    long inLat = 0, outLat = 0;
    g_drv->getLatencies(&inLat, &outLat);
    std::printf("buffer %ld: latency in %ld / out %ld frames (%.2f / %.2f ms)\n", bs, inLat, outLat,
                inLat / 48.0, outLat / 48.0);

    g_step = 2.0 * 3.141592653589793 * 440.0 / 48000.0;
    g_amp = silence ? 0.0 : 8388607.0 * std::pow(10.0, levelDb / 20.0);
    g_rec.reserve(static_cast<size_t>((seconds + 1) * 48000 * 6));
    // Host pre-fills output buffer B (index 1) before start, as the spec says.
    process(1);
    g_switches = 0;
    QueryPerformanceFrequency(&g_qpf);

    if (g_drv->start() != ASE_OK) {
        g_drv->getErrorMessage(err);
        std::printf("start failed: %s\n", err);
        g_drv->Release();
        return 4;
    }
    std::printf("running %.0f s (%s, %s)...\n", seconds,
                g_useOutputReady ? "outputReady" : "classic double buffer",
                g_timeInfo ? "time info" : "bufferSwitch");
    const DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < static_cast<DWORD>(seconds * 1000) && !g_reset.load()) Sleep(50);
    g_drv->stop();
    const double elapsed = (GetTickCount() - t0) / 1000.0;
    g_drv->getLatencies(&inLat, &outLat);
    g_drv->disposeBuffers();
    g_drv->Release();
    CoUninitialize();

    const long sw = g_switches.load();
    const double expected = elapsed * 48000.0 / bs;
    std::printf("switches %ld (expected ~%.0f), mean interval %.3f ms (nominal %.3f), max %.3f ms\n",
                sw, expected, sw > 1 ? g_sumGapMs / (sw - 1) : 0.0, bs / 48.0, g_maxGapMs);
    std::printf("latency after run: in %ld / out %ld frames; latenciesChanged=%ld reset=%ld "
                "samplePosition errors=%lld\n",
                inLat, outLat, g_latChanged.load(), g_reset.load(), g_posErrors);
    std::printf("input peak L=%.3f R=%.3f\n", g_peakL / 8388608.0, g_peakR / 8388608.0);
    char stamp[32];
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    fs::create_directories(diagDir());
    const fs::path wav = diagDir() / (std::string("asio-test-") + stamp + ".wav");
    std::printf("WAV: %s %s\n", wav.string().c_str(), writeWav(wav, g_rec) ? "" : "(FAILED)");
    return 0;
}
