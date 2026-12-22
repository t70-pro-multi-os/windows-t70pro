/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_FS_H
#define MTK_MDM_FS_H
#include <ntddk.h>
#include "FsServer.h"

/* The modem's files live below the device's DriverData directory, one folder
 * for each drive letter. */
typedef struct {
    HANDLE Root;
    MDM_FS_SERVER Server;
    DECLSPEC_ALIGN(8) UCHAR Found[64 + MDM_FS_NAME_CHARS * sizeof(WCHAR)]; /* FILE_DIRECTORY_INFORMATION */
} MDM_FS_STORE;

NTSTATUS MdmFsInitialize(MDM_FS_STORE *Store, PDEVICE_OBJECT Pdo);
void MdmFsRelease(MDM_FS_STORE *Store);
#endif
