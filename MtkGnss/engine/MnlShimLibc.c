// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * bionic memory, string, number, sort, random, time, math, text output and
 * process-exit functions for libmnl. Everything that bionic defines exactly
 * (number parsing, printf and scanf, qsort, rand, time conversion) is
 * implemented here so that Linux and Windows hosts behave the same; only
 * the transcendental math functions come from the host C library.
 */
#include <math.h>

#include "MnlEngine.h"

/* ---------------------------------------------------------------- helpers */

size_t MnlStrLen(const char *S)
{
    size_t N = 0;
    while (S[N]) N++;
    return N;
}

void MnlCopy(void *Dst, const void *Src, size_t Size)
{
    __builtin_memmove(Dst, Src, Size);
}

void MnlFill(void *Dst, int Value, size_t Size)
{
    __builtin_memset(Dst, Value, Size);
}

int MnlStrCmp(const char *A, const char *B)
{
    while (*A && *A == *B) A++, B++;
    return (int)(uint8_t)*A - (int)(uint8_t)*B;
}

size_t MnlStrCopy(char *Dst, size_t Size, const char *Src)
{
    size_t N = 0;
    if (!Size) return 0;
    while (Src[N] && N + 1 < Size) {
        Dst[N] = Src[N];
        N++;
    }
    Dst[N] = 0;
    return N;
}

static MNL_THREAD *Self(void)
{
    return MnlCurrentThread();
}

static int Fail(int Error)
{
    Self()->Errno = Error;
    return -1;
}

static void Fortify(const char *Text)
{
    MnlEngineAbort(Self(), MNL_REASON_FORTIFY, Text);
}

int *MnlShim___errno(void)
{
    return &Self()->Errno;
}

/* ----------------------------------------------------------------- heap */

#define BLOCK_LIVE 0x4d4e4c414c4c4f43ull
#define BLOCK_DEAD 0x4d4e4c4652454544ull

void *MnlShim_malloc(size_t Size)
{
    MNL_HOST *Host = Self()->Host;
    if (Size > ((size_t)1 << 30)) {
        Self()->Errno = BN_ENOMEM;
        return NULL;
    }
    MNL_BLOCK *B = MnlOsAlloc(sizeof(MNL_BLOCK) + Size);
    if (!B) {
        Self()->Errno = BN_ENOMEM;
        return NULL;
    }
    B->Size = Size;
    B->Magic = BLOCK_LIVE;
    MnlOsLock(&Host->HeapLock);
    B->Next = Host->Heap.Next;
    B->Prev = &Host->Heap;
    Host->Heap.Next->Prev = B;
    Host->Heap.Next = B;
    Host->HeapBytes += Size;
    MnlOsUnlock(&Host->HeapLock);
    return B + 1;
}

void *MnlShim_calloc(size_t Count, size_t Size)
{
    if (Size && Count > ((size_t)1 << 30) / Size) {
        Self()->Errno = BN_ENOMEM;
        return NULL;
    }
    void *P = MnlShim_malloc(Count * Size);
    if (P) MnlFill(P, 0, Count * Size);
    return P;
}

void MnlShim_free(void *Pointer)
{
    if (!Pointer) return;
    MNL_HOST *Host = Self()->Host;
    MNL_BLOCK *B = (MNL_BLOCK *)Pointer - 1;
    MnlOsLock(&Host->HeapLock);
    if (B->Magic != BLOCK_LIVE) {
        MnlOsUnlock(&Host->HeapLock);
        MnlEngineAbort(Self(), MNL_REASON_HEAP, B->Magic == BLOCK_DEAD ? "free: double free" : "free: invalid pointer");
    }
    B->Magic = BLOCK_DEAD;
    B->Prev->Next = B->Next;
    B->Next->Prev = B->Prev;
    Host->HeapBytes -= B->Size;
    MnlOsUnlock(&Host->HeapLock);
    MnlOsFree(B);
}

void MnlHeapRelease(MNL_HOST *Host)
{
    MNL_BLOCK *B = Host->Heap.Next;
    while (B && B != &Host->Heap) {
        MNL_BLOCK *Next = B->Next;
        B->Magic = BLOCK_DEAD;
        MnlOsFree(B);
        B = Next;
    }
    Host->Heap.Next = Host->Heap.Prev = &Host->Heap;
    Host->HeapBytes = 0;
}

/* ---------------------------------------------------------------- memory */

void *MnlShim_memcpy(void *Dst, const void *Src, size_t N)
{
    return __builtin_memmove(Dst, Src, N);
}

void *MnlShim_memmove(void *Dst, const void *Src, size_t N)
{
    return __builtin_memmove(Dst, Src, N);
}

void *MnlShim_memset(void *Dst, int C, size_t N)
{
    return __builtin_memset(Dst, C, N);
}

int MnlShim_memcmp(const void *A, const void *B, size_t N)
{
    const uint8_t *X = A, *Y = B;
    for (size_t I = 0; I < N; I++) {
        if (X[I] != Y[I]) return (int)X[I] - (int)Y[I];
    }
    return 0;
}

void *MnlShim___memcpy_chk(void *Dst, const void *Src, size_t N, size_t DstLen)
{
    if (N > DstLen) Fortify("memcpy: prevented write past end of buffer");
    return __builtin_memmove(Dst, Src, N);
}

void *MnlShim___memset_chk(void *Dst, int C, size_t N, size_t DstLen)
{
    if (N > DstLen) Fortify("memset: prevented write past end of buffer");
    return __builtin_memset(Dst, C, N);
}

/* --------------------------------------------------------------- strings */

size_t MnlShim_strlen(const char *S)
{
    return MnlStrLen(S);
}

size_t MnlShim___strlen_chk(const char *S, size_t Size)
{
    size_t N = MnlStrLen(S);
    if (N >= Size) Fortify("strlen: prevented read past end of buffer");
    return N;
}

char *MnlShim_strchr(const char *S, int C)
{
    for (;; S++) {
        if (*S == (char)C) return (char *)S;
        if (!*S) return NULL;
    }
}

char *MnlShim_strrchr(const char *S, int C)
{
    const char *Found = NULL;
    for (;; S++) {
        if (*S == (char)C) Found = S;
        if (!*S) return (char *)Found;
    }
}

int MnlShim_strcmp(const char *A, const char *B)
{
    return MnlStrCmp(A, B);
}

int MnlShim_strncmp(const char *A, const char *B, size_t N)
{
    for (size_t I = 0; I < N; I++) {
        if (A[I] != B[I] || !A[I]) return (int)(uint8_t)A[I] - (int)(uint8_t)B[I];
    }
    return 0;
}

char *MnlShim_strncpy(char *Dst, const char *Src, size_t N)
{
    size_t I = 0;
    for (; I < N && Src[I]; I++) Dst[I] = Src[I];
    for (; I < N; I++) Dst[I] = 0;
    return Dst;
}

char *MnlShim___strncpy_chk(char *Dst, const char *Src, size_t N, size_t DstLen)
{
    if (N > DstLen) Fortify("strncpy: prevented write past end of buffer");
    return MnlShim_strncpy(Dst, Src, N);
}

char *MnlShim___strncpy_chk2(char *Dst, const char *Src, size_t N, size_t DstLen, size_t SrcLen)
{
    if (N > DstLen) Fortify("strncpy: prevented write past end of buffer");
    if (N > SrcLen) {
        size_t L = 0;
        while (L < SrcLen && Src[L]) L++;
        if (L >= SrcLen) Fortify("strncpy: prevented read past end of src buffer");
    }
    return MnlShim_strncpy(Dst, Src, N);
}

char *MnlShim_strncat(char *Dst, const char *Src, size_t N)
{
    char *D = Dst + MnlStrLen(Dst);
    size_t I = 0;
    for (; I < N && Src[I]; I++) D[I] = Src[I];
    D[I] = 0;
    return Dst;
}

char *MnlShim___strncat_chk(char *Dst, const char *Src, size_t N, size_t DstLen)
{
    size_t Used = 0;
    while (Used < DstLen && Dst[Used]) Used++;
    if (Used >= DstLen) Fortify("strncat: prevented read past end of buffer");
    size_t Add = 0;
    while (Add < N && Src[Add]) Add++;
    if (Used + Add + 1 > DstLen) Fortify("strncat: prevented write past end of buffer");
    return MnlShim_strncat(Dst, Src, N);
}

char *MnlShim_strstr(const char *Haystack, const char *Needle)
{
    if (!*Needle) return (char *)Haystack;
    for (; *Haystack; Haystack++) {
        size_t I = 0;
        while (Needle[I] && Haystack[I] == Needle[I]) I++;
        if (!Needle[I]) return (char *)Haystack;
    }
    return NULL;
}

char *MnlShim_strtok_r(char *S, const char *Delim, char **Save)
{
    if (!S) S = *Save;
    if (!S) return NULL;
    while (*S && MnlShim_strchr(Delim, *S)) S++;
    if (!*S) {
        *Save = NULL;
        return NULL;
    }
    char *Token = S;
    while (*S && !MnlShim_strchr(Delim, *S)) S++;
    if (*S) {
        *S = 0;
        *Save = S + 1;
    } else {
        *Save = NULL;
    }
    return Token;
}

char *MnlShim_strtok(char *S, const char *Delim)
{
    return MnlShim_strtok_r(S, Delim, &Self()->StrtokSave); /* per thread, as in bionic */
}

static const struct {
    int Number;
    const char *Text;
} ErrorText[] = {
    {0, "Success"},
    {BN_EPERM, "Operation not permitted"},
    {BN_ENOENT, "No such file or directory"},
    {BN_ESRCH, "No such process"},
    {BN_EINTR, "Interrupted system call"},
    {BN_EIO, "I/O error"},
    {BN_EBADF, "Bad file descriptor"},
    {BN_EAGAIN, "Try again"},
    {BN_ENOMEM, "Out of memory"},
    {BN_EACCES, "Permission denied"},
    {BN_EFAULT, "Bad address"},
    {BN_EBUSY, "Device or resource busy"},
    {BN_EEXIST, "File exists"},
    {BN_ENOTDIR, "Not a directory"},
    {BN_EISDIR, "Is a directory"},
    {BN_EINVAL, "Invalid argument"},
    {BN_EMFILE, "Too many open files"},
    {BN_ENOTTY, "Inappropriate ioctl for device"},
    {BN_ENOSPC, "No space left on device"},
    {BN_ESPIPE, "Illegal seek"},
    {BN_EROFS, "Read-only file system"},
    {BN_ERANGE, "Math result not representable"},
    {BN_EDEADLK, "Resource deadlock would occur"},
    {BN_ENAMETOOLONG, "File name too long"},
    {BN_ENOSYS, "Function not implemented"},
    {BN_ENOTEMPTY, "Directory not empty"},
    {BN_ENOTSOCK, "Socket operation on non-socket"},
    {BN_EOPNOTSUPP, "Operation not supported on transport endpoint"},
    {BN_EAFNOSUPPORT, "Address family not supported by protocol"},
    {BN_ETIMEDOUT, "Connection timed out"},
};

static void PutDecimal(char *Out, size_t Size, const char *Prefix, int64_t Value)
{
    char Digits[24];
    int N = 0;
    uint64_t V = Value < 0 ? (uint64_t)0 - (uint64_t)Value : (uint64_t)Value;
    do {
        Digits[N++] = (char)('0' + V % 10);
        V /= 10;
    } while (V);
    size_t L = MnlStrCopy(Out, Size, Prefix);
    if (Value < 0 && L + 1 < Size) Out[L++] = '-';
    while (N && L + 1 < Size) Out[L++] = Digits[--N];
    Out[L] = 0;
}

char *MnlShim_strerror(int Number)
{
    for (size_t I = 0; I < sizeof(ErrorText) / sizeof(ErrorText[0]); I++) {
        if (ErrorText[I].Number == Number) return (char *)ErrorText[I].Text;
    }
    PutDecimal(Self()->Text, sizeof(Self()->Text), "Unknown error ", Number);
    return Self()->Text;
}

char *MnlShim_inet_ntoa(uint32_t Address)
{
    char *T = Self()->Text;
    size_t L = 0;
    for (int I = 0; I < 4; I++) {
        uint32_t B = (Address >> (8 * I)) & 0xff;
        if (B >= 100) T[L++] = (char)('0' + B / 100);
        if (B >= 10) T[L++] = (char)('0' + B / 10 % 10);
        T[L++] = (char)('0' + B % 10);
        T[L++] = I < 3 ? '.' : 0;
    }
    return T;
}

/* --------------------------------------------------------------- numbers */

int MnlShim_atoi(const char *S)
{
    int Overflow;
    return (int)MnlStrToL(S, NULL, 10, &Overflow);
}

uint64_t MnlShim_strtoul(const char *S, char **End, int Base)
{
    int Overflow = 0;
    const char *E = S;
    if (Base < 0 || Base == 1 || Base > 36) {
        if (End) *End = (char *)S;
        Self()->Errno = BN_EINVAL;
        return 0;
    }
    uint64_t V = MnlStrToUL(S, &E, Base, &Overflow);
    if (End) *End = (char *)E;
    if (Overflow) Self()->Errno = BN_ERANGE;
    return V;
}

double MnlShim_strtod(const char *S, char **End)
{
    const char *E = S;
    double V = MnlStrToD(S, &E);
    if (End) *End = (char *)E;
    if (V == HUGE_VAL || V == -HUGE_VAL) {
        const char *P = S;
        while (*P == ' ' || (*P >= '\t' && *P <= '\r')) P++;
        if (*P == '+' || *P == '-') P++;
        if (*P != 'i' && *P != 'I') Self()->Errno = BN_ERANGE;
    }
    return V;
}

/* ----------------------------------------------------------------- qsort */

typedef struct {
    MNL_THREAD *Thread;
    const void *Compare;
    size_t Size;
} SORT;

static int Cmp(const SORT *S, const uint8_t *A, const uint8_t *B)
{
    return (int32_t)MnlCallGuest(S->Thread, S->Compare, (uint64_t)(uintptr_t)A, (uint64_t)(uintptr_t)B, 0, 0, 0, 0);
}

static void Swap(uint8_t *A, uint8_t *B, size_t N)
{
    while (N--) {
        uint8_t T = *A;
        *A++ = *B;
        *B++ = T;
    }
}

static uint8_t *Median3(const SORT *S, uint8_t *A, uint8_t *B, uint8_t *C)
{
    return Cmp(S, A, B) < 0 ? (Cmp(S, B, C) < 0 ? B : (Cmp(S, A, C) < 0 ? C : A))
                            : (Cmp(S, B, C) > 0 ? B : (Cmp(S, A, C) < 0 ? A : C));
}

/* Bentley and McIlroy, "Engineering a Sort Function": three-way partition
 * around a pseudo-median, insertion sort below seven elements. This is the
 * algorithm of the BSD qsort that bionic ships. */
static void Sort(const SORT *S, uint8_t *A, size_t N)
{
    size_t Es = S->Size;
    for (;;) {
        if (N < 7) {
            for (uint8_t *Pm = A + Es; Pm < A + N * Es; Pm += Es) {
                for (uint8_t *Pl = Pm; Pl > A && Cmp(S, Pl - Es, Pl) > 0; Pl -= Es) Swap(Pl, Pl - Es, Es);
            }
            return;
        }
        uint8_t *Pm = A + (N / 2) * Es;
        if (N > 7) {
            uint8_t *Pl = A, *Pn = A + (N - 1) * Es;
            if (N > 40) {
                size_t D = (N / 8) * Es;
                Pl = Median3(S, Pl, Pl + D, Pl + 2 * D);
                Pm = Median3(S, Pm - D, Pm, Pm + D);
                Pn = Median3(S, Pn - 2 * D, Pn - D, Pn);
            }
            Pm = Median3(S, Pl, Pm, Pn);
        }
        Swap(A, Pm, Es);
        uint8_t *Pa = A + Es, *Pb = Pa, *Pc = A + (N - 1) * Es, *Pd = Pc;
        for (;;) {
            int R;
            while (Pb <= Pc && (R = Cmp(S, Pb, A)) <= 0) {
                if (R == 0) {
                    Swap(Pa, Pb, Es);
                    Pa += Es;
                }
                Pb += Es;
            }
            while (Pb <= Pc && (R = Cmp(S, Pc, A)) >= 0) {
                if (R == 0) {
                    Swap(Pc, Pd, Es);
                    Pd -= Es;
                }
                Pc -= Es;
            }
            if (Pb > Pc) break;
            Swap(Pb, Pc, Es);
            Pb += Es;
            Pc -= Es;
        }
        uint8_t *Pn = A + N * Es;
        size_t R = (size_t)(Pa - A) < (size_t)(Pb - Pa) ? (size_t)(Pa - A) : (size_t)(Pb - Pa);
        Swap(A, Pb - R, R);
        R = (size_t)(Pd - Pc) < (size_t)(Pn - Pd) - Es ? (size_t)(Pd - Pc) : (size_t)(Pn - Pd) - Es;
        Swap(Pb, Pn - R, R);
        if ((R = (size_t)(Pb - Pa)) > Es) Sort(S, A, R / Es);
        if ((R = (size_t)(Pd - Pc)) > Es) {
            A = Pn - R;
            N = R / Es;
            continue;
        }
        return;
    }
}

void MnlShim_qsort(void *Base, size_t Count, size_t Size, const void *Compare)
{
    SORT S = {Self(), Compare, Size};
    if (Count > 1 && Size) Sort(&S, Base, Count);
}

/* ------------------------------------------------------------------ rand */

/* bionic rand() is random(): additive feedback generator, 31 words of
 * state, separation 3, seeded through the Park-Miller minimal standard
 * generator and stirred 310 times. */
void MnlRandSeed(MNL_HOST *Host, uint32_t Seed)
{
    int32_t X = (int32_t)Seed;
    Host->RandState[0] = Seed;
    for (int I = 1; I < 31; I++) {
        if (X == 0) X = 123459876;
        int32_t Hi = X / 127773, Lo = X % 127773;
        X = 16807 * Lo - 2836 * Hi;
        if (X < 0) X += 0x7fffffff;
        Host->RandState[I] = (uint32_t)X;
    }
    Host->RandFront = 3;
    Host->RandRear = 0;
    for (int I = 0; I < 310; I++) {
        Host->RandState[Host->RandFront] += Host->RandState[Host->RandRear];
        Host->RandFront = (Host->RandFront + 1) % 31;
        Host->RandRear = (Host->RandRear + 1) % 31;
    }
}

int MnlShim_rand(void)
{
    MNL_HOST *Host = Self()->Host;
    MnlOsLock(&Host->RandLock);
    Host->RandState[Host->RandFront] += Host->RandState[Host->RandRear];
    uint32_t R = (Host->RandState[Host->RandFront] >> 1) & 0x7fffffff;
    Host->RandFront = (Host->RandFront + 1) % 31;
    Host->RandRear = (Host->RandRear + 1) % 31;
    MnlOsUnlock(&Host->RandLock);
    return (int)R;
}

void MnlShim_srand(uint32_t Seed)
{
    MNL_HOST *Host = Self()->Host;
    MnlOsLock(&Host->RandLock);
    MnlRandSeed(Host, Seed);
    MnlOsUnlock(&Host->RandLock);
}

/* ------------------------------------------------------------------ math */

double MnlShim_acos(double X) { return acos(X); }
double MnlShim_asin(double X) { return asin(X); }
double MnlShim_atan(double X) { return atan(X); }
double MnlShim_atan2(double Y, double X) { return atan2(Y, X); }
double MnlShim_cos(double X) { return cos(X); }
double MnlShim_sin(double X) { return sin(X); }
double MnlShim_tan(double X) { return tan(X); }
double MnlShim_exp(double X) { return exp(X); }
double MnlShim_exp2(double X) { return exp2(X); }
double MnlShim_log10(double X) { return log10(X); }
double MnlShim_pow(double X, double Y) { return pow(X, Y); }
double MnlShim_fmod(double X, double Y) { return fmod(X, Y); }
float MnlShim_fmodf(float X, float Y) { return fmodf(X, Y); }
double MnlShim_ldexp(double X, int E) { return ldexp(X, E); }

void MnlShim_sincos(double X, double *S, double *C)
{
    *S = sin(X);
    *C = cos(X);
}

/* ------------------------------------------------------------------ time */

int64_t MnlShim_time(int64_t *Out)
{
    int64_t Now = MnlOsRealtimeNs();
    int64_t S = Now >= 0 ? Now / 1000000000ll : -((-Now + 999999999ll) / 1000000000ll);
    if (Out) *Out = S;
    return S;
}

int MnlShim_gettimeofday(int64_t *Tv, int32_t *Tz)
{
    int64_t Now = MnlOsRealtimeNs();
    if (Tv) {
        Tv[0] = Now / 1000000000ll;
        Tv[1] = Now % 1000000000ll / 1000;
    }
    if (Tz) Tz[0] = Tz[1] = 0;
    return 0;
}

int MnlShim_clock_gettime(int Clock, int64_t *Ts)
{
    int64_t Now;
    switch (Clock) {
    case BN_CLOCK_REALTIME:
    case BN_CLOCK_REALTIME_COARSE:
        Now = MnlOsRealtimeNs();
        break;
    case BN_CLOCK_MONOTONIC:
    case BN_CLOCK_MONOTONIC_RAW:
    case BN_CLOCK_MONOTONIC_COARSE:
    case BN_CLOCK_BOOTTIME:
    case 2: /* process CPU time */
    case 3: /* thread CPU time */
        Now = (int64_t)MnlOsMonotonicNs();
        break;
    default:
        return Fail(BN_EINVAL);
    }
    if (!Ts) return Fail(BN_EFAULT);
    Ts[0] = Now / 1000000000ll;
    Ts[1] = Now % 1000000000ll;
    return 0;
}

double MnlShim_difftime(int64_t A, int64_t B)
{
    return (double)(A - B);
}

/* Days since 1970-01-01 for a proleptic Gregorian date (month 1..12). */
static int64_t DaysFromCivil(int64_t Y, int64_t M, int64_t D)
{
    Y -= M <= 2;
    int64_t Era = (Y >= 0 ? Y : Y - 399) / 400;
    int64_t Yoe = Y - Era * 400;
    int64_t Doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    int64_t Doe = Yoe * 365 + Yoe / 4 - Yoe / 100 + Doy;
    return Era * 146097 + Doe - 719468;
}

static void CivilFromDays(int64_t Z, int64_t *Y, int32_t *M, int32_t *D)
{
    Z += 719468;
    int64_t Era = (Z >= 0 ? Z : Z - 146096) / 146097;
    int64_t Doe = Z - Era * 146097;
    int64_t Yoe = (Doe - Doe / 1460 + Doe / 36524 - Doe / 146096) / 365;
    int64_t Doy = Doe - (365 * Yoe + Yoe / 4 - Yoe / 100);
    int64_t Mp = (5 * Doy + 2) / 153;
    *D = (int32_t)(Doy - (153 * Mp + 2) / 5 + 1);
    *M = (int32_t)(Mp < 10 ? Mp + 3 : Mp - 9);
    *Y = Yoe + Era * 400 + (*M <= 2);
}

static const char Utc[] = "UTC";

static void FillTm(int32_t *Tm, int64_t T)
{
    int64_t Days = T >= 0 ? T / 86400 : -((-T + 86399) / 86400);
    int64_t Secs = T - Days * 86400;
    int64_t Y;
    int32_t M, D;
    CivilFromDays(Days, &Y, &M, &D);
    Tm[0] = (int32_t)(Secs % 60);
    Tm[1] = (int32_t)(Secs / 60 % 60);
    Tm[2] = (int32_t)(Secs / 3600);
    Tm[3] = D;
    Tm[4] = M - 1;
    Tm[5] = (int32_t)(Y - 1900);
    Tm[6] = (int32_t)(((Days % 7) + 11) % 7); /* 1970-01-01 was a Thursday */
    Tm[7] = (int32_t)(Days - DaysFromCivil(Y, 1, 1));
    Tm[8] = 0;
    *(int64_t *)(Tm + 10) = 0;
    *(const char **)(Tm + 12) = Utc;
}

void *MnlShim_gmtime(const int64_t *T)
{
    int32_t *Tm = (int32_t *)Self()->TmBuffer;
    FillTm(Tm, *T);
    return Tm;
}

/* The engine runs in UTC: local time is UTC. */
void *MnlShim_localtime(const int64_t *T)
{
    return MnlShim_gmtime(T);
}

int64_t MnlShim_mktime(int32_t *Tm)
{
    int64_t Mon = Tm[4], Year = (int64_t)Tm[5] + 1900;
    Year += Mon >= 0 ? Mon / 12 : -((11 - Mon) / 12);
    Mon -= (Mon >= 0 ? Mon / 12 : -((11 - Mon) / 12)) * 12;
    int64_t T = DaysFromCivil(Year, Mon + 1, 1) * 86400 + ((int64_t)Tm[3] - 1) * 86400 + (int64_t)Tm[2] * 3600 +
                (int64_t)Tm[1] * 60 + Tm[0];
    FillTm(Tm, T);
    return T;
}

char *MnlShim_ctime(const int64_t *T)
{
    static const char Days[] = "SunMonTueWedThuFriSat", Months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    int32_t Tm[14];
    FillTm(Tm, *T);
    char *Out = Self()->Text;
    int64_t Year = (int64_t)Tm[5] + 1900;
    size_t L = 0;
    for (int I = 0; I < 3; I++) Out[L++] = Days[Tm[6] * 3 + I];
    Out[L++] = ' ';
    for (int I = 0; I < 3; I++) Out[L++] = Months[Tm[4] * 3 + I];
    Out[L++] = ' ';
    Out[L++] = Tm[3] >= 10 ? (char)('0' + Tm[3] / 10) : ' ';
    Out[L++] = (char)('0' + Tm[3] % 10);
    Out[L++] = ' ';
    int32_t Hms[3] = {Tm[2], Tm[1], Tm[0]};
    for (int I = 0; I < 3; I++) {
        Out[L++] = (char)('0' + Hms[I] / 10);
        Out[L++] = (char)('0' + Hms[I] % 10);
        Out[L++] = I < 2 ? ':' : ' ';
    }
    char Digits[24];
    int N = 0;
    uint64_t V = Year < 0 ? (uint64_t)-Year : (uint64_t)Year;
    do {
        Digits[N++] = (char)('0' + V % 10);
        V /= 10;
    } while (V);
    if (Year < 0) Out[L++] = '-';
    while (N) Out[L++] = Digits[--N];
    Out[L++] = '\n';
    Out[L] = 0;
    return Out;
}

/* ---------------------------------------------------------- text output */

int MnlShimPrintfV(const char *Format, MNL_VA_LIST *Args)
{
    char Line[1024];
    int N = MnlFormatV(Line, sizeof(Line), Format, Args);
    if (N > 0) {
        size_t L = (size_t)N < sizeof(Line) ? (size_t)N : sizeof(Line) - 1;
        MnlEmitLog(Self()->Host, Line, L);
    }
    return N;
}

int MnlShim_puts(const char *S)
{
    MnlEmitLog(Self()->Host, S, MnlStrLen(S));
    return 1;
}

int MnlShim_vsnprintf(char *Buffer, size_t Size, const char *Format, const MNL_VA_LIST *Args)
{
    MNL_VA_LIST Copy = *Args; /* the caller's va_list stays untouched */
    return MnlFormatV(Buffer, Size, Format, &Copy);
}

int MnlShim___vsnprintf_chk(char *Buffer, size_t Size, int Flags, size_t DstLen, const char *Format,
                            const MNL_VA_LIST *Args)
{
    (void)Flags;
    if (Size > DstLen) Fortify("vsnprintf: prevented write past end of buffer");
    return MnlShim_vsnprintf(Buffer, Size, Format, Args);
}

int MnlShimSscanfV(const char *Input, const char *Format, MNL_VA_LIST *Args)
{
    return MnlScanV(Input, Format, Args);
}

/* ------------------------------------------------------------ exit paths */

__attribute__((noreturn)) void MnlShim_abort(void)
{
    MnlEngineAbort(Self(), MNL_REASON_ABORT, "abort");
}

__attribute__((noreturn)) void MnlShim_exit(int Status)
{
    char Text[32];
    PutDecimal(Text, sizeof(Text), "exit ", Status);
    MnlEngineAbort(Self(), MNL_REASON_EXIT, Text);
}

__attribute__((noreturn)) void MnlShim___stack_chk_fail(void)
{
    MnlEngineAbort(Self(), MNL_REASON_STACK_GUARD, "stack corruption detected");
}

void MnlShim___cxa_finalize(void *Dso)
{
    (void)Dso; /* libmnl registers no exit handlers (no __cxa_atexit import) */
}
