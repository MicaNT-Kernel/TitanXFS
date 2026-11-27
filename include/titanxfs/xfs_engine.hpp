#pragma once

#include "titanxfs/xfs_types.hpp"
#include "titanxfs/crc32c.hpp"

#include <string>
#include <vector>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <limits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

namespace titanxfs {

class XfsEngine {
public:
    XfsEngine() = default;
    ~XfsEngine() { Close(); }

    XfsEngine(const XfsEngine&) = delete;
    XfsEngine& operator=(const XfsEngine&) = delete;

    bool Open(const std::string& path, bool readOnly = true) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
        path_ = path;
        readOnly_ = readOnly;
        ioSectorSize_ = 512;
        isRawDevice_ = false;
        totalBytes_ = 0;

#ifdef _WIN32
        DWORD access = GENERIC_READ;
        if (!readOnly) access |= GENERIC_WRITE;
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;

        hFile_ = CreateFileA(
            path.c_str(),
            access,
            share,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
            nullptr
        );

        if (hFile_ == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER liSize{};
        bool gotSize = (GetFileSizeEx(hFile_, &liSize) != FALSE);
        if (gotSize && liSize.QuadPart >= 0) {
            totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
        } else {
            GET_LENGTH_INFORMATION lenInfo{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                                &lenInfo, sizeof(lenInfo), &bytesReturned, nullptr) &&
                lenInfo.Length.QuadPart >= 0) {
                totalBytes_ = static_cast<uint64_t>(lenInfo.Length.QuadPart);
            }
        }

        if (!gotSize || path.rfind("\\\\.\\", 0) == 0 || path.rfind("\\\\?\\", 0) == 0) {
            isRawDevice_ = true;
            DISK_GEOMETRY geom{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
                                &geom, sizeof(geom), &bytesReturned, nullptr)) {
                uint32_t bps = geom.BytesPerSector;
                if (bps >= 512 && bps <= 65536 && (bps & (bps - 1)) == 0) {
                    ioSectorSize_ = bps;
                }
            }
        }
#else
        auto mode = std::ios::binary | std::ios::in;
        if (!readOnly) mode |= std::ios::out;
        fileStream_.open(path, mode);
        if (!fileStream_.is_open()) return false;

        fileStream_.seekg(0, std::ios::end);
        auto endPos = fileStream_.tellg();
        if (endPos > 0) totalBytes_ = static_cast<uint64_t>(endPos);
        fileStream_.seekg(0, std::ios::beg);
#endif

        if (!LoadSuperBlockLocked()) {
            CloseLocked();
            return false;
        }
        return true;
    }

    void Close() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
    }

    [[nodiscard]] bool IsOpen() const noexcept { return isOpen_; }
    [[nodiscard]] bool IsReadOnly() const noexcept { return readOnly_; }
    [[nodiscard]] uint32_t BlockSize() const noexcept { return blockSize_; }
    [[nodiscard]] uint16_t SectorSize() const noexcept { return sectSize_; }
    [[nodiscard]] uint64_t TotalBlocks() const noexcept { return totalBlocks_; }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] const std::string& VolumeLabel() const noexcept { return label_; }
    [[nodiscard]] const XfsSuperBlock& SuperBlock() const noexcept { return sb_; }
    [[nodiscard]] uint64_t RootInode() const noexcept { return rootIno_; }
    [[nodiscard]] uint32_t AgCount() const noexcept { return agCount_; }
    [[nodiscard]] uint32_t AgBlocks() const noexcept { return agBlocks_; }
    [[nodiscard]] uint16_t InodeSize() const noexcept { return inodeSize_; }

    [[nodiscard]] bool HasFtype() const noexcept {
        uint16_t ver = Be16ToCpu(sb_.sb_versionnum);
        if ((ver & 0x000FU) >= 5) {
            return (Be32ToCpu(sb_.sb_features_incompat) & XFS_SB_FEAT_INCOMPAT_FTYPE) != 0;
        }
        return (Be32ToCpu(sb_.sb_features2) & XFS_SB_VERSION2_FTYPE) != 0;
    }

    bool FsBlockToLinear(uint64_t fsbno, uint64_t& outLinearBlock) const noexcept {
        uint8_t agblklog = sb_.sb_agblklog;
        if (agblklog == 0 || agblklog >= 32) return false;
        uint64_t agno = fsbno >> agblklog;
        uint64_t agbno = fsbno & ((1ULL << agblklog) - 1ULL);
        if (agno >= agCount_ || agbno >= agBlocks_) return false;
        uint64_t linear = agno * static_cast<uint64_t>(agBlocks_) + agbno;
        if (linear >= totalBlocks_) return false;
        outLinearBlock = linear;
        return true;
    }

    bool ReadBytes(uint64_t offset, size_t size, void* outBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadBytesLocked(offset, size, outBuf);
    }

    bool WriteBytes(uint64_t offset, size_t size, const void* inBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return WriteBytesLocked(offset, size, inBuf);
    }

    bool InodeToOffset(uint64_t ino, uint64_t& outByteOffset) const noexcept {
        if (ino == 0) return false;
        uint8_t inopblog = sb_.sb_inopblog;
        uint8_t agblklog = sb_.sb_agblklog;
        if (agblklog == 0 || agblklog >= 32 || inopblog >= 16 || (agblklog + inopblog) >= 64) {
            return false;
        }

        uint64_t agno = ino >> (agblklog + inopblog);
        uint64_t agbno = (ino >> inopblog) & ((1ULL << agblklog) - 1ULL);
        uint64_t inoInBlock = ino & ((1ULL << inopblog) - 1ULL);

        if (agno >= agCount_ || agbno >= agBlocks_) {
            return false;
        }

        uint64_t offsetInBlock = inoInBlock * static_cast<uint64_t>(inodeSize_);
        if (offsetInBlock + inodeSize_ > blockSize_) {
            return false;
        }

        uint64_t physicalBlock = (agno * static_cast<uint64_t>(agBlocks_)) + agbno;
        if (physicalBlock >= totalBlocks_) {
            return false;
        }

        outByteOffset = (physicalBlock * static_cast<uint64_t>(blockSize_)) + offsetInBlock;
        return true;
    }

    bool ReadInode(uint64_t ino, XfsDinode& outDinode, std::vector<uint8_t>& outFork) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadInodeLocked(ino, outDinode, outFork);
    }

    bool ResolveExtents(const XfsDinode& inode, const std::vector<uint8_t>& fork, std::vector<XfsExtentInfo>& outExtents) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolveExtentsLocked(inode, fork, outExtents);
    }

    bool ReadFileData(const XfsDinode& inode, const std::vector<uint8_t>& fork, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadFileDataLocked(inode, fork, fileOffset, size, outData);
    }

    bool ReadDirectory(uint64_t dirIno, std::vector<XfsDirEntryInfo>& outEntries) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadDirectoryLocked(dirIno, outEntries);
    }

    bool ResolvePath(const std::string& path, uint64_t& outIno) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolvePathLocked(path, outIno);
    }

    bool CheckAndScrub(XfsScrubReport& report) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CheckAndScrubLocked(report);
    }

    static bool FormatVolume(const std::string& path, uint64_t sizeBytes, const std::string& label = "XFS Volume") {
        constexpr uint32_t BLK_SIZE = 4096;
        constexpr uint32_t SECT_SIZE = 512;
        constexpr uint16_t INO_SIZE = 512; // Standard XFS v5 inode size

        if (sizeBytes < 16ULL * 1024 * 1024) { // Minimum 16 MB
            sizeBytes = 16ULL * 1024 * 1024;
        }

        uint64_t totalBlocks = sizeBytes / BLK_SIZE;
        uint32_t agBlocks = static_cast<uint32_t>(std::min<uint64_t>(totalBlocks, 0x10000000ULL));
        uint32_t agCount = static_cast<uint32_t>((totalBlocks + agBlocks - 1) / agBlocks);
        if (agCount == 0) agCount = 1;

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;

        std::vector<uint8_t> zeroBlock(BLK_SIZE, 0);

        // Calculate geometry logs
        uint8_t blocklog = 12; // 1 << 12 = 4096
        uint8_t sectlog = 9;   // 1 << 9 = 512
        uint8_t inodelog = 9;  // 1 << 9 = 512
        uint8_t inopblog = blocklog - inodelog; // 12 - 9 = 3 (8 inodes per block)
        uint8_t agblklog = 1;
        while ((1ULL << agblklog) < agBlocks && agblklog < 31) ++agblklog;

        // Inode chunk: 64 inodes = 8 blocks (blocks 16 through 23)
        uint32_t rootInoChunkBlock = 16;
        uint64_t rootInoNum = (static_cast<uint64_t>(rootInoChunkBlock) << inopblog); // Inode 128

        uint64_t usedBlocks = 24; // Blocks 0..23 allocated
        uint64_t freeBlocks = (totalBlocks > usedBlocks) ? (totalBlocks - usedBlocks) : 0;
        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));

        // Block 0: Superblock (Sector 0) + AGF (Sector 1) + AGI (Sector 2) + AGFL (Sector 3)
        std::vector<uint8_t> block0(BLK_SIZE, 0);

        XfsSuperBlock sb{};
        sb.sb_magicnum = CpuToBe32(XFS_SB_MAGIC);
        sb.sb_blocksize = CpuToBe32(BLK_SIZE);
        sb.sb_dblocks = CpuToBe64(totalBlocks);
        sb.sb_rblocks = 0;
        sb.sb_rextents = 0;

        for (int i = 0; i < 16; ++i) {
            sb.sb_uuid[i] = static_cast<uint8_t>((std::rand() ^ (sizeBytes >> (i * 2))) & 0xFF);
        }
        sb.sb_uuid[6] = (sb.sb_uuid[6] & 0x0F) | 0x40; // UUID v4
        sb.sb_uuid[8] = (sb.sb_uuid[8] & 0x3F) | 0x80;

        sb.sb_logstart = CpuToBe64(4); // Internal log at block 4
        sb.sb_rootino = CpuToBe64(rootInoNum);
        sb.sb_agblocks = CpuToBe32(agBlocks);
        sb.sb_agcount = CpuToBe32(agCount);
        sb.sb_rbmblocks = 0;
        sb.sb_logblocks = CpuToBe32(8); // 8 log blocks (4..11)
        sb.sb_versionnum = CpuToBe16(0xb4a5); // XFS v5
        sb.sb_sectsize = CpuToBe16(SECT_SIZE);
        sb.sb_inodesize = CpuToBe16(INO_SIZE);
        sb.sb_inopblock = CpuToBe16(static_cast<uint16_t>(BLK_SIZE / INO_SIZE));

        std::strncpy(sb.sb_fname, label.c_str(), sizeof(sb.sb_fname));
        sb.sb_blocklog = blocklog;
        sb.sb_sectlog = sectlog;
        sb.sb_inodelog = inodelog;
        sb.sb_inopblog = inopblog;
        sb.sb_agblklog = agblklog;
        sb.sb_imax_pct = 25;
        sb.sb_icount = CpuToBe64(64); // 64 inodes in first chunk
        sb.sb_ifree = CpuToBe64(63);  // 63 free, 1 used (root)
        sb.sb_fdblocks = CpuToBe64(freeBlocks);
        sb.sb_features2 = CpuToBe32(0x0000018a); // ATTR2 | PROJID32 | CRC | LAZYSBCOUNT
        sb.sb_bad_features2 = CpuToBe32(0x0000018a);
        sb.sb_features_compat = 0;
        sb.sb_features_ro_compat = CpuToBe32(0x00000001); // FINOBT
        sb.sb_features_incompat = CpuToBe32(XFS_SB_FEAT_INCOMPAT_FTYPE);
        sb.sb_spino_align = CpuToBe32(static_cast<uint32_t>(64 / (BLK_SIZE / INO_SIZE)));

        std::memcpy(block0.data(), &sb, sizeof(sb));

        // Calculate Castagnoli CRC32C over sectsize (512 bytes) with sb_crc zeroed, stored Big-Endian
        uint32_t calcCrc = Crc32c::Calculate(std::span<const uint8_t>(block0.data(), SECT_SIZE));
        sb.sb_crc = CpuToBe32(calcCrc);
        std::memcpy(block0.data() + 0xE0, &sb.sb_crc, 4);

        // 2. AGF (Sector 1: byte offset 1 * SECT_SIZE)
        XfsAgf agf{};
        agf.agf_magicnum = CpuToBe32(XFS_AGF_MAGIC);
        agf.agf_versionnum = CpuToBe32(1);
        agf.agf_seqno = 0;
        agf.agf_length = CpuToBe32(agBlocks);
        agf.agf_roots[0] = CpuToBe32(1);
        agf.agf_roots[1] = CpuToBe32(2);
        agf.agf_levels[0] = CpuToBe32(1);
        agf.agf_levels[1] = CpuToBe32(1);
        agf.agf_freeblks = CpuToBe32(static_cast<uint32_t>(freeBlocks));
        agf.agf_longest = CpuToBe32(static_cast<uint32_t>(freeBlocks));
        agf.agf_btreeblks = CpuToBe32(2);
        std::memcpy(agf.agf_uuid, sb.sb_uuid, 16);
        std::memcpy(block0.data() + SECT_SIZE, &agf, sizeof(agf));

        // 3. AGI (Sector 2: byte offset 2 * SECT_SIZE)
        XfsAgi agi{};
        agi.agi_magicnum = CpuToBe32(XFS_AGI_MAGIC);
        agi.agi_versionnum = CpuToBe32(1);
        agi.agi_seqno = 0;
        agi.agi_length = CpuToBe32(agBlocks);
        agi.agi_count = CpuToBe32(64);
        agi.agi_root = CpuToBe32(3);
        agi.agi_level = CpuToBe32(1);
        agi.agi_freecount = CpuToBe32(63);
        agi.agi_newino = CpuToBe32(0);
        agi.agi_dirino = 0;
        std::memcpy(agi.agi_uuid, sb.sb_uuid, 16);
        std::memcpy(block0.data() + 2 * SECT_SIZE, &agi, sizeof(agi));

        // 4. AGFL (Sector 3: byte offset 3 * SECT_SIZE)
        uint32_t agflMagic = CpuToBe32(XFS_AGFL_MAGIC);
        std::memcpy(block0.data() + 3 * SECT_SIZE, &agflMagic, 4);

        // Pre-allocate full file size
        if (totalBlocks > 0) {
            out.seekp(static_cast<std::streamoff>((totalBlocks - 1) * BLK_SIZE), std::ios::beg);
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
        }

        // Write AG 0 header block
        out.seekp(0, std::ios::beg);
        out.write(reinterpret_cast<const char*>(block0.data()), BLK_SIZE);

        // Write secondary AG headers if agCount > 1
        for (uint32_t ag = 1; ag < agCount; ++ag) {
            uint64_t agBase = static_cast<uint64_t>(ag) * agBlocks * BLK_SIZE;
            uint32_t thisAgBlocks = static_cast<uint32_t>(
                std::min<uint64_t>(agBlocks, totalBlocks - static_cast<uint64_t>(ag) * agBlocks));
            std::vector<uint8_t> secBlock(BLK_SIZE, 0);
            std::memcpy(secBlock.data(), block0.data(), SECT_SIZE);
            agf.agf_seqno = CpuToBe32(ag);
            agf.agf_length = CpuToBe32(thisAgBlocks);
            std::memcpy(secBlock.data() + SECT_SIZE, &agf, sizeof(agf));
            agi.agi_seqno = CpuToBe32(ag);
            agi.agi_length = CpuToBe32(thisAgBlocks);
            agi.agi_count = 0;
            agi.agi_freecount = 0;
            std::memcpy(secBlock.data() + 2 * SECT_SIZE, &agi, sizeof(agi));
            std::memcpy(secBlock.data() + 3 * SECT_SIZE, &agflMagic, 4);
            out.seekp(static_cast<std::streamoff>(agBase), std::ios::beg);
            out.write(reinterpret_cast<const char*>(secBlock.data()), BLK_SIZE);
        }

        // Block 16: Root Inode (Inode 128)
        std::vector<uint8_t> inoBlock(BLK_SIZE, 0);
        XfsDinode rootDinode{};
        rootDinode.di_magic = CpuToBe16(XFS_DINODE_MAGIC);
        rootDinode.di_mode = CpuToBe16(XFS_S_IFDIR | 0755);
        rootDinode.di_version = 3; // XFS v5
        rootDinode.di_format = XFS_DINODE_FMT_LOCAL; // Shortform dir
        rootDinode.di_nlink = CpuToBe32(2);
        rootDinode.di_atime_sec = CpuToBe32(nowSec);
        rootDinode.di_mtime_sec = CpuToBe32(nowSec);
        rootDinode.di_ctime_sec = CpuToBe32(nowSec);
        rootDinode.di_crtime_sec = CpuToBe32(nowSec);
        rootDinode.di_size = CpuToBe64(sizeof(XfsDir2SfHdr));
        rootDinode.di_ino = CpuToBe64(rootInoNum);
        std::memcpy(rootDinode.di_uuid, sb.sb_uuid, 16);

        // Shortform directory header in data fork (offset 0xB0 = 176)
        XfsDir2SfHdr sfHdr{};
        sfHdr.count = 0;
        sfHdr.i8count = 0;
        uint32_t pIno32 = CpuToBe32(static_cast<uint32_t>(rootInoNum));
        std::memcpy(sfHdr.parent, &pIno32, 4);

        std::memcpy(inoBlock.data(), &rootDinode, sizeof(rootDinode));
        std::memcpy(inoBlock.data() + sizeof(XfsDinode), &sfHdr, sizeof(sfHdr));
        out.seekp(static_cast<std::streamoff>(static_cast<uint64_t>(rootInoChunkBlock) * BLK_SIZE), std::ios::beg);
        out.write(reinterpret_cast<const char*>(inoBlock.data()), BLK_SIZE);

        out.flush();
        return out.good();
    }

private:
    static constexpr uint32_t MAX_AG_COUNT       = 1048576U;
    static constexpr uint32_t MAX_SCRUB_AGS      = 65536U;
    static constexpr uint16_t MAX_BTREE_LEVEL    = 8U;
    static constexpr size_t   MAX_EXTENTS_COUNT  = 1048576U;
    static constexpr uint64_t MAX_DIR_READ_SIZE  = 16ULL * 1024 * 1024;
    static constexpr uint64_t XFS_DIR2_LEAF_OFFSET = 32ULL * 1024 * 1024 * 1024;

    void CloseLocked() {
#ifdef _WIN32
        if (hFile_ != INVALID_HANDLE_VALUE && hFile_ != nullptr) {
            CloseHandle(hFile_);
            hFile_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fileStream_.is_open()) {
            fileStream_.close();
        }
#endif
        isOpen_ = false;
        isRawDevice_ = false;
    }

#ifdef _WIN32
    bool ReadFileOverlappedExact(uint64_t offset, size_t size, void* outBuf) {
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t totalRead = 0;
        while (totalRead < size) {
            uint64_t curOff = offset + totalRead;
            DWORD toRead = static_cast<DWORD>(std::min<size_t>(size - totalRead, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD bytesRead = 0;
            if (!ReadFile(hFile_, dst + totalRead, toRead, &bytesRead, &ov) || bytesRead == 0) {
                return false;
            }
            totalRead += bytesRead;
        }
        return true;
    }

    bool ReadBytesSectorAlignedLocked(uint64_t offset, size_t size, void* outBuf) {
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
        std::vector<uint8_t> bounce;

        while (done < size) {
            uint64_t curOff = offset + done;
            uint64_t alignedStart = (curOff / sec) * sec;
            size_t headPad = static_cast<size_t>(curOff - alignedStart);
            size_t maxPayload = (MAX_BOUNCE > headPad) ? (MAX_BOUNCE - headPad) : static_cast<size_t>(sec);
            size_t step = std::min<size_t>(size - done, maxPayload);
            uint64_t alignedLen = ((headPad + step + sec - 1) / sec) * sec;

            if (bounce.size() < alignedLen) {
                bounce.resize(static_cast<size_t>(alignedLen));
            }
            if (!ReadFileOverlappedExact(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            std::memcpy(dst + done, bounce.data() + headPad, step);
            done += step;
        }
        return true;
    }
#endif

    bool ReadBytesLocked(uint64_t offset, size_t size, void* outBuf) {
        if (!outBuf || size == 0) return true;

#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return ReadBytesSectorAlignedLocked(offset, size, outBuf);
        }
        if (ReadFileOverlappedExact(offset, size, outBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return ReadBytesSectorAlignedLocked(offset, size, outBuf);
        }
        return false;
#else
        if (!fileStream_.is_open()) return false;
        fileStream_.clear();
        fileStream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!fileStream_.good()) return false;
        fileStream_.read(reinterpret_cast<char*>(outBuf), static_cast<std::streamsize>(size));
        return fileStream_.gcount() == static_cast<std::streamsize>(size);
#endif
    }

    bool WriteBytesLocked(uint64_t offset, size_t size, const void* inBuf) {
        if (readOnly_ || !inBuf || size == 0) return false;

#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t totalWritten = 0;
        while (totalWritten < size) {
            uint64_t curOff = offset + totalWritten;
            DWORD toWrite = static_cast<DWORD>(std::min<size_t>(size - totalWritten, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD written = 0;
            if (!WriteFile(hFile_, src + totalWritten, toWrite, &written, &ov) || written == 0) {
                return false;
            }
            totalWritten += written;
        }
        return true;
#else
        if (!fileStream_.is_open()) return false;
        fileStream_.clear();
        fileStream_.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
        fileStream_.write(reinterpret_cast<const char*>(inBuf), static_cast<std::streamsize>(size));
        return fileStream_.good();
#endif
    }

    static bool IsPowerOfTwo(uint32_t v) noexcept {
        return v != 0 && (v & (v - 1)) == 0;
    }

    bool LoadSuperBlockLocked() {
        std::vector<uint8_t> sbBuffer(512, 0);
        if (!ReadBytesLocked(0, sbBuffer.size(), sbBuffer.data())) {
            return false;
        }

        std::memcpy(&sb_, sbBuffer.data(), sizeof(XfsSuperBlock));
        if (Be32ToCpu(sb_.sb_magicnum) != XFS_SB_MAGIC) {
            return false;
        }

        uint32_t blkSz = Be32ToCpu(sb_.sb_blocksize);
        if (!IsPowerOfTwo(blkSz) || blkSz < 512 || blkSz > 65536) {
            return false;
        }
        if (sb_.sb_blocklog > 16 || (1U << sb_.sb_blocklog) != blkSz) {
            return false;
        }
        blockSize_ = blkSz;

        uint16_t secSz = Be16ToCpu(sb_.sb_sectsize);
        if (!IsPowerOfTwo(secSz) || secSz < 512) {
            return false;
        }
        sectSize_ = secSz;

        uint16_t inoSz = Be16ToCpu(sb_.sb_inodesize);
        if (!IsPowerOfTwo(inoSz) || inoSz < 256 || inoSz > 2048 || inoSz > blockSize_) {
            return false;
        }
        inodeSize_ = inoSz;

        totalBlocks_ = Be64ToCpu(sb_.sb_dblocks);
        rootIno_ = Be64ToCpu(sb_.sb_rootino);
        agBlocks_ = Be32ToCpu(sb_.sb_agblocks);
        agCount_ = Be32ToCpu(sb_.sb_agcount);

        if (totalBlocks_ == 0 || agBlocks_ == 0 || agCount_ == 0 || agCount_ > MAX_AG_COUNT) {
            return false;
        }
        if (sb_.sb_agblklog == 0 || sb_.sb_agblklog >= 32 || (1ULL << sb_.sb_agblklog) < agBlocks_) {
            return false;
        }
        if (sb_.sb_inopblog >= 16 || (sb_.sb_agblklog + sb_.sb_inopblog) >= 64) {
            return false;
        }
        if ((1U << sb_.sb_inopblog) != (blockSize_ / inodeSize_)) {
            return false;
        }
        if (sb_.sb_dirblklog > 4) {
            return false;
        }

        if (totalBytes_ == 0) {
            totalBytes_ = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        }

        char labelBuf[13]{0};
        std::memcpy(labelBuf, sb_.sb_fname, 12);
        size_t len = 0;
        while (len < 12 && labelBuf[len] != '\0') ++len;
        while (len > 0 && (labelBuf[len - 1] == ' ' || labelBuf[len - 1] == '\0')) --len;
        label_ = std::string(labelBuf, len);
        if (label_.empty()) label_ = "XFS Volume";

        isOpen_ = true;
        return true;
    }

    bool ReadInodeLocked(uint64_t ino, XfsDinode& outDinode, std::vector<uint8_t>& outFork) {
        std::memset(&outDinode, 0, sizeof(XfsDinode));
        outFork.clear();
        if (!isOpen_) return false;

        uint64_t byteOffset = 0;
        if (!InodeToOffset(ino, byteOffset)) return false;

        std::vector<uint8_t> inodeRaw(inodeSize_, 0);
        if (!ReadBytesLocked(byteOffset, inodeSize_, inodeRaw.data())) {
            return false;
        }

        uint16_t rawMagic = 0;
        std::memcpy(&rawMagic, inodeRaw.data(), sizeof(rawMagic));
        if (Be16ToCpu(rawMagic) != XFS_DINODE_MAGIC) {
            return false;
        }

        uint8_t version = inodeRaw[4];
        size_t forkOffset = (version >= 3) ? sizeof(XfsDinode) : 100;
        if (forkOffset > inodeSize_) return false;

        std::memcpy(&outDinode, inodeRaw.data(), std::min<size_t>(forkOffset, sizeof(XfsDinode)));

        size_t maxDataForkLen = inodeSize_ - forkOffset;
        size_t dataForkLen = maxDataForkLen;
        if (outDinode.di_forkoff != 0) {
            size_t attrOff = static_cast<size_t>(outDinode.di_forkoff) * 8;
            if (attrOff > maxDataForkLen) {
                return false;
            }
            dataForkLen = attrOff;
        }

        if (dataForkLen > 0) {
            outFork.assign(inodeRaw.begin() + static_cast<ptrdiff_t>(forkOffset),
                           inodeRaw.begin() + static_cast<ptrdiff_t>(forkOffset + dataForkLen));
        }

        return true;
    }

    bool AppendUnpackedExtent(const XfsBmbtRec& rec, std::vector<XfsExtentInfo>& outExtents) const {
        if (outExtents.size() >= MAX_EXTENTS_COUNT) return false;
        uint64_t startoff = 0, startblock = 0, blockcount = 0;
        bool unwritten = false;
        rec.Unpack(startoff, startblock, blockcount, unwritten);
        if (blockcount == 0) return true;

        uint64_t linearStart = 0;
        if (!FsBlockToLinear(startblock, linearStart)) return false;

        // An XFS extent must not cross an AG boundary
        uint64_t agbno = startblock & ((1ULL << sb_.sb_agblklog) - 1ULL);
        if (agbno + blockcount > agBlocks_) return false;
        if (linearStart + blockcount > totalBlocks_) return false;

        XfsExtentInfo ext;
        ext.logicalBlock = startoff;
        ext.physicalBlock = linearStart;
        ext.blockCount = blockcount;
        ext.unwritten = unwritten;
        outExtents.push_back(ext);
        return true;
    }

    bool TraverseBmbtBlockLocked(uint64_t childFsbno, uint16_t expectedLevel, std::vector<XfsExtentInfo>& outExtents) {
        uint64_t linearBlk = 0;
        if (!FsBlockToLinear(childFsbno, linearBlk)) return false;

        std::vector<uint8_t> blkData(blockSize_, 0);
        if (!ReadBytesLocked(linearBlk * static_cast<uint64_t>(blockSize_), blockSize_, blkData.data())) {
            return false;
        }

        if (blkData.size() < sizeof(XfsBtreeLblockV4)) return false;
        uint32_t rawMagic = 0;
        std::memcpy(&rawMagic, blkData.data(), 4);
        uint32_t magic = Be32ToCpu(rawMagic);

        size_t hdrSize = 0;
        if (magic == XFS_BMAP_MAGIC) {
            hdrSize = sizeof(XfsBtreeLblockV4); // 24 bytes
        } else if (magic == XFS_BMAP_CRC_MAGIC) {
            hdrSize = sizeof(XfsBtreeLblockV5); // 72 bytes
        } else {
            return false;
        }

        if (blkData.size() < hdrSize) return false;

        uint16_t rawLevel = 0, rawNumrecs = 0;
        std::memcpy(&rawLevel, blkData.data() + 4, 2);
        std::memcpy(&rawNumrecs, blkData.data() + 6, 2);
        uint16_t level = Be16ToCpu(rawLevel);
        uint16_t numrecs = Be16ToCpu(rawNumrecs);

        // Enforce strict level decrement to guarantee cycle-freedom and bounded stack depth
        if (level != expectedLevel || level > MAX_BTREE_LEVEL) return false;

        if (level == 0) {
            size_t maxLeafRecs = (blockSize_ - hdrSize) / sizeof(XfsBmbtRec);
            if (numrecs > maxLeafRecs) return false;
            const auto* recs = reinterpret_cast<const XfsBmbtRec*>(blkData.data() + hdrSize);
            for (uint16_t i = 0; i < numrecs; ++i) {
                if (!AppendUnpackedExtent(recs[i], outExtents)) return false;
            }
            return true;
        } else {
            // Internal node: keys[maxNodeRecs] (8B each) followed by ptrs[maxNodeRecs] (8B each)
            size_t maxNodeRecs = (blockSize_ - hdrSize) / (sizeof(uint64_t) + sizeof(uint64_t));
            if (numrecs > maxNodeRecs) return false;
            size_t ptrsOffset = hdrSize + maxNodeRecs * sizeof(uint64_t);
            for (uint16_t i = 0; i < numrecs; ++i) {
                uint64_t rawPtr = 0;
                std::memcpy(&rawPtr, blkData.data() + ptrsOffset + static_cast<size_t>(i) * sizeof(uint64_t), sizeof(rawPtr));
                uint64_t ptrFsbno = Be64ToCpu(rawPtr);
                if (!TraverseBmbtBlockLocked(ptrFsbno, static_cast<uint16_t>(level - 1), outExtents)) {
                    return false;
                }
            }
            return true;
        }
    }

    bool ResolveExtentsLocked(const XfsDinode& inode, const std::vector<uint8_t>& fork, std::vector<XfsExtentInfo>& outExtents) {
        outExtents.clear();
        uint8_t fmt = inode.di_format;

        if (fmt == XFS_DINODE_FMT_EXTENTS) {
            uint32_t nextents = Be32ToCpu(inode.di_nextents);
            if (fork.size() / sizeof(XfsBmbtRec) < nextents) {
                return false;
            }
            const auto* recs = reinterpret_cast<const XfsBmbtRec*>(fork.data());
            for (uint32_t i = 0; i < nextents; ++i) {
                if (!AppendUnpackedExtent(recs[i], outExtents)) {
                    return false;
                }
            }
            return true;
        }

        if (fmt == XFS_DINODE_FMT_BTREE) {
            if (fork.size() < sizeof(XfsBmdrBlock)) return false;
            XfsBmdrBlock root{};
            std::memcpy(&root, fork.data(), sizeof(root));
            uint16_t level = Be16ToCpu(root.bb_level);
            uint16_t numrecs = Be16ToCpu(root.bb_numrecs);

            if (level == 0 || level > MAX_BTREE_LEVEL) return false;
            size_t maxRecs = (fork.size() - sizeof(XfsBmdrBlock)) / (sizeof(uint64_t) + sizeof(uint64_t));
            if (numrecs > maxRecs) return false;

            size_t ptrsOffset = sizeof(XfsBmdrBlock) + maxRecs * sizeof(uint64_t);
            for (uint16_t i = 0; i < numrecs; ++i) {
                uint64_t rawPtr = 0;
                std::memcpy(&rawPtr, fork.data() + ptrsOffset + static_cast<size_t>(i) * sizeof(uint64_t), sizeof(rawPtr));
                uint64_t childFsbno = Be64ToCpu(rawPtr);
                if (!TraverseBmbtBlockLocked(childFsbno, static_cast<uint16_t>(level - 1), outExtents)) {
                    return false;
                }
            }
            return true;
        }

        return false;
    }

    bool ReadFileDataLocked(const XfsDinode& inode, const std::vector<uint8_t>& fork, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        outData.clear();
        if (!isOpen_) return false;

        uint64_t fileSize = Be64ToCpu(inode.di_size);
        if (fileOffset >= fileSize) return true;

        size_t bytesToRead = static_cast<size_t>(std::min<uint64_t>(static_cast<uint64_t>(size), fileSize - fileOffset));
        outData.resize(bytesToRead);
        if (bytesToRead == 0) return true;

        if (inode.di_format == XFS_DINODE_FMT_LOCAL) {
            if (fileOffset <= fork.size() && bytesToRead <= fork.size() - fileOffset) {
                std::memcpy(outData.data(), fork.data() + fileOffset, bytesToRead);
                return true;
            }
            return false;
        }

        std::vector<XfsExtentInfo> extents;
        if (!ResolveExtentsLocked(inode, fork, extents)) {
            return false;
        }

        size_t bytesDone = 0;
        uint64_t curOffset = fileOffset;

        while (bytesDone < bytesToRead) {
            uint64_t logicalBlock = curOffset / blockSize_;
            uint32_t blockOffset = static_cast<uint32_t>(curOffset % blockSize_);
            uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(blockSize_ - blockOffset, bytesToRead - bytesDone));

            uint64_t physicalBlock = 0;
            bool found = false;
            bool unwritten = false;
            for (const auto& e : extents) {
                if (logicalBlock >= e.logicalBlock && logicalBlock < e.logicalBlock + e.blockCount) {
                    physicalBlock = e.physicalBlock + (logicalBlock - e.logicalBlock);
                    unwritten = e.unwritten;
                    found = true;
                    break;
                }
            }

            if (found && !unwritten && physicalBlock != 0) {
                if (physicalBlock >= totalBlocks_) return false;
                uint64_t diskOffset = (physicalBlock * static_cast<uint64_t>(blockSize_)) + blockOffset;
                if (!ReadBytesLocked(diskOffset, chunk, outData.data() + bytesDone)) {
                    return false;
                }
            } else {
                std::memset(outData.data() + bytesDone, 0, chunk);
            }

            bytesDone += chunk;
            curOffset += chunk;
        }
        return true;
    }

    bool ParseDirDataBlock(const uint8_t* blk, size_t dirBlkSize, bool hasFtype,
                           std::vector<XfsDirEntryInfo>& outEntries, bool& sawDot, bool& sawDotDot) const {
        if (dirBlkSize < 16) return false;
        uint32_t rawMagic = 0;
        std::memcpy(&rawMagic, blk, 4);
        uint32_t magic = Be32ToCpu(rawMagic);

        size_t hdrSize = 0;
        bool isBlockDir = false;
        if (magic == XFS_DIR2_BLOCK_MAGIC) {
            hdrSize = 16;
            isBlockDir = true;
        } else if (magic == XFS_DIR2_DATA_MAGIC) {
            hdrSize = 16;
        } else if (magic == XFS_DIR3_BLOCK_MAGIC) {
            hdrSize = 64;
            isBlockDir = true;
        } else if (magic == XFS_DIR3_DATA_MAGIC) {
            hdrSize = 64;
        } else {
            return false;
        }

        if (dirBlkSize < hdrSize) return false;
        size_t dataEnd = dirBlkSize;

        if (isBlockDir) {
            if (dirBlkSize < hdrSize + sizeof(XfsDir2BlockTail)) return false;
            XfsDir2BlockTail tail{};
            std::memcpy(&tail, blk + dirBlkSize - sizeof(XfsDir2BlockTail), sizeof(tail));
            uint32_t leafCount = Be32ToCpu(tail.count);
            uint64_t tailBytes = sizeof(XfsDir2BlockTail) + static_cast<uint64_t>(leafCount) * 8ULL;
            if (tailBytes > dirBlkSize - hdrSize) return false;
            dataEnd = static_cast<size_t>(dirBlkSize - tailBytes);
        }

        size_t off = hdrSize;
        while (off + 8 <= dataEnd) {
            uint16_t rawTag = 0;
            std::memcpy(&rawTag, blk + off, 2);
            if (Be16ToCpu(rawTag) == XFS_DIR2_DATA_FREE_TAG) {
                uint16_t rawLen = 0;
                std::memcpy(&rawLen, blk + off + 2, 2);
                uint16_t freeLen = Be16ToCpu(rawLen);
                if (freeLen < 8 || (freeLen & 7) != 0 || off + freeLen > dataEnd) {
                    break;
                }
                off += freeLen;
                continue;
            }

            if (off + 9 > dataEnd) break;
            uint64_t rawIno = 0;
            std::memcpy(&rawIno, blk + off, 8);
            uint64_t entryIno = Be64ToCpu(rawIno);
            uint8_t namelen = blk[off + 8];
            if (namelen == 0) break;

            size_t entrySize = (9 + static_cast<size_t>(namelen) + (hasFtype ? 1 : 0) + 2 + 7) & ~size_t(7);
            if (off + entrySize > dataEnd) break;

            std::string name(reinterpret_cast<const char*>(blk + off + 9), namelen);
            uint8_t ftype = hasFtype ? blk[off + 9 + namelen] : XFS_DIR3_FT_UNKNOWN;

            if (name == ".") {
                sawDot = true;
            } else if (name == "..") {
                sawDotDot = true;
            }

            if (entryIno != 0) {
                outEntries.push_back({entryIno, std::move(name), ftype});
            }

            off += entrySize;
        }
        return true;
    }

    bool ReadDirectoryLocked(uint64_t dirIno, std::vector<XfsDirEntryInfo>& outEntries) {
        outEntries.clear();
        XfsDinode dirInode{};
        std::vector<uint8_t> fork;
        if (!ReadInodeLocked(dirIno, dirInode, fork)) {
            return false;
        }

        uint16_t mode = Be16ToCpu(dirInode.di_mode);
        if ((mode & XFS_S_IFMT) != XFS_S_IFDIR) {
            return false;
        }

        const bool hasFtype = HasFtype();

        // 1. Shortform Directory (XFS_DINODE_FMT_LOCAL)
        if (dirInode.di_format == XFS_DINODE_FMT_LOCAL && fork.size() >= sizeof(XfsDir2SfHdr)) {
            outEntries.push_back({dirIno, ".", XFS_DIR3_FT_DIR});

            const auto* hdr = reinterpret_cast<const XfsDir2SfHdr*>(fork.data());
            uint8_t count = hdr->count;
            bool use64Ino = (hdr->i8count != 0);
            uint64_t parentIno = 0;
            if (!use64Ino) {
                uint32_t p32 = 0;
                std::memcpy(&p32, hdr->parent, 4);
                parentIno = Be32ToCpu(p32);
            } else if (fork.size() >= 10) {
                uint64_t p64 = 0;
                std::memcpy(&p64, fork.data() + 2, 8);
                parentIno = Be64ToCpu(p64);
            }
            outEntries.push_back({parentIno != 0 ? parentIno : dirIno, "..", XFS_DIR3_FT_DIR});

            size_t offset = use64Ino ? 10 : sizeof(XfsDir2SfHdr);
            for (uint8_t i = 0; i < count; ++i) {
                if (offset + 3 > fork.size()) break;
                uint8_t namelen = fork[offset];
                offset += 3; // namelen (1) + offset tag (2)
                if (namelen == 0 || offset + namelen > fork.size()) break;

                std::string name(reinterpret_cast<const char*>(fork.data() + offset), namelen);
                offset += namelen;

                uint8_t ftype = XFS_DIR3_FT_UNKNOWN;
                if (hasFtype) {
                    if (offset + 1 > fork.size()) break;
                    ftype = fork[offset++];
                }

                uint64_t entryIno = 0;
                if (!use64Ino) {
                    if (offset + 4 > fork.size()) break;
                    uint32_t ino32 = 0;
                    std::memcpy(&ino32, fork.data() + offset, 4);
                    entryIno = Be32ToCpu(ino32);
                    offset += 4;
                } else {
                    if (offset + 8 > fork.size()) break;
                    uint64_t ino64 = 0;
                    std::memcpy(&ino64, fork.data() + offset, 8);
                    entryIno = Be64ToCpu(ino64);
                    offset += 8;
                }
                outEntries.push_back({entryIno, std::move(name), ftype});
            }
            return true;
        }

        // 2. Block / Leaf / Node Directory (XFS_DINODE_FMT_EXTENTS or XFS_DINODE_FMT_BTREE)
        if (dirInode.di_format == XFS_DINODE_FMT_EXTENTS || dirInode.di_format == XFS_DINODE_FMT_BTREE) {
            const size_t dirBlkSize = static_cast<size_t>(blockSize_) << sb_.sb_dirblklog;
            const uint64_t rawSize = Be64ToCpu(dirInode.di_size);
            const size_t readSize = static_cast<size_t>(std::min<uint64_t>(
                std::min<uint64_t>(rawSize, XFS_DIR2_LEAF_OFFSET), MAX_DIR_READ_SIZE));

            std::vector<uint8_t> dirData;
            if (!ReadFileDataLocked(dirInode, fork, 0, readSize, dirData)) {
                return false;
            }

            bool sawDot = false;
            bool sawDotDot = false;
            for (size_t blkOff = 0; blkOff + dirBlkSize <= dirData.size(); blkOff += dirBlkSize) {
                ParseDirDataBlock(dirData.data() + blkOff, dirBlkSize, hasFtype, outEntries, sawDot, sawDotDot);
            }

            if (!sawDot) {
                outEntries.insert(outEntries.begin(), {dirIno, ".", XFS_DIR3_FT_DIR});
            }
            if (!sawDotDot) {
                outEntries.insert(outEntries.begin() + 1, {dirIno, "..", XFS_DIR3_FT_DIR});
            }
            return true;
        }

        outEntries.push_back({dirIno, ".", XFS_DIR3_FT_DIR});
        outEntries.push_back({dirIno, "..", XFS_DIR3_FT_DIR});
        return true;
    }

    bool ResolvePathLocked(const std::string& path, uint64_t& outIno) {
        if (!isOpen_) return false;
        if (path.empty() || path == "/" || path == "\\") {
            outIno = rootIno_;
            return true;
        }

        std::vector<std::string> parts;
        std::string cur;
        for (char c : path) {
            if (c == '/' || c == '\\') {
                if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) parts.push_back(cur);

        uint64_t currentIno = rootIno_;
        for (const auto& part : parts) {
            std::vector<XfsDirEntryInfo> entries;
            if (!ReadDirectoryLocked(currentIno, entries)) return false;

            bool found = false;
            for (const auto& e : entries) {
                if (e.name == part) {
                    currentIno = e.inodeNumber;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }

        outIno = currentIno;
        return true;
    }

    bool CheckAndScrubLocked(XfsScrubReport& report) {
        report = XfsScrubReport{};
        if (!isOpen_) return false;

        report.totalBlocks = totalBlocks_;
        report.freeBlocks = Be64ToCpu(sb_.sb_fdblocks);
        report.totalInodes = Be64ToCpu(sb_.sb_icount);
        report.freeInodes = Be64ToCpu(sb_.sb_ifree);
        report.volumeLabel = label_;

        // 1. Verify Superblock Magic & v5 Big-Endian CRC32C over sb_sectsize
        if (Be32ToCpu(sb_.sb_magicnum) != XFS_SB_MAGIC) {
            report.errorsDetected++;
            report.isClean = false;
            return false;
        }

        if ((Be16ToCpu(sb_.sb_versionnum) & 0x000FU) == 5) {
            std::vector<uint8_t> sbSector(sectSize_, 0);
            if (ReadBytesLocked(0, sectSize_, sbSector.data())) {
                uint32_t expectedCrc = 0;
                std::memcpy(&expectedCrc, sbSector.data() + 0xE0, 4);
                std::memset(sbSector.data() + 0xE0, 0, 4);
                uint32_t calcCrc = Crc32c::Calculate(std::span<const uint8_t>(sbSector.data(), sectSize_));
                if (CpuToBe32(calcCrc) != expectedCrc) {
                    report.errorsDetected++;
                }
            } else {
                report.errorsDetected++;
            }
        }

        // 2. Validate Allocation Groups (AGF at 1*sectsize, AGI at 2*sectsize) with bounded loop
        const uint32_t maxAgs = std::min<uint32_t>(agCount_, MAX_SCRUB_AGS);
        const uint64_t volumeBytes = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        for (uint32_t ag = 0; ag < maxAgs; ++ag) {
            uint64_t agBaseByte = static_cast<uint64_t>(ag) * agBlocks_ * static_cast<uint64_t>(blockSize_);
            if (agBaseByte + static_cast<uint64_t>(sectSize_) * 3ULL > volumeBytes) {
                report.errorsDetected++;
                break;
            }

            // Check AGF (Sector 1: offset 1 * sectSize_)
            XfsAgf agf{};
            if (ReadBytesLocked(agBaseByte + sectSize_, sizeof(XfsAgf), &agf)) {
                if (Be32ToCpu(agf.agf_magicnum) != XFS_AGF_MAGIC) {
                    report.errorsDetected++;
                }
            } else {
                report.errorsDetected++;
            }

            // Check AGI (Sector 2: offset 2 * sectSize_)
            XfsAgi agi{};
            if (ReadBytesLocked(agBaseByte + 2ULL * sectSize_, sizeof(XfsAgi), &agi)) {
                if (Be32ToCpu(agi.agi_magicnum) != XFS_AGI_MAGIC) {
                    report.errorsDetected++;
                }
            } else {
                report.errorsDetected++;
            }
        }

        // 3. Inspect Root Inode
        XfsDinode rootInode{};
        std::vector<uint8_t> fork;
        if (!ReadInodeLocked(rootIno_, rootInode, fork)) {
            report.errorsDetected++;
            report.isClean = false;
        } else {
            uint16_t mode = Be16ToCpu(rootInode.di_mode);
            if ((mode & XFS_S_IFMT) != XFS_S_IFDIR) {
                report.errorsDetected++;
            }
        }

        // 4. Directory Traversal & Bit-rot Scan
        std::vector<XfsDirEntryInfo> rootEntries;
        if (ReadDirectoryLocked(rootIno_, rootEntries)) {
            report.scannedInodes += rootEntries.size();
            for (const auto& e : rootEntries) {
                if (e.name == "." || e.name == "..") continue;
                XfsDinode child{};
                std::vector<uint8_t> childFork;
                if (!ReadInodeLocked(e.inodeNumber, child, childFork)) {
                    report.errorsDetected++;
                } else if (child.di_format == XFS_DINODE_FMT_EXTENTS || child.di_format == XFS_DINODE_FMT_BTREE) {
                    std::vector<XfsExtentInfo> exts;
                    if (ResolveExtentsLocked(child, childFork, exts)) {
                        for (const auto& ex : exts) {
                            report.scannedBlocks += ex.blockCount;
                        }
                    } else {
                        report.errorsDetected++;
                    }
                }
            }
        }

        report.isClean = (report.errorsDetected == 0);
        return true;
    }

    std::string path_;
    bool readOnly_{true};
    bool isOpen_{false};
    bool isRawDevice_{false};
    uint32_t ioSectorSize_{512};
    uint32_t blockSize_{4096};
    uint16_t sectSize_{512};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    uint64_t rootIno_{0};
    uint32_t agBlocks_{0};
    uint32_t agCount_{1};
    uint16_t inodeSize_{512};
    std::string label_;
    XfsSuperBlock sb_{};
    mutable std::mutex ioMutex_;

#ifdef _WIN32
    HANDLE hFile_{INVALID_HANDLE_VALUE};
#else
    std::fstream fileStream_;
#endif
};

} // namespace titanxfs
