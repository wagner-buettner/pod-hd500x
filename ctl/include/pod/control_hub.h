// ControlHub: the single owner of the POD's control interface (interface 1,
// bulk EP 0x01 / 0x81), relaying it to local clients over two named pipes.
//
//   \\.\pipe\PodHD500xOpen.Control  [u8 len][USB packet], both directions,
//                                   byte-compatible with hd500-editor's
//                                   HD500_CTRL_SOCK daemon framing.
//   \\.\pipe\PodHD500xOpen.Hub      JSON lines: hello, status, monitor,
//                                   audio, trace; device events.
//
// The hub never touches interface 0 (audio) and never takes the audio lock.
// It keeps 64-byte reads pending on 0x81 (PROTOCOL.md rule 6), resends the
// monitor level periodically (rule 5), writes each client message to 0x01
// contiguously (messages of two clients never interleave), forwards every
// packet from 0x81 to every control client, and reopens the device after an
// unplug. Exclusivity comes from the named semaphore
// Local\PodHD500xOpen.ControlOwner, since libusbK does not enforce it.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pod::ctl {

using LogFn = std::function<void(const std::string&)>;

struct HubConfig {
    float monitorLevel = 1.0f;
    double monitorResendSec = 5.0;   // 0 = send once after each open
    std::wstring nameSuffix;         // appended to the pipe and lock names (tests)
    std::string ownerKind = "pod-hub";  // reported to Hub clients ("asio" when embedded)
    std::string traceDir;            // directory for ctl-trace-*.txt
    bool trace = false;              // start tracing at start()
    bool verbose = false;            // log every client message
    size_t clientQueueBytes = 256 * 1024;
    uint32_t reassemblyTimeoutMs = 400;
};

struct HubStatus {
    bool present = false;
    std::string lastError;
    size_t controlClients = 0;
    size_t hubClients = 0;
    bool audioActive = false;
    uint64_t rxPackets = 0;
    uint64_t rxBytes = 0;
    uint64_t txMessages = 0;
    uint64_t txPackets = 0;
    uint64_t txFailures = 0;
    uint64_t monitorSends = 0;
    uint64_t clientDrops = 0;      // incomplete or invalid client messages
    uint64_t deviceOpens = 0;
    std::string traceFile;
};

class ControlHub {
public:
    static constexpr const char* kVersion = "1.1.0-dev";

    ControlHub(HubConfig cfg, LogFn log);
    ~ControlHub();
    ControlHub(const ControlHub&) = delete;
    ControlHub& operator=(const ControlHub&) = delete;

    // Takes the control lock without waiting. False if another process
    // (another hub, or a driver in owner mode) holds it.
    bool tryAcquireLock(std::string& error);
    // Needs the lock. Creates both pipes and starts the USB thread, which
    // opens the POD as soon as it is present.
    bool start(std::string& error);
    void stop();

    HubStatus status() const;

    static std::wstring controlPipeName(const std::wstring& suffix = L"");
    static std::wstring hubPipeName(const std::wstring& suffix = L"");
    static std::wstring lockName(const std::wstring& suffix = L"");

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pod::ctl
