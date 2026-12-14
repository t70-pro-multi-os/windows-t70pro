/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_FS_H
#define MTK_MDM_FS_H
#include <ntddk.h>
#include "FsTransport.h"

#define MDM_FS_COMPONENTS 24U
#define MDM_FS_PATH_CHARS 260U
#define MDM_FS_MAX_FILE_BYTES (16U * 1024U * 1024U)
#define MDM_FS_CHUNK_BYTES (MTK_FS_ARGS_LIMIT - 64U)

typedef struct {
    HANDLE Handle;
    uint32_t Offset;
    BOOLEAN Writable, Directory, FirstFind;
    WCHAR Pattern[MDM_FS_PATH_CHARS];
} MDM_FS_FILE;

typedef struct {
    HANDLE Root;
    MDM_FS_FILE Files[MTK_FS_MAX_HANDLES];
    DECLSPEC_ALIGN(8) uint8_t Scratch[MDM_FS_CHUNK_BYTES];
} MDM_FS_STORE;

NTSTATUS MdmFsInitialize(MDM_FS_STORE *Store, PDEVICE_OBJECT Pdo);
void MdmFsCloseFiles(MDM_FS_STORE *Store);
void MdmFsRelease(MDM_FS_STORE *Store);
int32_t MdmFsDispatch(void *Context, uint32_t Op, const MDM_FS_ARG *Args,
                       uint32_t Count, MDM_FS_RESULT *Result);
#endif
