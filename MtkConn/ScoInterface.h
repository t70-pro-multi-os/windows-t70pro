// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_SCO_INTERFACE_H
#define MTK_CONN_SCO_INTERFACE_H

#include <ntddk.h>
#include "ScoStream.h"

/* Query WCN0 through GUID_DEVINTERFACE_MTK_CONN_BTIF. This interface
 * transfers encoded CVSD or mSBC blocks for an established SCO link. */
static const GUID GUID_MTK_CONN_SCO_INTERFACE_V1 =
    {0x7d440913,0xa355,0x4d39,{0x8f,0xb8,0x7d,0xc1,0xa0,0x88,0x71,0x89}};
#define MTK_CONN_SCO_INTERFACE_VERSION 1U

/*
 * Hold an interface reference until Release. Calls run at PASSIVE_LEVEL.
 * Acquire takes the Directions mask and Codec defined in ScoStream.h.
 * QueueTx consumes a whole array of Count 60-byte blocks or returns busy.
 * ReadRx consumes up to Capacity 30-byte blocks with per-block validity.
 * Count and Capacity are bounded by MTK_SCO_TX_QUEUE and MTK_SCO_RX_QUEUE.
 * WCN0 may revoke the token when BTIF or CONN stops.
 */
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context, ULONG Directions, ULONG Codec, PULONGLONG Token);
    NTSTATUS (NTAPI *QueueTx)(PVOID Context, ULONGLONG Token, const UCHAR *Blocks, ULONG Count);
    NTSTATUS (NTAPI *ReadRx)(PVOID Context, ULONGLONG Token, MTK_SCO_RX_BLOCK *Blocks,
                            ULONG Capacity, PULONG Count);
    NTSTATUS (NTAPI *Release)(PVOID Context, ULONGLONG Token);
} MTK_CONN_SCO_INTERFACE;

#endif
