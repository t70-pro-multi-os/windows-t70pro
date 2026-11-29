/* SPDX-License-Identifier: GPL-2.0-only */
/* AP CCIF channel send and interrupt acknowledgement rules from T70 kernel. */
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
  ValidChannelMask = (1U << T70_CCCI_CCIF_CHANNEL_COUNT) - 1U
};

T70_CCCI_CCIF_STATUS
T70CcciCcifBuildSendPlan (
  uint32_t Channel,
  uint32_t BusyRegister,
  T70_CCCI_CCIF_WRITE *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  T70_CCCI_CCIF_WRITE Plan[T70_CCCI_CCIF_MAX_SEND_OPS];
  uint32_t ChannelBit;

  if (Channel >= T70_CCCI_CCIF_CHANNEL_COUNT ||
      Operations == NULL || OperationCount == NULL) {
    return T70CcciCcifInvalid;
  }
  ChannelBit = 1U << Channel;
  if ((BusyRegister & ChannelBit) != 0U) {
    return T70CcciCcifBusy;
  }
  if (OperationCapacity < T70_CCCI_CCIF_MAX_SEND_OPS) {
    return T70CcciCcifNoSpace;
  }
  Plan[0].Offset = RegBusy;
  Plan[0].Value = ChannelBit;
  Plan[1].Offset = RegTchNum;
  Plan[1].Value = Channel;
  memcpy(Operations, Plan, sizeof(Plan));
  *OperationCount = T70_CCCI_CCIF_MAX_SEND_OPS;
  return T70CcciCcifSuccess;
}

T70_CCCI_CCIF_STATUS
T70CcciCcifDecodeInterrupt (
  uint32_t ReceivedChannels,
  T70_CCCI_CCIF_INTERRUPT_KIND Kind,
  T70_CCCI_CCIF_RX *Result
  )
{
  T70_CCCI_CCIF_RX Decoded;
  uint32_t AckMask;

  if (Result == NULL ||
      (Kind != T70CcciCcifDataInterrupt &&
       Kind != T70CcciCcifExceptionInterrupt)) {
    return T70CcciCcifInvalid;
  }
  Decoded.ReceivedChannels = ReceivedChannels & ValidChannelMask;
  if (Decoded.ReceivedChannels == 0U) {
    return T70CcciCcifEmpty;
  }
  AckMask = (Kind == T70CcciCcifDataInterrupt) ?
      DataAckMask : ExceptionAckMask;
  Decoded.AckMask = Decoded.ReceivedChannels & AckMask;
  *Result = Decoded;
  return T70CcciCcifSuccess;
}

T70_CCCI_CCIF_STATUS
T70CcciCcifSend (
  const T70_CCCI_CCIF_IO *Io,
  uint32_t Channel
  )
{
  T70_CCCI_CCIF_WRITE Operations[T70_CCCI_CCIF_MAX_SEND_OPS];
  uint32_t Busy;
  size_t Count=0U,Index;
  T70_CCCI_CCIF_STATUS Status;

  if (Io==NULL || Io->Read32==NULL || Io->Write32==NULL) {
    return T70CcciCcifInvalid;
  }
  if (Io->Read32(Io->Context,RegBusy,&Busy)!=0) {
    return T70CcciCcifIoError;
  }
  Status=T70CcciCcifBuildSendPlan(Channel,Busy,Operations,
      T70_CCCI_CCIF_MAX_SEND_OPS,&Count);
  if (Status!=T70CcciCcifSuccess) {
    return Status;
  }
  for (Index=0U;Index<Count;Index++) {
    if (Io->Write32(Io->Context,Operations[Index].Offset,
        Operations[Index].Value)!=0) {
      return T70CcciCcifIoError;
    }
  }
  return T70CcciCcifSuccess;
}

T70_CCCI_CCIF_STATUS
T70CcciCcifReadAndAcknowledge (
  const T70_CCCI_CCIF_IO *Io,
  T70_CCCI_CCIF_INTERRUPT_KIND Kind,
  T70_CCCI_CCIF_RX *Result
  )
{
  T70_CCCI_CCIF_RX Decoded;
  uint32_t Channels;
  T70_CCCI_CCIF_STATUS Status;

  if (Io==NULL || Io->Read32==NULL || Io->Write32==NULL || Result==NULL ||
      (Kind!=T70CcciCcifDataInterrupt && Kind!=T70CcciCcifExceptionInterrupt)) {
    return T70CcciCcifInvalid;
  }
  if (Io->Read32(Io->Context,RegRchNum,&Channels)!=0) {
    return T70CcciCcifIoError;
  }
  Status=T70CcciCcifDecodeInterrupt(Channels,Kind,&Decoded);
  if (Status!=T70CcciCcifSuccess) {
    return Status;
  }
  if (Io->Write32(Io->Context,RegAck,Decoded.AckMask)!=0) {
    return T70CcciCcifIoError;
  }
  *Result=Decoded;
  return T70CcciCcifSuccess;
}

T70_CCCI_CCIF_STATUS
T70CcciCcifServiceLine (
  const T70_CCCI_CCIF_IO *Io,
  T70_CCCI_CCIF_INTERRUPT_KIND Kind,
  T70_CCCI_CCIF_LINE_STATE *State,
  T70_CCCI_CCIF_LINE_RESULT *Result
  )
{
  T70_CCCI_CCIF_LINE_RESULT Line;
  T70_CCCI_CCIF_RX Decoded;
  uint32_t Channels, Flush;

  if (Io==NULL || Io->Read32==NULL || Io->Write32==NULL || Result==NULL ||
      (Kind!=T70CcciCcifDataInterrupt && Kind!=T70CcciCcifExceptionInterrupt)) {
    return T70CcciCcifInvalid;
  }
  memset(&Line,0,sizeof(Line));
  /* md_ccif_isr / md_cd_ccif_isr: "must ack first". */
  if (Io->Read32(Io->Context,RegRchNum,&Channels)!=0) {
    return T70CcciCcifIoError;
  }
  if (T70CcciCcifDecodeInterrupt(Channels,Kind,&Decoded)==T70CcciCcifSuccess) {
    Line.ReceivedChannels=Decoded.ReceivedChannels;
    Line.AckMask=Decoded.AckMask;
    if (Line.AckMask==0U) {
      Line.AckMask=Decoded.ReceivedChannels;
      Line.Fallback=1U;
    }
    if (Io->Write32(Io->Context,RegAck,Line.AckMask)!=0 ||
        Io->Read32(Io->Context,RegRchNum,&Flush)!=0) {
      return T70CcciCcifIoError;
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
        (Kind==T70CcciCcifDataInterrupt ? DataAckMask : ExceptionAckMask);
    if (Line.AckMask==0U) {
      Line.AckMask=Channels & StockAckMask;
      Line.Fallback=1U;
    }
    if (Io->Write32(Io->Context,RegAck,Line.AckMask)!=0 ||
        Io->Read32(Io->Context,RegRchNum,&Flush)!=0) {
      return T70CcciCcifIoError;
    }
    Line.Claimed=1U;
    if (State!=NULL) {
      State->EmptyRun=0U;
    }
  } else if (State!=NULL && State->Faulted==0U &&
      ++State->EmptyRun>=T70_CCCI_CCIF_EMPTY_IRQ_LIMIT) {
    if (Io->Write32(Io->Context,
        Kind==T70CcciCcifDataInterrupt ? RegIrq0Mask : RegIrq1Mask,0U)!=0) {
      return T70CcciCcifIoError;
    }
    State->Faulted=1U;
    Line.Masked=1U;
  }
  *Result=Line;
  return T70CcciCcifSuccess;
}

int
T70CcciCcifClocksReady (
  uint32_t InfraCg1Status
  )
{
  return (InfraCg1Status &
      (T70_CCCI_CCIF_INFRA_AP_CG | T70_CCCI_CCIF_INFRA_MD_CG))==0U;
}
