/* SPDX-License-Identifier: GPL-2.0-only */
/* Stock DPMAIF table sizes and 64-byte DMA-pool alignment. */
#include "DpmaifLayout.h"
#include "DpmaifDma.h"
#include "DpmaifDescriptor.h"
#include <limits.h>
#include <string.h>

#define MTK_DPMAIF_TABLE_ALIGNMENT 64U
#define MTK_DPMAIF_MAX_PIT_ENTRIES 0x3ffffU
#define MTK_DPMAIF_MAX_BAT_ENTRIES 0xffffU
#define MTK_DPMAIF_MAX_TX_DRB_ENTRIES (UINT16_MAX / 2U)

static int
ValidCounts (
  const MTK_DPMAIF_QUEUE_COUNTS *Counts
  )
{
  size_t Index;

  if (Counts == NULL || Counts->FragmentEnabled > 1U ||
      (Counts->PitEntryBytes != MTK_DPMAIF_V1_PIT_ENTRY_BYTES &&
       Counts->PitEntryBytes != MTK_DPMAIF_DATA_PIT_BYTES) ||
      Counts->PitEntries < 2U ||
      Counts->PitEntries > MTK_DPMAIF_MAX_PIT_ENTRIES ||
      Counts->RequestBatEntries < 2U ||
      Counts->RequestBatEntries > MTK_DPMAIF_MAX_BAT_ENTRIES) {
    return 0;
  }
  if (Counts->FragmentEnabled != 0U) {
    if (Counts->FragmentBatEntries < 2U ||
        Counts->FragmentBatEntries > MTK_DPMAIF_MAX_BAT_ENTRIES) {
      return 0;
    }
  } else if (Counts->FragmentBatEntries != 0U) {
    return 0;
  }
  for (Index = 0U; Index < MTK_DPMAIF_HW_TX_QUEUES; ++Index) {
    if (Counts->TxDrbEntries[Index] < 2U ||
        Counts->TxDrbEntries[Index] > MTK_DPMAIF_MAX_TX_DRB_ENTRIES) {
      return 0;
    }
  }
  return 1;
}

static uint32_t
TableBytes (
  uint32_t Entries,
  uint32_t EntryBytes
  )
{
  uint64_t Bytes = (uint64_t)Entries * EntryBytes;
  return Bytes <= UINT32_MAX ? (uint32_t)Bytes : 0U;
}

static int
RangeValid (
  uint64_t Address,
  uint32_t Bytes
  )
{
  return Address != 0U &&
      (Address & (MTK_DPMAIF_TABLE_ALIGNMENT - 1U)) == 0U &&
      MtkDpmaifDmaRangeValid(Address, Bytes);
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifQueueMemorySizes (
  const MTK_DPMAIF_QUEUE_COUNTS *Counts,
  MTK_DPMAIF_QUEUE_MEMORY_SIZES *Sizes
  )
{
  MTK_DPMAIF_QUEUE_MEMORY_SIZES Result;
  uint64_t Total;
  size_t Index;

  if (Sizes == NULL || !ValidCounts(Counts)) {
    return MtkDpmaifRingInvalid;
  }
  memset(&Result, 0, sizeof(Result));
  Result.PitBytes = TableBytes(Counts->PitEntries, Counts->PitEntryBytes);
  Result.RequestBatBytes = TableBytes(Counts->RequestBatEntries,
      MTK_DPMAIF_BAT_BYTES);
  Result.FragmentBatBytes = Counts->FragmentEnabled != 0U ?
      TableBytes(Counts->FragmentBatEntries, MTK_DPMAIF_BAT_BYTES) : 0U;
  Total = (uint64_t)Result.PitBytes + Result.RequestBatBytes +
      Result.FragmentBatBytes;
  for (Index = 0U; Index < MTK_DPMAIF_HW_TX_QUEUES; ++Index) {
    Result.TxDrbBytes[Index] = TableBytes(Counts->TxDrbEntries[Index],
        MTK_DPMAIF_TX_DATA_BYTES);
    Total += Result.TxDrbBytes[Index];
  }
  if (Result.PitBytes == 0U || Result.RequestBatBytes == 0U ||
      (Counts->FragmentEnabled != 0U && Result.FragmentBatBytes == 0U) ||
      Total > UINT32_MAX) {
    return MtkDpmaifRingNoSpace;
  }
  Result.TotalBytes = (uint32_t)Total;
  *Sizes = Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBuildQueueLayout (
  const MTK_DPMAIF_QUEUE_COUNTS *Counts,
  const MTK_DPMAIF_QUEUE_ADDRESSES *Addresses,
  MTK_DPMAIF_QUEUE_LAYOUT *Layout
  )
{
  MTK_DPMAIF_QUEUE_LAYOUT Result;
  uint64_t Starts[3U + MTK_DPMAIF_HW_TX_QUEUES];
  uint32_t Lengths[3U + MTK_DPMAIF_HW_TX_QUEUES];
  size_t Active = 0U;
  size_t Index;
  size_t Other;
  MTK_DPMAIF_RING_STATUS Status;

  if (Counts == NULL || Addresses == NULL || Layout == NULL) {
    return MtkDpmaifRingInvalid;
  }
  Status = MtkDpmaifQueueMemorySizes(Counts, &Result.Sizes);
  if (Status != MtkDpmaifRingSuccess) {
    return Status;
  }
  memset(&Result.Queues, 0, sizeof(Result.Queues));
  Result.Queues.PitEntries = Counts->PitEntries;
  Result.Queues.RequestBatEntries = Counts->RequestBatEntries;
  Result.Queues.FragmentBatEntries = Counts->FragmentBatEntries;
  Result.Queues.FragmentEnabled = Counts->FragmentEnabled;
  memcpy(Result.Queues.TxDrbEntries, Counts->TxDrbEntries,
      sizeof(Result.Queues.TxDrbEntries));

  if (!RangeValid(Addresses->PitAddress, Result.Sizes.PitBytes) ||
      !RangeValid(Addresses->RequestBatAddress, Result.Sizes.RequestBatBytes)) {
    return MtkDpmaifRingInvalid;
  }
  Result.Queues.PitAddress = Addresses->PitAddress;
  Result.Queues.RequestBatAddress = Addresses->RequestBatAddress;
  Starts[Active] = Addresses->PitAddress;
  Lengths[Active++] = Result.Sizes.PitBytes;
  Starts[Active] = Addresses->RequestBatAddress;
  Lengths[Active++] = Result.Sizes.RequestBatBytes;

  if (Counts->FragmentEnabled != 0U) {
    if (!RangeValid(Addresses->FragmentBatAddress,
            Result.Sizes.FragmentBatBytes)) {
      return MtkDpmaifRingInvalid;
    }
    Result.Queues.FragmentBatAddress = Addresses->FragmentBatAddress;
    Starts[Active] = Addresses->FragmentBatAddress;
    Lengths[Active++] = Result.Sizes.FragmentBatBytes;
  } else if (Addresses->FragmentBatAddress != 0U) {
    return MtkDpmaifRingInvalid;
  }

  for (Index = 0U; Index < MTK_DPMAIF_HW_TX_QUEUES; ++Index) {
    if (!RangeValid(Addresses->TxDrbAddress[Index],
            Result.Sizes.TxDrbBytes[Index])) {
      return MtkDpmaifRingInvalid;
    }
    Result.Queues.TxDrbAddress[Index] = Addresses->TxDrbAddress[Index];
    Starts[Active] = Addresses->TxDrbAddress[Index];
    Lengths[Active++] = Result.Sizes.TxDrbBytes[Index];
  }
  for (Index = 0U; Index < Active; ++Index) {
    uint64_t End = Starts[Index] + Lengths[Index];
    for (Other = Index + 1U; Other < Active; ++Other) {
      uint64_t OtherEnd = Starts[Other] + Lengths[Other];
      if (Starts[Index] < OtherEnd && Starts[Other] < End) {
        return MtkDpmaifRingInvalid;
      }
    }
  }
  Result.BytesUsed = Result.Sizes.TotalBytes;
  *Layout = Result;
  return MtkDpmaifRingSuccess;
}
