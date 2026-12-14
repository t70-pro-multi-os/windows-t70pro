/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_DPMAIF_LAYOUT_H
#define MTK_DPMAIF_LAYOUT_H

#include <stdint.h>
#include "DpmaifHwCore.h"

typedef struct {
  uint32_t PitEntries;
  uint32_t RequestBatEntries;
  uint32_t FragmentBatEntries;
  uint32_t TxDrbEntries[MTK_DPMAIF_HW_TX_QUEUES];
  uint8_t FragmentEnabled;
  uint32_t PitEntryBytes;
} MTK_DPMAIF_QUEUE_COUNTS;

typedef struct {
  uint32_t PitBytes;
  uint32_t RequestBatBytes;
  uint32_t FragmentBatBytes;
  uint32_t TxDrbBytes[MTK_DPMAIF_HW_TX_QUEUES];
  uint32_t TotalBytes;
} MTK_DPMAIF_QUEUE_MEMORY_SIZES;

typedef struct {
  uint64_t PitAddress;
  uint64_t RequestBatAddress;
  uint64_t FragmentBatAddress;
  uint64_t TxDrbAddress[MTK_DPMAIF_HW_TX_QUEUES];
} MTK_DPMAIF_QUEUE_ADDRESSES;

typedef struct {
  MTK_DPMAIF_QUEUE_CONFIG Queues;
  MTK_DPMAIF_QUEUE_MEMORY_SIZES Sizes;
  uint32_t BytesUsed;
} MTK_DPMAIF_QUEUE_LAYOUT;

/* Use the PIT stride for this engine generation; BAT and DRB strides agree. */
MTK_DPMAIF_RING_STATUS MtkDpmaifQueueMemorySizes(
  const MTK_DPMAIF_QUEUE_COUNTS *Counts,
  MTK_DPMAIF_QUEUE_MEMORY_SIZES *Sizes
  );

/* Each DMA table is independently allocated, as in the kernel DMA pools.
 * Addresses must be non-overlapping, 64-byte aligned, and inside the 36-bit aperture. */
MTK_DPMAIF_RING_STATUS MtkDpmaifBuildQueueLayout(
  const MTK_DPMAIF_QUEUE_COUNTS *Counts,
  const MTK_DPMAIF_QUEUE_ADDRESSES *Addresses,
  MTK_DPMAIF_QUEUE_LAYOUT *Layout
  );

#endif
