/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WWAN_NDIS_CALLBACK_CORE_H
#define MTK_WWAN_NDIS_CALLBACK_CORE_H

#include <stddef.h>
#include <stdint.h>

#define MTK_WWAN_PACKET_FILTER_DIRECTED 0x00000001U
#define MTK_WWAN_PACKET_FILTER_MULTICAST 0x00000002U
#define MTK_WWAN_PACKET_FILTER_ALL_MULTICAST 0x00000004U
#define MTK_WWAN_PACKET_FILTER_BROADCAST 0x00000008U
#define MTK_WWAN_PACKET_FILTER_SUPPORTED (MTK_WWAN_PACKET_FILTER_DIRECTED | \
  MTK_WWAN_PACKET_FILTER_MULTICAST | MTK_WWAN_PACKET_FILTER_ALL_MULTICAST | \
  MTK_WWAN_PACKET_FILTER_BROADCAST)

static inline int
MtkWwPacketFilterValid(uint32_t Filter)
{
  return (Filter & ~MTK_WWAN_PACKET_FILTER_SUPPORTED) == 0U;
}

static inline int
MtkWwPacketFilterStore(uint32_t Requested, uint32_t *Current)
{
  if (Current == NULL || !MtkWwPacketFilterValid(Requested)) {
    return 0;
  }
  *Current = Requested;
  return 1;
}

static inline uint32_t
MtkWwSendCompleteFlags(uint32_t AtDispatchLevel, uint32_t DispatchFlag)
{
  return AtDispatchLevel != 0U ? DispatchFlag : 0U;
}

static inline void
MtkWwZeroDeviceMemory(volatile uint8_t *Destination, size_t Length)
{
  for (size_t Index = 0U; Index < Length; ++Index) {
    Destination[Index] = 0U;
  }
}

static inline void
MtkWwCopyFromDeviceMemory(void *Destination,
                          const volatile uint8_t *Source,
                          size_t Length)
{
  uint8_t *Output = (uint8_t *)Destination;
  for (size_t Index = 0U; Index < Length; ++Index) {
    Output[Index] = Source[Index];
  }
}

#endif
