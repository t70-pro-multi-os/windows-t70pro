// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Freestanding printf/scanf/strtod for the bionic shim. Floating-point
 * conversions are exact: doubles are expanded to all their decimal digits
 * with integer arithmetic and rounded half to even, which is what bionic
 * (gdtoa) and glibc produce in the default rounding mode.
 */
#include "MnlFormat.h"

#define BIG_WORDS 150
#define MAX_DIGITS 800    /* significant decimal digits kept when parsing */
#define EXACT_DIGITS 800  /* a double has at most 767 significant digits */

typedef struct {
    uint32_t W[BIG_WORDS];
    int N;
} BIG;

static uint64_t Load64(const void *P)
{
    uint64_t V;
    __builtin_memcpy(&V, P, 8);
    return V;
}

static void BigSet(BIG *B, uint64_t V)
{
    B->N = 0;
    while (V) {
        B->W[B->N++] = (uint32_t)V;
        V >>= 32;
    }
}

static int BigIsZero(const BIG *B) { return B->N == 0; }

static int BigMulAdd(BIG *B, uint32_t M, uint32_t A)
{
    uint64_t Carry = A;
    for (int I = 0; I < B->N; I++) {
        uint64_t T = (uint64_t)B->W[I] * M + Carry;
        B->W[I] = (uint32_t)T;
        Carry = T >> 32;
    }
    if (Carry) {
        if (B->N == BIG_WORDS) {
            return -1;
        }
        B->W[B->N++] = (uint32_t)Carry;
    }
    return 0;
}

static int BigMulPow5(BIG *B, int K)
{
    static const uint32_t Pow5[14] = {1, 5, 25, 125, 625, 3125, 15625, 78125, 390625, 1953125,
                                      9765625, 48828125, 244140625, 1220703125};
    while (K >= 13) {
        if (BigMulAdd(B, Pow5[13], 0)) {
            return -1;
        }
        K -= 13;
    }
    return K ? BigMulAdd(B, Pow5[K], 0) : 0;
}

static int BigShl(BIG *B, int Bits)
{
    if (BigIsZero(B) || Bits == 0) {
        return 0;
    }
    int Words = Bits / 32;
    int Rest = Bits % 32;
    if (B->N + Words + 1 > BIG_WORDS) {
        return -1;
    }
    if (Rest) {
        uint32_t Top = 0;
        for (int I = B->N - 1; I >= 0; I--) {
            uint32_t W = B->W[I];
            if (I == B->N - 1) {
                Top = W >> (32 - Rest);
            }
            B->W[I] = (W << Rest) | (I ? B->W[I - 1] >> (32 - Rest) : 0);
        }
        if (Top) {
            B->W[B->N++] = Top;
        }
    }
    if (Words) {
        for (int I = B->N - 1; I >= 0; I--) {
            B->W[I + Words] = B->W[I];
        }
        for (int I = 0; I < Words; I++) {
            B->W[I] = 0;
        }
        B->N += Words;
    }
    return 0;
}

static int BigMulPow10(BIG *B, int K)
{
    if (BigMulPow5(B, K)) {
        return -1;
    }
    return BigShl(B, K);
}

static void BigShr1(BIG *B)
{
    for (int I = 0; I < B->N; I++) {
        B->W[I] = (B->W[I] >> 1) | (I + 1 < B->N ? B->W[I + 1] << 31 : 0);
    }
    while (B->N && B->W[B->N - 1] == 0) {
        B->N--;
    }
}

static int BigCmp(const BIG *A, const BIG *B)
{
    if (A->N != B->N) {
        return A->N < B->N ? -1 : 1;
    }
    for (int I = A->N - 1; I >= 0; I--) {
        if (A->W[I] != B->W[I]) {
            return A->W[I] < B->W[I] ? -1 : 1;
        }
    }
    return 0;
}

static void BigSub(BIG *A, const BIG *B)
{
    int64_t Borrow = 0;
    for (int I = 0; I < A->N; I++) {
        int64_t T = (int64_t)A->W[I] - (I < B->N ? B->W[I] : 0) - Borrow;
        Borrow = T < 0;
        A->W[I] = (uint32_t)T;
    }
    while (A->N && A->W[A->N - 1] == 0) {
        A->N--;
    }
}

static int BigBitLen(const BIG *B)
{
    if (!B->N) {
        return 0;
    }
    return (B->N - 1) * 32 + (32 - __builtin_clz(B->W[B->N - 1]));
}

static uint32_t BigDivSmall(BIG *B, uint32_t D)
{
    uint64_t Rem = 0;
    for (int I = B->N - 1; I >= 0; I--) {
        uint64_t T = (Rem << 32) | B->W[I];
        B->W[I] = (uint32_t)(T / D);
        Rem = T % D;
    }
    while (B->N && B->W[B->N - 1] == 0) {
        B->N--;
    }
    return (uint32_t)Rem;
}

/* Top 64 bits of B (B has Len > 64 bits); Sticky collects the rest. */
static uint64_t BigTop64(const BIG *B, int *Sticky)
{
    int Len = BigBitLen(B);
    int Drop = Len - 64;
    uint64_t Q = 0;
    for (int Bit = 63; Bit >= 0; Bit--) {
        int Pos = Drop + Bit;
        if (B->W[Pos / 32] >> (Pos % 32) & 1) {
            Q |= 1ull << Bit;
        }
    }
    for (int Pos = 0; Pos < Drop && !*Sticky; Pos++) {
        if (B->W[Pos / 32] >> (Pos % 32) & 1) {
            *Sticky = 1;
        }
    }
    return Q;
}

/* --------------------------------------------------------------------- */
/* Binary rounding shared by decimal and hexadecimal parsing.            */

/* Value = (Q + fraction) * 2^-S with Sticky meaning a nonzero fraction
 * below Q's last bit. Returns IEEE bits for Prec 53 (double) or 24 (float)
 * and sets *Range on overflow or underflow to zero. */
static uint64_t RoundBinary(uint64_t Q, int S, int Sticky, int Prec, int *Range)
{
    int Bias = Prec == 53 ? 1023 : 127;
    int MinLsb = Prec == 53 ? -1074 : -149;
    int MaxLsb = Prec == 53 ? 971 : 104;
    int ExpBits = Prec == 53 ? 11 : 8;
    if (!Q) {
        return 0;
    }
    int Len = 64 - __builtin_clzll(Q);
    int Drop = Len - Prec;
    int64_t Lsb = (int64_t)Drop - S;
    if (Lsb < MinLsb) {
        Drop += (int)(MinLsb - Lsb);
        Lsb = MinLsb;
    }
    uint64_t M;
    if (Drop <= 0) {
        M = Q << -Drop;
    } else if (Drop > 64) {
        M = 0;
        *Range = 1;
        return 0;
    } else {
        uint64_t Rem = Drop == 64 ? Q : Q & ((1ull << Drop) - 1);
        uint64_t Half = 1ull << (Drop - 1);
        M = Drop == 64 ? 0 : Q >> Drop;
        if (Rem > Half || (Rem == Half && (Sticky || (M & 1)))) {
            M++;
        }
        if (M == 1ull << Prec) {
            M >>= 1;
            Lsb++;
        }
    }
    if (!M) {
        *Range = 1;
        return 0;
    }
    if (Lsb > MaxLsb) {
        *Range = 1;
        return (uint64_t)((1u << ExpBits) - 1) << (Prec - 1);
    }
    if (M >= 1ull << (Prec - 1)) {
        uint64_t Biased = (uint64_t)(Lsb + (Prec - 1) + Bias);
        return Biased << (Prec - 1) | (M - (1ull << (Prec - 1)));
    }
    if (M < 1ull << (Prec - 1) && Lsb == MinLsb) {
        /* subnormal */
        return M;
    }
    return M;
}

static double BitsToDouble(uint64_t Bits)
{
    double D;
    __builtin_memcpy(&D, &Bits, 8);
    return D;
}

static float BitsToFloat(uint32_t Bits)
{
    float F;
    __builtin_memcpy(&F, &Bits, 4);
    return F;
}

static int IsSpace(int C) { return C == ' ' || (C >= '\t' && C <= '\r'); }
static int Lower(int C) { return C >= 'A' && C <= 'Z' ? C + 32 : C; }
static int HexValue(int C)
{
    if (C >= '0' && C <= '9') return C - '0';
    C = Lower(C);
    if (C >= 'a' && C <= 'f') return C - 'a' + 10;
    return -1;
}

static int MatchWord(const char *P, const char *Word)
{
    int I = 0;
    for (; Word[I]; I++) {
        if (Lower((unsigned char)P[I]) != Word[I]) {
            return 0;
        }
    }
    return I;
}

/* Returns IEEE bits in *Out (Prec 53 or 24) and the end of the number. */
static const char *ParseReal(const char *Text, int Prec, uint64_t *Out, int *Range)
{
    const char *P = Text;
    int Negative = 0;
    uint64_t SignBit = Prec == 53 ? 1ull << 63 : 1ull << 31;
    uint64_t InfBits = Prec == 53 ? 0x7ff0000000000000ull : 0x7f800000ull;
    uint64_t NanBits = Prec == 53 ? 0x7ff8000000000000ull : 0x7fc00000ull;
    *Out = 0;
    *Range = 0;
    while (IsSpace((unsigned char)*P)) P++;
    if (*P == '+' || *P == '-') {
        Negative = *P == '-';
        P++;
    }
    int N;
    if ((N = MatchWord(P, "inf"))) {
        P += N;
        if ((N = MatchWord(P, "inity"))) P += N;
        *Out = InfBits | (Negative ? SignBit : 0);
        return P;
    }
    if ((N = MatchWord(P, "nan"))) {
        P += N;
        if (*P == '(') {
            const char *Q = P + 1;
            while ((*Q >= '0' && *Q <= '9') || (Lower((unsigned char)*Q) >= 'a' && Lower((unsigned char)*Q) <= 'z') || *Q == '_') Q++;
            if (*Q == ')') P = Q + 1;
        }
        *Out = NanBits | (Negative ? SignBit : 0);
        return P;
    }
    if (P[0] == '0' && Lower((unsigned char)P[1]) == 'x' &&
        (HexValue((unsigned char)P[2]) >= 0 || (P[2] == '.' && HexValue((unsigned char)P[3]) >= 0))) {
        P += 2;
        uint64_t Q = 0;
        int Sticky = 0, Digits = 0, Seen = 0;
        int64_t Exp2 = 0;
        for (int Dot = 0;; P++) {
            int V = HexValue((unsigned char)*P);
            if (*P == '.' && !Dot) {
                Dot = 1;
                continue;
            }
            if (V < 0) break;
            Seen = 1;
            if (!Digits && !V) {
                if (Dot) Exp2 -= 4;
                continue;
            }
            if (Digits < 16) {
                Q = Q << 4 | (uint64_t)V;
                Digits++;
                if (Dot) Exp2 -= 4;
            } else {
                if (V) Sticky = 1;
                if (!Dot) Exp2 += 4;
            }
        }
        (void)Seen;
        if (Lower((unsigned char)*P) == 'p') {
            const char *E = P + 1;
            int ENeg = 0;
            if (*E == '+' || *E == '-') ENeg = *E++ == '-';
            if (*E >= '0' && *E <= '9') {
                int64_t X = 0;
                while (*E >= '0' && *E <= '9') {
                    if (X < 100000) X = X * 10 + (*E - '0');
                    E++;
                }
                Exp2 += ENeg ? -X : X;
                P = E;
            }
        }
        if (Q) {
            int Shift = __builtin_clzll(Q);
            Q <<= Shift;
            Exp2 -= Shift;
            if (Exp2 > 4000) Exp2 = 4000;
            if (Exp2 < -4000) Exp2 = -4000;
            *Out = RoundBinary(Q, (int)-Exp2, Sticky, Prec, Range);
        }
        if (Negative) *Out |= SignBit;
        return P;
    }

    char Digits[MAX_DIGITS + 1];
    int Count = 0, Sticky = 0, Any = 0;
    int64_t Exp10 = 0;
    int Dot = 0;
    for (;; P++) {
        if (*P == '.' && !Dot) {
            Dot = 1;
            continue;
        }
        if (*P < '0' || *P > '9') break;
        Any = 1;
        if (!Count && *P == '0') {
            if (Dot) Exp10--;
            continue;
        }
        if (Count < MAX_DIGITS) {
            Digits[Count++] = (char)(*P - '0');
            if (Dot) Exp10--;
        } else {
            if (*P != '0') Sticky = 1;
            if (!Dot) Exp10++;
        }
    }
    if (!Any) {
        return Text;
    }
    if (Lower((unsigned char)*P) == 'e') {
        const char *E = P + 1;
        int ENeg = 0;
        if (*E == '+' || *E == '-') ENeg = *E++ == '-';
        if (*E >= '0' && *E <= '9') {
            int64_t X = 0;
            while (*E >= '0' && *E <= '9') {
                if (X < 100000) X = X * 10 + (*E - '0');
                E++;
            }
            Exp10 += ENeg ? -X : X;
            P = E;
        }
    }
    if (!Count) {
        *Out = Negative ? SignBit : 0;
        return P;
    }
    if (Sticky) {
        /* digits past MAX_DIGITS: a trailing 1 keeps the value strictly
         * between its neighbours without creating a false tie */
        Digits[Count++] = 1;
        Exp10--;
    }
    int64_t Lead = Exp10 + Count - 1;
    if (Lead > 310) {
        *Range = 1;
        *Out = InfBits | (Negative ? SignBit : 0);
        return P;
    }
    if (Lead < -330) {
        *Range = 1;
        *Out = Negative ? SignBit : 0;
        return P;
    }
    BIG Num;
    BigSet(&Num, 0);
    for (int I = 0; I < Count;) {
        uint32_t Chunk = 0, Mul = 1;
        for (int K = 0; K < 9 && I < Count; K++, I++) {
            Chunk = Chunk * 10 + (uint32_t)Digits[I];
            Mul *= 10;
        }
        if (BigIsZero(&Num)) {
            BigSet(&Num, Chunk);
        } else {
            BigMulAdd(&Num, Mul, Chunk);
        }
    }
    uint64_t Q;
    int S;
    int BinSticky = 0;
    if (Exp10 >= 0) {
        BigMulPow10(&Num, (int)Exp10);
        int Len = BigBitLen(&Num);
        if (Len > 64) {
            Q = BigTop64(&Num, &BinSticky);
            S = -(Len - 64);
        } else {
            Q = (uint64_t)Num.W[0] | (Num.N > 1 ? (uint64_t)Num.W[1] << 32 : 0);
            S = 0;
        }
    } else {
        BIG Den;
        BigSet(&Den, 1);
        BigMulPow10(&Den, (int)-Exp10);
        int Shift = BigBitLen(&Den) - BigBitLen(&Num) + 63;
        if (Shift >= 0) {
            BigShl(&Num, Shift);
        } else {
            BigShl(&Den, -Shift);
        }
        BigShl(&Den, 63);
        Q = 0;
        for (int Bit = 63; Bit >= 0; Bit--) {
            if (BigCmp(&Num, &Den) >= 0) {
                BigSub(&Num, &Den);
                Q |= 1ull << Bit;
            }
            BigShr1(&Den);
        }
        BinSticky = !BigIsZero(&Num);
        S = Shift;
    }
    *Out = RoundBinary(Q, S, BinSticky, Prec, Range);
    if (Negative) *Out |= SignBit;
    return P;
}

double MnlStrToD(const char *Text, const char **End)
{
    uint64_t Bits;
    int Range;
    const char *P = ParseReal(Text, 53, &Bits, &Range);
    if (End) *End = P;
    return BitsToDouble(Bits);
}

float MnlStrToF(const char *Text, const char **End)
{
    uint64_t Bits;
    int Range;
    const char *P = ParseReal(Text, 24, &Bits, &Range);
    if (End) *End = P;
    return BitsToFloat((uint32_t)Bits);
}

static uint64_t ParseUnsigned(const char *Text, const char **End, int Base, int *Negative,
                              int *Overflow, int Limit)
{
    const char *P = Text;
    const char *Stop = Limit > 0 ? Text + Limit : 0;
#define AVAIL(Q) (!Stop || (Q) < Stop)
    *Negative = 0;
    *Overflow = 0;
    if (End) *End = Text;
    while (AVAIL(P) && IsSpace((unsigned char)*P) && !Stop) P++;
    if (AVAIL(P) && (*P == '+' || *P == '-')) {
        *Negative = *P == '-';
        P++;
    }
    if ((Base == 0 || Base == 16) && AVAIL(P + 2) && P[0] == '0' && Lower((unsigned char)P[1]) == 'x' &&
        HexValue((unsigned char)P[2]) >= 0) {
        P += 2;
        Base = 16;
    } else if (Base == 0) {
        Base = AVAIL(P) && *P == '0' ? 8 : 10;
    }
    if (Base < 2 || Base > 36) {
        return 0;
    }
    uint64_t V = 0;
    int Any = 0;
    while (AVAIL(P)) {
        int C = Lower((unsigned char)*P);
        int D = C >= '0' && C <= '9' ? C - '0' : C >= 'a' && C <= 'z' ? C - 'a' + 10 : 99;
        if (D >= Base) break;
        if (V > (UINT64_MAX - (uint64_t)D) / (uint64_t)Base) {
            *Overflow = 1;
            V = UINT64_MAX;
        } else if (!*Overflow) {
            V = V * (uint64_t)Base + (uint64_t)D;
        }
        Any = 1;
        P++;
    }
#undef AVAIL
    if (Any && End) *End = P;
    return Any ? V : 0;
}

int64_t MnlStrToL(const char *Text, const char **End, int Base, int *Overflow)
{
    int Negative, Over;
    uint64_t V = ParseUnsigned(Text, End, Base, &Negative, &Over, 0);
    if (Negative) {
        if (Over || V > (uint64_t)INT64_MAX + 1) {
            Over = 1;
            V = (uint64_t)INT64_MAX + 1;
        }
        if (Overflow) *Overflow = Over;
        return (int64_t)(0 - V);
    }
    if (Over || V > (uint64_t)INT64_MAX) {
        Over = 1;
        V = INT64_MAX;
    }
    if (Overflow) *Overflow = Over;
    return (int64_t)V;
}

uint64_t MnlStrToUL(const char *Text, const char **End, int Base, int *Overflow)
{
    int Negative, Over;
    uint64_t V = ParseUnsigned(Text, End, Base, &Negative, &Over, 0);
    if (Overflow) *Overflow = Over;
    if (Over) return UINT64_MAX;
    return Negative ? 0 - V : V;
}

/* --------------------------------------------------------------------- */
/* AAPCS64 va_arg                                                        */

static uint64_t VaGp(MNL_VA_LIST *Va)
{
    if (Va->GrOffs < 0) {
        uint64_t V = Load64((const char *)Va->GrTop + Va->GrOffs);
        Va->GrOffs += 8;
        return V;
    }
    uint64_t V = Load64(Va->Stack);
    Va->Stack = (char *)Va->Stack + 8;
    return V;
}

static double VaFp(MNL_VA_LIST *Va)
{
    uint64_t Bits;
    if (Va->VrOffs < 0) {
        Bits = Load64((const char *)Va->VrTop + Va->VrOffs);
        Va->VrOffs += 16;
    } else {
        Bits = Load64(Va->Stack);
        Va->Stack = (char *)Va->Stack + 8;
    }
    return BitsToDouble(Bits);
}

/* long double is IEEE binary128 on AArch64; convert to the nearest double. */
static double VaLongDouble(MNL_VA_LIST *Va)
{
    uint64_t Lo, Hi;
    if (Va->VrOffs < 0) {
        const char *P = (const char *)Va->VrTop + Va->VrOffs;
        Lo = Load64(P);
        Hi = Load64(P + 8);
        Va->VrOffs += 16;
    } else {
        uintptr_t A = ((uintptr_t)Va->Stack + 15) & ~(uintptr_t)15;
        Lo = Load64((const void *)A);
        Hi = Load64((const void *)(A + 8));
        Va->Stack = (void *)(A + 16);
    }
    uint64_t Sign = Hi & (1ull << 63);
    int Exp = (int)(Hi >> 48 & 0x7fff);
    uint64_t MantHi = Hi & 0xffffffffffffull; /* 48 bits */
    if (Exp == 0x7fff) {
        return BitsToDouble(Sign | 0x7ff0000000000000ull | ((MantHi | Lo) ? 0x8000000000000ull : 0));
    }
    if (Exp == 0 && !MantHi && !Lo) {
        return BitsToDouble(Sign);
    }
    /* 112-bit fraction: take 63 bits plus the implicit one and a sticky */
    uint64_t Q = (Exp ? 1ull << 63 : 0) | MantHi << 15 | Lo >> 49;
    int Sticky = (Lo & ((1ull << 49) - 1)) != 0;
    int Range = 0;
    /* value = Q * 2^(Exp - 16383 - 63) for normals */
    int E = (Exp ? Exp : 1) - 16383 - 63;
    if (!Q) return BitsToDouble(Sign);
    if (E > 2000) E = 2000;
    if (E < -2000) E = -2000;
    return BitsToDouble(Sign | RoundBinary(Q, -E, Sticky, 53, &Range));
}

/* --------------------------------------------------------------------- */
/* Output                                                                */

typedef struct {
    char *Buf;
    size_t Size;
    size_t Len;
} OUT;

static void Put(OUT *O, char C)
{
    if (O->Len + 1 < O->Size) {
        O->Buf[O->Len] = C;
    }
    O->Len++;
}

static void PutRepeat(OUT *O, char C, int Count)
{
    while (Count-- > 0) Put(O, C);
}

static void PutText(OUT *O, const char *S, size_t N)
{
    for (size_t I = 0; I < N; I++) Put(O, S[I]);
}

enum { F_MINUS = 1, F_PLUS = 2, F_SPACE = 4, F_HASH = 8, F_ZERO = 16 };

typedef struct {
    int Flags;
    int Width;
    int Prec; /* -1 when absent */
} SPEC;

/* Emits Sign, Prefix, zero padding and Body according to the spec. */
static void PutField(OUT *O, const SPEC *Spec, const char *Sign, const char *Prefix, int ZeroPad,
                     int BodyLen, void (*Body)(OUT *, const void *), const void *Ctx)
{
    int SignLen = 0, PrefixLen = 0;
    while (Sign[SignLen]) SignLen++;
    while (Prefix[PrefixLen]) PrefixLen++;
    int Total = SignLen + PrefixLen + ZeroPad + BodyLen;
    int Pad = Spec->Width > Total ? Spec->Width - Total : 0;
    int ZeroFill = (Spec->Flags & F_ZERO) && !(Spec->Flags & F_MINUS);
    if (!(Spec->Flags & F_MINUS) && !ZeroFill) PutRepeat(O, ' ', Pad);
    PutText(O, Sign, (size_t)SignLen);
    PutText(O, Prefix, (size_t)PrefixLen);
    if (ZeroFill) PutRepeat(O, '0', Pad);
    PutRepeat(O, '0', ZeroPad);
    Body(O, Ctx);
    if (Spec->Flags & F_MINUS) PutRepeat(O, ' ', Pad);
}

typedef struct {
    const char *Text;
    int Len;
} TEXT_BODY;

static void TextBody(OUT *O, const void *Ctx)
{
    const TEXT_BODY *T = Ctx;
    PutText(O, T->Text, (size_t)T->Len);
}

static void FormatInteger(OUT *O, SPEC Spec, uint64_t Value, int Negative, int Base, int Upper, int IsSigned)
{
    char Digits[24];
    int N = 0;
    const char *Set = Upper ? "0123456789ABCDEF" : "0123456789abcdef";
    uint64_t V = Value;
    while (V) {
        Digits[N++] = Set[V % (uint64_t)Base];
        V /= (uint64_t)Base;
    }
    char Body[24];
    for (int I = 0; I < N; I++) Body[I] = Digits[N - 1 - I];
    int ZeroPad = 0;
    if (Spec.Prec >= 0) {
        Spec.Flags &= ~F_ZERO;
        if (Spec.Prec > N) ZeroPad = Spec.Prec - N;
    } else if (N == 0) {
        ZeroPad = 1;
    }
    const char *Sign = "";
    if (IsSigned) {
        Sign = Negative ? "-" : (Spec.Flags & F_PLUS) ? "+" : (Spec.Flags & F_SPACE) ? " " : "";
    }
    const char *Prefix = "";
    if (Spec.Flags & F_HASH) {
        if (Base == 16 && Value) Prefix = Upper ? "0X" : "0x";
        if (Base == 8 && ZeroPad == 0 && (N == 0 || Body[0] != '0')) ZeroPad = 1;
    }
    TEXT_BODY T = {Body, N};
    PutField(O, &Spec, Sign, Prefix, ZeroPad, N, TextBody, &T);
}

/* Exact decimal digits of a finite positive double: value = 0.D * 10^Exp. */
static int ExactDigits(uint64_t Bits, char *Out, int *DecExp)
{
    uint64_t Frac = Bits & ((1ull << 52) - 1);
    int E = (int)(Bits >> 52 & 0x7ff);
    uint64_t Mant = E ? Frac | 1ull << 52 : Frac;
    int E2 = E ? E - 1075 : -1074;
    BIG N;
    int Point = 0;
    if (!Mant) {
        *DecExp = 1;
        return 0;
    }
    BigSet(&N, Mant);
    if (E2 >= 0) {
        BigShl(&N, E2);
    } else {
        BigMulPow5(&N, -E2);
        Point = -E2;
    }
    char Rev[EXACT_DIGITS + 16];
    int Len = 0;
    while (!BigIsZero(&N)) {
        uint32_t R = BigDivSmall(&N, 1000000000u);
        for (int K = 0; K < 9; K++) {
            Rev[Len++] = (char)('0' + R % 10);
            R /= 10;
        }
    }
    while (Len > 0 && Rev[Len - 1] == '0') Len--;
    int Low = 0;
    while (Low < Len && Rev[Low] == '0') Low++;
    int Count = Len - Low;
    for (int I = 0; I < Count; I++) Out[I] = Rev[Len - 1 - I];
    *DecExp = Len - Point;
    return Count;
}

/* Rounds D (Count digits, value 0.D * 10^Exp) to Keep digits, half to even.
 * Returns the new digit count (<= Keep, trailing zeros dropped). */
static int RoundDigits(char *D, int Count, int *Exp, int Keep)
{
    if (Keep >= Count) {
        return Count;
    }
    if (Keep < 0) {
        return 0;
    }
    int Up;
    char First = D[Keep];
    if (First > '5') {
        Up = 1;
    } else if (First < '5') {
        Up = 0;
    } else {
        int Rest = 0;
        for (int I = Keep + 1; I < Count; I++) {
            if (D[I] != '0') {
                Rest = 1;
                break;
            }
        }
        Up = Rest || (Keep > 0 && ((D[Keep - 1] - '0') & 1));
    }
    int N = Keep;
    if (Up) {
        int I = Keep - 1;
        while (I >= 0 && D[I] == '9') {
            I--;
        }
        if (I < 0) {
            D[0] = '1';
            *Exp += 1;
            return 1;
        }
        D[I]++;
        N = I + 1;
    }
    while (N > 0 && D[N - 1] == '0') N--;
    return N;
}

typedef struct {
    const char *D;
    int Count;
    int Exp;     /* value = 0.D * 10^Exp */
    int Frac;    /* digits after the point */
    int Dot;
    int Style;   /* 'f' or 'e' */
    int Upper;
    int Exp10;   /* printed exponent for 'e' */
} REAL_BODY;

static char DigitAt(const REAL_BODY *R, int Index)
{
    return Index >= 0 && Index < R->Count ? R->D[Index] : '0';
}

static void RealBody(OUT *O, const void *Ctx)
{
    const REAL_BODY *R = Ctx;
    if (R->Style == 'f') {
        if (R->Exp <= 0) {
            Put(O, '0');
        } else {
            for (int I = 0; I < R->Exp; I++) Put(O, DigitAt(R, I));
        }
        if (R->Dot) Put(O, '.');
        for (int J = 0; J < R->Frac; J++) Put(O, DigitAt(R, R->Exp + J));
    } else {
        Put(O, DigitAt(R, 0));
        if (R->Dot) Put(O, '.');
        for (int J = 0; J < R->Frac; J++) Put(O, DigitAt(R, 1 + J));
        Put(O, R->Upper ? 'E' : 'e');
        int X = R->Exp10;
        Put(O, X < 0 ? '-' : '+');
        if (X < 0) X = -X;
        char T[8];
        int N = 0;
        do {
            T[N++] = (char)('0' + X % 10);
            X /= 10;
        } while (X);
        if (N < 2) T[N++] = '0';
        while (N) Put(O, T[--N]);
    }
}

static int RealBodyLen(const REAL_BODY *R)
{
    int Len;
    if (R->Style == 'f') {
        Len = R->Exp <= 0 ? 1 : R->Exp;
    } else {
        int X = R->Exp10 < 0 ? -R->Exp10 : R->Exp10;
        int N = 0;
        do {
            N++;
            X /= 10;
        } while (X);
        Len = 1 + 2 + (N < 2 ? 2 : N);
    }
    return Len + R->Dot + R->Frac;
}

static void HexFloatBody(OUT *O, const void *Ctx)
{
    const TEXT_BODY *T = Ctx;
    PutText(O, T->Text, (size_t)T->Len);
}

static void FormatHexFloat(OUT *O, SPEC Spec, uint64_t Bits, int Upper, const char *Sign)
{
    int E = (int)(Bits >> 52 & 0x7ff);
    uint64_t Frac = Bits & ((1ull << 52) - 1);
    int Lead = E ? 1 : 0;
    int Exp = E ? E - 1023 : (Frac ? -1022 : 0);
    int Prec = Spec.Prec;
    if (Prec >= 0 && Prec < 13) {
        int Drop = (13 - Prec) * 4;
        uint64_t Rem = Frac & ((1ull << Drop) - 1);
        uint64_t Half = 1ull << (Drop - 1);
        Frac >>= Drop;
        if (Rem > Half || (Rem == Half && (Frac & 1))) {
            Frac++;
            if (Frac >> (Prec * 4)) {
                Frac &= (1ull << (Prec * 4)) - 1;
                Lead++;
            }
        }
        Frac <<= Drop;
    }
    char Body[64];
    int N = 0;
    const char *Set = Upper ? "0123456789ABCDEF" : "0123456789abcdef";
    Body[N++] = (char)('0' + Lead);
    int Digits = Prec >= 0 ? Prec : 13;
    if (Prec < 0) {
        while (Digits > 0 && !((Frac >> ((13 - Digits) * 4)) & 0xf)) Digits--;
    }
    if (Digits > 0 || (Spec.Flags & F_HASH)) Body[N++] = '.';
    for (int I = 0; I < Digits; I++) {
        Body[N++] = I < 13 ? Set[(Frac >> ((12 - I) * 4)) & 0xf] : '0';
        if (N > 40) break;
    }
    Body[N++] = Upper ? 'P' : 'p';
    Body[N++] = Exp < 0 ? '-' : '+';
    int X = Exp < 0 ? -Exp : Exp;
    char T[8];
    int K = 0;
    do {
        T[K++] = (char)('0' + X % 10);
        X /= 10;
    } while (X);
    while (K) Body[N++] = T[--K];
    TEXT_BODY TB = {Body, N};
    PutField(O, &Spec, Sign, Upper ? "0X" : "0x", 0, N, HexFloatBody, &TB);
}

static void FormatReal(OUT *O, SPEC Spec, double Value, int Conv)
{
    uint64_t Bits;
    __builtin_memcpy(&Bits, &Value, 8);
    int Negative = (int)(Bits >> 63);
    Bits &= ~(1ull << 63);
    int Upper = Conv >= 'A' && Conv <= 'Z';
    int Lconv = Lower(Conv);
    const char *Sign = Negative ? "-" : (Spec.Flags & F_PLUS) ? "+" : (Spec.Flags & F_SPACE) ? " " : "";
    if ((Bits >> 52) == 0x7ff) {
        const char *T = (Bits & ((1ull << 52) - 1)) ? (Upper ? "NAN" : "nan") : (Upper ? "INF" : "inf");
        TEXT_BODY TB = {T, 3};
        Spec.Flags &= ~F_ZERO;
        PutField(O, &Spec, Sign, "", 0, 3, TextBody, &TB);
        return;
    }
    if (Lconv == 'a') {
        FormatHexFloat(O, Spec, Bits, Upper, Sign);
        return;
    }
    char D[EXACT_DIGITS + 16];
    int Exp;
    int Count = ExactDigits(Bits, D, &Exp);
    int Prec = Spec.Prec < 0 ? 6 : Spec.Prec;
    REAL_BODY R;
    R.D = D;
    R.Upper = Upper;
    if (Lconv == 'f') {
        Count = RoundDigits(D, Count, &Exp, Exp + Prec);
        if (!Count) Exp = 1;
        R.Style = 'f';
        R.Frac = Prec;
    } else if (Lconv == 'e') {
        Count = RoundDigits(D, Count, &Exp, Prec + 1);
        if (!Count) Exp = 1;
        R.Style = 'e';
        R.Frac = Prec;
    } else {
        int P = Prec ? Prec : 1;
        Count = RoundDigits(D, Count, &Exp, P);
        if (!Count) Exp = 1;
        int X = Exp - 1;
        int Trim = !(Spec.Flags & F_HASH);
        if (X < P && X >= -4) {
            R.Style = 'f';
            R.Frac = P - 1 - X;
            if (Trim) {
                int Shown = Count - Exp;
                R.Frac = Shown > 0 ? (Shown < R.Frac ? Shown : R.Frac) : 0;
            }
        } else {
            R.Style = 'e';
            R.Frac = P - 1;
            if (Trim) {
                R.Frac = Count > 1 ? Count - 1 : 0;
            }
        }
    }
    R.Count = Count;
    R.Exp = Exp;
    R.Exp10 = Count ? Exp - 1 : 0;
    R.Dot = R.Frac > 0 || (Spec.Flags & F_HASH);
    PutField(O, &Spec, Sign, "", 0, RealBodyLen(&R), RealBody, &R);
}

int MnlFormatV(char *Buffer, size_t Size, const char *Format, MNL_VA_LIST *Args)
{
    OUT O = {Buffer, Size, 0};
    const char *F = Format;
    while (*F) {
        if (*F != '%') {
            Put(&O, *F++);
            continue;
        }
        const char *Start = F++;
        SPEC Spec = {0, 0, -1};
        for (;; F++) {
            if (*F == '-') Spec.Flags |= F_MINUS;
            else if (*F == '+') Spec.Flags |= F_PLUS;
            else if (*F == ' ') Spec.Flags |= F_SPACE;
            else if (*F == '#') Spec.Flags |= F_HASH;
            else if (*F == '0') Spec.Flags |= F_ZERO;
            else break;
        }
        if (*F == '*') {
            int W = (int)(int32_t)VaGp(Args);
            if (W < 0) {
                Spec.Flags |= F_MINUS;
                W = W == INT32_MIN ? INT32_MAX : -W;
            }
            Spec.Width = W;
            F++;
        } else {
            while (*F >= '0' && *F <= '9') {
                if (Spec.Width < 100000) Spec.Width = Spec.Width * 10 + (*F - '0');
                F++;
            }
        }
        if (*F == '.') {
            F++;
            if (*F == '*') {
                int P = (int)(int32_t)VaGp(Args);
                Spec.Prec = P < 0 ? -1 : P;
                F++;
            } else {
                Spec.Prec = 0;
                while (*F >= '0' && *F <= '9') {
                    if (Spec.Prec < 100000) Spec.Prec = Spec.Prec * 10 + (*F - '0');
                    F++;
                }
            }
        }
        int Size64 = 0, Half = 0, Char = 0, LongDouble = 0;
        for (;; F++) {
            if (*F == 'l' || *F == 'j' || *F == 'z' || *F == 't' || *F == 'q') Size64 = 1;
            else if (*F == 'L') LongDouble = Size64 = 1;
            else if (*F == 'h') {
                if (Half) Char = 1;
                Half = 1;
            } else break;
        }
        int Conv = *F;
        if (!Conv) {
            PutText(&O, Start, (size_t)(F - Start));
            break;
        }
        F++;
        switch (Conv) {
        case 'd':
        case 'i': {
            uint64_t Raw = VaGp(Args);
            int64_t V = Size64 ? (int64_t)Raw : Char ? (int64_t)(int8_t)Raw : Half ? (int64_t)(int16_t)Raw
                                                                              : (int64_t)(int32_t)Raw;
            uint64_t Mag = V < 0 ? 0 - (uint64_t)V : (uint64_t)V;
            FormatInteger(&O, Spec, Mag, V < 0, 10, 0, 1);
            break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            uint64_t Raw = VaGp(Args);
            uint64_t V = Size64 ? Raw : Char ? (uint8_t)Raw : Half ? (uint16_t)Raw : (uint32_t)Raw;
            FormatInteger(&O, Spec, V, 0, Conv == 'u' ? 10 : Conv == 'o' ? 8 : 16, Conv == 'X', 0);
            break;
        }
        case 'p': {
            uint64_t V = VaGp(Args);
            Spec.Flags |= F_HASH;
            if (!V) {
                TEXT_BODY TB = {"0x0", 3};
                Spec.Flags &= ~F_ZERO;
                PutField(&O, &Spec, "", "", 0, 3, TextBody, &TB);
            } else {
                FormatInteger(&O, Spec, V, 0, 16, 0, 0);
            }
            break;
        }
        case 'c': {
            char C = (char)VaGp(Args);
            TEXT_BODY TB = {&C, 1};
            Spec.Flags &= ~F_ZERO;
            PutField(&O, &Spec, "", "", 0, 1, TextBody, &TB);
            break;
        }
        case 's': {
            const char *S = (const char *)(uintptr_t)VaGp(Args);
            if (!S) S = "(null)";
            int N = 0;
            while (S[N] && (Spec.Prec < 0 || N < Spec.Prec)) N++;
            TEXT_BODY TB = {S, N};
            Spec.Flags &= ~F_ZERO;
            PutField(&O, &Spec, "", "", 0, N, TextBody, &TB);
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A': {
            double V = LongDouble ? VaLongDouble(Args) : VaFp(Args);
            FormatReal(&O, Spec, V, Conv);
            break;
        }
        case '%':
            Put(&O, '%');
            break;
        case 'n':
            /* bionic refuses %n; consume the pointer and write nothing */
            (void)VaGp(Args);
            break;
        default:
            PutText(&O, Start, (size_t)(F - Start));
            break;
        }
    }
    if (Size) {
        Buffer[O.Len < Size ? O.Len : Size - 1] = 0;
    }
    return O.Len > INT32_MAX ? INT32_MAX : (int)O.Len;
}

/* --------------------------------------------------------------------- */
/* Scanning                                                              */

static void StoreInteger(void *P, uint64_t V, int Size64, int Half, int Char)
{
    if (Size64) {
        __builtin_memcpy(P, &V, 8);
    } else if (Char) {
        *(uint8_t *)P = (uint8_t)V;
    } else if (Half) {
        uint16_t H = (uint16_t)V;
        __builtin_memcpy(P, &H, 2);
    } else {
        uint32_t W = (uint32_t)V;
        __builtin_memcpy(P, &W, 4);
    }
}

/* Length of the longest prefix of S (at most Max chars) that forms a
 * floating-point number. */
static int RealPrefix(const char *S, int Max)
{
    int I = 0;
#define AT(K) ((K) < Max ? S[K] : 0)
    if (AT(I) == '+' || AT(I) == '-') I++;
    int Word;
    if (Lower((unsigned char)AT(I)) == 'i' || Lower((unsigned char)AT(I)) == 'n') {
        const char *W = Lower((unsigned char)AT(I)) == 'i' ? "infinity" : "nan";
        int K = 0;
        while (W[K] && Lower((unsigned char)AT(I + K)) == W[K]) K++;
        if (W[0] == 'i') Word = K >= 8 ? 8 : K >= 3 ? 3 : 0;
        else Word = K == 3 ? 3 : 0;
        return Word ? I + Word : 0;
    }
    int Hex = AT(I) == '0' && Lower((unsigned char)AT(I + 1)) == 'x';
    int Digits = 0;
    if (Hex) {
        int J = I + 2;
        int D = 0;
        while (HexValue((unsigned char)AT(J)) >= 0) J++, D++;
        if (AT(J) == '.') {
            J++;
            while (HexValue((unsigned char)AT(J)) >= 0) J++, D++;
        }
        if (!D) {
            return I + 1; /* just the leading 0 */
        }
        I = J;
        if (Lower((unsigned char)AT(I)) == 'p') {
            int K = I + 1;
            if (AT(K) == '+' || AT(K) == '-') K++;
            if (AT(K) >= '0' && AT(K) <= '9') {
                while (AT(K) >= '0' && AT(K) <= '9') K++;
                I = K;
            }
        }
        return I;
    }
    while (AT(I) >= '0' && AT(I) <= '9') I++, Digits++;
    if (AT(I) == '.') {
        I++;
        while (AT(I) >= '0' && AT(I) <= '9') I++, Digits++;
    }
    if (!Digits) return 0;
    if (Lower((unsigned char)AT(I)) == 'e') {
        int K = I + 1;
        if (AT(K) == '+' || AT(K) == '-') K++;
        if (AT(K) >= '0' && AT(K) <= '9') {
            while (AT(K) >= '0' && AT(K) <= '9') K++;
            I = K;
        }
    }
#undef AT
    return I;
}

int MnlScanV(const char *Input, const char *Format, MNL_VA_LIST *Args)
{
    const unsigned char *S = (const unsigned char *)Input;
    const char *F = Format;
    int Assigned = 0;
    int Converted = 0;
    while (*F) {
        if (IsSpace((unsigned char)*F)) {
            while (IsSpace((unsigned char)*F)) F++;
            while (IsSpace(*S)) S++;
            continue;
        }
        if (*F != '%') {
            if (!*S) goto input_failure;
            if (*S != (unsigned char)*F) break;
            S++;
            F++;
            continue;
        }
        F++;
        if (*F == '%') {
            while (IsSpace(*S)) S++;
            if (!*S) goto input_failure;
            if (*S != '%') break;
            S++;
            F++;
            continue;
        }
        int Suppress = 0;
        if (*F == '*') {
            Suppress = 1;
            F++;
        }
        int Width = 0;
        while (*F >= '0' && *F <= '9') {
            if (Width < 100000) Width = Width * 10 + (*F - '0');
            F++;
        }
        int Size64 = 0, Half = 0, Char = 0, LongDouble = 0;
        for (;; F++) {
            if (*F == 'l') {
                if (Size64) LongDouble = 0;
                Size64 = 1;
            } else if (*F == 'j' || *F == 'z' || *F == 't' || *F == 'q') Size64 = 1;
            else if (*F == 'L') LongDouble = 1;
            else if (*F == 'h') {
                if (Half) Char = 1;
                Half = 1;
            } else break;
        }
        int Conv = (unsigned char)*F;
        if (!Conv) break;
        F++;
        if (Conv == 'n') {
            if (!Suppress) {
                void *P = (void *)(uintptr_t)VaGp(Args);
                StoreInteger(P, (uint64_t)((const char *)S - Input), Size64, Half, Char);
            }
            continue;
        }
        if (Conv != 'c' && Conv != '[') {
            while (IsSpace(*S)) S++;
        }
        if (!*S) goto input_failure;
        switch (Conv) {
        case 'd':
        case 'i':
        case 'u':
        case 'o':
        case 'x':
        case 'X':
        case 'p': {
            int Base = Conv == 'd' || Conv == 'u' ? 10 : Conv == 'i' ? 0 : Conv == 'o' ? 8 : 16;
            int Negative, Over;
            const char *End;
            uint64_t V = ParseUnsigned((const char *)S, &End, Base, &Negative, &Over, Width);
            if (End == (const char *)S) goto done;
            S = (const unsigned char *)End;
            if (Negative) V = 0 - V;
            if (!Suppress) {
                void *P = (void *)(uintptr_t)VaGp(Args);
                StoreInteger(P, V, Size64 || Conv == 'p', Half, Char);
                Assigned++;
            }
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A': {
            char Buf[512];
            int Max = Width ? Width : (int)sizeof(Buf) - 1;
            if (Max > (int)sizeof(Buf) - 1) Max = (int)sizeof(Buf) - 1;
            int K = 0;
            while (K < Max && S[K]) K++;
            int N = RealPrefix((const char *)S, K);
            if (!N) goto done;
            for (int I = 0; I < N; I++) Buf[I] = (char)S[I];
            Buf[N] = 0;
            S += N;
            if (!Suppress) {
                void *P = (void *)(uintptr_t)VaGp(Args);
                if (Size64 || LongDouble) {
                    double D = MnlStrToD(Buf, 0);
                    if (LongDouble) {
                        /* binary128 from double: exact */
                        uint64_t B;
                        __builtin_memcpy(&B, &D, 8);
                        uint64_t Sign = B & (1ull << 63);
                        int E = (int)(B >> 52 & 0x7ff);
                        uint64_t M = B & ((1ull << 52) - 1);
                        uint64_t Hi = 0, Lo = 0;
                        if (E == 0x7ff) {
                            Hi = Sign | 0x7fffull << 48 | M >> 4;
                            Lo = M << 60;
                        } else if (E || M) {
                            if (!E) {
                                int Sh = __builtin_clzll(M) - 11;
                                M = (M << Sh) & ((1ull << 52) - 1);
                                E = 1 - Sh;
                            }
                            Hi = Sign | (uint64_t)(E - 1023 + 16383) << 48 | M >> 4;
                            Lo = M << 60;
                        } else {
                            Hi = Sign;
                        }
                        __builtin_memcpy(P, &Lo, 8);
                        __builtin_memcpy((char *)P + 8, &Hi, 8);
                    } else {
                        __builtin_memcpy(P, &D, 8);
                    }
                } else {
                    float V = MnlStrToF(Buf, 0);
                    __builtin_memcpy(P, &V, 4);
                }
                Assigned++;
            }
            break;
        }
        case 's': {
            char *P = Suppress ? 0 : (char *)(uintptr_t)VaGp(Args);
            int N = 0;
            while (*S && !IsSpace(*S) && (!Width || N < Width)) {
                if (P) P[N] = (char)*S;
                N++;
                S++;
            }
            if (P) {
                P[N] = 0;
                Assigned++;
            }
            break;
        }
        case 'c': {
            int N = Width ? Width : 1;
            char *P = Suppress ? 0 : (char *)(uintptr_t)VaGp(Args);
            int I = 0;
            for (; I < N && *S; I++, S++) {
                if (P) P[I] = (char)*S;
            }
            if (I < N && I == 0) goto input_failure;
            if (P) Assigned++;
            break;
        }
        case '[': {
            int Invert = 0;
            unsigned char Set[32] = {0};
            if (*F == '^') {
                Invert = 1;
                F++;
            }
            if (*F == ']') {
                Set[']' / 8] |= 1 << (']' % 8);
                F++;
            }
            while (*F && *F != ']') {
                unsigned char A = (unsigned char)*F;
                if (F[1] == '-' && F[2] && F[2] != ']') {
                    unsigned char B = (unsigned char)F[2];
                    for (unsigned C = A; C <= B; C++) Set[C / 8] |= (unsigned char)(1 << (C % 8));
                    F += 3;
                } else {
                    Set[A / 8] |= (unsigned char)(1 << (A % 8));
                    F++;
                }
            }
            if (*F == ']') F++;
            char *P = Suppress ? 0 : (char *)(uintptr_t)VaGp(Args);
            int N = 0;
            while (*S && (!Width || N < Width)) {
                int In = (Set[*S / 8] >> (*S % 8)) & 1;
                if (In == Invert) break;
                if (P) P[N] = (char)*S;
                N++;
                S++;
            }
            if (!N) goto done;
            if (P) {
                P[N] = 0;
                Assigned++;
            }
            break;
        }
        default:
            goto done;
        }
        Converted++;
    }
done:
    return Assigned;
input_failure:
    return Converted || Assigned ? Assigned : -1;
}
