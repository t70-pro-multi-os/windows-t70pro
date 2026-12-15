/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "BacklightPwm.h"
#include <stdio.h>
#include <stdlib.h>

#define ENABLE 0x00U
#define COMMIT 0x0cU
#define WAVEFORM 0x1cU
#define DUTY_MASK (UINT32_C(0x1fff) << 16)

typedef struct {
    uint32_t Enable, Commit, Shadow, Live;
    uint32_t FailBefore, FailAfter, DropWrite;
    unsigned ReadCount, WriteCount, Pulses;
    int LatchOnFalling, InvalidHighRead;
} MODEL;

static unsigned Checks;
#define CHECK(Condition) do { \
    ++Checks; \
    if (!(Condition)) { fprintf(stderr, "PWM test failed at line %d\n", __LINE__); exit(1); } \
} while (0)

static int Read(void *Context, uint32_t Offset, uint32_t *Value)
{
    MODEL *M = Context;
    ++M->ReadCount;
    switch (Offset) {
    case ENABLE: *Value = M->Enable; return 0;
    case COMMIT:
        if (M->InvalidHighRead && (M->Commit & 1U)) {
            --M->InvalidHighRead;
            *Value = UINT32_MAX;
        } else {
            *Value = M->Commit;
        }
        return 0;
    case WAVEFORM: *Value = M->Shadow; return 0;
    default: CHECK(0); return -1;
    }
}

static int Write(void *Context, uint32_t Offset, uint32_t Value)
{
    MODEL *M = Context;
    CHECK(M->WriteCount < 32U && (Offset == COMMIT || Offset == WAVEFORM));
    uint32_t Attempt = UINT32_C(1) << M->WriteCount++;
    if (Offset == COMMIT) {
        CHECK(((Value ^ M->Commit) & ~1U) == 0);
    } else {
        CHECK(((Value ^ M->Shadow) & ~DUTY_MASK) == 0 && !(M->Commit & 1U));
    }
    if (M->FailBefore & Attempt) return -1;
    if (M->DropWrite & Attempt) return 0;
    if (Offset == COMMIT) {
        if ((M->Commit ^ Value) & 1U) {
            if (M->LatchOnFalling ? !(Value & 1U) : (Value & 1U)) M->Live = M->Shadow;
            if (!(Value & 1U)) ++M->Pulses;
        }
        M->Commit = Value;
    } else {
        M->Shadow = Value;
    }
    return (M->FailAfter & Attempt) ? -1 : 0;
}

static MODEL Running(uint32_t Ticks, uint32_t Duty, int Falling)
{
    uint32_t Value = 0xc0000000U | (Duty << 16) | (Ticks - 1U);
    return (MODEL){.Enable = 0x41, .Commit = 0x10, .Shadow = Value, .Live = Value,
                   .LatchOnFalling = Falling};
}

static void CheckLevel(const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Percent)
{
    MODEL *M = Io->Context;
    uint32_t Level = 123;
    CHECK(MtkBacklightGetLevel(Io, &Level) == MtkBacklightOk && Level == Percent);
    CHECK(M->Shadow == M->Live && M->Enable == 0x41 && M->Commit == 0x10);
}

static void Quantum(void)
{
    MTK_BACKLIGHT_PWM_STATE State = {0};
    MODEL M;
    const MTK_BACKLIGHT_PWM_IO Io = {&M, Read, Write, &State};
    const uint32_t Periods[] = {1, 2, 3, 7, 13, 63, 99, 100, 101, 1000, 4096};

    for (unsigned Index = 0; Index < sizeof(Periods) / sizeof(Periods[0]); ++Index) {
        uint32_t Ticks = Periods[Index], Count = 0;
        uint32_t Expected = Ticks < 100U ? Ticks + 1U : 101U;
        M = Running(Ticks, 0, Index & 1U);
        CHECK(MtkBacklightGetLevelCount(&Io, &Count) == MtkBacklightOk &&
              Count == Expected && !M.WriteCount);
        uint32_t Previous = UINT32_MAX;
        for (uint32_t Step = 0; Step < Count; ++Step) {
            uint32_t Level = (Step * 100U + (Count - 1U) / 2U) / (Count - 1U);
            M.WriteCount = 0;
            CHECK(MtkBacklightSetLevel(&Io, Level) == MtkBacklightOk);
            CHECK(M.WriteCount == (Step ? 3U : 0U));
            CheckLevel(&Io, Level);
            uint32_t Duty = (M.Live & DUTY_MASK) >> 16;
            CHECK(Step ? Duty > Previous : Duty == 0);
            Previous = Duty;
        }
        CHECK(Previous == Ticks);
        M.WriteCount = 0;
        CHECK(MtkBacklightSetLevel(&Io, 0) == MtkBacklightOk && M.WriteCount == 3U);
        CheckLevel(&Io, 0);
    }
}

static void InvalidHardware(void)
{
    MTK_BACKLIGHT_PWM_STATE State = {0};
    MODEL M = Running(1000, 40, 1);
    const MTK_BACKLIGHT_PWM_IO Io = {&M, Read, Write, &State};
    const MTK_BACKLIGHT_PWM_IO ReadOnly = {&M, Read, NULL, NULL};
    uint32_t Value = 123;
    const unsigned Reads = M.ReadCount;
    CHECK(MtkBacklightSetLevel(&Io, 101) == MtkBacklightInvalid && M.ReadCount == Reads);
    CHECK(MtkBacklightSetLevel(&ReadOnly, 40) == MtkBacklightInvalid);
    CHECK(MtkBacklightGetLevelCount(&ReadOnly, &Value) == MtkBacklightOk && Value == 101);
    CHECK(MtkBacklightGetLevelCount(&Io, NULL) == MtkBacklightInvalid);
    for (unsigned Case = 0; Case < 5; ++Case) {
        M = Running(1000, 40, 1);
        if (Case == 0) M.Enable = UINT32_MAX;
        if (Case == 1) M.Enable &= ~1U;
        if (Case == 2) M.Commit = UINT32_MAX;
        if (Case == 3) M.Commit |= 1U;
        if (Case == 4) M.Shadow = UINT32_MAX;
        Value = 123;
        CHECK(MtkBacklightGetLevelCount(&Io, &Value) == MtkBacklightNotReady && Value == 123);
        CHECK(MtkBacklightGetLevel(&Io, &Value) == MtkBacklightNotReady && Value == 123);
        /* This would be a no-op request on the healthy fixture. */
        CHECK(MtkBacklightSetLevel(&Io, 4) == MtkBacklightNotReady && !M.WriteCount);
    }
}

static void Rollback(void)
{
    for (int Falling = 0; Falling < 2; ++Falling) {
        for (unsigned Point = 0; Point < 3; ++Point) {
            for (unsigned Kind = 0; Kind < 3; ++Kind) {
                MTK_BACKLIGHT_PWM_STATE State = {0};
                MODEL M = Running(1000, 40, Falling);
                const MTK_BACKLIGHT_PWM_IO Io = {&M, Read, Write, &State};
                uint32_t Bit = UINT32_C(1) << Point;
                if (Kind == 0) M.FailBefore = Bit;
                if (Kind == 1) M.FailAfter = Bit;
                if (Kind == 2) M.DropWrite = Bit;
                CHECK(MtkBacklightSetLevel(&Io, 80) ==
                      (Kind == 2 ? MtkBacklightReadbackError : MtkBacklightIoError));
                CHECK(!State.RecoveryPending && !State.CommitMayBeHigh);
                CheckLevel(&Io, 4);
                M.WriteCount = 0;
                M.FailBefore = M.FailAfter = M.DropWrite = 0;
                CHECK(MtkBacklightSetLevel(&Io, 80) == MtkBacklightOk);
                CheckLevel(&Io, 80);
            }
        }
    }

    MTK_BACKLIGHT_PWM_STATE State = {0};
    MODEL M = Running(1000, 40, 1);
    const MTK_BACKLIGHT_PWM_IO Io = {&M, Read, Write, &State};
    M.InvalidHighRead = 1;
    CHECK(MtkBacklightSetLevel(&Io, 80) == MtkBacklightNotReady);
    CHECK(!State.RecoveryPending);
    CheckLevel(&Io, 4);
}

static void Retry(void)
{
    for (unsigned High = 0; High < 2; ++High) {
        MTK_BACKLIGHT_PWM_STATE State = {0};
        MODEL M = Running(1000, 40, 1);
        const MTK_BACKLIGHT_PWM_IO Io = {&M, Read, Write, &State};
        uint32_t Value = 123;
        /* Lose commit assert and shadow rollback, or leave commit high
         * by failing both deassert attempts. */
        M.FailBefore = High ? 0xcu : 0x6u;
        CHECK(MtkBacklightSetLevel(&Io, 80) == MtkBacklightRecoveryRequired);
        CHECK(State.RecoveryPending && (!!State.CommitMayBeHigh == High));
        CHECK((M.Commit & 1U) == High && M.Shadow == 0xc32003e7 && M.Live == 0xc02803e7);
        unsigned Reads = M.ReadCount;
        CHECK(MtkBacklightGetLevel(&Io, &Value) == MtkBacklightRecoveryRequired && Value == 123);
        CHECK(MtkBacklightGetLevelCount(&Io, &Value) == MtkBacklightRecoveryRequired &&
              Value == 123 && M.ReadCount == Reads);

        M.WriteCount = 0;
        M.FailBefore = 0;
        uint32_t SavedCommit = M.Commit;
        M.Commit = UINT32_MAX;
        CHECK(MtkBacklightSetLevel(&Io, 80) == MtkBacklightRecoveryRequired && !M.WriteCount);
        M.Commit = SavedCommit;
        M.Shadow ^= 1U;
        CHECK(MtkBacklightSetLevel(&Io, 80) == MtkBacklightRecoveryRequired && !M.WriteCount);
        M.Shadow ^= 1U;
        CHECK(MtkBacklightSetLevel(&Io, 80) == MtkBacklightOk);
        CHECK(!State.RecoveryPending && !State.CommitMayBeHigh && M.Pulses == (High ? 3U : 2U));
        CheckLevel(&Io, 80);
    }
}

static void RecoverOnly(void)
{
    CHECK(MtkBacklightRecover(NULL) == MtkBacklightInvalid);
    for (unsigned High = 0; High < 2; ++High) {
        MTK_BACKLIGHT_PWM_STATE State = {0};
        MODEL M = Running(1000, 40, 1);
        const MTK_BACKLIGHT_PWM_IO Io = {&M, Read, Write, &State};

        /* A clean journal cannot claim an inherited high commit. */
        M.Commit |= 1U;
        CHECK(MtkBacklightRecover(&Io) == MtkBacklightOk &&
              !M.ReadCount && !M.WriteCount && M.Commit == 0x11U);
        M.Commit &= ~1U;

        M.FailBefore = High ? 0xcu : 0x6u;
        CHECK(MtkBacklightSetLevel(&Io, 80) == MtkBacklightRecoveryRequired);
        CHECK(State.RecoveryPending && (!!State.CommitMayBeHigh == High));
        M.FailBefore = 0;
        M.WriteCount = 0;

        M.Enable &= ~1U;
        CHECK(MtkBacklightRecover(&Io) == MtkBacklightRecoveryRequired &&
              State.RecoveryPending && !M.WriteCount);
        M.Enable |= 1U;
        if (!High) {
            M.Commit |= 1U;
            CHECK(MtkBacklightRecover(&Io) == MtkBacklightRecoveryRequired &&
                  State.RecoveryPending && !M.WriteCount);
            M.Commit &= ~1U;
        }
        CHECK(MtkBacklightRecover(&Io) == MtkBacklightOk);
        CHECK(!State.RecoveryPending && !State.CommitMayBeHigh);
        CheckLevel(&Io, 4);
        unsigned Reads = M.ReadCount, Writes = M.WriteCount;
        CHECK(MtkBacklightRecover(&Io) == MtkBacklightOk &&
              M.ReadCount == Reads && M.WriteCount == Writes);
    }
}

int main(void)
{
    Quantum();
    InvalidHardware();
    Rollback();
    Retry();
    RecoverOnly();
    printf("MT6789 backlight PWM: %u checks passed\n", Checks);
    return 0;
}
