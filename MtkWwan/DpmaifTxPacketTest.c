/* SPDX-License-Identifier: GPL-2.0-only */
#include "DpmaifTxPacket.h"
#include "DpmaifDma.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static void TestPlanAndCommit(void)
{
  MTK_DPMAIF_TX_RING Ring;
  MTK_DPMAIF_TX_SEGMENT Segments[3] = {
    { UINT64_C(0x023456789a), 512U },
    { UINT64_C(0x00300000), 256U },
    { UINT64_C(0x00310000), 232U }
  };
  MTK_DPMAIF_TX_PACKET_PLAN Plan;
  MTK_DPMAIF_TX_PACKET_PLAN BeforePlan;
  uint8_t Descriptors[32];
  MTK_DPMAIF_TX_MESSAGE Message;
  MTK_DPMAIF_TX_DATA Data;
  uint32_t NewIndex;

  CHECK(MtkDpmaifTxRingInitialize(&Ring, 8U) == MtkDpmaifRingSuccess);
  memset(Descriptors, 0xa5, sizeof(Descriptors));
  memset(&Plan, 0x5a, sizeof(Plan));
  BeforePlan = Plan;
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 0x77U, 0x1000U, 1U, 1U,
      Segments, 3U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingSuccess);
  CHECK(Plan.StartIndex == 0U && Plan.NextIndex == 4U &&
        Plan.DescriptorCount == 4U && Plan.PacketBytes == 1000U);
  CHECK(Ring.WriteIndex == 0U);
  CHECK(MtkDpmaifDecodeTxMessage(Descriptors, 8U, &Message) == MtkDpmaifSuccess);
  CHECK(Message.ChannelId == 0x77U && Message.CountLow == 0x1000U &&
        Message.PacketLength == 1000U && Message.Ipv4Checksum == 1U &&
        Message.L4Checksum == 1U);
  CHECK(MtkDpmaifDecodeTxData(Descriptors + 8U, 8U, &Data) == MtkDpmaifSuccess);
  CHECK(Data.DataAddress == Segments[0].DmaAddress &&
        Data.DataLength == Segments[0].Length && Data.Continuation == 1U);
  CHECK(MtkDpmaifDecodeTxData(Descriptors + 16U, 8U, &Data) == MtkDpmaifSuccess);
  CHECK(Data.DataAddress == Segments[1].DmaAddress &&
        Data.DataLength == Segments[1].Length && Data.Continuation == 1U);
  CHECK(MtkDpmaifDecodeTxData(Descriptors + 24U, 8U, &Data) ==
        MtkDpmaifSuccess);
  CHECK(Data.DataAddress == Segments[2].DmaAddress &&
        Data.DataLength == Segments[2].Length && Data.Continuation == 0U);
  CHECK(MtkDpmaifTxRingCommit(&Ring, Plan.StartIndex, Plan.DescriptorCount,
      &NewIndex) == MtkDpmaifRingSuccess && NewIndex == Plan.NextIndex);

  Segments[0].DmaAddress = MTK_DPMAIF_DMA_MASK_LIMIT;
  memset(Descriptors, 0x3c, sizeof(Descriptors));
  memset(&Plan, 0x69, sizeof(Plan));
  BeforePlan = Plan;
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      Segments, 1U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingInvalid);
  CHECK(Plan.StartIndex == BeforePlan.StartIndex &&
        Plan.NextIndex == BeforePlan.NextIndex &&
        Plan.DescriptorCount == BeforePlan.DescriptorCount &&
        Plan.PacketBytes == BeforePlan.PacketBytes);
  for (unsigned i = 0; i < sizeof(Descriptors); ++i)
    CHECK(Descriptors[i] == 0x3cU);
}

static void TestDmaMask(void)
{
  MTK_DPMAIF_TX_RING Ring;
  MTK_DPMAIF_TX_SEGMENT Segment = {
    MTK_DPMAIF_DMA_MASK_LIMIT - 8U, 8U
  };
  MTK_DPMAIF_TX_PACKET_PLAN Plan = {9U, 8U, 7U, 6U};
  MTK_DPMAIF_TX_PACKET_PLAN Before = Plan;
  uint8_t Descriptors[16], BeforeBytes[16];

  CHECK(MtkDpmaifTxRingInitialize(&Ring, 4U) == MtkDpmaifRingSuccess);
  memset(Descriptors, 0x4d, sizeof(Descriptors));
  memcpy(BeforeBytes, Descriptors, sizeof(Descriptors));
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      &Segment, 1U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingSuccess);
  CHECK(Plan.PacketBytes == 8U && Plan.DescriptorCount == 2U);
  memcpy(BeforeBytes, Descriptors, sizeof(Descriptors));

  Segment.DmaAddress = MTK_DPMAIF_DMA_MASK_LIMIT - 7U;
  Plan = Before;
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      &Segment, 1U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingInvalid);
  CHECK(memcmp(&Plan, &Before, sizeof(Plan)) == 0);
  CHECK(memcmp(Descriptors, BeforeBytes, sizeof(Descriptors)) == 0);

  Segment.DmaAddress = MTK_DPMAIF_DMA_MASK_LIMIT;
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      &Segment, 1U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingInvalid);
  CHECK(memcmp(&Plan, &Before, sizeof(Plan)) == 0);
  CHECK(memcmp(Descriptors, BeforeBytes, sizeof(Descriptors)) == 0);
}

static void TestFailures(void)
{
  MTK_DPMAIF_TX_RING Ring;
  MTK_DPMAIF_TX_SEGMENT Segments[2] = {
    { 0x1000U, UINT16_MAX }, { 0x20000U, 1U }
  };
  MTK_DPMAIF_TX_PACKET_PLAN Plan = {9U, 8U, 7U, 6U};
  MTK_DPMAIF_TX_PACKET_PLAN Before = Plan;
  uint8_t Descriptors[24], BeforeBytes[24];
  uint32_t NewIndex;

  CHECK(MtkDpmaifTxRingInitialize(&Ring, 4U) == MtkDpmaifRingSuccess);
  memset(Descriptors, 0x77, sizeof(Descriptors));
  memcpy(BeforeBytes, Descriptors, sizeof(Descriptors));
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      Segments, 2U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingInvalid);
  CHECK(memcmp(&Plan, &Before, sizeof(Plan)) == 0);
  CHECK(memcmp(Descriptors, BeforeBytes, sizeof(Descriptors)) == 0);

  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      Segments, 0U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 2U, 0U,
      Segments, 1U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      Segments, 1U, Descriptors, 15U, &Plan) == MtkDpmaifRingInvalid);

  CHECK(MtkDpmaifTxRingReserve(&Ring, 3U, &Plan.StartIndex,
      &Plan.NextIndex) == MtkDpmaifRingSuccess);
  CHECK(MtkDpmaifTxRingCommit(&Ring, Plan.StartIndex, 3U, &NewIndex) ==
      MtkDpmaifRingSuccess);
  CHECK(MtkDpmaifBuildTxPacketPlan(&Ring, 1U, 0U, 0U, 0U,
      Segments, 1U, Descriptors, sizeof(Descriptors), &Plan) ==
      MtkDpmaifRingNoSpace);
}

int main(void)
{
  TestPlanAndCommit();
  TestDmaMask();
  TestFailures();
  if (Failure) {
    fprintf(stderr, "DpmaifTxPacketTest failed at line %u after %u checks\n",
            Failure, Checks);
    return (int)Failure;
  }
  printf("DPMAIF TX packet plan: %u buffer and descriptor checks passed\n", Checks);
  return 0;
}
