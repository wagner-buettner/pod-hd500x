// Backend-independent part of the USB engine: device lock, USB thread,
// implicit feedback, IN gap filling, OUT filling and statistics.
#include "pod/usb_engine.h"

#include "backends.h"

#include <windows.h>
#include <avrt.h>

#include <algorithm>
#include <cstring>

namespace pod {

const char* backendName(Backend b) { return b == Backend::Usbk ? "usbk" : "libusb"; }

bool parseBackend(const std::string& s, Backend& out) {
    if (s == "libusb") {
        out = Backend::Libusb;
        return true;
    }
    if (s == "usbk") {
        out = Backend::Usbk;
        return true;
    }
    return false;
}

std::unique_ptr<UsbEngine> UsbEngine::create(Backend backend, LogFn log) {
    if (backend == Backend::Usbk) return makeUsbkEngine(std::move(log));
    return makeLibusbEngine(std::move(log));
}

UsbEngine::UsbEngine(LogFn log) : log_(std::move(log)) {}

UsbEngine::~UsbEngine() {
    // Subclasses stop and close in their own destructors; this only covers
    // what the base owns.
    if (thread_.joinable()) {
        stopRequested_ = true;
        thread_.join();
    }
    releaseLock();
}

bool UsbEngine::validateConfig(const EngineConfig& cfg, std::string& error) {
    if (cfg.packetsPerTransfer < 1 || cfg.packetsPerTransfer > 64 || cfg.inTransfers < 2 ||
        cfg.inTransfers > 128 || cfg.outTransfers < 2 || cfg.outTransfers > 64) {
        error = "packets per transfer must be 1-64, IN transfers 2-128, OUT transfers 2-64";
        return false;
    }
    cfg_ = cfg;
    return true;
}

// One client at a time. libusbK lets a second process open the POD and
// stream concurrently, which garbles both streams. A named semaphore (not a
// mutex: open and close may run on different threads in a DAW) guards the
// device for the whole user session; it disappears with its last handle, so
// a crashed client does not leave it locked.
bool UsbEngine::acquireLock(std::string& error) {
    if (lock_) return true;
    lock_ = CreateSemaphoreW(nullptr, 1, 1, L"Local\\PodHD500xOpen.Device");
    if (!lock_) {
        error = "cannot create device lock (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    if (WaitForSingleObject(lock_, 0) != WAIT_OBJECT_0) {
        CloseHandle(lock_);
        lock_ = nullptr;
        error = "POD HD500X is in use by another program (DAW, pod-host or asio-test)";
        return false;
    }
    return true;
}

void UsbEngine::releaseLock() {
    if (!lock_) return;
    ReleaseSemaphore(lock_, 1, nullptr);
    CloseHandle(lock_);
    lock_ = nullptr;
}

void UsbEngine::allocStreamBuffers() {
    capture_.reset(cfg_.ringFrames, kFrameBytes);
    playback_.reset(cfg_.ringFrames, kFrameBytes);
    const size_t fbCap = static_cast<size_t>(
        std::max(64, 4 * cfg_.packetsPerTransfer * std::max(cfg_.inTransfers, cfg_.outTransfers)));
    feedback_.assign(fbCap, 0);
    fbHead_ = fbCount_ = 0;
}

bool UsbEngine::resetRings() {
    if (running_.load()) return false;
    capture_.reset(cfg_.ringFrames, kFrameBytes);
    playback_.reset(cfg_.ringFrames, kFrameBytes);
    return true;
}

// ---------------------------------------------------------------------------
// USB thread

bool UsbEngine::start() {
    if (!canStart() || running_.load() || thread_.joinable()) return false;
    stopRequested_ = false;
    deviceLost_ = false;
    running_ = true;
    thread_ = std::thread(&UsbEngine::runThread, this);
    return true;
}

void UsbEngine::stop() {
    stopRequested_ = true;
    wakeThread();
    if (thread_.joinable()) thread_.join();
}

void UsbEngine::runThread() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    qpcFreq_ = f.QuadPart;
    lastInQpc_ = lastOutQpc_ = 0;

    DWORD taskIndex = 0;
    HANDLE av = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (av) {
        AvSetMmThreadPriority(av, AVRT_PRIORITY_HIGH);
        mmcss_ = true;
        log_("USB thread: MMCSS \"Pro Audio\" active (task index " + std::to_string(taskIndex) +
             ")");
    } else {
        log_("USB thread: MMCSS registration failed (error " + std::to_string(GetLastError()) +
             "), using THREAD_PRIORITY_TIME_CRITICAL");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }

    consecutiveErrors_ = 0;
    streamStarted_ = false;
    fbHead_ = fbCount_ = 0;

    threadMain();

    if (av) AvRevertMmThreadCharacteristics(av);
    running_ = false;
}

void UsbEngine::noteCompletion(int64_t& last, std::atomic<uint32_t>& maxGap, uint32_t starveUs,
                               std::atomic<uint64_t>* starveCounter) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (last && streamStarted_) {
        const auto us = static_cast<uint32_t>((now.QuadPart - last) * 1000000 / qpcFreq_);
        if (us > maxGap.load(std::memory_order_relaxed))
            maxGap.store(us, std::memory_order_relaxed);
        if (starveCounter && us > starveUs) starveCounter->fetch_add(1, std::memory_order_relaxed);
    }
    last = now.QuadPart;
}

void UsbEngine::noteInCompletion() { noteCompletion(lastInQpc_, stats_.maxInGapUs, 0, nullptr); }

void UsbEngine::noteOutCompletion() {
    const auto queueUs = static_cast<uint32_t>(cfg_.outTransfers * cfg_.packetsPerTransfer * 125);
    noteCompletion(lastOutQpc_, stats_.maxOutGapUs, queueUs, &stats_.outStarvations);
    stats_.outTransfers.fetch_add(1, std::memory_order_relaxed);
}

bool UsbEngine::countTransferError() {
    if (++consecutiveErrors_ >= kMaxConsecutiveErrors) {
        markLost("too many consecutive transfer errors");
        return true;
    }
    return false;
}

void UsbEngine::markLost(const char* why) {
    if (!deviceLost_.exchange(true)) log_(std::string("POD disconnected or not responding: ") + why);
}

// ---------------------------------------------------------------------------
// IN

// A lost packet once the stream runs: keep both timelines moving by writing
// one nominal packet of silence to capture and queueing a nominal OUT size,
// so capture and playback stay frame-aligned.
void UsbEngine::inLostPackets(InBatch& b, int packets) {
    b.packets += static_cast<uint64_t>(packets);
    if (!streamStarted_) return;
    for (int i = 0; i < packets; ++i) {
        pushFeedback(kNominalFramesPerPacket);
        const size_t w = capture_.writeSilence(kNominalFramesPerPacket);
        b.overrun += kNominalFramesPerPacket - w;
        b.gap += kNominalFramesPerPacket;
    }
}

void UsbEngine::inPacket(InBatch& b, const uint8_t* data, int bytes, bool ok) {
    if (!ok) {
        ++b.errors;
        inLostPackets(b, 1);
        return;
    }
    int n = bytes / kFrameBytes;
    if (n > kMaxFramesPerPacket) n = kMaxFramesPerPacket;
    if (n == 0) {
        // Before the first audio the POD sends empty packets: it only starts
        // capturing once it receives the OUT stream.
        ++b.empty;
        inLostPackets(b, 1);
        return;
    }
    ++b.packets;
    if (!streamStarted_) {
        streamStarted_ = true;
        stats_.streamStarted.store(true, std::memory_order_relaxed);
    }
    b.frames += static_cast<uint64_t>(n);
    pushFeedback(n);
    const size_t written = capture_.write(data, static_cast<size_t>(n));
    b.overrun += static_cast<uint64_t>(n) - written;
}

void UsbEngine::inFinish(const InBatch& b, bool completed) {
    if (completed) stats_.inPackets.fetch_add(b.packets, std::memory_order_relaxed);
    stats_.inFrames.fetch_add(b.frames, std::memory_order_relaxed);
    stats_.inEmptyPackets.fetch_add(b.empty, std::memory_order_relaxed);
    stats_.inPacketErrors.fetch_add(b.errors, std::memory_order_relaxed);
    if (b.gap) stats_.gapFrames.fetch_add(b.gap, std::memory_order_relaxed);
    if (b.overrun) stats_.overrunFrames.fetch_add(b.overrun, std::memory_order_relaxed);
    stats_.feedbackBacklog.store(static_cast<int>(fbCount_), std::memory_order_relaxed);
    if ((b.frames || b.gap) && captureEvent_) SetEvent(static_cast<HANDLE>(captureEvent_));
}

void UsbEngine::pushFeedback(int frames) {
    const size_t cap = feedback_.size();
    if (fbCount_ == cap) {  // drop the oldest entry
        fbHead_ = (fbHead_ + 1) % cap;
        --fbCount_;
        stats_.feedbackDropped.fetch_add(1, std::memory_order_relaxed);
    }
    feedback_[(fbHead_ + fbCount_) % cap] = static_cast<uint8_t>(frames);
    ++fbCount_;
}

// ---------------------------------------------------------------------------
// OUT

size_t UsbEngine::planOut(int packets, int* frames) {
    const size_t cap = feedback_.size();
    uint64_t used = 0, deflt = 0;
    size_t total = 0;
    for (int i = 0; i < packets; ++i) {
        int f;
        if (fbCount_) {
            f = feedback_[fbHead_];
            fbHead_ = (fbHead_ + 1) % cap;
            --fbCount_;
            ++used;
        } else {
            f = kNominalFramesPerPacket;
            ++deflt;
        }
        frames[i] = f;
        stats_.outPacketSizes[f].fetch_add(1, std::memory_order_relaxed);
        total += static_cast<size_t>(f);
    }
    stats_.feedbackUsed.fetch_add(used, std::memory_order_relaxed);
    if (deflt) stats_.feedbackDefault.fetch_add(deflt, std::memory_order_relaxed);
    stats_.feedbackBacklog.store(static_cast<int>(fbCount_), std::memory_order_relaxed);
    return total;
}

void UsbEngine::fillOutData(uint8_t* buf, size_t total) {
    // Until the POD delivers audio the client produces nothing: send silence
    // without touching the playback ring (keeps its prefill intact).
    const size_t got = streamStarted_ ? playback_.read(buf, total) : 0;
    if (!streamStarted_) {
        std::memset(buf, 0, total * kFrameBytes);
    } else if (got < total) {
        std::memset(buf + got * kFrameBytes, 0, (total - got) * kFrameBytes);
        stats_.underrunFrames.fetch_add(total - got, std::memory_order_relaxed);
    }
    stats_.outFrames.fetch_add(total, std::memory_order_relaxed);
}

}  // namespace pod
