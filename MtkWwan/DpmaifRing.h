/* SPDX-License-Identifier: GPL-2.0-only */
/* Stock DPMAIF v3 ring index contracts, separated from DMA/NDIS ownership. */
#ifndef MTK_DPMAIF_RING_H
#define MTK_DPMAIF_RING_H

#include <stdint.h>

typedef enum {
  MtkDpmaifRingSuccess = 0,
  MtkDpmaifRingInvalid,
  MtkDpmaifRingNoSpace,
  MtkDpmaifRingStale
} MTK_DPMAIF_RING_STATUS;

typedef struct {
  uint32_t Capacity;
  uint32_t HardwareWriteIndex;
  uint32_t ReadIndex;
  uint32_t ReleaseIndex;
} MTK_DPMAIF_RX_RING;

typedef struct {
  uint32_t Capacity;
  uint32_t HardwareReadIndex;
  uint32_t WriteIndex;
  uint32_t ReleaseIndex;
} MTK_DPMAIF_TX_RING;

/* Exact one-empty-slot arithmetic used by stock BAT and DRB producers. */
MTK_DPMAIF_RING_STATUS MtkDpmaifRingReadable(
  uint32_t Capacity, uint32_t ReadIndex, uint32_t WriteIndex, uint32_t *Count);
MTK_DPMAIF_RING_STATUS MtkDpmaifRingWritable(
  uint32_t Capacity, uint32_t ReleaseIndex, uint32_t WriteIndex, uint32_t *Count);
MTK_DPMAIF_RING_STATUS MtkDpmaifRingAdvance(
  uint32_t Capacity, uint32_t Index, uint32_t Count, uint32_t *NextIndex);

MTK_DPMAIF_RING_STATUS MtkDpmaifRxRingInitialize(
  MTK_DPMAIF_RX_RING *Ring, uint32_t Capacity);
MTK_DPMAIF_RING_STATUS MtkDpmaifRxRingObserveHardwareWrite(
  MTK_DPMAIF_RX_RING *Ring, uint32_t HardwareWriteIndex, uint32_t *Available);
MTK_DPMAIF_RING_STATUS MtkDpmaifRxRingAvailable(
  const MTK_DPMAIF_RX_RING *Ring, uint32_t *Available);
MTK_DPMAIF_RING_STATUS MtkDpmaifRxRingConsume(
  MTK_DPMAIF_RX_RING *Ring, uint32_t Count, uint32_t *NewReadIndex);
MTK_DPMAIF_RING_STATUS MtkDpmaifRxRingRelease(
  MTK_DPMAIF_RX_RING *Ring, uint32_t Count, uint32_t *NewReleaseIndex);

MTK_DPMAIF_RING_STATUS MtkDpmaifTxRingInitialize(
  MTK_DPMAIF_TX_RING *Ring, uint32_t Capacity);
MTK_DPMAIF_RING_STATUS MtkDpmaifTxRingFreeSlots(
  const MTK_DPMAIF_TX_RING *Ring, uint32_t *FreeSlots);
MTK_DPMAIF_RING_STATUS MtkDpmaifTxRingReserve(
  const MTK_DPMAIF_TX_RING *Ring, uint32_t Count,
  uint32_t *StartIndex, uint32_t *NextIndex);
MTK_DPMAIF_RING_STATUS MtkDpmaifTxRingCommit(
  MTK_DPMAIF_TX_RING *Ring, uint32_t ExpectedStartIndex, uint32_t Count,
  uint32_t *NewWriteIndex);
MTK_DPMAIF_RING_STATUS MtkDpmaifTxRingObserveHardwareRead(
  MTK_DPMAIF_TX_RING *Ring, uint32_t HardwareReadIndex, uint32_t *Completed);
MTK_DPMAIF_RING_STATUS MtkDpmaifTxRingRelease(
  MTK_DPMAIF_TX_RING *Ring, uint32_t Count, uint32_t *NewReleaseIndex);

#endif
