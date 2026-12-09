// pod-host: console full-duplex test for the POD HD500X (C++ port of
// pod_duplex.py on top of the pod_usb engine).
//
//  - Plays a sine (default 440 Hz, -20 dBFS) to the POD.
//  - Records the POD's capture stream (guitar) to diag/host-<stamp>.wav.
//  - A "client" thread emulates the future ASIO bufferSwitch: it wakes up
//    whenever one period of capture audio is available, consumes it and
//    produces one period of playback audio.
//  - Prints metrics once per second to the console and diag/host-<stamp>.txt.
//
// TURN THE VOLUME DOWN before the first run. Stop with Ctrl+C.
#include "pod/usb_engine.h"

#include <windows.h>
#include <avrt.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

std::atomic<bool> g_quit{false};

BOOL WINAPI onConsoleCtrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        g_quit = true;
        return TRUE;
    }
    return FALSE;
}

struct Options {
    double seconds = 10.0;
    double freq = 440.0;
    double levelDb = -20.0;
    bool silence = false;
    double monitorPct = 100.0;  // < 0: do not send
    int packets = 8;
    int inFlight = 64;
    int outFlight = 8;
    int period = 128;           // client period in frames (future ASIO buffer size)
    int prefillPeriods = 2;     // playback ring prefill, in periods
    double delay = 0.0;         // seconds of silence before the tone
    double monitorEvery = 0.0;  // resend the monitor level every S seconds (0 = never)
    bool listenCtrl = true;     // log messages arriving on EP 0x81
    bool claimControl = true;   // false: leave interface 1 to another process
    bool dither = false;        // add +-1 LSB so the output is never digital zero
    int usbLog = 0;
    pod::Backend backend = pod::Backend::Usbk;
    std::string diagDir;
};

void usage() {
    std::printf(
        "usage: pod-host [options]\n"
        "  --seconds S     run time (default 10; Ctrl+C stops early)\n"
        "  --freq HZ       tone frequency (default 440)\n"
        "  --level DB      tone level in dBFS (default -20)\n"
        "  --silence       play silence instead of the tone\n"
        "  --monitor PCT   monitor level 0-100 sent before streaming, -1 = skip (default 100)\n"
        "  --packets N     iso packets per transfer, 8 = 1 ms (default 8)\n"
        "  --in-flight N   IN transfers in flight (default 64, no latency cost)\n"
        "  --out-flight N  OUT transfers in flight (default 8; adds output latency)\n"
        "  --inflight N    set both\n"
        "  --period N      client period in frames (default 128)\n"
        "  --prefill N     playback prefill in periods (default 2)\n"
        "  --usb-log N     libusb log level 0-4 (default 0)\n"
        "  --backend B     USB backend: usbk (default, libusbK.dll direct) or libusb\n"
        "  --delay S       play silence for S seconds before the tone\n"
        "  --monitor-every S  resend the monitor level message every S seconds\n"
        "  --no-ctrl       do not listen on the control endpoint (EP 0x81)\n"
        "  --no-control    do not claim interface 1 at all (no monitor message, no\n"
        "                  EP 0x81 reader): another process owns the control channel\n"
        "  --dither        add +-1 LSB (-138 dBFS) so playback is never digital zero\n"
        "  --diag DIR      output folder (default: <project>/diag)\n");
}

bool parseArgs(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", name);
                std::exit(1);
            }
            return argv[++i];
        };
        if (a == "--seconds") o.seconds = std::atof(next("--seconds"));
        else if (a == "--freq") o.freq = std::atof(next("--freq"));
        else if (a == "--level") o.levelDb = std::atof(next("--level"));
        else if (a == "--silence") o.silence = true;
        else if (a == "--monitor") o.monitorPct = std::atof(next("--monitor"));
        else if (a == "--packets") o.packets = std::atoi(next("--packets"));
        else if (a == "--inflight") o.inFlight = o.outFlight = std::atoi(next("--inflight"));
        else if (a == "--in-flight") o.inFlight = std::atoi(next("--in-flight"));
        else if (a == "--out-flight") o.outFlight = std::atoi(next("--out-flight"));
        else if (a == "--period") o.period = std::atoi(next("--period"));
        else if (a == "--prefill") o.prefillPeriods = std::atoi(next("--prefill"));
        else if (a == "--usb-log") o.usbLog = std::atoi(next("--usb-log"));
        else if (a == "--delay") o.delay = std::atof(next("--delay"));
        else if (a == "--monitor-every") o.monitorEvery = std::atof(next("--monitor-every"));
        else if (a == "--no-ctrl") o.listenCtrl = false;
        else if (a == "--no-control") o.claimControl = false;
        else if (a == "--dither") o.dither = true;
        else if (a == "--diag") o.diagDir = next("--diag");
        else if (a == "--backend") {
            if (!pod::parseBackend(next("--backend"), o.backend)) {
                std::fprintf(stderr, "--backend must be libusb or usbk\n");
                return false;
            }
        }
        else if (a == "-h" || a == "--help") {
            usage();
            return false;
        } else {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            usage();
            return false;
        }
    }
    if (o.period < 16 || o.period > 4096 || o.prefillPeriods < 1 || o.prefillPeriods > 16) {
        std::fprintf(stderr, "period must be 16-4096 and prefill 1-16\n");
        return false;
    }
    return true;
}

// <project>/diag: walk up from the executable until PROTOCOL.md is found.
fs::path defaultDiagDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    for (fs::path p = fs::path(buf).parent_path(); p.has_relative_path(); p = p.parent_path()) {
        if (fs::exists(p / "PROTOCOL.md")) return p / "diag";
    }
    return fs::current_path() / "diag";
}

class Logger {
public:
    bool open(const fs::path& path) {
        file_ = _wfopen(path.c_str(), L"w");
        return file_ != nullptr;
    }
    ~Logger() {
        if (file_) std::fclose(file_);
    }
    void line(const std::string& s) {
        std::lock_guard<std::mutex> lock(mu_);
        std::printf("%s\n", s.c_str());
        std::fflush(stdout);
        if (file_) {
            std::fprintf(file_, "%s\n", s.c_str());
            std::fflush(file_);
        }
    }
    void printf(const char* fmt, ...) {
        char b[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        line(b);
    }

private:
    std::mutex mu_;
    FILE* file_ = nullptr;
};

bool writeWav(const fs::path& path, const std::vector<uint8_t>& pcm) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
    const uint32_t dataBytes = static_cast<uint32_t>(pcm.size());
    std::fwrite("RIFF", 1, 4, f);
    u32(36 + dataBytes);
    std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16);
    u16(1);  // PCM
    u16(pod::kChannels);
    u32(pod::kSampleRate);
    u32(pod::kSampleRate * pod::kFrameBytes);
    u16(pod::kFrameBytes);
    u16(24);
    std::fwrite("data", 1, 4, f);
    u32(dataBytes);
    std::fwrite(pcm.data(), 1, pcm.size(), f);
    return std::fclose(f) == 0;
}

inline int32_t s24(const uint8_t* p) {
    int32_t v = p[0] | (p[1] << 8) | (p[2] << 16);
    return (v & 0x800000) ? v - (1 << 24) : v;
}

inline void put24(uint8_t* p, int32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
}

// Client side: emulates the ASIO bufferSwitch thread.
// System stall probe: an MMCSS thread wakes every 1 ms on a high-resolution
// waitable timer and records how late it woke up. Stalls seen here as well as
// in the USB completion gaps are system-wide (DPC/ISR load), not libusb.
struct StallProbe {
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> maxLateUs{0};  // since the reader last reset it
    std::atomic<uint64_t> over5ms{0};

    void run() {
        DWORD idx = 0;
        HANDLE av = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                                              CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_ALL_ACCESS);
        LARGE_INTEGER freq, prev, now;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&prev);
        while (!stop.load()) {
            LARGE_INTEGER due;
            due.QuadPart = -10000;  // 1 ms, relative
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 100);
            QueryPerformanceCounter(&now);
            const int64_t us = (now.QuadPart - prev.QuadPart) * 1000000 / freq.QuadPart;
            prev = now;
            const auto late = static_cast<uint32_t>(us > 1000 ? us - 1000 : 0);
            if (late > maxLateUs.load()) maxLateUs.store(late);
            if (late > 5000) over5ms.fetch_add(1);
        }
        CloseHandle(timer);
        if (av) AvRevertMmThreadCharacteristics(av);
    }
};

struct Client {
    pod::UsbEngine* engine = nullptr;
    HANDLE dataEvent = nullptr;
    int period = 128;
    double phaseStep = 0.0;
    double amp = 0.0;
    double phase = 0.0;
    long long delayFrames = 0;  // silence before the tone
    long long framesOut = 0;
    bool dither = false;

    std::vector<uint8_t> recording;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> periods{0};
    std::atomic<uint64_t> playbackShortFrames{0};  // playback ring full: frames not written
    std::atomic<int> peakL{0}, peakR{0};           // since start
    std::atomic<int> secPeakL{0}, secPeakR{0};     // since last report
    std::atomic<int> minPlaybackFill{INT32_MAX};   // since last report, frames
    bool mmcss = false;

    void run() {
        DWORD idx = 0;
        HANDLE av = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
        mmcss = av != nullptr;
        std::vector<uint8_t> in(static_cast<size_t>(period) * pod::kFrameBytes);
        std::vector<uint8_t> out(in.size());
        pod::FrameRing& cap = engine->capture();
        pod::FrameRing& play = engine->playback();
        while (!stop.load()) {
            WaitForSingleObject(dataEvent, 100);
            while (cap.readableFrames() >= static_cast<size_t>(period)) {
                cap.read(in.data(), static_cast<size_t>(period));
                recording.insert(recording.end(), in.begin(), in.end());
                int pl = 0, pr = 0;
                for (int i = 0; i < period; ++i) {
                    pl = std::max(pl, std::abs(s24(&in[i * 6])));
                    pr = std::max(pr, std::abs(s24(&in[i * 6 + 3])));
                }
                updateMax(peakL, pl);
                updateMax(peakR, pr);
                updateMax(secPeakL, pl);
                updateMax(secPeakR, pr);

                const double a = framesOut >= delayFrames ? amp : 0.0;
                framesOut += period;
                for (int i = 0; i < period; ++i) {
                    const int32_t v = static_cast<int32_t>(std::lround(a * std::sin(phase))) +
                                      (dither ? ((i & 1) ? 1 : -1) : 0);
                    put24(&out[i * 6], v);
                    put24(&out[i * 6 + 3], v);
                    phase += phaseStep;
                    if (phase >= 2.0 * 3.14159265358979323846) phase -= 2.0 * 3.14159265358979323846;
                }
                const int fill = static_cast<int>(play.readableFrames());
                updateMin(minPlaybackFill, fill);
                const size_t w = play.write(out.data(), static_cast<size_t>(period));
                if (w < static_cast<size_t>(period))
                    playbackShortFrames.fetch_add(static_cast<size_t>(period) - w);
                periods.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (av) AvRevertMmThreadCharacteristics(av);
    }

    static void updateMax(std::atomic<int>& a, int v) {
        int cur = a.load(std::memory_order_relaxed);
        while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
        }
    }
    static void updateMin(std::atomic<int>& a, int v) {
        int cur = a.load(std::memory_order_relaxed);
        while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
        }
    }
};

std::string stampNow() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char b[32];
    std::strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tm);
    return b;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parseArgs(argc, argv, opt)) return 1;

    const fs::path diag = opt.diagDir.empty() ? defaultDiagDir() : fs::path(opt.diagDir);
    std::error_code ec;
    fs::create_directories(diag, ec);
    const std::string stamp = stampNow();
    const fs::path wavPath = diag / ("host-" + stamp + ".wav");
    const fs::path logPath = diag / ("host-" + stamp + ".txt");

    Logger log;
    if (!log.open(logPath)) std::fprintf(stderr, "warning: cannot write %s\n", logPath.string().c_str());

    constexpr double kFullScale = 8388608.0;
    if (opt.silence)
        log.printf("pod-host: playback silence, %.0f s", opt.seconds);
    else
        log.printf("pod-host: playback %.0f Hz @ %.0f dBFS, %.0f s", opt.freq, opt.levelDb,
                   opt.seconds);
    log.printf("config: backend %s, %d packets/transfer (%.3f ms), in flight IN %d / OUT %d, "
               "period %d, prefill %d periods",
               pod::backendName(opt.backend), opt.packets, opt.packets / 8.0, opt.inFlight,
               opt.outFlight, opt.period, opt.prefillPeriods);

    SetConsoleCtrlHandler(onConsoleCtrl, TRUE);

    const std::unique_ptr<pod::UsbEngine> enginePtr =
        pod::UsbEngine::create(opt.backend, [&log](const std::string& s) { log.line(s); });
    pod::UsbEngine& engine = *enginePtr;
    pod::EngineConfig cfg;
    cfg.packetsPerTransfer = opt.packets;
    cfg.inTransfers = opt.inFlight;
    cfg.outTransfers = opt.outFlight;
    cfg.monitorLevel = opt.monitorPct < 0 ? -1.0f : static_cast<float>(opt.monitorPct / 100.0);
    cfg.usbLogLevel = opt.usbLog;
    cfg.claimControl = opt.claimControl;
    if (!opt.claimControl) {
        opt.listenCtrl = false;
        opt.monitorEvery = 0.0;
        log.line("--no-control: interface 1 left to another process (no monitor message, "
                 "no EP 0x81 reader)");
    }
    std::string err;
    if (!engine.open(cfg, err)) {
        log.line("error: " + err);
        return 2;
    }

    Client client;
    client.engine = &engine;
    client.period = opt.period;
    client.phaseStep = 2.0 * 3.14159265358979323846 * opt.freq / pod::kSampleRate;
    client.amp = opt.silence ? 0.0 : (kFullScale - 1.0) * std::pow(10.0, opt.levelDb / 20.0);
    client.recording.reserve(static_cast<size_t>((opt.seconds + 2.0) * pod::kSampleRate) *
                             pod::kFrameBytes);
    client.dataEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    engine.setCaptureEvent(client.dataEvent);
    engine.playback().writeSilence(static_cast<size_t>(opt.period) * opt.prefillPeriods);

    client.delayFrames = static_cast<long long>(opt.delay * pod::kSampleRate);
    client.dither = opt.dither;

    StallProbe probe;
    std::thread probeThread(&StallProbe::run, &probe);
    std::thread clientThread(&Client::run, &client);
    const auto t0 = Clock::now();
    auto elapsedS = [&] { return std::chrono::duration<double>(Clock::now() - t0).count(); };
    engine.start();
    log.line("Streaming... play your guitar and listen for the tone on the POD. Ctrl+C stops.");
    if (opt.delay > 0) log.printf("tone starts after %.1f s of silence", opt.delay);

    // Control endpoint listener: logs anything the POD sends on EP 0x81.
    std::atomic<bool> ctrlStop{false};
    std::thread ctrlThread;
    if (opt.listenCtrl) {
        ctrlThread = std::thread([&] {
            uint8_t buf[512];
            while (!ctrlStop.load()) {
                const int n = engine.readControl(buf, sizeof buf, 200);
                if (n > 0) {
                    std::string hex;
                    char b[4];
                    for (int i = 0; i < n; ++i) {
                        std::snprintf(b, sizeof b, i ? " %02x" : "%02x", buf[i]);
                        hex += b;
                    }
                    log.printf("[%.3f s] ctrl IN %d bytes: %s", elapsedS(), n, hex.c_str());
                } else if (n < 0) {
                    log.printf("[%.3f s] ctrl read error %d", elapsedS(), n);
                    Sleep(200);
                }
            }
        });
    }
    double nextMonitor = opt.monitorEvery > 0 ? opt.monitorEvery : 1e300;

    const pod::EngineStats& st = engine.stats();
    uint64_t lastIn = 0, lastOut = 0, lastPeriods = 0;
    int64_t firstOffset = 0;
    bool haveFirstOffset = false;
    auto nextReport = t0 + std::chrono::seconds(1);
    int sec = 0;
    while (!g_quit.load() && engine.running() && !engine.deviceLost()) {
        const auto now = Clock::now();
        if (std::chrono::duration<double>(now - t0).count() >= opt.seconds) break;
        if (elapsedS() >= nextMonitor) {
            nextMonitor += opt.monitorEvery;
            log.printf("[%.3f s] resending monitor level", elapsedS());
            engine.sendMonitorLevel(cfg.monitorLevel < 0 ? 1.0f : cfg.monitorLevel);
        }
        if (now < nextReport) {
            Sleep(20);
            continue;
        }
        nextReport += std::chrono::seconds(1);
        ++sec;
        const uint64_t in = st.inFrames.load(), out = st.outFrames.load();
        const uint64_t periods = client.periods.load();
        const int64_t offset = static_cast<int64_t>(out) -
                               static_cast<int64_t>(in + st.gapFrames.load());
        if (!haveFirstOffset) {
            firstOffset = offset;
            haveFirstOffset = true;
        }
        const int minFill = client.minPlaybackFill.exchange(INT32_MAX);
        char frameCols[160] = "";
        if (st.frameInfo.load()) {
            const int32_t margin = st.minOutMarginFrames.exchange(INT32_MAX);
            std::snprintf(frameCols, sizeof frameCols,
                          " skip in/out=%llu/%llu lag in/out=%u/%ums late=%llu margin=%d isoerr=%llu/%llu",
                          static_cast<unsigned long long>(st.inFrameSkips.load()),
                          static_cast<unsigned long long>(st.outFrameSkips.load()),
                          st.maxInLagFrames.exchange(0), st.maxOutLagFrames.exchange(0),
                          static_cast<unsigned long long>(st.outLateTransfers.load()),
                          margin == INT32_MAX ? -99 : margin,
                          static_cast<unsigned long long>(st.inIsoErrorTransfers.load()),
                          static_cast<unsigned long long>(st.outIsoErrorTransfers.load()));
        }
        log.printf(
            "t=%3ds in=%6llu out=%6llu out-in=%+5lld fb=%3d cap=%4zu play=%4zu(min %4d) "
            "per=%4llu err in/pkt/out/opkt/sub=%llu/%llu/%llu/%llu/%llu empty=%llu gap=%llu under=%llu over=%llu "
            "gapms in/out=%.1f/%.1f starve=%llu%s syslate=%.1fms peak L/R=%.3f/%.3f",
            sec, static_cast<unsigned long long>(in - lastIn),
            static_cast<unsigned long long>(out - lastOut), static_cast<long long>(offset),
            st.feedbackBacklog.load(), engine.capture().readableFrames(),
            engine.playback().readableFrames(), minFill == INT32_MAX ? -1 : minFill,
            static_cast<unsigned long long>(periods - lastPeriods),
            static_cast<unsigned long long>(st.inTransferErrors.load()),
            static_cast<unsigned long long>(st.inPacketErrors.load()),
            static_cast<unsigned long long>(st.outTransferErrors.load()),
            static_cast<unsigned long long>(st.outPacketErrors.load()),
            static_cast<unsigned long long>(st.submitErrors.load()),
            static_cast<unsigned long long>(st.inEmptyPackets.load()),
            static_cast<unsigned long long>(st.gapFrames.load()),
            static_cast<unsigned long long>(st.underrunFrames.load()),
            static_cast<unsigned long long>(st.overrunFrames.load()),
            engine.stats().maxInGapUs.exchange(0) / 1000.0,
            engine.stats().maxOutGapUs.exchange(0) / 1000.0,
            static_cast<unsigned long long>(st.outStarvations.load()), frameCols,
            probe.maxLateUs.exchange(0) / 1000.0,
            client.secPeakL.exchange(0) / kFullScale, client.secPeakR.exchange(0) / kFullScale);
        lastIn = in;
        lastOut = out;
        lastPeriods = periods;
    }
    const bool lost = engine.deviceLost();
    if (g_quit.load()) log.line("Ctrl+C: stopping.");

    engine.stop();
    const double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();
    client.stop = true;
    SetEvent(client.dataEvent);
    clientThread.join();
    probe.stop = true;
    probeThread.join();
    ctrlStop = true;
    if (ctrlThread.joinable()) ctrlThread.join();
    engine.close();
    CloseHandle(client.dataEvent);

    const bool wavOk = writeWav(wavPath, client.recording);

    auto u = [](const std::atomic<uint64_t>& a) {
        return static_cast<unsigned long long>(a.load());
    };
    const int64_t finalOffset =
        static_cast<int64_t>(st.outFrames.load()) -
        static_cast<int64_t>(st.inFrames.load() + st.gapFrames.load());
    log.line("");
    log.line("=== Summary ===");
    log.printf("Elapsed: %.2f s%s", elapsed, lost ? "  (POD DISCONNECTED)" : "");
    log.printf("USB thread MMCSS: %s, client thread MMCSS: %s", engine.mmcssActive() ? "yes" : "no",
               client.mmcss ? "yes" : "no");
    log.printf("IN : packets=%llu frames=%llu empty=%llu pkt_errors=%llu xfer_errors=%llu => %.0f Hz",
               u(st.inPackets), u(st.inFrames), u(st.inEmptyPackets), u(st.inPacketErrors),
               u(st.inTransferErrors), st.inFrames.load() / elapsed);
    log.printf("OUT: transfers=%llu frames=%llu pkt_errors=%llu xfer_errors=%llu => %.0f Hz",
               u(st.outTransfers), u(st.outFrames), u(st.outPacketErrors),
               u(st.outTransferErrors), st.outFrames.load() / elapsed);
    std::string sizes = "OUT packet sizes (frames):";
    for (int f = 0; f <= pod::kMaxFramesPerPacket; ++f) {
        if (st.outPacketSizes[f].load())
            sizes += " " + std::to_string(f) + ":" + std::to_string(st.outPacketSizes[f].load());
    }
    log.line(sizes);
    log.printf("OUT starvations (completion gap > OUT queue): %llu   system timer wakeups late > 5 ms: %llu",
               u(st.outStarvations), u(probe.over5ms));
    if (st.frameInfo.load())
        log.printf("USB schedule holes (usbk frame numbers): IN %llu (%llu frames lost), "
                   "OUT %llu (%llu frames)",
                   u(st.inFrameSkips), u(st.inSkippedFrames), u(st.outFrameSkips),
                   u(st.outSkippedFrames));
    if (st.frameInfo.load())
        log.printf("OUT transfers submitted too late for the bus: %llu (%llu frames of playback "
                   "lost); transfers with iso packet errors IN %llu / OUT %llu",
                   u(st.outLateTransfers), u(st.outLateFrames), u(st.inIsoErrorTransfers),
                   u(st.outIsoErrorTransfers));
    log.printf("Feedback: used=%llu default=%llu dropped=%llu", u(st.feedbackUsed),
               u(st.feedbackDefault), u(st.feedbackDropped));
    log.printf("out-(in+gap) offset: first report %+lld, end %+lld (drift %+lld frames)",
               static_cast<long long>(firstOffset), static_cast<long long>(finalOffset),
               static_cast<long long>(finalOffset - firstOffset));
    log.printf("Gap (silence-filled IN) frames=%llu  underrun frames=%llu  overrun frames=%llu  submit errors=%llu  client short "
               "writes=%llu  client periods=%llu",
               u(st.gapFrames), u(st.underrunFrames), u(st.overrunFrames), u(st.submitErrors),
               u(client.playbackShortFrames), u(client.periods));
    log.printf("Capture peak L=%.3f R=%.3f", client.peakL.load() / kFullScale,
               client.peakR.load() / kFullScale);
    log.line(std::string("WAV: ") + wavPath.string() + (wavOk ? "" : "  (WRITE FAILED)"));
    log.line(std::string("Log: ") + logPath.string());
    return lost ? 3 : 0;
}
