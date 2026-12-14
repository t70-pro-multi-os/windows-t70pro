// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Host tests of the deep-idle core: boot guard, record page ownership across
 * boots and resets, CSRT lookup and per-CPU accounting. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "DeepIdleCore.h"
#define SYST_HOST_TEST 1
#include "../MtkSystTimer/SystTimerCore.h"

static unsigned Checks;
#define CHECK(c) do { Checks++; if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static _Alignas(8) uint8_t Page[MTK_IDLE_PAGE_SIZE];
#define BOOT ((MTK_IDLE_BOOT_HEADER *)(Page + MTK_IDLE_BOOT_OFFSET))
#define SESSION ((MTK_IDLE_SESSION *)(Page + MTK_IDLE_SESSION_OFFSET))
#define DIAG ((SYST_DIAG *)(Page + MTK_IDLE_TIMER_OFFSET))

/* The HAL extension's part of a boot, as HalExtension.c does it. */
static void HalRegisters(int Initialized)
{
    SystDiagInit(DIAG, SYST_KIND_MTK_SYST);
    DIAG->BootSequence = BOOT->Sequence;
    DIAG->RegisterStatus = 0;
    DIAG->InitializeCount = Initialized ? 1 : 0;
}

static void TestStateTable(void)
{
    /* Values of the stock effective DTB idle-states node. */
    CHECK(MtkIdleStateDesc(0, 1)->PowerState == 0x00010001 && MtkIdleStateDesc(6, 1)->PowerState == 0x00010002);
    CHECK(MtkIdleStateDesc(5, 2)->PowerState == 0x01010101 && MtkIdleStateDesc(7, 2)->PowerState == 0x01010102);
    CHECK(MtkIdleStateDesc(0, 3)->PowerState == 0x01010701 && MtkIdleStateDesc(7, 3)->PowerState == 0x01010701);
    CHECK(MtkIdleStateDesc(0, 1)->LatencyUs == 50 + 100 && MtkIdleStateDesc(0, 1)->BreakEvenUs == 1600);
    CHECK(MtkIdleStateDesc(6, 1)->BreakEvenUs == 1400 && MtkIdleStateDesc(6, 2)->BreakEvenUs == 1900);
    CHECK(MtkIdleStateDesc(0, 2)->LatencyUs == 100 + 250 && MtkIdleStateDesc(0, 3)->LatencyUs == 450 + 600);
    CHECK(MtkIdleStateDesc(8, 1) == 0 && MtkIdleStateDesc(0, 4) == 0);
    for (uint32_t cpu = 0; cpu < 8; cpu++)
        for (uint32_t s = 1; s < MTK_IDLE_STATES; s++) {
            const MTK_IDLE_STATE_DESC *d = MtkIdleStateDesc(cpu, s);
            /* Power-down bit set, original StateID format, monotonic depth. */
            CHECK((d->PowerState & 0x10000u) && !(d->PowerState & 0x40000000u));
            CHECK(d->LatencyUs > MtkIdleStateDesc(cpu, s - 1)->LatencyUs);
        }
}

static void TestGuardLadder(void)
{
    MTK_IDLE_GUARD g;
    uint32_t flags = 0, level;
    MtkIdleGuardDefaults(&g);
    /* Clean boots climb one level at a time once each level was used. */
    for (uint32_t expect = 1; expect <= 3; expect++) {
        flags = 0;
        level = MtkIdleGuardBoot(&g, &flags);
        CHECK(level == expect && flags == 0);
        g.Running = level;
        MtkIdleGuardClean(&g, level, MTK_IDLE_CONFIRM_RESUMES);
        CHECK(g.Confirmed == expect && g.Running == 0);
    }
    flags = 0;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 3);
    /* A clean boot without enough use of the deepest state does not promote. */
    MtkIdleGuardDefaults(&g);
    level = MtkIdleGuardBoot(&g, &flags);
    g.Running = level;
    MtkIdleGuardClean(&g, level, MTK_IDLE_CONFIRM_RESUMES - 1);
    CHECK(g.Confirmed == 0 && MtkIdleGuardBoot(&g, &flags) == 1);
    /* A boot that never armed (shut down early) changes nothing. */
    MtkIdleGuardClean(&g, 1, 1000);
    CHECK(g.Confirmed == 0);
    /* Policy 0 keeps WFI only; policy 1 stops at cpuoff. */
    MtkIdleGuardDefaults(&g); g.Policy = 0;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 0);
    MtkIdleGuardDefaults(&g); g.Policy = 1; g.Confirmed = 3;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 1);
}

static void TestGuardFallback(void)
{
    MTK_IDLE_GUARD g;
    uint32_t flags;
    MtkIdleGuardDefaults(&g);
    g.Confirmed = 1;
    /* Trial of clusteroff hangs: the next boot is WFI only and recorded. */
    flags = 0;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 2);
    g.Running = 2;                     /* armed, then the boot never ended */
    flags = 0;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 0 && (flags & MTK_IDLE_GUARD_FALLBACK));
    CHECK(g.Fallbacks == 1 && g.LastFailure == 2 && g.Cap == 1 && g.Running == 0);
    /* The fallback boot itself never arms, so the boot after it resumes at
       the last confirmed level and never retries the retired state. */
    flags = 0;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 1 && flags == 0);
    g.Running = 1;
    MtkIdleGuardClean(&g, 1, 5000);
    flags = 0;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 1);

    /* A confirmed level gets one retry: two unclean ends retire it. */
    MtkIdleGuardDefaults(&g);
    g.Confirmed = 3;
    flags = 0; CHECK(MtkIdleGuardBoot(&g, &flags) == 3);
    g.Running = 3;
    flags = 0; CHECK(MtkIdleGuardBoot(&g, &flags) == 0 && g.Strikes == 1 && g.Cap == 3);
    flags = 0; CHECK(MtkIdleGuardBoot(&g, &flags) == 3);
    g.Running = 3;
    flags = 0; CHECK(MtkIdleGuardBoot(&g, &flags) == 0 && g.Cap == 2 && g.Confirmed == 2 && g.Strikes == 0);
    CHECK(g.Fallbacks == 2);
    flags = 0; CHECK(MtkIdleGuardBoot(&g, &flags) == 2);
    /* A clean end clears the strike count. */
    MtkIdleGuardDefaults(&g); g.Confirmed = 2; g.Strikes = 1;
    flags = 0; CHECK(MtkIdleGuardBoot(&g, &flags) == 3);
    g.Running = 3; MtkIdleGuardClean(&g, 3, 0);
    CHECK(g.Strikes == 0 && g.Confirmed == 2);

    /* Corrupt registry values are clamped, never trusted as "safe". */
    MtkIdleGuardDefaults(&g);
    g.Policy = 99; g.Cap = 7; g.Confirmed = 9; g.Running = 0xFFFFFFFFu;
    flags = 0;
    CHECK(MtkIdleGuardBoot(&g, &flags) == 0 && (flags & MTK_IDLE_GUARD_FALLBACK));
    CHECK(g.LastFailure == 3 && g.Policy == 3 && g.Cap <= 3 && g.Confirmed <= g.Cap);
}

static void TestPageOwnership(void)
{
    /* Cold boot: garbage is discarded. */
    memset(Page, 0xA5, sizeof(Page));
    CHECK(MtkIdleBootAdvance(Page) == 0);
    CHECK(BOOT->Sequence == 1 && BOOT->Retained == 0 && BOOT->PreviousSequence == 0);
    CHECK(MtkIdleBootHeaderValid(BOOT) && SESSION->Magic == 0);
    CHECK(!MtkIdleTimerActive(Page) && !MtkIdlePreviousSession(Page));
    /* Timer registered and initialized in this boot. */
    HalRegisters(1);
    CHECK(MtkIdleTimerActive(Page));
    MtkIdleSessionStart(SESSION, BOOT->Sequence, 2, 0, 13000000);
    MtkIdleEnter(&SESSION->Cpu[3], 2, 5000);  /* CPU3 hangs inside clusteroff */
    /* Warm reset: the session survives and is recognised as the previous one. */
    CHECK(MtkIdleBootAdvance(Page) == 1);
    CHECK(BOOT->Sequence == 2 && BOOT->PreviousSequence == 1 && BOOT->Retained == 1);
    CHECK(MtkIdlePreviousSession(Page) && MtkIdleInsideMask(SESSION) == (1u << 3));
    CHECK(SESSION->Cpu[3].Last == 2 && SESSION->Cpu[3].EnterCounter == 5000);
    /* The firmware cleared the timer status: without the extension in this
       boot the old status cannot pass as current. */
    CHECK(DIAG->Magic == 0 && !MtkIdleTimerActive(Page));
    /* A stale status copied back still fails the sequence check. */
    HalRegisters(1); DIAG->BootSequence = 1;
    CHECK(!MtkIdleTimerActive(Page));
    /* Registered but never initialized: the HAL did not take it into use. */
    HalRegisters(0);
    CHECK(!MtkIdleTimerActive(Page));
    HalRegisters(1); DIAG->RegisterStatus = 0xC0000001u;
    CHECK(!MtkIdleTimerActive(Page));
    /* Once this boot starts its own session, the old one is gone. */
    HalRegisters(1);
    MtkIdleSessionStart(SESSION, BOOT->Sequence, 0, MTK_IDLE_GUARD_FALLBACK, 13000000);
    CHECK(!MtkIdlePreviousSession(Page) && MtkIdleInsideMask(SESSION) == 0);
    /* A reset with a torn header (sequence written, inverse not) is cold. */
    BOOT->Inverse = 0;
    CHECK(MtkIdleBootAdvance(Page) == 0 && BOOT->Sequence == 1 && SESSION->Magic == 0);
    /* Sequence at its limit restarts instead of wrapping to zero. */
    BOOT->Sequence = ~0ull; BOOT->Inverse = 0;
    CHECK(MtkIdleBootAdvance(Page) == 0 && BOOT->Sequence == 1);
}

static uint32_t BuildCsrt(uint8_t *T, uint64_t Diag, uint32_t DiagSize, uint32_t Vendor)
{
    SYST_CSRT_TIMER d;
    uint32_t len = 36 + 24 + 12 + sizeof(d), glen = 24 + 12 + sizeof(d), dlen = 12 + sizeof(d);
    memset(T, 0, 256);
    memcpy(T, "CSRT", 4); memcpy(T + 4, &len, 4);
    memcpy(T + 36, &glen, 4); memcpy(T + 40, &Vendor, 4);
    T[48] = 1; /* DeviceId */ T[52] = 1; /* Revision */
    memcpy(T + 60, &dlen, 4); T[64] = 2; /* timer */
    memset(&d, 0, sizeof(d));
    d.Version = 1; d.Kind = SYST_KIND_MTK_SYST; d.BaseAddress = 0x10017000; d.Size = 0x1000;
    d.Gsiv = 297; d.Frequency = 13000000; d.DiagAddress = Diag; d.DiagSize = DiagSize;
    memcpy(T + 72, &d, sizeof(d));
    return len;
}

static void TestCsrt(void)
{
    uint8_t t[256];
    uint64_t a = 0;
    uint32_t len = BuildCsrt(t, 0x43F5E000, 0x1000, SYST_CSRT_VENDOR_ID);
    CHECK(MtkIdleFindRecordPage(t, len, &a) && a == 0x43F5E000);
    CHECK(!MtkIdleFindRecordPage(t, len - 1, &a));            /* table longer than buffer */
    len = BuildCsrt(t, 0x43F5E000, 0x100, SYST_CSRT_VENDOR_ID);
    CHECK(!MtkIdleFindRecordPage(t, len, &a));                /* not a full page */
    len = BuildCsrt(t, 0x43F5E800, 0x1000, SYST_CSRT_VENDOR_ID);
    CHECK(!MtkIdleFindRecordPage(t, len, &a));                /* unaligned */
    len = BuildCsrt(t, 0x43F5E000, 0x1000, 0x12345678);
    CHECK(!MtkIdleFindRecordPage(t, len, &a));                /* other vendor */
    len = BuildCsrt(t, 0x43F5E000, 0x1000, SYST_CSRT_VENDOR_ID);
    t[60] = 4;                                                /* descriptor shorter than header */
    CHECK(!MtkIdleFindRecordPage(t, len, &a));
    len = BuildCsrt(t, 0x43F5E000, 0x1000, SYST_CSRT_VENDOR_ID);
    t[36] = 0xFF;                                             /* group overruns the table */
    CHECK(!MtkIdleFindRecordPage(t, len, &a));
}

static void TestAccounting(void)
{
    volatile MTK_IDLE_CPU_RECORD *c;
    memset(Page, 0, sizeof(Page));
    MtkIdleBootAdvance(Page);
    MtkIdleSessionStart(SESSION, BOOT->Sequence, 3, 0, 13000000);
    CHECK(SESSION->Magic == MTK_IDLE_SESSION_MAGIC && SESSION->Size == sizeof(MTK_IDLE_SESSION));
    CHECK(MTK_IDLE_SESSION_OFFSET + sizeof(MTK_IDLE_SESSION) <= MTK_IDLE_PAGE_SIZE);
    c = &SESSION->Cpu[6];
    /* Woke through the restart entry after 2 ms (break-even 1.4 ms). */
    MtkIdleEnter(c, 1, 100000);
    CHECK(c->Current == 2 && MtkIdleInsideMask(SESSION) == 0x40);
    MtkIdleExit(c, 1, 126000, 0, 18200);
    CHECK(c->Current == 0 && c->State[1].Resumed == 1 && c->State[1].Ticks == 26000 && c->State[1].Short == 0);
    /* Interrupt already pending: PSCI returned at once (not a power-down). */
    MtkIdleEnter(c, 1, 200000);
    MtkIdleExit(c, 1, 200010, MTK_IDLE_STATUS_UNSUCCESSFUL, 18200);
    CHECK(c->State[1].Returned == 1 && c->State[1].Resumed == 1 && c->State[1].Short == 0);
    /* Woke early by a device interrupt: entered but shorter than break-even. */
    MtkIdleEnter(c, 1, 300000);
    MtkIdleExit(c, 1, 301000, 0, 18200);
    CHECK(c->State[1].Resumed == 2 && c->State[1].Short == 1);
    /* Refused by the HAL or the firmware. */
    MtkIdleEnter(c, 3, 400000);
    MtkIdleExit(c, 3, 400001, (int32_t)0xC00000BB, 52000);
    CHECK(c->State[3].Failed == 1 && c->State[3].Entries == 1 && c->Last == 3);
    /* A counter read that runs backwards (other CPU's view) adds nothing. */
    MtkIdleEnter(c, 2, 500000);
    MtkIdleExit(c, 2, 499999, 0, 0);
    CHECK(c->State[2].Ticks == 0 && c->State[2].Resumed == 1);
    CHECK(MtkIdleResumes(SESSION, 1) == 2 && MtkIdleResumes(SESSION, 4) == 0);
    /* Each CPU owns its slot: interleaved entries on all eight stay apart. */
    for (uint32_t round = 0; round < 1000; round++)
        for (uint32_t cpu = 0; cpu < 8; cpu++) MtkIdleEnter(&SESSION->Cpu[cpu], 0, round * 10 + cpu);
    CHECK(MtkIdleInsideMask(SESSION) == 0xFF);
    for (uint32_t cpu = 0; cpu < 8; cpu++) MtkIdleExit(&SESSION->Cpu[cpu], 0, 99999, 0, 1);
    CHECK(MtkIdleInsideMask(SESSION) == 0 && SESSION->Cpu[0].State[0].Entries == 1000);
    /* An offline or parked CPU stays inside its state; a clean shutdown with
       CPUs inside a state is still a clean end for the guard. */
    MtkIdleEnter(&SESSION->Cpu[7], 3, 1);
    MTK_IDLE_GUARD g; MtkIdleGuardDefaults(&g); g.Confirmed = 2; g.Running = 3;
    MtkIdleGuardClean(&g, 3, MtkIdleResumes(SESSION, 3) + MTK_IDLE_CONFIRM_RESUMES);
    CHECK(g.Running == 0 && g.Confirmed == 3 && MtkIdleInsideMask(SESSION) == 0x80);
    /* Saturating total. */
    SESSION->Cpu[0].State[2].Resumed = 0xFFFFFFF0u; SESSION->Cpu[1].State[2].Resumed = 0x100;
    CHECK(MtkIdleResumes(SESSION, 2) == 0xFFFFFFFFu);
}

int main(void)
{
    TestStateTable();
    TestGuardLadder();
    TestGuardFallback();
    TestPageOwnership();
    TestCsrt();
    TestAccounting();
    printf("DeepIdleCore host tests passed: %u checks\n", Checks);
    return 0;
}
