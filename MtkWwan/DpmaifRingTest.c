/* SPDX-License-Identifier: GPL-2.0-only */
#include "DpmaifRing.h"
#include <stdio.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static void
TestArithmetic (
  void
  )
{
  uint32_t Count = 0xaaaaU;
  uint32_t Next = 0xbbbbU;

  CHECK(MtkDpmaifRingReadable(8, 6, 2, &Count) == MtkDpmaifRingSuccess);
  CHECK(Count == 4U);
  CHECK(MtkDpmaifRingWritable(8, 6, 2, &Count) == MtkDpmaifRingSuccess);
  CHECK(Count == 3U);
  CHECK(MtkDpmaifRingAdvance(8, 7, 3, &Next) == MtkDpmaifRingSuccess);
  CHECK(Next == 2U);
  Count = 0xaaaaU;
  CHECK(MtkDpmaifRingReadable(1, 0, 0, &Count) == MtkDpmaifRingInvalid);
  CHECK(Count == 0xaaaaU);
  CHECK(MtkDpmaifRingWritable(8, 8, 0, &Count) == MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifRingAdvance(8, 8, 1, &Next) == MtkDpmaifRingInvalid);
  CHECK(Next == 2U);
  CHECK(MtkDpmaifRingAdvance(8, 0, 9, &Next) == MtkDpmaifRingInvalid);
  CHECK(Next == 2U);
  CHECK(MtkDpmaifRingReadable(8, 0, 0, NULL) == MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifRingWritable(8, 0, 0, NULL) == MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifRingAdvance(8, 0, 0, NULL) == MtkDpmaifRingInvalid);
}

static void
TestRxRing (
  void
  )
{
  MTK_DPMAIF_RX_RING Ring;
  MTK_DPMAIF_RX_RING Before;
  uint32_t Available = 0xaaaaU;
  uint32_t Index = 0xbbbbU;

  CHECK(MtkDpmaifRxRingInitialize(&Ring, 1) == MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifRxRingInitialize(NULL, 8) == MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifRxRingInitialize(&Ring, 8) == MtkDpmaifRingSuccess);
  CHECK(Ring.Capacity == 8U && Ring.HardwareWriteIndex == 0U &&
        Ring.ReadIndex == 0U && Ring.ReleaseIndex == 0U);
  CHECK(MtkDpmaifRxRingAvailable(&Ring, &Available) == MtkDpmaifRingSuccess);
  CHECK(Available == 0U);
  Before = Ring;
  CHECK(MtkDpmaifRxRingObserveHardwareWrite(&Ring, 3, &Available) ==
        MtkDpmaifRingSuccess);
  CHECK(Available == 3U && Ring.HardwareWriteIndex == 3U);
  CHECK(MtkDpmaifRxRingObserveHardwareWrite(&Ring, 1, &Available) ==
        MtkDpmaifRingStale);
  CHECK(Ring.HardwareWriteIndex == 3U);
  CHECK(MtkDpmaifRxRingConsume(&Ring, 2, &Index) == MtkDpmaifRingSuccess);
  CHECK(Index == 2U && Ring.ReadIndex == 2U);
  CHECK(MtkDpmaifRxRingRelease(&Ring, 1, &Index) == MtkDpmaifRingSuccess);
  CHECK(Index == 1U && Ring.ReleaseIndex == 1U);
  Before = Ring;
  CHECK(MtkDpmaifRxRingRelease(&Ring, 2, &Index) == MtkDpmaifRingStale);
  CHECK(Ring.ReleaseIndex == Before.ReleaseIndex && Index == 1U);
  CHECK(MtkDpmaifRxRingRelease(&Ring, 1, &Index) == MtkDpmaifRingSuccess);
  CHECK(Index == 2U && Ring.ReleaseIndex == 2U);
  CHECK(MtkDpmaifRxRingObserveHardwareWrite(&Ring, 1, &Available) ==
        MtkDpmaifRingSuccess);
  CHECK(Available == 7U);
  CHECK(MtkDpmaifRxRingConsume(&Ring, 8, &Index) == MtkDpmaifRingStale);
  CHECK(Ring.ReadIndex == 2U);
  CHECK(MtkDpmaifRxRingConsume(&Ring, 7, &Index) == MtkDpmaifRingSuccess);
  CHECK(Index == 1U && Ring.ReadIndex == 1U);
  CHECK(MtkDpmaifRxRingRelease(&Ring, 7, &Index) == MtkDpmaifRingSuccess);
  CHECK(Index == 1U && Ring.ReleaseIndex == 1U);
  Before = Ring;
  CHECK(MtkDpmaifRxRingObserveHardwareWrite(&Ring, 8, &Available) ==
        MtkDpmaifRingInvalid);
  CHECK(Ring.HardwareWriteIndex == Before.HardwareWriteIndex);
}

static void
TestTxRing (
  void
  )
{
  MTK_DPMAIF_TX_RING Ring;
  MTK_DPMAIF_TX_RING Before;
  uint32_t FreeSlots = 0;
  uint32_t Start = 0xaaaaU;
  uint32_t Next = 0xbbbbU;
  uint32_t Completed = 0;
  uint32_t Release = 0;

  CHECK(MtkDpmaifTxRingInitialize(&Ring, 0) == MtkDpmaifRingInvalid);
  CHECK(MtkDpmaifTxRingInitialize(&Ring, 8) == MtkDpmaifRingSuccess);
  CHECK(MtkDpmaifTxRingObserveHardwareRead(&Ring, 1, &Completed) ==
        MtkDpmaifRingStale);
  CHECK(Ring.HardwareReadIndex == 0U);
  CHECK(MtkDpmaifTxRingFreeSlots(&Ring, &FreeSlots) == MtkDpmaifRingSuccess);
  CHECK(FreeSlots == 7U);
  CHECK(MtkDpmaifTxRingReserve(&Ring, 7, &Start, &Next) == MtkDpmaifRingSuccess);
  CHECK(Start == 0U && Next == 7U && Ring.WriteIndex == 0U);
  CHECK(MtkDpmaifTxRingCommit(&Ring, Start, 7, &Next) == MtkDpmaifRingSuccess);
  CHECK(Next == 7U && Ring.WriteIndex == 7U);
  CHECK(MtkDpmaifTxRingFreeSlots(&Ring, &FreeSlots) == MtkDpmaifRingSuccess);
  CHECK(FreeSlots == 0U);
  Before = Ring;
  CHECK(MtkDpmaifTxRingReserve(&Ring, 1, &Start, &Next) == MtkDpmaifRingNoSpace);
  CHECK(Start == 0U && Next == 7U && Ring.WriteIndex == Before.WriteIndex);
  CHECK(MtkDpmaifTxRingObserveHardwareRead(&Ring, 3, &Completed) ==
        MtkDpmaifRingSuccess);
  CHECK(Completed == 3U && Ring.HardwareReadIndex == 3U);
  CHECK(MtkDpmaifTxRingRelease(&Ring, 3, &Release) == MtkDpmaifRingSuccess);
  CHECK(Release == 3U && Ring.ReleaseIndex == 3U);
  CHECK(MtkDpmaifTxRingFreeSlots(&Ring, &FreeSlots) == MtkDpmaifRingSuccess);
  CHECK(FreeSlots == 3U);
  CHECK(MtkDpmaifTxRingReserve(&Ring, 3, &Start, &Next) == MtkDpmaifRingSuccess);
  CHECK(Start == 7U && Next == 2U);
  CHECK(MtkDpmaifTxRingCommit(&Ring, Start + 1U, 3, &Release) ==
        MtkDpmaifRingStale);
  CHECK(Ring.WriteIndex == 7U);
  CHECK(MtkDpmaifTxRingCommit(&Ring, Start, 3, &Release) ==
        MtkDpmaifRingSuccess);
  CHECK(Release == 2U && Ring.WriteIndex == 2U);
  CHECK(MtkDpmaifTxRingObserveHardwareRead(&Ring, 7, &Completed) ==
        MtkDpmaifRingSuccess);
  CHECK(Completed == 4U);
  CHECK(MtkDpmaifTxRingRelease(&Ring, 4, &Release) == MtkDpmaifRingSuccess);
  CHECK(Release == 7U);
  Before = Ring;
  CHECK(MtkDpmaifTxRingObserveHardwareRead(&Ring, 3, &Completed) ==
        MtkDpmaifRingStale);
  CHECK(Ring.HardwareReadIndex == Before.HardwareReadIndex);
  CHECK(MtkDpmaifTxRingObserveHardwareRead(&Ring, 2, &Completed) ==
        MtkDpmaifRingSuccess);
  CHECK(Completed == 3U);
  CHECK(MtkDpmaifTxRingRelease(&Ring, 3, &Release) == MtkDpmaifRingSuccess);
  CHECK(Release == 2U);
  Before = Ring;
  CHECK(MtkDpmaifTxRingObserveHardwareRead(&Ring, 8, &Completed) ==
        MtkDpmaifRingInvalid);
  CHECK(Ring.HardwareReadIndex == Before.HardwareReadIndex);
  CHECK(MtkDpmaifTxRingRelease(&Ring, 1, &Release) == MtkDpmaifRingStale);
  CHECK(Ring.ReleaseIndex == Before.ReleaseIndex);
}

int
main (
  void
  )
{
  TestArithmetic();
  TestRxRing();
  TestTxRing();
  if (Failure != 0) {
    fprintf(stderr, "DpmaifRingTest failed at line %u after %u checks\n",
            Failure, Checks);
    return (int)Failure;
  }
  printf("DPMAIF ring lifecycle: %u source-semantics checks passed\n", Checks);
  return 0;
}
