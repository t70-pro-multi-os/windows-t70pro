/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NdisCallbackCore.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

int main(void)
{
  uint8_t Storage[80], Output[67], DeviceMemory[67];
  for (size_t I = 0U; I < sizeof(Storage); ++I) Storage[I] = (uint8_t)(I ^ 0xA5U);
  memset(Output, 0, sizeof(Output));

  CHECK(MtkWwPacketFilterValid(0U));
  CHECK(MtkWwPacketFilterValid(MTK_WWAN_PACKET_FILTER_SUPPORTED));
  CHECK(MtkWwPacketFilterValid(MTK_WWAN_PACKET_FILTER_DIRECTED | MTK_WWAN_PACKET_FILTER_BROADCAST));
  CHECK(!MtkWwPacketFilterValid(0x10U));
  uint32_t PacketFilter = 0U;
  CHECK(MtkWwPacketFilterStore(MTK_WWAN_PACKET_FILTER_MULTICAST |
      MTK_WWAN_PACKET_FILTER_BROADCAST, &PacketFilter));
  CHECK(PacketFilter == (MTK_WWAN_PACKET_FILTER_MULTICAST |
      MTK_WWAN_PACKET_FILTER_BROADCAST));
  CHECK(!MtkWwPacketFilterStore(0x10U, &PacketFilter));
  CHECK(PacketFilter == (MTK_WWAN_PACKET_FILTER_MULTICAST |
      MTK_WWAN_PACKET_FILTER_BROADCAST));
  CHECK(!MtkWwPacketFilterStore(0U, NULL));
  CHECK(MtkWwSendCompleteFlags(0U, 0x80U) == 0U);
  CHECK(MtkWwSendCompleteFlags(1U, 0x80U) == 0x80U);
  CHECK(MtkWwSendCompleteFlags(0U, 0x40U) == 0U);
  MtkWwCopyFromDeviceMemory(Output + 1U, Storage + 3U, 64U);
  CHECK(Output[0] == 0U && Output[65] == 0U && Output[66] == 0U);
  CHECK(memcmp(Output + 1U, Storage + 3U, 64U) == 0);
  memset(DeviceMemory,0xa5,sizeof(DeviceMemory));
  MtkWwZeroDeviceMemory(DeviceMemory+1U,64U);
  CHECK(DeviceMemory[0]==0xa5U&&DeviceMemory[65]==0xa5U&&DeviceMemory[66]==0xa5U);
  for(size_t I=1U;I<65U;I++)CHECK(DeviceMemory[I]==0U);

  if (Failure != 0U) {
    fprintf(stderr, "NdisCallbackCoreTest failed at line %u after %u checks\n",
            Failure, Checks);
    return (int)Failure;
  }
  printf("NDIS callback flag and unaligned device-copy checks passed: %u\n",
         Checks);
  return 0;
}
