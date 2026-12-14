// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_DMA_ADAPTER_OWNER_H
#define MTK_DMA_ADAPTER_OWNER_H
#include "WaveRtMiniport.h"
#include "WaveRtDmaOwner.h"
struct MTK_DMA_ADAPTER_OWNER {
 MtkWaveRtMiniport *Miniport;
 PDEVICE_OBJECT Pdo;
 PDMA_ADAPTER Adapter;
 ULONG MapRegisters,Users;
 bool Closing;
};
struct MTK_DMA_ADAPTER_USE {MTK_DMA_ADAPTER_OWNER *Owner;};
/* Zeroed, nonpaged, stable, uncopied owner/lease storage. All calls PASSIVE,
 * externally serialized/non-reentrant, with actual OS remove/unload exclusion.
 * Explicit PDO must be the live device corresponding to Miniport; identity is
 * supplied by the platform, never discovered or inferred from a pointer.
 * Open retains PDO and miniport. Object refs do not prove hardware presence.
 * Begin/End leases bracket the ENTIRE DMA buffer/mapping/transfer lifetime.
 * End only after freeing those allocations and all hardware references. Never
 * retain the returned adapter after End. Close also requires real quiescence
 * proof. Failed Close retains resources and blocks new uses; caller must keep
 * owner storage and recovery capability. No destructor/automatic release.
 * A successful Open creates neither cache coherence nor a playback stream.
 * MapRegisters is recorded, not a promise any requested transfer is possible;
 * consumers still validate their actual DMA operations and allocation results.
 * All argument/output storage is valid, disjoint from owner and other inputs.
 */
NTSTATUS MtkDmaAdapterOpen(MTK_DMA_ADAPTER_OWNER *,MtkWaveRtMiniport *,PDEVICE_OBJECT);
NTSTATUS MtkDmaAdapterBegin(MTK_DMA_ADAPTER_OWNER *,MTK_DMA_ADAPTER_USE *,PDMA_ADAPTER *);
NTSTATUS MtkDmaAdapterEnd(MTK_DMA_ADAPTER_OWNER *,MTK_DMA_ADAPTER_USE *);
NTSTATUS MtkDmaAdapterClose(MTK_DMA_ADAPTER_OWNER *,NTSTATUS (*ConfirmQuiesced)(void *),void *);
/* Actual MDL mapping bound to the adapter lease. Externally serialized with
 * adapter and backing owners. Keep this storage alive until Release succeeds.
 * Mapping can be passed to the existing DL1 configure path, whose ActiveUses
 * must remain held after any register application until independent recovery.
 * Acquire failure can retain BOTH leases: inspect and retry Release, never zero.
 * Release requires the same independently proven no-device-reference condition
 * as MtkWaveRtDmaRelease. It does not establish that condition itself. */
struct MTK_WAVERT_OWNED_DMA {
 MTK_DMA_ADAPTER_USE AdapterUse;
 MTK_WAVERT_DMA_OWNER Mapping;
};
NTSTATUS MtkWaveRtOwnedDmaAcquire(MTK_WAVERT_OWNED_DMA *,MTK_WAVERT_MDL_OWNER *,MTK_DMA_ADAPTER_OWNER *);
NTSTATUS MtkWaveRtOwnedDmaRelease(MTK_WAVERT_OWNED_DMA *);
#endif
