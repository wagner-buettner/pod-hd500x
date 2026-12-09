// USB streaming engine for the POD HD500X.
//
// One dedicated thread (MMCSS "Pro Audio") keeps several small isochronous
// transfers in flight on EP 0x86 (capture) and EP 0x02 (playback) and
// processes all their completions.
//
// Implicit feedback: every received IN packet queues its frame count; every
// OUT transfer takes its packet sizes from that queue, so playback follows
// the POD's own clock exactly.
//
// Audio crosses the thread boundary only through two lock-free SPSC rings of
// interleaved S24_3LE stereo frames:
//   capture():  USB thread -> client   (client is the consumer)
//   playback(): client -> USB thread   (client is the producer)
//
// Two backends share this class and all of the stream logic:
//   libusb: libusb 1.0 on top of libusbK (completions go through libusb's
//           own I/O completion thread);
//   usbk:   libusbK.dll called directly; the USB thread waits on the
//           transfers' own events. Also reports the USB frame number of
//           every transfer (schedule continuity and completion lag).
#pragma once

#include "pod/pod_device.h"
#include "pod/spsc_ring.h"

#include <atomic>
#include <climits>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace pod {

enum class Backend { Libusb, Usbk };
const char* backendName(Backend b);
// Accepts "libusb" or "usbk". Returns false for anything else.
bool parseBackend(const std::string& s, Backend& out);

struct EngineConfig {
    int packetsPerTransfer = 8;  // 8 microframes = 1 ms
    int inTransfers = 64;        // IN transfers in flight (no latency cost; deep queue
                                 // absorbs Windows completion stalls, see PROTOCOL.md)
    int outTransfers = 8;        // OUT transfers in flight (adds outTransfers x packets/8 ms of output latency)
    float monitorLevel = 1.0f;   // 0.0 - 1.0; negative = do not send
    bool claimControl = true;    // claim interface 1 (control EPs 0x01/0x81). When false,
                                 // another process owns control: no monitor message is
                                 // sent and sendMonitorLevel/readControl fail.
    size_t ringFrames = 16384;   // capacity of each ring
    int usbLogLevel = 0;         // libusb log level (0 = none .. 4 = debug); libusb backend only
};

// Counters are written by the USB thread and read by anyone.
struct EngineStats {
    std::atomic<uint64_t> inPackets{0};
    std::atomic<uint64_t> inFrames{0};
    std::atomic<uint64_t> inEmptyPackets{0};
    std::atomic<uint64_t> inPacketErrors{0};
    std::atomic<uint64_t> inTransferErrors{0};
    std::atomic<uint64_t> outTransfers{0};
    std::atomic<uint64_t> outFrames{0};
    std::atomic<uint64_t> outTransferErrors{0};
    std::atomic<uint64_t> outPacketErrors{0};
    std::atomic<uint64_t> submitErrors{0};
    std::atomic<uint64_t> feedbackUsed{0};     // OUT packets sized from IN feedback
    std::atomic<uint64_t> feedbackDefault{0};  // OUT packets with nominal size (no feedback yet)
    std::atomic<uint64_t> feedbackDropped{0};  // feedback entries discarded (queue full)
    std::atomic<uint64_t> underrunFrames{0};   // OUT frames padded with silence (playback ring empty)
    std::atomic<uint64_t> overrunFrames{0};    // IN frames dropped (capture ring full)
    std::atomic<uint64_t> gapFrames{0};        // silence inserted for lost/empty IN packets
    std::atomic<bool> streamStarted{false};    // first IN audio received
    // Completion timing. A gap between OUT completions longer than the OUT
    // queue (outTransfers x packets / 8 ms) means the controller ran out of
    // playback data: an audible dropout that no USB status reports.
    mutable std::atomic<uint32_t> maxInGapUs{0};   // max since the reader last reset it
    mutable std::atomic<uint32_t> maxOutGapUs{0};
    std::atomic<uint64_t> outStarvations{0};
    std::atomic<uint64_t> outPacketSizes[kMaxFramesPerPacket + 1] = {};
    std::atomic<int> feedbackBacklog{0};       // gauge: queued IN frame counts

    // usbk backend only: USB frame numbers (1 ms) reported by the host
    // controller for every transfer. A "skip" is a transfer that did not
    // start right where the previous one on the same pipe ended: the
    // schedule had a hole (OUT: the POD got no playback data for those
    // frames; IN: capture data was lost).
    std::atomic<uint64_t> inFrameSkips{0};
    std::atomic<uint64_t> inSkippedFrames{0};
    std::atomic<uint64_t> outFrameSkips{0};
    std::atomic<uint64_t> outSkippedFrames{0};
    // Completion lag: current frame minus the frame where the transfer
    // ended, measured when its completion reaches the USB thread.
    mutable std::atomic<uint32_t> maxInLagFrames{0};  // max since the reader last reset it
    mutable std::atomic<uint32_t> maxOutLagFrames{0};
    // OUT headroom: frames between "now" and the start frame of each OUT
    // transfer when it is resubmitted. <= 0 means it was late: its first
    // frames could not go out on the bus (a playback dropout).
    mutable std::atomic<int32_t> minOutMarginFrames{INT32_MAX};  // min since reader reset
    std::atomic<uint64_t> outLateTransfers{0};
    std::atomic<uint64_t> outLateFrames{0};
    // Transfers whose iso context reported packet errors (ErrorCount or
    // UrbHdrStatus non-zero).
    std::atomic<uint64_t> inIsoErrorTransfers{0};
    std::atomic<uint64_t> outIsoErrorTransfers{0};
    std::atomic<bool> frameInfo{false};  // true when the backend fills the fields above
};

class UsbEngine {
public:
    // Creates an engine with the given backend.
    static std::unique_ptr<UsbEngine> create(Backend backend, LogFn log);
    virtual ~UsbEngine();

    UsbEngine(const UsbEngine&) = delete;
    UsbEngine& operator=(const UsbEngine&) = delete;

    virtual Backend backend() const = 0;

    // Opens the POD, prepares streaming and allocates transfers.
    virtual bool open(const EngineConfig& cfg, std::string& error) = 0;
    // Starts the USB thread; transfers are submitted from it.
    bool start();
    // Cancels all transfers and joins the USB thread. Idempotent.
    void stop();
    // Frees transfers, returns the POD to alt 0 and releases the device.
    virtual void close() = 0;

    // Re-sends the monitor level message (enables USB playback on the POD
    // outputs). Any thread but the USB one, also while streaming.
    virtual bool sendMonitorLevel(float level01, bool logIt = true) = 0;

    // Reads one message from the control endpoint (EP 0x81). Returns the byte
    // count, 0 on timeout, or a negative error. Any thread but the USB one.
    virtual int readControl(uint8_t* buf, int len, unsigned timeoutMs) = 0;

    // Empties both rings. Only while the engine is not running.
    bool resetRings();

    FrameRing& capture() { return capture_; }
    FrameRing& playback() { return playback_; }
    const EngineStats& stats() const { return stats_; }
    const EngineConfig& config() const { return cfg_; }

    // Optional auto-reset Win32 event, signalled after each IN transfer
    // that delivered audio. Set before start().
    void setCaptureEvent(void* winEventHandle) { captureEvent_ = winEventHandle; }

    bool running() const { return running_.load(); }
    bool deviceLost() const { return deviceLost_.load(); }
    bool mmcssActive() const { return mmcss_.load(); }

protected:
    explicit UsbEngine(LogFn log);

    // --- Backend hooks -----------------------------------------------------
    virtual bool canStart() const = 0;
    // Thread body: submit, process completions until stopping(), then
    // cancel and reap. Runs between enterThread() and leaveThread().
    virtual void threadMain() = 0;
    // Wakes threadMain() after stopRequested_ was set (optional).
    virtual void wakeThread() {}

    // --- Shared helpers ----------------------------------------------------
    bool validateConfig(const EngineConfig& cfg, std::string& error);
    bool acquireLock(std::string& error);
    void releaseLock();
    void allocStreamBuffers();  // rings and feedback queue

    // IN processing: one batch per completed (or failed) IN transfer.
    struct InBatch {
        uint64_t packets = 0, frames = 0, empty = 0, errors = 0, overrun = 0, gap = 0;
    };
    void inPacket(InBatch& b, const uint8_t* data, int bytes, bool ok);
    void inLostPackets(InBatch& b, int packets);  // whole transfer failed
    void inFinish(const InBatch& b, bool completed);

    // OUT processing: sizes the next transfer's packets from the feedback
    // queue (frames per packet into `frames`) and returns the total frames.
    size_t planOut(int packets, int* frames);
    // Fills `totalFrames` frames of playback data (or silence) into buf.
    void fillOutData(uint8_t* buf, size_t totalFrames);

    void noteInCompletion();
    void noteOutCompletion();
    void markLost(const char* why);
    // Counts one failed transfer; returns true if the device should now be
    // considered lost (too many errors in a row).
    bool countTransferError();
    void resetErrorCount() { consecutiveErrors_ = 0; }
    bool stopping() const {
        return stopRequested_.load(std::memory_order_relaxed) ||
               deviceLost_.load(std::memory_order_relaxed);
    }

    LogFn log_;
    EngineConfig cfg_;
    FrameRing capture_;
    FrameRing playback_;
    EngineStats stats_;
    void* captureEvent_ = nullptr;
    bool streamStarted_ = false;     // USB thread only
    bool transfersPending_ = false;  // transfers could not be reaped; never free them

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> deviceLost_{false};
    std::atomic<bool> mmcss_{false};

private:
    void runThread();
    void pushFeedback(int frames);
    void noteCompletion(int64_t& last, std::atomic<uint32_t>& maxGap, uint32_t starveUs,
                        std::atomic<uint64_t>* starveCounter);

    std::vector<uint8_t> feedback_;
    size_t fbHead_ = 0;
    size_t fbCount_ = 0;
    int consecutiveErrors_ = 0;
    int64_t qpcFreq_ = 1;
    int64_t lastInQpc_ = 0;
    int64_t lastOutQpc_ = 0;

    std::thread thread_;
    void* lock_ = nullptr;  // single-client semaphore (HANDLE)
};

}  // namespace pod
