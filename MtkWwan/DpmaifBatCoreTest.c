/* SPDX-License-Identifier: GPL-2.0-only */
#include "DpmaifBatCore.h"
#include "DpmaifDma.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static MTK_DPMAIF_DATA_PIT
PitFor (
  uint16_t Id,
  uint64_t Address,
  uint16_t Length
  )
{
  MTK_DPMAIF_DATA_PIT Pit;
  memset(&Pit, 0, sizeof(Pit));
  Pit.PacketType = 0;
  Pit.BufferType = MTK_DPMAIF_BUFFER_TYPE_REQUEST;
  Pit.CombinedBufferId = Id;
  Pit.DataAddress = Address;
  Pit.DataLength = Length;
  return Pit;
}

static void
TestDmaMask (
  void
  )
{
  MTK_DPMAIF_BAT_CORE Core;
  MTK_DPMAIF_BAT_SLOT Slots[4];
  MTK_DPMAIF_BAT_PLAN Plan;
  MTK_DPMAIF_BAT_PLAN Before;

  CHECK(MtkDpmaifBatInitialize(&Core, Slots, 4U) == MtkDpmaifRingSuccess);
  memset(&Plan, 0xa5, sizeof(Plan));
  Before = Plan;
  CHECK(MtkDpmaifBatPreparePost(&Core, 1U,
        MTK_DPMAIF_DMA_MASK_LIMIT - 4096U, 4096U, &Plan) ==
        MtkDpmaifRingSuccess);
  CHECK(Plan.DmaAddress == MTK_DPMAIF_DMA_MASK_LIMIT - 4096U &&
        Plan.BufferBytes == 4096U);

  Plan = Before;
  CHECK(MtkDpmaifBatPreparePost(&Core, 1U,
        MTK_DPMAIF_DMA_MASK_LIMIT - 4095U, 4096U, &Plan) ==
        MtkDpmaifRingInvalid);
  CHECK(memcmp(&Plan, &Before, sizeof(Plan)) == 0);
  CHECK(MtkDpmaifBatPreparePost(&Core, 1U,
        MTK_DPMAIF_DMA_MASK_LIMIT, 1U, &Plan) == MtkDpmaifRingInvalid);
  CHECK(memcmp(&Plan, &Before, sizeof(Plan)) == 0);
}

static void
TestPostAndClaim (
  void
  )
{
  MTK_DPMAIF_BAT_CORE Core;
  MTK_DPMAIF_BAT_SLOT Slots[8];
  MTK_DPMAIF_BAT_PLAN Plan;
  MTK_DPMAIF_BAT_PLAN BeforePlan;
  MTK_DPMAIF_DATA_PIT Pit;
  uint8_t BatBytes[8];
  MTK_DPMAIF_BAT DecodedBat;
  uint64_t Token = UINT64_C(0xdeadbeef);
  uint32_t Offset = 0xaaaaU, Length = 0xbbbbU, Index = 0xccccU;
  uint32_t Consumed = 0;

  memset(&Core, 0xa5, sizeof(Core));
  CHECK(MtkDpmaifBatInitialize(&Core, Slots, 1U) == MtkDpmaifRingInvalid);
  CHECK(Core.Capacity == UINT32_C(0xa5a5a5a5));
  CHECK(MtkDpmaifBatInitialize(&Core, NULL, 8U) == MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifBatInitialize(&Core, Slots, 8U) == MtkDpmaifRingSuccess);
  CHECK(Core.Capacity == 8U && Core.WriteIndex == 0U && Core.HardwareReadIndex == 0U);

  memset(&Plan, 0xa5, sizeof(Plan));
  BeforePlan = Plan;
  CHECK(MtkDpmaifBatPreparePost(&Core, 0, 0x1000U, 4096U, &Plan) ==
        MtkDpmaifRingInvalid);
  CHECK(memcmp(&Plan, &BeforePlan, sizeof(Plan)) == 0);
  CHECK(MtkDpmaifBatPreparePost(&Core, 1U, MTK_DPMAIF_DMA_ADDRESS_LIMIT-4U,
        8U, &Plan) == MtkDpmaifRingInvalid);
  CHECK(memcmp(&Plan, &BeforePlan, sizeof(Plan)) == 0);
  CHECK(MtkDpmaifBatPreparePost(&Core, 1U, 0x1000U, 4096U, &Plan) ==
        MtkDpmaifRingSuccess);
  CHECK(Plan.Index == 0U && Plan.NextIndex == 1U &&
        Plan.Descriptor.BufferAddress == 0x1000U &&
        Plan.Descriptor.Reserved == 0U);
  CHECK(MtkDpmaifEncodeBat(&Plan.Descriptor, BatBytes, sizeof(BatBytes)) ==
        MtkDpmaifSuccess);
  CHECK(MtkDpmaifDecodeBat(BatBytes, sizeof(BatBytes), &DecodedBat) ==
        MtkDpmaifSuccess);
  CHECK(DecodedBat.BufferAddress == Plan.DmaAddress &&
        DecodedBat.Reserved == 0U);
  CHECK(Core.WriteIndex == 0U && Slots[0].State == MtkDpmaifBatFree);
  BeforePlan = Plan;
  Plan.Descriptor.Reserved = 1U;
  CHECK(MtkDpmaifBatCommitPost(&Core, &Plan, &Index) == MtkDpmaifRingInvalid);
  CHECK(Core.WriteIndex == 0U && Slots[0].State == MtkDpmaifBatFree);
  Plan = BeforePlan;
  CHECK(MtkDpmaifBatCommitPost(&Core, &Plan, &Index) == MtkDpmaifRingSuccess);
  CHECK(Index == 1U && Core.WriteIndex == 1U &&
        Slots[0].State == MtkDpmaifBatPosted && Slots[0].Token == 1U);

  Pit = PitFor(0U, 0x0fffU, 64U);
  CHECK(MtkDpmaifBatClaim(&Core, &Pit, &Token, &Offset, &Length) ==
        MtkDpmaifRingInvalid);
  CHECK(Token == UINT64_C(0xdeadbeef) && Offset == 0xaaaaU && Length == 0xbbbbU);
  Pit = PitFor(0U, 0x1ff0U, 32U);
  CHECK(MtkDpmaifBatClaim(&Core, &Pit, &Token, &Offset, &Length) ==
        MtkDpmaifRingInvalid);
  Pit = PitFor(0U, 0x1100U, 256U);
  Pit.BufferType = MTK_DPMAIF_BUFFER_TYPE_FRAGMENT;
  CHECK(MtkDpmaifBatClaim(&Core, &Pit, &Token, &Offset, &Length) ==
        MtkDpmaifRingInvalid);
  Pit.BufferType = MTK_DPMAIF_BUFFER_TYPE_REQUEST;
  CHECK(MtkDpmaifBatClaim(&Core, &Pit, &Token, &Offset, &Length) ==
        MtkDpmaifRingSuccess);
  CHECK(Token == 1U && Offset == 0x100U && Length == 256U &&
        Slots[0].State == MtkDpmaifBatInFlight);
  CHECK(MtkDpmaifBatClaim(&Core, &Pit, &Token, &Offset, &Length) ==
        MtkDpmaifRingStale);
  CHECK(MtkDpmaifBatReturn(&Core, 0U, 2U) == MtkDpmaifRingStale);
  CHECK(MtkDpmaifBatReturn(&Core, 0U, 1U) == MtkDpmaifRingSuccess);
  CHECK(Slots[0].State == MtkDpmaifBatFree && Slots[0].Token == 0U);
  CHECK(MtkDpmaifBatReturn(&Core, 0U, 1U) == MtkDpmaifRingStale);

  CHECK(MtkDpmaifBatObserveHardwareRead(&Core, 1U, &Consumed) ==
        MtkDpmaifRingSuccess);
  CHECK(Consumed == 1U && Core.HardwareReadIndex == 1U);
  CHECK(MtkDpmaifBatObserveHardwareRead(&Core, 3U, &Consumed) ==
        MtkDpmaifRingStale);
  CHECK(Core.HardwareReadIndex == 1U);
}

static void
TestInitialTable (
  void
  )
{
  MTK_DPMAIF_BAT_CORE Core, BeforeCore;
  MTK_DPMAIF_BAT_SLOT Slots[4], BeforeSlots[4];
  uint64_t Addresses[3] = {
    UINT64_C(0x10000), UINT64_C(0x20000), UINT64_C(0x30000)
  };
  uint8_t Table[4U * MTK_DPMAIF_BAT_BYTES];
  uint8_t BeforeTable[sizeof(Table)];
  MTK_DPMAIF_BAT Descriptor;
  uint32_t Posted = UINT32_C(0xdeadbeef);

  memset(&Core, 0xa5, sizeof(Core));
  memset(Slots, 0x5a, sizeof(Slots));
  memset(Table, 0x3c, sizeof(Table));
  BeforeCore = Core;
  memcpy(BeforeSlots, Slots, sizeof(Slots));
  memcpy(BeforeTable, Table, sizeof(Table));

  CHECK(MtkDpmaifBatPostInitialBuffers(&Core, Slots, 4U, Addresses, 3U,
        128U, 128U, Table, sizeof(Table) - 1U, &Posted) ==
        MtkDpmaifRingNoSpace);
  CHECK(memcmp(&Core, &BeforeCore, sizeof(Core)) == 0 &&
        memcmp(Slots, BeforeSlots, sizeof(Slots)) == 0 &&
        memcmp(Table, BeforeTable, sizeof(Table)) == 0 &&
        Posted == UINT32_C(0xdeadbeef));

  Addresses[1] += 1U;
  CHECK(MtkDpmaifBatPostInitialBuffers(&Core, Slots, 4U, Addresses, 3U,
        128U, 128U, Table, sizeof(Table), &Posted) ==
        MtkDpmaifRingInvalid);
  CHECK(memcmp(&Core, &BeforeCore, sizeof(Core)) == 0 &&
        memcmp(Slots, BeforeSlots, sizeof(Slots)) == 0 &&
        memcmp(Table, BeforeTable, sizeof(Table)) == 0 &&
        Posted == UINT32_C(0xdeadbeef));

  Addresses[1] -= 1U;
  CHECK(MtkDpmaifBatPostInitialBuffers(&Core, Slots, 4U, Addresses, 3U,
        128U, 128U, Table, sizeof(Table), &Posted) ==
        MtkDpmaifRingSuccess);
  CHECK(Posted == 3U && Core.Capacity == 4U &&
        Core.HardwareReadIndex == 0U && Core.WriteIndex == 3U);
  CHECK(Slots[0].State == MtkDpmaifBatPosted &&
        Slots[0].Token == 1U && Slots[0].DmaAddress == Addresses[0] &&
        Slots[1].Token == 2U && Slots[1].DmaAddress == Addresses[1] &&
        Slots[2].Token == 3U && Slots[2].DmaAddress == Addresses[2] &&
        Slots[3].State == MtkDpmaifBatFree);
  CHECK(MtkDpmaifDecodeBat(Table, MTK_DPMAIF_BAT_BYTES, &Descriptor) ==
        MtkDpmaifSuccess && Descriptor.BufferAddress == Addresses[0]);
  CHECK(MtkDpmaifDecodeBat(Table + 2U * MTK_DPMAIF_BAT_BYTES,
        MTK_DPMAIF_BAT_BYTES, &Descriptor) == MtkDpmaifSuccess &&
        Descriptor.BufferAddress == Addresses[2]);
  CHECK(memcmp(Table + 3U * MTK_DPMAIF_BAT_BYTES,
        (uint8_t[MTK_DPMAIF_BAT_BYTES]){0}, MTK_DPMAIF_BAT_BYTES) == 0);
}

static void
TestPostPipelineAndBounds (
  void
  )
{
  MTK_DPMAIF_BAT_CORE Core;
  MTK_DPMAIF_BAT_SLOT Slots[4];
  MTK_DPMAIF_BAT_PLAN Plan;
  MTK_DPMAIF_DATA_PIT Pit;
  uint64_t Token = 0;
  uint32_t Offset = 0, Length = 0;
  uint32_t WriteIndex = 0;
  uint32_t Consumed = 0;

  CHECK(MtkDpmaifBatInitialize(&Core, Slots, 4U) == MtkDpmaifRingSuccess);
  for (uint64_t Id = 1; Id <= 3; ++Id) {
    CHECK(MtkDpmaifBatPreparePost(&Core, Id, 0x100000U + (Id * 0x1000U),
        2048U, &Plan) == MtkDpmaifRingSuccess);
    CHECK(MtkDpmaifBatCommitPost(&Core, &Plan, &WriteIndex) ==
          MtkDpmaifRingSuccess);
  }
  CHECK(WriteIndex == 3U);
  CHECK(MtkDpmaifBatPreparePost(&Core, 4U, 0x104000U, 2048U, &Plan) ==
        MtkDpmaifRingNoSpace);
  CHECK(MtkDpmaifBatObserveHardwareRead(&Core, 2U, &Consumed) ==
        MtkDpmaifRingSuccess);
  CHECK(Consumed == 2U);

  Pit = PitFor(0U, 0x101080U, 1024U);
  CHECK(MtkDpmaifBatClaim(&Core, &Pit, &Token, &Offset, &Length) ==
        MtkDpmaifRingSuccess);
  CHECK(Token == 1U && Offset == 128U && Length == 1024U);
  Pit = PitFor(1U, 0x102100U, 512U);
  CHECK(MtkDpmaifBatClaim(&Core, &Pit, &Token, &Offset, &Length) ==
        MtkDpmaifRingSuccess);
  CHECK(Token == 2U && Offset == 256U && Length == 512U);
  CHECK(MtkDpmaifBatReturn(&Core, 0U, 1U) == MtkDpmaifRingSuccess);
  CHECK(MtkDpmaifBatReturn(&Core, 1U, 2U) == MtkDpmaifRingSuccess);

  CHECK(MtkDpmaifBatPreparePost(&Core, 4U, 0x104000U, 2048U, &Plan) ==
        MtkDpmaifRingSuccess);
  CHECK(Plan.Index == 3U && Plan.NextIndex == 0U);
  CHECK(MtkDpmaifBatCommitPost(&Core, &Plan, &WriteIndex) ==
        MtkDpmaifRingSuccess);
  CHECK(WriteIndex == 0U && Slots[3].State == MtkDpmaifBatPosted);
}

int
main (
  void
  )
{
  TestDmaMask();
  TestPostAndClaim();
  TestInitialTable();
  TestPostPipelineAndBounds();
  if (Failure != 0) {
    fprintf(stderr, "DpmaifBatCoreTest failed at line %u after %u checks\n",
            Failure, Checks);
    return (int)Failure;
  }
  printf("DPMAIF BAT ownership core: %u source/lifetime checks passed\n", Checks);
  return 0;
}
