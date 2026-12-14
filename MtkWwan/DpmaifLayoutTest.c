/* SPDX-License-Identifier: GPL-2.0-only */
#include "DpmaifLayout.h"
#include "DpmaifDma.h"
#include "DpmaifDescriptor.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(Expression) do { \
  ++Checks; \
  if (!(Expression) && Failure == 0U) Failure = __LINE__; \
} while (0)

static MTK_DPMAIF_QUEUE_COUNTS
StockCounts(void)
{
  MTK_DPMAIF_QUEUE_COUNTS C;
  memset(&C, 0, sizeof(C));
  /* MT6789 DT omits dl_bat_entry_size: stock v3 default 16384; PIT doubles it. */
  C.PitEntries = 32768U;
  C.PitEntryBytes = MTK_DPMAIF_DATA_PIT_BYTES;
  C.RequestBatEntries = 16384U;
  C.FragmentBatEntries = 16384U;
  C.FragmentEnabled = 1U;
  for (unsigned I=0U; I<MTK_DPMAIF_HW_TX_QUEUES; ++I)
    C.TxDrbEntries[I] = 2048U;
  return C;
}

static MTK_DPMAIF_QUEUE_ADDRESSES
StockAddresses(void)
{
  MTK_DPMAIF_QUEUE_ADDRESSES A;
  memset(&A, 0, sizeof(A));
  A.PitAddress=UINT64_C(0x80000000);
  A.RequestBatAddress=UINT64_C(0x81000000);
  A.FragmentBatAddress=UINT64_C(0x82000000);
  for (unsigned I=0U; I<MTK_DPMAIF_HW_TX_QUEUES; ++I)
    A.TxDrbAddress[I]=UINT64_C(0x83000000)+(uint64_t)I*0x4000U;
  return A;
}

static void
TestStockLayout(void)
{
  MTK_DPMAIF_QUEUE_COUNTS C=StockCounts();
  MTK_DPMAIF_QUEUE_ADDRESSES A=StockAddresses();
  MTK_DPMAIF_QUEUE_MEMORY_SIZES Sizes, SizesBefore;
  MTK_DPMAIF_QUEUE_LAYOUT Layout, Before;
  MTK_DPMAIF_HW_OP Ops[MTK_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count=0U;

  CHECK(MtkDpmaifQueueMemorySizes(&C,&Sizes)==MtkDpmaifRingSuccess);
  CHECK(Sizes.PitBytes==524288U);
  CHECK(Sizes.RequestBatBytes==131072U);
  CHECK(Sizes.FragmentBatBytes==131072U);
  for (unsigned I=0U; I<MTK_DPMAIF_HW_TX_QUEUES; ++I)
    CHECK(Sizes.TxDrbBytes[I]==16384U);
  CHECK(Sizes.TotalBytes==851968U);

  memset(&Layout,0xa5,sizeof(Layout));
  CHECK(MtkDpmaifBuildQueueLayout(&C,&A,&Layout)==MtkDpmaifRingSuccess);
  CHECK(Layout.BytesUsed==Sizes.TotalBytes);
  CHECK(Layout.Queues.PitAddress==A.PitAddress &&
        Layout.Queues.RequestBatAddress==A.RequestBatAddress &&
        Layout.Queues.FragmentBatAddress==A.FragmentBatAddress);
  for (unsigned I=0U; I<MTK_DPMAIF_HW_TX_QUEUES; ++I)
    CHECK(Layout.Queues.TxDrbAddress[I]==A.TxDrbAddress[I]);
  CHECK(MtkDpmaifBuildQueueInitPlan(&Layout.Queues,Ops,
      MTK_DPMAIF_HW_MAX_PLAN_OPS,&Count)==MtkDpmaifRingSuccess);

  Before=Layout;
  A.RequestBatAddress=A.PitAddress+64U;
  CHECK(MtkDpmaifBuildQueueLayout(&C,&A,&Layout)==MtkDpmaifRingInvalid);
  CHECK(memcmp(&Layout,&Before,sizeof(Layout))==0);
  A=StockAddresses();
  A.PitAddress++;
  CHECK(MtkDpmaifBuildQueueLayout(&C,&A,&Layout)==MtkDpmaifRingInvalid);
  CHECK(memcmp(&Layout,&Before,sizeof(Layout))==0);
  A=StockAddresses();
  A.TxDrbAddress[3]=MTK_DPMAIF_DMA_MASK_LIMIT-Sizes.TxDrbBytes[3]+64U;
  CHECK(MtkDpmaifBuildQueueLayout(&C,&A,&Layout)==MtkDpmaifRingInvalid);
  CHECK(memcmp(&Layout,&Before,sizeof(Layout))==0);

  SizesBefore=Sizes;
  C.PitEntries=0U;
  CHECK(MtkDpmaifQueueMemorySizes(&C,&Sizes)==MtkDpmaifRingInvalid);
  CHECK(memcmp(&Sizes,&SizesBefore,sizeof(Sizes))==0);
  C=StockCounts();
  C.TxDrbEntries[3]=UINT32_MAX;
  CHECK(MtkDpmaifQueueMemorySizes(&C,&Sizes)==MtkDpmaifRingInvalid);
  CHECK(memcmp(&Sizes,&SizesBefore,sizeof(Sizes))==0);
}

static void
TestV1Layout(void)
{
  MTK_DPMAIF_QUEUE_COUNTS C = StockCounts();
  MTK_DPMAIF_QUEUE_ADDRESSES A = StockAddresses();
  MTK_DPMAIF_QUEUE_MEMORY_SIZES Sizes;
  MTK_DPMAIF_QUEUE_LAYOUT Layout;

  C.PitEntries = MTK_DPMAIF_V1_PIT_ENTRIES;
  C.PitEntryBytes = MTK_DPMAIF_V1_PIT_ENTRY_BYTES;
  C.RequestBatEntries = MTK_DPMAIF_V1_BAT_ENTRIES;
  C.FragmentBatEntries = MTK_DPMAIF_V1_BAT_ENTRIES;
  CHECK(MtkDpmaifQueueMemorySizes(&C, &Sizes) == MtkDpmaifRingSuccess);
  CHECK(Sizes.PitBytes == 24576U && Sizes.TotalBytes == 106496U);
  A.RequestBatAddress = A.PitAddress + 24576U;
  CHECK(MtkDpmaifBuildQueueLayout(&C, &A, &Layout) == MtkDpmaifRingSuccess);
  CHECK(Layout.Queues.PitEntries == 2048U && Layout.Sizes.PitBytes == 24576U);
  A.RequestBatAddress -= 64U;
  CHECK(MtkDpmaifBuildQueueLayout(&C, &A, &Layout) == MtkDpmaifRingInvalid);
  C.PitEntryBytes = 8U;
  CHECK(MtkDpmaifQueueMemorySizes(&C, &Sizes) == MtkDpmaifRingInvalid);
}

static void
TestOptionalFragment(void)
{
  MTK_DPMAIF_QUEUE_COUNTS C=StockCounts();
  MTK_DPMAIF_QUEUE_ADDRESSES A=StockAddresses();
  MTK_DPMAIF_QUEUE_LAYOUT Layout;
  MTK_DPMAIF_QUEUE_MEMORY_SIZES Sizes;

  C.FragmentEnabled=0U;
  C.FragmentBatEntries=0U;
  A.FragmentBatAddress=0U;
  CHECK(MtkDpmaifQueueMemorySizes(&C,&Sizes)==MtkDpmaifRingSuccess);
  CHECK(Sizes.FragmentBatBytes==0U && Sizes.TotalBytes==720896U);
  CHECK(MtkDpmaifBuildQueueLayout(&C,&A,&Layout)==MtkDpmaifRingSuccess);
  CHECK(Layout.Queues.FragmentBatAddress==0U &&
        Layout.Queues.FragmentBatEntries==0U &&
        Layout.Queues.FragmentEnabled==0U);
  A.FragmentBatAddress=UINT64_C(0x82000000);
  CHECK(MtkDpmaifBuildQueueLayout(&C,&A,&Layout)==MtkDpmaifRingInvalid);
}

int
main(void)
{
  TestStockLayout();
  TestV1Layout();
  TestOptionalFragment();
  if (Failure != 0U) {
    fprintf(stderr,"DpmaifLayoutTest failed at line %u after %u checks\n",
        Failure,Checks);
    return (int)Failure;
  }
  printf("DPMAIF table sizes and separate DMA-buffer ranges: %u checks passed\n",
      Checks);
  return 0;
}
