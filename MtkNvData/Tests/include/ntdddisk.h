/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ntifs.h"
static const GUID GUID_DEVINTERFACE_DISK = {0x53f56307, 0xb6bf, 0x11d0,
                                            {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
#define IOCTL_DISK_GET_DRIVE_LAYOUT_EX 0x70050U
enum { PARTITION_STYLE_MBR, PARTITION_STYLE_GPT, PARTITION_STYLE_RAW };
typedef struct {
    int PartitionStyle;
    LARGE_INTEGER StartingOffset, PartitionLength;
    ULONG PartitionNumber;
    BOOLEAN RewritePartition, IsServicePartition;
    union {
        struct { GUID PartitionType, PartitionId; ULONGLONG Attributes; WCHAR Name[36]; } Gpt;
    };
} PARTITION_INFORMATION_EX;
typedef struct {
    ULONG PartitionStyle, PartitionCount;
    union {
        struct { GUID DiskId; LARGE_INTEGER StartingUsableOffset, UsableLength; ULONG MaxPartitionCount; } Gpt;
    };
    PARTITION_INFORMATION_EX PartitionEntry[1];
} DRIVE_LAYOUT_INFORMATION_EX;
