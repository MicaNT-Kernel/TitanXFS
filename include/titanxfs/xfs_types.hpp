#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <bit>

namespace titanxfs {

// ============================================================================
// Big-Endian Endianness Conversion Helpers (XFS is big-endian on disk)
// ============================================================================
inline uint16_t Be16ToCpu(uint16_t val) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        return std::byteswap(val);
    }
    return val;
}

inline uint32_t Be32ToCpu(uint32_t val) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        return std::byteswap(val);
    }
    return val;
}

inline uint64_t Be64ToCpu(uint64_t val) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        return std::byteswap(val);
    }
    return val;
}

inline uint16_t CpuToBe16(uint16_t val) noexcept { return Be16ToCpu(val); }
inline uint32_t CpuToBe32(uint32_t val) noexcept { return Be32ToCpu(val); }
inline uint64_t CpuToBe64(uint64_t val) noexcept { return Be64ToCpu(val); }

inline uint32_t Le32ToCpu(uint32_t val) noexcept {
    if constexpr (std::endian::native == std::endian::big) {
        return std::byteswap(val);
    }
    return val;
}
inline uint32_t CpuToLe32(uint32_t val) noexcept { return Le32ToCpu(val); }

// ============================================================================
// Core Constants and Magic Numbers
// ============================================================================
constexpr uint32_t XFS_SB_MAGIC          = 0x58465342U; // "XFSB"
constexpr uint32_t XFS_AGF_MAGIC         = 0x58414746U; // "XAGF"
constexpr uint32_t XFS_AGI_MAGIC         = 0x58414749U; // "XAGI"
constexpr uint32_t XFS_AGFL_MAGIC        = 0x5841474CU; // "XAGL"
constexpr uint16_t XFS_DINODE_MAGIC      = 0x494EU;     // "IN"
constexpr uint32_t XFS_DIR2_BLOCK_MAGIC  = 0x58443242U; // "XD2B"
constexpr uint32_t XFS_DIR2_DATA_MAGIC   = 0x58443244U; // "XD2D"
constexpr uint32_t XFS_DIR3_BLOCK_MAGIC  = 0x58444233U; // "XDB3"
constexpr uint32_t XFS_DIR3_DATA_MAGIC   = 0x58444433U; // "XDD3"
constexpr uint32_t XFS_BMAP_MAGIC        = 0x424D4150U; // "BMAP" (v4 B+tree block)
constexpr uint32_t XFS_BMAP_CRC_MAGIC    = 0x424D4133U; // "BMA3" (v5 B+tree block)
constexpr uint32_t XFS_ABTB_CRC_MAGIC    = 0x41423342U; // "AB3B" (v5 Free-Space BNO B+tree)
constexpr uint32_t XFS_ABTC_CRC_MAGIC    = 0x41423343U; // "AB3C" (v5 Free-Space CNT B+tree)
constexpr uint32_t XFS_IBT_CRC_MAGIC     = 0x49414233U; // "IAB3" (v5 Inode Alloc B+tree)
constexpr uint32_t XFS_FIBT_CRC_MAGIC    = 0x46494233U; // "FIB3" (v5 Free Inode B+tree)
constexpr uint16_t XFS_DIR3_LEAF1_MAGIC  = 0x3DF1U;     // v5 Single-leaf directory block
constexpr uint16_t XFS_DIR3_LEAFN_MAGIC  = 0x3DF2U;     // v5 Node-leaf directory block
constexpr uint16_t XFS_DA3_NODE_MAGIC    = 0x3EBEU;     // v5 Directory/Attr interior hash node
constexpr uint32_t XFS_DIR3_FREE_MAGIC   = 0x58444633U; // "XDF3" (v5 Node-dir freeindex block)
constexpr uint16_t XFS_DIR2_DATA_FREE_TAG = 0xFFFFU;
constexpr uint32_t XFS_NULLAGBLOCK       = 0xFFFFFFFFU;
constexpr uint32_t XFS_NULLAGINO         = 0xFFFFFFFFU;
constexpr uint64_t XFS_NULLFSBLOCK       = 0xFFFFFFFFFFFFFFFFULL;

// Superblock Feature Flags
constexpr uint32_t XFS_SB_VERSION2_FTYPE        = 0x00000200U;
constexpr uint32_t XFS_SB_FEAT_INCOMPAT_FTYPE   = 0x00000001U;
constexpr uint32_t XFS_SB_FEAT_INCOMPAT_SPINODES= 0x00000002U;
constexpr uint32_t XFS_SB_FEAT_INCOMPAT_META_UUID = 0x00000004U;
constexpr uint32_t XFS_SB_FEAT_INCOMPAT_BIGTIME = 0x00000008U;
constexpr uint32_t XFS_SB_FEAT_INCOMPAT_NEEDSREPAIR = 0x00000010U;
constexpr uint32_t XFS_SB_FEAT_INCOMPAT_NREXT64 = 0x00000020U;

// Inode di_flags2 bits (v3 dinode)
constexpr uint64_t XFS_DIFLAG2_BIGTIME = (1ULL << 3);
constexpr uint64_t XFS_DIFLAG2_NREXT64 = (1ULL << 4);

// Directory file types (XFS_DIR3_FT_*)
constexpr uint8_t XFS_DIR3_FT_UNKNOWN  = 0;
constexpr uint8_t XFS_DIR3_FT_REG_FILE = 1;
constexpr uint8_t XFS_DIR3_FT_DIR      = 2;
constexpr uint8_t XFS_DIR3_FT_CHRDEV   = 3;
constexpr uint8_t XFS_DIR3_FT_BLKDEV   = 4;
constexpr uint8_t XFS_DIR3_FT_FIFO     = 5;
constexpr uint8_t XFS_DIR3_FT_SOCK     = 6;
constexpr uint8_t XFS_DIR3_FT_SYMLINK  = 7;

// Inode formats (di_format)
constexpr uint8_t XFS_DINODE_FMT_DEV     = 0;
constexpr uint8_t XFS_DINODE_FMT_LOCAL   = 1; // Immediate data / Shortform dir
constexpr uint8_t XFS_DINODE_FMT_EXTENTS = 2; // Extent list
constexpr uint8_t XFS_DINODE_FMT_BTREE   = 3; // B+ tree root

// Inode file modes (POSIX octal)
constexpr uint16_t XFS_S_IFMT   = 0170000;
constexpr uint16_t XFS_S_IFREG  = 0100000;
constexpr uint16_t XFS_S_IFDIR  = 0040000;
constexpr uint16_t XFS_S_IFLNK  = 0120000;
constexpr uint16_t XFS_S_IFCHR  = 0020000;
constexpr uint16_t XFS_S_IFBLK  = 0060000;
constexpr uint16_t XFS_S_IFIFO  = 0010000;
constexpr uint16_t XFS_S_IFSOCK = 0140000;

#pragma pack(push, 1)

// ============================================================================
// XFS Superblock (xfs_sb_t) - Stored in Big-Endian at offset 0 of each AG
// ============================================================================
struct XfsSuperBlock {
    uint32_t sb_magicnum;           // 0x00: 0x58465342 ("XFSB")
    uint32_t sb_blocksize;          // 0x04: Block size in bytes (e.g. 4096)
    uint64_t sb_dblocks;            // 0x08: Total data blocks
    uint64_t sb_rblocks;            // 0x10: Realtime data blocks
    uint64_t sb_rextents;           // 0x18: Realtime extents
    uint8_t  sb_uuid[16];           // 0x20: Filesystem UUID
    uint64_t sb_logstart;           // 0x30: Start block of log
    uint64_t sb_rootino;            // 0x38: Root directory inode number
    uint64_t sb_rbmino;             // 0x40: Realtime bitmap inode
    uint64_t sb_rsumino;            // 0x48: Realtime summary inode
    uint32_t sb_rextsize;           // 0x50: Realtime extent size
    uint32_t sb_agblocks;           // 0x54: Size of an AG in blocks
    uint32_t sb_agcount;            // 0x58: Number of AGs
    uint32_t sb_rbmblocks;          // 0x5C: Realtime bitmap blocks
    uint32_t sb_logblocks;          // 0x60: Log size in blocks
    uint16_t sb_versionnum;         // 0x64: Version / flags
    uint16_t sb_sectsize;           // 0x66: Volume sector size
    uint16_t sb_inodesize;          // 0x68: Inode size in bytes (256 or 512)
    uint16_t sb_inopblock;          // 0x6A: Inodes per block
    char     sb_fname[12];          // 0x6C: Filesystem name / label
    uint8_t  sb_blocklog;           // 0x78: log2(sb_blocksize)
    uint8_t  sb_sectlog;            // 0x79: log2(sb_sectsize)
    uint8_t  sb_inodelog;           // 0x7A: log2(sb_inodesize)
    uint8_t  sb_inopblog;           // 0x7B: log2(sb_inopblock)
    uint8_t  sb_agblklog;           // 0x7C: log2(sb_agblocks)
    uint8_t  sb_rextslog;           // 0x7D: log2(sb_rextents)
    uint8_t  sb_inprogress;         // 0x7E: mkfs in progress flag
    uint8_t  sb_imax_pct;           // 0x7F: Max % of space for inodes
    uint64_t sb_icount;             // 0x80: Total allocated inodes
    uint64_t sb_ifree;              // 0x88: Free inodes count
    uint64_t sb_fdblocks;           // 0x90: Free data blocks count
    uint64_t sb_frextents;          // 0x98: Free realtime extents
    uint64_t sb_uquotino;           // 0xA0: User quota inode
    uint64_t sb_gquotino;           // 0xA8: Group quota inode
    uint16_t sb_qflags;             // 0xB0: Quota flags
    uint8_t  sb_flags;              // 0xB2: Misc flags
    uint8_t  sb_shared_vn;          // 0xB3: Shared version number
    uint32_t sb_inoalignmt;         // 0xB4: Inode chunk alignment
    uint32_t sb_unit;               // 0xB8: Stripe or chunk unit
    uint32_t sb_width;              // 0xBC: Stripe width
    uint8_t  sb_dirblklog;          // 0xC0: Directory block log2
    uint8_t  sb_logsectlog;         // 0xC1: Log sector log2
    uint16_t sb_logsectsize;        // 0xC2: Log sector size
    uint32_t sb_logsunit;           // 0xC4: Log stripe unit
    uint32_t sb_features2;          // 0xC8: Additional features
    uint32_t sb_bad_features2;      // 0xCC: Mask of bad features

    // XFS v5 fields (versionnum has XFS_SB_VERSION_5)
    uint32_t sb_features_compat;    // 0xD0: Read/write compat features
    uint32_t sb_features_ro_compat; // 0xD4: Read-only compat features
    uint32_t sb_features_incompat;  // 0xD8: Read/write incompat features
    uint32_t sb_features_log_incompat;//0xDC: Log incompat features
    uint32_t sb_crc;                // 0xE0: CRC32C checksum of superblock (Little-Endian __le32)
    uint32_t sb_spino_align;        // 0xE4: Sparse inode alignment
    uint64_t sb_pquotino;           // 0xE8: Project quota inode
    uint64_t sb_lsn;                // 0xF0: Log sequence number
    uint8_t  sb_meta_uuid[16];      // 0xF8: Metadata UUID
};
static_assert(sizeof(XfsSuperBlock) == 0x108, "XfsSuperBlock core header size check");

// ============================================================================
// Allocation Group Free Space Block (xfs_agf_t) - Sector 1 of each AG
// ============================================================================
struct XfsAgf {
    uint32_t agf_magicnum;          // 0x00: 0x58414746 ("XAGF")
    uint32_t agf_versionnum;        // 0x04: Version number (1)
    uint32_t agf_seqno;             // 0x08: AG sequence number
    uint32_t agf_length;            // 0x0C: AG size in blocks
    uint32_t agf_roots[3];          // 0x10: Btree roots: [0] bno, [1] cnt, [2] rmap
    uint32_t agf_levels[3];         // 0x1C: Btree levels: [0] bno, [1] cnt, [2] rmap
    uint32_t agf_flfirst;           // 0x28: First free list block
    uint32_t agf_fllast;            // 0x2C: Last free list block
    uint32_t agf_flcount;           // 0x30: Free list count
    uint32_t agf_freeblks;          // 0x34: Free data blocks in AG
    uint32_t agf_longest;           // 0x38: Longest free extent
    uint32_t agf_btreeblks;         // 0x3C: Non-root blocks used by free space btrees
    uint8_t  agf_uuid[16];          // 0x40: Filesystem UUID (v5)
    uint32_t agf_rmap_blocks;       // 0x50: RMAP btree block count (v5)
    uint32_t agf_refcount_root;     // 0x54: Refcount btree root (v5)
    uint32_t agf_refcount_level;    // 0x58: Refcount btree level (v5)
    uint32_t agf_refcount_blocks;   // 0x5C: Refcount btree block count (v5)
    uint64_t agf_spare64[14];       // 0x60..0xCF: Reserved spare (112 bytes)
    uint64_t agf_lsn;               // 0xD0: LSN (v5)
    uint32_t agf_crc;               // 0xD8: Little-Endian CRC32C (v5)
    uint32_t agf_spare2;            // 0xDC: Padding
};
static_assert(offsetof(XfsAgf, agf_crc) == 0xD8, "XfsAgf agf_crc offset check");
static_assert(sizeof(XfsAgf) == 0xE0, "XfsAgf size check");

// ============================================================================
// Allocation Group Inode Block (xfs_agi_t) - Sector 2 of each AG
// ============================================================================
struct XfsAgi {
    uint32_t agi_magicnum;          // 0x58414749 ("XAGI")
    uint32_t agi_versionnum;        // Version (1)
    uint32_t agi_seqno;             // AG sequence number
    uint32_t agi_length;            // AG size in blocks
    uint32_t agi_count;             // Total allocated inodes in AG
    uint32_t agi_root;              // Inode btree root block
    uint32_t agi_level;             // Inode btree level
    uint32_t agi_freecount;         // Free inodes in AG
    uint32_t agi_newino;            // Most recently allocated inode
    uint32_t agi_dirino;            // Inode used for directory
    uint32_t agi_unlinked[64];      // Unlinked inode hash table
    uint8_t  agi_uuid[16];          // Filesystem UUID (v5)
    uint32_t agi_crc;               // CRC32C (v5)
    uint32_t agi_pad32;             // Padding
    uint64_t agi_lsn;               // LSN (v5)
    uint32_t agi_free_root;         // Free inode btree root (v5)
    uint32_t agi_free_level;        // Free inode btree level (v5)
};
static_assert(offsetof(XfsAgi, agi_crc) == 0x138, "XfsAgi agi_crc offset check");
static_assert(sizeof(XfsAgi) == 0x150, "XfsAgi size check");

// ============================================================================
// Allocation Group Free List Header (xfs_agfl_t) - Sector 3 of each AG (v5)
// ============================================================================
struct XfsAgfl {
    uint32_t agfl_magicnum;         // 0x5841474C ("XAGL")
    uint32_t agfl_seqno;            // AG sequence number
    uint8_t  agfl_uuid[16];         // Filesystem UUID (v5)
    uint64_t agfl_lsn;              // LSN (v5)
    uint32_t agfl_crc;              // CRC32C (v5)
};
static_assert(offsetof(XfsAgfl, agfl_crc) == 0x20, "XfsAgfl agfl_crc offset check");
static_assert(sizeof(XfsAgfl) == 0x24, "XfsAgfl size check");

// ============================================================================
// On-Disk Inode (xfs_dinode_t) - Stored in Big-Endian (256 or 512 bytes)
// ============================================================================
struct XfsDinode {
    uint16_t di_magic;              // 0x00: 0x494E ("IN")
    uint16_t di_mode;               // 0x02: File mode (POSIX)
    uint8_t  di_version;            // 0x04: Version (1, 2, or 3 for v5)
    uint8_t  di_format;             // 0x05: Format (LOCAL=1, EXTENTS=2, BTREE=3)
    uint16_t di_onlink;             // 0x06: Old link count
    uint32_t di_uid;                // 0x08: User ID
    uint32_t di_gid;                // 0x0C: Group ID
    uint32_t di_nlink;              // 0x10: Link count
    uint16_t di_projid_lo;          // 0x14: Project ID (low)
    uint16_t di_projid_hi;          // 0x16: Project ID (high)
    uint8_t  di_pad[6];             // 0x18: Padding
    uint16_t di_flushiter;          // 0x1E: Flush iteration
    uint32_t di_atime_sec;          // 0x20: Access time sec
    uint32_t di_atime_nsec;         // 0x24: Access time nsec
    uint32_t di_mtime_sec;          // 0x28: Modify time sec
    uint32_t di_mtime_nsec;         // 0x2C: Modify time nsec
    uint32_t di_ctime_sec;          // 0x30: Change time sec
    uint32_t di_ctime_nsec;         // 0x34: Change time nsec
    uint64_t di_size;               // 0x38: File size in bytes
    uint64_t di_nblocks;            // 0x40: Blocks allocated
    uint32_t di_extsize;            // 0x48: Extent size
    uint32_t di_nextents;           // 0x4C: Number of data extents
    uint16_t di_anextents;          // 0x50: Number of attr extents
    uint8_t  di_forkoff;            // 0x52: Attr fork offset (in 8-byte units)
    int8_t   di_aformat;            // 0x53: Attr format
    uint32_t di_dmevmask;           // 0x54: DMIG event mask
    uint16_t di_dmstate;            // 0x58: DMIG state
    uint16_t di_flags;              // 0x5A: Inode flags
    uint32_t di_gen;                // 0x5C: Generation count

    // Version 3 (v5 filesystems) fields
    uint32_t di_next_unlinked;      // 0x60: Next unlinked
    uint32_t di_crc;                // 0x64: CRC32C of inode
    uint64_t di_changecount;        // 0x68: Change count
    uint64_t di_lsn;                // 0x70: LSN
    uint64_t di_flags2;             // 0x78: Additional flags
    uint32_t di_cowextsize;         // 0x80: CoW extent size
    uint8_t  di_pad2[12];           // 0x84: Padding
    uint32_t di_crtime_sec;         // 0x90: Creation time sec
    uint32_t di_crtime_nsec;        // 0x94: Creation time nsec
    uint64_t di_ino;                // 0x98: Inode number
    uint8_t  di_uuid[16];           // 0xA0: Filesystem UUID
    // Data fork starts at offset 0xB0 (176 bytes) for v3 dinode
    // or offset 0x64 (100 bytes) for v1/v2 dinode!
};
static_assert(sizeof(XfsDinode) == 0xB0, "XfsDinode v3 header size check");

// ============================================================================
// B-Tree Extent Record (xfs_bmbt_rec_t) - 128-bit packed extent descriptor
// ============================================================================
struct XfsBmbtRec {
    uint64_t l0; // Big-endian upper 64 bits
    uint64_t l1; // Big-endian lower 64 bits

    void Unpack(uint64_t& outStartoff, uint64_t& outStartblock, uint64_t& outBlockcount, bool& outUnwritten) const noexcept {
        uint64_t hi = Be64ToCpu(l0);
        uint64_t lo = Be64ToCpu(l1);
        // Bit 127: flag (1 = unwritten/preallocated extent, must zero-fill)
        outUnwritten = ((hi >> 63) & 1ULL) != 0;
        // Bits 126..73 (54 bits): startoff (logical block offset)
        outStartoff = (hi >> 9) & 0x003FFFFFFFFFFFFFULL;
        // Bits 72..21 (52 bits): startblock (xfs_fsblock_t)
        outStartblock = ((hi & 0x1FFULL) << 43) | (lo >> 21);
        // Bits 20..0 (21 bits): blockcount
        outBlockcount = lo & 0x1FFFFFULL;
    }

    void Unpack(uint64_t& outStartoff, uint64_t& outStartblock, uint64_t& outBlockcount) const noexcept {
        bool unwritten = false;
        Unpack(outStartoff, outStartblock, outBlockcount, unwritten);
    }

    void Pack(uint64_t startoff, uint64_t startblock, uint64_t blockcount, bool unwritten = false) noexcept {
        uint64_t hi = (unwritten ? (1ULL << 63) : 0ULL) |
                      ((startoff & 0x003FFFFFFFFFFFFFULL) << 9) |
                      ((startblock >> 43) & 0x1FFULL);
        uint64_t lo = ((startblock & 0x0007FFFFFFFFFFFFULL) << 21) | (blockcount & 0x1FFFFFULL);
        l0 = CpuToBe64(hi);
        l1 = CpuToBe64(lo);
    }
};
static_assert(sizeof(XfsBmbtRec) == 16, "XfsBmbtRec must be 16 bytes");

// B+tree root header in inode data fork (xfs_bmdr_block_t)
struct XfsBmdrBlock {
    uint16_t bb_level;   // Big-Endian (> 0)
    uint16_t bb_numrecs; // Big-Endian
};
static_assert(sizeof(XfsBmdrBlock) == 4, "XfsBmdrBlock must be 4 bytes");

// Long-format B+tree block headers (v4 = 24 bytes, v5 = 72 bytes)
struct XfsBtreeLblockV4 {
    uint32_t bb_magic;    // "BMAP"
    uint16_t bb_level;
    uint16_t bb_numrecs;
    uint64_t bb_leftsib;
    uint64_t bb_rightsib;
};
static_assert(sizeof(XfsBtreeLblockV4) == 24, "XfsBtreeLblockV4 must be 24 bytes");

struct XfsBtreeLblockV5 {
    uint32_t bb_magic;    // "BMA3"
    uint16_t bb_level;
    uint16_t bb_numrecs;
    uint64_t bb_leftsib;
    uint64_t bb_rightsib;
    uint64_t bb_blkno;
    uint64_t bb_lsn;
    uint8_t  bb_uuid[16];
    uint64_t bb_owner;
    uint32_t bb_crc;
    uint32_t bb_pad;
};
static_assert(sizeof(XfsBtreeLblockV5) == 72, "XfsBtreeLblockV5 must be 72 bytes");
static_assert(offsetof(XfsBtreeLblockV5, bb_crc) == 64, "XfsBtreeLblockV5 bb_crc offset check");

// Short-format AG-local B+tree block header (v5 = 56 bytes: AB3B, AB3C, IAB3, FIB3)
struct XfsBtreeSblockV5 {
    uint32_t bb_magic;    // 0x00: "AB3B", "AB3C", "IAB3", "FIB3"
    uint16_t bb_level;    // 0x04: 0 = leaf, >0 = internal node
    uint16_t bb_numrecs;  // 0x06: number of records
    uint32_t bb_leftsib;  // 0x08: AG-relative left sibling or XFS_NULLAGBLOCK
    uint32_t bb_rightsib; // 0x0C: AG-relative right sibling or XFS_NULLAGBLOCK
    uint64_t bb_blkno;    // 0x10: block number in 512-byte daddr units
    uint64_t bb_lsn;      // 0x18: LSN
    uint8_t  bb_uuid[16]; // 0x20: filesystem UUID
    uint32_t bb_owner;    // 0x30: owning AG number (agno)
    uint32_t bb_crc;      // 0x34: Big-Endian CRC32C over entire block
};
static_assert(sizeof(XfsBtreeSblockV5) == 56, "XfsBtreeSblockV5 must be 56 bytes");
static_assert(offsetof(XfsBtreeSblockV5, bb_crc) == 52, "XfsBtreeSblockV5 bb_crc offset check");

// Free-space B+tree record (xfs_alloc_rec_t) - 8 bytes (Big-Endian)
struct XfsAllocRec {
    uint32_t ar_startblock; // AG-relative start block
    uint32_t ar_blockcount; // Contiguous free block count
};
static_assert(sizeof(XfsAllocRec) == 8, "XfsAllocRec must be 8 bytes");

// Inode allocation B+tree record (xfs_inobt_rec_t) - 16 bytes (Big-Endian)
struct XfsInobtRec {
    uint32_t ir_startino;   // AG-relative starting inode of 64-inode chunk
    uint32_t ir_freecount;  // Free inodes in this chunk (0..64)
    uint64_t ir_free;       // 64-bit free mask: bit i == 1 means inode (startino + i) is free
};
static_assert(sizeof(XfsInobtRec) == 16, "XfsInobtRec must be 16 bytes");

// XFS v5 Directory v3 Common Block Header (48 bytes)
struct XfsDir3BlkHdr {
    uint32_t magic;         // 0x00: "XDB3" or "XDD3"
    uint32_t crc;           // 0x04: Big-Endian CRC32C over entire directory block
    uint64_t blkno;         // 0x08: disk block number in 512-byte daddr units
    uint64_t lsn;           // 0x10: LSN
    uint8_t  uuid[16];      // 0x18: filesystem UUID
    uint64_t owner;         // 0x28: directory inode number
};
static_assert(sizeof(XfsDir3BlkHdr) == 48, "XfsDir3BlkHdr must be 48 bytes");
static_assert(offsetof(XfsDir3BlkHdr, crc) == 4, "XfsDir3BlkHdr crc offset check");

struct XfsDir2DataFree {
    uint16_t offset;        // Big-Endian offset of free slot
    uint16_t length;        // Big-Endian length of free slot
};
static_assert(sizeof(XfsDir2DataFree) == 4, "XfsDir2DataFree must be 4 bytes");

// XFS v5 Directory v3 Data/Block Header (64 bytes)
struct XfsDir3DataHdr {
    XfsDir3BlkHdr   hdr;         // 0x00..0x2F (48 bytes)
    XfsDir2DataFree best_free[3];// 0x30..0x3B (12 bytes)
    uint32_t        pad;         // 0x3C..0x3F (4 bytes)
};
static_assert(sizeof(XfsDir3DataHdr) == 64, "XfsDir3DataHdr must be 64 bytes");

// Directory Leaf Hash Entry (xfs_dir2_leaf_entry_t) - 8 bytes (Big-Endian)
struct XfsDir2LeafEntry {
    uint32_t hashval;       // Hash of entry name
    uint32_t address;       // Data block byte offset / 8
};
static_assert(sizeof(XfsDir2LeafEntry) == 8, "XfsDir2LeafEntry must be 8 bytes");

// XFS v5 DA3 Block Info Header (56 bytes) - used by XFS_DIR3_LEAF1 / LEAFN
struct XfsDa3BlkInfo {
    uint32_t forw;          // 0x00: forward sibling logical block
    uint32_t back;          // 0x04: backward sibling logical block
    uint16_t magic;         // 0x08: 0x3DF1 (LEAF1) or 0x3DF2 (LEAFN)
    uint16_t pad;           // 0x0A
    uint32_t crc;           // 0x0C: Big-Endian CRC32C over entire leaf block
    uint64_t blkno;         // 0x10: disk block number in 512-byte daddr units
    uint64_t lsn;           // 0x18: LSN
    uint8_t  uuid[16];      // 0x20: filesystem UUID
    uint64_t owner;         // 0x30: directory inode number
};
static_assert(sizeof(XfsDa3BlkInfo) == 56, "XfsDa3BlkInfo must be 56 bytes");
static_assert(offsetof(XfsDa3BlkInfo, crc) == 12, "XfsDa3BlkInfo crc offset check");

// XFS v5 Leaf Directory Header (64 bytes)
struct XfsDir3LeafHdr {
    XfsDa3BlkInfo info;     // 0x00..0x37 (56 bytes)
    uint16_t      count;    // 0x38: number of leaf entries
    uint16_t      stale;    // 0x3A: number of stale entries
    uint32_t      pad;      // 0x3C: padding
};
static_assert(sizeof(XfsDir3LeafHdr) == 64, "XfsDir3LeafHdr must be 64 bytes");

// Leaf directory tail (xfs_dir2_leaf_tail_t) at end of XFS_DIR3_LEAF1 block
struct XfsDir2LeafTail {
    uint32_t bestcount;     // Big-Endian count of data blocks in bests[]
};
static_assert(sizeof(XfsDir2LeafTail) == 4, "XfsDir2LeafTail must be 4 bytes");

// Block directory tail (xfs_dir2_block_tail_t) at end of XD2B / XDB3 block
struct XfsDir2BlockTail {
    uint32_t count; // Big-Endian leaf entry count
    uint32_t stale; // Big-Endian stale count
};
static_assert(sizeof(XfsDir2BlockTail) == 8, "XfsDir2BlockTail must be 8 bytes");

// ============================================================================
// Shortform Directory Header (xfs_dir2_sf_hdr_t)
// ============================================================================
struct XfsDir2SfHdr {
    uint8_t count;          // Count of entries
    uint8_t i8count;        // Count of 8-byte inode numbers (0 for 4-byte ino)
    uint8_t parent[4];      // Parent inode number (4 bytes when i8count==0)
};

// Shortform Directory Entry
struct XfsDir2SfEntry {
    uint8_t namelen;
    uint8_t offset[2];      // 2-byte tag offset
    // name follows: char name[namelen]
    // optional 1-byte ftype if XFS_SB_FEAT_INCOMPAT_FTYPE / XFS_SB_VERSION2_FTYPE
    // followed by: uint8_t inumber[4 or 8]
};

#pragma pack(pop)

// Helpers for v3 NREXT64 extent counts and BIGTIME timestamps
inline uint64_t GetDinodeNextents(const XfsDinode& di) noexcept {
    if (di.di_version >= 3 && (Be64ToCpu(di.di_flags2) & XFS_DIFLAG2_NREXT64) != 0) {
        uint8_t buf[8]{};
        std::memcpy(buf, di.di_pad, 6);
        std::memcpy(buf + 6, &di.di_flushiter, 2);
        uint64_t bigNextents = 0;
        std::memcpy(&bigNextents, buf, 8);
        return Be64ToCpu(bigNextents);
    }
    return Be32ToCpu(di.di_nextents);
}

inline void SetDinodeNextents(XfsDinode& di, uint64_t count) noexcept {
    if (di.di_version >= 3 && (Be64ToCpu(di.di_flags2) & XFS_DIFLAG2_NREXT64) != 0) {
        const uint64_t bigBe = CpuToBe64(count);
        uint8_t buf[8]{};
        std::memcpy(buf, &bigBe, 8);
        std::memcpy(di.di_pad, buf, 6);
        std::memcpy(&di.di_flushiter, buf + 6, 2);
        di.di_nextents = 0;
    } else {
        di.di_nextents = CpuToBe32(static_cast<uint32_t>(count));
    }
}

inline uint32_t DecodeDinodeTimestampSec(uint32_t secBe, uint32_t nsecBe, bool bigtime) noexcept {
    if (!bigtime) return Be32ToCpu(secBe);
    const uint64_t rawNs = (static_cast<uint64_t>(Be32ToCpu(secBe)) << 32) |
                           static_cast<uint64_t>(Be32ToCpu(nsecBe));
    const uint64_t bigtimeSec = rawNs / 1000000000ULL;
    constexpr uint64_t BIGTIME_EPOCH_OFFSET = 2147483648ULL;
    if (bigtimeSec <= BIGTIME_EPOCH_OFFSET) return 0U;
    return static_cast<uint32_t>(bigtimeSec - BIGTIME_EPOCH_OFFSET);
}

// Standard XFS Directory Name Hash (xfs_da_hashname clean-room implementation)
inline uint32_t XfsDaHashName(std::string_view name) noexcept {
    uint32_t hash = 0;
    size_t i = 0;
    const size_t n = name.size();
    while (i + 4 <= n) {
        const uint32_t w = (static_cast<uint32_t>(static_cast<uint8_t>(name[i])) << 21) ^
                           (static_cast<uint32_t>(static_cast<uint8_t>(name[i + 1])) << 14) ^
                           (static_cast<uint32_t>(static_cast<uint8_t>(name[i + 2])) << 7) ^
                           static_cast<uint32_t>(static_cast<uint8_t>(name[i + 3]));
        hash = w ^ std::rotl(hash, 7);
        i += 4;
    }
    while (i < n) {
        hash = static_cast<uint32_t>(static_cast<uint8_t>(name[i])) ^ std::rotl(hash, 7);
        ++i;
    }
    return hash;
}

struct XfsExtentInfo {
    uint64_t logicalBlock{0};
    uint64_t physicalBlock{0}; // Decoded linear block number
    uint64_t blockCount{0};
    bool     unwritten{false};
};

struct XfsDirEntryInfo {
    uint64_t inodeNumber{0};
    std::string name;
    uint8_t fileType{0};
};

struct XfsStat {
    uint64_t inodeNumber{0};
    uint16_t mode{0};
    uint32_t nlink{0};
    uint32_t uid{0};
    uint32_t gid{0};
    uint64_t size{0};
    uint64_t nblocks{0};
    uint32_t nextents{0};
    uint8_t  format{0};
    uint32_t atimeSec{0};
    uint32_t mtimeSec{0};
    uint32_t ctimeSec{0};
    uint32_t crtimeSec{0};

    [[nodiscard]] bool isDirectory() const noexcept { return (mode & XFS_S_IFMT) == XFS_S_IFDIR; }
    [[nodiscard]] bool isRegularFile() const noexcept { return (mode & XFS_S_IFMT) == XFS_S_IFREG; }
};

struct XfsScrubReport {
    bool isClean{true};
    uint64_t totalBlocks{0};
    uint64_t freeBlocks{0};
    uint64_t totalInodes{0};
    uint64_t freeInodes{0};
    uint64_t scannedBlocks{0};
    uint64_t scannedInodes{0};
    uint32_t errorsDetected{0};
    uint32_t superblockErrors{0};
    uint32_t agfErrors{0};
    uint32_t agiErrors{0};
    uint32_t agflErrors{0};
    uint32_t btreeErrors{0};
    uint32_t inodeErrors{0};
    uint32_t dirErrors{0};
    uint32_t repairedCount{0};
    bool     recoveredPrimarySuperblock{false};
    std::string volumeLabel;
    std::vector<std::string> messages;
};

} // namespace titanxfs
