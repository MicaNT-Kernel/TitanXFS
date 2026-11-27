#include "titanxfs/xfs_engine.hpp"
#ifdef _WIN32
#include "titanxfs/winfsp_bridge.hpp"
#endif

#include <iostream>
#include <vector>
#include <string>
#include <sstream>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winsvc.h>
#include <sddl.h>
#endif

namespace titanxfs {

constexpr uint64_t XFS_IPC_MAGIC       = 0x58465349504331ULL; // "XFSIPC1"
constexpr uint32_t MAX_IPC_PAYLOAD_LEN = 1048576U; // 1 MiB cap
constexpr uint32_t IpcCmdPing          = 1;
constexpr uint32_t IpcCmdVolumeMount   = 2;
constexpr uint32_t IpcCmdVolumeUnmount = 3;
constexpr uint32_t IpcCmdVolumeScrub   = 4;
constexpr uint32_t IpcCmdGetScrubReport= 5;
constexpr uint32_t IpcCmdServiceStatus = 6;
constexpr uint32_t IpcCmdListMounts    = 7;

inline std::string JsonEscape(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

struct MountedVolumeEntry {
    std::string devicePath;
    std::string driveLetter;
    std::string volumeLabel;
    std::shared_ptr<XfsEngine> engine;
#ifdef _WIN32
    std::shared_ptr<WinFspMountSession> session;
#endif
};

class TitanXfsDaemon {
public:
    static TitanXfsDaemon& Get() {
        static TitanXfsDaemon instance;
        return instance;
    }

    bool Start() {
        if (running_.exchange(true)) return true;

        std::cout << "========================================================================\n";
        std::cout << "        TitanXFS Windows NT Subsystem Service Daemon                    \n";
        std::cout << "========================================================================\n";
        std::cout << "[TitanXFS Daemon] Initializing XFS filesystem subsystem...\n";

#ifdef _WIN32
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent_) {
            running_ = false;
            return false;
        }

        auto& fsp = WinFspApi::Get();
        if (fsp.isAvailable()) {
            std::cout << "[TitanXFS Daemon] WinFsp dynamic engine loaded successfully.\n";
        } else {
            std::cerr << "[TitanXFS Daemon] Warning: WinFsp dynamic library not found. Userland drive letter mounting will be disabled.\n";
        }
#endif

        ipcThread_ = std::thread(&TitanXfsDaemon::IpcLoop, this);
        scrubThread_ = std::thread(&TitanXfsDaemon::ScrubLoop, this);

        std::cout << "[TitanXFS Daemon] Service successfully started. Listening on Named Pipe: \\\\.\\pipe\\titanxfs_ipc\n";
        return true;
    }

    void Stop() {
        if (!running_.exchange(false)) return;

        std::cout << "[TitanXFS Daemon] Stopping service daemon and unmounting volumes...\n";

#ifdef _WIN32
        if (stopEvent_) {
            SetEvent(stopEvent_);
        }
#endif
        stopCv_.notify_all();

        // Properly join worker threads (never detach to prevent UAF)
        if (ipcThread_.joinable()) ipcThread_.join();
        if (scrubThread_.joinable()) scrubThread_.join();

        {
            std::lock_guard<std::mutex> lock(mountMutex_);
            for (auto& v : mounts_) {
#ifdef _WIN32
                if (v.session) v.session->unmount();
#endif
                if (v.engine) v.engine->Close();
            }
            mounts_.clear();
        }

#ifdef _WIN32
        if (stopEvent_) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
#endif

        std::cout << "[TitanXFS Daemon] Service stopped cleanly.\n";
    }

private:
    TitanXfsDaemon() = default;
    ~TitanXfsDaemon() { Stop(); }

#ifdef _WIN32
    static bool ReadPipeExact(HANDLE hPipe, HANDLE stopEvent, void* buf, size_t len) {
        auto* dst = static_cast<uint8_t*>(buf);
        size_t total = 0;
        HANDLE ioEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvt) return false;

        bool ok = true;
        while (total < len) {
            ResetEvent(ioEvt);
            OVERLAPPED ov{};
            ov.hEvent = ioEvt;
            DWORD chunk = 0;
            DWORD toRead = static_cast<DWORD>(len - total);
            if (!ReadFile(hPipe, dst + total, toRead, &chunk, &ov)) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE handles[2] = { stopEvent, ioEvt };
                    DWORD w = WaitForMultipleObjects(2, handles, FALSE, 5000);
                    if (w != WAIT_OBJECT_0 + 1 || !GetOverlappedResult(hPipe, &ov, &chunk, FALSE) || chunk == 0) {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        ok = false;
                        break;
                    }
                } else {
                    ok = false;
                    break;
                }
            } else if (chunk == 0) {
                ok = false;
                break;
            }
            total += chunk;
        }
        CloseHandle(ioEvt);
        return ok;
    }

    static bool WritePipeExact(HANDLE hPipe, HANDLE stopEvent, const void* buf, size_t len) {
        const auto* src = static_cast<const uint8_t*>(buf);
        size_t total = 0;
        HANDLE ioEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvt) return false;

        bool ok = true;
        while (total < len) {
            ResetEvent(ioEvt);
            OVERLAPPED ov{};
            ov.hEvent = ioEvt;
            DWORD chunk = 0;
            DWORD toWrite = static_cast<DWORD>(len - total);
            if (!WriteFile(hPipe, src + total, toWrite, &chunk, &ov)) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE handles[2] = { stopEvent, ioEvt };
                    DWORD w = WaitForMultipleObjects(2, handles, FALSE, 5000);
                    if (w != WAIT_OBJECT_0 + 1 || !GetOverlappedResult(hPipe, &ov, &chunk, FALSE) || chunk == 0) {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        ok = false;
                        break;
                    }
                } else {
                    ok = false;
                    break;
                }
            } else if (chunk == 0) {
                ok = false;
                break;
            }
            total += chunk;
        }
        CloseHandle(ioEvt);
        return ok;
    }
#endif

    void IpcLoop() {
#ifdef _WIN32
        const wchar_t* pipeName = L"\\\\.\\pipe\\titanxfs_ipc";

        PSECURITY_DESCRIPTOR pSD = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)(A;;GA;;;BA)",
                SDDL_REVISION_1,
                &pSD,
                nullptr)) {
            std::cerr << "[TitanXFS Daemon] Failed to build pipe DACL: " << GetLastError() << "\n";
            return;
        }
        struct SdGuard {
            PSECURITY_DESCRIPTOR sd;
            ~SdGuard() { if (sd) LocalFree(sd); }
        } sdGuard{pSD};

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = pSD;
        sa.bInheritHandle = FALSE;

        HANDLE connectEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!connectEvt) return;

        while (running_.load()) {
            HANDLE hPipe = CreateNamedPipeW(
                pipeName,
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES,
                65536, 65536, 1000, &sa
            );

            if (hPipe == INVALID_HANDLE_VALUE) {
                if (WaitForSingleObject(stopEvent_, 200) == WAIT_OBJECT_0) break;
                continue;
            }

            ResetEvent(connectEvt);
            OVERLAPPED ov{};
            ov.hEvent = connectEvt;
            BOOL connected = ConnectNamedPipe(hPipe, &ov);
            bool clientReady = false;

            if (connected) {
                clientReady = true;
            } else {
                DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    clientReady = true;
                } else if (err == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = { stopEvent_, connectEvt };
                    DWORD w = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                    if (w == WAIT_OBJECT_0 + 1) {
                        DWORD dummy = 0;
                        if (GetOverlappedResult(hPipe, &ov, &dummy, FALSE)) {
                            clientReady = true;
                        }
                    } else {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                    }
                }
            }

            if (clientReady && running_.load()) {
                HandleClient(hPipe);
            }

            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        }

        CloseHandle(connectEvt);
#endif
    }

#ifdef _WIN32
    void HandleClient(HANDLE hPipe) {
#pragma pack(push, 1)
        struct ReqHeader {
            uint64_t magic;
            uint32_t cmd;
            uint32_t payloadLen;
        };
        struct RespHdr {
            uint64_t magic;
            uint32_t status;
            uint32_t payloadLen;
        };
#pragma pack(pop)

        ReqHeader hdr{};
        if (!ReadPipeExact(hPipe, stopEvent_, &hdr, sizeof(hdr))) {
            return;
        }

        if (hdr.magic != XFS_IPC_MAGIC) {
            return;
        }

        std::string respPayload;
        uint32_t status = 0;

        if (hdr.payloadLen > MAX_IPC_PAYLOAD_LEN) {
            status = 413;
            respPayload = "{\"error\":\"Payload exceeds 1 MiB limit\"}";
        } else {
            std::string requestPayload;
            bool payloadOk = true;
            if (hdr.payloadLen > 0) {
                requestPayload.resize(hdr.payloadLen);
                payloadOk = ReadPipeExact(hPipe, stopEvent_, requestPayload.data(), hdr.payloadLen);
            }

            if (!payloadOk) {
                status = 400;
                respPayload = "{\"error\":\"Truncated IPC payload\"}";
            } else {
                switch (hdr.cmd) {
                    case IpcCmdPing:
                        respPayload = "PONG";
                        break;

                    case IpcCmdServiceStatus: {
                        std::lock_guard<std::mutex> lock(mountMutex_);
                        std::ostringstream ss;
                        ss << "{\"service\":\"TitanXFS\",\"status\":\"running\",\"mountCount\":" << mounts_.size() << "}";
                        respPayload = ss.str();
                        break;
                    }

                    case IpcCmdListMounts: {
                        std::lock_guard<std::mutex> lock(mountMutex_);
                        std::ostringstream ss;
                        ss << "[";
                        for (size_t i = 0; i < mounts_.size(); ++i) {
                            if (i > 0) ss << ",";
                            ss << "{\"drive\":\"" << JsonEscape(mounts_[i].driveLetter)
                               << "\",\"device\":\"" << JsonEscape(mounts_[i].devicePath)
                               << "\",\"label\":\"" << JsonEscape(mounts_[i].volumeLabel)
                               << "\",\"totalBytes\":" << (mounts_[i].engine ? mounts_[i].engine->TotalBytes() : 0) << "}";
                        }
                        ss << "]";
                        respPayload = ss.str();
                        break;
                    }

                    case IpcCmdVolumeMount: {
                        std::istringstream iss(requestPayload);
                        std::string devPath, driveLetter, labelArg;
                        iss >> devPath >> driveLetter >> labelArg;

                        if (devPath.empty() || driveLetter.empty()) {
                            status = 1;
                            respPayload = "{\"error\":\"Invalid arguments. Usage: <devPath> <driveLetter> [label]\"}";
                            break;
                        }

                        std::lock_guard<std::mutex> lock(mountMutex_);
                        bool exists = false;
                        for (const auto& m : mounts_) {
                            if (m.driveLetter == driveLetter) { exists = true; break; }
                        }
                        if (exists) {
                            status = 2;
                            respPayload = "{\"error\":\"Drive letter already in use.\"}";
                            break;
                        }

                        auto eng = std::make_shared<XfsEngine>();
                        if (!eng->Open(devPath, true)) {
                            status = 3;
                            respPayload = "{\"error\":\"Failed to open XFS volume.\"}";
                            break;
                        }

                        std::string effLabel = labelArg.empty() ? eng->VolumeLabel() : labelArg;
                        std::wstring wLabel = Utf8ToWide(effLabel);
                        auto sess = std::make_shared<WinFspMountSession>();
                        if (!sess->mount(eng, driveLetter, wLabel, true)) {
                            eng->Close();
                            status = 4;
                            respPayload = "{\"error\":\"WinFsp mount failed.\"}";
                            break;
                        }

                        MountedVolumeEntry ent;
                        ent.devicePath = devPath;
                        ent.driveLetter = driveLetter;
                        ent.volumeLabel = effLabel;
                        ent.engine = eng;
                        ent.session = sess;
                        mounts_.push_back(std::move(ent));

                        respPayload = "{\"status\":\"mounted\",\"drive\":\"" + JsonEscape(driveLetter) +
                                      "\",\"label\":\"" + JsonEscape(effLabel) + "\"}";
                        break;
                    }

                    case IpcCmdVolumeUnmount: {
                        std::string drive = requestPayload;
                        while (!drive.empty() && (drive.back() == ' ' || drive.back() == '\r' || drive.back() == '\n')) drive.pop_back();

                        std::lock_guard<std::mutex> lock(mountMutex_);
                        auto it = std::find_if(mounts_.begin(), mounts_.end(), [&](const MountedVolumeEntry& e) {
                            return e.driveLetter == drive;
                        });

                        if (it != mounts_.end()) {
                            if (it->session) it->session->unmount();
                            if (it->engine) it->engine->Close();
                            mounts_.erase(it);
                            respPayload = "{\"status\":\"unmounted\",\"drive\":\"" + JsonEscape(drive) + "\"}";
                        } else {
                            status = 1;
                            respPayload = "{\"error\":\"Mount not found.\"}";
                        }
                        break;
                    }

                    case IpcCmdVolumeScrub: {
                        std::lock_guard<std::mutex> lock(mountMutex_);
                        if (mounts_.empty()) {
                            respPayload = "{\"status\":\"idle\",\"message\":\"No mounted XFS volumes to scrub.\"}";
                        } else {
                            XfsScrubReport rep{};
                            mounts_.front().engine->CheckAndScrub(rep);
                            std::ostringstream ss;
                            ss << "{\"clean\":" << (rep.isClean ? "true" : "false") << ",\"scannedBlocks\":"
                               << rep.scannedBlocks << ",\"errors\":" << rep.errorsDetected << "}";
                            respPayload = ss.str();
                        }
                        break;
                    }

                    default:
                        status = 404;
                        respPayload = "{\"error\":\"Unknown command\"}";
                        break;
                }
            }
        }

        RespHdr resp{XFS_IPC_MAGIC, status, static_cast<uint32_t>(respPayload.size())};
        WritePipeExact(hPipe, stopEvent_, &resp, sizeof(resp));
        if (!respPayload.empty()) {
            WritePipeExact(hPipe, stopEvent_, respPayload.data(), respPayload.size());
        }
        FlushFileBuffers(hPipe);
    }
#endif

    void ScrubLoop() {
        std::unique_lock<std::mutex> cvLock(stopCvMutex_);
        while (running_.load()) {
            if (stopCv_.wait_for(cvLock, std::chrono::hours(24), [this]() { return !running_.load(); })) {
                break;
            }

            std::lock_guard<std::mutex> lock(mountMutex_);
            for (auto& m : mounts_) {
                if (m.engine && m.engine->IsOpen()) {
                    XfsScrubReport rep{};
                    m.engine->CheckAndScrub(rep);
                }
            }
        }
    }

    std::atomic<bool> running_{false};
    std::thread ipcThread_;
    std::thread scrubThread_;
    mutable std::mutex mountMutex_;
    std::mutex stopCvMutex_;
    std::condition_variable stopCv_;
    std::vector<MountedVolumeEntry> mounts_;
#ifdef _WIN32
    HANDLE stopEvent_{nullptr};
#endif
};

} // namespace titanxfs

namespace {
std::atomic<bool> g_ConsoleStop{false};

void ConsoleSigHandler(int) {
    g_ConsoleStop.store(true, std::memory_order_relaxed);
}

#ifdef _WIN32
BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
        g_ConsoleStop.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}
#endif

void PrintUsage() {
    std::cout << "TitanXFS Enterprise Linux Filesystem Service Daemon v1.0.0\n";
    std::cout << "Usage: titanxfs_svc [install | uninstall | run | --help]\n";
}
} // namespace

#ifdef _WIN32
SERVICE_STATUS        g_ServiceStatus{};
SERVICE_STATUS_HANDLE g_StatusHandle{nullptr};

VOID WINAPI ServiceCtrlHandler(DWORD request) {
    switch (request) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            g_ServiceStatus.dwCurrentState = SERVICE_STOP_PENDING;
            SetServiceStatus(g_StatusHandle, &g_ServiceStatus);
            titanxfs::TitanXfsDaemon::Get().Stop();
            g_ServiceStatus.dwCurrentState = SERVICE_STOPPED;
            SetServiceStatus(g_StatusHandle, &g_ServiceStatus);
            break;
        default:
            break;
    }
}

VOID WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_StatusHandle = RegisterServiceCtrlHandlerW(L"TitanXFS", ServiceCtrlHandler);
    if (!g_StatusHandle) return;

    g_ServiceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ServiceStatus.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

    titanxfs::TitanXfsDaemon::Get().Start();

    g_ServiceStatus.dwCurrentState = SERVICE_RUNNING;
    g_ServiceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

    while (g_ServiceStatus.dwCurrentState == SERVICE_RUNNING) {
        Sleep(500);
    }
}
#endif

int main(int argc, char* argv[]) {
    if (argc > 1) {
        std::string cmd = argv[1];
        if (cmd == "--help" || cmd == "-h" || cmd == "/?" || cmd == "help") {
            PrintUsage();
            return 0;
        }
#ifdef _WIN32
        if (cmd == "install" || cmd == "--install") {
            wchar_t szPath[MAX_PATH];
            GetModuleFileNameW(nullptr, szPath, MAX_PATH);
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
            if (!scm) {
                std::cerr << "[-] Failed to open SCM. Run as Administrator.\n";
                return 1;
            }
            SC_HANDLE svc = CreateServiceW(
                scm, L"TitanXFS", L"TitanXFS Enterprise Linux Filesystem Service",
                SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                szPath, nullptr, nullptr, nullptr, nullptr, nullptr
            );
            if (svc) {
                std::cout << "[+] TitanXFS Service registered successfully.\n";
                CloseServiceHandle(svc);
            } else {
                std::cerr << "[-] Failed to create service: " << GetLastError() << "\n";
            }
            CloseServiceHandle(scm);
            return 0;
        } else if (cmd == "uninstall" || cmd == "--uninstall") {
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
            if (!scm) return 1;
            SC_HANDLE svc = OpenServiceW(scm, L"TitanXFS", DELETE);
            if (svc) {
                DeleteService(svc);
                CloseServiceHandle(svc);
                std::cout << "[+] TitanXFS Service uninstalled.\n";
            }
            CloseServiceHandle(scm);
            return 0;
        }
#endif
        if (cmd == "run" || cmd == "--run") {
#ifdef _WIN32
            SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
#endif
            std::signal(SIGINT, ConsoleSigHandler);
            std::signal(SIGTERM, ConsoleSigHandler);
            titanxfs::TitanXfsDaemon::Get().Start();
            std::cout << "[+] Press Ctrl+C to terminate debug daemon...\n";
            while (!g_ConsoleStop.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            titanxfs::TitanXfsDaemon::Get().Stop();
            return 0;
        }
    }

#ifdef _WIN32
    SERVICE_TABLE_ENTRYW ServiceTable[] = {
        {const_cast<LPWSTR>(L"TitanXFS"), ServiceMain},
        {nullptr, nullptr}
    };
    if (!StartServiceCtrlDispatcherW(ServiceTable)) {
        PrintUsage();
    }
#else
    std::signal(SIGINT, ConsoleSigHandler);
    std::signal(SIGTERM, ConsoleSigHandler);
    std::cout << "Starting TitanXFS daemon in console mode...\n";
    titanxfs::TitanXfsDaemon::Get().Start();
    while (!g_ConsoleStop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    titanxfs::TitanXfsDaemon::Get().Stop();
#endif
    return 0;
}
