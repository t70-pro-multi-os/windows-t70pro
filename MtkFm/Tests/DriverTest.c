// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The production callbacks of Driver.c against modelled WDF, registry, files
 * and clock. Behind the local I/O target sits a model of the CONN radio
 * supplier with the MtkConnRadioIo.h rules (session and generation checks,
 * CLOSE that ignores Generation, stale CLOSE, MaxWrite, DATA_OVERRUN, the
 * Functions bit, resets), and behind that the receiver model of FmMock.c.
 * TestMain also runs the protocol core tests of FmCoreTest.c.
 */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <wdf.h>
ULONGLONG TestClock(void);
VOID TestSleep(DWORD Ms);
DWORD TestModuleName(HMODULE Module, LPWSTR Name, DWORD Size);
HANDLE TestCreateFile(LPCWSTR Name, DWORD Access, DWORD Share, LPSECURITY_ATTRIBUTES Security, DWORD Disposition,
                      DWORD Flags, HANDLE Template);
BOOL TestFileSize(HANDLE File, PLARGE_INTEGER Size);
BOOL TestReadFile(HANDLE File, LPVOID Buffer, DWORD Bytes, LPDWORD Read, LPOVERLAPPED Overlapped);
BOOL TestCloseHandle(HANDLE File);
LSTATUS TestFlush(HKEY Key);
#define GetTickCount64 TestClock
#define Sleep TestSleep
#define GetModuleFileNameW TestModuleName
#define CreateFileW TestCreateFile
#define GetFileSizeEx TestFileSize
#define ReadFile TestReadFile
#define CloseHandle TestCloseHandle
#define RegFlushKey TestFlush
/* The emulated harness is deliberately import-free. */
static VOID TestDebugString(LPCSTR Text) { (void)Text; }
#define OutputDebugStringA TestDebugString
#include "Driver.c"
#undef OutputDebugStringA
#include "FmMock.h"
#include "FmCoreTest.h"

static WDFFUNC Table[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = Table;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
__declspec(dllexport) unsigned MtkFmAssertionCount;
static unsigned Failure, Depth, CookieCalls;
#define CHECK(X) do { MtkFmAssertionCount++; if (!(X) && !Failure) Failure = __LINE__; } while (0)

#define T_DEV ((WDFDEVICE)(ULONG_PTR)0x1000)
#define T_TARGET ((WDFIOTARGET)(ULONG_PTR)0x2000)
#define T_GATE ((WDFWAITLOCK)(ULONG_PTR)0x3000)
#define T_WAITERS ((WDFQUEUE)(ULONG_PTR)0x4000)
#define T_CONTROL ((WDFQUEUE)(ULONG_PTR)0x5000)
#define T_TIMER ((WDFTIMER)(ULONG_PTR)0x6000)
#define T_FILE1 ((WDFFILEOBJECT)(ULONG_PTR)0x7000)
#define T_FILE2 ((WDFFILEOBJECT)(ULONG_PTR)0x7100)
#define T_KEY ((WDFKEY)(ULONG_PTR)0x8000)
#define T_KEYHANDLE ((HANDLE)(ULONG_PTR)0x8100)
#define T_FWFILE ((HANDLE)(ULONG_PTR)0x9000)
#define T_INSTANCE ((HINSTANCE)(ULONG_PTR)0xA000)

#pragma function(memcpy, memset)
void *memcpy(void *To, const void *From, size_t N) { volatile UCHAR *A = To; const volatile UCHAR *B = From; while (N--) *A++ = *B++; return To; }
void *memmove(void *To, const void *From, size_t N)
{
    volatile UCHAR *A = To; const volatile UCHAR *B = From;
    if (A <= B) while (N--) *A++ = *B++;
    else for (A += N, B += N; N--;) *--A = *--B;
    return To;
}
void *memset(void *To, int Value, size_t N)
{
    volatile UCHAR *A = To;
    /* The freestanding harness clears large receiver logs on every reopen. */
#ifdef __clang__
#pragma clang loop unroll_count(8)
#endif
    while (N--) *A++ = (UCHAR)Value;
    return To;
}
void __cdecl __security_init_cookie(void) { CookieCalls++; }

typedef struct {
    UCHAR Buffer[512];
    size_t In, Out;
    ULONG Complete;
    NTSTATUS Status;
    ULONG_PTR Bytes;
    WDFFILEOBJECT File;
    BOOLEAN Cancelled;
} REQUEST;

static FM_DEVICE Device;
static FM_MOCK Mock;
static REQUEST Requests[8], *Pending;
static ULONGLONG Clock;
static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static WDF_FILEOBJECT_CONFIG FileConfig;
static WDF_IO_QUEUE_CONFIG ControlConfig;
static WDF_IO_TARGET_OPEN_PARAMS OpenParams;
static ULONG AddStep, AddFailure, TargetOpens, TargetCloses, TimerStarts, WaitStops;
static BOOLEAN Armed, KeyFails, NoModule;
static NTSTATUS TargetOpenStatus;

/* ---- registry ------------------------------------------------------------------ */

static ULONG RegAttempt, RegStage, RegStatus, RegDetail, Flushes, FlushedAttempt, RegWrites;
static ULONG FlushLog[64], FlushCount;
static MTK_FM_DIAG RegDiag;

static BOOLEAN NameIs(PCUNICODE_STRING Name, const WCHAR *Text)
{
    USHORT I, N = Name->Length / sizeof(WCHAR);
    for (I = 0; I < N; I++) if (!Text[I] || Name->Buffer[I] != Text[I]) return FALSE;
    return Text[N] == 0;
}
static NTSTATUS MockOpenKey(PWDF_DRIVER_GLOBALS G, WDFDEVICE D, ULONG Type, ACCESS_MASK Access, PWDF_OBJECT_ATTRIBUTES A, WDFKEY *Key)
{
    (void)G;
    CHECK(D == T_DEV && Type == (PLUGPLAY_REGKEY_DEVICE | WDF_REGKEY_DEVICE_SUBKEY) && Access == (KEY_READ | KEY_SET_VALUE) && !A);
    if (KeyFails) return STATUS_ACCESS_DENIED;
    *Key = T_KEY;
    return STATUS_SUCCESS;
}
static NTSTATUS MockAssignULong(PWDF_DRIVER_GLOBALS G, WDFKEY Key, PCUNICODE_STRING Name, ULONG Value)
{
    (void)G; CHECK(Key == T_KEY);
    if (NameIs(Name, L"Attempt")) RegAttempt = Value;
    else if (NameIs(Name, L"Stage")) RegStage = Value;
    else if (NameIs(Name, L"Status")) RegStatus = Value;
    else if (NameIs(Name, L"Detail")) RegDetail = Value;
    else CHECK(0);
    return STATUS_SUCCESS;
}
static NTSTATUS MockAssignValue(PWDF_DRIVER_GLOBALS G, WDFKEY Key, PCUNICODE_STRING Name, ULONG Type, ULONG Length, PVOID Value)
{
    (void)G;
    CHECK(Key == T_KEY && NameIs(Name, L"Diag") && Type == REG_BINARY && Length == sizeof(RegDiag));
    memcpy(&RegDiag, Value, sizeof(RegDiag));
    RegWrites++;
    return STATUS_SUCCESS;
}
static HANDLE MockKeyHandle(PWDF_DRIVER_GLOBALS G, WDFKEY Key) { (void)G; CHECK(Key == T_KEY); return T_KEYHANDLE; }
LSTATUS TestFlush(HKEY Key)
{
    CHECK(Key == (HKEY)T_KEYHANDLE && RegDiag.Attempt == RegAttempt);
    Flushes++; FlushedAttempt = RegAttempt;
    if (FlushCount < 64 && (!FlushCount || FlushLog[FlushCount - 1] != RegAttempt)) FlushLog[FlushCount++] = RegAttempt;
    return ERROR_SUCCESS;
}
/* The flushed attempt markers include Want in this order. */
static BOOLEAN Flushed(const ULONG *Want, ULONG Count)
{
    ULONG I, J = 0;
    for (I = 0; I < FlushCount && J < Count; I++) if (FlushLog[I] == Want[J]) J++;
    return J == Count;
}

/* ---- clock and files ------------------------------------------------------------- */

ULONGLONG TestClock(void) { return Clock; }
VOID TestSleep(DWORD Ms) { CHECK(Ms <= 1000); Clock += Ms; }

static const WCHAR ModulePath[] = L"C:\\Windows\\System32\\DriverStore\\FileRepository\\mtkfm.inf_arm64_1\\MtkFm.dll";
/* up to and including the last backslash, before "MtkFm.dll" */
#define FOLDER_CHARS ((ULONG)(sizeof(ModulePath) / sizeof(WCHAR)) - 10U)
DWORD TestModuleName(HMODULE Module, LPWSTR Name, DWORD Size)
{
    DWORD I;
    CHECK(Module == (HMODULE)T_INSTANCE && Size == FM_FOLDER_MAX);
    if (NoModule) return 0;
    for (I = 0; ModulePath[I] && I + 1 < Size; I++) Name[I] = ModulePath[I];
    Name[I] = 0;
    return I;
}

static ULONG FwPresent = 1U << 1, FwOpens, FwCloses, FwOpen, FwVersion;
static BOOLEAN FwCoeff, FwOversize;
HANDLE TestCreateFile(LPCWSTR Name, DWORD Access, DWORD Share, LPSECURITY_ATTRIBUTES Security, DWORD Disposition,
                      DWORD Flags, HANDLE Template)
{
    static const char Patch[] = "_patch.bin", Coeff[] = "_coeff.bin";
    const char *Die = Mock.Adie == 0x6631 ? "mt6631_fm_v" : "mt6635_fm_v", *Tail;
    ULONG I;
    CHECK(Access == GENERIC_READ && Share == FILE_SHARE_READ && !Security && Disposition == OPEN_EXISTING &&
          Flags == FILE_ATTRIBUTE_NORMAL && !Template && !FwOpen);
    for (I = 0; I < FOLDER_CHARS; I++) CHECK(Name[I] == ModulePath[I]);
    Name += FOLDER_CHARS;
    for (I = 0; Die[I]; I++) CHECK(Name[I] == (WCHAR)Die[I]);
    FwVersion = (ULONG)(Name[I] - L'0');
    FwCoeff = Name[I + 2] == L'c';
    Tail = FwCoeff ? Coeff : Patch;
    for (Name += I + 1, I = 0; Tail[I]; I++) CHECK(Name[I] == (WCHAR)Tail[I]);
    CHECK(!Name[I]);
    if (!(FwPresent & (1U << FwVersion))) return INVALID_HANDLE_VALUE;
    FwOpens++; FwOpen = 1;
    return T_FWFILE;
}
BOOL TestFileSize(HANDLE File, PLARGE_INTEGER Size)
{
    CHECK(File == T_FWFILE && FwOpen);
    Size->QuadPart = FwOversize ? 30000 : (FwCoeff ? Mock.CoeffLength : Mock.PatchLength);
    return TRUE;
}
BOOL TestReadFile(HANDLE File, LPVOID Buffer, DWORD Bytes, LPDWORD Read, LPOVERLAPPED Overlapped)
{
    ULONG I;
    CHECK(File == T_FWFILE && FwOpen && !Overlapped && Bytes == (FwCoeff ? Mock.CoeffLength : Mock.PatchLength));
    for (I = 0; I < Bytes; I++) ((UCHAR *)Buffer)[I] = FmMockFirmwareByte(FwCoeff, FwVersion, I);
    *Read = Bytes;
    return TRUE;
}
BOOL TestCloseHandle(HANDLE File) { CHECK(File == T_FWFILE && FwOpen); FwOpen = 0; FwCloses++; return TRUE; }

/* ---- supplier ---------------------------------------------------------------------- */

typedef struct {
    ULONG State, Functions, AdieId, ChipId, MaxWrite, Resetting;
    ULONGLONG Generation;
    ULONG NextSession, Session;
    BOOLEAN Open, Overrun;
    ULONG BusyWrites, ResetAtWrite, CancelAtWrite, AbortAtWrite, MsPerWrite, WritesSinceOpen;
    NTSTATUS OpenStatus, CloseStatus;
    ULONG BadOpen;
    ULONG Queries, Opens, Closes, StaleCloses, Writes, WriteCalls, Reads, LongestWrite, BadHandles;
} SUPPLIER;
static SUPPLIER Sup;

/* func_on starts the FM part from reset; the test's stations and knobs stay. */
static VOID ReceiverReset(VOID)
{
    static FM_MOCK_STATION Saved[FM_MOCK_STATIONS];
    uint32_t I, N = Mock.StationCount, Patch = Mock.PatchLength, Coeff = Mock.CoeffLength, Hw = Mock.ConnHwId;
    uint32_t Silent = Mock.SilentAfter;
    uint16_t Rom = Mock.RomVersion;
    uint8_t File = Mock.FileVersion, Hop = Mock.HopNeverReady;
    for (I = 0; I < N; I++) Saved[I] = Mock.Stations[I];
    FmMockInit(&Mock, (uint16_t)Sup.AdieId);
    for (I = 0; I < N; I++) Mock.Stations[I] = Saved[I];
    Mock.StationCount = N; Mock.PatchLength = Patch; Mock.CoeffLength = Coeff; Mock.ConnHwId = Hw;
    Mock.RomVersion = Rom; Mock.FileVersion = File; Mock.HopNeverReady = Hop; Mock.SilentAfter = Silent;
}

/* A WMT reset: the session generation is old and the receiver lost its state. */
static VOID SupplierReset(VOID)
{
    Sup.Generation++;
    ReceiverReset();
}

static ULONG TimeoutMs(PWDF_REQUEST_SEND_OPTIONS O) { return (ULONG)(-O->Timeout / 10000); }

static NTSTATUS Session(const MTK_RADIO_HANDLE *H, BOOLEAN Close)
{
    if (H->Function != MTK_RADIO_FUNCTION_FM || !Sup.Open || H->Session != Sup.Session) {
        if (Close && H->Session && H->Session < Sup.NextSession) Sup.StaleCloses++;
        Sup.BadHandles += !Close;
        return STATUS_INVALID_HANDLE;
    }
    if (!Close && H->Generation != Sup.Generation) return STATUS_CONNECTION_RESET;
    return STATUS_SUCCESS;
}

static NTSTATUS MockLower(PWDF_DRIVER_GLOBALS G, WDFIOTARGET Target, WDFREQUEST R, ULONG Code, PWDF_MEMORY_DESCRIPTOR In,
                          PWDF_MEMORY_DESCRIPTOR Out, PWDF_REQUEST_SEND_OPTIONS Options, PULONG_PTR Bytes)
{
    PVOID Input = In ? In->u.BufferType.Buffer : NULL, Output = Out ? Out->u.BufferType.Buffer : NULL;
    ULONG InBytes = In ? In->u.BufferType.Length : 0, OutBytes = Out ? Out->u.BufferType.Length : 0;
    NTSTATUS S;
    (void)G;
    CHECK(Target == T_TARGET && !R && Depth == 1 && Device.TargetOpen && Options &&
          Options->Flags == WDF_REQUEST_SEND_OPTION_TIMEOUT && Options->Timeout < 0);
    if (In) CHECK(In->Type == WdfMemoryDescriptorTypeBuffer);
    if (Out) CHECK(Out->Type == WdfMemoryDescriptorTypeBuffer);
    *Bytes = 0;
    switch (Code) {
    case IOCTL_MTK_RADIO_QUERY_INFO: {
        MTK_RADIO_INFO *I = Output;
        CHECK(!In && OutBytes == sizeof(*I) && TimeoutMs(Options) == FM_QUERY_MS);
        Sup.Queries++;
        memset(I, 0, sizeof(*I));
        I->Size = sizeof(*I); I->Version = MTK_RADIO_IO_VERSION;
        I->State = Sup.State;
        if (Sup.Resetting) { Sup.Resetting--; I->State = MTK_RADIO_STATE_RESETTING; }
        I->Functions = I->State == MTK_RADIO_STATE_READY ? Sup.Functions : 0;
        I->ChipId = Sup.ChipId; I->AdieId = Sup.AdieId; I->GpsLnaPin = 0xFFFFFFFFU;
        I->MaxWrite = Sup.MaxWrite; I->MaxRead = MTK_RADIO_MAX_READ; I->Generation = Sup.Generation;
        *Bytes = sizeof(*I);
        return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_OPEN: {
        MTK_RADIO_OPEN_PARAM *P = Input;
        MTK_RADIO_SESSION *O = Output;
        CHECK(InBytes == sizeof(*P) && OutBytes == sizeof(*O) && TimeoutMs(Options) &&
              TimeoutMs(Options) <= MTK_RADIO_OPEN_TIMEOUT_MS + FM_SLACK_MS);
        CHECK(P->Size == sizeof(*P) && P->Version == MTK_RADIO_IO_VERSION && P->Function == MTK_RADIO_FUNCTION_FM && !P->Reserved);
        CHECK(FlushedAttempt == (0x100U | FmDiagOpen));
        if (Sup.OpenStatus) return Sup.OpenStatus;
        if (Sup.State != MTK_RADIO_STATE_READY || !(Sup.Functions & (1U << MTK_RADIO_FUNCTION_FM))) return STATUS_DEVICE_NOT_READY;
        if (Sup.Open) return STATUS_SHARING_VIOLATION;
        Sup.Opens++; Sup.Open = TRUE; Sup.Overrun = FALSE; Sup.Session = ++Sup.NextSession; Sup.WritesSinceOpen = 0;
        ReceiverReset();
        memset(O, 0, sizeof(*O));
        O->Handle.Function = MTK_RADIO_FUNCTION_FM; O->Handle.Session = Sup.Session; O->Handle.Generation = Sup.Generation;
        O->MaxWrite = Sup.MaxWrite; O->MaxRead = MTK_RADIO_MAX_READ;
        if (Sup.BadOpen) O->MaxWrite = 0;
        *Bytes = sizeof(*O);
        return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_CLOSE:
        CHECK(InBytes == sizeof(MTK_RADIO_HANDLE) && !Out && TimeoutMs(Options) == MTK_RADIO_CLOSE_TIMEOUT_MS + FM_SLACK_MS);
        CHECK(FlushedAttempt == (0x100U | FmDiagClose));
        S = Session(Input, TRUE);
        if (!NT_SUCCESS(S)) return S;
        if (Sup.CloseStatus) { S = Sup.CloseStatus; Sup.CloseStatus = 0; return S; }
        Sup.Open = FALSE; Sup.Closes++;
        return STATUS_SUCCESS;
    case IOCTL_MTK_RADIO_WRITE: {
        MTK_RADIO_WRITE_HEADER *H = Input;
        CHECK(InBytes > sizeof(*H) && OutBytes == sizeof(ULONG) && TimeoutMs(Options) &&
              TimeoutMs(Options) <= MTK_RADIO_WRITE_TIMEOUT_MS + FM_SLACK_MS);
        if (Device.CommandBudget && Clock - Device.CommandStart < Device.CommandBudget) {
            ULONG Remaining = Device.CommandBudget - (ULONG)(Clock - Device.CommandStart);
            CHECK(TimeoutMs(Options) == (Remaining < MTK_RADIO_WRITE_TIMEOUT_MS + FM_SLACK_MS ?
                                        Remaining : MTK_RADIO_WRITE_TIMEOUT_MS + FM_SLACK_MS));
        } else CHECK(TimeoutMs(Options) == MTK_RADIO_WRITE_TIMEOUT_MS + FM_SLACK_MS);
        Sup.WriteCalls++;
        if (Sup.CancelAtWrite && Sup.WriteCalls >= Sup.CancelAtWrite && Device.Current) ((REQUEST *)Device.Current)->Cancelled = TRUE;
        if (Sup.AbortAtWrite && Sup.WriteCalls >= Sup.AbortAtWrite) Device.Abort = 1;
        if (Sup.ResetAtWrite && Sup.WriteCalls >= Sup.ResetAtWrite) { Sup.ResetAtWrite = 0; SupplierReset(); }
        S = Session(&H->Handle, FALSE);
        if (!NT_SUCCESS(S)) return S;
        CHECK(H->Length && H->Length <= Sup.MaxWrite && InBytes == sizeof(*H) + H->Length && !H->Reserved);
        if (Sup.BusyWrites) { Sup.BusyWrites--; return STATUS_DEVICE_BUSY; }
        if (!Sup.WritesSinceOpen++) CHECK(FlushedAttempt == (0x100U | FmDiagClock));
        if (H->Length > Sup.LongestWrite) Sup.LongestWrite = H->Length;
        Sup.Writes++;
        Clock += Sup.MsPerWrite;
        FmMockWrite(&Mock, (const uint8_t *)(H + 1), H->Length);
        *(ULONG *)Output = H->Length;
        *Bytes = sizeof(ULONG);
        return STATUS_SUCCESS;
    }
    case IOCTL_MTK_RADIO_READ: {
        ULONG Got;
        CHECK(InBytes == sizeof(MTK_RADIO_HANDLE) && OutBytes && OutBytes <= MTK_RADIO_MAX_READ &&
              TimeoutMs(Options) && TimeoutMs(Options) <= 6000);
        Sup.Reads++;
        S = Session(Input, FALSE);
        if (!NT_SUCCESS(S)) return S;
        if (Sup.Overrun) return STATUS_DATA_OVERRUN;
        Got = FmMockRead(&Mock, Output, OutBytes);
        if (!Got) { Clock += TimeoutMs(Options); return STATUS_IO_TIMEOUT; }
        *Bytes = Got;
        return STATUS_SUCCESS;
    }
    default:
        CHECK(0);
        return STATUS_NOT_SUPPORTED;
    }
}

/* ---- WDF ---------------------------------------------------------------------------- */

static BOOLEAN AddFails(void) { return ++AddStep == AddFailure; }
static PVOID MockContext(PWDF_DRIVER_GLOBALS G, WDFOBJECT O, PCWDF_OBJECT_CONTEXT_TYPE_INFO I) { (void)G; (void)I; CHECK(O == (WDFOBJECT)T_DEV); return &Device; }
static NTSTATUS MockLock(PWDF_DRIVER_GLOBALS G, WDFWAITLOCK L, PLONGLONG Timeout) { (void)G; CHECK(L == T_GATE && !Timeout && !Depth); Depth++; return STATUS_SUCCESS; }
static VOID MockUnlock(PWDF_DRIVER_GLOBALS G, WDFWAITLOCK L) { (void)G; CHECK(L == T_GATE && Depth == 1); Depth--; }
static WDFDEVICE MockQueueDevice(PWDF_DRIVER_GLOBALS G, WDFQUEUE Q) { (void)G; CHECK(Q == T_CONTROL); return T_DEV; }
static WDFOBJECT MockTimerParent(PWDF_DRIVER_GLOBALS G, WDFTIMER T) { (void)G; CHECK(T == T_TIMER); return (WDFOBJECT)T_DEV; }
static WDFDEVICE MockFileDevice(PWDF_DRIVER_GLOBALS G, WDFFILEOBJECT F) { (void)G; CHECK(F == T_FILE1 || F == T_FILE2); return T_DEV; }
static WDFFILEOBJECT MockRequestFile(PWDF_DRIVER_GLOBALS G, WDFREQUEST R) { (void)G; return ((REQUEST *)R)->File; }
static BOOLEAN MockCanceled(PWDF_DRIVER_GLOBALS G, WDFREQUEST R) { (void)G; CHECK(Depth == 1); return ((REQUEST *)R)->Cancelled; }
static NTSTATUS MockInput(PWDF_DRIVER_GLOBALS G, WDFREQUEST R, size_t Minimum, PVOID *P, size_t *Length)
{
    REQUEST *Q = (REQUEST *)R; (void)G;
    if (Q->In < Minimum) return STATUS_BUFFER_TOO_SMALL;
    *P = Q->Buffer; if (Length) *Length = Q->In;
    return STATUS_SUCCESS;
}
static NTSTATUS MockOutput(PWDF_DRIVER_GLOBALS G, WDFREQUEST R, size_t Minimum, PVOID *P, size_t *Length)
{
    REQUEST *Q = (REQUEST *)R; (void)G;
    if (Q->Out < Minimum) return STATUS_BUFFER_TOO_SMALL;
    *P = Q->Buffer; if (Length) *Length = Q->Out;
    return STATUS_SUCCESS;
}
static VOID MockCompleteInfo(PWDF_DRIVER_GLOBALS G, WDFREQUEST R, NTSTATUS S, ULONG_PTR Bytes)
{
    REQUEST *Q = (REQUEST *)R; (void)G;
    CHECK(Depth == 0 && !Q->Complete && Bytes <= Q->Out && (NT_SUCCESS(S) || !Bytes));
    Q->Complete++; Q->Status = S; Q->Bytes = Bytes;
}
static VOID MockComplete(PWDF_DRIVER_GLOBALS G, WDFREQUEST R, NTSTATUS S) { MockCompleteInfo(G, R, S, 0); }
static NTSTATUS MockForward(PWDF_DRIVER_GLOBALS G, WDFREQUEST R, WDFQUEUE Q)
{
    (void)G; CHECK(Depth == 1 && Q == T_WAITERS && !Pending);
    Pending = (REQUEST *)R;
    return STATUS_SUCCESS;
}
static NTSTATUS MockNext(PWDF_DRIVER_GLOBALS G, WDFQUEUE Q, WDFREQUEST *R)
{
    (void)G; CHECK(Depth == 1 && Q == T_WAITERS);
    if (!Pending) return STATUS_NO_MORE_ENTRIES;
    *R = (WDFREQUEST)Pending; Pending = NULL;
    return STATUS_SUCCESS;
}
static WDF_IO_QUEUE_STATE MockQueueState(PWDF_DRIVER_GLOBALS G, WDFQUEUE Q, PULONG Count, PULONG Owned)
{
    (void)G; CHECK(Q == T_WAITERS && Depth == 1);
    if (Count) *Count = Pending != NULL;
    if (Owned) *Owned = 0;
    return (WDF_IO_QUEUE_STATE)(WdfIoQueueAcceptRequests | WdfIoQueueDispatchRequests);
}
static BOOLEAN MockTimerStart(PWDF_DRIVER_GLOBALS G, WDFTIMER T, LONGLONG Due)
{
    (void)G; CHECK(T == T_TIMER && Due == WDF_REL_TIMEOUT_IN_MS(Device.Core.RdsOn ? 150U : 1000U) && Depth == 1);
    TimerStarts++; Armed = TRUE;
    return FALSE;
}
static BOOLEAN MockTimerStop(PWDF_DRIVER_GLOBALS G, WDFTIMER T, BOOLEAN Wait)
{
    (void)G; CHECK(T == T_TIMER && Wait && Depth == 0);
    WaitStops++; Armed = FALSE;
    return TRUE;
}
static NTSTATUS MockTargetCreate(PWDF_DRIVER_GLOBALS G, WDFDEVICE D, PWDF_OBJECT_ATTRIBUTES A, WDFIOTARGET *T)
{
    (void)G; CHECK(D == T_DEV && !A);
    if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
    *T = T_TARGET;
    return STATUS_SUCCESS;
}
static NTSTATUS MockTargetOpen(PWDF_DRIVER_GLOBALS G, WDFIOTARGET T, PWDF_IO_TARGET_OPEN_PARAMS P)
{
    (void)G; CHECK(T == T_TARGET && Depth == 1 && FlushedAttempt == (0x100U | FmDiagTarget));
    memcpy(&OpenParams, P, sizeof(OpenParams));
    TargetOpens++;
    return TargetOpenStatus;
}
static VOID MockTargetClose(PWDF_DRIVER_GLOBALS G, WDFIOTARGET T) { (void)G; CHECK(T == T_TARGET && Depth == 0); TargetCloses++; }
static VOID MockPnp(PWDF_DRIVER_GLOBALS G, PWDFDEVICE_INIT Init, PWDF_PNPPOWER_EVENT_CALLBACKS P) { (void)G; (void)Init; memcpy(&Pnp, P, sizeof(Pnp)); }
static VOID MockFileConfig(PWDF_DRIVER_GLOBALS G, PWDFDEVICE_INIT Init, PWDF_FILEOBJECT_CONFIG F, PWDF_OBJECT_ATTRIBUTES A)
{
    (void)G; (void)Init; CHECK(!A); memcpy(&FileConfig, F, sizeof(FileConfig));
}
static NTSTATUS MockDeviceCreate(PWDF_DRIVER_GLOBALS G, PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES A, WDFDEVICE *D)
{
    (void)G;
    CHECK(A->ExecutionLevel == WdfExecutionLevelPassive && A->SynchronizationScope == WdfSynchronizationScopeNone &&
          A->ContextTypeInfo && A->ContextTypeInfo->ContextSize == sizeof(FM_DEVICE));
    if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
    *Init = NULL; *D = T_DEV;
    return STATUS_SUCCESS;
}
static NTSTATUS MockLockCreate(PWDF_DRIVER_GLOBALS G, PWDF_OBJECT_ATTRIBUTES A, WDFWAITLOCK *L)
{
    (void)G; CHECK(A->ParentObject == (WDFOBJECT)T_DEV);
    if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
    *L = T_GATE;
    return STATUS_SUCCESS;
}
static NTSTATUS MockQueueCreate(PWDF_DRIVER_GLOBALS G, WDFDEVICE D, PWDF_IO_QUEUE_CONFIG Q, PWDF_OBJECT_ATTRIBUTES A, WDFQUEUE *O)
{
    (void)G; (void)A; CHECK(D == T_DEV && Q->PowerManaged == WdfFalse);
    if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
    if (Q->DispatchType == WdfIoQueueDispatchManual) { CHECK(O && !Q->DefaultQueue); *O = T_WAITERS; }
    else { CHECK(Q->DispatchType == WdfIoQueueDispatchSequential && Q->DefaultQueue && !O); memcpy(&ControlConfig, Q, sizeof(ControlConfig)); }
    return STATUS_SUCCESS;
}
static NTSTATUS MockTimerCreate(PWDF_DRIVER_GLOBALS G, PWDF_TIMER_CONFIG T, PWDF_OBJECT_ATTRIBUTES A, WDFTIMER *O)
{
    (void)G;
    CHECK(T->EvtTimerFunc == FmTick && !T->Period && !T->AutomaticSerialization && A->ParentObject == (WDFOBJECT)T_DEV &&
          A->ExecutionLevel == WdfExecutionLevelPassive);
    if (AddFails()) return STATUS_INSUFFICIENT_RESOURCES;
    *O = T_TIMER;
    return STATUS_SUCCESS;
}
static NTSTATUS MockInterface(PWDF_DRIVER_GLOBALS G, WDFDEVICE D, LPCGUID Guid, PCUNICODE_STRING Reference)
{
    (void)G;
    CHECK(D == T_DEV && Guid->Data1 == 0x392c1a3d && Guid->Data2 == 0xc401 && Guid->Data4[7] == 0xb1 && !Reference);
    return AddFails() ? STATUS_INSUFFICIENT_RESOURCES : STATUS_SUCCESS;
}
static NTSTATUS MockDriverCreate(PWDF_DRIVER_GLOBALS G, PDRIVER_OBJECT D, PCUNICODE_STRING Path, PWDF_OBJECT_ATTRIBUTES A,
                                 PWDF_DRIVER_CONFIG C, WDFDRIVER *Out)
{
    (void)G; (void)D; (void)Path; CHECK(!A && !Out && C->EvtDriverDeviceAdd == FmDeviceAdd);
    return STATUS_SUCCESS;
}

static VOID SetupTable(void)
{
#define SET(N, F) Table[N##TableIndex] = (WDFFUNC)F
    SET(WdfObjectGetTypedContextWorker, MockContext); SET(WdfWaitLockAcquire, MockLock); SET(WdfWaitLockRelease, MockUnlock);
    SET(WdfIoQueueGetDevice, MockQueueDevice); SET(WdfTimerGetParentObject, MockTimerParent);
    SET(WdfFileObjectGetDevice, MockFileDevice); SET(WdfRequestGetFileObject, MockRequestFile);
    SET(WdfRequestIsCanceled, MockCanceled); SET(WdfRequestRetrieveInputBuffer, MockInput);
    SET(WdfRequestRetrieveOutputBuffer, MockOutput); SET(WdfRequestComplete, MockComplete);
    SET(WdfRequestCompleteWithInformation, MockCompleteInfo); SET(WdfRequestForwardToIoQueue, MockForward);
    SET(WdfIoQueueRetrieveNextRequest, MockNext); SET(WdfIoQueueGetState, MockQueueState);
    SET(WdfTimerStart, MockTimerStart); SET(WdfTimerStop, MockTimerStop);
    SET(WdfIoTargetSendIoctlSynchronously, MockLower); SET(WdfIoTargetCreate, MockTargetCreate);
    SET(WdfIoTargetOpen, MockTargetOpen); SET(WdfIoTargetClose, MockTargetClose);
    SET(WdfDeviceInitSetPnpPowerEventCallbacks, MockPnp); SET(WdfDeviceInitSetFileObjectConfig, MockFileConfig);
    SET(WdfDeviceCreate, MockDeviceCreate); SET(WdfWaitLockCreate, MockLockCreate); SET(WdfIoQueueCreate, MockQueueCreate);
    SET(WdfTimerCreate, MockTimerCreate); SET(WdfDeviceCreateDeviceInterface, MockInterface);
    SET(WdfDriverCreate, MockDriverCreate); SET(WdfDeviceOpenRegistryKey, MockOpenKey);
    SET(WdfRegistryAssignULong, MockAssignULong); SET(WdfRegistryAssignValue, MockAssignValue);
    SET(WdfRegistryWdmGetHandle, MockKeyHandle);
#undef SET
}

/* ---- helpers ---------------------------------------------------------------------------- */

static VOID Blank(void)
{
    CHECK(!Depth);
    memset(&Device, 0, sizeof(Device)); memset(Requests, 0, sizeof(Requests)); Pending = NULL;
    memset(&Sup, 0, sizeof(Sup));
    Sup.State = MTK_RADIO_STATE_READY; Sup.Functions = 1U << MTK_RADIO_FUNCTION_FM; Sup.AdieId = 0x6635;
    Sup.ChipId = 0x6789; Sup.MaxWrite = MTK_RADIO_V1_MAX_WRITE; Sup.Generation = 5;
    FmMockInit(&Mock, 0x6635);
    Clock = 1000; AddStep = AddFailure = 0; Armed = KeyFails = NoModule = FALSE; TargetOpenStatus = STATUS_SUCCESS;
    RegAttempt = RegStage = RegStatus = RegDetail = Flushes = FlushedAttempt = RegWrites = FlushCount = 0;
    memset(&RegDiag, 0, sizeof(RegDiag));
    FwPresent = 1U << 1; FwOversize = FALSE; FwOpen = 0; FwOpens = FwCloses = 0;
    TargetOpens = TargetCloses = TimerStarts = WaitStops = 0;
}

/* An app opens the device; returns the create status. */
static NTSTATUS AppOpen(WDFFILEOBJECT File, unsigned Slot)
{
    REQUEST *R = &Requests[Slot];
    memset(R, 0, sizeof(*R)); R->File = File;
    FmFileCreate(T_DEV, (WDFREQUEST)R, File);
    CHECK(R->Complete == 1 && !Depth);
    return R->Status;
}

static VOID Start(void)
{
    Blank();
    CHECK(FmDllMain(T_INSTANCE, DLL_PROCESS_ATTACH, NULL) && CookieCalls);
    CHECK(DriverEntry(NULL, NULL) == STATUS_SUCCESS && FmFolderLength == FOLDER_CHARS);
    CHECK(FmDeviceAdd(NULL, (PWDFDEVICE_INIT)(ULONG_PTR)0x8800) == STATUS_SUCCESS);
    CHECK(FmPrepareHardware(T_DEV, NULL, NULL) == STATUS_SUCCESS && Device.TargetOpen);
    CHECK(FmD0Entry(T_DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && Device.Started);
    CHECK(AppOpen(T_FILE1, 7) == STATUS_SUCCESS && Device.Owner == T_FILE1);
}

static REQUEST *IssueFrom(WDFFILEOBJECT File, unsigned Slot, ULONG Code, const void *Input, size_t In, size_t Out)
{
    REQUEST *R = &Requests[Slot];
    CHECK(R != Pending);
    memset(R, 0, sizeof(*R)); memset(R->Buffer, 0xA5, sizeof(R->Buffer));
    CHECK(In <= sizeof(R->Buffer) && Out <= sizeof(R->Buffer));
    if (In) memcpy(R->Buffer, Input, In);
    R->In = In; R->Out = Out; R->File = File;
    Mock.LogLength = 0;
    FmIoctl(T_CONTROL, (WDFREQUEST)R, Out, In, Code);
    CHECK(!Depth);
    return R;
}
static REQUEST *Issue(unsigned Slot, ULONG Code, const void *Input, size_t In, size_t Out)
{
    return IssueFrom(T_FILE1, Slot, Code, Input, In, Out);
}

static MTK_FM_POWER_PARAM PowerParam(ULONG On, ULONG Flags, ULONG KHz)
{
    MTK_FM_POWER_PARAM P;
    memset(&P, 0, sizeof(P));
    P.Size = sizeof(P); P.On = On; P.BandMinKHz = 87500; P.BandMaxKHz = 108000; P.SpacingKHz = 100;
    P.FrequencyKHz = KHz; P.Flags = Flags;
    return P;
}
static NTSTATUS Power(ULONG On, ULONG Flags, ULONG KHz)
{
    MTK_FM_POWER_PARAM P = PowerParam(On, Flags, KHz);
    REQUEST *R = Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0);
    CHECK(R->Complete == 1 && !R->Bytes);
    return R->Status;
}
static NTSTATUS Tune(ULONG KHz)
{
    MTK_FM_TUNE_PARAM P = {sizeof(P), KHz};
    REQUEST *R = Issue(0, IOCTL_MTK_FM_TUNE, &P, sizeof(P), 0);
    CHECK(R->Complete == 1);
    return R->Status;
}
static MTK_FM_STATUS Status(void)
{
    MTK_FM_STATUS S;
    REQUEST *R = Issue(1, IOCTL_MTK_FM_GET_STATUS, NULL, 0, sizeof(S));
    CHECK(R->Complete == 1 && R->Status == STATUS_SUCCESS && R->Bytes == sizeof(S));
    memcpy(&S, R->Buffer, sizeof(S));
    CHECK(S.Size == sizeof(S));
    return S;
}
static REQUEST *Search(ULONG Code, ULONG Up, ULONG Wrap, ULONG Timeout)
{
    MTK_FM_SEEK_PARAM P = {sizeof(P), Up, Wrap, Timeout};
    REQUEST *R = Issue(2, Code, &P, sizeof(P), Code == IOCTL_MTK_FM_SEEK ? sizeof(MTK_FM_STATUS) : sizeof(MTK_FM_SCAN_RESULT));
    CHECK(R->Complete == 1);
    return R;
}
/* Fire the timer if the driver armed it. */
static BOOLEAN Tick(void)
{
    if (!Armed) return FALSE;
    Armed = FALSE;
    FmTick(T_TIMER);
    CHECK(!Depth);
    return TRUE;
}
static MTK_FM_EVENT TakeEvent(unsigned Slot)
{
    MTK_FM_EVENT E;
    REQUEST *R = Issue(Slot, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, sizeof(E));
    memset(&E, 0, sizeof(E));
    if (R->Complete) {
        CHECK(R->Status == STATUS_SUCCESS && R->Bytes == sizeof(E));
        memcpy(&E, R->Buffer, sizeof(E));
    }
    return E;
}
static VOID DrainEvents(void)
{
    ULONG I;
    for (I = 0; I < FM_EVENT_SLOTS && Device.EventCount; I++) (VOID)TakeEvent(3);
    CHECK(!Device.EventCount);
}

/* ---- tests -------------------------------------------------------------------------------- */

static VOID LifecycleTest(void)
{
    static const ULONG AddOrder[] = {0x100U | FmDiagAdd, 0x100U | FmDiagTarget};
    ULONG I;
    Start();
    CHECK(Pnp.EvtDevicePrepareHardware == FmPrepareHardware && Pnp.EvtDeviceReleaseHardware == FmReleaseHardware &&
          Pnp.EvtDeviceD0Entry == FmD0Entry && Pnp.EvtDeviceD0Exit == FmD0Exit);
    CHECK(FileConfig.EvtDeviceFileCreate == FmFileCreate && FileConfig.EvtFileCleanup == FmFileCleanup &&
          !FileConfig.EvtFileClose && ControlConfig.EvtIoDeviceControl == FmIoctl);
    /* opened by file, no name */
    CHECK(OpenParams.Type == WdfIoTargetOpenLocalTargetByFile && OpenParams.Size == sizeof(OpenParams) &&
          !OpenParams.FileName.Length && !OpenParams.FileName.Buffer);
    CHECK(Flushed(AddOrder, 2) && RegStage == FmDiagTarget && RegStatus == 0 && RegAttempt == (0x100U | FmDiagTarget));
    CHECK(RegDiag.Magic == MTK_FM_DIAG_MAGIC && RegDiag.Version == MTK_FM_DIAG_VERSION && RegDiag.Size == sizeof(RegDiag) &&
          (RegDiag.Flags & MTK_FM_DIAG_TARGET) && !RegDiag.FailedStage);
    /* the supplier is not touched until the app asks for something */
    CHECK(!Sup.Queries && !Sup.Opens && !Armed);
    /* one controlling handle; others are refused and cannot send requests */
    CHECK(AppOpen(T_FILE2, 6) == STATUS_SHARING_VIOLATION && Device.Owner == T_FILE1);
    CHECK(IssueFrom(T_FILE2, 0, IOCTL_MTK_FM_GET_INFO, NULL, 0, sizeof(MTK_FM_INFO))->Status == STATUS_INVALID_HANDLE);
    FmFileCleanup(T_FILE2);
    CHECK(Device.Owner == T_FILE1 && !WaitStops);
    CHECK(Issue(0, 0x12345678, NULL, 0, 0)->Status == STATUS_INVALID_DEVICE_REQUEST);
    /* every creation failure is returned and recorded */
    for (I = 1; I <= 7; I++) {
        Blank(); AddFailure = I;
        CHECK(FmDeviceAdd(NULL, (PWDFDEVICE_INIT)(ULONG_PTR)0x8800) == STATUS_INSUFFICIENT_RESOURCES);
        if (I > 1) CHECK(RegDiag.FailedStage == FmDiagAdd && RegDiag.FailedStatus == (uint32_t)STATUS_INSUFFICIENT_RESOURCES);
    }
    /* no registry key: the driver still works, without a record */
    Blank(); KeyFails = TRUE;
    CHECK(FmDeviceAdd(NULL, (PWDFDEVICE_INIT)(ULONG_PTR)0x8800) == STATUS_SUCCESS && !RegWrites && !Flushes);
    /* the target cannot be opened */
    Blank(); TargetOpenStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    CHECK(FmDeviceAdd(NULL, (PWDFDEVICE_INIT)(ULONG_PTR)0x8800) == STATUS_SUCCESS);
    CHECK(FmPrepareHardware(T_DEV, NULL, NULL) == STATUS_OBJECT_NAME_NOT_FOUND && !Device.TargetOpen &&
          RegDiag.FailedStage == FmDiagTarget);
    /* before D0 nobody can open the device */
    Blank();
    CHECK(FmDeviceAdd(NULL, (PWDFDEVICE_INIT)(ULONG_PTR)0x8800) == STATUS_SUCCESS);
    CHECK(AppOpen(T_FILE1, 6) == STATUS_DEVICE_NOT_READY && !Device.Owner);
}

static VOID PowerTest(void)
{
    static const ULONG UpOrder[] = {0x112, 0x113, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107};
    MTK_FM_POWER_PARAM P;
    MTK_FM_INFO Info;
    MTK_FM_STATUS St;
    REQUEST *R;
    ULONG Queries, I;
    Start();
    /* GET_INFO asks the supplier which A-die is there */
    R = Issue(0, IOCTL_MTK_FM_GET_INFO, NULL, 0, sizeof(Info));
    memcpy(&Info, R->Buffer, sizeof(Info));
    CHECK(R->Status == STATUS_SUCCESS && R->Bytes == sizeof(Info) && Sup.Queries == 1);
    CHECK(Info.Size == sizeof(Info) && Info.Version == MTK_FM_IO_VERSION && Info.ChipId == 0x6635 && Info.MaxVolume == 15 &&
          Info.BandMinKHz == 76000 && Info.BandMaxKHz == 108000 && !Info.Reserved);
    CHECK(Info.Capabilities == (MTK_FM_CAP_RDS | MTK_FM_CAP_STEREO | MTK_FM_CAP_SEEK | MTK_FM_CAP_SCAN |
                                MTK_FM_CAP_SPACING_50 | MTK_FM_CAP_AF));
    CHECK(Issue(0, IOCTL_MTK_FM_GET_INFO, NULL, 0, sizeof(Info) - 1)->Status == STATUS_BUFFER_TOO_SMALL);
    CHECK(Issue(0, IOCTL_MTK_FM_GET_INFO, &Info, 4, sizeof(Info))->Status == STATUS_INVALID_PARAMETER);
    /* requests that need a powered receiver */
    CHECK(Tune(91000) == STATUS_INVALID_DEVICE_STATE);
    CHECK(Search(IOCTL_MTK_FM_SEEK, 1, 0, 0)->Status == STATUS_INVALID_DEVICE_STATE);
    CHECK(Issue(0, IOCTL_MTK_FM_GET_RDS, NULL, 0, sizeof(MTK_FM_RDS))->Status == STATUS_INVALID_DEVICE_STATE);
    St = Status();
    CHECK(!St.Powered && !St.FrequencyKHz && !St.Generation);
    /* parameters are checked before anything is sent */
    Queries = Sup.Queries;
    P = PowerParam(1, 0, 91000); P.SpacingKHz = 150; CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(1, 0, 91000); P.BandMinKHz = 75000; CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(1, 0, 91050); CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(1, 0, 108100); CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(1, 0x8, 91000); CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(2, 0, 91000); CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(1, 0, 91000); P.Reserved = 1; CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(1, 0, 91000); P.Size--; CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_INVALID_PARAMETER);
    P = PowerParam(1, 0, 91000); CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P) - 1, 0)->Status == STATUS_INVALID_PARAMETER);
    CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), sizeof(MTK_FM_STATUS))->Status == STATUS_INVALID_PARAMETER);
    CHECK(Sup.Queries == Queries && !Sup.Opens);
    /* power up */
    FlushCount = 0;
    CHECK(Power(1, MTK_FM_POWER_RDS, 91000) == STATUS_SUCCESS);
    CHECK(Sup.Opens == 1 && Sup.Open && Device.SessionOpen && Device.Handle.Session == Sup.Session &&
          Device.Handle.Generation == 5 && Device.MaxWrite == MTK_RADIO_V1_MAX_WRITE);
    CHECK(Mock.Clocked && Mock.DigitalDone && Mock.Tuned == 9100 && !Mock.Errors && Sup.LongestWrite == 518);
    CHECK(Mock.Fm[0x7D] == 0x7FFF && !(Mock.Fm[0x9C] & 3) && (Mock.Fm[0x63] & 0x10) && Mock.Fm[0x80] == 6 && Mock.Fm[0x9B] == 0xF9AB);
    CHECK(!(Mock.Fm[0x61] & 0x1000) && !(Mock.Fm[0x75] & 8));
    CHECK(Device.Generation == 1 && Armed && Device.EventCount == 1 && Device.Events[0].Type == MTK_FM_EVENT_TUNED &&
          Device.Events[0].Sequence == 1);
    CHECK(Flushed(UpOrder, 9) && FwOpens == 2 && FwCloses == 2 && !FwOpen);
    CHECK(RegDiag.AdieId == 0x6635 && RegDiag.ChipId == 0x6789 && RegDiag.State == MTK_RADIO_STATE_READY &&
          RegDiag.Functions == 2 && RegDiag.RadioGeneration == 5 && RegDiag.MaxWrite == 1996);
    CHECK(RegDiag.PatchVersion == 1 && RegDiag.PatchBytes == 1028 && RegDiag.CoeffBytes == 1092 &&
          RegDiag.ReceiverId == 0x6635 && RegDiag.FrequencyKHz == 91000 && Device.Diag.PowerUps == 1 && RegDiag.Opens == 1);
    CHECK((RegDiag.Flags & (MTK_FM_DIAG_POWERED | MTK_FM_DIAG_RDS | MTK_FM_DIAG_SESSION | MTK_FM_DIAG_STARTED |
                            MTK_FM_DIAG_OWNER)) == (MTK_FM_DIAG_POWERED | MTK_FM_DIAG_RDS | MTK_FM_DIAG_SESSION |
                                                    MTK_FM_DIAG_STARTED | MTK_FM_DIAG_OWNER));
    CHECK(RegStage == FmDiagRds && RegStatus == 0 && !RegDiag.FailedStage);
    for (I = 0; I < 11; I++) CHECK(RegDiag.Clock[I] == Device.Core.Clock[I]);
    St = Status();
    CHECK(St.Powered == 1 && St.FrequencyKHz == 91000 && St.Volume == 15 && !St.Muted && St.Generation == 1);
    /* POWER while on restarts the receiver; 200 kHz raster, mono, 75 us */
    P = PowerParam(1, MTK_FM_POWER_MONO | MTK_FM_POWER_DEEMPHASIS_75, 88100);
    P.BandMinKHz = 87900; P.BandMaxKHz = 107900; P.SpacingKHz = 200;
    CHECK(Issue(0, IOCTL_MTK_FM_POWER, &P, sizeof(P), 0)->Status == STATUS_SUCCESS);
    CHECK(Sup.Closes == 1 && Sup.Opens == 2 && Device.Handle.Session == 2 && Mock.Tuned == 8810 && Device.Generation == 2);
    CHECK(Mock.Fm[0x61] & 0x1000);
    CHECK(Mock.Fm[0x75] & 8);
    CHECK(!Device.Core.RdsOn);   /* fm[63] bit 4 is also set by every ramp-down */
    CHECK(!Sup.StaleCloses);
    CHECK(Tune(88200) == STATUS_INVALID_PARAMETER && Tune(88300) == STATUS_SUCCESS && Mock.Tuned == 8830);
    /* MT6631 receiver behind the same supplier */
    Sup.AdieId = 0x6631;
    CHECK(Power(1, 0, 101700) == STATUS_SUCCESS && Mock.Adie == 0x6631 && Mock.Tuned == 10170 && !Mock.Errors &&
          Device.Core.TopId == 0x66310000);
    /* off */
    Armed = FALSE;
    CHECK(Power(0, 0, 0) == STATUS_SUCCESS && !Sup.Open && !Device.SessionOpen && !Device.Core.Powered && !Mock.Clocked);
    CHECK(RegDiag.PowerDowns == 3 && !(RegDiag.Flags & MTK_FM_DIAG_POWERED) && !Armed && !Tick());
    St = Status();
    CHECK(!St.Powered && St.Generation == 3);
    CHECK(Power(0, 0, 0) == STATUS_SUCCESS && Sup.Closes == 3 && !Sup.StaleCloses && !Sup.BadHandles);
}

static VOID ControlTest(void)
{
    MTK_FM_AUDIO_PARAM A;
    MTK_FM_STATUS St;
    MTK_FM_TUNE_PARAM T = {sizeof(T), 101700};
    Start();
    FmMockAddStation(&Mock, 9010, -200, 1);
    FmMockAddStation(&Mock, 10170, -150, 0);
    CHECK(Power(1, 0, 87500) == STATUS_SUCCESS);
    DrainEvents();
    CHECK(Tune(101700) == STATUS_SUCCESS && Mock.Tuned == 10170 && Device.EventCount == 1);
    CHECK(Tune(101750) == STATUS_INVALID_PARAMETER && Tune(87400) == STATUS_INVALID_PARAMETER &&
          Tune(108100) == STATUS_INVALID_PARAMETER && Mock.Tuned == 10170);
    CHECK(Issue(0, IOCTL_MTK_FM_TUNE, &T, sizeof(T), sizeof(MTK_FM_STATUS))->Status == STATUS_INVALID_PARAMETER);
    T.Size = 4;
    CHECK(Issue(0, IOCTL_MTK_FM_TUNE, &T, sizeof(T), 0)->Status == STATUS_INVALID_PARAMETER);
    St = Status();
    CHECK(St.FrequencyKHz == 101700 && St.RssiDbm == -57 && !St.Stereo && St.Powered);
    A.Size = sizeof(A); A.Mute = 1; A.Volume = 3; A.Mono = 1;
    CHECK(Issue(0, IOCTL_MTK_FM_SET_AUDIO, &A, sizeof(A), 0)->Status == STATUS_SUCCESS);
    CHECK((Mock.Fm[0x9C] & 3) == 3 && Mock.Fm[0x7D] == 0x0814 && (Mock.Fm[0x75] & 8));
    St = Status();
    CHECK(St.Muted && St.Volume == 3);
    A.Volume = 16;
    CHECK(Issue(0, IOCTL_MTK_FM_SET_AUDIO, &A, sizeof(A), 0)->Status == STATUS_INVALID_PARAMETER && Mock.Fm[0x7D] == 0x0814);
    A.Volume = 3; A.Mute = 2;
    CHECK(Issue(0, IOCTL_MTK_FM_SET_AUDIO, &A, sizeof(A), 0)->Status == STATUS_INVALID_PARAMETER);
    CHECK(Issue(0, IOCTL_MTK_FM_SET_AUDIO, &A, sizeof(A), 4)->Status == STATUS_INVALID_PARAMETER);
    A.Mute = 0; A.Volume = 15; A.Mono = 0;
    CHECK(Issue(0, IOCTL_MTK_FM_SET_AUDIO, &A, sizeof(A), 0)->Status == STATUS_SUCCESS && !(Mock.Fm[0x9C] & 3) &&
          Mock.Fm[0x7D] == 0x7FFF && !(Mock.Fm[0x75] & 8));
    CHECK(Tune(90100) == STATUS_SUCCESS);
    St = Status();
    CHECK(St.FrequencyKHz == 90100 && St.RssiDbm == -75 && St.Stereo == 1 && !St.Muted && St.Volume == 15);
    /* stereo is not reported while the output is mono */
    A.Mono = 1;
    CHECK(Issue(0, IOCTL_MTK_FM_SET_AUDIO, &A, sizeof(A), 0)->Status == STATUS_SUCCESS);
    St = Status();
    CHECK(!St.Stereo);
    CHECK(!Mock.Errors && !Sup.BadHandles);
}

static VOID EventTest(void)
{
    static const uint16_t G[5][4] = {
        {0xC201, 0x0140, (227 << 8) | 16, 0x5241}, {0xC201, 0x0141, (50 << 8) | 205, 0x4449},
        {0xC201, 0x0142, (250 << 8) | 20, 0x4F20}, {0xC201, 0x0143, 0x2020, 0x3120}, {0xC201, 0x0143, 0x2020, 0x3120}};
    static const uint8_t Good[5] = {0xF, 0xF, 0xF, 0xF, 0xF};
    MTK_FM_EVENT E;
    MTK_FM_RDS Rds;
    MTK_FM_AF Af;
    REQUEST *R, *W;
    ULONG I, Starts;
    Start();
    FmMockAddStation(&Mock, 9010, -200, 1);
    CHECK(Power(1, MTK_FM_POWER_RDS, 90100) == STATUS_SUCCESS);
    /* a queued event completes WAIT_EVENT at once */
    E = TakeEvent(3);
    CHECK(E.Size == sizeof(E) && E.Type == MTK_FM_EVENT_TUNED && E.Sequence == 1 && !Device.EventCount);
    CHECK(Issue(3, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, sizeof(E) - 1)->Status == STATUS_BUFFER_TOO_SMALL);
    /* nothing queued: it waits, and only one may wait */
    W = Issue(4, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, sizeof(E));
    CHECK(!W->Complete && Pending == W);
    R = Issue(3, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, sizeof(E));
    CHECK(R->Complete && R->Status == STATUS_DEVICE_BUSY && Pending == W);
    /* RDS arrives: the timer drains it and wakes the waiter */
    FmMockRds(&Mock, G, Good, 5);
    Starts = TimerStarts;
    CHECK(Tick() && Armed && TimerStarts == Starts + 1);
    CHECK(W->Complete == 1 && W->Status == STATUS_SUCCESS && W->Bytes == sizeof(E) && !Pending);
    memcpy(&E, W->Buffer, sizeof(E));
    CHECK(E.Type == MTK_FM_EVENT_RDS && E.Sequence == 2);
    /* the first signal sample follows */
    E = TakeEvent(3);
    CHECK(E.Type == MTK_FM_EVENT_SIGNAL && E.Sequence == 3 && Device.SignalDbm == -75 && Device.SignalStereo == 1);
    R = Issue(1, IOCTL_MTK_FM_GET_RDS, NULL, 0, sizeof(Rds));
    memcpy(&Rds, R->Buffer, sizeof(Rds));
    CHECK(R->Status == STATUS_SUCCESS && R->Bytes == sizeof(Rds) && Rds.Size == sizeof(Rds) && Rds.Pi == 0xC201 &&
          Rds.Pty == 10 && Rds.Flags == (MTK_FM_RDS_PI | MTK_FM_RDS_PTY | MTK_FM_RDS_PS | MTK_FM_RDS_AF));
    CHECK(Rds.Ps[0] == 'R' && Rds.Ps[6] == '1' && Rds.Ps[7] == ' ' && !Rds.Ps[8] && !Rds.Rt[0] && !Rds.Reserved[0]);
    R = Issue(1, IOCTL_MTK_FM_GET_AF, NULL, 0, sizeof(Af));
    memcpy(&Af, R->Buffer, sizeof(Af));
    CHECK(R->Status == STATUS_SUCCESS && Af.Size == sizeof(Af) && Af.Count == 2 && Af.FrequencyKHz[0] == 89100 &&
          Af.FrequencyKHz[1] == 92500 && !Af.FrequencyKHz[2]);
    CHECK(Status().RdsSync == 1);
    /* the signal is sampled once a second and reported on a 3 dB or stereo change */
    Clock += FM_SIGNAL_MS; Mock.Stations[0].Rssi = -195;
    CHECK(Tick() && !Device.EventCount);
    Clock += FM_SIGNAL_MS; Mock.Stations[0].Rssi = -192;
    CHECK(Tick() && Device.EventCount == 1 && Device.Events[Device.EventHead].Type == MTK_FM_EVENT_SIGNAL &&
          Device.SignalDbm == -72);
    Clock += FM_SIGNAL_MS; Mock.Stations[0].Stereo = 0;
    CHECK(Tick() && Device.EventCount == 2 && !Device.SignalStereo);
    Clock += 4000;
    CHECK(Status().RdsSync == 0);
    DrainEvents();
    /* a full queue drops the oldest; the sequence shows the gap */
    for (I = 0; I < FM_EVENT_SLOTS + 3; I++) CHECK(Tune(I & 1 ? 90100 : 90200) == STATUS_SUCCESS);
    CHECK(Device.EventCount == FM_EVENT_SLOTS && Device.Diag.EventsDropped == 3);
    E = TakeEvent(3);
    CHECK(E.Type == MTK_FM_EVENT_TUNED && E.Sequence == Device.Sequence - FM_EVENT_SLOTS + 1);
    /* a tune forgets the old station's RDS */
    R = Issue(1, IOCTL_MTK_FM_GET_RDS, NULL, 0, sizeof(Rds));
    memcpy(&Rds, R->Buffer, sizeof(Rds));
    CHECK(!Rds.Flags && !Rds.Ps[0]);
    R = Issue(1, IOCTL_MTK_FM_GET_AF, NULL, 0, sizeof(Af));
    memcpy(&Af, R->Buffer, sizeof(Af));
    CHECK(R->Status == STATUS_SUCCESS && !Af.Count);
    CHECK(!Mock.Errors && !Sup.BadHandles);
}

static VOID SearchTest(void)
{
    MTK_FM_STATUS St;
    MTK_FM_SCAN_RESULT Scan;
    REQUEST *R;
    ULONGLONG Begin;
    Start();
    FmMockAddStation(&Mock, 9010, -200, 1);
    FmMockAddStation(&Mock, 10170, -150, 0);
    CHECK(Power(1, 0, 87500) == STATUS_SUCCESS);
    DrainEvents();
    R = Search(IOCTL_MTK_FM_SEEK, 1, 0, 0);
    memcpy(&St, R->Buffer, sizeof(St));
    CHECK(R->Status == STATUS_SUCCESS && R->Bytes == sizeof(St) && St.FrequencyKHz == 90100 && St.Powered &&
          St.RssiDbm == -75 && Mock.Tuned == 9010 && Mock.Fm[0x9B] == 0xF9AB && Device.EventCount == 2 &&
          Device.Events[Device.EventHead].Type == MTK_FM_EVENT_TUNED);
    DrainEvents();
    /* nothing below: back on the start frequency, no output and no event */
    R = Search(IOCTL_MTK_FM_SEEK, 0, 0, 0);
    CHECK(R->Status == STATUS_NOT_FOUND && !R->Bytes && Mock.Tuned == 9010 && Mock.Fm[0x9B] == 0xF9AB &&
          !Device.EventCount);
    R = Search(IOCTL_MTK_FM_SEEK, 0, 1, 0);
    memcpy(&St, R->Buffer, sizeof(St));
    CHECK(R->Status == STATUS_SUCCESS && St.FrequencyKHz == 101700 && Mock.Tuned == 10170);
    CHECK(Search(IOCTL_MTK_FM_SEEK, 1, 0, FM_SEEK_MAX_MS + 1)->Status == STATUS_INVALID_PARAMETER);
    CHECK(Search(IOCTL_MTK_FM_SEEK, 2, 0, 0)->Status == STATUS_INVALID_PARAMETER);
    CHECK(Search(IOCTL_MTK_FM_SCAN, 1, 0, 0)->Status == STATUS_INVALID_PARAMETER);
    CHECK(Search(IOCTL_MTK_FM_SCAN, 0, 0, FM_SCAN_MAX_MS + 1)->Status == STATUS_INVALID_PARAMETER);
    CHECK(Issue(2, IOCTL_MTK_FM_SEEK, &St, 16, sizeof(St) + 1)->Status == STATUS_INVALID_PARAMETER);
    /* SCAN lists the stations and leaves the frequency alone */
    R = Search(IOCTL_MTK_FM_SCAN, 0, 0, 0);
    memcpy(&Scan, R->Buffer, sizeof(Scan));
    CHECK(R->Status == STATUS_SUCCESS && R->Bytes == sizeof(Scan) && Scan.Size == sizeof(Scan) && Scan.Count == 2 &&
          Scan.FrequencyKHz[0] == 90100 && Scan.FrequencyKHz[1] == 101700 && !Scan.FrequencyKHz[2]);
    CHECK(Mock.Tuned == 10170 && Mock.Fm[0x9B] == 0xF9AB && FmMockHost(&Mock, 0x80101054) == 0x3F35);
    /* the app cancels a seek */
    Sup.CancelAtWrite = Sup.WriteCalls + 40;
    R = Search(IOCTL_MTK_FM_SEEK, 1, 1, 0);
    CHECK(R->Status == STATUS_CANCELLED && !R->Bytes && Mock.Tuned == 10170 && Mock.Fm[0x9B] == 0xF9AB && !Device.Current);
    Sup.CancelAtWrite = 0;
    /* cleanup or D0 exit waiting for the receiver ends a scan */
    Sup.AbortAtWrite = Sup.WriteCalls + 40;
    R = Search(IOCTL_MTK_FM_SCAN, 0, 0, 0);
    CHECK(R->Status == STATUS_CANCELLED && Mock.Tuned == 10170 && Mock.Fm[0x9B] == 0xF9AB);
    Sup.AbortAtWrite = 0; Device.Abort = 0;
    /* time limits */
    Sup.MsPerWrite = 5;
    R = Search(IOCTL_MTK_FM_SEEK, 1, 1, 100);
    CHECK(R->Status == STATUS_IO_TIMEOUT && Mock.Tuned == 10170 && Mock.Fm[0x9B] == 0xF9AB);
    Begin = Clock;
    R = Search(IOCTL_MTK_FM_SCAN, 0, 0, 200);
    CHECK(R->Status == STATUS_IO_TIMEOUT);
    CHECK(Clock - Begin < 700 && Mock.Tuned == 10170 && Mock.Fm[0x9B] == 0xF9AB);
    Sup.MsPerWrite = 0;
    CHECK(Device.Diag.Seeks == 5 && Device.Diag.Scans == 3 && !Mock.Errors && !Sup.BadHandles);
}

static VOID ResetTest(void)
{
    static const uint16_t G[1][4] = {{0xC201, 0x0000, 0, 0x5241}};
    static const uint8_t Good[1] = {0xF};
    MTK_FM_EVENT E;
    REQUEST *W;
    ULONG Writes, Queries;
    ULONGLONG Begin;
    Start();
    FmMockAddStation(&Mock, 9010, -200, 1);
    CHECK(Power(1, MTK_FM_POWER_RDS, 90100) == STATUS_SUCCESS);
    DrainEvents();
    W = Issue(4, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, sizeof(E));
    CHECK(!W->Complete);
    /* CONN resets during play: the next poll sees it */
    SupplierReset();
    FmMockRds(&Mock, G, Good, 1);
    CHECK(Tick() && !Armed);
    CHECK(W->Complete == 1 && W->Status == STATUS_SUCCESS);
    memcpy(&E, W->Buffer, sizeof(E));
    CHECK(E.Type == MTK_FM_EVENT_RESET && !Device.Core.Powered && !Device.SessionOpen && !Sup.Open && Sup.Closes == 1);
    CHECK(RegDiag.Resets == 1 && RegStage == FmDiagClose && RegDiag.FailedStage == FmDiagReset &&
          RegDiag.FailedStatus == (uint32_t)STATUS_CONNECTION_RESET && RegDiag.LastLowerFunction == 0xA04);
    CHECK(Tune(90100) == STATUS_INVALID_DEVICE_STATE && !Status().Powered);
    /* power again while the reset is still running: wait for READY */
    Sup.Resetting = 3;
    Begin = Clock;
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS && Sup.Opens == 2 && Device.Handle.Session == 2 &&
          Device.Handle.Generation == 6 && Clock - Begin >= 3 * FM_READY_STEP_MS && Device.Generation == 2);
    CHECK(RegDiag.ReadyWaitMs >= 3 * FM_READY_STEP_MS && Mock.Tuned == 9010);
    DrainEvents();
    /* a reset in the middle of a tune */
    Sup.ResetAtWrite = Sup.WriteCalls + 1;
    CHECK(Tune(90200) == STATUS_CONNECTION_RESET && !Device.Core.Powered && Sup.Closes == 2 && Device.EventCount == 1 &&
          Device.Events[Device.EventHead].Type == MTK_FM_EVENT_RESET);
    DrainEvents();
    /* a reset in the middle of a seek ends it without restoring anything */
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS);
    Sup.ResetAtWrite = Sup.WriteCalls + 30;
    Writes = Sup.Writes;
    CHECK(Search(IOCTL_MTK_FM_SEEK, 1, 1, 0)->Status == STATUS_CONNECTION_RESET && Sup.Writes - Writes < 30 &&
          !Sup.Open && !Device.Core.Powered);
    DrainEvents();
    /* a receive overflow needs a new session too */
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS);
    Sup.Overrun = TRUE;
    CHECK(Tick() && !Device.Core.Powered && !Sup.Open && RegDiag.LastLowerStatus == (uint32_t)STATUS_DATA_OVERRUN);
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS && !Sup.Overrun);
    /* a CLOSE that timed out is repeated before the next OPEN, with the same session */
    Sup.CloseStatus = STATUS_IO_TIMEOUT;
    CHECK(Power(0, 0, 0) == STATUS_IO_TIMEOUT && Device.SessionOpen && Sup.Open);
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS && Sup.Opens == 6 && Device.Handle.Session == 6);
    CHECK(!Sup.StaleCloses && !Sup.BadHandles && !Mock.Errors);
    /* READY never comes back: bounded wait */
    Sup.Resetting = 100000;
    CHECK(Power(0, 0, 0) == STATUS_SUCCESS);
    Begin = Clock; Queries = Sup.Queries;
    CHECK(Power(1, 0, 90100) == STATUS_IO_TIMEOUT && Clock - Begin >= FM_READY_MS && Clock - Begin <= FM_READY_MS + 200 &&
          Sup.Queries - Queries <= FM_READY_MS / FM_READY_STEP_MS + 2 && !Sup.Open);
    CHECK(RegStage == FmDiagQuery && RegStatus == (uint32_t)STATUS_IO_TIMEOUT && RegDetail == ((0x6635U << 16) | (2U << 8)));
    Sup.Resetting = 0;
    /* a failed reset is final */
    Sup.State = MTK_RADIO_STATE_FAILED; Queries = Sup.Queries;
    CHECK(Power(1, 0, 90100) == STATUS_DEVICE_NOT_READY && Sup.Queries == Queries + 1);
    /* READY without FM (an A-die the supplier cannot run FM on) */
    Sup.State = MTK_RADIO_STATE_READY; Sup.Functions = 0; Sup.AdieId = 0x6631;
    CHECK(Power(1, 0, 90100) == STATUS_DEVICE_NOT_READY && RegDetail == ((0x6631U << 16) | (1U << 8)) && !Sup.Open);
    Sup.Functions = 1U << MTK_RADIO_FUNCTION_FM; Sup.ChipId = 0x6765;
    CHECK(Power(1, 0, 90100) == STATUS_DEVICE_CONFIGURATION_ERROR && !Sup.Open);
    Sup.ChipId = 0x6789; Sup.AdieId = 0x6635;
    /* OPEN refused or malformed */
    Sup.OpenStatus = STATUS_SHARING_VIOLATION;
    CHECK(Power(1, 0, 90100) == STATUS_SHARING_VIOLATION && !Device.SessionOpen && RegDiag.LastLowerFunction == 0xA01);
    Sup.OpenStatus = STATUS_IO_TIMEOUT;
    CHECK(Power(1, 0, 90100) == STATUS_IO_TIMEOUT && !Device.SessionOpen);
    Sup.OpenStatus = 0; Sup.BadOpen = 1;
    CHECK(Power(1, 0, 90100) == STATUS_DEVICE_PROTOCOL_ERROR && !Device.SessionOpen && !Sup.Open);
    Sup.BadOpen = 0;
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS && !Sup.StaleCloses && !Sup.BadHandles);
}

static VOID LinkTest(void)
{
    ULONG Calls;
    ULONGLONG Begin;
    Start();
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS);
    /* the STP window is full: stock fm_cmd_tx sends once and fails the command */
    Sup.BusyWrites = 1; Calls = Sup.WriteCalls;
    CHECK(Tune(90200) == STATUS_IO_DEVICE_ERROR && Sup.WriteCalls - Calls == 1 &&
          Device.Diag.LastLowerStatus == (uint32_t)STATUS_DEVICE_BUSY);
    CHECK(Tune(90200) == STATUS_SUCCESS);
    /* a small MaxWrite splits the download segments */
    CHECK(Power(0, 0, 0) == STATUS_SUCCESS);
    Sup.MaxWrite = 64;
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS && Device.MaxWrite == 64 && !Mock.Errors);
    Sup.LongestWrite = 0;
    CHECK(Power(1, 0, 90300) == STATUS_SUCCESS && Sup.LongestWrite == 64 && Mock.Tuned == 9030);
    Sup.MaxWrite = MTK_RADIO_V1_MAX_WRITE;
    /* firmware */
    FwPresent = 0; Device.Diag.FailedStage = 0;
    CHECK(Power(1, 0, 90100) == STATUS_NO_SUCH_FILE && !Sup.Open && RegStage == FmDiagClose &&
          Device.Diag.FailedStage == FmDiagPatch && Device.Diag.FailedStatus == (uint32_t)STATUS_NO_SUCH_FILE);
    FwPresent = 1U << 1; FwOversize = TRUE;
    CHECK(Power(1, 0, 90100) == STATUS_FILE_CORRUPT_ERROR && !Sup.Open && !FwOpen && FwOpens == FwCloses);
    FwOversize = FALSE;
    /* a receiver that stops answering */
    Mock.SilentAfter = 5; Begin = Clock;
    CHECK(Power(1, 0, 90100) == STATUS_IO_TIMEOUT && !Sup.Open && Clock - Begin <= 20000);
    Mock.SilentAfter = 0;
    /* no module path: no firmware */
    Blank(); NoModule = TRUE;
    CHECK(FmDllMain(T_INSTANCE, DLL_PROCESS_ATTACH, NULL) && DriverEntry(NULL, NULL) == STATUS_SUCCESS && !FmFolderLength);
    CHECK(FmDeviceAdd(NULL, (PWDFDEVICE_INIT)(ULONG_PTR)0x8800) == STATUS_SUCCESS && FmPrepareHardware(T_DEV, NULL, NULL) == STATUS_SUCCESS);
    CHECK(FmD0Entry(T_DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(AppOpen(T_FILE1, 7) == STATUS_SUCCESS);
    CHECK(Power(1, 0, 90100) == STATUS_NO_SUCH_FILE && !FwOpens);
    NoModule = FALSE;
    CHECK(DriverEntry(NULL, NULL) == STATUS_SUCCESS && FmFolderLength == FOLDER_CHARS);
    CHECK(!Sup.StaleCloses && !Sup.BadHandles);
}

static VOID CancelCommandTest(void)
{
    ULONG Writes;
    ULONGLONG Begin;
    Start();
    Sup.CancelAtWrite = Sup.WriteCalls + 3;
    CHECK(Power(1, 0, 90100) == STATUS_CANCELLED && Sup.Writes == 3 && !Device.Core.Powered);
    CHECK(!Sup.Open && !Device.SessionOpen && !Device.Current);
    Sup.CancelAtWrite = 0;
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS);
    DrainEvents();
    Writes = Sup.Writes;
    Sup.AbortAtWrite = Sup.WriteCalls + 4;
    CHECK(Tune(90200) == STATUS_CANCELLED && Sup.Writes == Writes + 4);
    CHECK(!Sup.Open && !Device.Core.Powered && !Device.SessionOpen && !Device.Current);
    CHECK(Device.EventCount == 1 && Device.Events[Device.EventHead].Type == MTK_FM_EVENT_STOPPED);
    Sup.AbortAtWrite = 0; Device.Abort = 0;
    DrainEvents();
    /* Stop cumulative slow commands even when each answer arrives on time. */
    Sup.MsPerWrite = 250;
    Begin = Clock;
    CHECK(Power(1, 0, 90100) == STATUS_IO_TIMEOUT && Clock - Begin <= 8250 && !Sup.Open);
    Sup.MsPerWrite = 0;
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS);
    DrainEvents();
    Sup.MsPerWrite = 250;
    Begin = Clock;
    CHECK(Tune(90200) == STATUS_IO_TIMEOUT && Clock - Begin <= 3250 && !Sup.Open);
    Sup.MsPerWrite = 0;
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS && Mock.Tuned == 9010);
    CHECK(!Sup.BadHandles && !Sup.StaleCloses && !Mock.Errors);
}

static VOID CleanupTest(void)
{
    MTK_FM_EVENT E;
    REQUEST *W;
    ULONG Stops;
    Start();
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS);
    DrainEvents();
    W = Issue(4, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, sizeof(E));
    CHECK(!W->Complete);
    /* closing the handle powers down and cancels the waiter */
    Stops = WaitStops;
    FmFileCleanup(T_FILE1);
    CHECK(!Device.Owner && !Device.Core.Powered && !Sup.Open && !Device.SessionOpen && WaitStops == Stops + 1 && !Device.Abort);
    CHECK(W->Complete == 1 && W->Status == STATUS_CANCELLED && !Pending && !Device.EventCount);
    /* another app can take over */
    CHECK(AppOpen(T_FILE2, 6) == STATUS_SUCCESS && Device.Owner == T_FILE2);
    CHECK(IssueFrom(T_FILE2, 0, IOCTL_MTK_FM_GET_STATUS, NULL, 0, sizeof(MTK_FM_STATUS))->Status == STATUS_SUCCESS);
    FmFileCleanup(T_FILE2);
    /* D0 exit while playing */
    CHECK(AppOpen(T_FILE1, 7) == STATUS_SUCCESS);
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS);
    DrainEvents();
    CHECK(FmD0Exit(T_DEV, WdfPowerDevicePrepareForHibernation) == STATUS_SUCCESS &&
          !Device.Started && Device.Core.Powered && Sup.Open && !Armed);
    CHECK(FmD0Entry(T_DEV, WdfPowerDeviceD3) == STATUS_SUCCESS &&
          Device.Started && Device.Core.Powered && Armed);
    W = Issue(4, IOCTL_MTK_FM_WAIT_EVENT, NULL, 0, sizeof(E));
    CHECK(FmD0Exit(T_DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !Device.Started && !Device.Core.Powered && !Sup.Open &&
          !Device.Abort && !Armed);
    memcpy(&E, W->Buffer, sizeof(E));
    CHECK(W->Complete == 1 && E.Type == MTK_FM_EVENT_STOPPED && Device.Owner == T_FILE1);
    CHECK(Issue(0, IOCTL_MTK_FM_GET_STATUS, NULL, 0, sizeof(MTK_FM_STATUS))->Status == STATUS_DEVICE_NOT_READY);
    /* D0 exit with the receiver off sends no event */
    CHECK(FmD0Exit(T_DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !Device.EventCount);
    CHECK(FmD0Entry(T_DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Power(1, 0, 90100) == STATUS_SUCCESS);
    Sup.CloseStatus = STATUS_IO_TIMEOUT;
    /* a supplier that does not close: recorded, the device stays */
    Device.Diag.FailedStage = 0; Device.EventCount = 0;
    CHECK(FmD0Exit(T_DEV, WdfPowerDeviceD3) == STATUS_SUCCESS &&
          !Device.Started && !Device.Core.Powered && Device.SessionOpen && Sup.Open && Device.EventCount == 1 &&
          RegDiag.FailedStage == FmDiagClose && RegDiag.FailedStatus == (uint32_t)STATUS_IO_TIMEOUT);
    CHECK(FmD0Entry(T_DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Device.Started);
    /* the next power-on closes the old session first */
    CHECK(Power(1, 0, 90100) == STATUS_SUCCESS && Device.SessionOpen);
    /* removal: D0 exit, then release closes the target */
    CHECK(FmD0Exit(T_DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(FmReleaseHardware(T_DEV, NULL) == STATUS_SUCCESS && !Device.TargetOpen && TargetCloses == 1);
    CHECK(FmReleaseHardware(T_DEV, NULL) == STATUS_SUCCESS && TargetCloses == 1);
    FmFileCleanup(T_FILE1);
    CHECK(!Device.Owner && !Sup.StaleCloses && !Sup.BadHandles && !Mock.Errors);
}

int TestMain(void)
{
    unsigned Core = FmCoreTestRun();
    SetupTable();
    LifecycleTest();
    PowerTest();
    ControlTest();
    EventTest();
    SearchTest();
    ResetTest();
    LinkTest();
    CancelCommandTest();
    CleanupTest();
    CHECK(!Depth);
    MtkFmAssertionCount += FmCoreTestAssertions;
    if (Core) return (int)(100000U + Core);
    return (int)Failure;
}
