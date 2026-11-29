/* SPDX-License-Identifier: GPL-2.0-only */
#include "DpmaifHwCore.h"
#include "DpmaifDma.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static T70_DPMAIF_QUEUE_CONFIG ValidConfig(void)
{
  T70_DPMAIF_QUEUE_CONFIG C;
  memset(&C, 0, sizeof(C));
  C.PitAddress = 0x20000U; C.PitEntries = 256U;
  C.RequestBatAddress = 0x30000U; C.RequestBatEntries = 1024U;
  C.RequestBatPostedEntries = 1023U;
  C.FragmentBatAddress = 0x40000U; C.FragmentBatEntries = 1024U;
  C.FragmentBatPostedEntries = 1023U;
  C.FragmentEnabled = 1U;
  for (uint32_t I=0;I<T70_DPMAIF_HW_TX_QUEUES;I++) {
    C.TxDrbAddress[I] = 0x50000U + ((uint64_t)I * 0x4000U);
    C.TxDrbEntries[I] = 2048U;
  }
  return C;
}

typedef struct {
  uint32_t Registers[4][1024];
  uint8_t LastRegion;
  uint32_t LastOffset;
  unsigned Reads, Writes, PollSteps;
  unsigned ClearPeriod;
  uint32_t ClearMask;
  int CancelPoll, FailRead, FailWrite, AutoComplete;
} MOCK_HW;

static int MockRead32(void *Context, uint8_t Region, uint32_t Offset,
                      uint32_t *Value)
{
  MOCK_HW *M=(MOCK_HW *)Context;
  if (M->FailRead || Region>=4U || Offset>=0x1000U || (Offset&3U)!=0U ||
      Value==NULL) return 0;
  M->Reads++;
  M->LastRegion=Region;
  M->LastOffset=Offset;
  *Value=M->Registers[Region][Offset/4U];
  return 1;
}

static int MockWrite32(void *Context, uint8_t Region, uint32_t Offset,
                       uint32_t Value)
{
  MOCK_HW *M=(MOCK_HW *)Context;
  if (M->FailWrite || Region>=4U || Offset>=0x1000U || (Offset&3U)!=0U)
    return 0;
  M->Writes++;
  M->Registers[Region][Offset/4U]=Value;
  return 1;
}

static int MockPollStep(void *Context)
{
  MOCK_HW *M=(MOCK_HW *)Context;
  M->PollSteps++;
  if (M->CancelPoll) return 0;
  if (M->ClearPeriod!=0U && (M->PollSteps%M->ClearPeriod)==0U)
    M->Registers[M->LastRegion][M->LastOffset/4U]&=~M->ClearMask;
  if (M->AutoComplete && M->LastRegion==T70DpmaifHwRegionPdUl) {
    if (M->LastOffset==0x494U) M->Registers[M->LastRegion][M->LastOffset/4U]&=~1U;
    if (M->LastOffset==0x120U || M->LastOffset==0x100U || M->LastOffset==0x104U)
      M->Registers[M->LastRegion][M->LastOffset/4U]&=~(1U<<31);
    if (M->LastOffset==0x490U) M->Registers[M->LastRegion][M->LastOffset/4U]&=~1U;
  }
  return 1;
}

static void TestApplyPlanWithFakeMmio(void)
{
  T70_DPMAIF_QUEUE_CONFIG C=ValidConfig();
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count=0U;
  MOCK_HW M;
  T70_DPMAIF_HW_IO Io;
  memset(&M,0,sizeof(M));
  M.ClearPeriod=2U;
  M.ClearMask=1U<<31;
  Io.Context=&M; Io.Read32=MockRead32; Io.Write32=MockWrite32;
  Io.PollStep=MockPollStep;
  CHECK(T70DpmaifBuildQueueInitPlan(&C,Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingSuccess);
  M.Registers[T70DpmaifHwRegionPdUl][0xc00U/4U]=0xa5a500ffU;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,Count,&Io)==T70DpmaifHwExecSuccess);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0xc00U/4U]==0x00010440U);
  CHECK(M.PollSteps==6U && M.Reads>0U && M.Writes>0U);

  M.ClearPeriod=0U;
  M.PollSteps=0U; M.Reads=0U; M.Writes=0U;
  Io.PollStep=NULL;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,Count,&Io)==T70DpmaifHwExecInvalid);
}

static void TestStartupPlans(void)
{
  static const uint32_t ExpectedRemaps[8] = {
    0x08520c81U, 0x08b22487U, 0x09123c8dU, 0x09725493U,
    0x09d26c99U, 0x0a22809fU, 0U, 0U
  };
  T70_DPMAIF_MODEM_MEMORY Memory;
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Before[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count=0U;
  size_t I;

  Memory.ModemMemoryBase=0x80000000U;
  Memory.ModemMemoryBytes=0x20000000U;
  memset(Ops,0x5a,sizeof(Ops));
  CHECK(T70DpmaifBuildCommonInitPlan(&Memory,Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingSuccess);
  CHECK(Count==13U);
  CHECK(Ops[0].Region==T70DpmaifHwRegionPdUl &&
        Ops[0].Kind==T70DpmaifHwUpdate && Ops[0].Offset==0x494U &&
        Ops[0].Mask==1U && Ops[0].Value==1U);
  CHECK(Ops[1].Kind==T70DpmaifHwPollClear &&
        Ops[1].Offset==0x494U && Ops[1].Mask==1U);
  CHECK(Ops[2].Kind==T70DpmaifHwWrite &&
        Ops[2].Offset==0x468U && Ops[2].Value==0x7fU);
  for (I=0U;I<8U;I++) {
    CHECK(Ops[3U+I].Region==T70DpmaifHwRegionPdUl &&
          Ops[3U+I].Kind==T70DpmaifHwWrite &&
          Ops[3U+I].Offset==0xe0cU+(uint32_t)I*4U &&
          Ops[3U+I].Value==ExpectedRemaps[I]);
  }
  CHECK(Ops[11].Region==T70DpmaifHwRegionAoUl &&
        Ops[11].Offset==0x08cU && Ops[11].Value==0x18600U);
  CHECK(Ops[12].Region==T70DpmaifHwRegionPdUl &&
        Ops[12].Offset==0x1a8U && Ops[12].Value==0xffU);

  memcpy(Before,Ops,sizeof(Ops));
  Count=0xaaaU;
  Memory.ModemMemoryBytes=0x1fffffffU;
  CHECK(T70DpmaifBuildCommonInitPlan(&Memory,Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  CHECK(memcmp(Ops,Before,sizeof(Ops))==0 && Count==0xaaaU);
  Memory.ModemMemoryBytes=0x20000000U;
  CHECK(T70DpmaifBuildCommonInitPlan(&Memory,Ops,1U,&Count)==
        T70DpmaifRingNoSpace);
  CHECK(memcmp(Ops,Before,sizeof(Ops))==0 && Count==0xaaaU);

  CHECK(T70DpmaifBuildInterruptInitPlan(Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingSuccess);
  CHECK(Count==10U);
  CHECK(Ops[0].Region==T70DpmaifHwRegionPdUl &&
        Ops[0].Offset==0x400U && Ops[0].Value==UINT32_MAX);
  CHECK(Ops[1].Region==T70DpmaifHwRegionAoUl &&
        Ops[1].Offset==0x084U && Ops[1].Value==0x01fffc1fU);
  CHECK(Ops[2].Offset==0x088U && Ops[2].Value==~0x01fffc1fU);
  CHECK(Ops[3].Kind==T70DpmaifHwPollMaskedNotEqual &&
        Ops[3].Offset==0x080U && Ops[3].Mask==0x01fffc1fU &&
        Ops[3].Value==0x01fffc1fU);
  CHECK(Ops[5].Offset==0x094U && Ops[5].Value==0x43U);
  CHECK(Ops[6].Offset==0x098U && Ops[6].Value==~0x43U);
  CHECK(Ops[7].Kind==T70DpmaifHwPollMaskedNotEqual &&
        Ops[7].Offset==0x090U && Ops[7].Mask==0x43U);
  CHECK(Ops[8].Region==T70DpmaifHwRegionPdUl &&
        Ops[8].Offset==0x460U && Ops[8].Value==UINT32_MAX);
  CHECK(Ops[9].Region==T70DpmaifHwRegionAoUl &&
        Ops[9].Offset==0x09cU && Ops[9].Value==1U);

  CHECK(T70DpmaifBuildInitDonePlan(Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingSuccess);
  CHECK(Count==4U);
  CHECK(Ops[0].Region==T70DpmaifHwRegionPdUl &&
        Ops[0].Offset==0x490U && Ops[0].Kind==T70DpmaifHwUpdate);
  CHECK(Ops[1].Kind==T70DpmaifHwPollClear &&
        Ops[1].Offset==0x490U && Ops[1].Mask==1U);
  CHECK(Ops[2].Region==T70DpmaifHwRegionAoUl &&
        Ops[2].Offset==0U && Ops[2].Value==1U);
  CHECK(Ops[3].Region==T70DpmaifHwRegionAoUl &&
        Ops[3].Offset==0x400U && Ops[3].Value==1U);
}

static void TestApplyMaskedPoll(void)
{
  MOCK_HW M;
  T70_DPMAIF_HW_IO Io;
  T70_DPMAIF_HW_OP Op;
  memset(&M,0,sizeof(M));
  M.ClearPeriod=1U;
  M.ClearMask=1U;
  Io.Context=&M; Io.Read32=MockRead32; Io.Write32=MockWrite32;
  Io.PollStep=MockPollStep;
  memset(&Op,0,sizeof(Op));
  Op.Region=T70DpmaifHwRegionAoUl;
  Op.Kind=T70DpmaifHwPollMaskedNotEqual;
  Op.Mask=3U; Op.Value=3U; Op.PollLimit=2U;
  M.Registers[T70DpmaifHwRegionAoUl][0]=3U;
  CHECK(T70DpmaifApplyQueueInitPlan(&Op,1U,&Io)==T70DpmaifHwExecSuccess);
  CHECK(M.Reads==2U && M.PollSteps==1U);
}

static void TestApplyPlanFailures(void)
{
  MOCK_HW M;
  T70_DPMAIF_HW_IO Io;
  T70_DPMAIF_HW_OP Ops[2];
  memset(&M,0,sizeof(M));
  Io.Context=&M; Io.Read32=MockRead32; Io.Write32=MockWrite32;
  Io.PollStep=MockPollStep;

  memset(Ops,0,sizeof(Ops));
  Ops[0].Region=T70DpmaifHwRegionAoUl;
  Ops[0].Kind=T70DpmaifHwWrite;
  Ops[0].Mask=UINT32_MAX;
  Ops[0].Value=7U;
  Ops[1]=Ops[0];
  Ops[1].Offset=0x1001U;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,2U,&Io)==T70DpmaifHwExecInvalid);
  CHECK(M.Writes==0U);

  memset(Ops,0,sizeof(Ops));
  Ops[0].Region=T70DpmaifHwRegionPdUl;
  Ops[0].Kind=T70DpmaifHwPollClear;
  Ops[0].Mask=1U<<31;
  Ops[0].PollLimit=T70_DPMAIF_HW_POLL_LIMIT+1U;
  M.Registers[T70DpmaifHwRegionPdUl][0]=1U<<31;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,1U,&Io)==T70DpmaifHwExecInvalid);
  CHECK(M.Reads==0U && M.PollSteps==0U);
  Ops[0].PollLimit=2U;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,1U,&Io)==T70DpmaifHwExecTimeout);
  CHECK(M.Reads==2U && M.PollSteps==1U);

  M.Reads=0U; M.PollSteps=0U; M.CancelPoll=1;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,1U,&Io)==T70DpmaifHwExecCancelled);
  CHECK(M.Reads==1U && M.PollSteps==1U);

  memset(Ops,0,sizeof(Ops));
  Ops[0].Region=T70DpmaifHwRegionAoUl;
  Ops[0].Kind=T70DpmaifHwWrite;
  Ops[0].Mask=UINT32_MAX;
  Ops[0].Value=9U;
  M.FailWrite=1;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,1U,&Io)==T70DpmaifHwExecIoError);

  M.FailWrite=0; M.FailRead=1;
  Ops[0].Kind=T70DpmaifHwUpdate;
  Ops[0].Mask=1U;
  Ops[0].Value=1U;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,1U,&Io)==T70DpmaifHwExecIoError);
}

static void TestRemapSizeClasses(void)
{
  static const uint64_t Sizes[]={0x04000000U,0x08000000U,0x10000000U,0x20000000U};
  T70_DPMAIF_MODEM_MEMORY Memory={0x80000000U,0U};
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t BadCount=0U;
  for(size_t S=0;S<sizeof(Sizes)/sizeof(Sizes[0]);++S) {
    size_t Count=0U;
    Memory.ModemMemoryBytes=Sizes[S];
    CHECK(T70DpmaifBuildCommonInitPlan(&Memory,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingSuccess);
    CHECK(Count==13U);
    for(size_t Group=0;Group<8U;++Group) {
      uint64_t Offset=(uint64_t)Group*UINT64_C(0x06000000);
      uint64_t Remaining=Sizes[S]>Offset?Sizes[S]-Offset:0U;
      uint32_t Banks=(uint32_t)((Remaining+UINT64_C(0x01ffffff))/UINT64_C(0x02000000));
      uint32_t Expected=Banks==0U?0U:(1U<<((Banks>3U)?3U:Banks))-1U;
      uint32_t Value=Ops[3U+Group].Value;
      uint32_t Encoded=(Value&1U)|((Value>>9)&2U)|((Value>>18)&4U);
      CHECK(Encoded==Expected);
    }
  }
  Memory.ModemMemoryBase=UINT64_C(0x3ffffe000);Memory.ModemMemoryBytes=0x02000000U;
  CHECK(T70DpmaifBuildCommonInitPlan(&Memory,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&BadCount)==T70DpmaifRingInvalid);
}

static void TestPlanProfile(void)
{
  T70_DPMAIF_QUEUE_CONFIG C = ValidConfig();
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t I;
  unsigned PitPoll=0U, BatPoll=0U, FragPoll=0U, TxHigh=0U, TxLow=0U, TxArb=0U;

  memset(Ops, 0xa5, sizeof(Ops));
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) == T70DpmaifRingSuccess);
  CHECK(Count > 40U && Count < T70_DPMAIF_HW_MAX_PLAN_OPS);
  CHECK(Ops[0].Region == T70DpmaifHwRegionPdUl &&
        Ops[0].Offset == 0xc00U && Ops[0].Kind == T70DpmaifHwUpdate &&
        Ops[0].Mask == 0x0000ff00U && Ops[0].Value == 0x00000400U);
  CHECK(Ops[3].Kind == T70DpmaifHwWrite && Ops[3].Offset == 0xc04U &&
        Ops[3].Value == 3080U);
  CHECK(Ops[8].Kind == T70DpmaifHwPollClear && Ops[8].Offset == 0x120U);
  CHECK(Ops[9].Kind == T70DpmaifHwWrite && Ops[9].Offset == 0x128U &&
        Ops[9].Value == (uint32_t)C.PitAddress);
  CHECK(Ops[10].Kind == T70DpmaifHwUpdate && Ops[10].Offset == 0x12cU &&
        Ops[10].Mask == (0xff000000U | 0x3ffffU) &&
        Ops[10].Value == ((uint32_t)((C.PitAddress >> 8) & 0xff000000U) |
                           C.PitEntries));
  for (I=0U;I<Count;I++) {
    if (Ops[I].Kind == T70DpmaifHwPollClear &&
        (Ops[I].Offset == 0x120U || Ops[I].Offset == 0x100U)) {
      if (Ops[I].Offset == 0x120U) {
        PitPoll++;
      } else if (BatPoll < 2U) {
        BatPoll++;
      } else {
        FragPoll++;
      }
      CHECK(Ops[I].Mask == 0x80000000U &&
            Ops[I].PollLimit == T70_DPMAIF_HW_POLL_LIMIT);
    }
    if (Ops[I].Region == T70DpmaifHwRegionPdUl &&
        Ops[I].Offset >= 0xd14U && Ops[I].Offset <= 0xd44U &&
        Ops[I].Kind == T70DpmaifHwUpdate && Ops[I].Mask == 0xff000000U)
      TxHigh++;
    if (Ops[I].Region == T70DpmaifHwRegionPdUl &&
        Ops[I].Kind == T70DpmaifHwWrite && Ops[I].Offset >= 0xd10U &&
        Ops[I].Offset <= 0xd40U && ((Ops[I].Offset - 0xd10U) % 0x10U) == 0U)
      TxLow++;
    if (Ops[I].Region == T70DpmaifHwRegionPdUl &&
        Ops[I].Kind == T70DpmaifHwUpdate && Ops[I].Mask == 0x0000ffffU &&
        Ops[I].Offset >= 0xd14U && Ops[I].Offset <= 0xd44U &&
        ((Ops[I].Offset - 0xd14U) % 0x10U) == 0U)
      CHECK(Ops[I].Value == 4096U);
    if (Ops[I].Region == T70DpmaifHwRegionAoUl && Ops[I].Offset == 0x1cU &&
        Ops[I].Kind == T70DpmaifHwUpdate && (Ops[I].Mask & 0x00000f00U))
      TxArb++;
  }
  CHECK(PitPoll == 2U && BatPoll == 2U && FragPoll == 2U);
  CHECK(TxHigh == 4U && TxLow == 4U && TxArb == 4U);
}

static void TestAtomicFailuresAndOptionalFragment(void)
{
  T70_DPMAIF_QUEUE_CONFIG C = ValidConfig();
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Before[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0xaaaU;

  memset(Ops, 0x5a, sizeof(Ops));
  memcpy(Before, Ops, sizeof(Ops));
  C.PitAddress = T70_DPMAIF_DMA_MASK_LIMIT - 0x100U;
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) == T70DpmaifRingInvalid);
  CHECK(memcmp(Ops, Before, sizeof(Ops)) == 0 && Count == 0xaaaU);

  C = ValidConfig();
  C.PitEntries = 0x40000U;
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) == T70DpmaifRingInvalid);
  CHECK(memcmp(Ops, Before, sizeof(Ops)) == 0 && Count == 0xaaaU);

  C = ValidConfig();
  C.RequestBatEntries = 0x10000U;
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) == T70DpmaifRingInvalid);
  CHECK(memcmp(Ops, Before, sizeof(Ops)) == 0 && Count == 0xaaaU);

  C = ValidConfig();
  C.TxDrbEntries[2] = 32768U;
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) == T70DpmaifRingInvalid);
  CHECK(memcmp(Ops, Before, sizeof(Ops)) == 0 && Count == 0xaaaU);

  C = ValidConfig();
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops, 1U, &Count) ==
        T70DpmaifRingNoSpace);
  CHECK(memcmp(Ops, Before, sizeof(Ops)) == 0 && Count == 0xaaaU);

  C = ValidConfig();
  C.FragmentEnabled = 0U;
  C.FragmentBatAddress = C.FragmentBatEntries = 0U;
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) == T70DpmaifRingSuccess);
  for (size_t I=0U;I<Count;I++)
    CHECK(!(Ops[I].Region == T70DpmaifHwRegionPdUl &&
        (Ops[I].Value & (1U<<16)) && Ops[I].Offset == 0x100U));

  C.FragmentBatAddress = 0x60000U;
  CHECK(T70DpmaifBuildQueueInitPlan(&C, Ops,
      T70_DPMAIF_HW_MAX_PLAN_OPS, &Count) == T70DpmaifRingInvalid);
}

static void TestBuildStartupPlan(void)
{
  T70_DPMAIF_MODEM_MEMORY Memory={0x80000000U,0x20000000U};
  T70_DPMAIF_QUEUE_CONFIG C=ValidConfig();
  T70_DPMAIF_HW_OP Common[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Interrupts[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Queues[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP BatStart[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Done[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Startup[T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Before[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t CommonCount=0U, InterruptCount=0U, QueueCount=0U, BatStartCount=0U, DoneCount=0U;
  size_t Count=0U, Expected;

  CHECK(T70DpmaifBuildCommonInitPlan(&Memory,Common,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&CommonCount)==T70DpmaifRingSuccess);
  CHECK(T70DpmaifBuildInterruptInitPlan(Interrupts,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&InterruptCount)==T70DpmaifRingSuccess);
  CHECK(T70DpmaifBuildQueueInitPlan(&C,Queues,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&QueueCount)==T70DpmaifRingSuccess);
  CHECK(T70DpmaifBuildBatStartPlan(&C,BatStart,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&BatStartCount)==T70DpmaifRingSuccess);
  CHECK(T70DpmaifBuildInitDonePlan(Done,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&DoneCount)==T70DpmaifRingSuccess);
  Expected=CommonCount+InterruptCount+QueueCount+BatStartCount+DoneCount;
  CHECK(Expected>64U && Expected<=T70_DPMAIF_HW_MAX_PLAN_OPS);
  memset(Startup,0x5a,sizeof(Startup));
  CHECK(T70DpmaifBuildStartupPlan(&Memory,&C,Startup,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingSuccess);
  CHECK(Count==Expected);
  CHECK(memcmp(Startup,Common,CommonCount*sizeof(Startup[0]))==0);
  CHECK(memcmp(Startup+CommonCount,Interrupts,
      InterruptCount*sizeof(Startup[0]))==0);
  CHECK(memcmp(Startup+CommonCount+InterruptCount,Queues,
      QueueCount*sizeof(Startup[0]))==0);
  CHECK(memcmp(Startup+CommonCount+InterruptCount+QueueCount,BatStart,
      BatStartCount*sizeof(Startup[0]))==0);
  CHECK(memcmp(Startup+CommonCount+InterruptCount+QueueCount+BatStartCount,Done,
      DoneCount*sizeof(Startup[0]))==0);
  MOCK_HW M;
  T70_DPMAIF_HW_IO Io;
  memset(&M,0,sizeof(M));
  M.AutoComplete=1;
  Io.Context=&M; Io.Read32=MockRead32; Io.Write32=MockWrite32;
  Io.PollStep=MockPollStep;
  CHECK(T70DpmaifApplyQueueInitPlan(Startup,Count,&Io)==
        T70DpmaifHwExecSuccess);
  CHECK(M.Writes>0U && M.PollSteps>=4U);

  memcpy(Before,Startup,sizeof(Before));
  Count=0xaaaU;
  Memory.ModemMemoryBytes=0x1fffffffU;
  CHECK(T70DpmaifBuildStartupPlan(&Memory,&C,Startup,
      T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  CHECK(Count==0xaaaU && memcmp(Startup,Before,sizeof(Before))==0);
  Memory.ModemMemoryBytes=0x20000000U;
  CHECK(T70DpmaifBuildStartupPlan(&Memory,&C,Startup,Expected-1U,&Count)==
      T70DpmaifRingNoSpace);
  CHECK(Count==0xaaaU && memcmp(Startup,Before,sizeof(Before))==0);
}


/* ---- DPMAIF v1 (T70 stock dpmaif_ver = 1) ---- */
typedef struct {
  uint32_t Registers[4][1024];
  struct { uint8_t Region; uint32_t Offset, Value; } Log[512];
  unsigned LogCount, Reads, PollSteps;
  int Hardware;        /* emulate ready/idle bits instead of plain storage */
  int NeverIdle, FailRead;
} V1_HW;

static int V1Read32(void *Context, uint8_t Region, uint32_t Offset,
                    uint32_t *Value)
{
  V1_HW *M=(V1_HW *)Context;
  if (M->FailRead || Region>=4U || Offset>=0x1000U || (Offset&3U)!=0U ||
      Value==NULL) return 0;
  M->Reads++;
  *Value=M->Registers[Region][Offset/4U];
  if (M->Hardware && Region==T70DpmaifHwRegionPdUl) {
    /* Busy bits clear on the read after a write; idle bits report idle. */
    if (Offset==0x100U || Offset==0x104U || Offset==0x120U)
      M->Registers[Region][Offset/4U]&=~(1U<<31);
    if (Offset==0x088U && !M->NeverIdle) *Value=(*Value&~(0x3fU<<26))|(1U<<26);
    if (Offset==0x1b4U && !M->NeverIdle) *Value|=1U<<25;
    /* L2 mask registers follow the set/clear writes. */
  }
  return 1;
}

static int V1Write32(void *Context, uint8_t Region, uint32_t Offset,
                     uint32_t Value)
{
  V1_HW *M=(V1_HW *)Context;
  if (Region>=4U || Offset>=0x1000U || (Offset&3U)!=0U) return 0;
  if (M->LogCount<sizeof(M->Log)/sizeof(M->Log[0])) {
    M->Log[M->LogCount].Region=Region;
    M->Log[M->LogCount].Offset=Offset;
    M->Log[M->LogCount].Value=Value;
    M->LogCount++;
  }
  if (M->Hardware && Region==T70DpmaifHwRegionPdUl) {
    uint32_t *R=M->Registers[Region];
    switch (Offset) {
    case 0x400U: case 0x450U: case 0x460U: R[Offset/4U]&=~Value; return 1;
    case 0x408U: R[0x404U/4U]&=~Value; return 1;   /* UL_L2TICR0 */
    case 0x40cU: R[0x404U/4U]|=Value; return 1;    /* UL_L2TISR0 */
    case 0x458U: R[0x454U/4U]&=~Value; return 1;   /* DL_L2TIMCR0 */
    case 0x45cU: R[0x454U/4U]|=Value; return 1;    /* DL_L2TIMSR0 */
    default: break;
    }
  }
  M->Registers[Region][Offset/4U]=Value;
  return 1;
}

static int V1PollStep(void *Context)
{
  ((V1_HW *)Context)->PollSteps++;
  return 1;
}

static T70_DPMAIF_HW_IO V1Io(V1_HW *M)
{
  T70_DPMAIF_HW_IO Io;
  Io.Context=M; Io.Read32=V1Read32; Io.Write32=V1Write32;
  Io.PollStep=V1PollStep;
  return Io;
}

static T70_DPMAIF_QUEUE_CONFIG V1Config(void)
{
  T70_DPMAIF_QUEUE_CONFIG C;
  memset(&C,0,sizeof(C));
  C.PitAddress=UINT64_C(0x840000000);
  C.PitEntries=T70_DPMAIF_V1_PIT_ENTRIES;
  C.RequestBatAddress=UINT64_C(0x840010000);
  C.RequestBatEntries=T70_DPMAIF_V1_BAT_ENTRIES;
  C.RequestBatPostedEntries=T70_DPMAIF_V1_BAT_ENTRIES-1U;
  C.FragmentBatAddress=UINT64_C(0x840020000);
  C.FragmentBatEntries=T70_DPMAIF_V1_BAT_ENTRIES;
  C.FragmentBatPostedEntries=T70_DPMAIF_V1_BAT_ENTRIES-1U;
  C.FragmentEnabled=1U;
  for (unsigned I=0U;I<T70_DPMAIF_HW_TX_QUEUES;I++) {
    C.TxDrbAddress[I]=UINT64_C(0x840040000)+(uint64_t)I*0x4000U;
    C.TxDrbEntries[I]=T70_DPMAIF_V1_DRB_ENTRIES;
  }
  return C;
}

static int V1Logged(const V1_HW *M, uint8_t Region, uint32_t Offset,
                    uint32_t Value, unsigned *Position)
{
  for (unsigned I=Position?*Position:0U;I<M->LogCount;I++) {
    if (M->Log[I].Region==Region && M->Log[I].Offset==Offset &&
        M->Log[I].Value==Value) {
      if (Position) *Position=I+1U;
      return 1;
    }
  }
  return 0;
}

static void TestV1InterruptInit(void)
{
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count=0U;
  V1_HW M;
  T70_DPMAIF_HW_IO Io;
  unsigned Position=0U;

  CHECK(T70DpmaifV1BuildInterruptInitPlan(Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,
      &Count)==T70DpmaifRingSuccess);
  CHECK(Count==11U);
  CHECK(Ops[0].Region==T70DpmaifHwRegionPdUl && Ops[0].Offset==0x400U &&
        Ops[0].Kind==T70DpmaifHwWrite && Ops[0].Value==UINT32_MAX);
  CHECK(Ops[1].Offset==0x408U && Ops[1].Value==0x000fff0fU);
  CHECK(Ops[2].Offset==0x40cU && Ops[2].Value==~0x000fff0fU);
  CHECK(Ops[3].Kind==T70DpmaifHwPollMaskedNotEqual && Ops[3].Offset==0x404U &&
        Ops[3].Mask==0x000fff0fU && Ops[3].Value==0x000fff0fU &&
        Ops[3].PollLimit==T70_DPMAIF_HW_POLL_LIMIT);
  CHECK(Ops[4].Offset==0x450U && Ops[4].Value==UINT32_MAX);
  CHECK(Ops[5].Offset==0x458U && Ops[5].Value==0x43U);
  CHECK(Ops[6].Offset==0x45cU && Ops[6].Value==~0x43U);
  CHECK(Ops[7].Region==T70DpmaifHwRegionAoUl && Ops[7].Offset==0x40cU &&
        Ops[7].Kind==T70DpmaifHwUpdate && Ops[7].Mask==0x7fU &&
        Ops[7].Value==0x3cU);
  CHECK(Ops[8].Kind==T70DpmaifHwPollMaskedNotEqual && Ops[8].Offset==0x454U &&
        Ops[8].Mask==0x43U);
  CHECK(Ops[9].Offset==0x460U && Ops[9].Value==UINT32_MAX);
  CHECK(Ops[10].Offset==0x464U && Ops[10].Value==0U);

  memset(&M,0,sizeof(M));
  M.Hardware=1;
  M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]=UINT32_MAX; /* all masked */
  M.Registers[T70DpmaifHwRegionPdUl][0x454U/4U]=UINT32_MAX;
  M.Registers[T70DpmaifHwRegionAoUl][0x40cU/4U]=0xa5a50000U;
  Io=V1Io(&M);
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,Count,&Io)==T70DpmaifHwExecSuccess);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]==~0x000fff0fU);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x454U/4U]==~0x43U);
  CHECK(M.Registers[T70DpmaifHwRegionAoUl][0x40cU/4U]==0xa5a5003cU);
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x400U,UINT32_MAX,&Position) &&
        V1Logged(&M,T70DpmaifHwRegionPdUl,0x408U,0x000fff0fU,&Position) &&
        V1Logged(&M,T70DpmaifHwRegionPdUl,0x40cU,~0x000fff0fU,&Position) &&
        V1Logged(&M,T70DpmaifHwRegionPdUl,0x450U,UINT32_MAX,&Position) &&
        V1Logged(&M,T70DpmaifHwRegionPdUl,0x464U,0U,&Position));

  /* A mask register that never clears times out after its bound. */
  memset(&M,0,sizeof(M));
  M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]=UINT32_MAX;
  Io=V1Io(&M);
  Ops[3].PollLimit=4U;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,Count,&Io)==T70DpmaifHwExecTimeout);
  CHECK(M.PollSteps==3U);
}

static void TestV1StartupPlan(void)
{
  T70_DPMAIF_QUEUE_CONFIG C=V1Config();
  T70_DPMAIF_HW_OP Stage[4][T70_DPMAIF_HW_MAX_PLAN_OPS];
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS], Before[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t StageCount[4]={0U,0U,0U,0U}, Count=0U, Offset=0U;
  V1_HW M;
  T70_DPMAIF_HW_IO Io;
  const uint32_t *Ao, *Pd;
  unsigned Position=0U;

  CHECK(T70DpmaifV1BuildInterruptInitPlan(Stage[0],T70_DPMAIF_HW_MAX_PLAN_OPS,
      &StageCount[0])==T70DpmaifRingSuccess);
  CHECK(T70DpmaifV1BuildRxInitPlan(&C,Stage[1],T70_DPMAIF_HW_MAX_PLAN_OPS,
      &StageCount[1])==T70DpmaifRingSuccess);
  CHECK(T70DpmaifV1BuildBatStartPlan(&C,Stage[2],T70_DPMAIF_HW_MAX_PLAN_OPS,
      &StageCount[2])==T70DpmaifRingSuccess);
  CHECK(T70DpmaifV1BuildTxInitPlan(&C,Stage[3],T70_DPMAIF_HW_MAX_PLAN_OPS,
      &StageCount[3])==T70DpmaifRingSuccess);
  CHECK(StageCount[1]==33U && StageCount[2]==14U && StageCount[3]==20U);
  CHECK(T70DpmaifV1BuildStartupPlan(&C,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,
      &Count)==T70DpmaifRingSuccess);
  CHECK(Count==StageCount[0]+StageCount[1]+StageCount[2]+StageCount[3]);
  for (unsigned S=0U;S<4U;S++) {
    CHECK(memcmp(Ops+Offset,Stage[S],StageCount[S]*sizeof(Ops[0]))==0);
    Offset+=StageCount[S];
  }
  /* No op may leave the four HANA6797 pages. */
  for (size_t I=0U;I<Count;I++)
    CHECK(Ops[I].Region<=T70DpmaifHwRegionPdSram && Ops[I].Offset<=0xffcU);

  memset(&M,0,sizeof(M));
  M.Hardware=1;
  M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]=UINT32_MAX;
  M.Registers[T70DpmaifHwRegionPdUl][0x454U/4U]=UINT32_MAX;
  Io=V1Io(&M);
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,Count,&Io)==T70DpmaifHwExecSuccess);
  Ao=M.Registers[T70DpmaifHwRegionAoUl];
  Pd=M.Registers[T70DpmaifHwRegionPdUl];
  /* ao_dl: remain 64/16, BID max 1, buffer 1664/128, PIT check 6, MTU. */
  CHECK(Ao[0x400U/4U]==0x00010400U);
  CHECK(Ao[0x404U/4U]==3080U);
  CHECK(Ao[0x408U/4U]==0x06000d00U);
  /* checksum, align64, BAT check 3, DL mask copy 0x3c. */
  CHECK(Ao[0x40cU/4U]==(0x80000000U|0x00800000U|0x00030000U|0x3cU));
  CHECK(Ao[0x430U/4U]==((1U<<28)|0x00000f00U|3U));
  /* PIT base/size/enable; last BAT programmed is the fragment table. */
  CHECK(Pd[0x128U/4U]==(uint32_t)C.PitAddress);
  CHECK(Pd[0x12cU/4U]==(0x08000000U|2048U));
  CHECK((Pd[0x134U/4U]&1U)==1U);
  CHECK(Pd[0x108U/4U]==(uint32_t)C.FragmentBatAddress);
  CHECK(Pd[0x10cU/4U]==(0x08000000U|0x00010000U|1024U));
  /* Four DRBs: 2048 * 8 / 4 words, high address byte, ready and arb. */
  for (unsigned Q=0U;Q<T70_DPMAIF_HW_TX_QUEUES;Q++) {
    CHECK(Pd[(0x020U+Q*0x10U)/4U]==(uint32_t)C.TxDrbAddress[Q]);
    CHECK(Pd[(0x024U+Q*0x10U)/4U]==(0x08000000U|4096U));
  }
  CHECK(Pd[0x010U/4U]==0x00000f0fU);
  /* Source order: request BAT base, then PIT init, frag init, BAT adds
   * (frag first), frag enable, request enable, then the DRBs. */
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x108U,(uint32_t)C.RequestBatAddress,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x100U,0x80000001U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x120U,0x80000001U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x108U,(uint32_t)C.FragmentBatAddress,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x100U,0x80010001U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x104U,0x800103ffU,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x104U,0x800003ffU,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x100U,0x80010000U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x100U,0x80000000U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x020U,(uint32_t)C.TxDrbAddress[0],&Position));
  CHECK(M.PollSteps==7U); /* one busy read after each of the 7 INIT/ADD writes */

  /* Atomic failures: outputs untouched. */
  memset(Ops,0x5a,sizeof(Ops));
  memcpy(Before,Ops,sizeof(Ops));
  Count=0xaaaU;
  C.FragmentEnabled=0U;
  CHECK(T70DpmaifV1BuildStartupPlan(&C,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  C=V1Config(); C.PitEntries=0x10000U;
  CHECK(T70DpmaifV1BuildRxInitPlan(&C,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  C=V1Config(); C.PitAddress+=32U;
  CHECK(T70DpmaifV1BuildRxInitPlan(&C,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  C=V1Config(); C.TxDrbEntries[3]=0x8000U;
  CHECK(T70DpmaifV1BuildTxInitPlan(&C,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  C=V1Config(); C.RequestBatPostedEntries=C.RequestBatEntries;
  CHECK(T70DpmaifV1BuildBatStartPlan(&C,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  C=V1Config(); C.FragmentBatAddress=T70_DPMAIF_DMA_MASK_LIMIT-0x1000U;
  CHECK(T70DpmaifV1BuildStartupPlan(&C,Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==T70DpmaifRingInvalid);
  C=V1Config();
  CHECK(T70DpmaifV1BuildStartupPlan(&C,Ops,10U,&Count)==T70DpmaifRingNoSpace);
  CHECK(memcmp(Ops,Before,sizeof(Ops))==0 && Count==0xaaaU);
}

static void TestV1StopPlan(void)
{
  T70_DPMAIF_HW_OP Ops[T70_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count=0U;
  V1_HW M;
  T70_DPMAIF_HW_IO Io;
  unsigned Position=0U;

  CHECK(T70DpmaifV1BuildStopPlan(Ops,T70_DPMAIF_HW_MAX_PLAN_OPS,&Count)==
        T70DpmaifRingSuccess);
  CHECK(Count==15U);
  CHECK(Ops[5].Kind==T70DpmaifHwPollMaskedEqual && Ops[5].Offset==0x088U &&
        Ops[5].Mask==(0x3fU<<26) && Ops[5].Value==(1U<<26));
  CHECK(Ops[14].Kind==T70DpmaifHwPollMaskedEqual && Ops[14].Offset==0x1b4U &&
        Ops[14].Mask==(1U<<25) && Ops[14].Value==(1U<<25));
  memset(&M,0,sizeof(M));
  M.Hardware=1;
  M.Registers[T70DpmaifHwRegionPdUl][0x010U/4U]=0x00000f0fU;
  M.Registers[T70DpmaifHwRegionPdUl][0x10cU/4U]=0x08010400U;
  Io=V1Io(&M);
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,Count,&Io)==T70DpmaifHwExecSuccess);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x010U/4U]==0x0000000fU);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x10cU/4U]==0x08000400U);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]==UINT32_MAX);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x454U/4U]==UINT32_MAX);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x464U/4U]==UINT32_MAX);
  CHECK((M.Registers[T70DpmaifHwRegionAoUl][0x40cU/4U]&0x7fU)==0x7fU);
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x100U,0x80000000U,&Position) &&
        V1Logged(&M,T70DpmaifHwRegionPdUl,0x100U,0x80010000U,&Position));

  memset(&M,0,sizeof(M));
  M.Hardware=1; M.NeverIdle=1;
  Io=V1Io(&M);
  Ops[5].PollLimit=8U;
  CHECK(T70DpmaifApplyQueueInitPlan(Ops,Count,&Io)==T70DpmaifHwExecTimeout);
  CHECK(M.PollSteps==7U);
}

static void TestV1ServiceInterrupt(void)
{
  V1_HW M;
  T70_DPMAIF_HW_IO Io;
  T70_DPMAIF_V1_ISR_RESULT R;
  T70_DPMAIF_V1_IRQ_STATE State={0U,0U};
  unsigned Position=0U;
  uint32_t *Pd, *Ao;

  memset(&M,0,sizeof(M));
  M.Hardware=1;
  Io=V1Io(&M);
  Pd=M.Registers[T70DpmaifHwRegionPdUl];
  Ao=M.Registers[T70DpmaifHwRegionAoUl];
  Pd[0x450U/4U]=0x43U; Pd[0x454U/4U]=0x02U;   /* RX done + errors, SKB err masked */
  Pd[0x400U/4U]=0x00000103U; Pd[0x404U/4U]=0x00000002U; /* TXQ0/1 done, q1 masked */
  Pd[0x460U/4U]=0x5U;
  Ao[0x40cU/4U]=0x80830000U;
  CHECK(T70DpmaifV1ServiceInterrupt(&Io,&State,&R)==T70DpmaifHwExecSuccess);
  CHECK(R.Claimed==1U && R.Masked==0U && State.EmptyRun==0U);
  CHECK(R.UlStatus==0x101U && R.TxDoneQueues==1U);
  CHECK(R.DlStatus==0x41U && R.RxDone==1U && R.IpBusy==5U);
  /* Stock order: IP busy, UL ack, UL queue mask, DL ack, DL done mask. */
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x460U,5U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x400U,0x101U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x40cU,1U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x450U,0x41U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x45cU,1U,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionAoUl,0x40cU,0x80830001U,&Position));
  CHECK(Pd[0x400U/4U]==0x2U && Pd[0x450U/4U]==0x2U && Pd[0x460U/4U]==0U);
  CHECK((Pd[0x404U/4U]&1U)==1U && (Pd[0x454U/4U]&1U)==1U);

  /* Nothing pending: not claimed; the guard masks after the limit. */
  memset(&M,0,sizeof(M));
  M.Hardware=1;
  Io=V1Io(&M);
  for (unsigned I=0U;I+1U<T70_DPMAIF_V1_EMPTY_IRQ_LIMIT;I++) {
    CHECK(T70DpmaifV1ServiceInterrupt(&Io,&State,&R)==T70DpmaifHwExecSuccess);
    CHECK(R.Claimed==0U && R.Masked==0U);
  }
  CHECK(M.LogCount==0U);
  CHECK(T70DpmaifV1ServiceInterrupt(&Io,&State,&R)==T70DpmaifHwExecSuccess);
  CHECK(R.Masked==1U && State.Faulted==1U);
  CHECK(M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]==UINT32_MAX &&
        M.Registers[T70DpmaifHwRegionPdUl][0x454U/4U]==UINT32_MAX &&
        M.Registers[T70DpmaifHwRegionPdUl][0x464U/4U]==UINT32_MAX &&
        (M.Registers[T70DpmaifHwRegionAoUl][0x40cU/4U]&0x7fU)==0x7fU);
  /* A claimed interrupt resets the run. */
  State.EmptyRun=5U; State.Faulted=0U;
  M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]=0U;
  M.Registers[T70DpmaifHwRegionPdUl][0x400U/4U]=0x10U;
  CHECK(T70DpmaifV1ServiceInterrupt(&Io,&State,&R)==T70DpmaifHwExecSuccess);
  CHECK(R.Claimed==1U && R.TxDoneQueues==0U && State.EmptyRun==0U);

  M.FailRead=1;
  CHECK(T70DpmaifV1ServiceInterrupt(&Io,&State,&R)==T70DpmaifHwExecIoError);
  CHECK(T70DpmaifV1ServiceInterrupt(NULL,&State,&R)==T70DpmaifHwExecInvalid);
}

static void TestV1MaskAndClock(void)
{
  V1_HW M;
  T70_DPMAIF_HW_IO Io;
  unsigned Position=0U;

  memset(&M,0,sizeof(M));
  M.Hardware=1;
  Io=V1Io(&M);
  M.Registers[T70DpmaifHwRegionPdUl][0x404U/4U]=UINT32_MAX;
  M.Registers[T70DpmaifHwRegionPdUl][0x454U/4U]=UINT32_MAX;
  M.Registers[T70DpmaifHwRegionAoUl][0x40cU/4U]=0x7fU;
  /* Unmask is limited to the stock enable sets. */
  CHECK(T70DpmaifV1SetInterruptMask(&Io,UINT32_MAX,UINT32_MAX,0)==T70DpmaifHwExecSuccess);
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x408U,0x000fff0fU,&Position));
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x458U,0x43U,&Position));
  CHECK(M.Registers[T70DpmaifHwRegionAoUl][0x40cU/4U]==0x3cU);
  CHECK(T70DpmaifV1SetInterruptMask(&Io,1U<<2,0U,1)==T70DpmaifHwExecSuccess);
  CHECK(V1Logged(&M,T70DpmaifHwRegionPdUl,0x40cU,1U<<2,&Position));
  CHECK(T70DpmaifV1SetInterruptMask(NULL,1U,1U,1)==T70DpmaifHwExecInvalid);

  CHECK(T70DpmaifV1ClockReady(0U,0U));
  CHECK(T70DpmaifV1ClockReady(~(1U<<26),0x7fffffffU));
  CHECK(!T70DpmaifV1ClockReady(1U<<26,0U));
  CHECK(!T70DpmaifV1ClockReady(0U,1U<<31));
  CHECK(T70DpmaifV1WakeupRoutingIsStock(0x00001000U));
  CHECK(!T70DpmaifV1WakeupRoutingIsStock(0x00003000U));
  CHECK(!T70DpmaifV1WakeupRoutingIsStock(0U));
}

int main(void)
{
  TestPlanProfile();
  TestRemapSizeClasses();
  TestAtomicFailuresAndOptionalFragment();
  TestApplyPlanWithFakeMmio();
  TestApplyMaskedPoll();
  TestApplyPlanFailures();
  TestStartupPlans();
  TestBuildStartupPlan();
  TestV1InterruptInit();
  TestV1StartupPlan();
  TestV1StopPlan();
  TestV1ServiceInterrupt();
  TestV1MaskAndClock();
  if (Failure) {
    fprintf(stderr, "DpmaifHwCoreTest failed at line %u after %u checks\n",
            Failure, Checks);
    return (int)Failure;
  }
  printf("T70 DPMAIF v3 and v1 register plans, v1 ISR and stop: %u source, fake-MMIO, and boundary checks passed\n",
         Checks);
  return 0;
}
