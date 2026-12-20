/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the camera hub core: emulated sensors on their I2C buses and
 * the slot lines, the SoC register model of CameraSocModel.h, and a CAMSV
 * frame engine that latches the IMGO address at each start of frame and
 * writes numbered frames with the geometry the registers really hold. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "CameraHubCore.h"

static unsigned Checks;
#define CHECK(X) do { Checks++; if (!(X)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #X); exit(1); } } while (0)

#include "CameraSocModel.h"

#define BUFFERS 6u
#define BUFFER_BYTES (2640u * 1568u)
#define PHYS0 0x80000000u
#define PHYS_STEP 0x00800000u

static struct {
    const MTK_SENSOR_DESC *Fitted[MTK_SENSOR_SLOTS]; uint8_t Address[MTK_SENSOR_SLOTS];
    uint8_t Regs[MTK_SENSOR_SLOTS][0x10000]; uint8_t Page[MTK_SENSOR_SLOTS];
    int Streaming[MTK_SENSOR_SLOTS];
    int TruePort[MTK_SENSOR_SLOTS], TrueHalf[MTK_SENSOR_SLOTS];
    int Lines[MtkHubLines]; int ClockPin[MTK_SENSOR_SLOTS];
    unsigned FailTransferAt, Transfers, FailLineAt, LineCalls, FailClockPin, FailStreamOn, NoWrite;
    /* CAMSV engine */
    int TrueMux, TrueLayout;
    uint32_t Latched;
    uint64_t Frame;         /* frames emitted since the last capture start */
    int64_t Now;            /* microseconds */
    unsigned FrameUs;
    unsigned EngineDisabled;
    unsigned Locked, Cleans, Invalidates, Waits;
    unsigned BadDma;        /* DMA outside a buffer */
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
            M.SensorPort = E.TruePort[S]; M.SensorHalf = E.TrueHalf[S];
            M.SensorWc = E.Fitted[S]->Width * 10u / 8u;
        }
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
            E.Streaming[Slot] = W[1] == 0x90;
        }
        E.Regs[Slot][Reg] = W[Len];
        UpdateLink();
        return 0;
    }
    if (D->RegisterBytes == 1 && W[0] == 0xFD) { E.Page[Slot] = W[1]; Reg = 0xFD; }
    if (LastWrite(D->StreamOn, &On, &OnV) && Raw == On && W[Len] == OnV) {
        if (E.FailStreamOn) return 1;
        E.Streaming[Slot] = 1;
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
static void CacheClean(void *C, void *A, uint32_t B) { (void)C; (void)A; CHECK(B == Hub.BufferBytes); E.Cleans++; }
static void CacheInvalidate(void *C, void *A, uint32_t B) { (void)C; (void)A; CHECK(B == Hub.BufferBytes); CHECK(!E.Locked); E.Invalidates++; }

static int BufferOf(uint32_t Physical)
{
    for (unsigned I = 0; I < BUFFERS; I++) if (Physical == PHYS0 + I * PHYS_STEP) return (int)I;
    return -1;
}
static uint8_t Pattern(uint64_t Frame, uint32_t Row, uint32_t Col)
{
    uint8_t V = (uint8_t)(Frame * 31u + Row * 7u + Col);
    return V == MTK_HUB_SENTINEL ? 0x5A : V;
}
/* Whether the engine produces frames: CAMSV2 TG and IMGO on, fed by the
 * true mux, which takes the SENINF mux of a streaming sensor. */
static int EngineRuns(void)
{
    uint32_t En = *Cr(MtkCamSeninf, 0x410);
    if (E.EngineDisabled || M.SensorPort < 0) return 0;
    if (!(*Cr(MtkCamCamsv, 0x134) & 1) || !(*Cr(MtkCamCamsv, 0x10) & (1u << 4))) return 0;
    return E.TrueMux >= 0 && E.TrueMux < 32 && (En & (1u << E.TrueMux));
}
/* One interrupt status read, counted the way the hub ISR counts it. */
static int Interrupt(uint32_t F)
{
    return MtkCamHubEvent(&Hub, F, F & MTK_CAM_IRQ_SOF ? 1u : 0u, F & MTK_CAM_IRQ_DONE ? 1u : 0u, E.Now);
}
/* Folded counts when given, else one interrupt. */
static void Raise(uint32_t Bits, uint32_t Sofs, uint32_t Dones, int Expect)
{
    uint32_t F; int P;
    *Cr(MtkCamCamsv, 0x1C) = Bits;
    F = MtkCamSocInterrupt(&Hub.Soc);
    P = Sofs || Dones ? MtkCamHubEvent(&Hub, F, Sofs, Dones, E.Now) : Interrupt(F);
    if (Expect >= 0) CHECK(P == Expect);
}
/* Start of frame: latch the shadow address. */
static void Sof(void)
{
    int B;
    E.Latched = *Cr(MtkCamCamsv, 0x420);
    if (Hub.Sequence == 0) E.Frame = 0;   /* first frame of a capture */
    B = BufferOf(E.Latched);
    CHECK(B >= 0);
    /* The DMA never targets a frame the client or the ready slot holds. */
    CHECK(Hub.Buffer[B].State != MtkHubBufferClient && Hub.Buffer[B].State != MtkHubBufferReady);
}
/* Writes the frame with the geometry of the true register layout. */
static void Dma(void)
{
    unsigned X = (0x42C + 4u * (unsigned)E.TrueLayout) / 4u;
    uint32_t Xs = *Cr(MtkCamCamsv, X * 4u) + 1u, Ys = *Cr(MtkCamCamsv, X * 4u + 4u) + 1u;
    uint32_t Pitch = *Cr(MtkCamCamsv, X * 4u + 8u) & 0xFFFFu, R, C; int B = BufferOf(E.Latched);
    CHECK(B >= 0);
    if (E.NoWrite) return;
    for (R = 0; R < Ys; R++) {
        uint64_t Off = (uint64_t)R * Pitch;
        if (Off + Xs > Hub.BufferBytes) { E.BadDma++; return; }
        if (Off + Xs > E.DmaExtent) E.DmaExtent = Off + Xs;
        for (C = 0; C < Xs; C++) Mem[B][Off + C] = Pattern(E.Frame, R, C);
    }
}
/* One frame: SOF interrupt, DMA, DONE interrupt. */
static int EmitFrame(void)
{
    int Published;
    if (!EngineRuns()) return -1;
    E.Now += E.FrameUs / 2u;
    Sof(); *Cr(MtkCamCamsv, 0x1C) = 1u << 6;
    Interrupt(MtkCamSocInterrupt(&Hub.Soc));
    Dma();
    E.Now += E.FrameUs / 2u;
    *Cr(MtkCamCamsv, 0x1C) = 1u << 11;
    Published = Interrupt(MtkCamSocInterrupt(&Hub.Soc));
    E.Frame++;
    return Published;
}
static int WaitFrame(void *C, uint32_t TimeoutUs)
{
    uint64_t Waited = 0;
    (void)C; CHECK(!E.Locked); E.Waits++;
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
    Io.Context = NULL; Io.Soc = (MTK_CAM_SOC_IO){NULL, CamRead, CamWrite, LeaseRead, LeaseWrite, Delay, NULL};
    Io.Transfer = Transfer; Io.SetLine = SetLine; Io.ClockPin = ClockPin; Io.DelayUs = HubDelay;
    Io.WaitFrame = WaitFrame; Io.CacheClean = CacheClean; Io.CacheInvalidate = CacheInvalidate;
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

/* A board: rear ov13b10 on CSI1 4D1C, front ov8856 on CSI0A. */
static void Board(void)
{
    MTK_HUB_IO Io = HubIo(); uint8_t *Va[BUFFERS]; uint32_t Pa[BUFFERS]; unsigned I;
    Reset();
    memset(&E, 0, sizeof(E));
    Fit(0, MtkSensorCandidate(0, 0), 0x36);
    Fit(1, MtkSensorCandidate(1, 0), 0x21);
    E.TruePort[0] = 1; E.TrueHalf[0] = 0; E.TruePort[1] = 0; E.TrueHalf[1] = 1;
    E.TrueMux = 5; E.TrueLayout = 0; E.FrameUs = 33333;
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
/* The acquired frame holds the pattern of the frame it claims to be. */
static void CheckFrame(uint32_t Index, uint64_t Sequence, uint64_t Base)
{
    const uint8_t *P = Mem[Index]; uint32_t Stride = Hub.Stream.Stride, Last = Hub.Stream.Height - 1u;
    uint64_t Frame = Sequence + Base;
    CHECK(P[0] == Pattern(Frame, 0, 0) && P[17] == Pattern(Frame, 0, 17));
    CHECK(P[(uint64_t)Stride * Last + 5] == Pattern(Frame, Last, 5));
    CHECK(P[(uint64_t)Stride * 100 + 33] == Pattern(Frame, 100, 33));
}

static void TestInitialize(void)
{
    MTK_HUB_IO Io = HubIo(), Bad; uint8_t *Va[BUFFERS]; uint32_t Pa[BUFFERS]; unsigned I;
    CHECK(MtkCamHubInitialize(NULL, &Io, 2) == MtkHubInvalid);
    Bad = Io; Bad.WaitFrame = NULL; CHECK(MtkCamHubInitialize(&Hub, &Bad, 2) == MtkHubInvalid);
    Bad = Io; Bad.Lock = NULL; CHECK(MtkCamHubInitialize(&Hub, &Bad, 2) == MtkHubInvalid);
    Bad = Io; Bad.Soc.LeaseWrite = NULL; CHECK(MtkCamHubInitialize(&Hub, &Bad, 2) == MtkHubInvalid);
    Board();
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
    {
        uint32_t Index; CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries);
    }
    CHECK(AllOff());
}

static void TestRoutes(void)
{
    MTK_CAM_ROUTE R[8]; unsigned N;
    N = MtkCamHubRoutes(0, 4, R, 8);
    CHECK(N == 3 && R[0].Port == 1 && R[0].Half == 0 && R[0].Lanes == 4 && R[1].Port == 0 && R[2].Port == 2);
    N = MtkCamHubRoutes(1, 2, R, 8);
    CHECK(N == 6 && R[0].Port == 0 && R[0].Half == 1 && R[1].Port == 0 && R[1].Half == 2);
    CHECK(R[2].Port == 1 && R[2].Half == 1 && R[5].Port == 2 && R[5].Half == 2 && R[5].Lanes == 2);
    CHECK(MtkCamHubRoutes(1, 2, R, 2) == 2);
    CHECK(MtkCamHubRoutes(0, 3, R, 8) == 0);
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
    CHECK(MtkCamHubMode(&Hub, 1, &W, &H, &S, &B) == MtkHubOk && W == 1632 && H == 1224 && S == 2048);

    /* The second candidates answer in their own slots. */
    Board();
    Fit(0, MtkSensorCandidate(0, 1), 0x10);
    Fit(1, MtkSensorCandidate(1, 1), 0x36);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(strcmp(Hub.Sensor[0].Desc->Name, "ov13855") == 0 && strcmp(Hub.Sensor[1].Desc->Name, "ov08d10") == 0);
    CHECK(MtkCamHubMode(&Hub, 0, &W, &H, &S, &B) == MtkHubOk && W == 2112 && S == 2640 && B <= BUFFER_BYTES);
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

static void TestStream(void)
{
    uint32_t Index, Dropped, Lines, Gain, I, Before; uint64_t Seq, Base; int64_t Time;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    E.MarkCount = 0;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk);
    {
        static const uint8_t Order[] = {MtkHubStageSocPower, MtkHubStageSensorOpen, MtkHubStageExposure,
            MtkHubStageStreamOn, MtkHubStageRoute, MtkHubStageCapture, MtkHubStageCalibrate, MtkHubStageStreaming};
        CHECK(E.MarkCount == sizeof(Order) && memcmp(E.Marks, Order, sizeof(Order)) == 0);
    }
    CHECK(Hub.Active == 0 && Hub.RouteFound[0] && Hub.Route[0].Port == 1 && Hub.Route[0].Lanes == 4);
    CHECK(Hub.RouteTries == 1 && Hub.CaptureTries == 1 && Hub.CamMux == 5 && Hub.Layout == 0);
    CHECK(Hub.Stream.Route.PixelMode == 1 && Hub.Stream.Width == 2104 && Hub.Stream.Stride == 2640);
    CHECK(E.Lines[MtkHubLineRearRst] && !E.Lines[MtkHubLineFrontRst] && !E.Lines[MtkHubLineFrontPdn]);
    CHECK(E.Streaming[0] && E.Cleans >= BUFFERS);
    CHECK(MtkCamHubStart(&Hub, 1) == MtkHubBusy);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubInvalid && MtkCamHubQuiesce(&Hub) == MtkHubInvalid);
    /* Engine frame numbers run from the capture start; hub sequences too. */
    Base = 0;
    for (I = 0; I < 20; I++) {
        CHECK(EmitFrame() == 1);
        Before = E.Invalidates;
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, &Time, &Dropped, &Lines, &Gain) == MtkHubOk);
        CHECK(E.Invalidates == Before + 1);
        CHECK(Seq == E.Frame - 1 && Time == E.Now && Dropped == 0);
        CheckFrame(Index, Seq, Base);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubInvalid);
    }
    /* Unacquired frames are replaced by newer ones and counted. */
    for (I = 0; I < 5; I++) CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, &Dropped, 0, 0) == MtkHubOk);
    CHECK(Seq == E.Frame - 1 && Dropped == 4);
    CheckFrame(Index, Seq, 0);
    {
        uint32_t None; CHECK(MtkCamHubAcquire(&Hub, 0, &None, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries);
    }
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    CHECK(MtkCamHubRelease(&Hub, 0, 99) == MtkHubInvalid);
    CHECK(MtkCamHubHeld(&Hub) == 0);
    CHECK(E.BadDma == 0 && !M.Hang);
    uint8_t Armed = Hub.ArmedBuffer;
    M.TgBusyUs = 1000000000u;
    CHECK(MtkCamHubStop(&Hub) == MtkHubSocFailed);
    CHECK(Hub.Active == 0 && !Hub.Streaming && Hub.Soc.Streaming && Hub.ArmedBuffer == Armed);
    CHECK(MtkCamHubStart(&Hub, 1) == MtkHubBusy);
    M.TgBusyUs = 0;
    *Cr(MtkCamCamsv, 0x1000u * Hub.Soc.Stream.Camsv + 0x16C) = 1u << 8;
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);
    CHECK(Hub.Active == -1 && AllOff() && !M.Hang);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);
    CHECK(EmitFrame() == -1);
}

/* The client keeps frames: the ring runs on what is left and never lets the
 * DMA touch a held frame; with no spare buffer frames are discarded. */
static void TestHeld(void)
{
    uint32_t Held[BUFFERS], N = 0, I, Index, Dropped; uint64_t Seq;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 1) == MtkHubOk);
    CHECK(Hub.Route[1].Port == 0 && Hub.Route[1].Half == 1 && Hub.Stream.Route.Lanes == 2 && Hub.Stream.Route.PixelMode == 0);
    for (I = 0; I < 40; I++) {
        int P = EmitFrame();
        CHECK(P >= 0);
        if (N < 4 && MtkCamHubAcquire(&Hub, 1, &Held[N], NULL, &Seq, 0, 0, 0, 0) == MtkHubOk) { CheckFrame(Held[N], Seq, 0); N++; }
    }
    CHECK(N == 4 && MtkCamHubHeld(&Hub) == 4);
    for (I = 0; I < N; I++) CheckFrame(Held[I], Hub.Buffer[Held[I]].Sequence, 0);  /* untouched */
    CHECK(Hub.NoBuffer > 0 && Hub.Discarded > 0);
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
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk);
    /* Found calibration is reused: one route try, one capture try. */
    CHECK(Hub.RouteTries == 2 && Hub.CaptureTries == 2);
    for (I = 0; I < 10; I++) CHECK(EmitFrame() >= 0);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, &Dropped, 0, 0) == MtkHubOk);
    CheckFrame(Index, Seq, 0);
    for (I = 1; I < N; I++) { CHECK(MtkCamHubRelease(&Hub, 1, Held[I]) == MtkHubOk); CheckFrame(Index, Seq, 0); }
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    for (I = 0; I < 10; I++) CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && E.BadDma == 0 && !M.Hang);
}

/* Folded, missed and faulty interrupts never publish a frame being written. */
static void TestEvents(void)
{
    uint32_t Index; uint64_t Seq, Resyncs;
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk);
    /* Error while written: not published. */
    E.Now += 1000; Sof(); Raise(1u << 6, 0, 0, 0); Dma(); Raise(1u << 16, 0, 0, 0); Raise(1u << 11, 0, 0, 0); E.Frame++;
    CHECK(Hub.Errors == 1 && MtkCamHubAcquire(&Hub, 0, &Index, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries);
    /* Overrun with DONE in one read. */
    Sof(); Raise(1u << 6, 0, 0, 0); Dma(); Raise((1u << 17) | (1u << 12), 0, 0, 0); E.Frame++;
    CHECK(Hub.Overruns == 1 && MtkCamHubAcquire(&Hub, 0, &Index, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries);
    /* Good frame. */
    CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    /* DONE and the next SOF folded into one DPC: the done frame first. */
    Sof(); Raise(1u << 6, 0, 0, 0); Dma(); E.Frame++;
    Sof(); Raise((1u << 11) | (1u << 6), 1, 1, 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    Dma(); Raise(1u << 11, 0, 0, 1); E.Frame++;
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    /* SOF and DONE of one frame folded with no frame in flight. */
    Sof(); Dma(); Raise((1u << 6) | (1u << 11), 1, 1, 1); E.Frame++;
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    /* A late DPC: two starts and one done went by, both frames into the
     * armed buffer. Nothing is published; the stream recovers. */
    Resyncs = Hub.Resyncs;
    Sof(); Dma(); E.Frame++; Sof(); Raise((1u << 6) | (1u << 11), 2, 1, 0);
    CHECK(Hub.Resyncs == Resyncs + 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries);
    Dma(); Raise(1u << 11, 0, 0, 1); E.Frame++;
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    /* A missed DONE: the frame in flight is dropped at the next start. */
    Sof(); Raise(1u << 6, 0, 0, 0); Dma(); E.Frame++;
    Sof(); Raise(1u << 6, 0, 0, 0); Dma(); Raise(1u << 11, 0, 0, 1); E.Frame++;
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    /* A DONE without a start is ignored. */
    Raise(1u << 11, 0, 0, 0);
    /* Interrupt status that reads all ones marks the frame bad. */
    Sof(); Raise(1u << 6, 0, 0, 0); Dma(); Raise(0xFFFFFFFFu, 0, 0, 0); Raise(1u << 11, 0, 0, 0); E.Frame++;
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries);
    for (int I = 0; I < 5; I++) CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
    CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    /* SOF and DONE bits without counts (interrupts another call counted)
     * start and end nothing, between frames and with one in flight. */
    {
        uint64_t Sequence = Hub.Sequence; uint32_t Sofs = Hub.Sofs, Dones = Hub.Dones;
        uint8_t Armed = Hub.ArmedBuffer, Active = Hub.ActiveBuffer;
        CHECK(MtkCamHubEvent(&Hub, MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE, 0, 0, E.Now) == 0);
        CHECK(Hub.Sequence == Sequence && Hub.Sofs == Sofs && Hub.Dones == Dones);
        CHECK(Hub.ArmedBuffer == Armed && Hub.ActiveBuffer == Active);
        Sof(); Raise(1u << 6, 0, 0, 0);
        Sequence = Hub.Sequence; Armed = Hub.ArmedBuffer; Active = Hub.ActiveBuffer;
        CHECK(MtkCamHubEvent(&Hub, MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE, 0, 0, E.Now) == 0);
        CHECK(Hub.Sequence == Sequence && Hub.ArmedBuffer == Armed && Hub.ActiveBuffer == Active);
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, 0, 0, 0, 0, 0) == MtkHubNoEntries);
        Dma(); Raise(1u << 11, 0, 0, 1); E.Frame++;
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
        CHECK(Hub.Sofs == Sofs + 1u && Hub.Dones == Dones + 1u);
    }
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && E.BadDma == 0 && !M.Hang);
    /* Events after stop are ignored. */
    CHECK(MtkCamHubEvent(&Hub, MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE, 1, 1, 0) == 0);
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
    /* Written between frames: the next start begins frame Sequence. */
    CHECK(MtkCamHubSetExposure(&Hub, 1000, 2048) == MtkHubOk);
    From = Hub.Sequence + 1u;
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

/* Route, CAMSV feed and IMGO layout are found on first use. */
static void TestCalibration(void)
{
    Board();
    E.TruePort[1] = 1;   /* front on CSI1 instead of the stock CSI0 */
    E.TrueMux = 9;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 1) == MtkHubOk);
    CHECK(Hub.Route[1].Port == 1 && Hub.Route[1].Half == 1 && Hub.RouteTries == 3);
    CHECK(Hub.CamMux == 9 && Hub.Layout == 0 && Hub.CaptureTries == 7);
    CHECK(EmitFrame() == 1 && E.BadDma == 0);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && !M.Hang);
    /* The other layout: frames start but land wrong under layout 0; the
     * DMA stays inside the buffer for both candidates. */
    Board();
    E.TrueLayout = 1;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk);
    CHECK(Hub.CamMux == 5 && Hub.Layout == 1 && Hub.CaptureTries == 2 && E.BadDma == 0);
    for (int I = 0; I < 3; I++) CHECK(EmitFrame() == 1);
    {
        uint32_t Index; uint64_t Seq;
        CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, &Seq, 0, 0, 0, 0) == MtkHubOk); CheckFrame(Index, Seq, 0);
        CHECK(MtkCamHubRelease(&Hub, 0, Index) == MtkHubOk);
    }
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
    /* A stale layout: the real one is found again, the wrong one stays
     * inside the buffer. */
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 0) == MtkHubOk && Hub.Layout == 0);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk);
    Hub.Layout = 1;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubOk && Hub.Layout == 0 && Hub.CaptureTries == 3 && E.BadDma == 0);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
    /* Front with layout 1 too: the 2-lane geometry is also bounded. */
    Board(); E.TrueLayout = 1; E.TrueMux = 12;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && MtkCamHubStart(&Hub, 1) == MtkHubOk);
    CHECK(Hub.CamMux == 12 && Hub.Layout == 1 && E.BadDma == 0);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff());
}

static void TestFailures(void)
{
    /* No packets on any port. */
    Board(); E.TruePort[0] = 7;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubNoSignal);
    CHECK(Hub.FailedStage == MtkHubStageRoute && Hub.RouteTries == 3 && Hub.Active == -1 && AllOff() && !M.Hang);
    /* Packets but no CAMSV feed delivers frames. */
    Board(); E.TrueMux = 2;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubNoFrame);
    CHECK(Hub.CaptureTries == 10 && AllOff() && !M.Hang && !Hub.CaptureFound);
    /* Frames start but never reach memory. */
    Board(); E.NoWrite = 1;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubNoFrame);
    CHECK(Hub.CaptureTries == 11 && AllOff() && !M.Hang);
    /* CAM power domain never comes up. */
    Board(); M.NeverOn = 1;
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubSocFailed && Hub.FailedStage == MtkHubStageSocPower);
    CHECK(AllOff() && !M.Hang);
    M.NeverOn = 0;
    /* The sensor stops answering during its init table. */
    Board();
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk);
    E.FailTransferAt = E.Transfers + 20;
    CHECK(MtkCamHubStart(&Hub, 0) == MtkHubSensorFailed && Hub.FailedStage == MtkHubStageSensorOpen);
    CHECK(AllOff() && !M.Hang && !(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)));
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
    MTK_SENSOR_DESC Small;
    MTK_HUB_IO Io = HubIo();
    uint8_t *Va[BUFFERS];
    uint32_t Pa[BUFFERS], Raw = 400u * 240u, Capacity, Index, Bytes;
    uint64_t Sequence;

    if (Aux->Id != GC030A_SENSOR_ID) Aux = MtkSensorCandidate(Slot, 1);
    CHECK(Aux->Id == GC030A_SENSOR_ID);
    Board();
    Fit(MTK_SENSOR_SLOT_REAR, NULL, 0);
    Fit(MTK_SENSOR_SLOT_FRONT, NULL, 0);
    Fit(Slot, Aux, 0x21);
    E.TruePort[Slot] = 2;
    E.TrueHalf[Slot] = 2;
    E.TrueLayout = 1;
    CHECK(MtkCamHubInitialize(&Hub, &Io, MTK_SENSOR_SLOTS) == MtkHubOk);
    CHECK(MtkCamHubProbe(&Hub) == MtkHubOk && Hub.Present[Slot]);
    CHECK(!Hub.Present[0] && !Hub.Present[1] && AllOff());
    CHECK(MtkCamHubBufferBytes(&Hub, Slot, &Capacity) == MtkHubOk && Capacity == 800u * 480u);
    /* Use a synthetic QVGA stream to exercise the shifted DMA layout with
     * a frame shorter than the alternate-layout write extent. */
    Small = *Aux;
    Small.Width = 320; Small.Height = 240;
    E.Fitted[Slot] = Hub.Sensor[Slot].Desc = &Small;
    CHECK(MtkCamHubBufferBytes(&Hub, Slot, &Capacity) == MtkHubOk && Capacity == 400u * 256u + 240u);
    for (unsigned I = 0; I < BUFFERS; ++I) { Va[I] = Mem[I]; Pa[I] = PHYS0 + I * PHYS_STEP; }
    CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, Raw, Va, Pa) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, Slot) == MtkHubInvalid && AllOff());
    CHECK(MtkCamHubSetBuffers(&Hub, BUFFERS, Capacity, Va, Pa) == MtkHubOk);
    CHECK(MtkCamHubStart(&Hub, Slot) == MtkHubOk);
    CHECK(Hub.Route[Slot].Port == 2 && Hub.Route[Slot].Half == 2 && Hub.Stream.Route.Lanes == 1);
    CHECK(Hub.Layout == 1 && Hub.CaptureTries == 2 && !E.BadDma && E.DmaExtent == Capacity);
    CHECK(EmitFrame() == 1);
    CHECK(MtkCamHubAcquire(&Hub, 0, &Index, NULL, NULL, NULL, NULL, NULL, NULL) == MtkHubNoEntries);
    CHECK(MtkCamHubAcquire(&Hub, Slot, &Index, &Bytes, &Sequence, NULL, NULL, NULL, NULL) == MtkHubOk);
    CHECK(Bytes == Raw && MtkCamHubRelease(&Hub, 0, Index) == MtkHubInvalid);
    CHECK(MtkCamHubStop(&Hub) == MtkHubOk && AllOff() && MtkCamHubHeld(&Hub) == 1);
    CHECK(MtkCamHubRelease(&Hub, Slot, Index) == MtkHubOk && !MtkCamHubHeld(&Hub));
}

int main(void)
{
    for (unsigned I = 0; I < BUFFERS; I++) CHECK((Mem[I] = malloc(BUFFER_BYTES)) != NULL);
    TestInitialize();
    TestRoutes();
    TestProbe();
    TestStream();
    TestHeld();
    TestEvents();
    TestExposure();
    TestCalibration();
    TestFailures();
    TestFlash();
    TestAuxiliary();
    for (unsigned I = 0; I < BUFFERS; I++) free(Mem[I]);
    printf("camera hub: %u checks passed\n", Checks);
    return 0;
}
