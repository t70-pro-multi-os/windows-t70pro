/* SPDX-License-Identifier: GPL-2.0-only */
/* Gen 6295 CCIF host interface; see CcifHif.h for the stock sources. */
#include "CcifHif.h"
#include <string.h>

#define KB 1024U
/* rx/tx_queue_buffer_size_up_95 and rx/tx_exp_buffer_size_up_95. */
static const uint32_t NormalRx[MTK_CCIF_QUEUES] = {80 * KB, 80 * KB, 40 * KB, 80 * KB, 20 * KB, 20 * KB,
                                                   64 * KB, 0, 8 * KB, 0, 0, 0, 0, 0, 0, 0};
static const uint32_t NormalTx[MTK_CCIF_QUEUES] = {128 * KB, 40 * KB, 8 * KB, 40 * KB, 20 * KB, 20 * KB,
                                                   64 * KB, 0, 8 * KB, 0, 0, 0, 0, 0, 0, 0};
static const uint32_t ExceptionRx[MTK_CCIF_QUEUES] = {12 * KB, 32 * KB, 8 * KB, 0, 0, 0,
                                                      8 * KB, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const uint32_t ExceptionTx[MTK_CCIF_QUEUES] = {12 * KB, 32 * KB, 8 * KB, 0, 0, 0,
                                                      8 * KB, 0, 0, 0, 0, 0, 0, 0, 0, 0};
#define RBF_HEADER 0xEE0000EEU
#define RBF_FOOTER 0xFF0000FFU
#define HEADER_BYTES 16U

static void Store32(volatile uint8_t *P, uint32_t V) {
  P[0] = (uint8_t)V; P[1] = (uint8_t)(V >> 8); P[2] = (uint8_t)(V >> 16); P[3] = (uint8_t)(V >> 24);
}
static uint32_t Load32(const uint8_t *P) {
  return (uint32_t)P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) | ((uint32_t)P[3] << 24);
}

static MTK_CCIF_HIF_STATUS CreateSet(MTK_CCIF_RING_SET *Set, uint8_t *Base, size_t Bytes,
                                     const uint32_t *Rx, const uint32_t *Tx) {
  size_t Offset = 0;
  uint32_t Queue;
  memset(Set, 0, sizeof(*Set));
  for (Queue = 0; Queue < MTK_CCIF_QUEUES; Queue++) {
    size_t Need = (size_t)MTK_CCIF_RING_CONTROL_BYTES + Rx[Queue] + Tx[Queue];
    if (Need > Bytes - Offset) return MtkCcifHifTooSmall;
    Set->Control[Queue] = Base + Offset;
    Set->RxBytes[Queue] = Rx[Queue];
    Set->TxBytes[Queue] = Tx[Queue];
    if (Rx[Queue] && Tx[Queue]) {
      if (MtkCcciInitialize(Base + Offset, Need, Rx[Queue], Tx[Queue], &Set->View[Queue]) !=
          MtkCcciSuccess)
        return MtkCcifHifInvalid;
    } else {
      /* ccci_create_ringbuf with no buffers: markers and zero lengths. */
      volatile uint8_t *Block = Base + Offset;
      size_t Index;
      for (Index = 0; Index < Need; Index++) Block[Index] = 0;
      Store32(Block, RBF_HEADER); Store32(Block + 4, RBF_HEADER);
      Store32(Block + Need - 8, RBF_FOOTER); Store32(Block + Need - 4, RBF_FOOTER);
    }
    Offset += Need;
  }
  Set->UsedBytes = Offset;
  return MtkCcifHifOk;
}

static void ResetSeq(MTK_CCIF_HIF *Hif) {
  memset(Hif->TxSequence, 0, sizeof(Hif->TxSequence));
  memset(Hif->RxSequence, 0xFF, sizeof(Hif->RxSequence));
}

MTK_CCIF_HIF_STATUS MtkCcifHifInitialize(MTK_CCIF_HIF *Hif, void *Ccism, size_t CcismBytes,
                                         void *CcismException, size_t CcismExceptionBytes) {
  MTK_CCIF_HIF_STATUS Status;
  if (!Hif || !Ccism || !CcismException || ((uintptr_t)Ccism & 7U) ||
      ((uintptr_t)CcismException & 7U))
    return MtkCcifHifInvalid;
  memset(Hif, 0, sizeof(*Hif));
  memset(Ccism, 0, CcismBytes);
  memset(CcismException, 0, CcismExceptionBytes);
  Status = CreateSet(&Hif->Normal, (uint8_t *)Ccism, CcismBytes, NormalRx, NormalTx);
  if (Status == MtkCcifHifOk)
    Status = CreateSet(&Hif->Exception, (uint8_t *)CcismException, CcismExceptionBytes,
                       ExceptionRx, ExceptionTx);
  if (Status != MtkCcifHifOk) {
    memset(Hif, 0, sizeof(*Hif));
    return Status;
  }
  ResetSeq(Hif);
  Hif->Ready = 1;
  return MtkCcifHifOk;
}

static void ResetSet(MTK_CCIF_RING_SET *Set) {
  uint32_t Queue;
  for (Queue = 0; Queue < MTK_CCIF_QUEUES; Queue++) {
    if (Set->RxBytes[Queue] && Set->TxBytes[Queue]) {
      (void)MtkCcciReset(&Set->View[Queue], MtkCcciReceive);
      (void)MtkCcciReset(&Set->View[Queue], MtkCcciTransmit);
    } else {
      /* read/write of both control triplets (length stays 0). */
      volatile uint8_t *Control = Set->Control[Queue] + 8;
      Store32(Control, 0); Store32(Control + 4, 0);
      Store32(Control + 12, 0); Store32(Control + 16, 0);
    }
  }
}

MTK_CCIF_HIF_STATUS MtkCcifHifResetQueues(MTK_CCIF_HIF *Hif) {
  if (!Hif || !Hif->Ready) return MtkCcifHifInvalid;
  ResetSet(&Hif->Exception);
  ResetSet(&Hif->Normal);
  Hif->UseException = 0;
  Hif->BootNotifyPending = Hif->BootNotifyDeferred = Hif->BootNotifyKicks = 0;
  ResetSeq(Hif);
  return MtkCcifHifOk;
}

MTK_CCIF_HIF_STATUS MtkCcifHifEnterException(MTK_CCIF_HIF *Hif) {
  if (!Hif || !Hif->Ready) return MtkCcifHifInvalid;
  Hif->UseException = 1;
  Hif->BootNotifyPending = 0;
  ResetSet(&Hif->Exception);
  ResetSeq(Hif);
  return MtkCcifHifOk;
}

MTK_CCIF_HIF_STATUS MtkCcifHifResetSram(const MTK_CCCI_CCIF_IO *Ap, const MTK_CCCI_CCIF_IO *Md,
                                        uint32_t MdssDebugMdAddress, uint32_t MdssDebugBytes) {
  uint32_t Offset;
  if (!Ap || !Ap->Write32 || !Md || !Md->Write32) return MtkCcifHifInvalid;
  for (Offset = 0; Offset < MTK_CCIF_SRAM_BYTES; Offset += 4) {
    if (Ap->Write32(Ap->Context, MTK_CCIF_SRAM_OFFSET + Offset, 0) ||
        Md->Write32(Md->Context, MTK_CCIF_SRAM_OFFSET + Offset, 0))
      return MtkCcifHifIoError;
  }
  Offset = MTK_CCIF_SRAM_OFFSET + MTK_CCIF_SRAM_BYTES - MTK_CCIF_SRAM_TRACE_BYTES;
  if (Ap->Write32(Ap->Context, Offset, MTK_CCIF_SRAM_TRACE_MAGIC) ||
      Ap->Write32(Ap->Context, Offset + 4, MdssDebugMdAddress) ||
      Ap->Write32(Ap->Context, Offset + 8, MdssDebugBytes))
    return MtkCcifHifIoError;
  return MtkCcifHifOk;
}

MTK_CCIF_HIF_STATUS MtkCcifHifDumpSram(const MTK_CCCI_CCIF_IO *Ap, uint32_t Words[MTK_CCIF_SRAM_DUMP_WORDS]) {
  const uint32_t First = MTK_CCIF_SRAM_OFFSET + MTK_CCIF_SRAM_BYTES - MTK_CCIF_SRAM_DUMP_WORDS * 4U;
  if (!Ap || !Ap->Read32 || !Words) return MtkCcifHifInvalid;
  for (uint32_t Index = 0; Index < MTK_CCIF_SRAM_DUMP_WORDS; Index++)
    if (Ap->Read32(Ap->Context, First + Index * 4U, &Words[Index])) return MtkCcifHifIoError;
  return MtkCcifHifOk;
}

static const MTK_CCIF_RING_SET *ActiveSet(const MTK_CCIF_HIF *Hif) {
  return Hif->UseException ? &Hif->Exception : &Hif->Normal;
}

uint32_t MtkCcifHifWriteRoom(const MTK_CCIF_HIF *Hif, uint32_t Queue) {
  uint32_t Free = 0;
  const MTK_CCIF_RING_SET *Set;
  if (!Hif || !Hif->Ready || Queue >= MTK_CCIF_QUEUES) return 0;
  Set = ActiveSet(Hif);
  if (!Set->TxBytes[Queue]) return 0;
  return MtkCcciTransmitFreeBytes(&Set->View[Queue], &Free) == MtkCcciSuccess ? Free : 0;
}

static MTK_CCIF_HIF_STATUS NotifyRing(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap,
                                     uint32_t Queue, int WaitingForHs2) {
  MTK_CCCI_CCIF_STATUS Notify = MtkCcciCcifSend(Ap, Queue);
  const uint32_t Mask = 1U << Queue;
  if (Notify == MtkCcciCcifSuccess) {
    Hif->BootNotifyPending &= ~Mask;
  } else if (WaitingForHs2 && !Hif->UseException) {
    Hif->BootNotifyPending |= Mask;
    Hif->BootNotifyDeferred++;
  }
  if (Notify == MtkCcciCcifBusy) {
    Hif->BusySkips++;
    return MtkCcifHifOk;
  }
  return Notify == MtkCcciCcifSuccess ? MtkCcifHifOk : MtkCcifHifPosted;
}

MTK_CCIF_HIF_STATUS MtkCcifHifSend(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap, uint32_t Queue,
                                   void *Message, uint32_t Bytes, int WaitingForHs2) {
  uint8_t *Header = (uint8_t *)Message;
  const MTK_CCIF_RING_SET *Set;
  uint16_t Channel, Sequence;
  uint8_t Assert = 1;
  MTK_CCCI_STATUS Ring;
  if (!Hif || !Hif->Ready || !Ap || Queue >= MTK_CCIF_QUEUES || !Message || Bytes < HEADER_BYTES)
    return MtkCcifHifInvalid;
  Set = ActiveSet(Hif);
  if (!Set->TxBytes[Queue]) return MtkCcifHifInvalid;
  Channel = (uint16_t)(Header[8] | (Header[9] << 8));
  if (Channel >= MTK_CCIF_CHANNELS) return MtkCcifHifInvalid;
  if ((Channel == MTK_CCCI_RPC_TX || Channel == MTK_CCCI_FS_TX) && !WaitingForHs2) Assert = 0;
  Sequence = Hif->TxSequence[Channel];
  Header[10] = (uint8_t)Sequence;
  Header[11] = (uint8_t)(((Sequence >> 8) & 0x7F) | (Assert << 7));
  Ring = MtkCcciWrite(&Set->View[Queue], Message, Bytes);
  if (Ring == MtkCcciNotEnoughSpace) return MtkCcifHifFull;
  if (Ring == MtkCcciPacketTooLarge) return MtkCcifHifInvalid;
  if (Ring != MtkCcciSuccess) return MtkCcifHifCorrupt;
  Hif->TxSequence[Channel] = (uint16_t)((Sequence + 1U) & 0x7FFFU);
  Hif->TxPackets++;
  return NotifyRing(Hif, Ap, Queue, WaitingForHs2);
}

void MtkCcifHifRetryBootNotify(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap) {
  if (!Hif || !Hif->Ready || Hif->UseException || !Ap || !Hif->BootNotifyPending) return;
  const MTK_CCIF_RING_SET *Set = &Hif->Normal;
  for (uint32_t Queue = 0; Queue < MTK_CCIF_QUEUES && Hif->BootNotifyPending; Queue++) {
    const uint32_t Mask = 1U << Queue;
    uint32_t Free;
    if (!(Hif->BootNotifyPending & Mask) ||
        MtkCcciTransmitFreeBytes(&Set->View[Queue], &Free) != MtkCcciSuccess)
      continue;
    /* The earlier doorbell may already have caused the modem to drain it. */
    if (Free == Set->TxBytes[Queue] - 1U) {
      Hif->BootNotifyPending &= ~Mask;
    } else if (MtkCcciCcifSend(Ap, Queue) == MtkCcciCcifSuccess) {
      Hif->BootNotifyPending &= ~Mask;
      Hif->BootNotifyKicks++;
    }
  }
}

/* /md-cooler/pa1/mutt-pa1 is the first and only amplifier (index 0).
 * Stock MD_THROTTLING uses CCCI_SYSTEM_TX, queue zero. Only select the
 * seven ordinary throughput states. States 8 and 9 restrict IMS service.
 * An unchanged request must not add packets on every 10-ms poll. */
MTK_CCIF_HIF_STATUS MtkCcifThermalUpdate(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap,
                                         MTK_MD_COOLING *Cooling, unsigned Reduction)
{
  if (!Hif || !Hif->Ready || Hif->UseException || !Ap || !Cooling || Reduction > 100U)
    return MtkCcifHifInvalid;
  if (Cooling->NotifyPending) {
    MTK_CCCI_CCIF_STATUS Notify = MtkCcciCcifSend(Ap, 0);
    if (Notify != MtkCcciCcifSuccess && Notify != MtkCcciCcifBusy)
      return MtkCcifHifIoError;
    Cooling->NotifyPending = 0;
  }
  uint8_t State = (uint8_t)((Reduction * 7U + 99U) / 100U);
  if (State == Cooling->SentState) return MtkCcifHifOk;
  uint8_t Packet[16];
  Store32(Packet, 0xffffffffU);
  Store32(Packet + 4, 0x112U);
  Store32(Packet + 8, 3U);
  Store32(Packet + 12, State ? 3U | ((State - 1U) << 16) : 0x103U);
  MTK_CCIF_HIF_STATUS Status = MtkCcifHifSend(Hif, Ap, 0, Packet, sizeof(Packet), 0);
  if (Status == MtkCcifHifOk || Status == MtkCcifHifPosted) {
    /* A failed doorbell follows a successful enqueue. Retry the doorbell
     * only. A full ring, in contrast, has not consumed the request. */
    Cooling->SentState = State;
    Cooling->NotifyPending = Status == MtkCcifHifPosted;
  }
  return Status == MtkCcifHifPosted ? MtkCcifHifIoError : Status;
}

static MTK_CCIF_HIF_STATUS CheckSequence(MTK_CCIF_HIF *Hif, MTK_CCIF_PACKET *Packet) {
  uint16_t Previous;
  if (Packet->Channel >= MTK_CCIF_CHANNELS) return MtkCcifHifOk;
  Previous = Hif->RxSequence[Packet->Channel];
  /* seq_nums[IN] starts at -1; a set assert bit demands seq == prev + 1
   * unless the previous number is 0 (ccci_md_check_rx_seq_num). */
  if (Packet->Assert && Previous != 0 &&
      ((uint16_t)(Packet->Sequence - Previous) & 0x7FFFU) != 1U) {
    Hif->SequenceGaps++;
    Hif->LastGapChannel = Packet->Channel;
    Hif->LastGapPrevious = Previous;
    Hif->LastGapSequence = Packet->Sequence;
    return MtkCcifHifSequenceGap;
  }
  Hif->RxSequence[Packet->Channel] = Packet->Sequence;
  return MtkCcifHifOk;
}

static void ParseHeader(const uint8_t *Bytes, uint32_t Length, MTK_CCIF_PACKET *Packet) {
  uint16_t Word = (uint16_t)(Bytes[10] | (Bytes[11] << 8));
  Packet->Data0 = Load32(Bytes);
  Packet->Data1 = Load32(Bytes + 4);
  Packet->Channel = (uint16_t)(Bytes[8] | (Bytes[9] << 8));
  Packet->Sequence = Word & 0x7FFFU;
  Packet->Assert = (uint8_t)(Word >> 15);
  Packet->Reserved = Load32(Bytes + 12);
  Packet->Bytes = Length;
}

MTK_CCIF_HIF_STATUS MtkCcifHifReceive(MTK_CCIF_HIF *Hif, uint32_t Queue, void *Buffer,
                                      size_t Capacity, MTK_CCIF_PACKET *Packet) {
  const MTK_CCIF_RING_SET *Set;
  uint32_t Length = 0;
  MTK_CCCI_STATUS Ring;
  if (!Hif || !Hif->Ready || Queue >= MTK_CCIF_QUEUES || !Buffer || !Packet) return MtkCcifHifInvalid;
  Set = ActiveSet(Hif);
  if (!Set->RxBytes[Queue]) return MtkCcifHifEmpty;
  Ring = MtkCcciReadReceive(&Set->View[Queue], Buffer, Capacity, &Length);
  if (Ring == MtkCcciEmpty || Ring == MtkCcciIncomplete) return MtkCcifHifEmpty;
  if (Ring == MtkCcciBufferTooSmall) return MtkCcifHifTooSmall;
  if (Ring != MtkCcciSuccess) return MtkCcifHifCorrupt;
  if (Length < HEADER_BYTES) return MtkCcifHifCorrupt;
  if (MtkCcciConsumeReceive(&Set->View[Queue], Length) != MtkCcciSuccess) return MtkCcifHifCorrupt;
  ParseHeader((const uint8_t *)Buffer, Length, Packet);
  Hif->RxPackets++;
  return CheckSequence(Hif, Packet);
}

MTK_CCIF_HIF_STATUS MtkCcifHifReadHandshake1(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap,
                                             uint32_t QueryBytes, void *Buffer, size_t Capacity,
                                             MTK_CCIF_PACKET *Packet) {
  uint8_t *Out = (uint8_t *)Buffer;
  uint32_t Offset, Value, Total = HEADER_BYTES + QueryBytes;
  if (!Hif || !Ap || !Ap->Read32 || !Buffer || !Packet || (QueryBytes & 3U) ||
      Total > MTK_CCIF_SRAM_BYTES - MTK_CCIF_SRAM_TRACE_BYTES)
    return MtkCcifHifInvalid;
  if (Capacity < Total) return MtkCcifHifTooSmall;
  for (Offset = 0; Offset < Total; Offset += 4) {
    if (Ap->Read32(Ap->Context, MTK_CCIF_SRAM_OFFSET + Offset, &Value)) return MtkCcifHifIoError;
    Store32(Out + Offset, Value);
  }
  ParseHeader(Out, Total, Packet);
  return CheckSequence(Hif, Packet);
}

MTK_CCIF_HIF_STATUS MtkCcifHifWriteHandshake2(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap,
                                              uint32_t QueryBytes, const void *Payload,
                                              uint32_t PayloadBytes, uint32_t TxChannel) {
  const uint8_t *In = (const uint8_t *)Payload;
  uint32_t Up = MTK_CCIF_SRAM_OFFSET + HEADER_BYTES + QueryBytes, Offset;
  MTK_CCCI_CCIF_STATUS Notify;
  if (!Hif || !Ap || !Ap->Write32 || !Payload || (QueryBytes & 3U) || (PayloadBytes & 3U) ||
      (uint64_t)2 * HEADER_BYTES + QueryBytes + PayloadBytes >
          MTK_CCIF_SRAM_BYTES - MTK_CCIF_SRAM_TRACE_BYTES)
    return MtkCcifHifInvalid;
  /* up_header: data[0] = 0, data[1] = packet size, the channel word holds
   * only tx_ch, reserved = MD_INIT_CHK_ID. */
  if (Ap->Write32(Ap->Context, Up, 0) ||
      Ap->Write32(Ap->Context, Up + 4, HEADER_BYTES + PayloadBytes) ||
      Ap->Write32(Ap->Context, Up + 12, MTK_MD_INIT_CHK_ID) ||
      Ap->Write32(Ap->Context, Up + 8, TxChannel))
    return MtkCcifHifIoError;
  for (Offset = 0; Offset < PayloadBytes; Offset += 4)
    if (Ap->Write32(Ap->Context, Up + HEADER_BYTES + Offset, Load32(In + Offset)))
      return MtkCcifHifIoError;
  Notify = MtkCcciCcifSend(Ap, MTK_CCIF_CH_SRAM);
  if (Notify == MtkCcciCcifBusy) {
    Hif->BusySkips++;
    return MtkCcifHifBusy;
  }
  return Notify == MtkCcciCcifSuccess ? MtkCcifHifOk : MtkCcifHifIoError;
}
