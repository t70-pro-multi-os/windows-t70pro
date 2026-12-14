/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* FM receiver protocol core; the wire format is described in FM-PROTOCOL.md. */
#include "FmCore.h"

/* Command packet types (byte 1 of 01 <op> <len16> <payload>). */
enum {
    OpEnable = 0x07, OpRegRead = 0x03, OpRegWrite = 0x04, OpTune = 0x09, OpRdsData = 0x0D,
    OpRampDown = 0x0E, OpModify = 0x11, OpPatch = 0x12, OpCoeff = 0x13, OpSoftMute = 0x17,
    OpHostRead = 0x18, OpHostWrite = 0x19, OpTopWrite = 0x20, OpTopRead = 0x21,
};
/* Steps inside sequence packets. */
enum { StepWrite = 0x80, StepDelay = 0x81, StepPoll = 0x82, StepModify = 0x83, StepTopWrite = 0x85, StepTopPoll = 0x86 };

/* Completion flags, one per answer kind. */
#define EV_REG_READ   (1U << 3)
#define EV_REG_WRITE  (1U << 4)
#define EV_ENABLE     (1U << 7)
#define EV_TUNE       (1U << 9)
#define EV_RDS        (1U << 13)
#define EV_RAMPDOWN   (1U << 14)
#define EV_MODIFY     (1U << 17)
#define EV_PATCH      (1U << 18)
#define EV_COEFF      (1U << 19)
#define EV_TOP_READ   (1U << 22)
#define EV_SOFT_MUTE  (1U << 23)
#define EV_HOST_READ  (1U << 24)
#define EV_HOST_WRITE (1U << 25)
#define EV_TOP_WRITE  (1U << 26)
#define EV_TUNE_DONE  (1U << 28)

#define COMMAND_MS 3000U
#define CANCEL_POLL_MS 50U
#define SOFT_MUTE_MS 6000U
#define SEGMENT 512U
#define ROM_POLLS 100U
#define HOP_POLLS 100U

/* Receiver register addresses used by name. */
#define R_HOST_CTRL 0x60
#define R_CHIP_ID 0x62
#define R_MAIN_CTRL 0x63
#define R_INT_MASK 0x6A
#define R_EXT_INT_MASK 0x6B
#define R_SIGNAL 0x6C
#define R_VOLUME 0x7D
#define R_RDS_CFG 0x80
#define R_I2S 0x9B
#define R_MUTE 0x9C

/* ---- tables (facts of the receiver, per A-die where they differ) -------- */

typedef struct { uint16_t Frequency; uint8_t Value; } PAIR;
typedef struct { uint16_t Low, High; } RANGE;

static const PAIR Para6631[] = {
    {7680,1},{7690,1},{7800,8},{7810,2},{7820,2},{7900,1},{8210,2},{8250,2},{8330,2},{8370,2},{8440,1},
    {8450,1},{8720,2},{8830,1},{9210,1},{9220,1},{9230,1},{9550,2},{9600,3},{9830,8},{9840,2},{9940,2},
    {9980,1},{9990,1},{10260,2},{10370,1},{10400,8},{10410,2},{10590,2},{10750,1},{10760,1}};
static const PAIR Para6635[] = {
    {7680,1},{7800,8},{7810,2},{7820,2},{7900,1},{8210,2},{8330,2},{8370,2},{8440,1},{8450,1},{8850,2},
    {9210,1},{9220,1},{9550,2},{9890,2},{9940,2},{9980,1},{9990,1},{10400,8},{10590,2},{10750,1},
    {10760,1},{10770,1}};
static const RANGE Tdd6631[] = {{8400,8410},{9040,9100},{9790,9940},{10690,10800}};
static const RANGE Tdd6635[] = {{8400,8410},{9040,9110},{9790,9940},{10690,10800}};
static const RANGE Hop[] = {{7780,7820},{9090,9120},{10380,10420}};
static const uint16_t Desense[] = {7680,7800,8450,9210,9220,9230,9590,9600,9830,9900,9980,9990,10400,10750,10760};
static const uint16_t Gain[FM_CORE_MAX_VOLUME + 1] = {
    0x0000,0x0519,0x066A,0x0814,0x0A2B,0x0CCD,0x101D,0x1449,0x198A,0x2027,0x287A,0x32F5,0x4027,0x50C3,0x65AD,0x7FFF};

/* Search acceptance (stock fm_cust.cfg and built-in defaults agree). */
#define TH_RSSI (-296)
#define TH_PAMD (-12)
#define TH_MR (-67)
#define TH_ATDC 3496U
#define TH_PRX 64U
#define TH_SMG 16421U
#define TH_DESENSE_RSSI (-240)

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int InRanges(const RANGE *R, uint32_t N, uint16_t F)
{
    uint32_t I;
    if (F % 10) return 0;          /* only 100 kHz channels are listed */
    for (I = 0; I < N; I++) if (F >= R[I].Low && F <= R[I].High) return 1;
    return 0;
}

uint16_t FmChannelParameter(uint16_t Adie, uint16_t F)
{
    const PAIR *P = Adie == 0x6635 ? Para6635 : Para6631;
    uint32_t I, N = Adie == 0x6635 ? COUNT(Para6635) : COUNT(Para6631);
    for (I = 0; I < N; I++) if (P[I].Frequency == F) return P[I].Value;
    return 0;
}
int FmTddChannel(uint16_t Adie, uint16_t F)
{
    return Adie == 0x6635 ? InRanges(Tdd6635, COUNT(Tdd6635), F) : InRanges(Tdd6631, COUNT(Tdd6631), F);
}
int FmHopChannel(uint16_t F) { return InRanges(Hop, COUNT(Hop), F); }
int FmDesenseChannel(uint16_t F)
{
    uint32_t I;
    for (I = 0; I < COUNT(Desense); I++) if (Desense[I] == F) return 1;
    return 0;
}
uint16_t FmVolumeGain(uint32_t V) { return Gain[V > FM_CORE_MAX_VOLUME ? FM_CORE_MAX_VOLUME : V]; }
/* Floor of Rssi * 6 / 16 without relying on signed shifts. */
int32_t FmRssiDbm(int32_t Rssi)
{
    int32_t P = Rssi * 6;
    return P >= 0 ? P / 16 : -((-P + 15) / 16);
}
int FmCqiValid(const FM_CQI *Q)
{
    return Q->Pamd <= TH_PAMD && Q->Atdc <= TH_ATDC && Q->Rssi >= TH_RSSI && Q->Mr >= TH_MR &&
           Q->Prx >= TH_PRX && Q->Atdc <= Q->Atdev && Q->Smg >= TH_SMG;
}

/* ---- small helpers ----------------------------------------------------- */

static void Zero(void *P, uint32_t N) { uint8_t *B = P; while (N--) *B++ = 0; }
static void Copy(void *D, const void *S, uint32_t N) { uint8_t *A = D; const uint8_t *B = S; while (N--) *A++ = *B++; }
static uint16_t Le16(const uint8_t *P) { return (uint16_t)(P[0] | (P[1] << 8)); }
static uint32_t Le32(const uint8_t *P) { return P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) | ((uint32_t)P[3] << 24); }
static int32_t Sign(uint32_t V, unsigned Bits)
{
    uint32_t M = (1U << Bits) - 1U;
    V &= M;
    return (V & (1U << (Bits - 1))) ? (int32_t)V - (int32_t)(M + 1U) : (int32_t)V;
}
static uint64_t Now(FM_CORE *C) { return C->Link.NowMs(C->Link.Context); }
static void Delay(FM_CORE *C, uint32_t Us) { C->Link.Delay(C->Link.Context, Us); }
static void Stage(FM_CORE *C, FM_STAGE S) { if (C->Link.Stage) C->Link.Stage(C->Link.Context, S); }
static FM_STATUS Fail(FM_CORE *C, FM_STATUS S) { if (S != FmOk) C->Stats.LastStatus = (uint32_t)S; return S; }

/* ---- receive ----------------------------------------------------------- */

static void RdsEvent(FM_CORE *C, const uint8_t *P, uint32_t N)
{
    uint32_t I, Groups;
    uint16_t Block[4];
    C->Stats.RdsEvents++;
    if (N < 4) { C->Stats.Malformed++; return; }
    /* sin, cos, then {A, B, C, D, corrected bits, good blocks} per group */
    Groups = (N - 4) / 12;
    if (Groups > FM_CORE_RDS_GROUPS_MAX) Groups = FM_CORE_RDS_GROUPS_MAX;
    for (I = 0; I < Groups; I++) {
        const uint8_t *G = P + 4 + I * 12;
        Block[0] = Le16(G); Block[1] = Le16(G + 2); Block[2] = Le16(G + 4); Block[3] = Le16(G + 6);
        if (FmRdsGroup(&C->Rds, Block, Le16(G + 10), Le16(G + 8), Now(C))) C->Notify |= FM_NOTIFY_RDS;
    }
}

static void Event(FM_CORE *C, uint8_t Op, const uint8_t *P, uint32_t N)
{
    C->Stats.Events++;
    switch (Op) {
    case OpTune:
        if (!N) C->EventFlags |= EV_TUNE;
        else if (N == 1 && P[0] == 1) C->EventFlags |= EV_TUNE_DONE;
        break;
    case OpSoftMute:
        if (N < 2) { C->Stats.Malformed++; break; }
        C->CqiBytes = N > FM_CORE_CQI_BYTES ? FM_CORE_CQI_BYTES : N;
        Copy(C->Cqi, P, C->CqiBytes);
        C->EventFlags |= EV_SOFT_MUTE;
        break;
    case OpRegRead:
        if (N < 2) { C->Stats.Malformed++; break; }
        C->RegValue = Le16(P); C->EventFlags |= EV_REG_READ;
        break;
    case OpTopRead:
    case OpHostRead:
        if (N < 4) { C->Stats.Malformed++; break; }
        C->WideValue = Le32(P); C->EventFlags |= Op == OpTopRead ? EV_TOP_READ : EV_HOST_READ;
        break;
    case OpTopWrite:
        C->EventFlags |= EV_TOP_WRITE;
        break;
    case OpRdsData:
        RdsEvent(C, P, N);
        C->EventFlags |= EV_RDS;
        break;
    default:
        if (Op < 32) C->EventFlags |= 1U << Op;
        else C->Stats.Malformed++;
        break;
    }
}

void FmCoreFeed(FM_CORE *C, const uint8_t *D, uint32_t N)
{
    uint32_t I;
    for (I = 0; I < N; I++) {
        uint8_t B = D[I];
        switch (C->RxState) {
        case 0:
            if (B == 0x04) C->RxState = 1; else C->Stats.JunkBytes++;
            break;
        case 1: C->RxOpcode = B; C->RxState = 2; break;
        case 2: C->RxLength = B; C->RxState = 3; break;
        case 3:
            C->RxLength |= (uint16_t)(B << 8); C->RxFill = 0;
            if (C->RxLength) { C->RxState = 4; break; }
            C->RxState = 0; Event(C, C->RxOpcode, C->RxPayload, 0);
            break;
        default:
            if (C->RxFill < FM_CORE_PAYLOAD_MAX) C->RxPayload[C->RxFill] = B;
            if (++C->RxFill == C->RxLength) {
                C->RxState = 0;
                if (C->RxLength <= FM_CORE_PAYLOAD_MAX) Event(C, C->RxOpcode, C->RxPayload, C->RxLength);
                else C->Stats.Oversize++;
            }
            break;
        }
    }
}

static FM_STATUS Receive(FM_CORE *C, uint32_t TimeoutMs)
{
    uint32_t Got = 0;
    FM_STATUS S = C->Link.Read(C->Link.Context, C->RxChunk, sizeof(C->RxChunk), TimeoutMs, &Got);
    if (S != FmOk) return S;
    if (!Got || Got > sizeof(C->RxChunk)) return FmProtocol;
    FmCoreFeed(C, C->RxChunk, Got);
    return FmOk;
}

static FM_STATUS Wait(FM_CORE *C, uint32_t Mask, uint32_t TimeoutMs)
{
    uint64_t Start = Now(C), Elapsed;
    uint32_t Rounds = 0;
    FM_STATUS S;
    while ((C->EventFlags & Mask) != Mask) {
        uint32_t Slice;
        if (C->Interruptible && C->Link.Cancelled(C->Link.Context)) return FmCancelled;
        Elapsed = Now(C) - Start;
        if (Elapsed >= TimeoutMs || ++Rounds > 4096U) { C->Stats.Timeouts++; return FmTimeout; }
        Slice = TimeoutMs - (uint32_t)Elapsed;
        if (C->Interruptible && Slice > CANCEL_POLL_MS) Slice = CANCEL_POLL_MS;
        S = Receive(C, Slice);
        if (S != FmOk && S != FmTimeout) return S;
    }
    C->EventFlags &= ~Mask;
    return FmOk;
}

FM_STATUS FmCorePoll(FM_CORE *C, uint32_t TimeoutMs)
{
    FM_STATUS S = Receive(C, TimeoutMs);
    uint32_t I;
    if (S == FmTimeout) return FmOk;
    if (S != FmOk) return Fail(C, S);
    /* take what else is queued without waiting long, a bounded number of times */
    for (I = 0; I < FM_CORE_POLL_ROUNDS && (S = Receive(C, 1)) == FmOk; I++) {}
    return (S == FmOk || S == FmTimeout) ? FmOk : Fail(C, S);
}

/* ---- transmit ---------------------------------------------------------- */

static void Begin(FM_CORE *C, uint8_t Op) { C->Tx[0] = 0x01; C->Tx[1] = Op; C->TxLength = 4; }
static void Put8(FM_CORE *C, uint32_t V) { if (C->TxLength < FM_CORE_TX_MAX) C->Tx[C->TxLength] = (uint8_t)V; C->TxLength++; }
static void Put16(FM_CORE *C, uint32_t V) { Put8(C, V); Put8(C, V >> 8); }
static void Put32(FM_CORE *C, uint32_t V) { Put16(C, V); Put16(C, V >> 16); }

static FM_STATUS Send(FM_CORE *C, uint32_t Mask, uint32_t TimeoutMs)
{
    uint32_t Sent = 0, Payload = C->TxLength - 4, Chunk;
    FM_STATUS S;
    if (C->TxLength > FM_CORE_TX_MAX || !C->Link.MaxWrite) return Fail(C, FmInvalid);
    C->Tx[2] = (uint8_t)Payload; C->Tx[3] = (uint8_t)(Payload >> 8);
    C->EventFlags &= ~Mask;
    C->Stats.Commands++; C->Stats.LastOpcode = C->Tx[1]; C->Stats.LastMask = Mask;
    while (Sent < C->TxLength) {
        if (C->Interruptible && C->Link.Cancelled(C->Link.Context)) return Fail(C, FmCancelled);
        Chunk = C->TxLength - Sent;
        if (Chunk > C->Link.MaxWrite) Chunk = C->Link.MaxWrite;
        S = C->Link.Write(C->Link.Context, C->Tx + Sent, Chunk);
        if (S != FmOk) return Fail(C, S);
        C->Stats.Writes++; Sent += Chunk;
    }
    return Fail(C, Wait(C, Mask, TimeoutMs));
}

static FM_STATUS RegRead(FM_CORE *C, uint8_t A, uint16_t *V)
{
    FM_STATUS S;
    Begin(C, OpRegRead); Put8(C, A);
    S = Send(C, EV_REG_READ, COMMAND_MS);
    if (S == FmOk && V) *V = C->RegValue;
    return S;
}
static FM_STATUS RegWrite(FM_CORE *C, uint8_t A, uint16_t V) { Begin(C, OpRegWrite); Put8(C, A); Put16(C, V); return Send(C, EV_REG_WRITE, COMMAND_MS); }
/* Register = (Register & Keep) | Bits, done by the receiver. */
static FM_STATUS Modify(FM_CORE *C, uint8_t A, uint16_t Bits, uint16_t Keep)
{
    Begin(C, OpModify); Put8(C, StepModify); Put8(C, 5); Put8(C, A); Put16(C, Keep); Put16(C, Bits);
    return Send(C, EV_MODIFY, COMMAND_MS);
}
static FM_STATUS TopRead(FM_CORE *C, uint16_t A, uint32_t *V)
{
    FM_STATUS S;
    Begin(C, OpTopRead); Put8(C, C->TopIndex); Put16(C, A);
    S = Send(C, EV_TOP_READ, COMMAND_MS);
    if (S == FmOk && V) *V = C->WideValue;
    return S;
}
static FM_STATUS TopWrite(FM_CORE *C, uint16_t A, uint32_t V)
{
    Begin(C, OpTopWrite); Put8(C, C->TopIndex); Put16(C, A); Put32(C, V);
    return Send(C, EV_TOP_WRITE, COMMAND_MS);
}
static FM_STATUS TopOr(FM_CORE *C, uint16_t A, uint32_t Bits)
{
    uint32_t V; FM_STATUS S = TopRead(C, A, &V);
    return S != FmOk ? S : TopWrite(C, A, V | Bits);
}
static FM_STATUS TopAnd(FM_CORE *C, uint16_t A, uint32_t Keep)
{
    uint32_t V; FM_STATUS S = TopRead(C, A, &V);
    return S != FmOk ? S : TopWrite(C, A, V & Keep);
}
static FM_STATUS HostRead(FM_CORE *C, uint32_t A, uint32_t *V)
{
    FM_STATUS S;
    Begin(C, OpHostRead); Put32(C, A);
    S = Send(C, EV_HOST_READ, COMMAND_MS);
    if (S == FmOk && V) *V = C->WideValue;
    return S;
}
static FM_STATUS HostWrite(FM_CORE *C, uint32_t A, uint32_t V) { Begin(C, OpHostWrite); Put32(C, A); Put32(C, V); return Send(C, EV_HOST_WRITE, COMMAND_MS); }
static FM_STATUS HostOr(FM_CORE *C, uint32_t A, uint32_t Bits)
{
    uint32_t V; FM_STATUS S = HostRead(C, A, &V);
    return S != FmOk ? S : HostWrite(C, A, V | Bits);
}
static FM_STATUS HostAnd(FM_CORE *C, uint32_t A, uint32_t Keep)
{
    uint32_t V; FM_STATUS S = HostRead(C, A, &V);
    return S != FmOk ? S : HostWrite(C, A, V & Keep);
}

/* Sequence steps, appended to a packet opened with Begin(). */
static void SWrite(FM_CORE *C, uint8_t A, uint16_t V) { Put8(C, StepWrite); Put8(C, 3); Put8(C, A); Put16(C, V); }
static void SDelay(FM_CORE *C, uint32_t Us) { Put8(C, StepDelay); Put8(C, 4); Put32(C, Us); }
static void SPoll(FM_CORE *C, uint8_t A, uint16_t Mask, uint16_t V) { Put8(C, StepPoll); Put8(C, 5); Put8(C, A); Put16(C, Mask); Put16(C, V); }
static void SModify(FM_CORE *C, uint8_t A, uint16_t Keep, uint16_t Bits) { Put8(C, StepModify); Put8(C, 5); Put8(C, A); Put16(C, Keep); Put16(C, Bits); }
static void STopWrite(FM_CORE *C, uint16_t A, uint32_t V) { Put8(C, StepTopWrite); Put8(C, 7); Put8(C, C->TopIndex); Put16(C, A); Put32(C, V); }
static void STopPoll(FM_CORE *C, uint16_t A, uint32_t Mask, uint32_t V)
{
    Put8(C, StepTopPoll); Put8(C, 11); Put8(C, C->TopIndex); Put16(C, A); Put32(C, Mask); Put32(C, V);
}

/* ---- CONN SPI clock hopping (64 MHz on listed channels) ----------------- */

static int AltClockPath(uint32_t HwId) { return HwId == 0x1005 || HwId == 0x1002; }

static FM_STATUS Hop64(FM_CORE *C)
{
    uint32_t V, I; FM_STATUS S;
    if ((S = HostRead(C, 0x80021010, &V)) != FmOk) return S;
    C->ConnHwId = V >> 16;
    if (AltClockPath(C->ConnHwId)) S = HostOr(C, 0x80023008, 1U << 21);
    else if ((S = HostOr(C, 0x81021128, 0x1)) == FmOk) S = HostOr(C, 0x81024040, 0x3);
    if (S != FmOk) return S;
    /* Without the ready bit the hop is abandoned and the tune continues at 26 MHz. */
    for (I = 0; I < HOP_POLLS; I++) {
        if ((S = HostRead(C, 0x80021118, &V)) != FmOk) return S;
        if (V & (1U << 27)) break;
        Delay(C, 10);
    }
    if (I == HOP_POLLS) return FmOk;
    if ((S = HostOr(C, 0x81026004, 0x1)) != FmOk) return S;
    for (I = 0; I < HOP_POLLS; I++) {
        if ((S = HostRead(C, 0x81026004, &V)) != FmOk) return S;
        if ((V & 0x18) == 0x10) { if ((S = HostOr(C, 0x81026004, 0x4)) != FmOk) return S; C->Hopped = 1; break; }
        Delay(C, 10);
    }
    return FmOk;
}

static FM_STATUS Hop26(FM_CORE *C)
{
    uint32_t V, I; FM_STATUS S;
    if ((S = HostAnd(C, 0x81026004, ~0x4U)) != FmOk || (S = HostAnd(C, 0x81026004, ~0x1U)) != FmOk) return S;
    for (I = 0; I < HOP_POLLS; I++) {
        if ((S = HostRead(C, 0x81026004, &V)) != FmOk) return S;
        if ((V & 0x18) == 0x08) break;
        Delay(C, 10);
    }
    if ((S = HostRead(C, 0x80021010, &V)) != FmOk) return S;
    C->ConnHwId = V >> 16;
    if (AltClockPath(C->ConnHwId)) S = HostAnd(C, 0x80023008, ~(1U << 21));
    else if ((S = HostAnd(C, 0x81021128, ~0x1U)) == FmOk) S = HostAnd(C, 0x81024040, ~0x3U);
    if (S == FmOk) C->Hopped = 0;
    return S;
}

/* ---- power up ---------------------------------------------------------- */

FM_STATUS FmCoreInit(FM_CORE *C, const FM_LINK *L, uint16_t Adie, uint8_t TopIndex, uint8_t ConnVersion)
{
    Zero(C, sizeof(*C));
    if (!L || !L->Write || !L->Read || !L->Delay || !L->NowMs || !L->LoadFile || !L->Cancelled || !L->MaxWrite ||
        (Adie != 0x6631 && Adie != 0x6635) || ConnVersion <= 2)
        return FmInvalid;
    C->Link = *L; C->Adie = Adie; C->TopIndex = TopIndex; C->ConnVersion = ConnVersion;
    FmRdsReset(&C->Rds);
    return FmOk;
}

void FmCoreForget(FM_CORE *C)
{
    C->Powered = C->Hopped = C->RdsOn = 0;
    C->EventFlags = 0; C->RxState = 0; C->Frequency = 0;
    FmRdsReset(&C->Rds);
}

static FM_STATUS ClockOn(FM_CORE *C, int Deemphasis75)
{
    static const uint32_t Snap6631Host[] = {0x81024030, 0x81021234, 0x81021138};
    static const uint16_t Snap6631Top[] = {0x0C0, 0x0C8, 0x060, 0x0A0};
    static const uint32_t Snap6635Host[] = {0x8102600C, 0x81021500, 0x81021200};
    static const uint16_t Snap6635Top[] = {0x03C, 0xA18, 0x160};
    const uint32_t *SnapHost; const uint16_t *SnapTop;
    uint16_t Base, V; uint32_t I, J = 0, NTop, W; FM_STATUS S;
    int Is6635 = C->Adie == 0x6635;

    if ((S = HostWrite(C, 0x8102600C, 0x801F)) != FmOk || (S = HostWrite(C, 0x81021500, 0x3)) != FmOk ||
        (S = HostOr(C, 0x81021200, 0x00800000)) != FmOk)
        return S;
    if (!Is6635) {
        if ((S = TopOr(C, 0x0C0, 0x18000000)) != FmOk || (S = TopWrite(C, 0xA10, 0xFFFFFFFF)) != FmOk ||
            (S = TopRead(C, 0x024, &C->TopId)) != FmOk)
            return S;
        if ((C->TopId >> 16) != 0x6631) return Fail(C, FmWrongChip);
        Base = 0x060;
    } else {
        if ((S = TopOr(C, 0xA18, 0x0C000000)) != FmOk || (S = TopOr(C, 0xA18, 0x3E000000)) != FmOk ||
            (S = TopOr(C, 0xA18, 0x00001000)) != FmOk)
            return S;
        Base = 0x160;
    }
    Begin(C, OpEnable);
    if (Is6635) STopWrite(C, 0xA00, 0xFFFFFFFF);
    STopWrite(C, Base, 0x30); STopWrite(C, Base, 0x35); SDelay(C, 10);
    STopWrite(C, Base, 0x15); STopWrite(C, Base, 0x05); SDelay(C, 10);
    STopWrite(C, Base, 0x45);
    SWrite(C, 0x7F, 0x801F); SDelay(C, 3000);
    SWrite(C, R_HOST_CTRL, 0x0007); SWrite(C, 0x70, 0x0040);
    SModify(C, 0x61, 0xEFFF, Deemphasis75 ? 0x1000 : 0x0000);
    if ((S = Send(C, EV_ENABLE, COMMAND_MS)) != FmOk) return S;

    /* The stock driver reads these back for its log; they are kept for diagnostics. */
    SnapHost = Is6635 ? Snap6635Host : Snap6631Host;
    SnapTop = Is6635 ? Snap6635Top : Snap6631Top;
    NTop = Is6635 ? 3 : 4;
    for (I = 0; I < 3; I++) { if ((S = HostRead(C, SnapHost[I], &W)) != FmOk) return S; C->Clock[J++] = W; }
    for (I = 0; I < NTop; I++) { if ((S = TopRead(C, SnapTop[I], &W)) != FmOk) return S; C->Clock[J++] = W; }
    {
        static const uint8_t Fm6631[] = {0x7F, R_CHIP_ID, R_HOST_CTRL, 0x61};
        uint32_t NFm = Is6635 ? 3 : 4;
        for (I = 0; I < NFm; I++) { if ((S = RegRead(C, Fm6631[I], &V)) != FmOk) return S; if (J < FM_CORE_CLOCK_SNAPSHOT) C->Clock[J++] = V; }
    }
    if ((S = RegRead(C, R_CHIP_ID, &C->ChipId)) != FmOk) return S;
    return C->ChipId == C->Adie ? FmOk : Fail(C, FmWrongChip);
}

static void FileName(char *Out, uint16_t Adie, uint32_t Version, int Coeff)
{
    static const char Patch[] = "_patch.bin", Coef[] = "_coeff.bin";
    const char *Tail = Coeff ? Coef : Patch;
    uint32_t I = 0;
    Out[I++] = 'm'; Out[I++] = 't'; Out[I++] = '6'; Out[I++] = '6'; Out[I++] = '3';
    Out[I++] = Adie == 0x6635 ? '5' : '1';
    Out[I++] = '_'; Out[I++] = 'f'; Out[I++] = 'm'; Out[I++] = '_'; Out[I++] = 'v';
    Out[I++] = (char)('0' + Version);
    while (*Tail) Out[I++] = *Tail++;
    Out[I] = 0;
}

/* ROM index 0..4 selects v1..v5 exactly; a newer ROM takes the newest file present. */
static FM_STATUS Load(FM_CORE *C, int Coeff, uint32_t *Length, uint8_t *Version)
{
    char Name[32];
    uint32_t Index = C->RomVersion, V, Low, High;
    FM_STATUS S = FmNoFirmware;
    if (Index <= 4) { Low = High = Index + 1; } else { Low = 1; High = 5; }
    for (V = High; V >= Low; V--) {
        *Length = 0;
        FileName(Name, C->Adie, V, Coeff);
        S = C->Link.LoadFile(C->Link.Context, Name, C->File, FM_CORE_FIRMWARE_MAX, Length);
        if (S == FmOk) {
            if (!*Length || *Length > FM_CORE_FIRMWARE_MAX) return Fail(C, FmBadFirmware);
            *Version = (uint8_t)V;
            return FmOk;
        }
        if (S != FmNoFirmware) return Fail(C, S);
    }
    return Fail(C, FmNoFirmware);
}

static FM_STATUS Download(FM_CORE *C, uint8_t Op, uint32_t Mask, uint32_t Length)
{
    uint32_t Segments = Length / SEGMENT + 1, Id, Bytes, I;
    FM_STATUS S;
    if (Segments > 255) return Fail(C, FmBadFirmware);
    for (Id = 0; Id < Segments; Id++) {
        Bytes = Id == Segments - 1 ? Length % SEGMENT : SEGMENT;
        Begin(C, Op); Put8(C, Segments); Put8(C, Id);
        for (I = 0; I < Bytes; I++) Put8(C, C->File[Id * SEGMENT + I]);
        if ((S = Send(C, Mask, COMMAND_MS)) != FmOk) return S;
    }
    return FmOk;
}

static FM_STATUS Dsp(FM_CORE *C)
{
    uint16_t V = 0; uint32_t I, Length; uint8_t Version; FM_STATUS S;
    Stage(C, FmStageRom);
    if ((S = Modify(C, 0x61, 0x8000, 0x7FFF)) != FmOk || (S = Modify(C, 0x61, 0x0002, 0xFFFD)) != FmOk ||
        (S = Modify(C, 0x61, 0x0000, 0xFFFE)) != FmOk)
        return S;
    for (I = 0; I < ROM_POLLS; I++) {
        Delay(C, 1000);
        if ((S = RegRead(C, 0x84, &V)) != FmOk) return S;
        if (V == 1) break;
    }
    if (V != 1) { C->Stats.Timeouts++; return Fail(C, FmTimeout); }
    if ((S = RegRead(C, 0x83, &V)) != FmOk) return S;
    C->RomVersion = (uint16_t)(V >> 8);
    if ((S = Modify(C, 0x61, 0x0000, 0x7FFF)) != FmOk || (S = Modify(C, 0x61, 0x0001, 0xFFFC)) != FmOk) return S;

    Stage(C, FmStagePatch);
    if ((S = Load(C, 0, &Length, &Version)) != FmOk) return S;
    C->PatchBytes = Length; C->PatchVersion = Version;
    if ((S = Download(C, OpPatch, EV_PATCH, Length)) != FmOk) return S;
    Stage(C, FmStageCoeff);
    if ((S = Load(C, 1, &Length, &Version)) != FmOk) return S;
    C->CoeffBytes = Length;
    if ((S = Download(C, OpCoeff, EV_COEFF, Length)) != FmOk) return S;
    if ((S = RegWrite(C, 0x92, 0x0000)) != FmOk || (S = RegWrite(C, 0x90, 0x0040)) != FmOk) return S;
    return RegWrite(C, 0x90, 0x0000);
}

static FM_STATUS Digital(FM_CORE *C)
{
    FM_STATUS S; uint16_t Id;
    Stage(C, FmStageDigital);
    Begin(C, OpEnable);
    SWrite(C, 0x21, 0xE000); SWrite(C, 0xD8, 0x03F0); SWrite(C, 0xD9, 0x3F04); SWrite(C, 0xDA, 0x0014);
    SWrite(C, 0xDB, 0x2A38); SWrite(C, 0x23, 0x4000); SWrite(C, R_INT_MASK, 0x0021); SWrite(C, R_EXT_INT_MASK, 0x0021);
    SWrite(C, R_HOST_CTRL, 0x000F); SModify(C, 0x61, 0xFFFD, 0x0002); SModify(C, 0x61, 0xFFFE, 0x0000);
    SDelay(C, 100000); SPoll(C, 0x64, 0x001F, 0x0002);
    if ((S = Send(C, EV_ENABLE, COMMAND_MS)) != FmOk) return S;
    if ((S = RegRead(C, R_CHIP_ID, &Id)) != FmOk) return S;
    if (Id != C->Adie) return Fail(C, FmNoClock);
    Begin(C, OpEnable);
    SWrite(C, R_HOST_CTRL, 0x0007); SWrite(C, 0x01, 0xBEE8); SWrite(C, 0x03, 0xF6ED); SWrite(C, 0x15, 0x0D80);
    SWrite(C, 0x16, 0x0068); SWrite(C, 0x17, 0x092A); SWrite(C, 0x34, 0x807F); SWrite(C, 0x35, 0x311E);
    if (C->Adie == 0x6635) { SWrite(C, 0x40, 0x0100); SWrite(C, 0x03, 0xFAF5); SWrite(C, 0x05, 0x7A80); }
    SWrite(C, R_HOST_CTRL, 0x000F);
    return Send(C, EV_ENABLE, COMMAND_MS);
}

static FM_STATUS PowerUp(FM_CORE *C, int Deemphasis75)
{
    FM_STATUS S;
    FmCoreForget(C);
    C->Deemphasis75 = (uint8_t)(Deemphasis75 != 0);
    Stage(C, FmStageClock);
    if ((S = ClockOn(C, Deemphasis75)) != FmOk || (S = Dsp(C)) != FmOk || (S = Digital(C)) != FmOk) return S;
    /* I2S output toward the AFE: master, 32 kHz, CONN pad. */
    Stage(C, FmStageAudio);
    if ((S = RegWrite(C, R_I2S, 0xF9AB)) != FmOk || (S = HostWrite(C, 0x81024064, 0x14)) != FmOk ||
        (S = HostWrite(C, 0x81024058, 0x888100C3)) != FmOk || (S = HostWrite(C, 0x81024054, 0x100)) != FmOk)
        return S;
    C->Powered = 1; C->Muted = 0; C->Mono = 0; C->Volume = FM_CORE_MAX_VOLUME;
    Stage(C, FmStageReady);
    return FmOk;
}

FM_STATUS FmCorePowerUp(FM_CORE *C, int Deemphasis75)
{
    FM_STATUS S;
    C->Interruptible = 1;
    S = PowerUp(C, Deemphasis75);
    C->Interruptible = 0;
    return S;
}

FM_STATUS FmCorePowerDown(FM_CORE *C)
{
    uint16_t Base = C->Adie == 0x6635 ? 0x160 : 0x060;
    FM_STATUS S;
    Stage(C, FmStagePowerDown);
    if ((S = HostWrite(C, 0x81024064, 0x4)) != FmOk || (S = HostWrite(C, 0x81024058, 0x88800000)) != FmOk ||
        (S = HostWrite(C, 0x81024054, 0x180)) != FmOk || (S = Hop26(C)) != FmOk ||
        (S = HostAnd(C, 0x81021200, ~0x00800000U)) != FmOk)
        goto Done;
    Begin(C, OpEnable);
    SModify(C, R_I2S, 0xFFF8, 0x0000); SWrite(C, R_HOST_CTRL, 0x330F); SModify(C, 0x61, 0xFFFD, 0x0001);
    SModify(C, 0x6E, 0xFFF8, 0); SModify(C, 0x6E, 0xFFF8, 0); SModify(C, 0x6E, 0xFFF8, 0); SModify(C, 0x6E, 0xFFF8, 0);
    SWrite(C, R_HOST_CTRL, 0x0000); SWrite(C, R_HOST_CTRL, 0x4000); SWrite(C, R_HOST_CTRL, 0x0000);
    STopWrite(C, Base, 0x05); STopWrite(C, Base, 0x15); STopWrite(C, Base, 0x35); STopWrite(C, Base, 0x30);
    STopPoll(C, Base, 0x0000000A, 0x00000000);
    if ((S = Send(C, EV_ENABLE, COMMAND_MS)) != FmOk) goto Done;
    if (C->Adie == 0x6635) S = TopAnd(C, 0xA18, ~0x00001000U);
Done:
    FmCoreForget(C);
    return S;
}

/* ---- tuning ------------------------------------------------------------ */

static FM_STATUS RampDown(FM_CORE *C)
{
    FM_STATUS S;
    if ((S = Hop26(C)) != FmOk || (S = Modify(C, R_HOST_CTRL, 0x0007, 0xFFF0)) != FmOk ||
        (S = Modify(C, 0x0F, 0x0000, 0xF800)) != FmOk || (S = Modify(C, R_HOST_CTRL, 0x000F, 0xFFF0)) != FmOk ||
        (S = Modify(C, R_MAIN_CTRL, 0x0000, 0xFFF0)) != FmOk || (S = Modify(C, R_MAIN_CTRL, 0x0010, 0xFFEF)) != FmOk ||
        (S = RegWrite(C, R_INT_MASK, 0)) != FmOk || (S = RegWrite(C, R_EXT_INT_MASK, 0)) != FmOk)
        return S;
    Begin(C, OpRampDown);
    SModify(C, R_MAIN_CTRL, 0xFFF0, 0x0000); SModify(C, R_MAIN_CTRL, 0xFFFF, 0x0100);
    SPoll(C, 0x69, 0x0001, 0x0001); SModify(C, R_MAIN_CTRL, 0xFEFF, 0x0000); SModify(C, 0x69, 0xFFFF, 0x0001);
    if ((S = Send(C, EV_RAMPDOWN, COMMAND_MS)) != FmOk) return S;
    if ((S = RegWrite(C, R_EXT_INT_MASK, 0x0021)) != FmOk) return S;
    return RegWrite(C, R_INT_MASK, 0x0021);
}

/* The stock driver logs these registers around a tune; they are read the same way. */
static FM_STATUS TuneSnapshot(FM_CORE *C)
{
    static const uint8_t R[] = {R_CHIP_ID, 0x64, 0x69, R_INT_MASK, R_EXT_INT_MASK, R_I2S};
    uint32_t I; FM_STATUS S;
    if ((S = Modify(C, R_HOST_CTRL, 0x0007, 0xFFF0)) != FmOk) return S;
    for (I = 0; I < COUNT(R); I++) if ((S = RegRead(C, R[I], 0)) != FmOk) return S;
    return Modify(C, R_HOST_CTRL, 0x000F, 0xFF00);
}

static int Grid(uint16_t F) { return F >= FM_CORE_FREQ_MIN && F <= FM_CORE_FREQ_MAX && F % 5 == 0; }

static FM_STATUS SetFrequency(FM_CORE *C, uint16_t F)
{
    uint16_t Channel = (uint16_t)(((uint32_t)F - 6400U) * 2U / 10U);
    FM_STATUS S;
    /* VCO recalibration */
    if ((S = Modify(C, R_HOST_CTRL, 0x0007, 0xFFF0)) != FmOk) return S;
    Delay(C, 5);
    if ((S = RegWrite(C, 0x37, 0xF68C)) != FmOk || (S = RegWrite(C, 0x38, 0x0B53)) != FmOk ||
        (S = Modify(C, 0x30, 0x1400, 0xC0FF)) != FmOk || (S = Modify(C, 0x30, 0x4000, 0xBFFF)) != FmOk ||
        (S = RegWrite(C, 0x40, 0x010F)) != FmOk)
        return S;
    Delay(C, 5);
    if ((S = RegWrite(C, 0x36, 0x037A)) != FmOk || (S = RegWrite(C, 0x32, 0x8000)) != FmOk) return S;
    Delay(C, 200);
    if ((S = Modify(C, 0x3D, 0x0004, 0xFFFB)) != FmOk || (S = RegWrite(C, 0x32, 0x0000)) != FmOk) return S;
    Begin(C, OpEnable);
    SModify(C, 0x33, 0xFDFF, 0x0000); SWrite(C, R_HOST_CTRL, 0x0007); SWrite(C, 0x40, 0x01AF); SWrite(C, 0x03, 0xFAF5);
    if (C->Adie == 0x6635) SWrite(C, 0x07, 0x0100);
    SWrite(C, 0x01, 0xEEE8); SWrite(C, 0x3F, 0x3221); SDelay(C, 1000); SPoll(C, 0x3F, 0x001F, 0x0001);
    SWrite(C, 0x3F, 0x0220); SWrite(C, 0x40, 0x0100); SWrite(C, 0x01, 0xAEE8); SWrite(C, 0x30, 0x0000);
    SWrite(C, 0x36, 0x017A);
    if (C->Adie == 0x6635) { SModify(C, 0x3F, 0x0FFF, 0x4000); SModify(C, 0x33, 0xFDFF, 0x0200); }
    SWrite(C, R_HOST_CTRL, 0x000F);
    if ((S = Send(C, EV_ENABLE, COMMAND_MS)) != FmOk) return S;

    if ((S = Modify(C, R_HOST_CTRL, 0x0007, 0xFFF0)) != FmOk || (S = Modify(C, 0x0F, 0x0455, 0xF800)) != FmOk ||
        (S = Modify(C, 0x30, FmTddChannel(C->Adie, F) ? 0x0008 : 0x0000, 0xFFF3)) != FmOk ||
        (S = Modify(C, R_HOST_CTRL, 0x000F, 0xFFF0)) != FmOk || (S = Modify(C, 0x65, Channel, 0xFC00)) != FmOk ||
        (S = Modify(C, 0x65, (uint16_t)(FmChannelParameter(C->Adie, F) << 12), 0x0FFF)) != FmOk)
        return S;
    if (FmHopChannel(F) && (S = Hop64(C)) != FmOk) return S;
    if ((S = TuneSnapshot(C)) != FmOk) return S;
    Begin(C, OpTune);
    SModify(C, R_MAIN_CTRL, 0xFFF8, 0x0001); SDelay(C, 100000);
    if ((S = Send(C, EV_TUNE | EV_TUNE_DONE, COMMAND_MS)) != FmOk) return S;
    return TuneSnapshot(C);
}

static FM_STATUS Tune(FM_CORE *C, uint16_t F)
{
    FM_STATUS S;
    if (!C->Powered) return FmNotPowered;
    if (!Grid(F)) return FmInvalid;
    Stage(C, FmStageTune);
    FmRdsReset(&C->Rds);
    if ((S = RampDown(C)) != FmOk || (S = SetFrequency(C, F)) != FmOk) return S;
    C->Frequency = F;
    C->Notify |= FM_NOTIFY_TUNED;
    return FmOk;
}

FM_STATUS FmCoreTune(FM_CORE *C, uint16_t F)
{
    FM_STATUS S;
    uint8_t Previous = C->Interruptible;
    C->Interruptible = 1;
    S = Tune(C, F);
    C->Interruptible = Previous;
    return S;
}

FM_STATUS FmCoreSoftMuteTune(FM_CORE *C, uint16_t F, FM_CQI *Q, int *Valid)
{
    const uint8_t *P = C->Cqi + 2;   /* answer: type, then {ch, rssi, pamd, pr, fpamd, mr, atdc, prx, atdev, smg, drssi} */
    uint32_t Para;
    FM_STATUS S;
    *Valid = 0;
    if (!C->Powered) return FmNotPowered;
    if (!Grid(F)) return FmInvalid;
    /* A search keeps only parameter 2 of the tune table; listed channels switch to 64 MHz first. */
    Para = FmChannelParameter(C->Adie, F) == 2 ? 2 : 0;
    if ((S = Modify(C, 0x65, (uint16_t)(Para << 12), 0x0FFF)) != FmOk) return S;
    if (FmHopChannel(F) && (S = Hop64(C)) != FmOk) return S;
    C->CqiBytes = 0;
    Begin(C, OpSoftMute); Put8(C, 1); Put16(C, F);
    if ((S = Send(C, EV_SOFT_MUTE, SOFT_MUTE_MS)) != FmOk) return S;
    if (C->CqiBytes < 24) { C->Stats.Malformed++; return Fail(C, FmProtocol); }
    Q->Rssi = Sign(Le16(P + 2), 10);
    Q->Pamd = Sign(Le16(P + 4), 9);
    Q->Mr = Sign(Le16(P + 10), 9);
    {
        int32_t A = (int16_t)Le16(P + 12);
        Q->Atdc = (uint32_t)(A < 0 ? -A : A);
    }
    Q->Prx = P[14];
    Q->Atdev = Le16(P + 16);
    Q->Smg = Le16(P + 18);
    *Valid = FmCqiValid(Q) && !(FmDesenseChannel(F) && Q->Rssi < TH_DESENSE_RSSI);
    return FmOk;
}

static FM_STATUS PreSearch(FM_CORE *C)
{
    FM_STATUS S;
    if ((S = RampDown(C)) != FmOk || (S = HostWrite(C, 0x80101054, 0)) != FmOk) return S;
    return RegWrite(C, R_I2S, 0x0000);
}
static FM_STATUS RestoreSearch(FM_CORE *C)
{
    FM_STATUS S;
    if ((S = RampDown(C)) != FmOk || (S = RegWrite(C, R_I2S, 0xF9AB)) != FmOk) return S;
    return HostWrite(C, 0x80101054, 0x3F35);
}

static int BandValid(const FM_BAND *B)
{
    return B && Grid(B->Min) && Grid(B->Max) && B->Min < B->Max &&
           (B->Spacing == 5 || B->Spacing == 10 || B->Spacing == 20) && (B->Max - B->Min) % B->Spacing == 0;
}

/* Ends a search: restore audio, then tune Final (the station or the start). */
static FM_STATUS EndSearch(FM_CORE *C, FM_STATUS Result, uint16_t Final)
{
    FM_STATUS S;
    if (Result == FmReset || Result == FmLinkFailed) return Result;
    S = RestoreSearch(C);
    /* A cancelled search still needs the complete return tune. */
    if (S == FmOk) S = Tune(C, Final);
    /* A normal search outcome is valid only after the audio route and
     * frequency have been restored. In particular, propagate a lost session. */
    return S != FmOk ? S : Result;
}

static FM_STATUS Budget(FM_CORE *C, uint64_t Start, uint32_t TimeoutMs)
{
    if (C->Link.Cancelled(C->Link.Context)) return FmCancelled;
    if (Now(C) - Start >= TimeoutMs) return FmDeadline;
    return FmOk;
}

FM_STATUS FmCoreSeek(FM_CORE *C, const FM_BAND *B, int Up, int Wrap, uint32_t TimeoutMs, uint16_t *Found)
{
    uint64_t Start = Now(C);
    uint16_t Origin = C->Frequency, F;
    uint32_t Steps, Limit;
    FM_STATUS S, R = FmNotFound;
    FM_CQI Q; int Valid;
    if (!C->Powered) return FmNotPowered;
    if (!BandValid(B) || !Found) return FmInvalid;
    Stage(C, FmStageSearch);
    if (Origin < B->Min || Origin > B->Max) Origin = B->Min;
    F = (uint16_t)(B->Min + (Origin - B->Min) / B->Spacing * B->Spacing);
    Limit = (B->Max - B->Min) / B->Spacing + 1;
    if ((S = PreSearch(C)) != FmOk) return EndSearch(C, S, Origin);
    for (Steps = 0; Steps < Limit; Steps++) {
        if (Up) {
            if (F + B->Spacing > B->Max) { if (!Wrap) break; F = B->Min; } else F = (uint16_t)(F + B->Spacing);
        } else {
            if (F < B->Min + B->Spacing) { if (!Wrap) break; F = B->Max; } else F = (uint16_t)(F - B->Spacing);
        }
        if (F == Origin) break;
        if ((R = Budget(C, Start, TimeoutMs)) != FmOk) break;
        if ((R = FmCoreSoftMuteTune(C, F, &Q, &Valid)) != FmOk) break;
        R = FmNotFound;
        if (Valid) { R = FmOk; break; }
    }
    R = EndSearch(C, R, R == FmOk ? F : Origin);
    if (R == FmOk) *Found = F;
    return Fail(C, R);
}

FM_STATUS FmCoreScan(FM_CORE *C, const FM_BAND *B, uint32_t TimeoutMs, uint16_t *List, uint32_t Capacity, uint32_t *Count)
{
    uint64_t Start = Now(C);
    uint16_t Origin = C->Frequency, F;
    FM_STATUS R = FmOk, S;
    FM_CQI Q; int Valid;
    if (!C->Powered) return FmNotPowered;
    if (!BandValid(B) || !Count || (Capacity && !List)) return FmInvalid;
    *Count = 0;
    Stage(C, FmStageSearch);
    if (Origin < B->Min || Origin > B->Max) Origin = B->Min;
    if ((S = PreSearch(C)) != FmOk) return EndSearch(C, S, Origin);
    for (F = B->Min; F <= B->Max; F = (uint16_t)(F + B->Spacing)) {
        if ((R = Budget(C, Start, TimeoutMs)) != FmOk) break;
        if ((R = FmCoreSoftMuteTune(C, F, &Q, &Valid)) != FmOk) break;
        if (Valid && *Count < Capacity) List[(*Count)++] = F;
    }
    return Fail(C, EndSearch(C, R, Origin));
}

/* ---- audio and status -------------------------------------------------- */

FM_STATUS FmCoreSetMute(FM_CORE *C, int Mute)
{
    uint16_t V; FM_STATUS S;
    if (!C->Powered) return FmNotPowered;
    if ((S = RegRead(C, R_MUTE, &V)) != FmOk) return S;
    if ((S = RegWrite(C, R_MUTE, Mute ? (uint16_t)(V | 0x3) : (uint16_t)(V & ~0x3U))) == FmOk) C->Muted = (uint8_t)(Mute != 0);
    return S;
}
FM_STATUS FmCoreSetVolume(FM_CORE *C, uint32_t Volume)
{
    FM_STATUS S;
    if (!C->Powered) return FmNotPowered;
    if (Volume > FM_CORE_MAX_VOLUME) return FmInvalid;
    if ((S = RegWrite(C, R_VOLUME, FmVolumeGain(Volume))) == FmOk) C->Volume = (uint8_t)Volume;
    return S;
}
FM_STATUS FmCoreSetMono(FM_CORE *C, int Mono)
{
    FM_STATUS S;
    if (!C->Powered) return FmNotPowered;
    if ((S = RegWrite(C, R_HOST_CTRL, 0x0007)) != FmOk || (S = Modify(C, 0x75, Mono ? 0x0008 : 0x0000, 0xFFF7)) != FmOk ||
        (S = RegWrite(C, R_HOST_CTRL, 0x000F)) != FmOk)
        return S;
    C->Mono = (uint8_t)(Mono != 0);
    return FmOk;
}
FM_STATUS FmCoreSetRds(FM_CORE *C, int On)
{
    uint16_t V; FM_STATUS S;
    if (!C->Powered) return FmNotPowered;
    Stage(C, FmStageRds);
    if (On && ((S = RegRead(C, R_RDS_CFG, 0)) != FmOk || (S = RegWrite(C, R_RDS_CFG, 0x0006)) != FmOk)) return S;
    if ((S = RegRead(C, R_MAIN_CTRL, &V)) != FmOk) return S;
    if ((S = RegWrite(C, R_MAIN_CTRL, On ? (uint16_t)(V | 0x10) : (uint16_t)(V & ~0x10U))) != FmOk) return S;
    C->RdsOn = (uint8_t)(On != 0);
    FmRdsReset(&C->Rds);
    return FmOk;
}
FM_STATUS FmCoreSignal(FM_CORE *C, int32_t *Dbm, int *Stereo)
{
    uint16_t V; FM_STATUS S;
    if (!C->Powered) return FmNotPowered;
    if ((S = RegRead(C, R_SIGNAL, &V)) != FmOk) return S;
    *Dbm = FmRssiDbm(Sign(V, 10));
    *Stereo = (V & 0x1000) != 0;
    return FmOk;
}

/* ---- RDS ----------------------------------------------------------------- */

void FmRdsReset(FM_RDS_STATE *R)
{
    Zero(R, sizeof(*R));
    R->RtEnd = 0xFF;
}

static char RdsChar(uint8_t B) { return (B >= 0x20 && B < 0x7F) ? (char)B : (B == 0x0D ? (char)0x0D : '?'); }

static void RdsClearText(FM_RDS_STATE *R)
{
    Zero(R->RtWork, sizeof(R->RtWork)); R->RtMask = 0; R->RtEnd = 0xFF;
}

static int RdsPublishRt(FM_RDS_STATE *R)
{
    uint32_t Length = R->RtEnd != 0xFF ? R->RtEnd : (R->RtLong ? 64U : 32U), Per = R->RtLong ? 4U : 2U;
    uint32_t Need = (Length + Per - 1) / Per, I;
    char Text[65];
    if (!Length || (Need && (R->RtMask & ((1U << Need) - 1U)) != (1U << Need) - 1U)) return 0;
    for (I = 0; I < Length; I++) Text[I] = R->RtWork[I];
    while (Length && Text[Length - 1] == ' ') Length--;
    Text[Length] = 0;
    for (I = 0; I <= Length; I++) if (R->Rt[I] != Text[I]) break;
    if (I > Length && (R->Valid & FM_RDS_RT)) return 0;
    Copy(R->Rt, Text, Length + 1);
    R->Valid |= FM_RDS_RT;
    return 1;
}

/*
 * One AF code of a group 0A block C (IEC 62106 method A; a method B list is
 * read the same way, the tuned frequency only once). 224 + N announces N
 * entries, 1..204 is 87.6..107.9 MHz, 250 says an LF/MF frequency follows,
 * 205 is filler. The list is published when all announced entries arrived.
 */
static int RdsAf(FM_RDS_STATE *R, uint8_t Code)
{
    uint32_t I;
    if (Code >= 224 && Code <= 249) {
        R->AfExpected = (uint8_t)(Code - 224); R->AfSeen = 0; R->AfWorkCount = 0; R->AfSkip = 0;
        if (Code == 224 && (R->Valid & FM_RDS_AF)) {
            R->Valid &= (uint8_t)~FM_RDS_AF; R->AfCount = 0; return 1;
        }
        return 0;
    }
    if (!R->AfExpected || Code == 0 || Code == 205 || Code > 250) return 0;
    if (Code == 250) { R->AfSkip = 1; return 0; }
    R->AfSeen++;
    if (R->AfSkip) {
        R->AfSkip = 0;
    } else {
        uint16_t F = (uint16_t)(8750U + Code * 10U);
        for (I = 0; I < R->AfWorkCount && R->AfWork[I] != F; I++) {}
        if (I == R->AfWorkCount && R->AfWorkCount < FM_RDS_AF_MAX) R->AfWork[R->AfWorkCount++] = F;
    }
    if (R->AfSeen < R->AfExpected) return 0;
    R->AfExpected = 0;
    if ((R->Valid & FM_RDS_AF) && R->AfCount == R->AfWorkCount) {
        for (I = 0; I < R->AfCount && R->Af[I] == R->AfWork[I]; I++) {}
        if (I == R->AfCount) return 0;
    }
    for (I = 0; I < R->AfWorkCount; I++) R->Af[I] = R->AfWork[I];
    R->AfCount = R->AfWorkCount;
    R->Valid |= FM_RDS_AF;
    return 1;
}

int FmRdsGroup(FM_RDS_STATE *R, const uint16_t Blk[4], uint16_t Good, uint16_t Corrected, uint64_t NowMs)
{
    int Changed = 0;
    uint32_t Type, VersionB, Segment, I;
    uint16_t Pi;
    R->Groups++;
    R->CorrectedBits += Corrected;
    for (I = 0; I < 4; I++) if (!(Good & (8U >> I))) R->BadBlocks++;
    if (!(Good & FM_RDS_BLOCK_B)) return 0;
    R->LastGoodMs = NowMs ? NowMs : 1;
    R->Decoded++;
    Type = Blk[1] >> 12; VersionB = (Blk[1] >> 11) & 1U;
    /* PI: block A, or block C' of a version B group; accepted when seen twice. */
    if ((Good & FM_RDS_BLOCK_A) || (VersionB && (Good & FM_RDS_BLOCK_C))) {
        Pi = (Good & FM_RDS_BLOCK_A) ? Blk[0] : Blk[2];
        if (Pi == R->PiCandidate && (!(R->Valid & FM_RDS_PI) || R->Pi != Pi)) {
            if ((R->Valid & FM_RDS_PI) && R->Pi != Pi) {
                R->Valid = 0; R->PsNext = 0; RdsClearText(R); R->RtAbKnown = 0;
                Zero(R->Ps, sizeof(R->Ps)); Zero(R->Rt, sizeof(R->Rt));
                R->AfCount = 0; R->AfExpected = 0;
            }
            R->Pi = Pi; R->Valid |= FM_RDS_PI; Changed = 1;
        }
        R->PiCandidate = Pi;
    }
    if (!(R->Valid & FM_RDS_PTY) || R->Pty != ((Blk[1] >> 5) & 0x1F)) {
        R->Pty = (uint8_t)((Blk[1] >> 5) & 0x1F); R->Valid |= FM_RDS_PTY; Changed = 1;
    }
    if (Type == 0 && !VersionB && (Good & FM_RDS_BLOCK_C)) {
        if (RdsAf(R, (uint8_t)(Blk[2] >> 8))) Changed = 1;
        if (RdsAf(R, (uint8_t)Blk[2])) Changed = 1;
    }
    if (Type == 0) {
        /* PS segments count only in order 0, 1, 2, 3; a gap or a bad block D restarts. */
        Segment = Blk[1] & 3U;
        if (!(Good & FM_RDS_BLOCK_D) || (Segment && Segment != R->PsNext)) {
            R->PsNext = 0;
        } else {
            R->PsWork[Segment * 2] = RdsChar((uint8_t)(Blk[3] >> 8));
            R->PsWork[Segment * 2 + 1] = RdsChar((uint8_t)Blk[3]);
            R->PsNext = (uint8_t)((Segment + 1U) & 3U);
            if (Segment == 3) {
                for (I = 0; I < 8; I++) if (R->Ps[I] != R->PsWork[I]) break;
                if (I < 8 || !(R->Valid & FM_RDS_PS)) {
                    Copy(R->Ps, R->PsWork, 8); R->Ps[8] = 0; R->Valid |= FM_RDS_PS; Changed = 1;
                }
            }
        }
    } else if (Type == 2) {
        uint8_t Ab = (uint8_t)((Blk[1] >> 4) & 1U), Long = (uint8_t)!VersionB;
        uint8_t Chars[4]; uint32_t N = 0, Base;
        Segment = Blk[1] & 0xFU;
        if (!R->RtAbKnown || R->RtAb != Ab || R->RtLong != Long) {
            RdsClearText(R); R->RtAb = Ab; R->RtAbKnown = 1; R->RtLong = Long;
        }
        if (Long && (Good & (FM_RDS_BLOCK_C | FM_RDS_BLOCK_D)) == (FM_RDS_BLOCK_C | FM_RDS_BLOCK_D)) {
            Chars[0] = (uint8_t)(Blk[2] >> 8); Chars[1] = (uint8_t)Blk[2]; Chars[2] = (uint8_t)(Blk[3] >> 8); Chars[3] = (uint8_t)Blk[3];
            N = 4;
        } else if (!Long && (Good & FM_RDS_BLOCK_D)) {
            Chars[0] = (uint8_t)(Blk[3] >> 8); Chars[1] = (uint8_t)Blk[3];
            N = 2;
        }
        Base = Segment * N;
        for (I = 0; I < N; I++) {
            R->RtWork[Base + I] = RdsChar(Chars[I]);
            if (Chars[I] == 0x0D && (R->RtEnd == 0xFF || Base + I < R->RtEnd)) R->RtEnd = (uint8_t)(Base + I);
        }
        if (N) { R->RtMask |= (uint16_t)(1U << Segment); if (RdsPublishRt(R)) Changed = 1; }
    }
    return Changed;
}

int FmCoreRdsSync(const FM_CORE *C)
{
    uint64_t T = C->Rds.LastGoodMs, Now = C->Link.NowMs(C->Link.Context);
    return C->RdsOn && T && Now >= T && Now - T <= 3000U;
}
