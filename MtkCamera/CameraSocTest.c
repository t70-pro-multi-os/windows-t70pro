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

    unsigned Off = M.LogCount;
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
    CHECK(!M.Hang && !M.Unprotected && !S.Powered && !S.PowerStarted);
    CHECK((*L(MtkCamLeaseSpm, 0x35C) & 0x11F) == 0x112);
    CHECK(!(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)) && !(*L(MtkCamLeaseSpm, 0x170) & (1u << 23)));
    CHECK(*L(MtkCamLeaseInfra, 0x2EC) == 0xF);
    CHECK(*L(MtkCamLeaseTopckgen, 0x030) & (1u << 23));
    CHECK((*L(MtkCamLeaseTopckgen, 0x0B0) & ((1u << 23) | (1u << 31))) == ((1u << 23) | (1u << 31)));
    /* Stock scpsys_power_off (mtk-scpsys.c:792): bus protection in table
     * order, SRAM, then the larb clocks; ISO, RST_B, CLK_DIS; ON, then ON_2ND
     * once the first status is clear; the domain clock last. Each PWR_CON
     * write changes one bit. */
    {
        static const uint32_t Pwr[] = {0x10D, 0x10F, 0x10E, 0x11E, 0x11A, 0x112};
        unsigned Set5 = Find(1, MtkCamLeaseInfra, 0x2D4, 0x5, Off), SetA = Find(1, MtkCamLeaseInfra, 0x2D4, 0xA, Off);
        unsigned Gate = Find(0, MtkCamCamsys, 4, 5u, Off), At = SetA, Count = 0;
        CHECK(Find(0, MtkCamCamsys, 4, 0x80DC0u, Off) < Set5 && Set5 < SetA);
        for (unsigned I = Off; I < M.LogCount; I++)
            if (M.Log[I].Lease && M.Log[I].Region == MtkCamLeaseSpm) {
                CHECK(Count < 6 && (M.Log[I].Value & 0x11F) == Pwr[Count] && I > At);
                if (Count == 0) CHECK(I < Gate);
                if (Count == 1) CHECK(I > Gate);
                At = I; Count++;
            }
        CHECK(Count == 6 && Find(1, MtkCamLeaseTopckgen, 0x034, 1u << 23, Off) > At);
        CHECK(Find(1, MtkCamLeaseTopckgen, 0x034, 1u << 23, Off) == M.LogCount - 1);
    }
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk);
}

/* What the hub's power-down at D0 exit meets when the lease provider sleeps
 * first, and what follows. */
static void TestPowerOffLeftover(void)
{
    MTK_CAM_SOC S; unsigned Before, I;
    for (unsigned Lost = 0; Lost < 2; Lost++) {
        Reset(); MtkCamSocInitialize(&S, &Io);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        /* Refused: nothing is written and the state stays. */
        M.LeaseRefused = 1; Before = M.LogCount;
        CHECK(MtkCamSocPowerOff(&S) == MtkCamIoError && S.Powered && S.PowerStarted && M.LogCount == Before && !M.Hang);
        CHECK(S.FailedStage == MtkCamStagePowerOff && S.FailedStatus == MtkCamIoError);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamInvalid && M.LogCount == Before);
        if (Lost) {
            /* The domain lost its power in the meantime: no camera block is
             * touched, and the next power-on finds the stock off state. */
            *L(MtkCamLeaseSpm, 0x35C) = 0x1112;
            *L(MtkCamLeaseSpm, 0x16C) &= ~(1u << 23); *L(MtkCamLeaseSpm, 0x170) &= ~(1u << 23);
        }
        M.LeaseRefused = 0;
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !S.Powered && !S.PowerStarted && !M.Hang && !M.Unprotected);
        for (I = Before; I < M.LogCount; I++) CHECK(!Lost || M.Log[I].Lease);
        CHECK(Lost || Find(0, MtkCamCamsys, 4, 5u, Before) != ~0u);
        CHECK((*L(MtkCamLeaseSpm, 0x35C) & 0x11F) == 0x112 && *L(MtkCamLeaseInfra, 0x2EC) == 0xF);
        CHECK(*L(MtkCamLeaseTopckgen, 0x030) & (1u << 23));
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk && !M.Hang && CamDomainOn());
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    }
    /* Only one of the two status bits: the blocks are not touched either. */
    Reset(); MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    *L(MtkCamLeaseSpm, 0x170) &= ~(1u << 23); Before = M.LogCount;
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !S.PowerStarted);
    for (I = Before; I < M.LogCount; I++) CHECK(M.Log[I].Lease);
    /* A status that reads all ones is no status. */
    Reset(); MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    M.LeaseBusError = 1; Before = M.LogCount;
    CHECK(MtkCamSocPowerOff(&S) == MtkCamIoError && S.Powered && S.PowerStarted && M.LogCount == Before);
    M.LeaseBusError = 0;
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
}

/* set_bus_protection (mtk-scpsys.c:427) and scpsys_bus_protect_enable (542). */
static void TestBusProtection(void)
{
    MTK_CAM_SOC S; unsigned Before, I, Sets;
    /* A set that does not take is repeated until the enable reads back. */
    Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    M.ProtectLost = 3; Before = M.LogCount;
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Unprotected && !M.Hang);
    for (I = Before, Sets = 0; I < M.LogCount; I++)
        Sets += M.Log[I].Lease && M.Log[I].Region == MtkCamLeaseInfra && M.Log[I].Offset == 0x2D4 && M.Log[I].Value == 0x5;
    CHECK(Sets == 4 && Find(1, MtkCamLeaseInfra, 0x2D4, 0xA, Before) != ~0u);
    /* Eleven sets at most, then one second for the acknowledge. No
     * acknowledge: the domain stays on with its bus open, as stock leaves
     * it, and the next call powers it off. */
    for (unsigned Step = 0; Step < 2; Step++) {
        Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        if (Step) M.ProtectNoAck = 0x8; else M.ProtectLost = 1000;
        Before = M.LogCount; M.DelayTotal = 0;
        CHECK(MtkCamSocPowerOff(&S) == MtkCamTimeout && S.Powered && S.PowerStarted && !M.Unprotected && !M.Hang);
        CHECK(S.FailedStage == MtkCamStagePowerOff && S.FailedStatus == MtkCamTimeout);
        CHECK(M.DelayTotal >= 1000000 && M.DelayTotal < 1001000);
        for (I = Before, Sets = 0; I < M.LogCount; I++)
            Sets += M.Log[I].Lease && M.Log[I].Region == MtkCamLeaseInfra && M.Log[I].Offset == 0x2D4;
        CHECK(Sets == (Step ? 2u : 11u));
        CHECK(*L(MtkCamLeaseInfra, 0x2D0) == 0 && CamDomainOn() && FindAny(1, MtkCamLeaseSpm, 0x35C, Before) == ~0u);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamInvalid);
        M.ProtectNoAck = 0; M.ProtectLost = 0;
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !S.PowerStarted && !M.Unprotected && !M.Hang);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    }
    /* An acknowledge missing after a start that never got the domain on:
     * the protection of a domain that is off stays. */
    Reset(); M.NeverOn = 1; MtkCamSocInitialize(&S, &Io);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamTimeout && !S.Powered && S.PowerStarted);
    M.NeverOn = 0; *L(MtkCamLeaseSpm, 0x35C) &= ~4u; M.ProtectNoAck = 0x1; *L(MtkCamLeaseInfra, 0x2EC) = 0xE;
    CHECK(MtkCamSocPowerOff(&S) == MtkCamTimeout && S.PowerStarted && *L(MtkCamLeaseInfra, 0x2D0) == 0xF && !M.Hang);
    M.ProtectNoAck = 0;
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !S.PowerStarted && !M.Unprotected);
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
        CHECK(!M.Hang && !M.Unprotected && (*L(MtkCamLeaseSpm, 0x35C) & 0x1F) == 0x12);
        CHECK(!(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)));
    }
    /* The same for power off: it ends at the failed step with its state
     * kept, and the next call finishes from wherever that was. */
    for (unsigned K = 1; ; K++) {
        Reset(); MtkCamSocInitialize(&S, &Io);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        M.FailWriteAt = K; M.Writes = 0;
        MTK_CAM_STATUS R = MtkCamSocPowerOff(&S);
        M.FailWriteAt = 0;
        CHECK(!M.Hang && !M.Unprotected);
        if (R == MtkCamOk) { CHECK(K == 16); break; }
        CHECK(R == MtkCamIoError && S.PowerStarted && S.FailedStage == MtkCamStagePowerOff);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamInvalid);
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !S.Powered && !S.PowerStarted && !M.Hang && !M.Unprotected);
        CHECK((*L(MtkCamLeaseSpm, 0x35C) & 0x11F) == 0x112 && !(*L(MtkCamLeaseSpm, 0x16C) & (1u << 23)));
        CHECK(*L(MtkCamLeaseInfra, 0x2EC) == 0xF && (*L(MtkCamLeaseTopckgen, 0x030) & (1u << 23)));
        CHECK((*Cr(MtkCamCamsys, 0) & 0x80DC5u) == 0x80DC5u);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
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
    MTK_CAM_STREAM T = {{0, 4}, 2104, 1560, 2640, 1080, 0x2B, 0, 0, 0};
    return T;
}

static void TestValidate(void)
{
    MTK_CAM_STREAM T = Stream4(), B;
    CHECK(MtkCamSocValidate(&T) == MtkCamOk);
    B = T; B.Route.Lanes = 3; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.Route.Lanes = 1; CHECK(MtkCamSocValidate(&B) == MtkCamOk);
    B = T; B.Route.Port = 3; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.TwoPixels = 2; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.SkipLeader = 1; CHECK(MtkCamSocValidate(&B) == MtkCamOk);
    B = T; B.SkipLeader = 2; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.GrabX = 4; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B = T; B.GrabX = 2; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B.GrabX = 8192u - B.Width; CHECK(MtkCamSocValidate(&B) == MtkCamOk);
    B.GrabX += 4u; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
    B.GrabX = UINT32_MAX - 3u; CHECK(MtkCamSocValidate(&B) == MtkCamInvalid);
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
    {0xD00, 7, 1}, {0xD04, 0x1000030F, 0x208}, {0xD08, 0x30000, 0}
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

/* Three synthetic camera trim words as returned by CAMS.CTRM. */
static void PackTrim(uint8_t D[MTK_CAM_CSI_TRIM_BYTES], const uint32_t Word[3])
{
    for (unsigned P = 0; P < 3; P++)
        for (unsigned B = 0; B < 4; B++) D[P * 4 + B] = (uint8_t)(Word[P] >> (8u * B));
}
#define TRIM(A2, A3, A4, B2, B3, B4) \
    ((uint32_t)(A2) << 27 | (A3) << 22 | (A4) << 17 | (B2) << 12 | (B3) << 7 | (B4) << 2 | 3u)

/* SeninfDrvImp::Efuse (0x5af70): a port whose word is not zero gets its six
 * codes, each in both fields of its register; the others keep 0x10. */
static void TestTrim(void)
{
    static const uint32_t Word[3] = {TRIM(1, 2, 3, 31, 0, 21), 0, TRIM(0, 0, 0, 0, 0, 9)};
    static const uint32_t None[3] = {0, 0, 0};
    static const uint8_t Code[3][6] = {{1, 2, 3, 31, 0, 21}, {16, 16, 16, 16, 16, 16}, {0, 0, 0, 0, 0, 9}};
    uint8_t D[MTK_CAM_CSI_TRIM_BYTES + 4]; MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4();
    Reset(); MtkCamSocInitialize(&S, &Io);
    PackTrim(D, Word);
    CHECK(!MtkCamSocSetCsiTrim(&S, NULL, MTK_CAM_CSI_TRIM_BYTES) && !MtkCamSocSetCsiTrim(&S, D, 0));
    CHECK(!MtkCamSocSetCsiTrim(&S, D, sizeof(D) - 8) && !MtkCamSocSetCsiTrim(&S, D, sizeof(D)));
    CHECK(!S.CsiTrim[0] && !S.CsiTrim[1] && !S.CsiTrim[2]);
    CHECK(MtkCamSocSetCsiTrim(&S, D, MTK_CAM_CSI_TRIM_BYTES));
    CHECK(S.CsiTrim[0] == Word[0] && S.CsiTrim[1] == 0 && S.CsiTrim[2] == Word[2]);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    for (unsigned Port = 0; Port < 3; Port++) {
        unsigned Phy = Port * 0x4000, First;
        for (unsigned I = 0; I < MtkCamRegionLength[MtkCamPhy]; I += 4) *Cr(MtkCamPhy, I) = GARBAGE;
        T.Route.Port = (uint8_t)Port; First = M.LogCount;
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
        for (unsigned I = 0; I < 6; I++) {
            unsigned O = Phy + (I / 3) * 0x1000 + 0x08 + 4 * (I % 3); uint32_t Other = I % 3 ? 0 : 0x44000000u;
            CHECK(*Cr(MtkCamPhy, O) == ((GARBAGE & ~(0x1F1Fu | (I % 3 ? 0 : 0x77030000u))) | Other | Code[Port][I] * 0x101u));
            /* after phyA_init of both halves, before the lane timing */
            if (Port != 1) CHECK(FindAny(0, MtkCamPhy, Phy + 0x101C, First) < Find(0, MtkCamPhy, O, *Cr(MtkCamPhy, O), First) &&
                Find(0, MtkCamPhy, O, *Cr(MtkCamPhy, O), First) < FindAny(0, MtkCamPhy, Phy + 0x2020, First));
        }
        CHECK(MtkCamSocStop(&S) == MtkCamOk);
    }
    PackTrim(D, None);
    CHECK(!MtkCamSocSetCsiTrim(&S, D, MTK_CAM_CSI_TRIM_BYTES) && S.CsiTrim[0] == Word[0]);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    CHECK(MtkCamSocSetCsiTrim(&S, D, MTK_CAM_CSI_TRIM_BYTES) && !S.CsiTrim[0] && !S.CsiTrim[1] && !S.CsiTrim[2]);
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
    /* The tablet delivered one leader line with the mux and the timing
     * generator agreeing. Claim the skew only on that full agreement and
     * never while the grab already starts on the second line. */
    S.CaptureErrors = MTK_CAM_SV_IMGO_ERROR;
    M.PacketCounters = (1561u << 16) | 1561u;
    *Cr(MtkCamSeninf, 0x2D30) = (1560u << 16) | 2104u;
    *Cr(MtkCamCamsv, 0x168) = (2104u << 16) | 1561u;
    CHECK(MtkCamSocNoFrame(&S) == MtkCamNoFrame && S.ExtraInputLine == 1);
    S.ExtraInputLine = 0;
    M.PacketCounters = (1561u << 16) | 1560u;
    CHECK(MtkCamSocNoFrame(&S) == MtkCamNoFrame && S.ExtraInputLine == 0);
    M.PacketCounters = (1561u << 16) | 1561u;
    CHECK(MtkCamSocStop(&S) == MtkCamOk);
    T.SkipLeader = 1;
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    S.CaptureErrors = MTK_CAM_SV_IMGO_ERROR;
    CHECK(MtkCamSocNoFrame(&S) == MtkCamNoFrame && S.ExtraInputLine == 0);
    M.PacketCounters = 0;
    CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
}

/* A reported leader line moves the vertical grab without changing the
 * output geometry. */
static void TestGrabShift(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4(); MTK_CAM_DMA_SAMPLE Sample;
    Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    T.SkipLeader = 1;
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    CHECK(MtkCamSocStartCapture(&S, 0x80000000u, &Sample) == MtkCamOk && S.Streaming);
    CHECK(*Cr(MtkCamCamsv, 0x13C) == (1u | ((T.Height + 1u) << 16)));
    CHECK(*Cr(MtkCamCamsv, 0x434) == T.Height - 1u);
    CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
}

/* A register that cannot be written is named by its offset. */
static void TestReceiverFault(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4();
    Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    unsigned First = M.LogCount;
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    unsigned PhyWrite = FindAny(0, MtkCamPhy, 0x04, First);
    CHECK(PhyWrite != ~0u);
    PhyWrite = PhyWrite - First + 1;
    CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk);

    for (unsigned K = 1; ; K++) {
        Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        M.FailWriteAt = K; M.Writes = 0;
        MTK_CAM_STATUS R = MtkCamSocStartReceiver(&S, &T);
        M.FailWriteAt = 0;
        if (R == MtkCamOk) { CHECK(K > 60); break; }
        CHECK(R == MtkCamIoError && S.FailedStatus == MtkCamIoError && S.FailedStage >= MtkCamStageCsiReset);
        CHECK(S.FailedStage <= MtkCamStageCamMux);
        if (K == PhyWrite) CHECK(S.FailedStage == MtkCamStagePhy && S.FailedValue == 0x04);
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
    {0x448, ~0u, 0}, {0x7B0, 1u << 31, 0}, {0x7C4, ~0u, ~0u}, {0x800, ~0u, 1}, {0x804, ~0u, 0x80000000 + 2640 * 1560},
    {0xA00, ~0u, 0x8C00}
};

static void TestCapture(void)
{
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4(); MTK_CAM_DMA_SAMPLE Sample;
    MTK_CAM_SOC_IO Fenced = Io;
    Fenced.Context = &S; Fenced.Fence = Fence;
    Reset(); MtkCamSocInitialize(&S, &Fenced); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    M.TgFrame = 77; FenceCalls = 0;
    CHECK(MtkCamSocStartCapture(&S, 0x80000000u, &Sample) == MtkCamInvalid);
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    unsigned Before = M.LogCount;
    CHECK(MtkCamSocStartCapture(&S, 0x80000008u, &Sample) == MtkCamInvalid);
    CHECK(MtkCamSocStartCapture(&S, 0xFFFF0000u, &Sample) == MtkCamInvalid);
    /* The image would fit below 4 GiB, its frame header would not. */
    CHECK(MtkCamSocStartCapture(&S, 0u - 2640u * 1560u, &Sample) == MtkCamInvalid);
    CHECK(MtkCamSocStartCapture(&S, 0, &Sample) == MtkCamInvalid);
    CHECK(MtkCamSocArm(&S, 0x80000000u, &Sample) == MtkCamInvalid && MtkCamSocQueue(&S, &Sample) == MtkCamInvalid);
    CHECK(M.LogCount == Before && !CamsvRuns());
    for (unsigned I = 0; I < 0x1000; I += 4) if (I != 0x16C) *Cr(MtkCamCamsv, I) = GARBAGE;
    CHECK(MtkCamSocStartCapture(&S, 0x80000000u, &Sample) == MtkCamOk && S.Streaming && Sample.Frame == 77);
    SAME(MtkCamCamsv, 0, StockCamsv);
    CHECK(CamsvRuns() && M.Queued == 1);
    /* Reset, program, enable the FBC and the DMA with its frame header
     * (0x10da90), queue the first buffer (0x1139cc), start. */
    {
        unsigned Rst = Find(0, MtkCamCamsv, 0x20, 4, Before), Fbc = Find(0, MtkCamCamsv, 0xA00, 0x8C00, Before);
        unsigned Base = FindAny(0, MtkCamCamsv, 0x420, Before), Inc = FindAny(0, MtkCamCamsv, 0x2C, Before);
        unsigned Imgo = Find(0, MtkCamCamsv, 0x10, *Cr(MtkCamCamsv, 0x10) & ~(1u << 30), Fbc);
        unsigned Fh = Find(0, MtkCamCamsv, 0x800, 1, Fbc);
        unsigned FhBase = FindAny(0, MtkCamCamsv, 0x804, Before);
        unsigned Commit = Find(0, MtkCamCamsv, 0x10, *Cr(MtkCamCamsv, 0x10), Imgo);
        unsigned Clock = FindAny(0, MtkCamCamsv, 0x30, Before);
        unsigned FbcReset = Find(0, MtkCamCamsv, 0xA00, 0x900u, Rst);
        CHECK(Clock < Rst && Rst < FbcReset && FbcReset < Fbc);
        CHECK(Fbc < Imgo && Fbc < Fh && Imgo < Base && Fh < FhBase && Base < FhBase && FhBase < Commit && Commit < Inc);
        CHECK(Find(0, MtkCamCamsv, 0x18, 0, Before) < Base);
        CHECK(Inc < Find(0, MtkCamCamsv, 0x18, 0x31871u, Before));
        CHECK(*Cr(MtkCamCamsv, 0x1C) == 0);
        CHECK(FindAny(0, MtkCamCamsv, 0x30, Inc) == ~0u && FindAny(0, MtkCamCamsv, 0x10, Inc) == ~0u);
        CHECK(Inc < Find(0, MtkCamCamsv, 0x134, *Cr(MtkCamCamsv, 0x134), Inc));
        CHECK(Find(0, MtkCamCamsv, 0x134, *Cr(MtkCamCamsv, 0x134), Inc) == M.LogCount - 1);
    }
    /* Queue the next buffer; the count and the frame counter. */
    CHECK(MtkCamSocArm(&S, 0x80400000u, &Sample) == MtkCamOk && *Cr(MtkCamCamsv, 0x420) == 0x80400000u && M.Queued == 2);
    CHECK(*Cr(MtkCamCamsv, 0x804) == 0x80400000u + 2640 * 1560);
    CHECK(MtkCamSocArm(&S, 0x80400001u, &Sample) == MtkCamInvalid && M.Queued == 2);
    CHECK(MtkCamSocArm(&S, 0u - 2640u * 1560u - 48u, &Sample) == MtkCamInvalid && M.Queued == 2);
    CamsvSof();
    CHECK(M.Latched == 0x80400000u && M.LatchedHeader == 0x80400000u + 2640 * 1560);
    CHECK(MtkCamSocQueue(&S, &Sample) == MtkCamOk && Sample.Fbc == 0x00020002u && Sample.Frame == 78);
    CamsvDone();
    CHECK(MtkCamSocQueue(&S, &Sample) == MtkCamOk && Sample.Fbc == 0x00010102u && Sample.Frame == 78);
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
    CHECK(MtkCamSocInterrupt(&S) == 0 && *Cr(MtkCamCamsv, 0x18) == 0x1871u);
    CHECK(S.MaskedErrors == 0x30000u && S.CaptureErrors == 0x30000u);
    *Cr(MtkCamCamsv, 0x1C) = (1u << 6) | (1u << 16);
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_SOF | MTK_CAM_IRQ_ERROR));
    CHECK(*Cr(MtkCamCamsv, 0x18) == 0x1871u);
    *Cr(MtkCamCamsv, 0x1C) = (1u << 6);
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_SOF));
    CHECK(!S.MaskedErrors && *Cr(MtkCamCamsv, 0x18) == 0x31871u);
    /* An overlapping stop must win over a clean SOF. */
    *Cr(MtkCamCamsv, 0x1C) = MTK_CAM_SV_IMGO_ERROR;
    CHECK(MtkCamSocInterrupt(&S) & MTK_CAM_IRQ_ERROR);
    *Cr(MtkCamCamsv, 0x18) = 0;
    *Cr(MtkCamCamsv, 0x1C) = 1u << 6;
    CHECK(MtkCamSocInterrupt(&S) & MTK_CAM_IRQ_SOF);
    CHECK(*Cr(MtkCamCamsv, 0x18) == 0);
    /* A status that cannot be read masks the source. */
    *Cr(MtkCamCamsv, 0x1C) = 0xFFFFFFFFu;
    CHECK(MtkCamSocInterrupt(&S) == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_PROGRESS_LOST) &&
          *Cr(MtkCamCamsv, 0x18) == 0);
    *Cr(MtkCamCamsv, 0x18) = 0x31871u;   /* as capture left it, for the stop below */
    CHECK(MtkCamSocPowerOff(&S) == MtkCamInvalid && FenceCalls == 0);
    M.TgBusyUs = 3000;
    *Cr(MtkCamCamsv, 0x1C) = (1u << 11);   /* latched just before the stop */
    CHECK(MtkCamSocStop(&S) == MtkCamOk && !S.Streaming);
    CHECK(FenceCalls == 1 && FenceStreaming == 0 && FenceIntEn == 0 && FenceStatus == 0);
    CHECK(!(*Cr(MtkCamCamsv, 0x134) & 1) && *Cr(MtkCamCamsv, 0x10) == 0 && *Cr(MtkCamCamsv, 0x18) == 0);
    CHECK(!(*Cr(MtkCamCamsv, 0x130) & 1) && *Cr(MtkCamCamsv, 0xA00) == 0 && *Cr(MtkCamSeninf, 0xA00) == 0);
    CHECK(!(*Cr(MtkCamCamsv, 0x800) & 1));
    /* Not capturing: the CAMSV is not read at all. */
    *Cr(MtkCamCamsv, 0x1C) = (1u << 6);
    CHECK(MtkCamSocInterrupt(&S) == 0 && *Cr(MtkCamCamsv, 0x1C) == (1u << 6));
    *Cr(MtkCamCamsv, 0x1C) = 0;
    CHECK(MtkCamSocArm(&S, 0x80000000u, &Sample) == MtkCamInvalid);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    /* Stock ISP_StopSVHW: neither a TG nor a DMA that never idles stops the
     * reset, CMOS off, clock and power steps. Stop reports the timeout. */
    for (unsigned Dma = 0; Dma < 2; Dma++) {
        Reset(); MtkCamSocInitialize(&S, &Io); CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk && MtkCamSocStartCapture(&S, 0x80000000u, &Sample) == MtkCamOk);
        if (Dma) M.DmaBusy = 1; else M.TgBusyUs = 1000000000u;
        Before = M.LogCount;
        CHECK(MtkCamSocStop(&S) == MtkCamTimeout && !S.Streaming);
        CHECK(S.DmaMayWrite == (int)Dma);
        CHECK(S.FailedStage == (Dma ? MtkCamStageCamsvReset : MtkCamStageStop));
        unsigned Trig = Find(0, MtkCamCamsv, 0x20, 1, Before), Rst = Find(0, MtkCamCamsv, 0x20, 4, Before);
        CHECK(Trig < Rst && Rst < Find(0, MtkCamCamsv, 0x20, 0, Rst) && *Cr(MtkCamCamsv, 0x20) == 0);
        CHECK(!(*Cr(MtkCamCamsv, 0x130) & 1) && !(*Cr(MtkCamPhy, 0) & 3));
        CHECK(*Cr(MtkCamCamsv, 0x10) == 0 && *Cr(MtkCamSeninf, 0xA00) == 0);
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !CamDomainOn() && !S.DmaMayWrite && !M.Hang);
        M.TgBusyUs = 0; M.DmaBusy = 0;
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk && MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
        CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk);
    }
}

static int AdvanceTgDuringAck;
static int ReadIrqProgress(void *Context, unsigned Region, unsigned Offset, uint32_t *Value)
{
    if (AdvanceTgDuringAck && Region == MtkCamCamsv && Offset == 0x1C) M.TgFrame++;
    return CamRead(Context, Region, Offset, Value);
}

static void TestPhasedCapture(void)
{
    MTK_CAM_SOC S;
    MTK_CAM_STREAM T = {{1, 4}, 1280u, 1568u, 1600u, 540u, 0x2Bu, 416u, 1, 0};
    MTK_CAM_DMA_SAMPLE Sample;

    Reset();
    CHECK(MtkCamSocInitialize(&S, &Io) == MtkCamOk && MtkCamSocPowerOn(&S) == MtkCamOk);
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    CHECK(MtkCamSocEnableCapture(&S) == MtkCamInvalid);
    unsigned Setup = M.LogCount;
    *Cr(MtkCamCamsv, 0x10) = 1u << 4;
    CHECK(MtkCamSocPrepareCapture(&S, 0x80000000u, &Sample) == MtkCamOk);
    CHECK(Find(0, MtkCamCamsv, 0x10, 0, Setup) <
          Find(0, MtkCamCamsv, 0x430, 1599u, Setup));
    CHECK(S.DmaPhase == MtkCamDmaArmed && !S.Streaming && M.Queued == 1);
    CHECK(!(*Cr(MtkCamCamsv, 0x134) & 1u) && !*Cr(MtkCamCamsv, 0x18));
    *Cr(MtkCamCamsv, 0x1C) = 1u << 12;
    CHECK(MtkCamSocInterrupt(&S) == 0 && *Cr(MtkCamCamsv, 0x1C) == (1u << 12));
    CHECK(MtkCamSocSampleProgress(&S, &Sample) == MtkCamInvalid);
    CHECK(MtkCamSocEnableCapture(&S) == MtkCamOk && S.Streaming && S.DmaPhase == MtkCamDmaRunning);
    CHECK(!*Cr(MtkCamCamsv, 0x1C) && (*Cr(MtkCamCamsv, 0x134) & 1u));
    CHECK(MtkCamSocSampleProgress(&S, &Sample) == MtkCamOk && Sample.Fbc == 0x00010001u);
    uint32_t Flags;
    S.Io.Read = ReadIrqProgress;
    *Cr(MtkCamCamsv, 0x1C) = 1u << 6;
    CHECK(MtkCamSocSampleInterrupt(&S, &Flags, &Sample) == MtkCamOk);
    CHECK(Flags == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_SOF) && Sample.Fbc == 0x00010001u && Sample.Frame == M.TgFrame);
    AdvanceTgDuringAck = 1;
    *Cr(MtkCamCamsv, 0x1C) = 1u << 12;
    CHECK(MtkCamSocSampleInterrupt(&S, &Flags, &Sample) == MtkCamTimeout);
    CHECK(Flags == (MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_DONE) && !*Cr(MtkCamCamsv, 0x1C));
    AdvanceTgDuringAck = 0;
    S.Io.Read = CamRead;
    M.FailWriteAt = 3;
    M.Writes = 0;
    CHECK(MtkCamSocArm(&S, 0x81000000u, &Sample) == MtkCamIoError && S.DmaPhase == MtkCamDmaPoisoned);
    M.FailWriteAt = 0;
    CHECK(MtkCamSocArm(&S, 0x82000000u, &Sample) == MtkCamInvalid);
    CHECK(MtkCamSocStop(&S) == MtkCamOk && S.DmaPhase == MtkCamDmaIdle && !M.Queued);
    CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
}

/* The physical rear reported RCNT=2 and FBC_CNT=2 in its first IRQ.
 * No extra submission during startup may reach a running viewfinder. */
static void TestFirstSubmission(void)
{
    const MTK_CAM_STREAM T = {{1, 4}, 1280u, 1568u, 1600u, 540u, 0x2Bu, 416u, 1, 0};
    for (unsigned Failure = 0; Failure < 4; ++Failure) {
        MTK_CAM_SOC S;
        MTK_CAM_DMA_SAMPLE Sample;
        Reset();
        CHECK(MtkCamSocInitialize(&S, &Io) == MtkCamOk && MtkCamSocPowerOn(&S) == MtkCamOk);
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
        M.QueueOnEnable = Failure == 0;
        M.DuplicateArm = Failure == 1;
        unsigned Setup = M.LogCount;
        if (Failure >= 2) {
            CHECK(MtkCamSocPrepareCapture(&S, 0x80000000u, &Sample) == MtkCamOk);
            CHECK(Sample.Fbc == 0x00010001u);
            M.FbcRead = Failure == 2 ? 2u : 0u;
            M.Queued = M.FbcRead;
            CHECK(MtkCamSocEnableCapture(&S) == MtkCamIoError);
        } else {
            CHECK(MtkCamSocPrepareCapture(&S, 0x80000000u, &Sample) == MtkCamIoError);
            CHECK(MtkCamSocEnableCapture(&S) == MtkCamInvalid);
        }
        CHECK(!S.Streaming && !CamsvRuns() && !*Cr(MtkCamCamsv, 0x18));
        CHECK(S.FailedStage == MtkCamStageCamsvPrime);
        CHECK(S.FailedValue == (Failure == 0 ? 0x00010001u : Failure == 3 ? 0u : 0x00020002u));
        CHECK(S.StartFbcValid == ((1u << (Failure < 2 ? Failure + 2u : 4u)) - 1u));
        if (Failure == 0) CHECK(FindAny(0, MtkCamCamsv, 0x2C, Setup) == ~0u);
        CHECK(MtkCamSocStop(&S) == MtkCamOk && !S.DmaMayWrite);
        CHECK(MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    }
}

static void TestDisabledFbc(void)
{
    MTK_CAM_SOC S;
    MTK_CAM_STREAM T = Stream4();
    MTK_CAM_DMA_SAMPLE Sample;
    Reset();
    CHECK(MtkCamSocInitialize(&S, &Io) == MtkCamOk && MtkCamSocPowerOn(&S) == MtkCamOk);
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
    CHECK(MtkCamSocStartCapture(&S, 0x80000000u, &Sample) == MtkCamOk);
    *Cr(MtkCamCamsv, 0xA00) &= ~(1u << 15);
    unsigned Before = M.LogCount;
    CHECK(MtkCamSocArm(&S, 0x80400000u, &Sample) == MtkCamIoError);
    CHECK(M.LogCount == Before && S.DmaPhase == MtkCamDmaPoisoned && S.DmaMayWrite);
    CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk);
}

static void TestReceiverCropCommit(void)
{
    const MTK_CAM_STREAM T = {{0, 2}, 1536u, 1224u, 1920u, 720u, 0x2Bu, 48u, 0, 0};
    for (unsigned Drop = 0; Drop < 2; ++Drop) {
        MTK_CAM_SOC S;
        Reset();
        CHECK(MtkCamSocInitialize(&S, &Io) == MtkCamOk && MtkCamSocPowerOn(&S) == MtkCamOk);
        M.ClearCropOnReset = 1;
        M.IgnoreMuxCrop = Drop;
        if (Drop) {
            CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamIoError);
            CHECK(S.FailedStage == MtkCamStageSeninfMux && S.FailedValue == 0xD28u);
            CHECK(!(*Cr(MtkCamSeninf, 0x410) & (1u << 5)));
        } else {
            CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
            CHECK((*Cr(MtkCamSeninf, 0xD28) & 0x0FFF0FFFu) == (197u << 16 | 6u));
        }
        CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
    }
}

static void TestUncommittedLayout(void)
{
    const MTK_CAM_STREAM T = Stream4();
    for (unsigned Commit = 0; Commit < 2; ++Commit) {
        MTK_CAM_SOC S;
        MTK_CAM_DMA_SAMPLE Sample;
        Reset();
        CHECK(MtkCamSocInitialize(&S, &Io) == MtkCamOk && MtkCamSocPowerOn(&S) == MtkCamOk);
        CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk);
        M.IgnoreDmaStride = !Commit;
        M.LoseStrideOnCommit = Commit;
        unsigned Setup = M.LogCount;
        CHECK(MtkCamSocPrepareCapture(&S, 0x80000000u, &Sample) == MtkCamIoError);
        CHECK(S.FailedStage == MtkCamStageCamsvPrime && S.FailedValue == 0x438u);
        CHECK(FindAny(0, MtkCamCamsv, 0x2C, Setup) == ~0u && !M.Queued);
        CHECK(!*Cr(MtkCamCamsv, 0x18) && !(*Cr(MtkCamCamsv, 0x134) & 1u));
        CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk && !M.Hang);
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
    MTK_CAM_SOC S; MTK_CAM_STREAM T = Stream4(); MTK_CAM_REGISTER R[MTK_CAM_SNAPSHOT_ENTRIES]; MTK_CAM_DMA_SAMPLE Sample;
    Reset(); MtkCamSocInitialize(&S, &Io);
    /* Unpowered: only the shared SoC pages are read. */
    MtkCamSocSnapshot(&S, R);
    CHECK(!M.Hang && Snap(R, 0x1000616C) == 1u << 21 && Snap(R, 0x100012EC) == 0xF && Snap(R, 0x1A000000) == ~0u);
    CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
    T.Route.Port = 2;
    CHECK(MtkCamSocStartReceiver(&S, &T) == MtkCamOk && MtkCamSocStartCapture(&S, 0x80000000u, &Sample) == MtkCamOk);
    *Cr(MtkCamCamsv, 0x1C) = 1u << 11;
    MtkCamSocSnapshot(&S, R);
    CHECK((Snap(R, 0x1000616C) >> 23 & 1) && Snap(R, 0x10000060) == *L(MtkCamLeaseTopckgen, 0x060));
    CHECK(Snap(R, 0x1A000000) == *Cr(MtkCamCamsys, 0) && Snap(R, 0x1A001398) == 0x200u);
    CHECK((Snap(R, 0x11C80000 + 0x8000) & 3) == 3 && (Snap(R, 0x11C80000 + 0x9000) & 3) == 3);
    CHECK(Snap(R, 0x11C80000 + 0xA020) == *Cr(MtkCamPhy, 0xA020));
    CHECK((Snap(R, 0x1A004000 + 0x068) & 3) == 1 && Snap(R, 0x1A008000 + 0xA00) == 0xF && Snap(R, 0x1A004404) == 4u << 8);
    CHECK(Snap(R, 0x1A092420) == 0x80000000u && Snap(R, 0x1A092A04) == 0x00010001u);
    CHECK(*Cr(MtkCamCamsv, 0x1C) == 1u << 11); /* read-to-clear status untouched */
    CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk);
}

static void TestT70ImgoLayouts(void)
{
    static const MTK_CAM_STREAM Streams[] = {
        {{0, 2}, 1632, 1224, 2048, 720, 0x2B, 0, 0, 0},
        {{1, 4}, 2112, 1568, 2640, 900, 0x2B, 0, 0, 0}
    };
    static const uint32_t LineBytesExpected[] = {2040, 2640};
    MTK_CAM_REGISTER R[MTK_CAM_SNAPSHOT_ENTRIES];

    for (unsigned I = 0; I < sizeof(Streams) / sizeof(Streams[0]); ++I) {
        MTK_CAM_SOC S;
        MTK_CAM_DMA_SAMPLE Sample;
        const MTK_CAM_STREAM *T = &Streams[I];
        Reset();
        CHECK(MtkCamSocInitialize(&S, &Io) == MtkCamOk);
        CHECK(MtkCamSocPowerOn(&S) == MtkCamOk);
        CHECK(MtkCamSocStartReceiver(&S, T) == MtkCamOk);
        CHECK(MtkCamSocStartCapture(&S, 0x80000000u, &Sample) == MtkCamOk);
        MtkCamSocSnapshot(&S, R);

        CHECK(Snap(R, 0x1A092014u) == 1u && Snap(R, 0x1A09204Cu) == 0x49u);
        CHECK(Snap(R, 0x1A092138u) == T->Width << 16 && Snap(R, 0x1A09213Cu) == T->Height << 16);
        CHECK(Snap(R, 0x1A092430u) == LineBytesExpected[I] - 1u);
        CHECK(Snap(R, 0x1A092434u) == T->Height - 1u);
        CHECK(Snap(R, 0x1A092438u) == (0x08070000u | T->Stride));
        CHECK(Snap(R, 0x1A09243Cu) == 0x80000080u);
        CHECK(Snap(R, 0x1A092440u) == 0x00400030u);
        CHECK(Snap(R, 0x1A092444u) == 0x00200010u);
        CHECK(Snap(R, 0x1A092428u) == 0 && Snap(R, 0x1A092448u) == 0);
        CHECK(Snap(R, 0x1A092800u) == 1u);
        CHECK(Snap(R, 0x1A092804u) == 0x80000000u + T->Stride * T->Height);
        CHECK(MtkCamSocStop(&S) == MtkCamOk && MtkCamSocPowerOff(&S) == MtkCamOk);
    }
}

static void TestLargeCamsvBandwidth(void)
{
    const MTK_CAM_STREAM Rear = {{1, 4}, 2112, 1568, 2640, 900, 0x2B, 0, 0, 0};
    MTK_CAM_SOC_IO Large = Io;
    MTK_CAM_SOC Soc;
    MTK_CAM_REGISTER Reg[MTK_CAM_SNAPSHOT_ENTRIES];
    MTK_CAM_DMA_SAMPLE Sample;

    Large.Camsv = MtkCamsv4;
    Reset();
    M.Camsv = MtkCamsv4; M.SensorPort = 1; M.SensorWc = 2640;
    CHECK(MtkCamSocInitialize(&Soc, &Large) == MtkCamOk);
    CHECK(MtkCamSocPowerOn(&Soc) == MtkCamOk);
    CHECK(MtkCamSocStartReceiver(&Soc, &Rear) == MtkCamOk);
    CHECK(MtkCamSocStartCapture(&Soc, 0x80000000u, &Sample) == MtkCamOk);
    CHECK(CamsvRuns());
    M.Camsv = MtkCamsv2;
    CHECK(!CamsvRuns());
    M.Camsv = MtkCamsv4;
    MtkCamSocSnapshot(&Soc, Reg);
    CHECK((Snap(Reg, 0x1A004410u) & (1u << 7)) != 0);
    CHECK(Snap(Reg, 0x1A094430u) == 2639u && Snap(Reg, 0x1A094434u) == 1567u);
    CHECK(Snap(Reg, 0x1A094438u) == (0x08070000u | 2640u));
    CHECK(Snap(Reg, 0x1A09443Cu) == 0x80000500u);
    CHECK(Snap(Reg, 0x1A094440u) == 0x028001E0u);
    CHECK(Snap(Reg, 0x1A094444u) == 0x014000A0u);
    CHECK(Snap(Reg, 0x1A094804u) == 0x80000000u + 2640u * 1568u);
    CHECK(MtkCamSocStop(&Soc) == MtkCamOk && !(*Cr(MtkCamSeninf, 0x410u) & (1u << 7)));
    CHECK(MtkCamSocPowerOff(&Soc) == MtkCamOk);
}

static void TestMainReceiver(void)
{
    const MTK_CAM_STREAM Stream = {{1, 4}, 2112, 1568, 2640, 900, 0x2b, 0, 1, 0};
    MTK_CAM_SOC Soc;
    MTK_CAM_DMA_SAMPLE Sample;
    MTK_CAM_REGISTER Registers[MTK_CAM_SNAPSHOT_ENTRIES];

    for (unsigned Tg = 1; Tg <= 2; ++Tg) {
        Reset();
        CHECK(MtkCamSocInitialize(&Soc, &Io) == MtkCamOk);
        CHECK(MtkCamSocPowerOnMain(&Soc, 3) == MtkCamInvalid);
        M.SensorPort = 1;
        M.SensorWc = 2640;
        CHECK(MtkCamSocPowerOnMain(&Soc, Tg) == MtkCamOk && Soc.MainIsp);
        CHECK((*Cr(MtkCamLarb, 0x380 + 4*6) & 1u) != 0); /* old bypass untouched */
        CHECK(MtkCamSocStartReceiver(&Soc, &Stream) == MtkCamOk);
        CHECK(Soc.ReceiverMux == Tg - 1u);
        CHECK((*Cr(MtkCamSeninf, 0x410) & 0x23u) == (1u << (Tg - 1u)));
        CHECK(MtkCamSocPrepareCapture(&Soc, 0x80000000u, &Sample) == MtkCamInvalid);
        MtkCamSocSnapshot(&Soc, Registers);
        CHECK(Snap(Registers, 0x1A092014u) == 0xFFFFFFFFu && !M.Hang);
        CHECK(MtkCamSocStop(&Soc) == MtkCamOk && !(*Cr(MtkCamSeninf, 0x410) & 3u));

        /* The common parent cannot be gated with a raw child still on. */
        uint32_t Child = 1u << (23u + Tg);
        *L(MtkCamLeaseSpm, 0x16C) |= Child;
        unsigned Before = M.LogCount;
        CHECK(MtkCamSocPowerOff(&Soc) == MtkCamInvalid && M.LogCount == Before && Soc.Powered);
        *L(MtkCamLeaseSpm, 0x16C) &= ~Child;
        CHECK(MtkCamSocPowerOff(&Soc) == MtkCamOk && !M.Hang);
    }
}

static void TestSharedMain(void)
{
    MTK_CAM_SOC A, B;
    MTK_CAM_STREAM Front = {{0, 4}, 2104, 1560, 2640, 1080, 0x2b, 0, 0, 0};
    MTK_CAM_STREAM Rear = {{1, 4}, 2112, 1568, 2640, 900, 0x2b, 0, 1, 0};
    Reset();
    MTK_CAM_SOC_IO IoA = Io, IoB = Io; IoB.Context = &B;
    CHECK(MtkCamSocInitialize(&A, &IoA) == MtkCamOk);
    CHECK(MtkCamSocInitialize(&B, &IoB) == MtkCamOk);
    CHECK(MtkCamSocLinkMain(&A, &B) == MtkCamOk);
    CHECK(MtkCamSocLinkMain(&A, &B) == MtkCamInvalid);
    CHECK(MtkCamSocPowerOnMain(&A, 1) == MtkCamOk);
    unsigned Writes = M.LogCount, GateWrite = 0;
    for (unsigned I = 0; I < Writes; ++I)
        if (!M.Log[I].Lease && M.Log[I].Region == MtkCamCamsys && M.Log[I].Offset == 8u)
            GateWrite = I + 1u;
    CHECK(GateWrite != 0);
    CHECK(MtkCamSocPowerOnMain(&B, 2) == MtkCamOk && M.LogCount == Writes);
    CHECK(MtkCamSocStartReceiver(&A, &Front) == MtkCamOk);
    MTK_CAM_STREAM Clash = Rear; Clash.Route.Port = 0;
    CHECK(MtkCamSocStartReceiver(&B, &Clash) == MtkCamInvalid);
    CHECK(MtkCamSocStartReceiver(&B, &Rear) == MtkCamOk);
    M.FailWriteAt = 1; M.Writes = 0;
    CHECK(MtkCamSocStop(&A) == MtkCamIoError && A.Stream.Route.Port == 0);
    CHECK(MtkCamSocPowerOff(&A) == MtkCamInvalid && A.PowerStarted);
    M.FailWriteAt = 0;
    CHECK(MtkCamSocStop(&A) == MtkCamOk);
    CHECK(*Cr(MtkCamSeninf, 0x2000u + 0xA00u) == 0xFu);
    CHECK(*Cr(MtkCamSeninf, 0x410u) & (1u << 1));
    *L(MtkCamLeaseSpm, 0x16c) |= (1u << 24) | (1u << 25);
    *L(MtkCamLeaseSpm, 0x170) |= (1u << 24) | (1u << 25);
    CHECK(MtkCamSocPowerOff(&A) == MtkCamInvalid && A.PowerStarted && CamDomainOn());
    *L(MtkCamLeaseSpm, 0x16c) &= ~(1u << 24);
    *L(MtkCamLeaseSpm, 0x170) &= ~(1u << 24);
    CHECK(MtkCamSocPowerOff(&A) == MtkCamOk && CamDomainOn());
    *L(MtkCamLeaseSpm, 0x16c) &= ~(1u << 25);
    *L(MtkCamLeaseSpm, 0x170) &= ~(1u << 25);
    CHECK(MtkCamSocStop(&B) == MtkCamOk);
    CHECK(MtkCamSocPowerOff(&B) == MtkCamOk && !CamDomainOn() && !M.Hang);

    /* Reverse order: the former joiner can outlive the initial owner. */
    Reset();
    CHECK(MtkCamSocInitialize(&A, &IoA) == MtkCamOk);
    CHECK(MtkCamSocInitialize(&B, &IoB) == MtkCamOk);
    CHECK(MtkCamSocLinkMain(&A, &B) == MtkCamOk);
    CHECK(MtkCamSocPowerOnMain(&B, 2) == MtkCamOk);
    CHECK(MtkCamSocPowerOnMain(&A, 1) == MtkCamOk);
    CHECK(MtkCamSocStartReceiver(&B, &Rear) == MtkCamOk);
    CHECK(MtkCamSocStop(&B) == MtkCamOk);
    CHECK(MtkCamSocPowerOff(&B) == MtkCamOk && CamDomainOn());
    CHECK(MtkCamSocStartReceiver(&A, &Front) == MtkCamOk);
    CHECK(MtkCamSocStop(&A) == MtkCamOk);
    CHECK(MtkCamSocPowerOff(&A) == MtkCamOk && !CamDomainOn() && !M.Hang);

    /* A powered parent with a failed clock setup is not shareable yet. */
    Reset();
    CHECK(MtkCamSocInitialize(&A, &IoA) == MtkCamOk);
    CHECK(MtkCamSocInitialize(&B, &IoB) == MtkCamOk);
    CHECK(MtkCamSocLinkMain(&A, &B) == MtkCamOk);
    M.FailWriteAt = GateWrite;
    CHECK(MtkCamSocPowerOnMain(&A, 1) == MtkCamIoError && A.Powered && !A.MainParentReady);
    CHECK(MtkCamSocPowerOnMain(&B, 2) == MtkCamInvalid && !B.PowerStarted);
    M.FailWriteAt = 0;
    CHECK(MtkCamSocPowerOff(&A) == MtkCamOk && !CamDomainOn());
    CHECK(MtkCamSocPowerOnMain(&B, 2) == MtkCamOk);
    CHECK(MtkCamSocPowerOff(&B) == MtkCamOk && !CamDomainOn() && !M.Hang);
}

int main(void)
{
    TestSharedMain();
    TestMainReceiver();
    TestLargeCamsvBandwidth();
    TestPowerOn(); TestPowerOffLeftover(); TestBusProtection(); TestPowerFailures(); TestMclk(); TestValidate();
    TestReceiver(); TestTrim(); TestReceiverFault(); TestNoFrame(); TestGrabShift(); TestCapture(); TestPhasedCapture(); TestFirstSubmission(); TestDisabledFbc(); TestReceiverCropCommit(); TestUncommittedLayout();
    TestSnapshot(); TestT70ImgoLayouts();
    printf("camera SoC: %u checks passed\n", Checks);
    return 0;
}
