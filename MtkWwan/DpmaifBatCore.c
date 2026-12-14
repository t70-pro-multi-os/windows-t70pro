/* SPDX-License-Identifier: GPL-2.0-only */
/* MT6789 BAT allocation/reclaim state follows dpmaif_bat_v3.c. */
#include "DpmaifBatCore.h"
#include "DpmaifDma.h"
#include <stddef.h>
#include <string.h>

static int
ValidCore (
  const MTK_DPMAIF_BAT_CORE *Core
  )
{
  return Core != NULL && Core->Slots != NULL && Core->Capacity > 1U &&
      Core->HardwareReadIndex < Core->Capacity &&
      Core->WriteIndex < Core->Capacity;
}

static int
ValidBuffer (
  uint64_t Token,
  uint64_t Address,
  uint32_t Bytes
  )
{
  return Token != 0 && MtkDpmaifDmaRangeValid(Address, Bytes);
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBatInitialize (
  MTK_DPMAIF_BAT_CORE *Core,
  MTK_DPMAIF_BAT_SLOT *Slots,
  uint32_t Capacity
  )
{
  MTK_DPMAIF_BAT_CORE Result;

  if (Core == NULL || Slots == NULL || Capacity <= 1U) {
    return MtkDpmaifRingInvalid;
  }
  memset(Slots, 0, (size_t)Capacity * sizeof(*Slots));
  Result.Capacity = Capacity;
  Result.HardwareReadIndex = 0;
  Result.WriteIndex = 0;
  Result.BufferType = MTK_DPMAIF_BUFFER_TYPE_REQUEST;
  Result.Slots = Slots;
  *Core = Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBatPostInitialBuffers (
  MTK_DPMAIF_BAT_CORE *Core,
  MTK_DPMAIF_BAT_SLOT *Slots,
  uint32_t Capacity,
  const uint64_t *BufferAddresses,
  uint32_t AddressCount,
  uint32_t BufferBytes,
  uint32_t BufferAlignment,
  uint8_t *DescriptorTable,
  size_t DescriptorTableBytes,
  uint32_t *PostedCount
  )
{
  size_t RequiredBytes;
  uint32_t Index;
  MTK_DPMAIF_RING_STATUS Status;

  if (Core == NULL || Slots == NULL || Capacity < 2U ||
      BufferAddresses == NULL || AddressCount == 0U ||
      AddressCount >= Capacity || BufferBytes == 0U ||
      BufferAlignment == 0U ||
      (BufferAlignment & (BufferAlignment - 1U)) != 0U ||
      DescriptorTable == NULL || PostedCount == NULL) {
    return MtkDpmaifRingInvalid;
  }
  RequiredBytes = (size_t)Capacity * MTK_DPMAIF_BAT_BYTES;
  if (RequiredBytes / MTK_DPMAIF_BAT_BYTES != (size_t)Capacity) {
    return MtkDpmaifRingInvalid;
  }
  if (DescriptorTableBytes < RequiredBytes) {
    return MtkDpmaifRingNoSpace;
  }
  for (Index = 0U; Index < AddressCount; ++Index) {
    if (!ValidBuffer((uint64_t)Index + 1U,BufferAddresses[Index],BufferBytes) ||
        (BufferAddresses[Index] & (BufferAlignment - 1U)) != 0U) {
      return MtkDpmaifRingInvalid;
    }
  }

  Status = MtkDpmaifBatInitialize(Core,Slots,Capacity);
  if (Status != MtkDpmaifRingSuccess) return Status;
  for (Index = 0U; Index < RequiredBytes; ++Index) {
    ((volatile uint8_t *)DescriptorTable)[Index] = 0U;
  }
  for (Index = 0U; Index < AddressCount; ++Index) {
    MTK_DPMAIF_BAT_PLAN Plan;
    uint32_t NewWriteIndex;
    MTK_DPMAIF_BAT Descriptor;

    Status = MtkDpmaifBatPreparePost(Core,(uint64_t)Index+1U,
        BufferAddresses[Index],BufferBytes,&Plan);
    if (Status != MtkDpmaifRingSuccess) return Status;
    Descriptor=Plan.Descriptor;
    if (MtkDpmaifEncodeBat(&Descriptor,
          DescriptorTable+(size_t)Index*MTK_DPMAIF_BAT_BYTES,
          MTK_DPMAIF_BAT_BYTES)!=MtkDpmaifSuccess) {
      return MtkDpmaifRingInvalid;
    }
    Status = MtkDpmaifBatCommitPost(Core,&Plan,&NewWriteIndex);
    if (Status != MtkDpmaifRingSuccess) return Status;
  }
  *PostedCount=AddressCount;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBatObserveHardwareRead (
  MTK_DPMAIF_BAT_CORE *Core,
  uint32_t HardwareReadIndex,
  uint32_t *Consumed
  )
{
  uint32_t Posted;
  uint32_t Advanced;

  if (!ValidCore(Core) || Consumed == NULL ||
      HardwareReadIndex >= Core->Capacity) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifRingReadable(Core->Capacity, Core->HardwareReadIndex,
        HardwareReadIndex, &Advanced) != MtkDpmaifRingSuccess ||
      MtkDpmaifRingReadable(Core->Capacity, Core->HardwareReadIndex,
        Core->WriteIndex, &Posted) != MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Advanced > Posted) {
    return MtkDpmaifRingStale;
  }
  Core->HardwareReadIndex = HardwareReadIndex;
  *Consumed = Advanced;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBatPreparePost (
  const MTK_DPMAIF_BAT_CORE *Core,
  uint64_t Token,
  uint64_t DmaAddress,
  uint32_t BufferBytes,
  MTK_DPMAIF_BAT_PLAN *Plan
  )
{
  MTK_DPMAIF_BAT_PLAN Result;
  uint32_t FreeSlots;
  uint32_t Next;

  if (!ValidCore(Core) || Plan == NULL ||
      !ValidBuffer(Token, DmaAddress, BufferBytes)) {
    return MtkDpmaifRingInvalid;
  }
  if (MtkDpmaifRingWritable(Core->Capacity, Core->HardwareReadIndex,
        Core->WriteIndex, &FreeSlots) != MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (FreeSlots == 0U) {
    return MtkDpmaifRingNoSpace;
  }
  if (MtkDpmaifRingAdvance(Core->Capacity, Core->WriteIndex, 1U, &Next) !=
      MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (Core->Slots[Core->WriteIndex].State != MtkDpmaifBatFree) {
    return MtkDpmaifRingNoSpace;
  }

  memset(&Result, 0, sizeof(Result));
  Result.Index = Core->WriteIndex;
  Result.NextIndex = Next;
  Result.Token = Token;
  Result.DmaAddress = DmaAddress;
  Result.BufferBytes = BufferBytes;
  Result.Descriptor.BufferAddress = DmaAddress;
  *Plan = Result;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBatCommitPost (
  MTK_DPMAIF_BAT_CORE *Core,
  const MTK_DPMAIF_BAT_PLAN *Plan,
  uint32_t *NewWriteIndex
  )
{
  MTK_DPMAIF_BAT_SLOT *Slot;
  uint32_t FreeSlots;
  uint32_t Next;

  if (!ValidCore(Core) || Plan == NULL || NewWriteIndex == NULL ||
      Plan->Index >= Core->Capacity || Plan->NextIndex >= Core->Capacity ||
      !ValidBuffer(Plan->Token, Plan->DmaAddress, Plan->BufferBytes) ||
      Plan->Descriptor.BufferAddress != Plan->DmaAddress ||
      Plan->Descriptor.Reserved != 0U) {
    return MtkDpmaifRingInvalid;
  }
  if (Plan->Index != Core->WriteIndex) {
    return MtkDpmaifRingStale;
  }
  if (MtkDpmaifRingAdvance(Core->Capacity, Core->WriteIndex, 1U, &Next) !=
      MtkDpmaifRingSuccess || Plan->NextIndex != Next) {
    return MtkDpmaifRingStale;
  }
  if (MtkDpmaifRingWritable(Core->Capacity, Core->HardwareReadIndex,
        Core->WriteIndex, &FreeSlots) != MtkDpmaifRingSuccess) {
    return MtkDpmaifRingInvalid;
  }
  if (FreeSlots == 0U) {
    return MtkDpmaifRingNoSpace;
  }
  if (Core->Slots[Plan->Index].State != MtkDpmaifBatFree) {
    return MtkDpmaifRingStale;
  }

  Slot = &Core->Slots[Plan->Index];
  Slot->Token = Plan->Token;
  Slot->DmaAddress = Plan->DmaAddress;
  Slot->BufferBytes = Plan->BufferBytes;
  Slot->State = MtkDpmaifBatPosted;
  Core->WriteIndex = Plan->NextIndex;
  *NewWriteIndex = Core->WriteIndex;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBatClaim (
  MTK_DPMAIF_BAT_CORE *Core,
  const MTK_DPMAIF_DATA_PIT *Pit,
  uint64_t *Token,
  uint32_t *Offset,
  uint32_t *Length
  )
{
  uint32_t BufferId;
  uint64_t Delta;
  MTK_DPMAIF_BAT_SLOT *Slot;

  if (!ValidCore(Core) || Pit == NULL || Token == NULL ||
      Offset == NULL || Length == NULL || Pit->PacketType != 0U ||
      Pit->BufferType > MTK_DPMAIF_BUFFER_TYPE_FRAGMENT ||
      Pit->BufferType != Core->BufferType ||
      !MtkDpmaifDmaRangeValid(Pit->DataAddress, Pit->DataLength)) {
    return MtkDpmaifRingInvalid;
  }
  BufferId = Pit->CombinedBufferId;
  if (BufferId >= Core->Capacity) {
    return MtkDpmaifRingInvalid;
  }
  Slot = &Core->Slots[BufferId];
  if (Slot->State != MtkDpmaifBatPosted) {
    return MtkDpmaifRingStale;
  }
  if (Pit->DataAddress < Slot->DmaAddress) {
    return MtkDpmaifRingInvalid;
  }
  Delta = Pit->DataAddress - Slot->DmaAddress;
  if (Delta >= Slot->BufferBytes ||
      Pit->DataLength > Slot->BufferBytes - (uint32_t)Delta) {
    return MtkDpmaifRingInvalid;
  }

  Slot->State = MtkDpmaifBatInFlight;
  *Token = Slot->Token;
  *Offset = (uint32_t)Delta;
  *Length = Pit->DataLength;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifBatReturn (
  MTK_DPMAIF_BAT_CORE *Core,
  uint32_t BufferId,
  uint64_t Token
  )
{
  MTK_DPMAIF_BAT_SLOT *Slot;

  if (!ValidCore(Core) || BufferId >= Core->Capacity || Token == 0) {
    return MtkDpmaifRingInvalid;
  }
  Slot = &Core->Slots[BufferId];
  if (Slot->State != MtkDpmaifBatInFlight || Slot->Token != Token) {
    return MtkDpmaifRingStale;
  }
  memset(Slot, 0, sizeof(*Slot));
  return MtkDpmaifRingSuccess;
}
