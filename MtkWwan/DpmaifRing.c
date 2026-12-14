/* SPDX-License-Identifier: GPL-2.0-only */
/* Ring arithmetic follows ccci_hif_dpmaif_v3.c and dpmaif_bat_v3.c. */
#include "DpmaifRing.h"
#include <stddef.h>

static int
ValidIndex (
  uint32_t Capacity,
  uint32_t Index
  )
{
  return Capacity > 1U && Index < Capacity;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRingReadable (
  uint32_t Capacity,
  uint32_t ReadIndex,
  uint32_t WriteIndex,
  uint32_t *Count
  )
{
  uint64_t Result;

  if (Count == NULL || !ValidIndex(Capacity, ReadIndex) ||
      !ValidIndex(Capacity, WriteIndex)) {
    return MtkDpmaifRingInvalid;
  }
  Result = WriteIndex >= ReadIndex ? (uint64_t)WriteIndex - ReadIndex :
      (uint64_t)Capacity + WriteIndex - ReadIndex;
  *Count = (uint32_t)Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRingWritable (
  uint32_t Capacity,
  uint32_t ReleaseIndex,
  uint32_t WriteIndex,
  uint32_t *Count
  )
{
  uint64_t Result;

  if (Count == NULL || !ValidIndex(Capacity, ReleaseIndex) ||
      !ValidIndex(Capacity, WriteIndex)) {
    return MtkDpmaifRingInvalid;
  }
  Result = WriteIndex < ReleaseIndex ?
      (uint64_t)ReleaseIndex - WriteIndex - 1U :
      (uint64_t)Capacity + ReleaseIndex - WriteIndex - 1U;
  *Count = (uint32_t)Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRingAdvance (
  uint32_t Capacity,
  uint32_t Index,
  uint32_t Count,
  uint32_t *NextIndex
  )
{
  uint64_t Result;

  if (NextIndex == NULL || !ValidIndex(Capacity, Index) || Count > Capacity) {
    return MtkDpmaifRingInvalid;
  }
  Result = (uint64_t)Index + Count;
  if (Result >= Capacity) {
    Result -= Capacity;
  }
  *NextIndex = (uint32_t)Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRxRingInitialize (
  MTK_DPMAIF_RX_RING *Ring,
  uint32_t Capacity
  )
{
  MTK_DPMAIF_RX_RING Result = {0};

  if (Ring == NULL || Capacity <= 1U) {
    return MtkDpmaifRingInvalid;
  }
  Result.Capacity = Capacity;
  *Ring = Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRxRingObserveHardwareWrite (
  MTK_DPMAIF_RX_RING *Ring,
  uint32_t HardwareWriteIndex,
  uint32_t *Available
  )
{
  uint32_t Count;
  uint32_t FreeSlots;
  uint32_t Produced;

  if (Ring == NULL || Available == NULL ||
      !ValidIndex(Ring->Capacity, HardwareWriteIndex) ||
      !ValidIndex(Ring->Capacity, Ring->ReadIndex) ||
      !ValidIndex(Ring->Capacity, Ring->HardwareWriteIndex)) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifRingReadable(
        Ring->Capacity, Ring->ReadIndex, HardwareWriteIndex, &Count) !=
      MtkDpmaifRingSuccess ||
      MtkDpmaifRingWritable(
        Ring->Capacity, Ring->ReleaseIndex, Ring->HardwareWriteIndex,
        &FreeSlots) != MtkDpmaifRingSuccess ||
      MtkDpmaifRingReadable(
        Ring->Capacity, Ring->HardwareWriteIndex, HardwareWriteIndex,
        &Produced) != MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Produced > FreeSlots) {
    return MtkDpmaifRingStale;
  }
  Ring->HardwareWriteIndex = HardwareWriteIndex;
  *Available = Count;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRxRingAvailable (
  const MTK_DPMAIF_RX_RING *Ring,
  uint32_t *Available
  )
{
  if (Ring == NULL || Available == NULL) {
    return MtkDpmaifRingInvalid;
  }
  return MtkDpmaifRingReadable(
    Ring->Capacity, Ring->ReadIndex, Ring->HardwareWriteIndex, Available);
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRxRingConsume (
  MTK_DPMAIF_RX_RING *Ring,
  uint32_t Count,
  uint32_t *NewReadIndex
  )
{
  uint32_t Available;
  uint32_t Next;

  if (Ring == NULL || NewReadIndex == NULL) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifRxRingAvailable(Ring, &Available) != MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Count > Available) {
    return MtkDpmaifRingStale;
  }
  if (MtkDpmaifRingAdvance(Ring->Capacity, Ring->ReadIndex, Count, &Next) !=
      MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  Ring->ReadIndex = Next;
  *NewReadIndex = Next;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifRxRingRelease (
  MTK_DPMAIF_RX_RING *Ring,
  uint32_t Count,
  uint32_t *NewReleaseIndex
  )
{
  uint32_t Releasable;
  uint32_t Next;

  if (Ring == NULL || NewReleaseIndex == NULL) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifRingReadable(
        Ring->Capacity, Ring->ReleaseIndex, Ring->ReadIndex, &Releasable) !=
      MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Count > Releasable) {
    return MtkDpmaifRingStale;
  }
  if (MtkDpmaifRingAdvance(
        Ring->Capacity, Ring->ReleaseIndex, Count, &Next) !=
      MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  Ring->ReleaseIndex = Next;
  *NewReleaseIndex = Next;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifTxRingInitialize (
  MTK_DPMAIF_TX_RING *Ring,
  uint32_t Capacity
  )
{
  MTK_DPMAIF_TX_RING Result = {0};

  if (Ring == NULL || Capacity <= 1U) {
    return MtkDpmaifRingInvalid;
  }
  Result.Capacity = Capacity;
  *Ring = Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifTxRingFreeSlots (
  const MTK_DPMAIF_TX_RING *Ring,
  uint32_t *FreeSlots
  )
{
  if (Ring == NULL || FreeSlots == NULL) {
    return MtkDpmaifRingInvalid;
  }
  return MtkDpmaifRingWritable(
    Ring->Capacity, Ring->ReleaseIndex, Ring->WriteIndex, FreeSlots);
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifTxRingReserve (
  const MTK_DPMAIF_TX_RING *Ring,
  uint32_t Count,
  uint32_t *StartIndex,
  uint32_t *NextIndex
  )
{
  uint32_t FreeSlots;
  uint32_t Next;

  if (Ring == NULL || StartIndex == NULL || NextIndex == NULL) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifTxRingFreeSlots(Ring, &FreeSlots) != MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Count > FreeSlots) {
    return MtkDpmaifRingNoSpace;
  }
  if (MtkDpmaifRingAdvance(Ring->Capacity, Ring->WriteIndex, Count, &Next) !=
      MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  *StartIndex = Ring->WriteIndex;
  *NextIndex = Next;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifTxRingCommit (
  MTK_DPMAIF_TX_RING *Ring,
  uint32_t ExpectedStartIndex,
  uint32_t Count,
  uint32_t *NewWriteIndex
  )
{
  uint32_t Start;
  uint32_t Next;

  if (Ring == NULL || NewWriteIndex == NULL) {
    return MtkDpmaifRingInvalid;
  }
  if (ExpectedStartIndex != Ring->WriteIndex) {
    return MtkDpmaifRingStale;
  }
  if (MtkDpmaifTxRingReserve(Ring, Count, &Start, &Next) !=
      MtkDpmaifRingSuccess) {
    uint32_t FreeSlots = 0;
    (void)MtkDpmaifTxRingFreeSlots(Ring, &FreeSlots);
    return Count > FreeSlots ? MtkDpmaifRingNoSpace : MtkDpmaifRingInvalid;
  }
  if (Start != ExpectedStartIndex) {
    return MtkDpmaifRingStale;
  }
  Ring->WriteIndex = Next;
  *NewWriteIndex = Next;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifTxRingObserveHardwareRead (
  MTK_DPMAIF_TX_RING *Ring,
  uint32_t HardwareReadIndex,
  uint32_t *Completed
  )
{
  uint32_t Count;
  uint32_t Posted;

  if (Ring == NULL || Completed == NULL ||
      !ValidIndex(Ring->Capacity, HardwareReadIndex) ||
      !ValidIndex(Ring->Capacity, Ring->HardwareReadIndex) ||
      !ValidIndex(Ring->Capacity, Ring->WriteIndex)) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifRingReadable(
        Ring->Capacity, Ring->HardwareReadIndex, HardwareReadIndex, &Count) !=
      MtkDpmaifRingSuccess ||
      MtkDpmaifRingReadable(
        Ring->Capacity, Ring->HardwareReadIndex, Ring->WriteIndex, &Posted) !=
      MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Count > Posted) {
    return MtkDpmaifRingStale;
  }
  Ring->HardwareReadIndex = HardwareReadIndex;
  *Completed = Count;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifTxRingRelease (
  MTK_DPMAIF_TX_RING *Ring,
  uint32_t Count,
  uint32_t *NewReleaseIndex
  )
{
  uint32_t Releasable;
  uint32_t Next;

  if (Ring == NULL || NewReleaseIndex == NULL) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifRingReadable(
        Ring->Capacity, Ring->ReleaseIndex, Ring->HardwareReadIndex,
        &Releasable) != MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Count > Releasable) {
    return MtkDpmaifRingStale;
  }
  if (MtkDpmaifRingAdvance(
        Ring->Capacity, Ring->ReleaseIndex, Count, &Next) !=
      MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  Ring->ReleaseIndex = Next;
  *NewReleaseIndex = Next;
  return MtkDpmaifRingSuccess;
}
