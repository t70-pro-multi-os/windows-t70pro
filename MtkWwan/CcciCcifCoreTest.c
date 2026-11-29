/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CcciCcifCore.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static void TestSendPlans(void)
{
  T70_CCCI_CCIF_WRITE Ops[T70_CCCI_CCIF_MAX_SEND_OPS];
  T70_CCCI_CCIF_WRITE Before[T70_CCCI_CCIF_MAX_SEND_OPS];
  size_t Count=0xaaaU;

  memset(Ops,0x5a,sizeof(Ops));
  memcpy(Before,Ops,sizeof(Ops));
  CHECK(T70CcciCcifBuildSendPlan(24U,0U,Ops,
      T70_CCCI_CCIF_MAX_SEND_OPS,&Count)==T70CcciCcifInvalid);
  CHECK(memcmp(Ops,Before,sizeof(Ops))==0 && Count==0xaaaU);
  CHECK(T70CcciCcifBuildSendPlan(23U,1U<<23,Ops,
      T70_CCCI_CCIF_MAX_SEND_OPS,&Count)==T70CcciCcifBusy);
  CHECK(memcmp(Ops,Before,sizeof(Ops))==0 && Count==0xaaaU);
  CHECK(T70CcciCcifBuildSendPlan(23U,0U,Ops,1U,&Count)==
        T70CcciCcifNoSpace);
  CHECK(memcmp(Ops,Before,sizeof(Ops))==0 && Count==0xaaaU);
  CHECK(T70CcciCcifBuildSendPlan(23U,0U,Ops,
      T70_CCCI_CCIF_MAX_SEND_OPS,&Count)==T70CcciCcifSuccess);
  CHECK(Count==2U && Ops[0].Offset==0x04U && Ops[0].Value==(1U<<23));
  CHECK(Ops[1].Offset==0x0cU && Ops[1].Value==23U);
}

static void TestReceiveAcknowledgeMasks(void)
{
  T70_CCCI_CCIF_RX Result, Before;
  uint32_t Channels=(1U<<0)|(1U<<15)|(1U<<16)|(1U<<23);
  memset(&Result,0xa5,sizeof(Result));
  Before=Result;
  CHECK(T70CcciCcifDecodeInterrupt(Channels,T70CcciCcifDataInterrupt,
      &Result)==T70CcciCcifSuccess);
  CHECK(Result.ReceivedChannels==Channels && Result.AckMask==0x00008001U);
  CHECK(T70CcciCcifDecodeInterrupt(Channels,T70CcciCcifExceptionInterrupt,
      &Result)==T70CcciCcifSuccess);
  CHECK(Result.ReceivedChannels==Channels &&
      Result.AckMask==((1U<<15)|(1U<<16)|(1U<<23)));
  CHECK(T70CcciCcifDecodeInterrupt(Channels|0xff000000U,
      T70CcciCcifExceptionInterrupt,&Result)==T70CcciCcifSuccess);
  CHECK(Result.ReceivedChannels==Channels &&
      Result.AckMask==((1U<<15)|(1U<<16)|(1U<<23)));
  Before=Result;
  CHECK(T70CcciCcifDecodeInterrupt(0U,T70CcciCcifDataInterrupt,
      &Result)==T70CcciCcifEmpty);
  CHECK(memcmp(&Result,&Before,sizeof(Result))==0);
  CHECK(T70CcciCcifDecodeInterrupt(Channels,(T70_CCCI_CCIF_INTERRUPT_KIND)2,
      &Result)==T70CcciCcifInvalid);
  CHECK(memcmp(&Result,&Before,sizeof(Result))==0);
}


typedef struct {
  uint32_t Registers[0x40];
  uint32_t WriteOffset[16], WriteValue[16];
  unsigned Writes, Reads;
  int FailRead, ClearOnAck;
} CCIF_MOCK;

static int MockRead(void *Context,uint32_t Offset,uint32_t *Value)
{
  CCIF_MOCK *M=(CCIF_MOCK *)Context;
  if (M->FailRead || Offset>=sizeof(M->Registers) || (Offset&3U)!=0U) return -1;
  M->Reads++;
  *Value=M->Registers[Offset/4U];
  return 0;
}

static int MockWrite(void *Context,uint32_t Offset,uint32_t Value)
{
  CCIF_MOCK *M=(CCIF_MOCK *)Context;
  if (Offset>=sizeof(M->Registers) || (Offset&3U)!=0U) return -1;
  if (M->Writes<16U) {
    M->WriteOffset[M->Writes]=Offset;
    M->WriteValue[M->Writes]=Value;
  }
  M->Writes++;
  if (Offset==0x14U && M->ClearOnAck) M->Registers[0x10U/4U]&=~Value;
  else M->Registers[Offset/4U]=Value;
  return 0;
}

static void TestServiceLines(void)
{
  CCIF_MOCK M;
  T70_CCCI_CCIF_IO Io={&M,MockRead,MockWrite};
  T70_CCCI_CCIF_LINE_STATE Data={0U,0U}, Exception={0U,0U};
  T70_CCCI_CCIF_LINE_RESULT R;

  memset(&M,0,sizeof(M));
  M.ClearOnAck=1;
  M.Registers[0x10U/4U]=(1U<<0)|(1U<<3)|(1U<<16)|(1U<<23);
  M.Registers[0x20U/4U]=0x00ffffffU;
  /* irq0 (GSIV 258) acks only RCHNUM & 0xffff, then flushes. */
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifDataInterrupt,&Data,&R)==
        T70CcciCcifSuccess);
  CHECK(R.Claimed==1U && R.Fallback==0U && R.AckMask==0x9U &&
        R.ReceivedChannels==((1U<<0)|(1U<<3)|(1U<<16)|(1U<<23)));
  CHECK(M.Writes==1U && M.WriteOffset[0]==0x14U && M.WriteValue[0]==0x9U);
  CHECK(M.Reads==2U);
  /* irq1 (GSIV 259) acks only bits 15..30. */
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifExceptionInterrupt,&Exception,
        &R)==T70CcciCcifSuccess);
  CHECK(R.Claimed==1U && R.Fallback==0U &&
        R.AckMask==((1U<<16)|(1U<<23)));
  CHECK(M.Registers[0x10U/4U]==0U);

  /* Line fired with only the other line's channels pending: ack them. */
  M.Registers[0x10U/4U]=1U<<2;
  M.Writes=0U;
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifExceptionInterrupt,&Exception,
        &R)==T70CcciCcifSuccess);
  CHECK(R.Claimed==1U && R.Fallback==1U && R.AckMask==(1U<<2));
  CHECK(M.Registers[0x10U/4U]==0U);

  /* RCHNUM bits 24..30 only: stock md_cd_ccif_isr acks them (0xffff << 15).
   * They must be acked here too, never counted as empty interrupts. */
  Exception.EmptyRun=T70_CCCI_CCIF_EMPTY_IRQ_LIMIT-1U;
  M.Registers[0x10U/4U]=(1U<<24)|(1U<<30);
  M.Writes=0U;
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifExceptionInterrupt,&Exception,
        &R)==T70CcciCcifSuccess);
  CHECK(R.Claimed==1U && R.Fallback==0U && R.Masked==0U &&
        R.ReceivedChannels==0U && R.AckMask==((1U<<24)|(1U<<30)));
  CHECK(Exception.EmptyRun==0U && Exception.Faulted==0U);
  CHECK(M.Writes==1U && M.WriteOffset[0]==0x14U &&
        M.Registers[0x10U/4U]==0U);
  /* The data line has no stock claim on them; it acks them as a fallback. */
  Data.EmptyRun=T70_CCCI_CCIF_EMPTY_IRQ_LIMIT-1U;
  M.Registers[0x10U/4U]=1U<<27;
  M.Writes=0U;
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifDataInterrupt,&Data,&R)==
        T70CcciCcifSuccess);
  CHECK(R.Claimed==1U && R.Fallback==1U && R.Masked==0U &&
        R.AckMask==(1U<<27) && Data.EmptyRun==0U && Data.Faulted==0U);
  CHECK(M.Registers[0x10U/4U]==0U);
  /* Bit 31 is acked by neither stock ISR: it stays an empty interrupt. */
  M.Registers[0x10U/4U]=1U<<31;
  M.Writes=0U;
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifDataInterrupt,&Data,&R)==
        T70CcciCcifSuccess);
  CHECK(R.Claimed==0U && M.Writes==0U && Data.EmptyRun==1U);
  M.Registers[0x10U/4U]=0U;
  Data.EmptyRun=0U;
  Exception.EmptyRun=0U;

  /* Empty interrupts: below the limit nothing is written. */
  M.Writes=0U;
  for (unsigned I=0U;I+1U<T70_CCCI_CCIF_EMPTY_IRQ_LIMIT;I++) {
    CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifDataInterrupt,&Data,&R)==
          T70CcciCcifSuccess);
    CHECK(R.Claimed==0U && R.Masked==0U);
  }
  CHECK(M.Writes==0U);
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifDataInterrupt,&Data,&R)==
        T70CcciCcifSuccess);
  CHECK(R.Masked==1U && Data.Faulted==1U && M.Writes==1U &&
        M.WriteOffset[0]==0x20U && M.WriteValue[0]==0U);
  /* Exception line guard targets IRQ1_MASK. */
  Exception.EmptyRun=T70_CCCI_CCIF_EMPTY_IRQ_LIMIT-1U;
  M.Writes=0U;
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifExceptionInterrupt,&Exception,
        &R)==T70CcciCcifSuccess);
  CHECK(R.Masked==1U && M.WriteOffset[0]==0x24U && M.WriteValue[0]==0U);
  /* A claimed interrupt resets the run. */
  Data.EmptyRun=7U;
  M.Registers[0x10U/4U]=1U;
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifDataInterrupt,&Data,&R)==
        T70CcciCcifSuccess && Data.EmptyRun==0U);

  M.FailRead=1;
  CHECK(T70CcciCcifServiceLine(&Io,T70CcciCcifDataInterrupt,&Data,&R)==
        T70CcciCcifIoError);
  CHECK(T70CcciCcifServiceLine(&Io,(T70_CCCI_CCIF_INTERRUPT_KIND)2,&Data,&R)==
        T70CcciCcifInvalid);
  CHECK(T70CcciCcifServiceLine(NULL,T70CcciCcifDataInterrupt,&Data,&R)==
        T70CcciCcifInvalid);
}

static void TestClocks(void)
{
  CHECK(T70CcciCcifClocksReady(0U));
  CHECK(T70CcciCcifClocksReady(~((1U<<23)|(1U<<26))));
  CHECK(!T70CcciCcifClocksReady(1U<<23));
  CHECK(!T70CcciCcifClocksReady(1U<<26));
}

int main(void)
{
  TestSendPlans();
  TestReceiveAcknowledgeMasks();
  TestServiceLines();
  TestClocks();
  if (Failure) {
    fprintf(stderr,"CcciCcifCoreTest failed at line %u after %u checks\n",
            Failure,Checks);
    return (int)Failure;
  }
  printf("T70 CCIF send/ack, line service and clock checks passed: %u\n",Checks);
  return 0;
}
