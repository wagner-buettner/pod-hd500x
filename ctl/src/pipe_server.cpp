#include "pipe_server.h"

#include <sddl.h>

#include <deque>

namespace pod::ctl {

namespace {

constexpr DWORD kPipeBuffer = 64 * 1024;
constexpr DWORD kIdleTickMs = 100;  // reassembly timeout checks

std::string winErr(const char* what, DWORD e) {
    return std::string(what) + " failed (Windows error " + std::to_string(e) + ")";
}

// SDDL granting full access to SYSTEM and the current user only (the default
// named-pipe DACL also grants read access to Everyone and Anonymous).
bool buildSecurityDescriptor(std::vector<uint8_t>& out, std::string& error) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        error = winErr("OpenProcessToken", GetLastError());
        return false;
    }
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    std::vector<uint8_t> buf(len);
    const BOOL ok = GetTokenInformation(token, TokenUser, buf.data(), len, &len);
    CloseHandle(token);
    if (!ok) {
        error = winErr("GetTokenInformation", GetLastError());
        return false;
    }
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &sid)) {
        error = winErr("ConvertSidToStringSid", GetLastError());
        return false;
    }
    const std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    ULONG sdLen = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, &sdLen)) {
        error = winErr("ConvertStringSecurityDescriptorToSecurityDescriptor", GetLastError());
        return false;
    }
    out.assign(static_cast<uint8_t*>(sd), static_cast<uint8_t*>(sd) + sdLen);
    LocalFree(sd);
    return true;
}

std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += c < 0x80 ? static_cast<char>(c) : '?';
    return s;
}

}  // namespace

uint32_t nextClientId() {
    static std::atomic<uint32_t> next{1};
    return next++;
}

struct PipeServer::Client {
    uint32_t id = 0;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE wake = nullptr;  // auto-reset: output queued
    std::mutex m;
    std::deque<Bytes> out;
    size_t outBytes = 0;
    bool overflow = false;
    std::atomic<bool> done{false};
    std::thread thread;
    // The wake event lives as long as the object: senders may still signal
    // it after the client thread has finished.
    ~Client() {
        if (wake) CloseHandle(wake);
    }
};

PipeServer::PipeServer(std::wstring name, PipeKind kind, PipeHandler& handler, LogFn log, PipeLimits limits)
    : name_(std::move(name)), kind_(kind), handler_(handler), log_(std::move(log)), limits_(limits) {}

PipeServer::~PipeServer() { stop(); }

HANDLE PipeServer::createInstance(bool first, DWORD& error) {
    SECURITY_ATTRIBUTES sa{sizeof sa, securityDescriptor_.data(), FALSE};
    const DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
    const DWORD pipeMode = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;
    HANDLE h = CreateNamedPipeW(name_.c_str(), openMode, pipeMode, limits_.maxInstances, kPipeBuffer,
                                kPipeBuffer, 0, &sa);
    error = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    return h;
}

bool PipeServer::start(std::string& error) {
    if (stopEvent_) return true;
    if (!buildSecurityDescriptor(securityDescriptor_, error)) return false;
    DWORD e = 0;
    HANDLE first = createInstance(true, e);
    if (first == INVALID_HANDLE_VALUE) {
        error = e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY
                    ? "pipe " + narrow(name_) + " is already served by another process"
                    : winErr(("CreateNamedPipe " + narrow(name_)).c_str(), e);
        return false;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    listener_ = std::thread(&PipeServer::listenMain, this, first);
    return true;
}

void PipeServer::stop() {
    if (!stopEvent_) return;
    SetEvent(stopEvent_);
    if (listener_.joinable()) listener_.join();
    std::vector<std::shared_ptr<Client>> all;
    {
        std::lock_guard<std::mutex> g(clientsMutex_);
        all.swap(clients_);
    }
    for (auto& c : all)
        if (c->thread.joinable()) c->thread.join();
    CloseHandle(stopEvent_);
    stopEvent_ = nullptr;
}

void PipeServer::listenMain(HANDLE pipe) {
    OVERLAPPED co{};
    co.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
        if (pipe == INVALID_HANDLE_VALUE) {
            DWORD e = 0;
            pipe = createInstance(false, e);
            if (pipe == INVALID_HANDLE_VALUE) {
                // ERROR_PIPE_BUSY: all instances in use. Try again shortly.
                if (e != ERROR_PIPE_BUSY) log_(winErr("CreateNamedPipe", e));
                WaitForSingleObject(stopEvent_, 250);
                reap();
                continue;
            }
        }
        ResetEvent(co.hEvent);
        bool connected = false;
        if (ConnectNamedPipe(pipe, &co)) {
            connected = true;
        } else {
            const DWORD e = GetLastError();
            if (e == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (e == ERROR_IO_PENDING) {
                HANDLE hs[2] = {stopEvent_, co.hEvent};
                for (;;) {
                    const DWORD w = WaitForMultipleObjects(2, hs, FALSE, 1000);
                    if (w == WAIT_OBJECT_0) break;
                    if (w == WAIT_OBJECT_0 + 1) {
                        DWORD n = 0;
                        connected = GetOverlappedResult(pipe, &co, &n, FALSE) != 0;
                        break;
                    }
                    reap();
                }
                if (!connected) {
                    CancelIoEx(pipe, &co);
                    DWORD n = 0;
                    GetOverlappedResult(pipe, &co, &n, TRUE);
                }
            } else {
                log_(winErr("ConnectNamedPipe", e));
            }
        }
        if (!connected) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
            continue;
        }
        auto c = std::make_shared<Client>();
        c->id = nextClientId();
        c->pipe = pipe;
        c->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        pipe = INVALID_HANDLE_VALUE;
        {
            std::lock_guard<std::mutex> g(clientsMutex_);
            clients_.push_back(c);
        }
        handler_.onConnected(c->id, kind_);
        c->thread = std::thread(&PipeServer::clientMain, this, c);
        reap();
    }
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    CloseHandle(co.hEvent);
}

// Joins and forgets clients whose thread has finished.
void PipeServer::reap() {
    std::vector<std::shared_ptr<Client>> finished;
    {
        std::lock_guard<std::mutex> g(clientsMutex_);
        for (auto it = clients_.begin(); it != clients_.end();) {
            if ((*it)->done.load()) {
                finished.push_back(*it);
                it = clients_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& c : finished)
        if (c->thread.joinable()) c->thread.join();
}

bool PipeServer::enqueue(Client& c, const Bytes& bytes) {
    {
        std::lock_guard<std::mutex> g(c.m);
        if (c.overflow) return false;
        if (c.outBytes + bytes.size() > limits_.clientQueueBytes) {
            c.overflow = true;  // the client thread disconnects it
        } else {
            c.out.push_back(bytes);
            c.outBytes += bytes.size();
        }
    }
    SetEvent(c.wake);
    return true;
}

void PipeServer::send(uint32_t client, const Bytes& bytes) {
    std::lock_guard<std::mutex> g(clientsMutex_);
    for (auto& c : clients_)
        if (c->id == client && !c->done.load()) enqueue(*c, bytes);
}

void PipeServer::broadcast(const Bytes& bytes) {
    std::lock_guard<std::mutex> g(clientsMutex_);
    for (auto& c : clients_)
        if (!c->done.load()) enqueue(*c, bytes);
}

size_t PipeServer::clientCount() const {
    std::lock_guard<std::mutex> g(clientsMutex_);
    size_t n = 0;
    for (auto& c : clients_)
        if (!c->done.load()) ++n;
    return n;
}

void PipeServer::clientMain(std::shared_ptr<Client> c) {
    OVERLAPPED ro{}, wo{};
    ro.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wo.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::vector<uint8_t> rbuf(16 * 1024);
    Bytes wbuf;
    bool readPending = false, writePending = false;
    std::string why;
    PipeFrameDecoder frames;
    Reassembler asm_(limits_.reassemblyTimeoutMs);
    std::string lineBuf;

    auto now = [] { return static_cast<uint64_t>(GetTickCount64()); };
    auto reportDrops = [&](std::vector<Reassembler::Drop>& drops) {
        for (auto& d : drops) handler_.onControlDrop(c->id, d.reason, d.bytes);
        drops.clear();
    };
    auto handleData = [&](const uint8_t* p, size_t n) -> bool {
        if (kind_ == PipeKind::Control) {
            std::vector<Bytes> packets;
            std::string err;
            if (!frames.feed({p, n}, packets, &err)) {
                why = "protocol error: " + err;
                return false;
            }
            std::vector<Reassembler::Message> msgs;
            std::vector<Reassembler::Drop> drops;
            for (auto& pk : packets) {
                std::string bad;
                if (!validPacket(pk, &bad)) {
                    why = "protocol error: invalid packet (" + bad + ")";
                    return false;
                }
                asm_.feed(pk, now(), msgs, drops);
            }
            reportDrops(drops);
            for (auto& m : msgs) handler_.onControlMessage(c->id, std::move(m.packets));
        } else {
            lineBuf.append(reinterpret_cast<const char*>(p), n);
            if (lineBuf.size() > 64 * 1024 && lineBuf.find('\n') == std::string::npos) {
                why = "protocol error: line longer than 64 KB";
                return false;
            }
            size_t pos;
            while ((pos = lineBuf.find('\n')) != std::string::npos) {
                std::string line = lineBuf.substr(0, pos);
                lineBuf.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                const std::string reply = handler_.onHubLine(c->id, line);
                if (!reply.empty()) enqueue(*c, Bytes(reply.begin(), reply.end()));
            }
        }
        return true;
    };

    for (;;) {
        if (!readPending) {
            ResetEvent(ro.hEvent);
            if (!ReadFile(c->pipe, rbuf.data(), static_cast<DWORD>(rbuf.size()), nullptr, &ro) &&
                GetLastError() != ERROR_IO_PENDING) {
                const DWORD e = GetLastError();
                why = e == ERROR_BROKEN_PIPE ? "client closed the pipe" : winErr("ReadFile", e);
                break;
            }
            readPending = true;
        }
        if (!writePending) {
            {
                std::lock_guard<std::mutex> g(c->m);
                if (c->overflow) {
                    why = "client fell behind (output queue over " +
                          std::to_string(limits_.clientQueueBytes / 1024) + " KB)";
                    break;
                }
                wbuf.clear();
                while (!c->out.empty() && wbuf.size() < kPipeBuffer) {
                    wbuf.insert(wbuf.end(), c->out.front().begin(), c->out.front().end());
                    c->outBytes -= c->out.front().size();
                    c->out.pop_front();
                }
            }
            if (!wbuf.empty()) {
                ResetEvent(wo.hEvent);
                if (!WriteFile(c->pipe, wbuf.data(), static_cast<DWORD>(wbuf.size()), nullptr, &wo) &&
                    GetLastError() != ERROR_IO_PENDING) {
                    const DWORD e = GetLastError();
                    why = e == ERROR_NO_DATA || e == ERROR_BROKEN_PIPE ? "client closed the pipe"
                                                                      : winErr("WriteFile", e);
                    break;
                }
                writePending = true;
            }
        }
        HANDLE hs[4] = {stopEvent_, ro.hEvent, c->wake, wo.hEvent};
        const DWORD w = WaitForMultipleObjects(writePending ? 4 : 3, hs, FALSE, kIdleTickMs);
        if (w == WAIT_OBJECT_0) {
            why = "hub stopping";
            break;
        }
        if (w == WAIT_OBJECT_0 + 1) {
            DWORD got = 0;
            readPending = false;
            if (!GetOverlappedResult(c->pipe, &ro, &got, FALSE)) {
                const DWORD e = GetLastError();
                if (e != ERROR_MORE_DATA) {
                    why = e == ERROR_BROKEN_PIPE ? "client closed the pipe" : winErr("read", e);
                    break;
                }
            }
            if (got && !handleData(rbuf.data(), got)) break;
        } else if (w == WAIT_OBJECT_0 + 3) {
            DWORD put = 0;
            writePending = false;
            if (!GetOverlappedResult(c->pipe, &wo, &put, FALSE)) {
                const DWORD e = GetLastError();
                why = e == ERROR_NO_DATA || e == ERROR_BROKEN_PIPE ? "client closed the pipe" : winErr("write", e);
                break;
            }
        }
        if (kind_ == PipeKind::Control) {
            std::vector<Reassembler::Drop> drops;
            asm_.expire(now(), drops);
            reportDrops(drops);
        }
    }

    // Cancel what is still pending and wait for it (pipe I/O cancels promptly).
    if (readPending || writePending) {
        CancelIoEx(c->pipe, nullptr);
        DWORD n = 0;
        if (readPending) GetOverlappedResult(c->pipe, &ro, &n, TRUE);
        if (writePending) GetOverlappedResult(c->pipe, &wo, &n, TRUE);
    }
    DisconnectNamedPipe(c->pipe);
    CloseHandle(c->pipe);
    c->pipe = INVALID_HANDLE_VALUE;
    CloseHandle(ro.hEvent);
    CloseHandle(wo.hEvent);
    handler_.onDisconnected(c->id, kind_, why);
    c->done = true;
}

}  // namespace pod::ctl
