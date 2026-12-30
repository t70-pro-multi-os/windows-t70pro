/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraHubCore.h"

#include <stddef.h>

#define NONE MTK_HUB_NO_BUFFER
#define TG_PHASE_SOF 1u
#define TG_PHASE_EOF 2u
#define TG_PHASE_BOTH (TG_PHASE_SOF | TG_PHASE_EOF)

static MTK_HUB_STATUS Fail(MTK_HUB *H, MTK_HUB_STATUS Status)
{
    if (Status != MtkHubOk) { H->FailedStage = H->Stage; H->FailedStatus = (uint8_t)Status; }
    return Status;
}

static int Ready(const MTK_HUB *H) { return H && H->Io.SetLine; }

static void Mark(MTK_HUB *H, MTK_HUB_STAGE Stage)
{
    H->Stage = (uint8_t)Stage;
    if (H->Io.Marker) H->Io.Marker(H->Io.Context, Stage);
}

static int Line(MTK_HUB *H, MTK_HUB_LINE L, int High)
{
    if (H->Io.SetLine(H->Io.Context, L, High)) return 1;
    H->Lines[L] = (uint8_t)(High != 0);
    return 0;
}

/* CSI port: getCustomConfig of libcameracustom.so (table 0x54558). */
static const struct {
    uint8_t ClockTg, Port;
    MTK_HUB_LINE PowerDown, Reset, Avdd, Dvdd;
    uint8_t PowerDownAsserted;
} SlotConfig[MTK_SENSOR_SLOTS] = {
    [MTK_SENSOR_SLOT_REAR] = {3, 1, MtkHubLineRearPdn, MtkHubLineRearRst, MtkHubLineAvdd, MtkHubLineDvdd, 0},
    [MTK_SENSOR_SLOT_FRONT] = {1, 0, MtkHubLineFrontPdn, MtkHubLineFrontRst, MtkHubLineAvdd, MtkHubLineDvdd, 0},
    [MTK_SENSOR_SLOT_AUX_REAR] = {4, 2, MtkHubLineAuxPdn, MtkHubLineAuxRst, MtkHubLineAuxAvdd, MtkHubLineAuxDvdd, 1}
};

unsigned MtkCamHubClockTg(unsigned Slot)
{
    return Slot < MTK_SENSOR_SLOTS ? SlotConfig[Slot].ClockTg : 0;
}

static int Clock(MTK_HUB *H, unsigned Slot, int On)
{
    int Failed = 0;
    if (On) {
        /* Even a failed write may have changed the clock or pin mux. */
        H->ClockOn[Slot] = 1;
        if (H->Io.ClockPin(H->Io.Context, Slot, 1)) return 1;
        return MtkCamSocMclk(&H->Soc, MtkCamHubClockTg(Slot), 1) != MtkCamOk;
    }
    if (MtkCamSocMclk(&H->Soc, MtkCamHubClockTg(Slot), 0) != MtkCamOk) Failed = 1;
    if (H->Io.ClockPin(H->Io.Context, Slot, 0)) Failed = 1;
    if (!Failed) H->ClockOn[Slot] = 0;
    return Failed;
}

static int SlotPin(void *Context, MTK_SENSOR_PIN Pin, int High)
{
    MTK_HUB_SLOT_IO *S = Context;
    MTK_HUB *H = S->Hub;
    unsigned Slot = S->Slot;
    switch (Pin) {
    case MtkSensorPinMclk: return Clock(H, Slot, High);
    case MtkSensorPinPdn: return Line(H, SlotConfig[Slot].PowerDown, High);
    case MtkSensorPinRst: return Line(H, SlotConfig[Slot].Reset, High);
    case MtkSensorPinDovdd: return Line(H, MtkHubLineDovdd, High);
    case MtkSensorPinAvdd: return Line(H, SlotConfig[Slot].Avdd, High);
    case MtkSensorPinDvdd: return Line(H, SlotConfig[Slot].Dvdd, High);
    case MtkSensorPinAfvdd: return Slot == MTK_SENSOR_SLOT_AUX_REAR ? 1 : Line(H, MtkHubLineAfvdd, High);
    default: return 1;
    }
}
static int SlotTransfer(void *Context, uint8_t Address, const uint8_t *Write, uint32_t WriteLength,
    uint8_t *Read, uint32_t ReadLength)
{
    MTK_HUB_SLOT_IO *S = Context;
    return S->Hub->Io.Transfer(S->Hub->Io.Context, S->Slot, Address, Write, WriteLength, Read, ReadLength);
}
static void SlotDelay(void *Context, uint32_t Us)
{
    MTK_HUB_SLOT_IO *S = Context;
    S->Hub->Io.DelayUs(S->Hub->Io.Context, Us);
}
static void SensorIo(MTK_HUB *H, unsigned Slot, MTK_SENSOR_IO *Io)
{
    Io->Context = &H->SlotIo[Slot]; Io->Transfer = SlotTransfer; Io->SetPin = SlotPin; Io->DelayUs = SlotDelay;
}

/* DOVDD is common to all fitted cameras. Keep every inactive sensor
 * in power-down while another sensor owns the common rail. */
static int HoldOther(MTK_HUB *H, unsigned Slot)
{
    for (unsigned Other = 0; Other < H->SlotCount; ++Other) {
        if (Other != Slot &&
            (Line(H, SlotConfig[Other].Reset, 0) ||
             Line(H, SlotConfig[Other].PowerDown, SlotConfig[Other].PowerDownAsserted)))
            return 1;
    }
    return 0;
}

static void ResetRing(MTK_HUB *H)
{
    uint32_t I;
    for (I = 0; I < H->BufferCount; I++)
        if (H->Buffer[I].State != MtkHubBufferClient) H->Buffer[I].State = MtkHubBufferFree;
    H->ArmedBuffer = H->ActiveBuffer = H->ReadyBuffer = NONE;
    H->RingPoisoned = H->EventSampleValid = H->TgPhaseMask = H->FrameOpen = 0;
    H->ArmedFrameOpen = H->ArmedCounted = H->HaveQueueBaseline = H->HaveEventTime = 0;
    H->RetiredDonePending = 0;
    H->LastQueued = H->ArmsSinceEvent = 0;
    H->ArmedSequence = 0;
    H->LastEventTime = 0;
}

MTK_HUB_STATUS MtkCamHubInitialize(MTK_HUB *H, const MTK_HUB_IO *Io, unsigned SlotCount)
{
    unsigned S;
    if (!H || !Io || (SlotCount != MTK_SENSOR_SLOT_AUX_REAR && SlotCount != MTK_SENSOR_SLOTS) ||
        !Io->Transfer || !Io->SetLine || !Io->ClockPin || !Io->DelayUs || !Io->WaitFrame ||
        !Io->CacheInvalidate || !Io->Lock || !Io->Unlock) return MtkHubInvalid;
    for (S = 0; S < sizeof(*H); S++) ((uint8_t *)H)[S] = 0;
    if (MtkCamSocInitialize(&H->Soc, &Io->Soc) != MtkCamOk) return MtkHubInvalid;
    H->Io = *Io;
    H->SlotCount = SlotCount;
    for (S = 0; S < SlotCount; S++) { H->SlotIo[S].Hub = H; H->SlotIo[S].Slot = S; }
    H->Active = -1;
    H->RingSlot = NONE;
    H->ArmedBuffer = H->ActiveBuffer = H->ReadyBuffer = NONE;
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubClearBuffers(MTK_HUB *H)
{
    if (!Ready(H) || H->Active >= 0) return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    if (H->Streaming || H->Soc.DmaMayWrite) {
        H->Io.Unlock(H->Io.Context);
        return MtkHubBusy;
    }
    for (uint32_t I = 0; I < H->BufferCount; ++I) {
        if (H->Buffer[I].State == MtkHubBufferClient) {
            H->Io.Unlock(H->Io.Context);
            return MtkHubBusy;
        }
    }
    ResetRing(H);
    for (uint32_t I = 0; I < H->BufferCount; ++I) {
        H->Buffer[I].Va = 0;
        H->Buffer[I].Physical = 0;
    }
    H->BufferCount = H->BufferBytes = 0;
    H->Io.Unlock(H->Io.Context);
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubSetBuffers(MTK_HUB *H, uint32_t Count, uint32_t BufferBytes,
    uint8_t *const *Va, const uint32_t *Physical)
{
    uint32_t I;
    if (!Ready(H) || H->Active >= 0 || H->Soc.DmaMayWrite || MtkCamHubHeld(H)) return MtkHubInvalid;
    if (Count < MTK_HUB_BUFFERS_MIN || Count > MTK_HUB_BUFFERS_MAX || !BufferBytes || !Va || !Physical)
        return MtkHubInvalid;
    for (I = 0; I < Count; I++)
        if (!Va[I] || !Physical[I] || (Physical[I] & 15u) || (uint64_t)Physical[I] + BufferBytes > 0x100000000ull)
            return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    for (I = 0; I < MTK_HUB_BUFFERS_MAX; I++) {
        MTK_HUB_BUFFER *B = &H->Buffer[I];
        B->Va = I < Count ? Va[I] : 0; B->Physical = I < Count ? Physical[I] : 0;
        B->State = MtkHubBufferFree;
    }
    H->BufferCount = Count; H->BufferBytes = BufferBytes;
    ResetRing(H);
    H->Io.Unlock(H->Io.Context);
    return MtkHubOk;
}

/* The slots share rails. A failed power-off must finish before another
 * slot can take ownership, even when the old client has closed. */
static int RetireSensor(MTK_HUB *H, unsigned Slot)
{
    MTK_SENSOR *S = &H->Sensor[Slot];
    if (S->Powered || S->PowerDirty) (void)MtkSensorClose(S);
    return S->Powered || S->PowerDirty;
}

static int RetireSensors(MTK_HUB *H)
{
    for (unsigned Slot = 0; Slot < H->SlotCount; ++Slot)
        if (RetireSensor(H, Slot)) return 1;
    return 0;
}

MTK_HUB_STATUS MtkCamHubQuiesce(MTK_HUB *H)
{
    unsigned L, S, LineCount; int Failed = 0;
    if (!Ready(H) || H->Active >= 0) return MtkHubInvalid;
    Mark(H, MtkHubStageQuiesce);
    if (RetireSensors(H)) return Fail(H, MtkHubSensorFailed);
    LineCount = H->SlotCount == MTK_SENSOR_SLOTS ? MtkHubLines : MtkHubLineAuxPdn;
    for (S = 0; S < H->SlotCount; S++) if (H->ClockOn[S] && Clock(H, S, 0)) Failed = 1;
    for (L = 0; L < LineCount; L++) if (Line(H, (MTK_HUB_LINE)L, 0)) Failed = 1;
    return Fail(H, Failed ? MtkHubLineFailed : MtkHubOk);
}

MTK_HUB_STATUS MtkCamHubProbe(MTK_HUB *H)
{
    MTK_HUB_STATUS Result = MtkHubNoSensor;
    if (!Ready(H) || H->Active >= 0) return MtkHubInvalid;
    Mark(H, MtkHubStageProbe);
    if (RetireSensors(H)) return Fail(H, MtkHubSensorFailed);
    H->RearFourPixels = 0;
    for (unsigned S = 0; S < H->SlotCount; S++) {
        MTK_SENSOR_IO Io;
        MTK_SENSOR_STATUS Status;
        H->Present[S] = 0;
        H->RouteFound[S] = 0;
        H->Sensor[S] = (MTK_SENSOR){0};
        if (HoldOther(H, S)) { H->ProbeStatus[S] = MtkSensorIoError; continue; }
        SensorIo(H, S, &Io);
        Status = MtkSensorProbe(&H->Sensor[S], &Io, S);
        H->ProbeStatus[S] = (uint8_t)Status;
        if (Status == MtkSensorOk) {
            H->Present[S] = 1;
            Result = MtkHubOk;
        } else if (RetireSensor(H, S)) {
            return Fail(H, MtkHubSensorFailed);
        }
    }
    return Fail(H, Result);
}

MTK_HUB_STATUS MtkCamHubMode(const MTK_HUB *H, unsigned Slot, uint32_t *Width, uint32_t *Height,
    uint32_t *Stride, uint32_t *Bytes)
{
    const MTK_SENSOR_DESC *D;
    if (!Ready(H) || Slot >= MTK_SENSOR_SLOTS) return MtkHubInvalid;
    if (!H->Present[Slot] || !(D = H->Sensor[Slot].Desc) || D->CsiDataType != MTK_SENSOR_CSI_RAW10)
        return MtkHubNoSensor;
    if (!D->Width || !D->Height || (D->Width * 10u) % 8u) return MtkHubInvalid;
    *Width = D->Width; *Height = D->Height;
    /* On the OV13855 the portrait crops used before rotation span at
     * most 1176 of the 2112 columns (1568 * 3/4). Full-width transfers
     * faulted on both CAMSV2 and CAMSV4. Grab a centred 1280-wide window
     * before packing, preserving the Bayer phase and all visible pixels.
     * The 1600-byte rows consist entirely of whole 64-byte cache lines. */
    if (Slot == MTK_SENSOR_SLOT_REAR && D->Id == OV13855_SENSOR_ID && D->Width == 2112u && D->Height == 1568u)
        *Width = 1280u;
    *Stride = (*Width * 10u / 8u + 15u) & ~15u;
    if ((uint64_t)*Stride * D->Height > UINT32_MAX) return MtkHubInvalid;
    *Bytes = *Stride * D->Height;
    return MtkHubOk;
}

static int ReleaseAuxPdn(MTK_HUB *H)
{
    if (H->SlotCount == MTK_SENSOR_SLOTS && H->Lines[MtkHubLineAuxPdn] && !H->Lines[MtkHubLineDovdd])
        return Line(H, MtkHubLineAuxPdn, 0);
    return 0;
}

static void PowerDown(MTK_HUB *H, unsigned Slot)
{
    H->Io.Lock(H->Io.Context); H->Streaming = 0; H->Io.Unlock(H->Io.Context);
    MtkCamSocStop(&H->Soc);
    MTK_SENSOR *Sensor = &H->Sensor[Slot];
    const MTK_SENSOR_STATUS SensorStatus = Sensor->FailedStatus;
    const MTK_SENSOR_STEP SensorStep = Sensor->FailedStep;
    const uint16_t SensorRegister = Sensor->FailedRegister;
    MtkSensorClose(Sensor);
    if (SensorStatus != MtkSensorOk) {
        Sensor->FailedStatus = SensorStatus;
        Sensor->FailedStep = SensorStep;
        Sensor->FailedRegister = SensorRegister;
    }
    ReleaseAuxPdn(H);
    MtkCamSocPowerOff(&H->Soc);
    H->Io.Lock(H->Io.Context); ResetRing(H); H->Io.Unlock(H->Io.Context);
}

/* Prepare the first address while CAMSV IRQ/viewfinder are off, publish the
 * ownership record, then enable capture. This makes the first possible IRQ
 * observe a complete ring state. */
static MTK_HUB_STATUS StartCapture(MTK_HUB *H, unsigned Slot)
{
    MTK_HUB_BUFFER *B; uint8_t I = 0;
    H->Io.Lock(H->Io.Context);
    ResetRing(H);
    H->Sequence = H->LastAcquired = 0; H->PendValid = 0;
    H->Sofs = H->Dones = H->Errors = H->Overruns = H->Published = 0;
    H->Discarded = H->Resyncs = H->NoBuffer = H->ArmFailures = 0;
    while (H->Buffer[I].State != MtkHubBufferFree) I++;   /* Start made sure of one */
    B = &H->Buffer[I];
    H->Io.Unlock(H->Io.Context);

    if (MtkCamSocPrepareCapture(&H->Soc, B->Physical, &H->ArmedFrame) != MtkCamOk) {
        H->Io.Lock(H->Io.Context);
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        H->RingPoisoned = 1;
        H->Io.Unlock(H->Io.Context);
        return MtkHubSocFailed;
    }

    H->Io.Lock(H->Io.Context);
    B->State = MtkHubBufferArmed; B->Bad = 0; B->Sequence = 1;
    H->ArmedBuffer = I; H->ArmedSequence = 1; H->ArmedFrameOpen = 0;
    H->ArmedCounted = 0; H->ArmsSinceEvent = 0;
    H->LastFrame = H->ArmedFrame; H->TgPhaseMask = TG_PHASE_BOTH;
    H->EventSampleValid = 1; H->HaveQueueBaseline = 0; H->HaveEventTime = 0;
    H->RingSlot = (uint8_t)Slot; H->Streaming = 1;
    H->Io.Unlock(H->Io.Context);

    if (MtkCamSocEnableCapture(&H->Soc) != MtkCamOk) {
        H->Io.Lock(H->Io.Context);
        H->Streaming = 0; H->RingPoisoned = 1;
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        H->Io.Unlock(H->Io.Context);
        return MtkHubSocFailed;
    }
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubStart(MTK_HUB *H, unsigned Slot)
{
    uint32_t Bytes, I, Free = 0, Lines, Gain; uint8_t Stage; MTK_HUB_STATUS R; MTK_SENSOR *S; MTK_CAM_STREAM T;
    if (!Ready(H) || Slot >= H->SlotCount) return MtkHubInvalid;
    if (H->Active >= 0) return MtkHubBusy;
    R = MtkCamHubMode(H, Slot, &T.Width, &T.Height, &T.Stride, &Bytes);
    if (R != MtkHubOk) return R;
    if (H->BufferCount < MTK_HUB_BUFFERS_MIN || H->BufferBytes < MtkCamHubDmaBytes(Bytes)) return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    for (I = 0; I < H->BufferCount; I++) Free += H->Buffer[I].State == MtkHubBufferFree;
    H->Io.Unlock(H->Io.Context);
    if (Free < 3) return MtkHubBusy;
    S = &H->Sensor[Slot];
    T.GrabX = (S->Desc->Width - T.Width) / 2u;
    /* OV13855 preview carries 216 Mpixels/s. SENINF at 208 MHz can
     * accept that rate on the two-pixel bus with all four lanes live. */
    const int Ov13855 = Slot == MTK_SENSOR_SLOT_REAR && S->Desc->Id == OV13855_SENSOR_ID;
    T.TwoPixels = Ov13855 && !H->RearFourPixels;
    T.Route.Port = SlotConfig[Slot].Port; T.Route.Lanes = S->Desc->Lanes;
    T.LaneMbps = S->Desc->LaneMbps; T.DataType = S->Desc->CsiDataType;
    H->Stream = T; H->Route[Slot] = T.Route;
    H->FailedSlot = (uint8_t)Slot; H->FailedStage = MtkHubStageNone; H->FailedStatus = MtkHubOk;
    H->RouteFound[Slot] = H->CaptureFound = H->RegistersValid = 0;

    Mark(H, MtkHubStageSocPower);
    if (MtkCamSocPowerOn(&H->Soc) != MtkCamOk) { MtkCamSocPowerOff(&H->Soc); return Fail(H, MtkHubSocFailed); }
    Mark(H, MtkHubStageSensorOpen);
    R = MtkHubSensorFailed;
    if (RetireSensors(H)) goto Out;
    R = MtkHubLineFailed;
    if (HoldOther(H, Slot)) goto Out;
    R = MtkHubSensorFailed;
    if (MtkSensorOpen(S) != MtkSensorOk) goto Out;
    Mark(H, MtkHubStageExposure);
    MtkSensorInitialExposure(S->Desc, &Lines, &Gain);
    if (MtkSensorSetExposure(S, Lines, Gain) != MtkSensorOk) goto Out;
    H->CurLines = S->Lines; H->CurGain = S->Gain * 16u;
    /* The receiver and CAMSV run before the sensor streams (HalSensor::configure,
     * libcam.halsensor.so 0x329d0). */
    Mark(H, MtkHubStageRoute);
    H->RouteTries++;
    R = MtkHubSocFailed;
    if (MtkCamSocStartReceiver(&H->Soc, &T) != MtkCamOk) goto Out;
    Mark(H, MtkHubStageCapture);
    H->CaptureTries++;
    if (StartCapture(H, Slot) != MtkHubOk) goto Out;
    Mark(H, MtkHubStageStreamOn);
    R = MtkHubSensorFailed;
    if (MtkSensorStream(S, 1) != MtkSensorOk) goto Out;
    Mark(H, MtkHubStageFirstFrame);
    int FirstFrameFailed = H->Io.WaitFrame(H->Io.Context, MTK_HUB_FRAME_WAIT_US);
    H->Io.Lock(H->Io.Context);
    FirstFrameFailed |= H->RingPoisoned || H->ReadyBuffer == NONE;
    H->Io.Unlock(H->Io.Context);
    if (FirstFrameFailed) {
        MTK_CAM_STATUS N = MtkCamSocNoFrame(&H->Soc);
        R = N == MtkCamNoSignal ? MtkHubNoSignal : N == MtkCamNoFrame ? MtkHubNoFrame : MtkHubSocFailed;
        H->RouteFound[Slot] = R == MtkHubNoFrame;
        /* Counts include short packets. They do not establish a row
         * offset. Preserve all image lines on both attempts and change
         * bus width only on the existing IMGO timeout recovery. */
        if (Ov13855 && R == MtkHubNoFrame && (H->Soc.CaptureErrors & MTK_CAM_SV_IMGO_ERROR))
            H->RearFourPixels = T.TwoPixels;
        goto Out;
    }
    H->RouteFound[Slot] = H->CaptureFound = 1;
    H->Active = (int)Slot;
    Mark(H, MtkHubStageStreaming);
    return MtkHubOk;
Out:
    MtkCamSocSnapshot(&H->Soc, H->Registers); H->RegistersValid = 1;
    Stage = H->Stage;
    PowerDown(H, Slot);
    H->Stage = Stage;
    return Fail(H, R);
}

MTK_HUB_STATUS MtkCamHubStop(MTK_HUB *H)
{
    MTK_HUB_STATUS R = MtkHubOk; unsigned Slot;
    if (!Ready(H)) return MtkHubInvalid;
    if (H->Active < 0) return MtkHubOk;
    Slot = (unsigned)H->Active;
    Mark(H, MtkHubStageStop);
    H->Io.Lock(H->Io.Context); H->Streaming = 0; H->Io.Unlock(H->Io.Context);
    /* CAMSV first: the TG finishes the frame in flight while the sensor
     * still streams. */
    if (MtkCamSocStop(&H->Soc) != MtkCamOk) R = MtkHubSocFailed;
    if (MtkSensorClose(&H->Sensor[Slot]) != MtkSensorOk && R == MtkHubOk) R = MtkHubSensorFailed;
    if (ReleaseAuxPdn(H) && R == MtkHubOk) R = MtkHubLineFailed;
    if (H->Lines[MtkHubLineFlash] && Line(H, MtkHubLineFlash, 0) && R == MtkHubOk) R = MtkHubLineFailed;
    if (MtkCamSocPowerOff(&H->Soc) != MtkCamOk && R == MtkHubOk) R = MtkHubSocFailed;
    H->Io.Lock(H->Io.Context); ResetRing(H); H->Io.Unlock(H->Io.Context);
    H->Active = -1;
    return Fail(H, R);
}

MTK_HUB_STATUS MtkCamHubSetExposure(MTK_HUB *H, uint32_t Lines, uint32_t GainQ10)
{
    MTK_SENSOR *S;
    if (!Ready(H) || H->Active < 0) return MtkHubInvalid;
    S = &H->Sensor[H->Active];
    if (MtkSensorSetExposure(S, Lines, GainQ10) != MtkSensorOk) {
        Mark(H, MtkHubStageExposure);
        return Fail(H, MtkHubSensorFailed);
    }
    H->Io.Lock(H->Io.Context);
    H->PendLines = S->Lines; H->PendGain = S->Gain * 16u;
    H->PendFrom = H->Sequence + MTK_HUB_EXPOSURE_DELAY;
    H->PendValid = 1;
    H->Io.Unlock(H->Io.Context);
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubFlash(MTK_HUB *H, int On)
{
    if (!Ready(H)) return MtkHubInvalid;
    if (Line(H, MtkHubLineFlash, On)) { Mark(H, MtkHubStageFlash); return Fail(H, MtkHubLineFailed); }
    return MtkHubOk;
}

/* Ring transitions are driven only by ordered event records. ProcessEvent
 * never samples hardware or queues an address. Refill is a separate boundary
 * operation after the caller has drained every older record. */
static void PoisonRing(MTK_HUB *H)
{
    if (!H->RingPoisoned) H->Resyncs++;
    H->RingPoisoned = 1;
    if (H->ReadyBuffer != NONE) {
        H->Buffer[H->ReadyBuffer].State = MtkHubBufferQuarantined;
        H->Buffer[H->ReadyBuffer].Bad = 1;
        H->ReadyBuffer = NONE;
    }
    if (H->ActiveBuffer != NONE) {
        H->Buffer[H->ActiveBuffer].State = MtkHubBufferQuarantined;
        H->Buffer[H->ActiveBuffer].Bad = 1;
    }
    if (H->ArmedBuffer != NONE) {
        H->Buffer[H->ArmedBuffer].State = MtkHubBufferQuarantined;
        H->Buffer[H->ArmedBuffer].Bad = 1;
    }
    H->ActiveBuffer = H->ArmedBuffer = NONE;
    H->FrameOpen = 0;
}

static uint8_t PhaseCandidate(uint8_t Delta, int HasSof, int HasDone, int WasFrameOpen)
{
    if (HasSof && HasDone) return Delta == 1 ? TG_PHASE_BOTH : 0;
    /* An SOF-only record can include the EOF counter step of an open frame.
     * FBC must then prove that any prior DMA address retired. */
    if (HasSof && Delta == 1) return WasFrameOpen ? TG_PHASE_BOTH : TG_PHASE_SOF;
    if (HasSof) return Delta == 0 ? TG_PHASE_EOF : 0;
    if (HasDone) return Delta == 0 ? TG_PHASE_SOF : Delta == 1 ? TG_PHASE_EOF : 0;
    return Delta == 0 ? TG_PHASE_BOTH : 0;
}

static int ArmedTokenMatches(const MTK_HUB *H, const MTK_HUB_DMA_EVENT *Event,
    uint8_t PhaseMask, int HasDone)
{
    uint8_t Distance = (uint8_t)(Event->Frame - H->ArmedFrame);
    uint8_t Phase;
    if (H->ArmedSequence != H->Sequence + 1u) return 0;
    for (Phase = TG_PHASE_SOF; Phase <= TG_PHASE_EOF; Phase <<= 1) {
        uint8_t Expected;
        if (!(PhaseMask & Phase)) continue;
        /* A SOF-count TG advances at the target start. An EOF-count TG may
         * first count the frame that was already open when this address was
         * armed; a combined SOF/DONE snapshot can also finish the target. */
        Expected = Phase == TG_PHASE_SOF ? 1u :
            (uint8_t)(H->ArmedFrameOpen || HasDone ? 1u : 0u);
        if (Distance == Expected) return 1;
    }
    return 0;
}

static void ActivateArmed(MTK_HUB *H)
{
    MTK_HUB_BUFFER *B = &H->Buffer[H->ArmedBuffer];
    if (H->PendValid && B->Sequence >= H->PendFrom) {
        H->CurLines = H->PendLines; H->CurGain = H->PendGain; H->PendValid = 0;
    }
    B->State = MtkHubBufferActive; B->Lines = H->CurLines; B->Gain = H->CurGain;
    H->ActiveBuffer = H->ArmedBuffer; H->ArmedBuffer = NONE;
    H->ArmedSequence = 0; H->ArmedFrameOpen = H->ArmedCounted = 0;
}

static int Finish(MTK_HUB *H, int64_t Time)
{
    MTK_HUB_BUFFER *B = &H->Buffer[H->ActiveBuffer]; uint8_t I = H->ActiveBuffer;
    H->ActiveBuffer = NONE;
    if (B->Bad) { B->State = MtkHubBufferFree; H->Discarded++; return 0; }
    if (H->ReadyBuffer != NONE) H->Buffer[H->ReadyBuffer].State = MtkHubBufferFree;
    B->State = MtkHubBufferReady; B->Time = Time;
    H->ReadyBuffer = I;
    H->Published++;
    return 1;
}

static int ProcessEventCore(MTK_HUB *H, const MTK_HUB_DMA_EVENT *Event,
    uint32_t SofCount, uint32_t DoneCount)
{
    const uint32_t KnownFlags = MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE | MTK_CAM_IRQ_ERROR |
        MTK_CAM_IRQ_OVERRUN | MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_PROGRESS_LOST;
    int HasSof, HasDone, Fault, WasFrameOpen, WasArmed, WasArmedCounted;
    int StartedArmed, FinishedBuffers, Published = 0;
    uint8_t OldActive, OldArmed, StartedIndex = NONE, CompletedIndex = NONE;
    uint8_t NextActive, NextArmed, NextFrameOpen;
    uint64_t NextSequence;
    uint32_t ArmsSinceEvent;
    uint8_t Delta, Candidate, PhaseMask;

    if (!Ready(H) || !Event) return 0;
    H->Io.Lock(H->Io.Context);
    if (!H->Streaming) goto Out;
    H->Sofs += SofCount; H->Dones += DoneCount;
    H->Errors += (Event->Flags & MTK_CAM_IRQ_ERROR) != 0;
    H->Overruns += (Event->Flags & MTK_CAM_IRQ_OVERRUN) != 0;
    if (H->RingPoisoned) goto Out;

    HasSof = (Event->Flags & MTK_CAM_IRQ_SOF) != 0;
    HasDone = (Event->Flags & MTK_CAM_IRQ_DONE) != 0;
    Fault = (Event->Flags & (MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_OVERRUN)) != 0;
    if ((Event->Flags & ~KnownFlags) || (Event->Flags & MTK_CAM_IRQ_PROGRESS_LOST) ||
        Event->SampleValid != 1u || !H->EventSampleValid ||
        (H->HaveEventTime && Event->Time < H->LastEventTime)) {
        PoisonRing(H);
        goto Out;
    }

    /* A delayed DONE can arrive after a later SOF already established and
     * retired the prior address from FBC. Ignore only a no-progress duplicate;
     * any count or TG movement remains a real completion candidate. */
    if (HasDone && !HasSof && H->RetiredDonePending &&
        Event->Queued == H->LastQueued && Event->Frame == H->LastFrame) {
        HasDone = 0;
        H->RetiredDonePending = 0;
    }

    WasFrameOpen = H->FrameOpen;
    Delta = (uint8_t)(Event->Frame - H->LastFrame);
    Candidate = PhaseCandidate(Delta, HasSof, HasDone, WasFrameOpen);
    PhaseMask = (uint8_t)(H->TgPhaseMask & Candidate);
    if (!Candidate || !PhaseMask ||
        (HasSof && H->ArmedBuffer != NONE && !ArmedTokenMatches(H, Event, PhaseMask, HasDone))) {
        PoisonRing(H);
        goto Out;
    }

    WasArmed = H->ArmedBuffer != NONE;
    WasArmedCounted = H->ArmedCounted;
    ArmsSinceEvent = H->ArmsSinceEvent;
    OldActive = H->ActiveBuffer; OldArmed = H->ArmedBuffer;
    if (ArmsSinceEvent > 1u || (!WasFrameOpen && OldActive != NONE) ||
        (HasDone && !WasFrameOpen && !HasSof && (H->ActiveBuffer != NONE || WasArmed)) ||
        (Fault && !HasSof && !HasDone && !WasFrameOpen && WasArmed)) {
        PoisonRing(H);
        goto Out;
    }

    /* A new SOF closes the previous frame even if its DONE record is still
     * queued behind this snapshot. FBC must prove that an old DMA buffer left
     * the queue before ownership is committed below. A dropped frame has no
     * buffer to finish and can close at the next SOF. */
    NextActive = OldActive; NextArmed = OldArmed;
    NextFrameOpen = WasFrameOpen; NextSequence = H->Sequence;
    if (HasSof) {
        if (WasFrameOpen) {
            CompletedIndex = OldActive;
            NextActive = NONE;
        }
        NextSequence++;
        StartedIndex = OldArmed;
        NextArmed = NONE;
        NextActive = StartedIndex;
        NextFrameOpen = 1;
        if (HasDone && !WasFrameOpen) {
            CompletedIndex = StartedIndex;
            NextActive = NONE;
            NextFrameOpen = 0;
        }
    } else if (HasDone && WasFrameOpen) {
        CompletedIndex = OldActive;
        NextActive = NONE;
        NextFrameOpen = 0;
    }
    StartedArmed = StartedIndex != NONE;
    FinishedBuffers = CompletedIndex != NONE;

    /* The count can include an address as soon as RCNT is committed or only
     * when that address is consumed at SOF. Accept exactly those two observed
     * behaviors, while requiring every completed known buffer to leave FBC. */
    if (H->HaveQueueBaseline) {
        int64_t AddMin = 0, AddMax = 0;
        int64_t Min, Max;
        if (ArmsSinceEvent) {
            if (StartedArmed) AddMin = AddMax = 1;
            else AddMax = 1;
        } else if (WasArmed && !WasArmedCounted && StartedArmed) {
            AddMin = AddMax = 1;
        }
        Min = (int64_t)H->LastQueued + AddMin - FinishedBuffers;
        Max = (int64_t)H->LastQueued + AddMax - FinishedBuffers;
        if (Min < 0 || Event->Queued < (uint64_t)Min || Event->Queued > (uint64_t)Max) {
            PoisonRing(H);
            goto Out;
        }
    }
    {
        uint32_t ActiveCount = NextActive != NONE;
        uint32_t MaxQueued = ActiveCount + (NextArmed != NONE);
        if (Event->Queued < ActiveCount || Event->Queued > MaxQueued) {
            PoisonRing(H);
            goto Out;
        }
    }

    /* Only after the FBC checks may an address be freed or published.
     * A retired address with no corresponding DONE is discarded. */
    if (OldActive != NONE && (Fault || (HasSof && !HasDone)))
        H->Buffer[OldActive].Bad = 1;
    if (OldActive != NONE && CompletedIndex == OldActive) {
        Published = Finish(H, Event->Time);
        if (!HasDone) H->RetiredDonePending = 1;
    }
    H->Sequence = NextSequence;
    if (StartedIndex != NONE) {
        H->Buffer[StartedIndex].Bad = (uint8_t)Fault;
        H->Buffer[StartedIndex].Sequence = NextSequence;
        ActivateArmed(H);
        if (CompletedIndex == StartedIndex) Published = Finish(H, Event->Time);
    } else if (HasSof) {
        H->NoBuffer++;
    }
    H->FrameOpen = NextFrameOpen;
    H->ArmedCounted = H->ArmedBuffer != NONE &&
        Event->Queued == ((H->ActiveBuffer != NONE) + 1u);
    if (H->ArmedBuffer == NONE) {
        H->ArmedSequence = 0; H->ArmedFrameOpen = 0;
    }
    H->TgPhaseMask = PhaseMask;
    H->LastFrame = Event->Frame;
    H->LastQueued = Event->Queued;
    H->ArmsSinceEvent = 0;
    H->HaveQueueBaseline = 1;
    H->EventSampleValid = 1;
    H->LastEventTime = Event->Time;
    H->HaveEventTime = 1;
    if (HasDone) H->RetiredDonePending = 0;
Out:
    H->Io.Unlock(H->Io.Context);
    return Published;
}

int MtkCamHubProcessEvent(MTK_HUB *H, const MTK_HUB_DMA_EVENT *Event)
{
    uint32_t Sofs, Dones;
    if (!Event) return 0;
    Sofs = (Event->Flags & MTK_CAM_IRQ_SOF) != 0;
    Dones = (Event->Flags & MTK_CAM_IRQ_DONE) != 0;
    return ProcessEventCore(H, Event, Sofs, Dones);
}

int MtkCamHubRefill(MTK_HUB *H)
{
    uint32_t Count; uint8_t Frame, I = 0, ArmedFrame; MTK_HUB_BUFFER *B;
    if (!Ready(H)) return 1;
    H->Io.Lock(H->Io.Context);
    if (!H->Streaming) { H->Io.Unlock(H->Io.Context); return 0; }
    if (H->RingPoisoned) { H->Io.Unlock(H->Io.Context); return 1; }
    if (H->ArmedBuffer != NONE) { H->Io.Unlock(H->Io.Context); return 0; }

    /* A pending interrupt can advance hardware after the FIFO empty
     * check. Defer the arm until the live progress matches the last event. */
    if (!H->HaveQueueBaseline || H->ArmsSinceEvent ||
        MtkCamSocSampleProgress(&H->Soc, &Count, &Frame) != MtkCamOk ||
        Frame != H->LastFrame || Count != H->LastQueued) {
        H->Io.Unlock(H->Io.Context);
        return 0;
    }
    while (I < H->BufferCount && H->Buffer[I].State != MtkHubBufferFree) I++;
    if (I == H->BufferCount) { H->Io.Unlock(H->Io.Context); return 0; }
    B = &H->Buffer[I];
    if (MtkCamSocArm(&H->Soc, B->Physical, &ArmedFrame) != MtkCamOk) {
        H->ArmFailures++;
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        PoisonRing(H);
        H->Io.Unlock(H->Io.Context);
        return 1;
    }
    if (ArmedFrame != Frame) {
        H->ArmFailures++;
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        PoisonRing(H);
        H->Io.Unlock(H->Io.Context);
        return 1;
    }
    B->State = MtkHubBufferArmed; B->Bad = 0;
    H->ArmedBuffer = I; H->ArmedFrame = ArmedFrame;
    H->ArmedSequence = H->Sequence + 1u;
    B->Sequence = H->ArmedSequence;
    H->ArmedFrameOpen = H->FrameOpen;
    H->ArmedCounted = 0;
    H->ArmsSinceEvent = 1;
    H->Io.Unlock(H->Io.Context);
    return 0;
}

int MtkCamHubEvent(MTK_HUB *H, uint32_t Flags, uint32_t Sofs, uint32_t Dones, int64_t Time)
{
    MTK_HUB_DMA_EVENT Event = {0};
    int Published;
    if (!Ready(H)) return 0;
    /* Counts above one have no per-interrupt snapshots and therefore no
     * recoverable causal order. Preserve their diagnostics and fail closed. */
    if (Sofs > 1u || Dones > 1u ||
        (Sofs && !(Flags & MTK_CAM_IRQ_SOF)) || (Dones && !(Flags & MTK_CAM_IRQ_DONE))) {
        H->Io.Lock(H->Io.Context);
        if (H->Streaming) {
            H->Sofs += Sofs; H->Dones += Dones;
            H->Errors += (Flags & MTK_CAM_IRQ_ERROR) != 0;
            H->Overruns += (Flags & MTK_CAM_IRQ_OVERRUN) != 0;
            PoisonRing(H);
        }
        H->Io.Unlock(H->Io.Context);
        return 0;
    }
    if (!Sofs && !Dones && !(Flags & (MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_OVERRUN |
        MTK_CAM_IRQ_PROGRESS_LOST))) return 0;
    if (!Sofs) Flags &= ~MTK_CAM_IRQ_SOF;
    if (!Dones) Flags &= ~MTK_CAM_IRQ_DONE;
    Event.Flags = Flags;
    Event.Time = Time;
    if (MtkCamSocQueue(&H->Soc, &Event.Queued, &Event.Frame) == MtkCamOk) Event.SampleValid = 1;
    Published = ProcessEventCore(H, &Event, Sofs, Dones);
    (void)MtkCamHubRefill(H);
    return Published;
}

MTK_HUB_STATUS MtkCamHubAcquire(MTK_HUB *H, unsigned Slot, uint32_t *Index, uint32_t *Bytes,
    uint64_t *Sequence, int64_t *Time, uint32_t *Dropped, uint32_t *Lines, uint32_t *Gain)
{
    uint8_t B; MTK_HUB_BUFFER *P;
    if (!Ready(H) || Slot >= MTK_SENSOR_SLOTS || !Index) return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    B = H->ReadyBuffer;
    if (!H->Streaming || H->RingPoisoned || H->RingSlot != Slot || B == NONE) {
        H->Io.Unlock(H->Io.Context);
        return MtkHubNoEntries;
    }
    H->ReadyBuffer = NONE;
    P = &H->Buffer[B];
    P->State = MtkHubBufferClient;
    P->OwnerSlot = (uint8_t)Slot;
    *Index = B;
    if (Bytes) *Bytes = H->Stream.Stride * H->Stream.Height;
    if (Sequence) *Sequence = P->Sequence;
    if (Time) *Time = P->Time;
    if (Dropped) *Dropped = H->LastAcquired ? (uint32_t)(P->Sequence - H->LastAcquired - 1u) : 0;
    if (Lines) *Lines = P->Lines;
    if (Gain) *Gain = P->Gain;
    H->LastAcquired = P->Sequence;
    H->Io.Unlock(H->Io.Context);
    H->Io.CacheInvalidate(H->Io.Context, P->Va, H->BufferBytes);
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubRelease(MTK_HUB *H, unsigned Slot, uint32_t Index)
{
    MTK_HUB_STATUS R = MtkHubOk;
    if (!Ready(H) || Slot >= MTK_SENSOR_SLOTS) return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    if (Index >= H->BufferCount || H->Buffer[Index].State != MtkHubBufferClient ||
        H->Buffer[Index].OwnerSlot != Slot) R = MtkHubInvalid;
    else H->Buffer[Index].State = MtkHubBufferFree;
    H->Io.Unlock(H->Io.Context);
    return R;
}

uint32_t MtkCamHubHeld(MTK_HUB *H)
{
    uint32_t I, N = 0;
    if (!Ready(H)) return 0;
    H->Io.Lock(H->Io.Context);
    for (I = 0; I < H->BufferCount; I++) N += H->Buffer[I].State == MtkHubBufferClient;
    H->Io.Unlock(H->Io.Context);
    return N;
}
