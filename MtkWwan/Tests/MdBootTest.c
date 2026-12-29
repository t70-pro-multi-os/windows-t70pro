/* SPDX-License-Identifier: GPL-2.0-only */
/* Modem start routine: handshake order, shared 30 s budget, early exception,
 * watchdog, stop, failures, and one boot run end to end through the CCIF SRAM
 * and control ring against an emulated modem. */
#include "../MdBoot.h"
#include "../CcifHif.h"
#include "../MdmDiag.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK(x) do { ++Checks; if (!(x)) { ++Failures; \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

#define QUERY_BYTES 40U

/* Scripted modem: events appear at given poll numbers. */
typedef struct {
  unsigned Poll;
  int HifFail, PowerFail, PowerCalls, HifCalls, Drops;
  int Hs1At, Hs2After, ExceptionAt, WdtAt, StopAt, Hs2EarlyAt, OldHs1;
  int RuntimeSent, RuntimeValid, Hs1Delivered, Hs2Delivered, RuntimeFail;
  int Violations;
  unsigned ReplyPeriod, ReplyUntil;
  uint64_t ReplyTime;
  unsigned Stages[16], StageCount;
  uint8_t Hs1[16 + QUERY_BYTES];
} SCRIPT;

static int HifStart(void *C) { SCRIPT *S = C; CHECK(S->Drops == 1); S->HifCalls++; return S->HifFail; }
static void ClearViolation(void *C) { SCRIPT *S = C; CHECK(S->HifCalls == 1 && !S->PowerCalls); S->Violations++; }
static int PowerStart(void *C) {
  SCRIPT *S = C;
  CHECK(S->Violations == 1);
  S->PowerCalls++;
  return S->PowerFail;
}
static void Drop(void *C) { ((SCRIPT *)C)->Drops++; }
static uint64_t NowMs(void *C) { return 1000 + (uint64_t)((SCRIPT *)C)->Poll * 20; }
static uint64_t ReplyTime(void *C) { return ((SCRIPT *)C)->ReplyTime; }
static void Wait(void *C, uint32_t Ms) { SCRIPT *S = C; CHECK(Ms == 20); S->Poll++; }
static void Stage(void *C, MTK_MD_BOOT_STATE State, uint32_t Detail) {
  SCRIPT *S = C; (void)Detail;
  if (S->StageCount < 16) S->Stages[S->StageCount++] = State;
}
static int SendRuntime(void *C, const uint8_t *Hs1, uint32_t Bytes, int Valid) {
  SCRIPT *S = C;
  CHECK(Hs1 == S->Hs1 && Bytes == (S->OldHs1 ? 16U : 16U + QUERY_BYTES));
  S->RuntimeSent = (int)S->Poll + 1;
  S->RuntimeValid = Valid;
  return S->RuntimeFail;
}
static int NextEvent(void *C, MTK_MD_EVENT *E) {
  SCRIPT *S = C;
  int P = (int)S->Poll;
  memset(E, 0, sizeof(*E));
  if (S->StopAt >= 0 && P == S->StopAt) { E->Id = MtkMdEventStop; return 1; }
  if (S->ExceptionAt >= 0 && P == S->ExceptionAt) { E->Id = MtkMdEventException; return 1; }
  if (S->WdtAt >= 0 && P == S->WdtAt) { E->Id = MtkMdEventWatchdog; return 1; }
  if (S->Hs2EarlyAt >= 0 && P == S->Hs2EarlyAt) { S->Hs2EarlyAt = -1; E->Id = MtkMdEventHs2; return 1; }
  if (S->Hs1At >= 0 && P == S->Hs1At && !S->Hs1Delivered) {
    S->Hs1Delivered = 1;
    E->Id = MtkMdEventHs1; E->Data = S->Hs1; E->Bytes = S->OldHs1 ? 16U : 16U + QUERY_BYTES;
    return 1;
  }
  if (S->RuntimeSent && S->ReplyPeriod && S->Poll <= S->ReplyUntil && S->Poll % S->ReplyPeriod == 0)
    S->ReplyTime = NowMs(C);
  if (S->RuntimeSent && S->Hs2After >= 0 && P == S->RuntimeSent + S->Hs2After && !S->Hs2Delivered) {
    S->Hs2Delivered = 1;
    E->Id = MtkMdEventHs2;
    return 1;
  }
  return 0;
}
static const MTK_MD_BOOT_OPS ScriptOps = {0, HifStart, ClearViolation, PowerStart, NextEvent, Drop, SendRuntime,
                                         NowMs, Wait, Stage, ReplyTime};

static void Reset(SCRIPT *S) {
  memset(S, 0, sizeof(*S));
  S->Hs1At = S->Hs2After = S->ExceptionAt = S->WdtAt = S->StopAt = S->Hs2EarlyAt = -1;
}
static MTK_MD_BOOT_RESULT Run(MTK_MD_BOOT *Boot, SCRIPT *S) {
  MTK_MD_BOOT_OPS Ops = ScriptOps;
  Ops.Context = S;
  return MtkMdBootStart(Boot, &Ops);
}

static void Scripted(void) {
  MTK_MD_BOOT Boot;
  SCRIPT S;
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 10; S.Hs2After = 5;
  CHECK(Run(&Boot, &S) == MtkMdBootOk);
  CHECK(Boot.State == MtkMdBootReady && Boot.BootCount == 1 && S.Drops == 1);
  CHECK(S.HifCalls == 1 && S.PowerCalls == 1 && S.RuntimeValid && S.RuntimeSent == 11 &&
        Boot.Hs1Ms == 200 && Boot.WaitMs == 320);
  CHECK(S.StageCount == 6 && S.Stages[0] == MtkMdBootStarting && S.Stages[1] == MtkMdBootHifStart &&
        S.Stages[2] == MtkMdBootPowerStart && S.Stages[3] == MtkMdBootWaitHs1 &&
        S.Stages[4] == MtkMdBootWaitHs2 && S.Stages[5] == MtkMdBootReady);
  /* Ready already: nothing runs. Not gated: refused. */
  Reset(&S);
  CHECK(Run(&Boot, &S) == MtkMdBootOk && !S.HifCalls);
  MtkMdBootSetException(&Boot);
  CHECK(Run(&Boot, &S) == MtkMdBootWrongState && !S.HifCalls);
  /* Restart after stop. */
  MtkMdBootSetStopped(&Boot);
  Reset(&S); S.Hs1At = 0; S.Hs2After = 0;
  CHECK(Run(&Boot, &S) == MtkMdBootOk && S.PowerCalls == 1 && Boot.BootCount == 2 && Boot.WaitMs == 20);

  /* HS1 never arrives: BOOT_TIMEOUT. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S);
  CHECK(Run(&Boot, &S) == MtkMdBootHs1Timeout && Boot.WaitMs == 30000 && Boot.State == MtkMdBootException);
  /* HS2 never arrives: the same budget covers both waits. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1000;
  CHECK(Run(&Boot, &S) == MtkMdBootHs2Timeout && Boot.WaitMs == 30000 && Boot.Hs1Got);
  /* Early exception, watchdog and stop end the wait at once. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 5; S.ExceptionAt = 7;
  CHECK(Run(&Boot, &S) == MtkMdBootEarlyException && Boot.WaitMs == 140 && Boot.State == MtkMdBootException);
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.WdtAt = 3;
  CHECK(Run(&Boot, &S) == MtkMdBootWatchdog && Boot.WaitMs == 60);
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.StopAt = 4;
  CHECK(Run(&Boot, &S) == MtkMdBootStopped && Boot.State == MtkMdBootStopping);
  /* HS2 before HS1 is ignored. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs2EarlyAt = 2; S.Hs1At = 4; S.Hs2After = 1;
  CHECK(Run(&Boot, &S) == MtkMdBootOk && Boot.IgnoredHs2 == 1 && Boot.WaitMs == 120);
  /* Old-style HS1 still gets runtime data, marked invalid. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.Hs2After = 1; S.OldHs1 = 1;
  CHECK(Run(&Boot, &S) == MtkMdBootOk && !S.RuntimeValid && Boot.Hs1Bytes == 16);
  /* Linux records a send error and continues to the received HS2. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.Hs2After = 0; S.RuntimeFail = -4;
  CHECK(Run(&Boot, &S) == MtkMdBootOk && Boot.RuntimeStatus == -4);
  CHECK(Boot.State == MtkMdBootReady && Boot.Hs1Got && S.Hs2Delivered && Boot.WaitMs == 40);
  /* With no HS2 the shared timeout still ends the attempt. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.RuntimeFail = -4;
  CHECK(Run(&Boot, &S) == MtkMdBootHs2Timeout && Boot.RuntimeStatus == -4 &&
        Boot.Hs1Got && Boot.WaitMs == 30000);
  /* A busy boot may answer HS2 after 30 seconds. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.Hs2After = 2250; S.ReplyPeriod = 100; S.ReplyUntil = 2252;
  CHECK(Run(&Boot, &S) == MtkMdBootOk && Boot.WaitMs == 45040 && Boot.LastReplyMs == 44000);
  /* When replies stop, the grace period ends. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.ReplyPeriod = 50; S.ReplyUntil = 1550;
  CHECK(Run(&Boot, &S) == MtkMdBootHs2Timeout && Boot.WaitMs == 36000 && Boot.LastReplyMs == 31000);
  /* The SD-backed modem file service still had successful replies at 91 s. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.Hs2After = 4900; S.ReplyPeriod = 50; S.ReplyUntil = 4902;
  CHECK(Run(&Boot, &S) == MtkMdBootOk && Boot.WaitMs == 98040);
  /* Continuous activity also has an upper bound. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.ReplyPeriod = 50; S.ReplyUntil = MTK_MD_BOOT_MAX_TIMEOUT_MS / MTK_MD_BOOT_POLL_MS + 10;
  CHECK(Run(&Boot, &S) == MtkMdBootHs2Timeout && Boot.WaitMs == MTK_MD_BOOT_MAX_TIMEOUT_MS);
  /* Activity does not mask a failed runtime send or a stop. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.RuntimeFail = -4; S.ReplyPeriod = 50; S.ReplyUntil = MTK_MD_BOOT_MAX_TIMEOUT_MS / MTK_MD_BOOT_POLL_MS + 10;
  CHECK(Run(&Boot, &S) == MtkMdBootHs2Timeout && Boot.WaitMs == MTK_MD_BOOT_TIMEOUT_MS);
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.Hs1At = 1; S.StopAt = 1750; S.ReplyPeriod = 50; S.ReplyUntil = MTK_MD_BOOT_MAX_TIMEOUT_MS / MTK_MD_BOOT_POLL_MS + 10;
  CHECK(Run(&Boot, &S) == MtkMdBootStopped && Boot.WaitMs == 35000);
  /* HIF and power failures. */
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.HifFail = -5;
  CHECK(Run(&Boot, &S) == MtkMdBootHifFailed && !S.PowerCalls && Boot.HifStatus == -5 && !Boot.BootCount);
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  Reset(&S); S.PowerFail = 3;
  CHECK(Run(&Boot, &S) == MtkMdBootStartFailed && Boot.PowerStatus == 3 && !Boot.BootCount);
  CHECK(MtkMdBootStart(&Boot, NULL) == MtkMdBootInvalid);
  /* Control classification. */
  CHECK(MtkMdBootClassifyControl(0, 0x5555FFFFU) == MtkMdEventHs1);
  CHECK(MtkMdBootClassifyControl(0, 0) == MtkMdEventHs2);
  /* An exception record alone does not initiate the exception flow. */
  CHECK(MtkMdBootClassifyControl(4, 0) == MtkMdEventNone && MtkMdBootClassifyControl(5, 0) == MtkMdEventNone);
  CHECK(MtkMdBootClassifyControl(6, 0) == MtkMdEventNone && MtkMdBootClassifyControl(8, 0) == MtkMdEventNone);
  CHECK(MtkMdBootClassifyControl(7, 0) == MtkMdEventNone && MtkMdBootClassifyControl(0x101, 0) == MtkMdEventNone);
}

/* End to end: an emulated modem answers through CCIF SRAM and ring 0. */
#define NORMAL_BYTES (16U * 40U + (392U + 328U) * 1024U)
#define EXCEPTION_BYTES (16U * 40U + 120U * 1024U)
static uint64_t NormalMemory[(NORMAL_BYTES + 64) / 8];
static uint64_t ExceptionMemory[(EXCEPTION_BYTES + 64) / 8];
typedef struct { uint32_t Regs[0x400 / 4]; } BLOCK;
typedef struct {
  BLOCK Ap, Md;
  MTK_CCIF_HIF Hif;
  MTK_CCCI_CCIF_IO ApIo, MdIo;
  unsigned Poll, PoweredAt, Hs2Due;
  int Powered, RuntimeOk;
  uint8_t Message[512];
  uint32_t RuntimeWords[8];
} MODEM;
static int RegRead(void *C, uint32_t O, uint32_t *V) { *V = ((BLOCK *)C)->Regs[O / 4]; return 0; }
static int RegWrite(void *C, uint32_t O, uint32_t V) {
  BLOCK *B = C;
  if (O == 0x04) B->Regs[1] |= V; else B->Regs[O / 4] = V;
  return 0;
}
static void ModemStep(MODEM *M) {
  /* Modem boots 3 polls after power: HS1 into the AP SRAM + channel 15. */
  if (M->Powered && M->Poll == M->PoweredAt + 3) {
    M->Powered = 0;
    M->Ap.Regs[0x40] = 0; M->Ap.Regs[0x41] = 0;
    M->Ap.Regs[0x42] = MTK_CCCI_CONTROL_RX; M->Ap.Regs[0x43] = MTK_MD_INIT_CHK_ID;
    for (unsigned I = 0; I < QUERY_BYTES / 4; I++) M->Ap.Regs[0x44 + I] = 0xA0000000U + I;
    M->Ap.Regs[0x10 / 4] |= 1U << MTK_CCIF_CH_SRAM;
  }
  /* The AP rang H2D_SRAM: check the up_header and runtime payload. */
  if (M->Ap.Regs[1] & (1U << MTK_CCIF_CH_SRAM)) {
    const uint32_t *Up = &M->Ap.Regs[(0x100 + 16 + QUERY_BYTES) / 4];
    M->RuntimeOk = Up[0] == 0 && Up[1] == 16 + sizeof(M->RuntimeWords) && Up[2] == MTK_CCCI_CONTROL_TX &&
                   Up[3] == MTK_MD_INIT_CHK_ID && !memcmp(&Up[4], M->RuntimeWords, sizeof(M->RuntimeWords));
    M->Ap.Regs[1] &= ~(1U << MTK_CCIF_CH_SRAM);
    M->Hs2Due = M->Poll + 2;
  }
  if (M->Hs2Due && M->Poll == M->Hs2Due && M->RuntimeOk) {
    MTK_CCCI_RING_VIEW *V = &M->Hif.Normal.View[0];
    uint8_t Frame[32] = {0};
    uint32_t L = V->Shared->Receive.Length, W = V->Shared->Receive.Write;
    Frame[0] = 0xBB; Frame[1] = 0xAA; Frame[2] = 0xBB; Frame[3] = 0xAA; Frame[4] = 16;
    Frame[8 + 8] = MTK_CCCI_CONTROL_RX; Frame[8 + 11] = 0x80;  /* seq 0, assert */
    for (int I = 24; I < 32; I += 4) { Frame[I] = 0xFF; Frame[I + 1] = 0xEE; Frame[I + 2] = 0xDD; Frame[I + 3] = 0xCC; }
    for (unsigned I = 0; I < 32; I++) V->Shared->Buffer[(W + I) % L] = Frame[I];
    V->Shared->Receive.Write = (W + 32) % L;
    M->Ap.Regs[0x10 / 4] |= 1U << 0;
    M->Hs2Due = 0;
  }
}
static int MHif(void *C) {
  MODEM *M = C;
  if (MtkCcifHifResetQueues(&M->Hif) != MtkCcifHifOk) return 1;
  return MtkCcifHifResetSram(&M->ApIo, &M->MdIo, 0x40000000, 0x1000) != MtkCcifHifOk;
}
static int MPower(void *C) { MODEM *M = C; M->Powered = 1; M->PoweredAt = M->Poll; return 0; }
static int MNext(void *C, MTK_MD_EVENT *E) {
  MODEM *M = C;
  MTK_CCIF_PACKET P;
  uint32_t Pending = M->Ap.Regs[0x10 / 4];
  ModemStep(M);
  Pending = M->Ap.Regs[0x10 / 4];
  memset(E, 0, sizeof(*E));
  if (Pending & (1U << MTK_CCIF_CH_SRAM)) {
    M->Ap.Regs[0x10 / 4] &= ~(1U << MTK_CCIF_CH_SRAM);
    if (MtkCcifHifReadHandshake1(&M->Hif, &M->ApIo, QUERY_BYTES, M->Message, sizeof(M->Message), &P) != MtkCcifHifOk)
      return 0;
    E->Id = MtkMdBootClassifyControl(P.Data1, P.Reserved);
    E->Data = M->Message; E->Bytes = P.Bytes;
    return 1;
  }
  if (Pending & 1U) {
    M->Ap.Regs[0x10 / 4] &= ~1U;
    if (MtkCcifHifReceive(&M->Hif, 0, M->Message, sizeof(M->Message), &P) != MtkCcifHifOk) return 0;
    if (P.Channel != MTK_CCCI_CONTROL_RX) return 0;
    E->Id = MtkMdBootClassifyControl(P.Data1, P.Reserved);
    return 1;
  }
  return 0;
}
static int MRuntime(void *C, const uint8_t *Hs1, uint32_t Bytes, int Valid) {
  MODEM *M = C;
  (void)Hs1;
  CHECK(Valid && Bytes == 16 + QUERY_BYTES && Hs1[16] == 0x00 && Hs1[19] == 0xA0);
  for (unsigned I = 0; I < 8; I++) M->RuntimeWords[I] = 0x52540000U + I;
  return MtkCcifHifWriteHandshake2(&M->Hif, &M->ApIo, QUERY_BYTES, M->RuntimeWords, sizeof(M->RuntimeWords),
                                   MTK_CCCI_CONTROL_TX) != MtkCcifHifOk;
}
static uint64_t MNow(void *C) { return (uint64_t)((MODEM *)C)->Poll * 20; }
static void MWait(void *C, uint32_t Ms) { (void)Ms; ((MODEM *)C)->Poll++; }
static void MNothing(void *C) { (void)C; }

static void EndToEnd(void) {
  static MODEM M;
  MTK_MD_BOOT Boot;
  MTK_MD_BOOT_OPS Ops = {&M, MHif, MNothing, MPower, MNext, MNothing, MRuntime, MNow, MWait, NULL, NULL};
  memset(&M, 0, sizeof(M));
  M.ApIo = (MTK_CCCI_CCIF_IO){&M.Ap, RegRead, RegWrite};
  M.MdIo = (MTK_CCCI_CCIF_IO){&M.Md, RegRead, RegWrite};
  CHECK(MtkCcifHifInitialize(&M.Hif, NormalMemory, NORMAL_BYTES, ExceptionMemory, EXCEPTION_BYTES) == MtkCcifHifOk);
  MtkMdBootInitialize(&Boot, QUERY_BYTES);
  CHECK(MtkMdBootStart(&Boot, &Ops) == MtkMdBootOk);
  CHECK(M.RuntimeOk && Boot.Hs1Bytes == 56 && Boot.WaitMs == 100 && Boot.State == MtkMdBootReady);
  CHECK(M.Hif.RxSequence[MTK_CCCI_CONTROL_RX] == 0 && !M.Hif.SequenceGaps);
  CHECK(M.Ap.Regs[0x40 + 125] == MTK_CCIF_SRAM_TRACE_MAGIC);
}

/* The Stage value that each boot state leaves in the registry. */
static void Record(void) {
  CHECK(MdmDiagStageFromBootState(MtkMdBootHifStart) == MdmDiagStageBootHif);
  CHECK(MdmDiagStageFromBootState(MtkMdBootPowerStart) == MdmDiagStageBootPower);
  CHECK(MdmDiagStageFromBootState(MtkMdBootWaitHs1) == MdmDiagStageBootWaitHs1);
  CHECK(MdmDiagStageFromBootState(MtkMdBootWaitHs2) == MdmDiagStageBootWaitHs2);
  CHECK(MdmDiagStageFromBootState(MtkMdBootReady) == MdmDiagStageReady);
  CHECK(MdmDiagStageFromBootState(MtkMdBootException) == MdmDiagStageNone);
}

int main(void) {
  Scripted();
  EndToEnd();
  Record();
  printf("MdBootTest: %u checks, %u failures\n", Checks, Failures);
  return Failures ? 1 : 0;
}
