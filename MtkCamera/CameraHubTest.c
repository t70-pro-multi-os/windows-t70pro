/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the camera hub core: emulated sensors on their I2C buses and
 * the slot lines, and the SoC register model of CameraSocModel.h, whose
 * CAMSV frame engine here writes numbered frames with the geometry the
 * registers really hold. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "CameraHubCore.h"

static unsigned Checks;
#define CHECK(X) do { Checks++; if (!(X)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #X); exit(1); } } while (0)

#include "CameraSocModel.h"

#define BUFFERS 6u
#define BUFFER_BYTES 4141056u
#define PHYS0 0x80000000u
#define PHYS_STEP 0x00800000u

static struct {
    const MTK_SENSOR_DESC *Fitted[MTK_SENSOR_SLOTS]; uint8_t Address[MTK_SENSOR_SLOTS];
    uint8_t Regs[MTK_SENSOR_SLOTS][0x10000]; uint8_t Page[MTK_SENSOR_SLOTS];
    int Streaming[MTK_SENSOR_SLOTS];
    int TruePort[MTK_SENSOR_SLOTS];
    int Lines[MtkHubLines]; int ClockPin[MTK_SENSOR_SLOTS];
    unsigned FailTransferAt, Transfers, FailLineAt, LineCalls, FailClockPin, FailStreamOn;
    int LiveAtStreamOn;     /* the capture path ran when the sensor was switched on */
    uint64_t Frame;         /* frames started since the sensor was switched on */
    int64_t Now;            /* microseconds */
    unsigned FrameUs;
    unsigned EngineDisabled;
    unsigned Locked, Invalidates, Waits;
    uint32_t LastWaitUs;
    uint64_t DmaExtent;
    uint8_t Marks[64]; unsigned MarkCount;
} E;
static uint8_t *Mem[BUFFERS];
static MTK_HUB Hub;

static void LockFn(void *C) { (void)C; CHECK(!E.Locked); E.Locked = 1; }
static void MarkFn(void *C, unsigned Stage)
{
    (void)C; CHECK(!E.Locked); CHECK(Stage <= MtkHubStageFlash);
    if (E.MarkCount < sizeof(E.Marks)) E.Marks[E.MarkCount++] = (uint8_t)Stage;
}
static void UnlockFn(void *C) { (void)C; CHECK(E.Locked); E.Locked = 0; }

static int MclkOpen(unsigned Slot)
{
    /* CAMTG4 gate: TOPCKGEN 0x060 bit 23, parent bit 16. */
    if (Slot == MTK_SENSOR_SLOT_AUX_REAR) {
        uint32_t V = *L(MtkCamLeaseTopckgen, 0x060);
        return !(V & (1u << 23)) && ((V >> 16) & 7u) == 1u;
    }
    return Slot == 0 ? !(*L(MtkCamLeaseTopckgen, 0x060) & (1u << 15)) && ((*L(MtkCamLeaseTopckgen, 0x060) >> 8) & 7) == 1
                     : !(*L(MtkCamLeaseTopckgen, 0x050) & (1u << 31)) && ((*L(MtkCamLeaseTopckgen, 0x050) >> 24) & 7) == 1;
}
static int Powered(unsigned Slot)
{
    if (Slot == MTK_SENSOR_SLOT_AUX_REAR)
        return E.Lines[MtkHubLineDovdd] && E.Lines[MtkHubLineAuxAvdd] && E.Lines[MtkHubLineAuxDvdd] &&
            !E.Lines[MtkHubLineAuxPdn] && E.ClockPin[Slot] && MclkOpen(Slot);
    return E.Lines[MtkHubLineDovdd] && E.Lines[MtkHubLineAvdd] && E.Lines[MtkHubLineDvdd] &&
        E.Lines[Slot ? MtkHubLineFrontPdn : MtkHubLineRearPdn] && E.Lines[Slot ? MtkHubLineFrontRst : MtkHubLineRearRst] &&
        E.ClockPin[Slot] && MclkOpen(Slot);
}
static void UpdateLink(void)
{
    int S;
    M.SensorPort = -1;
    for (S = 0; S < (int)MTK_SENSOR_SLOTS; S++)
        if (E.Streaming[S] && Powered((unsigned)S)) {
            M.SensorPort = E.TruePort[S];
            M.SensorWc = E.Fitted[S]->Width * 10u / 8u;
        }
}
static void StreamOn(unsigned Slot)
{
    E.Streaming[Slot] = 1; E.Frame = 0;
    UpdateLink();
    E.LiveAtStreamOn = CamsvRuns();
}
static int LastWrite(const MTK_SENSOR_TABLE *T, uint16_t *Reg, uint8_t *Val)
{
    uint32_t I;
    if (!T) return 0;
    for (I = T->Count; I-- > 0;)
        if (T->Regs[I].Address != MTK_SENSOR_REG_DELAY) { *Reg = T->Regs[I].Address; *Val = (uint8_t)T->Regs[I].Value; return 1; }
    return 0;
}
static int Transfer(void *C, unsigned Slot, uint8_t Address, const uint8_t *W, uint32_t Wn, uint8_t *R, uint32_t Rn)
{
    const MTK_SENSOR_DESC *D; unsigned Reg, Raw, Len; uint16_t On, Off; uint8_t OnV, OffV;
    (void)C; CHECK(Slot < MTK_SENSOR_SLOTS); CHECK(!E.Locked);
    E.Transfers++;
    if (E.FailTransferAt && E.Transfers == E.FailTransferAt) return 1;
    D = E.Fitted[Slot];
    if (!D || Address != E.Address[Slot] || !Powered(Slot)) return 1;
    for (unsigned Other = 0; Other < Hub.SlotCount; ++Other)
        if (Other != Slot) CHECK(!Hub.Sensor[Other].Powered && !Hub.Sensor[Other].PowerDirty);
    if (Slot != MTK_SENSOR_SLOT_REAR) CHECK(!E.Lines[MtkHubLineRearRst]);
    if (Slot != MTK_SENSOR_SLOT_FRONT) CHECK(!E.Lines[MtkHubLineFrontRst]);
    if (Slot != MTK_SENSOR_SLOT_AUX_REAR && Hub.SlotCount == MTK_SENSOR_SLOTS)
        CHECK(E.Lines[MtkHubLineAuxPdn]);
    if (D->RegisterBytes == 2) { Raw = Reg = ((unsigned)W[0] << 8) | W[1]; Len = 2; }
    else { Raw = W[0]; Reg = W[0] | ((unsigned)E.Page[Slot] << 8); Len = 1; }
    /* Another chip's register width probing this one: no ID comes back. */
    if (Rn) { CHECK(Rn == 1); R[0] = Wn == Len ? E.Regs[Slot][Reg] : 0; return 0; }
    if (Wn != Len + 1) return 0;
    if (Slot == MTK_SENSOR_SLOT_AUX_REAR) {
        if (Raw == 0xFE) E.Page[Slot] = W[1];
        if ((D->Id == GC6153_SENSOR_ID && Reg == 0x003E) ||
            (D->Id == GC030A_SENSOR_ID && Reg == 0x0310)) {
            if (W[1] == 0x90) StreamOn(Slot); else E.Streaming[Slot] = 0;
        }
        E.Regs[Slot][Reg] = W[Len];
        UpdateLink();
        return 0;
    }
    if (D->RegisterBytes == 1 && W[0] == 0xFD) { E.Page[Slot] = W[1]; Reg = 0xFD; }
    if (LastWrite(D->StreamOn, &On, &OnV) && Raw == On && W[Len] == OnV) {
        if (E.FailStreamOn) return 1;
        StreamOn(Slot);
    } else if (LastWrite(D->StreamOff, &Off, &OffV) && Raw == Off && W[Len] == OffV) {
        E.Streaming[Slot] = 0;
    }
    E.Regs[Slot][Reg] = W[Len];
    UpdateLink();
    return 0;
}
static int SetLine(void *C, MTK_HUB_LINE Line, int High)
{
    (void)C; CHECK(Line < MtkHubLines); CHECK(!E.Locked);
    if (E.FailLineAt && ++E.LineCalls == E.FailLineAt) return 1;
    E.Lines[Line] = High;
    /* Never both sensors out of reset. */
    CHECK(!(E.Lines[MtkHubLineRearRst] && E.Lines[MtkHubLineFrontRst]));
    if ((Line == MtkHubLineAuxPdn && High) ||
        (!High && (Line == MtkHubLineAuxAvdd || Line == MtkHubLineAuxDvdd || Line == MtkHubLineDovdd)))
        E.Streaming[MTK_SENSOR_SLOT_AUX_REAR] = 0;
    if (!High) {
        if (Line == MtkHubLineRearRst || Line == MtkHubLineRearPdn) E.Streaming[0] = 0;
        if (Line == MtkHubLineFrontRst || Line == MtkHubLineFrontPdn) E.Streaming[1] = 0;
        if (Line <= MtkHubLineDovdd) E.Streaming[0] = E.Streaming[1] = 0;
    }
    UpdateLink();
    return 0;
}
static int ClockPin(void *C, unsigned Slot, int On)
{
    (void)C; CHECK(Slot < MTK_SENSOR_SLOTS);
    if (E.FailClockPin && On) return 1;
    E.ClockPin[Slot] = On;
    if (!On) E.Streaming[Slot] = 0;
    UpdateLink();
    return 0;
}
static void HubDelay(void *C, uint32_t Us) { Delay(C, Us); E.Now += Us; }
static void CacheInvalidate(void *C, void *A, uint32_t B) { (void)C; (void)A; CHECK(B == Hub.BufferBytes); CHECK(!E.Locked); E.Invalidates++; }

static int BufferOf(uint32_t Physical)
{
    for (unsigned I = 0; I < BUFFERS; I++) if (Physical == PHYS0 + I * PHYS_STEP) return (int)I;
    return -1;
}
static uint8_t Pattern(uint64_t Frame, uint32_t Row, uint32_t Col) { return (uint8_t)(Frame * 31u + Row * 7u + Col); }
/* The interrupts raised since the last call as the hub ISR and DPC handle
 * them: one status read, then the counts. */
static int Service(void)
{
    uint32_t F = MtkCamSocInterrupt(&Hub.Soc);
    return MtkCamHubEvent(&Hub, F, F & MTK_CAM_IRQ_SOF ? 1u : 0u, F & MTK_CAM_IRQ_DONE ? 1u : 0u, E.Now);
}
/* The same for Sofs and Dones interrupts that one DPC takes together. */
static int Late(uint32_t Sofs, uint32_t Dones)
{
    return MtkCamHubEvent(&Hub, MtkCamSocInterrupt(&Hub.Soc), Sofs, Dones, E.Now);
}
/* Capture a status and its progress sample without processing or refilling;
 * ordered tests can hold these records and deliver them independently. */
static MTK_HUB_DMA_EVENT Snapshot(void)
{
    MTK_HUB_DMA_EVENT Event = {0};
    MTK_CAM_DMA_SAMPLE Sample;
    Event.Flags = MtkCamSocInterrupt(&Hub.Soc);
    Event.Time = E.Now;
    if (MtkCamSocQueue(&Hub.Soc, &Sample) == MtkCamOk) {
        Event.Fbc = Sample.Fbc;
        Event.SampleValid = 1;
    }
    return Event;
}
static void Raise(uint32_t Bits) { *Cr(MtkCamCamsv, 0x1C) |= Bits; }
static void Sof(void)
{
    int B;
    E.Frame++; CamsvSof();
    if (!M.Latched) return;
    B = BufferOf(M.Latched);
    CHECK(B >= 0);
    /* The DMA never targets a frame the client or the ready slot holds. */
    CHECK(Hub.Buffer[B].State != MtkHubBufferClient && Hub.Buffer[B].State != MtkHubBufferReady);
}
/* Writes the running frame as the IMGO registers describe it. */
static void Dma(void)
{
    uint32_t Xs = *Cr(MtkCamCamsv, 0x430) + 1u, Ys = *Cr(MtkCamCamsv, 0x434) + 1u;
    uint32_t Pitch = *Cr(MtkCamCamsv, 0x438) & 0xFFFFu, R, C; int B;
    if (!M.Latched) return;
    B = BufferOf(M.Latched);
    uint32_t Grab = *Cr(MtkCamCamsv, 0x138), Start = Grab & 0xFFFFu, End = Grab >> 16;
    CHECK(Start == 0 && Start < End);
    unsigned Base = (unsigned)M.SensorPort * 0x2000u;
    if (*Cr(MtkCamSeninf, Base + 0xD04u) & (1u << 28)) {
        uint32_t Window = *Cr(MtkCamSeninf, Base + 0xD28u);
        Start = (Window & 0xFFFu) * 8u;
        uint32_t Right = (((Window >> 16) & 0xFFFu) + 1u) * 8u;
        CHECK(Right == Start + End && Right * 10u <= M.SensorWc * 8u);
    }
    CHECK(End * 10u <= M.SensorWc * 8u);
    CHECK(Xs == ((End * 10u / 8u + 7u) & ~7u));
    E.DmaExtent = (uint64_t)(Ys - 1u) * Pitch + Xs;
    CHECK(B >= 0 && Xs <= Pitch && E.DmaExtent <= Hub.BufferBytes);
    CHECK(M.LatchedHeader == M.Latched + Pitch * Ys);
    CHECK((uint64_t)Pitch * Ys + MTK_CAM_FRAME_HEADER_BYTES <= Hub.BufferBytes);
    memset(Mem[B] + Pitch * Ys, 0x5a, MTK_CAM_FRAME_HEADER_BYTES);
    for (R = 0; R < Ys; R++)
        for (C = 0; C < Xs; C++) Mem[B][(uint64_t)R * Pitch + C] = Pattern(E.Frame, R, Start * 10u / 8u + C);
}
static void Done(void) { Dma(); CamsvDone(); }
/* One frame: SOF interrupt, DMA, DONE interrupt. */
static int EmitFrame(void)
{
    if (E.EngineDisabled || !CamsvRuns()) return -1;
    E.Now += E.FrameUs / 2u;
    Sof(); CHECK(Service() == 0);
    E.Now += E.FrameUs / 2u;
    Done(); return Service();
}
static int WaitFrame(void *C, uint32_t TimeoutUs)
{
    uint64_t Waited = 0;
    (void)C; CHECK(!E.Locked); E.Waits++; E.LastWaitUs = TimeoutUs;
    while (Waited < TimeoutUs) {
        int P = EmitFrame();
        if (P < 0) break;
        Waited += E.FrameUs;
        if (P) return 0;
    }
    E.Now += TimeoutUs; M.DelayTotal += TimeoutUs;
    return 1;
}

static MTK_HUB_IO HubIo(void)
{
    MTK_HUB_IO Io = {0};
    Io.Context = NULL; Io.Soc = (MTK_CAM_SOC_IO){NULL, CamRead, CamWrite, LeaseRead, LeaseWrite, Delay, NULL, MtkCamsv2};
    Io.Transfer = Transfer; Io.SetLine = SetLine; Io.ClockPin = ClockPin; Io.DelayUs = HubDelay;
    Io.WaitFrame = WaitFrame; Io.CacheInvalidate = CacheInvalidate;
    Io.Lock = LockFn; Io.Unlock = UnlockFn; Io.Marker = MarkFn;
    return Io;
}

static void Fit(unsigned Slot, const MTK_SENSOR_DESC *D, uint8_t Address)
{
    memset(E.Regs[Slot], 0, sizeof(E.Regs[Slot]));
    E.Fitted[Slot] = D; E.Address[Slot] = Address; E.Page[Slot] = 0;
    if (!D) return;
    if (D->IdKind == MtkSensorIdOmni24) { E.Regs[Slot][0x300A] = (uint8_t)(D->Id >> 16); E.Regs[Slot][0x300B] = (uint8_t)(D->Id >> 8); E.Regs[Slot][0x300C] = (uint8_t)D->Id; }
    else if (D->IdKind == MtkSensorIdOmni16) { E.Regs[Slot][0x300B] = (uint8_t)(D->Id >> 8); E.Regs[Slot][0x300C] = (uint8_t)D->Id; }
    else if (Slot == MTK_SENSOR_SLOT_AUX_REAR) {
        E.Regs[Slot][0xF0] = (uint8_t)(D->Id >> 8);
        E.Regs[Slot][0xF1] = (uint8_t)D->Id;
    } else { E.Regs[Slot][0x0000] = (uint8_t)(D->Id >> 8); E.Regs[Slot][0x0001] = (uint8_t)D->Id; }
}

/* A board: rear ov13b10 on CSI1, front ov8856 on CSI0. */
static void Board(void)
{
    MTK_HUB_IO Io = HubIo(); uint8_t *Va[BUFFERS]; uint32_t Pa[BUFFERS]; unsigned I;
    Reset();
    memset(&E, 0, sizeof(E));
    Fit(0, MtkSensorCandidate(0, 0), 0x36);
    Fit(1, MtkSensorCandidate(1, 0), 0x21);
    E.TruePort[0] = 1; E.TruePort[1] = 0;
    E.FrameUs = 33333;
    M.SensorPort = -1;
    CHECK(MtkCamHubInitialize(&Hub, &Io, 2) == MtkHubOk);
    for (I = 0; I < BUFFERS; I++) { memset(Mem[I], 0, BUFFER_BYTES); Va[I] = Mem[I]; Pa[I] = PHYS0 + I * PHYS_STEP; }
    CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, BUFFER_BYTES, Va, Pa) == MtkHubOk);
    CHECK(MtkCamHubQuiesce(&Hub) == MtkHubOk);
}
static int AllOff(void)
{
    for (int L = 0; L < MtkHubLines; L++) if (E.Lines[L]) return 0;
    return !E.ClockPin[0] && !E.ClockPin[1] && !E.ClockPin[2] && !(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)) &&
        (*L(MtkCamLeaseTopckgen, 0x060) & (1u << 15)) && (*L(MtkCamLeaseTopckgen, 0x050) & (1u << 31));
}
/* The buffer holds the pattern of the frame it claims to be. */
static void CheckFrame(uint32_t Index, uint64_t Frame)
{
    const uint8_t *P = Mem[Index]; uint32_t Stride = Hub.Stream.Stride, Last = Hub.Stream.Height - 1u;
    const uint32_t Left = Hub.Stream.GrabX * 10u / 8u;
    CHECK(P[0] == Pattern(Frame, 0, Left) && P[17] == Pattern(Frame, 0, Left + 17));
    CHECK(P[(uint64_t)Stride * Last + 5] == Pattern(Frame, Last, Left + 5));
    CHECK(P[(uint64_t)Stride * 100 + 33] == Pattern(Frame, 100, Left + 33));
}
/* The client takes the frame that is ready, checks it and gives it back. */
static uint64_t Take(unsigned Slot)
{
    uint32_t Index = 0; uint64_t Seq = 0;
    CHECK(MtkCamHubAcquire(&Hub, Slot, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk);
    CheckFrame(Index, Seq);
    CHECK(MtkCamHubRelease(&Hub, Slot, Index) == MtkHubOk);
    return Seq;
}
static int Nothing(void)
{
    uint32_t Index;
    return MtkCamHubAcquire(&Hub, 0, &Index, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries;
}

static void TestInitialize(void)
{
    MTK_HUB_IO Io = HubIo(), Bad; uint8_t *Va[BUFFERS]; uint32_t Pa[BUFFERS]; unsigned I;
    CHECK(MtkCamHubInitialize(NULL, &Io, 2) == MtkHubInvalid);
    Bad = Io; Bad.WaitFrame = NULL; CHECK(MtkCamHubInitialize(&Hub, &Bad, 2) == MtkHubInvalid);
    Bad = Io; Bad.Lock = NULL; CHECK(MtkCamHubInitialize(&Hub, &Bad, 2) == MtkHubInvalid);
    Bad = Io; Bad.Soc.LeaseWrite = NULL; CHECK(MtkCamHubInitialize(&Hub, &Bad, 2) == MtkHubInvalid);
    Board();
    CHECK(offsetof(MTK_HUB_DMA_EVENT, Flags) == 0);
    CHECK(offsetof(MTK_HUB_DMA_EVENT, Fbc) == 4);
    CHECK(offsetof(MTK_HUB_DMA_EVENT, SampleValid) == 8);
    CHECK(offsetof(MTK_HUB_DMA_EVENT, Time) == 16 && sizeof(MTK_HUB_DMA_EVENT) == 24);
    for (I = 0; I < BUFFERS; I++) { Va[I] = Mem[I]; Pa[I] = PHYS0 + I * PHYS_STEP; }
    CHECK(MtkCamHubSetBuffers(&Hub, 3, BUFFER_BYTES, Va, Pa) == MtkHubInvalid);
    CHECK(MtkCamHubSetBuffers(&Hub, 7, BUFFER_BYTES, Va, Pa) == MtkHubInvalid);
    Pa[2] = PHYS0 + 8; CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, BUFFER_BYTES, Va, Pa) == MtkHubInvalid);
    Pa[2] = 0xFFF00000u; CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, BUFFER_BYTES, Va, Pa) == MtkHubInvalid);
    Pa[2] = PHYS0 + 2 * PHYS_STEP; Va[1] = NULL;
    CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, BUFFER_BYTES, Va, Pa) == MtkHubInvalid);
    Va[1] = Mem[1];
    CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, BUFFER_BYTES, Va, Pa) == MtkHubOk);
    /* Nothing streams before a probe. */
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubNoSensor);
    CHECK(MtkCamHubStart(&Hub, 2) == MtkHubInvalid);
    CHECK(MtkCamHubSetExposure(&Hub, 100, 1024) == MtkHubInvalid);
    CHECK(MtkCamHubEvent(&Hub, MTK_CAM_IRQ_SOF, 1, 0, 0) == 0);
    CHECK(MtkCamHubRelease(&Hub, 0, 0) == MtkHubInvalid);
    CHECK(Nothing() && AllOff());
    CHECK(MtkCamHubClockTg(0) == 3 && MtkCamHubClockTg(1) == 1);
}

static void TestProbe(void)
{
    uint32_t W, H, S, B;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(Hub.Present[0] && Hub.Present[1]);
    CHECK(strcmp(Hub.Sensor[0].Desc->Name, "ov13b10") == 0 && Hub.Sensor[0].Address == 0x36);
    CHECK(strcmp(Hub.Sensor[1].Desc->Name, "ov8856") == 0 && Hub.Sensor[1].Address == 0x21);
    CHECK(AllOff());
    CHECK(MtkCamHubMode(&Hub, 0, &W, &H, &S, &B) == MtkHubOk && W == 2104 && H == 1560 && S == 2640 && B == 2640u * 1560u);
    CHECK(MtkCamHubMode(&Hub, 1, &W, &H, &S, &B) == MtkHubOk && W == 1536 && H == 1224 && S == 1920);

    /* The second candidates answer in their own slots. */
    Board();
    Fit(0, MtkSensorCandidate(0, 1), 0x10);
    Fit(1, MtkSensorCandidate(1, 1), 0x36);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(strcmp(Hub.Sensor[0].Desc->Name, "ov13855") == 0 && strcmp(Hub.Sensor[1].Desc->Name, "ov08d10") == 0);
    CHECK(MtkCamHubMode(&Hub, 0, &W, &H, &S, &B) == MtkHubOk && W == 1280 && H == 1568 && S == 1600 && B == 1600u * H);
    CHECK(AllOff());

    /* An empty slot. */
    Board();
    Fit(1, NULL, 0);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(Hub.Present[0] && !Hub.Present[1] && Hub.ProbeStatus[1] == MtkSensorNotFound);
    CHECK(MtkCamHubStart(&Hub, 1) == MtkHubNoSensor);
    CHECK(MtkCamHubMode(&Hub, 1, &W, &H, &S, &B) == MtkHubNoSensor);
    Fit(0, NULL, 0);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubNoSensor);
    CHECK(AllOff());
}

/* Sensor IDs, addresses, 5 buffers and unmatched aux ID from the tablet.
 * Exercise the real pair through capture, including a switch with a frame
 * still held by the outgoing client. */
static void TestTabletSwitch(MTK_CAMSV Camsv)
{
    MTK_HUB_IO Io = HubIo();
    uint32_t Pa[5], Index, Bytes, Held;
    Board();
    Io.Soc.Camsv = M.Camsv = Camsv;
    Fit(0, MtkSensorCandidate(0, 1), 0x10);
    Fit(1, MtkSensorCandidate(1, 1), 0x36);
    Fit(2, MtkSensorCandidate(2, 0), 0x40);
    E.Regs[2][0xF0] = 0xBA; E.Regs[2][0xF1] = 0x40;
    CHECK(MtkCamHubInitialize(&Hub, &Io, 3) == MtkHubOk);
    CHECK(MtkCamHubQuiesce(&Hub) == MtkHubOk);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(Hub.Present[0] && Hub.Sensor[0].Desc->Id == OV13855_SENSOR_ID);
    CHECK(Hub.Present[1] && Hub.Sensor[1].Desc->Id == OV08D10_SENSOR_ID);
    CHECK(!Hub.Present[2] && Hub.Sensor[2].ProbedIds[0] == 0xBA40);
    for (unsigned I = 0; I < 5; I++) Pa[I] = PHYS0 + I * PHYS_STEP;
    const uint32_t Need = 1600u * 1568u + MTK_CAM_FRAME_HEADER_BYTES;
    CHECK(MtkCamHubSetBuffers(&Hub, 5, Need, Mem, Pa) == MtkHubOk);
    Hub.RouteTries = Hub.CaptureTries = 255;
    for (unsigned I = 0; I < 4; I++) {
        M.CountAtEnd = I & 1; M.QueueAtStart = I >> 1;
        CHECK(MtkCamHubStart(&Hub, 1) == MtkHubOk);
        CHECK(Hub.Route[1].Lanes == 2 && Hub.Route[1].Port == 0 && E.LiveAtStreamOn);
        CHECK(MtkCamHubAcquire(&Hub, 1, &Held, &Bytes, NULL, NULL, NULL, NULL, NULL) == MtkHubOk);
        CHECK(Bytes == 1920u * 1224u);
        CHECK((*Cr(MtkCamSeninf, 0xD04) & 0x30F) == 0x208 && *Cr(MtkCamSeninf, 0xA00) == 3);
        CHECK((*Cr(MtkCamCamsv, 0x130) & 0x12003u) == 0x12001u && (*Cr(MtkCamCamsv, 0x04c) & 0x7f) == 0x49);
        CHECK(*Cr(MtkCamCamsv, 0x138) == 1536u << 16 && Hub.Stream.GrabX == 48u);
        CHECK((*Cr(MtkCamSeninf, 0xD28) & 0x0FFF0FFFu) == (197u << 16 | 6u));
        CHECK(*Cr(MtkCamSeninf, 0xD04) & (1u << 28));
        CHECK(*Cr(MtkCamCamsv, 0x430) == 1919u && *Cr(MtkCamCamsv, 0x438) == (0x08070000u | 1920u));
        CHECK(!(*Cr(MtkCamSeninf, 0x2D04) & (1u << 28)));
        CHECK(Hub.RouteTries == 256u + 2u * I && Hub.CaptureTries == Hub.RouteTries);
        CheckFrame(Held, 1);
        CHECK(MtkCamHubStart(&Hub, 0) == MtkHubBusy);
        CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && MtkCamHubHeld(&Hub) == 1);
        CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk);
        CHECK(Hub.Route[0].Lanes == 4 && Hub.Route[0].Port == 1 && E.LiveAtStreamOn);
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, &Bytes, NULL, NULL, NULL, NULL, NULL) == MtkHubOk);
        CHECK(Index != Held && Bytes == 1600u * 1568u && Bytes == E.DmaExtent);
        /* Sensor output remains full width. SENINF selects the centre. */
        CHECK(M.SensorWc == 2640 && Hub.Stream.Width == 1280 && Hub.Stream.GrabX == 416);
        CHECK(*Cr(MtkCamCamsv, 0x138) == (1280u << 16));
        CHECK((*Cr(MtkCamSeninf, 0x2D28) & 0x0FFF0FFFu) == (211u << 16 | 52u));
        CHECK(*Cr(MtkCamSeninf, 0x2D04) & (1u << 28));
        CHECK(*Cr(MtkCamCamsv, 0x13c) == 1568u << 16);
        CHECK(*Cr(MtkCamCamsv, 0x430) == 1599u && *Cr(MtkCamCamsv, 0x434) == 1567u);
        CHECK(*Cr(MtkCamCamsv, 0x438) == 0x08030640u && *Cr(MtkCamCamsv, 0x448) == 0);
        CHECK((*Cr(MtkCamSeninf, 0x2D04) & 0x30F) == 0x108 && *Cr(MtkCamSeninf, 0x2A00) == 15);
        CHECK((*Cr(MtkCamCamsv, 0x130) & 0x12003u) == 0x10003u && (*Cr(MtkCamCamsv, 0x04c) & 0x7f) == 0x29);
        CHECK(M.LatchedHeader == M.Latched + Bytes && Mem[Index][Bytes] == 0x5a);
        CHECK(Mem[Index][0] == Pattern(1, 0, 520) && Mem[Index][1599] == Pattern(1, 0, 2119));
        CheckFrame(Index, 1);
        CHECK(MtkCamHubRelease(&Hub, 1, Held) == MtkHubOk);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
        CHECK(EmitFrame() == 1 && Take(0) == 2);
        /* The watchdog dump stopped in the ISR with SV_IMGO_ERR alone.
         * A level source can immediately relatch the fault after each
         * status read. It must not keep the CPU in the ISR. */
        {
            const uint32_t Error = 1u << 16;
            unsigned Entries = 0;
            Sof(); CHECK(Service() == 0);
            for (unsigned N = 0; N < 4096; N++) {
                Raise(Error);
                if (!(*Cr(MtkCamCamsv, 0x18) & Error)) continue;
                Entries++;
                CHECK(Service() == 0);
            }
            CHECK(Entries == 1);
            CHECK((*Cr(MtkCamCamsv, 0x18) & 0x1040u) == 0x1040u);
            Done(); CHECK(Service() == 0 && Nothing());
            CHECK(EmitFrame() == 1 && Take(0) == 4);
            CHECK(*Cr(MtkCamCamsv, 0x18) & Error);
        }
        CHECK(MtkCamHubStop(&Hub) == MtkHubOk && !M.Hang && AllOff());
    }
    /* The front-only allocation is page-aligned. IMGO writes the frame
     * header after the pixels. Reject it before power-up if it cannot fit. */
    CHECK(MtkCamHubSetBuffers(&Hub, 5, 1920u * 1224u, Mem, Pa) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 1) == MtkHubInvalid && AllOff());
    CHECK(MtkCamHubSetBuffers(&Hub, 5, 1920u * 1224u + MTK_CAM_FRAME_HEADER_BYTES, Mem, Pa) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 1) == MtkHubOk && Take(1) == 1);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && !M.Hang);
}

/* A failed power-off is retried before the other sensor receives any I2C. */
static void TestFailedPowerOffHandoff(void)
{
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 1) == MtkHubOk);
    E.FailLineAt = E.LineCalls + 1u;
    CHECK(MtkCamHubStop(&Hub) == MtkHubSensorFailed && Hub.Active == -1);
    CHECK(Hub.Sensor[1].Powered && Hub.Sensor[1].PowerDirty);
    const unsigned Transfers = E.Transfers;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(E.Transfers > Transfers);
    CHECK(!Hub.Sensor[1].Powered && !Hub.Sensor[1].PowerDirty && Hub.Active == 0);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
}

static void TestStream(int CountAtEnd, int QueueAtStart)
{
    uint32_t Index, Dropped, Lines, Gain, I, Before; uint64_t Seq; int64_t Time;
    Board();
    M.CountAtEnd = CountAtEnd; M.QueueAtStart = QueueAtStart;
    M.TgFrame = 250;   /* the hardware counter wraps on the way */
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    E.MarkCount = 0;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk);
    {
        static const uint8_t Order[] = {MtkHubStageSocPower, MtkHubStageSensorOpen, MtkHubStageExposure,
            MtkHubStageRoute, MtkHubStageCapture, MtkHubStageStreamOn, MtkHubStageFirstFrame, MtkHubStageStreaming};
        CHECK(E.MarkCount == sizeof(Order) && memcmp(E.Marks, Order, sizeof(Order)) == 0);
    }
    CHECK(E.LiveAtStreamOn && E.LastWaitUs == 400000);
    CHECK(Hub.Active == 0 && Hub.RouteFound[0] && Hub.Route[0].Port == 1 && Hub.Route[0].Lanes == 4 && Hub.CaptureFound);
    CHECK(Hub.RouteTries == 1 && Hub.CaptureTries == 1 && !Hub.RegistersValid);
    CHECK(Hub.Stream.Width == 2104 && Hub.Stream.Stride == 2640);
    CHECK(E.Lines[MtkHubLineRearRst] && !E.Lines[MtkHubLineFrontRst] && !E.Lines[MtkHubLineFrontPdn]);
    CHECK(MtkCamHubStart(&Hub, 1) == MtkHubBusy);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubInvalid && MtkCamHubQuiesce(&Hub) == MtkHubInvalid);
    /* The frame Start waited for is the client's first one. */
    CHECK(Take(0) == 1);
    for (I = 0; I < 20; I++) {
        CHECK(EmitFrame() == 1);
        Before = E.Invalidates;
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, &Time, &Dropped, &Lines, &Gain) == MtkHubOk);
        CHECK(E.Invalidates == Before + 1);
        CHECK(Seq == E.Frame && Time == E.Now && Dropped == 0);
        CheckFrame(Index, Seq);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubInvalid);
    }
    /* Unacquired frames are replaced by newer ones and counted. */
    for (I = 0; I < 5; I++) CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, &Dropped, 0, 0) == MtkHubOk);
    CHECK(Seq == E.Frame && Dropped == 4);
    CheckFrame(Index, Seq);
    CHECK(Nothing() && MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    CHECK(MtkCamHubRelease(&Hub, 0, 99) == MtkHubInvalid);
    CHECK(MtkCamHubHeld(&Hub) == 0 && M.Drops == 0 && !M.Hang);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);
    CHECK(Hub.Active == -1 && AllOff() && !M.Hang);
    CHECK(Hub.Published == 26 && Hub.Sofs == 26 && Hub.Dones == 26);   /* kept for the record */
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);
    CHECK(EmitFrame() == -1 && Nothing());
    /* A TG that never idles is reported; the camera is off all the same
     * and starts again (stock ISP_StopSVHW). */
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk && EmitFrame() == 1 && Hub.Published == 2);
    M.TgBusyUs = 1000000000u;
    CHECK(MtkCamHubStop(&Hub) == MtkHubSocFailed && Hub.FailedStage == MtkHubStageStop);
    CHECK(Hub.Soc.FailedStage == MtkCamStageStop && Hub.Soc.FailedStatus == MtkCamTimeout);
    CHECK(Hub.Active == -1 && AllOff() && !M.Hang && EmitFrame() == -1);
    M.TgBusyUs = 0;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk && EmitFrame() == 1);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
}

/* The client keeps frames: the ring runs on what is left and never lets the
 * DMA touch a held frame; with no buffer left CAMSV drops the frames. */
static void TestHeld(void)
{
    uint32_t Held[BUFFERS], N = 0, I, Index, Dropped; uint64_t Seq, Last;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 1) == MtkHubOk);
    CHECK(Hub.Route[1].Port == 0 && Hub.Stream.Route.Lanes == 2);
    for (I = 0; I < 40; I++) {
        CHECK(EmitFrame() == 1);   /* two buffers are enough for every frame */
        if (N == 4) continue;
        CHECK(MtkCamHubAcquire(&Hub, 1, &Held[N], NULL, &Seq, 0, 0, 0, 0) == MtkHubOk);
        CheckFrame(Held[N++], Seq);
    }
    CHECK(MtkCamHubHeld(&Hub) == 4 && Hub.NoBuffer == 0 && M.Drops == 0);
    for (I = 0; I < 2; I++) {
        CHECK(MtkCamHubAcquire(&Hub, 1, &Held[N], NULL, &Last, 0, 0, 0, 0) == MtkHubOk);
        CheckFrame(Held[N++], Last);
        CHECK(I || EmitFrame() == 1);
    }
    for (I = 0; I < 5; I++) CHECK(EmitFrame() == 0);
    CHECK(Hub.NoBuffer == 5 && M.Drops == 5);
    for (I = 0; I < N; I++) CheckFrame(Held[I], Hub.Buffer[Held[I]].Sequence);  /* untouched */
    CHECK(MtkCamHubRelease(&Hub, 1, Held[--N]) == MtkHubOk);
    CHECK(EmitFrame() == 0 && EmitFrame() == 1);   /* queued at the next interrupt */
    CHECK(MtkCamHubAcquire(&Hub, 1, &Held[N], NULL, &Seq, 0, &Dropped, 0, 0) == MtkHubOk); CheckFrame(Held[N], Seq);
    CHECK(Seq == Last + 7 && Dropped == 6);
    CHECK(MtkCamHubRelease(&Hub, 1, Held[N]) == MtkHubOk && MtkCamHubRelease(&Hub, 1, Held[--N]) == MtkHubOk);
    /* Starting another stream needs free buffers; stop keeps held frames. */
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);
    CHECK(MtkCamHubHeld(&Hub) == 4);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubBusy);
    {
        uint8_t *Va[BUFFERS]; uint32_t Pa[BUFFERS];
        for (I = 0; I < BUFFERS; I++) { Va[I] = Mem[I]; Pa[I] = PHYS0 + I * PHYS_STEP; }
        CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, BUFFER_BYTES, Va, Pa) == MtkHubInvalid);
    }
    CHECK(MtkCamHubRelease(&Hub, 1, Held[0]) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk && Hub.RouteTries == 2 && Hub.CaptureTries == 2);
    for (I = 0; I < 10; I++) CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, &Dropped, 0, 0) == MtkHubOk);
    CheckFrame(Index, Seq);
    for (I = 1; I < N; I++) { CHECK(MtkCamHubRelease(&Hub, 1, Held[I]) == MtkHubOk); CheckFrame(Index, Seq); }
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    for (I = 0; I < 10; I++) CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && !M.Hang);
}

/* Folded, missed and faulty interrupts never publish a frame being written,
 * and every published frame is the one it claims to be. */
static void TestEvents(void)
{
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk && Take(0) == 1);
    /* Error while written: not published. */
    E.Now += 1000; Sof(); Service(); Raise(1u << 16); CHECK(Service() == 0); Done(); CHECK(Service() == 0);
    CHECK(Hub.Errors == 1 && Hub.Discarded == 1 && Nothing());
    /* Overrun with DONE in one read. */
    Sof(); Service(); Done(); Raise(1u << 17); CHECK(Service() == 0);
    CHECK(Hub.Overruns == 1 && Hub.Discarded == 2 && Nothing());
    /* An error with the start of the frame it belongs to. */
    Sof(); Raise(1u << 4); CHECK(Service() == 0); Done(); CHECK(Service() == 0 && Hub.Discarded == 3 && Nothing());
    CHECK(EmitFrame() == 1 && Take(0) == E.Frame);
    /* DONE and the next SOF in one DPC. */
    Sof(); Service(); Done(); Sof(); CHECK(Service() == 1 && Take(0) == E.Frame - 1);
    Done(); CHECK(Service() == 1 && Take(0) == E.Frame);
    /* SOF and DONE of one frame in one DPC. */
    Sof(); Done(); CHECK(Service() == 1 && Take(0) == E.Frame);
    /* HW pass1 done alone finishes nothing. */
    Sof(); Service(); Raise(1u << 11); CHECK(Service() == 0 && Nothing()); Done(); CHECK(Service() == 1 && Take(0) == E.Frame);
    /* A DONE that finished no buffer is ignored. */
    Raise(1u << 12); CHECK(Service() == 0 && Nothing());
    /* An all-ones status is inconsistent progress and requires a fenced
     * restart; the in-flight address cannot be returned. */
    Sof(); Service(); *Cr(MtkCamCamsv, 0x1C) = 0xFFFFFFFFu;
    CHECK(Service() == 0 && Hub.RingPoisoned);
    Done(); CHECK(Service() == 0 && Nothing());
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && !M.Hang);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk && EmitFrame() == 1 && Take(0) == E.Frame);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && !M.Hang);
    /* Events after stop are ignored. */
    CHECK(MtkCamHubEvent(&Hub, MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE, 1, 1, 0) == 0);
}

/* The ordered API consumes immutable IRQ samples and never refills inside
 * historical progress. Refill is tested separately at the drain boundary. */
static void TestOrderedOwnership(void)
{
    MTK_HUB_DMA_EVENT SofEvent, DoneEvent, Combined, Invalid, Newer;
    uint32_t Index; uint64_t Sequence; unsigned Writes;

    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(Take(0) == 1);

    /* Process a start and completion without refilling between them. */
    E.Now++;
    Sof(); SofEvent = Snapshot();
    Writes = M.LogCount;
    CHECK(MtkCamHubProcessEvent(&Hub, &SofEvent) == 0);
    CHECK(Hub.ActiveBuffer != MTK_HUB_NO_BUFFER && Hub.ArmedBuffer == MTK_HUB_NO_BUFFER);
    CHECK(M.LogCount == Writes);
    E.Now++;
    Done(); DoneEvent = Snapshot();
    CHECK(MtkCamHubProcessEvent(&Hub, &DoneEvent) == 1);
    CHECK(Hub.ActiveBuffer == MTK_HUB_NO_BUFFER && Hub.ArmedBuffer == MTK_HUB_NO_BUFFER);
    CHECK(M.LogCount == Writes && MtkCamHubRefill(&Hub) == 0);
    CHECK(Hub.ArmedBuffer != MTK_HUB_NO_BUFFER && Take(0) == 2);

    /* A single snapshot can report the frame's SOF and DONE together. */
    Sof(); Done(); Combined = Snapshot();
    CHECK((Combined.Flags & (MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE)) ==
        (MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE));
    CHECK(MtkCamHubProcessEvent(&Hub, &Combined) == 1);
    CHECK(Hub.ActiveBuffer == MTK_HUB_NO_BUFFER && Hub.ArmedBuffer == MTK_HUB_NO_BUFFER);
    CHECK(Take(0) == 3);

    /* A live completion can overtake the DPC's empty check. Refill defers;
     * the later DONE snapshot retires the active address and permits refill. */
    CHECK(MtkCamHubRefill(&Hub) == 0);
    Sof(); E.Now++; SofEvent = Snapshot();
    CHECK(MtkCamHubProcessEvent(&Hub, &SofEvent) == 0);
    CHECK(Hub.ActiveBuffer != MTK_HUB_NO_BUFFER && Hub.ArmedBuffer == MTK_HUB_NO_BUFFER);
    Done();
    Writes = M.LogCount;
    CHECK(MtkCamHubRefill(&Hub) == 0 && !Hub.RingPoisoned);
    CHECK(Hub.ArmedBuffer == MTK_HUB_NO_BUFFER && M.LogCount == Writes);
    E.Now++; DoneEvent = Snapshot();
    CHECK(MtkCamHubProcessEvent(&Hub, &DoneEvent) == 1);
    CHECK(MtkCamHubRefill(&Hub) == 0 && Hub.ArmedBuffer != MTK_HUB_NO_BUFFER);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CheckFrame(Index, Sequence);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);

    /* Invalid progress quarantines the in-flight DMA and blocks Acquire;
     * already client-owned pixels survive the stop fence. */
    CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CheckFrame(Index, Sequence);
    Sof(); E.Now++; SofEvent = Snapshot();
    CHECK(MtkCamHubProcessEvent(&Hub, &SofEvent) == 0);
    Invalid = SofEvent; Invalid.Flags = MTK_CAM_IRQ_ERROR; Invalid.SampleValid = 0; E.Now++;
    Invalid.Time = E.Now;
    CHECK(MtkCamHubProcessEvent(&Hub, &Invalid) == 0 && Hub.RingPoisoned);
    CHECK(MtkCamHubRefill(&Hub) != 0);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Writes, NULL, NULL, NULL, NULL, NULL, NULL) == MtkHubNoEntries);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && MtkCamHubHeld(&Hub) == 1);
    CheckFrame(Index, Sequence);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);

    /* Reversed records cannot finish an address whose SOF was not processed. */
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk && Take(0) == 1);
    E.Now++;
    Sof(); SofEvent = Snapshot();
    E.Now++;
    Done(); Newer = Snapshot();
    CHECK(MtkCamHubProcessEvent(&Hub, &Newer) == 0 && !Hub.RingPoisoned && Nothing());
    CHECK(MtkCamHubProcessEvent(&Hub, &SofEvent) == 0 && Hub.RingPoisoned);
    CHECK(MtkCamHubRefill(&Hub) != 0 && Nothing());
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);

    /* The legacy count adapter cannot reconstruct a coalesced history. */
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk && Take(0) == 1);
    Sof(); Done(); Sof();
    CHECK(Late(2, 1) == 0 && Hub.RingPoisoned && Nothing());
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);
}

/* SW DONE and WCNT can be observed on opposite sides of the same
 * completion. Neither alone may publish; their ordered pair must. */
static void TestFbcCounterOrder(void)
{
    MTK_HUB_DMA_EVENT Start, EarlyDone, LateWrite, LateDone;
    uint32_t Index; uint64_t Sequence;

    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CHECK(Sequence == 1 && MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);

    /* SW DONE first: hold the known active address until WCNT later retires it. */
    Sof(); Start = Snapshot();
    CHECK((Start.Flags & MTK_CAM_IRQ_SOF) && MtkCamHubProcessEvent(&Hub, &Start) == 0);
    EarlyDone = Start;
    EarlyDone.Flags = MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_DONE;
    EarlyDone.Time = ++E.Now;
    CHECK(MtkCamHubProcessEvent(&Hub, &EarlyDone) == 0);
    CHECK(Hub.PendingBuffer != MTK_HUB_NO_BUFFER && Hub.PendingDoneSeen &&
        !Hub.PendingCompleteSeen && Nothing());
    Done(); LateWrite = Snapshot();
    CHECK(MtkCamHubProcessEvent(&Hub, &LateWrite) == 1 && !Hub.RingPoisoned);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CHECK(Sequence == 2 && MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);

    /* WCNT first: completion is safe but stays unpublished until the later
     * clean SW DONE identifies that same pending address. */
    CHECK(MtkCamHubRefill(&Hub) == 0);
    Sof(); Start = Snapshot();
    CHECK(MtkCamHubProcessEvent(&Hub, &Start) == 0);
    Done(); LateWrite = Snapshot();
    LateWrite.Flags &= ~MTK_CAM_IRQ_DONE;
    CHECK(MtkCamHubProcessEvent(&Hub, &LateWrite) == 0);
    CHECK(Hub.PendingBuffer != MTK_HUB_NO_BUFFER && !Hub.PendingDoneSeen &&
        Hub.PendingCompleteSeen && Nothing());
    LateDone = LateWrite;
    LateDone.Flags |= MTK_CAM_IRQ_DONE;
    LateDone.Time = ++E.Now;
    CHECK(MtkCamHubProcessEvent(&Hub, &LateDone) == 1 && !Hub.RingPoisoned);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CHECK(Sequence == 3 && MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
}

/* RCNT and WCNT wrap independently at eight bits while ordered ownership
 * remains continuous across 260 additional frames. */
static void TestFbcCounterWrap(void)
{
    uint32_t Index; uint64_t Sequence;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CHECK(Sequence == 1 && MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    for (unsigned I = 0; I < 260; ++I) {
        CHECK(EmitFrame() == 1);
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
        CHECK(Sequence == (uint64_t)I + 2u);
        CheckFrame(Index, Sequence);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    }
    CHECK(!Hub.RingPoisoned && Hub.FbcOutstanding == 1);
    CHECK(M.FbcRead == 6 && M.FbcWrite == 5);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
}

/* The controller evidence observed 0x00020002 for one first address. Preserve
 * that exact sample and fail startup before any frame can be published. */
static void TestDuplicateFirstSubmission(void)
{
    uint32_t Index; uint64_t Sequence;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    M.DuplicateArm = 1;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubSocFailed);
    CHECK(Hub.Soc.StartFbc[MtkCamFbcAfterArm] == 0x00020002u);
    CHECK(Hub.Active == -1 && !Hub.Streaming && !MtkCamHubHeld(&Hub) && AllOff());

    M.DuplicateArm = 0;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CHECK(Sequence == 1 && MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
}

/* Exposure written during frame k reaches frames from k + 2 on. */
static void TestExposure(void)
{
    uint32_t Index, Lines, Gain, L0, G0; uint64_t Seq, From;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk);
    MtkSensorInitialExposure(Hub.Sensor[0].Desc, &L0, &G0);
    CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, &Lines, &Gain) == MtkHubOk);
    CHECK(Lines == Hub.Sensor[0].Lines && Gain == 1024 && Lines <= L0 && Lines * 2u >= L0);
    L0 = Lines;
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    CHECK(MtkCamHubSetExposure(&Hub, 1000, 2048) == MtkHubOk);
    From = Hub.Sequence + 2u;
    CHECK(Hub.Sensor[0].Lines == 1000 && Hub.Sensor[0].Gain == 128);
    for (int I = 0; I < 4; I++) {
        CHECK(EmitFrame() == 1);
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, &Lines, &Gain) == MtkHubOk);
        if (Seq >= From) CHECK(Lines == 1000 && Gain == 2048);
        else CHECK(Lines == L0 && Gain == 1024);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    }
    /* Clamped by the sensor; the reported value is what was written. */
    CHECK(MtkCamHubSetExposure(&Hub, 1, 1u << 20) == MtkHubOk);
    for (int I = 0; I < 3; I++) CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, &Lines, &Gain) == MtkHubOk);
    CHECK(Lines == Hub.Sensor[0].Lines && Gain == Hub.Sensor[0].Gain * 16u && Gain < (1u << 20));
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    /* An I2C failure is reported and the stream keeps running. */
    E.FailTransferAt = E.Transfers + 1;
    CHECK(MtkCamHubSetExposure(&Hub, 500, 1024) == MtkHubSensorFailed);
    CHECK(Hub.FailedStage == MtkHubStageExposure);
    E.FailTransferAt = 0;
    CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
}

static uint32_t Register(uint32_t Address)
{
    for (unsigned I = 0; I < MTK_CAM_SNAPSHOT_ENTRIES; I++)
        if (Hub.Registers[I].Address == Address) return Hub.Registers[I].Value;
    CHECK(!"register not in the snapshot");
    return 0;
}

static void TestFailures(void)
{
    /* No packets on the slot's port. */
    Board(); E.TruePort[0] = 2;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubNoSignal && Hub.FailedStage == MtkHubStageFirstFrame);
    CHECK(Hub.Soc.FailedStage == MtkCamStageSignal && !Hub.RouteFound[0] && !Hub.CaptureFound && Hub.RouteTries == 1);
    CHECK(Hub.Active == -1 && AllOff() && !M.Hang);
    /* The registers are those of the failed stream, not of the stopped one. */
    CHECK(Hub.RegistersValid && (Register(0x1A092134) & 1) && Register(0x1A006A00) == 0xF && Register(0x1A006ADC) == 0);
    CHECK((Register(0x1000616C) >> 23 & 1) && !(Register(0x10000060) & (1u << 15)));
    /* Packets but CAMSV sees no frame. */
    Board(); E.EngineDisabled = 1;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubNoFrame && Hub.Soc.FailedStage == MtkCamStageFrame);
    CHECK(Hub.RouteFound[0] && !Hub.CaptureFound && Hub.CaptureTries == 1 && AllOff() && !M.Hang);
    E.EngineDisabled = 0;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk && !Hub.RegistersValid && Hub.CaptureFound && Take(0) == 1);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
    /* CAM power domain never comes up: its blocks are not read either. */
    Board(); M.NeverOn = 1;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubSocFailed && Hub.FailedStage == MtkHubStageSocPower);
    CHECK(!Hub.RegistersValid && AllOff() && !M.Hang);
    M.NeverOn = 0;
    /* The sensor stops answering during its init table. */
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    E.FailTransferAt = E.Transfers + 20;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubSensorFailed && Hub.FailedStage == MtkHubStageSensorOpen);
    CHECK(Hub.RegistersValid && Register(0x1A092134) == 0 && AllOff() && !M.Hang);
    E.FailTransferAt = 0;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
    /* Stream-on write fails. */
    Board(); CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    E.FailStreamOn = 1;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubSensorFailed && Hub.FailedStage == MtkHubStageStreamOn);
    CHECK(AllOff() && !M.Hang);
    /* The sensor clock pin cannot be muxed. */
    Board(); E.FailClockPin = 1;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubNoSensor && Hub.ProbeStatus[0] == MtkSensorIoError);
    CHECK(AllOff());
    E.FailClockPin = 0;
    /* A GPIO line fails while holding the other slot. */
    Board(); CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    E.FailLineAt = E.LineCalls + 1;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubLineFailed && Hub.FailedStage == MtkHubStageSensorOpen);
    E.FailLineAt = 0;
    CHECK(!(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)) && !M.Hang);
    CHECK(MtkCamHubQuiesce(&Hub) == MtkHubOk && AllOff());
}

static void TestFlash(void)
{
    Board();
    CHECK(MtkCamHubFlash(&Hub, 1) == MtkHubOk && E.Lines[MtkHubLineFlash]);
    CHECK(MtkCamHubFlash(&Hub, 0) == MtkHubOk && !E.Lines[MtkHubLineFlash]);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(MtkCamHubFlash(&Hub, 1) == MtkHubOk && E.Lines[MtkHubLineFlash]);
    CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && !E.Lines[MtkHubLineFlash] && AllOff());
    E.FailLineAt = E.LineCalls + 1;
    CHECK(MtkCamHubFlash(&Hub, 1) == MtkHubLineFailed && Hub.FailedStage == MtkHubStageFlash && !E.Lines[MtkHubLineFlash]);
    E.FailLineAt = 0;
    CHECK(MtkCamHubFlash(&Hub, 1) == MtkHubOk);
    CHECK(MtkCamHubQuiesce(&Hub) == MtkHubOk && AllOff());
}

static void TestAuxiliary(void)
{
    const unsigned Slot = MTK_SENSOR_SLOT_AUX_REAR;
    const MTK_SENSOR_DESC *Aux = MtkSensorCandidate(Slot, 0);
    MTK_HUB_IO Io = HubIo();
    uint8_t *Va[BUFFERS];
    uint32_t Pa[BUFFERS], Raw = 800u * 480u, W, H, Stride, Bytes, Index;

    if (Aux->Id != GC030A_SENSOR_ID) Aux = MtkSensorCandidate(Slot, 1);
    CHECK(Aux->Id == GC030A_SENSOR_ID);
    Board();
    Fit(MTK_SENSOR_SLOT_REAR, NULL, 0);
    Fit(MTK_SENSOR_SLOT_FRONT, NULL, 0);
    Fit(Slot, Aux, 0x21);
    E.TruePort[Slot] = 2;
    CHECK(MtkCamHubInitialize(&Hub, &Io, MTK_SENSOR_SLOTS) == MtkHubOk);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && Hub.Present[Slot]);
    CHECK(!Hub.Present[0] && !Hub.Present[1] && AllOff());
    CHECK(MtkCamHubMode(&Hub, Slot, &W, &H, &Stride, &Bytes) == MtkHubOk && Stride == 800 && Bytes == Raw);
    for (unsigned I = 0; I < BUFFERS; ++I) { Va[I] = Mem[I]; Pa[I] = PHYS0 + I * PHYS_STEP; }
    CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, Raw + MTK_CAM_FRAME_HEADER_BYTES - 1u, Va, Pa) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, Slot) == MtkHubInvalid && AllOff());
    CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, Raw + MTK_CAM_FRAME_HEADER_BYTES, Va, Pa) == MtkHubOk);
    /* The init table fails: everything is off again. */
    E.FailTransferAt = E.Transfers + 20;
    CHECK(MtkCamHubStart(&Hub, Slot) == MtkHubSensorFailed && Hub.FailedStage == MtkHubStageSensorOpen && AllOff());
    E.FailTransferAt = 0;
    CHECK(MtkCamHubStart(&Hub, Slot) == MtkHubOk);
    CHECK(Hub.Route[Slot].Port == 2 && Hub.Stream.Route.Lanes == 1 && E.DmaExtent == Raw && E.LiveAtStreamOn);
    CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, NULL, NULL, NULL, NULL, NULL) == MtkHubNoEntries);
    CHECK(MtkCamHubAcquire(&Hub, Slot, &Index, &Bytes, NULL, NULL, NULL, NULL, NULL) == MtkHubOk);
    CHECK(Bytes == Raw && MtkCamHubRelease(&Hub, 0, Index) == MtkHubInvalid);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && MtkCamHubHeld(&Hub) == 1);
    CHECK(MtkCamHubRelease(&Hub, Slot, Index) == MtkHubOk && !MtkCamHubHeld(&Hub));
}

/* Native fixture drives the same sensor and CSI callbacks as the hub
 * tests above. CQ writes land in the selected CAM bank and IMGO completion
 * follows an independently generated SOF. */
static struct {
    uint32_t Raw[MTK_CAM_MAIN_REGISTER_BYTES / 4u];
    uint32_t Power[3][0x400];
    MTK_CAM_MAIN_CQ_ENTRY Entries[MTK_CAM_MAIN_CQ_ENTRIES];
    uint32_t Shadow[MTK_CAM_MAIN_REGISTER_BYTES / 4u];
    int Interrupt, FailDrain;
    unsigned Fences;
} Native;

static int NativeRawRead(void *Context, uint32_t Offset, uint32_t *Value)
{
    (void)Context;
    CHECK(CamDomainOn() && (*L(MtkCamLeaseSpm, 0x16c) & (1u << 24)));
    CHECK(Offset < sizeof(Native.Raw) && !(Offset & 3u));
    *Value = Native.Raw[Offset / 4u];
    if (Offset == 0x7c && *Value == 1 && !Native.FailDrain) *Value |= 2u;
    if ((Offset >= 0x104 && Offset <= 0x154) && (Offset & 15u) == 4u)
        Native.Raw[Offset / 4u] = 0;
    return 0;
}

static int NativeRawWrite(void *Context, uint32_t Offset, uint32_t Value)
{
    (void)Context;
    CHECK(CamDomainOn() && (*L(MtkCamLeaseSpm, 0x16c) & (1u << 24)));
    CHECK(Offset < sizeof(Native.Raw) && !(Offset & 3u));
    Native.Raw[Offset / 4u] = Value;
    if (Offset == 0x74) {
        CHECK(Value == 1 && !Native.Interrupt && (Native.Raw[0x18 / 4] & 0x300) == 0x300);
        CHECK(Hub.MainQueue.Used >= 2 && Hub.MainQueue.Used <= MTK_CAM_MAIN_CQ_ENTRIES);
        for (size_t I = 0; I + 1 < Hub.MainQueue.Used; ++I) {
            size_t Reg = Native.Entries[I].Instruction & 0xffffu;
            CHECK(Reg < sizeof(Native.Raw) && (Native.Entries[I].Instruction >> 27) == 1u);
            Native.Raw[Reg / 4u] = Native.Shadow[Reg / 4u];
        }
        Native.Raw[0x154 / 4] = 1;
    } else if (Offset == 0xe00 && (Value & 0x100u)) {
        Native.Raw[0xe04 / 4] = 0;
    } else if (Offset == 0x64) {
        uint32_t Fbc = Native.Raw[0xe04 / 4];
        CHECK(E.Locked && Value == 1 && (uint8_t)Fbc == (uint8_t)(Fbc >> 8));
        Native.Raw[0xe04 / 4] = (Fbc & ~255u) | (uint8_t)(Fbc + 1u);
    }
    return 0;
}

static int NativeSync(void *Context, const void *Address, size_t Bytes)
{
    (void)Context;
    CHECK(!E.Locked && !Native.Interrupt && Address && Bytes);
    return 0;
}

static int NativePowerRead(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset, uint32_t *Value)
{
    (void)Context;
    CHECK(Offset < 0x1000 && CamDomainOn());
    *Value = Region == MtkCamMainSpm ? *L(MtkCamLeaseSpm, Offset) :
        Native.Power[(unsigned)Region - 1u][Offset / 4u];
    return 0;
}

static int NativePowerWrite(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset, uint32_t Value)
{
    (void)Context;
    CHECK(Region != MtkCamMainSpm && CamDomainOn() && Offset < 0x1000);
    uint32_t *R = Native.Power[(unsigned)Region - 1u];
    if (Region == MtkCamMainSmiCommon && Offset == 0x3c4) R[0x3c0 / 4] |= Value;
    else if (Region == MtkCamMainSmiCommon && Offset == 0x3c8) R[0x3c0 / 4] &= ~Value;
    else if (Region == MtkCamMainRawClock && Offset == 0x004) R[0] |= Value;
    else if (Region == MtkCamMainRawClock && Offset == 0x008) R[0] &= ~Value;
    else R[Offset / 4u] = Value;
    return 0;
}

static int NativePowerDomain(void *Context, MTK_CAM_MAIN_ENGINE Engine, uint32_t Value)
{
    (void)Context;
    CHECK(Engine == MtkCamMainA && CamDomainOn() && (Native.Power[1][0x3c0 / 4u] & 4u));
    *L(MtkCamLeaseSpm, 0x360) = (Value & ~0x1000u) | ((Value & 0x100u) << 4);
    if (Value & 4) *L(MtkCamLeaseSpm, 0x16c) |= 1u << 24;
    else *L(MtkCamLeaseSpm, 0x16c) &= ~(1u << 24);
    if (Value & 8) *L(MtkCamLeaseSpm, 0x170) |= 1u << 24;
    else *L(MtkCamLeaseSpm, 0x170) &= ~(1u << 24);
    return 0;
}

static void NativeIrq(void *Context, int On)
{
    (void)Context;
    CHECK(!E.Locked);
    Native.Interrupt = On;
}

static void NativeFence(void *Context)
{
    (void)Context;
    CHECK(!E.Locked && !Native.Interrupt && !Hub.Streaming);
    CHECK(!Native.Raw[0x100 / 4u] && !Native.Raw[0x110 / 4u]);
    ++Native.Fences;
}

static int NativeWaitFrame(void *Context, uint32_t Timeout)
{
    (void)Context;
    CHECK(Timeout == MTK_HUB_FRAME_WAIT_US && !E.Locked && Native.Interrupt && Link());
    CHECK(Native.Raw[0x1f04 / 4u] & 1u);
    CHECK(Native.Raw[0x482cu / 4u] + 1u == M.SensorWc && Native.Raw[0x4834 / 4u] == Hub.Stream.Stride);
    CHECK(!CamsvRuns() && Hub.ArmedBuffer != MTK_HUB_NO_BUFFER);
    uint8_t Index = Hub.ArmedBuffer;
    Native.Raw[0x104 / 4u] = MTK_CAM_MAIN_IRQ_SOF;
    MTK_CAM_MAIN_PROGRESS Sample;
    CHECK(MtkCamMainReadProgress(&Hub.Main, &Sample) == MtkCamOk);
    CHECK(MtkCamHubProcessMainEvent(&Hub, &Sample, ++E.Now) == 0 && Hub.ActiveBuffer == Index);
    Hub.Buffer[Index].Va[0] = 0x5a;
    Hub.Buffer[Index].Va[(Hub.Stream.Height - 1u) * Hub.Stream.Stride + M.SensorWc - 1u] = 0xa5;
    uint32_t Read = Native.Raw[0xe04 / 4u] & 255u;
    Native.Raw[0xe04 / 4u] = Read | (Read << 8);
    Native.Raw[0x104 / 4u] = 1u << 14;
    Native.Raw[0x114 / 4u] = 1u;
    CHECK(MtkCamMainReadProgress(&Hub.Main, &Sample) == MtkCamOk);
    CHECK(MtkCamHubProcessMainEvent(&Hub, &Sample, ++E.Now) == 1);
    CHECK(MtkCamHubRefillMain(&Hub) == 0 && Hub.ArmedBuffer != Index);
    return 0;
}

static void TestNativeHub(void)
{
    const uint64_t Aperture = UINT64_C(0x200000000);
    const uint32_t Capacity = 2688u * 1568u + MTK_CAM_FRAME_HEADER_BYTES;
    uint64_t Iova[MTK_HUB_BUFFERS_MIN];
    uint8_t *Pointers[MTK_HUB_BUFFERS_MIN];
    Board();
    Fit(0, MtkSensorCandidate(0, 1), 0x10);
    Fit(1, MtkSensorCandidate(1, 1), 0x36);
    MTK_HUB_IO Io = HubIo();
    Io.Soc.Fence = NativeFence;
    Io.WaitFrame = NativeWaitFrame;
    memset(&Native, 0, sizeof(Native));
    Native.Power[0][0] = 7;
    *L(MtkCamLeaseSpm, 0x360) = 0x1112u;
    MTK_CAM_MAIN_IO Raw = {NULL, NativeRawRead, NativeRawWrite, NativeSync, HubDelay, NativeIrq};
    MTK_CAM_MAIN_POWER_IO Power = {NULL, NativePowerRead, NativePowerWrite, NativePowerDomain, HubDelay};
    MTK_CAM_MAIN_CQ Queue = {.Entries = Native.Entries, .Capacity = MTK_CAM_MAIN_CQ_ENTRIES,
        .Shadow = Native.Shadow, .ShadowBytes = sizeof(Native.Shadow),
        .QueueDma = Aperture + 0x21000000u, .ShadowDma = Aperture + 0x21008000u, .Aperture = Aperture};
    CHECK(MtkCamHubInitialize(&Hub, &Io, 2) == MtkHubOk);
    CHECK(MtkCamHubInitializeMain(&Hub, MtkCamMainA, &Raw, &Power) == MtkHubOk);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && Hub.Present[0] && Hub.Present[1]);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubInvalid && !Hub.Soc.Powered);
    for (unsigned I = 0; I < MTK_HUB_BUFFERS_MIN; ++I) {
        Pointers[I] = aligned_alloc(MTK_CAM_MAIN_FRAME_ALIGN, Capacity);
        CHECK(Pointers[I] != NULL);
        Iova[I] = Aperture + 0x22000000u + I * PHYS_STEP;
    }
    Iova[1] = Iova[0];
    CHECK(MtkCamHubSetMainBuffers(&Hub, MTK_HUB_BUFFERS_MIN, Capacity, Pointers, Iova, &Queue) == MtkHubInvalid);
    Iova[1] += PHYS_STEP;
    CHECK(MtkCamHubSetMainBuffers(&Hub, MTK_HUB_BUFFERS_MIN, Capacity, Pointers, Iova, &Queue) == MtkHubOk);
    uint32_t Held = 0;
    for (int Slot = 1; Slot >= 0; --Slot) {
        CHECK(MtkCamHubStart(&Hub, (unsigned)Slot) == MtkHubOk && Hub.CaptureFound && Hub.MainDmaMayWrite);
        CHECK(Hub.Stream.GrabX == 0 && Hub.Stream.Width == (Slot == 1 ? 1632u : 2112u));
        CHECK(Hub.Stream.Stride == (Slot == 1 ? 2048u : 2688u));
        uint32_t Index = 0, Bytes = 0;
        uint64_t Seq = 0;
        CHECK(MtkCamHubAcquire(&Hub, (unsigned)Slot, &Index, &Bytes, &Seq, NULL, NULL, NULL, NULL) == MtkHubOk);
        CHECK(Bytes == Hub.Stream.Stride * Hub.Stream.Height && Seq == 1 && Pointers[Index][0] == 0x5a);
        if (Slot == 1) {
            Held = Index;
            Native.FailDrain = 1;
            CHECK(MtkCamHubStop(&Hub) == MtkHubSocFailed && Hub.MainDmaMayWrite && Hub.MainPower.Owned);
            CHECK(MtkCamHubClearBuffers(&Hub) == MtkHubBusy);
            Native.FailDrain = 0;
            CHECK(MtkCamHubStop(&Hub) == MtkHubOk && !Hub.MainDmaMayWrite);
        } else {
            CHECK(Index != Held && Pointers[Held][0] == 0x5a);
            CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
            CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
        }
    }
    CHECK(!Native.Interrupt && Native.Fences >= 3 && MtkCamHubHeld(&Hub) == 1);
    CHECK(MtkCamHubRelease(&Hub, 1, Held) == MtkHubOk);
    CHECK(MtkCamHubClearBuffers(&Hub) == MtkHubOk);
    for (unsigned I = 0; I < MTK_HUB_BUFFERS_MIN; ++I) free(Pointers[I]);
}

int main(void)
{
    for (unsigned I = 0; I < BUFFERS; I++) CHECK((Mem[I] = malloc(BUFFER_BYTES)) != NULL);
    TestInitialize();
    TestProbe();
    TestTabletSwitch(MtkCamsv2);
    TestTabletSwitch(MtkCamsv4);
    TestFailedPowerOffHandoff();
    for (int I = 0; I < 4; I++) TestStream(I & 1, I >> 1);
    TestHeld();
    TestEvents();
    TestOrderedOwnership();
    TestFbcCounterOrder();
    TestFbcCounterWrap();
    TestDuplicateFirstSubmission();
    TestExposure();
    TestFailures();
    TestFlash();
    TestAuxiliary();
    TestNativeHub();
    for (unsigned I = 0; I < BUFFERS; I++) free(Mem[I]);
    printf("camera hub: %u checks passed\n", Checks);
    return 0;
}
