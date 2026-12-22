/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The file operations of the stock ccci_mdinit fsd thread (FsProtocol.h) over
 * a small file backend. Error numbers, reply argument counts and the handle
 * rules are the stock ones: the modem's NVRAM code asserts on some of them. */
#ifndef MTK_MDM_FS_SERVER_H
#define MTK_MDM_FS_SERVER_H
#include "FsTransport.h"

#define MDM_FS_PATH_CHARS 260U
#define MDM_FS_NAME_CHARS 256U
#define MDM_FS_DEPTH 24U

typedef struct {
    uint32_t Attributes; /* MTK_FS_ATTR_* */
    uint64_t Bytes;
    int64_t Modified, Accessed, Changed; /* Unix seconds */
} MDM_FS_STAT;

typedef struct {
    MDM_FS_STAT Stat;
    uint32_t Length;
    uint16_t Name[MDM_FS_NAME_CHARS];
} MDM_FS_ENTRY;

/* Paths are "MD-<drive>\a\b". Every call returns 0 or an MtkFsErr code. */
typedef struct {
    int32_t (*Open)(void *Context, const uint16_t *Path, uint32_t Flags, void **File);
    int32_t (*OpenDir)(void *Context, const uint16_t *Path, void **Directory);
    int32_t (*NextEntry)(void *Context, void *Directory, MDM_FS_ENTRY *Entry);
    int32_t (*Read)(void *Context, void *File, uint64_t Offset, void *Data, uint32_t Bytes, uint32_t *Done);
    int32_t (*Write)(void *Context, void *File, uint64_t Offset, const void *Data, uint32_t Bytes, uint32_t *Done);
    int32_t (*Size)(void *Context, void *File, uint64_t *Bytes);
    int32_t (*Flush)(void *Context, void *File);
    void (*Close)(void *Context, void *File);
    int32_t (*Stat)(void *Context, const uint16_t *Path, MDM_FS_STAT *Stat);
    int32_t (*MakeDir)(void *Context, const uint16_t *Path);
    int32_t (*Remove)(void *Context, const uint16_t *Path, bool Directory);
    int32_t (*Rename)(void *Context, const uint16_t *From, const uint16_t *To);
    int32_t (*Volume)(void *Context, uint32_t *BlockBytes, uint64_t *Blocks);
    int32_t (*UtcOffset)(void *Context); /* seconds east of UTC */
} MDM_FS_BACKEND;

typedef struct {
    void *File;
    uint64_t Offset;
    uint32_t Flags;
    bool Find;
    uint8_t Attributes, Mask;
    uint16_t Pattern[MDM_FS_NAME_CHARS];
} MDM_FS_HANDLE;

typedef struct {
    const MDM_FS_BACKEND *Io;
    void *Context;
    MDM_FS_HANDLE Handles[MTK_FS_MAX_HANDLES];
    MDM_FS_ENTRY Entry;
    uint16_t Path[MDM_FS_PATH_CHARS], Target[MDM_FS_PATH_CHARS];
    /* For the diagnostic record: the operations seen (bit = op - 0x1001), and
     * the last one that failed other than by a missing file. */
    uint64_t Operations;
    uint32_t Failures, LastOp, FailedOp;
    int32_t FailedStatus;
} MDM_FS_SERVER;

/* MDM_FS_TRANSPORT.Dispatch; Context is the MDM_FS_SERVER. */
void MdmFsServe(void *Context, uint32_t Op, const MDM_FS_ARG *Args, uint32_t Count, MDM_FS_RESULT *Result);
void MdmFsCloseAll(MDM_FS_SERVER *Server);
/* Leaves the folder Path of the backend empty. No file in it may be open. */
int32_t MdmFsClear(MDM_FS_SERVER *Server, const uint16_t *Path);
#endif
