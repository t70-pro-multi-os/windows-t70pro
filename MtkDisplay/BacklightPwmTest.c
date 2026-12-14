/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "BacklightPwm.h"
#include <assert.h>
#include <stdio.h>

typedef struct {
    uint32_t Enable, Commit, Waveform;
    uint32_t Writes[3], Values[3], FailWrite;
    unsigned ReadCount, WriteCount;
    int DropDuty;
} MODEL;

static int Read(void *Context, uint32_t Offset, uint32_t *Value)
{
    MODEL *M = Context;
    ++M->ReadCount;
    switch (Offset) {
    case 0x00: *Value = M->Enable; return 0;
    case 0x0c: *Value = M->Commit; return 0;
    case 0x1c: *Value = M->Waveform; return 0;
    default: assert(0); return -1;
    }
}

static int Write(void *Context, uint32_t Offset, uint32_t Value)
{
    MODEL *M = Context;
    assert(M->WriteCount < 3 && (Offset == 0x0c || Offset == 0x1c));
    M->Writes[M->WriteCount] = Offset;
    M->Values[M->WriteCount++] = Value;
    if (M->FailWrite == M->WriteCount) return -1;
    if (Offset == 0x0c) M->Commit = Value;
    else if (!M->DropDuty) M->Waveform = Value;
    return 0;
}

int main(void)
{
    MODEL Model = {.Enable = 0x41, .Commit = 0x10, .Waveform = 0xc02803e7};
    const MTK_BACKLIGHT_PWM_IO Io = {&Model, Read, Write};
    uint32_t Level = 123;
    assert(MtkBacklightGetLevel(&Io, &Level) == MtkBacklightOk && Level == 4);
    assert(MtkBacklightSetLevel(&Io, 50) == MtkBacklightOk);
    assert(Model.WriteCount == 3 && Model.Writes[0] == 0x1c &&
           Model.Writes[1] == 0x0c && Model.Writes[2] == 0x0c);
    assert(Model.Values[1] == 0x11 && Model.Values[2] == 0x10 &&
           Model.Waveform == 0xc1f403e7 && Model.Enable == 0x41);
    assert(MtkBacklightGetLevel(&Io, &Level) == MtkBacklightOk && Level == 50);
    assert(MtkBacklightSetLevel(&Io, 50) == MtkBacklightOk && Model.WriteCount == 3);

    Model.WriteCount = 0;
    assert(MtkBacklightSetLevel(&Io, 100) == MtkBacklightOk &&
           Model.Waveform == 0xc3e803e7);
    Model.WriteCount = 0;
    assert(MtkBacklightSetLevel(&Io, 0) == MtkBacklightOk && Model.Waveform == 0xc00003e7);
    assert(Model.Enable == 0x41);

    Model.WriteCount = 0;
    unsigned Reads = Model.ReadCount;
    assert(MtkBacklightSetLevel(&Io, 101) == MtkBacklightInvalid && Model.ReadCount == Reads);
    Model.Enable &= ~1U;
    assert(MtkBacklightSetLevel(&Io, 80) == MtkBacklightNotReady && !Model.WriteCount);
    Model.Enable |= 1U;
    Model.Commit |= 1U;
    assert(MtkBacklightSetLevel(&Io, 10) == MtkBacklightNotReady && !Model.WriteCount);
    Model.Commit &= ~1U;
    Model.DropDuty = 1;
    assert(MtkBacklightSetLevel(&Io, 30) == MtkBacklightReadbackError && Model.WriteCount == 3);
    Model.WriteCount = 0;
    Model.DropDuty = 0;
    Model.FailWrite = 2;
    assert(MtkBacklightSetLevel(&Io, 80) == MtkBacklightIoError && Model.WriteCount == 2);

    Model.Waveform = 0xffffffffU;
    assert(MtkBacklightGetLevel(&Io, &Level) == MtkBacklightNotReady && Level == 50);
    puts("MT6789 backlight PWM: inherited timing, duty and commit checks passed");
    return 0;
}
