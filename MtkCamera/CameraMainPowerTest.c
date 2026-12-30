/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraMainPower.h"
#include <stdio.h>

static unsigned Checks, Failures;
#define CHECK(X) do { ++Checks; if (!(X)) { ++Failures; fprintf(stderr, "%u: %s\n", __LINE__, #X); } } while (0)

typedef struct {
    MTK_CAM_MAIN_ENGINE Engine;
    uint32_t Status1;
    uint32_t Status2;
    uint32_t Domain;
    uint32_t Clamp;
    uint32_t Gates;
    uint32_t RawReset;
    uint32_t LarbPort[3];
    uint32_t RejectPort;
    unsigned Writes;
    unsigned Wait;
    int FailSecond;
    int FailGate;
    int HoldClamp;
    int ResetPulsed;
} MODEL;

static uint32_t Mask(const MODEL *M) { return 1u << (24 + (unsigned)M->Engine); }
static uint32_t Port(const MODEL *M) { return 1u << (2 + (unsigned)M->Engine); }

static MODEL Model(MTK_CAM_MAIN_ENGINE Engine)
{
    return (MODEL){.Engine = Engine, .Status1 = 1u << 23, .Status2 = 1u << 23,
        .Domain = 0x1112, .Clamp = 0x8u << (Engine == MtkCamMainB ? 1 : 0), .Gates = 7,
        .LarbPort = {0x40001200, 0x13572468, 0x10100030}};
}

static int Read(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset, uint32_t *Value)
{
    const MODEL *M = Context;
    if (Region == MtkCamMainSpm) {
        if (Offset == 0x16c) *Value = M->Status1;
        else if (Offset == 0x170) *Value = M->Status2;
        else if (Offset == 0x360 + 4u * (unsigned)M->Engine) *Value = M->Domain;
        else return 1;
    } else if (Region == MtkCamMainLarb && ((M->Status1 & M->Status2) & Mask(M))) {
        if (Offset != 0x380 && Offset != 0x388) return 1;
        *Value = M->LarbPort[(Offset - 0x380u) / 4u];
    } else if (Region == MtkCamMainSmiCommon && Offset == 0x3c0) {
        *Value = M->Clamp;
    } else if (Region == MtkCamMainRawClock && ((M->Status1 & M->Status2) & Mask(M))) {
        if (Offset == 0) *Value = M->Gates;
        else if (Offset == 0xc) *Value = M->RawReset;
        else return 1;
    } else return 1;
    return 0;
}

static int Write(void *Context, MTK_CAM_MAIN_POWER_REGION Region, uint32_t Offset, uint32_t Value)
{
    MODEL *M = Context;
    ++M->Writes;
    if (Region == MtkCamMainSmiCommon) {
        CHECK(Value == Port(M));
        if (Offset == 0x3c4) M->Clamp |= Value;
        else if (Offset == 0x3c8) {
            CHECK(M->Gates == 0 && M->ResetPulsed && !(M->Domain & 0x1100));
            if (!M->HoldClamp) M->Clamp &= ~Value;
        } else return 1;
    } else if (Region == MtkCamMainLarb) {
        CHECK((M->Status1 & M->Status2 & Mask(M)) != 0 && !M->Gates);
        CHECK(Offset == 0x380 || Offset == 0x388);
        if (Offset == M->RejectPort) return 1;
        M->LarbPort[(Offset - 0x380u) / 4u] = Value;
    } else if (Region == MtkCamMainRawClock) {
        CHECK((M->Status1 & M->Status2 & Mask(M)) != 0 && (M->Clamp & Port(M)));
        if (Offset == 8) {
            CHECK(Value == 7 && (M->Domain & 0x1f) == 0x0d);
            if (M->FailGate) return 1;
            M->Gates &= ~Value;
        } else if (Offset == 4) {
            CHECK(Value == 7 && (M->Domain & 0x1100) == 0x1100);
            M->Gates |= Value;
        } else if (Offset == 0xc) {
            CHECK(!M->Gates && (Value == 1 || M->RawReset == 1));
            M->RawReset = Value;
            if (!Value) M->ResetPulsed = 1;
        } else return 1;
    } else return 1;
    return 0;
}

static int WriteDomain(void *Context, MTK_CAM_MAIN_ENGINE Engine, uint32_t Value)
{
    MODEL *M = Context;
    uint32_t DomainMask = Mask(M);
    ++M->Writes;
    CHECK(Engine == M->Engine && (M->Clamp & Port(M)));
    CHECK(!((Value ^ M->Domain) & ~0x11fu));
    if ((Value & 8u) && !(M->Domain & 8u)) CHECK(M->Wait >= 50 && (M->Status1 & DomainMask));
    if ((M->Domain & 0x100) && !(Value & 0x100)) CHECK(M->Gates == 0);
    if ((M->Domain & 4u) && !(Value & 4u)) CHECK((M->Gates & 7u) == 7u && (Value & 0x12) == 0x12);
    M->Domain = (Value & ~0x1000u) | ((Value & 0x100u) << 4);
    M->Status1 = (M->Status1 & ~DomainMask) | ((Value & 4u) ? DomainMask : 0);
    M->Status2 = (M->Status2 & ~DomainMask) | ((Value & 8u) && !M->FailSecond ? DomainMask : 0);
    return 0;
}

static void Delay(void *Context, unsigned Us) { ((MODEL *)Context)->Wait += Us; }

static MTK_CAM_MAIN_POWER Initialize(MODEL *M)
{
    MTK_CAM_MAIN_POWER P;
    const MTK_CAM_MAIN_POWER_IO Io = {M, Read, Write, WriteDomain, Delay};
    CHECK(MtkCamMainPowerInitialize(&P, M->Engine, &Io) == MtkCamOk);
    return P;
}

static void TestPower(void)
{
    for (unsigned I = 0; I < 2; ++I) {
        MODEL M = Model((MTK_CAM_MAIN_ENGINE)I);
        MTK_CAM_MAIN_POWER P = Initialize(&M);
        uint32_t Other = M.Clamp;
        CHECK(MtkCamMainPowerOn(&P) == MtkCamOk && P.Owned && P.Online && P.ClockTouched);
        CHECK(M.Gates == 0 && M.Clamp == Other && M.Domain == 0x0d);
        unsigned Writes = M.Writes;
        CHECK(MtkCamMainPowerOff(&P, 0) == MtkCamInvalid && M.Writes == Writes && P.Online);
        CHECK(MtkCamMainPowerOff(&P, 1) == MtkCamOk && !P.Online && !P.Owned && !P.ClockTouched);
        CHECK(M.Gates == 7 && M.Clamp == (Other | Port(&M)) && M.Domain == 0x1112);
    }
}

static void TestDmaPorts(void)
{
    for (unsigned Case = 0; Case < 3; ++Case) {
        MODEL M = Model(Case == 0 ? MtkCamMainA : MtkCamMainB);
        MTK_CAM_MAIN_POWER P = Initialize(&M);
        CHECK(MtkCamMainRouteDma(&P) == MtkCamInvalid && M.Writes == 0);
        CHECK(MtkCamMainPowerOn(&P) == MtkCamOk);
        if (Case == 2) M.RejectPort = 0x388;
        CHECK(MtkCamMainRouteDma(&P) == (Case == 2 ? MtkCamIoError : MtkCamOk));
        CHECK(P.PortsModified == 3 && M.LarbPort[0] == 0x4000aa01u &&
              M.LarbPort[1] == 0x13572468u);
        CHECK(M.LarbPort[2] == (Case == 2 ? 0x10100030u : 0x1010aa31u));
        CHECK(MtkCamMainRouteDma(&P) == MtkCamInvalid);
        CHECK(MtkCamMainPowerOff(&P, 0) == MtkCamInvalid && P.PortsModified == 3 && P.Online);
        if (Case == 2) {
            CHECK(MtkCamMainPowerOff(&P, 1) == MtkCamIoError);
            CHECK(P.PortsModified == 2 && P.Owned && P.ClockTouched && !P.Online);
            M.RejectPort = 0;
        }
        M.LarbPort[0] |= 4;
        CHECK(MtkCamMainPowerOff(&P, 1) == MtkCamOk && !P.PortsModified && !P.Owned);
        CHECK(M.LarbPort[0] == 0x40001204u && M.LarbPort[1] == 0x13572468u &&
              M.LarbPort[2] == 0x10100030u);
    }
}

static void TestFailure(void)
{
    for (unsigned Case = 0; Case < 5; ++Case) {
        MODEL M = Model(MtkCamMainA);
        MTK_CAM_MAIN_POWER P = Initialize(&M);
        if (Case == 0) M.Status2 = 0;
        if (Case == 1) M.Status1 |= Mask(&M);
        if (Case == 2) M.FailSecond = 1;
        if (Case == 3) M.FailGate = 1;
        if (Case == 4) M.HoldClamp = 1;
        MTK_CAM_STATUS Expected = Case < 2 ? MtkCamInvalid :
            Case == 3 ? MtkCamIoError : MtkCamTimeout;
        CHECK(MtkCamMainPowerOn(&P) == Expected && !P.Online && !P.Owned);
        if (Case < 2) CHECK(!M.Writes);
        else CHECK(M.Writes && !(Mask(&M) & (M.Status1 | M.Status2)) && (M.Clamp & Port(&M)));
    }
}

int main(void)
{
    TestPower();
    TestFailure();
    TestDmaPorts();
    if (Failures) return 1;
    printf("camera main ISP raw power: %u checks passed\n", Checks);
    return 0;
}
