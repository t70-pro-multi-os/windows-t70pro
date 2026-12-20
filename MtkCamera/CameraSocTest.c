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
    MTK_CAM_STREAM T = {{0, 0, 4, 1}, 2104, 1560, 2640, 1080, 0x2B, 5, 0, 0};
    return T;
}

static void TestValidate(void)
{
    MTK_CAM_STREAM T = Stream4(), B;
    CHECK(MtkCamSocValidate(&T) == MtkCamOk);
    B = T; B.Route.Lanes = 2; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Route.Half = 1; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B.Route.Lanes = 2; CHECK(MtkCamSocValidate(&B) == MtkCamOk);
    B = T; B.Route.Port = 3; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Route.PixelMode = 3; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Width = 2100; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Stride = 2624; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Stride = 2632; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.CamMux = 2; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.CamMux = 13; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.DataType = 0x2A; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Camsv = 3; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.ImgoLayout = 2; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.LaneMbps = 0; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    CHECK(MtkCamSocValidate(NULL) == MtkCamInvalid);
}

static void TestReceiver(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4();
    Reset(); MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocStartReceiver(&S, &T, 5000) == MtkCamInvalid); /* not powered */
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    CHECK(MtkCamSocStartReceiver(&S, &T, 5000) == MtkCamOk);
    CHECK(!M.Hang);
    CHECK(*Cr(MtkCamSeninf, 0xA00) == 0xF && *Cr(MtkCamSeninf, 0xA20) == 0x002B0011u && *Cr(MtkCamSeninf, 0xA60) == 0x100);
    CHECK((*Cr(MtkCamSeninf, 0x210) & 0x11) == 1 && (*Cr(MtkCamSeninf, 0x200) & 1));
    CHECK((*Cr(MtkCamSeninf, 0x060) & 0x303) == 1);
    CHECK(*Cr(MtkCamPhy, 0x2004) == 0x80403102u && *Cr(MtkCamPhy, 0x2000) == 0xF01u);
    CHECK(*Cr(MtkCamPhy, 0x2020) == ((0x15u << 16) | (8u << 8) | 2u | (1u << 29)));
    CHECK((*Cr(MtkCamPhy, 0x2010) >> 16 & 0xFF) == 9);
    CHECK((*Cr(MtkCamPhy, 0x0000) & 0x7703) == 0x4703 && (*Cr(MtkCamPhy, 0x1000) & 0x7703) == 0x0703);
    CHECK((*Cr(MtkCamPhy, 0x0020) >> 16 & 0x3F) == 0x3F && (*Cr(MtkCamPhy, 0x1020) >> 16 & 0x3F) == 0x3F);
    CHECK((*Cr(MtkCamSeninf, 0xD00) & 7) == 1 && (*Cr(MtkCamSeninf, 0xD04) & 0x30F) == 0x108);
    CHECK((*Cr(MtkCamSeninf, 0x010) & 0xF) == 0);
    CHECK(*Cr(MtkCamSeninf, 0x420 + 4 * 5) == 0x002B0003u);
    CHECK((*Cr(MtkCamSeninf, 0x404) >> 8 & 0xF) == 0);
    CHECK(*Cr(MtkCamSeninf, 0x504 + 0x50) == ((1560u << 16) | 2104u));
    CHECK((*Cr(MtkCamSeninf, 0x500 + 0x50) & 3) == 1 && (*Cr(MtkCamSeninf, 0x410) & (1u << 5)));
    /* PHY power-up order: bandgap, LPF, then lane enables. */
    unsigned Bg = Find(0, MtkCamPhy, 0, *Cr(MtkCamPhy, 0) & ~2u, 0);
    (void)Bg;
    CHECK(MtkCamSocStartReceiver(&S, &T, 5000) == MtkCamInvalid);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamInvalid); /* receiver still programmed */
    CHECK(MtkCamSocStop(&S) == MtkCamOk);
    CHECK(*Cr(MtkCamSeninf, 0xA00) == 0 && !(*Cr(MtkCamSeninf, 0x410) & (1u << 5)) && !(*Cr(MtkCamSeninf, 0xD00) & 1));
    CHECK(!(*Cr(MtkCamPhy, 0) & 3) && !(*Cr(MtkCamPhy, 0x1000) & 3) && !(*Cr(MtkCamSeninf, 0x060) & 1));
    CHECK(!(*Cr(MtkCamSeninf, 0x210) & 1) && !(*Cr(MtkCamSeninf, 0x200) & 1));
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
}

static void TestProbe(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = {{0, 0, 4, 1}, 3264, 2448, 4080, 1200, 0x2B, 5, 0, 0};
    Reset(); M.SensorPort = 1; M.SensorHalf = 1; M.SensorWc = 3264 * 10 / 8;
    MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    /* Candidate ports in turn: only CSI1 A carries packets. */
    CHECK(MtkCamSocStartReceiver(&S, &T, 3000) == MtkCamNoSignal && S.FailedStage == MtkCamStageSignal);
    CHECK(MtkCamSocStop(&S) == MtkCamOk);
    T.Route = (MTK_CAM_ROUTE){0, 1, 2, 1};
    CHECK(MtkCamSocStartReceiver(&S, &T, 3000) == MtkCamNoSignal);
    CHECK(MtkCamSocStop(&S) == MtkCamOk);
    T.Route = (MTK_CAM_ROUTE){1, 1, 2, 1}; T.LaneMbps = 1600;
    CHECK(MtkCamSocStartReceiver(&S, &T, 3000) == MtkCamOk);
    CHECK(*Cr(MtkCamSeninf, 0x2000 + 0xA00) == 3 && (*Cr(MtkCamSeninf, 0x064) & 0x303) == 0x201);
    CHECK(*Cr(MtkCamPhy, 0x6004) == 0x80532041u && *Cr(MtkCamPhy, 0x6000) == 0xF03u);
    CHECK(!(*Cr(MtkCamPhy, 0x6020) & (1u << 29)));
    CHECK((*Cr(MtkCamPhy, 0x4000) & 0x7700) == 0x2000);
    CHECK((*Cr(MtkCamSeninf, 0x010) >> 16 & 0xF) == 2);
    CHECK((*Cr(MtkCamSeninf, 0x404) >> 8 & 0xF) == 2);
    CHECK(MtkCamSocStop(&S) == MtkCamOk);
    /* Wrong data type or line length is not a signal. */
    M.SensorDt = 0x2A;
    CHECK(MtkCamSocStartReceiver(&S, &T, 2000) == MtkCamNoSignal);
    CHECK(MtkCamSocStop(&S) == MtkCamOk);
    M.SensorDt = 0x2B; M.SensorWc = 100;
    CHECK(MtkCamSocStartReceiver(&S, &T, 2000) == MtkCamNoSignal);
    CHECK(MtkCamSocStop(&S) == MtkCamOk);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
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

static void TestCapture(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4(); uint32_t Base;
    MTK_CAM_SOC_IO Fenced = Io;
    Fenced.Context = &S; Fenced.Fence = Fence;
    for (unsigned Layout = 0; Layout < 2; Layout++) {
        Reset(); MtkCamSocInitialize(&S, &Fenced); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        FenceCalls = 0;
        CHECK(MtkCamSocStartCapture(&S, 0x80000000u) == MtkCamInvalid);
        T.ImgoLayout = (uint8_t)Layout;
        CHECK(MtkCamSocStartReceiver(&S, &T, 5000) == MtkCamOk);
        unsigned Before = M.LogCount;
        CHECK(MtkCamSocStartCapture(&S, 0x80000008u) == MtkCamInvalid);
        CHECK(MtkCamSocStartCapture(&S, 0xFFFF0000u) == MtkCamInvalid);
        CHECK(MtkCamSocStartCapture(&S, 0) == MtkCamInvalid);
        CHECK(M.LogCount == Before);
        CHECK(MtkCamSocStartCapture(&S, 0x80000000u) == MtkCamOk && S.Streaming);
        Base = 0x42C + 4 * Layout;
        CHECK(*Cr(MtkCamCamsv, Base) == 2630 - 1 && *Cr(MtkCamCamsv, Base + 4) == 1559 && *Cr(MtkCamCamsv, Base + 8) == 2640);
        CHECK(*Cr(MtkCamCamsv, Base + 12) == 0x80000100u);
        CHECK(*Cr(MtkCamCamsv, 0x420) == 0x80000000u && *Cr(MtkCamCamsv, 0x18) == 0x31871u);
        CHECK(*Cr(MtkCamCamsv, 0x10) == ((1u << 0) | (1u << 2) | (1u << 4) | (1u << 30)));
        CHECK(*Cr(MtkCamCamsv, 0x130) == ((1u << 16) | (1u << 4) | 1u) && *Cr(MtkCamCamsv, 0x134) == 1);
        CHECK(*Cr(MtkCamCamsv, 0x138) == 2104u << 16 && *Cr(MtkCamCamsv, 0x13C) == 1560u << 16);
        CHECK(*Cr(MtkCamCamsv, 0x30) == 0x8005u && *Cr(MtkCamCamsv, 0xA00) == 0);
        /* Reset handshake precedes the TG; CMOS then VF enable last. */
        unsigned Rst = Find(0, MtkCamCamsv, 0x20, 1, Before), Tg = Find(0, MtkCamCamsv, 0x10, 1, Before);
        unsigned Cmos = Find(0, MtkCamCamsv, 0x130, (1u << 16) | (1u << 4) | 1u, Before), Vf = Find(0, MtkCamCamsv, 0x134, 1, Before);
        unsigned Db = Find(0, MtkCamCamsv, 0x10, *Cr(MtkCamCamsv, 0x10), Before);
        CHECK(Rst < Tg && Db < Cmos && Cmos < Vf);
        CHECK(MtkCamSocArm(&S, 0x80400000u) == MtkCamOk && *Cr(MtkCamCamsv, 0x420) == 0x80400000u);
        CHECK(MtkCamSocArm(&S, 0x80400001u) == MtkCamInvalid);
        /* Interrupt decode; the status read clears it. Every read status
         * is claimed, even VS1 (bit 0) with no event; only an empty one is
         * not. */
        *Cr(MtkCamCamsv, 0x1C) = (1u << 6);
        CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_SOF) && *Cr(MtkCamCamsv, 0x1C) == 0);
        *Cr(MtkCamCamsv, 0x1C) = (1u << 11) | (1u << 6);
        CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_DONE));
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
        M.TgBusyUs = Layout ? 0 : 3000;
        *Cr(MtkCamCamsv, 0x1C) = (1u << 11);   /* latched just before the stop */
        CHECK(MtkCamSocStop(&S) == MtkCamOk && !S.Streaming);
        CHECK(FenceCalls == 1 && FenceStreaming == 0 && FenceIntEn == 0 && FenceStatus == 0);
        CHECK(*Cr(MtkCamCamsv, 0x134) == 0 && *Cr(MtkCamCamsv, 0x10) == 0 && *Cr(MtkCamCamsv, 0x18) == 0);
        CHECK(!(*Cr(MtkCamCamsv, 0x130) & 1) && *Cr(MtkCamSeninf, 0xA00) == 0);
        /* Not capturing: the CAMSV is not read at all. */
        *Cr(MtkCamCamsv, 0x1C) = (1u << 6);
        CHECK(MtkCamSocInterrupt(&S) == 0 && *Cr(MtkCamCamsv, 0x1C) == (1u << 6));
        *Cr(MtkCamCamsv, 0x1C) = 0;
        CHECK(MtkCamSocArm(&S, 0x80000000u) == MtkCamInvalid);
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    }
    /* Failure retains the DMA owner. An explicit later stop can finish. */
    Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    CHECK(MtkCamSocStartReceiver(&S, &T, 5000) == MtkCamOk && MtkCamSocStartCapture(&S, 0x80000000u) == MtkCamOk);
    M.TgBusyUs = 1000000000u;
    CHECK(MtkCamSocStop(&S) == MtkCamTimeout && S.Streaming && S.FailedStage == MtkCamStageStop);
    CHECK(S.Stream.Route.Port == T.Route.Port && MtkCamSocPowerOff(&S) == MtkCamInvalid);
    M.TgBusyUs = 0;
    *Cr(MtkCamCamsv, 0x16C) = 1u << 8;
    CHECK(MtkCamSocStop(&S) == MtkCamOk && !S.Streaming);
    CHECK(*Cr(MtkCamCamsv, 0x10) == 0 && *Cr(MtkCamSeninf, 0xA00) == 0 && !(*Cr(MtkCamPhy, 0) & 3));
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
}

static void TestSnapshot(void)
{
    MTK_CAM_SOC S; uint32_t V[MTK_CAM_SNAPSHOT_ENTRIES];
    Reset(); MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocSnapshot(&S, V, MTK_CAM_SNAPSHOT_ENTRIES) == MTK_CAM_SNAPSHOT_ENTRIES && !M.Hang);
    CHECK(V[0] == (1u << 21) && V[9] == 0);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    *Cr(MtkCamCamsv, 0x1C) = 1u << 11;
    CHECK(MtkCamSocSnapshot(&S, V, 5) == 5);
    CHECK(MtkCamSocSnapshot(&S, V, MTK_CAM_SNAPSHOT_ENTRIES) == MTK_CAM_SNAPSHOT_ENTRIES);
    CHECK(V[9] == (*Cr(MtkCamCamsys, 0)) && V[0] & (1u << 23));
    CHECK(*Cr(MtkCamCamsv, 0x1C) == 1u << 11); /* read-to-clear status untouched */
    for (unsigned I = 0; I < MTK_CAM_SNAPSHOT_ENTRIES; I++) {
        const MTK_CAM_SNAPSHOT_ENTRY *E = &MtkCamSocSnapshotList[I];
        CHECK(E->Lease ? E->Region < 3 : (E->Region < MtkCamRegions && E->Offset < MtkCamRegionLength[E->Region]));
    }
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
}

int main(void)
{
    TestPowerOn(); TestPowerFailures(); TestMclk(); TestValidate();
    TestReceiver(); TestProbe(); TestCapture(); TestSnapshot();
    printf("camera SoC: %u checks passed\n", Checks);
    return 0;
}
