// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * MnlHost.h implementation: loads libmnl and does what stock mnld does
 * around it, on one control thread per host.
 *
 * mnld sequence reproduced here (MNL-HOST-ABI.md has the evidence):
 *   start: register the 24-slot callback table, open the L1 channel (and
 *          L5 when both the chip capability and the caller allow it), fill
 *          the init and driver configurations, mtk_gps_mnl_run1, then
 *          mtk_gps_mnl_run2. run2 returns before the DSP boots; libmnl's
 *          own thread boots it and reports success through callback slot 6
 *          type 3, failure through slot 0 code 0xb.
 *   stop:  mtk_gps_mnl_uninit (it ends libmnl's threads), then close the
 *          channels.
 * Every guest call runs on the control thread, whose stack is committed
 * up front, so provider threads never execute libmnl code.
 */
#include "MnlEngine.h"
#include "MnlShimTable.h"

#define HOST_MAGIC 0x4d4e4c484f535421ull
#define RADIO_INFO_SIZE 72
#define RADIO_FUNCTION_GPS 2u
#define RADIO_FUNCTION_GPS_L5 6u
#define RADIO_STATE_READY 1u
#define RADIO_WRITE_TIMEOUT_MS 1000u
#define CALL_TIMEOUT_MS 2000u /* bound for the inject and delete calls */

#define INIT_CFG_SIZE 0x88
#define DRV_CFG_SIZE 0x4e8
#define CAPABILITY_SIZE 0xd0
#define MNL_RESULT_OK 0x12 /* run1, run2 and init success code */

enum { OP_NONE = 0, OP_START, OP_STOP, OP_TIME, OP_LOCATION, OP_DELETE };

enum {
    ASYNC_TIME = 1,     /* libmnl asked for time aiding */
    ASYNC_LOCATION = 2, /* libmnl asked for a network location */
};

typedef struct MNL_DRIVER {
    MNL_THREAD *Control;
    volatile uint32_t Doorbell;   /* bumped for every request, async job and quit */
    volatile uint32_t Completed;  /* sequence of the last finished request */
    uint32_t Sequence;            /* sequence of the last posted request */
    volatile uint32_t Busy;
    volatile uint32_t Quit;
    volatile uint32_t Async;
    uint32_t Op;
    int Result;
    uint64_t DeadlineNs;          /* of the request being executed */
    uint32_t StartType;
    int64_t TimeUtcMs, TimeRefMs;
    uint32_t TimeUncMs;
    double Lat, Lon, Acc;
    uint32_t AidingFlags;

    /* engine state, control thread only */
    int Running;                  /* run2 succeeded and uninit has not run */
    int L1Fd, L5Fd;
    int L1Open, L5Open;
    int CapabilityRead;
    uint32_t EmiAddress;
    volatile uint32_t Events;     /* bumped when Started, BootFailed or Faulted change */
    volatile uint32_t Started;    /* slot 6 type 3 seen in this run */
    volatile uint32_t BootFailed; /* slot 0 code 0xb seen in this run */
    uint32_t PendingAiding;       /* delete request made while stopped */
    uint32_t PendingStartType;
    int HaveTime, HaveLocation;
    volatile uint32_t ResetSignalled;

    const void *FnRegister, *FnSetOflMode, *FnRun1, *FnRun2, *FnUninit, *FnSetParam, *FnInjectTime, *FnInjectLocation,
        *FnDeleteNv, *FnCapability;

    uint8_t InitCfg[INIT_CFG_SIZE] __attribute__((aligned(16)));
    uint8_t DrvCfg[DRV_CFG_SIZE] __attribute__((aligned(16)));
    uint64_t Callbacks[24];
    uint8_t Capability[CAPABILITY_SIZE] __attribute__((aligned(16)));
    uint8_t ChipIdy[0xc0] __attribute__((aligned(16)));
    uint8_t Scratch[0x40] __attribute__((aligned(16)));
} MNL_DRIVER;

/* ---------------------------------------------------------------- output */

void MnlEmitLog(MNL_HOST *Host, const char *Text, size_t Length)
{
    if (!Host->Output.Log || !Text) return;
    while (Length && (Text[Length - 1] == '\n' || Text[Length - 1] == '\r' || !Text[Length - 1])) Length--;
    if (Length > 1024) Length = 1024;
    Host->Output.Log(Host->Output.Context, Text, (uint32_t)Length);
}

void MnlEmitEvent(MNL_HOST *Host, uint32_t Code, uint32_t Detail)
{
    if (Code <= MNL_EVENT_STOPPED) Host->Stage = Code;
    if (Host->Output.Event) Host->Output.Event(Host->Output.Context, Code, Detail);
}

static void HostLog(MNL_HOST *Host, const char *Text)
{
    MnlEmitLog(Host, Text, MnlStrLen(Text));
}

void MnlNoteReset(MNL_HOST *Host, uint32_t State)
{
    __atomic_store_n(&Host->ResetState, State, __ATOMIC_RELEASE);
    if (State == BN_WMT_RESETTING && !__atomic_exchange_n(&Host->Driver->ResetSignalled, 1, __ATOMIC_ACQ_REL)) {
        Host->LastError = MNL_E_RESET;
        MnlEmitEvent(Host, MNL_EVENT_RESET_NEEDED, MNL_RESET_CHANNEL);
    }
}

/* Counts boot handshakes (frame command 8) in the bytes sent to a DSP:
 * AA F0, escaped 16-bit length, escaped command, FE. */
static void ScanBootFrames(MNL_HOST *Host, const uint8_t *P, uint32_t Length)
{
    for (uint32_t I = 0; I + 1 < Length; I++) {
        if (P[I] != 0xaa || P[I + 1] != 0xf0) continue;
        uint8_t Field[3];
        uint32_t J = I + 2, N = 0;
        while (N < 3 && J < Length) {
            uint8_t B = P[J++];
            if (B == 0xde && J < Length) B = P[J++] == 0xdf ? 0xaa : 0xde;
            Field[N++] = B;
        }
        if (N == 3 && J < Length && Field[2] == 0x08 && P[J] == 0xfe) Host->BootAttempts++;
    }
}

long MnlLowerWrite(MNL_HOST *Host, uint32_t Dsp, uint32_t Function, const void *Data, uint32_t Length)
{
    long R = Host->Lower.Write(Host->Lower.Context, Function, Data, Length, RADIO_WRITE_TIMEOUT_MS);
    if (R > 0) {
        if ((uint32_t)R > Length) R = (long)Length;
        __atomic_fetch_add(&Host->BytesWritten[Dsp], (uint64_t)R, __ATOMIC_RELAXED);
        ScanBootFrames(Host, Data, (uint32_t)R);
    } else if (R == MNL_E_RESET) {
        MnlNoteReset(Host, BN_WMT_RESETTING);
    } else if (R < 0 && R != MNL_E_TIMEOUT) {
        Host->LastError = (int32_t)R;
    }
    return R;
}

long MnlLowerRead(MNL_HOST *Host, uint32_t Dsp, uint32_t Function, void *Data, uint32_t Length, uint32_t TimeoutMs)
{
    long R = Host->Lower.Read(Host->Lower.Context, Function, Data, Length, TimeoutMs);
    if (R > 0) {
        if ((uint32_t)R > Length) R = (long)Length;
        __atomic_fetch_add(&Host->BytesRead[Dsp], (uint64_t)R, __ATOMIC_RELAXED);
    } else if (R == MNL_E_RESET) {
        MnlNoteReset(Host, BN_WMT_RESETTING);
    } else if (R < 0) {
        Host->LastError = (int32_t)R;
    }
    return R;
}

/* ------------------------------------------------------------- callbacks */

static MNL_HOST *CallbackHost(void)
{
    MNL_THREAD *T = MnlCurrentThread();
    return T ? T->Host : NULL;
}

static void Bump(volatile uint32_t *Word)
{
    __atomic_fetch_add(Word, 1, __ATOMIC_SEQ_CST);
    MnlOsWakeWord(Word, 1);
}

/* slot 0: engine status codes */
int MnlCb_Status(int Code)
{
    MNL_HOST *Host = CallbackHost();
    if (!Host) return 0;
    MNL_DRIVER *D = Host->Driver;
    if (Code == 0xb) { /* mtk_gps_init failed: no DSP */
        __atomic_store_n(&D->BootFailed, 1, __ATOMIC_RELEASE);
        Bump(&D->Events);
    } else if (Code == 0xd) { /* mnld would restart the whole process */
        MnlEmitEvent(Host, MNL_EVENT_RESET_NEEDED, MNL_RESET_ENGINE);
    } else if (Code == 0 || Code == 7) {
        MnlEmitEvent(Host, MNL_EVENT_EPOCH, (uint32_t)Code);
    }
    return 0;
}

/* slot 1: debug text */
int MnlCb_Debug(const char *Text, int Length)
{
    MNL_HOST *Host = CallbackHost();
    if (Host && Text && Length > 0) MnlEmitLog(Host, Text, (size_t)Length);
    return 0;
}

/* slot 2: NMEA, one or more sentences ending in CR LF */
int MnlCb_Nmea(const char *Text, int Length)
{
    MNL_HOST *Host = CallbackHost();
    if (!Host || !Text || Length <= 0) return 0;
    int I = 0;
    while (I < Length) {
        int Start = I;
        while (I < Length && Text[I] != '\n' && Text[I] != 0) I++;
        int End = I;
        while (End > Start && (Text[End - 1] == '\r' || Text[End - 1] == ' ')) End--;
        if (End > Start && Text[Start] == '$') {
            __atomic_fetch_add(&Host->NmeaSentences, 1, __ATOMIC_RELAXED);
            if (Host->Output.Nmea) Host->Output.Nmea(Host->Output.Context, Text + Start, (uint32_t)(End - Start));
        }
        if (I < Length && Text[I] == 0) break;
        I++;
    }
    return 0;
}

/* slot 6: AGPS dispatcher */
int MnlCb_Agps(int Type, int Length, const uint8_t *Data)
{
    MNL_HOST *Host = CallbackHost();
    if (!Host) return 0;
    MNL_DRIVER *D = Host->Driver;
    switch (Type & 0xffff) {
    case 3: /* engine ready (mnld: start done) */
        __atomic_store_n(&D->Started, 1, __ATOMIC_RELEASE);
        Bump(&D->Events);
        break;
    case 5: /* bit0: wants UTC time, bit1: wants a network location */
        if (Length >= 1 && Data) {
            uint32_t Want = (Data[0] & 1 ? ASYNC_TIME : 0) | (Data[0] & 2 ? ASYNC_LOCATION : 0);
            if (Want) {
                __atomic_fetch_or(&D->Async, Want, __ATOMIC_SEQ_CST);
                Bump(&D->Doorbell);
            }
        }
        break;
    default:
        break;
    }
    return 0;
}

/* slot 14: proprietary $PMTK8xx sentences meant for mnld's own socket */
int MnlCb_Proprietary(const char *Text, int Length)
{
    MNL_HOST *Host = CallbackHost();
    if (Host && Text && Length > 0) MnlEmitLog(Host, Text, (size_t)Length);
    return 0;
}

/* every other slot: offload, MCU, SUPL, debug file and energy hooks */
int MnlCb_Zero(void)
{
    return 0;
}

static void BuildCallbacks(MNL_DRIVER *D)
{
    for (int I = 0; I < 24; I++) D->Callbacks[I] = (uint64_t)(uintptr_t)MnlStubAddress(MNL_STUB_MnlCb_Zero);
    D->Callbacks[0] = (uint64_t)(uintptr_t)MnlStubAddress(MNL_STUB_MnlCb_Status);
    D->Callbacks[1] = (uint64_t)(uintptr_t)MnlStubAddress(MNL_STUB_MnlCb_Debug);
    D->Callbacks[2] = (uint64_t)(uintptr_t)MnlStubAddress(MNL_STUB_MnlCb_Nmea);
    D->Callbacks[6] = (uint64_t)(uintptr_t)MnlStubAddress(MNL_STUB_MnlCb_Agps);
    D->Callbacks[14] = (uint64_t)(uintptr_t)MnlStubAddress(MNL_STUB_MnlCb_Proprietary);
}

/* ------------------------------------------------------- configurations */

static void Put16(uint8_t *B, uint32_t Offset, uint16_t V) { *(uint16_t *)(B + Offset) = V; }
static void Put32(uint8_t *B, uint32_t Offset, uint32_t V) { *(uint32_t *)(B + Offset) = V; }

static void PutText(uint8_t *B, uint32_t Offset, uint32_t Size, const char *Text)
{
    MnlStrCopy((char *)B + Offset, Size, Text);
}

static void PutHex(char *Out, uint32_t Value)
{
    static const char Digits[] = "0123456789abcdef";
    Out[0] = '0', Out[1] = 'x';
    for (int I = 0; I < 4; I++) Out[2 + I] = Digits[(Value >> (12 - 4 * I)) & 0xf];
    Out[6] = 0;
}

static uint32_t Info32(MNL_HOST *Host, uint32_t Offset)
{
    return *(const uint32_t *)(Host->RadioInfo + Offset);
}

/* MTK_GPS_INIT_CFG and MTK_GPS_DRIVER_CFG as mnld's linux_gps_init fills
 * them with its built-in defaults, for an L1 channel on /dev/stpgps. */
static void FillConfigs(MNL_HOST *Host, MNL_DRIVER *D)
{
    uint8_t *I = D->InitCfg, *V = D->DrvCfg;
    MnlFill(I, 0, sizeof(D->InitCfg));
    MnlFill(V, 0, sizeof(D->DrvCfg));

    Put32(I, 0x00, 1);
    Put16(I, 0x10, 100);
    I[0x13] = 0xff;                 /* clock type: from the driver */
    Put16(I, 0x14, 2000);           /* clock drift, ppb */
    Put32(I, 0x18, 26000000);       /* clock frequency */
    Put32(I, 0x1c, 115200);
    Put32(I, 0x20, 1000);           /* > 999: libmnl leaves thread priorities alone */
    uint32_t Chip = *(const uint32_t *)(D->Capability + 0x14);
    uint32_t Version = *(const uint32_t *)(D->Capability + 0x18);
    Put32(I, 0x28, Version | 0x80000000u); /* mnld default GNSS mode word ORed in */
    Put32(I, 0x30, Chip);
    if (D->L5Fd >= 0) {
        Put32(I, 0x2c, Version);
        Put32(I, 0x34, Chip);
    }
    Put32(I, 0x38, 2);
    Put32(I, 0x4c, 1);
    Put32(I, 0x54, Info32(Host, 48)); /* LNA pin */
    I[0x5a] = 1;                      /* not META mode */
    I[0x68] = 0;                      /* AP mode, no offload */

    V[0x04] = 0;                      /* no debug files, ports or raw dumps */
    Put32(V, 0x10, (uint32_t)D->L1Fd);
    Put32(V, 0x14, (uint32_t)D->L5Fd);
    Put32(V, 0x1c, 0x1900000);        /* debug log size limits (unused: no debug files) */
    Put32(V, 0x20, 0x12c00000);
    Put32(V, 0x24, 0xfffff);          /* no debug socket */
    PutText(V, 0x28, 0x1e, "0.0");    /* HAL version before an Android HAL reports one */
    PutText(V, 0x46, 0x1e, "MTK_MNLD_14_1.00");
    Put32(V, 0x64, D->EmiAddress);    /* ADC capture window, as mnld derives it */
    Put32(V, 0x68, D->EmiAddress + 0x50000);
    V[0x6d] = 0;                      /* no hardware suspend through slot 15 */
    V[0x6e] = 0;
    Put32(V, 0xc8, 0);                /* user load: watchdogs never assert */
    Put32(V, 0xcc, 0xffffffffu);
    Put16(V, 0xd0, 0xd2);             /* extension header */
    Put16(V, 0xd2, 6);
    Put16(V, 0xd4, 0xaa55);
    Put16(V, 0xd6, 0x0102);
    PutText(V, 0xd8, 0x30, "/data/vendor/gps/mtkgps.dat");
    PutText(V, 0x108, 0x30, "/data/vendor/gps/mtkgps_ofl.dat");
    PutText(V, 0x138, 0x80, "/data/vendor/gps/gpsdebug");
    PutText(V, 0x1b8, 0x1e, "/dev/stpgps");
    PutText(V, 0x1d6, 0x1e, D->L5Fd >= 0 ? "/dev/stpgps2" : "none");
    PutText(V, 0x1f4, 0x1e, "UseCallback");
    PutText(V, 0x212, 0x1e, "/dev/ttygserial");
    PutText(V, 0x230, 0x1e, "/data/vendor/gps/");
    static const char *const Epo[10] = {"EPO.DAT", "EPOHAL.DAT", "QEPO.DAT", "QEPOHAL.DAT", "QEPO_BD.DAT",
                                        "QEPOTMP_BD.DAT", "MTKNAV.DAT", "MTKNAVHAL.DAT", "QEPO_GA.DAT",
                                        "QEPOTMP_GA.DAT"};
    for (int K = 0; K < 10; K++) {
        char Path[0x30];
        size_t L = MnlStrCopy(Path, sizeof(Path), "/data/vendor/gps/");
        MnlStrCopy(Path + L, sizeof(Path) - L, Epo[K]);
        PutText(V, 0x24e + 0x30 * (uint32_t)K, 0x30, Path);
    }
    PutText(V, 0x42e, 0x1e, "/vendor/etc/");
    PutText(V, 0x44c, 0x1e, "/data/vendor/gps/");
}

/* --------------------------------------------------------- guest calls */

static int Guest(MNL_HOST *Host, const void *Function, int64_t *Result, uint64_t A0, uint64_t A1)
{
    uint64_t R = 0;
    int Left = MnlInvokeGuest(Host->Driver->Control, Function, &R, A0, A1, 0, 0);
    if (Left != MNL_LEFT_RETURNED) return MNL_E_ENGINE;
    if (Result) *Result = (int32_t)R;
    return MNL_OK;
}

static int SetParam(MNL_HOST *Host, uint32_t Key, int32_t Value)
{
    int64_t R;
    int32_t *Arg = (int32_t *)Host->Driver->Scratch;
    *Arg = Value;
    if (Guest(Host, Host->Driver->FnSetParam, &R, Key, (uint64_t)(uintptr_t)Arg)) return MNL_E_ENGINE;
    return R == 0 ? MNL_OK : MNL_E_ENGINE;
}

/* mnld's delete-aiding mapping from Android GPS_DELETE_* bits to a
 * RESTART type. */
static int ApplyAiding(MNL_HOST *Host, uint32_t Flags)
{
    int32_t Type = 1;
    switch (Flags) {
    case 0:
    case 0x400:
        Type = 1;
        break;
    case 1:
        Type = 2;
        break;
    case 3:
        Type = 7;
        break;
    case 5:
    case 0x7d:
        Type = 3;
        break;
    case 8:
        Type = 8;
        break;
    case 0x3f:
    case 0xf7ff:
        Type = 6;
        break;
    case 0xffff:
        Type = 4;
        break;
    default: {
        int64_t R;
        if (Guest(Host, Host->Driver->FnDeleteNv, &R, Flags, 0)) return MNL_E_ENGINE;
        Type = 1;
        break;
    }
    }
    return SetParam(Host, 5, Type);
}

static uint32_t AndroidAidingBits(uint32_t Flags)
{
    if (Flags == MNL_AIDING_ALL) return 0xffff;
    return Flags & (MNL_AIDING_EPHEMERIS | MNL_AIDING_ALMANAC | MNL_AIDING_POSITION | MNL_AIDING_TIME);
}

static int InjectTimeNow(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    int64_t Now = (int64_t)(MnlOsMonotonicNs() / 1000000ull);
    int64_t Utc = D->TimeUtcMs + (Now - D->TimeRefMs);
    uint8_t *S = D->Scratch;
    MnlFill(S, 0, 0x18);
    *(int64_t *)S = Utc;
    *(int64_t *)(S + 8) = Now;
    *(int32_t *)(S + 0x10) = (int32_t)D->TimeUncMs;
    int64_t R;
    if (Guest(Host, D->FnInjectTime, &R, (uint64_t)(uintptr_t)S, 0)) return MNL_E_ENGINE;
    return R == 0 ? MNL_OK : MNL_E_ENGINE;
}

static int InjectLocationNow(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    uint64_t Now = MnlOsMonotonicNs();
    uint8_t *S = D->Scratch;
    MnlFill(S, 0, 0x20);
    *(double *)S = D->Lat;
    *(double *)(S + 8) = D->Lon;
    *(float *)(S + 0x10) = (float)D->Acc;
    *(uint32_t *)(S + 0x14) = (uint32_t)(Now / 1000000000ull);
    *(uint32_t *)(S + 0x18) = (uint32_t)(Now % 1000000000ull);
    S[0x1c] = 0;
    S[0x1d] = 1;
    int64_t R;
    if (Guest(Host, D->FnInjectLocation, &R, (uint64_t)(uintptr_t)S, 0)) return MNL_E_ENGINE;
    return R == 0 ? MNL_OK : MNL_E_ENGINE;
}

/* ------------------------------------------------------ start and stop */

static void CloseChannels(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    if (D->L1Fd >= 0) MnlFdClose(Host, D->L1Fd);
    if (D->L5Fd >= 0) MnlFdClose(Host, D->L5Fd);
    D->L1Fd = D->L5Fd = -1;
    if (D->L5Open) Host->Lower.Close(Host->Lower.Context, RADIO_FUNCTION_GPS_L5);
    if (D->L1Open) Host->Lower.Close(Host->Lower.Context, RADIO_FUNCTION_GPS);
    D->L1Open = D->L5Open = 0;
}

/* After an abort libmnl's state is not trusted: instead of uninit, every
 * engine thread leaves at its next import call and the host stays faulted
 * until it is destroyed. */
static void AbandonEngine(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    __atomic_store_n(&Host->Terminating, 1, __ATOMIC_RELEASE);
    MnlTimersShutdown(Host);
    for (;;) {
        uint32_t Alive = __atomic_load_n(&Host->ThreadsAlive, __ATOMIC_ACQUIRE);
        if (Alive <= 1 || MnlOsMonotonicNs() >= D->DeadlineNs) break; /* the control thread remains */
        MnlOsWaitWord(&Host->ThreadsAlive, Alive, 20);
    }
}

static void StopEngine(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    if (D->Running) {
        D->Running = 0;
        if (__atomic_load_n(&Host->Faulted, __ATOMIC_ACQUIRE)) AbandonEngine(Host);
        else if (Guest(Host, D->FnUninit, NULL, 0, 0)) HostLog(Host, "mnl host: uninit did not return");
    }
    CloseChannels(Host);
    D->Started = 0;
    __atomic_store_n(&Host->ResetState, 0, __ATOMIC_RELEASE);
}

static int ReadCapability(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    if (D->CapabilityRead) return MNL_OK;
    /* chip identity as mnld passes it: "0x%04x" chip and A-die ids, hardware
     * and firmware version 0 (match on ids only) */
    MnlFill(D->ChipIdy, 0, sizeof(D->ChipIdy));
    PutHex((char *)D->ChipIdy, Info32(Host, 20) & 0xffff);
    /* an empty A-die id matches the first entry with the chip id */
    if (Info32(Host, 24) & 0xffff) PutHex((char *)D->ChipIdy + 0x5c, Info32(Host, 24) & 0xffff);
    MnlFill(D->Capability, 0, sizeof(D->Capability));
    uint64_t *Arg = (uint64_t *)D->Scratch;
    Arg[0] = (uint64_t)(uintptr_t)D->ChipIdy;
    Arg[1] = (uint64_t)(uintptr_t)D->Capability;
    if (Guest(Host, D->FnCapability, NULL, (uint64_t)(uintptr_t)Arg, CAPABILITY_SIZE)) return MNL_E_ENGINE;
    if (*(const uint32_t *)(D->Capability + 0x14) == 0) {
        HostLog(Host, "mnl host: chip not in libmnl's capability table");
        return MNL_E_ENGINE;
    }
    D->CapabilityRead = 1;
    return MNL_OK;
}

static int WaitBoot(MNL_HOST *Host, uint64_t DeadlineNs)
{
    MNL_DRIVER *D = Host->Driver;
    for (;;) {
        uint32_t Seen = __atomic_load_n(&D->Events, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&D->Started, __ATOMIC_ACQUIRE)) return MNL_OK;
        if (__atomic_load_n(&D->BootFailed, __ATOMIC_ACQUIRE)) return MNL_E_ENGINE;
        if (__atomic_load_n(&Host->Faulted, __ATOMIC_ACQUIRE)) return MNL_E_ENGINE;
        if (__atomic_load_n(&Host->ResetState, __ATOMIC_ACQUIRE)) return MNL_E_RESET;
        if (__atomic_load_n(&D->Quit, __ATOMIC_ACQUIRE)) return MNL_E_TIMEOUT;
        uint64_t Now = MnlOsMonotonicNs();
        if (Now >= DeadlineNs) return MNL_E_TIMEOUT;
        uint64_t Left = (DeadlineNs - Now + 999999) / 1000000;
        MnlOsWaitWord(&D->Events, Seen, Left > 50 ? 50 : (uint32_t)Left);
    }
}

static int DoStart(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    int Status;
    if (Host->Faulted || Host->Terminating) return MNL_E_ENGINE;
    if (D->Running) return MNL_E_INVALID;
    MnlFill(Host->RadioInfo, 0, sizeof(Host->RadioInfo));
    *(uint32_t *)Host->RadioInfo = RADIO_INFO_SIZE;
    Status = Host->Lower.Query(Host->Lower.Context, Host->RadioInfo, RADIO_INFO_SIZE);
    if (Status) return Status == MNL_E_RESET ? MNL_E_RESET : MNL_E_LOWER;
    if (Info32(Host, 8) != RADIO_STATE_READY) return MNL_E_RESET;
    uint32_t MaxWrite = Info32(Host, 52);
    Host->MaxWrite = MaxWrite == 0 ? 1996 : MaxWrite > MNL_DSP_READ_MAX ? MNL_DSP_READ_MAX : MaxWrite;
    if ((Status = ReadCapability(Host))) return Status;
    if (Host->Lower.EmiInit && !D->EmiAddress) {
        uint32_t Address = 0;
        if (Host->Lower.EmiInit(Host->Lower.Context, &Address) == MNL_OK) D->EmiAddress = Address;
    }

    /* L5 only when the caller enables it, libmnl's capability entry for this
     * chip has it (mnld's rule) and the supplier offers function 6 */
    int WantL5 = (Host->Config.Flags & MNL_HOST_ENABLE_L5) && D->Capability[0xe] &&
                 (Info32(Host, 12) & (1u << RADIO_FUNCTION_GPS_L5));
    __atomic_store_n(&Host->ResetState, 0, __ATOMIC_RELEASE);
    D->ResetSignalled = 0;
    Status = Host->Lower.Open(Host->Lower.Context, RADIO_FUNCTION_GPS);
    if (Status) return Status == MNL_E_RESET ? MNL_E_RESET : MNL_E_LOWER;
    D->L1Open = 1;
    if (WantL5) {
        if (Host->Lower.Open(Host->Lower.Context, RADIO_FUNCTION_GPS_L5) == MNL_OK) D->L5Open = 1;
        else HostLog(Host, "mnl host: L5 channel unavailable, running L1 only");
    }
    D->L1Fd = MnlFdCreateDsp(Host, RADIO_FUNCTION_GPS, 0);
    D->L5Fd = D->L5Open ? MnlFdCreateDsp(Host, RADIO_FUNCTION_GPS_L5, 1) : -1;
    if (D->L1Fd < 0 || (D->L5Open && D->L5Fd < 0)) {
        CloseChannels(Host);
        return MNL_E_MEMORY;
    }
    FillConfigs(Host, D);
    D->Started = 0;
    D->BootFailed = 0;

    /* libmnl starts in offload mode (MCU-side engine); mnld selects AP mode
     * before run1, which is what makes run2 create the AP engine thread */
    int64_t R;
    if (Guest(Host, D->FnRegister, &R, (uint64_t)(uintptr_t)D->Callbacks, 0) || R < 0 ||
        Guest(Host, D->FnSetOflMode, NULL, 0, 0) || Guest(Host, D->FnRun1, &R, (uint64_t)(uintptr_t)D->InitCfg, (uint64_t)(uintptr_t)D->DrvCfg) ||
        R != MNL_RESULT_OK) {
        CloseChannels(Host);
        return MNL_E_ENGINE;
    }
    if (Guest(Host, D->FnRun2, &R, 0, 0)) {
        CloseChannels(Host);
        return MNL_E_ENGINE;
    }
    D->Running = 1; /* threads may exist even when run2 failed halfway */
    if (R != MNL_RESULT_OK) {
        StopEngine(Host);
        return MNL_E_ENGINE;
    }

    /* leave a quarter of the bound to tear down a failed boot */
    uint64_t Now = MnlOsMonotonicNs();
    uint64_t Reserve = (D->DeadlineNs > Now ? D->DeadlineNs - Now : 0) / 4;
    Status = WaitBoot(Host, D->DeadlineNs - Reserve);
    if (Status == MNL_OK) {
        MnlEmitEvent(Host, MNL_EVENT_DSP_BOOTED, 1);
        if (D->L5Open) MnlEmitEvent(Host, MNL_EVENT_DSP_BOOTED, 2);
        MnlEmitEvent(Host, MNL_EVENT_RUNNING, 0);
        static const int32_t Restart[4] = {0, 2, 3, 4}; /* hot keeps NV data; warm, cold, full */
        if (D->PendingAiding) {
            ApplyAiding(Host, D->PendingAiding);
            D->PendingAiding = 0;
        } else if (D->StartType != MNL_START_HOT && D->StartType <= MNL_START_FULL) {
            SetParam(Host, 5, Restart[D->StartType]);
        }
        return MNL_OK;
    }
    if (Status == MNL_E_ENGINE && D->BootFailed) MnlEmitEvent(Host, MNL_EVENT_DSP_BOOT_FAILED, 1);
    else if (Status == MNL_E_TIMEOUT) MnlEmitEvent(Host, MNL_EVENT_DSP_BOOT_FAILED, 0);
    StopEngine(Host);
    MnlEmitEvent(Host, MNL_EVENT_STOPPED, 0);
    return Status;
}

static int DoStop(MNL_HOST *Host)
{
    MNL_DRIVER *D = Host->Driver;
    int Was = D->Running || D->L1Open;
    StopEngine(Host);
    if (Was) MnlEmitEvent(Host, MNL_EVENT_STOPPED, 0);
    return MNL_OK;
}

static int Execute(MNL_HOST *Host, uint32_t Op)
{
    MNL_DRIVER *D = Host->Driver;
    switch (Op) {
    case OP_START:
        return DoStart(Host);
    case OP_STOP:
        return DoStop(Host);
    case OP_TIME:
        D->HaveTime = 1;
        if (!D->Running || !D->Started) return MNL_OK; /* kept for libmnl's next request */
        return InjectTimeNow(Host);
    case OP_LOCATION:
        D->HaveLocation = 1;
        if (!D->Running || !D->Started) return MNL_OK;
        return InjectLocationNow(Host);
    case OP_DELETE:
        if (!D->Running || !D->Started) {
            D->PendingAiding = D->AidingFlags ? D->AidingFlags : 0;
            return MNL_OK;
        }
        return ApplyAiding(Host, D->AidingFlags);
    default:
        return MNL_E_INVALID;
    }
}

static void ControlMain(MNL_THREAD *T)
{
    MNL_HOST *Host = T->Host;
    MNL_DRIVER *D = Host->Driver;
    for (;;) {
        uint32_t Ring = __atomic_load_n(&D->Doorbell, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&D->Busy, __ATOMIC_ACQUIRE) && D->Completed != D->Sequence) {
            int Result = Execute(Host, D->Op);
            D->Result = Result;
            if (Result < 0) Host->LastError = Result;
            __atomic_store_n(&D->Busy, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&D->Completed, D->Sequence, __ATOMIC_RELEASE);
            MnlOsWakeWord(&D->Completed, 1);
            continue;
        }
        uint32_t Async = __atomic_exchange_n(&D->Async, 0, __ATOMIC_ACQ_REL);
        if (Async && D->Running && !Host->Faulted && !Host->Terminating) {
            if ((Async & ASYNC_TIME) && D->HaveTime) InjectTimeNow(Host);
            if ((Async & ASYNC_LOCATION) && D->HaveLocation) InjectLocationNow(Host);
            continue;
        }
        if (__atomic_load_n(&D->Quit, __ATOMIC_ACQUIRE)) break;
        MnlOsWaitWord(&D->Doorbell, Ring, MNL_WAIT_SLICE_MS);
    }
}

/* Posts a request and waits for it until DeadlineNs. */
static int Submit(MNL_HOST *Host, uint32_t Op, uint64_t DeadlineNs)
{
    MNL_DRIVER *D = Host->Driver;
    /* an earlier request that outlived its caller's bound may still run */
    while (__atomic_load_n(&D->Busy, __ATOMIC_ACQUIRE)) {
        uint64_t Now = MnlOsMonotonicNs();
        if (Now >= DeadlineNs) return MNL_E_TIMEOUT;
        uint64_t Left = (DeadlineNs - Now + 999999) / 1000000;
        MnlOsWaitWord(&D->Completed, D->Completed, Left > 50 ? 50 : (uint32_t)Left);
    }
    D->Op = Op;
    D->DeadlineNs = DeadlineNs;
    uint32_t Sequence = ++D->Sequence;
    __atomic_store_n(&D->Busy, 1, __ATOMIC_RELEASE);
    Bump(&D->Doorbell);
    for (;;) {
        uint32_t Done = __atomic_load_n(&D->Completed, __ATOMIC_ACQUIRE);
        if (Done == Sequence) return D->Result;
        uint64_t Now = MnlOsMonotonicNs();
        if (Now >= DeadlineNs) return MNL_E_TIMEOUT;
        uint64_t Left = (DeadlineNs - Now + 999999) / 1000000;
        MnlOsWaitWord(&D->Completed, Done, Left > 50 ? 50 : (uint32_t)Left);
    }
}

static uint64_t Deadline(uint32_t Ms)
{
    return MnlOsMonotonicNs() + (uint64_t)Ms * 1000000ull;
}

/* ------------------------------------------------------------------ API */

static char *CopyText(const char *Text)
{
    size_t N = MnlStrLen(Text);
    char *C = MnlOsAlloc(N + 1);
    if (C) MnlCopy(C, Text, N + 1);
    return C;
}

static void FreeHost(MNL_HOST *Host)
{
    MnlOsFree(Host->DataDirectory);
    MnlOsFree(Host->ConfigDirectory);
    MnlOsFree(Host->Driver);
    Host->Magic = 0;
    MnlOsRelease(Host, sizeof(*Host));
}

static int ValidHost(const MNL_HOST *Host)
{
    return Host && Host->Magic == HOST_MAGIC;
}

static uint64_t RandomCanary(MNL_HOST *Host)
{
    /* bionic keeps a zero low byte so that string overruns stop at it */
    uint64_t X = MnlOsMonotonicNs() ^ (uint64_t)MnlOsRealtimeNs() ^ (uint64_t)(uintptr_t)Host ^ 0x9e3779b97f4a7c15ull;
    X ^= X >> 33;
    X *= 0xff51afd7ed558ccdull;
    X ^= X >> 33;
    return X & ~0xffull;
}

int MnlHostCreate(const void *Image, size_t ImageSize, const MNL_HOST_CONFIG *Config, const MNL_HOST_LOWER *Lower,
                  const MNL_HOST_OUTPUT *Output, MNL_HOST **Out)
{
    static const char Hex[] = "0123456789abcdef";
    uint8_t Digest[32];
    if (!Out) return MNL_E_INVALID;
    *Out = NULL;
    if (!Image || !Config || !Lower || !Output || Config->Size != sizeof(MNL_HOST_CONFIG) || !Config->DataDirectory ||
        !Config->ConfigDirectory || !Config->DataDirectory[0] || !Config->ConfigDirectory[0] || !Lower->Query ||
        !Lower->Open || !Lower->Close || !Lower->Write || !Lower->Read || Config->StartTimeoutMs == 0 ||
        Config->StopTimeoutMs == 0 || (Config->Flags & ~MNL_HOST_ENABLE_L5)) {
        return MNL_E_INVALID;
    }
    MnlSha256(Image, ImageSize, Digest);
    for (int I = 0; I < 32; I++) {
        if (Hex[Digest[I] >> 4] != MNL_HOST_LIBMNL_SHA256[2 * I] || Hex[Digest[I] & 15] != MNL_HOST_LIBMNL_SHA256[2 * I + 1]) {
            return MNL_E_IMAGE;
        }
    }
    if (MnlOsCheckThreadRegister() != MNL_OK) return MNL_E_EXEC;

    /* page-aligned and zeroed: holds thread blocks the guest reads */
    MNL_HOST *Host = MnlOsReserve(sizeof(MNL_HOST));
    if (!Host) return MNL_E_MEMORY;
    Host->Driver = MnlOsAlloc(sizeof(MNL_DRIVER));
    Host->DataDirectory = CopyText(Config->DataDirectory);
    Host->ConfigDirectory = CopyText(Config->ConfigDirectory);
    if (!Host->Driver || !Host->DataDirectory || !Host->ConfigDirectory) {
        FreeHost(Host);
        return MNL_E_MEMORY;
    }
    MnlFill(Host->Driver, 0, sizeof(MNL_DRIVER));
    MNL_DRIVER *D = Host->Driver;
    D->L1Fd = D->L5Fd = -1;
    Host->Magic = HOST_MAGIC;
    Host->Config = *Config;
    Host->Config.DataDirectory = Host->DataDirectory;
    Host->Config.ConfigDirectory = Host->ConfigDirectory;
    Host->Lower = *Lower;
    Host->Output = *Output;
    Host->Heap.Next = Host->Heap.Prev = &Host->Heap;
    Host->Canary = RandomCanary(Host);
    Host->MaxWrite = 1996;
    MnlRandSeed(Host, 1);

    int Status = MnlElfLoad(Image, ImageSize, MnlResolveImport, Host, &Host->Image);
    Host->LastError = Status;
    if (Status) {
        if (Status == MNL_E_SYMBOL) MnlEmitLog(Host, Host->Image.Missing, MnlStrLen(Host->Image.Missing));
        FreeHost(Host);
        return Status;
    }
    static const struct {
        const char *Name;
        size_t Offset;
    } Exports[] = {
        {"mtk_gps_sys_function_register", offsetof(MNL_DRIVER, FnRegister)},
        {"mtk_gps_set_ofl_mode", offsetof(MNL_DRIVER, FnSetOflMode)},
        {"mtk_gps_mnl_run1", offsetof(MNL_DRIVER, FnRun1)},
        {"mtk_gps_mnl_run2", offsetof(MNL_DRIVER, FnRun2)},
        {"mtk_gps_mnl_uninit", offsetof(MNL_DRIVER, FnUninit)},
        {"mtk_gps_set_param", offsetof(MNL_DRIVER, FnSetParam)},
        {"mtk_gps_inject_ntp_time", offsetof(MNL_DRIVER, FnInjectTime)},
        {"mtk_gps_inject_nlp_location", offsetof(MNL_DRIVER, FnInjectLocation)},
        {"mtk_gps_delete_nv_data", offsetof(MNL_DRIVER, FnDeleteNv)},
        {"mtk_gps_get_chipset_capability_v2", offsetof(MNL_DRIVER, FnCapability)},
    };
    for (size_t I = 0; I < sizeof(Exports) / sizeof(Exports[0]); I++) {
        void *F = MnlElfSymbol(&Host->Image, Exports[I].Name);
        if (!F) {
            MnlElfUnload(&Host->Image);
            FreeHost(Host);
            return MNL_E_IMAGE;
        }
        *(const void **)((uint8_t *)D + Exports[I].Offset) = F;
    }
    BuildCallbacks(D);
    MnlEmitEvent(Host, MNL_EVENT_LOADED, 0);

    D->Control = MnlThreadAllocate(Host, MNL_KIND_CONTROL);
    if (D->Control) {
        D->Control->Entry = (const void *)(uintptr_t)ControlMain;
        D->Control->Detached = 1;
    }
    if (!D->Control || MnlThreadLaunch(D->Control) != MNL_OK) {
        MnlElfUnload(&Host->Image);
        FreeHost(Host);
        return MNL_E_MEMORY;
    }
    *Out = Host;
    return MNL_OK;
}

int MnlHostStart(MNL_HOST *Host, uint32_t StartType)
{
    if (!ValidHost(Host) || StartType > MNL_START_FULL) return MNL_E_INVALID;
    if (Host->Faulted || Host->Terminating) return MNL_E_ENGINE;
    Host->Driver->StartType = StartType;
    return Submit(Host, OP_START, Deadline(Host->Config.StartTimeoutMs));
}

/* Normal stop gets three quarters of the bound; then every engine thread
 * is made to leave at its next import call. */
static int StopWithin(MNL_HOST *Host, uint64_t DeadlineNs)
{
    uint64_t Now = MnlOsMonotonicNs();
    uint64_t Span = DeadlineNs > Now ? DeadlineNs - Now : 0;
    int Status = Submit(Host, OP_STOP, Now + Span / 4 * 3);
    if (Status != MNL_E_TIMEOUT) return Status;
    __atomic_store_n(&Host->Terminating, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&Host->Faulted, 1, __ATOMIC_RELEASE);
    MnlTimersShutdown(Host);
    MNL_DRIVER *D = Host->Driver;
    while (__atomic_load_n(&D->Busy, __ATOMIC_ACQUIRE)) {
        uint64_t T = MnlOsMonotonicNs();
        if (T >= DeadlineNs) break;
        MnlOsWaitWord(&D->Completed, D->Completed, 20);
    }
    Host->LastError = MNL_E_TIMEOUT;
    return MNL_E_TIMEOUT;
}

int MnlHostStop(MNL_HOST *Host)
{
    if (!ValidHost(Host)) return MNL_E_INVALID;
    return StopWithin(Host, Deadline(Host->Config.StopTimeoutMs));
}

int MnlHostInjectTime(MNL_HOST *Host, int64_t UtcMilliseconds, int64_t ReferenceMonotonicMs, uint32_t UncertaintyMs)
{
    if (!ValidHost(Host) || UtcMilliseconds <= 0) return MNL_E_INVALID;
    if (Host->Faulted) return MNL_E_ENGINE;
    MNL_DRIVER *D = Host->Driver;
    if (__atomic_load_n(&D->Busy, __ATOMIC_ACQUIRE)) return MNL_E_TIMEOUT;
    D->TimeUtcMs = UtcMilliseconds;
    D->TimeRefMs = ReferenceMonotonicMs > 0 ? ReferenceMonotonicMs : (int64_t)(MnlOsMonotonicNs() / 1000000ull);
    D->TimeUncMs = UncertaintyMs;
    return Submit(Host, OP_TIME, Deadline(CALL_TIMEOUT_MS));
}

int MnlHostInjectLocation(MNL_HOST *Host, double LatitudeDeg, double LongitudeDeg, double AccuracyM)
{
    if (!ValidHost(Host) || !(LatitudeDeg >= -90.0 && LatitudeDeg <= 90.0) ||
        !(LongitudeDeg >= -180.0 && LongitudeDeg <= 180.0) || !(AccuracyM > 0.0 && AccuracyM < 1.0e7)) {
        return MNL_E_INVALID;
    }
    if (Host->Faulted) return MNL_E_ENGINE;
    MNL_DRIVER *D = Host->Driver;
    if (__atomic_load_n(&D->Busy, __ATOMIC_ACQUIRE)) return MNL_E_TIMEOUT;
    D->Lat = LatitudeDeg;
    D->Lon = LongitudeDeg;
    D->Acc = AccuracyM;
    return Submit(Host, OP_LOCATION, Deadline(CALL_TIMEOUT_MS));
}

int MnlHostDeleteAidingData(MNL_HOST *Host, uint32_t Flags)
{
    if (!ValidHost(Host) || !Flags) return MNL_E_INVALID;
    if (Host->Faulted) return MNL_E_ENGINE;
    MNL_DRIVER *D = Host->Driver;
    if (__atomic_load_n(&D->Busy, __ATOMIC_ACQUIRE)) return MNL_E_TIMEOUT;
    D->AidingFlags = AndroidAidingBits(Flags);
    return Submit(Host, OP_DELETE, Deadline(CALL_TIMEOUT_MS));
}

void MnlHostGetDiag(const MNL_HOST *Host, MNL_HOST_DIAG *Diag)
{
    if (!Diag || Diag->Size < sizeof(uint32_t)) return;
    uint32_t Size = Diag->Size < sizeof(*Diag) ? Diag->Size : (uint32_t)sizeof(*Diag);
    MNL_HOST_DIAG D;
    MnlFill(&D, 0, sizeof(D));
    D.Size = Size;
    if (ValidHost(Host)) {
        D.Stage = Host->Stage;
        D.LastError = Host->LastError;
        D.MissingImports = Host->Image.MissingImports;
        D.Threads = __atomic_load_n(&Host->ThreadsAlive, __ATOMIC_ACQUIRE);
        D.BootAttempts = Host->BootAttempts;
        for (int I = 0; I < 2; I++) {
            D.BytesWritten[I] = __atomic_load_n(&Host->BytesWritten[I], __ATOMIC_RELAXED);
            D.BytesRead[I] = __atomic_load_n(&Host->BytesRead[I], __ATOMIC_RELAXED);
        }
        D.NmeaSentences = __atomic_load_n(&Host->NmeaSentences, __ATOMIC_RELAXED);
        MnlStrCopy(D.LastAbort, sizeof(D.LastAbort), Host->LastAbort);
    }
    MnlCopy(Diag, &D, Size);
}

int MnlHostDestroy(MNL_HOST *Host)
{
    if (!ValidHost(Host)) return MNL_E_INVALID;
    uint64_t End = Deadline(Host->Config.StopTimeoutMs);
    MNL_DRIVER *D = Host->Driver;
    uint64_t Now = MnlOsMonotonicNs();
    StopWithin(Host, Now + (End - Now) / 2);
    __atomic_store_n(&Host->Terminating, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&D->Quit, 1, __ATOMIC_RELEASE);
    Bump(&D->Doorbell);
    MnlTimersShutdown(Host);
    if (MnlThreadsWait(Host, End) != MNL_OK) {
        /* threads still run guest code: the mapping and this block stay */
        Host->LastError = MNL_E_POISONED;
        return MNL_E_POISONED;
    }
    MnlThreadsRelease(Host);
    MnlIoRelease(Host);
    MnlHeapRelease(Host);
    MnlElfUnload(&Host->Image);
    FreeHost(Host);
    return MNL_OK;
}
