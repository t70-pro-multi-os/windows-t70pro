/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* This tablet's own records in the NVRAM partitions of the stock system, on
 * the internal UFS disk. PASSIVE_LEVEL. The disk is only read, and its handle
 * is closed before a call returns: an open one would veto a removal (MSDN
 * "Handling Device Interface Change Events").
 *
 * Seconds is how long the disk may take to appear. With 0 it has to be there
 * already, which suits a PnP callback; Driver and Cancel may then be NULL.
 * Cancel is a notification event that ends the wait and the work. */
#ifndef MTK_NV_DATA_H
#define MTK_NV_DATA_H
#include <ntddk.h>
#include <stdint.h>

/* The step that failed. The values are in recorded diagnostics. */
typedef enum {
    MtkNvStepNone,
    MtkNvStepDisk,   /* the disk that holds nvdata, protect1, protect2 and nvcfg */
    MtkNvStepMount,  /* the super block and the journal */
    MtkNvStepFind,   /* the folder or file in the partition */
    MtkNvStepClear,  /* removing what an earlier driver or a broken-off copy left */
    MtkNvStepCopy,
    MtkNvStepRename,
    MtkNvStepMark,
    MtkNvStepDone
} MTK_NV_STEP;

/* Diagnostics without any name or contents. */
typedef struct {
    UCHAR Step;      /* MTK_NV_STEP */
    UCHAR Ext4;      /* MTK_EXT4_STATUS; 2 in a finished drive: it had no folder and starts empty */
    USHORT Skipped;  /* links and devices */
    NTSTATUS Status;
    ULONG Features;  /* incompatible features of ext4 */
    ULONG Journal;   /* and of its journal, if that was not empty */
    ULONG Replayed;  /* blocks taken from the journal */
    ULONG Files, Bytes;
} MTK_NV_RECORD;

#define MTK_NV_DRIVES 5U
typedef struct {
    ULONG Disks;         /* disks seen */
    NTSTATUS DiskStatus; /* STATUS_NO_SUCH_DEVICE: none has the partitions */
    MTK_NV_RECORD Drives[MTK_NV_DRIVES]; /* Z, V, X, Y, S */
} MTK_NV_REPORT;
C_ASSERT(sizeof(MTK_NV_RECORD) == 28 && sizeof(MTK_NV_REPORT) == 148);

/* Copies what the stock file server serves to the modem (drive table of
 * ccci_mdinit, .data 0x38200) into Store:
 *   MD-Z = nvdata:/md, MD-V = nvdata:/md_cmn, MD-X = protect1:/md,
 *   MD-Y = protect2:/md, MD-S = nvcfg:/
 * A drive is copied once. Until its copy is complete, anything in MD-? is
 * replaced; afterwards the modem's own changes are kept and the disk is not
 * needed any more. A folder that the partition lacks starts empty as in stock,
 * but without nvdata:/md the import fails. No file in Store may be open. Stock
 * starts the modem only when its NVRAM is ready (ccci_mdinit check_nvram_ready
 * 0x2d5b0): start it only after STATUS_SUCCESS. */
NTSTATUS MtkNvImport(PDRIVER_OBJECT Driver, HANDLE Store, PKEVENT Cancel, ULONG Seconds, MTK_NV_REPORT *Report);

/* A record of nvdata, such as "APCFG/APRDEB/WIFI", that is Bytes long without
 * its two check bytes. Buffer is not touched on failure. */
NTSTATUS MtkNvReadRecord(PDRIVER_OBJECT Driver, PCSTR Path, PVOID Buffer, ULONG Bytes, PKEVENT Cancel, ULONG Seconds,
                         MTK_NV_RECORD *Record);

#define MTK_NV_WLAN_BYTES 2048U
#define MTK_NV_BT_BYTES 0x17f8U
#define MTK_NV_BT_ADDRESS_BYTES 6U
typedef struct {
    NTSTATUS WlanStatus, BtStatus;
    UCHAR Wlan[MTK_NV_WLAN_BYTES];
    UCHAR BtAddress[MTK_NV_BT_ADDRESS_BYTES];
} MTK_NV_RADIO_DATA;

/* Open and mount once. A successful mount reports each record's own status. */
NTSTATUS MtkNvReadRadioRecords(MTK_NV_RADIO_DATA *Data);

/* Any partition of that disk, byte by byte. */
typedef struct {
    ULONGLONG Bytes;  /* of the selected partition */
    NTSTATUS Status;  /* of the last read */
    ULONG Disks;      /* seen */
    /* Private */
    HANDLE File;
    PVOID Layout, Page;
    PKEVENT Cancel;
    ULONGLONG Start;
} MTK_NV_DISK;

/* MtkNvCloseDisk is due only after success. */
NTSTATUS MtkNvOpenDisk(MTK_NV_DISK *Disk, PDRIVER_OBJECT Driver, PKEVENT Cancel, ULONG Seconds);
void MtkNvCloseDisk(MTK_NV_DISK *Disk);
NTSTATUS MtkNvSelect(MTK_NV_DISK *Disk, PCWSTR Partition); /* STATUS_NOT_FOUND */
/* MTK_EXT4_READ and MTK_MD_IMAGE.Read; Context is the MTK_NV_DISK. */
int MtkNvRead(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes);
#endif
