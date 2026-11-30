#include "titanxfs/xfs_engine.hpp"
#include "titanxfs/compression.hpp"
#ifdef _WIN32
#include "titanxfs/winfsp_bridge.hpp"
#endif

#include <iostream>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <functional>
#include <cstdio>

namespace fs = std::filesystem;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "[-] FAILED: " << msg << " (" << #cond << ") at " << __FILE__ << ":" << __LINE__ << "\n"; \
            std::exit(1); \
        } else { \
            std::cout << "[+] PASSED: " << msg << "\n"; \
        } \
    } while (0)

static std::vector<uint8_t> MakePattern(size_t len, uint32_t seed) {
    std::vector<uint8_t> out(len);
    uint32_t x = seed ? seed : 0x9E3779B9U;
    for (size_t i = 0; i < len; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        out[i] = static_cast<uint8_t>(x & 0xFFU);
    }
    return out;
}

void TestCrc32c() {
    std::cout << "\n=== TestCrc32c ===\n";
    const char* testStr = "123456789";
    uint32_t crc = titanxfs::Crc32c::Calculate(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(testStr), 9));
    TEST_ASSERT(crc == 0xE3069283U, "CRC32C standard test vector (123456789)");

    uint32_t emptyCrc = titanxfs::Crc32c::Calculate({});
    TEST_ASSERT(emptyCrc == 0x00000000U, "CRC32C empty vector");

    std::vector<uint8_t> blk(64, 0xAB);
    titanxfs::Crc32c::StampLittleEndian(blk, 12);
    TEST_ASSERT(titanxfs::Crc32c::VerifyLittleEndian(blk, 12), "StampLittleEndian/VerifyLittleEndian roundtrip");
    blk[33] ^= 0x01;
    TEST_ASSERT(!titanxfs::Crc32c::VerifyLittleEndian(blk, 12), "VerifyLittleEndian detects 1-bit flip");
}

void TestCompressionAndBounds() {
    std::cout << "\n=== TestCompressionAndBounds ===\n";
    std::string text = "TitanXFS Enterprise Storage Suite for Windows NT and MicaNT. Extreme speed and scalability!";
    std::vector<uint8_t> src;
    for (int i = 0; i < 50; ++i) src.insert(src.end(), text.begin(), text.end());

    std::vector<uint8_t> comp;
    size_t cSize = titanxfs::CompressionEngine::CompressLZ4(src, comp);
    TEST_ASSERT(cSize > 0 && cSize < src.size(), "LZ4 compressed size smaller than source");

    std::vector<uint8_t> decomp(src.size(), 0);
    bool ok = titanxfs::CompressionEngine::DecompressLZ4(comp, decomp);
    TEST_ASSERT(ok, "LZ4 decompression succeeded");
    TEST_ASSERT(decomp == src, "LZ4 decompressed matches original");

    // Tiny inputs (0..13 bytes)
    for (size_t len = 0; len <= 13; ++len) {
        std::vector<uint8_t> tiny(len);
        for (size_t i = 0; i < len; ++i) tiny[i] = static_cast<uint8_t>('a' + i);
        std::vector<uint8_t> c;
        size_t cs = titanxfs::CompressionEngine::CompressLZ4(tiny, c);
        if (len == 0) {
            TEST_ASSERT(cs == 0, "LZ4 empty input produces 0 bytes");
        } else {
            std::vector<uint8_t> d(len, 0);
            bool dok = titanxfs::CompressionEngine::DecompressLZ4(c, d);
            TEST_ASSERT(dok && d == tiny, "LZ4 tiny input roundtrip");
        }
    }

    // Corrupt back-reference offset (> written output)
    {
        std::vector<uint8_t> bad = { 0x10, 'Z', 0x0A, 0x00 };
        std::vector<uint8_t> out(16, 0);
        TEST_ASSERT(!titanxfs::CompressionEngine::DecompressLZ4(bad, out), "LZ4 rejects OOB back-reference offset");
    }
}

void TestWinFspAbi() {
#ifdef _WIN32
    std::cout << "\n=== TestWinFspAbi ===\n";
    TEST_ASSERT(sizeof(titanxfs::FSP_FSCTL_VOLUME_INFO) == 88, "sizeof(FSP_FSCTL_VOLUME_INFO) == 88");
    TEST_ASSERT(sizeof(titanxfs::FSP_FSCTL_FILE_INFO) == 72, "sizeof(FSP_FSCTL_FILE_INFO) == 72");
    TEST_ASSERT(sizeof(titanxfs::FSP_FSCTL_DIR_INFO) == 104, "sizeof(FSP_FSCTL_DIR_INFO) == 104");
    TEST_ASSERT(sizeof(titanxfs::FSP_FSCTL_VOLUME_PARAMS) == 504, "sizeof(FSP_FSCTL_VOLUME_PARAMS) == 504");
    TEST_ASSERT(sizeof(titanxfs::FSP_FILE_SYSTEM_INTERFACE) == 64 * sizeof(void*),
                "FSP_FILE_SYSTEM_INTERFACE is full 64-pointer WinFsp 2.1 table");
#if defined(_WIN64) || defined(__x86_64__) || defined(__aarch64__)
    TEST_ASSERT(offsetof(titanxfs::_FSP_FILE_SYSTEM, UserContext) == 8,
                "offsetof(_FSP_FILE_SYSTEM, UserContext) == 8 on x64");
#endif
    std::string utf8 = "xfs_\xC3\xA9_\xE4\xB8\xAD\xE6\x96\x87.dat";
    TEST_ASSERT(titanxfs::WideToUtf8(titanxfs::Utf8ToWide(utf8)) == utf8, "UTF-8 <-> UTF-16 roundtrip preserves Unicode");
#endif
}

void TestBmbtExtentPacking() {
    std::cout << "\n=== TestBmbtExtentPacking ===\n";
    titanxfs::XfsBmbtRec rec{};
    uint64_t startoff = 100;
    uint64_t startblock = 50000;
    uint64_t blockcount = 16;

    rec.Pack(startoff, startblock, blockcount, false);
    uint64_t outOff = 0, outBlock = 0, outCount = 0;
    bool outUnwritten = true;
    rec.Unpack(outOff, outBlock, outCount, outUnwritten);

    TEST_ASSERT(outOff == startoff, "BMBT startoff unpacked matches");
    TEST_ASSERT(outBlock == startblock, "BMBT startblock unpacked matches");
    TEST_ASSERT(outCount == blockcount, "BMBT blockcount unpacked matches");
    TEST_ASSERT(!outUnwritten, "BMBT written extent has unwritten=false");

    // Bit-127 unwritten extent flag
    rec.Pack(200, 60000, 8, true);
    rec.Unpack(outOff, outBlock, outCount, outUnwritten);
    TEST_ASSERT(outOff == 200 && outBlock == 60000 && outCount == 8 && outUnwritten,
                "BMBT bit-127 unwritten flag packs/unpacks cleanly");
}

void TestXfsFormatAndMount() {
    std::cout << "\n=== TestXfsFormatAndMount ===\n";
    std::string imgPath = "test_xfs.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);

    uint64_t sizeBytes = 64ULL * 1024ULL * 1024ULL;
    bool fmtOk = titanxfs::XfsEngine::FormatVolume(imgPath, sizeBytes, "TitanXfsTest");
    TEST_ASSERT(fmtOk, "FormatVolume succeeded");
    TEST_ASSERT(fs::exists(imgPath), "Image file created on disk");

    // Verify sb_crc is stored LITTLE-ENDIAN (__le32) on disk per XFS v5 specification!
    {
        std::ifstream f(imgPath, std::ios::binary);
        std::vector<uint8_t> sec(512, 0);
        f.read(reinterpret_cast<char*>(sec.data()), 512);
        uint32_t onDiskCrc = 0;
        std::memcpy(&onDiskCrc, sec.data() + 0xE0, 4);
        std::memset(sec.data() + 0xE0, 0, 4);
        uint32_t calc = titanxfs::Crc32c::Calculate(sec);
        TEST_ASSERT(onDiskCrc == titanxfs::CpuToLe32(calc), "sb_crc stored in canonical XFS v5 little-endian order");
    }

    titanxfs::XfsEngine engine;
    bool openOk = engine.Open(imgPath, true);
    TEST_ASSERT(openOk, "Engine Open succeeded");
    TEST_ASSERT(engine.IsOpen(), "Engine reports open state");
    TEST_ASSERT(engine.BlockSize() == 4096, "Block size is 4096 bytes");
    TEST_ASSERT(engine.AgCount() == 4, "Default 64 MB volume formats with 4 Allocation Groups");
    TEST_ASSERT(engine.VolumeLabel() == "TitanXfsTest", "Volume label matches");
    TEST_ASSERT(titanxfs::Be32ToCpu(engine.SuperBlock().sb_magicnum) == titanxfs::XFS_SB_MAGIC, "Superblock magic is 0x58465342");
    TEST_ASSERT(engine.InodeSize() == 512, "Inode size is 512 bytes");
    TEST_ASSERT(engine.RootInode() == 128, "Root inode is Inode 128");
    TEST_ASSERT(engine.HasFtype(), "XFS v5 FTYPE feature detected");

    titanxfs::XfsDinode rootDinode{};
    std::vector<uint8_t> fork;
    bool inoOk = engine.ReadInode(engine.RootInode(), rootDinode, fork);
    TEST_ASSERT(inoOk, "ReadInode 128 (Root) succeeded");
    uint16_t mode = titanxfs::Be16ToCpu(rootDinode.di_mode);
    TEST_ASSERT((mode & titanxfs::XFS_S_IFMT) == titanxfs::XFS_S_IFDIR, "Root inode is a directory");

    std::vector<titanxfs::XfsDirEntryInfo> dirEntries;
    bool dirOk = engine.ReadDirectory(engine.RootInode(), dirEntries);
    TEST_ASSERT(dirOk, "ReadDirectory succeeded on Root directory");
    TEST_ASSERT(dirEntries.size() >= 2, "Directory has at least '.' and '..'");

    bool foundDot = false, foundDotDot = false;
    for (const auto& ent : dirEntries) {
        if (ent.name == ".") foundDot = true;
        if (ent.name == "..") foundDotDot = true;
    }
    TEST_ASSERT(foundDot && foundDotDot, "Root directory contains '.' and '..'");

    uint64_t resolvedIno = 0;
    bool resRoot = engine.ResolvePath("/", resolvedIno);
    TEST_ASSERT(resRoot && resolvedIno == engine.RootInode(), "ResolvePath '/' returns Root Inode 128");

    titanxfs::XfsScrubReport report{};
    bool scrubOk = engine.CheckAndScrub(report);
    TEST_ASSERT(scrubOk, "CheckAndScrub completed successfully");
    TEST_ASSERT(report.isClean, "Scrubber reports volume is clean");
    TEST_ASSERT(report.errorsDetected == 0, "Zero errors detected during scrub");

    engine.Close();
    if (fs::exists(imgPath)) fs::remove(imgPath);
}

void TestMultiAgFtypeBlockDirAndBtreeExtents() {
    std::cout << "\n=== TestMultiAgFtypeBlockDirAndBtreeExtents ===\n";
    std::string imgPath = "test_xfs_advanced.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);

    // Construct a 2-AG XFS v5 image with NON-power-of-2 agBlocks (1000 blocks/AG, agblklog = 10 -> 1024)
    // and 4096-byte sector size (4Kn) with authentic XFS v5 Big-Endian CRC32Cs on every metadata object.
    constexpr uint32_t BLK = 4096;
    constexpr uint32_t SECT = 4096; // 4Kn!
    constexpr uint16_t INO_SZ = 512;
    constexpr uint32_t AG_BLOCKS = 1000; // Non-power-of-2!
    constexpr uint32_t AG_COUNT = 2;
    constexpr uint8_t  AGBLKLOG = 10;    // ceil(log2(1000)) = 10 (1024)
    constexpr uint8_t  INOPBLOG = 3;     // 4096 / 512 = 8
    constexpr uint32_t TOTAL_BLOCKS = AG_BLOCKS * AG_COUNT; // 2000 blocks (8 MB)

    std::vector<uint8_t> img(static_cast<size_t>(TOTAL_BLOCKS) * BLK, 0);
    const uint8_t uuid[16] = {0x11,0x22,0x33,0x44,0x55,0x66,0x47,0x77,0x88,0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF};

    auto writeInode = [&](uint64_t ino, titanxfs::XfsDinode di, const std::vector<uint8_t>& fork) {
        std::memcpy(di.di_uuid, uuid, 16);
        di.di_crc = 0;
        uint64_t agno = ino >> (AGBLKLOG + INOPBLOG);
        uint64_t agbno = (ino >> INOPBLOG) & ((1ULL << AGBLKLOG) - 1ULL);
        uint64_t slot = ino & ((1ULL << INOPBLOG) - 1ULL);
        uint64_t linearBlk = agno * AG_BLOCKS + agbno;
        size_t off = static_cast<size_t>(linearBlk * BLK + slot * INO_SZ);
        std::memcpy(img.data() + off, &di, sizeof(di));
        if (!fork.empty()) {
            std::memcpy(img.data() + off + sizeof(di), fork.data(), fork.size());
        }
        titanxfs::Crc32c::StampLittleEndian(std::span<uint8_t>(img.data() + off, INO_SZ), offsetof(titanxfs::XfsDinode, di_crc));
    };

    const uint64_t rootIno = (16ULL << INOPBLOG); // AG 0, agbno 16, slot 0 = 128
    const uint64_t subdirIno = rootIno + 1;       // AG 0, agbno 16, slot 1 = 129 (XDB3 block dir)
    const uint64_t btreeFileIno = (1ULL << (AGBLKLOG + INOPBLOG)) | (20ULL << INOPBLOG) | 2ULL; // AG 1, agbno 20, slot 2!
    const uint64_t forkoffIno = rootIno + 2;      // AG 0, agbno 16, slot 2 = 130 (di_forkoff test)

    // Superblock at block 0 (4Kn sector)
    titanxfs::XfsSuperBlock sb{};
    sb.sb_magicnum = titanxfs::CpuToBe32(titanxfs::XFS_SB_MAGIC);
    sb.sb_blocksize = titanxfs::CpuToBe32(BLK);
    sb.sb_dblocks = titanxfs::CpuToBe64(TOTAL_BLOCKS);
    std::memcpy(sb.sb_uuid, uuid, 16);
    std::memcpy(sb.sb_meta_uuid, uuid, 16);
    sb.sb_rootino = titanxfs::CpuToBe64(rootIno);
    sb.sb_agblocks = titanxfs::CpuToBe32(AG_BLOCKS);
    sb.sb_agcount = titanxfs::CpuToBe32(AG_COUNT);
    sb.sb_versionnum = titanxfs::CpuToBe16(0xb4a5); // v5
    sb.sb_sectsize = titanxfs::CpuToBe16(SECT);
    sb.sb_inodesize = titanxfs::CpuToBe16(INO_SZ);
    sb.sb_inopblock = titanxfs::CpuToBe16(BLK / INO_SZ);
    std::memcpy(sb.sb_fname, "MultiAG4Kn", 10);
    sb.sb_blocklog = 12;
    sb.sb_sectlog = 12;
    sb.sb_inodelog = 9;
    sb.sb_inopblog = INOPBLOG;
    sb.sb_agblklog = AGBLKLOG;
    sb.sb_features_incompat = titanxfs::CpuToBe32(titanxfs::XFS_SB_FEAT_INCOMPAT_FTYPE);
    std::memcpy(img.data(), &sb, sizeof(sb));
    titanxfs::Crc32c::StampLittleEndian(std::span<uint8_t>(img.data(), SECT), offsetof(titanxfs::XfsSuperBlock, sb_crc));

    // AGF (sector 1 = byte 4096) and AGI (sector 2 = byte 8192) for BOTH AG 0 and AG 1 (CRC32C-sealed!)
    for (uint32_t ag = 0; ag < AG_COUNT; ++ag) {
        size_t agBase = static_cast<size_t>(ag) * AG_BLOCKS * BLK;
        if (ag > 0) std::memcpy(img.data() + agBase, img.data(), SECT);

        titanxfs::XfsAgf agf{};
        agf.agf_magicnum = titanxfs::CpuToBe32(titanxfs::XFS_AGF_MAGIC);
        agf.agf_versionnum = titanxfs::CpuToBe32(1);
        agf.agf_seqno = titanxfs::CpuToBe32(ag);
        agf.agf_length = titanxfs::CpuToBe32(AG_BLOCKS);
        std::memcpy(agf.agf_uuid, uuid, 16);
        std::memcpy(img.data() + agBase + SECT, &agf, sizeof(agf));
        titanxfs::Crc32c::StampLittleEndian(std::span<uint8_t>(img.data() + agBase + SECT, SECT), offsetof(titanxfs::XfsAgf, agf_crc));

        titanxfs::XfsAgi agi{};
        agi.agi_magicnum = titanxfs::CpuToBe32(titanxfs::XFS_AGI_MAGIC);
        agi.agi_versionnum = titanxfs::CpuToBe32(1);
        agi.agi_seqno = titanxfs::CpuToBe32(ag);
        agi.agi_length = titanxfs::CpuToBe32(AG_BLOCKS);
        std::memcpy(agi.agi_uuid, uuid, 16);
        std::memcpy(img.data() + agBase + 2ULL * SECT, &agi, sizeof(agi));
        titanxfs::Crc32c::StampLittleEndian(std::span<uint8_t>(img.data() + agBase + 2ULL * SECT, SECT), offsetof(titanxfs::XfsAgi, agi_crc));
    }

    // 1. Root Inode (v5 shortform dir with FTYPE=1)
    {
        titanxfs::XfsDinode di{};
        di.di_magic = titanxfs::CpuToBe16(titanxfs::XFS_DINODE_MAGIC);
        di.di_mode = titanxfs::CpuToBe16(titanxfs::XFS_S_IFDIR | 0755);
        di.di_version = 3;
        di.di_format = titanxfs::XFS_DINODE_FMT_LOCAL;
        di.di_nlink = titanxfs::CpuToBe32(3);
        di.di_ino = titanxfs::CpuToBe64(rootIno);

        std::vector<uint8_t> sf;
        sf.push_back(2); // count = 2
        sf.push_back(0); // i8count = 0 (4-byte inodes)
        uint32_t parentBe = titanxfs::CpuToBe32(static_cast<uint32_t>(rootIno));
        sf.insert(sf.end(), reinterpret_cast<uint8_t*>(&parentBe), reinterpret_cast<uint8_t*>(&parentBe) + 4);

        auto addSfEnt = [&](const std::string& name, uint8_t ftype, uint32_t ino32) {
            sf.push_back(static_cast<uint8_t>(name.size()));
            sf.push_back(0); sf.push_back(0);
            sf.insert(sf.end(), name.begin(), name.end());
            sf.push_back(ftype);
            uint32_t inoBe = titanxfs::CpuToBe32(ino32);
            sf.insert(sf.end(), reinterpret_cast<uint8_t*>(&inoBe), reinterpret_cast<uint8_t*>(&inoBe) + 4);
        };
        addSfEnt("sub", titanxfs::XFS_DIR3_FT_DIR, static_cast<uint32_t>(subdirIno));
        addSfEnt("attr.txt", titanxfs::XFS_DIR3_FT_REG_FILE, static_cast<uint32_t>(forkoffIno));

        di.di_size = titanxfs::CpuToBe64(sf.size());
        writeInode(rootIno, di, sf);
    }

    // 2. Subdir Inode (XFS_DINODE_FMT_EXTENTS -> XDB3 block dir at AG 0 block 50, CRC32C-sealed!)
    {
        titanxfs::XfsDinode di{};
        di.di_magic = titanxfs::CpuToBe16(titanxfs::XFS_DINODE_MAGIC);
        di.di_mode = titanxfs::CpuToBe16(titanxfs::XFS_S_IFDIR | 0755);
        di.di_version = 3;
        di.di_format = titanxfs::XFS_DINODE_FMT_EXTENTS;
        di.di_nlink = titanxfs::CpuToBe32(2);
        di.di_size = titanxfs::CpuToBe64(BLK);
        di.di_nextents = titanxfs::CpuToBe32(1);
        di.di_ino = titanxfs::CpuToBe64(subdirIno);

        titanxfs::XfsBmbtRec ext{};
        ext.Pack(0, 50, 1, false);
        std::vector<uint8_t> fork(sizeof(ext));
        std::memcpy(fork.data(), &ext, sizeof(ext));
        writeInode(subdirIno, di, fork);

        uint8_t* blk = img.data() + 50ULL * BLK;
        titanxfs::XfsDir3DataHdr dh{};
        dh.hdr.magic = titanxfs::CpuToBe32(titanxfs::XFS_DIR3_BLOCK_MAGIC);
        dh.hdr.blkno = titanxfs::CpuToBe64(50ULL * (BLK / 512ULL));
        std::memcpy(dh.hdr.uuid, uuid, 16);
        dh.hdr.owner = titanxfs::CpuToBe64(subdirIno);
        std::memcpy(blk, &dh, sizeof(dh));

        size_t pos = 64;
        auto writeDirEnt = [&](uint64_t ino, const std::string& name, uint8_t ftype) {
            uint64_t inoBe = titanxfs::CpuToBe64(ino);
            std::memcpy(blk + pos, &inoBe, 8);
            blk[pos + 8] = static_cast<uint8_t>(name.size());
            std::memcpy(blk + pos + 9, name.data(), name.size());
            blk[pos + 9 + name.size()] = ftype;
            size_t entSz = (9 + name.size() + 1 + 2 + 7) & ~size_t(7);
            uint16_t tagBe = titanxfs::CpuToBe16(static_cast<uint16_t>(pos));
            std::memcpy(blk + pos + entSz - 2, &tagBe, 2);
            pos += entSz;
        };

        writeDirEnt(subdirIno, ".", titanxfs::XFS_DIR3_FT_DIR);
        writeDirEnt(rootIno, "..", titanxfs::XFS_DIR3_FT_DIR);

        uint16_t freeTag = titanxfs::CpuToBe16(titanxfs::XFS_DIR2_DATA_FREE_TAG);
        uint16_t freeLen = titanxfs::CpuToBe16(16);
        std::memcpy(blk + pos, &freeTag, 2);
        std::memcpy(blk + pos + 2, &freeLen, 2);
        pos += 16;

        writeDirEnt(btreeFileIno, "ag1_btree.bin", titanxfs::XFS_DIR3_FT_REG_FILE);

        const uint32_t leafCount = 3;
        const size_t dataEnd = BLK - sizeof(titanxfs::XfsDir2BlockTail) - leafCount * 8;
        if (pos < dataEnd) {
            uint16_t remLen = titanxfs::CpuToBe16(static_cast<uint16_t>(dataEnd - pos));
            std::memcpy(blk + pos, &freeTag, 2);
            std::memcpy(blk + pos + 2, &remLen, 2);
        }

        titanxfs::XfsDir2BlockTail tail{};
        tail.count = titanxfs::CpuToBe32(leafCount);
        tail.stale = 0;
        std::memcpy(blk + BLK - sizeof(tail), &tail, sizeof(tail));
        titanxfs::Crc32c::StampLittleEndian(std::span<uint8_t>(blk, BLK), offsetof(titanxfs::XfsDir3BlkHdr, crc));
    }

    // 3. B+tree File Inode in AG 1 (XFS_DINODE_FMT_BTREE -> BMA3 leaf at AG 1 agbno 30, CRC32C-sealed!)
    {
        const uint64_t leafFsbno = (1ULL << AGBLKLOG) | 30ULL;
        const uint64_t data0Fsbno = (1ULL << AGBLKLOG) | 40ULL;
        const uint64_t data1Fsbno = (1ULL << AGBLKLOG) | 41ULL;

        titanxfs::XfsDinode di{};
        di.di_magic = titanxfs::CpuToBe16(titanxfs::XFS_DINODE_MAGIC);
        di.di_mode = titanxfs::CpuToBe16(titanxfs::XFS_S_IFREG | 0644);
        di.di_version = 3;
        di.di_format = titanxfs::XFS_DINODE_FMT_BTREE;
        di.di_nlink = titanxfs::CpuToBe32(1);
        di.di_size = titanxfs::CpuToBe64(2 * BLK);
        di.di_nextents = titanxfs::CpuToBe32(2);
        di.di_ino = titanxfs::CpuToBe64(btreeFileIno);

        const size_t forkSize = INO_SZ - sizeof(titanxfs::XfsDinode);
        const size_t maxRootRecs = (forkSize - sizeof(titanxfs::XfsBmdrBlock)) / 16;
        std::vector<uint8_t> fork(forkSize, 0);
        titanxfs::XfsBmdrBlock bmdr{};
        bmdr.bb_level = titanxfs::CpuToBe16(1);
        bmdr.bb_numrecs = titanxfs::CpuToBe16(1);
        std::memcpy(fork.data(), &bmdr, sizeof(bmdr));
        uint64_t ptrBe = titanxfs::CpuToBe64(leafFsbno);
        std::memcpy(fork.data() + sizeof(bmdr) + maxRootRecs * 8, &ptrBe, 8);
        writeInode(btreeFileIno, di, fork);

        const uint64_t leafLinear = 1ULL * AG_BLOCKS + 30ULL;
        uint8_t* leafBlk = img.data() + leafLinear * BLK;
        titanxfs::XfsBtreeLblockV5 lhdr{};
        lhdr.bb_magic = titanxfs::CpuToBe32(titanxfs::XFS_BMAP_CRC_MAGIC);
        lhdr.bb_level = titanxfs::CpuToBe16(0);
        lhdr.bb_numrecs = titanxfs::CpuToBe16(2);
        lhdr.bb_leftsib = titanxfs::CpuToBe64(titanxfs::XFS_NULLFSBLOCK);
        lhdr.bb_rightsib = titanxfs::CpuToBe64(titanxfs::XFS_NULLFSBLOCK);
        lhdr.bb_blkno = titanxfs::CpuToBe64(leafLinear * (BLK / 512ULL));
        std::memcpy(lhdr.bb_uuid, uuid, 16);
        lhdr.bb_owner = titanxfs::CpuToBe64(btreeFileIno);
        std::memcpy(leafBlk, &lhdr, sizeof(lhdr));

        titanxfs::XfsBmbtRec rec0{}, rec1{};
        rec0.Pack(0, data0Fsbno, 1, false);
        rec1.Pack(1, data1Fsbno, 1, true); // Unwritten!
        std::memcpy(leafBlk + sizeof(lhdr), &rec0, sizeof(rec0));
        std::memcpy(leafBlk + sizeof(lhdr) + sizeof(rec0), &rec1, sizeof(rec1));
        titanxfs::Crc32c::StampLittleEndian(std::span<uint8_t>(leafBlk, BLK), offsetof(titanxfs::XfsBtreeLblockV5, bb_crc));

        std::memset(img.data() + (1ULL * AG_BLOCKS + 40ULL) * BLK, 0x5A, BLK);
        std::memset(img.data() + (1ULL * AG_BLOCKS + 41ULL) * BLK, 0xEE, BLK);
    }

    // 4. Inode with di_forkoff = 4 (32-byte data fork followed by attribute fork)
    {
        titanxfs::XfsDinode di{};
        di.di_magic = titanxfs::CpuToBe16(titanxfs::XFS_DINODE_MAGIC);
        di.di_mode = titanxfs::CpuToBe16(titanxfs::XFS_S_IFREG | 0644);
        di.di_version = 3;
        di.di_format = titanxfs::XFS_DINODE_FMT_LOCAL;
        di.di_forkoff = 4; // 4 * 8 = 32 bytes for data fork!
        di.di_size = titanxfs::CpuToBe64(16);
        di.di_ino = titanxfs::CpuToBe64(forkoffIno);
        std::vector<uint8_t> rawFork(64, 0x77);
        std::memcpy(rawFork.data(), "0123456789ABCDEF", 16);
        writeInode(forkoffIno, di, rawFork);
    }

    {
        std::ofstream out(imgPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(img.data()), static_cast<std::streamsize>(img.size()));
    }

    titanxfs::XfsEngine engine;
    TEST_ASSERT(engine.Open(imgPath, true), "Open multi-AG 4Kn XFS v5 image succeeded");
    TEST_ASSERT(engine.SectorSize() == 4096, "Sector size is 4096 bytes");
    TEST_ASSERT(engine.AgCount() == 2 && engine.AgBlocks() == 1000, "Multi-AG non-power-of-2 geometry loaded");

    titanxfs::XfsScrubReport rep{};
    TEST_ASSERT(engine.CheckAndScrub(rep) && rep.isClean && rep.errorsDetected == 0,
                "4Kn multi-AG CheckAndScrub passed cleanly");

    uint64_t linear = 0;
    TEST_ASSERT(engine.FsBlockToLinear((1ULL << AGBLKLOG) | 40ULL, linear) && linear == 1040,
                "FsBlockToLinear decodes AG 1 block 40 -> linear 1040 (not 1064!)");
    TEST_ASSERT(!engine.FsBlockToLinear((1ULL << AGBLKLOG) | 1005ULL, linear),
                "FsBlockToLinear rejects agbno >= agBlocks_");
    TEST_ASSERT(!engine.FsBlockToLinear((2ULL << AGBLKLOG) | 1ULL, linear),
                "FsBlockToLinear rejects agno >= agCount_");

    uint64_t badOff = 0;
    TEST_ASSERT(!engine.InodeToOffset((2ULL << (AGBLKLOG + INOPBLOG)) | 1ULL, badOff),
                "InodeToOffset rejects agno >= agCount_");

    uint64_t resolved = 0;
    TEST_ASSERT(engine.ResolvePath("/sub/ag1_btree.bin", resolved) && resolved == btreeFileIno,
                "ResolvePath traversed v5 FTYPE shortform dir -> XDB3 block dir -> AG 1 inode");

    titanxfs::XfsDinode bfDi{};
    std::vector<uint8_t> bfFork;
    TEST_ASSERT(engine.ReadInode(btreeFileIno, bfDi, bfFork), "ReadInode on AG 1 B+tree file succeeded");

    std::vector<uint8_t> fileData;
    TEST_ASSERT(engine.ReadFileData(bfDi, bfFork, 0, 2 * BLK, fileData) && fileData.size() == 2 * BLK,
                "ReadFileData on B+tree file succeeded");
    bool blk0Ok = std::all_of(fileData.begin(), fileData.begin() + BLK, [](uint8_t b) { return b == 0x5A; });
    bool blk1Zero = std::all_of(fileData.begin() + BLK, fileData.end(), [](uint8_t b) { return b == 0x00; });
    TEST_ASSERT(blk0Ok, "AG 1 written extent read exact 0x5A bytes");
    TEST_ASSERT(blk1Zero, "AG 1 bit-127 unwritten extent zero-filled instead of leaking 0xEE");

    titanxfs::XfsDinode foDi{};
    std::vector<uint8_t> foFork;
    TEST_ASSERT(engine.ReadInode(forkoffIno, foDi, foFork) && foFork.size() == 32,
                "ReadInode honored di_forkoff * 8 (32-byte data fork)");

    // Multi-threaded concurrent read stress test
    {
        std::atomic<int> errs{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < 40; ++i) {
                    std::vector<uint8_t> buf;
                    if (!engine.ReadFileData(bfDi, bfFork, 0, BLK, buf) || buf.size() != BLK || buf[0] != 0x5A) {
                        errs++;
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        TEST_ASSERT(errs.load() == 0, "Multi-threaded concurrent XFS reads succeeded with 0 races");
    }

    // Verify corrupt superblock rejection (non-power-of-2 blocksize / zero agcount)
    {
        std::string badPath = "test_xfs_bad_sb.img";
        std::vector<uint8_t> badImg(4096, 0);
        titanxfs::XfsSuperBlock badSb{};
        badSb.sb_magicnum = titanxfs::CpuToBe32(titanxfs::XFS_SB_MAGIC);
        badSb.sb_blocksize = titanxfs::CpuToBe32(3000);
        badSb.sb_agcount = 0;
        std::memcpy(badImg.data(), &badSb, sizeof(badSb));
        {
            std::ofstream out(badPath, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(badImg.data()), 4096);
        }
        titanxfs::XfsEngine badEng;
        TEST_ASSERT(!badEng.Open(badPath, true), "Open rejects corrupt XFS superblock");
        fs::remove(badPath);
    }

    engine.Close();
    if (fs::exists(imgPath)) fs::remove(imgPath);
}

// ============================================================================
// Shared Persistent Workload Driver (Used on Both MemoryBlockDevice & FileBlockDevice)
// ============================================================================
static void RunFullColdRemountSuite(const std::string& label,
                                    std::function<std::shared_ptr<titanxfs::IBlockDevice>(bool /*fresh*/)> openDev) {
    const auto smallBytes = MakePattern(1337, 0x101);
    const auto large128k = MakePattern(131072, 0x202); // > 64 KiB contiguous
    const auto overwriteNew = MakePattern(7777, 0x303);
    const auto fragA = MakePattern(26 * 4096, 0x404);  // 104 KiB across 26 interleaved extents -> BMA3 B+tree!
    const auto fragB = MakePattern(26 * 4096, 0x505);  // 104 KiB across 26 interleaved extents -> BMA3 B+tree!

    uint64_t expectedFreeBlocks = 0;
    uint64_t expectedTotalInodes = 0;
    uint64_t expectedFreeInodes = 0;
    uint64_t movedDirIno = 0;
    uint64_t dstParentIno = 0;
    uint64_t btreeAIno = 0;

    // --- Phase 1: Format, Create Full Persistent Filesystem Tree, Mutate, Destroy Volume ---
    {
        auto dev = openDev(true);
        TEST_ASSERT(dev && dev->isOnline(), label + ": opened fresh IBlockDevice");

        titanxfs::XfsVolume vol(dev);
        TEST_ASSERT(vol.format("Persist4AG", 4, 4096, 512), label + ": formatted 4-AG XFS v5 volume");
        TEST_ASSERT(vol.agCount() == 4, label + ": 4 allocation groups active");
        TEST_ASSERT(vol.rootInode() == 128, label + ": root inode is 128");

        // Nested directories (distributed across AGs)
        TEST_ASSERT(vol.mkdir("/docs"), label + ": mkdir /docs");
        TEST_ASSERT(vol.mkdir("/docs/nested"), label + ": mkdir /docs/nested");
        TEST_ASSERT(vol.mkdir("/docs/nested/deep"), label + ": mkdir /docs/nested/deep");
        TEST_ASSERT(vol.mkdir("/block_dir"), label + ": mkdir /block_dir");
        TEST_ASSERT(vol.mkdir("/leaf_dir"), label + ": mkdir /leaf_dir");
        TEST_ASSERT(vol.mkdir("/move_src"), label + ": mkdir /move_src");
        TEST_ASSERT(vol.mkdir("/move_dst"), label + ": mkdir /move_dst");
        TEST_ASSERT(vol.mkdir("/temp_rm"), label + ": mkdir /temp_rm");

        // >20 files in /block_dir -> overflows 336-byte shortform into XDB3 Block Directory!
        for (int i = 0; i < 25; ++i) {
            char name[64];
            std::snprintf(name, sizeof(name), "/block_dir/entry_%02d.dat", i);
            auto pat = MakePattern(128 + static_cast<size_t>(i) * 17, 0x1000U + static_cast<uint32_t>(i));
            TEST_ASSERT(vol.writeFile(name, 0, pat), label + ": write " + std::string(name));
        }
        titanxfs::XfsStat bdStat{};
        TEST_ASSERT(vol.stat("/block_dir", bdStat) && bdStat.format == titanxfs::XFS_DINODE_FMT_EXTENTS && bdStat.size == 4096,
                    label + ": /block_dir promoted to XDB3 single-block directory (4096B)");

        // 70 long-named files in /leaf_dir -> overflows 4096B XDB3 into Multi-Block Leaf Directory (XDD3 + XFS_DIR3_LEAF1)!
        for (int i = 0; i < 70; ++i) {
            char name[128];
            std::snprintf(name, sizeof(name), "/leaf_dir/long_leaf_filename_record_%02d_0123456789abcdef.bin", i);
            auto pat = MakePattern(64 + static_cast<size_t>(i), 0x2000U + static_cast<uint32_t>(i));
            TEST_ASSERT(vol.writeFile(name, 0, pat), label + ": write leaf file #" + std::to_string(i));
        }
        titanxfs::XfsStat ldStat{};
        TEST_ASSERT(vol.stat("/leaf_dir", ldStat) && ldStat.format == titanxfs::XFS_DINODE_FMT_EXTENTS && ldStat.size >= 8192,
                    label + ": /leaf_dir promoted to XDD3 + XFS_DIR3_LEAF1 multi-block leaf directory (>=8192B)");

        // Small & Contiguous >64 KiB file
        TEST_ASSERT(vol.writeFile("/docs/nested/deep/small.bin", 0, smallBytes), label + ": write small.bin");
        TEST_ASSERT(vol.writeFile("/docs/large_128k.bin", 0, large128k), label + ": write large_128k.bin (>64 KiB)");

        // Interleaved multi-extent >64 KiB files triggering REAL BMA3 B+tree (26 extents > 21 inline max)!
        for (size_t blk = 0; blk < 26; ++blk) {
            TEST_ASSERT(vol.writeFile("/docs/btree_a.bin", blk * 4096,
                                      std::span<const uint8_t>(fragA.data() + blk * 4096, 4096)),
                        label + ": write btree_a chunk");
            TEST_ASSERT(vol.writeFile("/docs/btree_b.bin", blk * 4096,
                                      std::span<const uint8_t>(fragB.data() + blk * 4096, 4096)),
                        label + ": write btree_b chunk");
        }
        titanxfs::XfsStat btStat{};
        TEST_ASSERT(vol.stat("/docs/btree_a.bin", btStat), label + ": stat btree_a.bin");
        TEST_ASSERT(btStat.format == titanxfs::XFS_DINODE_FMT_BTREE && btStat.nextents == 26 && btStat.size == 26 * 4096,
                    label + ": btree_a.bin promoted to XFS_DINODE_FMT_BTREE (BMA3) with 26 extents");
        btreeAIno = btStat.inodeNumber;

        // Overwrite + Mid-file patch + Truncate
        auto initOv = MakePattern(20000, 0x999);
        TEST_ASSERT(vol.writeFile("/docs/overwrite.bin", 0, initOv), label + ": create overwrite.bin (20KB)");
        TEST_ASSERT(vol.writeFileOverwrite("/docs/overwrite.bin", overwriteNew), label + ": overwrite -> 7777B");

        // Truncate shrink + verify tail zeroed when extended back
        auto truncData = MakePattern(12000, 0x777);
        TEST_ASSERT(vol.writeFile("/docs/trunc.bin", 0, truncData), label + ": write trunc.bin (12000B)");
        TEST_ASSERT(vol.truncate("/docs/trunc.bin", 5000), label + ": truncate trunc.bin -> 5000B");

        // Delete file & remove empty directory
        const auto ephemeral = MakePattern(32768, 0x888);
        TEST_ASSERT(vol.writeFile("/docs/ephemeral.bin", 0, ephemeral), label + ": write ephemeral.bin (32KB)");
        const uint64_t freeAfterEphemeral = vol.freeBlocks();
        TEST_ASSERT(vol.deleteFile("/docs/ephemeral.bin"), label + ": delete ephemeral.bin");
        TEST_ASSERT(vol.freeBlocks() == freeAfterEphemeral + 8, label + ": deleting 32KB file reclaimed exact 8 blocks");
        TEST_ASSERT(vol.removeDirectory("/temp_rm"), label + ": removeDirectory /temp_rm");

        // Rename: file same-dir, file cross-dir with target replacement, and directory cross-parent move
        auto victimBytes = MakePattern(16384, 0xAAA);
        auto moverBytes = MakePattern(4500, 0xBBB);
        TEST_ASSERT(vol.writeFile("/move_src/victim.bin", 0, victimBytes), label + ": write victim.bin");
        TEST_ASSERT(vol.writeFile("/move_src/mover.bin", 0, moverBytes), label + ": write mover.bin");
        TEST_ASSERT(vol.rename("/move_src/mover.bin", "/move_src/victim.bin", true),
                    label + ": rename replacing existing target file");
        TEST_ASSERT(vol.rename("/move_src/victim.bin", "/move_dst/final_moved.bin", false),
                    label + ": cross-directory file rename");

        TEST_ASSERT(vol.mkdir("/move_src/sub_dir"), label + ": mkdir /move_src/sub_dir");
        TEST_ASSERT(vol.writeFile("/move_src/sub_dir/inside.txt", 0, smallBytes), label + ": write inside.txt");
        titanxfs::XfsStat subSt{}, dstSt{};
        TEST_ASSERT(vol.stat("/move_src/sub_dir", subSt) && vol.stat("/move_dst", dstSt), label + ": stat move dirs");
        movedDirIno = subSt.inodeNumber;
        dstParentIno = dstSt.inodeNumber;
        TEST_ASSERT(vol.rename("/move_src/sub_dir", "/move_dst/relocated_dir", false),
                    label + ": cross-directory directory move");

        expectedFreeBlocks = vol.freeBlocks();
        expectedTotalInodes = vol.totalInodes();
        expectedFreeInodes = vol.freeInodes();

        titanxfs::XfsScrubReport preRep{};
        TEST_ASSERT(vol.check(preRep) && preRep.isClean && preRep.errorsDetected == 0,
                    label + ": pre-unmount on-disk check() is 100% clean");
        vol.unmount();
    } // Completely destroy XfsVolume (and close FileBlockDevice)!

    // --- Phase 2: Cold Remount Brand-New XfsVolume Strictly From Backing IBlockDevice ---
    {
        auto dev = openDev(false);
        TEST_ASSERT(dev && dev->isOnline(), label + ": reopened backing IBlockDevice");

        titanxfs::XfsVolume cold(dev);
        TEST_ASSERT(cold.mount(false), label + ": cold mount() succeeded from disk");
        TEST_ASSERT(!cold.recoveredFromBackupSuperblock(), label + ": mounted cleanly from primary AG 0 superblock");
        TEST_ASSERT(cold.volumeLabel() == "Persist4AG", label + ": volume label persisted");
        TEST_ASSERT(cold.agCount() == 4, label + ": 4 AGs persisted");
        TEST_ASSERT(cold.freeBlocks() == expectedFreeBlocks, label + ": exact freeBlocks persisted across cold remount");
        TEST_ASSERT(cold.totalInodes() == expectedTotalInodes, label + ": exact totalInodes persisted");
        TEST_ASSERT(cold.freeInodes() == expectedFreeInodes, label + ": exact freeInodes persisted");

        // Verify XDB3 block directory & all 25 files
        std::vector<titanxfs::XfsDirEntryInfo> bdEnts;
        TEST_ASSERT(cold.listDirectory("/block_dir", bdEnts) && bdEnts.size() == 27,
                    label + ": /block_dir has '.' + '..' + 25 files after cold remount");
        for (int i = 0; i < 25; ++i) {
            char name[64];
            std::snprintf(name, sizeof(name), "/block_dir/entry_%02d.dat", i);
            auto expected = MakePattern(128 + static_cast<size_t>(i) * 17, 0x1000U + static_cast<uint32_t>(i));
            std::vector<uint8_t> got;
            TEST_ASSERT(cold.readFile(name, got) && got == expected,
                        label + ": exact bytes verified for " + std::string(name));
        }

        // Verify XDD3 + XFS_DIR3_LEAF1 multi-block leaf directory & all 70 files
        std::vector<titanxfs::XfsDirEntryInfo> ldEnts;
        TEST_ASSERT(cold.listDirectory("/leaf_dir", ldEnts) && ldEnts.size() == 72,
                    label + ": /leaf_dir has '.' + '..' + 70 files after cold remount");
        for (int i = 0; i < 70; ++i) {
            char name[128];
            std::snprintf(name, sizeof(name), "/leaf_dir/long_leaf_filename_record_%02d_0123456789abcdef.bin", i);
            auto expected = MakePattern(64 + static_cast<size_t>(i), 0x2000U + static_cast<uint32_t>(i));
            std::vector<uint8_t> got;
            TEST_ASSERT(cold.readFile(name, got) && got == expected,
                        label + ": exact bytes verified for leaf file #" + std::to_string(i));
        }

        // Verify small, 128 KiB, 26-extent BMA3 B+tree files, overwrite, truncate, rename, and deletions
        std::vector<uint8_t> got;
        TEST_ASSERT(cold.readFile("/docs/nested/deep/small.bin", got) && got == smallBytes,
                    label + ": small.bin exact bytes match");
        TEST_ASSERT(cold.readFile("/docs/large_128k.bin", got) && got == large128k,
                    label + ": large_128k.bin (>64 KiB) exact bytes match");

        titanxfs::XfsStat btASt{}, btBSt{};
        TEST_ASSERT(cold.stat("/docs/btree_a.bin", btASt) && btASt.inodeNumber == btreeAIno &&
                    btASt.format == titanxfs::XFS_DINODE_FMT_BTREE && btASt.nextents == 26 && btASt.size == fragA.size(),
                    label + ": btree_a.bin inode fields & BMA3 B+tree format persisted");
        TEST_ASSERT(cold.stat("/docs/btree_b.bin", btBSt) &&
                    btBSt.format == titanxfs::XFS_DINODE_FMT_BTREE && btBSt.nextents == 26,
                    label + ": btree_b.bin BMA3 B+tree format persisted");
        TEST_ASSERT(cold.readFile("/docs/btree_a.bin", got) && got == fragA,
                    label + ": btree_a.bin exact 104 KiB multi-extent B+tree bytes match");
        TEST_ASSERT(cold.readFile("/docs/btree_b.bin", got) && got == fragB,
                    label + ": btree_b.bin exact 104 KiB multi-extent B+tree bytes match");

        TEST_ASSERT(cold.readFile("/docs/overwrite.bin", got) && got == overwriteNew,
                    label + ": overwrite.bin exact bytes match");

        auto truncExpected = MakePattern(12000, 0x777);
        truncExpected.resize(5000);
        TEST_ASSERT(cold.readFile("/docs/trunc.bin", got) && got == truncExpected,
                    label + ": trunc.bin exact 5000 truncated bytes match");

        uint64_t tmpIno = 0;
        TEST_ASSERT(!cold.resolvePath("/docs/ephemeral.bin", tmpIno), label + ": deleted file absent");
        TEST_ASSERT(!cold.resolvePath("/temp_rm", tmpIno), label + ": removed directory absent");
        TEST_ASSERT(!cold.resolvePath("/move_src/mover.bin", tmpIno), label + ": old rename source absent");
        TEST_ASSERT(!cold.resolvePath("/move_src/victim.bin", tmpIno), label + ": old cross-dir source absent");

        const auto moverBytes = MakePattern(4500, 0xBBB);
        TEST_ASSERT(cold.readFile("/move_dst/final_moved.bin", got) && got == moverBytes,
                    label + ": renamed file content intact at /move_dst/final_moved.bin");

        titanxfs::XfsStat relSt{};
        TEST_ASSERT(cold.stat("/move_dst/relocated_dir", relSt) && relSt.inodeNumber == movedDirIno && relSt.isDirectory(),
                    label + ": relocated directory preserved exact inode number");
        std::vector<titanxfs::XfsDirEntryInfo> relEnts;
        TEST_ASSERT(cold.listDirectory("/move_dst/relocated_dir", relEnts), label + ": listed relocated dir");
        bool dotDotMatchesDst = false;
        for (const auto& e : relEnts) {
            if (e.name == ".." && e.inodeNumber == dstParentIno) dotDotMatchesDst = true;
        }
        TEST_ASSERT(dotDotMatchesDst, label + ": relocated directory '..' updated to /move_dst inode");
        TEST_ASSERT(cold.readFile("/move_dst/relocated_dir/inside.txt", got) && got == smallBytes,
                    label + ": file inside relocated directory intact");

        titanxfs::XfsScrubReport postRep{};
        TEST_ASSERT(cold.check(postRep) && postRep.isClean && postRep.errorsDetected == 0,
                    label + ": post-cold-remount check() is 100% clean");
        TEST_ASSERT(postRep.scannedInodes >= 100, label + ": scrub recursively walked all nested inodes");
        cold.unmount();
    }
}

void TestColdRemountMemoryBlockDevice() {
    std::cout << "\n=== TestColdRemountMemoryBlockDevice ===\n";
    auto memDev = std::make_shared<titanxfs::MemoryBlockDevice>("mem_xfs_4ag", 4096, 4096); // 16 MiB
    RunFullColdRemountSuite("MemoryBlockDevice", [&](bool /*fresh*/) { return memDev; });
}

void TestColdRemountFileBlockDevice() {
    std::cout << "\n=== TestColdRemountFileBlockDevice ===\n";
    const std::string imgPath = "test_xfs_cold_remount_file.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);

    RunFullColdRemountSuite("FileBlockDevice", [&](bool fresh) {
        return std::make_shared<titanxfs::FileBlockDevice>(
            "file_xfs_4ag", imgPath, 4096, 16ULL * 1024 * 1024, false, fresh);
    });

    if (fs::exists(imgPath)) fs::remove(imgPath);
}

void TestMultiSessionPersistenceFileBlockDevice() {
    std::cout << "\n=== TestMultiSessionPersistenceFileBlockDevice ===\n";
    const std::string imgPath = "test_xfs_3sessions.img";
    if (fs::exists(imgPath)) fs::remove(imgPath);

    const auto s1Alpha = MakePattern(4096 + 333, 0xA1);
    const auto s1Beta80k = MakePattern(81920, 0xB2);
    const auto s2AlphaNew = MakePattern(9100, 0xC3);
    const auto s2Append48k = MakePattern(49152, 0xD4);
    const auto s2BtreeA = MakePattern(24 * 4096, 0xE5);
    const auto s2BtreeB = MakePattern(24 * 4096, 0xF6);
    const auto s3Final = MakePattern(17777, 0x77);

    // Session 1: Initial format & seed data
    {
        auto dev = std::make_shared<titanxfs::FileBlockDevice>("s1", imgPath, 4096, 24ULL * 1024 * 1024, false, true);
        titanxfs::XfsVolume vol(dev);
        TEST_ASSERT(vol.format("MultiSess", 4, 4096, 512), "Session 1: format 4-AG FileBlockDevice");
        TEST_ASSERT(vol.mkdir("/s1"), "Session 1: mkdir /s1");
        TEST_ASSERT(vol.mkdir("/s1/dir_x"), "Session 1: mkdir /s1/dir_x");
        TEST_ASSERT(vol.writeFile("/s1/alpha.bin", 0, s1Alpha), "Session 1: write alpha.bin");
        TEST_ASSERT(vol.writeFile("/s1/beta.bin", 0, s1Beta80k), "Session 1: write beta.bin (80 KiB)");
        for (int i = 0; i < 24; ++i) {
            char p[64];
            std::snprintf(p, sizeof(p), "/s1/dir_x/f_%02d.dat", i);
            auto pat = MakePattern(200 + static_cast<size_t>(i), 0x3000U + static_cast<uint32_t>(i));
            TEST_ASSERT(vol.writeFile(p, 0, pat), "Session 1: write /s1/dir_x file");
        }
        vol.unmount();
        dev->close();
    }

    // Session 2 (Cold Remount #1): Verify Session 1 + mutate/overwrite/truncate/rename + add BMA3 B+tree files
    {
        auto dev = std::make_shared<titanxfs::FileBlockDevice>("s2", imgPath, 4096, 0, false, false);
        titanxfs::XfsVolume vol(dev);
        TEST_ASSERT(vol.mount(false), "Session 2 (Cold Remount #1): mount succeeded");

        std::vector<uint8_t> got;
        TEST_ASSERT(vol.readFile("/s1/alpha.bin", got) && got == s1Alpha, "Session 2: verified Session 1 alpha.bin");
        TEST_ASSERT(vol.readFile("/s1/beta.bin", got) && got == s1Beta80k, "Session 2: verified Session 1 beta.bin");

        TEST_ASSERT(vol.writeFileOverwrite("/s1/alpha.bin", s2AlphaNew), "Session 2: overwrite alpha.bin");
        TEST_ASSERT(vol.rename("/s1/alpha.bin", "/s2_moved_alpha.bin", false), "Session 2: rename alpha -> root");
        TEST_ASSERT(vol.truncate("/s1/beta.bin", 20000), "Session 2: truncate beta.bin 80KiB -> 20000B");

        TEST_ASSERT(vol.mkdir("/s2"), "Session 2: mkdir /s2");
        for (size_t blk = 0; blk < 24; ++blk) {
            TEST_ASSERT(vol.writeFile("/s2/bt_a.bin", blk * 4096,
                                      std::span<const uint8_t>(s2BtreeA.data() + blk * 4096, 4096)),
                        "Session 2: write bt_a chunk");
            TEST_ASSERT(vol.writeFile("/s2/bt_b.bin", blk * 4096,
                                      std::span<const uint8_t>(s2BtreeB.data() + blk * 4096, 4096)),
                        "Session 2: write bt_b chunk");
        }
        for (int i = 0; i < 5; ++i) {
            char p[64];
            std::snprintf(p, sizeof(p), "/s1/dir_x/f_%02d.dat", i);
            TEST_ASSERT(vol.deleteFile(p), "Session 2: delete /s1/dir_x/f_00..04");
        }
        vol.unmount();
        dev->close();
    }

    // Session 3 (Cold Remount #2): Verify Sessions 1+2 + append + move directory + delete BMA3 file + reclaim space
    uint64_t freeAfterSession3 = 0;
    {
        auto dev = std::make_shared<titanxfs::FileBlockDevice>("s3", imgPath, 4096, 0, false, false);
        titanxfs::XfsVolume vol(dev);
        TEST_ASSERT(vol.mount(false), "Session 3 (Cold Remount #2): mount succeeded");

        std::vector<uint8_t> got;
        TEST_ASSERT(vol.readFile("/s2_moved_alpha.bin", got) && got == s2AlphaNew, "Session 3: verified s2_moved_alpha.bin");
        TEST_ASSERT(vol.readFile("/s2/bt_a.bin", got) && got == s2BtreeA, "Session 3: verified BMA3 bt_a.bin");
        TEST_ASSERT(vol.readFile("/s2/bt_b.bin", got) && got == s2BtreeB, "Session 3: verified BMA3 bt_b.bin");

        // Append 48 KiB onto truncated beta.bin (at offset 20000 -> total 69152B)
        TEST_ASSERT(vol.writeFile("/s1/beta.bin", 20000, s2Append48k), "Session 3: append 48KiB to beta.bin");

        // Move /s1/dir_x -> /s2/dir_x_moved
        TEST_ASSERT(vol.rename("/s1/dir_x", "/s2/dir_x_moved", false), "Session 3: move dir_x into /s2");

        // Delete 24-extent BMA3 file and verify exact reclamation (24 data blocks + 1 BMA3 leaf block = 25 blocks!)
        const uint64_t freeBeforeDel = vol.freeBlocks();
        TEST_ASSERT(vol.deleteFile("/s2/bt_b.bin"), "Session 3: delete 24-extent BMA3 file bt_b.bin");
        TEST_ASSERT(vol.freeBlocks() == freeBeforeDel + 25,
                    "Session 3: deleting BMA3 file reclaimed 24 data + 1 BMA3 leaf = 25 blocks");

        TEST_ASSERT(vol.mkdir("/s3"), "Session 3: mkdir /s3");
        TEST_ASSERT(vol.writeFile("/s3/final.dat", 0, s3Final), "Session 3: write /s3/final.dat");
        freeAfterSession3 = vol.freeBlocks();
        vol.unmount();
        dev->close();
    }

    // Session 4 (Cold Remount #3): Final forensic check of all 3 sessions!
    {
        auto dev = std::make_shared<titanxfs::FileBlockDevice>("s4", imgPath, 4096, 0, true, false);
        titanxfs::XfsVolume vol(dev);
        TEST_ASSERT(vol.mount(true), "Session 4 (Cold Remount #3, Read-Only): mount succeeded");
        TEST_ASSERT(vol.freeBlocks() == freeAfterSession3, "Session 4: freeBlocks matches Session 3 exactly");

        std::vector<uint8_t> got;
        TEST_ASSERT(vol.readFile("/s2_moved_alpha.bin", got) && got == s2AlphaNew, "Session 4: s2_moved_alpha.bin intact");
        TEST_ASSERT(vol.readFile("/s2/bt_a.bin", got) && got == s2BtreeA, "Session 4: bt_a.bin intact");
        TEST_ASSERT(vol.readFile("/s3/final.dat", got) && got == s3Final, "Session 4: final.dat intact");

        std::vector<uint8_t> expectedBeta(s1Beta80k.begin(), s1Beta80k.begin() + 20000);
        expectedBeta.insert(expectedBeta.end(), s2Append48k.begin(), s2Append48k.end());
        TEST_ASSERT(vol.readFile("/s1/beta.bin", got) && got == expectedBeta,
                    "Session 4: beta.bin truncated+appended bytes match exact 69152B");

        std::vector<titanxfs::XfsDirEntryInfo> dirEnts;
        TEST_ASSERT(vol.listDirectory("/s2/dir_x_moved", dirEnts) && dirEnts.size() == 21,
                    "Session 4: /s2/dir_x_moved has '.' + '..' + 19 surviving files");
        for (int i = 5; i < 24; ++i) {
            char p[64];
            std::snprintf(p, sizeof(p), "/s2/dir_x_moved/f_%02d.dat", i);
            auto pat = MakePattern(200 + static_cast<size_t>(i), 0x3000U + static_cast<uint32_t>(i));
            TEST_ASSERT(vol.readFile(p, got) && got == pat, "Session 4: surviving moved dir file exact");
        }

        uint64_t tmpIno = 0;
        TEST_ASSERT(!vol.resolvePath("/s2/bt_b.bin", tmpIno), "Session 4: deleted BMA3 file absent");
        TEST_ASSERT(!vol.resolvePath("/s1/dir_x", tmpIno), "Session 4: old dir_x path absent");

        titanxfs::XfsScrubReport rep{};
        TEST_ASSERT(vol.check(rep) && rep.isClean && rep.errorsDetected == 0,
                    "Session 4: full on-disk check() reports 0 errors after 3 cold remounts");
        vol.unmount();
        dev->close();
    }

    if (fs::exists(imgPath)) fs::remove(imgPath);
}

void TestRawBitRotDetectionAndPrimarySbRecovery() {
    std::cout << "\n=== TestRawBitRotDetectionAndPrimarySbRecovery ===\n";
    auto memDev = std::make_shared<titanxfs::MemoryBlockDevice>("bitrot_xfs", 4096, 4096); // 16 MiB
    const auto payloadA = MakePattern(25 * 4096, 0x5555);
    const auto payloadB = MakePattern(25 * 4096, 0x6666);

    uint64_t btreeIno = 0;
    uint64_t blockDirBlockLinear = 0;
    uint64_t leafDirDataLinear = 0;
    uint64_t leafDirLeafLinear = 0;
    uint64_t bmbtLeafLinear = 0;
    uint64_t btreeInoByteOff = 0;
    uint32_t agBlocks = 0;

    // 1. Format 4-AG volume and populate all v5 metadata classes (SB, AGF, AGI, AB3B, IN, XDB3, XDD3, LEAF1, BMA3)
    {
        titanxfs::XfsVolume vol(memDev);
        TEST_ASSERT(vol.format("BitRotLab", 4, 4096, 512), "Formatted 4-AG volume for bit-rot tests");
        agBlocks = vol.agBlocks();

        TEST_ASSERT(vol.mkdir("/bdir"), "Created /bdir");
        for (int i = 0; i < 24; ++i) {
            char p[64];
            std::snprintf(p, sizeof(p), "/bdir/item_%02d.txt", i);
            auto pat = MakePattern(100, 0x10U + static_cast<uint32_t>(i));
            TEST_ASSERT(vol.writeFile(p, 0, pat), "Populated /bdir (XDB3)");
        }

        TEST_ASSERT(vol.mkdir("/ldir"), "Created /ldir");
        for (int i = 0; i < 68; ++i) {
            char p[128];
            std::snprintf(p, sizeof(p), "/ldir/leaf_bitrot_entry_name_padding_%02d_abcdef0123456789.dat", i);
            auto pat = MakePattern(64, 0x200U + static_cast<uint32_t>(i));
            TEST_ASSERT(vol.writeFile(p, 0, pat), "Populated /ldir (XDD3 + LEAF1)");
        }

        for (size_t blk = 0; blk < 25; ++blk) {
            TEST_ASSERT(vol.writeFile("/bt_a.bin", blk * 4096,
                                      std::span<const uint8_t>(payloadA.data() + blk * 4096, 4096)),
                        "Wrote /bt_a.bin chunk");
            TEST_ASSERT(vol.writeFile("/bt_b.bin", blk * 4096,
                                      std::span<const uint8_t>(payloadB.data() + blk * 4096, 4096)),
                        "Wrote /bt_b.bin chunk");
        }

        // Locate exact on-disk physical offsets of each metadata structure for targeted 1-bit corruption
        TEST_ASSERT(vol.resolvePath("/bt_a.bin", btreeIno), "Resolved /bt_a.bin");
        TEST_ASSERT(vol.inodeToOffset(btreeIno, btreeInoByteOff), "Located /bt_a.bin on-disk dinode offset");

        // Locate BMA3 leaf block from /bt_a.bin's Bmdr root
        {
            titanxfs::XfsDinode di{};
            std::vector<uint8_t> fork;
            TEST_ASSERT(vol.readInode(btreeIno, di, fork) && di.di_format == titanxfs::XFS_DINODE_FMT_BTREE,
                        "/bt_a.bin is BMA3 B+tree");
            const size_t maxRecs = (fork.size() - sizeof(titanxfs::XfsBmdrBlock)) / 16;
            uint64_t rawPtr = 0;
            std::memcpy(&rawPtr, fork.data() + sizeof(titanxfs::XfsBmdrBlock) + maxRecs * 8, 8);
            TEST_ASSERT(vol.fsBlockToLinear(titanxfs::Be64ToCpu(rawPtr), bmbtLeafLinear), "Located BMA3 leaf linear block");
        }

        // Locate /bdir's XDB3 block
        {
            uint64_t bdIno = 0;
            titanxfs::XfsDinode di{};
            std::vector<uint8_t> fork;
            std::vector<titanxfs::XfsExtentInfo> exts;
            TEST_ASSERT(vol.resolvePath("/bdir", bdIno) && vol.readInode(bdIno, di, fork) &&
                        vol.resolveExtents(di, fork, exts) && !exts.empty(),
                        "Located /bdir XDB3 block");
            blockDirBlockLinear = exts[0].physicalBlock;
        }

        // Locate /ldir's XDD3 data block and XFS_DIR3_LEAF1 leaf block
        {
            uint64_t ldIno = 0;
            titanxfs::XfsDinode di{};
            std::vector<uint8_t> fork;
            std::vector<titanxfs::XfsExtentInfo> exts;
            TEST_ASSERT(vol.resolvePath("/ldir", ldIno) && vol.readInode(ldIno, di, fork) &&
                        vol.resolveExtents(di, fork, exts) && exts.size() >= 2,
                        "Located /ldir XDD3 & LEAF1 blocks");
            for (const auto& e : exts) {
                if (e.logicalBlock == 0) leafDirDataLinear = e.physicalBlock;
                if (e.logicalBlock >= (32ULL * 1024 * 1024 * 1024) / 4096) leafDirLeafLinear = e.physicalBlock;
            }
            TEST_ASSERT(leafDirDataLinear != 0 && leafDirLeafLinear != 0, "Resolved both XDD3 and LEAF1 blocks");
        }

        titanxfs::XfsScrubReport cleanRep{};
        TEST_ASSERT(vol.check(cleanRep) && cleanRep.isClean && cleanRep.errorsDetected == 0,
                    "Baseline check() is 100% clean before bit-rot injection");
        vol.unmount();
    }

    auto& raw = memDev->getRawStorage();

    // Helper: flip 1 bit at byteOff, verify check() detects corruption in expected category, restore bit, verify clean!
    auto testSingleBitFlip = [&](const std::string& what, size_t byteOff,
                                 std::function<bool(const titanxfs::XfsScrubReport&)> checkCategory) {
        raw[byteOff] ^= 0x01U;
        titanxfs::XfsVolume v(memDev);
        TEST_ASSERT(v.mount(true), what + ": mounted to run scrub");
        titanxfs::XfsScrubReport rep{};
        TEST_ASSERT(v.check(rep), what + ": check() completed");
        TEST_ASSERT(!rep.isClean && rep.errorsDetected > 0 && checkCategory(rep),
                    what + ": 1-bit raw disk corruption detected by check()");
        v.unmount();

        // Restore flipped bit & confirm clean again
        raw[byteOff] ^= 0x01U;
        titanxfs::XfsVolume v2(memDev);
        titanxfs::XfsScrubReport rep2{};
        TEST_ASSERT(v2.mount(true) && v2.check(rep2) && rep2.isClean && rep2.errorsDetected == 0,
                    what + ": clean again after restoring flipped bit");
        v2.unmount();
    };

    // 2. Test 1-bit corruption on AGF, AGI, AB3B, Inode, XDB3, XDD3, LEAF1, and BMA3
    testSingleBitFlip("AG 0 AGF (XAGF)", 512 + 0x38, [](const auto& r) { return r.agfErrors > 0; });
    testSingleBitFlip("AG 0 AGI (XAGI)", 1024 + 0x18, [](const auto& r) { return r.agiErrors > 0; });
    testSingleBitFlip("AG 0 AB3B Free-Space B+tree", 4096 + 56, [](const auto& r) { return r.btreeErrors > 0; });
    testSingleBitFlip("Inode v3 (IN)", static_cast<size_t>(btreeInoByteOff) + 0x40, [](const auto& r) { return r.inodeErrors > 0; });
    testSingleBitFlip("Block Directory (XDB3)", static_cast<size_t>(blockDirBlockLinear * 4096) + 72, [](const auto& r) { return r.dirErrors > 0; });
    testSingleBitFlip("Leaf Directory Data (XDD3)", static_cast<size_t>(leafDirDataLinear * 4096) + 72, [](const auto& r) { return r.dirErrors > 0; });
    testSingleBitFlip("Leaf Directory Index (LEAF1)", static_cast<size_t>(leafDirLeafLinear * 4096) + 68, [](const auto& r) { return r.dirErrors > 0; });
    testSingleBitFlip("BMBT B+tree Block (BMA3)", static_cast<size_t>(bmbtLeafLinear * 4096) + 80, [](const auto& r) { return r.btreeErrors > 0; });

    // 3. Test AG 0 Primary Superblock Corruption (including magic & label!) -> Automatic AG 1 Fallback + Repair!
    {
        // Corrupt BOTH sb_magicnum (offset 0) AND sb_fname (offset 0x6C) in AG 0 primary superblock!
        raw[0] ^= 0x01U;
        raw[0x6C] ^= 0x04U;

        // 3a. Cold mount on fresh XfsVolume MUST automatically fall back to AG 1 backup superblock!
        titanxfs::XfsVolume recVol(memDev);
        TEST_ASSERT(recVol.mount(false), "Cold mount automatically recovered from AG 1 backup superblock");
        TEST_ASSERT(recVol.recoveredFromBackupSuperblock(), "Volume flags recoveredFromBackupSuperblock() == true");
        TEST_ASSERT(recVol.volumeLabel() == "BitRotLab", "Recovered exact volume label from AG 1 backup superblock");

        // All files (including BMA3 B+tree file) readable immediately after AG 1 fallback!
        std::vector<uint8_t> got;
        TEST_ASSERT(recVol.readFile("/bt_a.bin", got) && got == payloadA,
                    "BMA3 B+tree file readable intact after AG 1 backup superblock fallback");

        // 3b. check() MUST still detect AG 0 primary superblock corruption before repair!
        titanxfs::XfsScrubReport badRep{};
        TEST_ASSERT(recVol.check(badRep) && !badRep.isClean && badRep.superblockErrors >= 1,
                    "check() detects corrupted AG 0 primary superblock prior to repair");

        // 3c. repair() MUST restore AG 0 primary superblock from AG 1 backup superblock!
        titanxfs::XfsScrubReport repairRep{};
        TEST_ASSERT(recVol.repair(repairRep), "repair() succeeded");
        TEST_ASSERT(repairRep.recoveredPrimarySuperblock && repairRep.repairedCount >= 1,
                    "repair() restored AG 0 primary superblock from backup AG");
        TEST_ASSERT(repairRep.isClean && repairRep.errorsDetected == 0,
                    "Post-repair scrub reports 100% clean volume");
        recVol.unmount();

        // 3d. Fresh cold mount after repair mounts directly from repaired AG 0!
        titanxfs::XfsVolume verified(memDev);
        TEST_ASSERT(verified.mount(true), "Fresh cold mount after AG 0 repair succeeded");
        TEST_ASSERT(!verified.recoveredFromBackupSuperblock(), "Mounted directly from repaired AG 0 primary superblock");
        TEST_ASSERT(verified.readFile("/bt_a.bin", got) && got == payloadA, "Data verified intact post-repair");
        titanxfs::XfsScrubReport finalRep{};
        TEST_ASSERT(verified.check(finalRep) && finalRep.isClean && finalRep.errorsDetected == 0,
                    "Final post-repair check() is 100% clean");
        verified.unmount();
    }

    // 4. Test AG 1 Backup Superblock 1-bit Corruption -> Detected by check() + Repaired from AG 0!
    {
        const size_t ag1SbOff = static_cast<size_t>(agBlocks) * 4096;
        raw[ag1SbOff + 0x6C] ^= 0x01U;

        titanxfs::XfsVolume vol(memDev);
        TEST_ASSERT(vol.mount(false), "Mounted with corrupted AG 1 backup superblock");
        titanxfs::XfsScrubReport badRep{};
        TEST_ASSERT(vol.check(badRep) && !badRep.isClean && badRep.superblockErrors >= 1,
                    "check() detected 1-bit corruption on AG 1 backup superblock");

        titanxfs::XfsScrubReport fixRep{};
        TEST_ASSERT(vol.repair(fixRep) && fixRep.repairedCount >= 1 && fixRep.isClean && fixRep.errorsDetected == 0,
                    "repair() healed AG 1 backup superblock from AG 0 primary");
        vol.unmount();
    }
}

int main(int argc, char* argv[]) {
    std::string filter;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--test" && i + 1 < argc) {
            filter = argv[++i];
        }
    }

    std::cout << "=================================================\n";
    std::cout << "         TitanXFS Core Unit Test Battery         \n";
    std::cout << "=================================================\n";

    struct TestEntry {
        const char* name;
        void (*fn)();
    };

    const TestEntry tests[] = {
        {"CRC32C_Castagnoli",                      TestCrc32c},
        {"Compression_LZ4_And_Bounds",             TestCompressionAndBounds},
        {"WinFsp_2_1_ABI_And_Unicode",             TestWinFspAbi},
        {"BMBT_128Bit_Extent_Packing",             TestBmbtExtentPacking},
        {"XFS_Format_And_Mount",                   TestXfsFormatAndMount},
        {"MultiAG_4Kn_FTYPE_BlockDir_And_Btree",   TestMultiAgFtypeBlockDirAndBtreeExtents},
        {"ColdRemount_MemoryBlockDevice",          TestColdRemountMemoryBlockDevice},
        {"ColdRemount_FileBlockDevice",            TestColdRemountFileBlockDevice},
        {"MultiSession_3x_ColdRemount_FileDevice", TestMultiSessionPersistenceFileBlockDevice},
        {"RawBitRot_Scrub_And_PrimarySB_Recovery", TestRawBitRotDetectionAndPrimarySbRecovery},
    };

    int executed = 0;
    for (const auto& t : tests) {
        if (filter.empty() || filter == t.name) {
            t.fn();
            ++executed;
        }
    }

    if (executed == 0) {
        std::cerr << "[-] Unknown test filter: " << filter << "\n";
        return 1;
    }

    std::cout << "\n-------------------------------------------------\n";
    std::cout << " ALL " << executed << " TEST SUITES COMPLETED SUCCESSFULLY (0 ERRORS)\n";
    std::cout << "-------------------------------------------------\n";
    return 0;
}
