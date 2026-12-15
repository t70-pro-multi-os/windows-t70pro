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
#define PWM_DUTY_SHIFT 16U
#define PWM_DUTY_MASK (UINT32_C(0x1fff) << PWM_DUTY_SHIFT)
#define PWM_WAVEFORM_MASK (PWM_PERIOD_MASK | PWM_DUTY_MASK)

static MTK_BACKLIGHT_STATUS ReadRegister(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Offset, uint32_t *Value)
{
    if (Io->Read32(Io->Context, Offset, Value) != 0)
        return MtkBacklightIoError;
    return *Value == UINT32_MAX ? MtkBacklightNotReady : MtkBacklightOk;
}

static MTK_BACKLIGHT_STATUS CheckEnabled(const MTK_BACKLIGHT_PWM_IO *Io)
{
    uint32_t Enable;
    MTK_BACKLIGHT_STATUS Status = ReadRegister(Io, PWM_ENABLE, &Enable);
    if (Status != MtkBacklightOk) return Status;
    return (Enable & PWM_ENABLE_BIT) ? MtkBacklightOk : MtkBacklightNotReady;
}

static uint32_t WaveformTicks(uint32_t Control)
{
    return (Control & PWM_PERIOD_MASK) + 1U;
}

static uint32_t WaveformDuty(uint32_t Control)
{
    return (Control & PWM_DUTY_MASK) >> PWM_DUTY_SHIFT;
}

static MTK_BACKLIGHT_STATUS ReadWaveform(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Control)
{
    uint32_t Commit;
    if (Io->State && Io->State->RecoveryPending)
        return MtkBacklightRecoveryRequired;
    MTK_BACKLIGHT_STATUS Status = CheckEnabled(Io);
    if (Status != MtkBacklightOk) return Status;
    Status = ReadRegister(Io, PWM_COMMIT, &Commit);
    if (Status != MtkBacklightOk) return Status;
    if (Commit & PWM_COMMIT_BIT) return MtkBacklightNotReady;
    Status = ReadRegister(Io, PWM_CON1, Control);
    if (Status != MtkBacklightOk) return Status;
    return WaveformDuty(*Control) <= WaveformTicks(*Control) ?
        MtkBacklightOk : MtkBacklightNotReady;
}

MTK_BACKLIGHT_STATUS MtkBacklightGetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Level)
{
    uint32_t Control;
    if (!Io || !Io->Read32 || !Level) return MtkBacklightInvalid;
    MTK_BACKLIGHT_STATUS Status = ReadWaveform(Io, &Control);
    if (Status == MtkBacklightOk) {
        uint32_t Ticks = WaveformTicks(Control);
        *Level = (WaveformDuty(Control) * 100U + Ticks / 2U) / Ticks;
    }
    return Status;
}

MTK_BACKLIGHT_STATUS MtkBacklightGetLevelCount(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t *Count)
{
    uint32_t Control;
    if (!Io || !Io->Read32 || !Count) return MtkBacklightInvalid;
    MTK_BACKLIGHT_STATUS Status = ReadWaveform(Io, &Control);
    if (Status == MtkBacklightOk) {
        uint32_t Levels = WaveformTicks(Control) + 1U;
        *Count = Levels < 101U ? Levels : 101U;
    }
    return Status;
}

static MTK_BACKLIGHT_STATUS WriteCommit(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Value, uint32_t *Readback)
{
    if (Io->Write32(Io->Context, PWM_COMMIT, Value) != 0)
        return MtkBacklightIoError;
    MTK_BACKLIGHT_STATUS Status = ReadRegister(Io, PWM_COMMIT, Readback);
    if (Status != MtkBacklightOk) return Status;
    return ((*Readback ^ Value) & PWM_COMMIT_BIT) == 0 ?
        MtkBacklightOk : MtkBacklightReadbackError;
}

static MTK_BACKLIGHT_STATUS CommitDuty(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Timing, uint32_t Duty)
{
    uint32_t Commit, Control, Readback;
    MTK_BACKLIGHT_STATUS Status = ReadRegister(Io, PWM_COMMIT, &Commit);
    if (Status != MtkBacklightOk) return Status;
    if (Commit & PWM_COMMIT_BIT) return MtkBacklightNotReady;
    Status = ReadRegister(Io, PWM_CON1, &Control);
    if (Status != MtkBacklightOk) return Status;
    if ((Control ^ Timing) & PWM_PERIOD_MASK) return MtkBacklightNotReady;

    const uint32_t Value = (Control & ~PWM_DUTY_MASK) | (Duty << PWM_DUTY_SHIFT);
    if (Value != Control && Io->Write32(Io->Context, PWM_CON1, Value) != 0)
        return MtkBacklightIoError;
    Status = ReadRegister(Io, PWM_CON1, &Readback);
    if (Status != MtkBacklightOk) return Status;
    if ((Readback ^ Value) & PWM_WAVEFORM_MASK) return MtkBacklightReadbackError;
    Status = ReadRegister(Io, PWM_COMMIT, &Commit);
    if (Status != MtkBacklightOk) return Status;
    if (Commit & PWM_COMMIT_BIT) return MtkBacklightNotReady;

    /* An error from Write32 cannot establish that the write missed MMIO. */
    Io->State->CommitMayBeHigh = 1;
    Status = WriteCommit(Io, Commit | PWM_COMMIT_BIT, &Commit);
    if (Status != MtkBacklightOk) return Status;
    Status = WriteCommit(Io, Commit & ~PWM_COMMIT_BIT, &Commit);
    if (Status != MtkBacklightOk) return Status;
    Io->State->CommitMayBeHigh = 0;

    Status = ReadRegister(Io, PWM_CON1, &Readback);
    if (Status != MtkBacklightOk) return Status;
    return ((Readback ^ Value) & PWM_WAVEFORM_MASK) == 0 ?
        MtkBacklightOk : MtkBacklightReadbackError;
}

static MTK_BACKLIGHT_STATUS RecoverDuty(const MTK_BACKLIGHT_PWM_IO *Io)
{
    uint32_t Control, Commit;
    MTK_BACKLIGHT_PWM_STATE *State = Io->State;
    MTK_BACKLIGHT_STATUS Status = CheckEnabled(Io);
    if (Status != MtkBacklightOk) return Status;
    Status = ReadRegister(Io, PWM_CON1, &Control);
    if (Status != MtkBacklightOk) return Status;
    if ((Control ^ State->Original) & PWM_PERIOD_MASK) return MtkBacklightNotReady;
    Status = ReadRegister(Io, PWM_COMMIT, &Commit);
    if (Status != MtkBacklightOk) return Status;
    if (Commit & PWM_COMMIT_BIT) {
        if (!State->CommitMayBeHigh) return MtkBacklightNotReady;
        Status = WriteCommit(Io, Commit & ~PWM_COMMIT_BIT, &Commit);
        if (Status != MtkBacklightOk) return Status;
    }
    State->CommitMayBeHigh = 0;

    /* A CON1 read only confirms the shadow. Pulse even if the original
     * duty is already there, to put the live waveform back in sync. */
    Status = CommitDuty(Io, State->Original, WaveformDuty(State->Original));
    if (Status == MtkBacklightOk) State->RecoveryPending = 0;
    return Status;
}

MTK_BACKLIGHT_STATUS MtkBacklightRecover(const MTK_BACKLIGHT_PWM_IO *Io)
{
    if (!Io || !Io->Read32 || !Io->Write32 || !Io->State)
        return MtkBacklightInvalid;
    if (!Io->State->RecoveryPending) return MtkBacklightOk;
    return RecoverDuty(Io) == MtkBacklightOk ?
        MtkBacklightOk : MtkBacklightRecoveryRequired;
}

MTK_BACKLIGHT_STATUS MtkBacklightSetLevel(
    const MTK_BACKLIGHT_PWM_IO *Io, uint32_t Level)
{
    uint32_t Control;
    if (Level > 100U) return MtkBacklightInvalid;
    MTK_BACKLIGHT_STATUS Status = MtkBacklightRecover(Io);
    if (Status != MtkBacklightOk) return Status;

    Status = ReadWaveform(Io, &Control);
    if (Status != MtkBacklightOk) return Status;
    const uint32_t Target = (WaveformTicks(Control) * Level + 50U) / 100U;
    if (Target == WaveformDuty(Control)) return MtkBacklightOk;

    Io->State->Original = Control & PWM_WAVEFORM_MASK;
    Io->State->RecoveryPending = 1;
    Status = CommitDuty(Io, Control, Target);
    if (Status == MtkBacklightOk) {
        Io->State->RecoveryPending = 0;
    } else if (MtkBacklightRecover(Io) != MtkBacklightOk) {
        return MtkBacklightRecoveryRequired;
    }
    return Status;
}
