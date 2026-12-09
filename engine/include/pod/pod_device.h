// POD HD500X device access: open, interface setup and control messages.
// See PROTOCOL.md for the meaning of every constant here.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

struct libusb_context;
struct libusb_device_handle;

namespace pod {

using LogFn = std::function<void(const std::string&)>;

constexpr uint16_t kVid = 0x0E41;
constexpr uint16_t kPid = 0x4159;

constexpr int kAudioInterface = 0;
constexpr int kAudioAltStreaming = 1;
constexpr int kCtrlInterface = 1;

constexpr uint8_t kEpAudioIn = 0x86;
constexpr uint8_t kEpAudioOut = 0x02;
constexpr uint8_t kEpCtrlOut = 0x01;
constexpr uint8_t kEpCtrlIn = 0x81;

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kSampleBytes = 3;                       // S24_3LE
constexpr int kFrameBytes = kChannels * kSampleBytes;  // 6
constexpr int kNominalFramesPerPacket = kSampleRate / 8000;  // 6 per microframe
constexpr int kMaxFramesPerPacket = 7;                       // 42 of 46 bytes

// Monitor level message for EP 0x01 (see PROTOCOL.md): 16 bytes, level as
// float32 LE in the last four. Port of podhd_set_monitor_level() from Linux.
constexpr int kMonitorLevelMsgBytes = 16;
void buildMonitorLevelMessage(float level01, uint8_t out[kMonitorLevelMsgBytes]);
// "0c 00 01 ..." hex dump for logs.
std::string hexBytes(const uint8_t* p, int n);

class PodDevice {
public:
    explicit PodDevice(LogFn log);
    ~PodDevice();

    PodDevice(const PodDevice&) = delete;
    PodDevice& operator=(const PodDevice&) = delete;

    // Opens the POD, selects interface 0 alt 1, claims interface 1 (unless
    // claimControl is false) and, if monitorLevel >= 0 and interface 1 is
    // claimed, sends the monitor level message (0.0 - 1.0).
    bool open(libusb_context* ctx, float monitorLevel, std::string& error,
              bool claimControl = true);

    // Returns to alt 0 and releases everything. Tolerates a missing device.
    void close();

    bool isOpen() const { return handle_ != nullptr; }
    libusb_device_handle* handle() const { return handle_; }
    int inMaxPacket() const { return inMaxPacket_; }
    int outMaxPacket() const { return outMaxPacket_; }

    bool sendMonitorLevel(float level01, bool logIt = true);
    // Bulk read on EP 0x81: bytes read, 0 on timeout, negative libusb error.
    int readControl(uint8_t* buf, int len, unsigned timeoutMs);

private:
    void drainControl(const char* label, int tries);

    LogFn log_;
    libusb_device_handle* handle_ = nullptr;
    bool audioClaimed_ = false;
    bool ctrlClaimed_ = false;
    int inMaxPacket_ = 0;
    int outMaxPacket_ = 0;
};

}  // namespace pod
