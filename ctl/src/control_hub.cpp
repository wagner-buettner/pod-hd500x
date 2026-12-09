#include "pod/control_hub.h"

#include "pod/control_framing.h"
#include "pod/hub_protocol.h"

#include "libusbk_api.h"  // engine/src: runtime binding to libusbK.dll
#include "pipe_server.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace pod::ctl {

namespace {

using namespace pod::usbk;

constexpr INT kVid = 0x0E41;
constexpr INT kPid = 0x4159;
constexpr UCHAR kCtrlInterface = 1;
constexpr UCHAR kEpOut = 0x01;
constexpr UCHAR kEpIn = 0x81;
constexpr int kReads = 4;                 // 64-byte reads kept pending on 0x81
constexpr DWORD kWriteTimeoutMs = 1000;   // per packet
constexpr DWORD kAbortWaitMs = 1000;      // bounded wait after an abort
constexpr uint64_t kReopenMs = 1000;
constexpr size_t kMaxQueuedMessages = 256;
constexpr int kMaxReadErrors = 20;        // consecutive, then reopen

Api& api() {
    static Api a;
    return a;
}

std::string winErr(const char* what, DWORD e) {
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

uint64_t nowMs() { return GetTickCount64(); }

struct IoRequest {
    OVERLAPPED o{};
    uint8_t buf[kMaxPacket]{};
    Bytes data;
    bool pending = false;
    IoRequest() { o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~IoRequest() {
        if (o.hEvent) CloseHandle(o.hEvent);
    }
};

struct OutMsg {
    uint32_t client = 0;  // 0 = the hub itself (monitor level)
    std::vector<Bytes> packets;
    bool monitor = false;
};

}  // namespace

class ControlHub::Impl final : public PipeHandler {
public:
    Impl(HubConfig cfg, LogFn log) : cfg_(std::move(cfg)), log_(std::move(log)) {
        QueryPerformanceFrequency(&qpf_);
        QueryPerformanceCounter(&t0_);
    }
    ~Impl() override {
        stop();
        if (lock_) {
            ReleaseSemaphore(lock_, 1, nullptr);
            CloseHandle(lock_);
        }
    }

    bool tryAcquireLock(std::string& error) {
        if (lock_) return true;
        lock_ = CreateSemaphoreW(nullptr, 1, 1, lockName(cfg_.nameSuffix).c_str());
        if (!lock_) {
            error = winErr("CreateSemaphore", GetLastError());
            return false;
        }
        if (WaitForSingleObject(lock_, 0) != WAIT_OBJECT_0) {
            CloseHandle(lock_);
            lock_ = nullptr;
            error = "the control channel is owned by another process (a DAW using the driver, or another pod-hub)";
            return false;
        }
        return true;
    }

    bool start(std::string& error) {
        if (running_) return true;
        if (!lock_) {
            error = "control lock not held";
            return false;
        }
        if (!api().load(error)) return false;
        PipeLimits limits;
        limits.clientQueueBytes = cfg_.clientQueueBytes;
        limits.reassemblyTimeoutMs = cfg_.reassemblyTimeoutMs;
        control_ = std::make_unique<PipeServer>(controlPipeName(cfg_.nameSuffix), PipeKind::Control, *this, log_, limits);
        hub_ = std::make_unique<PipeServer>(hubPipeName(cfg_.nameSuffix), PipeKind::Hub, *this, log_, limits);
        if (!control_->start(error) || !hub_->start(error)) {
            control_.reset();
            hub_.reset();
            return false;
        }
        if (cfg_.trace) startTrace();
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        sendEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        running_ = true;
        usbThread_ = std::thread(&Impl::usbMain, this);
        return true;
    }

    void stop() {
        if (!running_) return;
        SetEvent(stopEvent_);
        if (usbThread_.joinable()) usbThread_.join();
        if (control_) control_->stop();
        if (hub_) hub_->stop();
        control_.reset();
        hub_.reset();
        stopTrace();
        CloseHandle(stopEvent_);
        CloseHandle(sendEvent_);
        stopEvent_ = sendEvent_ = nullptr;
        running_ = false;
    }

    HubStatus status() const {
        HubStatus s;
        s.present = present_.load();
        s.controlClients = control_ ? control_->clientCount() : 0;
        s.hubClients = hub_ ? hub_->clientCount() : 0;
        s.audioActive = audioActive_.load();
        s.rxPackets = rxPackets_.load();
        s.rxBytes = rxBytes_.load();
        s.txMessages = txMessages_.load();
        s.txPackets = txPackets_.load();
        s.txFailures = txFailures_.load();
        s.monitorSends = monitorSends_.load();
        s.clientDrops = clientDrops_.load();
        s.deviceOpens = deviceOpens_.load();
        std::lock_guard<std::mutex> g(infoMutex_);
        s.lastError = lastError_;
        s.traceFile = traceFile_;
        return s;
    }

    // --- PipeHandler (client threads) ---------------------------------

    void onConnected(uint32_t client, PipeKind kind) override {
        log_(std::string(kind == PipeKind::Control ? "control" : "hub") + " client " + std::to_string(client) +
             " connected");
    }

    void onDisconnected(uint32_t client, PipeKind kind, const std::string& why) override {
        log_(std::string(kind == PipeKind::Control ? "control" : "hub") + " client " + std::to_string(client) +
             " disconnected: " + why);
        std::lock_guard<std::mutex> g(infoMutex_);
        clientNames_.erase(client);
    }

    void onControlMessage(uint32_t client, std::vector<Bytes> packets) override {
        if (cfg_.verbose && !packets.empty() && packets[0].size() >= 12) {
            char b[96];
            std::snprintf(b, sizeof b, "client %u: message cmd 0x%02x, %zu packet(s)", client, packets[0][11],
                          packets.size());
            log_(b);
        }
        // Never queue for later: after a replug the pedal must not receive
        // stale commands. Clients time out and retry, as they do on a lost reply.
        if (!present_.load()) {
            ++txFailures_;
            if (cfg_.verbose) log_("client " + std::to_string(client) + ": message dropped, POD not present");
            return;
        }
        OutMsg m;
        m.client = client;
        m.packets = std::move(packets);
        enqueue(std::move(m), false);
    }

    void onControlDrop(uint32_t client, const std::string& reason, size_t bytes) override {
        ++clientDrops_;
        log_("client " + std::to_string(client) + ": " + reason + " (" + std::to_string(bytes) +
             " bytes dropped)");
    }

    std::string onHubLine(uint32_t client, const std::string& line) override {
        std::string err;
        const auto req = parseFlatJson(line, &err);
        if (!req) return JsonWriter().boolean("ok", false).str("error", "invalid JSON: " + err).line();
        const auto op = getString(*req, "op");
        auto fail = [&](const std::string& what) {
            return JsonWriter().boolean("ok", false).id(*req).str("error", what).line();
        };
        if (!op) return fail("missing \"op\"");
        if (*op == "hello") {
            const std::string who = getString(*req, "client").value_or("?");
            const std::string ver = getString(*req, "version").value_or("?");
            {
                std::lock_guard<std::mutex> g(infoMutex_);
                clientNames_[client] = who;
            }
            log_("hub client " + std::to_string(client) + ": hello from " + who + " " + ver);
            return JsonWriter().boolean("ok", true).id(*req).str("hub", kVersion).str("owner", cfg_.ownerKind).line();
        }
        if (*op == "status") {
            const HubStatus s = status();
            JsonWriter w;
            w.boolean("ok", true).id(*req).str("hub", kVersion).str("owner", cfg_.ownerKind);
            w.boolean("present", s.present).boolean("audioActive", s.audioActive);
            w.integer("controlClients", static_cast<long long>(s.controlClients));
            w.integer("hubClients", static_cast<long long>(s.hubClients));
            w.integer("rxPackets", static_cast<long long>(s.rxPackets));
            w.integer("txMessages", static_cast<long long>(s.txMessages));
            w.integer("txFailures", static_cast<long long>(s.txFailures));
            w.integer("monitorSends", static_cast<long long>(s.monitorSends));
            w.integer("clientDrops", static_cast<long long>(s.clientDrops));
            w.integer("deviceOpens", static_cast<long long>(s.deviceOpens));
            w.str("lastError", s.lastError).str("trace", s.traceFile);
            return w.line();
        }
        if (*op == "monitor") {
            const double level = getNumber(*req, "level").value_or(cfg_.monitorLevel);
            if (!(level >= 0.0 && level <= 1.0)) return fail("level must be between 0 and 1");
            if (!present_.load()) return fail("POD not present");
            enqueueMonitor(static_cast<float>(level));
            return JsonWriter().boolean("ok", true).id(*req).line();
        }
        if (*op == "audio") {
            const auto active = getBool(*req, "active");
            if (!active) return fail("\"active\" must be true or false");
            if (audioActive_.exchange(*active) != *active)
                log_(std::string("audio client ") + (*active ? "streaming" : "stopped") + " (hub client " +
                     std::to_string(client) + ")");
            return JsonWriter().boolean("ok", true).id(*req).line();
        }
        if (*op == "trace") {
            const auto on = getBool(*req, "on");
            if (!on) return fail("\"on\" must be true or false");
            if (*on)
                startTrace();
            else
                stopTrace();
            std::lock_guard<std::mutex> g(infoMutex_);
            return JsonWriter().boolean("ok", true).id(*req).str("trace", traceFile_).line();
        }
        return fail("unknown op \"" + *op + "\"");
    }

private:
    // --- send queue ----------------------------------------------------

    bool enqueue(OutMsg m, bool front) {
        {
            std::lock_guard<std::mutex> g(sendMutex_);
            if (sendQ_.size() >= kMaxQueuedMessages) {
                ++txFailures_;
                log_("send queue full; message from client " + std::to_string(m.client) + " dropped");
                return false;
            }
            if (front)
                sendQ_.push_front(std::move(m));
            else
                sendQ_.push_back(std::move(m));
        }
        if (sendEvent_) SetEvent(sendEvent_);
        return true;
    }

    void enqueueMonitor(float level) {
        OutMsg m;
        m.monitor = true;
        m.packets.push_back(monitorLevelPacket(level));
        enqueue(std::move(m), true);  // ahead of queued client messages, never inside one
    }

    // --- trace ---------------------------------------------------------

    double seconds() const {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return static_cast<double>(t.QuadPart - t0_.QuadPart) / static_cast<double>(qpf_.QuadPart);
    }

    void startTrace() {
        std::lock_guard<std::mutex> g(traceMutex_);
        if (trace_) return;
        SYSTEMTIME st;
        GetLocalTime(&st);
        char name[64];
        std::snprintf(name, sizeof name, "ctl-trace-%04u%02u%02u-%02u%02u%02u.txt", st.wYear, st.wMonth, st.wDay,
                      st.wHour, st.wMinute, st.wSecond);
        std::string dir = cfg_.traceDir.empty() ? "." : cfg_.traceDir;
        CreateDirectoryA(dir.c_str(), nullptr);
        const std::string path = dir + "\\" + name;
        trace_ = std::fopen(path.c_str(), "w");
        if (!trace_) {
            log_("cannot open trace file " + path);
            return;
        }
        std::fprintf(trace_, "# pod-hub %s control trace: <seconds> IN|OUT c<client> <packet hex>\n", kVersion);
        {
            std::lock_guard<std::mutex> g2(infoMutex_);
            traceFile_ = path;
        }
        log_("trace: " + path);
    }

    void stopTrace() {
        std::lock_guard<std::mutex> g(traceMutex_);
        if (!trace_) return;
        std::fclose(trace_);
        trace_ = nullptr;
        log_("trace stopped");
        std::lock_guard<std::mutex> g2(infoMutex_);
        traceFile_.clear();
    }

    void tracePacket(const char* dir, uint32_t client, std::span<const uint8_t> p) {
        std::lock_guard<std::mutex> g(traceMutex_);
        if (!trace_) return;
        std::fprintf(trace_, "%.6f %s c%u %s\n", seconds(), dir, client, hex(p).c_str());
        std::fflush(trace_);
    }

    // --- device (USB thread only) -----------------------------------------

    void setPresent(bool present) {
        if (present_.exchange(present) == present) return;
        if (hub_) hub_->broadcast(toBytes(JsonWriter().str("event", "device").boolean("present", present).line()));
    }

    static Bytes toBytes(const std::string& s) { return Bytes(s.begin(), s.end()); }

    void setError(const std::string& e) {
        std::lock_guard<std::mutex> g(infoMutex_);
        lastError_ = e;
    }

    bool openDevice(std::string& error) {
        Api& k = api();
        KLST_DEVINFO_HANDLE info = nullptr;
        if (!k.LstK_Init(&list_, 0)) {
            list_ = nullptr;
            error = winErr("LstK_Init", GetLastError());
            return false;
        }
        if (!k.LstK_FindByVidPid(list_, kVid, kPid, &info)) {
            error = "POD HD500X not found (POD on? libusbK bound via Zadig?)";
            closeDevice(nullptr);
            return false;
        }
        if (!k.UsbK_Init(&h_, info)) {
            h_ = nullptr;
            error = winErr("UsbK_Init", GetLastError());
            closeDevice(nullptr);
            return false;
        }
        if (!k.UsbK_ClaimInterface(h_, kCtrlInterface, FALSE)) {
            error = winErr("claim control interface", GetLastError());
            closeDevice(nullptr);
            return false;
        }
        claimed_ = true;
        reads_.clear();
        for (int i = 0; i < kReads; ++i) {
            reads_.push_back(std::make_unique<IoRequest>());
            if (const DWORD e = submitRead(*reads_.back())) {
                error = winErr("first read on EP 0x81", e);
                closeDevice(nullptr);
                return false;
            }
        }
        head_ = 0;
        writeReq_ = std::make_unique<IoRequest>();
        cur_ = OutMsg{};
        curIdx_ = 0;
        readErrors_ = 0;
        ++deviceOpens_;
        return true;
    }

    DWORD submitRead(IoRequest& r) {
        ResetEvent(r.o.hEvent);
        if (!api().UsbK_ReadPipe(h_, kEpIn, r.buf, sizeof r.buf, nullptr, &r.o) && GetLastError() != ERROR_IO_PENDING)
            return GetLastError();
        r.pending = true;
        return 0;
    }

    // Aborts a pending request and waits (bounded) for it. UsbK_AbortPipe
    // only cancels the request the driver is working on, not the ones queued
    // behind it, so it is repeated for each request, oldest first. Returns
    // false if the request is still pending: then it must be leaked, since
    // the kernel may still use it.
    bool reap(IoRequest& r, UCHAR pipe) {
        if (!r.pending) return true;
        const uint64_t end = nowMs() + kAbortWaitMs;
        for (;;) {
            api().UsbK_AbortPipe(h_, pipe);
            if (WaitForSingleObject(r.o.hEvent, 50) == WAIT_OBJECT_0) break;
            if (nowMs() >= end) return false;
        }
        UINT n = 0;
        api().UsbK_GetOverlappedResult(h_, &r.o, &n, FALSE);
        r.pending = false;
        return true;
    }

    void closeDevice(const char* reason) {
        Api& k = api();
        if (h_) {
            int leaked = 0;
            // Oldest read first: the driver completes them in order.
            for (size_t i = 0; i < reads_.size(); ++i) {
                auto& r = reads_[(head_ + i) % reads_.size()];
                if (r && !reap(*r, kEpIn)) {
                    (void)r.release();
                    ++leaked;
                }
            }
            if (writeReq_ && !reap(*writeReq_, kEpOut)) {
                (void)writeReq_.release();
                ++leaked;
            }
            if (leaked) log_("closing: " + std::to_string(leaked) + " USB request(s) never completed; abandoned");
            if (claimed_) k.UsbK_ReleaseInterface(h_, kCtrlInterface, FALSE);
            k.UsbK_Free(h_);
            h_ = nullptr;
        }
        claimed_ = false;
        if (list_) {
            k.LstK_Free(list_);
            list_ = nullptr;
        }
        reads_.clear();
        writeReq_.reset();
        if (curIdx_ < cur_.packets.size()) ++txFailures_;
        cur_ = OutMsg{};
        curIdx_ = 0;
        size_t dropped = 0;
        {
            std::lock_guard<std::mutex> g(sendMutex_);
            dropped = sendQ_.size();
            sendQ_.clear();
        }
        if (reason) {
            log_(std::string("POD closed: ") + reason +
                 (dropped ? " (" + std::to_string(dropped) + " queued message(s) dropped)" : ""));
            setPresent(false);
        }
    }

    void lost(const std::string& why) {
        setError(why);
        closeDevice(why.c_str());
        nextOpen_ = nowMs() + kReopenMs;
    }

    void completeRead() {
        IoRequest& r = *reads_[head_];
        UINT got = 0;
        const BOOL ok = api().UsbK_GetOverlappedResult(h_, &r.o, &got, FALSE);
        const DWORD e = ok ? 0 : GetLastError();
        r.pending = false;
        if (!ok) {
            if (isLostError(e)) return lost(winErr("read on EP 0x81", e));
            if (++readErrors_ >= kMaxReadErrors) return lost(winErr("repeated reads on EP 0x81", e));
            if (readErrors_ == 1) log_(winErr("read on EP 0x81", e));
        } else {
            readErrors_ = 0;
            if (got > 0) {
                ++rxPackets_;
                rxBytes_ += got;
                const std::span<const uint8_t> packet(r.buf, got);
                if (validPacket(packet)) {
                    tracePacket("IN", 0, packet);
                    Bytes frame;
                    appendPipeFrame(packet, frame);
                    control_->broadcast(frame);
                } else {
                    log_("invalid packet from the POD ignored: " + hex(packet));
                }
            }
        }
        if (const DWORD se = submitRead(r)) return lost(winErr("resubmit read on EP 0x81", se));
        head_ = (head_ + 1) % kReads;
    }

    void startNextWrite() {
        if (!h_ || writeReq_->pending) return;
        if (curIdx_ >= cur_.packets.size()) {
            std::lock_guard<std::mutex> g(sendMutex_);
            if (sendQ_.empty()) return;
            cur_ = std::move(sendQ_.front());
            sendQ_.pop_front();
            curIdx_ = 0;
            if (cur_.packets.empty()) return;
        }
        IoRequest& w = *writeReq_;
        w.data = cur_.packets[curIdx_];
        ResetEvent(w.o.hEvent);
        if (!api().UsbK_WritePipe(h_, kEpOut, w.data.data(), static_cast<UINT>(w.data.size()), nullptr, &w.o) &&
            GetLastError() != ERROR_IO_PENDING) {
            const DWORD e = GetLastError();
            failCurrent(winErr("write on EP 0x01", e));
            if (isLostError(e)) lost(winErr("write on EP 0x01", e));
            return;
        }
        w.pending = true;
        writeDeadline_ = nowMs() + kWriteTimeoutMs;
        tracePacket("OUT", cur_.client, w.data);
    }

    void failCurrent(const std::string& why) {
        ++txFailures_;
        log_(why + "; message from " + (cur_.client ? "client " + std::to_string(cur_.client) : "hub") +
             " dropped");
        cur_ = OutMsg{};
        curIdx_ = 0;
    }

    void completeWrite() {
        IoRequest& w = *writeReq_;
        UINT put = 0;
        const BOOL ok = api().UsbK_GetOverlappedResult(h_, &w.o, &put, FALSE);
        const DWORD e = ok ? 0 : GetLastError();
        w.pending = false;
        if (!ok || put != w.data.size()) {
            failCurrent(ok ? "short write on EP 0x01" : winErr("write on EP 0x01", e));
            if (!ok && isLostError(e)) lost(winErr("write on EP 0x01", e));
            return;
        }
        ++txPackets_;
        if (++curIdx_ == cur_.packets.size()) {
            ++txMessages_;
            if (cur_.monitor) ++monitorSends_;
        }
    }

    void writeTimedOut() {
        log_("write on EP 0x01 timed out; aborting it");
        if (!reap(*writeReq_, kEpOut)) {
            (void)writeReq_.release();
            writeReq_ = std::make_unique<IoRequest>();
            failCurrent("write on EP 0x01 still pending after abort");
            lost("control write stuck");
            return;
        }
        failCurrent("write on EP 0x01 timed out");
    }

    void usbMain() {
        std::string lastOpenError;
        nextOpen_ = 0;
        uint64_t nextMonitor = UINT64_MAX;
        for (;;) {
            if (!h_) {
                const uint64_t now = nowMs();
                if (now >= nextOpen_) {
                    std::string err;
                    if (openDevice(err)) {
                        log_("POD opened: control interface claimed (audio interface untouched)");
                        lastOpenError.clear();
                        setError("");
                        setPresent(true);
                        nextMonitor = now;  // monitor level right away
                    } else {
                        if (err != lastOpenError) log_("waiting for the POD: " + err);
                        lastOpenError = err;
                        nextOpen_ = now + kReopenMs;
                    }
                }
                if (!h_) {
                    if (WaitForSingleObject(stopEvent_, static_cast<DWORD>(kReopenMs)) == WAIT_OBJECT_0) break;
                    continue;
                }
            }

            startNextWrite();
            if (!h_) continue;
            HANDLE hs[4];
            DWORD n = 0;
            hs[n++] = stopEvent_;
            hs[n++] = sendEvent_;
            const DWORD readIdx = n;
            hs[n++] = reads_[head_]->o.hEvent;
            DWORD writeIdx = MAXDWORD;
            if (writeReq_->pending) {
                writeIdx = n;
                hs[n++] = writeReq_->o.hEvent;
            }
            const uint64_t now = nowMs();
            uint64_t until = now + 1000;
            if (nextMonitor < until) until = nextMonitor;
            if (writeReq_->pending && writeDeadline_ < until) until = writeDeadline_;
            const DWORD timeout = until > now ? static_cast<DWORD>(until - now) : 0;
            const DWORD w = WaitForMultipleObjects(n, hs, FALSE, timeout);
            if (w == WAIT_OBJECT_0) break;
            if (w == WAIT_OBJECT_0 + readIdx) completeRead();
            if (h_ && writeIdx != MAXDWORD && w == WAIT_OBJECT_0 + writeIdx) completeWrite();
            if (!h_) continue;
            const uint64_t t = nowMs();
            if (writeReq_->pending && t >= writeDeadline_) writeTimedOut();
            if (h_ && t >= nextMonitor) {
                enqueueMonitor(cfg_.monitorLevel);
                nextMonitor = cfg_.monitorResendSec > 0
                                  ? t + static_cast<uint64_t>(cfg_.monitorResendSec * 1000.0)
                                  : UINT64_MAX;
            }
        }
        if (h_) closeDevice("hub stopping");
    }

    HubConfig cfg_;
    LogFn log_;
    HANDLE lock_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE sendEvent_ = nullptr;
    bool running_ = false;
    std::thread usbThread_;
    std::unique_ptr<PipeServer> control_;
    std::unique_ptr<PipeServer> hub_;

    std::mutex sendMutex_;
    std::deque<OutMsg> sendQ_;

    // USB thread state
    KLST_HANDLE list_ = nullptr;
    KUSB_HANDLE h_ = nullptr;
    bool claimed_ = false;
    std::vector<std::unique_ptr<IoRequest>> reads_;
    size_t head_ = 0;
    std::unique_ptr<IoRequest> writeReq_;
    OutMsg cur_;
    size_t curIdx_ = 0;
    uint64_t writeDeadline_ = 0;
    uint64_t nextOpen_ = 0;
    int readErrors_ = 0;

    std::atomic<bool> present_{false};
    std::atomic<bool> audioActive_{false};
    std::atomic<uint64_t> rxPackets_{0}, rxBytes_{0}, txMessages_{0}, txPackets_{0}, txFailures_{0},
        monitorSends_{0}, clientDrops_{0}, deviceOpens_{0};

    mutable std::mutex infoMutex_;
    std::string lastError_;
    std::string traceFile_;
    std::map<uint32_t, std::string> clientNames_;

    std::mutex traceMutex_;
    FILE* trace_ = nullptr;
    LARGE_INTEGER qpf_{}, t0_{};
};

ControlHub::ControlHub(HubConfig cfg, LogFn log) : impl_(std::make_unique<Impl>(std::move(cfg), std::move(log))) {}
ControlHub::~ControlHub() = default;
bool ControlHub::tryAcquireLock(std::string& error) { return impl_->tryAcquireLock(error); }
bool ControlHub::start(std::string& error) { return impl_->start(error); }
void ControlHub::stop() { impl_->stop(); }
HubStatus ControlHub::status() const { return impl_->status(); }

std::wstring ControlHub::controlPipeName(const std::wstring& suffix) {
    return L"\\\\.\\pipe\\PodHD500xOpen.Control" + suffix;
}
std::wstring ControlHub::hubPipeName(const std::wstring& suffix) { return L"\\\\.\\pipe\\PodHD500xOpen.Hub" + suffix; }
std::wstring ControlHub::lockName(const std::wstring& suffix) { return L"Local\\PodHD500xOpen.ControlOwner" + suffix; }

}  // namespace pod::ctl
