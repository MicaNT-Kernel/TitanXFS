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

void TestCrc32c() {
    std::cout << "\n=== TestCrc32c ===\n";
    const char* testStr = "123456789";
    uint32_t crc = titanxfs::Crc32c::Calculate(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(testStr), 9));
    TEST_ASSERT(crc == 0xE3069283U, "CRC32C standard test vector (123456789)");

    uint32_t emptyCrc = titanxfs::Crc32c::Calculate({});
    TEST_ASSERT(emptyCrc == 0x00000000U, "CRC32C empty vector");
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

    // Verify sb_crc is stored BIG-ENDIAN on disk!
    {
        std::ifstream f(imgPath, std::ios::binary);
        std::vector<uint8_t> sec(512, 0);
        f.read(reinterpret_cast<char*>(sec.data()), 512);
        uint32_t onDiskCrc = 0;
        std::memcpy(&onDiskCrc, sec.data() + 0xE0, 4);
        std::memset(sec.data() + 0xE0, 0, 4);
        uint32_t calc = titanxfs::Crc32c::Calculate(sec);
        TEST_ASSERT(onDiskCrc == titanxfs::CpuToBe32(calc), "sb_crc stored in canonical big-endian order");
    }

    titanxfs::XfsEngine engine;
    bool openOk = engine.Open(imgPath, true);
    TEST_ASSERT(openOk, "Engine Open succeeded");
    TEST_ASSERT(engine.IsOpen(), "Engine reports open state");
    TEST_ASSERT(engine.BlockSize() == 4096, "Block size is 4096 bytes");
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
    // and 4096-byte sector size (4Kn) to test:
    //  - 4Kn sector CRC32C and AGF/AGI at 1*4096 / 2*4096
    //  - Multi-AG fsbno decoding (AG 1 blocks!) and InodeToOffset bounds
    //  - v5 shortform directory with 1-byte FTYPE
    //  - XDB3 block directory with free tag (0xFFFF) + ftype + tail
    //  - XFS_DINODE_FMT_BTREE extent traversal (BMA3) + unwritten extent zero-fill
    //  - di_forkoff * 8 data fork truncation
    constexpr uint32_t BLK = 4096;
    constexpr uint32_t SECT = 4096; // 4Kn!
    constexpr uint16_t INO_SZ = 512;
    constexpr uint32_t AG_BLOCKS = 1000; // Non-power-of-2!
    constexpr uint32_t AG_COUNT = 2;
    constexpr uint8_t  AGBLKLOG = 10;    // ceil(log2(1000)) = 10 (1024)
    constexpr uint8_t  INOPBLOG = 3;     // 4096 / 512 = 8
    constexpr uint32_t TOTAL_BLOCKS = AG_BLOCKS * AG_COUNT; // 2000 blocks (8 MB)

    std::vector<uint8_t> img(static_cast<size_t>(TOTAL_BLOCKS) * BLK, 0);

    auto writeInode = [&](uint64_t ino, const titanxfs::XfsDinode& di, const std::vector<uint8_t>& fork) {
        uint64_t agno = ino >> (AGBLKLOG + INOPBLOG);
        uint64_t agbno = (ino >> INOPBLOG) & ((1ULL << AGBLKLOG) - 1ULL);
        uint64_t slot = ino & ((1ULL << INOPBLOG) - 1ULL);
        uint64_t linearBlk = agno * AG_BLOCKS + agbno;
        size_t off = static_cast<size_t>(linearBlk * BLK + slot * INO_SZ);
        std::memcpy(img.data() + off, &di, sizeof(di));
        if (!fork.empty()) {
            std::memcpy(img.data() + off + sizeof(di), fork.data(), fork.size());
        }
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

    // Big-Endian CRC32C over full 4096-byte sector!
    uint32_t sbCrc = titanxfs::Crc32c::Calculate(std::span<const uint8_t>(img.data(), SECT));
    uint32_t sbCrcBe = titanxfs::CpuToBe32(sbCrc);
    std::memcpy(img.data() + 0xE0, &sbCrcBe, 4);

    // AGF (sector 1 = byte 4096) and AGI (sector 2 = byte 8192) for BOTH AG 0 and AG 1
    for (uint32_t ag = 0; ag < AG_COUNT; ++ag) {
        size_t agBase = static_cast<size_t>(ag) * AG_BLOCKS * BLK;
        if (ag > 0) std::memcpy(img.data() + agBase, img.data(), SECT);
        titanxfs::XfsAgf agf{};
        agf.agf_magicnum = titanxfs::CpuToBe32(titanxfs::XFS_AGF_MAGIC);
        agf.agf_versionnum = titanxfs::CpuToBe32(1);
        agf.agf_seqno = titanxfs::CpuToBe32(ag);
        agf.agf_length = titanxfs::CpuToBe32(AG_BLOCKS);
        std::memcpy(img.data() + agBase + SECT, &agf, sizeof(agf));

        titanxfs::XfsAgi agi{};
        agi.agi_magicnum = titanxfs::CpuToBe32(titanxfs::XFS_AGI_MAGIC);
        agi.agi_versionnum = titanxfs::CpuToBe32(1);
        agi.agi_seqno = titanxfs::CpuToBe32(ag);
        agi.agi_length = titanxfs::CpuToBe32(AG_BLOCKS);
        std::memcpy(img.data() + agBase + 2ULL * SECT, &agi, sizeof(agi));
    }

    // 1. Root Inode (v5 shortform dir with FTYPE=1): entries "sub" -> subdirIno, "attr.txt" -> forkoffIno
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
            sf.push_back(0); sf.push_back(0); // offset tag
            sf.insert(sf.end(), name.begin(), name.end());
            sf.push_back(ftype); // v5 1-byte FTYPE before inumber!
            uint32_t inoBe = titanxfs::CpuToBe32(ino32);
            sf.insert(sf.end(), reinterpret_cast<uint8_t*>(&inoBe), reinterpret_cast<uint8_t*>(&inoBe) + 4);
        };
        addSfEnt("sub", titanxfs::XFS_DIR3_FT_DIR, static_cast<uint32_t>(subdirIno));
        addSfEnt("attr.txt", titanxfs::XFS_DIR3_FT_REG_FILE, static_cast<uint32_t>(forkoffIno));

        di.di_size = titanxfs::CpuToBe64(sf.size());
        writeInode(rootIno, di, sf);
    }

    // 2. Subdir Inode (XFS_DINODE_FMT_EXTENTS -> XDB3 block dir at AG 0 block 50)
    // Contains '.', '..', a 0xFFFF unused gap, and "ag1_btree.bin" -> btreeFileIno (in AG 1!)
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

        // Construct XDB3 block at linear block 50
        uint8_t* blk = img.data() + 50ULL * BLK;
        uint32_t xdb3Magic = titanxfs::CpuToBe32(titanxfs::XFS_DIR3_BLOCK_MAGIC);
        std::memcpy(blk, &xdb3Magic, 4);

        size_t pos = 64; // v5 XDB3 header is 64 bytes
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

        // Insert a 16-byte unused entry (0xFFFF tag)
        uint16_t freeTag = titanxfs::CpuToBe16(titanxfs::XFS_DIR2_DATA_FREE_TAG);
        uint16_t freeLen = titanxfs::CpuToBe16(16);
        std::memcpy(blk + pos, &freeTag, 2);
        std::memcpy(blk + pos + 2, &freeLen, 2);
        pos += 16;

        writeDirEnt(btreeFileIno, "ag1_btree.bin", titanxfs::XFS_DIR3_FT_REG_FILE);

        // Fill remaining space before leaf table with an unused entry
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
    }

    // 3. B+tree File Inode in AG 1 (XFS_DINODE_FMT_BTREE -> BMA3 leaf at AG 1 agbno 30)
    // Leaf has 2 extents:
    //  - logical 0: written extent at AG 1 agbno 40 (linear block 1040!) filled with 0x5A
    //  - logical 1: UNWRITTEN extent (bit 127 set!) at AG 1 agbno 41 (linear block 1041) filled with stale 0xEE -> MUST read as 0x00!
    {
        const uint64_t leafFsbno = (1ULL << AGBLKLOG) | 30ULL; // AG 1, agbno 30 -> linear 1030
        const uint64_t data0Fsbno = (1ULL << AGBLKLOG) | 40ULL; // AG 1, agbno 40 -> linear 1040
        const uint64_t data1Fsbno = (1ULL << AGBLKLOG) | 41ULL; // AG 1, agbno 41 -> linear 1041

        titanxfs::XfsDinode di{};
        di.di_magic = titanxfs::CpuToBe16(titanxfs::XFS_DINODE_MAGIC);
        di.di_mode = titanxfs::CpuToBe16(titanxfs::XFS_S_IFREG | 0644);
        di.di_version = 3;
        di.di_format = titanxfs::XFS_DINODE_FMT_BTREE;
        di.di_nlink = titanxfs::CpuToBe32(1);
        di.di_size = titanxfs::CpuToBe64(2 * BLK);
        di.di_nextents = titanxfs::CpuToBe32(2);
        di.di_ino = titanxfs::CpuToBe64(btreeFileIno);

        const size_t forkSize = INO_SZ - sizeof(titanxfs::XfsDinode); // 336 bytes
        const size_t maxRootRecs = (forkSize - sizeof(titanxfs::XfsBmdrBlock)) / 16; // 20
        std::vector<uint8_t> fork(forkSize, 0);
        titanxfs::XfsBmdrBlock bmdr{};
        bmdr.bb_level = titanxfs::CpuToBe16(1);
        bmdr.bb_numrecs = titanxfs::CpuToBe16(1);
        std::memcpy(fork.data(), &bmdr, sizeof(bmdr));
        uint64_t ptrBe = titanxfs::CpuToBe64(leafFsbno);
        std::memcpy(fork.data() + sizeof(bmdr) + maxRootRecs * 8, &ptrBe, 8);
        writeInode(btreeFileIno, di, fork);

        // Write BMA3 leaf block at linear block 1030
        uint8_t* leafBlk = img.data() + (1ULL * AG_BLOCKS + 30ULL) * BLK;
        titanxfs::XfsBtreeLblockV5 lhdr{};
        lhdr.bb_magic = titanxfs::CpuToBe32(titanxfs::XFS_BMAP_CRC_MAGIC);
        lhdr.bb_level = titanxfs::CpuToBe16(0);
        lhdr.bb_numrecs = titanxfs::CpuToBe16(2);
        std::memcpy(leafBlk, &lhdr, sizeof(lhdr));

        titanxfs::XfsBmbtRec rec0{}, rec1{};
        rec0.Pack(0, data0Fsbno, 1, false);
        rec1.Pack(1, data1Fsbno, 1, true); // Unwritten!
        std::memcpy(leafBlk + sizeof(lhdr), &rec0, sizeof(rec0));
        std::memcpy(leafBlk + sizeof(lhdr) + sizeof(rec0), &rec1, sizeof(rec1));

        // Write payload for written extent (0x5A) and stale poison for unwritten extent (0xEE)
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

    // Verify 4Kn Scrub (v5 big-endian CRC over 4096B + AGF/AGI at 4096/8192 across both AGs)
    titanxfs::XfsScrubReport rep{};
    TEST_ASSERT(engine.CheckAndScrub(rep) && rep.isClean && rep.errorsDetected == 0,
                "4Kn multi-AG CheckAndScrub passed cleanly");

    // Verify FsBlockToLinear multi-AG decoding & bounds rejection
    uint64_t linear = 0;
    TEST_ASSERT(engine.FsBlockToLinear((1ULL << AGBLKLOG) | 40ULL, linear) && linear == 1040,
                "FsBlockToLinear decodes AG 1 block 40 -> linear 1040 (not 1064!)");
    TEST_ASSERT(!engine.FsBlockToLinear((1ULL << AGBLKLOG) | 1005ULL, linear),
                "FsBlockToLinear rejects agbno >= agBlocks_");
    TEST_ASSERT(!engine.FsBlockToLinear((2ULL << AGBLKLOG) | 1ULL, linear),
                "FsBlockToLinear rejects agno >= agCount_");

    // Verify InodeToOffset bounds rejection
    uint64_t badOff = 0;
    TEST_ASSERT(!engine.InodeToOffset((2ULL << (AGBLKLOG + INOPBLOG)) | 1ULL, badOff),
                "InodeToOffset rejects agno >= agCount_");

    // Verify v5 shortform dir with FTYPE + XDB3 block dir traversal to AG 1 file!
    uint64_t resolved = 0;
    TEST_ASSERT(engine.ResolvePath("/sub/ag1_btree.bin", resolved) && resolved == btreeFileIno,
                "ResolvePath traversed v5 FTYPE shortform dir -> XDB3 block dir -> AG 1 inode");

    // Verify B+tree extent traversal + multi-AG read + unwritten extent zero-fill!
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

    // Verify di_forkoff * 8 truncation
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
        badSb.sb_blocksize = titanxfs::CpuToBe32(3000); // not power of 2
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

int main() {
    std::cout << "=================================================\n";
    std::cout << "         TitanXFS Core Unit Test Battery         \n";
    std::cout << "=================================================\n";

    TestCrc32c();
    TestCompressionAndBounds();
    TestWinFspAbi();
    TestBmbtExtentPacking();
    TestXfsFormatAndMount();
    TestMultiAgFtypeBlockDirAndBtreeExtents();

    std::cout << "\n-------------------------------------------------\n";
    std::cout << " ALL UNIT TESTS COMPLETED SUCCESSFULLY (0 ERRORS)\n";
    std::cout << "-------------------------------------------------\n";
    return 0;
}
