/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraHubCore.h"

#include <stddef.h>

#define NONE MTK_HUB_NO_BUFFER

/* CAMSV2 sits behind one of the camera muxes 3..12 (0..2 feed the raw
 * pipes); which one the stock HAL uses is not visible in the kernel
 * sources, so Start tries them in this order, the mux of the third CAMSV
 * instance first. */
const uint8_t MtkCamHubCamMuxOrder[10] = {5, 3, 4, 6, 7, 8, 9, 10, 11, 12};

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

static const struct {
    unsigned ClockTg;
    MTK_HUB_LINE PowerDown, Reset, Avdd, Dvdd;
    uint8_t PowerDownAsserted;
} SlotConfig[MTK_SENSOR_SLOTS] = {
    [MTK_SENSOR_SLOT_REAR] = {3, MtkHubLineRearPdn, MtkHubLineRearRst, MtkHubLineAvdd, MtkHubLineDvdd, 0},
    [MTK_SENSOR_SLOT_FRONT] = {1, MtkHubLineFrontPdn, MtkHubLineFrontRst, MtkHubLineAvdd, MtkHubLineDvdd, 0},
    [MTK_SENSOR_SLOT_AUX_REAR] = {4, MtkHubLineAuxPdn, MtkHubLineAuxRst, MtkHubLineAuxAvdd, MtkHubLineAuxDvdd, 1}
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
    for (I = 0; I < H->BufferCount; I++) {
        if (H->Buffer[I].State != MtkHubBufferClient) H->Buffer[I].State = MtkHubBufferFree;
        H->Buffer[I].Bad = 0;
    }
    H->ArmedBuffer = H->ActiveBuffer = H->ReadyBuffer = NONE;
    H->Sequence = 0; H->Dropped = 0; H->PendValid = 0;
    H->Sofs = H->Dones = H->Errors = H->Overruns = H->Published = 0;
    H->Discarded = H->Resyncs = H->NoBuffer = H->ArmFailures = 0;
}

MTK_HUB_STATUS MtkCamHubInitialize(MTK_HUB *H, const MTK_HUB_IO *Io, unsigned SlotCount)
{
    unsigned S;
    if (!H || !Io || (SlotCount != MTK_SENSOR_SLOT_AUX_REAR && SlotCount != MTK_SENSOR_SLOTS) ||
        !Io->Transfer || !Io->SetLine || !Io->ClockPin || !Io->DelayUs || !Io->WaitFrame ||
        !Io->CacheClean || !Io->CacheInvalidate || !Io->Lock || !Io->Unlock) return MtkHubInvalid;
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
        B->State = MtkHubBufferFree; B->Bad = 0;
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
    *Stride = (D->Width * 10u / 8u + 15u) & ~15u;
    *Bytes = *Stride * D->Height;
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubBufferBytes(const MTK_HUB *H, unsigned Slot, uint32_t *Bytes)
{
    uint32_t Width, Height, Stride, Extent;
    MTK_HUB_STATUS Status = MtkCamHubMode(H, Slot, &Width, &Height, &Stride, Bytes);
    if (Status != MtkHubOk) return Status;

    /* With the base layout on a shifted IMGO block the FIFO value is
     * interpreted as a 256-byte stride and there are Stride + 1 rows of
     * Height bytes. That layout can exceed a small sensor's raw frame. */
    Extent = Stride * 256u + Height;
    if (*Bytes < Extent) *Bytes = Extent;
    return MtkHubOk;
}

unsigned MtkCamHubRoutes(unsigned Slot, unsigned Lanes, MTK_CAM_ROUTE *Routes, unsigned Max)
{
    static const uint8_t Order[MTK_SENSOR_SLOTS][3] = {{1, 0, 2}, {0, 1, 2}, {2, 1, 0}};
    unsigned N = 0, P, H;
    if (Slot >= MTK_SENSOR_SLOTS || (Lanes != 1 && Lanes != 2 && Lanes != 4)) return 0;
    /* Four lanes take a whole port (4D1C); one or two lanes the A half
     * (data lanes 0 and 1), then the B half. */
    for (P = 0; P < 3; P++)
        for (H = Lanes == 4 ? 0u : 1u; H <= (Lanes == 4 ? 0u : 2u); H++) {
            if (N >= Max) return N;
            Routes[N].Port = Order[Slot][P]; Routes[N].Half = (uint8_t)H;
            Routes[N].Lanes = (uint8_t)Lanes; Routes[N].PixelMode = 0;
            N++;
        }
    return N;
}

static uint32_t FrameUs(const MTK_SENSOR_DESC *D)
{
    uint64_t T = MtkSensorFrameInterval(D) / 10u;
    return T ? (uint32_t)(T > 1000000u ? 1000000u : T) : 33334u;
}

static void Describe(MTK_HUB *H, unsigned Slot, const MTK_CAM_ROUTE *R, uint8_t Mux, uint8_t Layout,
    MTK_CAM_STREAM *T)
{
    const MTK_SENSOR_DESC *D = H->Sensor[Slot].Desc; uint32_t W, Hh, Stride, Bytes, Mpix;
    MtkCamHubMode(H, Slot, &W, &Hh, &Stride, &Bytes);
    T->Route = *R;
    /* Two pixels per SENINF clock once a line arrives faster than three
     * quarters of the 208 MHz SENINF clock can take one at a time. */
    Mpix = R->Lanes * D->LaneMbps / 10u;
    T->Route.PixelMode = Mpix * 4u > (MTK_CAM_SENINF_HZ / 1000000u) * 3u ? 1u : 0u;
    T->Width = W; T->Height = Hh; T->Stride = Stride;
    T->LaneMbps = D->LaneMbps; T->DataType = D->CsiDataType;
    T->CamMux = Mux; T->Camsv = 0; T->ImgoLayout = Layout;
}

static MTK_HUB_STATUS FindRoute(MTK_HUB *H, unsigned Slot, uint8_t Mux, uint8_t Layout)
{
    MTK_CAM_ROUTE R[MTK_HUB_ROUTES_MAX + 1]; unsigned N = 0, I, J; MTK_CAM_STREAM T; MTK_CAM_STATUS S;
    const MTK_SENSOR_DESC *D = H->Sensor[Slot].Desc; uint32_t SignalUs = 3u * FrameUs(D) + 20000u;
    Mark(H, MtkHubStageRoute);
    if (H->RouteFound[Slot]) R[N++] = H->Route[Slot];
    N += MtkCamHubRoutes(Slot, D->Lanes, R + N, MTK_HUB_ROUTES_MAX);
    for (I = 0; I < N; I++) {
        for (J = 0; J < I; J++)
            if (R[J].Port == R[I].Port && R[J].Half == R[I].Half) break;
        if (J < I) continue;
        Describe(H, Slot, &R[I], Mux, Layout, &T);
        H->RouteTries++;
        S = MtkCamSocStartReceiver(&H->Soc, &T, SignalUs);
        if (S == MtkCamOk) {
            H->RouteFound[Slot] = 1; H->Route[Slot] = R[I]; H->Stream = T;
            return MtkHubOk;
        }
        if (MtkCamSocStop(&H->Soc) != MtkCamOk || S != MtkCamNoSignal) return Fail(H, MtkHubSocFailed);
    }
    H->RouteFound[Slot] = 0;
    return Fail(H, MtkHubNoSignal);
}

/* When a shifted IMGO block receives the base-layout writes, it skips
 * bytes Height..255 of the first 256-byte DMA row. A small sensor can
 * otherwise pass the first/last-line test with rows at the wrong pitch. */
static uint32_t ProbeGapEnd(const MTK_CAM_STREAM *T, uint32_t Row)
{
    if (T->ImgoLayout || T->Height >= 256u || T->Height >= Row) return T->Height;
    return Row < 256u ? Row : 256u;
}

static uint8_t GapSentinel(uint32_t Offset)
{
    return (uint8_t)(Offset * 73u + MTK_HUB_SENTINEL);
}

static int Written(const MTK_HUB *H, const uint8_t *Va)
{
    uint32_t Row = H->Stream.Width * 10u / 8u, L, I, Changed;
    uint32_t GapEnd = ProbeGapEnd(&H->Stream, Row);
    for (L = 0; L < 2; L++) {
        const uint8_t *P = Va + (L ? (uint64_t)H->Stream.Stride * (H->Stream.Height - 1u) : 0u);
        for (I = 0, Changed = 0; I < Row; I++) {
            uint8_t Sentinel = !L && I >= H->Stream.Height && I < GapEnd ? GapSentinel(I) : MTK_HUB_SENTINEL;
            Changed += P[I] != Sentinel;
        }
        if (Changed * 2u <= Row) return 0;
    }
    if (GapEnd > H->Stream.Height) {
        for (I = H->Stream.Height; I < GapEnd; I++)
            if (Va[I] != GapSentinel(I)) return 1;
        return 0;
    }
    return 1;
}

/* Runs the capture on the programmed receiver until a frame reaches memory.
 * *Seen tells whether CAMSV saw frames at all. Stops everything when no
 * good frame arrived. */
static MTK_HUB_STATUS TryCapture(MTK_HUB *H, unsigned Slot, int *Seen)
{
    uint32_t I, K, Index, Row = H->Stream.Width * 10u / 8u, WaitUs;
    uint32_t GapEnd = ProbeGapEnd(&H->Stream, Row);
    uint64_t Last = (uint64_t)H->Stream.Stride * (H->Stream.Height - 1u);
    uint8_t First = NONE; unsigned Try;
    Mark(H, MtkHubStageCapture);
    *Seen = 0;
    H->Io.Lock(H->Io.Context);
    ResetRing(H);
    for (I = 0; I < H->BufferCount; I++) {
        MTK_HUB_BUFFER *B = &H->Buffer[I];
        if (B->State != MtkHubBufferFree) continue;
        if (First == NONE) First = (uint8_t)I;
        for (K = 0; K < Row; K++) B->Va[K] = B->Va[Last + K] = MTK_HUB_SENTINEL;
        for (K = H->Stream.Height; K < GapEnd; K++) B->Va[K] = GapSentinel(K);
    }
    if (First != NONE) {
        H->Buffer[First].State = MtkHubBufferArmed; H->ArmedBuffer = First;
        H->RingSlot = (uint8_t)Slot;
        H->Streaming = 1;
    }
    H->Io.Unlock(H->Io.Context);
    if (First == NONE) return Fail(H, MtkHubBusy);
    for (I = 0; I < H->BufferCount; I++)
        if (H->Buffer[I].State != MtkHubBufferClient) H->Io.CacheClean(H->Io.Context, H->Buffer[I].Va, H->BufferBytes);
    if (MtkCamSocStartCapture(&H->Soc, H->Buffer[First].Physical) != MtkCamOk) {
        H->Io.Lock(H->Io.Context); H->Streaming = 0; H->Io.Unlock(H->Io.Context);
        if (MtkCamSocStop(&H->Soc) == MtkCamOk) {
            H->Io.Lock(H->Io.Context); ResetRing(H); H->Io.Unlock(H->Io.Context);
        }
        return Fail(H, MtkHubSocFailed);
    }
    Mark(H, MtkHubStageCalibrate);
    WaitUs = 3u * FrameUs(H->Sensor[Slot].Desc) + 20000u;
    for (Try = 0; Try < 3; Try++) {
        if (H->Io.WaitFrame(H->Io.Context, WaitUs)) break;
        if (MtkCamHubAcquire(H, Slot, &Index, NULL, NULL, NULL, NULL, NULL, NULL) != MtkHubOk)
            continue;
        K = (uint32_t)Written(H, H->Buffer[Index].Va);
        MtkCamHubRelease(H, Slot, Index);
        if (K) return MtkHubOk;
    }
    H->Io.Lock(H->Io.Context);
    *Seen = H->Sofs || H->Dones;
    H->Streaming = 0;
    H->Io.Unlock(H->Io.Context);
    if (MtkCamSocStop(&H->Soc) != MtkCamOk) return Fail(H, MtkHubSocFailed);
    H->Io.Lock(H->Io.Context); ResetRing(H); H->Io.Unlock(H->Io.Context);
    return MtkHubNoFrame;
}

/* The IMGO DMA register block sits at one of two offsets (XSIZE at +0xC as
 * in the isp6s raw pipe, or at +0x10 as in older CAMSV). Both candidates
 * keep the DMA inside the buffer whichever is real. Programmed at +0xC and
 * read at +0x10, the line pitch is the FIFO setting (0x100) and there are
 * Stride + 1 lines of Height bytes. Programmed at +0x10 and read at +0xC,
 * there are Width * 10 / 8 lines Height - 1 bytes apart, each at most a
 * line wide. The receiver is live on entry (FindRoute). */
static MTK_HUB_STATUS FindCapture(MTK_HUB *H, unsigned Slot)
{
    uint8_t Mux[11]; unsigned N = 0, I, J, L; int Seen, Live = 1; MTK_HUB_STATUS R; MTK_CAM_STREAM T;
    if (H->CaptureFound) Mux[N++] = H->CamMux;
    for (I = 0; I < 10; I++) Mux[N++] = MtkCamHubCamMuxOrder[I];
    for (I = 0; I < N; I++) {
        for (J = 0; J < I; J++) if (Mux[J] == Mux[I]) break;
        if (J < I) continue;
        for (L = 0; L < 2; L++) {
            uint8_t Layout = (uint8_t)(H->CaptureFound && Mux[I] == H->CamMux ? H->Layout ^ L : L);
            if (!Live || H->Stream.CamMux != Mux[I] || H->Stream.ImgoLayout != Layout) {
                if (Live && MtkCamSocStop(&H->Soc) != MtkCamOk) return Fail(H, MtkHubSocFailed);
                Live = 0;
                Describe(H, Slot, &H->Route[Slot], Mux[I], Layout, &T);
                Mark(H, MtkHubStageRoute);
                if (MtkCamSocStartReceiver(&H->Soc, &T, 3u * FrameUs(H->Sensor[Slot].Desc) + 20000u) != MtkCamOk) {
                    MtkCamSocStop(&H->Soc);
                    return Fail(H, MtkHubNoSignal);
                }
                H->Stream = T; Live = 1;
            }
            H->CaptureTries++;
            R = TryCapture(H, Slot, &Seen);
            if (R == MtkHubOk) { H->CaptureFound = 1; H->CamMux = Mux[I]; H->Layout = Layout; return MtkHubOk; }
            Live = 0;
            if (R != MtkHubNoFrame) return R;
            if (!Seen) break;
        }
    }
    return Fail(H, MtkHubNoFrame);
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
    if (MtkCamSocStop(&H->Soc) != MtkCamOk) {
        /* A failed start can already have armed a DMA buffer. Keep the
         * slot owned so Stop can finish before the ring is reused. */
        H->Active = (int)Slot;
        return;
    }
    MtkSensorClose(&H->Sensor[Slot]);
    ReleaseAuxPdn(H);
    MtkCamSocPowerOff(&H->Soc);
    H->Io.Lock(H->Io.Context); ResetRing(H); H->Io.Unlock(H->Io.Context);
}

MTK_HUB_STATUS MtkCamHubStart(MTK_HUB *H, unsigned Slot)
{
    uint32_t Bytes, I, Free = 0, Lines, Gain; MTK_HUB_STATUS R; MTK_SENSOR *S;
    if (!Ready(H) || Slot >= H->SlotCount) return MtkHubInvalid;
    if (H->Active >= 0) return MtkHubBusy;
    R = MtkCamHubBufferBytes(H, Slot, &Bytes);
    if (R != MtkHubOk) return R;
    if (H->BufferCount < MTK_HUB_BUFFERS_MIN || H->BufferBytes < Bytes) return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    for (I = 0; I < H->BufferCount; I++) Free += H->Buffer[I].State != MtkHubBufferClient;
    H->Io.Unlock(H->Io.Context);
    if (Free < 3) return MtkHubBusy;
    S = &H->Sensor[Slot];
    H->FailedSlot = (uint8_t)Slot; H->FailedStage = MtkHubStageNone; H->FailedStatus = MtkHubOk;

    Mark(H, MtkHubStageSocPower);
    if (MtkCamSocPowerOn(&H->Soc) != MtkCamOk) { MtkCamSocPowerOff(&H->Soc); return Fail(H, MtkHubSocFailed); }
    Mark(H, MtkHubStageSensorOpen);
    if (HoldOther(H, Slot)) { MtkCamSocPowerOff(&H->Soc); return Fail(H, MtkHubLineFailed); }
    if (MtkSensorOpen(S) != MtkSensorOk) { MtkCamSocPowerOff(&H->Soc); return Fail(H, MtkHubSensorFailed); }
    Mark(H, MtkHubStageExposure);
    MtkSensorInitialExposure(S->Desc, &Lines, &Gain);
    if (MtkSensorSetExposure(S, Lines, Gain) != MtkSensorOk) { R = MtkHubSensorFailed; goto Out; }
    H->CurLines = S->Lines; H->CurGain = S->Gain * 16u;
    Mark(H, MtkHubStageStreamOn);
    if (MtkSensorStream(S, 1) != MtkSensorOk) { R = MtkHubSensorFailed; goto Out; }
    R = FindRoute(H, Slot, H->CaptureFound ? H->CamMux : MtkCamHubCamMuxOrder[0], H->CaptureFound ? H->Layout : 0);
    if (R == MtkHubOk) R = FindCapture(H, Slot);
    if (R == MtkHubOk) {
        H->Active = (int)Slot;
        Mark(H, MtkHubStageStreaming);
        return MtkHubOk;
    }
Out:
    {
        uint8_t Stage = H->Stage;
        PowerDown(H, Slot);
        H->Stage = Stage;
    }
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
    if (MtkCamSocStop(&H->Soc) != MtkCamOk) return Fail(H, MtkHubSocFailed);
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
    /* Written during frame Sequence - 1. */
    H->PendFrom = H->Sequence + MTK_HUB_EXPOSURE_DELAY - 1u;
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
static void Retire(MTK_HUB *H, uint8_t B)
{
    H->Buffer[B].State = B == H->ArmedBuffer ? MtkHubBufferArmed : MtkHubBufferFree;
    H->Buffer[B].Bad = 0;
}
static void Discard(MTK_HUB *H, uint8_t B)
{
    Retire(H, B);
    H->Discarded++; H->Dropped++;
}

static void StartFrame(MTK_HUB *H)
{
    uint64_t F = H->Sequence++; uint8_t B = H->ArmedBuffer, N = NONE; uint32_t I;
    if (H->ActiveBuffer != NONE) {
        /* The previous frame's end was missed; the hardware moved on. */
        uint8_t Old = H->ActiveBuffer;
        H->ActiveBuffer = NONE;
        if (Old != B) Discard(H, Old); else { H->Discarded++; H->Dropped++; }
    }
    if (B == NONE) return;
    if (H->PendValid && F >= H->PendFrom) { H->CurLines = H->PendLines; H->CurGain = H->PendGain; H->PendValid = 0; }
    H->ActiveBuffer = B;
    H->Buffer[B].State = MtkHubBufferActive; H->Buffer[B].Bad = 0;
    H->Buffer[B].Sequence = F; H->Buffer[B].Lines = H->CurLines; H->Buffer[B].Gain = H->CurGain;
    for (I = 0; I < H->BufferCount; I++)
        if (H->Buffer[I].State == MtkHubBufferFree) { N = (uint8_t)I; break; }
    if (N == NONE) { H->NoBuffer++; return; }   /* the next frame overwrites this one */
    if (MtkCamSocArm(&H->Soc, H->Buffer[N].Physical) != MtkCamOk) { H->ArmFailures++; return; }
    H->Buffer[N].State = MtkHubBufferArmed;
    H->ArmedBuffer = N;
}

static int FinishFrame(MTK_HUB *H, int64_t Time)
{
    uint8_t B = H->ActiveBuffer;
    if (B == NONE) return 0;   /* end of a frame whose start was not seen */
    H->ActiveBuffer = NONE;
    /* A buffer still in the shadow register is overwritten by the next
     * frame: never published. */
    if (H->Buffer[B].Bad || B == H->ArmedBuffer) { Discard(H, B); return 0; }
    if (H->ReadyBuffer != NONE) { H->Buffer[H->ReadyBuffer].State = MtkHubBufferFree; H->Dropped++; }
    H->Buffer[B].State = MtkHubBufferReady;
    H->Buffer[B].Time = Time;
    H->ReadyBuffer = B;
    H->Published++;
    return 1;
}

int MtkCamHubEvent(MTK_HUB *H, uint32_t Flags, uint32_t Sofs, uint32_t Dones, int64_t Time)
{
    int Published = 0;
    if (!Ready(H)) return 0;
    /* Only the counts say how many starts and ends went by: the SOF and
     * DONE bits of Flags are never counted on their own. */
    H->Io.Lock(H->Io.Context);
    if (!H->Streaming) { H->Io.Unlock(H->Io.Context); return 0; }
    H->Sofs += Sofs; H->Dones += Dones;
    if (Flags & (MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_OVERRUN)) {
        if (Flags & MTK_CAM_IRQ_ERROR) H->Errors++;
        if (Flags & MTK_CAM_IRQ_OVERRUN) H->Overruns++;
        if (H->ActiveBuffer != NONE) H->Buffer[H->ActiveBuffer].Bad = 1;
    }
    if (Sofs > 1 || Dones > 1) {
        /* Several frames went by: which buffer holds which is unknown, so
         * nothing in flight is published. Every frame since the last
         * handled start went to the armed buffer. */
        H->Resyncs++;
        if (H->ActiveBuffer != NONE) { uint8_t Old = H->ActiveBuffer; H->ActiveBuffer = NONE; Retire(H, Old); }
        H->Discarded += Dones; H->Dropped += Dones;
        if (Sofs) { H->Sequence += Sofs - 1u; StartFrame(H); }
    } else if (H->ActiveBuffer != NONE) {
        if (Dones) Published = FinishFrame(H, Time);
        if (Sofs) StartFrame(H);
    } else {
        if (Sofs) StartFrame(H);
        if (Dones) Published = FinishFrame(H, Time);
    }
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
    if (Dropped) *Dropped = H->Dropped;
    if (Lines) *Lines = P->Lines;
    if (Gain) *Gain = P->Gain;
    H->Dropped = 0;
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
