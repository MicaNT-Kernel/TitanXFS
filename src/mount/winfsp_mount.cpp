#include "titanxfs/xfs_engine.hpp"

#ifdef _WIN32
#include "titanxfs/winfsp_bridge.hpp"
#include <csignal>
#include <atomic>
#include <iostream>
#include <thread>
#include <chrono>

using namespace titanxfs;

namespace {
std::atomic<bool> g_StopRequested{false};

void SigHandler(int) {
    // Async-signal-safe: only set atomic flag; main thread unmounts cleanly
    g_StopRequested.store(true, std::memory_order_relaxed);
}

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_StopRequested.store(true, std::memory_order_release);
            return TRUE;
        default:
            return FALSE;
    }
}

void PrintUsage() {
    std::cout << "========================================================================\n";
    std::cout << "    TitanXFS Filesystem Mount Driver (WinFsp Userland Bridge)           \n";
    std::cout << "========================================================================\n\n";
    std::cout << "Usage: titanxfs_mount <device_or_image_path> <drive_letter:> [options]\n\n";
    std::cout << "Options:\n";
    std::cout << "  --label <name>         Set volume label (default: XFS Volume or disk label)\n";
    std::cout << "  --readonly             Mount volume in read-only mode\n";
    std::cout << "  --help                 Display this help message\n\n";
    std::cout << "Examples:\n";
    std::cout << "  titanxfs_mount rhel_backup.img X:\n";
    std::cout << "  titanxfs_mount \\\\.\\PhysicalDrive3 M: --label BigData\n\n";
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        PrintUsage();
        return 0;
    }

    std::string firstArg = argv[1];
    if (firstArg == "--help" || firstArg == "-h" || firstArg == "/?" || argc < 3) {
        PrintUsage();
        return 0;
    }

    std::string devicePath = argv[1];
    std::string driveLetter = argv[2];
    std::wstring volumeLabel;
    bool labelSpecified = false;
    bool readOnly = true;

    for (int i = 3; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--readonly") {
            readOnly = true;
        } else if (arg == "--label" && i + 1 < argc) {
            volumeLabel = Utf8ToWide(argv[++i]);
            labelSpecified = true;
        }
    }

    if (driveLetter.size() == 1) {
        driveLetter += ":";
    } else if (driveLetter.size() > 2 && driveLetter[1] == ':') {
        driveLetter = driveLetter.substr(0, 2);
    }

    auto& fsp = WinFspApi::Get();
    if (!fsp.isAvailable()) {
        std::cerr << "[-] Error: WinFsp dynamic library (winfsp-x64.dll) was not found on this system.\n";
        std::cerr << "    Please install WinFsp (https://winfsp.dev) to mount filesystems.\n";
        return 1;
    }

    auto engine = std::make_shared<XfsEngine>();
    if (!engine->Open(devicePath, readOnly)) {
        std::cerr << "[-] Error: Failed to open XFS volume at " << devicePath << "\n";
        return 1;
    }

    if (!labelSpecified) {
        std::string diskLabel = engine->VolumeLabel();
        if (!diskLabel.empty()) {
            volumeLabel = Utf8ToWide(diskLabel);
        } else {
            volumeLabel = L"XFS Volume";
        }
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    std::signal(SIGINT, SigHandler);
    std::signal(SIGTERM, SigHandler);

    WinFspMountSession session;
    if (!session.mount(engine, driveLetter, volumeLabel, readOnly)) {
        std::cerr << "[-] Error: Failed to mount XFS volume to " << driveLetter << "\n";
        return 1;
    }

    std::cout << "[+] Press Ctrl+C to unmount and exit.\n";
    while (!g_StopRequested.load(std::memory_order_acquire) && session.IsMounted()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "\n[TitanXFS Mount] Stop signal received. Unmounting volume cleanly...\n";
    session.unmount();
    engine->Close();
    return 0;
}
#else
int main() {
    std::cout << "TitanXFS WinFsp mounting is supported on Windows NT only.\n";
    return 1;
}
#endif
