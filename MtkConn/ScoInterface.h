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

/* Same WCN0 interface discovery, with signed 16-bit mono PCM at 8 kHz.
 * The caller already has an established CVSD SCO link and owns one lease.
 * QueueTx consumes whole 60-frame blocks or returns busy. ReadRx delivers
 * whole 30-frame blocks and conceals invalid controller packets. The
 * caller supplies Count/Capacity times the corresponding number of frames.
 * Both functions run at PASSIVE_LEVEL and use the encoded queue limits.
 * The Windows HFP client owns link setup and audio endpoint publication. */
static const GUID GUID_MTK_CONN_SCO_PCM_INTERFACE_V1 =
    {0xc6096692,0xe757,0x4ef8,{0x9d,0x27,0xaf,0x28,0x74,0xc4,0x83,0x92}};
#define MTK_CONN_SCO_PCM_INTERFACE_VERSION 1U
#define MTK_CONN_SCO_PCM_RATE 8000U
#define MTK_CONN_SCO_PCM_TX_FRAMES MTK_SCO_TX_BYTES
#define MTK_CONN_SCO_PCM_RX_FRAMES MTK_SCO_RX_BYTES

typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context, ULONG Directions, PULONGLONG Token);
    NTSTATUS (NTAPI *QueueTx)(PVOID Context, ULONGLONG Token, const int16_t *Samples, ULONG Count);
    NTSTATUS (NTAPI *ReadRx)(PVOID Context, ULONGLONG Token, int16_t *Samples,
                            ULONG Capacity, PULONG Count);
    NTSTATUS (NTAPI *Release)(PVOID Context, ULONGLONG Token);
} MTK_CONN_SCO_PCM_INTERFACE;

static const GUID GUID_MTK_CONN_SCO_PCM_INTERFACE_V2 =
    {0x488bccc7,0x606a,0x4f5e,{0x84,0xdb,0xc7,0xf4,0x93,0xb8,0xee,0x55}};
#define MTK_CONN_SCO_PCM_INTERFACE_VERSION_2 2U

/* Query V2 with its own GUID, size and version. Its V1 prefix owns the same
 * PCM lease. Both added calls run at PASSIVE_LEVEL. GetTxProgress needs
 * a leased TX direction. On success it returns the cumulative frames
 * copied to controller SRAM and the 60-frame blocks still queued in software.
 * ResetDirections accepts a nonempty subset of the leased MTK_SCO_TX/MTK_SCO_RX
 * directions. It discards those queues while preserving the lease and TX progress. */
typedef struct {
    MTK_CONN_SCO_PCM_INTERFACE V1;
    NTSTATUS (NTAPI *GetTxProgress)(PVOID Context, ULONGLONG Token, PULONGLONG Frames, PULONG QueuedBlocks);
    NTSTATUS (NTAPI *ResetDirections)(PVOID Context, ULONGLONG Token, ULONG Directions);
} MTK_CONN_SCO_PCM_INTERFACE_V2;

#endif
