/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraSensor.h"
#include "Sensors/SensorInfo.h"

#define LANE_MBPS(P) ((uint32_t)((uint64_t)((P##_PREVIEW_PIXEL_RATE) ? (P##_PREVIEW_PIXEL_RATE) : \
    (P##_PREVIEW_PCLK)) * (P##_RAW_BITS) / (P##_LANES) / 1000000u))
#define OV08D10_RESET_SETTLE_US 3000u

static const MTK_SENSOR_POWER_STEP Ov13b10Power[] = OV13B10_POWER_ON;
static const MTK_SENSOR_POWER_STEP Ov13855Power[] = OV13855_POWER_ON;
static const MTK_SENSOR_POWER_STEP Ov8856Power[] = OV8856_POWER_ON;
static const MTK_SENSOR_POWER_STEP Ov08d10Power[] = OV08D10_POWER_ON;
static const MTK_SENSOR_POWER_STEP Gc6153Power[] = GC6153_POWER_ON;
static const MTK_SENSOR_POWER_STEP Gc030aPower[] = GC030A_POWER_ON;

/* The D65 matrix (CCM4) and the D65 gain of the stock NVRAM tuning, which
 * count 512 as 1.0: doubled to Q10 and halved to Q8. OV13B10, OV13855,
 * OV8856 and GC030A use the shared matrix. Sensors/gen_tuning.py
 * reproduces them from the stock tuning libraries. */
#define CCM_SHARED {1736, -726, 14, -50, 1248, -174, 194, -1028, 1858}
#define CCM_OV08D10 {2416, -658, -734, -582, 2300, -694, -264, -722, 2010}

/* Stock probe order: gimgsensor_sensor_list order filtered by the slot
 * enable lists (MAIN: ov13855 ov13b10main; SUB: ov08d10 ov8856;
 * MAIN2: gc6153 gc030a). */
static const MTK_SENSOR_DESC Sensors[] = {
    {"ov13b10", OV13B10_SENSOR_ID, MTK_SENSOR_SLOT_REAR, MtkSensorIdOmni24, MtkSensorExposureOv13b10, 2,
     OV13B10_ADDRESSES, OV13B10_ADDRESS_COUNT, OV13B10_LANES, OV13B10_BAYER,
     OV13B10_POWER_STEPS, Ov13b10Power, 0, &Ov13b10InitTable, &Ov13b10PreviewTable, 0, 0,
     &Ov13b10StreamOnTable, &Ov13b10StreamOffTable,
     OV13B10_PREVIEW_WIDTH, OV13B10_PREVIEW_HEIGHT, OV13B10_PREVIEW_PCLK, OV13B10_PREVIEW_LINE_LENGTH,
     OV13B10_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(OV13B10),
     OV13B10_MARGIN, OV13B10_MIN_SHUTTER, OV13B10_MAX_FRAME_LENGTH, 64u, OV13B10_MAX_GAIN, OV13B10_PREVIEW_FPS10,
     CCM_SHARED, 511u, 344u, MTK_SENSOR_CSI_RAW10},
    {"ov13855", OV13855_SENSOR_ID, MTK_SENSOR_SLOT_REAR, MtkSensorIdOmni16, MtkSensorExposureOv13855, 2,
     OV13855_ADDRESSES, OV13855_ADDRESS_COUNT, OV13855_LANES, OV13855_BAYER,
     OV13855_POWER_STEPS, Ov13855Power, 0, &Ov13855InitTable, &Ov13855PreviewTable, &Ov13855PreviewRmwTable, 0,
     &Ov13855StreamOnTable, &Ov13855StreamOffTable,
     OV13855_PREVIEW_WIDTH, OV13855_PREVIEW_HEIGHT, OV13855_PREVIEW_PCLK, OV13855_PREVIEW_LINE_LENGTH,
     OV13855_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(OV13855),
     /* gain2reg() caps the register at 0x7c0 (15.5x). */
     OV13855_MARGIN, OV13855_MIN_SHUTTER, OV13855_MAX_FRAME_LENGTH, 64u, 992u, OV13855_PREVIEW_FPS10,
     CCM_SHARED, 641u, 381u, MTK_SENSOR_CSI_RAW10},
    {"ov8856", OV8856_SENSOR_ID, MTK_SENSOR_SLOT_FRONT, MtkSensorIdOmni16, MtkSensorExposureOv8856, 2,
     OV8856_ADDRESSES, OV8856_ADDRESS_COUNT, OV8856_LANES, OV8856_BAYER,
     OV8856_POWER_STEPS, Ov8856Power, 0, &Ov8856InitTable, &Ov8856PreviewTable, &Ov8856PreviewRmwTable,
     &Ov8856PreviewPostTable, &Ov8856StreamOnDerivedTable, &Ov8856StreamOffDerivedTable,
     OV8856_PREVIEW_WIDTH, OV8856_PREVIEW_HEIGHT, OV8856_PREVIEW_PCLK, OV8856_PREVIEW_LINE_LENGTH,
     OV8856_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(OV8856),
     /* set_gain() clamps to BASEGAIN..16 * BASEGAIN. */
     OV8856_MARGIN, OV8856_MIN_SHUTTER, OV8856_MAX_FRAME_LENGTH, 64u, 1024u, OV8856_PREVIEW_FPS10,
     CCM_SHARED, 483u, 408u, MTK_SENSOR_CSI_RAW10},
    {"ov08d10", OV08D10_SENSOR_ID, MTK_SENSOR_SLOT_FRONT, MtkSensorIdPaged16, MtkSensorExposureOv08d10, 1,
     OV08D10_ADDRESSES, OV08D10_ADDRESS_COUNT, OV08D10_LANES, OV08D10_BAYER,
     OV08D10_POWER_STEPS, Ov08d10Power, &Ov08d10OpenPreIdProbeTable, &Ov08d10InitTable, &Ov08d10PreviewTable, 0, 0,
     &Ov08d10StreamOnTable, &Ov08d10StreamOffTable,
     OV08D10_PREVIEW_WIDTH, OV08D10_PREVIEW_HEIGHT, OV08D10_PREVIEW_PCLK, OV08D10_PREVIEW_LINE_LENGTH,
     OV08D10_PREVIEW_FRAME_LENGTH, OV08D10_PREVIEW_VBLANK_CONVERT, LANE_MBPS(OV08D10),
     OV08D10_MARGIN, OV08D10_MIN_SHUTTER, OV08D10_MAX_FRAME_LENGTH, 64u, OV08D10_MAX_GAIN, OV08D10_PREVIEW_FPS10,
     CCM_OV08D10, 491u, 350u, MTK_SENSOR_CSI_RAW10},
    /* The shipping GC6153 table sets a 1600x1200 window, while the part and
     * mode declaration are QVGA. The stock ID branch also uses a constant.
     * Keep physical detection available without applying the mode table. */
    {.Name = "gc6153", .Id = GC6153_SENSOR_ID, .Slot = MTK_SENSOR_SLOT_AUX_REAR,
     .IdKind = MtkSensorIdGalaxyCore16, .ExposureKind = MtkSensorExposureUnsupported,
     .RegisterBytes = 1, .Addresses = GC6153_ADDRESSES, .AddressCount = GC6153_ADDRESS_COUNT,
     .PowerSteps = GC6153_POWER_STEPS, .Power = Gc6153Power},
    {"gc030a", GC030A_SENSOR_ID, MTK_SENSOR_SLOT_AUX_REAR, MtkSensorIdGalaxyCore16, MtkSensorExposureGc030a, 1,
     GC030A_ADDRESSES, GC030A_ADDRESS_COUNT, GC030A_LANES, GC030A_BAYER,
     /* Init sets VGA; the stock preview table only opens the CSI output. */
     GC030A_POWER_STEPS, Gc030aPower, 0, &Gc030aInitTable, 0, 0, 0,
     &Gc030aStreamOnDerivedTable, &Gc030aStreamOffDerivedTable,
     GC030A_PREVIEW_WIDTH, GC030A_PREVIEW_HEIGHT, GC030A_PREVIEW_PCLK, GC030A_PREVIEW_LINE_LENGTH,
     GC030A_PREVIEW_FRAME_LENGTH, 0, LANE_MBPS(GC030A),
     /* set_shutter() floors at 6; set_dummy() never programs frame length.
      * Keep exposure within the frame budget for the advertised VGA mode. */
     GC030A_MARGIN, 6u, GC030A_PREVIEW_FRAME_LENGTH, 64u, GC030A_MAX_GAIN, GC030A_PREVIEW_FPS10,
     CCM_SHARED, 641u, 381u, MTK_SENSOR_CSI_RAW10},
};
static const uint8_t ProbeOrder[MTK_SENSOR_SLOTS][MTK_SENSOR_CANDIDATES] = {{0, 1}, {2, 3}, {4, 5}};

const MTK_SENSOR_DESC *MtkSensorCandidate(unsigned Slot, unsigned Index)
{
    if (Slot >= MTK_SENSOR_SLOTS || Index >= MTK_SENSOR_CANDIDATES) return 0;
    return &Sensors[ProbeOrder[Slot][Index]];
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

static MTK_SENSOR_STATUS Write(MTK_SENSOR *S, uint16_t Register, uint8_t Value)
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
        R = Write(S, T->Regs[I].Address, (uint8_t)T->Regs[I].Value);
        if (R != MtkSensorOk) return R;
        /* The local kernel OV08D10 start sequence uses usleep_range(3000,
         * 4000) between these same soft-reset writes. Use its proven minimum
         * while preserving the T70 table's register order. */
        if (S->Desc->ExposureKind == MtkSensorExposureOv08d10 &&
            T->Regs[I].Address == 0x20 && T->Regs[I].Value == 0x0E)
            S->Io.DelayUs(S->Io.Context, OV08D10_RESET_SETTLE_US);
    }
    return MtkSensorOk;
}

static MTK_SENSOR_STATUS RunRmw(MTK_SENSOR *S, const MTK_SENSOR_RMW_TABLE *T)
{
    uint32_t I; uint8_t V;
    if (!T) return MtkSensorOk;
    for (I = 0; I < T->Count; I++) {
        if (Read(S, T->Ops[I].Address, &V) != MtkSensorOk) return Fail(S, MtkSensorIoError, T->Ops[I].Address);
        if (Write(S, T->Ops[I].Address, (uint8_t)((V & T->Ops[I].AndMask) | T->Ops[I].OrValue)) != MtkSensorOk)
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
    for (I = 0; I < sizeof(Sensors) / sizeof(Sensors[0]); I++) Known |= Desc == &Sensors[I];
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

static MTK_SENSOR_STATUS SetGc030aExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t Gain)
{
    static const uint16_t AnalogGain[] = {64, 91, 126, 178, 242};
    unsigned Stage = sizeof(AnalogGain) / sizeof(AnalogGain[0]) - 1u;
    uint32_t PreGain;
    MTK_SENSOR_STATUS R;

    while (Gain < AnalogGain[Stage]) --Stage;
    PreGain = 64u * Gain / AnalogGain[Stage];
    R = Write(S, 0xFE, 0x00);
    if (!R) R = Write(S, 0x04, (uint8_t)Lines);
    if (!R) R = Write(S, 0x03, (uint8_t)((Lines >> 8) & 0x0Fu));
    if (!R) R = Write(S, 0xB6, (uint8_t)Stage);
    if (!R) R = Write(S, 0xB1, (uint8_t)(PreGain >> 6));
    if (!R) R = Write(S, 0xB2, (uint8_t)((PreGain << 2) & 0xFCu));
    return R;
}

static MTK_SENSOR_STATUS WriteExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t Fl, uint32_t Gain)
{
    const MTK_SENSOR_DESC *D = S->Desc;
    uint32_t Reg, V;
    MTK_SENSOR_STATUS R = MtkSensorOk;
    S->Step = MtkSensorStepExposure;
    switch (D->ExposureKind) {
    case MtkSensorExposureOv13b10:
    case MtkSensorExposureOv13855:
        Lines &= ~1u; Fl &= ~1u;
        if (!R) R = Write(S, 0x380E, (uint8_t)((Fl >> 8) & 0x7F));
        if (!R) R = Write(S, 0x380F, (uint8_t)Fl);
        if (D->ExposureKind == MtkSensorExposureOv13b10) {
            if (!R) R = Write(S, 0x3500, (uint8_t)(Lines >> 16));
            if (!R) R = Write(S, 0x3501, (uint8_t)(Lines >> 8));
            if (!R) R = Write(S, 0x3502, (uint8_t)Lines);
            Reg = Clamp(Gain * 256u / 64u, 0x100u, 0xF80u);
        } else {
            if (!R) R = Write(S, 0x3500, (uint8_t)((Lines >> 12) & 0x0F));
            if (!R) R = Write(S, 0x3501, (uint8_t)(Lines >> 4));
            if (!R) R = Write(S, 0x3502, (uint8_t)((Lines << 4) & 0xF0));
            Reg = Gain * 2u; if (Reg > 0x7C0u) Reg = 0x7C0u;
        }
        if (!R) R = Write(S, 0x3508, (uint8_t)(Reg >> 8));
        if (!R) R = Write(S, 0x3509, (uint8_t)Reg);
        break;
    case MtkSensorExposureOv8856:
        Fl = ((Fl + 1u) >> 1) << 1;
        if (!R) R = Write(S, 0x380E, (uint8_t)(Fl >> 8));
        if (!R) R = Write(S, 0x380F, (uint8_t)Fl);
        if (!R) R = Write(S, 0x3502, (uint8_t)(Lines << 4));
        if (!R) R = Write(S, 0x3501, (uint8_t)(Lines >> 4));
        if (!R) R = Write(S, 0x3500, (uint8_t)((Lines >> 12) & 0x0F));
        Reg = Gain * 2u;
        if (!R) R = Write(S, 0x3508, (uint8_t)(Reg >> 8));
        if (!R) R = Write(S, 0x3509, (uint8_t)Reg);
        break;
    case MtkSensorExposureOv08d10:
        /* The stock long-exposure branch (beyond max_frame_length) is never
         * reached: the exposure is clamped below it. */
        Fl &= ~1u;
        V = (Fl - D->VblankConvert) * 2u;
        if (!R) R = Write(S, 0xFD, 0x01);
        if (!R) R = Write(S, 0x05, (uint8_t)((V & 0x7F00u) >> 8));
        if (!R) R = Write(S, 0x06, (uint8_t)V);
        if (!R) R = Write(S, 0x01, 0x01);
        V = Lines * 2u;
        if (!R) R = Write(S, 0xFD, 0x01);
        if (!R) R = Write(S, 0x02, (uint8_t)(V >> 16));
        if (!R) R = Write(S, 0x03, (uint8_t)(V >> 8));
        if (!R) R = Write(S, 0x04, (uint8_t)V);
        if (!R) R = Write(S, 0x01, 0x01);
        if (!R) R = Write(S, 0xFD, 0x01);
        if (!R) R = Write(S, 0x24, (uint8_t)(Gain / 4u));
        if (!R) R = Write(S, 0x01, 0x01);
        break;
    case MtkSensorExposureGc030a:
        R = SetGc030aExposure(S, Lines, Gain);
        break;
    default:
        return Fail(S, MtkSensorUnsupported, 0);
    }
    return R;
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
