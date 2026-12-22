/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Reads files from an ext4 image without writing to it. The layout follows
 * Linux Documentation/filesystems/ext4; the journal of a file system that was
 * not unmounted is applied in memory as fs/jbd2/recovery.c does on a mount. */
#ifndef MTK_EXT4_READ_H
#define MTK_EXT4_READ_H
#include <stdint.h>
#include "FsServer.h"

#define MTK_EXT4_ROOT 2U
#define MTK_EXT4_BLOCK 4096U
#define MTK_EXT4_REMAPS 16384U
#define MTK_EXT4_DEPTH 16U

/* Stored in the diagnostic record, four bits each. */
typedef enum {
    MtkExt4Ok = 0,
    MtkExt4IoError = 1,
    MtkExt4NoMagic = 2,
    MtkExt4Unsupported = 3, /* a feature outside the stock mke2fs.conf set */
    MtkExt4Corrupt = 4,
    MtkExt4Journal = 5,     /* unreadable or too large */
    MtkExt4NotFound = 6,
    MtkExt4Depth = 7,
    MtkExt4WriteFailed = 8, /* the copy's target */
    MtkExt4Stopped = 9,
    MtkExt4End = 10
} MTK_EXT4_STATUS;

typedef struct {
    uint64_t Block, Source;
} MTK_EXT4_REMAP;

typedef struct {
    uint32_t Mode, Flags;
    uint64_t Bytes;
    uint8_t Map[60];
} MTK_EXT4_INODE;

typedef struct {
    uint32_t Number, Length;
    bool Directory;
    char Name[256];
} MTK_EXT4_ENTRY;

typedef struct {
    void *Context;
    /* Nonzero = failed. */
    int (*Read)(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes);
    int (*Stopping)(void *Context);
    /* Internal. */
    uint64_t Blocks;
    uint32_t BlockBytes, FirstBlock, Inodes, GroupInodes, InodeBytes, DescriptorBytes, RemapCount;
    MTK_EXT4_REMAP Remap[MTK_EXT4_REMAPS];
    uint8_t Node[MTK_EXT4_BLOCK], Data[MTK_EXT4_BLOCK], Log[MTK_EXT4_BLOCK];
    MTK_EXT4_ENTRY Entry;
    struct {
        MTK_EXT4_INODE Inode;
        uint64_t Position;
        uint32_t PathLength;
    } Stack[MTK_EXT4_DEPTH];
    uint16_t Path[MDM_FS_PATH_CHARS];
} MTK_EXT4;

MTK_EXT4_STATUS MtkExt4Open(MTK_EXT4 *Fs);
MTK_EXT4_STATUS MtkExt4Inode(MTK_EXT4 *Fs, uint32_t Number, MTK_EXT4_INODE *Inode);
/* One block of a file; a hole reads as zeros. */
MTK_EXT4_STATUS MtkExt4Block(MTK_EXT4 *Fs, const MTK_EXT4_INODE *Inode, uint64_t Block, uint8_t *Data);
/* The next file or directory in Fs->Entry, MtkExt4End after the last one. */
MTK_EXT4_STATUS MtkExt4Next(MTK_EXT4 *Fs, const MTK_EXT4_INODE *Directory, uint64_t *Position);
/* Copies the tree below Folder of the root directory (NULL = the root itself)
 * to the existing directory Target of a file backend. Files counts them. */
MTK_EXT4_STATUS MtkExt4Copy(MTK_EXT4 *Fs, const char *Folder, const MDM_FS_BACKEND *Io, void *Context,
                            const uint16_t *Target, uint32_t *Files);
#endif
