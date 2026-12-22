/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the SoC capture core against the emulated register model of
 * CameraSocModel.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "CameraSoc.h"

static unsigned Checks;
#define CHECK(X) do { Checks++; if (!(X)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #X); exit(1); } } while (0)

#include "CameraSocModel.h"
static unsigned Find(int Lease, unsigned R, unsigned O, uint32_t V, unsigned From)
{
    for (unsigned I = From; I < M.LogCount; I++)
        if (M.Log[I].Lease == Lease && M.Log[I].Region == R && M.Log[I].Offset == O && M.Log[I].Value == V) return I;
    return ~0u;
}
static unsigned FindAny(int Lease, unsigned R, unsigned O, unsigned From)
{
    for (unsigned I = From; I < M.LogCount; I++)
        if (M.Log[I].Lease == Lease && M.Log[I].Region == R && M.Log[I].Offset == O) return I;
    return ~0u;
}

static void TestPowerOn(void)
{
    MTK_CAM_SOC S;
    Reset(); M.StatusLag = 30;
    CHECK(MtkCamSocInitialize(&S, &Io) == MtkCamOk);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    CHECK(!M.Hang && S.Powered && S.FailedStatus == MtkCamOk);
    CHECK((*L(MtkCamLeaseSpm, 0) & 1));
    CHECK((*L(MtkCamLeaseSpm, 0x35C) & 0x11F) == 0xD);
    CHECK(!(*L(MtkCamLeaseSpm, 0x35C) & (1u << 12)));
    CHECK(*L(MtkCamLeaseInfra, 0x2EC) == 0);
    CHECK((*L(MtkCamLeaseTopckgen, 0x030) & 0x00FF0000u) == 0x00080000u);
    CHECK((*L(MtkCamLeaseTopckgen, 0x030) & 0xFF00FFFFu) == 0x01000000u); /* neighbour field kept */
    CHECK((*L(MtkCamLeaseTopckgen, 0x0B0) & 0xFFFF0000u) == 0x02020000u);
    CHECK((*L(MtkCamLeaseTopckgen, 0x0B0) & 0xFFFFu) == 0x5u);
    CHECK((*L(MtkCamLeaseTopckgen, 0x0C0) & 0xFFFFu) == 0x0202u);
    CHECK(!(*Cr(MtkCamCamsys, 0) & ((1u << 0) | (1u << 2) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 10) | (1u << 11) | (1u << 19))));
    for (unsigned P = 6; P < 9; P++) CHECK(*Cr(MtkCamLarb, 0x380 + 4 * P) == 0x200u);
    CHECK(*Cr(MtkCamLarb, 0x380 + 4 * 5) == 0x201u);
    CHECK(*Cr(MtkCamLarb, 0x200 + 4 * 9) == 0x12 && *Cr(MtkCamLarb, 0x24) == 0x370256u && *Cr(MtkCamLarb, 0x40) == 1);
    /* Order: CAM_SEL ungated before ON; ON before ON_2ND; CLK_DIS, ISO, RST_B;
     * SRAM after larb clocks; bus protection released last step first. */
    unsigned Ungate = Find(1, MtkCamLeaseTopckgen, 0x038, 1u << 23, 0);
    unsigned On = Find(1, MtkCamLeaseSpm, 0x35C, 0x116 | (1u << 12), 0);
    if (On == ~0u) On = FindAny(1, MtkCamLeaseSpm, 0x35C, 0);
    CHECK(Ungate != ~0u && On != ~0u && Ungate < On);
    unsigned Update = Find(1, MtkCamLeaseTopckgen, 0x004, 1u << 10, 0);
    CHECK(Update != ~0u && Update < On);
    unsigned Larb = Find(0, MtkCamCamsys, 8, 5u, 0), Prot = Find(1, MtkCamLeaseInfra, 0x2D8, 0xA, 0);
    unsigned Prot2 = Find(1, MtkCamLeaseInfra, 0x2D8, 0x5, 0);
    CHECK(Larb != ~0u && Prot != ~0u && Prot2 != ~0u && Larb < Prot && Prot < Prot2);
    /* SRAM clear comes after the larb clocks and before bus protection. */
    unsigned Sram = ~0u;
    for (unsigned I = 0; I < M.LogCount; I++)
        if (M.Log[I].Lease && M.Log[I].Region == MtkCamLeaseSpm && M.Log[I].Offset == 0x35C && !(M.Log[I].Value & (1u << 8))) { Sram = I; break; }
    CHECK(Sram != ~0u && Larb < Sram && Sram < Prot);
    CHECK(M.DelayTotal >= 50);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamInvalid);

    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
    CHECK(!M.Hang && !S.Powered && !S.PowerStarted);
    CHECK((*L(MtkCamLeaseSpm, 0x35C) & 0x11F) == 0x112);
    CHECK(!(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)) && !(*L(MtkCamLeaseSpm, 0x170) & (1u << 23)));
    CHECK(*L(MtkCamLeaseInfra, 0x2EC) == 0xF);
    CHECK(*L(MtkCamLeaseTopckgen, 0x030) & (1u << 23));
    CHECK((*L(MtkCamLeaseTopckgen, 0x0B0) & ((1u << 23) | (1u << 31))) == ((1u << 23) | (1u << 31)));
    unsigned Set5 = Find(1, MtkCamLeaseInfra, 0x2D4, 0x5, 0), SetA = Find(1, MtkCamLeaseInfra, 0x2D4, 0xA, 0);
    CHECK(Set5 != ~0u && SetA != ~0u && Set5 < SetA);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
}

static void TestPowerFailures(void)
{
    MTK_CAM_SOC S;
    Reset(); M.DisplayOff = 1; *L(MtkCamLeaseSpm, 0x16C) = 0;
    MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamNoDisplay && S.FailedStage == MtkCamStageDisplayDomain);
    CHECK(FindAny(1, MtkCamLeaseSpm, 0x35C, 0) == ~0u && !S.PowerStarted);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);

    Reset(); M.NeverOn = 1;
    MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamTimeout && S.FailedStage == MtkCamStageCamOn && !S.Powered);
    CHECK(!M.Hang);
    M.NeverOn = 0; ApplyPower();
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
    CHECK((*L(MtkCamLeaseSpm, 0x35C) & 0x1F) == 0x12 && (*L(MtkCamLeaseTopckgen, 0x030) & (1u << 23)));

    Reset(); M.LeaseBusError = 1;
    MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamIoError && S.FailedStage == MtkCamStageSpmKey);

    /* A failed write at every step: no camera access with the domain off,
     * and power off returns the domain to off. */
    for (unsigned K = 1; K < 80; K++) {
        Reset(); M.FailWriteAt = K;
        MtkCamSocInitialize(&S, &Io);
        MTK_CAM_STATUS R = MtkCamSocPowerOn(&S);
        CHECK(!M.Hang);
        if (R == MtkCamOk) { CHECK(K > 40); M.FailWriteAt = 0; CHECK(MtkCamSocPowerOff(&S) == MtkCamOk); break; }
        CHECK(R == MtkCamIoError && S.FailedStage != MtkCamStageNone);
        M.FailWriteAt = 0;
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
        CHECK(!M.Hang && (*L(MtkCamLeaseSpm, 0x35C) & 0x1F) == 0x12);
        CHECK(!(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)));
    }
}

static void TestMclk(void)
{
    MTK_CAM_SOC S;
    Reset(); MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocMclk(&S, 0, 1) == MtkCamInvalid && MtkCamSocMclk(&S, 5, 1) == MtkCamInvalid);
    CHECK(MtkCamSocMclk(&S, 3, 1) == MtkCamOk);
    CHECK((*L(MtkCamLeaseTopckgen, 0x060) & 0x8700u) == 0x0100u && Find(1, MtkCamLeaseTopckgen, 0x004, 1u << 21, 0) != ~0u);
    CHECK((*L(MtkCamLeaseTopckgen, 0x060) & 0x40000000u));
    CHECK(MtkCamSocMclk(&S, 1, 1) == MtkCamOk);
    CHECK((*L(MtkCamLeaseTopckgen, 0x050) & 0x87000000u) == 0x01000000u);
    CHECK(MtkCamSocMclk(&S, 3, 0) == MtkCamOk && (*L(MtkCamLeaseTopckgen, 0x060) & (1u << 15)));
    CHECK(S.MclkOn[1] && !S.MclkOn[3]);
}

static MTK_CAM_STREAM Stream4(void)
{
    MTK_CAM_STREAM T = {{0, 4}, 2104, 1560, 2640, 1080, 0x2B};
    return T;
}

static void TestValidate(void)
{
    MTK_CAM_STREAM T = Stream4(), B;
    CHECK(MtkCamSocValidate(&T) == MtkCamOk);
    B = T; B.Route.Lanes = 3; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Route.Lanes = 1; CHECK(MtkCamSocValidate(&B) == MtkCamOk);
    B = T; B.Route.Port = 3; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Width = 2100; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Stride = 2624; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Stride = 2632; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.DataType = 0x2A; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.LaneMbps = 0; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    CHECK(MtkCamSocValidate(NULL) == MtkCamInvalid);
}

/* The registers SeninfDrvImp of the stock libcam.halsensor.so leaves behind
 * for a 4D1C port, 4 pixels per clock, RAW10 on VC0, camera mux 5: bits
 * written and their value. Offsets from port * 0x4000 in the PHY and from
 * port * 0x2000 in SENINF. Settle and trail (0x20, 0x17 at 286 MHz) are
 * converted to the 208 MHz SENINF clock. */
typedef struct { unsigned Offset; uint32_t Mask, Value; } EXPECT;
static const EXPECT StockHalf[] = {
    {0x04, 0x00070F77, 0x00020844}, {0x08, 0x77031F1F, 0x44001010}, {0x0C, 0x1F1F, 0x1010}, {0x10, 0x1F1F, 0x1010},
    {0x14, 0xFF7F, 0x0045}, {0x18, 0x3F3F3F3F, 0x00090909}, {0x1C, 0x3F3F3F3F, 0x00090909}, {0x20, 0x003F0000, 0x003F0000},
    {0x24, 0xFFFF0000, 0x30030000}, {0xF0, 0x00030000, 0x00020000}
};
static const EXPECT StockPhy[] = {
    {0x0000, 0x00707703, 0x4703}, {0x1000, 0x00707703, 0x0703}, {0x2000, 0xF03, 0xF01}, {0x2004, 0x80777707, 0x80403102},
    {0x2010, 0x00FF0000, 0}, {0x2014, 0x00FF0000, 0}, {0x3018, 0x10, 0x10}
};
static const EXPECT StockSeninf[] = {
    {0x200, 1, 1}, {0x210, 0x11, 1}, {0xA04, 1, 0}, {0xA08, 0x7FF, 0}, {0xA10, 0x100, 0x100}, {0xAE0, 0x20000, 0x20000},
    {0xA20, ~0u, 0x002B0011}, {0xA24, ~0u, 0}, {0xA3C, ~0u, 0}, {0xA60, ~0u, 0x100}, {0xA64, ~0u, 0}, {0xA6C, ~0u, 0},
    {0xD00, 7, 1}, {0xD04, 0x30F, 0x208}, {0xD08, 0x30000, 0}
};
#define GARBAGE 0x5A5A5A5Au
/* The written bits hold Value, the others what was there before. */
static void Same(unsigned R, unsigned Base, const EXPECT *E, unsigned Count)
{
    for (unsigned I = 0; I < Count; I++) CHECK(*Cr(R, Base + E[I].Offset) == ((GARBAGE & ~E[I].Mask) | E[I].Value));
}
#define SAME(R, Base, E) Same(R, Base, E, sizeof(E) / sizeof((E)[0]))

static void TestReceiver(void)
{
    static const struct { unsigned Port, Lanes, Mbps; } Case[] = {{1, 4, 1080}, {0, 2, 720}, {2, 1, 799}, {0, 4, 800}};
    for (unsigned K = 0; K < sizeof(Case) / sizeof(Case[0]); K++) {
        MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4(); uint32_t Lane = Case[K].Mbps < 800 ? 0x20171102u : 0x00171102u;
        unsigned Port = Case[K].Port, Phy = Port * 0x4000, Sen = Port * 0x2000, First;
        Reset(); MtkCamSocInitialize(&S, &Io);
        T.Route = (MTK_CAM_ROUTE){(uint8_t)Port, (uint8_t)Case[K].Lanes}; T.LaneMbps = Case[K].Mbps;
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamInvalid); /* not powered */
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        for (unsigned I = 0; I < MtkCamRegionLength[MtkCamPhy]; I += 4) *Cr(MtkCamPhy, I) = GARBAGE;
        for (unsigned I = 0; I < MtkCamRegionLength[MtkCamSeninf]; I += 4) *Cr(MtkCamSeninf, I) = GARBAGE;
        First = M.LogCount;
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk && !M.Hang);
        SAME(MtkCamPhy, Phy, StockHalf); SAME(MtkCamPhy, Phy + 0x1000, StockHalf);
        SAME(MtkCamPhy, Phy, StockPhy); SAME(MtkCamSeninf, Sen, StockSeninf);
        for (unsigned L = 0; L < 4; L++)
            CHECK(*Cr(MtkCamPhy, Phy + 0x2020 + 4 * L) == ((GARBAGE & ~0x20FFFFFFu) | Lane));
        CHECK(*Cr(MtkCamSeninf, Sen + 0xA00) == (1u << T.Route.Lanes) - 1);
        CHECK((*Cr(MtkCamSeninf, 0x060 + 4 * Port) & 3) == 1);
        CHECK((*Cr(MtkCamSeninf, 0x010 + 4 * (Port / 2)) >> 16 * (Port % 2) & 0xF) == Port * 2);
        CHECK((*Cr(MtkCamSeninf, 0x404) >> 8 & 0xF) == Port * 2 && *Cr(MtkCamSeninf, 0x434) == 0x002B0003u);
        CHECK((*Cr(MtkCamSeninf, 0x550) & 3) == 2 && (*Cr(MtkCamSeninf, 0x410) & (1u << 5)));
        CHECK(*Cr(MtkCamSeninf, 0x554) == GARBAGE);   /* expected size: stock does not write it */
        for (unsigned I = 0; I < 3; I++)
            if (I != Port) CHECK(*Cr(MtkCamPhy, I * 0x4000) == GARBAGE && *Cr(MtkCamSeninf, I * 0x2000 + 0xA00) == GARBAGE);
        /* CSI-2 is on before the PHY; bandgap A, B, then the lanes, the muxes last. */
        {
            unsigned Csi = FindAny(0, MtkCamSeninf, Sen + 0xA00, First), A = FindAny(0, MtkCamPhy, Phy + 0x20, First);
            unsigned B = FindAny(0, MtkCamPhy, Phy + 0x1020, First), Lanes = FindAny(0, MtkCamPhy, Phy + 0x2000, First);
            CHECK(Csi < A && A < B && B < Lanes && Lanes < FindAny(0, MtkCamSeninf, Sen + 0xD04, First));
            CHECK(FindAny(0, MtkCamSeninf, Sen + 0xD04, First) < FindAny(0, MtkCamSeninf, 0x404, First));
        }
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamInvalid);
        CHECK(MtkCamSocPowerOff(&S) == MtkCamInvalid); /* receiver still programmed */
        CHECK(MtkCamSocStop(&S) == MtkCamOk);
        CHECK(*Cr(MtkCamSeninf, Sen + 0xA00) == 0 && !(*Cr(MtkCamSeninf, 0x410) & (1u << 5)));
        CHECK(!(*Cr(MtkCamPhy, Phy) & 3) && !(*Cr(MtkCamPhy, Phy + 0x1000) & 3));
        CHECK(!(*Cr(MtkCamSeninf, Sen + 0xD00) & 1) && !(*Cr(MtkCamSeninf, 0x060 + 4 * Port) & 1));
        CHECK(!(*Cr(MtkCamSeninf, Sen + 0x210) & 1) && !(*Cr(MtkCamSeninf, Sen + 0x200) & 1));
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    }
}

/* What a start without a frame reports. */
static void TestNoFrame(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4();
    Reset(); M.SensorPort = 1;
    MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    CHECK(MtkCamSocNoFrame(&S) == MtkCamInvalid);
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    CHECK(MtkCamSocNoFrame(&S) == MtkCamNoSignal && S.FailedStage == MtkCamStageSignal && S.FailedStatus == MtkCamNoSignal);
    CHECK(S.FailedValue == 0 && MtkCamSocStop(&S) == MtkCamOk);
    T.Route.Port = 1;
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    CHECK(MtkCamSocNoFrame(&S) == MtkCamNoFrame && S.FailedStage == MtkCamStageFrame && S.FailedStatus == MtkCamNoFrame);
    CHECK(S.FailedValue == (0x2Bu | (2630u << 16)));
    CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
}

/* A register that cannot be written is named by its offset. */
static void TestReceiverFault(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4();
    for (unsigned K = 1; ; K++) {
        Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        M.FailWriteAt = K; M.Writes = 0;
        MTK_CAM_STATUS R = MtkCamSocStartReceiver(&S, &T);
        M.FailWriteAt = 0;
        if (R == MtkCamOk) { CHECK(K > 60); break; }
        CHECK(R == MtkCamIoError && S.FailedStatus == MtkCamIoError && S.FailedStage >= MtkCamStageCsiReset);
        CHECK(S.FailedStage <= MtkCamStageCamMux);
        if (K == 17) CHECK(S.FailedStage == MtkCamStagePhy && S.FailedValue == 0x04);   /* the first PHY write */
        CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    }
}

/* Stop must fence the interrupt routine only after the CAMSV source is
 * masked, acknowledged and Streaming is clear. */
static unsigned FenceCalls;
static int FenceStreaming;
static uint32_t FenceIntEn, FenceStatus;
static void Fence(void *C)
{
    FenceCalls++;
    FenceStreaming = ((MTK_CAM_SOC *)C)->Streaming;
    FenceIntEn = *Cr(MtkCamCamsv, 0x18); FenceStatus = *Cr(MtkCamCamsv, 0x1C);
}

/* NORMALSV_* of the stock libimageio_plat_drv.so for RAW10, 4 pixels per
 * clock, 2104x1560 at stride 2640. */
static const EXPECT StockCamsv[] = {
    {0x010, 0x31FF0048 | 0x40000015, 0x40000015}, {0x014, ~0u, 1}, {0x018, ~0u, 0x31871}, {0x030, 0x8005, 0x8005},
    {0x04C, 0x7F, 0x49}, {0x058, 0x80, 0}, {0x05C, 1, 0}, {0x130, 0x00062003 | 0x12001, 0x12001}, {0x134, 3, 1},
    {0x138, ~0u, 2104u << 16}, {0x13C, ~0u, 1560u << 16}, {0x1A4, ~0u, 0}, {0x2D0, 0x1F0000, 0x0E0000},
    {0x418, 0x61000000, 0x61000000}, {0x420, ~0u, 0x80000000}, {0x428, ~0u, 0}, {0x430, ~0u, 2632 - 1}, {0x434, ~0u, 1559},
    {0x438, ~0u, 0x08070000 | 2640}, {0x43C, ~0u, 0x80000080}, {0x440, ~0u, 0x00400030}, {0x444, ~0u, 0x00200010},
    {0x448, ~0u, 0}, {0x7B0, 1u << 31, 0}, {0x7C4, ~0u, ~0u}, {0x800, ~0u, 0}, {0xA00, ~0u, 0x8C00}
};

static void TestCapture(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4(); uint32_t Count; uint8_t Frame;
    MTK_CAM_SOC_IO Fenced = Io;
    Fenced.Context = &S; Fenced.Fence = Fence;
    Reset(); MtkCamSocInitialize(&S, &Fenced); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    M.TgFrame = 77; FenceCalls = 0;
    CHECK(MtkCamSocStartCapture(&S, 0x80000000u, &Frame) == MtkCamInvalid);
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    unsigned Before = M.LogCount;
    CHECK(MtkCamSocStartCapture(&S, 0x80000008u, &Frame) == MtkCamInvalid);
    CHECK(MtkCamSocStartCapture(&S, 0xFFFF0000u, &Frame) == MtkCamInvalid);
    CHECK(MtkCamSocStartCapture(&S, 0, &Frame) == MtkCamInvalid);
    CHECK(MtkCamSocArm(&S, 0x80000000u, &Frame) == MtkCamInvalid && MtkCamSocQueue(&S, &Count, &Frame) == MtkCamInvalid);
    CHECK(M.LogCount == Before && !CamsvRuns());
    for (unsigned I = 0; I < 0x1000; I += 4) if (I != 0x16C) *Cr(MtkCamCamsv, I) = GARBAGE;
    CHECK(MtkCamSocStartCapture(&S, 0x80000000u, &Frame) == MtkCamOk && S.Streaming && Frame == 77);
    SAME(MtkCamCamsv, 0, StockCamsv);
    CHECK(CamsvRuns() && M.Queued == 1);
    /* Reset, program, enable the FBC, queue the first buffer, start. */
    {
        unsigned Rst = Find(0, MtkCamCamsv, 0x20, 4, Before), Fbc = Find(0, MtkCamCamsv, 0xA00, 0x8C00, Before);
        unsigned Base = FindAny(0, MtkCamCamsv, 0x420, Before), Inc = FindAny(0, MtkCamCamsv, 0x2C, Before);
        CHECK(Rst < Fbc && Fbc < Base && Base < Inc && Inc < FindAny(0, MtkCamCamsv, 0x30, Before));
        CHECK(FindAny(0, MtkCamCamsv, 0x30, Before) < Find(0, MtkCamCamsv, 0x134, *Cr(MtkCamCamsv, 0x134), Inc));
        CHECK(Find(0, MtkCamCamsv, 0x134, *Cr(MtkCamCamsv, 0x134), Inc) == M.LogCount - 1);
    }
    /* Queue the next buffer; the count and the frame counter. */
    CHECK(MtkCamSocArm(&S, 0x80400000u, &Frame) == MtkCamOk && *Cr(MtkCamCamsv, 0x420) == 0x80400000u && M.Queued == 2);
    CHECK(MtkCamSocArm(&S, 0x80400001u, &Frame) == MtkCamInvalid && M.Queued == 2);
    CamsvSof();
    CHECK(MtkCamSocQueue(&S, &Count, &Frame) == MtkCamOk && Count == 2 && Frame == 78);
    CamsvDone();
    CHECK(MtkCamSocQueue(&S, &Count, &Frame) == MtkCamOk && Count == 1 && Frame == 78);
    /* Interrupt decode; the status read clears it. Every read status is
     * claimed, even VS1 (bit 0) or HW pass1 done (bit 11) with no event;
     * only an empty one is not. */
    *Cr(MtkCamCamsv, 0x1C) = (1u << 6);
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_SOF) && *Cr(MtkCamCamsv, 0x1C) == 0);
    *Cr(MtkCamCamsv, 0x1C) = (1u << 12) | (1u << 11) | (1u << 6);
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE));
    *Cr(MtkCamCamsv, 0x1C) = 1u << 11;
    CHECK(MtkCamSocInterrupt(&S) == MTK_CAM_IRQ_CLAIMED);
    *Cr(MtkCamCamsv, 0x1C) = (1u << 16);
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_ERROR));
    *Cr(MtkCamCamsv, 0x1C) = (1u << 17) | (1u << 12);
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_OVERRUN | MTK_CAM_IRQ_DONE));
    *Cr(MtkCamCamsv, 0x1C) = 1u;
    CHECK(MtkCamSocInterrupt(&S) == MTK_CAM_IRQ_CLAIMED && *Cr(MtkCamCamsv, 0x1C) == 0 && S.CamsvStatus == 1u);
    CHECK(MtkCamSocInterrupt(&S) == 0 && *Cr(MtkCamCamsv, 0x18) == 0x31871u);
    /* A status that cannot be read masks the source. */
    *Cr(MtkCamCamsv, 0x1C) = 0xFFFFFFFFu;
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_ERROR) && *Cr(MtkCamCamsv, 0x18) == 0);
    *Cr(MtkCamCamsv, 0x18) = 0x31871u;   /* as capture left it, for the stop below */
    CHECK(MtkCamSocPowerOff(&S) == MtkCamInvalid && FenceCalls == 0);
    M.TgBusyUs = 3000;
    *Cr(MtkCamCamsv, 0x1C) = (1u << 11);   /* latched just before the stop */
    CHECK(MtkCamSocStop(&S) == MtkCamOk && !S.Streaming);
    CHECK(FenceCalls == 1 && FenceStreaming == 0 && FenceIntEn == 0 && FenceStatus == 0);
    CHECK(!(*Cr(MtkCamCamsv, 0x134) & 1) && *Cr(MtkCamCamsv, 0x10) == 0 && *Cr(MtkCamCamsv, 0x18) == 0);
    CHECK(!(*Cr(MtkCamCamsv, 0x130) & 1) && *Cr(MtkCamCamsv, 0xA00) == 0 && *Cr(MtkCamSeninf, 0xA00) == 0);
    /* Not capturing: the CAMSV is not read at all. */
    *Cr(MtkCamCamsv, 0x1C) = (1u << 6);
    CHECK(MtkCamSocInterrupt(&S) == 0 && *Cr(MtkCamCamsv, 0x1C) == (1u << 6));
    *Cr(MtkCamCamsv, 0x1C) = 0;
    CHECK(MtkCamSocArm(&S, 0x80000000u, &Frame) == MtkCamInvalid);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    /* Stock ISP_StopSVHW: neither a TG nor a DMA that never idles stops the
     * reset, CMOS off, clock and power steps. Stop reports the timeout. */
    for (unsigned Dma = 0; Dma < 2; Dma++) {
        Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk && MtkCamSocStartCapture(&S, 0x80000000u, &Frame) == MtkCamOk);
        if (Dma) M.DmaBusy = 1; else M.TgBusyUs = 1000000000u;
        Before = M.LogCount;
        CHECK(MtkCamSocStop(&S) == MtkCamTimeout && !S.Streaming);
        CHECK(S.FailedStage == (Dma ? MtkCamStageCamsvReset : MtkCamStageStop));
        unsigned Trig = Find(0, MtkCamCamsv, 0x20, 1, Before), Rst = Find(0, MtkCamCamsv, 0x20, 4, Before);
        CHECK(Trig < Rst && Rst < Find(0, MtkCamCamsv, 0x20, 0, Rst) && *Cr(MtkCamCamsv, 0x20) == 0);
        CHECK(!(*Cr(MtkCamCamsv, 0x130) & 1) && !(*Cr(MtkCamPhy, 0) & 3));
        CHECK(*Cr(MtkCamCamsv, 0x10) == 0 && *Cr(MtkCamSeninf, 0xA00) == 0);
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !CamDomainOn() && !M.Hang);
        M.TgBusyUs = 0; M.DmaBusy = 0;
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk && MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
        CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk);
    }
}

static uint32_t Snap(const MTK_CAM_REGISTER *R, uint32_t Address)
{
    for (unsigned I = 0; I < MTK_CAM_SNAPSHOT_ENTRIES; I++) if (R[I].Address == Address) return R[I].Value;
    CHECK(!"register not in the snapshot");
    return 0;
}

static void TestSnapshot(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4(); MTK_CAM_REGISTER R[MTK_CAM_SNAPSHOT_ENTRIES]; uint8_t Frame;
    Reset(); MtkCamSocInitialize(&S, &Io);
    /* Unpowered: only the shared SoC pages are read. */
    MtkCamSocSnapshot(&S, R);
    CHECK(!M.Hang && Snap(R, 0x1000616C) == 1u << 21 && Snap(R, 0x100012EC) == 0xF && Snap(R, 0x1A000000) == ~0u);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    T.Route.Port = 2;
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk && MtkCamSocStartCapture(&S, 0x80000000u, &Frame) == MtkCamOk);
    *Cr(MtkCamCamsv, 0x1C) = 1u << 11;
    MtkCamSocSnapshot(&S, R);
    CHECK((Snap(R, 0x1000616C) >> 23 & 1) && Snap(R, 0x10000060) == *L(MtkCamLeaseTopckgen, 0x060));
    CHECK(Snap(R, 0x1A000000) == *Cr(MtkCamCamsys, 0) && Snap(R, 0x1A001398) == 0x200u);
    CHECK((Snap(R, 0x11C80000 + 0x8000) & 3) == 3 && (Snap(R, 0x11C80000 + 0x9000) & 3) == 3);
    CHECK(Snap(R, 0x11C80000 + 0xA020) == *Cr(MtkCamPhy, 0xA020));
    CHECK((Snap(R, 0x1A004000 + 0x068) & 3) == 1 && Snap(R, 0x1A008000 + 0xA00) == 0xF && Snap(R, 0x1A004404) == 4u << 8);
    CHECK(Snap(R, 0x1A092420) == 0x80000000u && Snap(R, 0x1A092A04) == 1u << 16);
    CHECK(*Cr(MtkCamCamsv, 0x1C) == 1u << 11); /* read-to-clear status untouched */
    CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk);
}

int main(void)
{
    TestPowerOn(); TestPowerFailures(); TestMclk(); TestValidate();
    TestReceiver(); TestReceiverFault(); TestNoFrame(); TestCapture(); TestSnapshot();
    printf("camera SoC: %u checks passed\n", Checks);
    return 0;
}
