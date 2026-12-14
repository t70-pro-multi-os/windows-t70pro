/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "BacklightPwm.h"

/* The tablet disp_pwm0 DT node selects mt6789-disp-pwm, whose stock match
 * table uses the MT6799 con1 and commit registers. Use the inherited
 * period and leave the divider, clocks, pin mux and enable bit alone. */
#define PWM_ENABLE 0x00U
#define PWM_COMMIT 0x0cU
#define PWM_CON1 0x1cU
#define PWM_ENABLE_BIT UINT32_C(1)
#define PWM_COMMIT_BIT UINT32_C(1)
#define PWM_PERIOD_MASK UINT32_C(0x0fff)
#define PWM_DUTY_MASK (UINT32_C(0x1fff) << 16)

static MTK_BACKLIGHT_STATUS ReadWaveform(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Con1, uint32_t *Ticks, uint32_t *Duty)
{
    uint32_t Enable = 0;
    if (Io->Read32(Io->Context, PWM_ENABLE, &Enable) != 0)
        return MtkBacklightIoError;
    if (Enable == UINT32_MAX || (Enable & PWM_ENABLE_BIT) == 0)
        return MtkBacklightNotReady;
    if (Io->Read32(Io->Context, PWM_CON1, Con1) != 0)
        return MtkBacklightIoError;
    if (*Con1 == UINT32_MAX) return MtkBacklightNotReady;
    *Ticks = (*Con1 & PWM_PERIOD_MASK) + 1;
    *Duty = (*Con1 & PWM_DUTY_MASK) >> 16;
    return *Duty <= *Ticks ? MtkBacklightOk : MtkBacklightNotReady;
}

MTK_BACKLIGHT_STATUS MtkBacklightGetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Level)
{
    uint32_t Control = 0, Ticks = 0, Duty = 0;
    if (!Io || !Io->Read32 || !Level) return MtkBacklightInvalid;
    MTK_BACKLIGHT_STATUS Status = ReadWaveform(Io, &Control, &Ticks, &Duty);
    if (Status == MtkBacklightOk) *Level = (Duty * 100 + Ticks / 2) / Ticks;
    return Status;
}

MTK_BACKLIGHT_STATUS MtkBacklightSetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Level)
{
    uint32_t Control = 0, Ticks = 0, Duty = 0, Commit = 0;
    if (!Io || !Io->Read32 || !Io->Write32 || Level > 100)
        return MtkBacklightInvalid;
    MTK_BACKLIGHT_STATUS Status = ReadWaveform(Io, &Control, &Ticks, &Duty);
    if (Status != MtkBacklightOk) return Status;
    const uint32_t Target = (Ticks * Level + 50) / 100;
    if (Target == Duty) return MtkBacklightOk;

    if (Io->Read32(Io->Context, PWM_COMMIT, &Commit) != 0)
        return MtkBacklightIoError;
    if ((Commit & PWM_COMMIT_BIT) != 0) return MtkBacklightNotReady;
    const uint32_t Value = (Control & ~PWM_DUTY_MASK) | (Target << 16);
    if (Io->Write32(Io->Context, PWM_CON1, Value) != 0 ||
        Io->Write32(Io->Context, PWM_COMMIT, Commit | PWM_COMMIT_BIT) != 0)
        return MtkBacklightIoError;
    if (Io->Read32(Io->Context, PWM_COMMIT, &Commit) != 0 || Commit == UINT32_MAX ||
        Io->Write32(Io->Context, PWM_COMMIT, Commit & ~PWM_COMMIT_BIT) != 0)
        return MtkBacklightIoError;

    if (Io->Read32(Io->Context, PWM_COMMIT, &Commit) != 0 ||
        Io->Read32(Io->Context, PWM_CON1, &Control) != 0)
        return MtkBacklightIoError;
    const uint32_t Fields = PWM_PERIOD_MASK | PWM_DUTY_MASK;
    return (Commit & PWM_COMMIT_BIT) == 0 && (Control & Fields) == (Value & Fields) ?
        MtkBacklightOk : MtkBacklightReadbackError;
}
