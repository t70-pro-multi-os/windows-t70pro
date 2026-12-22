/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only ext4 for the stock NVRAM partitions, without OS calls or
 * recursion. It accepts what the stock formatter makes (fs_mgr_format.cpp runs
 * "mke2fs -t ext4 -b 4096" with Android's mke2fs.conf: has_journal, extent,
 * huge_file, dir_nlink, extra_isize, uninit_bg; no metadata_csum, 64bit or
 * inline_data) and also 64bit, flex_bg and other block sizes; any other
 * incompatible feature is refused. Every number from the disk is checked
 * against the partition before it is used, every loop is bounded. */
#ifndef MTK_EXT4_H
#define MTK_EXT4_H
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    MtkExt4Ok,
    MtkExt4End,         /* no further directory entry */
    MtkExt4NotFound,
    MtkExt4Io,          /* the read callback failed */
    MtkExt4Memory,      /* the arena is too small for this journal */
    MtkExt4Foreign,     /* no ext4 super block */
    MtkExt4Unsupported, /* a feature or layout that the stock system never makes */
    MtkExt4Corrupt,     /* a number out of bounds */
    MtkExt4Checksum
} MTK_EXT4_STATUS;

/* Reads Bytes bytes at an offset into the partition; 0 = all of them. */
typedef int MTK_EXT4_READ(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes);

enum { MtkExt4Group, MtkExt4Inode, MtkExt4Node, MtkExt4Name, MtkExt4Data, MtkExt4Slots };
#define MTK_EXT4_BLOCK_MAX 4096U
/* The slots and the replay table of a journal of 4096 blocks; the stock
 * partitions (8 to 64 MiB) have 1024. */
#define MTK_EXT4_ARENA_BYTES (MtkExt4Slots * MTK_EXT4_BLOCK_MAX + 8192U * 20U)

typedef struct {
    /* Set by the caller. The slots start at the arena, 4096 bytes each. */
    MTK_EXT4_READ *Read;
    void *Context;
    uint64_t Bytes; /* of the partition */
    void *Arena;    /* aligned like a uint32_t, or as Read wants its buffer */
    uint32_t ArenaBytes;
    /* For the caller's record, also of a file system that was refused. */
    uint32_t Incompat, RoCompat, JournalIncompat;
    uint32_t Replayed; /* blocks whose newest contents are in the journal */
    uint32_t Inodes;
    /* Private */
    uint32_t BlockBytes, Blocks, FirstBlock, GroupBytes, InodeBytes, InodesPerGroup, ReplayMask;
    uint8_t Uuid[16];
    void *Replay;
    struct {
        uint8_t *Data;
        uint32_t Block;
    } Slots[MtkExt4Slots];
} MTK_EXT4;

typedef struct {
    uint64_t Bytes;
    int32_t Accessed, Changed, Modified; /* Unix seconds */
    uint16_t Mode;
    bool Extents;    /* Map holds an extent tree, else a block map */
    uint8_t Map[60]; /* i_block */
} MTK_EXT4_FILE;

typedef struct {
    uint32_t Inode, Length;
    uint8_t Name[256]; /* zero-terminated; bytes, as Linux keeps them */
} MTK_EXT4_ENTRY;

static inline bool MtkExt4IsFolder(const MTK_EXT4_FILE *File) { return (File->Mode & 0xf000U) == 0x4000U; }
static inline bool MtkExt4IsFile(const MTK_EXT4_FILE *File) { return (File->Mode & 0xf000U) == 0x8000U; }

/* A byte of a name as NTFS takes it. The stock file server keeps the low byte
 * of each UTF-16 unit (ccci_mdinit FS_ConvWcsToCs 0x1d5e0); the characters
 * that NTFS refuses go to U+F000 upwards, where that byte stays the same. */
static inline uint16_t MtkExt4NameUnit(uint8_t Byte)
{
    switch (Byte) {
    case '"': case '*': case '/': case ':': case '<': case '>': case '?': case '\\': case '|':
        return (uint16_t)(0xf000U | Byte);
    default:
        return (uint16_t)(Byte && Byte < 0x20 ? 0xf000U | Byte : Byte);
    }
}

/* Also replays a journal that was not emptied, in the arena only. */
MTK_EXT4_STATUS MtkExt4Mount(MTK_EXT4 *Fs);
/* Of inodes other than files and folders only the mode is valid. */
MTK_EXT4_STATUS MtkExt4Open(MTK_EXT4 *Fs, uint32_t Inode, MTK_EXT4_FILE *File);
/* A path from the root, "a/b/c"; "" is the root. */
MTK_EXT4_STATUS MtkExt4Find(MTK_EXT4 *Fs, const char *Path, MTK_EXT4_FILE *File);
/* The next entry other than "." and ".."; *Position starts at 0. */
MTK_EXT4_STATUS MtkExt4Next(MTK_EXT4 *Fs, const MTK_EXT4_FILE *Folder, uint64_t *Position, MTK_EXT4_ENTRY *Entry);
/* A range inside the file; holes read as zeros. */
MTK_EXT4_STATUS MtkExt4Read(MTK_EXT4 *Fs, const MTK_EXT4_FILE *File, uint64_t Offset, void *Buffer, uint32_t Bytes);
#endif
