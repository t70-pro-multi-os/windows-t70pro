/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_DPMAIF_WDM_DMA_H
#define MTK_DPMAIF_WDM_DMA_H

#include <ntddk.h>
#include "DpmaifDma.h"
#include "DpmaifTxPacket.h"

typedef struct {
  PDMA_ADAPTER Adapter;
  PDEVICE_OBJECT PhysicalDeviceObject;
  ULONG MapRegisterCount;
  ULONG MaximumTransferBytes;
  /* Closing packs an atomic reference count with close/release state bits. */
  volatile LONG Closing;
  BOOLEAN Ready;
} MTK_DPMAIF_WDM_DMA;
#define MTK_DPMAIF_WDM_DMA_INITIALIZER {0}

typedef struct {
  MTK_DPMAIF_WDM_DMA *Owner;
  PVOID VirtualAddress;
  PHYSICAL_ADDRESS LogicalAddress;
  ULONG Length;
  BOOLEAN CacheEnabled;
} MTK_DPMAIF_COMMON_BUFFER;
#define MTK_DPMAIF_COMMON_BUFFER_INITIALIZER {0}

typedef struct {
  MTK_DPMAIF_WDM_DMA *Owner;
  PDMA_COMMON_BUFFER_VECTOR Vector;
  ULONG NumberOfElements;
  ULONG ElementBytes;
  ULONG ElementAlignment;
  BOOLEAN Ready;
} MTK_DPMAIF_WDM_COMMON_BUFFER_VECTOR;
#define MTK_DPMAIF_WDM_COMMON_BUFFER_VECTOR_INITIALIZER {0}

typedef enum {
  MtkDpmaifMappingEmpty = 0,
  MtkDpmaifMappingPending,
  MtkDpmaifMappingCompleting,
  MtkDpmaifMappingReady,
  MtkDpmaifMappingReleasing,
  MtkDpmaifMappingReleased,
  MtkDpmaifMappingFailed
} MTK_DPMAIF_MAPPING_STATE;

typedef struct {
  MTK_DPMAIF_WDM_DMA *Owner;
  PDEVICE_OBJECT TargetDeviceObject;
  PSCATTER_GATHER_LIST ScatterGather;
  PDRIVER_LIST_CONTROL Completion;
  PVOID UserContext;
  BOOLEAN WriteToDevice;
  volatile LONG State;
} MTK_DPMAIF_WDM_MAPPING;
#define MTK_DPMAIF_WDM_MAPPING_INITIALIZER {0}

/* Dma must use MTK_DPMAIF_WDM_DMA_INITIALIZER. Use a PnP PDO. DEVICE_DESCRIPTION_VERSION3
 * requests the source-derived 36-bit address width. Release returns
 * DEVICE_BUSY until all common buffers and SG mappings have been freed. */
NTSTATUS MtkDpmaifWdmDmaInitialize(
  MTK_DPMAIF_WDM_DMA *Dma,
  PDEVICE_OBJECT PhysicalDeviceObject,
  ULONG MaximumTransferBytes
  );
NTSTATUS MtkDpmaifWdmDmaRelease(MTK_DPMAIF_WDM_DMA *Dma);
NTSTATUS MtkDpmaifWdmMappingInitialize(MTK_DPMAIF_WDM_MAPPING *Mapping);
NTSTATUS MtkDpmaifWdmCommonBufferInitialize(
  MTK_DPMAIF_COMMON_BUFFER *Buffer
  );
NTSTATUS MtkDpmaifWdmAllocateCommonBuffer(
  MTK_DPMAIF_WDM_DMA *Dma,
  ULONG Length,
  ULONG Alignment,
  BOOLEAN CacheEnabled,
  MTK_DPMAIF_COMMON_BUFFER *Buffer
  );
NTSTATUS MtkDpmaifWdmFreeCommonBuffer(
  MTK_DPMAIF_WDM_DMA *Dma,
  MTK_DPMAIF_COMMON_BUFFER *Buffer
  );
NTSTATUS MtkDpmaifWdmAllocateCommonBufferVector(
  MTK_DPMAIF_WDM_DMA *Dma,
  ULONG NumberOfElements,
  ULONG ElementBytes,
  ULONG ElementAlignment,
  MTK_DPMAIF_WDM_COMMON_BUFFER_VECTOR *Vector
  );
NTSTATUS MtkDpmaifWdmGetCommonBufferVectorElement(
  MTK_DPMAIF_WDM_COMMON_BUFFER_VECTOR *Vector,
  ULONG Index,
  PVOID *VirtualAddress,
  PHYSICAL_ADDRESS *LogicalAddress
  );
NTSTATUS MtkDpmaifWdmFreeCommonBufferVector(
  MTK_DPMAIF_WDM_DMA *Dma,
  MTK_DPMAIF_WDM_COMMON_BUFFER_VECTOR *Vector
  );
/* Initialize each mapping before the first use, then reinitialize it only
 * after its previous map was released or failed. Mapping and callback context
 * must remain nonpaged and valid until the completion callback runs. The
 * callback receives UserContext as supplied. */
NTSTATUS MtkDpmaifWdmGetScatterGatherList(
  MTK_DPMAIF_WDM_DMA *Dma,
  PDEVICE_OBJECT TargetDeviceObject,
  PMDL Mdl,
  PVOID CurrentVa,
  ULONG Length,
  PDRIVER_LIST_CONTROL Completion,
  PVOID UserContext,
  BOOLEAN WriteToDevice,
  MTK_DPMAIF_WDM_MAPPING *Mapping
  );
/* Call exactly once after the device stops using the mapping. */
NTSTATUS MtkDpmaifWdmPutScatterGatherList(
  MTK_DPMAIF_WDM_MAPPING *Mapping
  );
MTK_DPMAIF_RING_STATUS MtkDpmaifWdmNormalizeScatterGatherList(
  PSCATTER_GATHER_LIST ScatterGather,
  uint32_t ExpectedBytes,
  MTK_DPMAIF_TX_SEGMENT *Segments,
  uint32_t Capacity,
  uint32_t *NormalizedCount
  );

#endif
