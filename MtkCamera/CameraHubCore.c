/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraHubCore.h"

#include <stddef.h>

#define NONE MTK_HUB_NO_BUFFER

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
        if (H->Io.ClockPin(H->Io.Context, Slot, 1)) return 1;
        if (MtkCamSocMclk(&H->Soc, MtkCamHubClockTg(Slot), 1) != MtkCamOk) {
            H->Io.ClockPin(H->Io.Context, Slot, 0);
            return 1;
        }
        H->ClockOn[Slot] = 1;
        return 0;
    }
    if (MtkCamSocMclk(&H->Soc, MtkCamHubClockTg(Slot), 0) != MtkCamOk) Failed = 1;
    if (H->Io.ClockPin(H->Io.Context, Slot, 0)) Failed = 1;
    H->ClockOn[Slot] = 0;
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
    if (H->Streaming) {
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
    if (!Ready(H) || H->Active >= 0 || MtkCamHubHeld(H)) return MtkHubInvalid;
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

MTK_HUB_STATUS MtkCamHubQuiesce(MTK_HUB *H)
{
    unsigned L, S, LineCount; int Failed = 0;
    if (!Ready(H) || H->Active >= 0) return MtkHubInvalid;
    Mark(H, MtkHubStageQuiesce);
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
    MtkSensorClose(&H->Sensor[Slot]);
    ReleaseAuxPdn(H);
    MtkCamSocPowerOff(&H->Soc);
    H->Io.Lock(H->Io.Context); ResetRing(H); H->Io.Unlock(H->Io.Context);
}

/* Starts CAMSV with the first free buffer queued; the counters run from here. */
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
    B->State = MtkHubBufferArmed; B->Bad = 0; B->Sequence = 1;
    H->ArmedBuffer = I;
    H->Io.Unlock(H->Io.Context);
    if (MtkCamSocStartCapture(&H->Soc, B->Physical, &H->ArmedFrame) != MtkCamOk) return MtkHubSocFailed;
    H->Io.Lock(H->Io.Context);
    H->LastFrame = H->ArmedFrame; H->RingSlot = (uint8_t)Slot; H->Streaming = 1;
    H->Io.Unlock(H->Io.Context);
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
    for (I = 0; I < H->BufferCount; I++) Free += H->Buffer[I].State != MtkHubBufferClient;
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
    if (H->Io.WaitFrame(H->Io.Context, MTK_HUB_FRAME_WAIT_US)) {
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

/* Ring transitions, under the ring lock. */

/* Queues a free buffer for the frame after the one ArmedFrame counts. */
static void ArmNext(MTK_HUB *H)
{
    MTK_HUB_BUFFER *B; uint8_t I = 0;
    while (I < H->BufferCount && H->Buffer[I].State != MtkHubBufferFree) I++;
    if (I == H->BufferCount) return;
    B = &H->Buffer[I];
    if (MtkCamSocArm(&H->Soc, B->Physical, &H->ArmedFrame) != MtkCamOk) { H->ArmFailures++; return; }
    B->State = MtkHubBufferArmed; B->Bad = 0;
    B->Sequence = H->Sequence + (uint8_t)(H->ArmedFrame - H->LastFrame) + 1u;
    H->ArmedBuffer = I;
}

/* A frame has started since the armed buffer was queued. */
static void Activate(MTK_HUB *H)
{
    MTK_HUB_BUFFER *B = &H->Buffer[H->ArmedBuffer];
    if (H->PendValid && B->Sequence >= H->PendFrom) { H->CurLines = H->PendLines; H->CurGain = H->PendGain; H->PendValid = 0; }
    B->State = MtkHubBufferActive; B->Lines = H->CurLines; B->Gain = H->CurGain;
    H->ActiveBuffer = H->ArmedBuffer; H->ArmedBuffer = NONE;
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

int MtkCamHubEvent(MTK_HUB *H, uint32_t Flags, uint32_t Sofs, uint32_t Dones, int64_t Time)
{
    uint32_t Count, Queued; uint8_t Frame, Started; int Published = 0;
    if (!Ready(H)) return 0;
    H->Io.Lock(H->Io.Context);
    if (!H->Streaming) goto Out;
    H->Sofs += Sofs; H->Dones += Dones; H->Resyncs += Sofs > 1 || Dones > 1;
    H->Errors += (Flags & MTK_CAM_IRQ_ERROR) != 0; H->Overruns += (Flags & MTK_CAM_IRQ_OVERRUN) != 0;
    if (MtkCamSocQueue(&H->Soc, &Count, &Frame) != MtkCamOk) { H->Errors++; goto Out; }
    Started = (uint8_t)(Frame - H->LastFrame);
    H->Sequence += Started; H->LastFrame = Frame;
    if (H->ArmedBuffer == NONE) H->NoBuffer += Started;   /* CAMSV dropped them */
    /* The error belongs to any frame that has started. */
    if (Flags & (MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_OVERRUN)) {
        if (H->ActiveBuffer != NONE) H->Buffer[H->ActiveBuffer].Bad = 1;
        /* With a TG that counts at EOF, the armed buffer may already
         * be receiving pixels even while the counter is unchanged. */
        if (H->ArmedBuffer != NONE && (Frame != H->ArmedFrame || H->ActiveBuffer == NONE))
            H->Buffer[H->ArmedBuffer].Bad = 1;
    }
    /* A done interrupt, then as many finished buffers, the oldest first, as
     * the hardware counts fewer than are queued (waitBufReady, 0x10f930).
     * A buffer queued in the current frame is not written yet, whatever the
     * count says. */
    for (Queued = (H->ActiveBuffer != NONE) + (H->ArmedBuffer != NONE); Dones && Queued > Count; Queued--) {
        if (H->ActiveBuffer == NONE) {
            if (Frame == H->ArmedFrame) break;
            Activate(H);
        }
        Published |= Finish(H, Time);
    }
    if (H->ActiveBuffer == NONE && H->ArmedBuffer != NONE && Frame != H->ArmedFrame) Activate(H);
    if (H->ArmedBuffer == NONE) ArmNext(H);
Out:
    H->Io.Unlock(H->Io.Context);
    return Published;
}

MTK_HUB_STATUS MtkCamHubAcquire(MTK_HUB *H, unsigned Slot, uint32_t *Index, uint32_t *Bytes,
    uint64_t *Sequence, int64_t *Time, uint32_t *Dropped, uint32_t *Lines, uint32_t *Gain)
{
    uint8_t B; MTK_HUB_BUFFER *P;
    if (!Ready(H) || Slot >= MTK_SENSOR_SLOTS || !Index) return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    B = H->ReadyBuffer;
    if (!H->Streaming || H->RingSlot != Slot || B == NONE) {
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
