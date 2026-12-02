#pragma once

#include "titanxfs/xfs_types.hpp"
#include "titanxfs/crc32c.hpp"
#include "titanxfs/device.hpp"

#include <string>
#include <string_view>
#include <vector>
#include <set>
#include <unordered_set>
#include <queue>
#include <memory>
#include <span>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <mutex>
#include <limits>
#include <random>
#include <bit>

namespace titanxfs {

// ============================================================================
// Persistent On-Disk XFS v5 Volume Engine (Backed Directly by IBlockDevice)
// ============================================================================
class XfsVolume {
public:
    XfsVolume() = default;
    explicit XfsVolume(std::shared_ptr<IBlockDevice> device) : device_(std::move(device)) {}
    ~XfsVolume() { unmount(); }

    XfsVolume(const XfsVolume&) = delete;
    XfsVolume& operator=(const XfsVolume&) = delete;

    void attachDevice(std::shared_ptr<IBlockDevice> device) {
        std::lock_guard<std::mutex> lock(mutex_);
        unmountLocked();
        device_ = std::move(device);
    }

    [[nodiscard]] std::shared_ptr<IBlockDevice> device() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return device_;
    }

    // ------------------------------------------------------------------------
    // Format a fresh Multi-AG XFS v5 Volume directly onto the IBlockDevice
    // ------------------------------------------------------------------------
    bool format(const std::string& label = "XFS Volume",
                uint32_t requestedAgCount = 4,
                uint32_t blockSize = 4096,
                uint16_t sectSize = 512) {
        std::lock_guard<std::mutex> lock(mutex_);
        unmountLocked();

        if (!device_ || !device_->isOnline() || device_->isReadOnly()) return false;
        if (!IsPowerOfTwo(blockSize) || blockSize < 1024 || blockSize > 65536) return false;
        if (!IsPowerOfTwo(sectSize) || sectSize < 512 || sectSize > blockSize) return false;

        constexpr uint16_t INO_SIZE = 512; // Standard XFS v5 v3 dinode
        if (INO_SIZE > blockSize) return false;

        const uint64_t devBytes = device_->getTotalBytes();
        const uint64_t rawTotalBlocks = devBytes / blockSize;
        if (rawTotalBlocks < 64) return false;

        const uint32_t hdrBlocks = std::max<uint32_t>(1U, (4U * sectSize + blockSize - 1U) / blockSize);
        const uint32_t ag0Reserved = std::max<uint32_t>(24U, hdrBlocks + 3U + 8U + (64U / (blockSize / INO_SIZE)));
        const uint32_t agNReserved = hdrBlocks + 3U;

        uint32_t agCount = requestedAgCount ? requestedAgCount : 1U;
        const uint32_t maxAgsBySize = static_cast<uint32_t>(
            std::max<uint64_t>(1ULL, rawTotalBlocks / std::max<uint32_t>(64U, ag0Reserved + 16U)));
        if (agCount > maxAgsBySize) agCount = maxAgsBySize;
        if (agCount == 0) agCount = 1;
        if (agCount > MAX_AG_COUNT) agCount = MAX_AG_COUNT;

        // Every AG 0..agCount-2 has agBlocks; last AG has <= agBlocks (>= 64).
        uint32_t agBlocks = static_cast<uint32_t>(rawTotalBlocks / agCount);
        uint64_t totalBlocks = static_cast<uint64_t>(agCount) * agBlocks;
        if (agBlocks <= ag0Reserved || agBlocks > 0x10000000U) {
            agBlocks = static_cast<uint32_t>(std::min<uint64_t>(rawTotalBlocks, 0x10000000ULL));
            agCount = static_cast<uint32_t>((rawTotalBlocks + agBlocks - 1) / agBlocks);
            totalBlocks = rawTotalBlocks;
        }

        const uint8_t blocklog = Log2Pow2(blockSize);
        const uint8_t sectlog = Log2Pow2(sectSize);
        const uint8_t inodelog = Log2Pow2(INO_SIZE);
        const uint8_t inopblog = static_cast<uint8_t>(blocklog - inodelog);
        uint8_t agblklog = 1;
        while ((1ULL << agblklog) < agBlocks && agblklog < 31) ++agblklog;

        const uint32_t inopblock = blockSize / INO_SIZE;
        const uint32_t inoChunkBlocks = 64U / inopblock; // 8 blocks for 4K/512B
        const uint32_t bnoRoot = hdrBlocks;
        const uint32_t cntRoot = hdrBlocks + 1U;
        const uint32_t inoRoot = hdrBlocks + 2U;
        const uint32_t logStart = hdrBlocks + 3U;
        const uint32_t logBlocks = 8U;
        const uint32_t rootInoChunkBlock = (sectSize == 512 && blockSize == 4096) ? 16U : (logStart + logBlocks);
        const uint32_t ag0FreeStart = rootInoChunkBlock + inoChunkBlocks; // 24 for 4K/512B
        const uint64_t rootInoNum = (static_cast<uint64_t>(rootInoChunkBlock) << inopblog); // 128 for 4K/512B

        if (ag0FreeStart >= agBlocks) return false;

        // Compute total free blocks across all AGs
        uint64_t totalFreeBlocks = 0;
        for (uint32_t ag = 0; ag < agCount; ++ag) {
            const uint32_t thisAgBlocks = static_cast<uint32_t>(
                std::min<uint64_t>(agBlocks, totalBlocks - static_cast<uint64_t>(ag) * agBlocks));
            const uint32_t reserved = (ag == 0) ? ag0FreeStart : agNReserved;
            if (thisAgBlocks <= reserved) return false;
            totalFreeBlocks += (thisAgBlocks - reserved);
        }

        const uint32_t nowSec = CurrentUnixSec();

        // Populate canonical XFS v5 Superblock (Big-Endian)
        XfsSuperBlock sb{};
        sb.sb_magicnum = CpuToBe32(XFS_SB_MAGIC);
        sb.sb_blocksize = CpuToBe32(blockSize);
        sb.sb_dblocks = CpuToBe64(totalBlocks);
        sb.sb_rblocks = 0;
        sb.sb_rextents = 0;
        GenerateUuidV4(sb.sb_uuid);
        std::memcpy(sb.sb_meta_uuid, sb.sb_uuid, 16);

        sb.sb_logstart = CpuToBe64(logStart);
        sb.sb_rootino = CpuToBe64(rootInoNum);
        sb.sb_agblocks = CpuToBe32(agBlocks);
        sb.sb_agcount = CpuToBe32(agCount);
        sb.sb_rbmblocks = 0;
        sb.sb_logblocks = CpuToBe32(logBlocks);
        sb.sb_versionnum = CpuToBe16(0xb4a5); // XFS v5 (NLINK | DIRV2 | LOGV2 | MOREBITS | EXTFLG | VERSION_5)
        sb.sb_sectsize = CpuToBe16(sectSize);
        sb.sb_inodesize = CpuToBe16(INO_SIZE);
        sb.sb_inopblock = CpuToBe16(static_cast<uint16_t>(inopblock));

        std::memset(sb.sb_fname, 0, sizeof(sb.sb_fname));
        const size_t lblCopy = std::min<size_t>(label.size(), sizeof(sb.sb_fname));
        if (lblCopy > 0) std::memcpy(sb.sb_fname, label.data(), lblCopy);

        sb.sb_blocklog = blocklog;
        sb.sb_sectlog = sectlog;
        sb.sb_inodelog = inodelog;
        sb.sb_inopblog = inopblog;
        sb.sb_agblklog = agblklog;
        sb.sb_imax_pct = 25;
        sb.sb_icount = CpuToBe64(64);
        sb.sb_ifree = CpuToBe64(63);
        sb.sb_fdblocks = CpuToBe64(totalFreeBlocks);
        sb.sb_inoalignmt = CpuToBe32(inoChunkBlocks);
        sb.sb_features2 = CpuToBe32(0x0000018a); // ATTR2 | PROJID32 | CRC | LAZYSBCOUNT
        sb.sb_bad_features2 = CpuToBe32(0x0000018a);
        sb.sb_features_compat = 0;
        sb.sb_features_ro_compat = CpuToBe32(0x00000001); // FINOBT
        sb.sb_features_incompat = CpuToBe32(XFS_SB_FEAT_INCOMPAT_FTYPE);
        sb.sb_spino_align = CpuToBe32(inoChunkBlocks);

        // Seal superblock sector with authentic XFS v5 Big-Endian CRC32C
        std::vector<uint8_t> sbSector(sectSize, 0);
        std::memcpy(sbSector.data(), &sb, sizeof(sb));
        Crc32c::StampLittleEndian(sbSector, offsetof(XfsSuperBlock, sb_crc));
        std::memcpy(&sb, sbSector.data(), sizeof(sb));

        const std::vector<uint8_t> zeroBlock(blockSize, 0);

        // Write every Allocation Group's headers (SB, AGF, AGI, AGFL) & B+trees (AB3B, AB3C, IAB3)
        for (uint32_t ag = 0; ag < agCount; ++ag) {
            const uint64_t agLinearBase = static_cast<uint64_t>(ag) * agBlocks;
            const uint64_t agByteBase = agLinearBase * blockSize;
            const uint32_t thisAgBlocks = static_cast<uint32_t>(
                std::min<uint64_t>(agBlocks, totalBlocks - agLinearBase));
            const uint32_t freeStart = (ag == 0) ? ag0FreeStart : agNReserved;
            const uint32_t agFreeBlocks = thisAgBlocks - freeStart;

            // Zero header blocks & reserved metadata blocks
            for (uint32_t b = 0; b < freeStart; ++b) {
                if (!device_->writeBytes((agLinearBase + b) * blockSize, blockSize, zeroBlock.data())) {
                    return false;
                }
            }

            // Sector 0: Superblock (Primary in AG 0, Backup in AG 1..N-1)
            if (!device_->writeBytes(agByteBase, sectSize, sbSector.data())) return false;

            // Sector 1: AGF (CRC32C-sealed)
            std::vector<uint8_t> agfSector(sectSize, 0);
            XfsAgf agf{};
            agf.agf_magicnum = CpuToBe32(XFS_AGF_MAGIC);
            agf.agf_versionnum = CpuToBe32(1);
            agf.agf_seqno = CpuToBe32(ag);
            agf.agf_length = CpuToBe32(thisAgBlocks);
            agf.agf_roots[0] = CpuToBe32(bnoRoot);
            agf.agf_roots[1] = CpuToBe32(cntRoot);
            agf.agf_levels[0] = CpuToBe32(1);
            agf.agf_levels[1] = CpuToBe32(1);
            agf.agf_freeblks = CpuToBe32(agFreeBlocks);
            agf.agf_longest = CpuToBe32(agFreeBlocks);
            agf.agf_btreeblks = CpuToBe32(0); // Non-root B+tree blocks (0 for 1-level trees)
            std::memcpy(agf.agf_uuid, sb.sb_uuid, 16);
            std::memcpy(agfSector.data(), &agf, sizeof(agf));
            Crc32c::StampLittleEndian(agfSector, offsetof(XfsAgf, agf_crc));
            if (!device_->writeBytes(agByteBase + sectSize, sectSize, agfSector.data())) return false;

            // Sector 2: AGI (CRC32C-sealed)
            std::vector<uint8_t> agiSector(sectSize, 0);
            XfsAgi agi{};
            agi.agi_magicnum = CpuToBe32(XFS_AGI_MAGIC);
            agi.agi_versionnum = CpuToBe32(1);
            agi.agi_seqno = CpuToBe32(ag);
            agi.agi_length = CpuToBe32(thisAgBlocks);
            agi.agi_count = CpuToBe32(ag == 0 ? 64U : 0U);
            agi.agi_root = CpuToBe32(inoRoot);
            agi.agi_level = CpuToBe32(1);
            agi.agi_freecount = CpuToBe32(ag == 0 ? 63U : 0U);
            agi.agi_newino = CpuToBe32(ag == 0 ? static_cast<uint32_t>(rootInoNum) : XFS_NULLAGINO);
            agi.agi_dirino = CpuToBe32(XFS_NULLAGINO);
            for (uint32_t& u : agi.agi_unlinked) u = CpuToBe32(XFS_NULLAGINO);
            std::memcpy(agi.agi_uuid, sb.sb_uuid, 16);
            std::memcpy(agiSector.data(), &agi, sizeof(agi));
            Crc32c::StampLittleEndian(agiSector, offsetof(XfsAgi, agi_crc));
            if (!device_->writeBytes(agByteBase + 2ULL * sectSize, sectSize, agiSector.data())) return false;

            // Sector 3: AGFL (CRC32C-sealed)
            std::vector<uint8_t> agflSector(sectSize, 0);
            XfsAgfl agfl{};
            agfl.agfl_magicnum = CpuToBe32(XFS_AGFL_MAGIC);
            agfl.agfl_seqno = CpuToBe32(ag);
            std::memcpy(agfl.agfl_uuid, sb.sb_uuid, 16);
            std::memcpy(agflSector.data(), &agfl, sizeof(agfl));
            Crc32c::StampLittleEndian(agflSector, offsetof(XfsAgfl, agfl_crc));
            if (!device_->writeBytes(agByteBase + 3ULL * sectSize, sectSize, agflSector.data())) return false;

            // Free-space BNO B+tree root (AB3B, level 0, 1 extent [freeStart, agFreeBlocks])
            {
                std::vector<uint8_t> blk(blockSize, 0);
                XfsBtreeSblockV5 hdr{};
                hdr.bb_magic = CpuToBe32(XFS_ABTB_CRC_MAGIC);
                hdr.bb_level = CpuToBe16(0);
                hdr.bb_numrecs = CpuToBe16(1);
                hdr.bb_leftsib = CpuToBe32(XFS_NULLAGBLOCK);
                hdr.bb_rightsib = CpuToBe32(XFS_NULLAGBLOCK);
                hdr.bb_blkno = CpuToBe64((agLinearBase + bnoRoot) * (blockSize / 512ULL));
                std::memcpy(hdr.bb_uuid, sb.sb_uuid, 16);
                hdr.bb_owner = CpuToBe32(ag);
                std::memcpy(blk.data(), &hdr, sizeof(hdr));

                XfsAllocRec rec{ CpuToBe32(freeStart), CpuToBe32(agFreeBlocks) };
                std::memcpy(blk.data() + sizeof(hdr), &rec, sizeof(rec));
                Crc32c::StampLittleEndian(blk, offsetof(XfsBtreeSblockV5, bb_crc));
                if (!device_->writeBytes((agLinearBase + bnoRoot) * blockSize, blockSize, blk.data())) return false;
            }

            // Free-space CNT B+tree root (AB3C, level 0, 1 extent [freeStart, agFreeBlocks])
            {
                std::vector<uint8_t> blk(blockSize, 0);
                XfsBtreeSblockV5 hdr{};
                hdr.bb_magic = CpuToBe32(XFS_ABTC_CRC_MAGIC);
                hdr.bb_level = CpuToBe16(0);
                hdr.bb_numrecs = CpuToBe16(1);
                hdr.bb_leftsib = CpuToBe32(XFS_NULLAGBLOCK);
                hdr.bb_rightsib = CpuToBe32(XFS_NULLAGBLOCK);
                hdr.bb_blkno = CpuToBe64((agLinearBase + cntRoot) * (blockSize / 512ULL));
                std::memcpy(hdr.bb_uuid, sb.sb_uuid, 16);
                hdr.bb_owner = CpuToBe32(ag);
                std::memcpy(blk.data(), &hdr, sizeof(hdr));

                XfsAllocRec rec{ CpuToBe32(freeStart), CpuToBe32(agFreeBlocks) };
                std::memcpy(blk.data() + sizeof(hdr), &rec, sizeof(rec));
                Crc32c::StampLittleEndian(blk, offsetof(XfsBtreeSblockV5, bb_crc));
                if (!device_->writeBytes((agLinearBase + cntRoot) * blockSize, blockSize, blk.data())) return false;
            }

            // Inode allocation B+tree root (IAB3, level 0)
            {
                std::vector<uint8_t> blk(blockSize, 0);
                XfsBtreeSblockV5 hdr{};
                hdr.bb_magic = CpuToBe32(XFS_IBT_CRC_MAGIC);
                hdr.bb_level = CpuToBe16(0);
                hdr.bb_numrecs = CpuToBe16(ag == 0 ? 1U : 0U);
                hdr.bb_leftsib = CpuToBe32(XFS_NULLAGBLOCK);
                hdr.bb_rightsib = CpuToBe32(XFS_NULLAGBLOCK);
                hdr.bb_blkno = CpuToBe64((agLinearBase + inoRoot) * (blockSize / 512ULL));
                std::memcpy(hdr.bb_uuid, sb.sb_uuid, 16);
                hdr.bb_owner = CpuToBe32(ag);
                std::memcpy(blk.data(), &hdr, sizeof(hdr));

                if (ag == 0) {
                    XfsInobtRec irec{};
                    irec.ir_startino = CpuToBe32(static_cast<uint32_t>(rootInoNum));
                    irec.ir_freecount = CpuToBe32(63);
                    irec.ir_free = CpuToBe64(~1ULL); // Bit 0 = root inode (allocated); bits 1..63 = free
                    std::memcpy(blk.data() + sizeof(hdr), &irec, sizeof(irec));
                }
                Crc32c::StampLittleEndian(blk, offsetof(XfsBtreeSblockV5, bb_crc));
                if (!device_->writeBytes((agLinearBase + inoRoot) * blockSize, blockSize, blk.data())) return false;
            }
        }

        // Initialize Root Directory Inode (AG 0, block rootInoChunkBlock, slot 0 -> Inode 128)
        {
            std::vector<uint8_t> rawIno(INO_SIZE, 0);
            XfsDinode rootDi{};
            rootDi.di_magic = CpuToBe16(XFS_DINODE_MAGIC);
            rootDi.di_mode = CpuToBe16(XFS_S_IFDIR | 0755);
            rootDi.di_version = 3;
            rootDi.di_format = XFS_DINODE_FMT_LOCAL;
            rootDi.di_nlink = CpuToBe32(2);
            rootDi.di_atime_sec = CpuToBe32(nowSec);
            rootDi.di_mtime_sec = CpuToBe32(nowSec);
            rootDi.di_ctime_sec = CpuToBe32(nowSec);
            rootDi.di_crtime_sec = CpuToBe32(nowSec);
            rootDi.di_size = CpuToBe64(sizeof(XfsDir2SfHdr));
            rootDi.di_ino = CpuToBe64(rootInoNum);
            std::memcpy(rootDi.di_uuid, sb.sb_uuid, 16);

            XfsDir2SfHdr sfHdr{};
            sfHdr.count = 0;
            sfHdr.i8count = 0;
            uint32_t pIno32 = CpuToBe32(static_cast<uint32_t>(rootInoNum));
            std::memcpy(sfHdr.parent, &pIno32, 4);

            std::memcpy(rawIno.data(), &rootDi, sizeof(rootDi));
            std::memcpy(rawIno.data() + sizeof(XfsDinode), &sfHdr, sizeof(sfHdr));
            Crc32c::StampLittleEndian(rawIno, offsetof(XfsDinode, di_crc));

            const uint64_t rootByteOff = static_cast<uint64_t>(rootInoChunkBlock) * blockSize;
            if (!device_->writeBytes(rootByteOff, INO_SIZE, rawIno.data())) return false;
        }

        if (!device_->flush()) return false;

        // Immediately mount from the freshly written on-disk structures
        return mountLocked(false);
    }

    // ------------------------------------------------------------------------
    // Cold Mount strictly from the underlying IBlockDevice (Zero RAM Cache)
    // Automatically falls back to backup AG 1..N-1 superblock if AG 0 is corrupt
    // ------------------------------------------------------------------------
    bool mount(bool readOnly = false) {
        std::lock_guard<std::mutex> lock(mutex_);
        return mountLocked(readOnly);
    }

    void unmount() {
        std::lock_guard<std::mutex> lock(mutex_);
        unmountLocked();
    }

    bool flush() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!mounted_ || !device_) return false;
        return device_->flush();
    }

    // ------------------------------------------------------------------------
    // Volume Geometry & State Queries
    // ------------------------------------------------------------------------
    [[nodiscard]] bool isMounted() const noexcept { return mounted_; }
    [[nodiscard]] bool isReadOnly() const noexcept { return readOnly_; }
    [[nodiscard]] bool recoveredFromBackupSuperblock() const noexcept { return recoveredFromBackupSb_; }
    [[nodiscard]] uint32_t blockSize() const noexcept { return blockSize_; }
    [[nodiscard]] uint16_t sectorSize() const noexcept { return sectSize_; }
    [[nodiscard]] uint64_t totalBlocks() const noexcept { return totalBlocks_; }
    [[nodiscard]] uint64_t totalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] uint64_t freeBlocks() const noexcept { return Be64ToCpu(sb_.sb_fdblocks); }
    [[nodiscard]] uint64_t totalInodes() const noexcept { return Be64ToCpu(sb_.sb_icount); }
    [[nodiscard]] uint64_t freeInodes() const noexcept { return Be64ToCpu(sb_.sb_ifree); }
    [[nodiscard]] const std::string& volumeLabel() const noexcept { return label_; }
    [[nodiscard]] const XfsSuperBlock& superBlock() const noexcept { return sb_; }
    [[nodiscard]] uint64_t rootInode() const noexcept { return rootIno_; }
    [[nodiscard]] uint32_t agCount() const noexcept { return agCount_; }
    [[nodiscard]] uint32_t agBlocks() const noexcept { return agBlocks_; }
    [[nodiscard]] uint16_t inodeSize() const noexcept { return inodeSize_; }

    [[nodiscard]] bool isV5() const noexcept {
        return (Be16ToCpu(sb_.sb_versionnum) & 0x000FU) >= 5U;
    }

    [[nodiscard]] bool hasFtype() const noexcept {
        if (isV5()) {
            return (Be32ToCpu(sb_.sb_features_incompat) & XFS_SB_FEAT_INCOMPAT_FTYPE) != 0;
        }
        return (Be32ToCpu(sb_.sb_features2) & XFS_SB_VERSION2_FTYPE) != 0;
    }

    [[nodiscard]] bool hasSpinodes() const noexcept {
        return isV5() && (Be32ToCpu(sb_.sb_features_incompat) & XFS_SB_FEAT_INCOMPAT_SPINODES) != 0;
    }

    [[nodiscard]] const uint8_t* metaUuid() const noexcept {
        if (isV5() && (Be32ToCpu(sb_.sb_features_incompat) & XFS_SB_FEAT_INCOMPAT_META_UUID) != 0) {
            return sb_.sb_meta_uuid;
        }
        return sb_.sb_uuid;
    }

    bool fsBlockToLinear(uint64_t fsbno, uint64_t& outLinearBlock) const noexcept {
        const uint8_t agblklog = sb_.sb_agblklog;
        if (agblklog == 0 || agblklog >= 32) return false;
        const uint64_t agno = fsbno >> agblklog;
        const uint64_t agbno = fsbno & ((1ULL << agblklog) - 1ULL);
        if (agno >= agCount_ || agbno >= agBlocks_) return false;
        const uint64_t linear = agno * static_cast<uint64_t>(agBlocks_) + agbno;
        if (linear >= totalBlocks_) return false;
        outLinearBlock = linear;
        return true;
    }

    bool linearToFsBlock(uint64_t linearBlock, uint64_t& outFsbno) const noexcept {
        if (agBlocks_ == 0 || linearBlock >= totalBlocks_) return false;
        const uint64_t agno = linearBlock / agBlocks_;
        const uint64_t agbno = linearBlock % agBlocks_;
        if (agno >= agCount_) return false;
        outFsbno = (agno << sb_.sb_agblklog) | agbno;
        return true;
    }

    bool inodeToOffset(uint64_t ino, uint64_t& outByteOffset) const noexcept {
        if (ino == 0) return false;
        const uint8_t inopblog = sb_.sb_inopblog;
        const uint8_t agblklog = sb_.sb_agblklog;
        if (agblklog == 0 || agblklog >= 32 || inopblog >= 16 || (agblklog + inopblog) >= 64) {
            return false;
        }
        const uint64_t agno = ino >> (agblklog + inopblog);
        const uint64_t agbno = (ino >> inopblog) & ((1ULL << agblklog) - 1ULL);
        const uint64_t inoInBlock = ino & ((1ULL << inopblog) - 1ULL);
        if (agno >= agCount_ || agbno >= agBlocks_) return false;
        const uint64_t offsetInBlock = inoInBlock * static_cast<uint64_t>(inodeSize_);
        if (offsetInBlock + inodeSize_ > blockSize_) return false;
        const uint64_t physicalBlock = (agno * static_cast<uint64_t>(agBlocks_)) + agbno;
        if (physicalBlock >= totalBlocks_) return false;
        outByteOffset = (physicalBlock * static_cast<uint64_t>(blockSize_)) + offsetInBlock;
        return true;
    }

    // ------------------------------------------------------------------------
    // Low-Level Direct On-Disk Operations (Used by XfsEngine & Tests)
    // ------------------------------------------------------------------------
    bool readBytes(uint64_t offset, size_t size, void* outBuf) {
        std::lock_guard<std::mutex> lock(mutex_);
        return device_ ? device_->readBytes(offset, size, outBuf) : false;
    }

    bool writeBytes(uint64_t offset, size_t size, const void* inBuf) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (readOnly_ || !device_) return false;
        return device_->writeBytes(offset, size, inBuf);
    }

    bool readInode(uint64_t ino, XfsDinode& outDinode, std::vector<uint8_t>& outFork) {
        std::lock_guard<std::mutex> lock(mutex_);
        return readInodeLocked(ino, outDinode, outFork);
    }

    bool resolveExtents(const XfsDinode& inode, const std::vector<uint8_t>& fork,
                        std::vector<XfsExtentInfo>& outExtents) {
        std::lock_guard<std::mutex> lock(mutex_);
        return resolveExtentsLocked(inode, fork, outExtents, nullptr);
    }

    bool readFileData(const XfsDinode& inode, const std::vector<uint8_t>& fork,
                      uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(mutex_);
        return readFileDataLocked(inode, fork, fileOffset, size, outData);
    }

    bool readDirectory(uint64_t dirIno, std::vector<XfsDirEntryInfo>& outEntries) {
        std::lock_guard<std::mutex> lock(mutex_);
        return readDirectoryLocked(dirIno, outEntries);
    }

    bool resolvePath(const std::string& path, uint64_t& outIno) {
        std::lock_guard<std::mutex> lock(mutex_);
        return resolvePathLocked(path, outIno);
    }

    // ------------------------------------------------------------------------
    // High-Level Persistent Filesystem API (All Direct-to-IBlockDevice)
    // ------------------------------------------------------------------------
    bool stat(const std::string& path, XfsStat& outStat) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!mounted_) return false;
        uint64_t ino = 0;
        if (!resolvePathLocked(path, ino)) return false;
        XfsDinode di{};
        std::vector<uint8_t> fork;
        if (!readInodeLocked(ino, di, fork)) return false;
        populateStat(ino, di, outStat);
        return true;
    }

    bool listDirectory(const std::string& path, std::vector<XfsDirEntryInfo>& outEntries) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!mounted_) return false;
        uint64_t ino = 0;
        if (!resolvePathLocked(path, ino)) return false;
        return readDirectoryLocked(ino, outEntries);
    }

    bool mkdir(const std::string& path, uint16_t perms = 0755) {
        std::lock_guard<std::mutex> lock(mutex_);
        return mkdirLocked(path, perms);
    }

    bool createDirectory(const std::string& path, uint16_t perms = 0755) {
        return mkdir(path, perms);
    }

    bool createFile(const std::string& path, uint16_t perms = 0644) {
        std::lock_guard<std::mutex> lock(mutex_);
        return createFileLocked(path, perms, nullptr);
    }

    bool readFile(const std::string& path, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(mutex_);
        outData.clear();
        if (!mounted_) return false;
        uint64_t ino = 0;
        if (!resolvePathLocked(path, ino)) return false;
        XfsDinode di{};
        std::vector<uint8_t> fork;
        if (!readInodeLocked(ino, di, fork)) return false;
        if ((Be16ToCpu(di.di_mode) & XFS_S_IFMT) != XFS_S_IFREG) return false;
        const uint64_t fileSize = Be64ToCpu(di.di_size);
        if (fileSize > MAX_SINGLE_READ_SIZE) return false;
        return readFileDataLocked(di, fork, 0, static_cast<size_t>(fileSize), outData);
    }

    bool readFileRange(const std::string& path, uint64_t offset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(mutex_);
        outData.clear();
        if (!mounted_) return false;
        uint64_t ino = 0;
        if (!resolvePathLocked(path, ino)) return false;
        XfsDinode di{};
        std::vector<uint8_t> fork;
        if (!readInodeLocked(ino, di, fork)) return false;
        if ((Be16ToCpu(di.di_mode) & XFS_S_IFMT) != XFS_S_IFREG) return false;
        return readFileDataLocked(di, fork, offset, size, outData);
    }

    // Write bytes at offset (creates file if missing and createIfMissing is true)
    bool writeFile(const std::string& path, uint64_t offset, std::span<const uint8_t> data,
                   bool createIfMissing = true) {
        std::lock_guard<std::mutex> lock(mutex_);
        return writeFileLocked(path, offset, data, createIfMissing);
    }

    // Overwrite entire file contents (truncates existing file to 0, then writes data)
    bool writeFileOverwrite(const std::string& path, std::span<const uint8_t> data) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t ino = 0;
        if (resolvePathLocked(path, ino)) {
            if (!truncateInodeLocked(ino, 0)) return false;
        } else {
            if (!createFileLocked(path, 0644, &ino)) return false;
        }
        return writeFileInodeLocked(ino, 0, data);
    }

    bool truncate(const std::string& path, uint64_t newSize) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t ino = 0;
        if (!resolvePathLocked(path, ino)) return false;
        return truncateInodeLocked(ino, newSize);
    }

    bool setFileSize(const std::string& path, uint64_t newSize) {
        return truncate(path, newSize);
    }

    bool deleteFile(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        return deleteFileLocked(path);
    }

    bool removeDirectory(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        return removeDirectoryLocked(path);
    }

    bool rmdir(const std::string& path) {
        return removeDirectory(path);
    }

    bool rename(const std::string& oldPath, const std::string& newPath, bool replaceIfExists = true) {
        std::lock_guard<std::mutex> lock(mutex_);
        return renameLocked(oldPath, newPath, replaceIfExists);
    }

    // ------------------------------------------------------------------------
    // Deep On-Disk Integrity Check / Bit-Rot Scrub & Superblock Repair
    // ------------------------------------------------------------------------
    bool check(XfsScrubReport& report) {
        std::lock_guard<std::mutex> lock(mutex_);
        return checkLocked(report);
    }

    bool scrub(XfsScrubReport& report) {
        return check(report);
    }

    bool repair(XfsScrubReport& report) {
        std::lock_guard<std::mutex> lock(mutex_);
        return repairLocked(report);
    }

private:
    static constexpr uint32_t MAX_AG_COUNT         = 1048576U;
    static constexpr uint32_t MAX_SCRUB_AGS        = 65536U;
    static constexpr uint16_t MAX_BTREE_LEVEL      = 8U;
    static constexpr size_t   MAX_BTREE_BLOCKS     = 65536U;
    static constexpr size_t   MAX_EXTENTS_COUNT    = 1048576U;
    static constexpr uint64_t MAX_DIR_READ_SIZE    = 16ULL * 1024 * 1024;
    static constexpr uint64_t MAX_SINGLE_READ_SIZE = 256ULL * 1024 * 1024;
    static constexpr uint64_t XFS_DIR2_LEAF_OFFSET = 32ULL * 1024 * 1024 * 1024;
    static constexpr uint64_t XFS_DIR2_FREE_OFFSET = 64ULL * 1024 * 1024 * 1024;

    struct FreeExtent {
        uint32_t agbno{0};
        uint32_t count{0};
    };

    struct InoChunk {
        uint32_t startIno{0};
        uint32_t freeCount{0};
        uint64_t freeMask{0}; // bit i == 1 => free
        uint16_t holeMask{0}; // SPINODES hole mask (0 when full 64-inode chunk)
        uint8_t  count{64};   // Allocated inodes in this chunk (<= 64)
    };

    struct AgRuntimeState {
        uint32_t length{0};
        uint32_t bnoRoot{0};
        uint32_t cntRoot{0};
        uint32_t inoRoot{0};
        uint32_t bnoLevel{1};
        uint32_t cntLevel{1};
        uint32_t inoLevel{1};
        uint32_t flFirst{0};
        uint32_t flLast{0};
        uint32_t flCount{0};
        uint32_t freeBlocks{0};
        uint32_t longestFree{0};
        uint32_t inoCount{0};
        uint32_t inoFreeCount{0};
        uint32_t newIno{XFS_NULLAGINO};
        std::vector<FreeExtent> freeExtents;
        std::vector<uint32_t>   bnoChildBlocks;
        std::vector<uint32_t>   cntChildBlocks;
        std::vector<InoChunk>   inoChunks;
        std::vector<uint32_t>   inoChildBlocks;
    };

    static bool IsPowerOfTwo(uint32_t v) noexcept {
        return v != 0 && (v & (v - 1)) == 0;
    }

    static uint8_t Log2Pow2(uint32_t v) noexcept {
        uint8_t lg = 0;
        while ((1U << lg) < v && lg < 31) ++lg;
        return lg;
    }

    static uint32_t CurrentUnixSec() noexcept {
        const std::time_t t = std::time(nullptr);
        return (t > 0) ? static_cast<uint32_t>(t) : 0U;
    }

    static void GenerateUuidV4(uint8_t outUuid[16]) {
        std::random_device rd;
        std::mt19937_64 gen((static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
                            static_cast<uint64_t>(std::time(nullptr)));
        uint64_t a = gen();
        uint64_t b = gen();
        std::memcpy(outUuid, &a, 8);
        std::memcpy(outUuid + 8, &b, 8);
        outUuid[6] = static_cast<uint8_t>((outUuid[6] & 0x0FU) | 0x40U);
        outUuid[8] = static_cast<uint8_t>((outUuid[8] & 0x3FU) | 0x80U);
    }

    static bool IsUuidZero(const uint8_t uuid[16]) noexcept {
        for (int i = 0; i < 16; ++i) {
            if (uuid[i] != 0) return false;
        }
        return true;
    }

    static bool ValidateSuperblockGeometry(const XfsSuperBlock& sb) noexcept {
        if (Be32ToCpu(sb.sb_magicnum) != XFS_SB_MAGIC) return false;

        const uint32_t blkSz = Be32ToCpu(sb.sb_blocksize);
        if (!IsPowerOfTwo(blkSz) || blkSz < 512 || blkSz > 65536) return false;
        if (sb.sb_blocklog > 16 || (1U << sb.sb_blocklog) != blkSz) return false;

        const uint16_t secSz = Be16ToCpu(sb.sb_sectsize);
        if (!IsPowerOfTwo(secSz) || secSz < 512 || secSz > blkSz) return false;
        if (sb.sb_sectlog > 16 || (1U << sb.sb_sectlog) != secSz) return false;

        const uint16_t inoSz = Be16ToCpu(sb.sb_inodesize);
        if (!IsPowerOfTwo(inoSz) || inoSz < 256 || inoSz > 2048 || inoSz > blkSz) return false;

        const uint64_t dblocks = Be64ToCpu(sb.sb_dblocks);
        const uint32_t agBlks = Be32ToCpu(sb.sb_agblocks);
        const uint32_t agCnt = Be32ToCpu(sb.sb_agcount);
        if (dblocks == 0 || agBlks == 0 || agCnt == 0 || agCnt > MAX_AG_COUNT) return false;
        if (dblocks > (std::numeric_limits<uint64_t>::max)() / blkSz) return false;
        if (static_cast<uint64_t>(agBlks) * blkSz < 4ULL * secSz) return false;
        const uint64_t minBlocksForAgs = static_cast<uint64_t>(agCnt - 1U) * static_cast<uint64_t>(agBlks);
        const uint64_t maxBlocksForAgs = static_cast<uint64_t>(agCnt) * static_cast<uint64_t>(agBlks);
        if (dblocks <= minBlocksForAgs || dblocks > maxBlocksForAgs) return false;
        if (sb.sb_agblklog == 0 || sb.sb_agblklog >= 32 || (1ULL << sb.sb_agblklog) < agBlks) return false;
        if (sb.sb_inopblog >= 16 || (sb.sb_agblklog + sb.sb_inopblog) >= 64) return false;
        if ((1U << sb.sb_inopblog) != (blkSz / inoSz)) return false;
        if (sb.sb_dirblklog > 4 || (static_cast<uint64_t>(blkSz) << sb.sb_dirblklog) > 65536ULL) return false;
        if (Be64ToCpu(sb.sb_rootino) == 0) return false;

        return true;
    }

    static bool VerifySuperblockSector(std::span<const uint8_t> sec, XfsSuperBlock& outSb) noexcept {
        if (sec.size() < sizeof(XfsSuperBlock)) return false;
        std::memcpy(&outSb, sec.data(), sizeof(XfsSuperBlock));
        if (!ValidateSuperblockGeometry(outSb)) return false;
        const uint16_t secSz = Be16ToCpu(outSb.sb_sectsize);
        if (sec.size() < secSz) return false;
        if ((Be16ToCpu(outSb.sb_versionnum) & 0x000FU) >= 5U) {
            if (!Crc32c::VerifyLittleEndian(sec.first(secSz), offsetof(XfsSuperBlock, sb_crc))) {
                return false;
            }
        }
        return true;
    }

    bool readAndVerifySuperblockAtLocked(uint64_t byteOffset, XfsSuperBlock& outSb,
                                         std::vector<uint8_t>& outSector) const {
        if (!device_) return false;
        std::vector<uint8_t> probe(512, 0);
        if (!device_->readBytes(byteOffset, probe.size(), probe.data())) return false;
        XfsSuperBlock tmp{};
        std::memcpy(&tmp, probe.data(), sizeof(XfsSuperBlock));
        if (!ValidateSuperblockGeometry(tmp)) return false;
        const uint16_t secSz = Be16ToCpu(tmp.sb_sectsize);
        outSector.assign(secSz, 0);
        if (secSz == 512) {
            outSector = std::move(probe);
        } else {
            if (!device_->readBytes(byteOffset, secSz, outSector.data())) return false;
        }
        return VerifySuperblockSector(outSector, outSb);
    }

    bool findValidBackupSuperblockLocked(const XfsSuperBlock* ag0Hint,
                                         XfsSuperBlock& outSb,
                                         std::vector<uint8_t>& outSector,
                                         uint32_t& outAgIndex) const {
        if (!device_) return false;
        const uint64_t devBytes = device_->getTotalBytes();

        // 1. If AG 0 had plausible geometry, check AG 1..min(agCount-1, 64) directly
        if (ag0Hint && ValidateSuperblockGeometry(*ag0Hint)) {
            const uint32_t blkSz = Be32ToCpu(ag0Hint->sb_blocksize);
            const uint32_t agBlks = Be32ToCpu(ag0Hint->sb_agblocks);
            const uint32_t agCnt = std::min<uint32_t>(Be32ToCpu(ag0Hint->sb_agcount), 64U);
            for (uint32_t ag = 1; ag < agCnt; ++ag) {
                const uint64_t off = static_cast<uint64_t>(ag) * agBlks * blkSz;
                if (off + sizeof(XfsSuperBlock) > devBytes) break;
                if (readAndVerifySuperblockAtLocked(off, outSb, outSector)) {
                    outAgIndex = ag;
                    return true;
                }
            }
        }

        // 2. Probe common (blockSize, agCount) geometries across AG 1..agCnt-1
        //    (recovers even if AG 0 and AG 1..k were wiped/corrupted)
        constexpr uint32_t candBlkSizes[] = {4096U, 512U, 1024U, 2048U, 8192U, 16384U};
        constexpr uint32_t candAgCounts[] = {4U, 2U, 3U, 8U, 16U, 32U};
        for (uint32_t blkSz : candBlkSizes) {
            const uint64_t totalBlks = devBytes / blkSz;
            if (totalBlks < 64) continue;
            for (uint32_t agCnt : candAgCounts) {
                const uint64_t agBlksList[2] = {
                    totalBlks / agCnt,
                    (totalBlks + agCnt - 1) / agCnt
                };
                for (uint64_t candAgBlks : agBlksList) {
                    if (candAgBlks < 32) continue;
                    const uint64_t agBytes = candAgBlks * blkSz;
                    for (uint32_t ag = 1; ag < agCnt; ++ag) {
                        const uint64_t off = static_cast<uint64_t>(ag) * agBytes;
                        if (off == 0 || off + 512 > devBytes) break;
                        if (readAndVerifySuperblockAtLocked(off, outSb, outSector)) {
                            const uint64_t expectedAgBytes = static_cast<uint64_t>(Be32ToCpu(outSb.sb_agblocks)) *
                                                             Be32ToCpu(outSb.sb_blocksize);
                            if (expectedAgBytes == agBytes && ag < Be32ToCpu(outSb.sb_agcount)) {
                                outAgIndex = ag;
                                return true;
                            }
                        }
                    }
                }
            }
        }

        // 3. Fallback linear scan on 4 KiB boundaries (up to 128 MiB) for non-standard AG sizes
        const uint64_t scanLimit = std::min<uint64_t>(devBytes, 128ULL * 1024 * 1024);
        constexpr size_t CHUNK_SZ = 1024 * 1024;
        std::vector<uint8_t> chunk;
        for (uint64_t base = 4096; base + 512 <= scanLimit; base += CHUNK_SZ) {
            const size_t toRead = static_cast<size_t>(std::min<uint64_t>(CHUNK_SZ, scanLimit - base));
            chunk.resize(toRead);
            if (!device_->readBytes(base, toRead, chunk.data())) break;
            for (size_t pos = 0; pos + 512 <= toRead; pos += 4096) {
                if (chunk[pos] == 'X' && chunk[pos + 1] == 'F' &&
                    chunk[pos + 2] == 'S' && chunk[pos + 3] == 'B') {
                    const uint64_t candOff = base + pos;
                    if (readAndVerifySuperblockAtLocked(candOff, outSb, outSector)) {
                        const uint64_t agBytes = static_cast<uint64_t>(Be32ToCpu(outSb.sb_agblocks)) *
                                                 Be32ToCpu(outSb.sb_blocksize);
                        if (agBytes > 0 && (candOff % agBytes) == 0) {
                            const uint64_t agIdx = candOff / agBytes;
                            if (agIdx >= 1 && agIdx < Be32ToCpu(outSb.sb_agcount)) {
                                outAgIndex = static_cast<uint32_t>(agIdx);
                                return true;
                            }
                        }
                    }
                }
            }
        }

        return false;
    }

    void unmountLocked() {
        if (mounted_ && device_ && !readOnly_) {
            device_->flush();
        }
        mounted_ = false;
        readOnly_ = true;
        allocatorReady_ = false;
        recoveredFromBackupSb_ = false;
        agState_.clear();
        std::memset(&sb_, 0, sizeof(sb_));
        label_.clear();
    }

    bool mountLocked(bool readOnly) {
        unmountLocked();
        if (!device_ || !device_->isOnline()) return false;
        readOnly_ = readOnly || device_->isReadOnly();

        // 1. Load & verify AG 0 primary superblock (including v5 Big-Endian CRC32C)
        XfsSuperBlock loadedSb{};
        std::vector<uint8_t> sbSec;
        bool ag0Ok = readAndVerifySuperblockAtLocked(0, loadedSb, sbSec);
        recoveredFromBackupSb_ = false;

        if (!ag0Ok) {
            // Read raw AG 0 hint to accelerate backup AG probing
            XfsSuperBlock ag0Hint{};
            std::vector<uint8_t> raw0(512, 0);
            const XfsSuperBlock* hintPtr = nullptr;
            if (device_->readBytes(0, raw0.size(), raw0.data())) {
                std::memcpy(&ag0Hint, raw0.data(), sizeof(ag0Hint));
                hintPtr = &ag0Hint;
            }
            uint32_t backupAg = 0;
            if (!findValidBackupSuperblockLocked(hintPtr, loadedSb, sbSec, backupAg)) {
                return false;
            }
            recoveredFromBackupSb_ = true;
        }

        sb_ = loadedSb;
        blockSize_ = Be32ToCpu(sb_.sb_blocksize);
        sectSize_ = Be16ToCpu(sb_.sb_sectsize);
        inodeSize_ = Be16ToCpu(sb_.sb_inodesize);
        totalBlocks_ = Be64ToCpu(sb_.sb_dblocks);
        rootIno_ = Be64ToCpu(sb_.sb_rootino);
        agBlocks_ = Be32ToCpu(sb_.sb_agblocks);
        agCount_ = Be32ToCpu(sb_.sb_agcount);
        totalBytes_ = device_->getTotalBytes();
        if (totalBytes_ == 0) {
            totalBytes_ = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        } else if (totalBlocks_ > totalBytes_ / blockSize_) {
            unmountLocked();
            return false;
        }

        char labelBuf[13]{0};
        std::memcpy(labelBuf, sb_.sb_fname, 12);
        size_t len = 0;
        while (len < 12 && labelBuf[len] != '\0') ++len;
        while (len > 0 && (labelBuf[len - 1] == ' ' || labelBuf[len - 1] == '\0')) --len;
        label_ = std::string(labelBuf, len);
        if (label_.empty()) label_ = "XFS Volume";

        // 2. Reconstruct AG allocator state strictly from on-disk AGF/AGI + AB3B/AB3C/IAB3 B+trees
        allocatorReady_ = loadAgAllocatorsLocked();
        if (!readOnly_ && !allocatorReady_) {
            // RW mount requires valid on-disk AG allocators
            unmountLocked();
            return false;
        }

        mounted_ = true;
        return true;
    }

    // ------------------------------------------------------------------------
    // On-Disk AG Short-Format B+tree Reader (AB3B, AB3C, IAB3)
    // ------------------------------------------------------------------------
    bool traverseShortBtreeLocked(uint32_t ag, uint32_t agbno, uint32_t expectedMagic,
                                  uint16_t expectedLevel,
                                  std::vector<FreeExtent>* outFreeExtents,
                                  std::vector<InoChunk>* outInoChunks,
                                  std::vector<uint32_t>* outChildBlocks,
                                  bool isRoot,
                                  std::unordered_set<uint64_t>& visitedBlocks) const {
        if (ag >= agCount_ || agbno >= agBlocks_ || expectedLevel > MAX_BTREE_LEVEL) return false;
        const uint64_t linearBlk = static_cast<uint64_t>(ag) * agBlocks_ + agbno;
        if (linearBlk >= totalBlocks_) return false;
        if (visitedBlocks.size() >= MAX_BTREE_BLOCKS || !visitedBlocks.insert(linearBlk).second) {
            return false;
        }

        std::vector<uint8_t> blk(blockSize_, 0);
        if (!device_->readBytes(linearBlk * blockSize_, blockSize_, blk.data())) return false;

        if (blk.size() < sizeof(XfsBtreeSblockV5)) return false;
        XfsBtreeSblockV5 hdr{};
        std::memcpy(&hdr, blk.data(), sizeof(hdr));

        if (Be32ToCpu(hdr.bb_magic) != expectedMagic) return false;
        if (Be16ToCpu(hdr.bb_level) != expectedLevel) return false;
        if (Be32ToCpu(hdr.bb_owner) != ag) return false;
        if (!IsUuidZero(metaUuid()) && std::memcmp(hdr.bb_uuid, metaUuid(), 16) != 0) return false;
        const uint64_t expectedDaddr = linearBlk * (blockSize_ / 512ULL);
        if (Be64ToCpu(hdr.bb_blkno) != expectedDaddr) return false;
        if (!Crc32c::VerifyLittleEndian(blk, offsetof(XfsBtreeSblockV5, bb_crc))) return false;

        if (!isRoot && outChildBlocks) {
            outChildBlocks->push_back(agbno);
        }

        const uint16_t numrecs = Be16ToCpu(hdr.bb_numrecs);
        const size_t payloadBytes = blockSize_ - sizeof(XfsBtreeSblockV5);

        if (expectedLevel == 0) {
            if (expectedMagic == XFS_ABTB_CRC_MAGIC || expectedMagic == XFS_ABTC_CRC_MAGIC) {
                const size_t maxRecs = payloadBytes / sizeof(XfsAllocRec);
                if (numrecs > maxRecs) return false;
                if (outFreeExtents) {
                    for (uint16_t i = 0; i < numrecs; ++i) {
                        XfsAllocRec rec{};
                        std::memcpy(&rec, blk.data() + sizeof(hdr) + static_cast<size_t>(i) * sizeof(rec), sizeof(rec));
                        const uint32_t start = Be32ToCpu(rec.ar_startblock);
                        const uint32_t cnt = Be32ToCpu(rec.ar_blockcount);
                        if (cnt == 0 || start >= agBlocks_ || cnt > agBlocks_ - start) return false;
                        outFreeExtents->push_back({start, cnt});
                    }
                }
                return true;
            }
            if (expectedMagic == XFS_IBT_CRC_MAGIC) {
                const size_t maxRecs = payloadBytes / sizeof(XfsInobtRec);
                if (numrecs > maxRecs) return false;
                if (outInoChunks) {
                    const bool spinodes = hasSpinodes();
                    const uint32_t inopblock = blockSize_ / inodeSize_;
                    for (uint16_t i = 0; i < numrecs; ++i) {
                        XfsInobtRec rec{};
                        std::memcpy(&rec, blk.data() + sizeof(hdr) + static_cast<size_t>(i) * sizeof(rec), sizeof(rec));
                        InoChunk ch{};
                        ch.startIno = Be32ToCpu(rec.ir_startino);
                        if ((ch.startIno >> sb_.sb_inopblog) >= agBlocks_) return false;
                        if (inopblock > 0 && (ch.startIno % inopblock) != 0) return false;
                        const uint32_t rawWord = Be32ToCpu(rec.ir_freecount);
                        if (spinodes) {
                            ch.holeMask = static_cast<uint16_t>((rawWord >> 16) & 0xFFFFU);
                            ch.count = static_cast<uint8_t>((rawWord >> 8) & 0xFFU);
                            ch.freeCount = static_cast<uint32_t>(rawWord & 0xFFU);
                            if (ch.count > 64 || ch.freeCount > ch.count) return false;
                        } else {
                            ch.holeMask = 0;
                            ch.count = 64;
                            ch.freeCount = rawWord;
                            if (ch.freeCount > 64) return false;
                        }
                        ch.freeMask = Be64ToCpu(rec.ir_free);
                        outInoChunks->push_back(ch);
                    }
                }
                return true;
            }
            return false;
        }

        // Internal node
        const size_t keySize = (expectedMagic == XFS_ABTC_CRC_MAGIC) ? sizeof(XfsAllocRec) : sizeof(uint32_t);
        const size_t maxNodeRecs = payloadBytes / (keySize + sizeof(uint32_t));
        if (numrecs == 0 || numrecs > maxNodeRecs) return false;
        const size_t ptrsOff = sizeof(XfsBtreeSblockV5) + maxNodeRecs * keySize;
        for (uint16_t i = 0; i < numrecs; ++i) {
            uint32_t rawPtr = 0;
            std::memcpy(&rawPtr, blk.data() + ptrsOff + static_cast<size_t>(i) * sizeof(uint32_t), sizeof(rawPtr));
            const uint32_t childAgbno = Be32ToCpu(rawPtr);
            if (!traverseShortBtreeLocked(ag, childAgbno, expectedMagic,
                                          static_cast<uint16_t>(expectedLevel - 1),
                                          outFreeExtents, outInoChunks, outChildBlocks, false,
                                          visitedBlocks)) {
                return false;
            }
        }
        return true;
    }

    bool traverseShortBtreeLocked(uint32_t ag, uint32_t agbno, uint32_t expectedMagic,
                                  uint16_t expectedLevel,
                                  std::vector<FreeExtent>* outFreeExtents,
                                  std::vector<InoChunk>* outInoChunks,
                                  std::vector<uint32_t>* outChildBlocks,
                                  bool isRoot) const {
        std::unordered_set<uint64_t> visited;
        return traverseShortBtreeLocked(ag, agbno, expectedMagic, expectedLevel,
                                        outFreeExtents, outInoChunks, outChildBlocks, isRoot, visited);
    }

    bool loadAgAllocatorsLocked() {
        agState_.clear();
        if (agCount_ == 0 || agCount_ > MAX_SCRUB_AGS) return false;
        agState_.resize(agCount_);

        const uint64_t volBytes = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        for (uint32_t ag = 0; ag < agCount_; ++ag) {
            const uint64_t agBaseByte = static_cast<uint64_t>(ag) * agBlocks_ * blockSize_;
            if (agBaseByte + 3ULL * sectSize_ > volBytes) return false;

            std::vector<uint8_t> agfSec(sectSize_, 0);
            std::vector<uint8_t> agiSec(sectSize_, 0);
            if (!device_->readBytes(agBaseByte + sectSize_, sectSize_, agfSec.data())) return false;
            if (!device_->readBytes(agBaseByte + 2ULL * sectSize_, sectSize_, agiSec.data())) return false;

            XfsAgf agf{};
            XfsAgi agi{};
            std::memcpy(&agf, agfSec.data(), sizeof(agf));
            std::memcpy(&agi, agiSec.data(), sizeof(agi));

            if (Be32ToCpu(agf.agf_magicnum) != XFS_AGF_MAGIC || Be32ToCpu(agf.agf_seqno) != ag) return false;
            if (Be32ToCpu(agi.agi_magicnum) != XFS_AGI_MAGIC || Be32ToCpu(agi.agi_seqno) != ag) return false;
            if (isV5()) {
                if (!Crc32c::VerifyLittleEndian(agfSec, offsetof(XfsAgf, agf_crc))) return false;
                if (!Crc32c::VerifyLittleEndian(agiSec, offsetof(XfsAgi, agi_crc))) return false;
            }

            AgRuntimeState& st = agState_[ag];
            st.length = Be32ToCpu(agf.agf_length);
            st.bnoRoot = Be32ToCpu(agf.agf_roots[0]);
            st.cntRoot = Be32ToCpu(agf.agf_roots[1]);
            st.bnoLevel = Be32ToCpu(agf.agf_levels[0]);
            st.cntLevel = Be32ToCpu(agf.agf_levels[1]);
            st.flFirst = Be32ToCpu(agf.agf_flfirst);
            st.flLast = Be32ToCpu(agf.agf_fllast);
            st.flCount = Be32ToCpu(agf.agf_flcount);
            st.freeBlocks = Be32ToCpu(agf.agf_freeblks);
            st.longestFree = Be32ToCpu(agf.agf_longest);
            st.inoRoot = Be32ToCpu(agi.agi_root);
            st.inoLevel = Be32ToCpu(agi.agi_level);
            st.inoCount = Be32ToCpu(agi.agi_count);
            st.inoFreeCount = Be32ToCpu(agi.agi_freecount);
            st.newIno = Be32ToCpu(agi.agi_newino);

            // External synthetic read-only images may have zero roots/levels; also guard against 32->16 level truncation
            if (st.length == 0 || st.length > agBlocks_ ||
                static_cast<uint64_t>(ag) * agBlocks_ + st.length > totalBlocks_) {
                return false;
            }
            if (st.bnoRoot == 0 || st.bnoLevel == 0 || st.bnoLevel > MAX_BTREE_LEVEL + 1U ||
                st.cntRoot == 0 || st.cntLevel == 0 || st.cntLevel > MAX_BTREE_LEVEL + 1U ||
                st.inoRoot == 0 || st.inoLevel == 0 || st.inoLevel > MAX_BTREE_LEVEL + 1U) {
                return false;
            }

            if (!traverseShortBtreeLocked(ag, st.bnoRoot, XFS_ABTB_CRC_MAGIC,
                                          static_cast<uint16_t>(st.bnoLevel - 1),
                                          &st.freeExtents, nullptr, &st.bnoChildBlocks, true)) {
                return false;
            }
            if (!traverseShortBtreeLocked(ag, st.cntRoot, XFS_ABTC_CRC_MAGIC,
                                          static_cast<uint16_t>(st.cntLevel - 1),
                                          nullptr, nullptr, &st.cntChildBlocks, true)) {
                return false;
            }
            if (!traverseShortBtreeLocked(ag, st.inoRoot, XFS_IBT_CRC_MAGIC,
                                          static_cast<uint16_t>(st.inoLevel - 1),
                                          nullptr, &st.inoChunks, &st.inoChildBlocks, true)) {
                return false;
            }

            // Ensure sorted order
            std::sort(st.freeExtents.begin(), st.freeExtents.end(),
                      [](const FreeExtent& a, const FreeExtent& b) { return a.agbno < b.agbno; });
            std::sort(st.inoChunks.begin(), st.inoChunks.end(),
                      [](const InoChunk& a, const InoChunk& b) { return a.startIno < b.startIno; });
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Persist Superblock Across AG 0..N-1 (Big-Endian + CRC32C)
    // ------------------------------------------------------------------------
    bool syncSuperblocksLocked() {
        if (!device_ || readOnly_) return false;
        std::vector<uint8_t> sbSec(sectSize_, 0);
        std::memcpy(sbSec.data(), &sb_, sizeof(sb_));
        if (isV5()) {
            Crc32c::StampLittleEndian(sbSec, offsetof(XfsSuperBlock, sb_crc));
            std::memcpy(&sb_, sbSec.data(), sizeof(sb_));
        }

        const uint32_t syncCount = std::min<uint32_t>(agCount_, 64U);
        for (uint32_t ag = 0; ag < syncCount; ++ag) {
            const uint64_t off = static_cast<uint64_t>(ag) * agBlocks_ * blockSize_;
            if (!device_->writeBytes(off, sectSize_, sbSec.data())) return false;
        }
        recoveredFromBackupSb_ = false;
        return true;
    }

    static void CoalesceFreeExtents(std::vector<FreeExtent>& exts) {
        if (exts.size() <= 1) return;
        std::sort(exts.begin(), exts.end(),
                  [](const FreeExtent& a, const FreeExtent& b) { return a.agbno < b.agbno; });
        size_t w = 0;
        for (size_t i = 0; i < exts.size(); ++i) {
            if (exts[i].count == 0) continue;
            if (w > 0 && exts[w - 1].agbno + exts[w - 1].count == exts[i].agbno) {
                exts[w - 1].count += exts[i].count;
            } else {
                exts[w++] = exts[i];
            }
        }
        exts.resize(w);
    }

    static bool PopSingleAgBlockFromFreeList(std::vector<FreeExtent>& exts, uint32_t& outAgbno) {
        for (auto it = exts.begin(); it != exts.end(); ++it) {
            if (it->count > 0) {
                outAgbno = it->agbno;
                it->agbno += 1;
                it->count -= 1;
                if (it->count == 0) exts.erase(it);
                return true;
            }
        }
        return false;
    }

    bool writeAllocBtreeLocked(uint32_t ag, uint32_t rootAgbno, uint32_t magic,
                               const std::vector<FreeExtent>& sortedRecs,
                               const std::vector<uint32_t>& childBlocks,
                               uint32_t& outLevel) {
        const uint64_t agLinearBase = static_cast<uint64_t>(ag) * agBlocks_;
        const size_t payloadBytes = blockSize_ - sizeof(XfsBtreeSblockV5);
        const size_t maxLeafRecs = payloadBytes / sizeof(XfsAllocRec);

        if (sortedRecs.size() <= maxLeafRecs && childBlocks.empty()) {
            std::vector<uint8_t> blk(blockSize_, 0);
            XfsBtreeSblockV5 hdr{};
            hdr.bb_magic = CpuToBe32(magic);
            hdr.bb_level = CpuToBe16(0);
            hdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(sortedRecs.size()));
            hdr.bb_leftsib = CpuToBe32(XFS_NULLAGBLOCK);
            hdr.bb_rightsib = CpuToBe32(XFS_NULLAGBLOCK);
            hdr.bb_blkno = CpuToBe64((agLinearBase + rootAgbno) * (blockSize_ / 512ULL));
            std::memcpy(hdr.bb_uuid, metaUuid(), 16);
            hdr.bb_owner = CpuToBe32(ag);
            std::memcpy(blk.data(), &hdr, sizeof(hdr));
            for (size_t i = 0; i < sortedRecs.size(); ++i) {
                XfsAllocRec r{ CpuToBe32(sortedRecs[i].agbno), CpuToBe32(sortedRecs[i].count) };
                std::memcpy(blk.data() + sizeof(hdr) + i * sizeof(r), &r, sizeof(r));
            }
            Crc32c::StampLittleEndian(blk, offsetof(XfsBtreeSblockV5, bb_crc));
            outLevel = 1;
            return device_->writeBytes((agLinearBase + rootAgbno) * blockSize_, blockSize_, blk.data());
        }

        // 2-level B+tree (supports up to 336 * 505 = 169,680 free fragments per AG)
        const size_t numLeaves = childBlocks.size();
        const size_t keySize = (magic == XFS_ABTC_CRC_MAGIC) ? sizeof(XfsAllocRec) : sizeof(uint32_t);
        const size_t maxNodeRecs = payloadBytes / (keySize + sizeof(uint32_t));
        if (numLeaves == 0 || numLeaves > maxNodeRecs || sortedRecs.empty()) return false;
        if (sortedRecs.size() > numLeaves * maxLeafRecs) return false;

        std::vector<uint8_t> rootBlk(blockSize_, 0);
        XfsBtreeSblockV5 rhdr{};
        rhdr.bb_magic = CpuToBe32(magic);
        rhdr.bb_level = CpuToBe16(1);
        rhdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(numLeaves));
        rhdr.bb_leftsib = CpuToBe32(XFS_NULLAGBLOCK);
        rhdr.bb_rightsib = CpuToBe32(XFS_NULLAGBLOCK);
        rhdr.bb_blkno = CpuToBe64((agLinearBase + rootAgbno) * (blockSize_ / 512ULL));
        std::memcpy(rhdr.bb_uuid, metaUuid(), 16);
        rhdr.bb_owner = CpuToBe32(ag);
        std::memcpy(rootBlk.data(), &rhdr, sizeof(rhdr));

        const size_t ptrsOff = sizeof(XfsBtreeSblockV5) + maxNodeRecs * keySize;
        size_t idx = 0;
        for (size_t l = 0; l < numLeaves; ++l) {
            if (idx >= sortedRecs.size()) return false;
            const size_t remLeaves = numLeaves - l;
            const size_t remRecs = sortedRecs.size() - idx;
            const size_t count = std::min<size_t>(maxLeafRecs, (remRecs + remLeaves - 1) / remLeaves);
            if (count == 0) return false;
            std::vector<uint8_t> leafBlk(blockSize_, 0);
            XfsBtreeSblockV5 lhdr{};
            lhdr.bb_magic = CpuToBe32(magic);
            lhdr.bb_level = CpuToBe16(0);
            lhdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(count));
            lhdr.bb_leftsib = CpuToBe32(l > 0 ? childBlocks[l - 1] : XFS_NULLAGBLOCK);
            lhdr.bb_rightsib = CpuToBe32(l + 1 < numLeaves ? childBlocks[l + 1] : XFS_NULLAGBLOCK);
            lhdr.bb_blkno = CpuToBe64((agLinearBase + childBlocks[l]) * (blockSize_ / 512ULL));
            std::memcpy(lhdr.bb_uuid, metaUuid(), 16);
            lhdr.bb_owner = CpuToBe32(ag);
            std::memcpy(leafBlk.data(), &lhdr, sizeof(lhdr));

            for (size_t i = 0; i < count; ++i) {
                const auto& fe = sortedRecs[idx + i];
                XfsAllocRec r{ CpuToBe32(fe.agbno), CpuToBe32(fe.count) };
                std::memcpy(leafBlk.data() + sizeof(lhdr) + i * sizeof(r), &r, sizeof(r));
            }
            Crc32c::StampLittleEndian(leafBlk, offsetof(XfsBtreeSblockV5, bb_crc));
            if (!device_->writeBytes((agLinearBase + childBlocks[l]) * blockSize_, blockSize_, leafBlk.data())) {
                return false;
            }

            if (magic == XFS_ABTC_CRC_MAGIC) {
                XfsAllocRec k{ CpuToBe32(sortedRecs[idx].agbno), CpuToBe32(sortedRecs[idx].count) };
                std::memcpy(rootBlk.data() + sizeof(rhdr) + l * sizeof(k), &k, sizeof(k));
            } else {
                uint32_t k = CpuToBe32(sortedRecs[idx].agbno);
                std::memcpy(rootBlk.data() + sizeof(rhdr) + l * sizeof(k), &k, sizeof(k));
            }
            uint32_t ptrBe = CpuToBe32(childBlocks[l]);
            std::memcpy(rootBlk.data() + ptrsOff + l * sizeof(ptrBe), &ptrBe, sizeof(ptrBe));

            idx += count;
        }
        if (idx != sortedRecs.size()) return false;

        Crc32c::StampLittleEndian(rootBlk, offsetof(XfsBtreeSblockV5, bb_crc));
        outLevel = 2;
        return device_->writeBytes((agLinearBase + rootAgbno) * blockSize_, blockSize_, rootBlk.data());
    }

    bool persistAgFreeSpaceLocked(uint32_t ag) {
        if (ag >= agState_.size() || !device_ || readOnly_) return false;
        AgRuntimeState& st = agState_[ag];

        // Reclaim any old dynamic btree child blocks before recomputing tree shape
        for (uint32_t b : st.bnoChildBlocks) st.freeExtents.push_back({b, 1});
        for (uint32_t b : st.cntChildBlocks) st.freeExtents.push_back({b, 1});
        st.bnoChildBlocks.clear();
        st.cntChildBlocks.clear();
        CoalesceFreeExtents(st.freeExtents);

        const size_t maxLeafRecs = (blockSize_ - sizeof(XfsBtreeSblockV5)) / sizeof(XfsAllocRec);
        // Iteratively converge child leaf count so AB3B & AB3C cover 100% of freeExtents with 0 dropped/empty leaves
        for (int iter = 0; iter < 8; ++iter) {
            const size_t needed = (st.freeExtents.size() > maxLeafRecs)
                ? ((st.freeExtents.size() + maxLeafRecs - 1) / maxLeafRecs)
                : 0U;
            if (needed == st.bnoChildBlocks.size() && needed == st.cntChildBlocks.size()) {
                break;
            }
            while (st.bnoChildBlocks.size() < needed) {
                uint32_t b = 0;
                if (!PopSingleAgBlockFromFreeList(st.freeExtents, b)) return false;
                st.bnoChildBlocks.push_back(b);
            }
            while (st.cntChildBlocks.size() < needed) {
                uint32_t b = 0;
                if (!PopSingleAgBlockFromFreeList(st.freeExtents, b)) return false;
                st.cntChildBlocks.push_back(b);
            }
            while (st.bnoChildBlocks.size() > needed) {
                st.freeExtents.push_back({st.bnoChildBlocks.back(), 1});
                st.bnoChildBlocks.pop_back();
            }
            while (st.cntChildBlocks.size() > needed) {
                st.freeExtents.push_back({st.cntChildBlocks.back(), 1});
                st.cntChildBlocks.pop_back();
            }
            CoalesceFreeExtents(st.freeExtents);
        }
        // Final safety check: if returning blocks pushed freeExtents slightly above capacity, allocate extra leaf(s)
        if (st.freeExtents.size() > maxLeafRecs || !st.bnoChildBlocks.empty()) {
            const size_t needed = std::max<size_t>(1U, (st.freeExtents.size() + maxLeafRecs - 1) / maxLeafRecs);
            while (st.bnoChildBlocks.size() < needed) {
                uint32_t b = 0;
                if (!PopSingleAgBlockFromFreeList(st.freeExtents, b)) return false;
                st.bnoChildBlocks.push_back(b);
            }
            while (st.cntChildBlocks.size() < needed) {
                uint32_t b = 0;
                if (!PopSingleAgBlockFromFreeList(st.freeExtents, b)) return false;
                st.cntChildBlocks.push_back(b);
            }
            CoalesceFreeExtents(st.freeExtents);
        }

        // Write AB3B (sorted by agbno)
        if (!writeAllocBtreeLocked(ag, st.bnoRoot, XFS_ABTB_CRC_MAGIC, st.freeExtents, st.bnoChildBlocks, st.bnoLevel)) {
            return false;
        }

        // Write AB3C (sorted by blockcount, then agbno)
        std::vector<FreeExtent> cntSorted = st.freeExtents;
        std::sort(cntSorted.begin(), cntSorted.end(), [](const FreeExtent& a, const FreeExtent& b) {
            return (a.count != b.count) ? (a.count < b.count) : (a.agbno < b.agbno);
        });
        if (!writeAllocBtreeLocked(ag, st.cntRoot, XFS_ABTC_CRC_MAGIC, cntSorted, st.cntChildBlocks, st.cntLevel)) {
            return false;
        }

        uint32_t freeSum = 0;
        uint32_t longest = 0;
        for (const auto& fe : st.freeExtents) {
            freeSum += fe.count;
            if (fe.count > longest) longest = fe.count;
        }
        st.freeBlocks = freeSum;
        st.longestFree = longest;

        // Write AGF (CRC32C-sealed)
        const uint64_t agBaseByte = static_cast<uint64_t>(ag) * agBlocks_ * blockSize_;
        std::vector<uint8_t> agfSec(sectSize_, 0);
        XfsAgf agf{};
        agf.agf_magicnum = CpuToBe32(XFS_AGF_MAGIC);
        agf.agf_versionnum = CpuToBe32(1);
        agf.agf_seqno = CpuToBe32(ag);
        agf.agf_length = CpuToBe32(st.length);
        agf.agf_roots[0] = CpuToBe32(st.bnoRoot);
        agf.agf_roots[1] = CpuToBe32(st.cntRoot);
        agf.agf_levels[0] = CpuToBe32(st.bnoLevel);
        agf.agf_levels[1] = CpuToBe32(st.cntLevel);
        agf.agf_flfirst = CpuToBe32(st.flFirst);
        agf.agf_fllast = CpuToBe32(st.flLast);
        agf.agf_flcount = CpuToBe32(st.flCount);
        agf.agf_freeblks = CpuToBe32(st.freeBlocks);
        agf.agf_longest = CpuToBe32(st.longestFree);
        agf.agf_btreeblks = CpuToBe32(static_cast<uint32_t>(st.bnoChildBlocks.size() + st.cntChildBlocks.size()));
        std::memcpy(agf.agf_uuid, metaUuid(), 16);
        std::memcpy(agfSec.data(), &agf, sizeof(agf));
        Crc32c::StampLittleEndian(agfSec, offsetof(XfsAgf, agf_crc));
        if (!device_->writeBytes(agBaseByte + sectSize_, sectSize_, agfSec.data())) return false;

        uint64_t globalFree = 0;
        for (const auto& a : agState_) {
            globalFree += static_cast<uint64_t>(a.freeBlocks) + a.flCount +
                          a.bnoChildBlocks.size() + a.cntChildBlocks.size();
        }
        sb_.sb_fdblocks = CpuToBe64(globalFree);
        return syncSuperblocksLocked();
    }

    bool persistAgInobtLocked(uint32_t ag) {
        if (ag >= agState_.size() || !device_ || readOnly_) return false;
        AgRuntimeState& st = agState_[ag];
        std::sort(st.inoChunks.begin(), st.inoChunks.end(),
                  [](const InoChunk& a, const InoChunk& b) { return a.startIno < b.startIno; });

        const uint64_t agLinearBase = static_cast<uint64_t>(ag) * agBlocks_;
        const size_t payloadBytes = blockSize_ - sizeof(XfsBtreeSblockV5);
        const size_t maxLeafRecs = payloadBytes / sizeof(XfsInobtRec);

        if (st.inoChunks.size() <= maxLeafRecs) {
            // Reclaim any dynamic child blocks if shrunk
            if (!st.inoChildBlocks.empty()) {
                for (uint32_t b : st.inoChildBlocks) st.freeExtents.push_back({b, 1});
                st.inoChildBlocks.clear();
                if (!persistAgFreeSpaceLocked(ag)) return false;
            }
            std::vector<uint8_t> blk(blockSize_, 0);
            XfsBtreeSblockV5 hdr{};
            hdr.bb_magic = CpuToBe32(XFS_IBT_CRC_MAGIC);
            hdr.bb_level = CpuToBe16(0);
            hdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(st.inoChunks.size()));
            hdr.bb_leftsib = CpuToBe32(XFS_NULLAGBLOCK);
            hdr.bb_rightsib = CpuToBe32(XFS_NULLAGBLOCK);
            hdr.bb_blkno = CpuToBe64((agLinearBase + st.inoRoot) * (blockSize_ / 512ULL));
            std::memcpy(hdr.bb_uuid, metaUuid(), 16);
            hdr.bb_owner = CpuToBe32(ag);
            std::memcpy(blk.data(), &hdr, sizeof(hdr));
            const bool spinodes = hasSpinodes();
            auto packInobtRec = [spinodes](const InoChunk& ch) -> XfsInobtRec {
                const uint32_t word = spinodes
                    ? ((static_cast<uint32_t>(ch.holeMask) << 16) |
                       (static_cast<uint32_t>(ch.count) << 8) |
                       (ch.freeCount & 0xFFU))
                    : ch.freeCount;
                return XfsInobtRec{ CpuToBe32(ch.startIno), CpuToBe32(word), CpuToBe64(ch.freeMask) };
            };
            for (size_t i = 0; i < st.inoChunks.size(); ++i) {
                XfsInobtRec r = packInobtRec(st.inoChunks[i]);
                std::memcpy(blk.data() + sizeof(hdr) + i * sizeof(r), &r, sizeof(r));
            }
            Crc32c::StampLittleEndian(blk, offsetof(XfsBtreeSblockV5, bb_crc));
            st.inoLevel = 1;
            if (!device_->writeBytes((agLinearBase + st.inoRoot) * blockSize_, blockSize_, blk.data())) {
                return false;
            }
        } else {
            const size_t leavesNeeded = (st.inoChunks.size() + maxLeafRecs - 1) / maxLeafRecs;
            const size_t maxNodeRecs = payloadBytes / (sizeof(uint32_t) + sizeof(uint32_t));
            if (leavesNeeded > maxNodeRecs) return false;
            bool freeSpaceChanged = false;
            while (st.inoChildBlocks.size() < leavesNeeded) {
                uint32_t b = 0;
                if (!PopSingleAgBlockFromFreeList(st.freeExtents, b)) return false;
                st.inoChildBlocks.push_back(b);
                freeSpaceChanged = true;
            }
            while (st.inoChildBlocks.size() > leavesNeeded) {
                st.freeExtents.push_back({st.inoChildBlocks.back(), 1});
                st.inoChildBlocks.pop_back();
                freeSpaceChanged = true;
            }
            if (freeSpaceChanged) {
                if (!persistAgFreeSpaceLocked(ag)) return false;
            }

            std::vector<uint8_t> rootBlk(blockSize_, 0);
            XfsBtreeSblockV5 rhdr{};
            rhdr.bb_magic = CpuToBe32(XFS_IBT_CRC_MAGIC);
            rhdr.bb_level = CpuToBe16(1);
            rhdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(leavesNeeded));
            rhdr.bb_leftsib = CpuToBe32(XFS_NULLAGBLOCK);
            rhdr.bb_rightsib = CpuToBe32(XFS_NULLAGBLOCK);
            rhdr.bb_blkno = CpuToBe64((agLinearBase + st.inoRoot) * (blockSize_ / 512ULL));
            std::memcpy(rhdr.bb_uuid, metaUuid(), 16);
            rhdr.bb_owner = CpuToBe32(ag);
            std::memcpy(rootBlk.data(), &rhdr, sizeof(rhdr));

            const size_t ptrsOff = sizeof(XfsBtreeSblockV5) + maxNodeRecs * sizeof(uint32_t);
            size_t idx = 0;
            for (size_t l = 0; l < leavesNeeded; ++l) {
                const size_t cnt = std::min<size_t>(maxLeafRecs, st.inoChunks.size() - idx);
                std::vector<uint8_t> leafBlk(blockSize_, 0);
                XfsBtreeSblockV5 lhdr{};
                lhdr.bb_magic = CpuToBe32(XFS_IBT_CRC_MAGIC);
                lhdr.bb_level = CpuToBe16(0);
                lhdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(cnt));
                lhdr.bb_leftsib = CpuToBe32(l > 0 ? st.inoChildBlocks[l - 1] : XFS_NULLAGBLOCK);
                lhdr.bb_rightsib = CpuToBe32(l + 1 < leavesNeeded ? st.inoChildBlocks[l + 1] : XFS_NULLAGBLOCK);
                lhdr.bb_blkno = CpuToBe64((agLinearBase + st.inoChildBlocks[l]) * (blockSize_ / 512ULL));
                std::memcpy(lhdr.bb_uuid, metaUuid(), 16);
                lhdr.bb_owner = CpuToBe32(ag);
                std::memcpy(leafBlk.data(), &lhdr, sizeof(lhdr));

                const bool spinodes = hasSpinodes();
                for (size_t i = 0; i < cnt; ++i) {
                    const auto& ch = st.inoChunks[idx + i];
                    const uint32_t word = spinodes
                        ? ((static_cast<uint32_t>(ch.holeMask) << 16) |
                           (static_cast<uint32_t>(ch.count) << 8) |
                           (ch.freeCount & 0xFFU))
                        : ch.freeCount;
                    XfsInobtRec r{ CpuToBe32(ch.startIno), CpuToBe32(word), CpuToBe64(ch.freeMask) };
                    std::memcpy(leafBlk.data() + sizeof(lhdr) + i * sizeof(r), &r, sizeof(r));
                }
                Crc32c::StampLittleEndian(leafBlk, offsetof(XfsBtreeSblockV5, bb_crc));
                if (!device_->writeBytes((agLinearBase + st.inoChildBlocks[l]) * blockSize_, blockSize_, leafBlk.data())) {
                    return false;
                }

                uint32_t kBe = CpuToBe32(st.inoChunks[idx].startIno);
                uint32_t pBe = CpuToBe32(st.inoChildBlocks[l]);
                std::memcpy(rootBlk.data() + sizeof(rhdr) + l * sizeof(uint32_t), &kBe, 4);
                std::memcpy(rootBlk.data() + ptrsOff + l * sizeof(uint32_t), &pBe, 4);
                idx += cnt;
            }
            Crc32c::StampLittleEndian(rootBlk, offsetof(XfsBtreeSblockV5, bb_crc));
            st.inoLevel = 2;
            if (!device_->writeBytes((agLinearBase + st.inoRoot) * blockSize_, blockSize_, rootBlk.data())) {
                return false;
            }
        }

        uint32_t totalI = 0;
        uint32_t freeI = 0;
        for (const auto& ch : st.inoChunks) {
            totalI += ch.count;
            freeI += ch.freeCount;
        }
        st.inoCount = totalI;
        st.inoFreeCount = freeI;

        // Write AGI (CRC32C-sealed)
        const uint64_t agBaseByte = static_cast<uint64_t>(ag) * agBlocks_ * blockSize_;
        std::vector<uint8_t> agiSec(sectSize_, 0);
        XfsAgi agi{};
        agi.agi_magicnum = CpuToBe32(XFS_AGI_MAGIC);
        agi.agi_versionnum = CpuToBe32(1);
        agi.agi_seqno = CpuToBe32(ag);
        agi.agi_length = CpuToBe32(st.length);
        agi.agi_count = CpuToBe32(st.inoCount);
        agi.agi_root = CpuToBe32(st.inoRoot);
        agi.agi_level = CpuToBe32(st.inoLevel);
        agi.agi_freecount = CpuToBe32(st.inoFreeCount);
        agi.agi_newino = CpuToBe32(st.newIno);
        agi.agi_dirino = CpuToBe32(XFS_NULLAGINO);
        for (uint32_t& u : agi.agi_unlinked) u = CpuToBe32(XFS_NULLAGINO);
        std::memcpy(agi.agi_uuid, metaUuid(), 16);
        std::memcpy(agiSec.data(), &agi, sizeof(agi));
        Crc32c::StampLittleEndian(agiSec, offsetof(XfsAgi, agi_crc));
        if (!device_->writeBytes(agBaseByte + 2ULL * sectSize_, sectSize_, agiSec.data())) return false;

        uint64_t globalIcount = 0, globalIfree = 0;
        for (const auto& a : agState_) {
            globalIcount += a.inoCount;
            globalIfree += a.inoFreeCount;
        }
        sb_.sb_icount = CpuToBe64(globalIcount);
        sb_.sb_ifree = CpuToBe64(globalIfree);
        return syncSuperblocksLocked();
    }

    // ------------------------------------------------------------------------
    // Block & Inode Allocation / Freeing (Directly Persisted to AB3B/AB3C/IAB3)
    // ------------------------------------------------------------------------
    bool allocBlocksLocked(uint32_t requestedCount, uint32_t preferredAg,
                           uint64_t& outLinearBlock, uint32_t& outActualCount,
                           bool contiguousRequired = false) {
        if (!allocatorReady_ || readOnly_ || requestedCount == 0 || agCount_ == 0) return false;
        preferredAg %= agCount_;

        // Pass 1: Look for an extent >= requestedCount (starting at preferredAg)
        for (uint32_t step = 0; step < agCount_; ++step) {
            const uint32_t ag = (preferredAg + step) % agCount_;
            auto& exts = agState_[ag].freeExtents;
            for (auto it = exts.begin(); it != exts.end(); ++it) {
                if (it->count >= requestedCount) {
                    const uint32_t startAgbno = it->agbno;
                    it->agbno += requestedCount;
                    it->count -= requestedCount;
                    if (it->count == 0) exts.erase(it);
                    if (!persistAgFreeSpaceLocked(ag)) return false;
                    outLinearBlock = static_cast<uint64_t>(ag) * agBlocks_ + startAgbno;
                    outActualCount = requestedCount;
                    return true;
                }
            }
        }

        if (contiguousRequired) return false;

        // Pass 2: Take the largest available extent in preferredAg (or any AG)
        for (uint32_t step = 0; step < agCount_; ++step) {
            const uint32_t ag = (preferredAg + step) % agCount_;
            auto& exts = agState_[ag].freeExtents;
            if (exts.empty()) continue;
            auto bestIt = std::max_element(exts.begin(), exts.end(),
                                           [](const FreeExtent& a, const FreeExtent& b) { return a.count < b.count; });
            if (bestIt != exts.end() && bestIt->count > 0) {
                const uint32_t take = std::min<uint32_t>(requestedCount, bestIt->count);
                const uint32_t startAgbno = bestIt->agbno;
                bestIt->agbno += take;
                bestIt->count -= take;
                if (bestIt->count == 0) exts.erase(bestIt);
                if (!persistAgFreeSpaceLocked(ag)) return false;
                outLinearBlock = static_cast<uint64_t>(ag) * agBlocks_ + startAgbno;
                outActualCount = take;
                return true;
            }
        }
        return false;
    }

    bool freeLinearBlocksLocked(uint64_t linearBlock, uint32_t count) {
        if (!allocatorReady_ || readOnly_ || count == 0 || agBlocks_ == 0) return false;
        if (linearBlock >= totalBlocks_ || count > totalBlocks_ - linearBlock) return false;
        const uint32_t ag = static_cast<uint32_t>(linearBlock / agBlocks_);
        const uint32_t agbno = static_cast<uint32_t>(linearBlock % agBlocks_);
        if (ag >= agCount_ || agbno + count > agState_[ag].length) return false;

        auto& exts = agState_[ag].freeExtents;
        // Double-free guard
        for (const auto& e : exts) {
            if (agbno < e.agbno + e.count && e.agbno < agbno + count) {
                return false;
            }
        }
        exts.push_back({agbno, count});
        CoalesceFreeExtents(exts);
        return persistAgFreeSpaceLocked(ag);
    }

    bool allocInodeLocked(uint32_t preferredAg, uint64_t& outIno) {
        if (!allocatorReady_ || readOnly_ || agCount_ == 0) return false;
        preferredAg %= agCount_;

        // Try existing chunk in preferredAg first, then allocate a new chunk in preferredAg, then fall back to other AGs
        auto tryExistingInAg = [&](uint32_t ag) -> bool {
            auto& st = agState_[ag];
            for (auto& ch : st.inoChunks) {
                if (ch.freeCount > 0 && ch.freeMask != 0) {
                    const uint32_t bit = static_cast<uint32_t>(std::countr_zero(ch.freeMask));
                    if (bit >= 64) continue;
                    ch.freeMask &= ~(1ULL << bit);
                    ch.freeCount -= 1;
                    const uint32_t agino = ch.startIno + bit;
                    st.newIno = agino;
                    if (!persistAgInobtLocked(ag)) return false;
                    outIno = (static_cast<uint64_t>(ag) << (sb_.sb_agblklog + sb_.sb_inopblog)) | agino;
                    return true;
                }
            }
            return false;
        };

        if (tryExistingInAg(preferredAg)) return true;

        // Allocate a new 64-inode chunk preferring preferredAg
        const uint32_t inopblock = blockSize_ / inodeSize_;
        const uint32_t chunkBlocks = 64U / inopblock;
        uint64_t linearStart = 0;
        uint32_t got = 0;
        if (allocBlocksLocked(chunkBlocks, preferredAg, linearStart, got, true) && got == chunkBlocks) {
            const uint32_t ag = static_cast<uint32_t>(linearStart / agBlocks_);
            const uint32_t agbno = static_cast<uint32_t>(linearStart % agBlocks_);

            // Zero the new 64-inode chunk on disk
            std::vector<uint8_t> zeros(static_cast<size_t>(chunkBlocks) * blockSize_, 0);
            if (!device_->writeBytes(linearStart * blockSize_, zeros.size(), zeros.data())) return false;

            const uint32_t startIno = agbno << sb_.sb_inopblog;
            InoChunk ch{};
            ch.startIno = startIno;
            ch.freeCount = 63;
            ch.freeMask = ~1ULL; // Allocate slot 0 immediately
            agState_[ag].inoChunks.push_back(ch);
            agState_[ag].newIno = startIno;
            if (!persistAgInobtLocked(ag)) return false;
            outIno = (static_cast<uint64_t>(ag) << (sb_.sb_agblklog + sb_.sb_inopblog)) | startIno;
            return true;
        }

        // Fall back to existing free inodes in any other AG
        for (uint32_t step = 1; step < agCount_; ++step) {
            if (tryExistingInAg((preferredAg + step) % agCount_)) return true;
        }
        return false;
    }

    bool freeInodeLocked(uint64_t ino) {
        if (!allocatorReady_ || readOnly_ || ino == 0 || ino == rootIno_) return false;
        const uint8_t shift = static_cast<uint8_t>(sb_.sb_agblklog + sb_.sb_inopblog);
        const uint32_t ag = static_cast<uint32_t>(ino >> shift);
        const uint32_t agino = static_cast<uint32_t>(ino & ((1ULL << shift) - 1ULL));
        if (ag >= agCount_) return false;

        // Write cleared v3 unallocated dinode (di_mode = 0) with valid CRC32C on disk
        XfsDinode cleared{};
        cleared.di_magic = CpuToBe16(XFS_DINODE_MAGIC);
        cleared.di_mode = 0;
        cleared.di_version = 3;
        cleared.di_format = XFS_DINODE_FMT_EXTENTS;
        cleared.di_ino = CpuToBe64(ino);
        std::memcpy(cleared.di_uuid, metaUuid(), 16);
        if (!writeInodeLocked(ino, cleared, {})) return false;

        const uint32_t rootAg = static_cast<uint32_t>(rootIno_ >> shift);
        const uint32_t rootAgino = static_cast<uint32_t>(rootIno_ & ((1ULL << shift) - 1ULL));
        const uint32_t inopblock = blockSize_ / inodeSize_;
        const uint32_t chunkBlocks = 64U / inopblock;

        auto& st = agState_[ag];
        for (auto it = st.inoChunks.begin(); it != st.inoChunks.end(); ++it) {
            if (agino >= it->startIno && agino < it->startIno + 64U) {
                const uint32_t bit = agino - it->startIno;
                if ((it->freeMask & (1ULL << bit)) != 0) return false; // already free
                it->freeMask |= (1ULL << bit);
                it->freeCount += 1;

                // Standard XFS v5 noikeep reclamation: if a dynamically allocated 64-inode chunk
                // (not containing rootIno_) becomes 100% free, return its blocks to AG free space!
                const bool containsRoot = (ag == rootAg && rootAgino >= it->startIno && rootAgino < it->startIno + 64U);
                if (!containsRoot && it->count == 64 && it->holeMask == 0 &&
                    it->freeCount == 64 && it->freeMask == ~0ULL &&
                    inopblock > 0 && (it->startIno % inopblock) == 0) {
                    const uint32_t startIno = it->startIno;
                    const uint32_t chunkAgbno = startIno >> sb_.sb_inopblog;
                    st.inoChunks.erase(it);
                    if (st.newIno >= startIno && st.newIno < startIno + 64U) {
                        st.newIno = st.inoChunks.empty() ? XFS_NULLAGINO : st.inoChunks.back().startIno;
                    }
                    if (!persistAgInobtLocked(ag)) return false;
                    return freeLinearBlocksLocked(static_cast<uint64_t>(ag) * agBlocks_ + chunkAgbno, chunkBlocks);
                }

                return persistAgInobtLocked(ag);
            }
        }
        return false;
    }

    // ------------------------------------------------------------------------
    // On-Disk Inode Read / Write (Strict v5 Big-Endian CRC32C)
    // ------------------------------------------------------------------------
    bool readInodeLocked(uint64_t ino, XfsDinode& outDinode, std::vector<uint8_t>& outFork) const {
        std::memset(&outDinode, 0, sizeof(XfsDinode));
        outFork.clear();
        if (!mounted_ || !device_) return false;

        uint64_t byteOffset = 0;
        if (!inodeToOffset(ino, byteOffset)) return false;

        std::vector<uint8_t> inodeRaw(inodeSize_, 0);
        if (!device_->readBytes(byteOffset, inodeSize_, inodeRaw.data())) return false;

        uint16_t rawMagic = 0;
        std::memcpy(&rawMagic, inodeRaw.data(), sizeof(rawMagic));
        if (Be16ToCpu(rawMagic) != XFS_DINODE_MAGIC) return false;

        const uint8_t version = inodeRaw[4];
        if (version < 1 || version > 3) return false;
        if (isV5() && version != 3) return false;
        const size_t forkOffset = (version >= 3) ? sizeof(XfsDinode) : 100U;
        if (forkOffset > inodeSize_) return false;

        std::memcpy(&outDinode, inodeRaw.data(), std::min<size_t>(forkOffset, sizeof(XfsDinode)));

        if (version >= 3) {
            if (Be64ToCpu(outDinode.di_ino) != ino) return false;
            if (!IsUuidZero(metaUuid()) && !IsUuidZero(outDinode.di_uuid) &&
                std::memcmp(outDinode.di_uuid, metaUuid(), 16) != 0) {
                return false;
            }
            if (!Crc32c::VerifyLittleEndian(inodeRaw, offsetof(XfsDinode, di_crc))) {
                return false;
            }
        }

        const size_t maxDataForkLen = inodeSize_ - forkOffset;
        size_t dataForkLen = maxDataForkLen;
        if (outDinode.di_forkoff != 0) {
            const size_t attrOff = static_cast<size_t>(outDinode.di_forkoff) * 8U;
            if (attrOff > maxDataForkLen) return false;
            dataForkLen = attrOff;
        }

        if (dataForkLen > 0) {
            outFork.assign(inodeRaw.begin() + static_cast<ptrdiff_t>(forkOffset),
                           inodeRaw.begin() + static_cast<ptrdiff_t>(forkOffset + dataForkLen));
        }
        return true;
    }

    bool writeInodeLocked(uint64_t ino, XfsDinode di, const std::vector<uint8_t>& fork) {
        if (!device_ || readOnly_) return false;
        uint64_t byteOffset = 0;
        if (!inodeToOffset(ino, byteOffset)) return false;

        const size_t forkOffset = sizeof(XfsDinode);
        const size_t maxForkLen = inodeSize_ - forkOffset;
        if (fork.size() > maxForkLen) return false;

        di.di_magic = CpuToBe16(XFS_DINODE_MAGIC);
        di.di_version = 3;
        di.di_ino = CpuToBe64(ino);
        std::memcpy(di.di_uuid, metaUuid(), 16);
        di.di_crc = 0;

        std::vector<uint8_t> raw(inodeSize_, 0);
        std::memcpy(raw.data(), &di, sizeof(di));
        if (!fork.empty()) {
            std::memcpy(raw.data() + forkOffset, fork.data(), fork.size());
        }
        Crc32c::StampLittleEndian(raw, offsetof(XfsDinode, di_crc));
        return device_->writeBytes(byteOffset, inodeSize_, raw.data());
    }

    // ------------------------------------------------------------------------
    // Extent Resolution & B+tree (BMAP / BMA3) Traversal + Persistence
    // ------------------------------------------------------------------------
    bool appendUnpackedExtent(const XfsBmbtRec& rec, std::vector<XfsExtentInfo>& outExtents) const {
        if (outExtents.size() >= MAX_EXTENTS_COUNT) return false;
        uint64_t startoff = 0, startblock = 0, blockcount = 0;
        bool unwritten = false;
        rec.Unpack(startoff, startblock, blockcount, unwritten);
        if (blockcount == 0) return true;

        uint64_t linearStart = 0;
        if (!fsBlockToLinear(startblock, linearStart)) return false;

        const uint64_t agbno = startblock & ((1ULL << sb_.sb_agblklog) - 1ULL);
        if (agbno + blockcount > agBlocks_) return false;
        if (linearStart + blockcount > totalBlocks_) return false;

        outExtents.push_back({startoff, linearStart, blockcount, unwritten});
        return true;
    }

    bool traverseBmbtBlockLocked(uint64_t ownerIno, uint64_t childFsbno, uint16_t expectedLevel,
                                 std::vector<XfsExtentInfo>& outExtents,
                                 std::vector<uint64_t>* outBtreeLinearBlocks,
                                 std::unordered_set<uint64_t>& visitedBlocks) const {
        uint64_t linearBlk = 0;
        if (!fsBlockToLinear(childFsbno, linearBlk)) return false;
        if (visitedBlocks.size() >= MAX_BTREE_BLOCKS || !visitedBlocks.insert(linearBlk).second) {
            return false;
        }

        std::vector<uint8_t> blkData(blockSize_, 0);
        if (!device_->readBytes(linearBlk * static_cast<uint64_t>(blockSize_), blockSize_, blkData.data())) {
            return false;
        }
        if (blkData.size() < sizeof(XfsBtreeLblockV4)) return false;

        uint32_t rawMagic = 0;
        std::memcpy(&rawMagic, blkData.data(), 4);
        const uint32_t magic = Be32ToCpu(rawMagic);

        size_t hdrSize = 0;
        if (magic == XFS_BMAP_MAGIC) {
            if (isV5()) return false;
            hdrSize = sizeof(XfsBtreeLblockV4);
        } else if (magic == XFS_BMAP_CRC_MAGIC) {
            hdrSize = sizeof(XfsBtreeLblockV5);
            if (blkData.size() < hdrSize) return false;
            XfsBtreeLblockV5 lhdr{};
            std::memcpy(&lhdr, blkData.data(), sizeof(lhdr));
            if (ownerIno != 0 && Be64ToCpu(lhdr.bb_owner) != ownerIno) return false;
            if (!IsUuidZero(metaUuid()) && !IsUuidZero(lhdr.bb_uuid) &&
                std::memcmp(lhdr.bb_uuid, metaUuid(), 16) != 0) {
                return false;
            }
            const uint64_t expectedDaddr = linearBlk * (blockSize_ / 512ULL);
            if (Be64ToCpu(lhdr.bb_blkno) != 0 && Be64ToCpu(lhdr.bb_blkno) != expectedDaddr) {
                return false;
            }
            if (!Crc32c::VerifyLittleEndian(blkData, offsetof(XfsBtreeLblockV5, bb_crc))) {
                return false;
            }
        } else {
            return false;
        }

        if (outBtreeLinearBlocks) outBtreeLinearBlocks->push_back(linearBlk);

        uint16_t rawLevel = 0, rawNumrecs = 0;
        std::memcpy(&rawLevel, blkData.data() + 4, 2);
        std::memcpy(&rawNumrecs, blkData.data() + 6, 2);
        const uint16_t level = Be16ToCpu(rawLevel);
        const uint16_t numrecs = Be16ToCpu(rawNumrecs);
        if (level != expectedLevel || level > MAX_BTREE_LEVEL) return false;

        if (level == 0) {
            const size_t maxLeafRecs = (blockSize_ - hdrSize) / sizeof(XfsBmbtRec);
            if (numrecs > maxLeafRecs) return false;
            for (uint16_t i = 0; i < numrecs; ++i) {
                XfsBmbtRec rec{};
                std::memcpy(&rec, blkData.data() + hdrSize + static_cast<size_t>(i) * sizeof(rec), sizeof(rec));
                if (!appendUnpackedExtent(rec, outExtents)) return false;
            }
            return true;
        }

        const size_t maxNodeRecs = (blockSize_ - hdrSize) / (sizeof(uint64_t) + sizeof(uint64_t));
        if (numrecs == 0 || numrecs > maxNodeRecs) return false;
        const size_t ptrsOffset = hdrSize + maxNodeRecs * sizeof(uint64_t);
        for (uint16_t i = 0; i < numrecs; ++i) {
            uint64_t rawPtr = 0;
            std::memcpy(&rawPtr, blkData.data() + ptrsOffset + static_cast<size_t>(i) * sizeof(uint64_t), sizeof(rawPtr));
            if (!traverseBmbtBlockLocked(ownerIno, Be64ToCpu(rawPtr), static_cast<uint16_t>(level - 1),
                                         outExtents, outBtreeLinearBlocks, visitedBlocks)) {
                return false;
            }
        }
        return true;
    }

    bool resolveExtentsLocked(const XfsDinode& inode, const std::vector<uint8_t>& fork,
                              std::vector<XfsExtentInfo>& outExtents,
                              std::vector<uint64_t>* outBtreeLinearBlocks) const {
        outExtents.clear();
        if (outBtreeLinearBlocks) outBtreeLinearBlocks->clear();

        const uint8_t fmt = inode.di_format;
        const uint64_t ownerIno = (inode.di_version >= 3) ? Be64ToCpu(inode.di_ino) : 0ULL;

        if (fmt == XFS_DINODE_FMT_EXTENTS) {
            const uint64_t nextents = GetDinodeNextents(inode);
            if (nextents > fork.size() / sizeof(XfsBmbtRec)) return false;
            for (uint64_t i = 0; i < nextents; ++i) {
                XfsBmbtRec rec{};
                std::memcpy(&rec, fork.data() + static_cast<size_t>(i) * sizeof(rec), sizeof(rec));
                if (!appendUnpackedExtent(rec, outExtents)) return false;
            }
            return true;
        }

        if (fmt == XFS_DINODE_FMT_BTREE) {
            if (fork.size() < sizeof(XfsBmdrBlock)) return false;
            XfsBmdrBlock root{};
            std::memcpy(&root, fork.data(), sizeof(root));
            const uint16_t level = Be16ToCpu(root.bb_level);
            const uint16_t numrecs = Be16ToCpu(root.bb_numrecs);
            if (level == 0 || level > MAX_BTREE_LEVEL) return false;
            const size_t maxRecs = (fork.size() - sizeof(XfsBmdrBlock)) / (sizeof(uint64_t) + sizeof(uint64_t));
            if (numrecs == 0 || numrecs > maxRecs) return false;

            std::unordered_set<uint64_t> visitedBlocks;
            const size_t ptrsOffset = sizeof(XfsBmdrBlock) + maxRecs * sizeof(uint64_t);
            for (uint16_t i = 0; i < numrecs; ++i) {
                uint64_t rawPtr = 0;
                std::memcpy(&rawPtr, fork.data() + ptrsOffset + static_cast<size_t>(i) * sizeof(uint64_t), sizeof(rawPtr));
                if (!traverseBmbtBlockLocked(ownerIno, Be64ToCpu(rawPtr), static_cast<uint16_t>(level - 1),
                                             outExtents, outBtreeLinearBlocks, visitedBlocks)) {
                    return false;
                }
            }
            return true;
        }

        return false;
    }

    void coalesceExtents(std::vector<XfsExtentInfo>& exts) const {
        if (exts.size() <= 1) return;
        std::sort(exts.begin(), exts.end(),
                  [](const XfsExtentInfo& a, const XfsExtentInfo& b) { return a.logicalBlock < b.logicalBlock; });
        size_t w = 0;
        for (size_t i = 0; i < exts.size(); ++i) {
            if (exts[i].blockCount == 0) continue;
            if (w > 0) {
                auto& prev = exts[w - 1];
                const auto& cur = exts[i];
                const uint64_t prevAg = prev.physicalBlock / agBlocks_;
                const uint64_t curAg = cur.physicalBlock / agBlocks_;
                if (prevAg == curAg &&
                    prev.unwritten == cur.unwritten &&
                    prev.logicalBlock + prev.blockCount == cur.logicalBlock &&
                    prev.physicalBlock + prev.blockCount == cur.physicalBlock &&
                    prev.blockCount + cur.blockCount <= 0x1FFFFFULL) {
                    prev.blockCount += cur.blockCount;
                    continue;
                }
            }
            exts[w++] = exts[i];
        }
        exts.resize(w);
    }

    bool writeExtentForkLocked(uint64_t ownerIno, uint32_t preferredAg,
                               XfsDinode& di, std::vector<XfsExtentInfo> extents,
                               std::vector<uint8_t>& outFork,
                               const std::vector<uint64_t>& oldBtreeLinearBlocks) {
        coalesceExtents(extents);
        const size_t maxForkSize = inodeSize_ - sizeof(XfsDinode);
        const size_t maxInlineExtents = maxForkSize / sizeof(XfsBmbtRec);

        uint64_t dataBlocks = 0;
        for (const auto& e : extents) dataBlocks += e.blockCount;

        std::vector<uint64_t> newBtreeBlocks;
        auto rollbackNewBtree = [&]() {
            for (uint64_t b : newBtreeBlocks) {
                freeLinearBlocksLocked(b, 1);
            }
            newBtreeBlocks.clear();
        };

        if (extents.size() <= maxInlineExtents) {
            outFork.assign(extents.size() * sizeof(XfsBmbtRec), 0);
            for (size_t i = 0; i < extents.size(); ++i) {
                uint64_t fsbno = 0;
                if (!linearToFsBlock(extents[i].physicalBlock, fsbno)) return false;
                XfsBmbtRec rec{};
                rec.Pack(extents[i].logicalBlock, fsbno, extents[i].blockCount, extents[i].unwritten);
                std::memcpy(outFork.data() + i * sizeof(rec), &rec, sizeof(rec));
            }
            di.di_format = XFS_DINODE_FMT_EXTENTS;
            SetDinodeNextents(di, extents.size());
            di.di_nblocks = CpuToBe64(dataBlocks);
        } else {
            // Promote to real XFS v5 BMA3 B+tree!
            struct BtreeNodeRef {
                uint64_t startOff{0};
                uint64_t fsbno{0};
                uint64_t linearBlk{0};
            };

            const size_t hdrSize = sizeof(XfsBtreeLblockV5);
            const size_t maxLeafRecs = (blockSize_ - hdrSize) / sizeof(XfsBmbtRec);
            const size_t maxNodeRecs = (blockSize_ - hdrSize) / (sizeof(uint64_t) + sizeof(uint64_t));
            const size_t maxRootRecs = (maxForkSize - sizeof(XfsBmdrBlock)) / (sizeof(uint64_t) + sizeof(uint64_t));

            // Level 0: BMA3 leaf blocks
            std::vector<BtreeNodeRef> curLevel;
            const size_t leafCount = (extents.size() + maxLeafRecs - 1) / maxLeafRecs;
            curLevel.resize(leafCount);
            for (size_t l = 0; l < leafCount; ++l) {
                uint64_t lin = 0;
                uint32_t got = 0;
                if (!allocBlocksLocked(1, preferredAg, lin, got, true) || got != 1) {
                    rollbackNewBtree();
                    return false;
                }
                uint64_t fsbno = 0;
                if (!linearToFsBlock(lin, fsbno)) {
                    freeLinearBlocksLocked(lin, 1);
                    rollbackNewBtree();
                    return false;
                }
                curLevel[l] = {extents[l * maxLeafRecs].logicalBlock, fsbno, lin};
                newBtreeBlocks.push_back(lin);
            }

            for (size_t l = 0; l < leafCount; ++l) {
                const size_t startIdx = l * maxLeafRecs;
                const size_t cnt = std::min<size_t>(maxLeafRecs, extents.size() - startIdx);
                std::vector<uint8_t> blk(blockSize_, 0);
                XfsBtreeLblockV5 hdr{};
                hdr.bb_magic = CpuToBe32(XFS_BMAP_CRC_MAGIC);
                hdr.bb_level = CpuToBe16(0);
                hdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(cnt));
                hdr.bb_leftsib = CpuToBe64(l > 0 ? curLevel[l - 1].fsbno : XFS_NULLFSBLOCK);
                hdr.bb_rightsib = CpuToBe64(l + 1 < leafCount ? curLevel[l + 1].fsbno : XFS_NULLFSBLOCK);
                hdr.bb_blkno = CpuToBe64(curLevel[l].linearBlk * (blockSize_ / 512ULL));
                std::memcpy(hdr.bb_uuid, metaUuid(), 16);
                hdr.bb_owner = CpuToBe64(ownerIno);
                std::memcpy(blk.data(), &hdr, sizeof(hdr));

                for (size_t i = 0; i < cnt; ++i) {
                    const auto& e = extents[startIdx + i];
                    uint64_t fsbno = 0;
                    if (!linearToFsBlock(e.physicalBlock, fsbno)) {
                        rollbackNewBtree();
                        return false;
                    }
                    XfsBmbtRec rec{};
                    rec.Pack(e.logicalBlock, fsbno, e.blockCount, e.unwritten);
                    std::memcpy(blk.data() + hdrSize + i * sizeof(rec), &rec, sizeof(rec));
                }
                Crc32c::StampLittleEndian(blk, offsetof(XfsBtreeLblockV5, bb_crc));
                if (!device_->writeBytes(curLevel[l].linearBlk * blockSize_, blockSize_, blk.data())) {
                    rollbackNewBtree();
                    return false;
                }
            }

            // Internal BMA3 levels until top fits in inode root (<= maxRootRecs = 20)
            uint16_t level = 1;
            while (curLevel.size() > maxRootRecs) {
                if (level >= MAX_BTREE_LEVEL) {
                    rollbackNewBtree();
                    return false;
                }
                const size_t parentCount = (curLevel.size() + maxNodeRecs - 1) / maxNodeRecs;
                std::vector<BtreeNodeRef> nextLevel(parentCount);
                for (size_t p = 0; p < parentCount; ++p) {
                    uint64_t lin = 0;
                    uint32_t got = 0;
                    if (!allocBlocksLocked(1, preferredAg, lin, got, true) || got != 1) {
                        rollbackNewBtree();
                        return false;
                    }
                    uint64_t fsbno = 0;
                    if (!linearToFsBlock(lin, fsbno)) {
                        freeLinearBlocksLocked(lin, 1);
                        rollbackNewBtree();
                        return false;
                    }
                    nextLevel[p] = {curLevel[p * maxNodeRecs].startOff, fsbno, lin};
                    newBtreeBlocks.push_back(lin);
                }

                const size_t ptrsOff = hdrSize + maxNodeRecs * sizeof(uint64_t);
                for (size_t p = 0; p < parentCount; ++p) {
                    const size_t startIdx = p * maxNodeRecs;
                    const size_t cnt = std::min<size_t>(maxNodeRecs, curLevel.size() - startIdx);
                    std::vector<uint8_t> blk(blockSize_, 0);
                    XfsBtreeLblockV5 hdr{};
                    hdr.bb_magic = CpuToBe32(XFS_BMAP_CRC_MAGIC);
                    hdr.bb_level = CpuToBe16(level);
                    hdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(cnt));
                    hdr.bb_leftsib = CpuToBe64(p > 0 ? nextLevel[p - 1].fsbno : XFS_NULLFSBLOCK);
                    hdr.bb_rightsib = CpuToBe64(p + 1 < parentCount ? nextLevel[p + 1].fsbno : XFS_NULLFSBLOCK);
                    hdr.bb_blkno = CpuToBe64(nextLevel[p].linearBlk * (blockSize_ / 512ULL));
                    std::memcpy(hdr.bb_uuid, metaUuid(), 16);
                    hdr.bb_owner = CpuToBe64(ownerIno);
                    std::memcpy(blk.data(), &hdr, sizeof(hdr));

                    for (size_t i = 0; i < cnt; ++i) {
                        uint64_t kBe = CpuToBe64(curLevel[startIdx + i].startOff);
                        uint64_t pBe = CpuToBe64(curLevel[startIdx + i].fsbno);
                        std::memcpy(blk.data() + hdrSize + i * 8, &kBe, 8);
                        std::memcpy(blk.data() + ptrsOff + i * 8, &pBe, 8);
                    }
                    Crc32c::StampLittleEndian(blk, offsetof(XfsBtreeLblockV5, bb_crc));
                    if (!device_->writeBytes(nextLevel[p].linearBlk * blockSize_, blockSize_, blk.data())) {
                        rollbackNewBtree();
                        return false;
                    }
                }
                curLevel = std::move(nextLevel);
                ++level;
            }

            // Write XfsBmdrBlock root in inode data fork
            outFork.assign(maxForkSize, 0);
            XfsBmdrBlock bmdr{};
            bmdr.bb_level = CpuToBe16(level);
            bmdr.bb_numrecs = CpuToBe16(static_cast<uint16_t>(curLevel.size()));
            std::memcpy(outFork.data(), &bmdr, sizeof(bmdr));
            const size_t ptrsOff = sizeof(XfsBmdrBlock) + maxRootRecs * sizeof(uint64_t);
            for (size_t i = 0; i < curLevel.size(); ++i) {
                uint64_t kBe = CpuToBe64(curLevel[i].startOff);
                uint64_t pBe = CpuToBe64(curLevel[i].fsbno);
                std::memcpy(outFork.data() + sizeof(XfsBmdrBlock) + i * 8, &kBe, 8);
                std::memcpy(outFork.data() + ptrsOff + i * 8, &pBe, 8);
            }
            di.di_format = XFS_DINODE_FMT_BTREE;
            SetDinodeNextents(di, extents.size());
            di.di_nblocks = CpuToBe64(dataBlocks + newBtreeBlocks.size());
        }

        // Free old B+tree metadata blocks after new tree is safely written
        for (uint64_t oldBlk : oldBtreeLinearBlocks) {
            if (!freeLinearBlocksLocked(oldBlk, 1)) return false;
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // File Data Reading (Supports Local, Extents, BMA3 B+tree, Sparse, Unwritten)
    // ------------------------------------------------------------------------
    bool readFileDataLocked(const XfsDinode& inode, const std::vector<uint8_t>& fork,
                            uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) const {
        outData.clear();
        if (!mounted_ || !device_) return false;

        const uint64_t fileSize = Be64ToCpu(inode.di_size);
        if (fileOffset >= fileSize) return true;

        const uint64_t avail64 = std::min<uint64_t>(static_cast<uint64_t>(size), fileSize - fileOffset);
        if (avail64 > MAX_SINGLE_READ_SIZE) return false;
        const size_t bytesToRead = static_cast<size_t>(avail64);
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
        if (!resolveExtentsLocked(inode, fork, extents, nullptr)) return false;

        size_t bytesDone = 0;
        uint64_t curOffset = fileOffset;
        while (bytesDone < bytesToRead) {
            const uint64_t logicalBlock = curOffset / blockSize_;
            const uint32_t blockOffset = static_cast<uint32_t>(curOffset % blockSize_);
            const uint32_t chunk = static_cast<uint32_t>(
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
                const uint64_t diskOffset = (physicalBlock * static_cast<uint64_t>(blockSize_)) + blockOffset;
                if (!device_->readBytes(diskOffset, chunk, outData.data() + bytesDone)) return false;
            } else {
                std::memset(outData.data() + bytesDone, 0, chunk);
            }

            bytesDone += chunk;
            curOffset += chunk;
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Directory Reading & Writing (Shortform <-> XDB3 Block <-> XDD3 + LEAF1)
    // ------------------------------------------------------------------------
    bool verifyDir3LeafBlockLocked(uint64_t dirIno, uint64_t linearBlk, size_t dirBlkSize,
                                   bool isFreeBlock = false) const {
        std::vector<uint8_t> blk(dirBlkSize, 0);
        if (!device_->readBytes(linearBlk * blockSize_, dirBlkSize, blk.data())) return false;
        const uint64_t expectedDaddr = linearBlk * (blockSize_ / 512ULL);

        if (isFreeBlock) {
            if (blk.size() < sizeof(XfsDir3BlkHdr)) return false;
            XfsDir3BlkHdr fhdr{};
            std::memcpy(&fhdr, blk.data(), sizeof(fhdr));
            if (Be32ToCpu(fhdr.magic) != XFS_DIR3_FREE_MAGIC) return false;
            if (dirIno != 0 && Be64ToCpu(fhdr.owner) != dirIno) return false;
            if (!IsUuidZero(metaUuid()) && !IsUuidZero(fhdr.uuid) &&
                std::memcmp(fhdr.uuid, metaUuid(), 16) != 0) {
                return false;
            }
            if (Be64ToCpu(fhdr.blkno) != 0 && Be64ToCpu(fhdr.blkno) != expectedDaddr) return false;
            return Crc32c::VerifyLittleEndian(blk, offsetof(XfsDir3BlkHdr, crc));
        }

        if (blk.size() < sizeof(XfsDa3BlkInfo)) return false;
        XfsDa3BlkInfo info{};
        std::memcpy(&info, blk.data(), sizeof(info));
        const uint16_t magic = Be16ToCpu(info.magic);
        if (magic != XFS_DIR3_LEAF1_MAGIC && magic != XFS_DIR3_LEAFN_MAGIC && magic != XFS_DA3_NODE_MAGIC) {
            return false;
        }
        if (dirIno != 0 && Be64ToCpu(info.owner) != dirIno) return false;
        if (!IsUuidZero(metaUuid()) && !IsUuidZero(info.uuid) &&
            std::memcmp(info.uuid, metaUuid(), 16) != 0) {
            return false;
        }
        if (Be64ToCpu(info.blkno) != 0 && Be64ToCpu(info.blkno) != expectedDaddr) return false;
        return Crc32c::VerifyLittleEndian(blk, offsetof(XfsDa3BlkInfo, crc));
    }

    bool parseDirDataBlockLocked(const uint8_t* blk, size_t dirBlkSize, bool hasFtype,
                                 uint64_t expectedOwner, uint64_t expectedDaddr,
                                 std::vector<XfsDirEntryInfo>& outEntries,
                                 bool& sawDot, bool& sawDotDot) const {
        if (dirBlkSize < 16) return false;
        uint32_t rawMagic = 0;
        std::memcpy(&rawMagic, blk, 4);
        const uint32_t magic = Be32ToCpu(rawMagic);

        size_t hdrSize = 0;
        bool isBlockDir = false;
        bool isV5Dir = false;
        if (magic == XFS_DIR2_BLOCK_MAGIC) {
            if (isV5()) return false;
            hdrSize = 16;
            isBlockDir = true;
        } else if (magic == XFS_DIR2_DATA_MAGIC) {
            if (isV5()) return false;
            hdrSize = 16;
        } else if (magic == XFS_DIR3_BLOCK_MAGIC) {
            hdrSize = 64;
            isBlockDir = true;
            isV5Dir = true;
        } else if (magic == XFS_DIR3_DATA_MAGIC) {
            hdrSize = 64;
            isV5Dir = true;
        } else {
            return false;
        }

        if (dirBlkSize < hdrSize) return false;

        if (isV5Dir) {
            XfsDir3BlkHdr dh{};
            std::memcpy(&dh, blk, sizeof(dh));
            if (expectedOwner != 0 && Be64ToCpu(dh.owner) != 0 && Be64ToCpu(dh.owner) != expectedOwner) {
                return false;
            }
            if (!IsUuidZero(metaUuid()) && !IsUuidZero(dh.uuid) &&
                std::memcmp(dh.uuid, metaUuid(), 16) != 0) {
                return false;
            }
            if (expectedDaddr != 0 && Be64ToCpu(dh.blkno) != 0 && Be64ToCpu(dh.blkno) != expectedDaddr) {
                return false;
            }
            if (!Crc32c::VerifyLittleEndian(std::span<const uint8_t>(blk, dirBlkSize), offsetof(XfsDir3BlkHdr, crc))) {
                return false;
            }
        }

        size_t dataEnd = dirBlkSize;
        if (isBlockDir) {
            if (dirBlkSize < hdrSize + sizeof(XfsDir2BlockTail)) return false;
            XfsDir2BlockTail tail{};
            std::memcpy(&tail, blk + dirBlkSize - sizeof(XfsDir2BlockTail), sizeof(tail));
            const uint32_t leafCount = Be32ToCpu(tail.count);
            const uint64_t tailBytes = sizeof(XfsDir2BlockTail) + static_cast<uint64_t>(leafCount) * 8ULL;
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
                const uint16_t freeLen = Be16ToCpu(rawLen);
                if (freeLen < 8 || (freeLen & 7) != 0 || off + freeLen > dataEnd) break;
                off += freeLen;
                continue;
            }

            if (off + 9 > dataEnd) break;
            uint64_t rawIno = 0;
            std::memcpy(&rawIno, blk + off, 8);
            const uint64_t entryIno = Be64ToCpu(rawIno);
            const uint8_t namelen = blk[off + 8];
            if (namelen == 0) break;

            const size_t entrySize = (9 + static_cast<size_t>(namelen) + (hasFtype ? 1 : 0) + 2 + 7) & ~size_t(7);
            if (off + entrySize > dataEnd) break;

            std::string name(reinterpret_cast<const char*>(blk + off + 9), namelen);
            const uint8_t ftype = hasFtype ? blk[off + 9 + namelen] : XFS_DIR3_FT_UNKNOWN;

            if (name == ".") sawDot = true;
            else if (name == "..") sawDotDot = true;

            if (entryIno != 0) {
                outEntries.push_back({entryIno, std::move(name), ftype});
            }
            off += entrySize;
        }
        return true;
    }

    bool readDirectoryLocked(uint64_t dirIno, std::vector<XfsDirEntryInfo>& outEntries) const {
        outEntries.clear();
        XfsDinode dirInode{};
        std::vector<uint8_t> fork;
        if (!readInodeLocked(dirIno, dirInode, fork)) return false;

        const uint16_t mode = Be16ToCpu(dirInode.di_mode);
        if ((mode & XFS_S_IFMT) != XFS_S_IFDIR) return false;

        const bool ftypeOn = hasFtype();

        // 1. Shortform Directory (XFS_DINODE_FMT_LOCAL)
        if (dirInode.di_format == XFS_DINODE_FMT_LOCAL) {
            if (fork.size() < sizeof(XfsDir2SfHdr)) return false;

            XfsDir2SfHdr hdr{};
            std::memcpy(&hdr, fork.data(), sizeof(hdr));
            const uint8_t count = hdr.count;
            const bool use64Ino = (hdr.i8count != 0);
            if (use64Ino && fork.size() < 10) return false;

            outEntries.push_back({dirIno, ".", XFS_DIR3_FT_DIR});
            uint64_t parentIno = 0;
            if (!use64Ino) {
                uint32_t p32 = 0;
                std::memcpy(&p32, hdr.parent, 4);
                parentIno = Be32ToCpu(p32);
            } else {
                uint64_t p64 = 0;
                std::memcpy(&p64, fork.data() + 2, 8);
                parentIno = Be64ToCpu(p64);
            }
            outEntries.push_back({parentIno != 0 ? parentIno : dirIno, "..", XFS_DIR3_FT_DIR});

            size_t offset = use64Ino ? 10 : sizeof(XfsDir2SfHdr);
            for (uint8_t i = 0; i < count; ++i) {
                if (offset + 3 > fork.size()) return false;
                const uint8_t namelen = fork[offset];
                offset += 3; // namelen (1) + offset tag (2)
                if (namelen == 0 || offset + namelen > fork.size()) return false;

                std::string name(reinterpret_cast<const char*>(fork.data() + offset), namelen);
                offset += namelen;

                uint8_t ftype = XFS_DIR3_FT_UNKNOWN;
                if (ftypeOn) {
                    if (offset + 1 > fork.size()) return false;
                    ftype = fork[offset++];
                }

                uint64_t entryIno = 0;
                if (!use64Ino) {
                    if (offset + 4 > fork.size()) return false;
                    uint32_t ino32 = 0;
                    std::memcpy(&ino32, fork.data() + offset, 4);
                    entryIno = Be32ToCpu(ino32);
                    offset += 4;
                } else {
                    if (offset + 8 > fork.size()) return false;
                    uint64_t ino64 = 0;
                    std::memcpy(&ino64, fork.data() + offset, 8);
                    entryIno = Be64ToCpu(ino64);
                    offset += 8;
                }
                outEntries.push_back({entryIno, std::move(name), ftype});
            }
            return true;
        }

        // 2. Block (XDB3) / Leaf (XDD3 + XFS_DIR3_LEAF1) Directory
        if (dirInode.di_format == XFS_DINODE_FMT_EXTENTS || dirInode.di_format == XFS_DINODE_FMT_BTREE) {
            const size_t dirBlkSize = static_cast<size_t>(blockSize_) << sb_.sb_dirblklog;
            const uint64_t leafStartLogicalBlk = XFS_DIR2_LEAF_OFFSET / blockSize_;
            const uint64_t freeStartLogicalBlk = XFS_DIR2_FREE_OFFSET / blockSize_;
            const uint64_t dirBlocksPerEntry = 1ULL << sb_.sb_dirblklog;
            const uint64_t rawSize = Be64ToCpu(dirInode.di_size);
            const uint64_t dataLogicalLimit = std::min<uint64_t>(
                (std::min<uint64_t>(rawSize, XFS_DIR2_LEAF_OFFSET) + blockSize_ - 1) / blockSize_,
                MAX_DIR_READ_SIZE / blockSize_);

            std::vector<XfsExtentInfo> extents;
            if (!resolveExtentsLocked(dirInode, fork, extents, nullptr)) return false;

            auto mapLogical = [&](uint64_t lb, uint64_t& outLin) -> bool {
                for (const auto& e : extents) {
                    if (!e.unwritten && lb >= e.logicalBlock && lb < e.logicalBlock + e.blockCount) {
                        outLin = e.physicalBlock + (lb - e.logicalBlock);
                        return true;
                    }
                }
                return false;
            };

            bool sawDot = false;
            bool sawDotDot = false;
            std::vector<uint8_t> dirBlkBuf(dirBlkSize, 0);

            for (uint64_t lb = 0; lb + dirBlocksPerEntry <= dataLogicalLimit; lb += dirBlocksPerEntry) {
                uint64_t firstLin = 0;
                if (!mapLogical(lb, firstLin)) continue; // Sparse hole in freed data block range
                for (uint64_t sub = 0; sub < dirBlocksPerEntry; ++sub) {
                    uint64_t lin = 0;
                    if (!mapLogical(lb + sub, lin)) return false;
                    if (!device_->readBytes(lin * blockSize_, blockSize_, dirBlkBuf.data() + sub * blockSize_)) {
                        return false;
                    }
                }
                const uint64_t expectedDaddr = firstLin * (blockSize_ / 512ULL);
                if (!parseDirDataBlockLocked(dirBlkBuf.data(), dirBlkSize, ftypeOn, dirIno, expectedDaddr,
                                             outEntries, sawDot, sawDotDot)) {
                    return false;
                }
            }

            // Also verify any v5 leaf/node blocks at [32 GiB, 64 GiB) and freeindex blocks at >= 64 GiB
            for (const auto& e : extents) {
                if (e.logicalBlock >= leafStartLogicalBlk) {
                    if (e.unwritten || (e.blockCount % dirBlocksPerEntry) != 0) return false;
                    const bool isFree = (e.logicalBlock >= freeStartLogicalBlk);
                    for (uint64_t i = 0; i + dirBlocksPerEntry <= e.blockCount; i += dirBlocksPerEntry) {
                        if (e.physicalBlock + i + dirBlocksPerEntry > totalBlocks_) return false;
                        if (!verifyDir3LeafBlockLocked(dirIno, e.physicalBlock + i, dirBlkSize, isFree)) {
                            return false;
                        }
                    }
                }
            }

            if (!sawDot) outEntries.insert(outEntries.begin(), {dirIno, ".", XFS_DIR3_FT_DIR});
            if (!sawDotDot) outEntries.insert(outEntries.begin() + 1, {dirIno, "..", XFS_DIR3_FT_DIR});
            return true;
        }

        return false;
    }

    // Rewrite directory dirIno on disk in optimal XFS v5 format:
    // Shortform (LOCAL) -> Single-Block (XDB3) -> Multi-Block Leaf (XDD3 + XFS_DIR3_LEAF1/LEAFN)
    bool writeDirectoryLocked(uint64_t dirIno, uint64_t parentIno, XfsDinode& dirDi,
                              const std::vector<XfsDirEntryInfo>& userEntries) {
        if (!allocatorReady_ || readOnly_) return false;
        const uint32_t dirAg = static_cast<uint32_t>(dirIno >> (sb_.sb_agblklog + sb_.sb_inopblog));
        const size_t maxForkSize = inodeSize_ - sizeof(XfsDinode);
        const size_t dirBlkSize = static_cast<size_t>(blockSize_) << sb_.sb_dirblklog;
        const uint32_t blocksPerDirBlk = 1U << sb_.sb_dirblklog;
        const bool ftypeOn = hasFtype();

        // Collect existing directory extents & B+tree blocks so we can free them after writing the new directory
        std::vector<XfsExtentInfo> oldExtents;
        std::vector<uint64_t> oldBtreeBlocks;
        if (dirDi.di_format == XFS_DINODE_FMT_EXTENTS || dirDi.di_format == XFS_DINODE_FMT_BTREE) {
            XfsDinode tmpDi{};
            std::vector<uint8_t> oldFork;
            if (!readInodeLocked(dirIno, tmpDi, oldFork)) return false;
            if (!resolveExtentsLocked(tmpDi, oldFork, oldExtents, &oldBtreeBlocks)) return false;
        }

        auto freeOldDirBlocks = [&]() -> bool {
            for (const auto& e : oldExtents) {
                if (!freeLinearBlocksLocked(e.physicalBlock, static_cast<uint32_t>(e.blockCount))) return false;
            }
            return true;
        };

        // Check if Shortform fits
        bool need64 = (parentIno > 0xFFFFFFFFULL);
        for (const auto& e : userEntries) {
            if (e.inodeNumber > 0xFFFFFFFFULL) need64 = true;
        }
        size_t sfSize = need64 ? 10U : 6U;
        for (const auto& e : userEntries) {
            sfSize += 3U + e.name.size() + (ftypeOn ? 1U : 0U) + (need64 ? 8U : 4U);
        }

        const uint32_t nowSec = CurrentUnixSec();
        dirDi.di_mtime_sec = CpuToBe32(nowSec);
        dirDi.di_ctime_sec = CpuToBe32(nowSec);
        dirDi.di_changecount = CpuToBe64(Be64ToCpu(dirDi.di_changecount) + 1ULL);

        if (userEntries.size() <= (need64 ? 254U : 255U) && sfSize <= maxForkSize) {
            std::vector<uint8_t> sf;
            sf.reserve(sfSize);
            sf.push_back(static_cast<uint8_t>(userEntries.size()));
            sf.push_back(need64 ? static_cast<uint8_t>(userEntries.size() + 1) : 0U);
            if (!need64) {
                uint32_t p32 = CpuToBe32(static_cast<uint32_t>(parentIno));
                const auto* pBytes = reinterpret_cast<const uint8_t*>(&p32);
                sf.insert(sf.end(), pBytes, pBytes + 4);
            } else {
                uint64_t p64 = CpuToBe64(parentIno);
                const auto* pBytes = reinterpret_cast<const uint8_t*>(&p64);
                sf.insert(sf.end(), pBytes, pBytes + 8);
            }

            uint16_t fakeTag = 64 + 16 + 16; // Synthetic block-dir offset tag
            for (const auto& e : userEntries) {
                sf.push_back(static_cast<uint8_t>(e.name.size()));
                sf.push_back(static_cast<uint8_t>((fakeTag >> 8) & 0xFFU));
                sf.push_back(static_cast<uint8_t>(fakeTag & 0xFFU));
                sf.insert(sf.end(), e.name.begin(), e.name.end());
                if (ftypeOn) sf.push_back(e.fileType);
                if (!need64) {
                    uint32_t i32 = CpuToBe32(static_cast<uint32_t>(e.inodeNumber));
                    const auto* b = reinterpret_cast<const uint8_t*>(&i32);
                    sf.insert(sf.end(), b, b + 4);
                } else {
                    uint64_t i64 = CpuToBe64(e.inodeNumber);
                    const auto* b = reinterpret_cast<const uint8_t*>(&i64);
                    sf.insert(sf.end(), b, b + 8);
                }
                fakeTag = static_cast<uint16_t>(fakeTag + ((9 + e.name.size() + (ftypeOn ? 1U : 0U) + 2 + 7) & ~size_t(7)));
            }

            dirDi.di_format = XFS_DINODE_FMT_LOCAL;
            dirDi.di_size = CpuToBe64(sf.size());
            dirDi.di_nblocks = 0;
            SetDinodeNextents(dirDi, 0);
            if (!writeInodeLocked(dirIno, dirDi, sf)) return false;
            for (uint64_t bt : oldBtreeBlocks) {
                if (!freeLinearBlocksLocked(bt, 1)) return false;
            }
            return freeOldDirBlocks();
        }

        // Build complete entry list including "." and ".."
        std::vector<XfsDirEntryInfo> allEntries;
        allEntries.reserve(userEntries.size() + 2);
        allEntries.push_back({dirIno, ".", XFS_DIR3_FT_DIR});
        allEntries.push_back({parentIno, "..", XFS_DIR3_FT_DIR});
        allEntries.insert(allEntries.end(), userEntries.begin(), userEntries.end());

        auto entryOnDiskSize = [ftypeOn](size_t nameLen) noexcept -> size_t {
            return (9 + nameLen + (ftypeOn ? 1 : 0) + 2 + 7) & ~size_t(7);
        };

        // Check if Single-Block XDB3 fits
        size_t totalDataBytes = 0;
        for (const auto& e : allEntries) totalDataBytes += entryOnDiskSize(e.name.size());
        const size_t xdb3TailAndLeaf = sizeof(XfsDir2BlockTail) + allEntries.size() * sizeof(XfsDir2LeafEntry);

        if (sizeof(XfsDir3DataHdr) + totalDataBytes + xdb3TailAndLeaf <= dirBlkSize) {
            uint64_t newLin = 0;
            uint32_t got = 0;
            if (!allocBlocksLocked(blocksPerDirBlk, dirAg, newLin, got, true) || got != blocksPerDirBlk) {
                return false;
            }

            std::vector<uint8_t> blk(dirBlkSize, 0);
            XfsDir3DataHdr hdr{};
            hdr.hdr.magic = CpuToBe32(XFS_DIR3_BLOCK_MAGIC);
            hdr.hdr.blkno = CpuToBe64(newLin * (blockSize_ / 512ULL));
            std::memcpy(hdr.hdr.uuid, metaUuid(), 16);
            hdr.hdr.owner = CpuToBe64(dirIno);

            size_t pos = sizeof(XfsDir3DataHdr);
            std::vector<XfsDir2LeafEntry> leafEnts;
            leafEnts.reserve(allEntries.size());

            for (const auto& e : allEntries) {
                const size_t esz = entryOnDiskSize(e.name.size());
                uint64_t inoBe = CpuToBe64(e.inodeNumber);
                std::memcpy(blk.data() + pos, &inoBe, 8);
                blk[pos + 8] = static_cast<uint8_t>(e.name.size());
                std::memcpy(blk.data() + pos + 9, e.name.data(), e.name.size());
                if (ftypeOn) blk[pos + 9 + e.name.size()] = e.fileType;
                uint16_t tagBe = CpuToBe16(static_cast<uint16_t>(pos));
                std::memcpy(blk.data() + pos + esz - 2, &tagBe, 2);

                leafEnts.push_back({XfsDaHashName(e.name), static_cast<uint32_t>(pos / 8)});
                pos += esz;
            }

            const size_t dataEnd = dirBlkSize - xdb3TailAndLeaf;
            if (pos < dataEnd) {
                const uint16_t rem = static_cast<uint16_t>(dataEnd - pos);
                uint16_t freeTagBe = CpuToBe16(XFS_DIR2_DATA_FREE_TAG);
                uint16_t remBe = CpuToBe16(rem);
                uint16_t tagBe = CpuToBe16(static_cast<uint16_t>(pos));
                std::memcpy(blk.data() + pos, &freeTagBe, 2);
                std::memcpy(blk.data() + pos + 2, &remBe, 2);
                std::memcpy(blk.data() + dataEnd - 2, &tagBe, 2);
                hdr.best_free[0].offset = CpuToBe16(static_cast<uint16_t>(pos));
                hdr.best_free[0].length = remBe;
            }

            std::memcpy(blk.data(), &hdr, sizeof(hdr));

            std::sort(leafEnts.begin(), leafEnts.end(),
                      [](const XfsDir2LeafEntry& a, const XfsDir2LeafEntry& b) {
                          return (a.hashval != b.hashval) ? (a.hashval < b.hashval) : (a.address < b.address);
                      });
            for (size_t i = 0; i < leafEnts.size(); ++i) {
                XfsDir2LeafEntry be{ CpuToBe32(leafEnts[i].hashval), CpuToBe32(leafEnts[i].address) };
                std::memcpy(blk.data() + dataEnd + i * sizeof(be), &be, sizeof(be));
            }

            XfsDir2BlockTail tail{ CpuToBe32(static_cast<uint32_t>(leafEnts.size())), 0 };
            std::memcpy(blk.data() + dirBlkSize - sizeof(tail), &tail, sizeof(tail));
            Crc32c::StampLittleEndian(blk, offsetof(XfsDir3BlkHdr, crc));

            if (!device_->writeBytes(newLin * blockSize_, dirBlkSize, blk.data())) {
                freeLinearBlocksLocked(newLin, blocksPerDirBlk);
                return false;
            }

            std::vector<XfsExtentInfo> newExts = {{0, newLin, blocksPerDirBlk, false}};
            std::vector<uint8_t> newFork;
            if (!writeExtentForkLocked(dirIno, dirAg, dirDi, newExts, newFork, oldBtreeBlocks)) {
                freeLinearBlocksLocked(newLin, blocksPerDirBlk);
                return false;
            }
            dirDi.di_size = CpuToBe64(dirBlkSize);
            if (!writeInodeLocked(dirIno, dirDi, newFork)) {
                freeLinearBlocksLocked(newLin, blocksPerDirBlk);
                return false;
            }
            return freeOldDirBlocks();
        }

        // Format 3: Multi-Block Leaf Directory (XDD3 data blocks 0..K-1 + XFS_DIR3_LEAF1/LEAFN at 32 GiB)
        struct DataBlkDraft {
            std::vector<uint8_t> bytes;
            size_t pos{sizeof(XfsDir3DataHdr)};
            uint16_t freeRem{0};
        };

        std::vector<DataBlkDraft> dataBlks;
        std::vector<XfsDir2LeafEntry> leafEnts;
        leafEnts.reserve(allEntries.size());

        auto startNewDataBlk = [&]() {
            DataBlkDraft d;
            d.bytes.assign(dirBlkSize, 0);
            d.pos = sizeof(XfsDir3DataHdr);
            dataBlks.push_back(std::move(d));
        };
        startNewDataBlk();

        for (const auto& e : allEntries) {
            const size_t esz = entryOnDiskSize(e.name.size());
            if (dataBlks.back().pos + esz > dirBlkSize) {
                startNewDataBlk();
            }
            const size_t blkIdx = dataBlks.size() - 1;
            auto& d = dataBlks.back();
            const size_t pos = d.pos;
            uint64_t inoBe = CpuToBe64(e.inodeNumber);
            std::memcpy(d.bytes.data() + pos, &inoBe, 8);
            d.bytes[pos + 8] = static_cast<uint8_t>(e.name.size());
            std::memcpy(d.bytes.data() + pos + 9, e.name.data(), e.name.size());
            if (ftypeOn) d.bytes[pos + 9 + e.name.size()] = e.fileType;
            uint16_t tagBe = CpuToBe16(static_cast<uint16_t>(pos));
            std::memcpy(d.bytes.data() + pos + esz - 2, &tagBe, 2);

            const uint32_t addr = static_cast<uint32_t>((blkIdx * dirBlkSize + pos) / 8);
            leafEnts.push_back({XfsDaHashName(e.name), addr});
            d.pos += esz;
        }

        std::sort(leafEnts.begin(), leafEnts.end(),
                  [](const XfsDir2LeafEntry& a, const XfsDir2LeafEntry& b) {
                      return (a.hashval != b.hashval) ? (a.hashval < b.hashval) : (a.address < b.address);
                  });

        std::vector<XfsExtentInfo> newExts;
        std::vector<uint16_t> bests(dataBlks.size(), 0);
        auto rollbackNewDirExts = [&]() {
            for (const auto& e : newExts) {
                freeLinearBlocksLocked(e.physicalBlock, static_cast<uint32_t>(e.blockCount));
            }
            newExts.clear();
        };

        for (size_t b = 0; b < dataBlks.size(); ++b) {
            uint64_t lin = 0;
            uint32_t got = 0;
            if (!allocBlocksLocked(blocksPerDirBlk, dirAg, lin, got, true) || got != blocksPerDirBlk) {
                rollbackNewDirExts();
                return false;
            }
            auto& d = dataBlks[b];
            XfsDir3DataHdr hdr{};
            hdr.hdr.magic = CpuToBe32(XFS_DIR3_DATA_MAGIC);
            hdr.hdr.blkno = CpuToBe64(lin * (blockSize_ / 512ULL));
            std::memcpy(hdr.hdr.uuid, metaUuid(), 16);
            hdr.hdr.owner = CpuToBe64(dirIno);

            if (d.pos < dirBlkSize) {
                const uint16_t rem = static_cast<uint16_t>(dirBlkSize - d.pos);
                uint16_t freeTagBe = CpuToBe16(XFS_DIR2_DATA_FREE_TAG);
                uint16_t remBe = CpuToBe16(rem);
                uint16_t tagBe = CpuToBe16(static_cast<uint16_t>(d.pos));
                std::memcpy(d.bytes.data() + d.pos, &freeTagBe, 2);
                std::memcpy(d.bytes.data() + d.pos + 2, &remBe, 2);
                std::memcpy(d.bytes.data() + dirBlkSize - 2, &tagBe, 2);
                hdr.best_free[0].offset = CpuToBe16(static_cast<uint16_t>(d.pos));
                hdr.best_free[0].length = remBe;
                bests[b] = rem;
            }
            std::memcpy(d.bytes.data(), &hdr, sizeof(hdr));
            Crc32c::StampLittleEndian(d.bytes, offsetof(XfsDir3BlkHdr, crc));
            if (!device_->writeBytes(lin * blockSize_, dirBlkSize, d.bytes.data())) {
                freeLinearBlocksLocked(lin, blocksPerDirBlk);
                rollbackNewDirExts();
                return false;
            }
            newExts.push_back({static_cast<uint64_t>(b) * blocksPerDirBlk, lin, blocksPerDirBlk, false});
        }

        // Write Leaf block(s) at logical offset XFS_DIR2_LEAF_OFFSET (32 GiB)
        const uint64_t leafLogicalBase = XFS_DIR2_LEAF_OFFSET / blockSize_;
        const size_t leafOverhead = sizeof(XfsDir3LeafHdr) + sizeof(XfsDir2LeafTail) + bests.size() * sizeof(uint16_t);
        const size_t singleLeafCap = (dirBlkSize > leafOverhead)
            ? ((dirBlkSize - leafOverhead) / sizeof(XfsDir2LeafEntry)) : 0U;
        const size_t multiLeafCap = (dirBlkSize - sizeof(XfsDir3LeafHdr)) / sizeof(XfsDir2LeafEntry);

        if (leafEnts.size() <= singleLeafCap) {
            uint64_t leafLin = 0;
            uint32_t got = 0;
            if (!allocBlocksLocked(blocksPerDirBlk, dirAg, leafLin, got, true) || got != blocksPerDirBlk) {
                rollbackNewDirExts();
                return false;
            }
            std::vector<uint8_t> leafBlk(dirBlkSize, 0);
            XfsDir3LeafHdr lhdr{};
            lhdr.info.magic = CpuToBe16(XFS_DIR3_LEAF1_MAGIC);
            lhdr.info.blkno = CpuToBe64(leafLin * (blockSize_ / 512ULL));
            std::memcpy(lhdr.info.uuid, metaUuid(), 16);
            lhdr.info.owner = CpuToBe64(dirIno);
            lhdr.count = CpuToBe16(static_cast<uint16_t>(leafEnts.size()));
            lhdr.stale = 0;
            std::memcpy(leafBlk.data(), &lhdr, sizeof(lhdr));

            for (size_t i = 0; i < leafEnts.size(); ++i) {
                XfsDir2LeafEntry be{ CpuToBe32(leafEnts[i].hashval), CpuToBe32(leafEnts[i].address) };
                std::memcpy(leafBlk.data() + sizeof(lhdr) + i * sizeof(be), &be, sizeof(be));
            }
            const size_t bestsOff = dirBlkSize - sizeof(XfsDir2LeafTail) - bests.size() * sizeof(uint16_t);
            for (size_t i = 0; i < bests.size(); ++i) {
                uint16_t bBe = CpuToBe16(bests[i]);
                std::memcpy(leafBlk.data() + bestsOff + i * 2, &bBe, 2);
            }
            XfsDir2LeafTail ltail{ CpuToBe32(static_cast<uint32_t>(bests.size())) };
            std::memcpy(leafBlk.data() + dirBlkSize - sizeof(ltail), &ltail, sizeof(ltail));
            Crc32c::StampLittleEndian(leafBlk, offsetof(XfsDa3BlkInfo, crc));
            if (!device_->writeBytes(leafLin * blockSize_, dirBlkSize, leafBlk.data())) {
                freeLinearBlocksLocked(leafLin, blocksPerDirBlk);
                rollbackNewDirExts();
                return false;
            }
            newExts.push_back({leafLogicalBase, leafLin, blocksPerDirBlk, false});
        } else {
            const size_t leafBlks = (leafEnts.size() + multiLeafCap - 1) / multiLeafCap;
            size_t idx = 0;
            for (size_t lb = 0; lb < leafBlks; ++lb) {
                const size_t cnt = std::min<size_t>(multiLeafCap, leafEnts.size() - idx);
                uint64_t leafLin = 0;
                uint32_t got = 0;
                if (!allocBlocksLocked(blocksPerDirBlk, dirAg, leafLin, got, true) || got != blocksPerDirBlk) {
                    rollbackNewDirExts();
                    return false;
                }
                std::vector<uint8_t> leafBlk(dirBlkSize, 0);
                XfsDir3LeafHdr lhdr{};
                lhdr.info.forw = CpuToBe32(lb + 1 < leafBlks ? static_cast<uint32_t>(lb + 1) : 0U);
                lhdr.info.back = CpuToBe32(lb > 0 ? static_cast<uint32_t>(lb - 1) : 0U);
                lhdr.info.magic = CpuToBe16(XFS_DIR3_LEAFN_MAGIC);
                lhdr.info.blkno = CpuToBe64(leafLin * (blockSize_ / 512ULL));
                std::memcpy(lhdr.info.uuid, metaUuid(), 16);
                lhdr.info.owner = CpuToBe64(dirIno);
                lhdr.count = CpuToBe16(static_cast<uint16_t>(cnt));
                std::memcpy(leafBlk.data(), &lhdr, sizeof(lhdr));
                for (size_t i = 0; i < cnt; ++i) {
                    XfsDir2LeafEntry be{ CpuToBe32(leafEnts[idx + i].hashval), CpuToBe32(leafEnts[idx + i].address) };
                    std::memcpy(leafBlk.data() + sizeof(lhdr) + i * sizeof(be), &be, sizeof(be));
                }
                Crc32c::StampLittleEndian(leafBlk, offsetof(XfsDa3BlkInfo, crc));
                if (!device_->writeBytes(leafLin * blockSize_, dirBlkSize, leafBlk.data())) {
                    freeLinearBlocksLocked(leafLin, blocksPerDirBlk);
                    rollbackNewDirExts();
                    return false;
                }
                newExts.push_back({leafLogicalBase + lb * blocksPerDirBlk, leafLin, blocksPerDirBlk, false});
                idx += cnt;
            }
        }

        std::vector<uint8_t> newFork;
        if (!writeExtentForkLocked(dirIno, dirAg, dirDi, newExts, newFork, oldBtreeBlocks)) {
            rollbackNewDirExts();
            return false;
        }
        dirDi.di_size = CpuToBe64(dataBlks.size() * dirBlkSize);
        if (!writeInodeLocked(dirIno, dirDi, newFork)) {
            rollbackNewDirExts();
            return false;
        }
        return freeOldDirBlocks();
    }

    // ------------------------------------------------------------------------
    // Path Splitting & Resolution
    // ------------------------------------------------------------------------
    static std::vector<std::string> SplitPath(const std::string& path) {
        std::vector<std::string> parts;
        std::string cur;
        for (char c : path) {
            if (c == '/' || c == '\\') {
                if (!cur.empty()) {
                    parts.push_back(std::move(cur));
                    cur.clear();
                }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) parts.push_back(std::move(cur));
        return parts;
    }

    static bool IsValidComponent(const std::string& name) noexcept {
        return !name.empty() && name.size() <= 255 && name != "." && name != "..";
    }

    bool resolvePathLocked(const std::string& path, uint64_t& outIno) const {
        if (!mounted_) return false;
        const auto parts = SplitPath(path);
        if (parts.empty()) {
            outIno = rootIno_;
            return true;
        }
        uint64_t curIno = rootIno_;
        for (const auto& part : parts) {
            std::vector<XfsDirEntryInfo> entries;
            if (!readDirectoryLocked(curIno, entries)) return false;
            bool found = false;
            for (const auto& e : entries) {
                if (e.name == part) {
                    curIno = e.inodeNumber;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        outIno = curIno;
        return true;
    }

    bool resolveParentLocked(const std::string& path, uint64_t& outParentIno, std::string& outName) const {
        const auto parts = SplitPath(path);
        if (parts.empty()) return false;
        outName = parts.back();
        if (!IsValidComponent(outName)) return false;

        uint64_t curIno = rootIno_;
        for (size_t i = 0; i + 1 < parts.size(); ++i) {
            std::vector<XfsDirEntryInfo> entries;
            if (!readDirectoryLocked(curIno, entries)) return false;
            bool found = false;
            for (const auto& e : entries) {
                if (e.name == parts[i]) {
                    curIno = e.inodeNumber;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        outParentIno = curIno;
        return true;
    }

    static void SplitDotEntries(const std::vector<XfsDirEntryInfo>& all,
                                uint64_t dirIno,
                                uint64_t& outParentIno,
                                std::vector<XfsDirEntryInfo>& outUser) {
        outParentIno = dirIno;
        outUser.clear();
        for (const auto& e : all) {
            if (e.name == ".") continue;
            if (e.name == "..") {
                outParentIno = e.inodeNumber;
                continue;
            }
            outUser.push_back(e);
        }
    }

    static void populateStat(uint64_t ino, const XfsDinode& di, XfsStat& st) noexcept {
        st.inodeNumber = ino;
        st.mode = Be16ToCpu(di.di_mode);
        st.nlink = (di.di_version == 1) ? Be16ToCpu(di.di_onlink) : Be32ToCpu(di.di_nlink);
        st.uid = Be32ToCpu(di.di_uid);
        st.gid = Be32ToCpu(di.di_gid);
        st.size = Be64ToCpu(di.di_size);
        st.nblocks = Be64ToCpu(di.di_nblocks);
        const uint64_t nextents = GetDinodeNextents(di);
        st.nextents = static_cast<uint32_t>(std::min<uint64_t>(nextents, std::numeric_limits<uint32_t>::max()));
        st.format = di.di_format;
        const bool bigtime = (di.di_version >= 3) && ((Be64ToCpu(di.di_flags2) & XFS_DIFLAG2_BIGTIME) != 0);
        st.atimeSec = DecodeDinodeTimestampSec(di.di_atime_sec, di.di_atime_nsec, bigtime);
        st.mtimeSec = DecodeDinodeTimestampSec(di.di_mtime_sec, di.di_mtime_nsec, bigtime);
        st.ctimeSec = DecodeDinodeTimestampSec(di.di_ctime_sec, di.di_ctime_nsec, bigtime);
        st.crtimeSec = (di.di_version >= 3)
            ? DecodeDinodeTimestampSec(di.di_crtime_sec, di.di_crtime_nsec, bigtime)
            : st.ctimeSec;
    }

    // ------------------------------------------------------------------------
    // Mutating File & Directory Implementations (All Direct-to-IBlockDevice)
    // ------------------------------------------------------------------------
    bool mkdirLocked(const std::string& path, uint16_t perms) {
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t parentIno = 0;
        std::string name;
        if (!resolveParentLocked(path, parentIno, name)) return false;

        XfsDinode parentDi{};
        std::vector<uint8_t> parentFork;
        if (!readInodeLocked(parentIno, parentDi, parentFork)) return false;
        if ((Be16ToCpu(parentDi.di_mode) & XFS_S_IFMT) != XFS_S_IFDIR) return false;

        std::vector<XfsDirEntryInfo> allEntries;
        if (!readDirectoryLocked(parentIno, allEntries)) return false;
        uint64_t grandParentIno = parentIno;
        std::vector<XfsDirEntryInfo> userEntries;
        SplitDotEntries(allEntries, parentIno, grandParentIno, userEntries);
        for (const auto& e : userEntries) {
            if (e.name == name) return false; // already exists
        }

        // Distribute new directories across AGs using rotor policy
        const uint32_t targetAg = (dirRotorAg_++) % agCount_;
        uint64_t newIno = 0;
        if (!allocInodeLocked(targetAg, newIno)) return false;

        const uint32_t nowSec = CurrentUnixSec();
        XfsDinode newDi{};
        newDi.di_magic = CpuToBe16(XFS_DINODE_MAGIC);
        newDi.di_mode = CpuToBe16(static_cast<uint16_t>(XFS_S_IFDIR | (perms & 07777U)));
        newDi.di_version = 3;
        newDi.di_format = XFS_DINODE_FMT_LOCAL;
        newDi.di_nlink = CpuToBe32(2);
        newDi.di_atime_sec = CpuToBe32(nowSec);
        newDi.di_mtime_sec = CpuToBe32(nowSec);
        newDi.di_ctime_sec = CpuToBe32(nowSec);
        newDi.di_crtime_sec = CpuToBe32(nowSec);

        const bool use64 = (parentIno > 0xFFFFFFFFULL);
        std::vector<uint8_t> sf;
        sf.push_back(0);
        sf.push_back(use64 ? 1U : 0U);
        if (!use64) {
            uint32_t p32 = CpuToBe32(static_cast<uint32_t>(parentIno));
            const auto* b = reinterpret_cast<const uint8_t*>(&p32);
            sf.insert(sf.end(), b, b + 4);
        } else {
            uint64_t p64 = CpuToBe64(parentIno);
            const auto* b = reinterpret_cast<const uint8_t*>(&p64);
            sf.insert(sf.end(), b, b + 8);
        }
        newDi.di_size = CpuToBe64(sf.size());
        if (!writeInodeLocked(newIno, newDi, sf)) return false;

        userEntries.push_back({newIno, name, XFS_DIR3_FT_DIR});
        parentDi.di_nlink = CpuToBe32(Be32ToCpu(parentDi.di_nlink) + 1U);
        return writeDirectoryLocked(parentIno, grandParentIno, parentDi, userEntries);
    }

    bool createFileLocked(const std::string& path, uint16_t perms, uint64_t* outIno) {
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t parentIno = 0;
        std::string name;
        if (!resolveParentLocked(path, parentIno, name)) return false;

        XfsDinode parentDi{};
        std::vector<uint8_t> parentFork;
        if (!readInodeLocked(parentIno, parentDi, parentFork)) return false;
        if ((Be16ToCpu(parentDi.di_mode) & XFS_S_IFMT) != XFS_S_IFDIR) return false;

        std::vector<XfsDirEntryInfo> allEntries;
        if (!readDirectoryLocked(parentIno, allEntries)) return false;
        uint64_t grandParentIno = parentIno;
        std::vector<XfsDirEntryInfo> userEntries;
        SplitDotEntries(allEntries, parentIno, grandParentIno, userEntries);
        for (const auto& e : userEntries) {
            if (e.name == name) return false;
        }

        const uint32_t parentAg = static_cast<uint32_t>(parentIno >> (sb_.sb_agblklog + sb_.sb_inopblog));
        uint64_t newIno = 0;
        if (!allocInodeLocked(parentAg, newIno)) return false;

        const uint32_t nowSec = CurrentUnixSec();
        XfsDinode newDi{};
        newDi.di_magic = CpuToBe16(XFS_DINODE_MAGIC);
        newDi.di_mode = CpuToBe16(static_cast<uint16_t>(XFS_S_IFREG | (perms & 07777U)));
        newDi.di_version = 3;
        newDi.di_format = XFS_DINODE_FMT_EXTENTS;
        newDi.di_nlink = CpuToBe32(1);
        newDi.di_atime_sec = CpuToBe32(nowSec);
        newDi.di_mtime_sec = CpuToBe32(nowSec);
        newDi.di_ctime_sec = CpuToBe32(nowSec);
        newDi.di_crtime_sec = CpuToBe32(nowSec);
        newDi.di_size = 0;
        newDi.di_nblocks = 0;
        newDi.di_nextents = 0;
        if (!writeInodeLocked(newIno, newDi, {})) return false;

        userEntries.push_back({newIno, name, XFS_DIR3_FT_REG_FILE});
        if (!writeDirectoryLocked(parentIno, grandParentIno, parentDi, userEntries)) return false;
        if (outIno) *outIno = newIno;
        return true;
    }

    bool writeFileLocked(const std::string& path, uint64_t offset, std::span<const uint8_t> data,
                         bool createIfMissing) {
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t ino = 0;
        if (!resolvePathLocked(path, ino)) {
            if (!createIfMissing) return false;
            if (!createFileLocked(path, 0644, &ino)) return false;
        }
        return writeFileInodeLocked(ino, offset, data);
    }

    bool writeFileInodeLocked(uint64_t ino, uint64_t offset, std::span<const uint8_t> data) {
        XfsDinode di{};
        std::vector<uint8_t> fork;
        if (!readInodeLocked(ino, di, fork)) return false;
        if ((Be16ToCpu(di.di_mode) & XFS_S_IFMT) != XFS_S_IFREG) return false;

        const uint32_t prefAg = static_cast<uint32_t>(ino >> (sb_.sb_agblklog + sb_.sb_inopblog));
        std::vector<XfsExtentInfo> extents;
        std::vector<uint64_t> oldBtreeBlocks;

        if (di.di_format == XFS_DINODE_FMT_EXTENTS || di.di_format == XFS_DINODE_FMT_BTREE) {
            if (!resolveExtentsLocked(di, fork, extents, &oldBtreeBlocks)) return false;
        }

        if (data.empty()) {
            const uint32_t nowSec = CurrentUnixSec();
            di.di_mtime_sec = CpuToBe32(nowSec);
            di.di_ctime_sec = CpuToBe32(nowSec);
            return writeInodeLocked(ino, di, fork);
        }

        auto findExtentForBlock = [&](uint64_t lb, size_t& outIdx) -> bool {
            for (size_t i = 0; i < extents.size(); ++i) {
                if (lb >= extents[i].logicalBlock && lb < extents[i].logicalBlock + extents[i].blockCount) {
                    outIdx = i;
                    return true;
                }
            }
            return false;
        };

        auto markBlockWritten = [&](size_t extIdx, uint64_t lb) {
            XfsExtentInfo e = extents[extIdx];
            if (!e.unwritten) return;
            extents.erase(extents.begin() + static_cast<ptrdiff_t>(extIdx));
            const uint64_t rel = lb - e.logicalBlock;
            if (rel > 0) {
                extents.push_back({e.logicalBlock, e.physicalBlock, rel, true});
            }
            extents.push_back({lb, e.physicalBlock + rel, 1, false});
            if (rel + 1 < e.blockCount) {
                extents.push_back({lb + 1, e.physicalBlock + rel + 1, e.blockCount - rel - 1, true});
            }
        };

        if (offset > (std::numeric_limits<uint64_t>::max)() - data.size()) return false;
        const uint64_t endOffset = offset + data.size();
        const uint64_t firstBlock = offset / blockSize_;
        const uint64_t lastBlock = (endOffset - 1) / blockSize_;

        uint64_t lb = firstBlock;
        std::vector<uint8_t> blkBuf(blockSize_, 0);

        while (lb <= lastBlock) {
            size_t extIdx = 0;
            if (findExtentForBlock(lb, extIdx)) {
                const uint64_t physBlk = extents[extIdx].physicalBlock + (lb - extents[extIdx].logicalBlock);
                const bool wasUnwritten = extents[extIdx].unwritten;

                const uint64_t blkStartFileOff = lb * blockSize_;
                const size_t inBlkOff = (offset > blkStartFileOff) ? static_cast<size_t>(offset - blkStartFileOff) : 0;
                const uint64_t blkEndFileOff = blkStartFileOff + blockSize_;
                const size_t writeEndInBlk = static_cast<size_t>(std::min<uint64_t>(endOffset, blkEndFileOff) - blkStartFileOff);
                const size_t chunkLen = writeEndInBlk - inBlkOff;
                const size_t srcOff = static_cast<size_t>((blkStartFileOff + inBlkOff) - offset);

                if (inBlkOff == 0 && chunkLen == blockSize_) {
                    if (!device_->writeBytes(physBlk * blockSize_, blockSize_, data.data() + srcOff)) return false;
                } else {
                    if (wasUnwritten) {
                        std::fill(blkBuf.begin(), blkBuf.end(), 0);
                    } else {
                        if (!device_->readBytes(physBlk * blockSize_, blockSize_, blkBuf.data())) return false;
                    }
                    std::memcpy(blkBuf.data() + inBlkOff, data.data() + srcOff, chunkLen);
                    if (!device_->writeBytes(physBlk * blockSize_, blockSize_, blkBuf.data())) return false;
                }
                if (wasUnwritten) markBlockWritten(extIdx, lb);
                ++lb;
            } else {
                // Find contiguous unmapped run [lb .. runEnd]
                uint64_t runEnd = lb;
                size_t dummy = 0;
                while (runEnd < lastBlock && !findExtentForBlock(runEnd + 1, dummy) &&
                       (runEnd - lb + 1) < 256U) {
                    ++runEnd;
                }
                uint32_t remaining = static_cast<uint32_t>(runEnd - lb + 1);
                uint64_t curLb = lb;
                while (remaining > 0) {
                    uint64_t physStart = 0;
                    uint32_t got = 0;
                    if (!allocBlocksLocked(remaining, prefAg, physStart, got, false) || got == 0) return false;

                    for (uint32_t j = 0; j < got; ++j) {
                        const uint64_t thisLb = curLb + j;
                        const uint64_t blkStartFileOff = thisLb * blockSize_;
                        const size_t inBlkOff = (offset > blkStartFileOff)
                            ? static_cast<size_t>(offset - blkStartFileOff) : 0;
                        const uint64_t blkEndFileOff = blkStartFileOff + blockSize_;
                        const size_t writeEndInBlk = static_cast<size_t>(
                            std::min<uint64_t>(endOffset, blkEndFileOff) - blkStartFileOff);
                        const size_t chunkLen = writeEndInBlk - inBlkOff;
                        const size_t srcOff = static_cast<size_t>((blkStartFileOff + inBlkOff) - offset);

                        if (inBlkOff == 0 && chunkLen == blockSize_) {
                            if (!device_->writeBytes((physStart + j) * blockSize_, blockSize_, data.data() + srcOff)) {
                                return false;
                            }
                        } else {
                            std::fill(blkBuf.begin(), blkBuf.end(), 0);
                            std::memcpy(blkBuf.data() + inBlkOff, data.data() + srcOff, chunkLen);
                            if (!device_->writeBytes((physStart + j) * blockSize_, blockSize_, blkBuf.data())) {
                                return false;
                            }
                        }
                    }

                    extents.push_back({curLb, physStart, got, false});
                    curLb += got;
                    remaining -= got;
                }
                lb = runEnd + 1;
            }
        }

        const uint32_t nowSec = CurrentUnixSec();
        const uint64_t oldSize = Be64ToCpu(di.di_size);
        di.di_size = CpuToBe64(std::max<uint64_t>(oldSize, endOffset));
        di.di_mtime_sec = CpuToBe32(nowSec);
        di.di_ctime_sec = CpuToBe32(nowSec);
        di.di_changecount = CpuToBe64(Be64ToCpu(di.di_changecount) + 1ULL);

        std::vector<uint8_t> newFork;
        if (!writeExtentForkLocked(ino, prefAg, di, std::move(extents), newFork, oldBtreeBlocks)) return false;
        return writeInodeLocked(ino, di, newFork);
    }

    bool truncateInodeLocked(uint64_t ino, uint64_t newSize) {
        XfsDinode di{};
        std::vector<uint8_t> fork;
        if (!readInodeLocked(ino, di, fork)) return false;
        if ((Be16ToCpu(di.di_mode) & XFS_S_IFMT) != XFS_S_IFREG) return false;

        const uint64_t oldSize = Be64ToCpu(di.di_size);
        const uint32_t nowSec = CurrentUnixSec();
        di.di_mtime_sec = CpuToBe32(nowSec);
        di.di_ctime_sec = CpuToBe32(nowSec);
        di.di_changecount = CpuToBe64(Be64ToCpu(di.di_changecount) + 1ULL);

        if (newSize >= oldSize) {
            di.di_size = CpuToBe64(newSize);
            return writeInodeLocked(ino, di, fork);
        }

        std::vector<XfsExtentInfo> extents;
        std::vector<uint64_t> oldBtreeBlocks;
        if (di.di_format == XFS_DINODE_FMT_EXTENTS || di.di_format == XFS_DINODE_FMT_BTREE) {
            if (!resolveExtentsLocked(di, fork, extents, &oldBtreeBlocks)) return false;
        }

        const uint64_t keepBlocks = (newSize + blockSize_ - 1) / blockSize_;
        std::vector<XfsExtentInfo> kept;
        for (const auto& e : extents) {
            if (e.logicalBlock >= keepBlocks) {
                if (!freeLinearBlocksLocked(e.physicalBlock, static_cast<uint32_t>(e.blockCount))) return false;
            } else if (e.logicalBlock + e.blockCount > keepBlocks) {
                const uint64_t keepCnt = keepBlocks - e.logicalBlock;
                const uint32_t freeCnt = static_cast<uint32_t>(e.blockCount - keepCnt);
                if (!freeLinearBlocksLocked(e.physicalBlock + keepCnt, freeCnt)) return false;
                kept.push_back({e.logicalBlock, e.physicalBlock, keepCnt, e.unwritten});
            } else {
                kept.push_back(e);
            }
        }

        // Zero trailing bytes in the final kept block if newSize is not block-aligned
        if (newSize > 0 && (newSize % blockSize_) != 0) {
            const uint64_t lastLb = keepBlocks - 1;
            const size_t tailOff = static_cast<size_t>(newSize % blockSize_);
            for (const auto& e : kept) {
                if (!e.unwritten && lastLb >= e.logicalBlock && lastLb < e.logicalBlock + e.blockCount) {
                    const uint64_t phys = e.physicalBlock + (lastLb - e.logicalBlock);
                    std::vector<uint8_t> zeros(blockSize_ - tailOff, 0);
                    if (!device_->writeBytes(phys * blockSize_ + tailOff, zeros.size(), zeros.data())) return false;
                    break;
                }
            }
        }

        const uint32_t prefAg = static_cast<uint32_t>(ino >> (sb_.sb_agblklog + sb_.sb_inopblog));
        di.di_size = CpuToBe64(newSize);
        std::vector<uint8_t> newFork;
        if (!writeExtentForkLocked(ino, prefAg, di, std::move(kept), newFork, oldBtreeBlocks)) return false;
        return writeInodeLocked(ino, di, newFork);
    }

    bool freeInodeDataAndBtreeLocked(uint64_t ino) {
        XfsDinode di{};
        std::vector<uint8_t> fork;
        if (!readInodeLocked(ino, di, fork)) return false;
        if (di.di_format == XFS_DINODE_FMT_EXTENTS || di.di_format == XFS_DINODE_FMT_BTREE) {
            std::vector<XfsExtentInfo> exts;
            std::vector<uint64_t> btBlocks;
            if (!resolveExtentsLocked(di, fork, exts, &btBlocks)) return false;
            for (const auto& e : exts) {
                if (!freeLinearBlocksLocked(e.physicalBlock, static_cast<uint32_t>(e.blockCount))) return false;
            }
            for (uint64_t bt : btBlocks) {
                if (!freeLinearBlocksLocked(bt, 1)) return false;
            }
        }
        return true;
    }

    bool deleteFileLocked(const std::string& path) {
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t parentIno = 0;
        std::string name;
        if (!resolveParentLocked(path, parentIno, name)) return false;

        XfsDinode parentDi{};
        std::vector<uint8_t> parentFork;
        if (!readInodeLocked(parentIno, parentDi, parentFork)) return false;

        std::vector<XfsDirEntryInfo> allEntries;
        if (!readDirectoryLocked(parentIno, allEntries)) return false;
        uint64_t grandParentIno = parentIno;
        std::vector<XfsDirEntryInfo> userEntries;
        SplitDotEntries(allEntries, parentIno, grandParentIno, userEntries);

        auto it = std::find_if(userEntries.begin(), userEntries.end(),
                               [&](const XfsDirEntryInfo& e) { return e.name == name; });
        if (it == userEntries.end()) return false;
        const uint64_t targetIno = it->inodeNumber;

        XfsDinode targetDi{};
        std::vector<uint8_t> targetFork;
        if (!readInodeLocked(targetIno, targetDi, targetFork)) return false;
        if ((Be16ToCpu(targetDi.di_mode) & XFS_S_IFMT) == XFS_S_IFDIR) return false;

        userEntries.erase(it);
        if (!writeDirectoryLocked(parentIno, grandParentIno, parentDi, userEntries)) return false;

        uint32_t nlink = Be32ToCpu(targetDi.di_nlink);
        if (nlink <= 1) {
            if (!freeInodeDataAndBtreeLocked(targetIno)) return false;
            return freeInodeLocked(targetIno);
        }
        targetDi.di_nlink = CpuToBe32(nlink - 1U);
        targetDi.di_ctime_sec = CpuToBe32(CurrentUnixSec());
        return writeInodeLocked(targetIno, targetDi, targetFork);
    }

    bool removeDirectoryLocked(const std::string& path) {
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t parentIno = 0;
        std::string name;
        if (!resolveParentLocked(path, parentIno, name)) return false;

        XfsDinode parentDi{};
        std::vector<uint8_t> parentFork;
        if (!readInodeLocked(parentIno, parentDi, parentFork)) return false;

        std::vector<XfsDirEntryInfo> allEntries;
        if (!readDirectoryLocked(parentIno, allEntries)) return false;
        uint64_t grandParentIno = parentIno;
        std::vector<XfsDirEntryInfo> userEntries;
        SplitDotEntries(allEntries, parentIno, grandParentIno, userEntries);

        auto it = std::find_if(userEntries.begin(), userEntries.end(),
                               [&](const XfsDirEntryInfo& e) { return e.name == name; });
        if (it == userEntries.end()) return false;
        const uint64_t targetIno = it->inodeNumber;
        if (targetIno == rootIno_) return false;

        XfsDinode targetDi{};
        std::vector<uint8_t> targetFork;
        if (!readInodeLocked(targetIno, targetDi, targetFork)) return false;
        if ((Be16ToCpu(targetDi.di_mode) & XFS_S_IFMT) != XFS_S_IFDIR) return false;

        std::vector<XfsDirEntryInfo> childEntries;
        if (!readDirectoryLocked(targetIno, childEntries)) return false;
        uint64_t dummyParent = 0;
        std::vector<XfsDirEntryInfo> childUser;
        SplitDotEntries(childEntries, targetIno, dummyParent, childUser);
        if (!childUser.empty()) return false; // Directory not empty

        userEntries.erase(it);
        uint32_t parentNlink = Be32ToCpu(parentDi.di_nlink);
        if (parentNlink > 2) parentDi.di_nlink = CpuToBe32(parentNlink - 1U);
        if (!writeDirectoryLocked(parentIno, grandParentIno, parentDi, userEntries)) return false;

        if (!freeInodeDataAndBtreeLocked(targetIno)) return false;
        return freeInodeLocked(targetIno);
    }

    bool isAncestorDirLocked(uint64_t potentialAncestorIno, uint64_t startDirIno) const {
        uint64_t cur = startDirIno;
        for (int depth = 0; depth < 256; ++depth) {
            if (cur == potentialAncestorIno) return true;
            if (cur == rootIno_) return false;
            std::vector<XfsDirEntryInfo> entries;
            if (!readDirectoryLocked(cur, entries)) return false;
            uint64_t nextParent = cur;
            for (const auto& e : entries) {
                if (e.name == "..") { nextParent = e.inodeNumber; break; }
            }
            if (nextParent == cur) return false;
            cur = nextParent;
        }
        return false;
    }

    bool renameLocked(const std::string& oldPath, const std::string& newPath, bool replaceIfExists) {
        if (!mounted_ || readOnly_ || !allocatorReady_) return false;
        uint64_t oldParentIno = 0, newParentIno = 0;
        std::string oldName, newName;
        if (!resolveParentLocked(oldPath, oldParentIno, oldName)) return false;
        if (!resolveParentLocked(newPath, newParentIno, newName)) return false;

        if (oldParentIno == newParentIno && oldName == newName) return true;

        std::vector<XfsDirEntryInfo> oldAll;
        if (!readDirectoryLocked(oldParentIno, oldAll)) return false;
        uint64_t oldGrandParent = oldParentIno;
        std::vector<XfsDirEntryInfo> oldUser;
        SplitDotEntries(oldAll, oldParentIno, oldGrandParent, oldUser);

        auto srcIt = std::find_if(oldUser.begin(), oldUser.end(),
                                  [&](const XfsDirEntryInfo& e) { return e.name == oldName; });
        if (srcIt == oldUser.end()) return false;
        const uint64_t srcIno = srcIt->inodeNumber;
        const uint8_t srcFtype = srcIt->fileType;

        XfsDinode srcDi{};
        std::vector<uint8_t> srcFork;
        if (!readInodeLocked(srcIno, srcDi, srcFork)) return false;
        const bool srcIsDir = (Be16ToCpu(srcDi.di_mode) & XFS_S_IFMT) == XFS_S_IFDIR;
        if (srcIsDir && isAncestorDirLocked(srcIno, newParentIno)) return false; // Prevent cycle

        // Handle same-parent rename cleanly in one rewrite
        if (oldParentIno == newParentIno) {
            uint64_t replacedIno = 0;
            bool replacedIsDir = false;
            auto dstIt = std::find_if(oldUser.begin(), oldUser.end(),
                                      [&](const XfsDirEntryInfo& e) { return e.name == newName; });
            if (dstIt != oldUser.end()) {
                if (!replaceIfExists) return false;
                replacedIno = dstIt->inodeNumber;
                if (replacedIno == srcIno) return true;
                XfsDinode dstDi{};
                std::vector<uint8_t> dstFork;
                if (!readInodeLocked(replacedIno, dstDi, dstFork)) return false;
                replacedIsDir = (Be16ToCpu(dstDi.di_mode) & XFS_S_IFMT) == XFS_S_IFDIR;
                if (replacedIsDir != srcIsDir) return false;
                if (replacedIsDir) {
                    std::vector<XfsDirEntryInfo> dstChildren, dstUser;
                    uint64_t dummy = 0;
                    if (!readDirectoryLocked(replacedIno, dstChildren)) return false;
                    SplitDotEntries(dstChildren, replacedIno, dummy, dstUser);
                    if (!dstUser.empty()) return false;
                }
                oldUser.erase(dstIt);
                // Re-locate srcIt after erase
                srcIt = std::find_if(oldUser.begin(), oldUser.end(),
                                     [&](const XfsDirEntryInfo& e) { return e.name == oldName; });
            }

            srcIt->name = newName;
            XfsDinode parentDi{};
            std::vector<uint8_t> parentFork;
            if (!readInodeLocked(oldParentIno, parentDi, parentFork)) return false;
            if (replacedIno != 0 && replacedIsDir) {
                uint32_t nl = Be32ToCpu(parentDi.di_nlink);
                if (nl > 2) parentDi.di_nlink = CpuToBe32(nl - 1U);
            }
            if (!writeDirectoryLocked(oldParentIno, oldGrandParent, parentDi, oldUser)) return false;

            if (replacedIno != 0) {
                if (!freeInodeDataAndBtreeLocked(replacedIno)) return false;
                if (!freeInodeLocked(replacedIno)) return false;
            }
            srcDi.di_ctime_sec = CpuToBe32(CurrentUnixSec());
            return writeInodeLocked(srcIno, srcDi, srcFork);
        }

        // Cross-directory rename
        std::vector<XfsDirEntryInfo> newAll;
        if (!readDirectoryLocked(newParentIno, newAll)) return false;
        uint64_t newGrandParent = newParentIno;
        std::vector<XfsDirEntryInfo> newUser;
        SplitDotEntries(newAll, newParentIno, newGrandParent, newUser);

        uint64_t replacedIno = 0;
        bool replacedIsDir = false;
        auto dstIt = std::find_if(newUser.begin(), newUser.end(),
                                  [&](const XfsDirEntryInfo& e) { return e.name == newName; });
        if (dstIt != newUser.end()) {
            if (!replaceIfExists) return false;
            replacedIno = dstIt->inodeNumber;
            XfsDinode dstDi{};
            std::vector<uint8_t> dstFork;
            if (!readInodeLocked(replacedIno, dstDi, dstFork)) return false;
            replacedIsDir = (Be16ToCpu(dstDi.di_mode) & XFS_S_IFMT) == XFS_S_IFDIR;
            if (replacedIsDir != srcIsDir) return false;
            if (replacedIsDir) {
                std::vector<XfsDirEntryInfo> dstChildren, dstUser;
                uint64_t dummy = 0;
                if (!readDirectoryLocked(replacedIno, dstChildren)) return false;
                SplitDotEntries(dstChildren, replacedIno, dummy, dstUser);
                if (!dstUser.empty()) return false;
            }
            newUser.erase(dstIt);
        }

        newUser.push_back({srcIno, newName, srcFtype});
        oldUser.erase(srcIt);

        XfsDinode newParentDi{}, oldParentDi{};
        std::vector<uint8_t> tmpFork;
        if (!readInodeLocked(newParentIno, newParentDi, tmpFork)) return false;
        if (!readInodeLocked(oldParentIno, oldParentDi, tmpFork)) return false;

        if (srcIsDir) {
            if (!replacedIsDir) {
                newParentDi.di_nlink = CpuToBe32(Be32ToCpu(newParentDi.di_nlink) + 1U);
            }
            uint32_t oldNl = Be32ToCpu(oldParentDi.di_nlink);
            if (oldNl > 2) oldParentDi.di_nlink = CpuToBe32(oldNl - 1U);
        }

        if (!writeDirectoryLocked(newParentIno, newGrandParent, newParentDi, newUser)) return false;
        if (!writeDirectoryLocked(oldParentIno, oldGrandParent, oldParentDi, oldUser)) return false;

        if (srcIsDir) {
            // Update ".." inside moved directory to point to newParentIno
            std::vector<XfsDirEntryInfo> movedAll, movedUser;
            uint64_t oldDotDot = 0;
            if (!readDirectoryLocked(srcIno, movedAll)) return false;
            SplitDotEntries(movedAll, srcIno, oldDotDot, movedUser);
            if (!writeDirectoryLocked(srcIno, newParentIno, srcDi, movedUser)) return false;
        } else {
            srcDi.di_ctime_sec = CpuToBe32(CurrentUnixSec());
            if (!writeInodeLocked(srcIno, srcDi, srcFork)) return false;
        }

        if (replacedIno != 0) {
            if (!freeInodeDataAndBtreeLocked(replacedIno)) return false;
            if (!freeInodeLocked(replacedIno)) return false;
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Real On-Disk Bit-Rot Scrub / Check & Superblock Repair
    // ------------------------------------------------------------------------
    bool checkLocked(XfsScrubReport& report) {
        report = XfsScrubReport{};
        if (!mounted_ || !device_) return false;

        report.totalBlocks = totalBlocks_;
        report.freeBlocks = Be64ToCpu(sb_.sb_fdblocks);
        report.totalInodes = Be64ToCpu(sb_.sb_icount);
        report.freeInodes = Be64ToCpu(sb_.sb_ifree);
        report.volumeLabel = label_;

        auto recordErr = [&](uint32_t& category, const std::string& msg) {
            category++;
            report.errorsDetected++;
            if (report.messages.size() < 64) report.messages.push_back(msg);
        };

        const uint32_t maxAgs = std::min<uint32_t>(agCount_, MAX_SCRUB_AGS);
        const uint64_t volumeBytes = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        uint64_t sumAgFreeBlocks = 0;
        uint64_t sumAgInodes = 0;
        uint64_t sumAgFreeInodes = 0;
        bool hasRealBtrees = false;

        // 1. Verify EVERY AG Superblock (AG 0 primary + AG 1..N-1 backups), AGF, AGI, AGFL, and AG B+trees
        for (uint32_t ag = 0; ag < maxAgs; ++ag) {
            const uint64_t agBaseByte = static_cast<uint64_t>(ag) * agBlocks_ * static_cast<uint64_t>(blockSize_);
            if (agBaseByte + static_cast<uint64_t>(sectSize_) * 3ULL > volumeBytes) {
                recordErr(report.superblockErrors, "AG " + std::to_string(ag) + " extends beyond volume");
                break;
            }

            // 1a. AG Superblock (Sector 0) - Direct from IBlockDevice
            std::vector<uint8_t> sbSec(sectSize_, 0);
            if (!device_->readBytes(agBaseByte, sectSize_, sbSec.data())) {
                recordErr(report.superblockErrors, "Failed reading AG " + std::to_string(ag) + " superblock");
            } else {
                XfsSuperBlock diskSb{};
                if (!VerifySuperblockSector(sbSec, diskSb)) {
                    recordErr(report.superblockErrors,
                              "AG " + std::to_string(ag) + " superblock magic/geometry/CRC32C corruption");
                } else if (ag > 0 && !IsUuidZero(sb_.sb_uuid) &&
                           std::memcmp(diskSb.sb_uuid, sb_.sb_uuid, 16) != 0) {
                    recordErr(report.superblockErrors,
                              "AG " + std::to_string(ag) + " backup superblock UUID mismatch");
                }
            }
            report.scannedBlocks++;

            // 1b. AGF (Sector 1) - Direct from IBlockDevice + Big-Endian CRC32C
            std::vector<uint8_t> agfSec(sectSize_, 0);
            XfsAgf agf{};
            bool agfValid = false;
            if (!device_->readBytes(agBaseByte + sectSize_, sectSize_, agfSec.data())) {
                recordErr(report.agfErrors, "Failed reading AG " + std::to_string(ag) + " AGF");
            } else {
                std::memcpy(&agf, agfSec.data(), sizeof(agf));
                if (Be32ToCpu(agf.agf_magicnum) != XFS_AGF_MAGIC || Be32ToCpu(agf.agf_seqno) != ag) {
                    recordErr(report.agfErrors, "AG " + std::to_string(ag) + " AGF magic/seqno mismatch");
                } else if (isV5() && !Crc32c::VerifyLittleEndian(agfSec, offsetof(XfsAgf, agf_crc))) {
                    recordErr(report.agfErrors, "AG " + std::to_string(ag) + " AGF CRC32C mismatch");
                } else {
                    agfValid = true;
                    sumAgFreeBlocks += static_cast<uint64_t>(Be32ToCpu(agf.agf_freeblks)) +
                                       static_cast<uint64_t>(Be32ToCpu(agf.agf_flcount)) +
                                       static_cast<uint64_t>(Be32ToCpu(agf.agf_btreeblks));
                }
            }

            // 1c. AGI (Sector 2) - Direct from IBlockDevice + Big-Endian CRC32C
            std::vector<uint8_t> agiSec(sectSize_, 0);
            XfsAgi agi{};
            bool agiValid = false;
            if (!device_->readBytes(agBaseByte + 2ULL * sectSize_, sectSize_, agiSec.data())) {
                recordErr(report.agiErrors, "Failed reading AG " + std::to_string(ag) + " AGI");
            } else {
                std::memcpy(&agi, agiSec.data(), sizeof(agi));
                if (Be32ToCpu(agi.agi_magicnum) != XFS_AGI_MAGIC || Be32ToCpu(agi.agi_seqno) != ag) {
                    recordErr(report.agiErrors, "AG " + std::to_string(ag) + " AGI magic/seqno mismatch");
                } else if (isV5() && !Crc32c::VerifyLittleEndian(agiSec, offsetof(XfsAgi, agi_crc))) {
                    recordErr(report.agiErrors, "AG " + std::to_string(ag) + " AGI CRC32C mismatch");
                } else {
                    agiValid = true;
                    sumAgInodes += Be32ToCpu(agi.agi_count);
                    sumAgFreeInodes += Be32ToCpu(agi.agi_freecount);
                }
            }

            // 1d. AGFL (Sector 3) - Verify if v5-initialized
            if (agBaseByte + 4ULL * sectSize_ <= volumeBytes) {
                std::vector<uint8_t> agflSec(sectSize_, 0);
                if (device_->readBytes(agBaseByte + 3ULL * sectSize_, sectSize_, agflSec.data())) {
                    XfsAgfl agfl{};
                    std::memcpy(&agfl, agflSec.data(), sizeof(agfl));
                    if (Be32ToCpu(agfl.agfl_magicnum) == XFS_AGFL_MAGIC &&
                        (!IsUuidZero(agfl.agfl_uuid) || agfl.agfl_crc != 0)) {
                        if (Be32ToCpu(agfl.agfl_seqno) != ag ||
                            !Crc32c::VerifyLittleEndian(agflSec, offsetof(XfsAgfl, agfl_crc))) {
                            recordErr(report.agflErrors, "AG " + std::to_string(ag) + " AGFL CRC32C mismatch");
                        }
                    }
                }
            }

            // 1e. Free-Space B+trees (AB3B, AB3C) & Inode B+tree (IAB3)
            if (agfValid) {
                const uint32_t bnoRoot = Be32ToCpu(agf.agf_roots[0]);
                const uint32_t cntRoot = Be32ToCpu(agf.agf_roots[1]);
                const uint32_t bnoLvl = Be32ToCpu(agf.agf_levels[0]);
                const uint32_t cntLvl = Be32ToCpu(agf.agf_levels[1]);
                if (bnoRoot != 0 && bnoLvl > 0) {
                    hasRealBtrees = true;
                    std::vector<FreeExtent> bnoExts, cntExts;
                    if (bnoLvl > MAX_BTREE_LEVEL + 1U ||
                        !traverseShortBtreeLocked(ag, bnoRoot, XFS_ABTB_CRC_MAGIC,
                                                  static_cast<uint16_t>(bnoLvl - 1),
                                                  &bnoExts, nullptr, nullptr, true)) {
                        recordErr(report.btreeErrors, "AG " + std::to_string(ag) + " AB3B B+tree corruption");
                    } else {
                        uint64_t bnoSum = 0;
                        for (const auto& fe : bnoExts) bnoSum += fe.count;
                        if (bnoSum != Be32ToCpu(agf.agf_freeblks)) {
                            recordErr(report.btreeErrors, "AG " + std::to_string(ag) + " AB3B free block count mismatch");
                        }
                        report.scannedBlocks++;
                    }
                    if (cntRoot != 0 && cntLvl > 0) {
                        if (cntLvl > MAX_BTREE_LEVEL + 1U ||
                            !traverseShortBtreeLocked(ag, cntRoot, XFS_ABTC_CRC_MAGIC,
                                                      static_cast<uint16_t>(cntLvl - 1),
                                                      &cntExts, nullptr, nullptr, true)) {
                            recordErr(report.btreeErrors, "AG " + std::to_string(ag) + " AB3C B+tree corruption");
                        } else {
                            uint64_t cntSum = 0;
                            for (const auto& fe : cntExts) cntSum += fe.count;
                            if (cntSum != Be32ToCpu(agf.agf_freeblks)) {
                                recordErr(report.btreeErrors, "AG " + std::to_string(ag) + " AB3C free block count mismatch");
                            }
                            report.scannedBlocks++;
                        }
                    }
                }
            }

            if (agiValid) {
                const uint32_t inoRoot = Be32ToCpu(agi.agi_root);
                const uint32_t inoLvl = Be32ToCpu(agi.agi_level);
                if (inoRoot != 0 && inoLvl > 0) {
                    std::vector<InoChunk> chunks;
                    if (inoLvl > MAX_BTREE_LEVEL + 1U ||
                        !traverseShortBtreeLocked(ag, inoRoot, XFS_IBT_CRC_MAGIC,
                                                  static_cast<uint16_t>(inoLvl - 1),
                                                  nullptr, &chunks, nullptr, true)) {
                        recordErr(report.btreeErrors, "AG " + std::to_string(ag) + " IAB3 B+tree corruption");
                    } else {
                        uint64_t chunkInos = 0;
                        uint64_t chunkFree = 0;
                        for (const auto& ch : chunks) {
                            chunkInos += ch.count;
                            chunkFree += ch.freeCount;
                        }
                        if (chunkInos != Be32ToCpu(agi.agi_count) || chunkFree != Be32ToCpu(agi.agi_freecount)) {
                            recordErr(report.btreeErrors, "AG " + std::to_string(ag) + " IAB3 inode count mismatch with AGI");
                        }
                        report.scannedBlocks++;
                    }
                }
            }
        }

        if (hasRealBtrees) {
            if (sumAgFreeBlocks != Be64ToCpu(sb_.sb_fdblocks)) {
                recordErr(report.superblockErrors, "Global sb_fdblocks does not match sum of AG free blocks");
            }
            if (sumAgInodes != Be64ToCpu(sb_.sb_icount) || sumAgFreeInodes != Be64ToCpu(sb_.sb_ifree)) {
                recordErr(report.superblockErrors, "Global sb_icount/sb_ifree does not match sum of AGIs");
            }
        }

        // 2. Full Recursive Filesystem Walk from Root Inode (Inodes, XDB3/XDD3/LEAF1, BMA3 B+trees, Data Extents)
        std::unordered_set<uint64_t> visitedInos;
        std::queue<uint64_t> workQueue;
        workQueue.push(rootIno_);
        visitedInos.insert(rootIno_);

        while (!workQueue.empty()) {
            const uint64_t curIno = workQueue.front();
            workQueue.pop();

            XfsDinode di{};
            std::vector<uint8_t> fork;
            if (!readInodeLocked(curIno, di, fork)) {
                recordErr(report.inodeErrors, "Inode " + std::to_string(curIno) + " magic/CRC32C verification failed");
                continue;
            }
            report.scannedInodes++;

            const uint16_t mode = Be16ToCpu(di.di_mode);
            const uint16_t type = mode & XFS_S_IFMT;

            if (curIno == rootIno_ && type != XFS_S_IFDIR) {
                recordErr(report.inodeErrors, "Root inode is not a directory");
            }

            if (di.di_format == XFS_DINODE_FMT_EXTENTS || di.di_format == XFS_DINODE_FMT_BTREE) {
                std::vector<XfsExtentInfo> exts;
                std::vector<uint64_t> btBlocks;
                if (!resolveExtentsLocked(di, fork, exts, &btBlocks)) {
                    if (di.di_format == XFS_DINODE_FMT_BTREE) {
                        recordErr(report.btreeErrors,
                                  "Inode " + std::to_string(curIno) + " BMBT/BMA3 B+tree verification failed");
                    } else {
                        recordErr(report.inodeErrors,
                                  "Inode " + std::to_string(curIno) + " extent list verification failed");
                    }
                    continue;
                }
                report.scannedBlocks += btBlocks.size();
                for (const auto& ex : exts) {
                    report.scannedBlocks += ex.blockCount;
                }
            }

            if (type == XFS_S_IFDIR) {
                std::vector<XfsDirEntryInfo> entries;
                if (!readDirectoryLocked(curIno, entries)) {
                    recordErr(report.dirErrors,
                              "Directory inode " + std::to_string(curIno) + " block/leaf CRC32C verification failed");
                    continue;
                }
                for (const auto& e : entries) {
                    if (e.name == "." || e.name == "..") continue;
                    if (visitedInos.insert(e.inodeNumber).second) {
                        workQueue.push(e.inodeNumber);
                    }
                }
            }
        }

        report.isClean = (report.errorsDetected == 0);
        return true;
    }

    bool repairLocked(XfsScrubReport& report) {
        report = XfsScrubReport{};
        if (!device_ || !device_->isOnline() || device_->isReadOnly() || (mounted_ && readOnly_)) return false;

        // 1. Find a verified superblock (prefer AG 0 if valid, else AG 1..N-1 backup)
        XfsSuperBlock goodSb{};
        std::vector<uint8_t> goodSbSec;
        bool ag0Valid = readAndVerifySuperblockAtLocked(0, goodSb, goodSbSec);
        bool repairedPrimary = false;
        uint32_t repairs = 0;

        if (!ag0Valid) {
            XfsSuperBlock ag0Hint{};
            std::vector<uint8_t> raw0(512, 0);
            const XfsSuperBlock* hintPtr = nullptr;
            if (device_->readBytes(0, raw0.size(), raw0.data())) {
                std::memcpy(&ag0Hint, raw0.data(), sizeof(ag0Hint));
                hintPtr = &ag0Hint;
            }
            uint32_t sourceAg = 0;
            if (!findValidBackupSuperblockLocked(hintPtr, goodSb, goodSbSec, sourceAg)) {
                report.isClean = false;
                report.superblockErrors = 1;
                report.errorsDetected = 1;
                report.messages.push_back("No valid backup superblock found across AGs");
                return false;
            }
            // Repair AG 0 primary superblock directly from verified backup AG superblock
            if (!device_->writeBytes(0, goodSbSec.size(), goodSbSec.data())) return false;
            repairedPrimary = true;
            repairs++;
        }

        // 2. Also repair any corrupted backup superblocks AG 1..N-1 from the verified primary
        const uint32_t agCnt = std::min<uint32_t>(Be32ToCpu(goodSb.sb_agcount), 64U);
        const uint32_t agBlks = Be32ToCpu(goodSb.sb_agblocks);
        const uint32_t blkSz = Be32ToCpu(goodSb.sb_blocksize);
        for (uint32_t ag = 1; ag < agCnt; ++ag) {
            const uint64_t off = static_cast<uint64_t>(ag) * agBlks * blkSz;
            XfsSuperBlock testSb{};
            std::vector<uint8_t> testSec;
            if (!readAndVerifySuperblockAtLocked(off, testSb, testSec) ||
                std::memcmp(testSb.sb_uuid, goodSb.sb_uuid, 16) != 0) {
                if (device_->writeBytes(off, goodSbSec.size(), goodSbSec.data())) {
                    repairs++;
                }
            }
        }

        if (!device_->flush()) return false;

        // Re-mount cleanly so internal geometry reflects repaired disk state
        if (!mountLocked(false)) return false;

        // Run full scrub after repair and preserve repair telemetry
        if (!checkLocked(report)) return false;
        report.repairedCount = repairs;
        report.recoveredPrimarySuperblock = repairedPrimary;
        return true;
    }

    std::shared_ptr<IBlockDevice> device_;
    bool mounted_{false};
    bool readOnly_{true};
    bool allocatorReady_{false};
    bool recoveredFromBackupSb_{false};
    uint32_t blockSize_{4096};
    uint16_t sectSize_{512};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    uint64_t rootIno_{0};
    uint32_t agBlocks_{0};
    uint32_t agCount_{1};
    uint16_t inodeSize_{512};
    uint32_t dirRotorAg_{0};
    std::string label_;
    XfsSuperBlock sb_{};
    std::vector<AgRuntimeState> agState_;
    mutable std::mutex mutex_;
};

// ============================================================================
// XfsEngine: Backward-Compatible High-Level Facade Backed by XfsVolume
// ============================================================================
class XfsEngine {
public:
    XfsEngine() = default;
    ~XfsEngine() { Close(); }

    XfsEngine(const XfsEngine&) = delete;
    XfsEngine& operator=(const XfsEngine&) = delete;

    bool Open(const std::string& path, bool readOnly = true) {
        Close();
        auto dev = std::make_shared<FileBlockDevice>(path, path, 4096, 0, readOnly, false);
        if (!dev->isOnline()) return false;
        return Open(std::move(dev), readOnly);
    }

    bool Open(std::shared_ptr<IBlockDevice> device, bool readOnly = true) {
        Close();
        volume_.attachDevice(std::move(device));
        if (!volume_.mount(readOnly)) {
            Close();
            return false;
        }
        return true;
    }

    void Close() {
        volume_.unmount();
        volume_.attachDevice(nullptr);
    }

    [[nodiscard]] bool IsOpen() const noexcept { return volume_.isMounted(); }
    [[nodiscard]] bool IsReadOnly() const noexcept { return volume_.isReadOnly(); }
    [[nodiscard]] bool RecoveredFromBackupSuperblock() const noexcept { return volume_.recoveredFromBackupSuperblock(); }
    [[nodiscard]] uint32_t BlockSize() const noexcept { return volume_.blockSize(); }
    [[nodiscard]] uint16_t SectorSize() const noexcept { return volume_.sectorSize(); }
    [[nodiscard]] uint64_t TotalBlocks() const noexcept { return volume_.totalBlocks(); }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return volume_.totalBytes(); }
    [[nodiscard]] const std::string& VolumeLabel() const noexcept { return volume_.volumeLabel(); }
    [[nodiscard]] const XfsSuperBlock& SuperBlock() const noexcept { return volume_.superBlock(); }
    [[nodiscard]] uint64_t RootInode() const noexcept { return volume_.rootInode(); }
    [[nodiscard]] uint32_t AgCount() const noexcept { return volume_.agCount(); }
    [[nodiscard]] uint32_t AgBlocks() const noexcept { return volume_.agBlocks(); }
    [[nodiscard]] uint16_t InodeSize() const noexcept { return volume_.inodeSize(); }
    [[nodiscard]] bool HasFtype() const noexcept { return volume_.hasFtype(); }

    [[nodiscard]] XfsVolume& Volume() noexcept { return volume_; }
    [[nodiscard]] const XfsVolume& Volume() const noexcept { return volume_; }

    bool FsBlockToLinear(uint64_t fsbno, uint64_t& outLinearBlock) const noexcept {
        return volume_.fsBlockToLinear(fsbno, outLinearBlock);
    }

    bool LinearToFsBlock(uint64_t linearBlock, uint64_t& outFsbno) const noexcept {
        return volume_.linearToFsBlock(linearBlock, outFsbno);
    }

    bool ReadBytes(uint64_t offset, size_t size, void* outBuf) {
        return volume_.readBytes(offset, size, outBuf);
    }

    bool WriteBytes(uint64_t offset, size_t size, const void* inBuf) {
        return volume_.writeBytes(offset, size, inBuf);
    }

    bool InodeToOffset(uint64_t ino, uint64_t& outByteOffset) const noexcept {
        return volume_.inodeToOffset(ino, outByteOffset);
    }

    bool ReadInode(uint64_t ino, XfsDinode& outDinode, std::vector<uint8_t>& outFork) {
        return volume_.readInode(ino, outDinode, outFork);
    }

    bool ResolveExtents(const XfsDinode& inode, const std::vector<uint8_t>& fork,
                        std::vector<XfsExtentInfo>& outExtents) {
        return volume_.resolveExtents(inode, fork, outExtents);
    }

    bool ReadFileData(const XfsDinode& inode, const std::vector<uint8_t>& fork,
                      uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        return volume_.readFileData(inode, fork, fileOffset, size, outData);
    }

    bool ReadDirectory(uint64_t dirIno, std::vector<XfsDirEntryInfo>& outEntries) {
        return volume_.readDirectory(dirIno, outEntries);
    }

    bool ResolvePath(const std::string& path, uint64_t& outIno) {
        return volume_.resolvePath(path, outIno);
    }

    bool CheckAndScrub(XfsScrubReport& report) {
        return volume_.check(report);
    }

    bool Repair(XfsScrubReport& report) {
        return volume_.repair(report);
    }

    static bool FormatVolume(const std::string& path, uint64_t sizeBytes,
                             const std::string& label = "XFS Volume",
                             uint32_t agCount = 4) {
        if (sizeBytes < 16ULL * 1024 * 1024) {
            sizeBytes = 16ULL * 1024 * 1024;
        }
        auto dev = std::make_shared<FileBlockDevice>(path, path, 4096, sizeBytes, false, true);
        if (!dev->isOnline()) return false;
        XfsVolume vol(dev);
        if (!vol.format(label, agCount, 4096, 512)) return false;
        vol.unmount();
        dev->close();
        return true;
    }

private:
    XfsVolume volume_;
};

} // namespace titanxfs
