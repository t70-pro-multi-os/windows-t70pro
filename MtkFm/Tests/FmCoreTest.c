/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Protocol core tests against the receiver model in FmMock.c. Built for the
 * build host (with sanitizers) and into the ARM64 driver test image, so no
 * C library is used here.
 */
#include "FmMock.h"
#include "FmCoreTest.h"

unsigned FmCoreTestAssertions;
static unsigned Failure;
#define CHECK(X) do { FmCoreTestAssertions++; if (!(X) && !Failure) Failure = __LINE__; } while (0)

typedef struct {
    FM_MOCK *M;
    uint64_t Ms;
    uint32_t UsCarry;
    uint32_t MsPerWrite;
    uint32_t MaxChunk, Writes, ReadSplit;
    uint32_t ResetAtWrite;
    FM_STATUS RestoreError;
    int Reset;
    uint32_t CancelAtMs;
    uint8_t Present;         /* bit N: vN patch and coefficients exist */
    uint8_t CoeffMissing;    /* bit N: vN coefficients missing */
    uint8_t Oversize;
    uint32_t Loads;
    char LastName[32];
    FM_STAGE Stages[32];
    uint32_t StageCount;
} TLINK;

static FM_MOCK Mock;
static FM_CORE Core;
static TLINK Link;

/* ---- helpers --------------------------------------------------------------- */

static void Fill(void *P, uint8_t V, uint32_t N) { uint8_t *B = P; while (N--) *B++ = V; }
static int Same(const uint8_t *A, const uint8_t *B, uint32_t N) { while (N--) if (*A++ != *B++) return 0; return 1; }
static int SameText(const char *A, const char *B) { while (*A && *A == *B) { A++; B++; } return *A == *B; }
static uint32_t Hex(const char *Text, uint8_t *Out, uint32_t Capacity)
{
    uint32_t N = 0;
    while (Text[0] && Text[1] && N < Capacity) {
        uint8_t V = 0; int I;
        for (I = 0; I < 2; I++) {
            char C = Text[I];
            V = (uint8_t)(V << 4 | (C <= '9' ? C - '0' : (C | 0x20) - 'a' + 10));
        }
        Out[N++] = V; Text += 2;
    }
    return N;
}
/* The logged packet at Offset equals the hex text. */
static int Packet(int32_t Offset, const char *Text)
{
    uint8_t Want[160];
    uint32_t N = Hex(Text, Want, sizeof(Want));
    if (Offset < 0 || (uint32_t)Offset + N > Mock.LogLength) return 0;
    return Same(Mock.Log + Offset, Want, N) && (4U + (Mock.Log[Offset + 2] | (Mock.Log[Offset + 3] << 8))) == N;
}

/* ---- link ---------------------------------------------------------------------- */

static FM_STATUS TWrite(void *C, const uint8_t *D, uint32_t N)
{
    TLINK *T = C;
    if (T->Reset || (T->ResetAtWrite && T->Writes + 1 >= T->ResetAtWrite)) { T->Reset = 1; return FmReset; }
    /* Restoring the I2S path writes 0xF9AB to receiver register 0x9B. */
    if (T->RestoreError && N == 7 && D[1] == 4 && D[4] == 0x9B && D[5] == 0xAB && D[6] == 0xF9)
        return T->RestoreError;
    CHECK(N && N <= Core.Link.MaxWrite);
    if (N > T->MaxChunk) T->MaxChunk = N;
    T->Writes++;
    T->Ms += T->MsPerWrite;
    FmMockWrite(T->M, D, N);
    return FmOk;
}
static FM_STATUS TRead(void *C, uint8_t *D, uint32_t Cap, uint32_t Timeout, uint32_t *Got)
{
    TLINK *T = C;
    if (T->Reset) return FmReset;
    CHECK(Timeout > 0 && Timeout <= 6000);
    *Got = FmMockRead(T->M, D, T->ReadSplit && T->ReadSplit < Cap ? T->ReadSplit : Cap);
    if (*Got) return FmOk;
    T->Ms += Timeout;
    return FmTimeout;
}
static void TDelay(void *C, uint32_t Us)
{
    TLINK *T = C;
    T->UsCarry += Us;
    T->Ms += T->UsCarry / 1000U;
    T->UsCarry %= 1000U;
}
static uint64_t TNow(void *C) { return ((TLINK *)C)->Ms; }
static int TCancelled(void *C) { TLINK *T = C; return T->CancelAtMs && T->Ms >= T->CancelAtMs; }
static void TStage(void *C, FM_STAGE S) { TLINK *T = C; if (T->StageCount < 32) T->Stages[T->StageCount++] = S; }
static FM_STATUS TLoad(void *C, const char *Name, uint8_t *B, uint32_t Cap, uint32_t *Length)
{
    TLINK *T = C;
    uint32_t I, V, Coeff, Size;
    char Expect[32];
    T->Loads++;
    for (I = 0; I < 31 && Name[I]; I++) T->LastName[I] = Name[I];
    T->LastName[I] = 0;
    /* mt66Xd_fm_vN_patch.bin / _coeff.bin */
    V = (uint32_t)(Name[11] - '0');
    Coeff = Name[13] == 'c';
    {
        const char *Tail = Coeff ? "_coeff.bin" : "_patch.bin";
        uint32_t J = 0;
        const char *Head = T->M->Adie == 0x6635 ? "mt6635_fm_v" : "mt6631_fm_v";
        for (I = 0; Head[I]; I++) Expect[J++] = Head[I];
        Expect[J++] = (char)('0' + V);
        for (I = 0; Tail[I]; I++) Expect[J++] = Tail[I];
        Expect[J] = 0;
    }
    CHECK(SameText(Name, Expect));
    if (!(T->Present & (1U << V)) || (Coeff && (T->CoeffMissing & (1U << V)))) return FmNoFirmware;
    if (T->Oversize) return FmBadFirmware;
    Size = Coeff ? T->M->CoeffLength : T->M->PatchLength;
    CHECK(Size <= Cap);
    for (I = 0; I < Size; I++) B[I] = FmMockFirmwareByte((int)Coeff, V, I);
    *Length = Size;
    return FmOk;
}

static FM_LINK Callbacks(uint32_t MaxWrite)
{
    FM_LINK L;
    Fill(&L, 0, sizeof(L));
    L.Context = &Link; L.MaxWrite = MaxWrite;
    L.Write = TWrite; L.Read = TRead; L.Delay = TDelay; L.NowMs = TNow;
    L.LoadFile = TLoad; L.Cancelled = TCancelled; L.Stage = TStage;
    return L;
}

static FM_STATUS Setup(uint16_t Adie, uint32_t MaxWrite)
{
    FM_LINK L = Callbacks(MaxWrite);
    FmMockInit(&Mock, Adie);
    Fill(&Link, 0, sizeof(Link));
    Link.M = &Mock; Link.Ms = 1000; Link.Present = 0x2;
    return FmCoreInit(&Core, &L, Adie, 5, 6);
}

static FM_STATUS Up(uint16_t Adie)
{
    FM_STATUS S = Setup(Adie, 1996);
    if (S == FmOk) S = FmCorePowerUp(&Core, 0);
    return S;
}

static void AddStations(void)
{
    FmMockAddStation(&Mock, 9010, -200, 1);
    FmMockAddStation(&Mock, 10170, -150, 0);
}

/* ---- tests --------------------------------------------------------------------- */

static void TestInit(void)
{
    FM_LINK L = Callbacks(1996);
    CHECK(FmCoreInit(&Core, &L, 0x6632, 5, 6) == FmInvalid);
    CHECK(FmCoreInit(&Core, &L, 0x6635, 5, 2) == FmInvalid);
    L.Read = 0;
    CHECK(FmCoreInit(&Core, &L, 0x6635, 5, 6) == FmInvalid);
    L = Callbacks(0);
    CHECK(FmCoreInit(&Core, &L, 0x6635, 5, 6) == FmInvalid);
    CHECK(Setup(0x6631, 1996) == FmOk);
    CHECK(FmCoreTune(&Core, 8750) == FmNotPowered);
    CHECK(FmCoreSetMute(&Core, 1) == FmNotPowered);
    CHECK(Mock.Commands == 0);
}

static void TestPowerUp(uint16_t Adie)
{
    static const FM_STAGE Order[] = {FmStageClock, FmStageRom, FmStagePatch, FmStageCoeff, FmStageDigital, FmStageAudio, FmStageReady};
    uint32_t I;
    CHECK(Up(Adie) == FmOk);
    CHECK(!Mock.Errors && Mock.Clocked && Mock.DigitalDone && Core.Powered);
    CHECK(Mock.Commands == 44 && Link.Writes == 44 && Link.MaxChunk == 518);
    CHECK(Mock.Done[0] && Mock.Done[1] && Mock.Received[0] == 1028 && Mock.Received[1] == 1092);
    CHECK(Core.PatchVersion == 1 && Core.PatchBytes == 1028 && Core.CoeffBytes == 1092 && Core.ChipId == Adie);
    CHECK(Link.StageCount == 7);
    for (I = 0; I < 7; I++) CHECK(Link.Stages[I] == Order[I]);
    /* I2S toward the AFE */
    CHECK(Mock.Fm[0x9B] == 0xF9AB && FmMockHost(&Mock, 0x81024064) == 0x14 &&
          FmMockHost(&Mock, 0x81024058) == 0x888100C3 && FmMockHost(&Mock, 0x81024054) == 0x100);
    CHECK(FmMockHost(&Mock, 0x8102600C) == 0x801F && FmMockHost(&Mock, 0x81021500) == 3 &&
          (FmMockHost(&Mock, 0x81021200) & 0x00800000));
    if (Adie == 0x6631) {
        CHECK(Packet(FmMockFind(&Mock, 0x07, 0),
            "0107550085070560003000000085070560003500000081040a00000085070560001500000085070560000500000081040a000000"
            "85070560004500000080037f1f808104b80b000080036007008003704000830561ffef0000"));
        CHECK(Packet(FmMockFind(&Mock, 0x07, 2),
            "01072d008003600700800301e8be800303edf6800315800d80031668008003172a098003347f808003351e318003600f00"));
        CHECK(Mock.Top[0x0C0] == 0x18000000 && Mock.Top[0xA10] == 0xFFFFFFFF && Core.TopId == 0x66310000);
    } else {
        CHECK(Packet(FmMockFind(&Mock, 0x07, 0),
            "01075e00850705000affffffff85070560013000000085070560013500000081040a00000085070560011500000085070560010500"
            "000081040a00000085070560014500000080037f1f808104b80b000080036007008003704000830561ffef0000"));
        CHECK(Packet(FmMockFind(&Mock, 0x07, 2),
            "01073c008003600700800301e8be800303edf6800315800d80031668008003172a098003347f808003351e318003400001800303f5"
            "fa800305807a8003600f00"));
        CHECK(Mock.Top[0xA18] == 0x3E001000);
    }
    CHECK(Packet(FmMockFind(&Mock, 0x07, 1),
        "0107480080032100e08003d8f0038003d9043f8003da14008003db382a800323004080036a210080036b21008003600f00830561fdff"
        "0200830561feff00008104a08601008205641f000200"));
    CHECK(FmMockCount(&Mock, 0x12) == 3 && FmMockCount(&Mock, 0x13) == 3);
    CHECK(Packet(FmMockFind(&Mock, 0x19, 0), "011908000c6002811f800000"));
}

static void TestSplitAndDeemphasis(void)
{
    int32_t O;
    CHECK(Setup(0x6635, 64) == FmOk);
    CHECK(FmCorePowerUp(&Core, 1) == FmOk);
    CHECK(!Mock.Errors && Link.MaxChunk == 64 && Link.Writes > Mock.Commands && Mock.Commands == 44);
    O = FmMockFind(&Mock, 0x07, 0);
    CHECK(O >= 0 && Same(Mock.Log + O + 4 + 0x5E - 7, (const uint8_t *)"\x83\x05\x61\xff\xef\x00\x10", 7));
    CHECK(Mock.Fm[0x61] & 0x1000);
    /* a packet of exactly MaxWrite bytes and one byte more */
    CHECK(Setup(0x6631, 518) == FmOk && FmCorePowerUp(&Core, 0) == FmOk && Link.Writes == 44);
    CHECK(Setup(0x6631, 517) == FmOk && FmCorePowerUp(&Core, 0) == FmOk && Link.Writes == 48 && !Mock.Errors);
}

static void TestFirmwareChoice(void)
{
    /* ROM index N <= 4 needs exactly v(N+1) */
    CHECK(Setup(0x6635, 1996) == FmOk);
    Mock.RomVersion = 2; Mock.FileVersion = 3; Link.Present = 1U << 3;
    CHECK(FmCorePowerUp(&Core, 0) == FmOk && Core.PatchVersion == 3 && Core.RomVersion == 2 && !Mock.Errors);
    CHECK(Setup(0x6635, 1996) == FmOk);
    Mock.RomVersion = 2; Link.Present = 1U << 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmNoFirmware && Link.Loads == 1 && Link.Stages[Link.StageCount - 1] == FmStagePatch);
    CHECK(FmMockCount(&Mock, 0x12) == 0 && !Core.Powered);
    /* a newer ROM takes the newest pair present */
    CHECK(Setup(0x6631, 1996) == FmOk);
    Mock.RomVersion = 7; Mock.FileVersion = 2; Link.Present = (1U << 1) | (1U << 2);
    CHECK(FmCorePowerUp(&Core, 0) == FmOk && Core.PatchVersion == 2 && Link.Loads == 8 && !Mock.Errors);
    /* missing coefficients after a good patch */
    CHECK(Setup(0x6631, 1996) == FmOk);
    Link.CoeffMissing = 1U << 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmNoFirmware && Link.Stages[Link.StageCount - 1] == FmStageCoeff);
    CHECK(FmMockCount(&Mock, 0x12) == 3 && FmMockCount(&Mock, 0x13) == 0);
    CHECK(Setup(0x6631, 1996) == FmOk);
    Link.Oversize = 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmBadFirmware);
    /* an empty segment closes a file of a whole number of segments */
    CHECK(Setup(0x6635, 1996) == FmOk);
    Mock.PatchLength = 1024;
    CHECK(FmCorePowerUp(&Core, 0) == FmOk && !Mock.Errors && FmMockCount(&Mock, 0x12) == 3);
    CHECK(Packet(FmMockFind(&Mock, 0x12, 2), "011202000302"));
}

static void TestFaults(void)
{
    uint64_t Start;
    uint32_t Reads84 = 0, I;
    CHECK(Setup(0x6631, 1996) == FmOk);
    Mock.WrongTopId = 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmWrongChip && FmMockCount(&Mock, 0x07) == 0 && !Mock.Errors);
    CHECK(Setup(0x6635, 1996) == FmOk);
    Mock.WrongChip = 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmWrongChip && FmMockCount(&Mock, 0x12) == 0);
    CHECK(Setup(0x6635, 1996) == FmOk);
    Mock.NoClockAfterDigital = 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmNoClock && Core.Stats.LastStatus == FmNoClock && FmMockCount(&Mock, 0x07) == 2);
    CHECK(Setup(0x6631, 1996) == FmOk);
    Mock.RomNeverReady = 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmTimeout && FmMockCount(&Mock, 0x12) == 0);
    for (I = 0; FmMockFind(&Mock, 0x03, I) >= 0; I++)
        if (Mock.Log[FmMockFind(&Mock, 0x03, I) + 4] == 0x84) Reads84++;
    CHECK(Reads84 == 100);
    /* a receiver that stops answering costs one command deadline */
    CHECK(Setup(0x6635, 1996) == FmOk);
    Mock.SilentAfter = 10;
    Start = Link.Ms;
    CHECK(FmCorePowerUp(&Core, 0) == FmTimeout);
    CHECK(Link.Ms - Start >= 3000 && Link.Ms - Start < 3100 && Core.Stats.Timeouts == 1 && Mock.Commands == 11);
    /* noise between events and one byte per read */
    CHECK(Setup(0x6631, 1996) == FmOk);
    Mock.Junk = 1; Link.ReadSplit = 1;
    CHECK(FmCorePowerUp(&Core, 0) == FmOk && Core.Stats.JunkBytes == 3U * 44U && !Mock.Errors);
    CHECK(Setup(0x6631, 1996) == FmOk);
    Link.ReadSplit = 3;
    CHECK(FmCorePowerUp(&Core, 0) == FmOk && !Mock.Errors);
}

static void TestTune(uint16_t Adie)
{
    CHECK(Up(Adie) == FmOk);
    Mock.LogLength = 0; Mock.Commands = 0;
    CHECK(FmCoreTune(&Core, 8750) == FmOk);
    CHECK(Mock.Tuned == 8750 && Mock.Tunes == 1 && Mock.RampDowns == 1 && Core.Frequency == 8750 && Mock.Commands == 54);
    CHECK((Core.Notify & FM_NOTIFY_TUNED) && !Mock.Errors);
    CHECK(Packet(FmMockFind(&Mock, 0x0E, 0),
        "010e2300830563f0ff0000830563ffff000182056901000100830563fffe0000830569ffff0100"));
    CHECK(Packet(FmMockFind(&Mock, 0x09, 0), "01090d00830563f8ff01008104a0860100"));
    CHECK(Packet(FmMockFind(&Mock, 0x07, 0), Adie == 0x6631 ?
        "01074b00830533fffd00008003600700800340af01800303f5fa800301e8ee80033f21328104e803000082053f1f00010080033f2002"
        "8003400001800301e8ae80033000008003367a018003600f00" :
        "01075e00830533fffd00008003600700800340af01800303f5fa8003070001800301e8ee80033f21328104e803000082053f1f000100"
        "80033f20028003400001800301e8ae80033000008003367a0183053fff0f0040830533fffd00028003600f00"));
    CHECK((Mock.Fm[0x65] & 0x3FF) == 0x1D6 && (Mock.Fm[0x65] >> 12) == 0 && !(Mock.Fm[0x30] & 0xC));
    /* channel parameter and TDD channels */
    CHECK(FmCoreTune(&Core, 9600) == FmOk && (Mock.Fm[0x65] >> 12) == (Adie == 0x6631 ? 3 : 0));
    CHECK(FmCoreTune(&Core, 7800) == FmOk && (Mock.Fm[0x65] >> 12) == 8 && Mock.Tuned == 7800);
    CHECK(FmCoreTune(&Core, 9050) == FmOk && (Mock.Fm[0x30] & 0xC) == 0x8);
    CHECK(FmCoreTune(&Core, 9110) == FmOk && (Mock.Fm[0x30] & 0xC) == (Adie == 0x6635 ? 0x8 : 0));
    CHECK(FmCoreTune(&Core, 10800) == FmOk && FmCoreTune(&Core, 7600) == FmOk && Mock.Tuned == 7600);
    CHECK(FmCoreTune(&Core, 8755) == FmOk && Mock.Tuned == 8755);
    CHECK(FmCoreTune(&Core, 8751) == FmInvalid && FmCoreTune(&Core, 7595) == FmInvalid && FmCoreTune(&Core, 10805) == FmInvalid);
    CHECK(!Mock.Errors);
}

static void TestHop(void)
{
    CHECK(Up(0x6635) == FmOk);
    Mock.ConnHwId = 0x1005;
    CHECK(FmCoreTune(&Core, 7800) == FmOk && Core.Hopped && (FmMockHost(&Mock, 0x80023008) & (1U << 21)));
    CHECK((FmMockHost(&Mock, 0x81026004) & 0x5) == 0x5 && Core.ConnHwId == 0x1005);
    CHECK(FmCoreTune(&Core, 8750) == FmOk && !Core.Hopped && !(FmMockHost(&Mock, 0x80023008) & (1U << 21)));
    CHECK(!(FmMockHost(&Mock, 0x81026004) & 0x5));
    Mock.ConnHwId = 0;
    CHECK(FmCoreTune(&Core, 9100) == FmOk && Core.Hopped && (FmMockHost(&Mock, 0x81021128) & 1) &&
          (FmMockHost(&Mock, 0x81024040) & 3) == 3);
    CHECK(FmCoreTune(&Core, 9130) == FmOk && !(FmMockHost(&Mock, 0x81021128) & 1) && !(FmMockHost(&Mock, 0x81024040) & 3));
    /* the 64 MHz request is abandoned when CONN never confirms it */
    Mock.HopNeverReady = 1;
    CHECK(FmCoreTune(&Core, 10400) == FmOk && !Core.Hopped && !(FmMockHost(&Mock, 0x81026004) & 1) && Mock.Tuned == 10400);
    CHECK(!Mock.Errors);
}

static void TestSoftMute(void)
{
    FM_CQI Q;
    int Valid;
    int32_t O;
    CHECK(Up(0x6631) == FmOk);
    AddStations();
    Mock.Fm[0x9B] = 0;
    CHECK(FmCoreSoftMuteTune(&Core, 9010, &Q, &Valid) == FmOk && Valid && Q.Rssi == -200 && Q.Pamd == -20 &&
          Q.Mr == -10 && Q.Atdc == 100 && Q.Prx == 100 && Q.Atdev == 200 && Q.Smg == 20000);
    CHECK(FmCoreSoftMuteTune(&Core, 9020, &Q, &Valid) == FmOk && !Valid && Q.Rssi == -420);
    /* desense channels need a stronger signal */
    FmMockAddStation(&Mock, 9600, -250, 0);
    CHECK(FmCoreSoftMuteTune(&Core, 9600, &Q, &Valid) == FmOk && !Valid);
    Mock.Stations[2].Rssi = -240;
    CHECK(FmCoreSoftMuteTune(&Core, 9600, &Q, &Valid) == FmOk && Valid);
    /* search keeps only parameter 2; hop channels switch first */
    Mock.LogLength = 0;
    CHECK(FmCoreSoftMuteTune(&Core, 9600, &Q, &Valid) == FmOk);
    CHECK(Packet(FmMockFind(&Mock, 0x11, 0), "01110700830565ff0f0000") && Packet(FmMockFind(&Mock, 0x17, 0), "01170300018025"));
    Mock.LogLength = 0;
    CHECK(FmCoreSoftMuteTune(&Core, 7810, &Q, &Valid) == FmOk && Core.Hopped);
    CHECK(Packet(FmMockFind(&Mock, 0x11, 0), "01110700830565ff0f0020") && FmMockCount(&Mock, 0x18) == 7 && FmMockCount(&Mock, 0x19) == 4);
    O = FmMockFind(&Mock, 0x17, 0);
    CHECK(O > FmMockFind(&Mock, 0x19, 3) && Packet(O, "0117030001821e"));
    CHECK(FmCoreSoftMuteTune(&Core, 9013, &Q, &Valid) == FmInvalid);
    CHECK(!Mock.Errors);
}

static void TestThresholds(void)
{
    FM_CQI Q = {-200, -20, -10, 100, 100, 200, 20000};
    FM_CQI T;
    CHECK(FmCqiValid(&Q));
    T = Q; T.Rssi = -296; CHECK(FmCqiValid(&T));
    T = Q; T.Rssi = -297; CHECK(!FmCqiValid(&T));
    T = Q; T.Pamd = -12; CHECK(FmCqiValid(&T));
    T = Q; T.Pamd = -11; CHECK(!FmCqiValid(&T));
    T = Q; T.Mr = -67; CHECK(FmCqiValid(&T));
    T = Q; T.Mr = -68; CHECK(!FmCqiValid(&T));
    T = Q; T.Atdc = 3496; T.Atdev = 4000; CHECK(FmCqiValid(&T));
    T = Q; T.Atdc = 3497; T.Atdev = 4000; CHECK(!FmCqiValid(&T));
    T = Q; T.Prx = 64; CHECK(FmCqiValid(&T));
    T = Q; T.Prx = 63; CHECK(!FmCqiValid(&T));
    T = Q; T.Atdc = 300; T.Atdev = 299; CHECK(!FmCqiValid(&T));
    T = Q; T.Atdc = 300; T.Atdev = 300; CHECK(FmCqiValid(&T));
    T = Q; T.Smg = 16421; CHECK(FmCqiValid(&T));
    T = Q; T.Smg = 16420; CHECK(!FmCqiValid(&T));
    CHECK(FmRssiDbm(-297) == -112 && FmRssiDbm(-200) == -75 && FmRssiDbm(16) == 6 && FmRssiDbm(0) == 0 && FmRssiDbm(-1) == -1);
    CHECK(FmVolumeGain(0) == 0 && FmVolumeGain(10) == 0x287A && FmVolumeGain(15) == 0x7FFF && FmVolumeGain(99) == 0x7FFF);
    CHECK(FmChannelParameter(0x6631, 9600) == 3 && FmChannelParameter(0x6635, 9600) == 0 && FmChannelParameter(0x6635, 10770) == 1);
    CHECK(FmTddChannel(0x6631, 9110) == 0 && FmTddChannel(0x6635, 9110) == 1 && FmTddChannel(0x6631, 9045) == 0);
    CHECK(FmHopChannel(7780) && FmHopChannel(10420) && !FmHopChannel(10430) && !FmHopChannel(7785));
    CHECK(FmDesenseChannel(9590) && !FmDesenseChannel(9580));
}

static void TestSeek(void)
{
    FM_BAND B = {8750, 10800, 10};
    uint16_t Found = 0;
    CHECK(Up(0x6635) == FmOk);
    AddStations();
    CHECK(FmCoreTune(&Core, 8750) == FmOk);
    Mock.SoftMuteTunes = 0;
    CHECK(FmCoreSeek(&Core, &B, 1, 0, 10000, &Found) == FmOk && Found == 9010);
    CHECK(Mock.SoftMuteTunes == 26 && Mock.Tuned == 9010 && Core.Frequency == 9010);
    CHECK(Mock.Fm[0x9B] == 0xF9AB && FmMockHost(&Mock, 0x80101054) == 0x3F35);
    /* nothing below: back to where it started */
    CHECK(FmCoreSeek(&Core, &B, 0, 0, 10000, &Found) == FmNotFound && Mock.Tuned == 9010 && Core.Frequency == 9010);
    CHECK(Mock.Fm[0x9B] == 0xF9AB);
    CHECK(FmCoreTune(&Core, 10170) == FmOk);
    CHECK(FmCoreSeek(&Core, &B, 1, 1, 10000, &Found) == FmOk && Found == 9010);
    CHECK(FmCoreSeek(&Core, &B, 0, 1, 10000, &Found) == FmOk && Found == 10170);
    /* 200 kHz raster from the band start */
    B.Min = 8760; B.Max = 10780; B.Spacing = 20;
    CHECK(FmCoreSeek(&Core, &B, 1, 1, 10000, &Found) == FmNotFound && Mock.Tuned == 10170);
    B.Min = 8750; B.Max = 10850;
    CHECK(FmCoreSeek(&Core, &B, 1, 0, 10000, &Found) == FmInvalid);
    B.Max = 10800; B.Spacing = 15;
    CHECK(FmCoreSeek(&Core, &B, 1, 0, 10000, &Found) == FmInvalid);
    CHECK(!Mock.Errors);
}

static void TestScan(void)
{
    FM_BAND B = {8750, 10800, 10};
    uint16_t List[8];
    uint32_t Count = 99;
    CHECK(Up(0x6631) == FmOk);
    AddStations();
    CHECK(FmCoreTune(&Core, 9500) == FmOk);
    Mock.SoftMuteTunes = 0;
    CHECK(FmCoreScan(&Core, &B, 30000, List, 8, &Count) == FmOk && Count == 2 && List[0] == 9010 && List[1] == 10170);
    CHECK(Mock.SoftMuteTunes == 206 && Mock.Tuned == 9500 && Mock.Fm[0x9B] == 0xF9AB);
    CHECK(FmCoreScan(&Core, &B, 30000, List, 1, &Count) == FmOk && Count == 1 && List[0] == 9010);
    CHECK(FmCoreScan(&Core, &B, 30000, 0, 0, &Count) == FmOk && Count == 0);
    CHECK(!Mock.Errors);
}

static void TestCancelDeadline(void)
{
    FM_BAND B = {8750, 10800, 10};
    uint16_t List[8], Found = 0;
    uint32_t Count;
    uint64_t Start;
    CHECK(Up(0x6635) == FmOk);
    CHECK(FmCoreTune(&Core, 8750) == FmOk);
    Link.MsPerWrite = 2;
    Link.CancelAtMs = Link.Ms + 100;
    CHECK(FmCoreSeek(&Core, &B, 1, 1, 10000, &Found) == FmCancelled);
    CHECK(Mock.Tuned == 8750 && Mock.Fm[0x9B] == 0xF9AB && FmMockHost(&Mock, 0x80101054) == 0x3F35);
    Link.CancelAtMs = 0;
    Start = Link.Ms;
    CHECK(FmCoreScan(&Core, &B, 200, List, 8, &Count) == FmDeadline && Mock.Tuned == 8750);
    CHECK(Link.Ms - Start < 500 && Mock.Fm[0x9B] == 0xF9AB);
    Start = Link.Ms;
    CHECK(FmCoreSeek(&Core, &B, 0, 1, 50, &Found) == FmDeadline && Link.Ms - Start < 350);
    CHECK(!Mock.Errors);
}

static void TestCommandCancellation(void)
{
    uint64_t Start;
    uint32_t Writes;
    CHECK(Setup(0x6635, 1996) == FmOk);
    Link.CancelAtMs = Link.Ms;
    CHECK(FmCorePowerUp(&Core, 0) == FmCancelled && !Link.Writes && !Core.Powered);
    CHECK(Setup(0x6635, 1996) == FmOk);
    Start = Link.Ms;
    Mock.SilentAfter = 1;
    Link.CancelAtMs = Start + 75;
    CHECK(FmCorePowerUp(&Core, 0) == FmCancelled && Link.Ms - Start <= 125);
    CHECK(!Core.Powered && Core.Stats.LastStatus == FmCancelled && !Core.Stats.Timeouts);
    CHECK(Up(0x6631) == FmOk);
    Writes = Link.Writes;
    Start = Link.Ms;
    Link.MsPerWrite = 10;
    Link.CancelAtMs = Start + 25;
    CHECK(FmCoreTune(&Core, 9010) == FmCancelled && Link.Writes == Writes + 3);
    CHECK(!Core.Frequency && !(Core.Notify & FM_NOTIFY_TUNED));
    CHECK(Up(0x6635) == FmOk);
    Start = Link.Ms;
    Mock.SilentAfter = Mock.Commands;
    Link.CancelAtMs = Start + 25;
    CHECK(FmCoreTune(&Core, 9010) == FmCancelled && Link.Ms - Start <= 75);
}

static void TestRestoreFailure(void)
{
    FM_BAND B = {8750, 8760, 10};
    uint16_t List[2], Found = 0;
    uint32_t Count;
    CHECK(Up(0x6635) == FmOk && FmCoreTune(&Core, B.Min) == FmOk);
    Link.RestoreError = FmLinkFailed;
    CHECK(FmCoreSeek(&Core, &B, 1, 0, 1000, &Found) == FmLinkFailed && !Found);
    CHECK(Core.Stats.LastStatus == FmLinkFailed);
    CHECK(Up(0x6635) == FmOk && FmCoreTune(&Core, B.Min) == FmOk);
    Link.RestoreError = FmReset;
    Link.CancelAtMs = Link.Ms;
    CHECK(FmCoreSeek(&Core, &B, 1, 0, 1000, &Found) == FmReset && !Found);
    CHECK(Core.Stats.LastStatus == FmReset);
    CHECK(Up(0x6631) == FmOk && FmCoreTune(&Core, B.Min) == FmOk);
    Link.RestoreError = FmLinkFailed;
    CHECK(FmCoreScan(&Core, &B, 0, List, 2, &Count) == FmLinkFailed && !Count);
    CHECK(Core.Stats.LastStatus == FmLinkFailed);
}

static void TestReset(void)
{
    FM_BAND B = {8750, 10800, 10};
    uint16_t Found;
    uint32_t Commands;
    CHECK(Up(0x6635) == FmOk);
    CHECK(FmCoreTune(&Core, 9010) == FmOk);
    Link.ResetAtWrite = Link.Writes + 20;
    CHECK(FmCoreTune(&Core, 9500) == FmReset);
    Commands = Mock.Commands;
    FmCoreForget(&Core);
    CHECK(!Core.Powered && FmCoreTune(&Core, 9500) == FmNotPowered && Mock.Commands == Commands);
    /* the subsystem came back without the receiver state */
    Link.Reset = 0; Link.ResetAtWrite = 0;
    FmMockInit(&Mock, 0x6635);
    CHECK(FmCorePowerUp(&Core, 0) == FmOk && FmCoreTune(&Core, 9500) == FmOk && Mock.Tuned == 9500);
    /* a reset in the middle of a search ends it without touching the receiver */
    Link.ResetAtWrite = Link.Writes + 40;
    CHECK(FmCoreSeek(&Core, &B, 1, 1, 10000, &Found) == FmReset);
    CHECK(Link.Reset && Mock.Fm[0x9B] == 0 && Mock.SoftMuteTunes > 0);
    /* a reset while waiting for an answer */
    Link.Reset = 0; Link.ResetAtWrite = 0;
    FmMockInit(&Mock, 0x6635);
    CHECK(FmCorePowerUp(&Core, 0) == FmOk);
    {
        int32_t Dbm; int Stereo;
        Link.Reset = 1;
        CHECK(FmCoreSignal(&Core, &Dbm, &Stereo) == FmReset);
    }
}

static void Group(FM_RDS_STATE *R, uint16_t A, uint16_t B, uint16_t C, uint16_t D, uint16_t Good, int *Changed)
{
    uint16_t Blk[4];
    Blk[0] = A; Blk[1] = B; Blk[2] = C; Blk[3] = D;
    *Changed = FmRdsGroup(R, Blk, Good, 0, 5000);
}

static void TestRdsDecoder(void)
{
    static FM_RDS_STATE R;
    const char *Ps = "RADIO 1 ";
    const char *Text = "HELLO WORLD";
    int Changed, I;
    FmRdsReset(&R);
    /* PI needs two matching blocks */
    Group(&R, 0xC201, 0x0408 | 0, 0, ('R' << 8) | 'A', 0xF, &Changed);
    CHECK(!(R.Valid & FM_RDS_PI) && (R.Valid & FM_RDS_PTY) && R.Pty == 0 && Changed);
    Group(&R, 0xC201, 0x0000 | (10 << 5) | 1, 0, ('D' << 8) | 'I', 0xF, &Changed);
    CHECK((R.Valid & FM_RDS_PI) && R.Pi == 0xC201 && R.Pty == 10 && Changed);
    Group(&R, 0xC201, (10 << 5) | 2, 0, ('O' << 8) | ' ', 0xF, &Changed);
    CHECK(!(R.Valid & FM_RDS_PS));
    Group(&R, 0xC201, (10 << 5) | 3, 0, ('1' << 8) | ' ', 0xF, &Changed);
    CHECK((R.Valid & FM_RDS_PS) && SameText(R.Ps, Ps) && Changed);
    /* repeated text is not a change */
    Group(&R, 0xC201, (10 << 5) | 3, 0, ('1' << 8) | ' ', 0xF, &Changed);
    CHECK(!Changed);
    /* a bad block D carries no characters; a bad block B drops the group */
    Group(&R, 0xC201, (10 << 5) | 0, 0, ('X' << 8) | 'X', 0xE, &Changed);
    CHECK(SameText(R.Ps, Ps) && R.PsWork[0] == 'R');
    I = (int)R.Decoded;
    Group(&R, 0xD000, 0xFFFF, 0xFFFF, 0xFFFF, 0xB, &Changed);
    CHECK((int)R.Decoded == I && !Changed && R.Pi == 0xC201 && R.Pty == 10 && R.BadBlocks == 2);
    /* a new PS replaces the old one only when complete and in order */
    Group(&R, 0xC201, (10 << 5) | 1, 0, ('W' << 8) | 'S', 0xF, &Changed);
    CHECK(R.PsNext == 0);
    Group(&R, 0xC201, (10 << 5) | 0, 0, ('N' << 8) | 'E', 0xF, &Changed);
    CHECK(SameText(R.Ps, Ps));
    Group(&R, 0xC201, (10 << 5) | 1, 0, ('W' << 8) | 'S', 0xF, &Changed);
    Group(&R, 0xC201, (10 << 5) | 2, 0, (' ' << 8) | 'F', 0xF, &Changed);
    Group(&R, 0xC201, (10 << 5) | 3, 0, ('M' << 8) | ' ', 0xF, &Changed);
    CHECK(SameText(R.Ps, "NEWS FM ") && Changed);
    /* 2A radio text, four characters per segment, ended by 0x0D */
    for (I = 0; I < 3; I++) {
        uint16_t Ch[4]; int J;
        for (J = 0; J < 4; J++) Ch[J] = (uint16_t)(I * 4 + J < 11 ? Text[I * 4 + J] : 0x0D);
        Group(&R, 0xC201, (2 << 12) | (10 << 5) | (uint16_t)I, (uint16_t)(Ch[0] << 8 | Ch[1]), (uint16_t)(Ch[2] << 8 | Ch[3]), 0xF, &Changed);
    }
    CHECK((R.Valid & FM_RDS_RT) && SameText(R.Rt, Text) && Changed);
    /* text A/B toggle starts a new text; the old one stays until the new one completes */
    Group(&R, 0xC201, (2 << 12) | 0x10 | (10 << 5) | 0, ('B' << 8) | 'Y', ('E' << 8) | 0x0D, 0xD, &Changed);
    CHECK(SameText(R.Rt, Text) && !Changed);
    Group(&R, 0xC201, (2 << 12) | 0x10 | (10 << 5) | 0, ('B' << 8) | 'Y', ('E' << 8) | 0x0D, 0xF, &Changed);
    CHECK(SameText(R.Rt, "BYE") && Changed);
    /* 2B: two characters per segment in block D, PI in block C' */
    Group(&R, 0xC201, (2 << 12) | 0x0800 | (10 << 5) | 0, 0xC201, ('O' << 8) | 'K', 0x7, &Changed);
    Group(&R, 0xC201, (2 << 12) | 0x0800 | (10 << 5) | 1, 0xC201, (0x0D << 8) | ' ', 0x7, &Changed);
    CHECK(SameText(R.Rt, "OK") && R.RtLong == 0);
    /* unprintable characters are shown as '?' */
    Group(&R, 0xC201, (10 << 5) | 0, 0, (0x01 << 8) | 'A', 0xF, &Changed);
    CHECK(R.PsWork[0] == '?');
    /* another station clears what belonged to the old one */
    Group(&R, 0xC202, (3 << 5), 0, 0, 0xC, &Changed);
    CHECK(R.Pi == 0xC201 && (R.Valid & FM_RDS_PS));
    Group(&R, 0xC202, (3 << 5), 0, 0, 0xC, &Changed);
    CHECK(R.Pi == 0xC202 && !(R.Valid & (FM_RDS_PS | FM_RDS_RT)) && R.Ps[0] == 0 && R.Rt[0] == 0 && Changed);
    /* alternative frequencies of group 0A block C */
    FmRdsReset(&R);
    Group(&R, 0xC201, 0, (227 << 8) | 16, 0x2020, 0xF, &Changed);
    CHECK(!(R.Valid & FM_RDS_AF) && R.AfExpected == 3 && R.AfSeen == 1);
    Group(&R, 0xC201, 1, (50 << 8) | 205, 0x2020, 0xF, &Changed);
    CHECK(!(R.Valid & FM_RDS_AF) && R.AfSeen == 2);
    Group(&R, 0xC201, 2, (250 << 8) | 20, 0x2020, 0xF, &Changed);
    CHECK((R.Valid & FM_RDS_AF) && Changed && R.AfCount == 2 && R.Af[0] == 8910 && R.Af[1] == 9250);
    /* the same list again is no change; a bad block C carries no codes */
    Group(&R, 0xC201, 3, (227 << 8) | 16, 0x2020, 0xF, &Changed);
    Group(&R, 0xC201, 0, (99 << 8) | 98, 0x2020, 0xD, &Changed);
    Group(&R, 0xC201, 1, (50 << 8) | 205, 0x2020, 0xF, &Changed);
    Group(&R, 0xC201, 2, (250 << 8) | 20, 0x2020, 0xF, &Changed);
    CHECK(!Changed && R.AfCount == 2 && R.Af[1] == 9250);
    /* version B groups carry PI in block C, not AF codes */
    Group(&R, 0xC201, 0x0800, (226 << 8) | 7, 0x2020, 0xF, &Changed);
    CHECK(!R.AfExpected);
    /* method B: the tuned frequency repeats in every pair and is kept once */
    Group(&R, 0xC201, 0, (229 << 8) | 16, 0x2020, 0xF, &Changed);
    Group(&R, 0xC201, 1, (16 << 8) | 30, 0x2020, 0xF, &Changed);
    Group(&R, 0xC201, 2, (16 << 8) | 40, 0x2020, 0xF, &Changed);
    CHECK(Changed && R.AfCount == 3 && R.Af[0] == 8910 && R.Af[1] == 9050 && R.Af[2] == 9150);
    /* 224: no alternative frequencies */
    Group(&R, 0xC201, 0, (224 << 8) | 205, 0x2020, 0xF, &Changed);
    CHECK(Changed && !(R.Valid & FM_RDS_AF) && !R.AfCount);
    Group(&R, 0xC201, 0, (225 << 8) | 204, 0x2020, 0xF, &Changed);
    CHECK(Changed && R.AfCount == 1 && R.Af[0] == 10790);
    Group(&R, 0xC202, 0, 0, 0x2020, 0xC, &Changed);
    Group(&R, 0xC202, 0, 0, 0x2020, 0xC, &Changed);
    CHECK(R.Pi == 0xC202 && !(R.Valid & FM_RDS_AF) && !R.AfCount);
    /* text without an end mark is published when all 64 characters arrived */
    FmRdsReset(&R);
    for (I = 0; I < 16; I++)
        Group(&R, 0x1234, (2 << 12) | (uint16_t)I, 0x4142, 0x4344, 0xF, &Changed);
    CHECK((R.Valid & FM_RDS_RT) && R.Rt[63] == 'D' && R.Rt[64] == 0);
}

static void TestRdsEvents(void)
{
    static const uint16_t G[4][4] = {
        {0xC201, 0x0000, 0, 0x5241}, {0xC201, 0x0001, 0, 0x4449}, {0xC201, 0x0002, 0, 0x4F20}, {0xC201, 0x0003, 0, 0x3120}};
    static const uint8_t Good[4] = {0xF, 0xF, 0xF, 0xF};
    static const uint8_t Short[] = {0x04, 0x0D, 0x02, 0x00, 0x00, 0x00};
    static const uint8_t Big[] = {0x04, 0x0D, 0x00, 0x02};
    uint32_t I;
    CHECK(Up(0x6635) == FmOk && FmCoreTune(&Core, 9010) == FmOk);
    Core.Notify = 0;
    Mock.LogLength = 0;
    CHECK(FmCoreSetRds(&Core, 1) == FmOk && Mock.Fm[0x80] == 6 && (Mock.Fm[0x63] & 0x10) && Core.RdsOn);
    CHECK(Packet(FmMockFind(&Mock, 0x03, 0), "0103010080") && Packet(FmMockFind(&Mock, 0x04, 0), "01040300800600"));
    FmMockRds(&Mock, G, Good, 4);
    CHECK(FmCorePoll(&Core, 100) == FmOk && (Core.Notify & FM_NOTIFY_RDS) && Core.Stats.RdsEvents == 1);
    CHECK(SameText(Core.Rds.Ps, "RADIO 1 ") && Core.Rds.Pi == 0xC201 && FmCoreRdsSync(&Core));
    Link.Ms += 4000;
    CHECK(!FmCoreRdsSync(&Core));
    /* nothing pending is not an error */
    CHECK(FmCorePoll(&Core, 50) == FmOk);
    /* malformed and oversized events are counted and skipped */
    FmMockRaw(&Mock, Short, sizeof(Short));
    FmMockRaw(&Mock, Big, sizeof(Big));
    for (I = 0; I < 0x200; I++) { uint8_t Z = 0; FmMockRaw(&Mock, &Z, 1); }
    CHECK(FmCorePoll(&Core, 10) == FmOk && Core.Stats.Malformed == 1 && Core.Stats.Oversize == 1);
    FmMockRds(&Mock, G, Good, 1);
    CHECK(FmCorePoll(&Core, 10) == FmOk && Core.Stats.RdsEvents == 3);
    /* a tune forgets the old station's data */
    CHECK(FmCoreTune(&Core, 10170) == FmOk && Core.Rds.Valid == 0 && Core.Rds.Ps[0] == 0);
    CHECK(FmCoreSetRds(&Core, 0) == FmOk && !(Mock.Fm[0x63] & 0x10) && !Core.RdsOn && !FmCoreRdsSync(&Core));
    CHECK(!Mock.Errors);
}

static void TestFeed(void)
{
    static const uint8_t Mixed[] = {0x99, 0x04, 0x07, 0x00, 0x00, 0x04, 0x09, 0x01, 0x00, 0x01, 0x04, 0x3F, 0x00, 0x00,
                                    0x04, 0x03, 0x01, 0x00, 0x55};
    CHECK(Setup(0x6631, 1996) == FmOk);
    FmCoreFeed(&Core, Mixed, sizeof(Mixed));
    CHECK(Core.Stats.JunkBytes == 1 && (Core.EventFlags & (1U << 7)) && (Core.EventFlags & (1U << 28)));
    CHECK(Core.Stats.Malformed == 2 && !(Core.EventFlags & (1U << 3)) && Core.RxState == 0);
}

static void TestAudio(uint16_t Adie)
{
    int32_t Dbm;
    int Stereo;
    CHECK(Up(Adie) == FmOk);
    AddStations();
    CHECK(FmCoreTune(&Core, 9010) == FmOk);
    Mock.Fm[0x9C] = 0x0100;
    CHECK(FmCoreSetMute(&Core, 1) == FmOk && Mock.Fm[0x9C] == 0x0103 && Core.Muted);
    CHECK(FmCoreSetMute(&Core, 0) == FmOk && Mock.Fm[0x9C] == 0x0100 && !Core.Muted);
    CHECK(FmCoreSetVolume(&Core, 15) == FmOk && Mock.Fm[0x7D] == 0x7FFF && Core.Volume == 15);
    CHECK(FmCoreSetVolume(&Core, 1) == FmOk && Mock.Fm[0x7D] == 0x0519);
    CHECK(FmCoreSetVolume(&Core, 16) == FmInvalid && Mock.Fm[0x7D] == 0x0519);
    CHECK(FmCoreSetMono(&Core, 1) == FmOk && (Mock.Fm[0x75] & 8) && Mock.Fm[0x60] == 0xF && Core.Mono);
    CHECK(FmCoreSetMono(&Core, 0) == FmOk && !(Mock.Fm[0x75] & 8));
    CHECK(FmCoreSignal(&Core, &Dbm, &Stereo) == FmOk && Dbm == -75 && Stereo == 1);
    CHECK(FmCoreTune(&Core, 10170) == FmOk && FmCoreSignal(&Core, &Dbm, &Stereo) == FmOk && Dbm == -57 && !Stereo);
    CHECK(!Mock.Errors);
}

static void TestPowerDown(uint16_t Adie)
{
    CHECK(Up(Adie) == FmOk && FmCoreTune(&Core, 7800) == FmOk && Core.Hopped);
    Mock.LogLength = 0; Mock.Commands = 0;
    CHECK(FmCorePowerDown(&Core) == FmOk);
    CHECK(!Core.Powered && !Core.Hopped && !Mock.Clocked && !Mock.Errors);
    CHECK(FmMockHost(&Mock, 0x81024064) == 0x4 && FmMockHost(&Mock, 0x81024058) == 0x88800000 &&
          FmMockHost(&Mock, 0x81024054) == 0x180 && !(FmMockHost(&Mock, 0x81021200) & 0x00800000));
    CHECK(!(FmMockHost(&Mock, 0x81026004) & 0x5));
    CHECK(Packet(FmMockFind(&Mock, 0x07, 0), Adie == 0x6631 ?
        "01076f0083059bf8ff00008003600f33830561fdff010083056ef8ff000083056ef8ff000083056ef8ff000083056ef8ff0000800360"
        "000080036000408003600000850705600005000000850705600015000000850705600035000000850705600030000000860b0560000a00000000000000" :
        "01076f0083059bf8ff00008003600f33830561fdff010083056ef8ff000083056ef8ff000083056ef8ff000083056ef8ff0000800360"
        "000080036000408003600000850705600105000000850705600115000000850705600135000000850705600130000000860b0560010a00000000000000"));
    CHECK(Mock.Commands == (Adie == 0x6631 ? 16U : 18U));
    if (Adie == 0x6635) CHECK(Mock.Top[0xA18] == 0x3E000000);
    CHECK(FmCoreTune(&Core, 8750) == FmNotPowered);
    /* a power-down that cannot reach the receiver still forgets the state */
    CHECK(Up(Adie) == FmOk);
    Link.Reset = 1;
    CHECK(FmCorePowerDown(&Core) == FmReset && !Core.Powered);
}

unsigned FmCoreTestRun(void)
{
    Failure = 0;
    TestInit();
    TestPowerUp(0x6631);
    TestPowerUp(0x6635);
    TestSplitAndDeemphasis();
    TestFirmwareChoice();
    TestFaults();
    TestTune(0x6631);
    TestTune(0x6635);
    TestHop();
    TestSoftMute();
    TestThresholds();
    TestSeek();
    TestScan();
    TestCancelDeadline();
    TestRestoreFailure();
    TestCommandCancellation();
    TestReset();
    TestRdsDecoder();
    TestRdsEvents();
    TestFeed();
    TestAudio(0x6631);
    TestAudio(0x6635);
    TestPowerDown(0x6631);
    TestPowerDown(0x6635);
    return Failure;
}

#ifdef FM_HOST_TEST
#include <stdio.h>
int main(void)
{
    unsigned Line = FmCoreTestRun();
    if (Line) { printf("FmCoreTest.c:%u failed\n", Line); return 1; }
    printf("FM core tests passed: %u assertions\n", FmCoreTestAssertions);
    return 0;
}
#endif
