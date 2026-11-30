#include "titanxfs/xfs_engine.hpp"
#include <iostream>
#include <iomanip>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <vector>

namespace fs = std::filesystem;

namespace {

void PrintTree(titanxfs::XfsEngine& engine, uint64_t dirIno, const std::string& prefix, int depth) {
    if (depth > 32) return;
    std::vector<titanxfs::XfsDirEntryInfo> entries;
    if (!engine.ReadDirectory(dirIno, entries)) {
        std::cout << prefix << "<failed to read dir ino " << dirIno << ">\n";
        return;
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.name < b.name; });

    for (const auto& e : entries) {
        if (e.name == "." || e.name == "..") continue;
        titanxfs::XfsDinode di{};
        std::vector<uint8_t> fork;
        bool isDir = (e.fileType == titanxfs::XFS_DIR3_FT_DIR);
        uint64_t size = 0;
        if (engine.ReadInode(e.inodeNumber, di, fork)) {
            const uint16_t type = titanxfs::Be16ToCpu(di.di_mode) & titanxfs::XFS_S_IFMT;
            isDir = (type == titanxfs::XFS_S_IFDIR);
            size = titanxfs::Be64ToCpu(di.di_size);
        }
        std::cout << prefix << (isDir ? "[DIR]  " : "[FILE] ") << e.name
                  << " (ino=" << e.inodeNumber << ", size=" << size << ")\n";
        if (isDir) {
            PrintTree(engine, e.inodeNumber, prefix + "  ", depth + 1);
        }
    }
}

bool VerifyHostDirectory(titanxfs::XfsEngine& engine, const fs::path& hostRoot,
                         uint32_t& outFilesVerified, uint32_t& outDirsVerified,
                         uint32_t& outMismatches) {
    outFilesVerified = 0;
    outDirsVerified = 0;
    outMismatches = 0;

    if (!fs::exists(hostRoot) || !fs::is_directory(hostRoot)) {
        std::cerr << "[-] Verify root is not a valid directory: " << hostRoot.string() << "\n";
        return false;
    }

    for (const auto& entry : fs::recursive_directory_iterator(hostRoot)) {
        const fs::path rel = fs::relative(entry.path(), hostRoot);
        const std::string volPath = "/" + rel.generic_string();

        if (entry.is_directory()) {
            titanxfs::XfsStat st{};
            if (!engine.Volume().stat(volPath, st) || !st.isDirectory()) {
                std::cerr << "[-] MISSING/INVALID DIR in XFS image: " << volPath << "\n";
                outMismatches++;
                continue;
            }
            outDirsVerified++;
        } else if (entry.is_regular_file()) {
            std::ifstream f(entry.path(), std::ios::binary);
            if (!f) {
                std::cerr << "[-] Failed to read host file: " << entry.path().string() << "\n";
                outMismatches++;
                continue;
            }
            const std::vector<uint8_t> expected((std::istreambuf_iterator<char>(f)),
                                                std::istreambuf_iterator<char>());

            std::vector<uint8_t> actual;
            if (!engine.Volume().readFile(volPath, actual)) {
                std::cerr << "[-] FAILED TO READ file from XFS image: " << volPath << "\n";
                outMismatches++;
                continue;
            }
            if (actual != expected) {
                std::cerr << "[-] CONTENT MISMATCH on " << volPath
                          << " (expected " << expected.size()
                          << " B, got " << actual.size() << " B)\n";
                outMismatches++;
                continue;
            }
            outFilesVerified++;
        }
    }
    return outMismatches == 0;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cout << "TitanXFS Integrity & Bit-Rot Scrubber v1.0.0\n";
        std::cout << "Usage: titanxfs_check <disk_image_or_drive_letter> [--repair] [--tree] [--verify-dir <host_dir>] [--cat <vol_path>]\n";
        return 1;
    }

    std::string path = argv[1];
    bool doRepair = false;
    bool showTree = false;
    std::string verifyDir;
    std::string catPath;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--repair") {
            doRepair = true;
        } else if (arg == "--tree") {
            showTree = true;
        } else if (arg == "--verify-dir" && i + 1 < argc) {
            verifyDir = argv[++i];
        } else if (arg == "--cat" && i + 1 < argc) {
            catPath = argv[++i];
        }
    }

    titanxfs::XfsEngine engine;
    if (!engine.Open(path, !doRepair)) {
        std::cerr << "[-] Error: Failed to open XFS filesystem at: " << path << "\n";
        return 1;
    }

    if (!catPath.empty()) {
        std::vector<uint8_t> data;
        if (!engine.Volume().readFile(catPath, data)) {
            std::cerr << "[-] Error: Failed to read file: " << catPath << "\n";
            return 1;
        }
        if (!data.empty()) {
            std::cout.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        return 0;
    }

    std::cout << "=================================================\n";
    std::cout << "            TitanXFS Volume Inspection           \n";
    std::cout << "=================================================\n";
    std::cout << "Volume Path:        " << path << "\n";
    std::cout << "Volume Label:       " << engine.VolumeLabel() << "\n";
    std::cout << "Filesystem Magic:   0x" << std::hex << titanxfs::Be32ToCpu(engine.SuperBlock().sb_magicnum) << std::dec << "\n";
    std::cout << "Block Size:         " << engine.BlockSize() << " bytes\n";
    std::cout << "Total Blocks:       " << engine.TotalBlocks() << "\n";
    std::cout << "Free Blocks:        " << titanxfs::Be64ToCpu(engine.SuperBlock().sb_fdblocks) << "\n";
    std::cout << "Allocation Groups:  " << engine.AgCount() << "\n";
    std::cout << "AG Size (Blocks):   " << engine.AgBlocks() << "\n";
    std::cout << "Root Inode:         " << engine.RootInode() << "\n";
    std::cout << "Inode Size:         " << engine.InodeSize() << " bytes\n";
    if (engine.RecoveredFromBackupSuperblock()) {
        std::cout << "[!] WARNING: Primary AG 0 superblock corrupt; mounted via backup AG superblock.\n";
    }

    if (showTree) {
        std::cout << "\n--- Directory Tree (/) ---\n";
        PrintTree(engine, engine.RootInode(), "  ", 0);
    }

    if (!verifyDir.empty()) {
        std::cout << "\n--- Byte-for-Byte Verification Against Host Directory ---\n";
        uint32_t filesOk = 0, dirsOk = 0, mismatches = 0;
        bool verifyOk = VerifyHostDirectory(engine, fs::path(verifyDir), filesOk, dirsOk, mismatches);
        std::cout << "Verified Dirs:      " << dirsOk << "\n";
        std::cout << "Verified Files:     " << filesOk << "\n";
        std::cout << "Mismatches:         " << mismatches << "\n";
        if (!verifyOk) {
            std::cerr << "[-] STATUS: BYTE-FOR-BYTE VERIFICATION FAILED!\n";
            return 3;
        }
    }

    std::cout << "\n--- Performing Integrity & Bit-Rot Scrub ---\n";
    titanxfs::XfsScrubReport report{};
    bool ok = doRepair ? engine.Repair(report) : engine.CheckAndScrub(report);
    if (!ok) {
        std::cerr << "[-] Error: Scrubber encountered an unrecoverable failure!\n";
        return 1;
    }

    std::cout << "Blocks Scanned:     " << report.scannedBlocks << "\n";
    std::cout << "Inodes Scanned:     " << report.scannedInodes << "\n";
    std::cout << "Errors Detected:    " << report.errorsDetected << "\n";
    if (report.repairedCount > 0) {
        std::cout << "Repairs Applied:    " << report.repairedCount << "\n";
    }
    for (const auto& msg : report.messages) {
        std::cout << "  [!] " << msg << "\n";
    }

    if (report.isClean && report.errorsDetected == 0) {
        std::cout << "[+] STATUS: VOLUME IS HEALTHY AND CONSISTENT\n";
        return 0;
    } else {
        std::cout << "[-] STATUS: CORRUPTION OR INCONSISTENCIES DETECTED!\n";
        return 2;
    }
}
