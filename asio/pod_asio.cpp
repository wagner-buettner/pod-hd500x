#include "pod_asio.h"

#include <avrt.h>
#include <mmsystem.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

std::atomic<long> g_objectCount{0};

namespace {

constexpr int kPacketsPerTransfer = 8;  // 1 ms per transfer
constexpr int kFrameBytes = pod::kFrameBytes;
constexpr int kSampleBytes = pod::kSampleBytes;

void toAsio64(uint64_t v, unsigned long& hi, unsigned long& lo) {
    hi = static_cast<unsigned long>(v >> 32);
    lo = static_cast<unsigned long>(v & 0xFFFFFFFFu);
}

inline int s24(const uint8_t* p) {
    const int v = p[0] | (p[1] << 8) | (p[2] << 16);
    return (v & 0x800000) ? v - (1 << 24) : v;
}

DWORD readDword(const wchar_t* name, DWORD fallback) {
    DWORD v = 0, size = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\PodHD500xOpen\\Asio", name, RRF_RT_REG_DWORD,
                     nullptr, &v, &size) == ERROR_SUCCESS)
        return v;
    return fallback;
}

}  // namespace

// ---------------------------------------------------------------------------
// DriverLog: %LOCALAPPDATA%\PodHD500xOpen\asio-driver.log (appended).
// Note: processes started from a packaged (MSIX) app see a virtualized
// %LOCALAPPDATA%, so their log lands under Packages\<app>\LocalCache.

void DriverLog::open() {
    std::lock_guard<std::mutex> lock(mu_);
    if (f_) return;
    PWSTR base = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base) != S_OK) return;
    std::wstring dir = std::wstring(base) + L"\\PodHD500xOpen";
    CoTaskMemFree(base);
    CreateDirectoryW(dir.c_str(), nullptr);
    // Append across sessions (hosts re-init drivers often); start over at 2 MB.
    const std::wstring path = dir + L"\\asio-driver.log";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    const bool large = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) &&
                       (fa.nFileSizeHigh || fa.nFileSizeLow > 2u * 1024 * 1024);
    f_ = _wfopen(path.c_str(), large ? L"w" : L"a");
    if (f_) {
        wchar_t exe[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::fprintf(f_, "\n==== process %lu: %ls ====\n", GetCurrentProcessId(), exe);
    }
}

void DriverLog::line(const std::string& s) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!f_) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(f_, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                 s.c_str());
    std::fflush(f_);
}

void DriverLog::printf(const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    line(b);
}

// ---------------------------------------------------------------------------
// IUnknown

PodAsio::PodAsio() { ++g_objectCount; }

PodAsio::~PodAsio() {
    stop();
    disposeBuffers();
    engine_.reset();
    log_.line("driver released");
    --g_objectCount;
}

HRESULT STDMETHODCALLTYPE PodAsio::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    // ASIO hosts ask for the driver's CLSID as the interface id.
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, CLSID_PodHd500xAsio)) {
        *ppv = static_cast<IASIO*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE PodAsio::AddRef() { return ++refs_; }

ULONG STDMETHODCALLTYPE PodAsio::Release() {
    const ULONG r = --refs_;
    if (r == 0) delete this;
    return r;
}

// ---------------------------------------------------------------------------
// Init and info

void PodAsio::loadSettings() {
    settings_.inTransfers = std::clamp<int>(readDword(L"InTransfers", 64), 8, 128);
    settings_.outTransfers = std::clamp<int>(readDword(L"OutTransfers", 8), 2, 32);
    settings_.safetyFrames = std::clamp<int>(readDword(L"SafetyFrames", 64), 0, 2048);
    settings_.preferredBuffer = std::clamp<int>(readDword(L"PreferredBuffer", 128), kMinBuffer,
                                                kMaxBuffer);
    settings_.dither = readDword(L"Dither", 1) ? 1 : 0;
    settings_.monitorResendSec = std::clamp<int>(readDword(L"MonitorResendSec", 5), 0, 50);
    settings_.backend = readDword(L"Backend", 1) == 0 ? 0 : 1;
}

void PodAsio::setError(const std::string& s) {
    std::snprintf(errorMessage_, sizeof errorMessage_, "%s", s.c_str());
    log_.line("error: " + s);
}

ASIOBool PodAsio::init(void* /*sysHandle*/) {
    if (initialized_) return ASIOTrue;
    log_.open();
    loadSettings();
    log_.printf("%s v%ld init: in transfers %d, out transfers %d, safety %d frames, "
                "preferred buffer %d, dither %d, monitor resend %d s, backend %s",
                kDriverName, kDriverVersion, settings_.inTransfers, settings_.outTransfers,
                settings_.safetyFrames, settings_.preferredBuffer, settings_.dither,
                settings_.monitorResendSec, settings_.backend ? "usbk" : "libusb");

    engine_ = pod::UsbEngine::create(settings_.backend ? pod::Backend::Usbk : pod::Backend::Libusb,
                                     [this](const std::string& s) { log_.line(s); });
    pod::EngineConfig cfg;
    cfg.packetsPerTransfer = kPacketsPerTransfer;
    cfg.inTransfers = settings_.inTransfers;
    cfg.outTransfers = settings_.outTransfers;
    cfg.monitorLevel = 1.0f;
    cfg.ringFrames = 16384;
    std::string err;
    if (!engine_->open(cfg, err)) {
        if (err.find("claim") != std::string::npos) err += " (POD in use by another program?)";
        setError(err);
        engine_.reset();
        return ASIOFalse;
    }
    initialized_ = true;
    return ASIOTrue;
}

void PodAsio::getDriverName(char* name) { std::snprintf(name, 32, "%s", kDriverName); }

long PodAsio::getDriverVersion() { return kDriverVersion; }

void PodAsio::getErrorMessage(char* string) { std::snprintf(string, 124, "%s", errorMessage_); }

ASIOError PodAsio::getChannels(long* numInputChannels, long* numOutputChannels) {
    if (!initialized_) return ASE_NotPresent;
    if (numInputChannels) *numInputChannels = kNumIn;
    if (numOutputChannels) *numOutputChannels = kNumOut;
    return ASE_OK;
}

long PodAsio::outputLatencyFrames() const {
    const long bs = bufferFrames_ ? bufferFrames_ : settings_.preferredBuffer;
    const long usbQueue = settings_.outTransfers * kPacketsPerTransfer * pod::kNominalFramesPerPacket;
    // Classic double buffering (no outputReady): the host's output is sent
    // one buffer later.
    return settings_.safetyFrames + usbQueue + (hostUsesOutputReady_.load() ? 0 : bs);
}

ASIOError PodAsio::getLatencies(long* inputLatency, long* outputLatency) {
    if (!initialized_) return ASE_NotPresent;
    const long bs = bufferFrames_ ? bufferFrames_ : settings_.preferredBuffer;
    // Input: one ASIO buffer is collected before the switch, plus one USB
    // transfer (1 ms) of transport.
    if (inputLatency) *inputLatency = bs + kPacketsPerTransfer * pod::kNominalFramesPerPacket;
    if (outputLatency) *outputLatency = outputLatencyFrames();
    return ASE_OK;
}

ASIOError PodAsio::getBufferSize(long* minSize, long* maxSize, long* preferredSize,
                                 long* granularity) {
    if (!initialized_) return ASE_NotPresent;
    if (minSize) *minSize = kMinBuffer;
    if (maxSize) *maxSize = kMaxBuffer;
    if (preferredSize) *preferredSize = settings_.preferredBuffer;
    if (granularity) *granularity = -1;  // powers of two
    return ASE_OK;
}

ASIOError PodAsio::canSampleRate(ASIOSampleRate sampleRate) {
    if (!initialized_) return ASE_NotPresent;
    return sampleRate == pod::kSampleRate ? ASE_OK : ASE_NoClock;
}

ASIOError PodAsio::getSampleRate(ASIOSampleRate* sampleRate) {
    if (!initialized_) return ASE_NotPresent;
    if (sampleRate) *sampleRate = pod::kSampleRate;
    return ASE_OK;
}

ASIOError PodAsio::setSampleRate(ASIOSampleRate sampleRate) {
    if (!initialized_) return ASE_NotPresent;
    return sampleRate == pod::kSampleRate ? ASE_OK : ASE_NoClock;
}

ASIOError PodAsio::getClockSources(ASIOClockSource* clocks, long* numSources) {
    if (!clocks || !numSources) return ASE_InvalidParameter;
    if (*numSources < 1) return ASE_InvalidParameter;
    clocks[0].index = 0;
    clocks[0].associatedChannel = -1;
    clocks[0].associatedGroup = -1;
    clocks[0].isCurrentSource = ASIOTrue;
    std::snprintf(clocks[0].name, sizeof clocks[0].name, "POD Internal");
    *numSources = 1;
    return ASE_OK;
}

ASIOError PodAsio::setClockSource(long reference) {
    return reference == 0 ? ASE_OK : ASE_InvalidParameter;
}

ASIOError PodAsio::getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) {
    if (!running_.load()) return ASE_SPNotAdvancing;
    if (sPos) toAsio64(samplePos_.load(), sPos->hi, sPos->lo);
    if (tStamp) toAsio64(sampleTimeNs_.load(), tStamp->hi, tStamp->lo);
    return ASE_OK;
}

ASIOError PodAsio::getChannelInfo(ASIOChannelInfo* info) {
    if (!initialized_) return ASE_NotPresent;
    if (!info) return ASE_InvalidParameter;
    const bool in = info->isInput != ASIOFalse;
    const long n = in ? kNumIn : kNumOut;
    if (info->channel < 0 || info->channel >= n) return ASE_InvalidParameter;
    info->isActive = (in ? inBuf_[info->channel][0] : outBuf_[info->channel][0]) ? ASIOTrue
                                                                                   : ASIOFalse;
    info->channelGroup = 0;
    info->type = ASIOSTInt24LSB;
    std::snprintf(info->name, sizeof info->name, "POD %s %s", in ? "In" : "Out",
                  info->channel == 0 ? "L" : "R");
    return ASE_OK;
}

// ---------------------------------------------------------------------------
// Buffers

ASIOError PodAsio::createBuffers(ASIOBufferInfo* bufferInfos, long numChannels, long bufferSize,
                                 ASIOCallbacks* callbacks) {
    if (!initialized_) return ASE_NotPresent;
    if (running_.load()) return ASE_InvalidMode;
    if (!bufferInfos || !callbacks || numChannels <= 0) return ASE_InvalidParameter;
    if (bufferSize < kMinBuffer || bufferSize > kMaxBuffer) {
        setError("unsupported buffer size " + std::to_string(bufferSize));
        return ASE_InvalidMode;
    }
    disposeBuffers();

    for (long i = 0; i < numChannels; ++i) {
        const ASIOBufferInfo& b = bufferInfos[i];
        const long n = b.isInput ? kNumIn : kNumOut;
        if (b.channelNum < 0 || b.channelNum >= n) {
            setError("invalid channel " + std::to_string(b.channelNum));
            return ASE_InvalidParameter;
        }
    }

    const size_t half = static_cast<size_t>(bufferSize) * kSampleBytes;
    bufferMemory_.assign(half * 2 * static_cast<size_t>(numChannels), 0);
    uint8_t* p = bufferMemory_.data();
    for (long i = 0; i < numChannels; ++i) {
        ASIOBufferInfo& b = bufferInfos[i];
        uint8_t*(&slot)[2] = b.isInput ? inBuf_[b.channelNum] : outBuf_[b.channelNum];
        slot[0] = p;
        slot[1] = p + half;
        b.buffers[0] = slot[0];
        b.buffers[1] = slot[1];
        p += half * 2;
    }

    bufferFrames_ = bufferSize;
    callbacks_ = callbacks;
    timeInfoMode_ = false;
    if (callbacks_->asioMessage &&
        callbacks_->asioMessage(kAsioSelectorSupported, kAsioSupportsTimeInfo, nullptr, nullptr) ==
            1 &&
        callbacks_->asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1 &&
        callbacks_->bufferSwitchTimeInfo) {
        timeInfoMode_ = true;
    }
    outInterleaved_.assign(static_cast<size_t>(bufferSize) * kFrameBytes, 0);
    long inLat = 0, outLat = 0;
    getLatencies(&inLat, &outLat);
    log_.printf("createBuffers: %ld channels, %ld frames (%.2f ms), time info %s, latency in %ld "
                "/ out %ld frames",
                numChannels, bufferSize, bufferSize * 1000.0 / pod::kSampleRate,
                timeInfoMode_ ? "yes" : "no", inLat, outLat);
    return ASE_OK;
}

ASIOError PodAsio::disposeBuffers() {
    if (running_.load()) stop();
    std::memset(inBuf_, 0, sizeof inBuf_);
    std::memset(outBuf_, 0, sizeof outBuf_);
    bufferMemory_.clear();
    callbacks_ = nullptr;
    bufferFrames_ = 0;
    return ASE_OK;
}

// ---------------------------------------------------------------------------
// Start / stop

ASIOError PodAsio::start() {
    if (!initialized_ || !callbacks_) return ASE_NotPresent;
    if (running_.load()) return ASE_OK;
    if (engine_->deviceLost()) {
        setError("POD disconnected");
        return ASE_HWMalfunction;
    }

    engine_->resetRings();
    // Like pod-host: send the monitor level right before streaming, not only
    // at init (hosts may wait long or stop/start many times in between).
    engine_->sendMonitorLevel(1.0f);
    engine_->playback().writeSilence(static_cast<size_t>(bufferFrames_ + settings_.safetyFrames));
    toggle_ = 0;
    pendingOut_ = 1;  // the host fills output buffer B (index 1) before start
    outputReadyFlag_ = false;
    hostUsesOutputReady_ = false;
    latencyChangeSent_ = false;
    resetSent_ = false;
    samplePos_ = 0;
    sampleTimeNs_ = static_cast<uint64_t>(timeGetTime()) * 1000000ull;
    switches_ = 0;
    playbackDropFrames_ = 0;
    lateSwitches_ = 0;
    outputReadyCalls_ = 0;
    outputReadyOutside_ = 0;
    pushes_ = 0;
    inPeak_ = 0;
    outPeak_ = 0;
    std::memset(&asioTime_, 0, sizeof asioTime_);

    dataEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    monitorEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    engine_->setCaptureEvent(dataEvent_);
    stopWorker_ = false;
    running_ = true;
    worker_ = std::thread(&PodAsio::workerMain, this);
    if (!engine_->start()) {
        stopWorker_ = true;
        SetEvent(dataEvent_);
        worker_.join();
        running_ = false;
        CloseHandle(dataEvent_);
        CloseHandle(monitorEvent_);
        dataEvent_ = monitorEvent_ = nullptr;
        setError("USB engine failed to start");
        return ASE_HWMalfunction;
    }
    monitor_ = std::thread(&PodAsio::monitorMain, this);
    stopControl_ = false;
    control_ = std::thread(&PodAsio::controlMain, this);
    probe_ = std::thread(&PodAsio::probeMain, this);
    log_.printf("start: buffer %ld frames, prefill %ld frames", bufferFrames_,
                bufferFrames_ + settings_.safetyFrames);
    return ASE_OK;
}

ASIOError PodAsio::stop() {
    if (!running_.load()) return ASE_OK;
    log_.line("stop: " + statsLine());
    stopWorker_ = true;
    SetEvent(dataEvent_);
    if (worker_.joinable()) worker_.join();
    engine_->stop();
    SetEvent(monitorEvent_);
    if (monitor_.joinable()) monitor_.join();
    stopControl_ = true;
    if (control_.joinable()) control_.join();
    if (probe_.joinable()) probe_.join();
    engine_->setCaptureEvent(nullptr);
    CloseHandle(dataEvent_);
    CloseHandle(monitorEvent_);
    dataEvent_ = monitorEvent_ = nullptr;
    running_ = false;
    return ASE_OK;
}

// ---------------------------------------------------------------------------
// Audio thread

void PodAsio::workerMain() {
    DWORD idx = 0;
    HANDLE av = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
    if (av)
        AvSetMmThreadPriority(av, AVRT_PRIORITY_HIGH);
    else
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    log_.printf("audio thread: MMCSS %s", av ? "active" : "FAILED (time critical instead)");

    std::vector<uint8_t> in(static_cast<size_t>(bufferFrames_) * kFrameBytes);
    pod::FrameRing& cap = engine_->capture();
    const size_t bs = static_cast<size_t>(bufferFrames_);

    while (!stopWorker_.load()) {
        WaitForSingleObject(dataEvent_, 50);
        if (engine_->deviceLost()) {
            if (!resetSent_ && callbacks_ && callbacks_->asioMessage) {
                resetSent_ = true;
                log_.line("POD lost: asking the host to reset the driver");
                if (callbacks_->asioMessage(kAsioSelectorSupported, kAsioResetRequest, nullptr,
                                            nullptr) == 1)
                    callbacks_->asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
            }
            continue;
        }
        bool first = true;
        while (!stopWorker_.load() && cap.readableFrames() >= bs) {
            if (!first) lateSwitches_.fetch_add(1, std::memory_order_relaxed);
            first = false;
            cap.read(in.data(), bs);
            doSwitch(in.data());
        }
    }
    if (av) AvRevertMmThreadCharacteristics(av);
}

void PodAsio::doSwitch(const uint8_t* interleavedIn) {
    const int i = toggle_;
    const long bs = bufferFrames_;

    for (int ch = 0; ch < kNumIn; ++ch) {
        uint8_t* dst = inBuf_[ch][i];
        if (!dst) continue;
        const uint8_t* src = interleavedIn + ch * kSampleBytes;
        int peak = 0;
        for (long f = 0; f < bs; ++f) {
            std::memcpy(dst, src, kSampleBytes);  // S24_3LE == ASIOSTInt24LSB
            peak = std::max(peak, std::abs(s24(src)));
            dst += kSampleBytes;
            src += kFrameBytes;
        }
        if (peak > inPeak_.load(std::memory_order_relaxed))
            inPeak_.store(peak, std::memory_order_relaxed);
    }

    const uint64_t pos = switches_.load(std::memory_order_relaxed) * static_cast<uint64_t>(bs);
    const uint64_t nowNs = static_cast<uint64_t>(timeGetTime()) * 1000000ull;
    samplePos_.store(pos, std::memory_order_relaxed);
    sampleTimeNs_.store(nowNs, std::memory_order_relaxed);

    inSwitch_.store(true, std::memory_order_relaxed);
    if (timeInfoMode_) {
        AsioTimeInfo& ti = asioTime_.timeInfo;
        ti.speed = 1.0;
        toAsio64(nowNs, ti.systemTime.hi, ti.systemTime.lo);
        toAsio64(pos, ti.samplePosition.hi, ti.samplePosition.lo);
        ti.sampleRate = pod::kSampleRate;
        ti.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
        callbacks_->bufferSwitchTimeInfo(&asioTime_, i, ASIOTrue);
    } else {
        callbacks_->bufferSwitch(i, ASIOTrue);
    }
    inSwitch_.store(false, std::memory_order_relaxed);

    if (outputReadyFlag_.exchange(false)) {
        // Host signalled outputReady: send this buffer now (lowest latency).
        if (!hostUsesOutputReady_.exchange(true)) {
            log_.line("host uses outputReady: output sent without double-buffer delay");
        }
        if (pendingOut_ >= 0 && switches_.load() > 0) pushOutput(pendingOut_);
        pendingOut_ = -1;  // on the first switch the pre-filled buffer B is dropped
        pushOutput(i);
        if (!latencyChangeSent_ && callbacks_->asioMessage) {
            latencyChangeSent_ = true;
            if (callbacks_->asioMessage(kAsioSelectorSupported, kAsioLatenciesChanged, nullptr,
                                        nullptr) == 1)
                callbacks_->asioMessage(kAsioLatenciesChanged, 0, nullptr, nullptr);
        }
    } else {
        // Classic double buffering: send the half filled during the previous
        // switch (or buffer B, pre-filled by the host, on the first switch).
        if (pendingOut_ >= 0) pushOutput(pendingOut_);
        pendingOut_ = i;
    }

    switches_.fetch_add(1, std::memory_order_relaxed);
    toggle_ ^= 1;
}

void PodAsio::pushOutput(int index) {
    const long bs = bufferFrames_;
    uint8_t* out = outInterleaved_.data();
    const bool dither = settings_.dither != 0;
    int peak = 0;
    for (int ch = 0; ch < kNumOut; ++ch) {
        const uint8_t* src = outBuf_[ch][index];
        uint8_t* dst = out + ch * kSampleBytes;
        for (long f = 0; f < bs; ++f) {
            int v = 0;
            if (src) {
                v = s24(src);
                peak = std::max(peak, std::abs(v));
                src += kSampleBytes;
            }
            if (dither) v = std::clamp(v + ((f & 1) ? 1 : -1), -8388608, 8388607);
            dst[0] = static_cast<uint8_t>(v);
            dst[1] = static_cast<uint8_t>(v >> 8);
            dst[2] = static_cast<uint8_t>(v >> 16);
            dst += kFrameBytes;
        }
    }
    if (peak > outPeak_.load(std::memory_order_relaxed))
        outPeak_.store(peak, std::memory_order_relaxed);
    pushes_.fetch_add(1, std::memory_order_relaxed);
    const size_t w = engine_->playback().write(out, static_cast<size_t>(bs));
    if (w < static_cast<size_t>(bs))
        playbackDropFrames_.fetch_add(static_cast<size_t>(bs) - w, std::memory_order_relaxed);
}

ASIOError PodAsio::outputReady() {
    outputReadyCalls_.fetch_add(1, std::memory_order_relaxed);
    if (!inSwitch_.load(std::memory_order_relaxed))
        outputReadyOutside_.fetch_add(1, std::memory_order_relaxed);
    outputReadyFlag_ = true;
    return ASE_OK;
}

// ---------------------------------------------------------------------------
// Diagnostics

std::string PodAsio::statsLine() const {
    if (!engine_) return "no engine";
    const pod::EngineStats& st = engine_->stats();
    char b[768];
    std::snprintf(
        b, sizeof b,
        "switches=%llu late=%llu in_frames=%llu out_frames=%llu gap=%llu underrun=%llu "
        "overrun=%llu play_drop=%llu starve=%llu max_gap_ms in/out=%.1f/%.1f "
        "errors in/pkt/out/opkt/sub=%llu/%llu/%llu/%llu/%llu "
        "outputReady=%s (calls %llu, outside switch %llu) pushes=%llu peak in/out=%.3f/%.3f",
        static_cast<unsigned long long>(switches_.load()),
        static_cast<unsigned long long>(lateSwitches_.load()),
        static_cast<unsigned long long>(st.inFrames.load()),
        static_cast<unsigned long long>(st.outFrames.load()),
        static_cast<unsigned long long>(st.gapFrames.load()),
        static_cast<unsigned long long>(st.underrunFrames.load()),
        static_cast<unsigned long long>(st.overrunFrames.load()),
        static_cast<unsigned long long>(playbackDropFrames_.load()),
        static_cast<unsigned long long>(st.outStarvations.load()),
        st.maxInGapUs.load() / 1000.0, st.maxOutGapUs.load() / 1000.0,
        static_cast<unsigned long long>(st.inTransferErrors.load()),
        static_cast<unsigned long long>(st.inPacketErrors.load()),
        static_cast<unsigned long long>(st.outTransferErrors.load()),
        static_cast<unsigned long long>(st.outPacketErrors.load()),
        static_cast<unsigned long long>(st.submitErrors.load()),
        hostUsesOutputReady_.load() ? "yes" : "no",
        static_cast<unsigned long long>(outputReadyCalls_.load()),
        static_cast<unsigned long long>(outputReadyOutside_.load()),
        static_cast<unsigned long long>(pushes_.load()), inPeak_.load() / 8388608.0,
        outPeak_.load() / 8388608.0);
    std::string s = b;
    {
        char p[64];
        std::snprintf(p, sizeof p, " syslate_ms=%.1f sys_over5ms=%llu", sysMaxLateUs_.load() / 1000.0,
                      static_cast<unsigned long long>(sysOver5ms_.load()));
        s += p;
    }
    if (st.frameInfo.load()) {
        char f[192];
        const int32_t margin = st.minOutMarginFrames.load();
        std::snprintf(f, sizeof f,
                      " usb_holes in/out=%llu/%llu lag_frames in/out=%u/%u out_late=%llu "
                      "(%llu frames) min_margin=%d isoerr in/out=%llu/%llu",
                      static_cast<unsigned long long>(st.inFrameSkips.load()),
                      static_cast<unsigned long long>(st.outFrameSkips.load()),
                      st.maxInLagFrames.load(), st.maxOutLagFrames.load(),
                      static_cast<unsigned long long>(st.outLateTransfers.load()),
                      static_cast<unsigned long long>(st.outLateFrames.load()),
                      margin == INT32_MAX ? -99 : margin,
                      static_cast<unsigned long long>(st.inIsoErrorTransfers.load()),
                      static_cast<unsigned long long>(st.outIsoErrorTransfers.load()));
        s += f;
    }
    return s;
}

void PodAsio::monitorMain() {
    // Wakes every second: resends the monitor level every MonitorResendSec
    // seconds (the POD mutes USB playback after ~60 s of silence otherwise)
    // and logs stats every 10 s.
    const int resend = settings_.monitorResendSec;
    int sec = 0;
    size_t resendFailures = 0;
    while (WaitForSingleObject(monitorEvent_, 1000) == WAIT_TIMEOUT) {
        ++sec;
        if (resend > 0 && sec % resend == 0 && !engine_->deviceLost()) {
            if (!engine_->sendMonitorLevel(1.0f, false) && resendFailures++ < 5)
                log_.line("monitor level resend failed");
        }
        if (sec % 10 != 0) continue;
        log_.line("stats: " + statsLine());
        engine_->stats().maxInGapUs.store(0);  // max gaps are per 10 s report
        engine_->stats().maxOutGapUs.store(0);
        engine_->stats().maxInLagFrames.store(0);
        engine_->stats().maxOutLagFrames.store(0);
        engine_->stats().minOutMarginFrames.store(INT32_MAX);
        sysMaxLateUs_.store(0);
        inPeak_.store(0);  // peaks are per 10 s report
        outPeak_.store(0);
    }
}

// Keeps a bulk read pending on EP 0x81 while running. Without it, monitor
// level writes on EP 0x01 time out after the first one or two (the POD seems to
// wait for the host to read its control replies), and USB playback stays muted.
void PodAsio::controlMain() {
    uint8_t buf[512];
    size_t logged = 0, errors = 0;
    while (!stopControl_.load()) {
        const int n = engine_->readControl(buf, sizeof buf, 200);
        if (n > 0 && logged < 20) {
            ++logged;
            std::string hex;
            char b[4];
            for (int i = 0; i < n && i < 64; ++i) {
                std::snprintf(b, sizeof b, i ? " %02x" : "%02x", buf[i]);
                hex += b;
            }
            log_.printf("ctrl IN %d bytes: %s", n, hex.c_str());
        } else if (n < 0) {
            if (errors++ < 5) log_.printf("ctrl read error %d", n);
            if (engine_->deviceLost()) break;
            Sleep(200);
        }
    }
}

void PodAsio::probeMain() {
    DWORD idx = 0;
    HANDLE av = AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (!timer) {
        if (av) AvRevertMmThreadCharacteristics(av);
        return;
    }
    LARGE_INTEGER freq, prev, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&prev);
    while (!stopControl_.load()) {
        LARGE_INTEGER due;
        due.QuadPart = -10000;  // 1 ms, relative
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, 100);
        QueryPerformanceCounter(&now);
        const int64_t us = (now.QuadPart - prev.QuadPart) * 1000000 / freq.QuadPart;
        prev = now;
        const auto late = static_cast<uint32_t>(us > 1000 ? us - 1000 : 0);
        if (late > sysMaxLateUs_.load()) sysMaxLateUs_.store(late);
        if (late > 5000) sysOver5ms_.fetch_add(1);
    }
    CloseHandle(timer);
    if (av) AvRevertMmThreadCharacteristics(av);
}

ASIOError PodAsio::controlPanel() {
    if (!running_.load()) {
        // Hosts such as Reaper stop the running driver and open the panel on
        // a fresh, idle instance: there is nothing live to show here.
        char b[768];
        std::snprintf(b, sizeof b,
                      "%s v%ld\n\nThe driver is not streaming in this instance, so there are no "
                      "live statistics (the host stops audio while this dialog is open).\n\n"
                      "Settings (DWORD values under HKCU\\Software\\PodHD500xOpen\\Asio, "
                      "applied at next driver load):\n  InTransfers=%d OutTransfers=%d "
                      "SafetyFrames=%d PreferredBuffer=%d\n  Dither=%d MonitorResendSec=%d "
                      "Backend=%d (0 libusb, 1 usbk)\n\nLive statistics are written every 10 s to "
                      "%%LOCALAPPDATA%%\\PodHD500xOpen\\asio-driver.log",
                      kDriverName, kDriverVersion, settings_.inTransfers, settings_.outTransfers,
                      settings_.safetyFrames, settings_.preferredBuffer, settings_.dither,
                      settings_.monitorResendSec, settings_.backend);
        MessageBoxA(nullptr, b, kDriverName, MB_OK | MB_ICONINFORMATION);
        return ASE_OK;
    }
    long inLat = 0, outLat = 0;
    getLatencies(&inLat, &outLat);
    char b[1024];
    std::snprintf(b, sizeof b,
                  "%s v%ld\n\nBuffer: %ld frames\nLatency: in %ld / out %ld frames (%.1f / %.1f "
                  "ms)\n\n%s\n\nSettings (DWORD values, applied at next driver load):\n"
                  "HKCU\\Software\\PodHD500xOpen\\Asio\n  InTransfers=%d OutTransfers=%d "
                  "SafetyFrames=%d PreferredBuffer=%d\n  Dither=%d MonitorResendSec=%d\n  Backend=%d (0 libusb, 1 usbk)\n\nLog: %%LOCALAPPDATA%%\\PodHD500xOpen\\"
                  "asio-driver.log",
                  kDriverName, kDriverVersion, bufferFrames_, inLat, outLat,
                  inLat * 1000.0 / pod::kSampleRate, outLat * 1000.0 / pod::kSampleRate,
                  statsLine().c_str(), settings_.inTransfers, settings_.outTransfers,
                  settings_.safetyFrames, settings_.preferredBuffer, settings_.dither,
                  settings_.monitorResendSec, settings_.backend);
    MessageBoxA(nullptr, b, kDriverName, MB_OK | MB_ICONINFORMATION);
    return ASE_OK;
}

ASIOError PodAsio::future(long selector, void* opt) {
    switch (selector) {
        case kAsioGetInternalBufferSamples:
            if (!opt) return ASE_InvalidParameter;
            {
                auto* info = static_cast<ASIOInternalBufferInfo*>(opt);
                info->inputSamples = kPacketsPerTransfer * pod::kNominalFramesPerPacket;
                info->outputSamples =
                    settings_.safetyFrames +
                    settings_.outTransfers * kPacketsPerTransfer * pod::kNominalFramesPerPacket;
            }
            return ASE_SUCCESS;
        default:
            return ASE_InvalidParameter;
    }
}
