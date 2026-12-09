// libusb backend: libusb 1.0 (static) on top of the libusbK driver.
// All transfer callbacks run on the USB thread inside
// libusb_handle_events_timeout_completed().
#include "backends.h"

#include <winsock2.h>  // struct timeval for libusb_handle_events_timeout
#include <windows.h>
#include <tlhelp32.h>

#include <libusb.h>

#include <set>

namespace pod {

namespace {

constexpr unsigned kTransferTimeoutMs = 1000;

std::set<DWORD> processThreadIds() {
    std::set<DWORD> ids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return ids;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    const DWORD pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID == pid) ids.insert(te.th32ThreadID);
    }
    CloseHandle(snap);
    return ids;
}

HMODULE moduleOf(const void* address) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &m);
    return m;
}

// libusb's Windows backend delivers every transfer completion through its own
// I/O completion thread (windows_iocp_thread), created at normal priority in
// libusb_init_context. Under load it delays completions by tens of ms and the
// iso streams miss microframes. Raise every thread that appeared since
// `before` and whose start address lies in this module (libusb and the CRT are
// linked statically, so _beginthreadex threads start inside our module).
int boostNewThreads(const std::set<DWORD>& before) {
    using NtQIT = LONG(WINAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
    static const auto ntQuery = reinterpret_cast<NtQIT>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    constexpr int kThreadQuerySetWin32StartAddress = 9;
    const HMODULE self = moduleOf(reinterpret_cast<const void*>(&processThreadIds));
    int boosted = 0;
    for (DWORD id : processThreadIds()) {
        if (before.count(id)) continue;
        HANDLE h = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, id);
        if (!h) continue;
        void* start = nullptr;
        if (ntQuery &&
            ntQuery(h, kThreadQuerySetWin32StartAddress, &start, sizeof start, nullptr) == 0 &&
            moduleOf(start) == self) {
            if (SetThreadPriority(h, THREAD_PRIORITY_TIME_CRITICAL)) ++boosted;
        }
        CloseHandle(h);
    }
    return boosted;
}

class LibusbEngine final : public UsbEngine {
public:
    explicit LibusbEngine(LogFn log) : UsbEngine(std::move(log)), device_(log_) {}
    ~LibusbEngine() override {
        stop();
        close();
    }

    Backend backend() const override { return Backend::Libusb; }
    bool open(const EngineConfig& cfg, std::string& error) override;
    void close() override;

    bool sendMonitorLevel(float level01, bool logIt) override {
        if (!device_.isOpen()) return false;
        return device_.sendMonitorLevel(level01, logIt);
    }
    int readControl(uint8_t* buf, int len, unsigned timeoutMs) override {
        if (!device_.isOpen()) return -1;
        return device_.readControl(buf, len, timeoutMs);
    }

protected:
    bool canStart() const override { return ctx_ != nullptr; }
    void threadMain() override;

private:
    struct Transfer {
        LibusbEngine* engine = nullptr;
        libusb_transfer* xfer = nullptr;
        std::vector<uint8_t> buffer;
        bool isIn = false;
        bool active = false;
    };

    static void LIBUSB_CALL onTransfer(libusb_transfer* t);
    void handleIn(Transfer& x);
    void handleOut(Transfer& x);
    void fillOut(Transfer& x);
    void resubmit(Transfer& x);
    void deactivate(Transfer& x);
    bool handleCompletionStatus(Transfer& x, std::atomic<uint64_t>& errCounter);
    void freeTransfers();

    libusb_context* ctx_ = nullptr;
    PodDevice device_;
    std::vector<std::unique_ptr<Transfer>> transfers_;
    int activeCount_ = 0;
};

bool LibusbEngine::open(const EngineConfig& cfg, std::string& error) {
    if (!validateConfig(cfg, error)) return false;
    if (!acquireLock(error)) return false;

    const std::set<DWORD> threadsBefore = processThreadIds();
    if (int r = libusb_init_context(&ctx_, nullptr, 0); r != 0) {
        error = std::string("libusb_init_context: ") + libusb_error_name(r);
        ctx_ = nullptr;
        close();
        return false;
    }
    const int boosted = boostNewThreads(threadsBefore);
    log_("USB backend: libusb; completion thread(s) raised to TIME_CRITICAL: " +
         std::to_string(boosted));
    if (cfg_.usbLogLevel > 0) libusb_set_option(ctx_, LIBUSB_OPTION_LOG_LEVEL, cfg_.usbLogLevel);

    if (!device_.open(ctx_, cfg_.monitorLevel, error, cfg_.claimControl)) {
        close();
        return false;
    }

    allocStreamBuffers();

    const int packets = cfg_.packetsPerTransfer;
    for (int dir = 0; dir < 2; ++dir) {
        const bool isIn = dir == 0;
        const int count = isIn ? cfg_.inTransfers : cfg_.outTransfers;
        for (int i = 0; i < count; ++i) {
            auto x = std::make_unique<Transfer>();
            x->engine = this;
            x->isIn = isIn;
            x->xfer = libusb_alloc_transfer(packets);
            if (!x->xfer) {
                error = "libusb_alloc_transfer failed";
                close();
                return false;
            }
            if (isIn) {
                const int pkt = device_.inMaxPacket();
                x->buffer.assign(static_cast<size_t>(pkt) * packets, 0);
                libusb_fill_iso_transfer(x->xfer, device_.handle(), kEpAudioIn, x->buffer.data(),
                                         static_cast<int>(x->buffer.size()), packets,
                                         &LibusbEngine::onTransfer, x.get(), kTransferTimeoutMs);
                libusb_set_iso_packet_lengths(x->xfer, static_cast<unsigned>(pkt));
            } else {
                x->buffer.assign(static_cast<size_t>(kMaxFramesPerPacket) * kFrameBytes * packets,
                                 0);
                libusb_fill_iso_transfer(x->xfer, device_.handle(), kEpAudioOut, x->buffer.data(),
                                         0, packets, &LibusbEngine::onTransfer, x.get(),
                                         kTransferTimeoutMs);
            }
            transfers_.push_back(std::move(x));
        }
    }
    return true;
}

void LibusbEngine::close() {
    freeTransfers();
    device_.close();
    if (ctx_ && !transfersPending_) {
        libusb_exit(ctx_);
        ctx_ = nullptr;
    }
    releaseLock();
}

void LibusbEngine::freeTransfers() {
    if (transfersPending_) {
        // A transfer never completed after cancel: freeing it could corrupt
        // memory, so leak it (and the context) instead.
        for (auto& x : transfers_) (void)x.release();
        transfers_.clear();
        return;
    }
    for (auto& x : transfers_) {
        if (x->xfer) libusb_free_transfer(x->xfer);
    }
    transfers_.clear();
}

void LibusbEngine::threadMain() {
    activeCount_ = 0;
    for (auto& x : transfers_) {
        if (!x->isIn) fillOut(*x);
        int r = libusb_submit_transfer(x->xfer);
        if (r != 0) {
            log_(std::string("initial submit failed: ") + libusb_error_name(r) +
                 (r == LIBUSB_ERROR_INVALID_PARAM ? " (POD still on WinUSB?)" : ""));
            stats_.submitErrors.fetch_add(1, std::memory_order_relaxed);
            if (r == LIBUSB_ERROR_NO_DEVICE) markLost("device gone at start");
            stopRequested_ = true;
            break;
        }
        x->active = true;
        ++activeCount_;
    }

    while (!stopping()) {
        timeval tv{0, 50000};
        int r = libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
        if (r != 0 && r != LIBUSB_ERROR_INTERRUPTED) {
            log_(std::string("libusb_handle_events: ") + libusb_error_name(r));
            if (r == LIBUSB_ERROR_NO_DEVICE) markLost("event loop");
        }
        if (activeCount_ == 0) markLost("no transfers left in flight");
    }

    // Shutdown: cancel everything and reap the callbacks.
    for (auto& x : transfers_) {
        if (x->active) libusb_cancel_transfer(x->xfer);
    }
    const auto deadline = std::chrono::steady_clock::now() + kCancelGrace;
    while (activeCount_ > 0 && std::chrono::steady_clock::now() < deadline) {
        timeval tv{0, 50000};
        libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
    }
    if (activeCount_ > 0) {
        transfersPending_ = true;
        log_("warning: " + std::to_string(activeCount_) + " transfers did not complete after cancel");
    }
}

void LIBUSB_CALL LibusbEngine::onTransfer(libusb_transfer* t) {
    auto* x = static_cast<Transfer*>(t->user_data);
    if (x->isIn)
        x->engine->handleIn(*x);
    else
        x->engine->handleOut(*x);
}

// Returns true if the transfer should be processed and resubmitted.
bool LibusbEngine::handleCompletionStatus(Transfer& x, std::atomic<uint64_t>& errCounter) {
    switch (x.xfer->status) {
        case LIBUSB_TRANSFER_COMPLETED:
            resetErrorCount();
            return true;
        case LIBUSB_TRANSFER_CANCELLED:
            deactivate(x);
            return false;
        case LIBUSB_TRANSFER_NO_DEVICE:
            markLost("transfer reported NO_DEVICE");
            deactivate(x);
            return false;
        default:
            errCounter.fetch_add(1, std::memory_order_relaxed);
            if (countTransferError()) {
                deactivate(x);
                return false;
            }
            return true;  // resubmit; data of a failed transfer is ignored
    }
}

void LibusbEngine::handleIn(Transfer& x) {
    if (!handleCompletionStatus(x, stats_.inTransferErrors)) return;

    libusb_transfer* t = x.xfer;
    const bool completed = t->status == LIBUSB_TRANSFER_COMPLETED;
    InBatch b;
    if (completed) {
        noteInCompletion();
        for (int i = 0; i < t->num_iso_packets; ++i) {
            const libusb_iso_packet_descriptor& p = t->iso_packet_desc[i];
            inPacket(b, libusb_get_iso_packet_buffer_simple(t, static_cast<unsigned>(i)),
                     static_cast<int>(p.actual_length), p.status == LIBUSB_TRANSFER_COMPLETED);
        }
    } else {
        inLostPackets(b, t->num_iso_packets);
    }
    inFinish(b, completed);
    resubmit(x);
}

void LibusbEngine::handleOut(Transfer& x) {
    if (!handleCompletionStatus(x, stats_.outTransferErrors)) return;
    if (x.xfer->status == LIBUSB_TRANSFER_COMPLETED) {
        noteOutCompletion();
        uint64_t bad = 0;
        for (int i = 0; i < x.xfer->num_iso_packets; ++i) {
            if (x.xfer->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED) ++bad;
        }
        if (bad) stats_.outPacketErrors.fetch_add(bad, std::memory_order_relaxed);
    }
    if (stopping()) {
        deactivate(x);
        return;
    }
    fillOut(x);
    resubmit(x);
}

void LibusbEngine::fillOut(Transfer& x) {
    libusb_transfer* t = x.xfer;
    int frames[64];
    const size_t total = planOut(t->num_iso_packets, frames);
    for (int i = 0; i < t->num_iso_packets; ++i)
        t->iso_packet_desc[i].length = static_cast<unsigned>(frames[i] * kFrameBytes);
    fillOutData(x.buffer.data(), total);
    t->length = static_cast<int>(total * kFrameBytes);
}

void LibusbEngine::resubmit(Transfer& x) {
    if (stopping()) {
        deactivate(x);
        return;
    }
    int r = libusb_submit_transfer(x.xfer);
    if (r == 0) return;
    deactivate(x);
    stats_.submitErrors.fetch_add(1, std::memory_order_relaxed);
    if (r == LIBUSB_ERROR_NO_DEVICE) {
        markLost("resubmit reported NO_DEVICE");
    } else {
        log_(std::string(x.isIn ? "IN" : "OUT") + " resubmit failed: " + libusb_error_name(r));
    }
}

void LibusbEngine::deactivate(Transfer& x) {
    if (x.active) {
        x.active = false;
        --activeCount_;
    }
}

}  // namespace

std::unique_ptr<UsbEngine> makeLibusbEngine(LogFn log) {
    return std::make_unique<LibusbEngine>(std::move(log));
}

}  // namespace pod
