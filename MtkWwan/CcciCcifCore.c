/* SPDX-License-Identifier: GPL-2.0-only */
/* AP CCIF channel send and interrupt acknowledgement rules from MT6789 kernel. */
#include "CcciCcifCore.h"
#include <string.h>

enum {
  RegBusy = 0x04U,
  RegTchNum = 0x0cU,
  RegRchNum = 0x10U,
  RegAck = 0x14U,
  RegIrq0Mask = 0x20U,
  RegIrq1Mask = 0x24U,
  RingExceptionBase = 15U,
  DataAckMask = 0x0000ffffU,
  ExceptionAckMask = 0xffffU << RingExceptionBase,
  /* Every RCHNUM bit a stock ISR acknowledges: irq0 0..15, irq1 15..30. */
  StockAckMask = DataAckMask | ExceptionAckMask,
  ValidChannelMask = (1U << MTK_CCCI_CCIF_CHANNEL_COUNT) - 1U
};

MTK_CCCI_CCIF_STATUS
MtkCcciCcifBuildSendPlan (
  uint32_t Channel,
  uint32_t BusyRegister,
  MTK_CCCI_CCIF_WRITE *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  MTK_CCCI_CCIF_WRITE Plan[MTK_CCCI_CCIF_MAX_SEND_OPS];
  uint32_t ChannelBit;

  if (Channel >= MTK_CCCI_CCIF_CHANNEL_COUNT ||
      Operations == NULL || OperationCount == NULL) {
    return MtkCcciCcifInvalid;
  }
  ChannelBit = 1U << Channel;
  if ((BusyRegister & ChannelBit) != 0U) {
    return MtkCcciCcifBusy;
  }
  if (OperationCapacity < MTK_CCCI_CCIF_MAX_SEND_OPS) {
    return MtkCcciCcifNoSpace;
  }
  Plan[0].Offset = RegBusy;
  Plan[0].Value = ChannelBit;
  Plan[1].Offset = RegTchNum;
  Plan[1].Value = Channel;
  memcpy(Operations, Plan, sizeof(Plan));
  *OperationCount = MTK_CCCI_CCIF_MAX_SEND_OPS;
  return MtkCcciCcifSuccess;
}

MTK_CCCI_CCIF_STATUS
MtkCcciCcifDecodeInterrupt (
  uint32_t ReceivedChannels,
  MTK_CCCI_CCIF_INTERRUPT_KIND Kind,
  MTK_CCCI_CCIF_RX *Result
  )
{
  MTK_CCCI_CCIF_RX Decoded;
  uint32_t AckMask;

  if (Result == NULL ||
      (Kind != MtkCcciCcifDataInterrupt &&
       Kind != MtkCcciCcifExceptionInterrupt)) {
    return MtkCcciCcifInvalid;
  }
  Decoded.ReceivedChannels = ReceivedChannels & ValidChannelMask;
  if (Decoded.ReceivedChannels == 0U) {
    return MtkCcciCcifEmpty;
  }
  AckMask = (Kind == MtkCcciCcifDataInterrupt) ?
      DataAckMask : ExceptionAckMask;
  Decoded.AckMask = Decoded.ReceivedChannels & AckMask;
  *Result = Decoded;
  return MtkCcciCcifSuccess;
}

MTK_CCCI_CCIF_STATUS
MtkCcciCcifSend (
  const MTK_CCCI_CCIF_IO *Io,
  uint32_t Channel
  )
{
  MTK_CCCI_CCIF_WRITE Operations[MTK_CCCI_CCIF_MAX_SEND_OPS];
  uint32_t Busy;
  size_t Count=0U,Index;
  MTK_CCCI_CCIF_STATUS Status;

  if (Io==NULL || Io->Read32==NULL || Io->Write32==NULL) {
    return MtkCcciCcifInvalid;
  }
  if (Io->Read32(Io->Context,RegBusy,&Busy)!=0) {
    return MtkCcciCcifIoError;
  }
  Status=MtkCcciCcifBuildSendPlan(Channel,Busy,Operations,
      MTK_CCCI_CCIF_MAX_SEND_OPS,&Count);
  if (Status!=MtkCcciCcifSuccess) {
    return Status;
  }
  for (Index=0U;Index<Count;Index++) {
    if (Io->Write32(Io->Context,Operations[Index].Offset,
        Operations[Index].Value)!=0) {
      return MtkCcciCcifIoError;
    }
  }
  return MtkCcciCcifSuccess;
}

MTK_CCCI_CCIF_STATUS
MtkCcciCcifReadAndAcknowledge (
  const MTK_CCCI_CCIF_IO *Io,
  MTK_CCCI_CCIF_INTERRUPT_KIND Kind,
  MTK_CCCI_CCIF_RX *Result
  )
{
  MTK_CCCI_CCIF_RX Decoded;
  uint32_t Channels;
  MTK_CCCI_CCIF_STATUS Status;

  if (Io==NULL || Io->Read32==NULL || Io->Write32==NULL || Result==NULL ||
      (Kind!=MtkCcciCcifDataInterrupt && Kind!=MtkCcciCcifExceptionInterrupt)) {
    return MtkCcciCcifInvalid;
  }
  if (Io->Read32(Io->Context,RegRchNum,&Channels)!=0) {
    return MtkCcciCcifIoError;
  }
  Status=MtkCcciCcifDecodeInterrupt(Channels,Kind,&Decoded);
  if (Status!=MtkCcciCcifSuccess) {
    return Status;
  }
  if (Io->Write32(Io->Context,RegAck,Decoded.AckMask)!=0) {
    return MtkCcciCcifIoError;
  }
  *Result=Decoded;
  return MtkCcciCcifSuccess;
}

static uint32_t LineMask(MTK_CCCI_CCIF_INTERRUPT_KIND Kind)
{
  return Kind==MtkCcciCcifDataInterrupt ? RegIrq0Mask : RegIrq1Mask;
}

MTK_CCCI_CCIF_STATUS
MtkCcciCcifServiceLine (
  const MTK_CCCI_CCIF_IO *Io,
  MTK_CCCI_CCIF_INTERRUPT_KIND Kind,
  MTK_CCCI_CCIF_LINE_STATE *State,
  MTK_CCCI_CCIF_LINE_RESULT *Result
  )
{
  MTK_CCCI_CCIF_LINE_RESULT Line;
  MTK_CCCI_CCIF_RX Decoded;
  uint32_t Channels, Flush;

  if (Io==NULL || Io->Read32==NULL || Io->Write32==NULL || Result==NULL ||
      (Kind!=MtkCcciCcifDataInterrupt && Kind!=MtkCcciCcifExceptionInterrupt)) {
    return MtkCcciCcifInvalid;
  }
  memset(&Line,0,sizeof(Line));
  /* md_ccif_isr / md_cd_ccif_isr: "must ack first". */
  if (Io->Read32(Io->Context,RegRchNum,&Channels)!=0) {
    return MtkCcciCcifIoError;
  }
  if (MtkCcciCcifDecodeInterrupt(Channels,Kind,&Decoded)==MtkCcciCcifSuccess) {
    Line.ReceivedChannels=Decoded.ReceivedChannels;
    Line.AckMask=Decoded.AckMask;
    if (Line.AckMask==0U) {
      Line.AckMask=Decoded.ReceivedChannels;
      Line.Fallback=1U;
    }
    if (Io->Write32(Io->Context,RegAck,Line.AckMask)!=0 ||
        Io->Read32(Io->Context,RegRchNum,&Flush)!=0) {
      return MtkCcciCcifIoError;
    }
    Line.Claimed=1U;
    if (State!=NULL) {
      State->EmptyRun=0U;
    }
  } else if ((Channels & StockAckMask)!=0U) {
    /* Only bits above the 24 decoded channels are pending. md_cd_ccif_isr
     * acks RCHNUM & (0xffff << 15) without a channel-count limit, so these
     * are MD notifications too: ack them as stock does (this line's stock
     * bits, else every pending one) so the level line drops instead of
     * running into the empty guard and losing the adapter. */
    Line.AckMask=Channels & StockAckMask &
        (Kind==MtkCcciCcifDataInterrupt ? DataAckMask : ExceptionAckMask);
    if (Line.AckMask==0U) {
      Line.AckMask=Channels & StockAckMask;
      Line.Fallback=1U;
    }
    if (Io->Write32(Io->Context,RegAck,Line.AckMask)!=0 ||
        Io->Read32(Io->Context,RegRchNum,&Flush)!=0) {
      return MtkCcciCcifIoError;
    }
    Line.Claimed=1U;
    if (State!=NULL) {
      State->EmptyRun=0U;
    }
  } else if (State!=NULL && State->Faulted==0U &&
      ++State->EmptyRun>=MTK_CCCI_CCIF_EMPTY_IRQ_LIMIT) {
    /* A mask with every channel routed reads like a dead bus: all ones. */
    State->SavedMask=UINT32_MAX;
    (void)Io->Read32(Io->Context,LineMask(Kind),&State->SavedMask);
    if (Io->Write32(Io->Context,LineMask(Kind),0U)!=0) {
      return MtkCcciCcifIoError;
    }
    State->Faulted=1U;
    Line.Masked=1U;
  }
  *Result=Line;
  return MtkCcciCcifSuccess;
}

MTK_CCCI_CCIF_STATUS
MtkCcciCcifRestoreLines (
  const MTK_CCCI_CCIF_IO *Io,
  MTK_CCCI_CCIF_LINE_STATE State[2]
  )
{
  unsigned Kind;

  if (Io==NULL || Io->Write32==NULL || State==NULL) {
    return MtkCcciCcifInvalid;
  }
  for (Kind=0U;Kind<2U;Kind++) {
    if (State[Kind].Faulted!=0U &&
        Io->Write32(Io->Context,LineMask((MTK_CCCI_CCIF_INTERRUPT_KIND)Kind),
            State[Kind].SavedMask)!=0) {
      return MtkCcciCcifIoError;
    }
    memset(&State[Kind],0,sizeof(State[Kind]));
  }
  return MtkCcciCcifSuccess;
}

int
MtkCcciCcifClocksReady (
  uint32_t InfraCg1Status
  )
{
  return (InfraCg1Status &
      (MTK_CCCI_CCIF_INFRA_AP_CG | MTK_CCCI_CCIF_INFRA_MD_CG))==0U;
}
