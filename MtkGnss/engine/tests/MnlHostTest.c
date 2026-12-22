// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Linux AArch64 tests for the MNL host with the real libmnl and a mock
 * lower channel that records every write and never answers.
 *
 *   MnlHostTest LIBMNL CONFIG_DIR WORK_DIR
 *
 * CONFIG_DIR holds the stock MNL_Config.xml; WORK_DIR is an empty
 * directory for data directories and the image dump that
 * check_relocations.py compares with the file.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../MnlEngine.h"
#include "../MnlShimTable.h"

static int Failures;
#define CHECK(c)                                                                     \
    do {                                                                             \
        if (!(c)) {                                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);             \
            Failures++;                                                              \
        }                                                                            \
    } while (0)

static uint64_t NowMs(void)
{
    struct timespec T;
    clock_gettime(CLOCK_MONOTONIC, &T);
    return (uint64_t)T.tv_sec * 1000u + (uint64_t)T.tv_nsec / 1000000u;
}

static int TaskCount(void)
{
    DIR *D = opendir("/proc/self/task");
    int N = 0;
    struct dirent *E;
    while (D && (E = readdir(D))) {
        if (E->d_name[0] != '.') N++;
    }
    if (D) closedir(D);
    return N;
}

/* ------------------------------------------------------------ mock lower */

#define LOG_MAX (1u << 20)

typedef struct {
    pthread_mutex_t Lock;
    pthread_cond_t Cond;
    uint32_t Functions;
    uint32_t MaxWrite;
    uint32_t AdieId;
    int Opens[8], Closes[8], OpenNow[8];
    uint8_t *Log[8];
    size_t LogLength[8];
    uint32_t Writes[8], LargestWrite[8], Oversize;
    uint32_t Reads;
    uint32_t Events[16];
    uint32_t LastDetail[16];
    uint32_t Nmea;
    uint32_t LogLines;
    int EmiCalls;
    int ResetOnWrite;
} MOCK;

static int MockQuery(void *Context, void *Info, uint32_t Size)
{
    MOCK *M = Context;
    if (Size != 72) return MNL_E_INVALID;
    uint32_t *W = Info;
    memset(Info, 0, 72);
    W[0] = 72;
    W[1] = 1;
    W[2] = 1;                       /* READY */
    W[3] = M->Functions;
    W[4] = 0x1 | 0x4;               /* co-clock, efuse valid */
    W[5] = 0x6789;
    W[6] = M->AdieId;
    W[7] = 0x8a00;
    W[8] = 0x8a00;
    W[9] = 0x8a00;
    W[10] = 1;
    W[12] = 0;                      /* LNA pin */
    W[13] = M->MaxWrite;
    W[14] = 2048;
    return MNL_OK;
}

static int MockOpen(void *Context, uint32_t Function)
{
    MOCK *M = Context;
    if (Function >= 8 || !(M->Functions & (1u << Function))) return MNL_E_LOWER;
    pthread_mutex_lock(&M->Lock);
    M->Opens[Function]++;
    M->OpenNow[Function] = 1;
    pthread_mutex_unlock(&M->Lock);
    return MNL_OK;
}

static int MockClose(void *Context, uint32_t Function)
{
    MOCK *M = Context;
    if (Function >= 8) return MNL_E_INVALID;
    pthread_mutex_lock(&M->Lock);
    M->Closes[Function]++;
    M->OpenNow[Function] = 0;
    pthread_cond_broadcast(&M->Cond);
    pthread_mutex_unlock(&M->Lock);
    return MNL_OK;
}

static long MockWrite(void *Context, uint32_t Function, const void *Data, uint32_t Length, uint32_t TimeoutMs)
{
    MOCK *M = Context;
    (void)TimeoutMs;
    if (Function >= 8 || !Length) return MNL_E_INVALID;
    pthread_mutex_lock(&M->Lock);
    long R = MNL_E_INVALID;
    if (M->ResetOnWrite) {
        R = MNL_E_RESET;
    } else if (M->OpenNow[Function]) {
        if (Length > M->MaxWrite) M->Oversize++;
        if (Length > M->LargestWrite[Function]) M->LargestWrite[Function] = Length;
        M->Writes[Function]++;
        size_t Room = LOG_MAX - M->LogLength[Function];
        size_t N = Length < Room ? Length : Room;
        memcpy(M->Log[Function] + M->LogLength[Function], Data, N);
        M->LogLength[Function] += N;
        R = (long)Length;
    }
    pthread_mutex_unlock(&M->Lock);
    return R;
}

static long MockRead(void *Context, uint32_t Function, void *Data, uint32_t Length, uint32_t TimeoutMs)
{
    MOCK *M = Context;
    (void)Data;
    (void)Length;
    if (Function >= 8) return MNL_E_INVALID;
    struct timespec Until;
    clock_gettime(CLOCK_REALTIME, &Until);
    Until.tv_sec += TimeoutMs / 1000;
    Until.tv_nsec += (long)(TimeoutMs % 1000) * 1000000L;
    if (Until.tv_nsec >= 1000000000L) Until.tv_sec++, Until.tv_nsec -= 1000000000L;
    pthread_mutex_lock(&M->Lock);
    M->Reads++;
    while (M->OpenNow[Function]) {
        if (pthread_cond_timedwait(&M->Cond, &M->Lock, &Until) == ETIMEDOUT) break;
    }
    long R = M->OpenNow[Function] ? 0 : MNL_E_INVALID;
    pthread_mutex_unlock(&M->Lock);
    return R;
}

static int MockEmi(void *Context, uint32_t *Address)
{
    MOCK *M = Context;
    M->EmiCalls++;
    *Address = 0;
    return MNL_E_LOWER;
}

static void OutNmea(void *Context, const char *Sentence, uint32_t Length)
{
    MOCK *M = Context;
    __atomic_fetch_add(&M->Nmea, 1, __ATOMIC_RELAXED);
    printf("  nmea: %.*s\n", (int)Length, Sentence);
}

static void OutEvent(void *Context, uint32_t Code, uint32_t Detail)
{
    MOCK *M = Context;
    if (Code < 16) {
        __atomic_fetch_add(&M->Events[Code], 1, __ATOMIC_RELAXED);
        M->LastDetail[Code] = Detail;
    }
    printf("  event %u detail 0x%x\n", Code, Detail);
}

static int Verbose;

static void OutLog(void *Context, const char *Line, uint32_t Length)
{
    MOCK *M = Context;
    __atomic_fetch_add(&M->LogLines, 1, __ATOMIC_RELAXED);
    if (Verbose) printf("  log: %.*s\n", (int)Length, Line);
}

static void MockInit(MOCK *M, uint32_t Functions, uint32_t MaxWrite)
{
    memset(M, 0, sizeof(*M));
    pthread_mutex_init(&M->Lock, NULL);
    pthread_cond_init(&M->Cond, NULL);
    M->Functions = Functions;
    M->MaxWrite = MaxWrite;
    M->AdieId = 0x6631;
    for (int I = 0; I < 8; I++) M->Log[I] = calloc(1, LOG_MAX);
}

static void MockFree(MOCK *M)
{
    for (int I = 0; I < 8; I++) free(M->Log[I]);
}

static MNL_HOST_LOWER LowerOf(MOCK *M)
{
    MNL_HOST_LOWER L = {0};
    L.Context = M;
    L.Query = MockQuery;
    L.Open = MockOpen;
    L.Close = MockClose;
    L.Write = MockWrite;
    L.Read = MockRead;
    L.EmiInit = MockEmi;
    return L;
}

static MNL_HOST_OUTPUT OutputOf(MOCK *M)
{
    MNL_HOST_OUTPUT O = {M, OutNmea, OutEvent, OutLog};
    return O;
}

/* ------------------------------------------------------------- helpers */

static uint8_t *Image;
static size_t ImageSize;
static char ConfigDir[512], WorkDir[512];

static void *ReadFile(const char *Path, size_t *Size)
{
    FILE *F = fopen(Path, "rb");
    if (!F) return NULL;
    fseek(F, 0, SEEK_END);
    long N = ftell(F);
    fseek(F, 0, SEEK_SET);
    uint8_t *B = malloc((size_t)N);
    if (B && fread(B, 1, (size_t)N, F) != (size_t)N) {
        free(B);
        B = NULL;
    }
    fclose(F);
    *Size = (size_t)N;
    return B;
}

static MNL_HOST_CONFIG ConfigFor(const char *Data, uint32_t Flags)
{
    MNL_HOST_CONFIG C = {0};
    C.Size = sizeof(C);
    C.Flags = Flags;
    C.DataDirectory = Data;
    C.ConfigDirectory = ConfigDir;
    C.StartTimeoutMs = 8000;
    C.StopTimeoutMs = 4000;
    return C;
}

static char *DataDir(const char *Name)
{
    static char Path[4][600];
    static int Next;
    char *P = Path[Next++ & 3];
    snprintf(P, 600, "%s/%s", WorkDir, Name);
    mkdir(P, 0700);
    return P;
}

/* Parses frames AA F0 .. AA 0F from a DSP write log: count, command-8
 * frames, and the length of the first frame. */
static void Frames(const uint8_t *P, size_t N, int *Count, int *Handshakes, size_t *FirstLength)
{
    *Count = *Handshakes = 0;
    *FirstLength = 0;
    for (size_t I = 0; I + 1 < N; I++) {
        if (P[I] != 0xaa || P[I + 1] != 0xf0) continue;
        size_t J = I + 2;
        uint8_t Field[3];
        int K = 0;
        while (K < 3 && J < N) {
            uint8_t B = P[J++];
            if (B == 0xde && J < N) B = P[J++] == 0xdf ? 0xaa : 0xde;
            Field[K++] = B;
        }
        size_t E = J;
        while (E + 1 < N && !(P[E] == 0xaa && P[E + 1] == 0x0f)) E++;
        if (E + 1 >= N) break;
        if (!*Count) *FirstLength = E + 2 - I;
        (*Count)++;
        if (K == 3 && Field[2] == 8) (*Handshakes)++;
        I = E + 1;
    }
}

/* ------------------------------------------------------------- tests */

static void TestCreateRejects(void)
{
    MOCK M;
    MockInit(&M, 1u << 2, 1996);
    MNL_HOST_LOWER L = LowerOf(&M);
    MNL_HOST_OUTPUT O = OutputOf(&M);
    MNL_HOST_CONFIG C = ConfigFor(DataDir("reject"), 0);
    MNL_HOST *H = (MNL_HOST *)1;
    CHECK(MnlHostCreate(Image, ImageSize - 1, &C, &L, &O, &H) == MNL_E_IMAGE && H == NULL);
    MNL_HOST_CONFIG Bad = C;
    Bad.Size = 4;
    CHECK(MnlHostCreate(Image, ImageSize, &Bad, &L, &O, &H) == MNL_E_INVALID);
    Bad = C;
    Bad.Flags = 0x80;
    CHECK(MnlHostCreate(Image, ImageSize, &Bad, &L, &O, &H) == MNL_E_INVALID);
    MNL_HOST_LOWER NoRead = L;
    NoRead.Read = NULL;
    CHECK(MnlHostCreate(Image, ImageSize, &C, &NoRead, &O, &H) == MNL_E_INVALID);
    MockFree(&M);
}

/* Readable ranges of the process, from /proc/self/maps. */
static int Readable(uintptr_t Page)
{
    FILE *F = fopen("/proc/self/maps", "r");
    char Line[512];
    int R = 0;
    while (F && fgets(Line, sizeof(Line), F)) {
        uintptr_t S, T;
        char P[8];
        if (sscanf(Line, "%lx-%lx %7s", &S, &T, P) == 3 && Page >= S && Page < T) {
            R = P[0] == 'r';
            break;
        }
    }
    if (F) fclose(F);
    return R;
}

/* Writes the mapped image (unreadable gap pages as zeros, listed) and the
 * import bindings for check_relocations.py. */
static void DumpImage(MNL_HOST *H)
{
    char Path[700];
    snprintf(Path, sizeof(Path), "%s/image.txt", WorkDir);
    FILE *T = fopen(Path, "w");
    snprintf(Path, sizeof(Path), "%s/image.bin", WorkDir);
    FILE *F = fopen(Path, "wb");
    if (!T || !F) {
        CHECK(0);
        return;
    }
    fprintf(T, "base %" PRIx64 "\nmin_vaddr %" PRIx64 "\nspan %" PRIx64 "\n", (uint64_t)(uintptr_t)H->Image.Base,
            (uint64_t)H->Image.MinVaddr, (uint64_t)H->Image.Span);
    fprintf(T, "counts relr %u rela %u packed %u jump_slot %u abs64 %u imports %u\n", H->Image.RelrCount,
            H->Image.RelaCount, H->Image.PackedCount, H->Image.JumpSlotCount, H->Image.Abs64Count,
            H->Image.ImportCount);
    size_t Page = (size_t)sysconf(_SC_PAGESIZE);
    static uint8_t Zero[65536];
    for (size_t O = 0; O < H->Image.Span; O += Page) {
        if (Readable((uintptr_t)H->Image.Base + O)) {
            CHECK(fwrite(H->Image.Base + O, 1, Page, F) == Page);
        } else {
            fprintf(T, "gap %zx\n", O);
            CHECK(fwrite(Zero, 1, Page, F) == Page);
        }
    }
    fclose(F);
    const uint8_t *Sym = H->Image.SymTab;
    uint32_t Imports = 0, Unbound = 0;
    for (uint32_t I = 1; I < H->Image.SymCount; I++) {
        const uint8_t *S = Sym + 24u * I;
        uint32_t Name = *(const uint32_t *)S;
        uint16_t Section = *(const uint16_t *)(S + 6);
        if (Section != 0 || !Name) continue;
        const char *N = (const char *)H->Image.StrTab + Name;
        const void *A = MnlResolveImport(H, N);
        if (!A) Unbound++;
        Imports++;
        fprintf(T, "import %s %" PRIx64 "\n", N, (uint64_t)(uintptr_t)A);
    }
    fclose(T);
    printf("  %u undefined symbols, %u without a shim, %u shims\n", Imports, Unbound, MnlShimCount());
    CHECK(Unbound == 0 && Imports == MnlShimCount());
}

/* Page protections of the mapping as the kernel reports them. */
static void CheckProtections(MNL_HOST *H)
{
    FILE *F = fopen("/proc/self/maps", "r");
    char Line[512];
    uintptr_t B = (uintptr_t)H->Image.Base, E = B + H->Image.Span;
    int Rx = 0, Ro = 0, Rw = 0, Wx = 0;
    while (F && fgets(Line, sizeof(Line), F)) {
        uintptr_t S, T;
        char P[8];
        if (sscanf(Line, "%lx-%lx %7s", &S, &T, P) != 3 || T <= B || S >= E) continue;
        if (P[1] == 'w' && P[2] == 'x') Wx++;
        else if (P[0] == 'r' && P[2] == 'x') Rx++;
        else if (P[0] == 'r' && P[1] == 'w') Rw++;
        else if (P[0] == 'r') Ro++;
    }
    if (F) fclose(F);
    printf("  mapping: %d r-x, %d r--, %d rw- ranges, %d writable+executable\n", Rx, Ro, Rw, Wx);
    CHECK(Rx >= 1 && Ro >= 1 && Rw >= 1 && Wx == 0);
}

static void TestExports(MNL_HOST *H)
{
    MNL_THREAD *T = MnlThreadAdopt(H);
    CHECK(T != NULL);
    if (!T) return;
    /* mtk_gps_get_mnl_info: flag byte, then the version text */
    uint8_t *Info = calloc(1, 256);
    const void *F = MnlElfSymbol(&H->Image, "mtk_gps_get_mnl_info");
    CHECK(F != NULL);
    int64_t R = (int32_t)MnlCallGuest(T, F, (uint64_t)(uintptr_t)Info, 0, 0, 0, 0, 0);
    printf("  mtk_gps_get_mnl_info -> %" PRId64 ", flag %u, \"%s\"\n", R, Info[0], (char *)Info + 1);
    CHECK(R == 0 && Info[0] == 1 && strlen((char *)Info + 1) > 4);
    free(Info);

    /* capability lookup for MT6789 with an MT6631 A-die */
    uint8_t *Idy = calloc(1, 0xc0), *Cap = calloc(1, 0xd0);
    uint64_t Arg[2] = {(uint64_t)(uintptr_t)Idy, (uint64_t)(uintptr_t)Cap};
    strcpy((char *)Idy, "0x6789");
    strcpy((char *)Idy + 0x5c, "0x6631");
    F = MnlElfSymbol(&H->Image, "mtk_gps_get_chipset_capability_v2");
    R = (int32_t)MnlCallGuest(T, F, (uint64_t)(uintptr_t)Arg, 0xd0, 0, 0, 0, 0);
    uint32_t Chip = *(uint32_t *)(Cap + 0x14), Version = *(uint32_t *)(Cap + 0x18);
    printf("  capability -> %" PRId64 ": chip word 0x%08x, version word 0x%x, device kind %u, L5 %u\n", R, Chip,
           Version, *(uint32_t *)(Cap + 4), Cap[0xe]);
    CHECK(R == 1 && Chip == 0xffff6789u && Cap[0xe] == 0);
    free(Idy);
    free(Cap);

    /* the canary libmnl reads at TPIDR_EL0 + 0x28 is the host's */
    CHECK(T->Tls[MNL_TLS_SLOT_STACK_GUARD] == H->Canary && (H->Canary & 0xff) == 0);
    MnlThreadUnadopt(T);
}

/* libmnl's status callback: 0 and 7 end an epoch, 0xd asks for a restart. */
static void TestStatusCodes(MNL_HOST *H, MOCK *M)
{
    static const uint64_t Codes[] = {7, 0, 3, 0x10, 0xd};
    MNL_THREAD *T = MnlThreadAdopt(H);
    CHECK(T != NULL);
    if (!T) return;
    for (size_t I = 0; I < sizeof(Codes) / sizeof(Codes[0]); I++) {
        uint64_t Result = 1;
        CHECK(MnlInvokeGuest(T, MnlStubAddress(MNL_STUB_MnlCb_Status), &Result, Codes[I], 0, 0, 0) == MNL_LEFT_RETURNED);
        CHECK((int)Result == 0);
        if (I < 2) CHECK(M->Events[MNL_EVENT_EPOCH] == I + 1 && M->LastDetail[MNL_EVENT_EPOCH] == Codes[I]);
    }
    CHECK(M->Events[MNL_EVENT_EPOCH] == 2 && M->Events[MNL_EVENT_RESET_NEEDED] == 1 &&
          M->LastDetail[MNL_EVENT_RESET_NEEDED] == MNL_RESET_ENGINE && H->Stage == MNL_EVENT_LOADED);
    MnlThreadUnadopt(T);
}

static void TestPaths(MNL_HOST *H)
{
    char Out[600];
    int Ro = -1;
    char Want[700];
    CHECK(MnlMapPath(H, "/data/vendor/gps/mtkgps.dat", Out, sizeof(Out), &Ro) == 0 && Ro == 0);
    snprintf(Want, sizeof(Want), "%s/mtkgps.dat", H->DataDirectory);
    CHECK(!strcmp(Out, Want));
    CHECK(MnlMapPath(H, "/vendor/etc//./MNL_Config.xml", Out, sizeof(Out), &Ro) == 0 && Ro == 1);
    snprintf(Want, sizeof(Want), "%s/MNL_Config.xml", ConfigDir);
    CHECK(!strcmp(Out, Want));
    CHECK(MnlMapPath(H, "/data/vendor/gps", Out, sizeof(Out), &Ro) == 0 && !strcmp(Out, H->DataDirectory));
    CHECK(MnlMapPath(H, "/data/vendor/gps/../../../etc/passwd", Out, sizeof(Out), &Ro) == -BN_EACCES);
    CHECK(MnlMapPath(H, "/data/vendor/gps/..", Out, sizeof(Out), &Ro) == -BN_EACCES);
    CHECK(MnlMapPath(H, "/data/vendor/gpsx/a", Out, sizeof(Out), &Ro) == -BN_ENOENT);
    CHECK(MnlMapPath(H, "/etc/passwd", Out, sizeof(Out), &Ro) == -BN_ENOENT);
    CHECK(MnlMapPath(H, "/dev/stpgps", Out, sizeof(Out), &Ro) == -BN_ENOENT);
    CHECK(MnlMapPath(H, "/data/vendor/gps/a\\b", Out, sizeof(Out), &Ro) == -BN_ENOENT);
    CHECK(MnlMapPath(H, "/data/vendor/gps/c:x", Out, sizeof(Out), &Ro) == -BN_ENOENT);
    CHECK(MnlMapPath(H, "/data/vendor/gps/name.", Out, sizeof(Out), &Ro) == -BN_ENOENT);
    CHECK(MnlMapPath(H, "", Out, sizeof(Out), &Ro) == -BN_ENOENT);
}

static void ShowLog(MOCK *M, uint32_t Function, size_t Bytes)
{
    size_t N = M->LogLength[Function] < Bytes ? M->LogLength[Function] : Bytes;
    printf("  first %zu bytes to function %u:", N, Function);
    for (size_t I = 0; I < N; I++) printf(" %02x", M->Log[Function][I]);
    printf("\n");
}

/* Start against a DSP that never answers; returns the first frame length. */
static size_t StartSilent(const char *Name, uint32_t Functions, uint32_t Flags, uint32_t MaxWrite, int Destroy)
{
    MOCK M;
    MockInit(&M, Functions, MaxWrite);
    MNL_HOST_LOWER L = LowerOf(&M);
    MNL_HOST_OUTPUT O = OutputOf(&M);
    MNL_HOST_CONFIG C = ConfigFor(DataDir(Name), Flags);
    MNL_HOST *H = NULL;
    int Before = TaskCount();
    printf("start against a silent DSP (%s): functions 0x%x, flags 0x%x, MaxWrite %u\n", Name, Functions, Flags,
           MaxWrite);
    CHECK(MnlHostCreate(Image, ImageSize, &C, &L, &O, &H) == MNL_OK && H);
    if (!H) return 0;
    uint64_t T0 = NowMs();
    int R = MnlHostStart(H, MNL_START_HOT);
    uint64_t T1 = NowMs();
    MNL_HOST_DIAG D = {.Size = sizeof(D)};
    MnlHostGetDiag(H, &D);
    printf("  MnlHostStart -> %d after %" PRIu64 " ms (bound %u)\n", R, T1 - T0, C.StartTimeoutMs);
    printf("  diag: stage %u, last error %d, boot attempts %u, written %" PRIu64 "/%" PRIu64 ", read %" PRIu64
           ", threads %u\n",
           D.Stage, D.LastError, D.BootAttempts, D.BytesWritten[0], D.BytesWritten[1], D.BytesRead[0], D.Threads);
    CHECK(R == MNL_E_TIMEOUT || R == MNL_E_ENGINE);
    CHECK(T1 - T0 <= C.StartTimeoutMs + 200);
    CHECK(M.Opens[2] == 1 && M.Opens[6] == 0 && M.Opens[1] == 0);
    CHECK(M.Oversize == 0);
    CHECK(M.Events[MNL_EVENT_LOADED] == 1 && M.Events[MNL_EVENT_RUNNING] == 0);
    CHECK(M.Events[MNL_EVENT_DSP_BOOT_FAILED] == 1);
    CHECK(D.BootAttempts >= 1 && D.BytesWritten[0] > 0 && D.BytesWritten[1] == 0);
    CHECK(M.LogLength[2] >= 2 && M.Log[2][0] == 0xaa && M.Log[2][1] == 0xf0);
    int Count, Handshakes;
    size_t First;
    Frames(M.Log[2], M.LogLength[2], &Count, &Handshakes, &First);
    printf("  %d frames, %d handshakes, first frame %zu bytes, %u writes, largest %u\n", Count, Handshakes, First,
           M.Writes[2], M.LargestWrite[2]);
    CHECK(Count >= 1 && Handshakes >= 1);
    ShowLog(&M, 2, 24);
    CHECK(M.EmiCalls == 1);

    uint64_t T2 = NowMs();
    R = MnlHostStop(H);
    uint64_t T3 = NowMs();
    printf("  MnlHostStop -> %d after %" PRIu64 " ms\n", R, T3 - T2);
    CHECK(R == MNL_OK && T3 - T2 <= C.StopTimeoutMs + 200);
    CHECK(M.Closes[2] == 1 && M.Closes[6] == 0);
    MnlHostGetDiag(H, &D);
    printf("  engine threads after stop: %u\n", D.Threads);
    if (Destroy) {
        T2 = NowMs();
        R = MnlHostDestroy(H);
        T3 = NowMs();
        int After = TaskCount();
        for (int I = 0; I < 100 && After != Before; I++) {
            usleep(10000);
            After = TaskCount();
            if (After == Before) printf("  (threads settled after %d ms)\n", (I + 1) * 10);
        }
        printf("  MnlHostDestroy -> %d after %" PRIu64 " ms; process threads %d before create, %d after destroy\n",
               R, T3 - T2, Before, After);
        CHECK(R == MNL_OK && T3 - T2 <= C.StopTimeoutMs + 200 && After == Before);
    }
    MockFree(&M);
    return First;
}

static void TestDataFiles(const char *Name)
{
    char Path[800];
    struct stat S;
    snprintf(Path, sizeof(Path), "%s/%s/MNL_Config.xml", WorkDir, Name);
    int Copied = stat(Path, &S) == 0;
    snprintf(Path, sizeof(Path), "%s/%s/mtkgps.dat", WorkDir, Name);
    int Nv = stat(Path, &S) == 0;
    printf("  data directory: MNL_Config.xml %s, mtkgps.dat %s\n", Copied ? "copied" : "absent",
           Nv ? "present" : "absent");
    CHECK(Copied);
}

/* A CONN reset reported by the lower channel during the DSP boot. */
static void TestReset(void)
{
    MOCK M;
    MockInit(&M, 1u << 2, 1996);
    M.ResetOnWrite = 1;
    MNL_HOST_LOWER L = LowerOf(&M);
    MNL_HOST_OUTPUT O = OutputOf(&M);
    MNL_HOST_CONFIG C = ConfigFor(DataDir("reset"), 0);
    MNL_HOST *H = NULL;
    printf("lower channel reset during the DSP boot\n");
    CHECK(MnlHostCreate(Image, ImageSize, &C, &L, &O, &H) == MNL_OK);
    if (!H) return;
    uint64_t T0 = NowMs();
    int R = MnlHostStart(H, MNL_START_HOT);
    printf("  MnlHostStart -> %d after %" PRIu64 " ms, reset events %u detail %u\n", R, NowMs() - T0,
           M.Events[MNL_EVENT_RESET_NEEDED], M.LastDetail[MNL_EVENT_RESET_NEEDED]);
    CHECK(R == MNL_E_RESET && M.Events[MNL_EVENT_RESET_NEEDED] == 1 &&
          M.LastDetail[MNL_EVENT_RESET_NEEDED] == MNL_RESET_CHANNEL && M.Closes[2] == 1);
    /* the provider restarts once the channel is back */
    M.ResetOnWrite = 0;
    CHECK(MnlHostDestroy(H) == MNL_OK);
    MockFree(&M);
}

/* abort() inside libmnl leaves the calling thread, not the process. */
static void TestAbort(void)
{
    MOCK M;
    MockInit(&M, 1u << 2, 1996);
    MNL_HOST_LOWER L = LowerOf(&M);
    MNL_HOST_OUTPUT O = OutputOf(&M);
    MNL_HOST_CONFIG C = ConfigFor(DataDir("abort"), 0);
    MNL_HOST *H = NULL;
    printf("abort inside guest code\n");
    CHECK(MnlHostCreate(Image, ImageSize, &C, &L, &O, &H) == MNL_OK);
    if (!H) return;
    MNL_THREAD *T = MnlThreadAdopt(H);
    uint64_t Result = 0;
    int Left = MnlInvokeGuest(T, MnlStubAddress(MNL_STUB_abort), &Result, 0, 0, 0, 0);
    printf("  left with %d, assert events %u detail %u, last abort \"%s\"\n", Left, M.Events[MNL_EVENT_ASSERT],
           M.LastDetail[MNL_EVENT_ASSERT], H->LastAbort);
    CHECK(Left == MNL_LEFT_ABORT && M.Events[MNL_EVENT_ASSERT] == 1 &&
          M.LastDetail[MNL_EVENT_ASSERT] == MNL_ASSERT_ABORT);
    MnlThreadUnadopt(T);
    CHECK(MnlHostStart(H, MNL_START_HOT) == MNL_E_ENGINE);
    CHECK(MnlHostDestroy(H) == MNL_OK);
    MockFree(&M);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s LIBMNL CONFIG_DIR WORK_DIR [-v]\n", argv[0]);
        return 2;
    }
    Verbose = argc > 4 && !strcmp(argv[4], "-v");
    setvbuf(stdout, NULL, _IOLBF, 0);
    Image = ReadFile(argv[1], &ImageSize);
    if (!Image) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    snprintf(ConfigDir, sizeof(ConfigDir), "%s", argv[2]);
    snprintf(WorkDir, sizeof(WorkDir), "%s", argv[3]);

    TestCreateRejects();

    printf("create and load\n");
    MOCK M;
    MockInit(&M, 1u << 2, 1996);
    MNL_HOST_LOWER L = LowerOf(&M);
    MNL_HOST_OUTPUT O = OutputOf(&M);
    MNL_HOST_CONFIG C = ConfigFor(DataDir("load"), 0);
    MNL_HOST *H = NULL;
    uint64_t T0 = NowMs();
    CHECK(MnlHostCreate(Image, ImageSize, &C, &L, &O, &H) == MNL_OK && H);
    if (!H) return 1;
    printf("  created in %" PRIu64 " ms at %p, span 0x%" PRIx64 "\n", NowMs() - T0, H->Image.Base,
           (uint64_t)H->Image.Span);
    MNL_HOST_DIAG D = {.Size = sizeof(D)};
    MnlHostGetDiag(H, &D);
    CHECK(D.MissingImports == 0 && D.Stage == MNL_EVENT_LOADED && D.Threads == 1);
    printf("  relocations: relr %u, rela %u, packed %u, jump slots %u, abs64 %u, imports %u\n",
           H->Image.RelrCount, H->Image.RelaCount, H->Image.PackedCount, H->Image.JumpSlotCount,
           H->Image.Abs64Count, H->Image.ImportCount);
    DumpImage(H);
    CheckProtections(H);
    TestPaths(H);
    TestExports(H);
    TestStatusCodes(H, &M);
    MNL_HOST_DIAG Small = {.Size = 16};
    memset((uint8_t *)&Small + 16, 0x5a, sizeof(Small) - 16);
    MnlHostGetDiag(H, &Small);
    CHECK(Small.Size == 16 && Small.Threads == 0x5a5a5a5a);
    CHECK(MnlHostDestroy(H) == MNL_OK);
    MockFree(&M);

    size_t A = StartSilent("l1", 1u << 2, 0, 1996, 1);
    TestDataFiles("l1");
    /* L5 requested, with and without function 6 on the channel: MT6789's
     * capability entry has no L5, so only function 2 ever opens */
    StartSilent("l5", (1u << 2) | (1u << 6), MNL_HOST_ENABLE_L5, 1996, 1);
    StartSilent("l5-absent", 1u << 2, MNL_HOST_ENABLE_L5, 1996, 1);
    /* a channel with small writes gets the same first frame in pieces */
    size_t B = StartSilent("small", 1u << 2, 0, 64, 1);
    CHECK(A == B && A > 0);
    TestReset();
    TestAbort();

    printf("%s\n", Failures ? "FAILED" : "all MNL host tests passed");
    free(Image);
    return Failures ? 1 : 0;
}
