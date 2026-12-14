/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HUB_TEST_SPB_H
#define HUB_TEST_SPB_H
#include <wdm.h>
#define IOCTL_SPB_EXECUTE_SEQUENCE 0x009b0014u
typedef enum { SpbTransferDirectionNone, SpbTransferDirectionFromDevice, SpbTransferDirectionToDevice } SPB_TRANSFER_DIRECTION;
typedef struct {
    SPB_TRANSFER_DIRECTION Direction;
    ULONG DelayInUs;
    struct { int Format; struct { PVOID Buffer; ULONG BufferCb; } Simple; } Buffer;
} SPB_TRANSFER_LIST_ENTRY;
/* The WDK declares Transfers[1] followed by MoreEntries[N - 1]; a flexible
 * array keeps the same layout without tripping the bounds sanitizer. */
typedef struct {
    ULONG Size, Reserved, TransferCount, Pad;
    SPB_TRANSFER_LIST_ENTRY Transfers[];
} SPB_TRANSFER_LIST;
#define SPB_TRANSFER_LIST_AND_ENTRIES(N) \
    struct { SPB_TRANSFER_LIST List; SPB_TRANSFER_LIST_ENTRY MoreEntries[(N)]; }
#define SPB_TRANSFER_LIST_INIT(L, N) \
    do { memset((L), 0, sizeof(*(L))); (L)->Size = sizeof(SPB_TRANSFER_LIST); (L)->TransferCount = (N); } while (0)
static inline SPB_TRANSFER_LIST_ENTRY SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SPB_TRANSFER_DIRECTION Direction,
                                                                        ULONG Delay, PVOID Buffer, ULONG Bytes)
{
    SPB_TRANSFER_LIST_ENTRY E;
    memset(&E, 0, sizeof(E));
    E.Direction = Direction; E.DelayInUs = Delay; E.Buffer.Simple.Buffer = Buffer; E.Buffer.Simple.BufferCb = Bytes;
    return E;
}
#endif
