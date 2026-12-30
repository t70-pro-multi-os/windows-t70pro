/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the sensor sequencer against emulated sensors on an I2C bus,
 * the slot GPIO lines and a clock, checked against the stock tables. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "CameraSensor.h"
#include "Sensors/SensorInfo.h"

static unsigned Checks;
#define CHECK(X) do { Checks++; if (!(X)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #X); exit(1); } } while (0)

typedef struct { int Kind; unsigned A, B; } EVENT; /* 0 pin(A,B) 1 write(addr,reg) 2 read 3 delay(us) */
static struct {
    const MTK_SENSOR_DESC *Fitted; uint8_t Address;   /* the emulated chip */
    uint8_t Regs[0x10000];
    uint8_t Page;                 /* OV08D10 0xfd, GalaxyCore 0xfe */
    int Pins[MtkSensorPins];
    unsigned Transfers, FailAt, FailPinAt, PinCalls, Reads40, Reads21;
    int FailIdLow;
    EVENT Log[20000]; unsigned Count;
    uint64_t DelayUs;
} E;

static void Log(int K, unsigned A, unsigned B) { if (E.Count < 20000) E.Log[E.Count++] = (EVENT){K, A, B}; }
static int ChipPowered(void)
{
    int Aux = E.Fitted->Slot == MTK_SENSOR_SLOT_AUX_REAR;
    return E.Pins[MtkSensorPinMclk] && E.Pins[MtkSensorPinDovdd] && E.Pins[MtkSensorPinAvdd] &&
        E.Pins[MtkSensorPinDvdd] && E.Pins[MtkSensorPinPdn] == !Aux && E.Pins[MtkSensorPinRst] == !Aux;
}
static unsigned Key(const uint8_t *W, unsigned N, unsigned *Len)
{
    unsigned R;
    if (E.Fitted->RegisterBytes == 2) { R = ((unsigned)W[0] << 8) | W[1]; *Len = 2; }
    else { R = W[0] | ((unsigned)E.Page << 8); *Len = 1; }
    (void)N; return R;
}
static int Transfer(void *C, uint8_t Address, const uint8_t *W, uint32_t Wn, uint8_t *R, uint32_t Rn)
{
    unsigned L, Reg;
    (void)C;
    E.Transfers++;
    if (Rn && Address == 0x40) E.Reads40++;
    if (Rn && Address == 0x21) E.Reads21++;
    if (E.FailAt && E.Transfers == E.FailAt) return 1;
    if (!E.Fitted || Address != E.Address || !ChipPowered()) return 1;
    Reg = Key(W, Wn, &L);
    if (Rn) {
        CHECK(Wn == L && Rn == 1);
        if (E.FailIdLow && Reg == 0xF1) return 1;
        R[0] = E.Regs[Reg];
        Log(2, Address, Reg | ((unsigned)R[0] << 16));
        return 0;
    }
    CHECK(Wn == L + 1);
    if ((E.Fitted->IdKind == MtkSensorIdPaged16 && W[0] == 0xFD) ||
        (E.Fitted->IdKind == MtkSensorIdGalaxyCore16 && W[0] == 0xFE)) {
        E.Page = W[0] == 0xFE ? W[1] & 7u : W[1];
        Reg = W[0];
    }
    E.Regs[Reg] = W[L];
    Log(1, Address, Reg | ((unsigned)W[L] << 16));
    return 0;
}
static int SetPin(void *C, MTK_SENSOR_PIN Pin, int High)
{
    (void)C; CHECK(Pin < MtkSensorPins);
    if (E.FailPinAt && ++E.PinCalls == E.FailPinAt) return 1;
    E.Pins[Pin] = High;
    if (Pin == MtkSensorPinMclk && !High && E.Fitted && E.Fitted->IdKind == MtkSensorIdGalaxyCore16)
        E.Page = 0;
    Log(0, Pin, (unsigned)High);
    return 0;
}
static void Delay(void *C, uint32_t Us) { (void)C; E.DelayUs += Us; Log(3, Us, 0); }
static const MTK_SENSOR_IO Io = {NULL, Transfer, SetPin, Delay};

static void Fit(const MTK_SENSOR_DESC *D, uint8_t Address)
{
    memset(&E, 0, sizeof(E));
    E.Fitted = D; E.Address = Address;
    if (!D) return;
    if (D->IdKind == MtkSensorIdOmni24) { E.Regs[0x300A] = (uint8_t)(D->Id >> 16); E.Regs[0x300B] = (uint8_t)(D->Id >> 8); E.Regs[0x300C] = (uint8_t)D->Id; }
    else if (D->IdKind == MtkSensorIdOmni16) { E.Regs[0x300B] = (uint8_t)(D->Id >> 8); E.Regs[0x300C] = (uint8_t)D->Id; }
    else if (D->IdKind == MtkSensorIdGalaxyCore16) { E.Regs[0xF0] = (uint8_t)(D->Id >> 8); E.Regs[0xF1] = (uint8_t)D->Id; }
    else { E.Regs[0x0000] = (uint8_t)(D->Id >> 8); E.Regs[0x0001] = (uint8_t)D->Id; E.Page = 0x55; }
}
static int AllLow(void) { for (int I = 0; I < MtkSensorPins; I++) if (E.Pins[I]) return 0; return 1; }

/* The power-on events of the log replay the stock list exactly. */
static void CheckPowerOn(const MTK_SENSOR_DESC *D, unsigned From)
{
    unsigned I = From, Step = 0;
    for (; I < E.Count && Step < D->PowerSteps; I++) {
        if (E.Log[I].Kind != 0) continue;
        CHECK(E.Log[I].A == D->Power[Step].Pin && E.Log[I].B == D->Power[Step].High);
        if (D->Power[Step].DelayMs) CHECK(E.Log[I + 1].Kind == 3 && E.Log[I + 1].A == D->Power[Step].DelayMs * 1000u);
        Step++;
    }
    CHECK(Step == D->PowerSteps);
}

static void TestDescriptors(void)
{
    const MTK_SENSOR_DESC *R0 = MtkSensorCandidate(0, 0), *R1 = MtkSensorCandidate(0, 1);
    const MTK_SENSOR_DESC *F0 = MtkSensorCandidate(1, 0), *F1 = MtkSensorCandidate(1, 1);
    CHECK(R0 && R1 && F0 && F1 && !MtkSensorCandidate(0, 2) && !MtkSensorCandidate(MTK_SENSOR_SLOTS, 0));
    CHECK(!strcmp(R0->Name, "ov13b10") && !strcmp(R1->Name, "ov13855") && !strcmp(F0->Name, "ov8856") && !strcmp(F1->Name, "ov08d10"));
    CHECK(R0->Id == 0x560D42 && R1->Id == 0xD855 && F0->Id == 0x885A && F1->Id == 0x5608);
    CHECK(R0->Addresses[0] == 0x36 && R0->Addresses[1] == 0x10 && R1->Addresses[0] == 0x10 && F0->Addresses[0] == 0x21);
    CHECK(R0->Lanes == 4 && R1->Lanes == 4 && F0->Lanes == 2 && F1->Lanes == 2);
    CHECK(R0->Bayer == MtkIspBayerBggr && F1->Bayer == MtkIspBayerBggr);
    CHECK(R0->Width == 2104 && R0->Height == 1560 && R1->Width == 2112 && F0->Width == 1632 && F1->Height == 1224);
    CHECK(R0->LaneMbps == 560 && R1->LaneMbps == 540 && F0->LaneMbps == 720 && F1->LaneMbps == 720);
    /* The preview tables program the output size the descriptor states. */
    for (unsigned S = 0; S < 2; S++) for (unsigned C = 0; C < 2; C++) {
        const MTK_SENSOR_DESC *D = MtkSensorCandidate(S, C); unsigned W = 0, H = 0, I;
        CHECK(D->Slot == S && D->Fps10 == 300);
        for (unsigned R = 0; R < 3; R++) CHECK(D->Ccm[3 * R] + D->Ccm[3 * R + 1] + D->Ccm[3 * R + 2] == 1024);
        CHECK(D->D65GainR > 256 && D->D65GainR < 700 && D->D65GainB > 256 && D->D65GainB < 512);
        CHECK(MtkSensorFrameInterval(D) >= 330000 && MtkSensorFrameInterval(D) <= 337000);
        if (D->RegisterBytes != 2) continue;
        for (I = 0; I < D->Mode->Count; I++) {
            const MTK_SENSOR_REG *G = &D->Mode->Regs[I];
            if (G->Address == 0x3808) W = (W & 0xFF) | (G->Value << 8u);
            if (G->Address == 0x3809) W = (W & 0xFF00) | G->Value;
            if (G->Address == 0x380A) H = (H & 0xFF) | (G->Value << 8u);
            if (G->Address == 0x380B) H = (H & 0xFF00) | G->Value;
        }
        CHECK(W == D->Width && H == D->Height);
    }
}

static void TestProbe(void)
{
    MTK_SENSOR S; const MTK_SENSOR_DESC *R1 = MtkSensorCandidate(0, 1), *F1 = MtkSensorCandidate(1, 1);
    unsigned I, Second = 0, Writes = 0;
    /* OV13855 at its first address 0x10: OV13B10 is tried first at both of
     * its addresses with its own power sequence, then powered off. */
    Fit(R1, 0x10);
    CHECK(MtkSensorProbe(&S, &Io, 0) == MtkSensorOk && S.Desc == R1 && S.Address == 0x10 && !S.Powered);
    CHECK(AllLow());
    CheckPowerOn(MtkSensorCandidate(0, 0), 0);
    CHECK(S.ProbedIds[0] == 0x00D855u && S.ProbedIds[1] == 0xD855u);
    for (I = 0; I < E.Count; I++) if (E.Log[I].Kind == 0 && E.Log[I].A == MtkSensorPinMclk && E.Log[I].B) { if (++Second == 2) break; }
    CHECK(Second == 2); CheckPowerOn(R1, I);
    /* OV13855 at its second address. */
    Fit(R1, 0x36);
    CHECK(MtkSensorProbe(&S, &Io, 0) == MtkSensorOk && S.Address == 0x36 && AllLow());
    /* OV13B10. */
    Fit(MtkSensorCandidate(0, 0), 0x10);
    CHECK(MtkSensorProbe(&S, &Io, 0) == MtkSensorOk && S.Desc == MtkSensorCandidate(0, 0) && S.Address == 0x10);
    CHECK(S.ProbedIds[1] == 0xFFFFFFFFu);
    /* OV08D10 selects page 0 before each read and waits 9 ms first. */
    Fit(F1, 0x10);
    CHECK(MtkSensorProbe(&S, &Io, 1) == MtkSensorOk && S.Desc == F1 && S.Address == 0x10 && AllLow());
    for (I = 0; I < E.Count; I++) if (E.Log[I].Kind == 1) { Writes++; CHECK((E.Log[I].B & 0xFFFF) == 0xFD && (E.Log[I].B >> 16) == 0); }
    CHECK(Writes == 1);
    /* OV8856 at 0x21. */
    Fit(MtkSensorCandidate(1, 0), 0x21);
    CHECK(MtkSensorProbe(&S, &Io, 1) == MtkSensorOk && S.Desc == MtkSensorCandidate(1, 0));
    /* Nothing fitted: both candidates tried, two attempts per address, all off. */
    Fit(0, 0);
    CHECK(MtkSensorProbe(&S, &Io, 0) == MtkSensorNotFound && !S.Desc && AllLow());
    CHECK(E.Transfers == 2 * 2 + 2 * 2);
    CHECK(S.ProbedIds[0] == 0xFFFFFFFFu && S.ProbedIds[1] == 0xFFFFFFFFu);
    /* A chip with another ID at the address is not taken. */
    Fit(R1, 0x10); E.Regs[0x300C] = 0x56;
    CHECK(MtkSensorProbe(&S, &Io, 0) == MtkSensorNotFound && AllLow());
    /* A GPIO failure stops that candidate, still powers it off, and is reported. */
    Fit(R1, 0x10); E.FailPinAt = 3;
    CHECK(MtkSensorProbe(&S, &Io, 0) == MtkSensorOk && S.Desc == R1);
    Fit(0, 0); E.FailPinAt = 3;
    CHECK(MtkSensorProbe(&S, &Io, 0) == MtkSensorIoError && AllLow());
    CHECK(MtkSensorProbe(0, &Io, 0) == MtkSensorInvalid && MtkSensorProbe(&S, 0, 0) == MtkSensorInvalid);
    CHECK(MtkSensorProbe(&S, &Io, MTK_SENSOR_SLOTS) == MtkSensorInvalid);
}

static unsigned TableWrites(const MTK_SENSOR_TABLE *T)
{
    unsigned I, N = 0;
    if (!T) return 0;
    for (I = 0; I < T->Count; I++) N += T->Regs[I].Address != MTK_SENSOR_REG_DELAY;
    return N;
}

/* Check the actual bus write order against the local stock-derived table.
 * Read/modify/write operations may add writes between table entries. */
static void CheckTableWriteOrder(const MTK_SENSOR_TABLE *T, unsigned *Position)
{
    unsigned I, P = *Position;
    if (!T) return;
    for (I = 0; I < T->Count; I++) {
        unsigned Register, Value;
        if (T->Regs[I].Address == MTK_SENSOR_REG_DELAY) continue;
        do {
            if (P >= E.Count) break;
            Register = E.Log[P].B & 0xFFFFu;
            if (E.Fitted->RegisterBytes == 1) Register &= 0xFFu;
            Value = E.Log[P].B >> 16;
            if (E.Log[P].Kind == 1 && Register == T->Regs[I].Address &&
                Value == (T->Regs[I].Value & 0xFFu)) break;
            P++;
        } while (P < E.Count);
        CHECK(P < E.Count);
        P++;
    }
    *Position = P;
}

static void CheckOv08d10ResetSettle(void)
{
    unsigned I, Resets = 0;
    for (I = 0; I < E.Count; I++) {
        unsigned Register;
        if (E.Log[I].Kind != 1 || (E.Log[I].B >> 16) != 0x0E) continue;
        Register = E.Log[I].B & 0xFFFFu;
        if (E.Fitted->RegisterBytes == 1) Register &= 0xFFu;
        if (Register != 0x20) continue;
        CHECK(I + 2u < E.Count && E.Log[I + 1u].Kind == 3 &&
              E.Log[I + 1u].A == 3000u && E.Log[I + 2u].Kind == 1 &&
              (E.Log[I + 2u].B & 0xFFu) == 0x20u &&
              (E.Log[I + 2u].B >> 16) == 0x0Bu);
        Resets++;
    }
    CHECK(Resets == 2);
}

static uint64_t TableDelayUs(const MTK_SENSOR_TABLE *T)
{
    unsigned I; uint64_t N = 0;
    if (!T) return 0;
    for (I = 0; I < T->Count; I++) if (T->Regs[I].Address == MTK_SENSOR_REG_DELAY) N += T->Regs[I].Value * 1000u;
    return N;
}

static void TestOpen(void)
{
    for (unsigned Slot = 0; Slot < 2; Slot++) for (unsigned C = 0; C < 2; C++) {
        const MTK_SENSOR_DESC *D = MtkSensorCandidate(Slot, C); MTK_SENSOR S;
        unsigned Writes = 0, Reads = 0, I, Expected, PowerDelay = 0, N, Count, Order;
        Fit(D, D->Addresses[0]);
        if (D->ModeRmw) for (I = 0; I < D->ModeRmw->Count; I++) E.Regs[D->ModeRmw->Ops[I].Address] = 0xFF;
        CHECK(MtkSensorAttach(&S, &Io, D, D->Addresses[0]) == MtkSensorOk);
        CHECK(MtkSensorStream(&S, 1) == MtkSensorState && MtkSensorSetExposure(&S, 100, 1024) == MtkSensorState);
        CHECK(MtkSensorOpen(&S) == MtkSensorOk && S.Opened && S.Powered && !S.Streaming);
        CHECK(MtkSensorOpen(&S) == MtkSensorState);
        CheckPowerOn(D, 0);
        for (I = 0; I < E.Count; I++) { Writes += E.Log[I].Kind == 1; Reads += E.Log[I].Kind == 2; }
        Expected = TableWrites(D->BeforeId) + TableWrites(D->Init) + TableWrites(D->Mode) + TableWrites(D->ModePost) +
            TableWrites(D->StreamOff) + (D->ModeRmw ? D->ModeRmw->Count : 0u);
        CHECK(Writes == Expected && Reads == (D->ModeRmw ? D->ModeRmw->Count : 0u));
        for (I = 0; I < D->PowerSteps; I++) PowerDelay += D->Power[I].DelayMs * 1000u;
        CHECK(E.DelayUs == PowerDelay + TableDelayUs(D->BeforeId) + TableDelayUs(D->Init) + TableDelayUs(D->Mode) +
            TableDelayUs(D->ModePost) + TableDelayUs(D->StreamOff) +
            (D->ExposureKind == MtkSensorExposureOv08d10 ? 6000u : 0u));
        if (D->ExposureKind == MtkSensorExposureOv08d10) CheckOv08d10ResetSettle();
        Order = 0;
        CheckTableWriteOrder(D->BeforeId, &Order);
        CheckTableWriteOrder(D->Init, &Order);
        CheckTableWriteOrder(D->Mode, &Order);
        CheckTableWriteOrder(D->ModePost, &Order);
        CheckTableWriteOrder(D->StreamOff, &Order);
        /* Read-modify-write keeps the unmasked bits and sets the stock value. */
        for (N = 0, I = 0; N < E.Count; N++) {
            const MTK_SENSOR_RMW *R;
            unsigned W = N + 1;
            if (E.Log[N].Kind != 2) continue;
            R = &D->ModeRmw->Ops[I++];
            while (W < E.Count && E.Log[W].Kind != 1) W++;
            CHECK(W < E.Count && (E.Log[N].B & 0xFFFF) == R->Address && (E.Log[W].B & 0xFFFF) == R->Address);
            CHECK((E.Log[W].B >> 16) == (((E.Log[N].B >> 16) & R->AndMask) | R->OrValue));
        }
        CHECK(I == (D->ModeRmw ? D->ModeRmw->Count : 0u));
        /* The first write of the init table is the first write after the probe-free power-on. */
        for (I = 0; I < E.Count && E.Log[I].Kind != 1; I++) {}
        {
            const MTK_SENSOR_TABLE *First = D->BeforeId && TableWrites(D->BeforeId) ? D->BeforeId : D->Init;
            unsigned J = 0;
            while (First->Regs[J].Address == MTK_SENSOR_REG_DELAY) J++;
            CHECK((E.Log[I].B & 0xFFFF) == First->Regs[J].Address && (E.Log[I].B >> 16) == First->Regs[J].Value);
        }
        Count = E.Count;
        CHECK(MtkSensorStream(&S, 1) == MtkSensorOk && S.Streaming);
        Order = Count;
        CheckTableWriteOrder(D->StreamOn, &Order);
        for (I = Count, N = 0; I < E.Count; I++) N += E.Log[I].Kind == 1;
        CHECK(N == TableWrites(D->StreamOn));
        CHECK(MtkSensorClose(&S) == MtkSensorOk && !S.Powered && !S.Opened && AllLow());
        /* Close powers off in reverse order with the on-delays. */
        {
            unsigned Step = D->PowerSteps;
            for (I = Count; I < E.Count; I++) if (E.Log[I].Kind == 0) { Step--; CHECK(E.Log[I].A == D->Power[Step].Pin && E.Log[I].B == 0); }
            CHECK(Step == 0);
        }
        CHECK(MtkSensorClose(&S) == MtkSensorOk);
        /* An I2C failure at any transfer of Open powers the sensor off. */
        Fit(D, D->Addresses[0]); MtkSensorAttach(&S, &Io, D, D->Addresses[0]); MtkSensorOpen(&S); Count = E.Transfers;
        for (N = 1; N <= Count; N++) {
            Fit(D, D->Addresses[0]); E.FailAt = N;
            MtkSensorAttach(&S, &Io, D, D->Addresses[0]);
            CHECK(MtkSensorOpen(&S) == MtkSensorIoError && !S.Powered && !S.Opened && AllLow());
            CHECK(S.FailedStatus == MtkSensorIoError && S.FailedStep >= MtkSensorStepInit && S.FailedStep <= MtkSensorStepStreamOff);
        }
        /* A GPIO failure during power-on also unwinds. */
        Fit(D, D->Addresses[0]); E.FailPinAt = 2; MtkSensorAttach(&S, &Io, D, D->Addresses[0]);
        CHECK(MtkSensorOpen(&S) == MtkSensorIoError && S.FailedStep == MtkSensorStepPowerOn && AllLow());
    }
    {
        MTK_SENSOR S;
        CHECK(MtkSensorAttach(&S, &Io, MtkSensorCandidate(0, 0), 0x21) == MtkSensorInvalid);
        CHECK(MtkSensorAttach(&S, &Io, 0, 0x36) == MtkSensorInvalid);
    }
}

static unsigned Reg(unsigned R) { return E.Regs[R]; }
static void Open(MTK_SENSOR *S, const MTK_SENSOR_DESC *D)
{
    Fit(D, D->Addresses[0]);
    CHECK(MtkSensorAttach(S, &Io, D, D->Addresses[0]) == MtkSensorOk && MtkSensorOpen(S) == MtkSensorOk);
}

static void TestExposure(void)
{
    MTK_SENSOR S; const MTK_SENSOR_DESC *D; unsigned Fl;
    /* OV13B10: even lines, 24-bit shutter, gain reg = gain * 4 clamped 0x100..0xF80. */
    D = MtkSensorCandidate(0, 0); Open(&S, D);
    CHECK(MtkSensorSetExposure(&S, 1001, 2048) == MtkSensorOk);
    CHECK(Reg(0x3500) == 0 && Reg(0x3501) == 0x03 && Reg(0x3502) == 0xE8 && S.Lines == 1000);
    CHECK(Reg(0x380E) == (3196 >> 8) && Reg(0x380F) == (3196 & 0xFF) && S.FrameLength == 3196);
    CHECK(Reg(0x3508) == 0x02 && Reg(0x3509) == 0x00 && S.Gain == 128);
    CHECK(MtkSensorSetExposure(&S, 5000, 1024 * 40) == MtkSensorOk);
    CHECK(S.FrameLength == 5008 && Reg(0x380E) == (5008 >> 8) && Reg(0x3501) == (5000 >> 8) && Reg(0x3502) == (5000 & 0xFF));
    CHECK(Reg(0x3508) == 0x0F && Reg(0x3509) == 0x80);
    CHECK(MtkSensorSetExposure(&S, 1, 100) == MtkSensorOk && S.Lines == 4 && Reg(0x3508) == 0x01 && Reg(0x3509) == 0x00);
    CHECK(MtkSensorSetExposure(&S, 100000, 1024) == MtkSensorOk && S.Lines == 32758 && S.FrameLength == 32766);
    CHECK(Reg(0x380E) == ((32766 >> 8) & 0x7F));
    MtkSensorClose(&S);
    /* OV13855: shutter << 4 across 0x3500..0x3502, gain reg = gain * 2, cap 0x7C0. */
    D = MtkSensorCandidate(0, 1); Open(&S, D);
    CHECK(MtkSensorSetExposure(&S, 3301, 1024 * 3) == MtkSensorOk && S.Lines == 3300);
    CHECK(Reg(0x3500) == ((3300 >> 12) & 0xF) && Reg(0x3501) == ((3300 >> 4) & 0xFF) && Reg(0x3502) == ((3300 << 4) & 0xF0));
    Fl = 3316; CHECK(S.FrameLength == Fl && Reg(0x380E) == (Fl >> 8) && Reg(0x380F) == (Fl & 0xFF));
    CHECK(Reg(0x3508) == (384 >> 8) && Reg(0x3509) == (384 & 0xFF));
    CHECK(MtkSensorSetExposure(&S, 100, 1024 * 20) == MtkSensorOk && Reg(0x3508) == 0x07 && Reg(0x3509) == 0xC0 && S.FrameLength == 3214);
    MtkSensorClose(&S);
    /* OV8856: frame length rounded up to even, shutter not rounded, writes 0x3502 first. */
    D = MtkSensorCandidate(1, 0); Open(&S, D);
    { unsigned Before = E.Count, I, First = 0;
      CHECK(MtkSensorSetExposure(&S, 2500, 1024 * 16) == MtkSensorOk);
      for (I = Before; I < E.Count; I++) if (E.Log[I].Kind == 1 && ((E.Log[I].B & 0xFFFF) & 0xFFF0) == 0x3500) { First = E.Log[I].B & 0xFFFF; break; }
      CHECK(First == 0x3502); }
    CHECK(S.Lines == 2500 && S.FrameLength == 2506 && Reg(0x380E) == (2506 >> 8) && Reg(0x380F) == (2506 & 0xFF));
    CHECK(Reg(0x3502) == ((2500 << 4) & 0xFF) && Reg(0x3501) == ((2500 >> 4) & 0xFF) && Reg(0x3500) == ((2500 >> 12) & 0xF));
    CHECK(Reg(0x3508) == (2048 >> 8) && Reg(0x3509) == 0 && S.Gain == 1024);
    CHECK(MtkSensorSetExposure(&S, 2477, 1024) == MtkSensorOk && S.FrameLength == 2484);
    MtkSensorClose(&S);
    /* OV08D10: page 1, doubled shutter, vertical blanking from the frame length, gain / 4. */
    D = MtkSensorCandidate(1, 1); Open(&S, D);
    CHECK(MtkSensorSetExposure(&S, 1000, 1024 * 4) == MtkSensorOk);
    CHECK(Reg(0x0102) == 0 && Reg(0x0103) == (2000 >> 8) && Reg(0x0104) == (2000 & 0xFF) && Reg(0x0101) == 1);
    CHECK(Reg(0x0124) == 64 && S.FrameLength == 2504);
    CHECK(Reg(0x0105) == ((((2504 - 1252) * 2) & 0x7F00) >> 8) && Reg(0x0106) == (((2504 - 1252) * 2) & 0xFF));
    CHECK(MtkSensorSetExposure(&S, 3000, 1024) == MtkSensorOk && S.FrameLength == 3020);
    CHECK(Reg(0x0105) == ((((3020 - 1252) * 2) & 0x7F00) >> 8) && Reg(0x0106) == (((3020 - 1252) * 2) & 0xFF));
    CHECK(MtkSensorSetExposure(&S, 3000, 1024 * 100) == MtkSensorOk && Reg(0x0124) == 248);
    /* An I2C failure is reported and leaves the recorded exposure unchanged. */
    E.FailAt = E.Transfers + 3;
    CHECK(MtkSensorSetExposure(&S, 500, 1024) == MtkSensorIoError && S.Lines == 3000);
    E.FailAt = 0;
    CHECK(MtkSensorClose(&S) == MtkSensorOk && AllLow());
    /* A stream-off failure still powers off. */
    Open(&S, D); CHECK(MtkSensorStream(&S, 1) == MtkSensorOk);
    E.FailAt = E.Transfers + 1;
    CHECK(MtkSensorClose(&S) == MtkSensorIoError && !S.Powered && AllLow());
}

static void TestFaultRecovery(void)
{
    const MTK_SENSOR_DESC *D = MtkSensorCandidate(MTK_SENSOR_SLOT_FRONT, 1);
    MTK_SENSOR S;
    unsigned Order, AppliedFrameLength, TransfersBeforeRetry;

    /* A failed configure followed by a failed all-low rollback leaves the
     * last-known powered bit intact and blocks reuse until cleanup succeeds. */
    Fit(D, D->Addresses[0]);
    CHECK(MtkSensorAttach(&S, &Io, D, D->Addresses[0]) == MtkSensorOk);
    E.FailAt = 1;
    E.FailPinAt = D->PowerSteps + 1u;
    CHECK(MtkSensorOpen(&S) == MtkSensorIoError && S.Powered && !S.Opened &&
          S.PowerDirty && S.ConfigDirty && S.CleanupPending &&
          S.CleanupStatus == MtkSensorIoError && S.CleanupStep == MtkSensorStepPowerOff);
    E.FailAt = 0;
    E.FailPinAt = 0;
    CHECK(MtkSensorOpen(&S) == MtkSensorOk && S.Powered && S.Opened &&
          !S.PowerDirty && !S.ConfigDirty && !S.CleanupPending);

    /* A start can fail after its page select. The next start first replays
     * the complete stock standby table, then retries stream-on. */
    E.FailAt = E.Transfers + 2u;
    CHECK(MtkSensorStream(&S, 1) == MtkSensorIoError && !S.Streaming &&
          S.StreamDirty && S.CleanupPending);
    E.FailAt = 0;
    Order = E.Count;
    CHECK(MtkSensorStream(&S, 1) == MtkSensorOk && S.Streaming && !S.StreamDirty);
    CheckTableWriteOrder(D->StreamOff, &Order);
    CheckTableWriteOrder(D->StreamOn, &Order);

    /* A failed stop never claims that the sensor stopped. A later stop is
     * idempotent and clears the dirty state only after the whole table works. */
    E.FailAt = E.Transfers + 2u;
    CHECK(MtkSensorStream(&S, 0) == MtkSensorIoError && S.Streaming && S.StreamDirty);
    E.FailAt = 0;
    CHECK(MtkSensorStream(&S, 0) == MtkSensorOk && !S.Streaming && !S.StreamDirty);

    CHECK(MtkSensorSetExposure(&S, 400, 1024) == MtkSensorOk);
    AppliedFrameLength = S.FrameLength;
    CHECK(MtkSensorStream(&S, 1) == MtkSensorOk && S.Streaming);
    E.FailAt = E.Transfers + 4u;
    CHECK(MtkSensorSetExposure(&S, 700, 2048) == MtkSensorIoError && S.Streaming &&
          S.ExposureDirty && S.Lines == 400 && S.Gain == 64 && S.FrameLength == AppliedFrameLength);

    /* Fail the replay during the next start. Streaming remains off, while
     * the pending exposure stays available for a complete later retry. */
    E.FailAt = E.Transfers + 6u;
    CHECK(MtkSensorStream(&S, 1) == MtkSensorIoError && !S.Streaming &&
          !S.StreamDirty && S.ExposureDirty && S.CleanupPending);
    E.FailAt = 0;
    CHECK(MtkSensorStream(&S, 1) == MtkSensorOk && S.Streaming &&
          !S.ExposureDirty && S.Lines == 700 && S.Gain == 128 &&
          S.FrameLength == AppliedFrameLength);

    /* If both stream-off and power-off fail, the next close retries GPIO
     * cleanup without issuing I2C against a power-uncertain sensor. */
    E.FailAt = E.Transfers + 2u;
    E.FailPinAt = E.PinCalls + 1u;
    CHECK(MtkSensorClose(&S) == MtkSensorIoError && S.Powered && S.Opened &&
          S.Streaming && S.PowerDirty && S.StreamDirty && S.CleanupPending);
    E.FailAt = 0;
    E.FailPinAt = 0;
    TransfersBeforeRetry = E.Transfers;
    CHECK(MtkSensorClose(&S) == MtkSensorOk && E.Transfers == TransfersBeforeRetry &&
          !S.Powered && !S.Opened && !S.Streaming && !S.PowerDirty &&
          !S.StreamDirty && !S.CleanupPending && AllLow());
}

static void TestAuxProbe(void)
{
    const MTK_SENSOR_DESC *QVGA = MtkSensorCandidate(MTK_SENSOR_SLOT_AUX_REAR, 0);
    const MTK_SENSOR_DESC *VGA = MtkSensorCandidate(MTK_SENSOR_SLOT_AUX_REAR, 1);
    MTK_SENSOR S;

    CHECK(MTK_SENSOR_SLOTS == 3 && MTK_SENSOR_SLOT_AUX_REAR == 2);
    CHECK(QVGA && VGA && !strcmp(QVGA->Name, "gc6153") && !strcmp(VGA->Name, "gc030a"));
    CHECK(QVGA->Id == 0x6153 && QVGA->Addresses[0] == 0x40 && QVGA->AddressCount == 1);
    CHECK(VGA->Id == 0x030A && VGA->Addresses[0] == 0x21 && VGA->AddressCount == 1);
    CHECK(!QVGA->CsiDataType && !QVGA->Width && !QVGA->Height && !QVGA->LaneMbps);
    CHECK(VGA->CsiDataType == 0x2b && VGA->Width == 640 && VGA->Height == 480 &&
          VGA->Lanes == 1 && VGA->LaneMbps == 144 && VGA->Bayer == MtkIspBayerBggr);

    Fit(QVGA, 0x40);
    CHECK(MtkSensorProbe(&S, &Io, MTK_SENSOR_SLOT_AUX_REAR) == MtkSensorOk &&
          S.Desc == QVGA && S.ProbedIds[0] == 0x6153 && E.Reads40 == 2 && !E.Reads21 && AllLow());
    CheckPowerOn(QVGA, 0);
    CHECK(E.Transfers == 2);
    unsigned Before = E.Count;
    CHECK(MtkSensorOpen(&S) == MtkSensorUnsupported && S.FailedStep == MtkSensorStepMode &&
          E.Count == Before && AllLow());
    CHECK(MtkSensorStream(&S, 1) == MtkSensorState && MtkSensorFrameInterval(QVGA) == 0);

    Fit(QVGA, 0x40);
    E.Regs[0xF1] = 0x52;
    CHECK(MtkSensorProbe(&S, &Io, MTK_SENSOR_SLOT_AUX_REAR) == MtkSensorNotFound &&
          !S.Desc && S.ProbedIds[0] == 0x6152 && S.ProbedIds[1] == 0xFFFFFFFFu && AllLow());
    CHECK(E.Reads40 == 4 && E.Reads21 == 2 && E.Transfers == 6);

    Fit(QVGA, 0x40);
    E.FailIdLow = 1;
    CHECK(MtkSensorProbe(&S, &Io, MTK_SENSOR_SLOT_AUX_REAR) == MtkSensorNotFound &&
          !S.Desc && S.ProbedIds[0] == 0xFFFFFFFFu && E.Reads40 == 4 && AllLow());

    Fit(VGA, 0x21);
    CHECK(MtkSensorProbe(&S, &Io, MTK_SENSOR_SLOT_AUX_REAR) == MtkSensorOk &&
          S.Desc == VGA && S.ProbedIds[0] == 0xFFFFFFFFu && S.ProbedIds[1] == 0x030A &&
          E.Reads40 == 2 && E.Reads21 == 2 && AllLow());
    unsigned SlotStart = 0, ClockOns = 0;
    for (; SlotStart < E.Count; ++SlotStart) {
        if (E.Log[SlotStart].Kind == 0 && E.Log[SlotStart].A == MtkSensorPinMclk &&
            E.Log[SlotStart].B && ++ClockOns == 2) break;
    }
    CHECK(ClockOns == 2);
    CheckPowerOn(VGA, SlotStart);

    /* A failed shared-rail enable cannot enter the candidate ID path. */
    Fit(QVGA, 0x40);
    E.FailPinAt = 3;
    CHECK(MtkSensorProbe(&S, &Io, MTK_SENSOR_SLOT_AUX_REAR) == MtkSensorIoError &&
          !S.Desc && !E.Reads40 && E.Reads21 == 2 && AllLow());
    Fit(0, 0);
    E.FailPinAt = QVGA->PowerSteps + 1u;
    CHECK(MtkSensorProbe(&S, &Io, MTK_SENSOR_SLOT_AUX_REAR) == MtkSensorIoError &&
          S.Desc == QVGA && S.ProbeCleanupOnly && S.Powered && S.PowerDirty && S.CleanupPending &&
          E.Reads40 == 2 && !E.Reads21);
    E.FailPinAt = 0;
    CHECK(MtkSensorClose(&S) == MtkSensorOk && !S.Powered && !S.PowerDirty && AllLow());
    CHECK(MtkSensorOpen(&S) == MtkSensorState);
}

static void TestAuxVga(void)
{
    const MTK_SENSOR_DESC *D = MtkSensorCandidate(MTK_SENSOR_SLOT_AUX_REAR, 1);
    MTK_SENSOR S;
    MTK_ISP_AE_LIMITS Limits;

    Fit(D, 0x21);
    CHECK(MtkSensorAttach(&S, &Io, D, 0x21) == MtkSensorOk);
    CHECK(MtkSensorOpen(&S) == MtkSensorOk && !S.Streaming && E.Reads21 == 2);
    CheckPowerOn(D, 0);
    CHECK(Reg(0x0310) == 0 && Reg(0x0311) == 0x2B &&
          (Reg(0x0312) | (Reg(0x0313) << 8)) == D->Width * 10u / 8u);
    CHECK((Reg(0x95) << 8 | Reg(0x96)) == D->Height &&
          (Reg(0x97) << 8 | Reg(0x98)) == D->Width);
    CHECK(E.DelayUs == 130000u && E.Transfers == 2 + TableWrites(D->Init) + TableWrites(D->StreamOff));
    for (unsigned I = 0; I < E.Count; ++I)
        CHECK(E.Log[I].Kind != 1 || E.Log[I].B != 0x900310u);
    CHECK(MtkSensorStream(&S, 1) == MtkSensorOk && S.Streaming && Reg(0x0310) == 0x90 && E.Page == 0);

    /* Shutter low then high, and the stock five-step analog gain encoding. */
    static const unsigned Gain[] = {64, 90, 91, 125, 126, 177, 178, 241, 242, 4096};
    static const unsigned Step[] = {0, 0, 1, 1, 2, 2, 3, 3, 4, 4};
    static const unsigned PreGain[] = {64, 90, 64, 87, 64, 89, 64, 86, 64, 1083};
    for (unsigned I = 0; I < sizeof(Gain) / sizeof(Gain[0]); ++I) {
        unsigned From = E.Count;
        CHECK(MtkSensorSetExposure(&S, 301, Gain[I] * 16u) == MtkSensorOk);
        CHECK(S.FrameLength == 506 && S.Lines == 301 && S.Gain == Gain[I]);
        CHECK(E.Count == From + 6 && E.Log[From + 1].B == 0x2D0004u && E.Log[From + 2].B == 0x010003u);
        CHECK(Reg(0xB6) == Step[I] && Reg(0xB1) == (PreGain[I] >> 6) &&
              Reg(0xB2) == ((PreGain[I] << 2) & 0xFC));
    }
    CHECK(MtkSensorSetExposure(&S, 0, 0) == MtkSensorOk && S.Lines == 6 && S.Gain == 64);
    CHECK(MtkSensorSetExposure(&S, UINT32_MAX, UINT32_MAX) == MtkSensorOk &&
          S.Lines == 490 && S.Gain == 4096 && S.FrameLength == 506);
    CHECK(Reg(0x07) == 0 && Reg(0x08) == 6 && Reg(0x03) == 1 && Reg(0x04) == 0xEA);
    MtkSensorAeLimits(D, &Limits);
    CHECK(Limits.MinLines == 6 && Limits.MaxLines == 490 && Limits.MaxLinesSlow == 490);
    CHECK(MtkSensorStream(&S, 0) == MtkSensorOk && !S.Streaming && !Reg(0x0310) && E.Page == 0);
    CHECK(MtkSensorClose(&S) == MtkSensorOk && AllLow());

    Fit(D, 0x21);
    CHECK(MtkSensorAttach(&S, &Io, D, 0x21) == MtkSensorOk);
    E.Regs[0xF0] = 0x04;
    CHECK(MtkSensorOpen(&S) == MtkSensorNotFound && !S.Opened && S.FailedStep == MtkSensorStepIdentify &&
          E.Transfers == 4 && AllLow());
    E.Regs[0xF0] = 0x03;
    E.FailIdLow = 1;
    CHECK(MtkSensorOpen(&S) == MtkSensorIoError && !S.Opened && S.FailedStep == MtkSensorStepIdentify &&
          E.Transfers == 8 && AllLow());

    Fit(D, 0x21);
    CHECK(MtkSensorAttach(&S, &Io, D, 0x21) == MtkSensorOk);
    E.FailPinAt = 5;
    CHECK(MtkSensorOpen(&S) == MtkSensorIoError && S.FailedStep == MtkSensorStepPowerOn &&
          S.FailedRegister == (0x100u | MtkSensorPinAvdd) && !E.Transfers && AllLow());

    Fit(D, 0x21);
    CHECK(MtkSensorAttach(&S, &Io, D, 0x21) == MtkSensorOk);
    E.FailAt = 3;
    CHECK(MtkSensorOpen(&S) == MtkSensorIoError && S.FailedStep == MtkSensorStepInit &&
          !S.Opened && AllLow());
    E.FailAt = 0;
    CHECK(MtkSensorOpen(&S) == MtkSensorOk);
    E.FailAt = E.Transfers + 2;
    CHECK(MtkSensorStream(&S, 1) == MtkSensorIoError && !S.Streaming);
    CHECK(MtkSensorClose(&S) == MtkSensorOk && AllLow());
}

static void TestLimits(void)
{
    for (unsigned Slot = 0; Slot < 2; Slot++) for (unsigned C = 0; C < 2; C++) {
        const MTK_SENSOR_DESC *D = MtkSensorCandidate(Slot, C); MTK_ISP_AE_LIMITS L; uint32_t Lines, Gain;
        MtkSensorAeLimits(D, &L);
        CHECK(L.MinLines == D->MinShutter && L.MaxLines == D->FrameLength - D->Margin);
        CHECK(L.MaxLinesSlow == 2 * D->FrameLength - D->Margin && L.MinGain == 1024 && L.MaxGain >= 15872);
        CHECK(MtkSensorFrameIntervalFor(D, 2 * D->FrameLength) >= 2 * MtkSensorFrameInterval(D) - 1);
        MtkSensorInitialExposure(D, &Lines, &Gain);
        CHECK(Lines >= L.MinLines && Lines <= L.MaxLines && Gain == 1024);
    }
}

int main(void)
{
    TestDescriptors(); TestProbe(); TestOpen(); TestExposure(); TestFaultRecovery(); TestLimits();
    TestAuxProbe(); TestAuxVga();
    printf("camera sensors: %u checks passed\n", Checks);
    return 0;
}
