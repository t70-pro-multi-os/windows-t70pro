/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_HUB_DMA_H
#define MTK_CAMERA_HUB_DMA_H

#include <ntddk.h>
#include <wdf.h>
#include "MtkMmIommuInterface.h"

#define MTK_CAMERA_DMA_FRAME_MAX 6u
#define MTK_CAMERA_DMA_STREAM_MAX 2u
#define MTK_CAMERA_DMA_FRAME_BUFFER_MAX (MTK_CAMERA_DMA_STREAM_MAX * MTK_CAMERA_DMA_FRAME_MAX)
#define MTK_CAMERA_DMA_CQ_BUFFER_MAX (2u * MTK_CAMERA_DMA_STREAM_MAX)
#define MTK_CAMERA_DMA_BUFFER_MAX (MTK_CAMERA_DMA_FRAME_BUFFER_MAX + MTK_CAMERA_DMA_CQ_BUFFER_MAX)

typedef enum {
    MtkCameraDmaFrame=0,
    MtkCameraDmaCqShadow=1,
    MtkCameraDmaCqEntries=2,
    MtkCameraDmaKinds=3
} MTK_CAMERA_DMA_KIND;

typedef enum {
    MtkCameraDmaRecordFree=0,
    MtkCameraDmaRecordBacking,
    MtkCameraDmaRecordMapped,
    MtkCameraDmaRecordMapTimedOut,
    MtkCameraDmaRecordUnmapTimedOut
} MTK_CAMERA_DMA_RECORD_STATE;

/* Copyable handle. Slot+Generation identify one owned record; callers use the
 * virtual address and IOVA only while allocation has succeeded and Free has
 * not returned an uncertain invalidation status. */
typedef struct {
    ULONG Slot;
    ULONG Generation;
    ULONG Bytes;                 /* page-rounded pinned backing */
    ULONG Kind;
    PVOID VirtualAddress;        /* cached kernel mapping */
    ULONGLONG Iova;              /* 34-bit CAM bank-2 address, never a PA */
} MTK_CAMERA_DMA_BUFFER, *PMTK_CAMERA_DMA_BUFFER;

typedef struct {
    PMDL Mdl;
    PVOID SystemVa;
    ULONGLONG Iova;
    ULONG Bytes;
    ULONG Generation;
    ULONG Kind;
    ULONG State;
} MTK_CAMERA_DMA_RECORD;

/* WDK adapter for the single shared CAM A/B page-table lease. Every public
 * call runs at PASSIVE_LEVEL. It owns at most twelve frame MDLs, one CQ
 * register shadow and one CQ entry array per stream (16 records total). */
typedef struct {
    ULONG Signature;
    BOOLEAN Initialized;
    BOOLEAN InterfaceQueried;
    BOOLEAN LeaseAcquired;
    BOOLEAN WindowValid;
    BOOLEAN Quarantined;
    WDFDEVICE Parent;
    WDFIOTARGET Target;
    MTK_MM_IOMMU_CAMERA_INTERFACE Lease;
    KMUTEX Mutex;
    ULONGLONG Token;
    ULONGLONG WindowBase;
    ULONG WindowBytes;
    ULONG CommittedBytes;
    ULONG FrameCount;
    ULONG CqShadowCount;
    ULONG CqEntriesCount;
    ULONG LiveBufferCount;
    MTK_CAMERA_DMA_RECORD Buffer[MTK_CAMERA_DMA_BUFFER_MAX];
} MTK_CAMERA_DMA, *PMTK_CAMERA_DMA;

/* The caller zero-initializes Dma before first Open. Open the single
 * GUID_DEVINTERFACE_MTK_MM_IOMMU target and query camera V1. An initialized
 * context cannot be reopened; the interface and WDF target stay owned through
 * Close. */
NTSTATUS MtkCameraDmaOpen(WDFDEVICE Parent, PMTK_CAMERA_DMA Dma);

/* Reserve and validate the fixed 34-bit CAM bank-2 window. */
NTSTATUS MtkCameraDmaAcquire(PMTK_CAMERA_DMA Dma);

/* DmaBytes includes the IMGO frame header. AllocateFrame can be called for
 * both streams, up to six live frames per stream and twelve total. Output is
 * set only on a confirmed map. A Map timeout retains backing internally for
 * Recover and returns a zeroed output handle. */
NTSTATUS MtkCameraDmaAllocateFrame(PMTK_CAMERA_DMA Dma, ULONG DmaBytes,
                                   MTK_CAMERA_DMA_BUFFER *Buffer);

/* Allocate one stream's 32 KiB CQ shadow and 439-entry CQ table. Can be called
 * once per stream. Shadow is returned if its allocation succeeded even when
 * the entries allocation fails; the caller must Free it. */
NTSTATUS MtkCameraDmaAllocateCq(PMTK_CAMERA_DMA Dma,
                                MTK_CAMERA_DMA_BUFFER *Shadow,
                                MTK_CAMERA_DMA_BUFFER *Entries);

/* Unmap one confirmed allocation, then free its system VA and pinned MDL.
 * On uncertainty the backing and handle remain for Recover/retry. */
NTSTATUS MtkCameraDmaFree(PMTK_CAMERA_DMA Dma, MTK_CAMERA_DMA_BUFFER *Buffer);

/* Confirm whole-window invalidation and finish pending map/unmap cleanup.
 * A map timeout is explicitly unmapped after Recover; an unmap timeout is
 * freed only after Recover confirms the old translation is gone. */
NTSTATUS MtkCameraDmaRecover(PMTK_CAMERA_DMA Dma);

/* Release the lease, dereference the interface and close the WDF target only
 * when every mapping is confirmed out. STATUS_DEVICE_BUSY preserves state. */
NTSTATUS MtkCameraDmaClose(PMTK_CAMERA_DMA Dma);

#endif
