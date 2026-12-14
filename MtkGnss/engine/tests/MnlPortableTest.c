// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Tests of the parts of the MNL host that do not depend on the operating
 * system: the printf and scanf engine, the AAPCS64 variadic thunks, and (on
 * Windows) the ELF loader.
 *
 * The same source builds two ways:
 *   - Linux AArch64 (run-host-tests.sh): main() runs the tables and also
 *     checks every expected string and value against glibc, whose va_list
 *     has the AAPCS64 layout;
 *   - arm64-pc-windows-msvc, freestanding (build_engine.py): TestMain() runs
 *     the tables and loads libmnl through MnlElfLoad with an arena that
 *     unicorn_run.py provides; results go to MnlTestState.
 *
 * Every call into a thunk goes through CallAapcs, which places arguments
 * the way a bionic caller does (x0-x7, d0-d7, then the stack) no matter how
 * the host compiler passes variadic arguments.
 */
#include <stddef.h>
#include <stdint.h>

#include "../MnlAsm.h"
#include "../MnlElf.h"
#include "../MnlFormat.h"
#include "../MnlPlatform.h"
#include "../../MnlHost.h"

#define MAX_ARGS 24

typedef struct {
    char Kind; /* 'i' integer, 'd' double, 'p' pointer */
    uint64_t I;
    double D;
    const void *P;
} ARG;

#define I_(v) {'i', (uint64_t)(v), 0.0, 0}
#define D_(v) {'d', 0, (v), 0}
#define P_(v) {'p', 0, 0.0, (v)}

typedef struct {
    const char *Format;
    const char *Expect;
    int NotGlibc; /* bionic and glibc differ (%p of NULL) */
    ARG Args[MAX_ARGS];
} FORMAT_CASE;

static const FORMAT_CASE FormatCases[] = {
    {"%d|%5d|%-5d|%05d|%+d|% d|%i", "42|   42|42   |00042|+42| 42|-7", 0,
     {I_(42), I_(42), I_(42), I_(42), I_(42), I_(42), I_(-7)}},
    {"%lld %llu %lx %llX %ld", "-1 18446744073709551615 deadbeefcafe ABC -9", 0,
     {I_(-1), I_(0xffffffffffffffffull), I_(0xdeadbeefcafeull), I_(0xabc), I_(-9)}},
    {"%zu %zd %hhd %hd %hhu %u", "123456789012 -5 44 4464 255 4294967295", 0,
     {I_(123456789012ull), I_(-5), I_(300), I_(70000), I_(511), I_(4294967295u)}},
    {"%x %X %#x %#o %o %08.3x %#X", "ff FF 0xff 010 10      0ff 0", 0,
     {I_(255), I_(255), I_(255), I_(8), I_(8), I_(255), I_(0)}},
    {"%s|%10s|%-10s|%.3s|%*s|%-*.*s|", "abc|       abc|abc       |abc|   ab|xy    |", 0,
     {P_("abc"), P_("abc"), P_("abc"), P_("abcdef"), I_(5), P_("ab"), I_(6), I_(2), P_("xyz")}},
    {"%c%c%%%c", "Az%0", 0, {I_('A'), I_('z'), I_('0')}},
    {"%*d|%-*d|%.*d|%*d", "     7|7     |007|9   ", 0, {I_(6), I_(7), I_(6), I_(7), I_(3), I_(7), I_(-4), I_(9)}},
    {"%p %p", "0x1234 0x0", 1, {P_((const void *)0x1234), P_(0)}},
    {"%f %.2f %10.3f %-10.1f| %.0f %.0f %.0f %.1f", "3.141590 2.67     -1.500 0.1       | 0 2 2 0.2", 0,
     {D_(3.14159), D_(2.675), D_(-1.5), D_(0.05), D_(0.5), D_(1.5), D_(2.5), D_(0.25)}},
    {"%e %.3e %E %.0e %e", "1.234568e+04 1.235e-04 1.000000E-300 5e+10 0.000000e+00", 0,
     {D_(12345.678), D_(0.000123456), D_(1e-300), D_(5e10), D_(0.0)}},
    {"%g %g %g %g %g %.3g %#g %G %g", "100000 1e+06 0.0001 1e-05 123.456 3.14 1.00000 1E-10 0", 0,
     {D_(100000.0), D_(1e6), D_(0.0001), D_(0.00001), D_(123.456), D_(3.14159), D_(1.0), D_(1e-10), D_(0.0)}},
    {"%f %F %e %g %5.1f|", "inf -INF -0.000000e+00 -0   inf|", 0,
     {D_(__builtin_inf()), D_(-__builtin_inf()), D_(-0.0), D_(-0.0), D_(__builtin_inf())}},
    {"%.15g %.17g %.20f", "0.1 0.10000000000000001 0.10000000000000000555", 0, {D_(0.1), D_(0.1), D_(0.1)}},
    {"%.3f %.0f %f", "10000000000000000000000.000 99999999999999991611392 123456789.125000", 0,
     {D_(1e22), D_(1e23), D_(123456789.125)}},
    {"%g %e %.3g", "4.94066e-324 2.225074e-308 1.8e+308", 0,
     {D_(4.9406564584124654e-324), D_(2.2250738585072014e-308), D_(1.7976931348623157e308)}},
    {"%.3f %.1f %.2f %.0f", "0.001 0.2 1.00 0", 0, {D_(0.0005), D_(0.25), D_(1.005), D_(0.49999999999999994)}},
    {"%d %d %d %d %d %d %d %d %d %d %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %s",
     "1 2 3 4 5 6 7 8 9 10 0.5 1.5 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.5 end", 0,
     {I_(1), I_(2), I_(3), I_(4), I_(5), I_(6), I_(7), I_(8), I_(9), I_(10), D_(0.5), D_(1.5), D_(2.5), D_(3.5),
      D_(4.5), D_(5.5), D_(6.5), D_(7.5), D_(8.5), D_(9.5), P_("end")}},
    {"%.10s|%-6c|%3c", "short|x     |  y", 0, {P_("short"), I_('x'), I_('y')}},
    {"%lld|%+.3d|% 05d|%-+5d", "-9223372036854775808|+005| 0042|+3   ", 0,
     {I_(0x8000000000000000ull), I_(5), I_(42), I_(3)}},
    {"%#.3o %#o %.0d|", "010 0 |", 0, {I_(8), I_(0), I_(0)}},
    {"$GPGGA,%02d%02d%06.3f,%09.4f,%c,%010.4f,%c,%d,%02d,%.1f,%.1f,M,%.1f,M,,*%02X",
     "$GPGGA,123519.000,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,*47", 0,
     {I_(12), I_(35), D_(19.0), D_(4807.038), I_('N'), D_(1131.0), I_('E'), I_(1), I_(8), D_(0.9), D_(545.4),
      D_(46.9), I_(0x47)}},
};

typedef struct {
    const char *Input, *Format;
    int Return;
    ARG Out[MAX_ARGS]; /* expected outputs; Kind: i int, u unsigned, l int64, b u8, h u16, f float, d double,
                          s string, c char */
} SCAN_CASE;

#define S_(k, v) {k, (uint64_t)(v), 0.0, 0}
#define SD_(k, v) {k, 0, (v), 0}
#define SS_(v) {'s', 0, 0.0, (v)}

static const SCAN_CASE ScanCases[] = {
    {"12 -34", "%d %d", 2, {S_('i', 12), S_('i', -34)}},
    {"1.5,2.25", "%f,%lf", 2, {SD_('f', 1.5), SD_('d', 2.25)}},
    {"hello world", "%s %s", 2, {SS_("hello"), SS_("world")}},
    {"ff 17 0x1f 017 -9", "%x %o %i %i %i", 5, {S_('i', 255), S_('i', 15), S_('i', 31), S_('i', 15), S_('i', -9)}},
    {"12345", "%3d%2d", 2, {S_('i', 123), S_('i', 45)}},
    {"abc def,7", "%[^,],%d", 2, {SS_("abc def"), S_('i', 7)}},
    {"xy", "%c%c", 2, {S_('c', 'x'), S_('c', 'y')}},
    {"$GPGGA,123519.00,N", "$GPGGA,%lf,%c", 2, {SD_('d', 123519.0), S_('c', 'N')}},
    {"42", "%d%n", 1, {S_('i', 42), S_('i', 2)}},
    {"1 2", "%*d %d", 1, {S_('i', 2)}},
    {"-9000000000 18000000000000000000", "%lld %llu", 2,
     {S_('l', -9000000000ll), S_('l', 18000000000000000000ull)}},
    {"300 70000", "%hhu %hu", 2, {S_('b', 44), S_('h', 4464)}},
    {"", "%d", -1, {S_('i', 0)}},
    {"abc", "%d", 0, {S_('i', 0)}},
    {"1e-5 -3.5E+2", "%le %lg", 2, {SD_('d', 1e-5), SD_('d', -350.0)}},
    {"0x1.8p1", "%lf", 1, {SD_('d', 3.0)}},
    {"abcdefgh", "%5s", 1, {SS_("abcde")}},
    {"1 , 2", "%d,%d", 1, {S_('i', 1), S_('i', 0)}},
    {"1 two 3.5 c 1f 6 7 8", "%d %s %lf %c %x %d %d %d", 8,
     {S_('i', 1), SS_("two"), SD_('d', 3.5), S_('c', 'c'), S_('i', 0x1f), S_('i', 6), S_('i', 7), S_('i', 8)}},
    {"123abc", "%[0-9]%s", 2, {SS_("123"), SS_("abc")}},
    {"-1", "%u", 1, {S_('u', 4294967295u)}},
    {"inf -1e400", "%lf %lf", 2, {SD_('d', __builtin_inf()), SD_('d', -__builtin_inf())}},
};

/* ----------------------------------------------------------- reporting */

#if defined(_WIN32)
#define REPORT_SIZE 16384
typedef struct {
    uint64_t Magic;               /* in: 'MNLTEST1' */
    uint64_t Arena, ArenaSize;    /* in: zeroed memory for MnlOsReserve */
    uint64_t File, FileSize;      /* in: libmnl bytes */
    int32_t Checks, Failures;
    int32_t LoadStatus;
    uint32_t Imports;
    uint64_t ImageBase, ImageSpan, MinVaddr;
    uint32_t Counts[6];           /* relr, rela, packed, jump slot, abs64, import bindings */
    uint32_t Protects;
    uint32_t Flushes;
    struct {
        uint64_t Address, Size;
        uint32_t Protection, Reserved;
    } Protect[64];
    struct {
        uint64_t Name, Target;
    } Import[256];
    uint8_t Digest[32];
    uint32_t ReportLength, Reserved2;
    char Report[REPORT_SIZE];
} MNL_TEST_STATE;
__declspec(dllexport) MNL_TEST_STATE MnlTestState;
#define REPORT MnlTestState.Report
#define REPORT_LENGTH MnlTestState.ReportLength
#else
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#define REPORT_SIZE 65536
static char REPORT[REPORT_SIZE];
static uint32_t REPORT_LENGTH;
#endif

static int Checks, Failures;

static void Say(const char *A, const char *B, const char *C)
{
    const char *Parts[3] = {A, B, C};
    for (int I = 0; I < 3; I++) {
        for (const char *P = Parts[I]; P && *P && REPORT_LENGTH + 2 < REPORT_SIZE; P++) REPORT[REPORT_LENGTH++] = *P;
    }
    if (REPORT_LENGTH + 1 < REPORT_SIZE) REPORT[REPORT_LENGTH++] = '\n';
    REPORT[REPORT_LENGTH] = 0;
}

static void Check(int Ok, const char *What, const char *Detail)
{
    Checks++;
    if (!Ok) {
        Failures++;
        Say("FAIL ", What, Detail);
    }
}

static int Same(const char *A, const char *B)
{
    while (*A && *A == *B) A++, B++;
    return *A == *B;
}

static size_t Length(const char *S)
{
    size_t N = 0;
    while (S[N]) N++;
    return N;
}

static void Clear(void *P, size_t N)
{
    volatile uint8_t *B = P;
    while (N--) *B++ = 0;
}

/* ---------------------------------------------------- AAPCS64 placement */

typedef struct {
    uint64_t X[8];
    double D[8];
    uint64_t Stack[8];
} AAPCS_CALL;

/* Calls Fn with x0-x7, d0-d7 and eight stack words from Call, with
 * TPIDR_EL0 pointing at Tls (host value saved at Tls + 0x60), the way
 * MnlGuestCall enters guest code. */
__attribute__((naked)) static uint64_t CallAapcs(uint64_t *Tls, const void *Fn, const AAPCS_CALL *Call)
{
    __asm__ volatile("stp x29, x30, [sp, #-48]!\n\t"
                     "mov x29, sp\n\t"
                     "stp x19, x20, [sp, #16]\n\t"
                     "str x21, [sp, #32]\n\t"
                     "mov x19, x0\n\t"
                     "mov x16, x1\n\t"
                     "mov x21, x2\n\t"
                     "sub sp, sp, #64\n\t"
                     "ldp x9, x10, [x21, #128]\n\t"
                     "stp x9, x10, [sp]\n\t"
                     "ldp x9, x10, [x21, #144]\n\t"
                     "stp x9, x10, [sp, #16]\n\t"
                     "ldp x9, x10, [x21, #160]\n\t"
                     "stp x9, x10, [sp, #32]\n\t"
                     "ldp x9, x10, [x21, #176]\n\t"
                     "stp x9, x10, [sp, #48]\n\t"
                     "ldp d0, d1, [x21, #64]\n\t"
                     "ldp d2, d3, [x21, #80]\n\t"
                     "ldp d4, d5, [x21, #96]\n\t"
                     "ldp d6, d7, [x21, #112]\n\t"
                     "mrs x20, tpidr_el0\n\t"
                     "str x20, [x19, #96]\n\t"
                     "ldp x0, x1, [x21]\n\t"
                     "ldp x2, x3, [x21, #16]\n\t"
                     "ldp x4, x5, [x21, #32]\n\t"
                     "ldp x6, x7, [x21, #48]\n\t"
                     "msr tpidr_el0, x19\n\t"
                     "blr x16\n\t"
                     "msr tpidr_el0, x20\n\t"
                     "add sp, sp, #64\n\t"
                     "ldr x21, [sp, #32]\n\t"
                     "ldp x19, x20, [sp, #16]\n\t"
                     "ldp x29, x30, [sp], #48\n\t"
                     "ret\n\t");
}

/* Places Args after Named general arguments as AAPCS64 does for a
 * variadic call. Returns 0 when they do not fit. */
static int Place(AAPCS_CALL *Call, int Named, const ARG *Args)
{
    int Gr = Named, Vr = 0, St = 0;
    for (int I = 0; I < MAX_ARGS && Args[I].Kind; I++) {
        const ARG *A = &Args[I];
        if (A->Kind == 'd') {
            if (Vr < 8) Call->D[Vr++] = A->D;
            else if (St < 8) {
                double D = A->D;
                uint64_t Bits;
                __builtin_memcpy(&Bits, &D, 8);
                Call->Stack[St++] = Bits;
            } else return 0;
        } else {
            uint64_t V = A->Kind == 'p' ? (uint64_t)(uintptr_t)A->P : A->I;
            if (Gr < 8) Call->X[Gr++] = V;
            else if (St < 8) Call->Stack[St++] = V;
            else return 0;
        }
    }
    return 1;
}

/* An AAPCS64 va_list over register save areas and a stack area, as the
 * callee's va_start would build it for a call with no named arguments. */
typedef struct {
    uint64_t Gr[8];
    uint64_t Vr[16]; /* eight 16-byte q registers */
    uint64_t Stack[8];
    MNL_VA_LIST List;
} VA_FRAME;

static void BuildList(VA_FRAME *F, const ARG *Args)
{
    AAPCS_CALL Call;
    Clear(&Call, sizeof(Call));
    Clear(F, sizeof(*F));
    Place(&Call, 0, Args);
    for (int I = 0; I < 8; I++) {
        F->Gr[I] = Call.X[I];
        __builtin_memcpy(&F->Vr[2 * I], &Call.D[I], 8);
        F->Stack[I] = Call.Stack[I];
    }
    F->List.Stack = F->Stack;
    F->List.GrTop = (uint8_t *)F->Gr + sizeof(F->Gr);
    F->List.VrTop = (uint8_t *)F->Vr + sizeof(F->Vr);
    F->List.GrOffs = -(int32_t)sizeof(F->Gr);
    F->List.VrOffs = -(int32_t)sizeof(F->Vr);
}

/* ------------------------------------------------------- thunk targets */

/* The engine's printf and sscanf shims are replaced here: printf output
 * goes to a buffer instead of the host log. */
static char Printed[512];

int MnlShimPrintfV(const char *Format, MNL_VA_LIST *Args)
{
    return MnlFormatV(Printed, sizeof(Printed), Format, Args);
}

int MnlShimSscanfV(const char *Input, const char *Format, MNL_VA_LIST *Args)
{
    return MnlScanV(Input, Format, Args);
}

const void *const MnlShimTargets[1];

static uint64_t GuestTls[16];

/* ----------------------------------------------------------------- tests */

static void Hex64(char *Out, uint64_t V)
{
    static const char D[] = "0123456789abcdef";
    for (int I = 0; I < 16; I++) Out[I] = D[(V >> (60 - 4 * I)) & 15];
    Out[16] = 0;
}

static void TestFormat(void)
{
    for (size_t C = 0; C < sizeof(FormatCases) / sizeof(FormatCases[0]); C++) {
        const FORMAT_CASE *T = &FormatCases[C];
        char Out[512];
        VA_FRAME F;
        BuildList(&F, T->Args);
        int N = MnlFormatV(Out, sizeof(Out), T->Format, &F.List);
        Check(Same(Out, T->Expect) && N == (int)Length(T->Expect), T->Format, Out);
        /* truncation keeps the full length and terminates */
        BuildList(&F, T->Args);
        char Small[6];
        N = MnlFormatV(Small, sizeof(Small), T->Format, &F.List);
        size_t Kept = Length(T->Expect) < sizeof(Small) - 1 ? Length(T->Expect) : sizeof(Small) - 1;
        Check(N == (int)Length(T->Expect) && Length(Small) == Kept, "truncation ", T->Format);
        /* printf thunk: format named in x0 */
        AAPCS_CALL Call;
        Clear(&Call, sizeof(Call));
        Call.X[0] = (uint64_t)(uintptr_t)T->Format;
        if (Place(&Call, 1, T->Args)) {
            Clear(Printed, sizeof(Printed));
            N = (int)CallAapcs(GuestTls, (const void *)(uintptr_t)MnlPrintfThunk, &Call);
            Check(Same(Printed, T->Expect) && N == (int)Length(T->Expect), "printf thunk ", Printed);
        }
    }
}

typedef union {
    int32_t I;
    uint32_t U;
    int64_t L;
    uint8_t B;
    uint16_t H;
    float F;
    double D;
    char C;
    char S[64];
} SLOT;

static int SlotMatches(const SLOT *S, const ARG *A)
{
    switch (A->Kind) {
    case 'i': return S->I == (int32_t)A->I;
    case 'u': return S->U == (uint32_t)A->I;
    case 'l': return (uint64_t)S->L == A->I;
    case 'b': return S->B == (uint8_t)A->I;
    case 'h': return S->H == (uint16_t)A->I;
    case 'f': return S->F == (float)A->D;
    case 'd': return S->D == A->D;
    case 'c': return S->C == (char)A->I;
    case 's': return Same(S->S, A->P);
    default: return 0;
    }
}

static void TestScan(void)
{
    static SLOT Slots[MAX_ARGS];
    for (size_t C = 0; C < sizeof(ScanCases) / sizeof(ScanCases[0]); C++) {
        const SCAN_CASE *T = &ScanCases[C];
        ARG Ptr[MAX_ARGS];
        int Count = 0;
        Clear(Ptr, sizeof(Ptr));
        for (; Count < MAX_ARGS && T->Out[Count].Kind; Count++) {
            Ptr[Count].Kind = 'p';
            Ptr[Count].P = &Slots[Count];
        }
        for (int Way = 0; Way < 2; Way++) {
            Clear(Slots, sizeof(Slots));
            int R;
            if (Way == 0) {
                VA_FRAME F;
                BuildList(&F, Ptr);
                R = MnlScanV(T->Input, T->Format, &F.List);
            } else {
                /* sscanf thunk: input and format named in x0 and x1 */
                AAPCS_CALL Call;
                Clear(&Call, sizeof(Call));
                Call.X[0] = (uint64_t)(uintptr_t)T->Input;
                Call.X[1] = (uint64_t)(uintptr_t)T->Format;
                if (!Place(&Call, 2, Ptr)) continue;
                R = (int)(int32_t)CallAapcs(GuestTls, (const void *)(uintptr_t)MnlSscanfThunk, &Call);
            }
            const char *Way0 = Way ? "sscanf thunk " : "scan ";
            Check(R == T->Return, Way0, T->Format);
            for (int I = 0; I < Count && I < (R > 0 ? R : 0); I++) Check(SlotMatches(&Slots[I], &T->Out[I]), Way0, T->Format);
        }
    }
}

static void TestStrToD(void)
{
    static const struct {
        const char *Text;
        double Value;
        int Used;
    } Cases[] = {
        {"0.1", 0.1, 3},
        {"2.2250738585072011e-308", 2.2250738585072011e-308, 23},
        {"9007199254740993", 9007199254740992.0, 16},
        {"1.7976931348623157e308", 1.7976931348623157e308, 22},
        {"4.9e-324", 4.9406564584124654e-324, 8},
        {"  -12.5e1x", -125.0, 9},
        {"0x1p-1074", 4.9406564584124654e-324, 9},
        {"123456789012345678901234567890", 1.2345678901234568e29, 30},
    };
    for (size_t I = 0; I < sizeof(Cases) / sizeof(Cases[0]); I++) {
        const char *End;
        double V = MnlStrToD(Cases[I].Text, &End);
        char H[17];
        uint64_t Bits;
        __builtin_memcpy(&Bits, &V, 8);
        Hex64(H, Bits);
        Check(V == Cases[I].Value && End - Cases[I].Text == Cases[I].Used, Cases[I].Text, H);
    }
}

/* ------------------------------------------------- Windows: the loader */

#if defined(_WIN32)
static uint8_t *ArenaNext, *ArenaEnd;

size_t MnlOsPageSize(void)
{
    return 4096;
}

void *MnlOsReserve(size_t Size)
{
    Size = (Size + 4095) & ~(size_t)4095;
    if (!ArenaNext || (size_t)(ArenaEnd - ArenaNext) < Size) return 0;
    void *P = ArenaNext;
    ArenaNext += Size;
    return P;
}

int MnlOsProtect(void *Address, size_t Size, int Protection)
{
    uint32_t N = MnlTestState.Protects++;
    if (N < 64) {
        MnlTestState.Protect[N].Address = (uint64_t)(uintptr_t)Address;
        MnlTestState.Protect[N].Size = Size;
        MnlTestState.Protect[N].Protection = (uint32_t)Protection;
    }
    return MNL_OK;
}

void MnlOsRelease(void *Address, size_t Size)
{
    (void)Address;
    (void)Size;
}

void MnlOsFlushCode(const void *Address, size_t Size)
{
    (void)Address;
    (void)Size;
    MnlTestState.Flushes++;
}

static const void *Resolve(void *Context, const char *Name)
{
    (void)Context;
    uint32_t N = MnlTestState.Imports;
    for (uint32_t I = 0; I < N; I++) {
        if (Same((const char *)(uintptr_t)MnlTestState.Import[I].Name, Name)) {
            return (const void *)(uintptr_t)MnlTestState.Import[I].Target;
        }
    }
    if (N >= 256) return 0;
    MnlTestState.Import[N].Name = (uint64_t)(uintptr_t)Name;
    MnlTestState.Import[N].Target = 0x7e0000000ull + 16ull * N;
    MnlTestState.Imports = N + 1;
    return (const void *)(uintptr_t)MnlTestState.Import[N].Target;
}

static void TestLoader(void)
{
    static const char Hex[] = "0123456789abcdef";
    const void *File = (const void *)(uintptr_t)MnlTestState.File;
    size_t Size = (size_t)MnlTestState.FileSize;
    MnlSha256(File, Size, MnlTestState.Digest);
    int Match = 1;
    for (int I = 0; I < 32; I++) {
        if (Hex[MnlTestState.Digest[I] >> 4] != MNL_HOST_LIBMNL_SHA256[2 * I] ||
            Hex[MnlTestState.Digest[I] & 15] != MNL_HOST_LIBMNL_SHA256[2 * I + 1]) {
            Match = 0;
        }
    }
    Check(Match, "sha256 of the image", "");
    ArenaNext = (uint8_t *)(uintptr_t)MnlTestState.Arena;
    ArenaEnd = ArenaNext + MnlTestState.ArenaSize;
    static MNL_IMAGE Image;
    MnlTestState.LoadStatus = MnlElfLoad(File, Size, Resolve, 0, &Image);
    Check(MnlTestState.LoadStatus == MNL_OK && Image.MissingImports == 0, "MnlElfLoad", "");
    MnlTestState.ImageBase = (uint64_t)(uintptr_t)Image.Base;
    MnlTestState.ImageSpan = Image.Span;
    MnlTestState.MinVaddr = Image.MinVaddr;
    MnlTestState.Counts[0] = Image.RelrCount;
    MnlTestState.Counts[1] = Image.RelaCount;
    MnlTestState.Counts[2] = Image.PackedCount;
    MnlTestState.Counts[3] = Image.JumpSlotCount;
    MnlTestState.Counts[4] = Image.Abs64Count;
    MnlTestState.Counts[5] = Image.ImportCount;
    /* a truncated file is refused, not read past its end */
    MNL_IMAGE Bad;
    Check(MnlElfLoad(File, 4096, Resolve, 0, &Bad) == MNL_E_IMAGE, "truncated image refused", "");
}

/* freestanding runtime for compiler-generated calls */
void *memcpy(void *To, const void *From, size_t N)
{
    volatile uint8_t *T = To;
    const volatile uint8_t *F = From;
    while (N--) *T++ = *F++;
    return To;
}

void *memmove(void *To, const void *From, size_t N)
{
    volatile uint8_t *T = To;
    const volatile uint8_t *F = From;
    if (T < F) {
        while (N--) *T++ = *F++;
    } else {
        T += N, F += N;
        while (N--) *--T = *--F;
    }
    return To;
}

void *memset(void *To, int Value, size_t N)
{
    volatile uint8_t *T = To;
    while (N--) *T++ = (uint8_t)Value;
    return To;
}

size_t strlen(const char *S)
{
    const volatile char *P = S;
    while (*P) P++;
    return (size_t)(P - S);
}

int TestMain(void)
{
    if (MnlTestState.Magic != 0x315453454c4e4dull) return -1; /* "MNLTEST1" */
    TestFormat();
    TestScan();
    TestStrToD();
    TestLoader();
    MnlTestState.Checks = Checks;
    MnlTestState.Failures = Failures;
    return Failures;
}

#else /* Linux: the same tables, then glibc's opinion of every expectation */

static void GlibcFormat(void)
{
    for (size_t C = 0; C < sizeof(FormatCases) / sizeof(FormatCases[0]); C++) {
        const FORMAT_CASE *T = &FormatCases[C];
        if (T->NotGlibc) continue;
        VA_FRAME F;
        BuildList(&F, T->Args);
        va_list Ap;
        _Static_assert(sizeof(va_list) == sizeof(MNL_VA_LIST), "AAPCS64 va_list");
        memcpy(&Ap, &F.List, sizeof(Ap));
        char Out[512];
        vsnprintf(Out, sizeof(Out), T->Format, Ap);
        Check(!strcmp(Out, T->Expect), "glibc disagrees: ", Out);
    }
}

static void GlibcScan(void)
{
    static SLOT Slots[MAX_ARGS];
    for (size_t C = 0; C < sizeof(ScanCases) / sizeof(ScanCases[0]); C++) {
        const SCAN_CASE *T = &ScanCases[C];
        ARG Ptr[MAX_ARGS];
        int Count = 0;
        memset(Ptr, 0, sizeof(Ptr));
        memset(Slots, 0, sizeof(Slots));
        for (; Count < MAX_ARGS && T->Out[Count].Kind; Count++) {
            Ptr[Count].Kind = 'p';
            Ptr[Count].P = &Slots[Count];
        }
        VA_FRAME F;
        BuildList(&F, Ptr);
        va_list Ap;
        memcpy(&Ap, &F.List, sizeof(Ap));
        int R = vsscanf(T->Input, T->Format, Ap);
        Check(R == T->Return, "glibc sscanf return differs: ", T->Format);
        for (int I = 0; I < Count && I < (R > 0 ? R : 0); I++) {
            Check(SlotMatches(&Slots[I], &T->Out[I]), "glibc sscanf value differs: ", T->Format);
        }
    }
}

int main(void)
{
    TestFormat();
    TestScan();
    TestStrToD();
    int Own = Failures;
    GlibcFormat();
    GlibcScan();
    fputs(REPORT, stdout);
    printf("%d checks, %d failures (%d in the engine, %d in the expectations against glibc)\n", Checks, Failures,
           Own, Failures - Own);
    return Failures != 0;
}
#endif
