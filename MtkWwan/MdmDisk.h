/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only access to the tablet's modem partitions on the internal storage.
 * PASSIVE_LEVEL. */
#ifndef MTK_MDM_DISK_H
#define MTK_MDM_DISK_H
#include <ntddk.h>
#include <stdint.h>
#include "MdmFs.h"

typedef int (*MDM_DISK_STOP)(void *Context);

/* The md1drdi part of the md1img slot LK loaded, as ccci_rpcd reads it.
 * Check is LK's md1_chk tag. Free Image with ExFreePool.
 * STATUS_NO_SUCH_DEVICE: no available disk has reported that partition. */
NTSTATUS MdmDiskLoadDrdi(const uint8_t *Check, uint32_t CheckBytes, MDM_DISK_STOP Stopping,
                         void *Context, uint8_t **Image, uint32_t *Bytes);

/* A disk interface may exist before its partitions can be read. */
static inline BOOLEAN MdmDiskNotReady(NTSTATUS Status)
{
    switch (Status) {
    case STATUS_PENDING:
    case STATUS_NO_SUCH_DEVICE:
    case STATUS_DEVICE_DOES_NOT_EXIST:
    case STATUS_DEVICE_NOT_READY:
    case STATUS_DEVICE_BUSY:
    case STATUS_NO_MEDIA_IN_DEVICE:
    case STATUS_VERIFY_REQUIRED:
    case STATUS_IO_TIMEOUT:
        return TRUE;
    default:
        return FALSE;
    }
}

/* Gives the modem the NVRAM of this tablet that the stock ccci_mdinit serves
 * from nvdata, protect1, protect2 and nvcfg: copies each drive once into the
 * store. The result has four bits per drive (Z, V, X, Y, S from bit 0): 0 =
 * copied now or earlier, else MTK_EXT4_STATUS, 0xf = partition not ready. */
uint32_t MdmDiskImportNvram(MDM_FS_STORE *Store, MDM_DISK_STOP Stopping, void *Context, uint32_t *Files);
/* All that Result lacks are partitions of a disk that is not there (yet). */
static inline BOOLEAN MdmDiskMissing(uint32_t Result)
{
    for (; Result; Result >>= 4)
        if ((Result & 0xf) && (Result & 0xf) != 0xf)
            return FALSE;
    return TRUE;
}
#endif
