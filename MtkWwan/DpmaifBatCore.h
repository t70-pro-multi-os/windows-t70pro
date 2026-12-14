/* SPDX-License-Identifier: GPL-2.0-only */
/* DPMAIF BAT buffer ownership, independent of the OS DMA allocator. */
#ifndef MTK_DPMAIF_BAT_CORE_H
#define MTK_DPMAIF_BAT_CORE_H

#include <stddef.h>
#include <stdint.h>
#include "DpmaifDescriptor.h"
#include "DpmaifRing.h"

#define MTK_DPMAIF_BUFFER_TYPE_REQUEST 0U
#define MTK_DPMAIF_BUFFER_TYPE_FRAGMENT 1U

typedef enum {
  MtkDpmaifBatFree = 0,
  MtkDpmaifBatPosted,
  MtkDpmaifBatInFlight
} MTK_DPMAIF_BAT_SLOT_STATE;

typedef struct {
  uint64_t Token;
  uint64_t DmaAddress;
  uint32_t BufferBytes;
  uint8_t State;
} MTK_DPMAIF_BAT_SLOT;

typedef struct {
  uint32_t Index;
  uint32_t NextIndex;
  uint64_t Token;
  uint64_t DmaAddress;
  uint32_t BufferBytes;
  MTK_DPMAIF_BAT Descriptor;
} MTK_DPMAIF_BAT_PLAN;

typedef struct {
  uint32_t Capacity;
  uint32_t HardwareReadIndex;
  uint32_t WriteIndex;
  uint8_t BufferType;
  MTK_DPMAIF_BAT_SLOT *Slots;
} MTK_DPMAIF_BAT_CORE;

MTK_DPMAIF_RING_STATUS MtkDpmaifBatInitialize(
  MTK_DPMAIF_BAT_CORE *Core, MTK_DPMAIF_BAT_SLOT *Slots, uint32_t Capacity);
MTK_DPMAIF_RING_STATUS MtkDpmaifBatPostInitialBuffers(
  MTK_DPMAIF_BAT_CORE *Core,
  MTK_DPMAIF_BAT_SLOT *Slots,
  uint32_t Capacity,
  const uint64_t *BufferAddresses,
  uint32_t AddressCount,
  uint32_t BufferBytes,
  uint32_t BufferAlignment,
  uint8_t *DescriptorTable,
  size_t DescriptorTableBytes,
  uint32_t *PostedCount);
MTK_DPMAIF_RING_STATUS MtkDpmaifBatObserveHardwareRead(
  MTK_DPMAIF_BAT_CORE *Core, uint32_t HardwareReadIndex, uint32_t *Consumed);
MTK_DPMAIF_RING_STATUS MtkDpmaifBatPreparePost(
  const MTK_DPMAIF_BAT_CORE *Core, uint64_t Token, uint64_t DmaAddress,
  uint32_t BufferBytes, MTK_DPMAIF_BAT_PLAN *Plan);
MTK_DPMAIF_RING_STATUS MtkDpmaifBatCommitPost(
  MTK_DPMAIF_BAT_CORE *Core, const MTK_DPMAIF_BAT_PLAN *Plan,
  uint32_t *NewWriteIndex);
MTK_DPMAIF_RING_STATUS MtkDpmaifBatClaim(
  MTK_DPMAIF_BAT_CORE *Core, const MTK_DPMAIF_DATA_PIT *Pit,
  uint64_t *Token, uint32_t *Offset, uint32_t *Length);
MTK_DPMAIF_RING_STATUS MtkDpmaifBatReturn(
  MTK_DPMAIF_BAT_CORE *Core, uint32_t BufferId, uint64_t Token);

#endif
