/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Sensors/SensorModel.h"

/* Stock gimgsensor_sensor_list probe order, filtered by each slot's enable list. */
static const MTK_SENSOR_DESC *const Sensors[] = {
    &MtkSensorOv13b10, &MtkSensorOv13855,
    &MtkSensorOv8856, &MtkSensorOv08d10,
    &MtkSensorGc6153, &MtkSensorGc030a,
};
_Static_assert(sizeof(Sensors) / sizeof(Sensors[0]) == MTK_SENSOR_SLOTS * MTK_SENSOR_CANDIDATES,
    "Probe order must cover all sensor slots");

const MTK_SENSOR_DESC *MtkSensorCandidate(unsigned Slot, unsigned Index)
{
    if (Slot >= MTK_SENSOR_SLOTS || Index >= MTK_SENSOR_CANDIDATES) return 0;
    return Sensors[Slot * MTK_SENSOR_CANDIDATES + Index];
}

static MTK_SENSOR_STATUS Fail(MTK_SENSOR *S, MTK_SENSOR_STATUS Status, uint16_t Register)
{
    if (S->FailedStatus == MtkSensorOk) {
        S->FailedStatus = Status;
        S->FailedStep = S->Step;
        S->FailedRegister = Register;
    }
    return Status;
}

static void BeginOperation(MTK_SENSOR *S)
{
    S->FailedStatus = MtkSensorOk;
    S->FailedStep = MtkSensorStepNone;
    S->FailedRegister = 0;
}

static void UpdateCleanupPending(MTK_SENSOR *S)
{
    S->CleanupPending = (uint8_t)(S->PowerDirty || S->ConfigDirty ||
        S->StreamDirty || S->ExposureDirty);
    if (!S->CleanupPending) {
        S->CleanupStatus = MtkSensorOk;
        S->CleanupStep = MtkSensorStepNone;
        S->CleanupRegister = 0;
    }
}

static void CleanupFailed(MTK_SENSOR *S, uint16_t Register)
{
    if (S->CleanupStatus == MtkSensorOk) {
        S->CleanupStatus = MtkSensorIoError;
        S->CleanupStep = S->Step;
        S->CleanupRegister = Register;
    }
    S->CleanupPending = 1;
}

static void DelayMs(MTK_SENSOR *S, uint32_t Ms)
{
    if (Ms) S->Io.DelayUs(S->Io.Context, Ms * 1000u);
}

MTK_SENSOR_STATUS MtkSensorWriteRegister(MTK_SENSOR *S, uint16_t Register, uint8_t Value)
{
    uint8_t B[3]; uint32_t N = 0;
    if (S->Desc->RegisterBytes == 2) B[N++] = (uint8_t)(Register >> 8);
    B[N++] = (uint8_t)Register;
    B[N++] = Value;
    if (S->Io.Transfer(S->Io.Context, S->Address, B, N, 0, 0)) return Fail(S, MtkSensorIoError, Register);
    return MtkSensorOk;
}

static MTK_SENSOR_STATUS Read(MTK_SENSOR *S, uint16_t Register, uint8_t *Value)
{
    uint8_t B[2]; uint32_t N = 0;
    if (S->Desc->RegisterBytes == 2) B[N++] = (uint8_t)(Register >> 8);
    B[N++] = (uint8_t)Register;
    if (S->Io.Transfer(S->Io.Context, S->Address, B, N, Value, 1)) return MtkSensorIoError;
    return MtkSensorOk;
}

static MTK_SENSOR_STATUS RunTable(MTK_SENSOR *S, const MTK_SENSOR_TABLE *T)
{
    uint32_t I; MTK_SENSOR_STATUS R;
    if (!T) return MtkSensorOk;
    for (I = 0; I < T->Count; I++) {
        if (T->Regs[I].Address == MTK_SENSOR_REG_DELAY) { DelayMs(S, T->Regs[I].Value); continue; }
        R = MtkSensorWriteRegister(S, T->Regs[I].Address, (uint8_t)T->Regs[I].Value);
        if (R != MtkSensorOk) return R;
    }
    return MtkSensorOk;
}

static MTK_SENSOR_STATUS RunRmw(MTK_SENSOR *S, const MTK_SENSOR_RMW_TABLE *T)
{
    uint32_t I; uint8_t V;
    if (!T) return MtkSensorOk;
    for (I = 0; I < T->Count; I++) {
        if (Read(S, T->Ops[I].Address, &V) != MtkSensorOk) return Fail(S, MtkSensorIoError, T->Ops[I].Address);
        if (MtkSensorWriteRegister(S, T->Ops[I].Address, (uint8_t)((V & T->Ops[I].AndMask) | T->Ops[I].OrValue)) != MtkSensorOk)
            return MtkSensorIoError;
    }
    return MtkSensorOk;
}

/* Every step of the sequence in order: set the line, wait its delay. */
static MTK_SENSOR_STATUS PowerOn(MTK_SENSOR *S)
{
    const MTK_SENSOR_DESC *D = S->Desc; uint32_t I;
    S->Step = MtkSensorStepPowerOn;
    S->PowerDirty = 1;
    UpdateCleanupPending(S);
    for (I = 0; I < D->PowerSteps; I++) {
        if (S->Io.SetPin(S->Io.Context, (MTK_SENSOR_PIN)D->Power[I].Pin, D->Power[I].High))
            return Fail(S, MtkSensorIoError, (uint16_t)(0x100u | D->Power[I].Pin));
        DelayMs(S, D->Power[I].DelayMs);
    }
    S->Powered = 1;
    S->PowerDirty = 0;
    UpdateCleanupPending(S);
    return MtkSensorOk;
}

/* The stock power off: the list backwards, every line low, each followed
 * by the step's on-delay. Every line is driven even after a failure. */
static MTK_SENSOR_STATUS PowerOff(MTK_SENSOR *S)
{
    const MTK_SENSOR_DESC *D = S->Desc; uint32_t I; MTK_SENSOR_STATUS R = MtkSensorOk;
    if (!S->Powered && !S->PowerDirty) return MtkSensorOk;
    S->Step = MtkSensorStepPowerOff;
    S->PowerDirty = 1;
    UpdateCleanupPending(S);
    for (I = D->PowerSteps; I-- > 0;) {
        if (S->Io.SetPin(S->Io.Context, (MTK_SENSOR_PIN)D->Power[I].Pin, 0)) {
            uint16_t Register = (uint16_t)(0x100u | D->Power[I].Pin);
            if (R == MtkSensorOk) R = Fail(S, MtkSensorIoError, Register);
            CleanupFailed(S, Register);
        }
        DelayMs(S, D->Power[I].DelayMs);
    }
    if (R != MtkSensorOk) return R;
    S->Powered = S->Opened = S->Streaming = 0;
    S->PowerDirty = S->ConfigDirty = S->StreamDirty = S->ExposureDirty = 0;
    S->PendingFrameLength = S->PendingLines = S->PendingGain = 0;
    UpdateCleanupPending(S);
    return R;
}

static int ReadId(MTK_SENSOR *S, uint32_t *Id)
{
    uint8_t A = 0, B = 0, C = 0;
    switch (S->Desc->IdKind) {
    case MtkSensorIdOmni24:
        if (Read(S, 0x300A, &A) || Read(S, 0x300B, &B) || Read(S, 0x300C, &C)) return 0;
        *Id = ((uint32_t)A << 16) | ((uint32_t)B << 8) | C;
        return 1;
    case MtkSensorIdOmni16:
        if (Read(S, 0x300B, &A) || Read(S, 0x300C, &B)) return 0;
        *Id = ((uint32_t)A << 8) | B;
        return 1;
    case MtkSensorIdPaged16:
        if (S->Io.Transfer(S->Io.Context, S->Address, (const uint8_t[]){0xFD, 0x00}, 2, 0, 0)) return 0;
        if (Read(S, 0x00, &A) || Read(S, 0x01, &B)) return 0;
        break;
    case MtkSensorIdGalaxyCore16:
        if (Read(S, 0xF0, &A) || Read(S, 0xF1, &B)) return 0;
        break;
    default:
        return 0;
    }
    *Id = ((uint32_t)A << 8) | B;
    return 1;
}

static int Ready(const MTK_SENSOR_IO *Io)
{
    return Io && Io->Transfer && Io->SetPin && Io->DelayUs;
}

MTK_SENSOR_STATUS MtkSensorAttach(MTK_SENSOR *S, const MTK_SENSOR_IO *Io,
    const MTK_SENSOR_DESC *Desc, uint8_t Address)
{
    unsigned I, Known = 0;
    if (!S || !Ready(Io) || !Desc) return MtkSensorInvalid;
    for (I = 0; I < sizeof(Sensors) / sizeof(Sensors[0]); I++) Known |= Desc == Sensors[I];
    if (!Known || (Address != Desc->Addresses[0] && (Desc->AddressCount < 2 || Address != Desc->Addresses[1])))
        return MtkSensorInvalid;
    *S = (MTK_SENSOR){0};
    S->Io = *Io; S->Desc = Desc; S->Address = Address;
    S->FrameLength = Desc->FrameLength;
    for (I = 0; I < MTK_SENSOR_CANDIDATES; I++) S->ProbedIds[I] = 0xFFFFFFFFu;
    return MtkSensorOk;
}

MTK_SENSOR_STATUS MtkSensorProbe(MTK_SENSOR *S, const MTK_SENSOR_IO *Io, unsigned Slot)
{
    unsigned C, A, T; uint32_t Id; MTK_SENSOR_STATUS First = MtkSensorOk;
    uint32_t Probed[MTK_SENSOR_CANDIDATES];
    if (!S || !Ready(Io) || Slot >= MTK_SENSOR_SLOTS) return MtkSensorInvalid;
    for (C = 0; C < MTK_SENSOR_CANDIDATES; C++) Probed[C] = 0xFFFFFFFFu;
    for (C = 0; C < MTK_SENSOR_CANDIDATES; C++) {
        const MTK_SENSOR_DESC *D = MtkSensorCandidate(Slot, C);
        MTK_SENSOR_STATUS R, Off;
        uint8_t Found = D->Addresses[0];
        int Matched = 0;

        R = MtkSensorAttach(S, Io, D, D->Addresses[0]);
        if (R != MtkSensorOk) return R;
        S->ProbeCleanupOnly = 1;
        R = PowerOn(S);
        if (R == MtkSensorOk) R = RunTable(S, D->BeforeId);
        if (R == MtkSensorOk) {
            S->Step = MtkSensorStepIdentify;
            for (A = 0; A < D->AddressCount; A++) {
                S->Address = D->Addresses[A];
                for (T = 0; T < MTK_SENSOR_ID_ATTEMPTS; T++) {
                    if (!ReadId(S, &Id)) continue;
                    Probed[C] = Id;
                    if (Id == D->Id) {
                        Found = S->Address;
                        Matched = 1;
                        break;
                    }
                }
                if (Matched) break;
            }
        }

        if (R != MtkSensorOk && First == MtkSensorOk) First = R;
        Off = PowerOff(S);
        if (Off != MtkSensorOk) {
            S->Desc = D;
            if (Matched) {
                S->Address = Found;
                S->ProbeCleanupOnly = 0;
            }
            for (T = 0; T < MTK_SENSOR_CANDIDATES; T++) S->ProbedIds[T] = Probed[T];
            return R != MtkSensorOk ? R : Off;
        }
        if (Matched) {
            S->Desc = D;
            S->Address = Found;
            S->ProbeCleanupOnly = 0;
            S->FailedStatus = MtkSensorOk;
            for (T = 0; T < MTK_SENSOR_CANDIDATES; T++) S->ProbedIds[T] = Probed[T];
            return MtkSensorOk;
        }
    }
    S->Desc = 0;
    S->ProbeCleanupOnly = 0;
    for (C = 0; C < MTK_SENSOR_CANDIDATES; C++) S->ProbedIds[C] = Probed[C];
    return First == MtkSensorOk ? MtkSensorNotFound : First;
}

static MTK_SENSOR_STATUS VerifyAuxId(MTK_SENSOR *S)
{
    uint32_t Id;
    unsigned Attempt;
    int Answered = 0;
    S->Step = MtkSensorStepIdentify;
    for (Attempt = 0; Attempt < MTK_SENSOR_ID_ATTEMPTS; ++Attempt) {
        if (!ReadId(S, &Id)) continue;
        if (Id == S->Desc->Id) return MtkSensorOk;
        Answered = 1;
    }
    return Fail(S, Answered ? MtkSensorNotFound : MtkSensorIoError, 0xF0);
}

MTK_SENSOR_STATUS MtkSensorOpen(MTK_SENSOR *S)
{
    const MTK_SENSOR_DESC *D; MTK_SENSOR_STATUS R;
    if (!S || !S->Desc || !Ready(&S->Io)) return MtkSensorInvalid;
    BeginOperation(S);
    if (S->PowerDirty) {
        R = PowerOff(S);
        if (R != MtkSensorOk) return R;
    }
    if (S->ProbeCleanupOnly) return MtkSensorState;
    if (S->Powered || S->Opened || S->ConfigDirty || S->StreamDirty || S->ExposureDirty)
        return MtkSensorState;
    D = S->Desc;
    if (!D->CsiDataType) {
        S->Step = MtkSensorStepMode;
        return Fail(S, MtkSensorUnsupported, 0);
    }
    R = PowerOn(S);
    if (R == MtkSensorOk && D->Slot == MTK_SENSOR_SLOT_AUX_REAR) R = VerifyAuxId(S);
    if (R == MtkSensorOk) {
        S->ConfigDirty = 1;
        UpdateCleanupPending(S);
        S->Step = MtkSensorStepInit;
        R = RunTable(S, D->BeforeId);
    }
    if (R == MtkSensorOk) R = RunTable(S, D->Init);
    if (R == MtkSensorOk) { S->Step = MtkSensorStepMode; R = RunTable(S, D->Mode); }
    if (R == MtkSensorOk) { S->Step = MtkSensorStepModeRmw; R = RunRmw(S, D->ModeRmw); }
    if (R == MtkSensorOk) { S->Step = MtkSensorStepMode; R = RunTable(S, D->ModePost); }
    /* OV8856 mode settings end streaming; every sensor leaves Open in standby. */
    if (R == MtkSensorOk) { S->Step = MtkSensorStepStreamOff; R = RunTable(S, D->StreamOff); }
    if (R != MtkSensorOk) {
        (void)PowerOff(S);
        return R;
    }
    S->ConfigDirty = S->StreamDirty = S->ExposureDirty = 0;
    S->Opened = 1; S->Streaming = 0;
    S->FrameLength = D->FrameLength; S->Lines = 0; S->Gain = 0;
    S->PendingFrameLength = S->PendingLines = S->PendingGain = 0;
    UpdateCleanupPending(S);
    return MtkSensorOk;
}

static MTK_SENSOR_STATUS CommitPendingExposure(MTK_SENSOR *S);

static MTK_SENSOR_STATUS StreamOff(MTK_SENSOR *S)
{
    MTK_SENSOR_STATUS R;
    S->Step = MtkSensorStepStreamOff;
    R = RunTable(S, S->Desc->StreamOff);
    if (R == MtkSensorOk) {
        S->Streaming = 0;
        S->StreamDirty = 0;
        UpdateCleanupPending(S);
    } else {
        S->StreamDirty = 1;
        CleanupFailed(S, S->FailedRegister);
    }
    return R;
}

static MTK_SENSOR_STATUS StreamOn(MTK_SENSOR *S)
{
    MTK_SENSOR_STATUS R;
    S->Step = MtkSensorStepStreamOn;
    R = RunTable(S, S->Desc->StreamOn);
    if (R == MtkSensorOk) {
        S->Streaming = 1;
        S->StreamDirty = 0;
        UpdateCleanupPending(S);
    } else {
        S->StreamDirty = 1;
        UpdateCleanupPending(S);
    }
    return R;
}

MTK_SENSOR_STATUS MtkSensorStream(MTK_SENSOR *S, int On)
{
    MTK_SENSOR_STATUS R;
    if (!S || !S->Desc) return MtkSensorInvalid;
    BeginOperation(S);
    if (!S->Opened || !S->Powered || S->PowerDirty || S->ConfigDirty)
        return MtkSensorState;
    if (!On) {
        if (!S->Streaming && !S->StreamDirty) return MtkSensorOk;
        return StreamOff(S);
    }

    if (S->Streaming && !S->StreamDirty && !S->ExposureDirty) return MtkSensorOk;
    if (S->Streaming || S->StreamDirty) {
        R = StreamOff(S);
        if (R != MtkSensorOk) return R;
    }
    if (S->ExposureDirty) {
        R = CommitPendingExposure(S);
        if (R != MtkSensorOk) return R;
    }
    return StreamOn(S);
}

static uint32_t Clamp(uint32_t V, uint32_t Low, uint32_t High) { return V < Low ? Low : V > High ? High : V; }

/* OV13B10 and OV13855 use the same write order, with different encodings. */
MTK_SENSOR_STATUS MtkSensorWriteOmniExposure(MTK_SENSOR *S, uint32_t FrameLength,
    uint32_t Shutter, uint32_t RegisterGain)
{
    MTK_SENSOR_STATUS R = MtkSensorWriteRegister(S, 0x380E, (uint8_t)((FrameLength >> 8) & 0x7F));
    if (!R) R = MtkSensorWriteRegister(S, 0x380F, (uint8_t)FrameLength);
    if (!R) R = MtkSensorWriteRegister(S, 0x3500, (uint8_t)(Shutter >> 16));
    if (!R) R = MtkSensorWriteRegister(S, 0x3501, (uint8_t)(Shutter >> 8));
    if (!R) R = MtkSensorWriteRegister(S, 0x3502, (uint8_t)Shutter);
    if (!R) R = MtkSensorWriteRegister(S, 0x3508, (uint8_t)(RegisterGain >> 8));
    if (!R) R = MtkSensorWriteRegister(S, 0x3509, (uint8_t)RegisterGain);
    return R;
}

static MTK_SENSOR_STATUS WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t FrameLength, uint32_t Gain)
{
    S->Step = MtkSensorStepExposure;
    switch (S->Desc->ExposureKind) {
    case MtkSensorExposureOv13b10:
        return MtkOv13b10WriteExposure(S, Lines, FrameLength, Gain);
    case MtkSensorExposureOv13855:
        return MtkOv13855WriteExposure(S, Lines, FrameLength, Gain);
    case MtkSensorExposureOv8856:
        return MtkOv8856WriteExposure(S, Lines, FrameLength, Gain);
    case MtkSensorExposureOv08d10:
        return MtkOv08d10WriteExposure(S, Lines, FrameLength, Gain);
    case MtkSensorExposureGc030a:
        return MtkGc030aWriteExposure(S, Lines, Gain);
    default:
        return Fail(S, MtkSensorUnsupported, 0);
    }
}

static MTK_SENSOR_STATUS CommitExposureValues(MTK_SENSOR *S, uint32_t Fl,
    uint32_t Lines, uint32_t Gain)
{
    MTK_SENSOR_STATUS R = WriteExposure(S, Lines, Fl, Gain);
    if (R == MtkSensorOk) {
        S->FrameLength = Fl;
        S->Lines = Lines;
        S->Gain = Gain;
        S->ExposureDirty = 0;
        S->PendingFrameLength = S->PendingLines = S->PendingGain = 0;
    } else {
        S->ExposureDirty = 1;
    }
    UpdateCleanupPending(S);
    return R;
}

static MTK_SENSOR_STATUS CommitPendingExposure(MTK_SENSOR *S)
{
    if (!S->ExposureDirty) return MtkSensorOk;
    return CommitExposureValues(S, S->PendingFrameLength, S->PendingLines, S->PendingGain);
}

MTK_SENSOR_STATUS MtkSensorSetExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t GainQ10)
{
    const MTK_SENSOR_DESC *D;
    uint32_t Fl, Gain;
    if (!S || !S->Desc) return MtkSensorInvalid;
    BeginOperation(S);
    if (!S->Opened || !S->Powered || S->PowerDirty || S->ConfigDirty || S->StreamDirty)
        return MtkSensorState;
    D = S->Desc;
    /* Normalize the request once; a failed multi-register commit is replayed
     * from this exact value before the next stream start. */
    Lines = Clamp(Lines, D->MinShutter, D->MaxFrameLength - D->Margin);
    Fl = Lines > D->FrameLength - D->Margin ? Lines + D->Margin : D->FrameLength;
    Gain = Clamp(GainQ10 / 16u + (GainQ10 % 16u >= 8u), D->MinGain, D->MaxGain);
    if (D->ExposureKind == MtkSensorExposureOv13b10 ||
        D->ExposureKind == MtkSensorExposureOv13855) {
        Lines &= ~1u;
        Fl &= ~1u;
    } else if (D->ExposureKind == MtkSensorExposureOv8856) {
        Fl = ((Fl + 1u) >> 1) << 1;
    } else if (D->ExposureKind == MtkSensorExposureOv08d10) {
        Fl &= ~1u;
    }
    S->PendingFrameLength = Fl;
    S->PendingLines = Lines;
    S->PendingGain = Gain;
    S->ExposureDirty = 1;
    UpdateCleanupPending(S);
    return CommitExposureValues(S, Fl, Lines, Gain);
}

MTK_SENSOR_STATUS MtkSensorClose(MTK_SENSOR *S)
{
    MTK_SENSOR_STATUS R = MtkSensorOk, P;
    if (!S || !S->Desc) return MtkSensorInvalid;
    BeginOperation(S);
    if (S->Powered && !S->PowerDirty && S->Opened && (S->Streaming || S->StreamDirty))
        R = StreamOff(S);
    P = PowerOff(S);
    return R != MtkSensorOk ? R : P;
}

void MtkSensorAeLimits(const MTK_SENSOR_DESC *D, MTK_ISP_AE_LIMITS *L)
{
    uint32_t Slow = D->FrameLength * 2u;
    if (!D->CsiDataType) { *L = (MTK_ISP_AE_LIMITS){0}; return; }
    if (Slow > D->MaxFrameLength) Slow = D->MaxFrameLength;
    L->MinLines = D->MinShutter;
    L->MaxLines = D->FrameLength - D->Margin;
    L->MaxLinesSlow = Slow - D->Margin;
    L->MinGain = D->MinGain * 16u;
    L->MaxGain = D->MaxGain * 16u;
    /* Shutter and gain both apply to the next frame (ae_*_delay_frame 0);
     * the frame being written when the request lands is still old. */
    L->SettleFrames = 2u;
}

void MtkSensorInitialExposure(const MTK_SENSOR_DESC *D, uint32_t *Lines, uint32_t *GainQ10)
{
    if (!D->CsiDataType) { *Lines = *GainQ10 = 0; return; }
    *Lines = (D->FrameLength - D->Margin) / 4u;
    *GainQ10 = 1024u;
}

uint64_t MtkSensorFrameIntervalFor(const MTK_SENSOR_DESC *D, uint32_t FrameLength)
{
    if (!D->CsiDataType) return 0;
    return (uint64_t)FrameLength * D->LineLength * 10000000u / D->Pclk;
}

uint64_t MtkSensorFrameInterval(const MTK_SENSOR_DESC *D)
{
    return MtkSensorFrameIntervalFor(D, D->FrameLength);
}
