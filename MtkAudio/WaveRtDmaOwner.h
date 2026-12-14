// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_WAVERT_DMA_OWNER_H
#define MTK_WAVERT_DMA_OWNER_H
#include "WaveRtMdlOwner.h"
/* Explicit retained real version-3-capable DMA adapter for THIS device only.
 * Adapter/operations and MDL owner live unchanged through release. PASSIVE,
 * external serialization/non-reentrancy, disjoint owner/provider storage.
 * No inference from DMA_ADAPTER.Version; runtime operations size/pointers gate.
 * Acquire requires no existing backing leases, preventing a second mapping
 * through this owner while another mapping/borrow is live. Bind before publish.
 * Acquire may return an error WITH retained cleanup ownership: always inspect
 * LeaseHeld and call Release when conditions permit. Never zero a live owner.
 * Mapping does not establish cache coherency, DMA idle, hardware configuration,
 * user-map suitability or playback readiness. No hardware access/start occurs.
 * Before Release, caller MUST prove all device references are stopped/removed.
 * Mapped logical range is distinct from MDL CPU physical addresses. Retained MDL
 * lease blocks page release until FreeCommonBuffer bookkeeping is removed. */
struct MTK_WAVERT_DMA_OWNER {
 MTK_WAVERT_MDL_OWNER *Backing;
 PDMA_ADAPTER Adapter;
 PFREE_COMMON_BUFFER Free;
 MTK_WAVERT_MDL_VIEW View;
 PHYSICAL_ADDRESS Logical;
 bool LeaseHeld,Mapped;
 uint32_t ActiveUses;
};
NTSTATUS MtkWaveRtDmaAcquire(MTK_WAVERT_DMA_OWNER *Owner,MTK_WAVERT_MDL_OWNER *Backing,PDMA_ADAPTER Adapter);
/* Hold across any register configuration, including partial failure. End only
 * after independent hardware-reference recovery; it does not itself stop DMA. */
NTSTATUS MtkWaveRtDmaBeginUse(MTK_WAVERT_DMA_OWNER *Owner);
NTSTATUS MtkWaveRtDmaEndUse(MTK_WAVERT_DMA_OWNER *Owner);
NTSTATUS MtkWaveRtDmaRelease(MTK_WAVERT_DMA_OWNER *Owner);
#endif
