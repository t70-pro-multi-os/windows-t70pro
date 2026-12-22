// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Always-on wake timer core. See SystTimerCore.h.
 */

#ifndef SYST_HOST_TEST
#include <ntddk.h>
#endif
#include "SystTimerCore.h"

static void SystDiagBegin(SYST_DIAG *Diag)
{
    if (Diag != 0) {
        Diag->Sequence++;
    }
}

static void SystDiagEnd(SYST_DIAG *Diag)
{
    if (Diag != 0) {
        Diag->Sequence++;
    }
}

void SystDiagInit(SYST_DIAG *Diag, UINT32 Kind)
{
    volatile UINT8 *p = (volatile UINT8 *)Diag;   /* uncached page: no memset */
    UINT32 i;

    for (i = 0; i < sizeof(*Diag); i++) {
        p[i] = 0;
    }
    Diag->Magic = SYST_DIAG_MAGIC;
    Diag->Version = SYST_DIAG_VERSION;
    Diag->Size = sizeof(*Diag);
    Diag->Kind = Kind;
    Diag->RegisterStatus = 0xFFFFFFFFu;
}

UINT32 SystValidateDescriptor(const SYST_CSRT_TIMER *Desc, UINT32 BodyLength)
{
    if (Desc == 0 || BodyLength < sizeof(*Desc)) {
        return SYST_STATUS_INVALID_PARAM;
    }
    if (Desc->Version != SYST_DESCRIPTOR_VERSION) {
        return SYST_STATUS_NOT_SUPPORTED;
    }
    if ((Desc->InterruptFlags & ~(SYST_IRQ_FLAG_EDGE | SYST_IRQ_FLAG_ACTIVE_LOW)) != 0) {
        return SYST_STATUS_INVALID_PARAM;
    }
    switch (Desc->Kind) {
    case SYST_KIND_MTK_SYST:
        /* The comparator registers must lie inside the block. */
        if (Desc->BaseAddress == 0 || (Desc->BaseAddress & 0xFFFu) != 0 ||
            Desc->Size < SYST_VAL_OFFSET + 4u || Desc->Frequency == 0) {
            return SYST_STATUS_INVALID_PARAM;
        }
        /* SPIs only: a PPI cannot wake another processor. */
        if (Desc->Gsiv < 32u || Desc->Gsiv > 1019u) {
            return SYST_STATUS_INVALID_PARAM;
        }
        break;
    case SYST_KIND_ARM_PHYS:
        if (Desc->BaseAddress != 0 || Desc->Gsiv < 16u || Desc->Gsiv > 31u) {
            return SYST_STATUS_INVALID_PARAM;
        }
        break;
    default:
        return SYST_STATUS_NOT_SUPPORTED;
    }
    if (Desc->DiagAddress != 0 &&
        ((Desc->DiagAddress & 0xFFFu) != 0 || Desc->DiagSize < SYST_DIAG_REGION_SIZE)) {
        return SYST_STATUS_INVALID_PARAM;
    }
    return SYST_STATUS_SUCCESS;
}

void SystTimerSetup(SYST_TIMER *Timer, UINT32 Kind, UINT32 Frequency,
                    UINT64 SystemCounterFrequency, const SYST_IO *Io, SYST_DIAG *Diag)
{
    UINT64 num = SystemCounterFrequency ? SystemCounterFrequency : Frequency;
    UINT64 den = Frequency;
    UINT64 a = num, b = den;

    /* Reduce the counter ratio so deadline arithmetic cannot overflow. */
    while (b != 0) {
        UINT64 t = a % b;
        a = b;
        b = t;
    }
    if (a > 1) {
        num /= a;
        den /= a;
    }
    Timer->Kind = Kind;
    Timer->Frequency = Frequency;
    Timer->Armed = 0;
    Timer->Reserved = 0;
    Timer->Deadline = 0;
    Timer->CounterScaleNum = num;
    Timer->CounterScaleDen = den;
    Timer->Io = *Io;
    Timer->Diag = Diag;
}

static UINT64 SystNow(SYST_TIMER *Timer)
{
    return Timer->Io.ReadCounter ? Timer->Io.ReadCounter(Timer->Io.Context) : 0;
}

static void SystHwDisarm(SYST_TIMER *Timer)
{
    if (Timer->Kind == SYST_KIND_MTK_SYST) {
        /* Clear and disable the interrupt, then stop the comparator. */
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, SYST_CON_EN);
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, SYST_CON_EN | SYST_CON_IRQ_CLR);
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, 0);
    } else {
        Timer->Io.WritePhysCtl(Timer->Io.Context, SYST_CNT_CTL_IMASK);
    }
    Timer->Armed = 0;
}

UINT32 SystTimerInitialize(SYST_TIMER *Timer)
{
    SystDiagBegin(Timer->Diag);
    SystHwDisarm(Timer);
    if (Timer->Diag != 0) {
        Timer->Diag->InitializeCount++;
    }
    SystDiagEnd(Timer->Diag);
    return SYST_STATUS_SUCCESS;
}

UINT32 SystTimerArm(SYST_TIMER *Timer, UINT32 OneShot, UINT64 Ticks)
{
    UINT64 now;
    UINT64 sysTicks;

    SystDiagBegin(Timer->Diag);
    if (!OneShot) {
        if (Timer->Diag != 0) {
            Timer->Diag->ArmRejectCount++;
        }
        SystDiagEnd(Timer->Diag);
        return SYST_STATUS_INVALID_PARAM;
    }
    if (Ticks < SYST_MIN_TICKS) {
        Ticks = SYST_MIN_TICKS;
    }
    if (Ticks > SYST_MAX_TICKS) {
        /* An early wake is harmless; the HAL rearms on the next interrupt. */
        Ticks = SYST_MAX_TICKS;
        if (Timer->Diag != 0) {
            Timer->Diag->ClampCount++;
        }
    }
    now = SystNow(Timer);
    sysTicks = (Ticks * Timer->CounterScaleNum) / Timer->CounterScaleDen;
    Timer->Deadline = now + sysTicks;

    if (Timer->Kind == SYST_KIND_MTK_SYST) {
        /* mtk_syst_clkevt_next_event order (enable, load, enable IRQ), after
           clearing a status left by an expiry the HAL has not acknowledged:
           a stale status would raise the line as soon as IRQ_EN is set. */
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, SYST_CON_EN);
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, SYST_CON_EN | SYST_CON_IRQ_CLR);
        Timer->Io.Write32(Timer->Io.Context, SYST_VAL_OFFSET, (UINT32)Ticks);
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, SYST_CON_EN | SYST_CON_IRQ_EN);
    } else {
        /* Relative arm: CNTP compares against the physical count, which can
           differ from the virtual count the HAL and the diagnostics read. */
        Timer->Io.WritePhysCtl(Timer->Io.Context, SYST_CNT_CTL_IMASK);
        Timer->Io.WritePhysTval(Timer->Io.Context, (UINT32)(Ticks > 0x7FFFFFFFull ? 0x7FFFFFFFull : Ticks));
        Timer->Io.WritePhysCtl(Timer->Io.Context, SYST_CNT_CTL_ENABLE);
    }
    Timer->Armed = 1;
    if (Timer->Diag != 0) {
        Timer->Diag->ArmCount++;
        Timer->Diag->LastArmTicks = Ticks;
        if (Ticks > Timer->Diag->MaxArmTicks) {
            Timer->Diag->MaxArmTicks = Ticks;
        }
        Timer->Diag->LastArmCounter = now;
    }
    SystDiagEnd(Timer->Diag);
    return SYST_STATUS_SUCCESS;
}

void SystTimerAcknowledge(SYST_TIMER *Timer)
{
    UINT64 now = SystNow(Timer);

    SystDiagBegin(Timer->Diag);
    if (Timer->Kind == SYST_KIND_MTK_SYST) {
        /* mtk_syst_ack_irq: clear and disable the interrupt, keep the clock. */
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, SYST_CON_EN);
        Timer->Io.Write32(Timer->Io.Context, SYST_CON_OFFSET, SYST_CON_EN | SYST_CON_IRQ_CLR);
    } else {
        /* One-shot: mask so the level interrupt drops. */
        Timer->Io.WritePhysCtl(Timer->Io.Context, SYST_CNT_CTL_IMASK);
    }
    if (Timer->Diag != 0) {
        Timer->Diag->AckCount++;
        Timer->Diag->LastAckCounter = now;
        if (Timer->Armed && now > Timer->Deadline &&
            now - Timer->Deadline > Timer->Diag->MaxLateTicks) {
            Timer->Diag->MaxLateTicks = now - Timer->Deadline;
        }
    }
    Timer->Armed = 0;
    SystDiagEnd(Timer->Diag);
}

void SystTimerStop(SYST_TIMER *Timer)
{
    SystDiagBegin(Timer->Diag);
    SystHwDisarm(Timer);
    if (Timer->Diag != 0) {
        Timer->Diag->StopCount++;
    }
    SystDiagEnd(Timer->Diag);
}
