// Overlapped named-pipe server used by ControlHub (internal header).
//
// One listener thread per pipe name and one thread per connected client.
// Each client has a bounded output queue; a client that falls behind is
// disconnected so a slow reader can never block the device. Security: the
// pipe DACL grants access only to SYSTEM and the current user, and remote
// clients are rejected.
#pragma once

#include "pod/control_framing.h"

#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pod::ctl {

using LogFn = std::function<void(const std::string&)>;

enum class PipeKind { Control, Hub };

// Callbacks run on client threads.
class PipeHandler {
public:
    virtual ~PipeHandler() = default;
    virtual void onConnected(uint32_t client, PipeKind kind) = 0;
    virtual void onDisconnected(uint32_t client, PipeKind kind, const std::string& why) = 0;
    // Control pipe: one complete message from a client, as the packets it sent.
    virtual void onControlMessage(uint32_t client, std::vector<Bytes> packets) = 0;
    virtual void onControlDrop(uint32_t client, const std::string& reason, size_t bytes) = 0;
    // Hub pipe: one line (without the newline). Returns the reply ("" = none).
    virtual std::string onHubLine(uint32_t client, const std::string& line) = 0;
};

struct PipeLimits {
    size_t clientQueueBytes = 256 * 1024;
    uint32_t reassemblyTimeoutMs = 400;
    DWORD maxInstances = 8;
};

class PipeServer {
public:
    PipeServer(std::wstring name, PipeKind kind, PipeHandler& handler, LogFn log, PipeLimits limits);
    ~PipeServer();
    PipeServer(const PipeServer&) = delete;
    PipeServer& operator=(const PipeServer&) = delete;

    // Creates the first pipe instance (FILE_FLAG_FIRST_PIPE_INSTANCE, so it
    // fails if another server already owns the name) and starts listening.
    bool start(std::string& error);
    void stop();

    // Queues raw bytes (already framed) for one client or for all.
    void send(uint32_t client, const Bytes& bytes);
    void broadcast(const Bytes& bytes);
    size_t clientCount() const;

private:
    struct Client;
    void listenMain(HANDLE first);
    void clientMain(std::shared_ptr<Client> c);
    HANDLE createInstance(bool first, DWORD& error);
    void reap();
    bool enqueue(Client& c, const Bytes& bytes);

    std::wstring name_;
    PipeKind kind_;
    PipeHandler& handler_;
    LogFn log_;
    PipeLimits limits_;
    HANDLE stopEvent_ = nullptr;
    std::thread listener_;
    mutable std::mutex clientsMutex_;
    std::vector<std::shared_ptr<Client>> clients_;
    std::vector<uint8_t> securityDescriptor_;  // self-relative SD, kept alive for every instance
};

// Unique across all pipe servers of the process.
uint32_t nextClientId();

}  // namespace pod::ctl
