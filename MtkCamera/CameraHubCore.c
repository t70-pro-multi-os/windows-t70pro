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

static int OwnsSlot(const MTK_HUB *H, unsigned Slot)
{
    return Slot < H->SlotCount && (H->SlotMask & (1u << Slot));
}

static int SharedSupply(MTK_HUB_LINE L)
{
    return L == MtkHubLineAvdd || L == MtkHubLineDvdd ||
           L == MtkHubLineDovdd || L == MtkHubLineAfvdd;
}

static int Line(MTK_HUB *H, MTK_HUB_LINE L, int High)
{
    /* The sequence controls this engine's vote. Leave the physical pin
     * alone whenever the other engine still needs the rail. */
    if ((!H->Peer || !SharedSupply(L) || !H->Peer->Lines[L]) &&
        H->Io.SetLine(H->Io.Context, L, High))
        return 1;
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
    case MtkSensorPinPdn:
        if (Slot == MTK_SENSOR_SLOT_AUX_REAR && H->Sensor[Slot].Step == MtkSensorStepPowerOff &&
            H->Peer && H->Peer->Lines[MtkHubLineDovdd])
            High = SlotConfig[Slot].PowerDownAsserted;
        return Line(H, SlotConfig[Slot].PowerDown, High);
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

/* Keep idle sensors in reset while their I/O rail is live. The peer's
 * active sensor owns its reset and power-down pins until it stops. */
static int HoldOther(MTK_HUB *H, unsigned Slot)
{
    for (unsigned Other = 0; Other < H->SlotCount; ++Other) {
        if (Other == Slot) continue;
        MTK_HUB *Owner = OwnsSlot(H, Other) ? H : H->Peer;
        if (!Owner || Owner->Active == (int)Other) continue;
        if (Owner->Sensor[Other].Powered || Owner->Sensor[Other].PowerDirty ||
            Line(Owner, SlotConfig[Other].Reset, 0) ||
            Line(Owner, SlotConfig[Other].PowerDown, SlotConfig[Other].PowerDownAsserted))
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
    H->RingPoisoned = H->HaveEventTime = 0;
    H->ArmReadPending = H->ArmReadSeen = 0;
    H->PendingBuffer = NONE;
    H->PendingDoneSeen = H->PendingCompleteSeen = 0;
    H->FbcOutstanding = H->LastRead = H->LastWrite = 0;
    H->ArmReadBefore = H->ArmReadAfter = 0;
    H->LastQueued = 0;
    H->PendingTime = H->LastEventTime = 0;
    H->MainFrame = (MTK_CAM_MAIN_FRAME){0};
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
    H->SlotMask = (uint8_t)((1u << SlotCount) - 1u);
    for (S = 0; S < SlotCount; S++) { H->SlotIo[S].Hub = H; H->SlotIo[S].Slot = S; }
    H->Active = -1;
    H->RingSlot = NONE;
    H->ArmedBuffer = H->ActiveBuffer = H->ReadyBuffer = NONE;
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubInitializeMain(MTK_HUB *H, MTK_CAM_MAIN_ENGINE Engine,
    const MTK_CAM_MAIN_IO *RawIo, const MTK_CAM_MAIN_POWER_IO *PowerIo)
{
    if (!Ready(H) || H->MainEnabled || H->Active >= 0 || H->BufferCount ||
        !RawIo || !RawIo->ArmInterrupt || !H->Io.Soc.Fence ||
        MtkCamMainInitialize(&H->Main, Engine, RawIo) != MtkCamOk ||
        MtkCamMainPowerInitialize(&H->MainPower, Engine, PowerIo) != MtkCamOk)
        return MtkHubInvalid;
    H->MainEnabled = 1;
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubLinkMain(MTK_HUB *A, MTK_HUB *B)
{
    if (!Ready(A) || !Ready(B) || A == B || !A->MainEnabled || !B->MainEnabled ||
        A->Main.Engine != MtkCamMainA || B->Main.Engine != MtkCamMainB ||
        A->Peer || B->Peer || A->SlotCount != B->SlotCount ||
        A->Active >= 0 || B->Active >= 0 || A->BufferCount || B->BufferCount ||
        A->MainPower.Owned || B->MainPower.Owned ||
        MtkCamSocLinkMain(&A->Soc, &B->Soc) != MtkCamOk)
        return MtkHubInvalid;
    A->Peer = B;
    B->Peer = A;
    B->SlotMask = 1u << MTK_SENSOR_SLOT_FRONT;
    A->SlotMask &= (uint8_t)~B->SlotMask;
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubClearBuffers(MTK_HUB *H)
{
    if (!Ready(H) || H->Active >= 0) return MtkHubInvalid;
    H->Io.Lock(H->Io.Context);
    if (H->Streaming || H->Soc.DmaMayWrite || H->MainDmaMayWrite) {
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
        H->Buffer[I].Iova = 0;
    }
    H->BufferCount = H->BufferBytes = 0;
    H->MainQueue = (MTK_CAM_MAIN_CQ){0};
    H->Io.Unlock(H->Io.Context);
    return MtkHubOk;
}

MTK_HUB_STATUS MtkCamHubSetBuffers(MTK_HUB *H, uint32_t Count, uint32_t BufferBytes,
    uint8_t *const *Va, const uint32_t *Physical)
{
    uint32_t I;
    if (!Ready(H) || H->MainEnabled || H->Active >= 0 || H->Soc.DmaMayWrite || MtkCamHubHeld(H))
        return MtkHubInvalid;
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

typedef struct {
    const void *Va;
    uint64_t Iova;
    uint32_t Bytes;
} DMA_RANGE;

static void QueueRanges(DMA_RANGE Range[2], const MTK_CAM_MAIN_CQ *Queue)
{
    Range[0] = (DMA_RANGE){Queue->Entries, Queue->QueueDma,
                          MTK_CAM_MAIN_CQ_ENTRIES * sizeof(*Queue->Entries)};
    Range[1] = (DMA_RANGE){Queue->Shadow, Queue->ShadowDma, MTK_CAM_MAIN_REGISTER_BYTES};
}

static int Overlap(uint64_t A, uint32_t ABytes, uint64_t B, uint32_t BBytes)
{
    return A <= B ? B - A < ABytes : A - B < BBytes;
}

static int DmaOverlap(const DMA_RANGE *A, const DMA_RANGE *B)
{
    return Overlap(A->Iova, A->Bytes, B->Iova, B->Bytes) ||
           Overlap((uintptr_t)A->Va, A->Bytes, (uintptr_t)B->Va, B->Bytes);
}

MTK_HUB_STATUS MtkCamHubSetMainBuffers(MTK_HUB *H, uint32_t Count, uint32_t BufferBytes,
    uint8_t *const *Va, const uint64_t *Iova, const MTK_CAM_MAIN_CQ *Queue)
{
    if (!Ready(H) || !H->MainEnabled || H->Active >= 0 || H->MainDmaMayWrite || MtkCamHubHeld(H) ||
        Count < MTK_HUB_BUFFERS_MIN || Count > MTK_HUB_BUFFERS_MAX ||
        !BufferBytes || !Va || !Iova || !Queue || Queue->Aperture != MTK_CAM_MAIN_APERTURE ||
        !Queue->Entries || !Queue->Shadow || Queue->Capacity < MTK_CAM_MAIN_CQ_ENTRIES ||
        Queue->ShadowBytes < MTK_CAM_MAIN_REGISTER_BYTES)
        return MtkHubInvalid;
    DMA_RANGE Ranges[2 + MTK_HUB_BUFFERS_MAX];
    DMA_RANGE PeerRanges[2 + MTK_HUB_BUFFERS_MAX];
    uint32_t PeerCount = 0;
    QueueRanges(Ranges, Queue);
    if (H->Peer && H->Peer->BufferCount) {
        QueueRanges(PeerRanges, &H->Peer->MainQueue);
        PeerCount = 2u + H->Peer->BufferCount;
        for (uint32_t I = 0; I < H->Peer->BufferCount; ++I)
            PeerRanges[I + 2u] = (DMA_RANGE){H->Peer->Buffer[I].Va, H->Peer->Buffer[I].Iova,
                                            H->Peer->BufferBytes};
    }
    for (uint32_t I = 0; I < Count; ++I) {
        if (((uintptr_t)Va[I] | Iova[I]) & (MTK_CAM_MAIN_FRAME_ALIGN - 1u)) return MtkHubInvalid;
        Ranges[I + 2u] = (DMA_RANGE){Va[I], Iova[I], BufferBytes};
    }
    for (uint32_t I = 0; I < Count + 2u; ++I) {
        const DMA_RANGE *R = &Ranges[I];
        if (!R->Va || R->Iova < MTK_CAM_MAIN_APERTURE ||
            R->Iova - MTK_CAM_MAIN_APERTURE > UINT32_MAX ||
            R->Bytes - 1u > UINT32_MAX - (R->Iova - MTK_CAM_MAIN_APERTURE))
            return MtkHubInvalid;
        for (uint32_t J = 0; J < I; ++J)
            if (DmaOverlap(R, &Ranges[J])) return MtkHubInvalid;
        for (uint32_t J = 0; J < PeerCount; ++J)
            if (DmaOverlap(R, &PeerRanges[J])) return MtkHubInvalid;
    }
    H->Io.Lock(H->Io.Context);
    for (uint32_t I = 0; I < MTK_HUB_BUFFERS_MAX; ++I)
        H->Buffer[I] = (MTK_HUB_BUFFER){.Va = I < Count ? Va[I] : NULL,
                                      .Iova = I < Count ? Iova[I] : 0};
    H->BufferCount = Count;
    H->BufferBytes = BufferBytes;
    H->MainQueue = *Queue;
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
        if (OwnsSlot(H, Slot) && RetireSensor(H, Slot)) return 1;
    return 0;
}

static int OwnsLine(const MTK_HUB *H, MTK_HUB_LINE LineId)
{
    if (!H->Peer || SharedSupply(LineId)) return 1;
    if (LineId == MtkHubLineFlash) return OwnsSlot(H, MTK_SENSOR_SLOT_REAR);
    for (unsigned Slot = 0; Slot < H->SlotCount; ++Slot) {
        if (!OwnsSlot(H, Slot)) continue;
        if (SlotConfig[Slot].PowerDown == LineId || SlotConfig[Slot].Reset == LineId ||
            SlotConfig[Slot].Avdd == LineId || SlotConfig[Slot].Dvdd == LineId)
            return 1;
    }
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
    for (L = 0; L < LineCount; L++) {
        MTK_HUB_LINE Id = (MTK_HUB_LINE)L;
        int High = Id == MtkHubLineAuxPdn && H->Peer && H->Peer->Lines[MtkHubLineDovdd];
        if (OwnsLine(H, Id) && Line(H, Id, High)) Failed = 1;
    }
    return Fail(H, Failed ? MtkHubLineFailed : MtkHubOk);
}

MTK_HUB_STATUS MtkCamHubProbe(MTK_HUB *H)
{
    MTK_HUB_STATUS Result = MtkHubNoSensor;
    if (!Ready(H) || H->Active >= 0) return MtkHubInvalid;
    Mark(H, MtkHubStageProbe);
    if (RetireSensors(H)) return Fail(H, MtkHubSensorFailed);
    H->RearFourPixels = 0;
    for (unsigned S = 0; S < MTK_SENSOR_SLOTS; S++) H->SkipLeader[S] = 0;
    for (unsigned S = 0; S < H->SlotCount; S++) {
        MTK_SENSOR_IO Io;
        MTK_SENSOR_STATUS Status;
        if (!OwnsSlot(H, S)) continue;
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
    if (!OwnsSlot(H, Slot) || !H->Present[Slot] || !(D = H->Sensor[Slot].Desc) || D->CsiDataType != MTK_SENSOR_CSI_RAW10)
        return MtkHubNoSensor;
    if (!D->Width || !D->Height || (D->Width * 10u) % 8u) return MtkHubInvalid;
    *Width = D->Width; *Height = D->Height;
    if (H->MainEnabled) {
        MTK_CAM_MAIN_LAYOUT Full;
        if (MtkCamMainRaw10Layout(*Width, *Height, &Full) != MtkCamOk) return MtkHubInvalid;
        *Stride = Full.Pitch;
        *Bytes = Full.FrameBytes;
        return MtkHubOk;
    }
    /* Keep the centered CAMSV window on whole 128-byte bursts for
     * these modes. 1536 RAW10 pixels occupy 1920 bytes, so the line
     * length and pitch agree on both slots. The largest rear portrait
     * crop uses 1176 columns; centering preserves it and the Bayer phase. */
    const int FrontPreview = Slot == MTK_SENSOR_SLOT_FRONT && D->Width == 1632u && D->Height == 1224u;
    const int RearPreview = Slot == MTK_SENSOR_SLOT_REAR && D->Id == OV13855_SENSOR_ID &&
                           D->Width == 2112u && D->Height == 1568u;
    if (FrontPreview || RearPreview) *Width = 1536u;
    *Stride = (*Width * 10u / 8u + 15u) & ~15u;
    if ((uint64_t)*Stride * D->Height > UINT32_MAX) return MtkHubInvalid;
    *Bytes = *Stride * D->Height;
    return MtkHubOk;
}

static int ReleaseAuxPdn(MTK_HUB *H)
{
    if (H->SlotCount != MTK_SENSOR_SLOTS || H->Lines[MtkHubLineDovdd] ||
        (H->Peer && H->Peer->Lines[MtkHubLineDovdd]))
        return 0;
    MTK_HUB *Aux = OwnsSlot(H, MTK_SENSOR_SLOT_AUX_REAR) ? H : H->Peer;
    return Aux && Aux->Lines[MtkHubLineAuxPdn] ? Line(Aux, MtkHubLineAuxPdn, 0) : 0;
}

static MTK_CAM_STATUS StopMain(MTK_HUB *H)
{
    if (!H->MainPower.Owned) return MtkCamOk;
    if (H->MainPower.Online) {
        if (MtkCamMainMaskInterrupts(&H->Main) != MtkCamOk) return MtkCamIoError;
        H->Main.Io.ArmInterrupt(H->Main.Io.Context, 0);
        H->Io.Soc.Fence(H->Io.Soc.Context);
        if (MtkCamMainReset(&H->Main) != MtkCamOk) return MtkCamIoError;
        H->MainDmaMayWrite = 0;
    }
    return MtkCamMainPowerOff(&H->MainPower, !H->MainDmaMayWrite);
}

static void PowerDown(MTK_HUB *H, unsigned Slot)
{
    H->Io.Lock(H->Io.Context); H->Streaming = 0; H->Io.Unlock(H->Io.Context);
    if (H->MainEnabled) (void)StopMain(H);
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
    H->Io.Lock(H->Io.Context);
    if (!H->MainDmaMayWrite && !H->Soc.DmaMayWrite) ResetRing(H);
    H->Io.Unlock(H->Io.Context);
}

static MTK_CAM_STATUS QueueMain(MTK_HUB *H, uint8_t Index)
{
    MTK_HUB_BUFFER *B = &H->Buffer[Index];
    const uint32_t ImageBytes = H->Stream.Stride * H->Stream.Height;
    const uint64_t Header = B->Iova + ImageBytes;
    B->State = MtkHubBufferArmed;
    B->Bad = 0;
    B->Sequence = H->Sequence + 1u;
    H->ArmedBuffer = Index;
    return MtkCamMainQueueImgo(&H->Main, &H->MainFrame, B->Iova, ImageBytes,
                              Header, H->BufferBytes - ImageBytes);
}

static MTK_HUB_STATUS StartMain(MTK_HUB *H, unsigned Slot, uint8_t Index)
{
    const MTK_CAM_STREAM *Stream = &H->Stream;
    MTK_CAM_MAIN_LAYOUT Layout;
    MTK_CAM_STATUS Status = MtkCamMainRaw10Layout(Stream->Width, Stream->Height, &Layout);
    if (Status != MtkCamOk || Layout.Pitch != Stream->Stride || Stream->GrabX)
        return MtkHubInvalid;
    Status = MtkCamMainPowerOn(&H->MainPower);
    if (Status == MtkCamOk) Status = MtkCamMainRouteDma(&H->MainPower);
    if (Status == MtkCamOk) Status = MtkCamMainReset(&H->Main);
    if (Status != MtkCamOk) return MtkHubSocFailed;

    /* From the CQ trigger onward a failed start requires a verified reset
     * before the owner can recycle any mapping in the ring or command queue. */
    H->MainDmaMayWrite = 1;
    const uint64_t Image = H->Buffer[Index].Iova;
    Status = MtkCamMainPrepareImgo(&H->Main, &Layout, Stream->TwoPixels,
        H->Sensor[Slot].Desc->Bayer, &H->MainQueue, Image, Layout.FrameBytes,
        Image + Layout.FrameBytes, H->BufferBytes - Layout.FrameBytes);
    if (Status != MtkCamOk) return MtkHubSocFailed;

    H->Io.Lock(H->Io.Context);
    Status = QueueMain(H, Index);
    if (Status == MtkCamOk) {
        H->RingSlot = (uint8_t)Slot;
        H->Streaming = 1;
    } else {
        H->Buffer[Index].State = MtkHubBufferQuarantined;
        H->RingPoisoned = 1;
    }
    H->Io.Unlock(H->Io.Context);
    if (Status != MtkCamOk) return MtkHubSocFailed;
    return MtkCamMainEnableImgo(&H->Main, &H->MainFrame) == MtkCamOk ? MtkHubOk : MtkHubSocFailed;
}

/* Prepare the first address while CAMSV IRQ/viewfinder are off, publish the
 * ownership record, then enable capture. This makes the first possible IRQ
 * observe a complete ring state. */
static MTK_HUB_STATUS StartCapture(MTK_HUB *H, unsigned Slot)
{
    MTK_HUB_BUFFER *B;
    MTK_CAM_DMA_SAMPLE Sample = {0};
    uint8_t I = 0;
    H->Io.Lock(H->Io.Context);
    ResetRing(H);
    H->Sequence = H->LastAcquired = 0; H->PendValid = 0;
    H->Sofs = H->Dones = H->Errors = H->Overruns = H->Published = 0;
    H->Discarded = H->Resyncs = H->NoBuffer = H->ArmFailures = 0;
    while (H->Buffer[I].State != MtkHubBufferFree) I++;   /* Start made sure of one */
    B = &H->Buffer[I];
    H->Io.Unlock(H->Io.Context);

    if (H->MainEnabled) return StartMain(H, Slot, I);

    if (MtkCamSocPrepareCapture(&H->Soc, B->Physical, &Sample) != MtkCamOk ||
        MtkCamFbcReadCount(Sample.Fbc) != 1u || MtkCamFbcWriteCount(Sample.Fbc) != 0u ||
        MtkCamFbcQueued(Sample.Fbc) > 1u) {
        H->Io.Lock(H->Io.Context);
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        H->RingPoisoned = 1;
        H->Io.Unlock(H->Io.Context);
        return MtkHubSocFailed;
    }

    H->Io.Lock(H->Io.Context);
    B->State = MtkHubBufferArmed; B->Bad = 0; B->Sequence = 1;
    H->ArmedBuffer = I;
    H->ArmReadPending = 0; H->ArmReadSeen = 1;
    H->ArmReadBefore = 0; H->ArmReadAfter = 1;
    H->FbcOutstanding = 1;
    H->LastRead = MtkCamFbcReadCount(Sample.Fbc);
    H->LastWrite = MtkCamFbcWriteCount(Sample.Fbc);
    H->LastQueued = MtkCamFbcQueued(Sample.Fbc);
    H->PendingBuffer = NONE; H->PendingDoneSeen = H->PendingCompleteSeen = 0;
    H->HaveEventTime = 0;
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
    if (!OwnsSlot(H, Slot)) return MtkHubNoSensor;
    if (H->Active >= 0) return MtkHubBusy;
    /* A failed start or stop can leave the writer and CAM domain owned
     * with no active slot. Retire them before contacting the next sensor. */
    if ((H->Soc.PowerStarted || H->Soc.DmaMayWrite || (H->MainEnabled && H->MainPower.Owned)) &&
        MtkCamHubStop(H) != MtkHubOk)
        return MtkHubSocFailed;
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
    T.SkipLeader = !H->MainEnabled && H->SkipLeader[Slot];
    T.Route.Port = SlotConfig[Slot].Port; T.Route.Lanes = S->Desc->Lanes;
    T.LaneMbps = S->Desc->LaneMbps; T.DataType = S->Desc->CsiDataType;
    H->Stream = T; H->Route[Slot] = T.Route;
    H->FailedSlot = (uint8_t)Slot; H->FailedStage = MtkHubStageNone; H->FailedStatus = MtkHubOk;
    H->RouteFound[Slot] = H->CaptureFound = H->RegistersValid = 0;

    Mark(H, MtkHubStageSocPower);
    MTK_CAM_STATUS Power = H->MainEnabled ?
        MtkCamSocPowerOnMain(&H->Soc, 1u + (unsigned)H->Main.Engine) : MtkCamSocPowerOn(&H->Soc);
    if (Power != MtkCamOk) { MtkCamSocPowerOff(&H->Soc); return Fail(H, MtkHubSocFailed); }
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
         * bus width only on the existing IMGO timeout recovery. A
         * measured extra leader line keeps the bus and the output
         * geometry and shifts the grab start instead. */
        if (!H->MainEnabled && Ov13855 && R == MtkHubNoFrame &&
            (H->Soc.CaptureErrors & MTK_CAM_SV_IMGO_ERROR) && !H->Soc.ExtraInputLine)
            H->RearFourPixels = T.TwoPixels;
        /* The exact one-row skew retries through the existing fenced
         * restart with the second input line as the first grabbed line.
         * A failed shifted attempt restores row zero for the next open;
         * a working one stays until reprobe. */
        if (!H->MainEnabled && R == MtkHubNoFrame)
            H->SkipLeader[Slot] = T.SkipLeader ? 0 : H->Soc.ExtraInputLine;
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
    if (H->Active < 0) {
        if (!H->MainEnabled && !H->Soc.PowerStarted && !H->Soc.DmaMayWrite) return MtkHubOk;
        if (H->MainEnabled && StopMain(H) != MtkCamOk) return Fail(H, MtkHubSocFailed);
        if (MtkCamSocStop(&H->Soc) != MtkCamOk) {
            if (H->MainEnabled) return Fail(H, MtkHubSocFailed);
            R = MtkHubSocFailed;
        }
        if (RetireSensors(H) && R == MtkHubOk) R = MtkHubSensorFailed;
        if (ReleaseAuxPdn(H) && R == MtkHubOk) R = MtkHubLineFailed;
        if ((MtkCamSocPowerOff(&H->Soc) != MtkCamOk || H->Soc.DmaMayWrite) && R == MtkHubOk)
            R = MtkHubSocFailed;
        H->Io.Lock(H->Io.Context);
        if (!H->MainDmaMayWrite && !H->Soc.DmaMayWrite) ResetRing(H);
        H->Io.Unlock(H->Io.Context);
        return Fail(H, R);
    }
    Slot = (unsigned)H->Active;
    Mark(H, MtkHubStageStop);
    H->Io.Lock(H->Io.Context); H->Streaming = 0; H->Io.Unlock(H->Io.Context);
    /* Retire the DMA writer before disabling its CSI input. */
    if (H->MainEnabled && StopMain(H) != MtkCamOk) R = MtkHubSocFailed;
    if (MtkCamSocStop(&H->Soc) != MtkCamOk) R = MtkHubSocFailed;
    if (MtkSensorClose(&H->Sensor[Slot]) != MtkSensorOk && R == MtkHubOk) R = MtkHubSensorFailed;
    if (ReleaseAuxPdn(H) && R == MtkHubOk) R = MtkHubLineFailed;
    if (H->Lines[MtkHubLineFlash] && Line(H, MtkHubLineFlash, 0) && R == MtkHubOk) R = MtkHubLineFailed;
    if (MtkCamSocPowerOff(&H->Soc) != MtkCamOk && R == MtkHubOk) R = MtkHubSocFailed;
    H->Io.Lock(H->Io.Context);
    if (!H->MainDmaMayWrite && !H->Soc.DmaMayWrite) ResetRing(H);
    H->Io.Unlock(H->Io.Context);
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
    if (H->Peer && !OwnsSlot(H, MTK_SENSOR_SLOT_REAR))
        return On ? MtkHubInvalid : MtkHubOk;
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
    if (H->PendingBuffer != NONE) {
        H->Buffer[H->PendingBuffer].State = MtkHubBufferQuarantined;
        H->Buffer[H->PendingBuffer].Bad = 1;
    }
    H->ActiveBuffer = H->ArmedBuffer = H->PendingBuffer = NONE;
    H->PendingDoneSeen = H->PendingCompleteSeen = 0;
    H->ArmReadPending = H->ArmReadSeen = 0;
}

static int Finish(MTK_HUB *H, uint8_t Index, int64_t Time)
{
    MTK_HUB_BUFFER *B = &H->Buffer[Index];
    if (B->Bad) {
        B->State = MtkHubBufferFree;
        H->Discarded++;
        return 0;
    }
    if (H->ReadyBuffer != NONE) H->Buffer[H->ReadyBuffer].State = MtkHubBufferFree;
    B->State = MtkHubBufferReady; B->Time = Time;
    H->ReadyBuffer = Index;
    H->Published++;
    return 1;
}

static void ActivateArmed(MTK_HUB *H, uint8_t Index)
{
    MTK_HUB_BUFFER *B = &H->Buffer[Index];
    if (H->PendValid && B->Sequence >= H->PendFrom) {
        H->CurLines = H->PendLines; H->CurGain = H->PendGain; H->PendValid = 0;
    }
    B->State = MtkHubBufferActive;
    B->Sequence = H->Sequence;
    B->Lines = H->CurLines; B->Gain = H->CurGain;
    H->ActiveBuffer = Index;
    H->ArmedBuffer = NONE;
    H->ArmReadPending = H->ArmReadSeen = 0;
}

int MtkCamHubProcessMainEvent(MTK_HUB *H, const MTK_CAM_MAIN_PROGRESS *Progress, int64_t Time)
{
    int Published = 0;
    if (!Ready(H) || !H->MainEnabled) return 0;
    H->Io.Lock(H->Io.Context);
    if (H->Streaming && !H->RingPoisoned) {
        const int HadSof = H->MainFrame.Sof;
        const int Sof = Progress && (Progress->Interrupt.Signal & MTK_CAM_MAIN_IRQ_SOF);
        if (Sof) { ++H->Sequence; ++H->Sofs; }
        if (!Progress || (H->HaveEventTime && Time < H->LastEventTime) ||
            MtkCamMainAdvanceFrame(&H->MainFrame, Progress) == MtkCamMainFrameFault) {
            ++H->Errors;
            PoisonRing(H);
        } else {
            H->HaveEventTime = 1;
            H->LastEventTime = Time;
            if (Sof && !HadSof && H->MainFrame.Sof && H->ArmedBuffer != NONE)
                ActivateArmed(H, H->ArmedBuffer);
            else if (Sof && H->ActiveBuffer == NONE)
                ++H->NoBuffer;
            if (H->MainFrame.State == MtkCamMainFrameComplete && H->ActiveBuffer != NONE) {
                uint8_t Done = H->ActiveBuffer;
                H->ActiveBuffer = NONE;
                ++H->Dones;
                Published = Finish(H, Done, Time);
            }
        }
    }
    H->Io.Unlock(H->Io.Context);
    return Published;
}

int MtkCamHubRefillMain(MTK_HUB *H)
{
    if (!Ready(H) || !H->MainEnabled) return 1;
    H->Io.Lock(H->Io.Context);
    if (H->Streaming && !H->RingPoisoned && H->MainFrame.State == MtkCamMainFrameComplete) {
        uint8_t I = 0;
        while (I < H->BufferCount && H->Buffer[I].State != MtkHubBufferFree) ++I;
        if (I < H->BufferCount && QueueMain(H, I) != MtkCamOk) {
            ++H->ArmFailures;
            PoisonRing(H);
        }
    }
    int Fault = H->RingPoisoned;
    H->Io.Unlock(H->Io.Context);
    return Fault;
}

static int PendingUpdate(MTK_HUB *H, uint8_t Index, int Done, int Complete, int64_t Time)
{
    if (H->PendingBuffer != NONE && H->PendingBuffer != Index) return -1;
    if (H->PendingBuffer == NONE) {
        H->PendingBuffer = Index;
        H->PendingDoneSeen = H->PendingCompleteSeen = 0;
        H->PendingTime = 0;
    }
    H->Buffer[Index].State = MtkHubBufferPending;
    if (Done && !H->PendingDoneSeen) H->PendingTime = Time;
    if (Done) H->PendingDoneSeen = 1;
    if (Complete) H->PendingCompleteSeen = 1;
    if (H->PendingDoneSeen && H->PendingCompleteSeen) {
        uint8_t Ready = H->PendingBuffer;
        int64_t DoneTime = H->PendingTime;
        H->PendingBuffer = NONE;
        H->PendingDoneSeen = H->PendingCompleteSeen = 0;
        H->PendingTime = 0;
        return Finish(H, Ready, DoneTime);
    }
    return 0;
}

static uint32_t OwnedOutstanding(const MTK_HUB *H, int ArmVisible)
{
    return (H->ActiveBuffer != NONE) +
        (H->PendingBuffer != NONE && !H->PendingCompleteSeen) +
        (H->ArmedBuffer != NONE && ArmVisible);
}

static int ProcessEventCore(MTK_HUB *H, const MTK_HUB_DMA_EVENT *Event,
    uint32_t SofCount, uint32_t DoneCount)
{
    const uint32_t KnownFlags = MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE | MTK_CAM_IRQ_ERROR |
        MTK_CAM_IRQ_OVERRUN | MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_PROGRESS_LOST;
    uint8_t Read, Write, ReadDelta, WriteDelta, OldActive, OldArmed, OldPending;
    uint8_t ArmVisible = 0, StartIndex = NONE, CompleteTarget = NONE, DoneTarget = NONE;
    uint8_t Target = NONE;
    uint32_t Queued, NewOutstanding, KnownOutstanding, PublishedBefore;
    int HasSof, HasDone, Fault, Published = 0, Expected;
    int Result;

    if (!Ready(H) || !Event) return 0;
    H->Io.Lock(H->Io.Context);
    PublishedBefore = H->Published;
    if (!H->Streaming) goto Out;
    H->Sofs += SofCount; H->Dones += DoneCount;
    H->Errors += (Event->Flags & MTK_CAM_IRQ_ERROR) != 0;
    H->Overruns += (Event->Flags & MTK_CAM_IRQ_OVERRUN) != 0;
    if (H->RingPoisoned) goto Out;

    HasSof = (Event->Flags & MTK_CAM_IRQ_SOF) != 0;
    HasDone = (Event->Flags & MTK_CAM_IRQ_DONE) != 0;
    Fault = (Event->Flags & (MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_OVERRUN)) != 0;
    if ((Event->Flags & ~KnownFlags) || (Event->Flags & MTK_CAM_IRQ_PROGRESS_LOST) ||
        Event->SampleValid != 1u ||
        (H->HaveEventTime && Event->Time < H->LastEventTime)) {
        PoisonRing(H);
        goto Out;
    }

    Read = MtkCamFbcReadCount(Event->Fbc);
    Write = MtkCamFbcWriteCount(Event->Fbc);
    Queued = MtkCamFbcQueued(Event->Fbc);
    ReadDelta = (uint8_t)(Read - H->LastRead);
    WriteDelta = (uint8_t)(Write - H->LastWrite);
    if (ReadDelta > 1u || WriteDelta > 1u) {
        PoisonRing(H);
        goto Out;
    }

    if (ReadDelta) {
        if (H->ArmedBuffer == NONE || !H->ArmReadPending || H->ArmReadSeen ||
            H->LastRead != H->ArmReadBefore || Read != H->ArmReadAfter) {
            PoisonRing(H);
            goto Out;
        }
        H->ArmReadPending = 0;
        H->ArmReadSeen = 1;
        ArmVisible = 1;
    } else if (H->ArmedBuffer != NONE) {
        if (H->ArmReadSeen) {
            if (Read != H->ArmReadAfter) { PoisonRing(H); goto Out; }
            ArmVisible = 1;
        } else if (H->ArmReadPending && Read == H->ArmReadBefore) {
            ArmVisible = 0;    /* this snapshot predates the RCNT strobe */
        } else {
            PoisonRing(H);
            goto Out;
        }
    } else if (H->ArmReadPending || H->ArmReadSeen) {
        PoisonRing(H);
        goto Out;
    }

    Expected = (int)H->FbcOutstanding + (int)ReadDelta - (int)WriteDelta;
    if (Expected < 0 || Expected > 2 ||
        (uint8_t)(Read - Write) != (uint8_t)Expected || Queued > (uint32_t)Expected) {
        PoisonRing(H);
        goto Out;
    }
    NewOutstanding = (uint32_t)Expected;

    OldActive = H->ActiveBuffer;
    OldArmed = H->ArmedBuffer;
    OldPending = H->PendingBuffer;

    if (WriteDelta) {
        if (OldPending != NONE && !H->PendingCompleteSeen)
            CompleteTarget = OldPending;
        else if (OldActive != NONE)
            CompleteTarget = OldActive;
        else if (OldArmed != NONE && ArmVisible)
            CompleteTarget = OldArmed;
        else {
            PoisonRing(H);
            goto Out;
        }
    }
    if (HasDone) {
        if (OldPending != NONE && !H->PendingDoneSeen)
            DoneTarget = OldPending;
        else if (OldActive != NONE)
            DoneTarget = OldActive;
        else if (HasSof && OldArmed != NONE && ArmVisible)
            DoneTarget = OldArmed;
    }

    if (HasSof && OldActive != NONE &&
        CompleteTarget != OldActive && DoneTarget != OldActive) {
        PoisonRing(H);
        goto Out;
    }
    if (HasSof && OldArmed != NONE && ArmVisible &&
        (OldActive == NONE || CompleteTarget == OldActive || DoneTarget == OldActive))
        StartIndex = OldArmed;

    if (Fault) {
        if (OldPending != NONE) H->Buffer[OldPending].Bad = 1;
        if (OldActive != NONE) H->Buffer[OldActive].Bad = 1;
        if (StartIndex != NONE) H->Buffer[StartIndex].Bad = 1;
    }

    if (HasSof) {
        H->Sequence++;
        if (OldActive != NONE &&
            (CompleteTarget == OldActive || DoneTarget == OldActive))
            H->ActiveBuffer = NONE;
        if (StartIndex != NONE)
            ActivateArmed(H, StartIndex);
        else if (H->ActiveBuffer == NONE)
            H->NoBuffer++;
    }

    if (OldPending != NONE) {
        Result = PendingUpdate(H, OldPending,
            DoneTarget == OldPending, CompleteTarget == OldPending, Event->Time);
        if (Result < 0) { PoisonRing(H); goto Out; }
        Published |= Result;
    }

    if (CompleteTarget != NONE && CompleteTarget != OldPending)
        Target = CompleteTarget;
    if (DoneTarget != NONE && DoneTarget != OldPending) {
        if (Target != NONE && Target != DoneTarget) { PoisonRing(H); goto Out; }
        Target = DoneTarget;
    }
    if (Target != NONE) {
        int Done = DoneTarget == Target;
        int Complete = CompleteTarget == Target;
        if (Fault) H->Buffer[Target].Bad = 1;
        if (Target == OldArmed && Target != StartIndex) H->Buffer[Target].Bad = 1;
        if (Target == StartIndex || (Target == OldActive && !HasSof)) H->ActiveBuffer = NONE;
        if (Target == OldArmed) {
            H->ArmedBuffer = NONE;
            H->ArmReadPending = H->ArmReadSeen = 0;
        }
        if (Target == OldArmed && Target != StartIndex && Complete) {
            /* WCNT proves retirement, but no processed SOF made this a known
             * active frame. Drop it safely instead of assigning metadata. */
            H->Buffer[Target].State = MtkHubBufferFree;
            H->Discarded++;
        } else {
            Result = PendingUpdate(H, Target, Done, Complete, Event->Time);
            if (Result < 0) { PoisonRing(H); goto Out; }
            Published |= Result;
        }
    }

    KnownOutstanding = OwnedOutstanding(H, ArmVisible);
    if (KnownOutstanding != NewOutstanding) {
        PoisonRing(H);
        goto Out;
    }

    H->FbcOutstanding = (uint8_t)NewOutstanding;
    H->LastRead = Read; H->LastWrite = Write; H->LastQueued = Queued;
    H->LastEventTime = Event->Time; H->HaveEventTime = 1;
Out:
    /* No ready buffer survives poison. Do not wake a client or count a
     * publication that a later invariant invalidated under this lock. */
    if (H->RingPoisoned) {
        H->Published = PublishedBefore;
        Published = 0;
    }
    H->Io.Unlock(H->Io.Context);
    return Published;
}

int MtkCamHubProcessEvent(MTK_HUB *H, const MTK_HUB_DMA_EVENT *Event)
{
    uint32_t Sofs, Dones;
    if (!Event || !H || H->MainEnabled) return 0;
    Sofs = (Event->Flags & MTK_CAM_IRQ_SOF) != 0;
    Dones = (Event->Flags & MTK_CAM_IRQ_DONE) != 0;
    return ProcessEventCore(H, Event, Sofs, Dones);
}

int MtkCamHubRefill(MTK_HUB *H)
{
    MTK_CAM_DMA_SAMPLE Before, After;
    uint8_t I = 0;
    MTK_HUB_BUFFER *B;
    uint32_t NewOutstanding;
    uint8_t ReadDelta, WriteDelta;
    if (!Ready(H)) return 1;
    H->Io.Lock(H->Io.Context);
    if (!H->Streaming) { H->Io.Unlock(H->Io.Context); return 0; }
    if (H->RingPoisoned) { H->Io.Unlock(H->Io.Context); return 1; }
    if (H->ArmedBuffer != NONE) { H->Io.Unlock(H->Io.Context); return 0; }

    /* Before the first clean frame retires, keep the one-address startup
     * transaction isolated. Later, one active plus one armed address sustains
     * the proven alternating DMA path. */
    if ((!H->Published && H->FbcOutstanding != 0u) || H->FbcOutstanding >= 2u) {
        H->Io.Unlock(H->Io.Context);
        return 0;
    }

    /* Refill only at a drained FIFO boundary. If any counter moved after the
     * last immutable snapshot, let its event be processed first. */
    if (MtkCamSocSampleProgress(&H->Soc, &Before) != MtkCamOk ||
        MtkCamFbcReadCount(Before.Fbc) != H->LastRead ||
        MtkCamFbcWriteCount(Before.Fbc) != H->LastWrite ||
        MtkCamFbcQueued(Before.Fbc) != H->LastQueued) {
        H->Io.Unlock(H->Io.Context);
        return 0;
    }
    while (I < H->BufferCount && H->Buffer[I].State != MtkHubBufferFree) I++;
    if (I == H->BufferCount) { H->Io.Unlock(H->Io.Context); return 0; }
    B = &H->Buffer[I];

    if (MtkCamSocArm(&H->Soc, B->Physical, &After) != MtkCamOk) {
        H->ArmFailures++;
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        PoisonRing(H);
        H->Io.Unlock(H->Io.Context);
        return 1;
    }
    ReadDelta = (uint8_t)(MtkCamFbcReadCount(After.Fbc) - MtkCamFbcReadCount(Before.Fbc));
    WriteDelta = (uint8_t)(MtkCamFbcWriteCount(After.Fbc) - MtkCamFbcWriteCount(Before.Fbc));
    if (WriteDelta > H->FbcOutstanding) {
        H->ArmFailures++;
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        PoisonRing(H);
        H->Io.Unlock(H->Io.Context);
        return 1;
    }
    NewOutstanding = (uint32_t)H->FbcOutstanding + ReadDelta - WriteDelta;
    if (ReadDelta != 1u || WriteDelta > 1u || NewOutstanding > 2u ||
        (uint8_t)(MtkCamFbcReadCount(After.Fbc) - MtkCamFbcWriteCount(After.Fbc)) != NewOutstanding ||
        MtkCamFbcQueued(After.Fbc) > NewOutstanding) {
        H->ArmFailures++;
        B->State = MtkHubBufferQuarantined; B->Bad = 1;
        PoisonRing(H);
        H->Io.Unlock(H->Io.Context);
        return 1;
    }

    B->State = MtkHubBufferArmed; B->Bad = 0;
    H->ArmedBuffer = I;
    H->ArmReadBefore = MtkCamFbcReadCount(Before.Fbc);
    H->ArmReadAfter = MtkCamFbcReadCount(After.Fbc);
    H->ArmReadPending = 1; H->ArmReadSeen = 0;
    B->Sequence = H->Sequence + 1u;
    H->Io.Unlock(H->Io.Context);
    return 0;
}

int MtkCamHubEvent(MTK_HUB *H, uint32_t Flags, uint32_t Sofs, uint32_t Dones, int64_t Time)
{
    MTK_HUB_DMA_EVENT Event = {0};
    MTK_CAM_DMA_SAMPLE Sample;
    int Published;
    if (!Ready(H)) return 0;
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
        MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_PROGRESS_LOST))) return 0;
    Event.Flags = Flags;
    Event.Time = Time;
    if (MtkCamSocQueue(&H->Soc, &Sample) == MtkCamOk) {
        Event.Fbc = Sample.Fbc;
        Event.SampleValid = 1;
    }
    Published = ProcessEventCore(H, &Event, Sofs, Dones);
    if (MtkCamHubRefill(H)) return 0;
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
