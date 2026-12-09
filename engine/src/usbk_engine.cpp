// usbk backend: libusbK.dll called directly, no libusb.
//
// Every iso transfer has its own OVERLAPPED with a manual-reset event. The
// USB thread (MMCSS) waits on the event of the oldest pending transfer of
// each pipe, so the kernel's completion wakes it with no intermediate
// thread. Transfers on one pipe complete in submission order.
//
// Each completion carries the USB frame number (1 ms) where the host
// controller scheduled the transfer. Comparing it with the previous
// transfer's end tells whether the schedule had a hole (a real dropout on
// the wire), and comparing it with the current frame number tells how late
// the completion reached us.
#include "backends.h"
#include "libusbk_api.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <mutex>

namespace pod {

namespace {

using namespace usbk;

Api& api() {
    static Api a;
    return a;
}

bool loadApi(std::string& error) {
    static std::mutex m;
    std::lock_guard<std::mutex> g(m);
    return api().load(error);
}

std::string winError(const char* what, DWORD e) {
    return std::string(what) + " failed (Windows error " + std::to_string(e) + ")";
}

// Errors that mean the device is gone (unplugged or powered off).
bool isLostError(DWORD e) {
    switch (e) {
        case ERROR_DEVICE_NOT_CONNECTED:
        case ERROR_NO_SUCH_DEVICE:
        case ERROR_DEV_NOT_EXIST:
        case ERROR_BAD_COMMAND:
        case ERROR_FILE_NOT_FOUND:
        case ERROR_INVALID_HANDLE:
            return true;
        default:
            return false;
    }
}

class UsbkEngine final : public UsbEngine {
public:
    explicit UsbkEngine(LogFn log) : UsbEngine(std::move(log)) {}
    ~UsbkEngine() override {
        stop();
        close();
    }

    Backend backend() const override { return Backend::Usbk; }
    bool open(const EngineConfig& cfg, std::string& error) override;
    void close() override;
    bool sendMonitorLevel(float level01, bool logIt) override;
    int readControl(uint8_t* buf, int len, unsigned timeoutMs) override;

protected:
    bool canStart() const override { return handle_ != nullptr; }
    void threadMain() override;
    void wakeThread() override {
        if (stopEvent_) SetEvent(stopEvent_);
    }

private:
    struct Transfer {
        OVERLAPPED ovl{};
        HANDLE event = nullptr;
        std::vector<uint8_t> buffer;
        std::vector<uint8_t> isoMem;  // KISO_CONTEXT + packets
        UINT length = 0;              // bytes submitted (OUT)
        bool isIn = false;
        bool active = false;
        KISO_CONTEXT* iso() { return reinterpret_cast<KISO_CONTEXT*>(isoMem.data()); }
    };
    using TransferList = std::vector<std::unique_ptr<Transfer>>;

    // Per-pipe frame bookkeeping.
    struct FrameTrack {
        bool havePrev = false;
        UINT prevEnd = 0;
        int logged = 0;
    };

    bool submit(Transfer& x);
    void completeIn(Transfer& x);
    void completeOut(Transfer& x);
    void fillOut(Transfer& x);
    // Frame bookkeeping for a completed transfer; returns the current frame
    // number in `now` (false if unavailable).
    bool trackFrames(Transfer& x, FrameTrack& t, std::atomic<uint64_t>& skips,
                     std::atomic<uint64_t>& skipped, std::atomic<uint32_t>& maxLag, UINT& now);
    void checkIsoStatus(Transfer& x);
    // Oldest active transfer of a pipe (skips inactive ones), or nullptr.
    Transfer* head(TransferList& list, size_t& index);
    void drainCompleted(TransferList& list, size_t& index);
    void cancelAndReap();
    // Synchronous bulk I/O with timeout on the control pipes. Returns bytes,
    // 0 on timeout (reads), or a negative Windows error.
    int bulkIo(UCHAR pipe, uint8_t* buf, int len, unsigned timeoutMs, bool write);
    void drainControl(const char* label, int tries);
    void freeTransfers();

    KLST_HANDLE list_ = nullptr;
    KUSB_HANDLE handle_ = nullptr;
    bool audioClaimed_ = false;
    bool ctrlClaimed_ = false;
    int inMaxPacket_ = 0;
    int outMaxPacket_ = 0;
    int framesPerTransfer_ = 0;  // USB frames (1 ms) per transfer; 0 = no frame tracking
    TransferList in_;
    TransferList out_;
    HANDLE stopEvent_ = nullptr;
    int activeCount_ = 0;
    FrameTrack inTrack_;
    FrameTrack outTrack_;
    uint32_t submitLogs_ = 0;
    uint32_t isoStatusLogs_ = 0;
};

bool UsbkEngine::open(const EngineConfig& cfg, std::string& error) {
    if (!validateConfig(cfg, error)) return false;
    if (!acquireLock(error)) return false;
    if (!loadApi(error)) {
        close();
        return false;
    }
    Api& k = api();

    KLST_DEVINFO_HANDLE info = nullptr;
    if (!k.LstK_Init(&list_, 0)) {
        error = winError("LstK_Init", GetLastError());
        list_ = nullptr;
        close();
        return false;
    }
    if (!k.LstK_FindByVidPid(list_, kVid, kPid, &info)) {
        error = "POD HD500X not found (POD on? libusbK bound via Zadig?)";
        close();
        return false;
    }
    if (!k.UsbK_Init(&handle_, info)) {
        error = winError("UsbK_Init", GetLastError());
        handle_ = nullptr;
        close();
        return false;
    }

    if (!k.UsbK_ClaimInterface(handle_, kAudioInterface, FALSE)) {
        error = winError("claim audio interface", GetLastError());
        close();
        return false;
    }
    audioClaimed_ = true;
    if (!k.UsbK_SetAltInterface(handle_, kAudioInterface, FALSE, kAudioAltStreaming)) {
        error = winError("set interface 0 alt 1", GetLastError());
        close();
        return false;
    }
    for (UCHAR i = 0; i < 8; ++i) {
        PipeInformation p{};
        if (!k.UsbK_QueryPipe(handle_, kAudioAltStreaming, i, &p)) break;
        if (p.PipeId == kEpAudioIn) inMaxPacket_ = p.MaximumPacketSize & 0x7FF;
        if (p.PipeId == kEpAudioOut) outMaxPacket_ = p.MaximumPacketSize & 0x7FF;
    }
    if (inMaxPacket_ < kMaxFramesPerPacket * kFrameBytes ||
        outMaxPacket_ < kMaxFramesPerPacket * kFrameBytes) {
        error = "unexpected endpoint descriptors (in " + std::to_string(inMaxPacket_) + ", out " +
                std::to_string(outMaxPacket_) + ")";
        close();
        return false;
    }

    if (!cfg_.claimControl) {
        log_("control interface not claimed (claimControl=false): no monitor level message");
    } else if (!k.UsbK_ClaimInterface(handle_, kCtrlInterface, FALSE)) {
        error = winError("claim control interface", GetLastError());
        close();
        return false;
    } else {
        ctrlClaimed_ = true;
    }

    if (ctrlClaimed_ && cfg_.monitorLevel >= 0.0f) {
        drainControl("before", 2);
        if (!sendMonitorLevel(cfg_.monitorLevel, true)) {
            error = "monitor level message failed";
            close();
            return false;
        }
        drainControl("after", 3);
    }

    allocStreamBuffers();

    const int packets = cfg_.packetsPerTransfer;
    framesPerTransfer_ = packets % 8 == 0 ? packets / 8 : 0;
    stats_.frameInfo.store(framesPerTransfer_ > 0);
    const size_t isoBytes = sizeof(KISO_CONTEXT) + sizeof(KISO_PACKET) * packets;
    for (int dir = 0; dir < 2; ++dir) {
        const bool isIn = dir == 0;
        TransferList& list = isIn ? in_ : out_;
        const int count = isIn ? cfg_.inTransfers : cfg_.outTransfers;
        for (int i = 0; i < count; ++i) {
            auto x = std::make_unique<Transfer>();
            x->isIn = isIn;
            x->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!x->event) {
                error = winError("CreateEvent", GetLastError());
                close();
                return false;
            }
            x->buffer.assign(isIn ? static_cast<size_t>(inMaxPacket_) * packets
                                  : static_cast<size_t>(kMaxFramesPerPacket) * kFrameBytes * packets,
                             0);
            x->isoMem.assign(isoBytes, 0);
            list.push_back(std::move(x));
        }
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        error = winError("CreateEvent", GetLastError());
        close();
        return false;
    }
    log_("USB backend: usbk (libusbK.dll direct), iso max packet in " +
         std::to_string(inMaxPacket_) + " / out " + std::to_string(outMaxPacket_) + " bytes");
    return true;
}

void UsbkEngine::close() {
    Api& k = api();
    if (handle_) {
        // Errors are expected here when the POD was unplugged; ignore them.
        if (audioClaimed_) {
            k.UsbK_SetAltInterface(handle_, kAudioInterface, FALSE, 0);
            k.UsbK_ReleaseInterface(handle_, kAudioInterface, FALSE);
            audioClaimed_ = false;
        }
        if (ctrlClaimed_) {
            k.UsbK_ReleaseInterface(handle_, kCtrlInterface, FALSE);
            ctrlClaimed_ = false;
        }
        k.UsbK_Free(handle_);
        handle_ = nullptr;
    }
    if (list_) {
        k.LstK_Free(list_);
        list_ = nullptr;
    }
    freeTransfers();
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    releaseLock();
}

void UsbkEngine::freeTransfers() {
    if (transfersPending_) {
        // A transfer never completed after cancel: the kernel may still write
        // to its buffer or OVERLAPPED, so leak them instead of freeing.
        for (auto& x : in_) (void)x.release();
        for (auto& x : out_) (void)x.release();
    } else {
        for (auto* list : {&in_, &out_}) {
            for (auto& x : *list) {
                if (x->event) CloseHandle(x->event);
            }
        }
    }
    in_.clear();
    out_.clear();
}

// ---------------------------------------------------------------------------
// Control endpoints

// The request uses its own heap buffer and OVERLAPPED. After a timeout the
// pipe is aborted and the wait for the completion is bounded too: when two
// processes use the same pipe, an abort from one can leave the other's
// request pending forever (PROTOCOL.md, S1). Such a request is abandoned
// (its memory is leaked on purpose, since the kernel may still write to it)
// instead of blocking the caller forever.
int UsbkEngine::bulkIo(UCHAR pipe, uint8_t* buf, int len, unsigned timeoutMs, bool write) {
    if (!handle_) return -static_cast<int>(ERROR_INVALID_HANDLE);
    if (len <= 0) return 0;
    constexpr DWORD kAbortWaitMs = 1000;
    struct Request {
        OVERLAPPED o{};
        std::vector<uint8_t> data;
    };
    Api& k = api();
    auto req = std::make_unique<Request>();
    req->data.assign(static_cast<size_t>(len), 0);
    if (write) std::memcpy(req->data.data(), buf, static_cast<size_t>(len));
    req->o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!req->o.hEvent) return -static_cast<int>(GetLastError());
    BOOL r = write ? k.UsbK_WritePipe(handle_, pipe, req->data.data(), static_cast<UINT>(len), nullptr, &req->o)
                   : k.UsbK_ReadPipe(handle_, pipe, req->data.data(), static_cast<UINT>(len), nullptr, &req->o);
    if (!r && GetLastError() != ERROR_IO_PENDING) {
        const DWORD e = GetLastError();
        CloseHandle(req->o.hEvent);
        return -static_cast<int>(e);
    }
    DWORD w = WaitForSingleObject(req->o.hEvent, timeoutMs);
    const bool timedOut = w != WAIT_OBJECT_0;
    if (timedOut) {
        k.UsbK_AbortPipe(handle_, pipe);
        w = WaitForSingleObject(req->o.hEvent, kAbortWaitMs);
        if (w != WAIT_OBJECT_0) {
            char line[128];
            std::snprintf(line, sizeof line,
                          "control pipe 0x%02x: request still pending %lu ms after abort; abandoned",
                          pipe, static_cast<unsigned long>(kAbortWaitMs));
            log_(line);
            (void)req.release();  // the kernel may still complete it
            return -static_cast<int>(ERROR_SEM_TIMEOUT);
        }
    }
    UINT got = 0;
    const BOOL ok = k.UsbK_GetOverlappedResult(handle_, &req->o, &got, FALSE);
    const DWORD e = ok ? 0 : GetLastError();
    CloseHandle(req->o.hEvent);
    if (!write && got > 0) std::memcpy(buf, req->data.data(), std::min<size_t>(got, static_cast<size_t>(len)));
    if (ok) return static_cast<int>(got);
    if (timedOut || e == ERROR_OPERATION_ABORTED || e == ERROR_SEM_TIMEOUT)
        return write ? -static_cast<int>(ERROR_SEM_TIMEOUT) : static_cast<int>(got);
    return -static_cast<int>(e);
}

bool UsbkEngine::sendMonitorLevel(float level01, bool logIt) {
    if (!ctrlClaimed_) return false;
    uint8_t msg[kMonitorLevelMsgBytes];
    buildMonitorLevelMessage(level01, msg);
    const int r = bulkIo(kEpCtrlOut, msg, sizeof msg, 1000, true);
    if (r != static_cast<int>(sizeof msg)) {
        log_("monitor level bulk write failed (" +
             (r == -static_cast<int>(ERROR_SEM_TIMEOUT) ? std::string("timeout")
                                                        : "result " + std::to_string(r)) +
             ")");
        return false;
    }
    if (logIt) {
        char line[64];
        std::snprintf(line, sizeof line, "Monitor level %.0f%% sent (%d bytes): ",
                      std::clamp(level01, 0.0f, 1.0f) * 100.0f, r);
        log_(line + hexBytes(msg, sizeof msg));
    }
    return true;
}

int UsbkEngine::readControl(uint8_t* buf, int len, unsigned timeoutMs) {
    if (!ctrlClaimed_) return -1;
    return bulkIo(kEpCtrlIn, buf, len, timeoutMs, false);
}

void UsbkEngine::drainControl(const char* label, int tries) {
    uint8_t buf[512];
    for (int i = 0; i < tries; ++i) {
        const int got = bulkIo(kEpCtrlIn, buf, sizeof buf, 100, false);
        if (got == 0) continue;
        if (got < 0) {
            log_(std::string("  ") + label + ": ctrl read error " + std::to_string(-got));
            return;
        }
        log_(std::string("  ") + label + ": ctrl IN " + std::to_string(got) +
             " bytes: " + hexBytes(buf, got));
    }
}

// ---------------------------------------------------------------------------
// USB thread

bool UsbkEngine::submit(Transfer& x) {
    Api& k = api();
    const int packets = cfg_.packetsPerTransfer;
    KISO_CONTEXT* c = x.iso();
    c->Flags = KISO_FLAG_NONE;  // start ASAP (right after the previous transfer)
    c->StartFrame = 0;
    c->ErrorCount = 0;
    c->NumberOfPackets = static_cast<SHORT>(packets);
    c->UrbHdrStatus = 0;
    KISO_PACKET* p = isoPackets(c);
    for (int i = 0; i < packets; ++i) {
        if (x.isIn) p[i].Offset = static_cast<UINT>(i * inMaxPacket_);  // OUT: set by fillOut
        p[i].Length = 0;
        p[i].Status = 0;
    }
    ResetEvent(x.event);
    std::memset(&x.ovl, 0, sizeof x.ovl);
    x.ovl.hEvent = x.event;
    const BOOL r = x.isIn ? k.UsbK_IsoReadPipe(handle_, kEpAudioIn, x.buffer.data(),
                                               static_cast<UINT>(x.buffer.size()), &x.ovl, c)
                          : k.UsbK_IsoWritePipe(handle_, kEpAudioOut, x.buffer.data(), x.length,
                                                &x.ovl, c);
    if (!r && GetLastError() != ERROR_IO_PENDING) {
        const DWORD e = GetLastError();
        stats_.submitErrors.fetch_add(1, std::memory_order_relaxed);
        if (isLostError(e)) {
            markLost(x.isIn ? "IN submit: device gone" : "OUT submit: device gone");
        } else if (submitLogs_++ < 10) {
            log_(winError(x.isIn ? "IN iso submit" : "OUT iso submit", e));
        }
        return false;
    }
    x.active = true;
    ++activeCount_;
    return true;
}

void UsbkEngine::fillOut(Transfer& x) {
    int frames[64];
    const int packets = cfg_.packetsPerTransfer;
    const size_t total = planOut(packets, frames);
    KISO_PACKET* p = isoPackets(x.iso());
    UINT offset = 0;
    for (int i = 0; i < packets; ++i) {
        p[i].Offset = offset;
        offset += static_cast<UINT>(frames[i] * kFrameBytes);
    }
    fillOutData(x.buffer.data(), total);
    x.length = static_cast<UINT>(total * kFrameBytes);
}

bool UsbkEngine::trackFrames(Transfer& x, FrameTrack& t, std::atomic<uint64_t>& skips,
                             std::atomic<uint64_t>& skipped, std::atomic<uint32_t>& maxLag,
                             UINT& now) {
    if (!framesPerTransfer_) return false;
    const UINT start = x.iso()->StartFrame;
    if (t.havePrev && start != t.prevEnd) {
        skips.fetch_add(1, std::memory_order_relaxed);
        const auto d = static_cast<int32_t>(start - t.prevEnd);
        if (d > 0) skipped.fetch_add(static_cast<uint64_t>(d), std::memory_order_relaxed);
    }
    t.havePrev = true;
    t.prevEnd = start + static_cast<UINT>(framesPerTransfer_);
    now = 0;
    if (!api().UsbK_GetCurrentFrameNumber(handle_, &now)) return false;
    {
        const auto lag = static_cast<int32_t>(now - t.prevEnd);
        if (lag > 0 && static_cast<uint32_t>(lag) > maxLag.load(std::memory_order_relaxed))
            maxLag.store(static_cast<uint32_t>(lag), std::memory_order_relaxed);
        if (t.logged < 4) {  // confirms the frame unit (one step per 8-packet transfer)
            ++t.logged;
            log_(std::string(x.isIn ? "IN" : "OUT") + " transfer start frame " +
                 std::to_string(start) + ", current frame " + std::to_string(now));
        }
    }
    return true;
}

// KISO_PACKET.Status keeps only the low 16 bits of the USBD status, which
// loses most error codes (USBD_STATUS_ISO_NOT_ACCESSED_LATE is 0xC0020000).
// The context's ErrorCount and UrbHdrStatus are complete: log the first few
// transfers where they report a problem.
void UsbkEngine::checkIsoStatus(Transfer& x) {
    const KISO_CONTEXT* c = x.iso();
    if (c->ErrorCount == 0 && c->UrbHdrStatus == 0) return;
    if (x.isIn)
        stats_.inIsoErrorTransfers.fetch_add(1, std::memory_order_relaxed);
    else
        stats_.outIsoErrorTransfers.fetch_add(1, std::memory_order_relaxed);
    if (isoStatusLogs_ >= 10) return;
    ++isoStatusLogs_;
    char b[96];
    std::snprintf(b, sizeof b, " transfer: ErrorCount %d, UrbHdrStatus 0x%08X, packet status:",
                  c->ErrorCount, c->UrbHdrStatus);
    std::string s = std::string(x.isIn ? "IN" : "OUT") + b;
    const KISO_PACKET* p = isoPackets(x.iso());
    for (int i = 0; i < cfg_.packetsPerTransfer; ++i) {
        char h[8];
        std::snprintf(h, sizeof h, " %04X", p[i].Status);
        s += h;
    }
    log_(s);
}

void UsbkEngine::completeIn(Transfer& x) {
    x.active = false;
    --activeCount_;
    UINT len = 0;
    if (!api().UsbK_GetOverlappedResult(handle_, &x.ovl, &len, FALSE)) {
        const DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED || stopping()) return;
        if (isLostError(e)) {
            markLost("IN transfer: device gone");
            return;
        }
        stats_.inTransferErrors.fetch_add(1, std::memory_order_relaxed);
        if (countTransferError()) return;
        InBatch b;
        inLostPackets(b, cfg_.packetsPerTransfer);
        inFinish(b, false);
        submit(x);
        return;
    }
    resetErrorCount();
    noteInCompletion();
    UINT now = 0;
    trackFrames(x, inTrack_, stats_.inFrameSkips, stats_.inSkippedFrames, stats_.maxInLagFrames,
                now);
    checkIsoStatus(x);
    InBatch b;
    const KISO_PACKET* p = isoPackets(x.iso());
    for (int i = 0; i < cfg_.packetsPerTransfer; ++i) {
        const UINT off = p[i].Offset;
        const int bytes = std::min<int>(p[i].Length, inMaxPacket_);
        inPacket(b, x.buffer.data() + off, bytes, p[i].Status == 0);
    }
    inFinish(b, true);
    if (!stopping()) submit(x);
}

void UsbkEngine::completeOut(Transfer& x) {
    x.active = false;
    --activeCount_;
    UINT len = 0;
    if (!api().UsbK_GetOverlappedResult(handle_, &x.ovl, &len, FALSE)) {
        const DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED || stopping()) return;
        if (isLostError(e)) {
            markLost("OUT transfer: device gone");
            return;
        }
        stats_.outTransferErrors.fetch_add(1, std::memory_order_relaxed);
        if (countTransferError()) return;
    } else {
        resetErrorCount();
        noteOutCompletion();
        UINT now = 0;
        if (trackFrames(x, outTrack_, stats_.outFrameSkips, stats_.outSkippedFrames,
                        stats_.maxOutLagFrames, now)) {
            // The transfer about to be resubmitted goes after the other
            // outTransfers - 1 still queued. If its start frame is not in the
            // future any more, (part of) it is too late for the bus: the POD
            // gets no playback data for those frames (an audible dropout).
            const UINT start =
                outTrack_.prevEnd + static_cast<UINT>((cfg_.outTransfers - 1) * framesPerTransfer_);
            const auto margin = static_cast<int32_t>(start - now);
            if (margin < stats_.minOutMarginFrames.load(std::memory_order_relaxed))
                stats_.minOutMarginFrames.store(margin, std::memory_order_relaxed);
            if (margin <= 0) {
                stats_.outLateTransfers.fetch_add(1, std::memory_order_relaxed);
                stats_.outLateFrames.fetch_add(
                    static_cast<uint64_t>(std::min(framesPerTransfer_, 1 - margin)),
                    std::memory_order_relaxed);
            }
        }
        checkIsoStatus(x);
        uint64_t bad = 0;
        const KISO_PACKET* p = isoPackets(x.iso());
        for (int i = 0; i < cfg_.packetsPerTransfer; ++i) {
            if (p[i].Status != 0) ++bad;
        }
        if (bad) stats_.outPacketErrors.fetch_add(bad, std::memory_order_relaxed);
    }
    if (stopping()) return;
    fillOut(x);
    submit(x);
}

UsbkEngine::Transfer* UsbkEngine::head(TransferList& list, size_t& index) {
    for (size_t n = 0; n < list.size(); ++n) {
        Transfer& x = *list[index];
        if (x.active) return &x;
        index = (index + 1) % list.size();
    }
    return nullptr;
}

void UsbkEngine::drainCompleted(TransferList& list, size_t& index) {
    for (size_t n = 0; n < list.size() && !stopping(); ++n) {
        Transfer* x = head(list, index);
        if (!x || !HasOverlappedIoCompleted(&x->ovl)) return;
        if (x->isIn)
            completeIn(*x);
        else
            completeOut(*x);
        index = (index + 1) % list.size();
    }
}

void UsbkEngine::threadMain() {
    ResetEvent(stopEvent_);
    activeCount_ = 0;
    inTrack_ = FrameTrack{};
    outTrack_ = FrameTrack{};
    submitLogs_ = 0;

    bool ok = true;
    for (auto& x : in_) {
        if (!(ok = submit(*x))) break;
    }
    for (auto& x : out_) {
        if (!ok) break;
        fillOut(*x);
        ok = submit(*x);
    }
    if (!ok) {
        log_("initial submit failed");
        stopRequested_ = true;
    }

    size_t inHead = 0, outHead = 0;
    while (!stopping()) {
        Transfer* xi = head(in_, inHead);
        Transfer* xo = head(out_, outHead);
        if (!xi || !xo) {
            markLost("no transfers left in flight");
            break;
        }
        HANDLE hs[3] = {stopEvent_, xi->event, xo->event};
        const DWORD w = WaitForMultipleObjects(3, hs, FALSE, 100);
        if (w == WAIT_FAILED) {
            log_(winError("WaitForMultipleObjects", GetLastError()));
            markLost("wait failed");
            break;
        }
        if (w == WAIT_OBJECT_0) break;  // stop requested
        // IN first: its frame counts size the OUT packets.
        drainCompleted(in_, inHead);
        drainCompleted(out_, outHead);
    }
    cancelAndReap();
}

void UsbkEngine::cancelAndReap() {
    Api& k = api();
    k.UsbK_AbortPipe(handle_, kEpAudioIn);
    k.UsbK_AbortPipe(handle_, kEpAudioOut);
    const auto deadline = std::chrono::steady_clock::now() + kCancelGrace;
    while (activeCount_ > 0 && std::chrono::steady_clock::now() < deadline) {
        for (auto* list : {&in_, &out_}) {
            for (auto& x : *list) {
                if (x->active && HasOverlappedIoCompleted(&x->ovl)) {
                    UINT len = 0;
                    k.UsbK_GetOverlappedResult(handle_, &x->ovl, &len, FALSE);
                    x->active = false;
                    --activeCount_;
                }
            }
        }
        if (activeCount_ > 0) Sleep(2);
    }
    if (activeCount_ > 0) {
        transfersPending_ = true;
        log_("warning: " + std::to_string(activeCount_) + " transfers did not complete after cancel");
    }
}

}  // namespace

std::unique_ptr<UsbEngine> makeUsbkEngine(LogFn log) {
    return std::make_unique<UsbkEngine>(std::move(log));
}

}  // namespace pod
