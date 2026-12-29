/* SPDX-License-Identifier: GPL-2.0-only */
/* CCIF host interface: ring layout, queue reset, sequence numbers, notify
 * bits and the SRAM handshake area, against an emulated modem side. */
#include "../CcifHif.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK(x) do { ++Checks; if (!(x)) { ++Failures; \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

#define NORMAL_BYTES (16U * 40U + (392U + 328U) * 1024U)
#define EXCEPTION_BYTES (16U * 40U + 120U * 1024U)

typedef struct { uint32_t Regs[0x400 / 4]; unsigned Writes, Reads; uint32_t LastChannel; int Fail; } BLOCK;
static BLOCK ApBlock, MdBlock;
static int BlockRead(void *Context, uint32_t Offset, uint32_t *Value) {
  BLOCK *B = Context;
  B->Reads++;
  if (B->Fail || Offset >= 0x400 || (Offset & 3)) return 1;
  *Value = B->Regs[Offset / 4];
  return 0;
}
static int BlockWrite(void *Context, uint32_t Offset, uint32_t Value) {
  BLOCK *B = Context;
  if (B->Fail || Offset >= 0x400 || (Offset & 3)) return 1;
  B->Writes++;
  if (Offset == 0x04) { B->Regs[1] |= Value; return 0; }  /* BUSY: modem clears */
  if (Offset == 0x0C) B->LastChannel = Value;
  B->Regs[Offset / 4] = Value;
  return 0;
}
static const MTK_CCCI_CCIF_IO Ap = {&ApBlock, BlockRead, BlockWrite};
static const MTK_CCCI_CCIF_IO Md = {&MdBlock, BlockRead, BlockWrite};

static uint64_t NormalMemory[(NORMAL_BYTES + 4096) / 8];
static uint64_t ExceptionMemory[(EXCEPTION_BYTES + 4096) / 8];
static MTK_CCIF_HIF Hif;

static uint32_t Le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void PutLe32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void Message(uint8_t *M, uint32_t Bytes, uint16_t Channel, uint16_t Seq, int Assert, uint32_t Data1) {
  memset(M, 0, Bytes);
  PutLe32(M + 4, Data1);
  M[8] = (uint8_t)Channel; M[9] = (uint8_t)(Channel >> 8);
  M[10] = (uint8_t)Seq; M[11] = (uint8_t)(((Seq >> 8) & 0x7F) | (Assert ? 0x80 : 0));
  for (uint32_t I = 16; I < Bytes; I++) M[I] = (uint8_t)(I * 7);
}
/* The modem writes into what the AP reads (the receive triplet/buffer). */
static void ModemPublish(MTK_CCCI_RING_VIEW *View, const uint8_t *M, uint32_t Bytes) {
  uint32_t Length = View->Shared->Receive.Length, Offset = View->Shared->Receive.Write;
  uint8_t Frame[4096] = {0};
  uint32_t Aligned = (Bytes + 7U) & ~7U, Total = 16U + Aligned;
  PutLe32(Frame, MTK_CCIF_PACKET_HEADER); PutLe32(Frame + 4, Bytes);
  memcpy(Frame + 8, M, Bytes);
  PutLe32(Frame + 8 + Aligned, MTK_CCIF_PACKET_FOOTER); PutLe32(Frame + 12 + Aligned, MTK_CCIF_PACKET_FOOTER);
  for (uint32_t I = 0; I < Total; I++) View->Shared->Buffer[(Offset + I) % Length] = Frame[I];
  View->Shared->Receive.Write = (Offset + Total) % Length;
}

static void Layout(void) {
  CHECK(MtkCcifHifInitialize(&Hif, NormalMemory, NORMAL_BYTES, ExceptionMemory, EXCEPTION_BYTES) == MtkCcifHifOk);
  CHECK(Hif.Normal.UsedBytes == NORMAL_BYTES && Hif.Exception.UsedBytes == EXCEPTION_BYTES);
  const uint8_t *Base = (const uint8_t *)NormalMemory;
  /* Queue 0 at the start: markers, rx 80K, tx 128K. */
  CHECK(Le32(Base) == 0xEE0000EEU && Le32(Base + 4) == 0xEE0000EEU);
  CHECK(Le32(Base + 16) == 80 * 1024 && Le32(Base + 28) == 128 * 1024);
  CHECK(Le32(Base + 40 + 208 * 1024 - 8) == 0xFF0000FFU);
  /* Queue 7 has no buffers but keeps its 40-byte control block. */
  const uint8_t *Q7 = Hif.Normal.Control[7];
  CHECK(Q7 == Base + 7 * 40 + (80 + 80 + 40 + 80 + 20 + 20 + 64 + 128 + 40 + 8 + 40 + 20 + 20 + 64) * 1024);
  CHECK(Le32(Q7) == 0xEE0000EEU && Le32(Q7 + 16) == 0 && Le32(Q7 + 28) == 0 && Le32(Q7 + 36) == 0xFF0000FFU);
  CHECK(Hif.Normal.Control[8] == Q7 + 40);
  CHECK(Le32(Hif.Normal.Control[8] + 16) == 8 * 1024 && Le32(Hif.Normal.Control[8] + 28) == 8 * 1024);
  CHECK(Le32(Hif.Exception.Control[1] + 16) == 32 * 1024 && Le32(Hif.Exception.Control[3] + 16) == 0);
  CHECK(MtkCcifHifWriteRoom(&Hif, 0) == 128 * 1024 - 1 && MtkCcifHifWriteRoom(&Hif, 7) == 0);
  for (unsigned I = 0; I < MTK_CCIF_CHANNELS; I++) CHECK(Hif.RxSequence[I] == 0xFFFF && !Hif.TxSequence[I]);

  MTK_CCIF_HIF Other;
  CHECK(MtkCcifHifInitialize(&Other, NormalMemory, NORMAL_BYTES - 1, ExceptionMemory, EXCEPTION_BYTES) == MtkCcifHifTooSmall);
  CHECK(!Other.Ready);
  CHECK(MtkCcifHifInitialize(&Other, NormalMemory, NORMAL_BYTES, ExceptionMemory, EXCEPTION_BYTES - 8) == MtkCcifHifTooSmall);
  CHECK(MtkCcifHifInitialize(&Other, (uint8_t *)NormalMemory + 4, NORMAL_BYTES, ExceptionMemory, EXCEPTION_BYTES) == MtkCcifHifInvalid);
  CHECK(MtkCcifHifInitialize(&Hif, NormalMemory, NORMAL_BYTES, ExceptionMemory, EXCEPTION_BYTES) == MtkCcifHifOk);
}

static void SendPath(void) {
  uint8_t M[64], Again[64];
  memset(&ApBlock, 0, sizeof(ApBlock));
  Message(M, sizeof(M), MTK_CCCI_CONTROL_TX, 0x7FFF, 0, 0x40);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 0, M, sizeof(M), 0) == MtkCcifHifOk);
  CHECK(M[10] == 0 && M[11] == 0x80);  /* first sequence 0, assert set */
  CHECK(ApBlock.Regs[1] == 1U && ApBlock.LastChannel == 0);
  const uint8_t *Tx = Hif.Normal.View[0].Shared->Buffer + 80 * 1024;
  CHECK(Le32(Tx) == MTK_CCIF_PACKET_HEADER && Le32(Tx + 4) == sizeof(M) && !memcmp(Tx + 8, M, sizeof(M)));
  CHECK(Le32(Tx + 72) == MTK_CCIF_PACKET_FOOTER && Hif.Normal.View[0].Shared->Transmit.Write == 80);
  memcpy(Again, M, sizeof(M));
  /* Channel 0 is busy now: the packet still lands, notify is skipped. */
  CHECK(MtkCcifHifSend(&Hif, &Ap, 0, Again, sizeof(Again), 0) == MtkCcifHifOk);
  CHECK(Again[10] == 1 && Hif.BusySkips == 1 && Hif.TxPackets == 2);
  /* FS and RPC clear the assert bit outside the HS2 wait. */
  ApBlock.Regs[1] = 0;
  Message(M, 32, MTK_CCCI_FS_TX, 0, 1, 32);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 4, M, 32, 0) == MtkCcifHifOk && M[11] == 0 && ApBlock.LastChannel == 4);
  Message(M, 32, MTK_CCCI_FS_TX, 0, 0, 32);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 4, M, 32, 1) == MtkCcifHifOk && M[10] == 1 && M[11] == 0x80);
  Message(M, 32, MTK_CCCI_RPC_TX, 0, 0, 32);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 1, M, 32, 0) == MtkCcifHifOk && M[11] == 0);
  /* Empty or invalid queues and channels. */
  CHECK(MtkCcifHifSend(&Hif, &Ap, 7, M, 32, 0) == MtkCcifHifInvalid);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 16, M, 32, 0) == MtkCcifHifInvalid);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 0, M, 15, 0) == MtkCcifHifInvalid);
  Message(M, 32, 600, 0, 0, 32);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 0, M, 32, 0) == MtkCcifHifInvalid);
  /* Fill queue 8 (8 KiB) until it reports full. */
  static uint8_t Big[3000];
  Message(Big, sizeof(Big), 300, 0, 0, sizeof(Big));
  unsigned Sent = 0;
  while (MtkCcifHifSend(&Hif, &Ap, 8, Big, sizeof(Big), 0) == MtkCcifHifOk) Sent++;
  CHECK(Sent == 2 && MtkCcifHifSend(&Hif, &Ap, 8, Big, sizeof(Big), 0) == MtkCcifHifFull);
  /* A posted FS reply is not safe to retry as a fresh frame. */
  ApBlock.Fail = 1;
  Message(M, 32, MTK_CCCI_FS_TX, 0, 0, 32);
  uint32_t Before = Hif.TxPackets;
  CHECK(MtkCcifHifSend(&Hif, &Ap, 4, M, 32, 0) == MtkCcifHifPosted);
  ApBlock.Fail = 0;
  ApBlock.Regs[1] = 0;
  CHECK(Hif.TxPackets == Before + 1 && Hif.TxSequence[MTK_CCCI_FS_TX] == 3);
}

static void ReceivePath(void) {
  uint8_t M[200], Out[256];
  MTK_CCIF_PACKET P;
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifEmpty);
  CHECK(MtkCcifHifReceive(&Hif, 7, Out, sizeof(Out), &P) == MtkCcifHifEmpty);
  Message(M, 100, 10, 0, 1, 100);
  ModemPublish(&Hif.Normal.View[5], M, 100);
  Message(M, 120, 10, 1, 1, 120);
  ModemPublish(&Hif.Normal.View[5], M, 120);
  Message(M, 40, 10, 3, 1, 40);
  ModemPublish(&Hif.Normal.View[5], M, 40);
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifOk);
  CHECK(P.Channel == 10 && P.Sequence == 0 && P.Assert && P.Bytes == 100 && P.Data1 == 100);
  CHECK(Out[16] == (uint8_t)(16 * 7) && Out[99] == (uint8_t)(99 * 7));
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, 64, &P) == MtkCcifHifTooSmall);
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifOk && P.Sequence == 1);
  /* seq 3 after 1 with the assert bit: delivered, reported as a gap. */
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifSequenceGap);
  CHECK(P.Channel == 10 && P.Sequence == 3 && P.Bytes == 40 && Out[16] == (uint8_t)(16 * 7));
  CHECK(Hif.SequenceGaps == 1 && Hif.LastGapChannel == 10 && Hif.RxSequence[10] == 1);
  CHECK(Hif.LastGapPrevious == 1 && Hif.LastGapSequence == 3);
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifEmpty);
  /* Without the assert bit any number is accepted. */
  Message(M, 40, 10, 9, 0, 40);
  ModemPublish(&Hif.Normal.View[5], M, 40);
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifOk && Hif.RxSequence[10] == 9);
  /* First packet on a channel must be number 0 when asserted. */
  Message(M, 40, 11, 5, 1, 40);
  ModemPublish(&Hif.Normal.View[5], M, 40);
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifSequenceGap);
  /* A damaged frame is reported, not consumed silently. */
  Message(M, 40, 12, 0, 0, 40);
  ModemPublish(&Hif.Normal.View[5], M, 40);
  Hif.Normal.View[5].Shared->Buffer[Hif.Normal.View[5].Shared->Receive.Read] ^= 1;
  CHECK(MtkCcifHifReceive(&Hif, 5, Out, sizeof(Out), &P) == MtkCcifHifCorrupt);
}

static void BootNotify(void) {
  uint8_t M[32];
  const uint32_t FsQueue = 4, RpcQueue = 1;
  CHECK(MtkCcifHifResetQueues(&Hif) == MtkCcifHifOk);
  memset(&ApBlock, 0, sizeof(ApBlock));
  ApBlock.Regs[1] = (1U << FsQueue) | (1U << RpcQueue);
  const uint32_t Before = Hif.TxPackets;
  Message(M, sizeof(M), MTK_CCCI_FS_TX, 0, 0, sizeof(M));
  CHECK(MtkCcifHifSend(&Hif, &Ap, FsQueue, M, sizeof(M), 1) == MtkCcifHifOk);
  Message(M, sizeof(M), MTK_CCCI_RPC_TX, 0, 0, sizeof(M));
  CHECK(MtkCcifHifSend(&Hif, &Ap, RpcQueue, M, sizeof(M), 1) == MtkCcifHifOk);
  CHECK(Hif.NotifyPending == ApBlock.Regs[1] && Hif.NotifyDeferred == 2);
  MtkCcifHifRetryNotify(&Hif, &Ap);
  CHECK(Hif.NotifyPending == ApBlock.Regs[1] && !Hif.NotifyKicks);

  /* The modem consumed the RPC reply under its earlier notification. */
  Hif.Normal.View[RpcQueue].Shared->Transmit.Read = Hif.Normal.View[RpcQueue].Shared->Transmit.Write;
  ApBlock.Regs[1] = 0;
  MtkCcifHifRetryNotify(&Hif, &Ap);
  CHECK(!Hif.NotifyPending && Hif.NotifyKicks == 1);
  CHECK(ApBlock.Regs[1] == (1U << FsQueue) && ApBlock.LastChannel == FsQueue);
  CHECK(Hif.Normal.View[FsQueue].Shared->Transmit.Write == 48 && Hif.TxPackets == Before + 2);
  CHECK(Hif.TxSequence[MTK_CCCI_FS_TX] == 1 && Hif.TxSequence[MTK_CCCI_RPC_TX] == 1);
}

static void SharedAtNotify(void) {
  uint8_t Frame[32];
  const uint32_t Queue = 5U, Mask = 1U << Queue;
  CHECK(MtkCcifHifResetQueues(&Hif) == MtkCcifHifOk);
  memset(&ApBlock, 0, sizeof(ApBlock));
  Message(Frame, sizeof(Frame), MTK_CCCI_AT_TX, 0, 0, sizeof(Frame));
  CHECK(MtkCcifHifSend(&Hif, &Ap, Queue, Frame, sizeof(Frame), 0) == MtkCcifHifOk);
  MTK_CCCI_SHARED_RING *Ring = Hif.Normal.View[Queue].Shared;
  Ring->Transmit.Read = Ring->Transmit.Write;
  CHECK(MtkCcifHifSend(&Hif, &Ap, Queue, Frame, sizeof(Frame), 0) == MtkCcifHifOk);
  CHECK(Hif.NotifyPending == Mask && Hif.NotifyDeferred == 1U);
  const uint32_t Posted = Ring->Transmit.Write, Packets = Hif.TxPackets;
  MtkCcifHifRetryNotify(&Hif, &Ap);
  CHECK(Hif.NotifyPending == Mask && !Hif.NotifyKicks);
  ApBlock.Regs[1] = 0;
  MtkCcifHifRetryNotify(&Hif, &Ap);
  CHECK(Hif.NotifyKicks == 1U && !Hif.NotifyPending && ApBlock.Regs[1] == Mask);
  CHECK(Hif.TxPackets == Packets && Ring->Transmit.Write == Posted && Hif.TxSequence[MTK_CCCI_AT_TX] == 2U);

  /* A single earlier interrupt may cover both slots. Do not ring an empty queue. */
  CHECK(MtkCcifHifSend(&Hif, &Ap, Queue, Frame, sizeof(Frame), 0) == MtkCcifHifOk);
  CHECK(Hif.NotifyPending == Mask);
  Ring->Transmit.Read = Ring->Transmit.Write;
  ApBlock.Regs[1] = 0;
  MtkCcifHifRetryNotify(&Hif, &Ap);
  CHECK(!Hif.NotifyPending && Hif.NotifyKicks == 1U && !ApBlock.Regs[1]);
}

static void ResetAndException(void) {
  uint8_t M[32];
  CHECK(MtkCcifHifResetQueues(&Hif) == MtkCcifHifOk);
  CHECK(!Hif.Normal.View[5].Shared->Receive.Read && !Hif.Normal.View[5].Shared->Receive.Write);
  CHECK(!Hif.Normal.View[0].Shared->Transmit.Write && !Hif.TxSequence[MTK_CCCI_CONTROL_TX]);
  CHECK(Hif.RxSequence[10] == 0xFFFF && Le32(Hif.Normal.Control[7] + 16) == 0);
  /* The clear-queue ack selects the exception rings empty and restarts every
   * sequence number. */
  Hif.TxSequence[MTK_CCCI_FS_TX] = 9;
  Hif.RxSequence[14] = 7;
  Hif.Exception.View[1].Shared->Receive.Write = 64;
  Hif.Exception.View[1].Shared->Transmit.Read = 32;
  CHECK(MtkCcifHifEnterException(&Hif) == MtkCcifHifOk && MtkCcifHifEnterException(NULL) == MtkCcifHifInvalid);
  CHECK(!Hif.TxSequence[MTK_CCCI_FS_TX] && Hif.RxSequence[14] == 0xFFFF);
  CHECK(!Hif.Exception.View[1].Shared->Receive.Write && !Hif.Exception.View[1].Shared->Transmit.Read);
  CHECK(MtkCcifHifWriteRoom(&Hif, 0) == 12 * 1024 - 1 && MtkCcifHifWriteRoom(&Hif, 3) == 0);
  memset(&ApBlock, 0, sizeof(ApBlock));
  Message(M, 32, MTK_CCCI_CONTROL_TX, 0, 0, 32);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 0, M, 32, 0) == MtkCcifHifOk);
  CHECK(Hif.Exception.View[0].Shared->Transmit.Write == 48 && !Hif.Normal.View[0].Shared->Transmit.Write);
  CHECK(MtkCcifHifSend(&Hif, &Ap, 3, M, 32, 0) == MtkCcifHifInvalid);
  CHECK(MtkCcifHifResetQueues(&Hif) == MtkCcifHifOk && !Hif.UseException && !Hif.Exception.View[0].Shared->Transmit.Write);
}

static void Sram(void) {
  uint8_t Buffer[512], Payload[64];
  MTK_CCIF_PACKET P;
  memset(&ApBlock, 0xA5, sizeof(ApBlock)); ApBlock.Writes = 0; ApBlock.Fail = 0;
  memset(&MdBlock, 0x5A, sizeof(MdBlock)); MdBlock.Writes = 0; MdBlock.Fail = 0;
  CHECK(MtkCcifHifResetSram(&Ap, &Md, 0x12340000, 0x8000) == MtkCcifHifOk);
  for (unsigned I = 0; I < 125; I++) CHECK(!ApBlock.Regs[0x40 + I]);
  for (unsigned I = 0; I < 128; I++) CHECK(!MdBlock.Regs[0x40 + I]);
  CHECK(ApBlock.Regs[0x40 + 125] == MTK_CCIF_SRAM_TRACE_MAGIC && ApBlock.Regs[0x40 + 126] == 0x12340000 &&
        ApBlock.Regs[0x40 + 127] == 0x8000);
  /* The dump is the modem's 60-byte boot trace and those three words. */
  uint32_t Dump[MTK_CCIF_SRAM_DUMP_WORDS];
  ApBlock.Regs[0x40 + 109] = 0xBAD;
  ApBlock.Regs[0x40 + 110] = 0x11;
  ApBlock.Regs[0x40 + 111] = 0x205;
  CHECK(sizeof(Dump) == 72 && MtkCcifHifDumpSram(&Ap, Dump) == MtkCcifHifOk);
  CHECK(Dump[0] == 0x11 && Dump[1] == 0x205 && !Dump[14] && Dump[15] == MTK_CCIF_SRAM_TRACE_MAGIC &&
        Dump[16] == 0x12340000 && Dump[17] == 0x8000);
  CHECK(MtkCcifHifDumpSram(NULL, Dump) == MtkCcifHifInvalid);
  MdBlock.Fail = 1;
  CHECK(MtkCcifHifResetSram(&Ap, &Md, 0, 0) == MtkCcifHifIoError);
  MdBlock.Fail = 0;

  /* HS1: dl_header (control rx, data[1] = MD_INIT_START_BOOT, reserved =
   * MD_INIT_CHK_ID) then a 40-byte query. */
  memset(&ApBlock, 0, sizeof(ApBlock));
  ApBlock.Regs[0x40 + 1] = 0;
  ApBlock.Regs[0x40 + 2] = MTK_CCCI_CONTROL_RX | (0x8000U << 16);
  ApBlock.Regs[0x40 + 3] = MTK_MD_INIT_CHK_ID;
  for (unsigned I = 0; I < 10; I++) ApBlock.Regs[0x44 + I] = 0x11110000U + I;
  CHECK(MtkCcifHifResetQueues(&Hif) == MtkCcifHifOk);
  CHECK(MtkCcifHifReadHandshake1(&Hif, &Ap, 40, Buffer, sizeof(Buffer), &P) == MtkCcifHifOk);
  CHECK(P.Channel == MTK_CCCI_CONTROL_RX && P.Reserved == MTK_MD_INIT_CHK_ID && P.Assert && P.Bytes == 56);
  CHECK(Le32(Buffer + 16) == 0x11110000U && Le32(Buffer + 52) == 0x11110009U);
  CHECK(MtkCcifHifReadHandshake1(&Hif, &Ap, 40, Buffer, 55, &P) == MtkCcifHifTooSmall);
  CHECK(MtkCcifHifReadHandshake1(&Hif, &Ap, 42, Buffer, sizeof(Buffer), &P) == MtkCcifHifInvalid);
  CHECK(MtkCcifHifReadHandshake1(&Hif, &Ap, 500, Buffer, sizeof(Buffer), &P) == MtkCcifHifInvalid);

  /* HS2: up_header right after the query, payload after it, SRAM notify. */
  for (unsigned I = 0; I < sizeof(Payload); I++) Payload[I] = (uint8_t)(0x30 + I);
  CHECK(MtkCcifHifWriteHandshake2(&Hif, &Ap, 40, Payload, sizeof(Payload), MTK_CCCI_CONTROL_TX) == MtkCcifHifOk);
  const uint32_t *Up = &ApBlock.Regs[(0x100 + 16 + 40) / 4];
  CHECK(Up[0] == 0 && Up[1] == 16 + sizeof(Payload) && Up[2] == MTK_CCCI_CONTROL_TX && Up[3] == MTK_MD_INIT_CHK_ID);
  CHECK(Up[4] == Le32(Payload) && Up[19] == Le32(Payload + 60));
  CHECK(ApBlock.LastChannel == MTK_CCIF_CH_SRAM && (ApBlock.Regs[1] & (1U << 15)));
  CHECK(MtkCcifHifWriteHandshake2(&Hif, &Ap, 40, Payload, 62, 1) == MtkCcifHifInvalid);
  static uint8_t Large[512];
  CHECK(MtkCcifHifWriteHandshake2(&Hif, &Ap, 40, Large, 432, 1) == MtkCcifHifInvalid);
  ApBlock.LastChannel = 0;
  /* ccif_hif_fill_rt_header writes first; md_ccif_send then finds the channel
   * busy and only logs. */
  CHECK(MtkCcifHifWriteHandshake2(&Hif, &Ap, 40, Large, 420, 1) == MtkCcifHifBusy);
  CHECK(Up[1] == 16 + 420 && !Up[4] && !ApBlock.LastChannel);
  ApBlock.Regs[1] &= ~(1U << MTK_CCIF_CH_SRAM);
  CHECK(MtkCcifHifWriteHandshake2(&Hif, &Ap, 40, Large, 420, 1) == MtkCcifHifOk);
  CHECK(Up[1] == 16 + 420 && ApBlock.LastChannel == MTK_CCIF_CH_SRAM);
}

static void CoolingPath(void) {
  MTK_MD_COOLING Cooling = {0};
  memset(&ApBlock, 0, sizeof(ApBlock));
  CHECK(MtkCcifHifInitialize(&Hif, NormalMemory, NORMAL_BYTES, ExceptionMemory, EXCEPTION_BYTES) == MtkCcifHifOk);
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 0) == MtkCcifHifOk && !Hif.TxPackets);
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 101) == MtkCcifHifInvalid && !Hif.TxPackets);
  Hif.UseException = 1;
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 100) == MtkCcifHifInvalid && !Hif.TxPackets);
  Hif.UseException = 0;
  const uint8_t *Tx = Hif.Normal.View[0].Shared->Buffer + 80 * 1024;
  for (unsigned Reduction = 1; Reduction <= 100; ++Reduction) {
    unsigned Old = Cooling.SentState;
    unsigned Count = Hif.TxPackets;
    ApBlock.Regs[1] = 0;
    CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, Reduction) == MtkCcifHifOk);
    CHECK(Cooling.SentState >= Old && Cooling.SentState <= 7);
    if (Cooling.SentState == Old) {
      CHECK(Count == Hif.TxPackets);
      continue;
    }
    const uint8_t *P = Tx + Count * 32;
    CHECK(Hif.TxPackets == Count + 1 && ApBlock.LastChannel == 0);
    CHECK(Le32(P) == MTK_CCIF_PACKET_HEADER && Le32(P + 4) == 16);
    CHECK(Le32(P + 8) == 0xffffffffU && Le32(P + 12) == 0x112);
    CHECK(Le32(P + 16) == (0x80000003U | (Count << 16)));
    CHECK(Le32(P + 20) == (3U | (Count << 16)));
    CHECK(Le32(P + 24) == MTK_CCIF_PACKET_FOOTER);
  }
  CHECK(Cooling.SentState == 7 && Hif.TxPackets == 7 && Hif.TxSequence[3] == 7);
  /* Once the packet reached the ring, retry only the failed notification. */
  ApBlock.Fail = 1;
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 0) == MtkCcifHifIoError);
  CHECK(!Cooling.SentState && Cooling.NotifyPending && Hif.TxPackets == 8);
  CHECK(Le32(Tx + 7 * 32 + 20) == 0x103U);
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 0) == MtkCcifHifIoError && Hif.TxPackets == 8);
  ApBlock.Fail = 0;
  ApBlock.Regs[1] = 0;
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 0) == MtkCcifHifOk);
  CHECK(!Cooling.NotifyPending && Hif.TxPackets == 8 && ApBlock.Regs[1] == 1U);
  /* No free frame, no state change. The latest request can replace it. */
  Hif.Normal.View[0].Shared->Transmit.Read = Hif.Normal.View[0].Shared->Transmit.Write + 4;
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 100) == MtkCcifHifFull);
  CHECK(!Cooling.SentState && Hif.TxPackets == 8);
  Hif.Normal.View[0].Shared->Transmit.Read = Hif.Normal.View[0].Shared->Transmit.Write;
  CHECK(MtkCcifThermalUpdate(&Hif, &Ap, &Cooling, 1) == MtkCcifHifOk);
  CHECK(Cooling.SentState == 1 && Hif.TxPackets == 9 && !Cooling.NotifyPending);
}

int main(void) {
  Layout();
  SendPath();
  ReceivePath();
  ResetAndException();
  BootNotify();
  SharedAtNotify();
  Sram();
  CoolingPath();
  printf("CcifHifTest: %u checks, %u failures\n", Checks, Failures);
  return Failures ? 1 : 0;
}
