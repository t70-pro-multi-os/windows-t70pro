/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "FmMock.h"

static void Fault(FM_MOCK *M, uint32_t Bit)
{
    if (!M->Errors) M->ErrorCommand = M->Commands;
    M->Errors |= Bit;
}
static uint16_t Le16(const uint8_t *P) { return (uint16_t)(P[0] | (P[1] << 8)); }
static uint32_t Le32(const uint8_t *P) { return P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) | ((uint32_t)P[3] << 24); }

uint8_t FmMockFirmwareByte(int Coeff, uint32_t Version, uint32_t Index)
{
    return (uint8_t)(Index * 7U + Version * 13U + (Coeff ? 0x5AU : 0x21U) + (Index >> 8));
}

void FmMockInit(FM_MOCK *M, uint16_t Adie)
{
    uint8_t *P = (uint8_t *)M;
    uint32_t I;
    for (I = 0; I < sizeof(*M); I++) P[I] = 0;
    M->Adie = Adie;
    M->FileVersion = 1;
    M->PatchLength = 1028;
    M->CoeffLength = 1092;
}

void FmMockAddStation(FM_MOCK *M, uint16_t Frequency, int16_t Rssi, uint8_t Stereo)
{
    FM_MOCK_STATION *S;
    if (M->StationCount >= FM_MOCK_STATIONS) return;
    S = &M->Stations[M->StationCount++];
    S->Frequency = Frequency; S->Rssi = Rssi; S->Stereo = Stereo;
    S->Pamd = -20; S->Mr = -10; S->Atdc = 100; S->Prx = 100; S->Atdev = 200; S->Smg = 20000;
}

static const FM_MOCK_STATION *Station(const FM_MOCK *M, uint16_t F)
{
    uint32_t I;
    for (I = 0; I < M->StationCount; I++) if (M->Stations[I].Frequency == F) return &M->Stations[I];
    return 0;
}

/* ---- output ---------------------------------------------------------------- */

static void Push(FM_MOCK *M, uint8_t B)
{
    if (M->OutCount >= FM_MOCK_OUT) { Fault(M, FM_MOCK_E_OVERFLOW); return; }
    M->Out[(M->OutHead + M->OutCount) % FM_MOCK_OUT] = B;
    M->OutCount++;
}

static void Emit(FM_MOCK *M, uint8_t Op, const uint8_t *P, uint32_t N)
{
    uint32_t I;
    if (M->Junk) { Push(M, 0x00); Push(M, 0x7E); Push(M, 0x01); }
    Push(M, 0x04); Push(M, Op); Push(M, (uint8_t)N); Push(M, (uint8_t)(N >> 8));
    for (I = 0; I < N; I++) Push(M, P[I]);
}

static void Ack(FM_MOCK *M, uint8_t Op) { Emit(M, Op, 0, 0); }

void FmMockRaw(FM_MOCK *M, const uint8_t *Data, uint32_t Length)
{
    while (Length--) Push(M, *Data++);
}

uint32_t FmMockRead(FM_MOCK *M, uint8_t *Data, uint32_t Capacity)
{
    uint32_t N = 0;
    while (N < Capacity && M->OutCount) {
        Data[N++] = M->Out[M->OutHead];
        M->OutHead = (M->OutHead + 1) % FM_MOCK_OUT;
        M->OutCount--;
    }
    return N;
}

uint32_t FmMockPending(const FM_MOCK *M) { return M->OutCount; }

void FmMockRds(FM_MOCK *M, const uint16_t (*Groups)[4], const uint8_t *Good, uint32_t Count)
{
    uint8_t P[4 + 12 * 12];
    uint32_t I, J, N = 4;
    if (Count > 12) Count = 12;
    for (I = 0; I < 4; I++) P[I] = 0;
    for (I = 0; I < Count; I++) {
        for (J = 0; J < 4; J++) { P[N++] = (uint8_t)Groups[I][J]; P[N++] = (uint8_t)(Groups[I][J] >> 8); }
        P[N++] = (uint8_t)(I & 3); P[N++] = 0;   /* corrected bits */
        P[N++] = Good[I]; P[N++] = 0;
    }
    Emit(M, 0x0D, P, N);
}

/* ---- register model ------------------------------------------------------------ */

static uint32_t *HostSlot(FM_MOCK *M, uint32_t A)
{
    uint32_t I;
    for (I = 0; I < M->HostCount; I++) if (M->Host[I].Address == A) return &M->Host[I].Value;
    if (M->HostCount >= FM_MOCK_HOST) { Fault(M, FM_MOCK_E_OVERFLOW); return 0; }
    M->Host[M->HostCount].Address = A;
    M->Host[M->HostCount].Value = 0;
    return &M->Host[M->HostCount++].Value;
}

uint32_t FmMockHost(const FM_MOCK *M, uint32_t A)
{
    uint32_t I;
    for (I = 0; I < M->HostCount; I++) if (M->Host[I].Address == A) return M->Host[I].Value;
    return 0;
}

static uint32_t HostRead(FM_MOCK *M, uint32_t A)
{
    uint32_t V = FmMockHost(M, A);
    if (A == 0x81026004) return (V & ~0x18U) | ((V & 1U) ? 0x10U : 0x08U);
    if (A == 0x80021118) return M->HopNeverReady ? 0 : 1U << 27;
    if (A == 0x80021010) return M->ConnHwId << 16;
    return V;
}

static uint16_t FmRead(FM_MOCK *M, uint8_t A)
{
    const FM_MOCK_STATION *S;
    switch (A) {
    case 0x62:
        if (M->WrongChip) return 0x6632;
        return (M->NoClockAfterDigital && M->DigitalDone) ? 0 : M->Adie;
    case 0x83: return (uint16_t)(M->RomVersion << 8);
    case 0x84: return M->RomNeverReady ? 0 : 1;
    case 0x6C:
        S = Station(M, M->Tuned);
        return S ? (uint16_t)((S->Rssi & 0x3FF) | (S->Stereo ? 0x1000 : 0)) : (uint16_t)(-420 & 0x3FF);
    default: return M->Fm[A];
    }
}

static uint32_t TopRead(FM_MOCK *M, uint16_t A)
{
    if (A == 0x024) return M->WrongTopId ? 0x66320000U : (M->Adie == 0x6631 ? 0x66310000U : 0);
    return A < FM_MOCK_TOP ? M->Top[A] : 0;
}

static void PowerOff(FM_MOCK *M)
{
    M->Clocked = M->DspStarted = M->DigitalDone = 0;
    M->Done[0] = M->Done[1] = 0;
    M->NextSegment[0] = M->NextSegment[1] = 0;
    M->Tuned = 0;
}

static void TopWrite(FM_MOCK *M, uint16_t A, uint32_t V)
{
    uint16_t Base = M->Adie == 0x6635 ? 0x160 : 0x060;
    if (A < FM_MOCK_TOP) M->Top[A] = V;
    if (A == Base && V == 0x45) M->Clocked = 1;
    if (A == Base && V == 0x30 && M->Clocked) PowerOff(M);
}

static void FmWrite(FM_MOCK *M, uint8_t A, uint16_t V)
{
    if (!M->Clocked) Fault(M, FM_MOCK_E_ORDER);
    M->Fm[A] = V;
    if (A == 0x61 && (V & 0x8000)) M->DspStarted = 1;
}

/* Runs the steps of a sequence packet; returns 0 when a step is malformed. */
static int Steps(FM_MOCK *M, const uint8_t *P, uint32_t N)
{
    uint32_t I = 0;
    while (I < N) {
        uint8_t Step, Len;
        if (N - I < 2) return 0;
        Step = P[I]; Len = P[I + 1];
        if (N - I - 2 < Len) return 0;
        const uint8_t *Q = P + I + 2;
        switch (Step) {
        case 0x80:
            if (Len != 3) return 0;
            FmWrite(M, Q[0], Le16(Q + 1));
            break;
        case 0x81:
            if (Len != 4) return 0;
            M->DelayUs += Le32(Q);
            break;
        case 0x82:
            if (Len != 5) return 0;
            if (Q[0] == 0x64 && Le16(Q + 1) == 0x001F && Le16(Q + 3) == 0x0002) M->DigitalDone = 1;
            if ((FmRead(M, Q[0]) & Le16(Q + 1)) != Le16(Q + 3))
                M->Fm[Q[0]] = (uint16_t)((M->Fm[Q[0]] & ~Le16(Q + 1)) | Le16(Q + 3));
            break;
        case 0x83:
            if (Len != 5) return 0;
            FmWrite(M, Q[0], (uint16_t)((M->Fm[Q[0]] & Le16(Q + 1)) | Le16(Q + 3)));
            break;
        case 0x85:
            if (Len != 7 || Q[0] != 5) return 0;
            TopWrite(M, Le16(Q + 1), Le32(Q + 3));
            break;
        case 0x86:
            if (Len != 11 || Q[0] != 5) return 0;
            if (Le16(Q + 1) < FM_MOCK_TOP) {
                uint32_t *T = &M->Top[Le16(Q + 1)];
                if ((*T & Le32(Q + 3)) != Le32(Q + 7)) *T = (*T & ~Le32(Q + 3)) | Le32(Q + 7);
            }
            break;
        default:
            return 0;
        }
        I += 2U + Len;
    }
    return 1;
}

static void Download(FM_MOCK *M, int K, const uint8_t *P, uint32_t N)
{
    uint32_t Total = K ? M->CoeffLength : M->PatchLength, Expect, I;
    uint8_t Count, Id;
    if (N < 2 || !M->Clocked || !M->DspStarted || (K && !M->Done[0])) { Fault(M, FM_MOCK_E_ORDER); return; }
    Count = P[0]; Id = P[1];
    if (Id == 0) { M->Segments[K] = Count; M->Received[K] = 0; M->Done[K] = 0; }
    if (Id != M->NextSegment[K] || Count != M->Segments[K] || Count != Total / 512U + 1U) { Fault(M, FM_MOCK_E_DOWNLOAD); return; }
    Expect = Id == Count - 1U ? Total % 512U : 512U;
    if (N - 2U != Expect) { Fault(M, FM_MOCK_E_DOWNLOAD); return; }
    for (I = 0; I < Expect; I++)
        if (!M->AnyContent && P[2 + I] != FmMockFirmwareByte(K, M->FileVersion, M->Received[K] + I)) { Fault(M, FM_MOCK_E_DOWNLOAD); return; }
    M->Received[K] += Expect;
    M->NextSegment[K] = (uint8_t)(Id + 1U);
    if (Id == Count - 1U) { M->Done[K] = 1; M->NextSegment[K] = 0; }
    Ack(M, (uint8_t)(K ? 0x13 : 0x12));
}

static void SoftMute(FM_MOCK *M, uint16_t F)
{
    const FM_MOCK_STATION *S = Station(M, F);
    uint16_t Field[11];
    uint8_t P[24];
    uint32_t I;
    Field[0] = (uint16_t)((F - 6400U) * 2U / 10U);
    Field[1] = (uint16_t)((S ? S->Rssi : -420) & 0x3FF);
    Field[2] = (uint16_t)((S ? S->Pamd : 40) & 0x1FF);
    Field[3] = 0; Field[4] = 0;
    Field[5] = (uint16_t)((S ? S->Mr : -120) & 0x1FF);
    Field[6] = S ? S->Atdc : 9000;
    Field[7] = S ? S->Prx : 10;
    Field[8] = S ? S->Atdev : 0;
    Field[9] = S ? S->Smg : 0;
    Field[10] = 0;
    P[0] = 1; P[1] = 0;
    for (I = 0; I < 11; I++) { P[2 + I * 2] = (uint8_t)Field[I]; P[3 + I * 2] = (uint8_t)(Field[I] >> 8); }
    Emit(M, 0x17, P, sizeof(P));
}

static void Command(FM_MOCK *M, uint8_t Op, const uint8_t *P, uint32_t N)
{
    uint8_t R[4];
    uint32_t V, *H;
    M->Commands++;
    if (M->LogLength + 4U + N <= FM_MOCK_LOG) {
        uint32_t I;
        M->Log[M->LogLength++] = 0x01; M->Log[M->LogLength++] = Op;
        M->Log[M->LogLength++] = (uint8_t)N; M->Log[M->LogLength++] = (uint8_t)(N >> 8);
        for (I = 0; I < N; I++) M->Log[M->LogLength++] = P[I];
    } else {
        Fault(M, FM_MOCK_E_OVERFLOW);
    }
    if (M->SilentAfter && M->Commands > M->SilentAfter) return;
    switch (Op) {
    case 0x03:
        if (N != 1) break;
        if (!M->Clocked) Fault(M, FM_MOCK_E_ORDER);
        V = FmRead(M, P[0]); R[0] = (uint8_t)V; R[1] = (uint8_t)(V >> 8);
        Emit(M, Op, R, 2);
        return;
    case 0x04:
        if (N != 3) break;
        FmWrite(M, P[0], Le16(P + 1)); Ack(M, Op);
        return;
    case 0x11:
        if (N != 7 || !Steps(M, P, N)) { Fault(M, FM_MOCK_E_STEP); return; }
        Ack(M, Op);
        return;
    case 0x07:
    case 0x0E:
        if (Op == 0x0E && !M->DigitalDone) Fault(M, FM_MOCK_E_ORDER);
        if (!Steps(M, P, N)) { Fault(M, FM_MOCK_E_STEP); return; }
        if (Op == 0x0E) M->RampDowns++;
        Ack(M, Op);
        return;
    case 0x09:
        if (!M->DigitalDone) Fault(M, FM_MOCK_E_ORDER);
        if (!Steps(M, P, N)) { Fault(M, FM_MOCK_E_STEP); return; }
        M->Tuned = (uint16_t)(6400U + (M->Fm[0x65] & 0x3FFU) * 5U);
        M->Tunes++;
        Ack(M, Op);
        R[0] = 1; Emit(M, Op, R, 1);
        return;
    case 0x12:
    case 0x13:
        Download(M, Op == 0x13, P, N);
        return;
    case 0x17:
        if (N != 3 || P[0] != 1) break;
        if (!M->DigitalDone) Fault(M, FM_MOCK_E_ORDER);
        if (M->Fm[0x9B] != 0) Fault(M, FM_MOCK_E_SEARCH);
        M->SoftMuteTunes++;
        SoftMute(M, Le16(P + 1));
        return;
    case 0x18:
        if (N != 4) break;
        V = HostRead(M, Le32(P));
        R[0] = (uint8_t)V; R[1] = (uint8_t)(V >> 8); R[2] = (uint8_t)(V >> 16); R[3] = (uint8_t)(V >> 24);
        Emit(M, Op, R, 4);
        return;
    case 0x19:
        if (N != 8) break;
        if ((H = HostSlot(M, Le32(P))) != 0) *H = Le32(P + 4);
        M->HostWrites++;
        Ack(M, Op);
        return;
    case 0x20:
        if (N != 7 || P[0] != 5) break;
        TopWrite(M, Le16(P + 1), Le32(P + 3)); Ack(M, Op);
        return;
    case 0x21:
        if (N != 3 || P[0] != 5) break;
        V = TopRead(M, Le16(P + 1));
        R[0] = (uint8_t)V; R[1] = (uint8_t)(V >> 8); R[2] = (uint8_t)(V >> 16); R[3] = (uint8_t)(V >> 24);
        Emit(M, Op, R, 4);
        return;
    default:
        break;
    }
    Fault(M, FM_MOCK_E_FRAME);
}

void FmMockWrite(FM_MOCK *M, const uint8_t *Data, uint32_t Length)
{
    uint32_t I, Need;
    for (I = 0; I < Length; I++) {
        if (M->InFill >= sizeof(M->In)) { Fault(M, FM_MOCK_E_FRAME); M->InFill = 0; }
        if (!M->InFill && Data[I] != 0x01) { Fault(M, FM_MOCK_E_FRAME); continue; }
        M->In[M->InFill++] = Data[I];
        if (M->InFill < 4) continue;
        Need = 4U + Le16(M->In + 2);
        if (M->InFill == Need) {
            Command(M, M->In[1], M->In + 4, Need - 4U);
            M->InFill = 0;
        }
    }
}

uint32_t FmMockCount(const FM_MOCK *M, uint8_t Op)
{
    uint32_t O = 0, N = 0;
    while (O + 4 <= M->LogLength) {
        if (M->Log[O + 1] == Op) N++;
        O += 4U + Le16(M->Log + O + 2);
    }
    return N;
}

int32_t FmMockFind(const FM_MOCK *M, uint8_t Op, uint32_t Nth)
{
    uint32_t O = 0;
    while (O + 4 <= M->LogLength) {
        if (M->Log[O + 1] == Op && !Nth--) return (int32_t)O;
        O += 4U + Le16(M->Log + O + 2);
    }
    return -1;
}
