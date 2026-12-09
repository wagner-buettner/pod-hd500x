// pod-hub: owns the POD HD500X control channel and shares it with local
// programs over named pipes (see ctl/include/pod/control_hub.h).
//
//   pod-hub [--trace] [--monitor-every S] [--monitor PCT] [--verbose]
//           [--seconds S] [--suffix NAME]
//
// Settings (DWORD) under HKCU\Software\PodHD500xOpen\Hub, read at start and
// overridden by the command line: MonitorResendSec (5), Trace (0).
// Log: %LOCALAPPDATA%\PodHD500xOpen\hub.log. Traces: <project>\diag when run
// from a build tree, else %LOCALAPPDATA%\PodHD500xOpen\traces.
#include "pod/control_hub.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>

namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_quit{false};

BOOL WINAPI onCtrl(DWORD) {
    g_quit = true;
    return TRUE;
}

class Log {
public:
    void open(const fs::path& file) {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        f_ = _wfopen(file.c_str(), L"a");
    }
    ~Log() {
        if (f_) std::fclose(f_);
    }
    void line(const std::string& s) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        char ts[32];
        std::snprintf(ts, sizeof ts, "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        std::lock_guard<std::mutex> g(m_);
        std::printf("%s %s\n", ts, s.c_str());
        std::fflush(stdout);
        if (f_) {
            std::fprintf(f_, "%04u-%02u-%02u %s %s\n", st.wYear, st.wMonth, st.wDay, ts, s.c_str());
            std::fflush(f_);
        }
    }

private:
    std::mutex m_;
    FILE* f_ = nullptr;
};

fs::path localAppData() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    return n && n < MAX_PATH ? fs::path(buf) / L"PodHD500xOpen" : fs::temp_directory_path() / L"PodHD500xOpen";
}

// <project>/diag when the exe runs from a build tree (PROTOCOL.md found above it).
fs::path traceDir() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    for (fs::path p = fs::path(exe).parent_path(); p.has_parent_path() && p != p.parent_path(); p = p.parent_path())
        if (fs::exists(p / L"PROTOCOL.md")) return p / L"diag";
    return localAppData() / L"traces";
}

DWORD regDword(const wchar_t* name, DWORD def) {
    DWORD v = 0, size = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\PodHD500xOpen\\Hub", name, RRF_RT_REG_DWORD, nullptr, &v,
                     &size) == ERROR_SUCCESS)
        return v;
    return def;
}

void usage() {
    std::printf(
        "pod-hub %s: shares the POD HD500X control channel over named pipes\n"
        "  --trace           write every control packet to diag\\ctl-trace-*.txt\n"
        "  --monitor-every S resend the monitor level every S seconds (default 5; 0 = once)\n"
        "  --monitor PCT     monitor level in percent (default 100)\n"
        "  --verbose         log every client message\n"
        "  --seconds S       exit after S seconds (tests)\n"
        "  --suffix NAME     append NAME to the pipe and lock names (tests)\n",
        pod::ctl::ControlHub::kVersion);
}

std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += c < 0x80 ? static_cast<char>(c) : '?';
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    pod::ctl::HubConfig cfg;
    cfg.monitorResendSec = regDword(L"MonitorResendSec", 5);
    cfg.trace = regDword(L"Trace", 0) != 0;
    double seconds = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", a.c_str());
                std::exit(1);
            }
            return argv[++i];
        };
        if (a == "--trace") cfg.trace = true;
        else if (a == "--monitor-every") cfg.monitorResendSec = std::atof(next());
        else if (a == "--monitor") cfg.monitorLevel = static_cast<float>(std::atof(next()) / 100.0);
        else if (a == "--verbose") cfg.verbose = true;
        else if (a == "--seconds") seconds = std::atof(next());
        else if (a == "--suffix") {
            const std::string s = next();
            cfg.nameSuffix.assign(s.begin(), s.end());
        } else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            usage();
            return 1;
        }
    }
    if (!(cfg.monitorLevel >= 0.0f && cfg.monitorLevel <= 1.0f) || cfg.monitorResendSec < 0) {
        std::fprintf(stderr, "--monitor must be 0-100 and --monitor-every >= 0\n");
        return 1;
    }
    cfg.traceDir = traceDir().string();

    Log log;
    log.open(localAppData() / L"hub.log");
    SetConsoleCtrlHandler(onCtrl, TRUE);
    log.line(std::string("pod-hub ") + pod::ctl::ControlHub::kVersion + " starting; pipes " +
             narrow(pod::ctl::ControlHub::controlPipeName(cfg.nameSuffix)) + " and " +
             narrow(pod::ctl::ControlHub::hubPipeName(cfg.nameSuffix)) + "; monitor level " +
             std::to_string(static_cast<int>(cfg.monitorLevel * 100 + 0.5f)) + "% every " +
             std::to_string(cfg.monitorResendSec) + " s");

    pod::ctl::ControlHub hub(cfg, [&log](const std::string& s) { log.line(s); });
    const ULONGLONG t0 = GetTickCount64();
    auto timeUp = [&] { return seconds > 0 && (GetTickCount64() - t0) / 1000.0 >= seconds; };

    std::string err;
    bool waiting = false;
    while (!hub.tryAcquireLock(err)) {
        if (!waiting) log.line("waiting for the control channel: " + err);
        waiting = true;
        if (g_quit || timeUp()) return 3;
        Sleep(1000);
    }
    if (!hub.start(err)) {
        log.line("error: " + err);
        return 2;
    }
    log.line("running; Ctrl+C stops");

    ULONGLONG nextReport = GetTickCount64() + 10000;
    while (!g_quit && !timeUp()) {
        Sleep(100);
        if (GetTickCount64() < nextReport) continue;
        nextReport += 10000;
        const auto s = hub.status();
        char line[320];
        std::snprintf(line, sizeof line,
                      "status: POD %s, clients control %zu / hub %zu, audio %s, rx %llu pkts, tx %llu msgs "
                      "(%llu failed), monitor %llu, client drops %llu%s%s",
                      s.present ? "present" : "absent", s.controlClients, s.hubClients,
                      s.audioActive ? "active" : "idle", static_cast<unsigned long long>(s.rxPackets),
                      static_cast<unsigned long long>(s.txMessages), static_cast<unsigned long long>(s.txFailures),
                      static_cast<unsigned long long>(s.monitorSends),
                      static_cast<unsigned long long>(s.clientDrops), s.lastError.empty() ? "" : "; last error: ",
                      s.lastError.c_str());
        log.line(line);
    }
    log.line("stopping");
    hub.stop();
    log.line("stopped");
    return 0;
}
