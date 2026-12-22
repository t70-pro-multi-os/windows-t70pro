/* SPDX-License-Identifier: GPL-2.0-only */
/* Modem exception flow against a scripted gen 6295 modem: doorbell order,
 * the MD_EX messages, where the record comes from, its fields and the stock
 * time limits. */
#include "../MdException.h"
#include "../CcifHif.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK(x) do { ++Checks; if (!(x)) { ++Failures; \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
#define BIT(n) (1U << (n))

static MTK_MD_EXCEPTION E;
static struct {
  uint64_t Now;
  uint32_t Sent[8], SentCount, Answers, Cleared, Sram1;
  int Silent;          /* the modem stops after this many doorbells */
  int NoPass, StopAt;
  uint32_t Due;        /* D2H bits to raise at the next service */
  uint8_t Record[MTK_MD_EE_OVERVIEW_BYTES], Message[16 + 3000];
  uint32_t MessageRecord;
} M;

static void Put32(uint8_t *P, uint32_t V) {
  P[0] = (uint8_t)V; P[1] = (uint8_t)(V >> 8); P[2] = (uint8_t)(V >> 16); P[3] = (uint8_t)(V >> 24);
}
static int Control(uint32_t Message, uint32_t Check, uint32_t Payload) {
  Put32(M.Message, 0xFFFFFFFFU); Put32(M.Message + 4, Message);
  Put32(M.Message + 8, 0); Put32(M.Message + 12, Check);
  return MtkMdExceptionMessage(&E, M.Message, 16 + Payload);
}
static uint32_t Service(void *C) {
  (void)C;
  uint32_t Due = M.Due;
  M.Due = 0;
  if (M.SentCount == 2 && !M.Silent && !Due && !(E.Flags & MTK_MD_EE_MSG_GET)) {
    /* Queues are reset: MD_EX, then the record is ready, then PASS. */
    M.Answers += (uint32_t)Control(MTK_MD_EX, MTK_MD_EX_CHK_ID, 0);
    CHECK(!Control(MTK_MD_EX_REC_OK, MTK_MD_EX_REC_OK_CHK_ID, M.MessageRecord));
    if (!M.NoPass) CHECK(!Control(MTK_MD_EX_PASS, 0, 0));
  }
  return Due;
}
static void Send(void *C, uint32_t Channel) {
  (void)C;
  M.Sent[M.SentCount++] = Channel;
  if (M.Silent) return;
  /* INIT_DONE and CLEARQ_DONE can come together. */
  M.Due = Channel == MTK_CCIF_CH_H2D_EXCEPTION_ACK ?
      BIT(MTK_CCIF_CH_D2H_EXCEPTION_INIT_DONE) | BIT(MTK_CCIF_CH_D2H_EXCEPTION_CLEARQ_DONE) :
      BIT(MTK_CCIF_CH_D2H_EXCEPTION_ALLQ_RESET);
}
static void ClearViolation(void *C) { (void)C; M.Cleared = M.SentCount; }
static uint32_t ReadShared(void *C, uint8_t *Record, uint32_t Bytes) {
  (void)C;
  CHECK(Bytes == sizeof(M.Record));
  memcpy(Record, M.Record, Bytes);
  return Bytes;
}
static void ReadSram(void *C, uint32_t Words[MTK_MD_EE_SRAM_WORDS]) {
  (void)C;
  for (unsigned I = 0; I < MTK_MD_EE_SRAM_WORDS; I++) Words[I] = I;
  Words[1] = M.Sram1;
}
static int Stopping(void *C) { (void)C; return M.StopAt && M.Now >= (uint64_t)M.StopAt; }
static uint64_t NowMs(void *C) { (void)C; return M.Now; }
static void Wait(void *C, uint32_t Ms) { (void)C; CHECK(Ms == 10 || Ms == 20); M.Now += Ms; }
static const MTK_MD_EXCEPTION_OPS Ops = {0, Service, Send, ClearViolation, ReadShared, ReadSram,
                                         Stopping, NowMs, Wait};

static void Overview(uint8_t *R, unsigned Offender, uint16_t Type, uint8_t Class) {
  memset(R, 0, MTK_MD_EE_OVERVIEW_BYTES);
  Put32(R, 0xAB000001U); Put32(R + 4, 8);
  for (unsigned I = 0; I < 8; I++) snprintf((char *)R + 8 + I * 12, 11, "CORE%u", I);
  R[8 + Offender * 12 + 11] = 1;
  R[104] = (uint8_t)Type; R[105] = (uint8_t)(Type >> 8); R[107] = Class;
}
static void AssertRecord(uint8_t *R) {
  Overview(R, 0, 0x50, MTK_MD_EE_CLASS_ASSERT);
  strcpy((char *)R + 112, "mcu/driver/rpc/src/rpc.c");
  Put32(R + 368, 1234); Put32(R + 372, 0xA1); Put32(R + 376, 0xA2); Put32(R + 380, 0xA3); Put32(R + 384, 0x9012345U);
}
static void Reset(void) { memset(&M, 0, sizeof(M)); memset(&E, 0, sizeof(E)); AssertRecord(M.Record); }

static void Flow(void) {
  MTK_MD_EE_INFO I;
  /* Before HS2: the record is in shared memory. */
  Reset();
  CHECK(!Control(MTK_MD_EX, MTK_MD_EX_CHK_ID, 0) && !E.Flags); /* not in EXCEPTION */
  MtkMdExceptionRun(&E, &Ops, MtkMdEeException, BIT(MTK_CCIF_CH_D2H_EXCEPTION_INIT) | BIT(2), 0);
  CHECK(M.SentCount == 2 && M.Sent[0] == MTK_CCIF_CH_H2D_EXCEPTION_ACK &&
        M.Sent[1] == MTK_CCIF_CH_H2D_EXCEPTION_CLEARQ_ACK && M.Cleared == 2 && M.Answers == 1);
  CHECK(E.Flags == (MTK_MD_EE_FLOW_START | MTK_MD_EE_SWINT_GET | MTK_MD_EE_MSG_GET | MTK_MD_EE_OK_MSG_GET |
                    MTK_MD_EE_PASS_MSG_GET));
  CHECK(E.Channels == (BIT(17) | BIT(18) | BIT(19) | BIT(2)) && M.Now < 100);
  CHECK(!E.FromMessage && E.RecordBytes == MTK_MD_EE_OVERVIEW_BYTES && E.Sram[17] == 17);
  MtkMdExceptionParse(E.Record, E.RecordBytes, &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_ASSERT && I.Type == 0x50 && I.Line == 1234 && I.Para[0] == 0xA1 &&
        I.Para[1] == 0xA2 && I.Para[2] == 0xA3 && I.Lr == 0x9012345U);
  CHECK(!strcmp(I.File, "mcu/driver/rpc/src/rpc.c") && !strcmp(I.Core, "CORE0"));

  /* Before HS1 the modem has no shared memory and sends the record. */
  Reset();
  memset(M.Record, 0xFF, sizeof(M.Record));
  M.MessageRecord = 3000;
  AssertRecord(M.Message + 16);
  MtkMdExceptionRun(&E, &Ops, MtkMdEeException, BIT(MTK_CCIF_CH_D2H_EXCEPTION_INIT), 1);
  CHECK((E.Flags & MTK_MD_EE_DUMP_IN_GPD) && E.FromMessage && E.RecordBytes == MTK_MD_EE_RECORD_BYTES);
  MtkMdExceptionParse(E.Record, E.RecordBytes, &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_ASSERT && I.Line == 1234);
  /* The boot trace selects the message after HS1 too. */
  Reset();
  M.Sram1 = 0x207; M.MessageRecord = 100;
  MtkMdExceptionRun(&E, &Ops, MtkMdEeException, BIT(MTK_CCIF_CH_D2H_EXCEPTION_INIT), 0);
  CHECK(E.FromMessage && E.RecordBytes == 100);
  MtkMdExceptionParse(E.Record, E.RecordBytes, &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_INVALID);
}

static void Limits(void) {
  /* A dead modem: every stock wait runs out and the region is still read. */
  Reset(); M.Silent = 1;
  MtkMdExceptionRun(&E, &Ops, MtkMdEeException, BIT(MTK_CCIF_CH_D2H_EXCEPTION_INIT), 1);
  CHECK(M.SentCount == 2 && M.Now == 3 * MTK_MD_EE_HANDSHAKE_MS + 2 * MTK_MD_EE_MESSAGE_MS);
  CHECK(!E.Channels && !E.FromMessage && E.RecordBytes == MTK_MD_EE_OVERVIEW_BYTES);
  Reset(); M.NoPass = 1;
  MtkMdExceptionRun(&E, &Ops, MtkMdEeException, BIT(MTK_CCIF_CH_D2H_EXCEPTION_INIT), 0);
  CHECK(!(E.Flags & MTK_MD_EE_PASS_MSG_GET) && M.Now >= MTK_MD_EE_MESSAGE_MS && M.Now < 11000);
  /* Stopping ends it at once. */
  Reset(); M.Silent = 1; M.StopAt = 100;
  MtkMdExceptionRun(&E, &Ops, MtkMdEeException, BIT(MTK_CCIF_CH_D2H_EXCEPTION_INIT), 0);
  CHECK(M.Now == 100);
  /* No handshake for the watchdog and the handshake timeouts. */
  for (unsigned Reason = MtkMdEeHs1Timeout; Reason <= MtkMdEeWatchdog; Reason++) {
    Reset(); M.Sram1 = 0x200;
    MtkMdExceptionRun(&E, &Ops, (MTK_MD_EE_REASON)Reason, 0, Reason == MtkMdEeHs1Timeout);
    CHECK(!M.SentCount && !M.Now && !M.Cleared && !E.FromMessage && E.RecordBytes == MTK_MD_EE_OVERVIEW_BYTES);
    CHECK(E.Flags == (Reason == MtkMdEeWatchdog ? MTK_MD_EE_FLOW_START | MTK_MD_EE_WDT_GET : 0U));
  }
  /* Message checks. */
  CHECK(!Control(MTK_MD_EX, 0, 0) && !Control(MTK_MD_EX_REC_OK, MTK_MD_EX_CHK_ID, 0) && !Control(7, 0, 0));
  CHECK(!(E.Flags & (MTK_MD_EE_MSG_GET | MTK_MD_EE_OK_MSG_GET)));
  CHECK(!Control(MTK_MD_DRV_VER_ERROR, 0, 0) && (E.Flags & MTK_MD_EE_VERSION_ERROR));
  CHECK(!MtkMdExceptionMessage(&E, M.Message, 15));
}

static void Records(void) {
  uint8_t R[MTK_MD_EE_OVERVIEW_BYTES];
  MTK_MD_EE_INFO I;
  Overview(R, 2, 0x30, MTK_MD_EE_CLASS_FATAL);
  for (unsigned K = 0; K < 3; K++) Put32(R + 112 + K * 4, 0xC0 + K);
  memcpy(R + 124, "NVRAMTSK", 8);
  R[133] = 1;
  for (unsigned K = 0; K < 6; K++) Put32(R + 140 + K * 4, 0xD0 + K);
  strcpy((char *)R + 164, "nvram_main.c");
  MtkMdExceptionParse(R, sizeof(R), &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_FATAL && I.Type == 0x30 && I.Code[0] == 0xC0 && I.Code[2] == 0xC2);
  CHECK(!strcmp(I.Task, "NVRAMTSK") && !strcmp(I.File, "nvram_main.c") && !strcmp(I.Core, "CORE2"));
  CHECK(I.Status == 0xD0 && I.Sp == 0xD1 && I.Pc == 0xD2 && I.Lr == 0xD3 && I.Address == 0xD4 &&
        I.Cause == 0xD5);
  R[124] = 0xCC; R[133] = 0;
  MtkMdExceptionParse(R, sizeof(R), &I);
  CHECK(!I.Task[0] && !I.File[0]);
  R[107] = 9;
  MtkMdExceptionParse(R, sizeof(R), &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_INVALID);
  /* overview_verno 0xABxxyyyy with xx 0, at most eight cores. */
  AssertRecord(R); R[4] = 9;
  MtkMdExceptionParse(R, sizeof(R), &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_INVALID);
  AssertRecord(R); Put32(R, 0xAB010001U);
  MtkMdExceptionParse(R, sizeof(R), &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_INVALID);
  AssertRecord(R); memset(R + 112, 'x', 256);
  MtkMdExceptionParse(R, sizeof(R), &I);
  CHECK(strlen(I.File) == 255 && I.Line == 1234);
  MtkMdExceptionParse(R, sizeof(R) - 1, &I);
  CHECK(I.Class == MTK_MD_EE_CLASS_INVALID);
}

int main(void) {
  Flow();
  Limits();
  Records();
  printf("MdExceptionTest: %u checks, %u failures\n", Checks, Failures);
  return Failures ? 1 : 0;
}
