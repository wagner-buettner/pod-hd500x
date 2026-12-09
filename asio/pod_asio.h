// ASIO driver "POD HD500X (Open)": an in-process COM object implementing
// IASIO on top of the pod_usb engine.
//
// Timing model: the driver thread (MMCSS "Pro Audio") is woken by the USB
// engine whenever capture audio arrives. Each time the capture ring holds one
// ASIO buffer of frames it fills the input half-buffer, calls the host's
// bufferSwitch and moves the host's output into the playback ring. Playback
// therefore runs exactly at the POD's clock (implicit feedback in the engine).
#pragma once

#include <windows.h>
#include <objbase.h>

#include "asiosys.h"
#include "asio.h"
#include "iasiodrv.h"

#include "pod/usb_engine.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// {B7597D84-C6D3-4B07-BE4D-A17C94338AA0}
inline constexpr CLSID CLSID_PodHd500xAsio = {
    0xb7597d84, 0xc6d3, 0x4b07, {0xbe, 0x4d, 0xa1, 0x7c, 0x94, 0x33, 0x8a, 0xa0}};

inline constexpr char kDriverName[] = "POD HD500X (Open)";
inline constexpr wchar_t kDriverNameW[] = L"POD HD500X (Open)";
inline constexpr long kDriverVersion = 1;

extern std::atomic<long> g_objectCount;

// Tunables, read from HKCU\Software\PodHD500xOpen\Asio at init (DWORDs).
struct DriverSettings {
    int inTransfers = 64;    // IN transfers in flight (no latency cost)
    int outTransfers = 8;    // OUT transfers in flight, 1 ms each (output latency)
    int safetyFrames = 64;   // extra playback cushion (output latency)
    int preferredBuffer = 128;
    // +-1 LSB (-138 dBFS) on every output sample: the POD mutes USB playback
    // after ~60 s of digital silence and does not unmute on its own.
    int dither = 1;
    // Resend the monitor level message every N seconds while running (0 = off).
    // Proven to keep USB playback from muting after silence (pod-host test).
    int monitorResendSec = 5;
    // USB backend: 1 = usbk (libusbK.dll direct, default), 0 = libusb.
    int backend = 1;
};

class DriverLog {
public:
    void open();
    void line(const std::string& s);
    void printf(const char* fmt, ...);

private:
    std::mutex mu_;
    FILE* f_ = nullptr;
};

class PodAsio final : public IASIO {
public:
    PodAsio();
    ~PodAsio();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IASIO
    ASIOBool init(void* sysHandle) override;
    void getDriverName(char* name) override;
    long getDriverVersion() override;
    void getErrorMessage(char* string) override;
    ASIOError start() override;
    ASIOError stop() override;
    ASIOError getChannels(long* numInputChannels, long* numOutputChannels) override;
    ASIOError getLatencies(long* inputLatency, long* outputLatency) override;
    ASIOError getBufferSize(long* minSize, long* maxSize, long* preferredSize,
                            long* granularity) override;
    ASIOError canSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getSampleRate(ASIOSampleRate* sampleRate) override;
    ASIOError setSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getClockSources(ASIOClockSource* clocks, long* numSources) override;
    ASIOError setClockSource(long reference) override;
    ASIOError getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override;
    ASIOError getChannelInfo(ASIOChannelInfo* info) override;
    ASIOError createBuffers(ASIOBufferInfo* bufferInfos, long numChannels, long bufferSize,
                            ASIOCallbacks* callbacks) override;
    ASIOError disposeBuffers() override;
    ASIOError controlPanel() override;
    ASIOError future(long selector, void* opt) override;
    ASIOError outputReady() override;

private:
    static constexpr int kNumIn = 2;
    static constexpr int kNumOut = 2;
    static constexpr long kMinBuffer = 64;
    static constexpr long kMaxBuffer = 1024;

    void loadSettings();
    void setError(const std::string& s);
    void workerMain();
    void monitorMain();
    void controlMain();
    void probeMain();
    void doSwitch(const uint8_t* interleavedIn);
    void pushOutput(int index);
    long outputLatencyFrames() const;
    std::string statsLine() const;

    std::atomic<ULONG> refs_{1};
    DriverLog log_;
    DriverSettings settings_;
    char errorMessage_[128] = "";

    std::unique_ptr<pod::UsbEngine> engine_;
    bool initialized_ = false;

    // Buffers (valid between createBuffers and disposeBuffers).
    long bufferFrames_ = 0;
    ASIOCallbacks* callbacks_ = nullptr;
    bool timeInfoMode_ = false;
    std::vector<uint8_t> bufferMemory_;
    uint8_t* inBuf_[kNumIn][2] = {};    // nullptr = channel not active
    uint8_t* outBuf_[kNumOut][2] = {};

    // Running state.
    std::thread worker_;
    std::thread monitor_;
    std::thread control_;                        // keeps a read pending on EP 0x81
    std::atomic<bool> stopControl_{false};       // stops control_ and probe_
    // System pause probe: an MMCSS thread on a 1 ms high-resolution timer.
    // When it wakes late in the same report as a USB stall, the whole system
    // paused (DPC/ISR load in another driver), not just the USB path.
    std::thread probe_;
    std::atomic<uint32_t> sysMaxLateUs_{0};  // per 10 s report
    std::atomic<uint64_t> sysOver5ms_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> stopWorker_{false};
    HANDLE dataEvent_ = nullptr;
    HANDLE monitorEvent_ = nullptr;
    int toggle_ = 0;
    int pendingOut_ = -1;                        // output half not yet sent
    std::atomic<bool> outputReadyFlag_{false};
    std::atomic<bool> hostUsesOutputReady_{false};
    bool latencyChangeSent_ = false;
    bool resetSent_ = false;
    ASIOTime asioTime_{};
    std::atomic<uint64_t> samplePos_{0};         // of the current buffer
    std::atomic<uint64_t> sampleTimeNs_{0};
    std::vector<uint8_t> outInterleaved_;

    // Driver-side counters.
    std::atomic<uint64_t> switches_{0};
    std::atomic<uint64_t> playbackDropFrames_{0};  // playback ring full
    std::atomic<uint64_t> lateSwitches_{0};        // >1 buffer waiting at once
    std::atomic<uint64_t> outputReadyCalls_{0};
    std::atomic<uint64_t> outputReadyOutside_{0};  // called while not inside bufferSwitch
    std::atomic<uint64_t> pushes_{0};              // buffers sent to the playback ring
    std::atomic<bool> inSwitch_{false};
    std::atomic<int> inPeak_{0};                   // per 10 s report
    std::atomic<int> outPeak_{0};
};
