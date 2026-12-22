// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Host test of the always-on timer core against a model of the MediaTek
 * system timer comparator (CON/VAL, level interrupt) and of the Arm physical
 * timer. Time is driven by the test; nothing touches hardware. */
#define SYST_HOST_TEST 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "SystTimerCore.h"

static unsigned Checks;
#define CHECK(c) do { Checks++; if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* --- MediaTek SYST model. One timer tick is TimerScale system ticks. */
typedef struct {
    UINT32 Con, Val, Status, Loaded;
    UINT64 Now, Expiry, TimerScaleNum, TimerScaleDen;
    UINT32 Trace[16], TraceOffset[16], TraceCount;
} SYST_MODEL;
static SYST_MODEL M;

static int Line(void) { return M.Status && (M.Con & SYST_CON_IRQ_EN) && (M.Con & SYST_CON_EN); }
static void Advance(UINT64 Ticks)
{
    M.Now += Ticks;
    if (M.Loaded && (M.Con & SYST_CON_EN) && M.Now >= M.Expiry) { M.Status = 1; M.Loaded = 0; }
}
static UINT32 ModelRead(void *Context, UINT32 Offset)
{
    (void)Context;
    return Offset == SYST_CON_OFFSET ? M.Con : Offset == SYST_VAL_OFFSET ? M.Val : 0;
}
static void ModelWrite(void *Context, UINT32 Offset, UINT32 Value)
{
    (void)Context;
    if (M.TraceCount < 16) { M.TraceOffset[M.TraceCount] = Offset; M.Trace[M.TraceCount++] = Value; }
    if (Offset == SYST_CON_OFFSET) {
        if (Value & SYST_CON_IRQ_CLR) M.Status = 0;
        M.Con = Value & (SYST_CON_EN | SYST_CON_IRQ_EN);
        if (!(M.Con & SYST_CON_EN)) M.Loaded = 0;
    } else if (Offset == SYST_VAL_OFFSET) {
        M.Val = Value;
        M.Loaded = Value >= 3;  /* TIMER_SYNC_TICKS: a shorter load can be lost */
        M.Expiry = M.Now + ((UINT64)Value * M.TimerScaleNum) / M.TimerScaleDen;
    }
}
static UINT64 ModelCounter(void *Context) { (void)Context; return M.Now; }

/* --- Arm physical timer model (relative TVAL, IMASK, level). */
static UINT64 PhysCtl, PhysExpiry;
static UINT64 ReadPhysCtl(void *c) { (void)c; return PhysCtl | ((PhysCtl & 1) && M.Now >= PhysExpiry ? 4 : 0); }
static void WritePhysCtl(void *c, UINT64 v) { (void)c; PhysCtl = v & 3; }
static void WritePhysTval(void *c, UINT32 v) { (void)c; PhysExpiry = M.Now + v; }

static SYST_TIMER T;
static SYST_DIAG D;

static void SetupSyst(UINT32 TimerHz, UINT64 CounterHz)
{
    SYST_IO io;
    memset(&M, 0, sizeof(M));
    M.Now = 1000000;
    M.TimerScaleNum = CounterHz; M.TimerScaleDen = TimerHz;
    memset(&io, 0, sizeof(io));
    io.Read32 = ModelRead; io.Write32 = ModelWrite; io.ReadCounter = ModelCounter;
    SystDiagInit(&D, SYST_KIND_MTK_SYST);
    SystTimerSetup(&T, SYST_KIND_MTK_SYST, TimerHz, CounterHz, &io, &D);
}

static void TestDescriptor(void)
{
    SYST_CSRT_TIMER d;
    memset(&d, 0, sizeof(d));
    d.Version = SYST_DESCRIPTOR_VERSION; d.Kind = SYST_KIND_MTK_SYST;
    d.BaseAddress = 0x10017000; d.Size = 0x1000; d.Gsiv = 297; d.Frequency = 13000000;
    d.DiagAddress = 0x43F5E000; d.DiagSize = 0x1000;
    CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_SUCCESS);
    CHECK(SystValidateDescriptor(&d, sizeof(d) - 1) == SYST_STATUS_INVALID_PARAM);
    d.Gsiv = 30; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_INVALID_PARAM);  /* PPI cannot wake others */
    d.Gsiv = 297; d.Size = 0x44; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_INVALID_PARAM);
    d.Size = 0x1000; d.BaseAddress = 0x10017004; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_INVALID_PARAM);
    d.BaseAddress = 0x10017000; d.DiagAddress = 0x43F5E008; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_INVALID_PARAM);
    d.DiagAddress = 0x43F5E000; d.DiagSize = 0x80; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_INVALID_PARAM);
    d.DiagSize = 0x1000; d.InterruptFlags = 4; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_INVALID_PARAM);
    d.InterruptFlags = 0; d.Version = 2; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_NOT_SUPPORTED);
    d.Version = 1; d.Kind = 9; CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_NOT_SUPPORTED);
    d.Kind = SYST_KIND_ARM_PHYS; d.BaseAddress = 0; d.Gsiv = 30; d.Frequency = 0;
    CHECK(SystValidateDescriptor(&d, sizeof(d)) == SYST_STATUS_SUCCESS);
}

static void TestArmSequenceAndExpiry(void)
{
    SetupSyst(13000000, 13000000);
    CHECK(SystTimerInitialize(&T) == SYST_STATUS_SUCCESS && D.InitializeCount == 1 && M.Con == 0);
    M.TraceCount = 0;
    CHECK(SystTimerArm(&T, 1, 13000) == SYST_STATUS_SUCCESS);
    /* enable, clear stale status, load, enable interrupt */
    CHECK(M.TraceCount == 4);
    CHECK(M.TraceOffset[0] == SYST_CON_OFFSET && M.Trace[0] == SYST_CON_EN);
    CHECK(M.TraceOffset[1] == SYST_CON_OFFSET && M.Trace[1] == (SYST_CON_EN | SYST_CON_IRQ_CLR));
    CHECK(M.TraceOffset[2] == SYST_VAL_OFFSET && M.Trace[2] == 13000);
    CHECK(M.TraceOffset[3] == SYST_CON_OFFSET && M.Trace[3] == (SYST_CON_EN | SYST_CON_IRQ_EN));
    CHECK(T.Deadline == 1000000 + 13000);
    Advance(12999); CHECK(!Line());
    Advance(1); CHECK(Line());
    Advance(650);  /* interrupt latency: 50 us at 13 MHz */
    SystTimerAcknowledge(&T);
    CHECK(!Line() && (M.Con & SYST_CON_EN) && !(M.Con & SYST_CON_IRQ_EN));
    CHECK(D.AckCount == 1 && D.MaxLateTicks == 650 && T.Armed == 0);
    SystTimerStop(&T);
    CHECK(M.Con == 0 && D.StopCount == 1);
}

static void TestLimits(void)
{
    SetupSyst(13000000, 13000000);
    CHECK(SystTimerArm(&T, 0, 100) == SYST_STATUS_INVALID_PARAM && D.ArmRejectCount == 1 && !M.Loaded);
    for (UINT64 ticks = 0; ticks < 5; ticks++) {
        CHECK(SystTimerArm(&T, 1, ticks) == SYST_STATUS_SUCCESS && M.Val == (ticks < 3 ? 3 : ticks));
        Advance(4); CHECK(Line());
        SystTimerAcknowledge(&T);
    }
    CHECK(SystTimerArm(&T, 1, 0x1FFFFFFFFull) == SYST_STATUS_SUCCESS && M.Val == 0xFFFFFFFFu && D.ClampCount == 1);
    /* A clamped arm wakes early, never late: the HAL rearms for the rest. */
    CHECK(T.Deadline == M.Now + 0xFFFFFFFFull);
    CHECK(D.MaxArmTicks == 0xFFFFFFFFull && D.LastArmTicks == 0xFFFFFFFFull);
}

static void TestCounterScaling(void)
{
    /* Timer at 13 MHz, system counter at 26 MHz: deadlines in counter ticks. */
    SetupSyst(13000000, 26000000);
    CHECK(T.CounterScaleNum == 2 && T.CounterScaleDen == 1);
    CHECK(SystTimerArm(&T, 1, 0xFFFFFFFFull) == SYST_STATUS_SUCCESS);
    CHECK(T.Deadline == M.Now + 2ull * 0xFFFFFFFFull);
    /* 24 MHz counter, 13 MHz timer: reduced ratio, no overflow at the max. */
    SetupSyst(13000000, 24000000);
    CHECK(T.CounterScaleNum == 24 && T.CounterScaleDen == 13);
    CHECK(SystTimerArm(&T, 1, 0xFFFFFFFFull) == SYST_STATUS_SUCCESS);
    CHECK(T.Deadline == M.Now + (0xFFFFFFFFull * 24) / 13);
    /* Wake latency vs deadline over many arms: the comparator never fires
       before the deadline, and lateness is what the model adds. */
    for (UINT64 ticks = 1; ticks < 2000000; ticks = ticks * 3 + 7) {
        UINT64 late = ticks % 97;
        CHECK(SystTimerArm(&T, 1, ticks) == SYST_STATUS_SUCCESS);
        UINT64 deadline = T.Deadline;
        while (!Line()) Advance(1);
        CHECK(M.Now >= deadline);
        Advance(late);
        SystTimerAcknowledge(&T);
        CHECK(D.LastAckCounter - deadline >= late && D.LastAckCounter - deadline <= late + 1);
    }
    CHECK(D.MaxLateTicks <= 97);
}

static void TestStalePendingRearm(void)
{
    /* The HAL rearms with interrupts masked while an older expiry is still
       pending. A level line left high would deliver the stale interrupt; its
       acknowledge would then clear IRQ_EN of the new arm and lose the wake. */
    SetupSyst(13000000, 13000000);
    CHECK(SystTimerArm(&T, 1, 100) == SYST_STATUS_SUCCESS);
    Advance(200);
    CHECK(Line());
    CHECK(SystTimerArm(&T, 1, 1000) == SYST_STATUS_SUCCESS);
    CHECK(!Line());
    Advance(999); CHECK(!Line());
    Advance(1); CHECK(Line());
    SystTimerAcknowledge(&T);
    CHECK(!Line());
    /* Rearm before expiry replaces the deadline (no early wake). */
    CHECK(SystTimerArm(&T, 1, 5000) == SYST_STATUS_SUCCESS);
    Advance(4000);
    CHECK(SystTimerArm(&T, 1, 5000) == SYST_STATUS_SUCCESS);
    Advance(4999); CHECK(!Line());
    Advance(1); CHECK(Line());
    /* Stop while pending drops the line and leaves the block off. */
    SystTimerStop(&T);
    CHECK(!Line() && M.Con == 0 && !M.Loaded);
    /* Initialize after a reset finds the block in any state and disarms it. */
    M.Con = SYST_CON_EN | SYST_CON_IRQ_EN; M.Status = 1;
    CHECK(SystTimerInitialize(&T) == SYST_STATUS_SUCCESS && !Line() && M.Con == 0);
}

static void TestArmPhys(void)
{
    SYST_IO io;
    memset(&io, 0, sizeof(io));
    io.ReadCounter = ModelCounter; io.ReadPhysCtl = ReadPhysCtl;
    io.WritePhysCtl = WritePhysCtl; io.WritePhysTval = WritePhysTval;
    M.Now = 5000;
    SystDiagInit(&D, SYST_KIND_ARM_PHYS);
    SystTimerSetup(&T, SYST_KIND_ARM_PHYS, 24000000, 24000000, &io, &D);
    CHECK(SystTimerInitialize(&T) == SYST_STATUS_SUCCESS && PhysCtl == SYST_CNT_CTL_IMASK);
    CHECK(SystTimerArm(&T, 1, 0x100000000ull) == SYST_STATUS_SUCCESS);
    CHECK(PhysExpiry == 5000 + 0x7FFFFFFFull && PhysCtl == SYST_CNT_CTL_ENABLE);
    SystTimerAcknowledge(&T);
    CHECK(PhysCtl == SYST_CNT_CTL_IMASK && D.AckCount == 1);
}

static void TestDiagSequence(void)
{
    /* Every update is bracketed: an even Sequence means a consistent record. */
    SetupSyst(13000000, 13000000);
    UINT64 before = D.Sequence;
    SystTimerArm(&T, 1, 10);
    SystTimerAcknowledge(&T);
    SystTimerStop(&T);
    CHECK(D.Sequence == before + 6 && (D.Sequence & 1) == 0);
    CHECK(D.Magic == SYST_DIAG_MAGIC && D.Size == sizeof(SYST_DIAG) && D.RegisterStatus == 0xFFFFFFFFu);
    CHECK(sizeof(SYST_DIAG) <= SYST_DIAG_REGION_SIZE);
}

int main(void)
{
    TestDescriptor();
    TestArmSequenceAndExpiry();
    TestLimits();
    TestCounterScaling();
    TestStalePendingRearm();
    TestArmPhys();
    TestDiagSequence();
    printf("SystTimerCore host tests passed: %u checks\n", Checks);
    return 0;
}
