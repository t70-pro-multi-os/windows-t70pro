/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CaptureCore.h"
#include "../Sensors/MtkSensorTables.h"

#include <string.h>

static uint32_t Even(uint32_t Value)
{
    return Value & ~1u;
}

static uint32_t Align4(uint32_t Value)
{
    return (Value + 3u) & ~3u;
}

MTK_CAPTURE_STATUS MtkCaptureSensorCheck(const MTK_CAPTURE_SENSOR *Sensor)
{
    if (!Sensor) return MtkCaptureInvalid;
    const MTK_CAPTURE_SENSOR *S = Sensor;
    if (S->Width < 64u || S->Height < 48u || (S->Width | S->Height) & 1u ||
        S->Width > MTK_ISP_MAX_SOURCE_WIDTH || S->Height > MTK_ISP_MAX_SOURCE_HEIGHT)
        return MtkCaptureInvalid;
    if ((uint32_t)S->Layout > (uint32_t)MtkIspRaw16 || (uint32_t)S->Order > (uint32_t)MtkIspBayerBggr ||
        (uint32_t)S->Rotation > (uint32_t)MtkIspRotation180)
        return MtkCaptureInvalid;
    uint32_t Row = MtkIspRawRowBytes(S->Layout, S->Width);
    if (!Row || S->Stride < Row || (uint64_t)S->Stride * (S->Height - 1u) + Row > S->Bytes)
        return MtkCaptureInvalid;
    if (S->WhiteLevel > 1023u || S->WhiteLevel <= S->BlackLevel + 64u)
        return MtkCaptureInvalid;
    if (!S->FrameInterval || S->FrameInterval > 100000000u || !S->AwbGainR || !S->AwbGainB)
        return MtkCaptureInvalid;
    MTK_ISP_AE Ae;
    if (MtkIspAeInitialize(&Ae, &S->Ae, (uint32_t)S->WhiteLevel - S->BlackLevel,
            S->InitialLines, S->InitialGain) != MtkIspOk)
        return MtkCaptureInvalid;
    return MtkCaptureOk;
}

/* Largest centred region of the raw frame with aspect AspectW:AspectH. */
static MTK_CAPTURE_SIZE AspectCrop(const MTK_CAPTURE_SENSOR *S, uint32_t AspectW, uint32_t AspectH, int Wide)
{
    uint32_t Width = S->Width;
    uint32_t Height = (uint32_t)((uint64_t)S->Width * AspectH / AspectW);
    if (Height > S->Height) {
        Height = S->Height;
        Width = (uint32_t)((uint64_t)S->Height * AspectW / AspectH);
    }
    MTK_CAPTURE_SIZE C;
    C.CropWidth = Even(Width);
    C.CropHeight = Even(Height);
    C.CropX = Even((S->Width - C.CropWidth) / 2u);
    C.CropY = Even((S->Height - C.CropHeight) / 2u);
    C.Width = C.CropWidth;
    C.Height = C.CropHeight;
    C.Wide = Wide ? 1u : 0u;
    return C;
}

static void AddSize(MTK_CAPTURE_SIZE *Sizes, uint32_t Capacity, uint32_t *Count,
    const MTK_CAPTURE_SIZE *Crop, uint32_t Width, uint32_t Height, int Rotated)
{
    uint32_t RenderWidth = Rotated ? Height : Width;
    uint32_t RenderHeight = Rotated ? Width : Height;
    if (!Width || !Height || RenderWidth > Crop->CropWidth || RenderHeight > Crop->CropHeight) return;
    for (uint32_t I = 0; I < *Count; ++I)
        if (Sizes[I].Width == Width && Sizes[I].Height == Height) return;
    if (*Count >= Capacity) return;
    MTK_CAPTURE_SIZE *Size = &Sizes[(*Count)++];
    *Size = *Crop;
    Size->Width = Width;
    Size->Height = Height;
}

uint32_t MtkCaptureSizes(const MTK_CAPTURE_SENSOR *Sensor, MTK_CAPTURE_SIZE *Sizes, uint32_t Capacity)
{
    if (!Sizes || MtkCaptureSensorCheck(Sensor) != MtkCaptureOk) return 0;
    const int Rotated = MtkIspRotationSwapsAxes(Sensor->Rotation);
    const uint32_t StandardWidth = Rotated ? 3u : 4u;
    const uint32_t StandardHeight = Rotated ? 4u : 3u;
    const uint32_t WideWidth = Rotated ? 9u : 16u;
    const uint32_t WideHeight = Rotated ? 16u : 9u;
    MTK_CAPTURE_SIZE Standard = AspectCrop(Sensor, StandardWidth, StandardHeight, 0);
    MTK_CAPTURE_SIZE Wide = AspectCrop(Sensor, WideWidth, WideHeight, 1);
    /* The widest exact standard aspect crop with an 8-pixel width alignment.
     * Each axis is a whole number of aspect units, so this is read 1:1. */
    uint32_t Units = Standard.CropWidth / StandardWidth;
    if (Standard.CropHeight / StandardHeight < Units) Units = Standard.CropHeight / StandardHeight;
    Units &= Rotated ? ~7u : ~1u;
    MTK_CAPTURE_SIZE Full = Standard;
    Full.CropWidth = Units * StandardWidth;
    Full.CropHeight = Units * StandardHeight;
    Full.Width = Rotated ? Full.CropHeight : Full.CropWidth;
    Full.Height = Rotated ? Full.CropWidth : Full.CropHeight;
    Full.CropX = Even((Sensor->Width - Full.CropWidth) / 2u);
    Full.CropY = Even((Sensor->Height - Full.CropHeight) / 2u);
    uint32_t Count = 0;
    AddSize(Sizes, Capacity, &Count, &Full, Full.Width, Full.Height, Rotated);

    static const struct { uint32_t Width, Height, Wide; } Output[] = {
        {1920u, 1080u, 1u}, {1280u, 960u, 0u}, {1280u, 720u, 1u},
        {640u, 480u, 0u}, {640u, 360u, 1u}
    };
    for (uint32_t I = 0; I < sizeof(Output) / sizeof(*Output); ++I)
        AddSize(Sizes, Capacity, &Count, Output[I].Wide ? &Wide : &Standard,
                Output[I].Width, Output[I].Height, Rotated);
    if (Rotated && Wide.CropHeight < 1280u) {
        /* Publish the largest native widescreen mode when the binned sensor
         * cannot supply the standard 720p format without upscaling. */
        Units = Even(Wide.CropWidth / WideWidth);
        if (Even(Wide.CropHeight / WideHeight) < Units) Units = Even(Wide.CropHeight / WideHeight);
        MTK_CAPTURE_SIZE NativeWide = Wide;
        NativeWide.CropWidth = Units * WideWidth;
        NativeWide.CropHeight = Units * WideHeight;
        NativeWide.Width = Rotated ? NativeWide.CropHeight : NativeWide.CropWidth;
        NativeWide.Height = Rotated ? NativeWide.CropWidth : NativeWide.CropHeight;
        NativeWide.CropX = Even((Sensor->Width - NativeWide.CropWidth) / 2u);
        NativeWide.CropY = Even((Sensor->Height - NativeWide.CropHeight) / 2u);
        AddSize(Sizes, Capacity, &Count, &NativeWide, NativeWide.Width, NativeWide.Height, Rotated);
    }
    return Count;
}

MTK_CAPTURE_STATUS MtkCaptureLayout(MTK_ISP_PIXEL_FORMAT Format, uint32_t Width, uint32_t Height,
    uint32_t StrideWidth, MTK_CAPTURE_LAYOUT *Layout)
{
    if (!Layout || !Width || !Height || (Width | Height) & 1u ||
        Width > MTK_ISP_MAX_OUTPUT_WIDTH || Height > MTK_ISP_MAX_OUTPUT_HEIGHT ||
        (Format != MtkIspNv12 && Format != MtkIspYuy2))
        return MtkCaptureInvalid;
    if (!StrideWidth) StrideWidth = Width;
    if (StrideWidth < Width || StrideWidth > 4u * MTK_ISP_MAX_OUTPUT_WIDTH) return MtkCaptureInvalid;
    uint32_t Stride = Align4(Format == MtkIspNv12 ? StrideWidth : StrideWidth * 2u);
    uint64_t Bytes = (uint64_t)Stride * Height;
    MTK_CAPTURE_LAYOUT L;
    L.Format = Format;
    L.Width = Width;
    L.Height = Height;
    L.Stride = Stride;
    L.Plane1Offset = 0;
    if (Format == MtkIspNv12) {
        L.Plane1Offset = (uint32_t)Bytes;
        Bytes += (uint64_t)Stride * (Height / 2u);
    }
    if (Bytes > 0x7fffffffu) return MtkCaptureInvalid;
    L.Bytes = (uint32_t)Bytes;
    *Layout = L;
    return MtkCaptureOk;
}

uint32_t MtkCaptureImageBytes(MTK_ISP_PIXEL_FORMAT Format, uint32_t Width, uint32_t Height)
{
    MTK_CAPTURE_LAYOUT L;
    return MtkCaptureLayout(Format, Width, Height, 0, &L) == MtkCaptureOk ? L.Bytes : 0u;
}

int MtkCaptureIntervalValid(const MTK_CAPTURE_SENSOR *Sensor, uint64_t Interval)
{
    if (!Sensor || !Sensor->FrameInterval) return 0;
    uint64_t Nominal = Sensor->FrameInterval;
    return Interval + Nominal / 1000u >= Nominal && Interval <= Nominal * MTK_CAPTURE_SLOWEST_DIVIDER;
}

int64_t MtkCaptureQpcTo100ns(int64_t Qpc, int64_t Frequency)
{
    if (Frequency <= 0 || Qpc <= 0) return 0;
    uint64_t Q = (uint64_t)Qpc, F = (uint64_t)Frequency;
    return (int64_t)((Q / F) * 10000000u + (Q % F) * 10000000u / F);
}

int64_t MtkCaptureClockTime(int64_t ClockNow, int64_t Now, int64_t Time)
{
    int64_t Age = Now > Time ? Now - Time : 0;
    return ClockNow > Age ? ClockNow - Age : 0;
}

void MtkCapturePacerReset(MTK_CAPTURE_PACER *Pacer, uint64_t Interval)
{
    if (!Pacer) return;
    Pacer->Interval = Interval;
    Pacer->Next = 0;
    Pacer->Primed = 0;
}

int MtkCapturePacerTake(MTK_CAPTURE_PACER *Pacer, int64_t Time, uint64_t SourceInterval)
{
    if (!Pacer) return 0;
    /* At the sensor rate every frame goes out. */
    if (Pacer->Interval <= SourceInterval + SourceInterval / 64u) return 1;
    int64_t Interval = (int64_t)Pacer->Interval;
    if (Pacer->Primed && Time + (int64_t)(SourceInterval / 2u) < Pacer->Next) return 0;
    /* First frame, or a gap of more than one output interval: restart the
     * schedule from this frame rather than bursting to catch up. */
    if (!Pacer->Primed || Time >= Pacer->Next + Interval) Pacer->Next = Time + Interval;
    else Pacer->Next += Interval;
    Pacer->Primed = 1;
    return 1;
}

static MTK_ISP_COLOUR Colour(const MTK_CAPTURE_ENGINE *E)
{
    MTK_ISP_COLOUR C;
    C.GainR = E->Awb.GainR;
    C.GainG = 256u;
    C.GainB = E->Awb.GainB;
    memcpy(C.Ccm, E->Sensor.Ccm, sizeof(C.Ccm));
    C.DigitalGain = 256u;
    return C;
}

MTK_CAPTURE_STATUS MtkCaptureInitialize(MTK_CAPTURE_ENGINE *Engine, const MTK_CAPTURE_SENSOR *Sensor,
    const MTK_CAPTURE_OPS *Ops, void *Context)
{
    if (!Engine || !Ops || !Ops->Open || !Ops->Start || !Ops->Acquire || !Ops->Release ||
        !Ops->SetExposure || !Ops->SetFlash || !Ops->Stop || !Ops->Close || !Ops->GetBuffer ||
        !Ops->Complete)
        return MtkCaptureInvalid;
    MTK_CAPTURE_STATUS Status = MtkCaptureSensorCheck(Sensor);
    if (Status != MtkCaptureOk) return Status;
    memset(Engine, 0, sizeof(*Engine));
    Engine->Sensor = *Sensor;
    Engine->Ops = Ops;
    Engine->Context = Context;
    Engine->SizeCount = MtkCaptureSizes(Sensor, Engine->Sizes, MTK_CAPTURE_MAX_SIZES);
    if (!Engine->SizeCount) return MtkCaptureInvalid;
    if (MtkIspAeInitialize(&Engine->Ae, &Sensor->Ae, (uint32_t)Sensor->WhiteLevel - Sensor->BlackLevel,
            Sensor->InitialLines, Sensor->InitialGain) != MtkIspOk)
        return MtkCaptureInvalid;
    MtkIspAwbInitialize(&Engine->Awb, Sensor->AwbGainR, Sensor->AwbGainB);
    /* Statistics read the whole raw frame; the plan's output is unused. */
    MTK_ISP_GEOMETRY G;
    memset(&G, 0, sizeof(G));
    G.CropWidth = Sensor->Width;
    G.CropHeight = Sensor->Height;
    G.OutputWidth = Even(Sensor->Width / 2u);
    G.OutputHeight = Even(Sensor->Height / 2u);
    G.Format = MtkIspNv12;
    G.BlackLevel = Sensor->BlackLevel;
    G.WhiteLevel = Sensor->WhiteLevel;
    MTK_ISP_COLOUR C = Colour(Engine);
    if (MtkIspPlan(&Engine->StatsPlan, &G, &C, Sensor->Width, Sensor->Height) != MtkIspOk)
        return MtkCaptureInvalid;
    Engine->FlashMode = MtkCaptureFlashOff;
    return MtkCaptureOk;
}

static void ResetRawLumaDiagnostic(MTK_CAPTURE_ENGINE *Engine)
{
    Engine->RawLumaDiagnosticFramesSeen = 0;
    memset(&Engine->RawLumaDiagnostic, 0, sizeof(Engine->RawLumaDiagnostic));
    Engine->RawLumaDiagnostic.Magic = MTK_CAPTURE_RAW_LUMA_DIAG_MAGIC;
    Engine->RawLumaDiagnostic.Version = MTK_CAPTURE_RAW_LUMA_DIAG_VERSION;
    Engine->RawLumaDiagnostic.Size = (uint32_t)sizeof(Engine->RawLumaDiagnostic);
}

void MtkCaptureEnableRawLumaDiagnostic(MTK_CAPTURE_ENGINE *Engine, uint8_t Enable)
{
    if (!Engine) return;
    Engine->RawLumaDiagnosticEnabled = Enable && Engine->Sensor.SensorId == OV08D10_SENSOR_ID &&
        Engine->Ops && Engine->Ops->RawLumaDiagnostic;
    ResetRawLumaDiagnostic(Engine);
}

static MTK_ISP_ROTATION OutputRotation(const MTK_CAPTURE_ENGINE *Engine)
{
    static const MTK_ISP_ROTATION QuarterTurns[] = {
        MtkIspRotationNone, MtkIspRotationClockwise90,
        MtkIspRotation180, MtkIspRotationCounterClockwise90
    };
    int Mount = Engine->Sensor.Rotation == MtkIspRotationClockwise90 ? 1 :
        Engine->Sensor.Rotation == MtkIspRotation180 ? 2 :
        Engine->Sensor.Rotation == MtkIspRotationCounterClockwise90 ? 3 : 0;
    return QuarterTurns[(Mount + Engine->Roll / 90 + 4) % 4];
}

static MTK_CAPTURE_STATUS PlanOutput(MTK_CAPTURE_ENGINE *Engine, MTK_CAPTURE_PIN *P,
    const MTK_CAPTURE_SIZE *Size, const MTK_CAPTURE_LAYOUT *Layout)
{
    MTK_ISP_GEOMETRY G = {0};
    G.CropX = Size->CropX;
    G.CropY = Size->CropY;
    G.CropWidth = Size->CropWidth;
    G.CropHeight = Size->CropHeight;
    G.OutputWidth = Layout->Width;
    G.OutputHeight = Layout->Height;
    G.Rotation = OutputRotation(Engine);
    G.Format = Layout->Format;
    G.Bt709 = Layout->Height >= 720u ? 1u : 0u;
    G.BlackLevel = Engine->Sensor.BlackLevel;
    G.WhiteLevel = Engine->Sensor.WhiteLevel;

    const int Swapped = MtkIspRotationSwapsAxes(G.Rotation);
    if (Swapped != MtkIspRotationSwapsAxes(Engine->Sensor.Rotation)) {
        /* A connected pin cannot change its negotiated dimensions on a
         * quarter turn. Select the centred sensor crop for the new aspect. */
        const uint32_t TargetW = Swapped ? Layout->Height : Layout->Width;
        const uint32_t TargetH = Swapped ? Layout->Width : Layout->Height;
        const MTK_CAPTURE_SIZE Crop = AspectCrop(&Engine->Sensor, TargetW, TargetH, Size->Wide);
        G.CropX = Crop.CropX;
        G.CropY = Crop.CropY;
        G.CropWidth = Crop.CropWidth;
        G.CropHeight = Crop.CropHeight;
    }
    MTK_ISP_COLOUR C = Colour(Engine);
    if (MtkIspPlan(&P->Plan, &G, &C, Engine->Sensor.Width, Engine->Sensor.Height) != MtkIspOk)
        return MtkCaptureInvalid;
    P->PlanGainR = C.GainR;
    P->PlanGainB = C.GainB;
    P->ColourValid = 1;
    return MtkCaptureOk;
}

MTK_CAPTURE_STATUS MtkCaptureSetFormat(MTK_CAPTURE_ENGINE *Engine, uint32_t Pin, MTK_ISP_PIXEL_FORMAT Format,
    uint32_t Width, uint32_t Height, uint32_t StrideWidth, uint64_t Interval)
{
    if (!Engine || Pin >= MTK_CAPTURE_PINS) return MtkCaptureInvalid;
    MTK_CAPTURE_PIN *P = &Engine->Pins[Pin];
    if (P->State != MtkCaptureStop) return MtkCaptureWrongState;
    uint32_t Index = 0;
    while (Index < Engine->SizeCount &&
           (Engine->Sizes[Index].Width != Width || Engine->Sizes[Index].Height != Height))
        ++Index;
    if (Index == Engine->SizeCount) return MtkCaptureInvalid;
    MTK_CAPTURE_LAYOUT Layout;
    if (MtkCaptureLayout(Format, Width, Height, StrideWidth, &Layout) != MtkCaptureOk) return MtkCaptureInvalid;
    if (!Interval) Interval = Engine->Sensor.FrameInterval;
    if (!MtkCaptureIntervalValid(&Engine->Sensor, Interval)) return MtkCaptureInvalid;
    P->Configured = 0;
    if (PlanOutput(Engine, P, &Engine->Sizes[Index], &Layout) != MtkCaptureOk) return MtkCaptureInvalid;
    P->SizeIndex = Index;
    P->Layout = Layout;
    P->Interval = Interval;
    P->Configured = 1;
    return MtkCaptureOk;
}

MTK_CAPTURE_STATUS MtkCaptureSetRoll(MTK_CAPTURE_ENGINE *Engine, int32_t Degrees)
{
    if (!Engine || Degrees < -180 || Degrees > 180 || Degrees % 90) return MtkCaptureInvalid;
    if (Engine->Roll == Degrees) return MtkCaptureOk;
    const int32_t Previous = Engine->Roll;
    Engine->Roll = Degrees;
    for (uint32_t I = 0; I < MTK_CAPTURE_PINS; ++I) {
        MTK_CAPTURE_PIN *P = &Engine->Pins[I];
        if (P->Configured && PlanOutput(Engine, P, &Engine->Sizes[P->SizeIndex], &P->Layout) != MtkCaptureOk) {
            Engine->Roll = Previous;
            for (uint32_t J = 0; J <= I; ++J) {
                MTK_CAPTURE_PIN *Restore = &Engine->Pins[J];
                if (Restore->Configured)
                    (void)PlanOutput(Engine, Restore, &Engine->Sizes[Restore->SizeIndex], &Restore->Layout);
            }
            return MtkCaptureInvalid;
        }
    }
    if (Engine->RawLumaDiagnosticEnabled) ResetRawLumaDiagnostic(Engine);
    return MtkCaptureOk;
}

int MtkCaptureActive(const MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return 0;
    for (uint32_t I = 0; I < MTK_CAPTURE_PINS; ++I)
        if (Engine->Pins[I].State != MtkCaptureStop) return 1;
    return 0;
}

static void SetExposure(MTK_CAPTURE_ENGINE *E, uint32_t Lines, uint32_t Gain)
{
    if (E->Ops->SetExposure(E->Context, Lines, Gain) != MtkCaptureOk) E->Counters.ExposureErrors++;
}

static uint32_t RecoveryFrames(const MTK_CAPTURE_ENGINE *E)
{
    uint32_t Settle = E->Ae.Limits.SettleFrames;
    return Settle > MTK_CAPTURE_FLASH_RISE_FRAMES ? Settle : MTK_CAPTURE_FLASH_RISE_FRAMES;
}

/* Put back the exposure and white balance from before the flash. The LED
 * itself is left to the caller (the hub turns it off on Stop). */
static void RestoreAfterFlash(MTK_CAPTURE_ENGINE *E, int Program)
{
    E->Ae.Lines = E->SavedLines;
    E->Ae.Gain = E->SavedGain;
    E->Ae.Wait = RecoveryFrames(E);
    E->Ae.Converged = 0;
    E->Awb.GainR = E->SavedAwbR;
    E->Awb.GainB = E->SavedAwbB;
    if (Program) SetExposure(E, E->SavedLines, E->SavedGain);
}

static void FinishFlash(MTK_CAPTURE_ENGINE *E)
{
    if (E->Ops->SetFlash(E->Context, E->Torch ? 1u : 0u, 0) != MtkCaptureOk) E->Counters.FlashErrors++;
    RestoreAfterFlash(E, 1);
}

static void CancelStill(MTK_CAPTURE_ENGINE *E)
{
    if (E->Still == MtkCaptureStillFlash) {
        if (E->Started) FinishFlash(E);
        else RestoreAfterFlash(E, 0);
    }
    E->Still = MtkCaptureStillIdle;
    E->StillNoFlash = 0;
    E->StillHold = 0;
}

static MTK_CAPTURE_STATUS EnsureStreaming(MTK_CAPTURE_ENGINE *E)
{
    if (E->Removed) return MtkCaptureNoDevice;
    if (E->Suspended) return MtkCaptureOk;
    if (!E->Open) {
        MTK_CAPTURE_STATUS Status = E->Ops->Open(E->Context);
        if (Status != MtkCaptureOk) return Status;
        E->Open = 1;
    }
    if (!E->Started) {
        MTK_CAPTURE_STATUS Status = E->Ops->Start(E->Context);
        if (Status != MtkCaptureOk) {
            if (Status != MtkCaptureNotReady) E->Counters.StartErrors++;
            return Status;
        }
        E->Started = 1;
        if (E->RawLumaDiagnosticEnabled) ResetRawLumaDiagnostic(E);
        /* Resume from the last exposure rather than the sensor default. */
        E->Ae.Wait = E->Ae.Limits.SettleFrames;
        E->Ae.Converged = 0;
        SetExposure(E, E->Ae.Lines, E->Ae.Gain);
        if (E->Torch && E->Ops->SetFlash(E->Context, 1, 0) != MtkCaptureOk) E->Counters.FlashErrors++;
    }
    return MtkCaptureOk;
}

static MTK_CAPTURE_STATUS RequestStreaming(MTK_CAPTURE_ENGINE *E)
{
    MTK_CAPTURE_STATUS Status = EnsureStreaming(E);
    /* The hub signals its open clients when it enters D0. */
    E->StartDeferred = E->Open && Status == MtkCaptureNotReady;
    return Status;
}

static void StopStreaming(MTK_CAPTURE_ENGINE *E)
{
    E->StartDeferred = 0;
    /* Stop turns the LED off; only the exposure needs restoring. */
    if (E->Still == MtkCaptureStillFlash) RestoreAfterFlash(E, 0);
    E->Still = MtkCaptureStillIdle;
    E->StillNoFlash = 0;
    E->StillHold = 0;
    if (E->Started) {
        E->Ops->Stop(E->Context);
        E->Started = 0;
    }
}

MTK_CAPTURE_STATUS MtkCaptureSetState(MTK_CAPTURE_ENGINE *Engine, uint32_t Pin, MTK_CAPTURE_PIN_STATE State)
{
    if (!Engine || Pin >= MTK_CAPTURE_PINS || (uint32_t)State > (uint32_t)MtkCaptureRun)
        return MtkCaptureInvalid;
    MTK_CAPTURE_PIN *P = &Engine->Pins[Pin];
    MTK_CAPTURE_PIN_STATE Old = P->State;
    if (State == Old) return MtkCaptureOk;
    if (State != MtkCaptureStop && !P->Configured) return MtkCaptureWrongState;
    if (Old == MtkCaptureStop) {
        MTK_CAPTURE_STATUS Status = RequestStreaming(Engine);
        if (Status != MtkCaptureOk && !Engine->StartDeferred) return Status;
    }
    P->State = State;
    if (State == MtkCaptureRun) {
        MtkCapturePacerReset(&P->Pacer, P->Interval);
        P->Delivered = 0;
        P->Dropped = 0;
    }
    if (Old == MtkCaptureRun && Pin == MTK_CAPTURE_PIN_STILL) CancelStill(Engine);
    if (State == MtkCaptureStop && !MtkCaptureActive(Engine)) StopStreaming(Engine);
    return MtkCaptureOk;
}

void MtkCaptureRelease(MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return;
    for (uint32_t I = 0; I < MTK_CAPTURE_PINS; ++I) Engine->Pins[I].State = MtkCaptureStop;
    StopStreaming(Engine);
    if (Engine->Open) {
        Engine->Ops->Close(Engine->Context);
        Engine->Open = 0;
    }
    Engine->FlashMode = MtkCaptureFlashOff;
    Engine->Torch = 0;
}

void MtkCaptureDetach(MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return;
    StopStreaming(Engine);
    if (Engine->Open) {
        Engine->Ops->Close(Engine->Context);
        Engine->Open = 0;
    }
    Engine->Removed = 1;
}

void MtkCaptureAttach(MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return;
    Engine->Removed = 0;
    if (MtkCaptureActive(Engine)) (void)RequestStreaming(Engine);
}

void MtkCaptureSuspend(MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return;
    StopStreaming(Engine);
    Engine->Suspended = 1;
}

void MtkCaptureResume(MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return;
    Engine->Suspended = 0;
    if (MtkCaptureActive(Engine) && !Engine->Removed) (void)RequestStreaming(Engine);
}

int MtkCaptureDark(const MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return 0;
    const MTK_ISP_AE_LIMITS *L = &Engine->Ae.Limits;
    uint64_t Gain = MTK_CAPTURE_AUTO_FLASH_GAIN < L->MaxGain ? MTK_CAPTURE_AUTO_FLASH_GAIN : L->MaxGain;
    return (uint64_t)Engine->Ae.Lines * Engine->Ae.Gain >= (uint64_t)L->MaxLines * Gain;
}

MTK_CAPTURE_STATUS MtkCaptureTrigger(MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return MtkCaptureInvalid;
    if (!Engine->Pins[MTK_CAPTURE_PIN_STILL].Configured) return MtkCaptureWrongState;
    if (Engine->Still == MtkCaptureStillIdle) {
        Engine->Still = MtkCaptureStillWaiting;
        Engine->StillNoFlash = 0;
        Engine->StillHold = 0;
    }
    return MtkCaptureOk;
}

MTK_CAPTURE_STATUS MtkCaptureSetFlashMode(MTK_CAPTURE_ENGINE *Engine, MTK_CAPTURE_FLASH_MODE Mode)
{
    if (!Engine || (uint32_t)Mode > (uint32_t)MtkCaptureFlashAuto) return MtkCaptureInvalid;
    if (Mode != MtkCaptureFlashOff && !Engine->Sensor.HasFlash) return MtkCaptureUnsupported;
    Engine->FlashMode = Mode;
    return MtkCaptureOk;
}

MTK_CAPTURE_STATUS MtkCaptureSetTorch(MTK_CAPTURE_ENGINE *Engine, uint8_t On)
{
    if (!Engine) return MtkCaptureInvalid;
    if (!Engine->Sensor.HasFlash) return MtkCaptureUnsupported;
    On = On ? 1u : 0u;
    /* While a flash still is exposing, the torch state applies when it ends. */
    if (Engine->Started && Engine->Still != MtkCaptureStillFlash && On != Engine->Torch) {
        MTK_CAPTURE_STATUS Status = Engine->Ops->SetFlash(Engine->Context, On, 0);
        if (Status != MtkCaptureOk) return Status;
    }
    Engine->Torch = On;
    return MtkCaptureOk;
}

static int WantFlash(const MTK_CAPTURE_ENGINE *E)
{
    if (!E->Sensor.HasFlash || !E->Sensor.FlashMaxMs || E->Torch) return 0;
    return E->FlashMode == MtkCaptureFlashOn || (E->FlashMode == MtkCaptureFlashAuto && MtkCaptureDark(E));
}

/* Turn the LED on for a still. Frames are counted from the one being
 * processed: the next RISE frames may have rows exposed before the LED
 * lit; the last frame read out entirely inside the pulse is bounded by the
 * pulse length over the current frame time, less one frame of margin. */
static int ArmFlash(MTK_CAPTURE_ENGINE *E, const MTK_CAPTURE_FRAME *F)
{
    const MTK_ISP_AE_LIMITS *L = &E->Ae.Limits;
    uint64_t Stretch = ((uint64_t)E->Ae.Lines + L->MaxLines - 1u) / L->MaxLines;
    uint64_t FrameTime = (uint64_t)E->Sensor.FrameInterval * (Stretch ? Stretch : 1u);
    uint64_t Frames = (uint64_t)E->Sensor.FlashMaxMs * 10000u / FrameTime;
    if (Frames < MTK_CAPTURE_FLASH_RISE_FRAMES + 2u) return 0;
    if (E->Ops->SetFlash(E->Context, 1, E->Sensor.FlashMaxMs) != MtkCaptureOk) {
        E->Counters.FlashErrors++;
        return 0;
    }
    E->SavedLines = E->Ae.Lines;
    E->SavedGain = E->Ae.Gain;
    E->SavedAwbR = E->Awb.GainR;
    E->SavedAwbB = E->Awb.GainB;
    E->FlashFirst = F->Sequence + MTK_CAPTURE_FLASH_RISE_FRAMES + 1u;
    E->FlashLast = F->Sequence + Frames - 1u;
    /* Meter only fully lit frames, and only fresh results count. */
    E->Ae.Wait = MTK_CAPTURE_FLASH_RISE_FRAMES;
    E->Ae.Converged = 0;
    E->Still = MtkCaptureStillFlash;
    return 1;
}

typedef enum { StillNone = 0, StillPlain, StillLit } STILL_PICK;

static STILL_PICK StillStep(MTK_CAPTURE_ENGINE *E, const MTK_CAPTURE_FRAME *F)
{
    if (E->Still == MtkCaptureStillIdle || E->Pins[MTK_CAPTURE_PIN_STILL].State != MtkCaptureRun)
        return StillNone;
    if (E->Still == MtkCaptureStillWaiting) {
        if (E->StillHold) {
            E->StillHold--;
            return StillNone;
        }
        if (!E->StillNoFlash && WantFlash(E)) {
            if (ArmFlash(E, F)) return StillNone;
            E->StillNoFlash = 1;
        }
        return StillPlain;
    }
    if (F->Sequence < E->FlashFirst) return StillNone;
    if (F->Sequence > E->FlashLast) {
        /* The pulse ran out before a lit frame reached a buffer: give up on
         * the flash and take the next frame once exposure has recovered. */
        E->Counters.LateFlashStills++;
        FinishFlash(E);
        E->Still = MtkCaptureStillWaiting;
        E->StillNoFlash = 1;
        E->StillHold = (uint8_t)RecoveryFrames(E);
        return StillNone;
    }
    if (E->Ae.Converged || F->Sequence == E->FlashLast) return StillLit;
    return StillNone;
}

typedef struct {
    MTK_CAPTURE_BUFFER Buffer;
    MTK_CAPTURE_SAMPLE Sample;
    uint8_t Acquired;
    uint8_t Valid;
} VIDEO_RESULT;

static void RecordRawLumaDiagnostic(MTK_CAPTURE_ENGINE *E, const MTK_ISP_RAW_FRAME *Raw,
    const MTK_ISP_PLAN *Plan, const MTK_ISP_OUTPUT *Output, const MTK_CAPTURE_LAYOUT *Layout,
    const MTK_CAPTURE_FRAME *Frame)
{
    if (!E->RawLumaDiagnosticEnabled || E->RawLumaDiagnostic.Count >= MTK_CAPTURE_RAW_LUMA_DIAG_MAX_RECORDS)
        return;
    MTK_ISP_PERIODIC_COMPONENT RawComponent, LumaComponent;
    if (!MtkIspMeasureRawRowPeriodic(Raw, &Plan->Geometry, E->Sensor.BlackLevel, &RawComponent) ||
        !MtkIspMeasureOutputLumaPeriodic(Output, Layout->Width, Layout->Height,
                                         Plan->Geometry.Rotation, Layout->Format, &LumaComponent))
        return;

    MTK_CAPTURE_RAW_LUMA_DIAG_RECORD *R =
        &E->RawLumaDiagnostic.Record[E->RawLumaDiagnostic.Count++];
    memset(R, 0, sizeof(*R));
    R->Sequence = Frame->Sequence;
    R->Time = Frame->Time;
    R->SensorId = E->Sensor.SensorId;
    R->RawWidth = Raw->Width;
    R->RawHeight = Raw->Height;
    R->RawStride = Raw->Stride;
    R->RawLayout = (uint32_t)Raw->Layout;
    R->BayerOrder = (uint32_t)Raw->Order;
    R->BlackLevel = E->Sensor.BlackLevel;
    R->WhiteLevel = E->Sensor.WhiteLevel;
    R->ExposureLines = Frame->Lines;
    R->AnalogGain = Frame->Gain;
    R->FrameInterval = E->Sensor.FrameInterval;
    R->CropX = Plan->Geometry.CropX;
    R->CropY = Plan->Geometry.CropY;
    R->CropWidth = Plan->Geometry.CropWidth;
    R->CropHeight = Plan->Geometry.CropHeight;
    R->OutputWidth = Layout->Width;
    R->OutputHeight = Layout->Height;
    R->OutputStride = Layout->Stride;
    R->OutputFormat = (uint32_t)Layout->Format;
    R->OutputPlane1Offset = Layout->Plane1Offset;
    R->RawCosQ8 = RawComponent.CosQ8;
    R->RawSinQ8 = RawComponent.SinQ8;
    R->LumaCosQ8 = LumaComponent.CosQ8;
    R->LumaSinQ8 = LumaComponent.SinQ8;
    R->Raw10CosQ8 = RawComponent.Period10CosQ8;
    R->Raw10SinQ8 = RawComponent.Period10SinQ8;
    R->Luma10CosQ8 = LumaComponent.Period10CosQ8;
    R->Luma10SinQ8 = LumaComponent.Period10SinQ8;
    R->RawSamples = RawComponent.Samples;
    R->LumaSamples = LumaComponent.Samples;
    R->RowBiasApplied = Raw->Bias != NULL;
    if (E->RawLumaDiagnostic.Count >= MTK_CAPTURE_RAW_LUMA_DIAG_MIN_RECORDS)
        E->Ops->RawLumaDiagnostic(E->Context, &E->RawLumaDiagnostic);
}

/* AVStream publishes row padding too. Initialize only padding after the
 * visible payload has been rendered or copied. */
static void InitializePadding(const MTK_CAPTURE_LAYOUT *Layout, uint8_t *Data)
{
    if (Layout->Format == MtkIspNv12) {
        const uint32_t Padding = Layout->Stride - Layout->Width;
        if (!Padding) return;
        for (uint32_t Y = 0; Y < Layout->Height; ++Y)
            memset(Data + (size_t)Y * Layout->Stride + Layout->Width, 16, Padding);
        uint8_t *Chroma = Data + Layout->Plane1Offset;
        for (uint32_t Y = 0; Y < Layout->Height / 2u; ++Y)
            memset(Chroma + (size_t)Y * Layout->Stride + Layout->Width, 128, Padding);
        return;
    }

    const uint32_t RowBytes = Layout->Width * 2u;
    if (Layout->Stride <= RowBytes) return;
    for (uint32_t Y = 0; Y < Layout->Height; ++Y) {
        uint8_t *Row = Data + (size_t)Y * Layout->Stride;
        for (uint32_t X = RowBytes; X < Layout->Stride; X += 4u) {
            Row[X] = 16;
            Row[X + 1u] = 128;
            Row[X + 2u] = 16;
            Row[X + 3u] = 128;
        }
    }
}

/* Subtract ordered addresses instead of adding lengths, avoiding uintptr
 * overflow while checking the complete published payload spans. */
static int BuffersDisjoint(const MTK_CAPTURE_BUFFER *A, uint32_t ABytes,
    const MTK_CAPTURE_BUFFER *B, uint32_t BBytes)
{
    uintptr_t First = (uintptr_t)A->Data;
    uintptr_t Second = (uintptr_t)B->Data;
    if (!First || !Second) return 0;
    return First < Second ? Second - First >= ABytes : First - Second >= BBytes;
}

static MTK_CAPTURE_STATUS Deliver(MTK_CAPTURE_ENGINE *E, uint32_t Pin, const MTK_ISP_RAW_FRAME *Raw,
    const MTK_CAPTURE_FRAME *F, uint32_t Flags, VIDEO_RESULT *Video, int DiagnosticSample,
    int *DiagnosticRecorded)
{
    MTK_CAPTURE_PIN *P = &E->Pins[Pin];
    MTK_CAPTURE_BUFFER B;
    memset(&B, 0, sizeof(B));
    MTK_CAPTURE_STATUS Status = E->Ops->GetBuffer(E->Context, Pin, &B);
    if (Status != MtkCaptureOk) {
        if (Pin == MTK_CAPTURE_PIN_VIDEO) P->Dropped++;
        return Status;
    }

    MTK_CAPTURE_SAMPLE S;
    memset(&S, 0, sizeof(S));
    const MTK_CAPTURE_LAYOUT *L = &P->Layout;
    int PayloadValid = B.Data && B.Bytes >= L->Bytes;
    int ReuseVideo = 0, AliasVideo = 0, OverlapBlocked = 0;
    if (!PayloadValid) {
        E->Counters.ShortBuffers++;
    } else {
        const MTK_CAPTURE_PIN *V = &E->Pins[MTK_CAPTURE_PIN_VIDEO];
        int VideoUsable = Pin == MTK_CAPTURE_PIN_STILL && Video->Acquired && Video->Valid &&
            Video->Sample.Bytes == V->Layout.Bytes;
        int SamePicture = VideoUsable && P->SizeIndex == V->SizeIndex &&
            L->Format == V->Layout.Format && L->Width == V->Layout.Width &&
            L->Height == V->Layout.Height;
        if (VideoUsable && !BuffersDisjoint(&B, L->Bytes, &Video->Buffer, V->Layout.Bytes)) {
            int SameLayout = SamePicture && L->Stride == V->Layout.Stride &&
                L->Plane1Offset == V->Layout.Plane1Offset && L->Bytes == V->Layout.Bytes;
            if (B.Data == Video->Buffer.Data && SameLayout)
                AliasVideo = 1;
            else
                OverlapBlocked = 1;
        } else if (SamePicture) {
            ReuseVideo = 1;
        }

        if (OverlapBlocked) {
            /* The still clone aliases a valid, unpublished video payload. */
            PayloadValid = 0;
        } else if (AliasVideo) {
            /* The exact same complete layout already contains this frame. */
        } else if (ReuseVideo) {
            uint32_t Rows = L->Height + (L->Format == MtkIspNv12 ? L->Height / 2u : 0u);
            uint32_t RowBytes = L->Width * (L->Format == MtkIspNv12 ? 1u : 2u);
            for (uint32_t Y = 0; Y < Rows; ++Y)
                memcpy(B.Data + (size_t)Y * L->Stride,
                       Video->Buffer.Data + (size_t)Y * V->Layout.Stride, RowBytes);
            InitializePadding(L, B.Data);
        } else {
            if (!P->ColourValid || P->PlanGainR != E->Awb.GainR || P->PlanGainB != E->Awb.GainB) {
                MTK_ISP_COLOUR C = Colour(E);
                P->ColourValid = MtkIspSetColour(&P->Plan, &C) == MtkIspOk;
                P->PlanGainR = C.GainR;
                P->PlanGainB = C.GainB;
            }
            MTK_ISP_OUTPUT O;
            O.Plane0 = B.Data;
            O.Stride0 = L->Stride;
            O.Plane1 = L->Format == MtkIspNv12 ? B.Data + L->Plane1Offset : NULL;
            O.Stride1 = L->Format == MtkIspNv12 ? L->Stride : 0u;
            O.Bytes0 = L->Format == MtkIspNv12 ? L->Plane1Offset : L->Bytes;
            O.Bytes1 = L->Format == MtkIspNv12 ? L->Bytes - L->Plane1Offset : 0u;
            if (!P->ColourValid ||
                MtkIspConvert(&P->Plan, Raw, &O, 0, L->Height, &E->Scratch) != MtkIspOk) {
                E->Counters.ConvertErrors++;
                PayloadValid = 0;
            } else {
                InitializePadding(L, B.Data);
                if (DiagnosticSample && DiagnosticRecorded && !*DiagnosticRecorded) {
                    RecordRawLumaDiagnostic(E, Raw, &P->Plan, &O, L, F);
                    *DiagnosticRecorded = E->RawLumaDiagnostic.Count != 0 &&
                        E->RawLumaDiagnostic.Record[E->RawLumaDiagnostic.Count - 1u].Sequence == F->Sequence;
                }
            }
        }
    }

    if (PayloadValid) {
        P->Delivered++;
        S.Bytes = L->Bytes;
    } else {
        S.Bytes = 0;
        if (Pin == MTK_CAPTURE_PIN_VIDEO) P->Dropped++;
    }
    int64_t Start = F->Time - (int64_t)E->Sensor.FrameInterval;
    S.Time = Start > 0 ? Start : 0;
    S.Duration = P->Interval;
    S.PictureNumber = P->Delivered + P->Dropped;
    S.DropCount = P->Dropped;
    S.Flags = Flags;

    if (Pin == MTK_CAPTURE_PIN_VIDEO) {
        Video->Buffer = B;
        Video->Sample = S;
        Video->Acquired = 1;
        Video->Valid = (uint8_t)PayloadValid;
    } else {
        E->Ops->Complete(E->Context, Pin, &B, &S);
    }
    return PayloadValid ? MtkCaptureOk : MtkCaptureFailed;
}

void MtkCaptureProcess(MTK_CAPTURE_ENGINE *Engine)
{
    if (!Engine) return;
    MTK_CAPTURE_ENGINE *E = Engine;
    if (E->StartDeferred) (void)RequestStreaming(E);
    if (!E->Started) return;
    MTK_CAPTURE_FRAME F;
    memset(&F, 0, sizeof(F));
    MTK_CAPTURE_STATUS Status = E->Ops->Acquire(E->Context, &F);
    if (Status == MtkCaptureEmpty) return;
    if (Status != MtkCaptureOk) {
        E->Counters.AcquireErrors++;
        return;
    }
    E->Counters.Frames++;
    const MTK_CAPTURE_SENSOR *S = &E->Sensor;
    MTK_ISP_RAW_FRAME Raw;
    Raw.Data = F.Data;
    Raw.Bytes = F.Bytes;
    Raw.Width = S->Width;
    Raw.Height = S->Height;
    Raw.Stride = S->Stride;
    Raw.Layout = S->Layout;
    Raw.Order = S->Order;
    MTK_ISP_ROW_BIAS Bias;
    Raw.Bias = NULL;
    if (S->SensorId == OV08D10_SENSOR_ID && MtkIspMeasureRowBias(&Raw, S->BlackLevel, &Bias))
        Raw.Bias = &Bias;
    if (!F.Data || MtkIspStatistics(&E->StatsPlan, &Raw, MTK_CAPTURE_STATS_BUDGET, &E->Stats) != MtkIspOk) {
        E->Counters.BadFrames++;
        E->Ops->Release(E->Context, F.Index);
        return;
    }
    int DiagnosticSample = 0, DiagnosticRecorded = 0;
    if (E->RawLumaDiagnosticEnabled &&
        E->RawLumaDiagnostic.Count < MTK_CAPTURE_RAW_LUMA_DIAG_MAX_RECORDS) {
        E->RawLumaDiagnosticFramesSeen++;
        DiagnosticSample = (E->RawLumaDiagnosticFramesSeen % MTK_CAPTURE_RAW_LUMA_DIAG_FRAME_STEP) == 0;
    }
    MTK_CAPTURE_PIN *Video = &E->Pins[MTK_CAPTURE_PIN_VIDEO];
    if (Video->State == MtkCaptureRun) Video->Dropped += F.Dropped;

    MTK_ISP_AE_RESULT Ae;
    MtkIspAeUpdate(&E->Ae, &E->Stats, &Ae);
    if (Ae.Changed) SetExposure(E, Ae.Lines, Ae.Gain);
    MtkIspAwbUpdate(&E->Awb, &E->Stats);

    VIDEO_RESULT Result = {0};
    STILL_PICK Still = StillStep(E, &F);
    if (Video->State == MtkCaptureRun && MtkCapturePacerTake(&Video->Pacer, F.Time, S->FrameInterval))
        (void)Deliver(E, MTK_CAPTURE_PIN_VIDEO, &Raw, &F, 0, &Result, DiagnosticSample,
                      &DiagnosticRecorded);
    if (Still != StillNone &&
        Deliver(E, MTK_CAPTURE_PIN_STILL, &Raw, &F, Still == StillLit ? MTK_CAPTURE_SAMPLE_FLASH : 0u,
                &Result, DiagnosticSample, &DiagnosticRecorded) == MtkCaptureOk) {
        E->Counters.Stills++;
        if (Still == StillLit) {
            E->Counters.FlashStills++;
            FinishFlash(E);
        }
        E->Still = MtkCaptureStillIdle;
        E->StillNoFlash = 0;
        E->StillHold = 0;
    }
    if (Result.Acquired)
        E->Ops->Complete(E->Context, MTK_CAPTURE_PIN_VIDEO, &Result.Buffer, &Result.Sample);
    E->Ops->Release(E->Context, F.Index);
}
