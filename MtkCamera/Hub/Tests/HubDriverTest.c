/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of Hub/Driver.c: the KMDF glue runs against stand-ins for the
 * framework, the Resource Hub targets (I2C, GPIO, MsftFunctionConfig), the
 * SPM CAM lease with its register policy, and the camera register model of
 * CameraSocModel.h. While that model's CAMSV runs, a frame comes whenever
 * the driver waits for one: SOF, DMA into the latched buffer, DONE, each
 * through the driver's ISR and DPC. */
#include <stdio.h>
#include <stdlib.h>

static unsigned Checks, Failures;
#define CHECK(X) do { ++Checks; if (!(X)) { ++Failures; fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #X); } } while (0)

#if defined(MTK_CAMERA_NATIVE_ISP)
#include <stdint.h>
typedef uintptr_t PFN_NUMBER;
typedef struct _MDL *PMDL;
typedef struct { uintptr_t Reserved; } KMUTEX;
#define MAXULONG UINT32_MAX
#endif
#include "../Driver.c"
#include "../../CameraSocModel.h"

/* ---- Objects -------------------------------------------------------------- */

enum { KDevice = 1, KTarget, KInterrupt, KLock, KTimer, KWork, KFrameDpc };
enum { TNone, TI2c, TGpio, TFunction, TSpm };
typedef struct TOBJ {
    int Kind, Deleted;
    void *Context;
    WDFOBJECT Parent;
    int TargetKind, Index, Open;
    EVT_WDF_IO_TARGET_QUERY_REMOVE *QueryRemove;
    EVT_WDF_DPC *OnFrame;
    EVT_WDF_TIMER *Timer;
    EVT_WDF_WORKITEM *Work;
    int Armed, Queued, Held, DpcQueued;
    LONGLONG Due;
    WDF_INTERRUPT_CONFIG Interrupt;
} TOBJ;
static TOBJ Pool[512];
static unsigned PoolCount;
static TOBJ *New(int Kind, WDFOBJECT Parent)
{
    TOBJ *O;
    if (PoolCount >= 512) { fprintf(stderr, "object pool\n"); exit(1); }
    O = &Pool[PoolCount++];
    memset(O, 0, sizeof(*O));
    O->Kind = Kind; O->Parent = Parent;
    return O;
}
PVOID TestWdfContext(WDFOBJECT Object)
{
    TOBJ *O = Object;
    CHECK(O && O->Kind == KDevice && !O->Deleted);
    return O ? O->Context : NULL;
}

/* ---- Harness state ---------------------------------------------------------- */

static KIRQL Irql;
static TOBJ *Dev, *Irq, *Timer, *Work, *FrameDpc;
static HUB_DEVICE *Ctx;
static EVT_WDF_DRIVER_DEVICE_ADD *DeviceAdd;
static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static MTK_CAMERA_HUB_INTERFACE Itf;
static int ItfAdded, DevInterface;
static uint8_t Line[HUB_GPIO], Muxed[HUB_FUNCTION];
static unsigned GpioWrites, GpioOpens, I2cOpens, ClockPins, SetupGpios;
static unsigned AcpiCalls, AuxPresence, AuxReadFailures;
static unsigned TrimReply, TrimQueries;
static const uint32_t CsiRearTrim = 0x88904c28u;
static PMTK_CAMERA_CLIENT PresenceClient;
static int AuxSensor, FailPresence;
static unsigned LensWrites, LensPosition, LensInit, FailLens;
static unsigned SceneFocus, SceneHigh, SceneLow;
static int FailFirstWrite;
#if defined(MTK_CAMERA_NATIVE_ISP)
static int GpioUnavailable;
static unsigned LateGpioWrites;
#endif
static uint8_t Regs[HUB_I2C][0x10000];
static int SpmReleaseFails;
static int RearSensor, NoSpm, SpmQueryFails, FramesOnWait, InterruptAtTimeout, DroppedOutput, ChangeDmaTail;
static ULONGLONG FailOpenId;
static unsigned Mapped, PathsLive;
static unsigned MainIspMapped, MainIspMapAttempts;
static PVOID MainIspBacking[HUB_MAIN_ISP_WINDOWS];
static SIZE_T MainIspMappedBytes[HUB_MAIN_ISP_WINDOWS];
static int MainIspMapFailAt = -1;
static int SpmLeased, SpmEntered, SpmRefs, SpmEnters, SpmViolations;
static uint8_t Written[sizeof(MTK_CAMERA_HUB_DIAG_RECORD)];
static MTK_CAM_REGISTER Registers[2u * MTK_CAM_SNAPSHOT_ENTRIES];
static unsigned RegisterSets;
static HUB_DMA_FAULT_RECORD WrittenDmaFault;
static unsigned DmaFaultWrites;
static unsigned Writes, Flushes, KeyOpen, RegisterWrites;
static uint32_t WriteStage[256], WriteReason[256];
static int WatchLease; static uint32_t StageAtLease;
static unsigned ReadyCalls, Frames, Dpcs;
static int ReadyIrqlOk = 1;

typedef struct { uint8_t *Va; uint32_t Pa, Bytes; } BUFFER;
static BUFFER Buffers[8];
static unsigned BufferLive, BufferSerial, BufferLimit, BufferAttempts;
static enum {
    PoolAbsent, PoolValid, PoolUnchecked, PoolTruncated, PoolBadFlags, PoolUnaligned,
    PoolAboveLimit, PoolBadChecksum, PoolOverlap, PoolMapFail, PoolRangesFail
} PoolReply;
static const uint32_t FirmwareBase = 0xA0000000u;
static uint8_t *FirmwarePool;
static PPHYSICAL_MEMORY_RANGE FirmwareRanges;
static unsigned FirmwareMapAttempts, DmaPoolQueries;
static enum {
    IspAbsent, IspValid, IspChecked, IspTruncated, IspBadWindow, IspBadInterrupt,
    IspDuplicateInterrupt, IspBadChecksum
} IspReply;
static unsigned MainIspQueries;

static MTK_CAMERA_HUB_DIAG_RECORD *Record(void) { return (MTK_CAMERA_HUB_DIAG_RECORD *)Written; }

/* ---- Kernel ------------------------------------------------------------------- */

KIRQL KeGetCurrentIrql(VOID) { return Irql; }
VOID TestAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *Old)
{
    CHECK(*Lock == 0 && Irql <= DISPATCH_LEVEL);
    *Old = Irql; Irql = DISPATCH_LEVEL; *Lock = 1;
}
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL New) { CHECK(*Lock == 1); *Lock = 0; Irql = New; }
VOID KeInitializeSpinLock(KSPIN_LOCK *Lock) { *Lock = 0; }
VOID KeInitializeEvent(KEVENT *E, EVENT_TYPE Type, BOOLEAN State) { E->Type = Type; E->Signaled = State; }
LONG KeSetEvent(KEVENT *E, LONG Increment, BOOLEAN Wait)
{
    LONG Was = E->Signaled;
    (void)Increment; CHECK(!Wait && Irql <= DISPATCH_LEVEL);
    E->Signaled = 1;
    return Was;
}
VOID KeClearEvent(KEVENT *E) { E->Signaled = 0; }
VOID KeStallExecutionProcessor(ULONG Us) { Delay(NULL, Us); }
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, LARGE_INTEGER *Interval)
{
    (void)Mode; (void)Alertable;
    CHECK(Irql == PASSIVE_LEVEL && Interval->QuadPart < 0);
    Delay(NULL, (unsigned)(-Interval->QuadPart / 10));
    return STATUS_SUCCESS;
}
static unsigned DpcFlushes;
ULONGLONG KeQueryInterruptTime(VOID) { return (ULONGLONG)M.DelayTotal * 10; }
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *F)
{
    LARGE_INTEGER V; V.QuadPart = (LONGLONG)M.DelayTotal * 10;
    if (F) F->QuadPart = 10000000;
    return V;
}

static int RegionOf(volatile ULONG *P, unsigned *Offset)
{
    unsigned R;
    for (R = 0; R < MtkCamRegions; R++) {
        uintptr_t B = (uintptr_t)M.Cam[R], A = (uintptr_t)P;
        if (A >= B && A < B + MtkCamRegionLength[R]) { *Offset = (unsigned)(A - B); return (int)R; }
    }
    return -1;
}
ULONG READ_REGISTER_ULONG(volatile ULONG *P)
{
    unsigned O = 0; int R = RegionOf(P, &O); uint32_t V = 0xFFFFFFFFu;
    CHECK(R >= 0 && (Mapped >> R & 1));
    if (R >= 0) CamRead(NULL, (unsigned)R, O, &V);
    return V;
}
VOID WRITE_REGISTER_ULONG(volatile ULONG *P, ULONG V)
{
    unsigned O = 0; int R = RegionOf(P, &O);
    CHECK(R >= 0 && (Mapped >> R & 1));
    if (R >= 0) CamWrite(NULL, (unsigned)R, O, V);
}
static SIZE_T MappedBytes[MtkCamRegions];

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, SIZE_T Bytes, ULONG Protect)
{
    unsigned R;
    SIZE_T Expected;
    CHECK(Irql == PASSIVE_LEVEL);
    if (Pa.QuadPart == FirmwareBase) {
        CHECK(Bytes == HUB_DMA_POOL_BYTES && Protect == PAGE_READWRITE && !FirmwarePool);
        ++FirmwareMapAttempts;
        if (PoolReply == PoolMapFail) return NULL;
        FirmwarePool = aligned_alloc(PAGE_SIZE, Bytes);
        CHECK(FirmwarePool != NULL);
        memset(FirmwarePool, 0xEE, Bytes);
        return FirmwarePool;
    }
    for (R = 0; R < HUB_MAIN_ISP_WINDOWS; ++R) {
        if ((uint64_t)Pa.QuadPart != HubMainIspWindow[R].Base) continue;
        CHECK(Bytes == HubMainIspWindow[R].Length && Protect == (PAGE_READWRITE | PAGE_NOCACHE));
        CHECK(!(MainIspMapped & (1u << R)) && !MainIspBacking[R]);
        ++MainIspMapAttempts;
        if (MainIspMapFailAt == (int)R) return NULL;
        MainIspBacking[R] = malloc(Bytes);
        CHECK(MainIspBacking[R] != NULL);
        if (!MainIspBacking[R]) return NULL;
        MainIspMappedBytes[R] = Bytes;
        MainIspMapped |= 1u << R;
        return MainIspBacking[R];
    }
    CHECK(Protect == (PAGE_READWRITE | PAGE_NOCACHE));
    if ((uint64_t)Pa.QuadPart == 0x1A094000u) {
        R = MtkCamCamsv;
        M.Camsv = MtkCamsv4;
        Expected = 0x1000u;
    } else {
        for (R = 0; R < MtkCamRegions; ++R)
            if ((uint64_t)Pa.QuadPart == MtkCamRegionBase[R]) break;
        if (R == MtkCamRegions) { CHECK(0); return NULL; }
        Expected = MtkCamRegionLength[R];
    }
    CHECK(Bytes == Expected && !(Mapped >> R & 1));
    Mapped |= 1u << R;
    MappedBytes[R] = Bytes;
    return M.Cam[R];
}
VOID MmUnmapIoSpace(PVOID A, SIZE_T Bytes)
{
    if (FirmwarePool && A == FirmwarePool) {
        CHECK(Bytes == HUB_DMA_POOL_BYTES);
        free(FirmwarePool);
        FirmwarePool = NULL;
        return;
    }
    for (unsigned R = 0; R < MtkCamRegions; ++R)
        if (A == (PVOID)M.Cam[R]) {
            CHECK((Mapped >> R & 1) && Bytes == MappedBytes[R]);
            Mapped &= ~(1u << R);
            MappedBytes[R] = 0;
            return;
        }
    for (unsigned R = 0; R < HUB_MAIN_ISP_WINDOWS; ++R)
        if (A == MainIspBacking[R]) {
            CHECK((MainIspMapped & (1u << R)) && Bytes == MainIspMappedBytes[R]);
            MainIspMapped &= ~(1u << R);
            MainIspMappedBytes[R] = 0;
            free(MainIspBacking[R]);
            MainIspBacking[R] = NULL;
            return;
        }
    CHECK(0);
}
PVOID MmAllocateContiguousMemorySpecifyCache(SIZE_T Bytes, PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High,
                                             PHYSICAL_ADDRESS Boundary, MEMORY_CACHING_TYPE Cache)
{
    unsigned I;
    CHECK(Irql == PASSIVE_LEVEL && Low.QuadPart == 0 && High.QuadPart == 0xFFFFFFFFLL && Boundary.QuadPart == 0);
    CHECK(Cache == MmCached && Bytes % PAGE_SIZE == 0);
    ++BufferAttempts;
    if (BufferLive >= BufferLimit) return NULL;
    for (I = 0; I < 8; I++)
        if (!Buffers[I].Va) {
            Buffers[I].Va = aligned_alloc(PAGE_SIZE, Bytes);
            memset(Buffers[I].Va, 0xEE, Bytes);
            Buffers[I].Pa = 0x80000000u + (BufferSerial++ % 64) * 0x01000000u;
            Buffers[I].Bytes = (uint32_t)Bytes;
            ++BufferLive;
            return Buffers[I].Va;
        }
    return NULL;
}
VOID MmFreeContiguousMemorySpecifyCache(PVOID A, SIZE_T Bytes, MEMORY_CACHING_TYPE Cache)
{
    unsigned I;
    CHECK(Cache == MmCached);
    for (I = 0; I < 8; I++)
        if (Buffers[I].Va == A) {
            CHECK(Buffers[I].Bytes == Bytes);
            free(A); memset(&Buffers[I], 0, sizeof(Buffers[I])); --BufferLive;
            return;
        }
    CHECK(0);
}
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID A)
{
    PHYSICAL_ADDRESS P; unsigned I;
    P.QuadPart = 0;
    for (I = 0; I < 8; I++) if (Buffers[I].Va == A) P.QuadPart = Buffers[I].Pa;
    CHECK(P.QuadPart != 0);
    return P;
}
static BUFFER BufferByPa(uint32_t Pa)
{
    if (FirmwarePool && Pa >= FirmwareBase && Pa - FirmwareBase < HUB_DMA_POOL_BYTES) {
        uint32_t Offset = Pa - FirmwareBase;
        CHECK(Ctx->BufferBytes && Offset % Ctx->BufferBytes == 0 &&
              Ctx->BufferBytes <= HUB_DMA_POOL_BYTES - Offset);
        return (BUFFER){FirmwarePool + Offset, Pa, Ctx->BufferBytes};
    }
    for (unsigned I = 0; I < 8; I++)
        if (Buffers[I].Va && Buffers[I].Pa == Pa) return Buffers[I];
    return (BUFFER){0};
}
PPHYSICAL_MEMORY_RANGE MmGetPhysicalMemoryRanges(VOID)
{
    CHECK(Irql == PASSIVE_LEVEL && !FirmwareRanges);
    if (PoolReply == PoolRangesFail) return NULL;
    FirmwareRanges = calloc(3, sizeof(*FirmwareRanges));
    CHECK(FirmwareRanges != NULL);
    FirmwareRanges[0].BaseAddress.QuadPart = 0x40000000LL;
    FirmwareRanges[0].NumberOfBytes.QuadPart = PoolReply == PoolOverlap ? 0x61000000LL : 0x5F000000LL;
    FirmwareRanges[1].BaseAddress.QuadPart = (LONGLONG)FirmwareBase + HUB_DMA_POOL_BYTES;
    FirmwareRanges[1].NumberOfBytes.QuadPart = 0x60000000LL;
    return FirmwareRanges;
}

static const WCHAR SpmPath[] = L"\\??\\ACPI#HANA6780#0#{spm}";
NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PWSTR *List)
{
    size_t N = NoSpm ? 0 : wcslen(SpmPath);
    PWSTR P = calloc(N + 2, sizeof(WCHAR));
    CHECK(Irql == PASSIVE_LEVEL && !Pdo && !Flags);
    CHECK(!memcmp(Class, &GUID_DEVINTERFACE_MTK_CAM_POWER, sizeof(GUID)));
    if (N) memcpy(P, SpmPath, N * sizeof(WCHAR));
    ++PathsLive;
    *List = P;
    return STATUS_SUCCESS;
}
VOID ExFreePool(PVOID P)
{
    if (P == FirmwareRanges) {
        CHECK(FirmwareRanges);
        FirmwareRanges = NULL;
    } else {
        CHECK(PathsLive > 0);
        --PathsLive;
    }
    free(P);
}

static int RegistryKey;
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT Pdo, ULONG Type, ULONG Access, HANDLE *Key)
{
    CHECK(Irql == PASSIVE_LEVEL && Pdo == (PDEVICE_OBJECT)&RegistryKey);
    CHECK(Type == PLUGPLAY_REGKEY_DEVICE && Access == KEY_SET_VALUE && !KeyOpen);
    KeyOpen = 1;
    *Key = &RegistryKey;
    return STATUS_SUCCESS;
}
static int Named(const UNICODE_STRING *Name, PCWSTR Text)
{
    return Name->Length == wcslen(Text) * sizeof(WCHAR) && !wmemcmp(Name->Buffer, Text, Name->Length / sizeof(WCHAR));
}
NTSTATUS ZwSetValueKey(HANDLE Key, UNICODE_STRING *Name, ULONG Index, ULONG Type, PVOID Data, ULONG Bytes)
{
    CHECK(Irql == PASSIVE_LEVEL && Key == &RegistryKey && KeyOpen && !Index && Type == REG_BINARY);
    if (Named(Name, L"MtkCameraHubRegisters")) {
        CHECK(Bytes == sizeof(Registers) || Bytes == sizeof(Registers) / 2u);
        RegisterSets = Bytes / (sizeof(Registers) / 2u);
        memset(Registers, 0, sizeof(Registers));
        if (Bytes <= sizeof(Registers)) memcpy(Registers, Data, Bytes);
        ++RegisterWrites;
        return STATUS_SUCCESS;
    }
    if (Named(Name, L"MtkCameraHubDmaFault")) {
        CHECK(Bytes == sizeof(WrittenDmaFault));
        if (Bytes == sizeof(WrittenDmaFault)) memcpy(&WrittenDmaFault, Data, Bytes);
        ++DmaFaultWrites;
        return STATUS_SUCCESS;
    }
    CHECK(Named(Name, L"MtkCameraHubDiag") && Bytes == sizeof(Written));
    memcpy(Written, Data, sizeof(Written));
    WriteStage[Writes % 256] = Record()->StageNow;
    WriteReason[Writes % 256] = Record()->Reason;
    ++Writes;
    return STATUS_SUCCESS;
}
NTSTATUS ZwFlushKey(HANDLE Key)
{
    CHECK(Key == &RegistryKey && KeyOpen);
    ++Flushes;
    return STATUS_SUCCESS;
}
NTSTATUS ZwClose(HANDLE H) { CHECK(H == &RegistryKey && KeyOpen); KeyOpen = 0; return STATUS_SUCCESS; }

/* ---- Framework ------------------------------------------------------------------ */

NTSTATUS WdfDriverCreate(PDRIVER_OBJECT D, PUNICODE_STRING P, WDF_OBJECT_ATTRIBUTES *A, WDF_DRIVER_CONFIG *C, WDFDRIVER *Out)
{
    (void)D; (void)P;
    CHECK(!A && !Out && C->EvtDriverDeviceAdd && C->DriverPoolTag);
    DeviceAdd = C->EvtDriverDeviceAdd;
    return STATUS_SUCCESS;
}
VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT Init, WDF_PNPPOWER_EVENT_CALLBACKS *C) { (void)Init; Pnp = *C; }
NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *Init, WDF_OBJECT_ATTRIBUTES *A, WDFDEVICE *Out)
{
    CHECK(Init && *Init && A && A->ContextSize == sizeof(HUB_DEVICE));
    Dev = New(KDevice, NULL);
    Dev->Context = calloc(1, A->ContextSize);
    Ctx = Dev->Context;
    *Init = NULL;
    *Out = Dev;
    return STATUS_SUCCESS;
}
NTSTATUS WdfDeviceAddQueryInterface(WDFDEVICE D, WDF_QUERY_INTERFACE_CONFIG *C)
{
    CHECK(D == Dev && !memcmp(C->InterfaceType, &GUID_MTK_CAMERA_HUB_INTERFACE_V1, sizeof(GUID)));
    CHECK(C->Interface->Size == sizeof(MTK_CAMERA_HUB_INTERFACE) && C->Interface->Version == MTK_CAMERA_HUB_INTERFACE_VERSION);
    memcpy(&Itf, C->Interface, sizeof(Itf));
    ItfAdded = 1;
    return STATUS_SUCCESS;
}
NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE D, const GUID *G, PUNICODE_STRING Ref)
{
    CHECK(D == Dev && !Ref && !memcmp(G, &GUID_DEVINTERFACE_MTK_CAMERA_HUB, sizeof(GUID)));
    DevInterface = 1;
    return STATUS_SUCCESS;
}
static unsigned StopIdleCalls, ResumeIdleCalls;
NTSTATUS WdfDeviceAssignS0IdleSettings(WDFDEVICE D, PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS S)
{
    CHECK(D == Dev && S && S->IdleType == IdleCannotWakeFromS0 && S->DxState == PowerDeviceD3);
    return STATUS_SUCCESS;
}
NTSTATUS WdfDeviceStopIdle(WDFDEVICE D, BOOLEAN Wait)
{
    (void)Wait;
    CHECK(D == Dev);
    ++StopIdleCalls;
    return STATUS_SUCCESS;
}
VOID WdfDeviceResumeIdle(WDFDEVICE D) { CHECK(D == Dev); ++ResumeIdleCalls; }
PDEVICE_OBJECT WdfDeviceWdmGetPhysicalDevice(WDFDEVICE D) { CHECK(D == Dev); return (PDEVICE_OBJECT)&RegistryKey; }
WDFIOTARGET WdfDeviceGetIoTarget(WDFDEVICE D) { CHECK(D == Dev); return D; }
NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *A, WDFWAITLOCK *Out)
{
    CHECK(A && A->ParentObject == Dev);
    *Out = New(KLock, Dev);
    return STATUS_SUCCESS;
}
NTSTATUS WdfWaitLockAcquire(WDFWAITLOCK L, PLONGLONG Timeout)
{
    TOBJ *O = L;
    CHECK(Irql == PASSIVE_LEVEL && !Timeout && !O->Held);
    O->Held = 1;
    return STATUS_SUCCESS;
}
VOID WdfWaitLockRelease(WDFWAITLOCK L) { TOBJ *O = L; CHECK(O->Held); O->Held = 0; }
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFTIMER *Out)
{
    CHECK(A && A->ParentObject == Dev && C->EvtTimerFunc);
    Timer = New(KTimer, Dev);
    Timer->Timer = C->EvtTimerFunc;
    *Out = Timer;
    return STATUS_SUCCESS;
}
BOOLEAN WdfTimerStart(WDFTIMER T, LONGLONG Due)
{
    TOBJ *O = T; BOOLEAN Was = (BOOLEAN)O->Armed;
    CHECK(Due < 0);
    O->Armed = 1; O->Due = Due;
    return Was;
}
/* A timeout that elapsed queues the callback as a DPC; RunTimerDpc runs it. */
static int InTimer;
static void ExpireTimer(void) { if (Timer && Timer->Armed) { Timer->Armed = 0; Timer->DpcQueued = 1; } }
static void RunTimerDpc(void)
{
    if (Timer && Timer->DpcQueued) {
        KIRQL S = Irql;
        Timer->DpcQueued = 0; Irql = DISPATCH_LEVEL; InTimer = 1;
        Timer->Timer(Timer);
        InTimer = 0; Irql = S;
    }
}
/* Stopping cancels a pending timeout; a callback that already fired still
 * runs, and waiting returns only after it ran. */
BOOLEAN WdfTimerStop(WDFTIMER T, BOOLEAN Wait)
{
    TOBJ *O = T; BOOLEAN Was = (BOOLEAN)O->Armed;
    CHECK(!Wait || (Irql == PASSIVE_LEVEL && !InTimer));
    O->Armed = 0;
    if (Wait) RunTimerDpc();
    return Was;
}
WDFOBJECT WdfTimerGetParentObject(WDFTIMER T) { return ((TOBJ *)T)->Parent; }
NTSTATUS WdfWorkItemCreate(WDF_WORKITEM_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFWORKITEM *Out)
{
    CHECK(A && A->ParentObject == Dev && C->EvtWorkItemFunc);
    Work = New(KWork, Dev);
    Work->Work = C->EvtWorkItemFunc;
    *Out = Work;
    return STATUS_SUCCESS;
}
VOID WdfWorkItemEnqueue(WDFWORKITEM W) { ((TOBJ *)W)->Queued = 1; }
static void RunWork(void)
{
    if (Work && Work->Queued) { KIRQL S = Irql; Work->Queued = 0; Irql = PASSIVE_LEVEL; Work->Work(Work); Irql = S; }
}
VOID WdfWorkItemFlush(WDFWORKITEM W) { CHECK(W == Work && Irql == PASSIVE_LEVEL); RunWork(); }
WDFOBJECT WdfWorkItemGetParentObject(WDFWORKITEM W) { return ((TOBJ *)W)->Parent; }
static void FireTimer(void) { ExpireTimer(); RunTimerDpc(); }
NTSTATUS WdfInterruptCreate(WDFDEVICE D, WDF_INTERRUPT_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFINTERRUPT *Out)
{
    CHECK(D == Dev && !A && C->EvtInterruptIsr && !C->EvtInterruptDpc && C->InterruptRaw && C->InterruptTranslated);
    CHECK(C->InterruptRaw->Type == CmResourceTypeInterrupt);
    Irq = New(KInterrupt, Dev);
    Irq->Interrupt = *C;
    *Out = Irq;
    return STATUS_SUCCESS;
}
WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT I) { CHECK(I == Irq); return Dev; }
NTSTATUS WdfDpcCreate(WDF_DPC_CONFIG *C, WDF_OBJECT_ATTRIBUTES *A, WDFDPC *Out)
{
    CHECK(A && A->ParentObject == Dev && C->EvtDpcFunc && !C->AutomaticSerialization);
    FrameDpc = New(KFrameDpc, Dev);
    FrameDpc->OnFrame = C->EvtDpcFunc;
    *Out = FrameDpc;
    return STATUS_SUCCESS;
}
WDFOBJECT WdfDpcGetParentObject(WDFDPC D) { CHECK(D == FrameDpc); return FrameDpc->Parent; }
BOOLEAN WdfDpcEnqueue(WDFDPC D)
{
    BOOLEAN WasQueued = (BOOLEAN)FrameDpc->DpcQueued;
    CHECK(D == FrameDpc && Irql >= DISPATCH_LEVEL);
    FrameDpc->DpcQueued = 1;
    return !WasQueued;
}
BOOLEAN WdfDpcCancel(WDFDPC D, BOOLEAN Wait)
{
    BOOLEAN WasQueued = (BOOLEAN)FrameDpc->DpcQueued;
    CHECK(D == FrameDpc && Wait && Irql == PASSIVE_LEVEL);
    CHECK(!Ctx->Hub.Soc.Streaming && !Ctx->Hub.Streaming);
    FrameDpc->DpcQueued = 0;
    ++DpcFlushes;
    return WasQueued;
}
/* What the CAMSV looked like when Stop fenced the interrupt. */
static unsigned Fences;
static int FenceStreaming = -1;
static uint32_t FenceIntEn = 0xFFFFFFFFu;
BOOLEAN WdfInterruptSynchronize(WDFINTERRUPT I, EVT_WDF_INTERRUPT_SYNCHRONIZE *Callback, WDFCONTEXT Context)
{
    KIRQL S = Irql; BOOLEAN R;
    CHECK(I == Irq && Callback && Irql <= DISPATCH_LEVEL);
    ++Fences;
    FenceStreaming = Ctx->Hub.Soc.Streaming;
    FenceIntEn = *Cr(MtkCamCamsv, 0x18);
    Irql = 9; R = Callback(I, Context); Irql = S;
    return R;
}

typedef struct { ULONG Count; CM_PARTIAL_RESOURCE_DESCRIPTOR D[48]; } RESLIST;
ULONG WdfCmResourceListGetCount(WDFCMRESLIST L) { return ((RESLIST *)L)->Count; }
PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST L, ULONG I)
{
    RESLIST *R = L;
    return I < R->Count ? &R->D[I] : NULL;
}

/* ---- Targets ---------------------------------------------------------------------- */

NTSTATUS WdfIoTargetCreate(WDFDEVICE D, WDF_OBJECT_ATTRIBUTES *A, WDFIOTARGET *Out)
{
    CHECK(D == Dev && A && A->ParentObject == Dev && Irql == PASSIVE_LEVEL);
    *Out = New(KTarget, Dev);
    return STATUS_SUCCESS;
}
static int ParseHub(const UNICODE_STRING *N, ULONGLONG *Id)
{
    static const WCHAR P[] = RESOURCE_HUB_DEVICE_NAME_PREFIX;
    size_t Pl = ARRAYSIZE(P) - 1, L = N->Length / sizeof(WCHAR), I;
    ULONGLONG V = 0;
    if (L != Pl + 16 || wmemcmp(N->Buffer, P, Pl) || N->Buffer[L] != 0) return 0;
    for (I = 0; I < 16; I++) {
        WCHAR C = N->Buffer[Pl + I];
        if (C >= L'0' && C <= L'9') V = V << 4 | (ULONGLONG)(C - L'0');
        else if (C >= L'a' && C <= L'f') V = V << 4 | (ULONGLONG)(C - L'a' + 10);
        else return 0;
    }
    *Id = V;
    return 1;
}
NTSTATUS WdfIoTargetOpen(WDFIOTARGET T, WDF_IO_TARGET_OPEN_PARAMS *P)
{
    TOBJ *O = T; ULONGLONG Id = 0;
    CHECK(O->Kind == KTarget && !O->Open && Irql == PASSIVE_LEVEL);
    if (P->TargetDeviceName.Buffer && !wcscmp(P->TargetDeviceName.Buffer, SpmPath)) {
        CHECK(P->DesiredAccess == FILE_READ_ATTRIBUTES && P->EvtIoTargetQueryRemove);
        O->TargetKind = TSpm; O->QueryRemove = P->EvtIoTargetQueryRemove; O->Open = 1;
        return STATUS_SUCCESS;
    }
    CHECK(ParseHub(&P->TargetDeviceName, &Id));
    CHECK(P->CreateDisposition == FILE_OPEN && P->FileAttributes == FILE_ATTRIBUTE_NORMAL);
    if (Id >= 0x200 && Id < 0x200 + HUB_GPIO) {
        CHECK(P->DesiredAccess == GENERIC_WRITE && P->ShareAccess == 0);
        CHECK(Ctx->Diag.StageNow == MtkCameraHubStageTargets);
        if (Ctx->Diag.Prepares == 1) CHECK(Record()->StageNow == MtkCameraHubStageTargets);
        CHECK(Id == 0x200 + GpioOpens && GpioWrites == GpioOpens);
    } else {
        CHECK(P->DesiredAccess == (GENERIC_READ | GENERIC_WRITE));
        CHECK(P->ShareAccess == (FILE_SHARE_READ | FILE_SHARE_WRITE));
    }
    if (Id == FailOpenId) return STATUS_OBJECT_NAME_NOT_FOUND;
    if (Id >= 0x100 && Id < 0x100 + HUB_I2C) {
        ULONG ExpectedId = 0x100 + I2cOpens;
        if (ExpectedId == FailOpenId) ++ExpectedId;
        unsigned Outputs = SetupGpios;
        if (FailFirstWrite >= HUB_BASE_GPIO) Outputs = (unsigned)FailFirstWrite;
        if (FailOpenId >= 0x200 + HUB_BASE_GPIO && FailOpenId < 0x200 + SetupGpios)
            Outputs = (unsigned)(FailOpenId - 0x200);
        CHECK(GpioWrites >= Outputs && Id == ExpectedId);
        ++I2cOpens;
        O->TargetKind = TI2c; O->Index = (int)(Id - 0x100);
    } else if (Id >= 0x200 && Id < 0x200 + HUB_GPIO) {
        ++GpioOpens;
        O->TargetKind = TGpio; O->Index = (int)(Id - 0x200); Line[O->Index] = 2;
    } else if (Id >= 0x300 && Id < 0x300 + HUB_FUNCTION) {
        O->TargetKind = TFunction; O->Index = (int)(Id - 0x300);
        ClockPins |= 1u << O->Index;
        CHECK(!Muxed[O->Index]);
        Muxed[O->Index] = 1;
    } else { CHECK(0); return STATUS_OBJECT_NAME_NOT_FOUND; }
    O->Open = 1;
    return STATUS_SUCCESS;
}
VOID WdfIoTargetClose(WDFIOTARGET T)
{
    TOBJ *O = T;
    CHECK(O->Kind == KTarget && Irql == PASSIVE_LEVEL);
    if (O->Open && O->TargetKind == TFunction) Muxed[O->Index] = 0;
    O->Open = 0;
}
VOID WdfObjectDelete(WDFOBJECT Object)
{
    TOBJ *O = Object;
    CHECK((O->Kind == KTarget || O->Kind == KInterrupt || O->Kind == KFrameDpc) &&
          !O->Deleted && !O->Open);
    O->Deleted = 1;
}
static unsigned OpenTargets(void)
{
    unsigned I, N = 0;
    for (I = 0; I < PoolCount; I++) if (Pool[I].Kind == KTarget && (Pool[I].Open || !Pool[I].Deleted)) ++N;
    return N;
}

static int RearPowered(void)
{
    return Line[MtkHubLineAvdd] == 1 && Line[MtkHubLineDvdd] == 1 && Line[MtkHubLineDovdd] == 1 &&
           Line[MtkHubLineRearRst] == 1 && Muxed[0];
}
NTSTATUS WdfIoTargetSendIoctlSynchronously(WDFIOTARGET T, WDFREQUEST R, ULONG Code, WDF_MEMORY_DESCRIPTOR *In,
                                           WDF_MEMORY_DESCRIPTOR *Out, WDF_REQUEST_SEND_OPTIONS *Options,
                                           PULONG_PTR Bytes)
{
    TOBJ *O = T;
    CHECK(!R && Irql == PASSIVE_LEVEL);
    CHECK(Options && (Options->Flags & WDF_REQUEST_SEND_OPTION_TIMEOUT) && Options->Timeout < 0);
    if (O == Dev) {
        const ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER *A = In->BufferType.Buffer;
        ACPI_EVAL_OUTPUT_BUFFER *Reply = Out->BufferType.Buffer;
        CHECK(Code == IOCTL_ACPI_EVAL_METHOD && Bytes && !((TOBJ *)Ctx->Control)->Held);
        if (In->BufferType.Length == sizeof(ACPI_EVAL_INPUT_BUFFER)) {
            const ACPI_EVAL_INPUT_BUFFER *Request = In->BufferType.Buffer;
            uint8_t Data[MTK_CAM_CSI_TRIM_BYTES] = {0};
            const ULONG Start = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data);
            CHECK(Request->Signature == ACPI_EVAL_INPUT_BUFFER_SIGNATURE);
            if (!memcmp(Request->MethodName, "CDMA", 4)) {
                uint8_t Resource[HUB_DMA_RESOURCE_BYTES] = {0x86, 9, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0x79, 0};
                ++DmaPoolQueries;
                if (PoolReply == PoolAbsent) return STATUS_OBJECT_NAME_NOT_FOUND;
                uint32_t Base = FirmwareBase;
                if (PoolReply == PoolUnaligned) Base += 1;
                if (PoolReply == PoolAboveLimit) Base = 0xFFFFF000u;
                if (PoolReply == PoolBadFlags) Resource[3] = 0;
                for (unsigned B = 0; B < 4; ++B) {
                    Resource[4 + B] = (uint8_t)(Base >> (8u * B));
                    Resource[8 + B] = (uint8_t)(HUB_DMA_POOL_BYTES >> (8u * B));
                }
                if (PoolReply != PoolUnchecked) {
                    unsigned Sum = 0;
                    for (unsigned I = 0; I < sizeof(Resource) - 1; ++I) Sum += Resource[I];
                    Resource[sizeof(Resource) - 1] = (uint8_t)(0u - Sum);
                    if (PoolReply == PoolBadChecksum)
                        Resource[sizeof(Resource) - 1] ^= 0x01u;
                }
                CHECK(Out->BufferType.Length >= Start + sizeof(Resource));
                Reply->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
                Reply->Count = 1;
                Reply->Argument[0].Type = ACPI_METHOD_ARGUMENT_BUFFER;
                Reply->Argument[0].DataLength = PoolReply == PoolTruncated ? sizeof(Resource) - 1 : sizeof(Resource);
                Reply->Length = Start + sizeof(Resource);
                memcpy((uint8_t *)Reply + Start, Resource, sizeof(Resource));
                *Bytes = Reply->Length;
                return STATUS_SUCCESS;
            }
            if (!memcmp(Request->MethodName, "CIRS", 4)) {
                static const uint8_t Expected[] = {
                    0x86, 0x09, 0, 1, 0, 0, 0x03, 0x1a, 0, 0x80, 0, 0,
                    0x86, 0x09, 0, 1, 0, 0x80, 0x03, 0x1a, 0, 0x80, 0, 0,
                    0x86, 0x09, 0, 1, 0, 0xf0, 0x04, 0x1a, 0, 0x10, 0, 0,
                    0x86, 0x09, 0, 1, 0, 0xf0, 0x00, 0x1a, 0, 0x10, 0, 0,
                    0x86, 0x09, 0, 1, 0, 0, 0x05, 0x1a, 0, 0x80, 0, 0,
                    0x86, 0x09, 0, 1, 0, 0x80, 0x05, 0x1a, 0, 0x80, 0, 0,
                    0x86, 0x09, 0, 1, 0, 0xf0, 0x06, 0x1a, 0, 0x10, 0, 0,
                    0x86, 0x09, 0, 1, 0, 0, 0x01, 0x1a, 0, 0x10, 0, 0,
                    0x89, 0x06, 0, 1, 1, 0x80, 0x01, 0, 0,
                    0x89, 0x06, 0, 1, 1, 0x81, 0x01, 0, 0,
                    0x79, 0
                };
                _Static_assert(sizeof(Expected) == HUB_MAIN_ISP_RESOURCE_BYTES, "stock main ISP resource length");
                ++MainIspQueries;
                if (IspReply == IspAbsent) return STATUS_OBJECT_NAME_NOT_FOUND;
                CHECK(Out->BufferType.Length >= Start + sizeof(Expected));
                uint8_t *Resource = (uint8_t *)Reply + Start;
                memcpy(Resource, Expected, sizeof(Expected));
                if (IspReply == IspBadWindow) Resource[4] ^= 1u;
                if (IspReply == IspBadInterrupt) Resource[96 + 3] ^= 2u;
                if (IspReply == IspDuplicateInterrupt) Resource[105 + 5] = 0x80;
                if (IspReply == IspBadChecksum || IspReply == IspChecked) {
                    unsigned Sum = 0;
                    for (unsigned I = 0; I < sizeof(Expected) - 1; ++I) Sum += Resource[I];
                    Resource[sizeof(Expected) - 1] = (uint8_t)(0u - Sum);
                    if (IspReply == IspBadChecksum) Resource[sizeof(Expected) - 1] ^= 1u;
                }
                Reply->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
                Reply->Count = 1;
                Reply->Argument[0].Type = ACPI_METHOD_ARGUMENT_BUFFER;
                Reply->Argument[0].DataLength = IspReply == IspTruncated ? sizeof(Expected) - 1 : sizeof(Expected);
                Reply->Length = Start + sizeof(Expected);
                *Bytes = Reply->Length;
                return STATUS_SUCCESS;
            }
            CHECK(!memcmp(Request->MethodName, "CTRM", 4));
            ++TrimQueries;
            if (!TrimReply) return STATUS_NOT_SUPPORTED;
            for (unsigned B = 0; B < 4; ++B) Data[4 + B] = (uint8_t)(CsiRearTrim >> (8u * B));
            CHECK(Out->BufferType.Length >= Start + sizeof(Data));
            Reply->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
            Reply->Count = 1;
            Reply->Argument[0].Type = ACPI_METHOD_ARGUMENT_BUFFER;
            Reply->Argument[0].DataLength = TrimReply == 1 ? sizeof(Data) : sizeof(Data) - 1;
            Reply->Length = Start + sizeof(Data);
            memcpy((uint8_t *)Reply + Start, Data, sizeof(Data));
            *Bytes = Reply->Length;
            return STATUS_SUCCESS;
        }
        CHECK(In->BufferType.Length == sizeof(*A) && Out->BufferType.Length >= sizeof(*Reply));
        CHECK(A->Signature == ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE &&
              !memcmp(A->MethodName, "C2PR", 4) && A->IntegerArgument <= 1);
        ++AcpiCalls;
        if (FailPresence) return STATUS_IO_TIMEOUT;
        if (A->IntegerArgument) {
            CHECK(Ctx->Prepared && !Ctx->InD0 && Ctx->Hub.Present[MTK_CAMERA_SLOT_AUX_REAR]);
            if (PresenceClient) {
                ULONG Starts = Ctx->Starts;
                CHECK(Itf.Start(PresenceClient) == STATUS_DEVICE_NOT_READY);
                CHECK(Ctx->Starts == Starts);
            }
        }
        AuxPresence = A->IntegerArgument;
        Reply->Signature = ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE;
        Reply->Length = sizeof(*Reply);
        Reply->Count = 1;
        Reply->Argument[0].Type = ACPI_METHOD_ARGUMENT_INTEGER;
        Reply->Argument[0].DataLength = sizeof(ULONG);
        Reply->Argument[0].Argument = AuxPresence;
        *Bytes = sizeof(*Reply);
        return STATUS_SUCCESS;
    }
    CHECK(O->Kind == KTarget && O->Open);
    if (O->TargetKind == TGpio) {
#if defined(MTK_CAMERA_NATIVE_ISP)
        if (GpioUnavailable) { ++LateGpioWrites; return STATUS_DEVICE_NOT_READY; }
#endif
        CHECK(Code == IOCTL_GPIO_WRITE_PINS && In && Out && In->BufferType.Length == 1 && Out->BufferType.Length == 1);
        if (GpioWrites < SetupGpios && !SpmLeased) {
            CHECK((unsigned)O->Index == GpioWrites && GpioOpens == GpioWrites + 1);
            CHECK(*(UCHAR *)In->BufferType.Buffer == 0 && !I2cOpens && !SpmLeased);
            if (O->Index == FailFirstWrite) return STATUS_IO_TIMEOUT;
        }
        Line[O->Index] = *(UCHAR *)In->BufferType.Buffer ? 1 : 0;
        ++GpioWrites;
        return STATUS_SUCCESS;
    }
    if (O->TargetKind == TI2c) {
        SPB_TRANSFER_LIST *L = In->BufferType.Buffer;
        const uint8_t *W; uint32_t Wn, Reg, K;
        CHECK(Code == IOCTL_SPB_EXECUTE_SEQUENCE && !Out && Bytes && In->BufferType.Length >= sizeof(*L));
        CHECK(L->Size == sizeof(SPB_TRANSFER_LIST) && (L->TransferCount == 1 || L->TransferCount == 2));
        CHECK(L->Transfers[0].Direction == SpbTransferDirectionToDevice);
        *Bytes = 0;
        if (O->Index == 5 || O->Index == 6) {
            static const UCHAR Setup[3][2] = {{2, 2}, {6, 0x81}, {7, 0x39}};
            CHECK(RearPowered() && Line[MtkHubLineAfvdd] && L->TransferCount == 1);
            CHECK(((TOBJ *)Ctx->Control)->Held && Ctx->Hub.Active == 0);
            ++LensWrites;
            if (FailLens) return STATUS_IO_TIMEOUT;
            W = L->Transfers[0].Buffer.Simple.Buffer;
            Wn = L->Transfers[0].Buffer.Simple.BufferCb;
            if (O->Index == 5) {
                CHECK(Wn == 2 && !(W[1] & 15));
                LensPosition = ((unsigned)W[0] << 4) | (W[1] >> 4);
            } else if (LensInit < 3) {
                CHECK(Wn == 2 && !memcmp(W, Setup[LensInit], 2));
                ++LensInit;
            } else {
                CHECK(Wn == 3 && W[0] == 3 && W[1] <= 3);
                LensPosition = ((unsigned)W[1] << 8) | W[2];
            }
            *Bytes = Wn;
            return STATUS_SUCCESS;
        }
        if ((unsigned)O->Index >= HUB_LENS_I2C) {
            CHECK(Line[MtkHubLineAuxAvdd] && Line[MtkHubLineAuxDvdd] && Line[MtkHubLineDovdd] &&
                  !Line[MtkHubLineAuxPdn] && Muxed[MTK_CAMERA_SLOT_AUX_REAR] && !Line[MtkHubLineRearRst]);
            if (AuxSensor != O->Index) { ++AuxReadFailures; return STATUS_IO_TIMEOUT; }
            W = L->Transfers[0].Buffer.Simple.Buffer;
            Wn = L->Transfers[0].Buffer.Simple.BufferCb;
            if (L->TransferCount == 2) {
                SPB_TRANSFER_LIST_ENTRY *E = &L->Transfers[1];
                CHECK(Wn == 1 && E->Direction == SpbTransferDirectionFromDevice);
                memset(E->Buffer.Simple.Buffer, Regs[O->Index][W[0]], E->Buffer.Simple.BufferCb);
                *Bytes = Wn + E->Buffer.Simple.BufferCb;
            } else {
                CHECK(Wn == 2);
                Regs[O->Index][W[0]] = W[1];
                *Bytes = Wn;
            }
            return STATUS_SUCCESS;
        }
        /* Target 0 is 0x36 (OV13B10), target 1 is 0x10 (OV13855). */
        if (!(O->Index == (Regs[1][0x300B] == 0xD8 ? 1 : 0) && RearSensor && RearPowered()))
            return STATUS_IO_TIMEOUT;
        W = L->Transfers[0].Buffer.Simple.Buffer; Wn = L->Transfers[0].Buffer.Simple.BufferCb;
        CHECK(Wn >= 2);
        Reg = (uint32_t)W[0] << 8 | W[1];
        if (L->TransferCount == 1) {
            for (K = 2; K < Wn; K++) Regs[O->Index][(Reg + K - 2) & 0xFFFF] = W[K];
            *Bytes = Wn;
        } else {
            SPB_TRANSFER_LIST_ENTRY *E = &L->Transfers[1];
            uint8_t *Rd = E->Buffer.Simple.Buffer;
            CHECK(E->Direction == SpbTransferDirectionFromDevice && Wn == 2);
            for (K = 0; K < E->Buffer.Simple.BufferCb; K++) Rd[K] = Regs[O->Index][(Reg + K) & 0xFFFF];
            *Bytes = Wn + E->Buffer.Simple.BufferCb;
        }
        return STATUS_SUCCESS;
    }
    CHECK(0);
    return STATUS_NOT_SUPPORTED;
}

/* ---- SPM CAM lease ----------------------------------------------------------------- */

static const ULONGLONG Token = 0x5EED;
static int SpmSubset(ULONG V, ULONG Mask) { return V && !(V & ~Mask); }
static int SpmWriteAllowed(MTK_CAM_POWER_REGION R, ULONG O, ULONG V)
{
    if (R == MtkCamPowerSpm) {
        if (O == 0) return (V & 0xFFFF0000u) == 0x0B160000u;
        /* RST_B, ISO, ON, ON_2ND, CLK_DIS, SRAM_PDN; the read-only SRAM_PDN_ACK
         * (bit 12) is kept from the live value by the provider. */
        if (O == 0x35C) return !((V ^ *L(MtkCamLeaseSpm, 0x35C)) & ~0x111Fu);
        return 0;
    }
    if (R == MtkCamPowerInfra) return (O == 0x2D4 || O == 0x2D8) && SpmSubset(V, 0xF);
    if (R != MtkCamPowerTopckgen) return 0;
    switch (O) {
    case 0x34: case 0x38: return SpmSubset(V, 0x008F0000u);
    case 0x54: case 0x58: return SpmSubset(V, 0x87000000u);
    case 0x64: case 0x68: return SpmSubset(V, 0x00878787u);
    case 0xB4: case 0xB8: return SpmSubset(V, 0x87870000u);
    case 0xC4: case 0xC8: return SpmSubset(V, 0x00008787u);
    case 0x004: return SpmSubset(V, 0x00780400u);
    case 0x008: return SpmSubset(V, 0x00007800u);
    default: return 0;
    }
}
static int SpmReadAllowed(MTK_CAM_POWER_REGION R, ULONG O)
{
    static const ULONG Spm[] = {0x000, 0x16C, 0x170, 0x354, 0x35C, 0x360, 0x364};
    static const ULONG Infra[] = {0x2D0, 0x2EC};
    static const ULONG Top[] = {0x004, 0x008, 0x030, 0x050, 0x060, 0x0B0, 0x0C0};
    const ULONG *T = R == MtkCamPowerSpm ? Spm : R == MtkCamPowerInfra ? Infra : R == MtkCamPowerTopckgen ? Top : NULL;
    size_t N = R == MtkCamPowerSpm ? 7 : R == MtkCamPowerInfra ? 2 : 7, I;
    for (I = 0; T && I < N; I++) if (T[I] == O) return 1;
    return 0;
}
static NTSTATUS NTAPI SpmAcquire(PVOID C, PULONGLONG T)
{
    CHECK(C == &SpmLeased && Irql == PASSIVE_LEVEL);
    if (SpmLeased) return STATUS_DEVICE_BUSY;
    SpmLeased = 1; *T = Token;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmEnter(PVOID C, ULONGLONG T)
{
    CHECK(C == &SpmLeased && T == Token && SpmLeased && !SpmEntered && Irql == PASSIVE_LEVEL);
    SpmEntered = 1; ++SpmEnters;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmRead32(PVOID C, ULONGLONG T, MTK_CAM_POWER_REGION R, ULONG O, PULONG V)
{
    uint32_t X = 0;
    CHECK(C == &SpmLeased && T == Token && SpmEntered && Irql == PASSIVE_LEVEL);
    if (!SpmReadAllowed(R, O)) { ++SpmViolations; CHECK(0); return STATUS_ACCESS_DENIED; }
    LeaseRead(NULL, (unsigned)R, O, &X);
    *V = X;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI SpmWrite32(PVOID C, ULONGLONG T, MTK_CAM_POWER_REGION R, ULONG O, ULONG V)
{
    CHECK(C == &SpmLeased && T == Token && SpmEntered && Irql == PASSIVE_LEVEL);
    if (!SpmWriteAllowed(R, O, V)) {
        ++SpmViolations;
        fprintf(stderr, "lease write outside the SPM policy: region %u offset %#x value %#x (live %#x)\n",
                (unsigned)R, (unsigned)O, (unsigned)V, R <= MtkCamPowerTopckgen ? *L((unsigned)R, O) : 0u);
        CHECK(0);
        return STATUS_ACCESS_DENIED;
    }
    if (WatchLease) { WatchLease = 0; StageAtLease = Record()->StageNow; }
    return LeaseWrite(NULL, (unsigned)R, O, V) ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS;
}
static VOID NTAPI SpmLeave(PVOID C, ULONGLONG T, BOOLEAN Quarantine)
{
    CHECK(C == &SpmLeased && T == Token && SpmEntered && !Quarantine);
    SpmEntered = 0;
}
static NTSTATUS NTAPI SpmRelease(PVOID C, ULONGLONG T)
{
    CHECK(C == &SpmLeased && T == Token && SpmLeased && !SpmEntered && Irql == PASSIVE_LEVEL);
    if (SpmReleaseFails) return STATUS_DEVICE_BUSY;
    SpmLeased = 0;
    return STATUS_SUCCESS;
}
static void SpmReference(PVOID C) { CHECK(C == &SpmLeased); ++SpmRefs; }
static void SpmDereference(PVOID C) { CHECK(C == &SpmLeased && SpmRefs > 0 && Irql == PASSIVE_LEVEL); --SpmRefs; }
NTSTATUS WdfIoTargetQueryForInterface(WDFIOTARGET T, const GUID *G, PINTERFACE I, USHORT Size, USHORT Version, PVOID Data)
{
    MTK_CAM_POWER_INTERFACE *P = (MTK_CAM_POWER_INTERFACE *)I;
    TOBJ *O = T;
    CHECK(O->TargetKind == TSpm && O->Open && !Data && Irql == PASSIVE_LEVEL);
    CHECK(!memcmp(G, &GUID_MTK_CAM_POWER_INTERFACE_V1, sizeof(GUID)) && Size == sizeof(*P) &&
          Version == MTK_CAM_POWER_INTERFACE_VERSION);
    if (SpmQueryFails) return STATUS_NOT_SUPPORTED;
    memset(P, 0, sizeof(*P));
    P->Header.Size = sizeof(*P); P->Header.Version = MTK_CAM_POWER_INTERFACE_VERSION;
    P->Header.Context = &SpmLeased;
    P->Header.InterfaceReference = SpmReference; P->Header.InterfaceDereference = SpmDereference;
    P->Acquire = SpmAcquire; P->Enter = SpmEnter; P->Read32 = SpmRead32; P->Write32 = SpmWrite32;
    P->Leave = SpmLeave; P->Release = SpmRelease;
    SpmReference(&SpmLeased);
    return STATUS_SUCCESS;
}

/* ---- CAMSV frames ------------------------------------------------------------------- */

/* Interleavings: after the Slip.At-th interlocked operation of the routine
 * watched, Slip.Action runs in between. Watching the DPC, the action is an
 * interrupt preempting it on its processor; watching the ISR, it is the
 * queued DPC running on another processor meanwhile. */
enum { WatchNone, WatchDpc, WatchIsr };
static struct { int Watch, At, Ops, Done; void (*Action)(void); } Slip;
static int InIsr, InDpc;
VOID TestInterlockedStep(VOID)
{
    if (!Slip.Watch || Slip.Done) return;
    if (Slip.Watch == WatchDpc ? !InDpc || InIsr : !InIsr || InDpc) return;
    if (++Slip.Ops != Slip.At) return;
    Slip.Done = 1;
    Slip.Action();
}

static BOOLEAN RunIsr(uint32_t Bits)
{
    KIRQL S = Irql; BOOLEAN Claimed;
    *Cr(MtkCamCamsv, 0x1C) |= Bits;
    Irql = 9; ++InIsr;
    Claimed = Irq->Interrupt.EvtInterruptIsr(Irq, 0);
    --InIsr; Irql = S;
    return Claimed;
}
static void RunDpc(void)
{
    KIRQL S = Irql;
    CHECK(FrameDpc->DpcQueued);
    FrameDpc->DpcQueued = 0; ++Dpcs;
    Irql = DISPATCH_LEVEL; ++InDpc;
    FrameDpc->OnFrame(FrameDpc);
    --InDpc; Irql = S;
}
/* An interrupt inside a DPC queues it once more. */
static void RunDpcs(void)
{
    unsigned N;
    for (N = 0; N < 4 && FrameDpc->DpcQueued; N++) RunDpc();
    CHECK(!FrameDpc->DpcQueued);
}
static void Raise(uint32_t Bits) { RunIsr(Bits); RunDpcs(); }
static int SimulateFrame(void)
{
    if (!CamDomainOn() || !CamsvRuns()) return 0;
    CamsvSof(); Raise(0);
    BUFFER B = BufferByPa(M.Latched);
    CHECK(B.Va);
    if (B.Va) memset(B.Va, 0x3C, B.Bytes);
    if (B.Va && SceneFocus) {
        for (ULONG Y = Ctx->Hub.Stream.Height / 4; Y < 3 * Ctx->Hub.Stream.Height / 4; Y += 8) {
            UCHAR *Row = B.Va + (SIZE_T)Y * Ctx->Hub.Stream.Stride;
            for (ULONG X = (Ctx->Hub.Stream.Width / 4) & ~3U; X < 3 * Ctx->Hub.Stream.Width / 4; X += 8) {
                UCHAR *Pair = Row + (X / 4) * 5;
                Pair[0] = (UCHAR)(LensPosition == SceneFocus ? SceneHigh : SceneLow);
                Pair[1] = Pair[2] = 0;
                Pair[3] = 4; /* second same-colour pixel is 64 */
            }
        }
    }
    CamsvDone(); Raise(0);
    ++Frames;
    return 1;
}
NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, LARGE_INTEGER *Timeout)
{
    KEVENT *E = Object;
    (void)Reason; (void)Mode;
    CHECK(Irql == PASSIVE_LEVEL && !Alertable && Timeout && Timeout->QuadPart < 0);
    if (!E->Signaled && DroppedOutput) {
        --DroppedOutput;
        if (M.PacketCounters) {
            /* The tablet completed each DMA but reported IMGO_ERR.
             * Eleven discarded frames still mean no first frame. */
            for (unsigned N = 0; N < 11; ++N) {
                CamsvSof(); Raise(0);
                if (ChangeDmaTail) {
                    BUFFER B = BufferByPa(M.Latched);
                    ULONG Tail = Ctx->Hub.Stream.Stride * Ctx->Hub.Stream.Height + MTK_CAM_FRAME_HEADER_BYTES;
                    CHECK(B.Va && Tail < B.Bytes);
                    if (B.Va && Tail < B.Bytes) B.Va[Tail] = 0xC7;
                }
                CamsvDone(); Raise(MTK_CAM_SV_IMGO_ERROR);
                CHECK(!E->Signaled);
            }
            CHECK(Ctx->Hub.Dones == 11 && Ctx->Hub.Errors == 11 &&
                  Ctx->Hub.Discarded == 11 && !Ctx->Hub.Published);
        } else {
            /* IMGO reports an error and never produces DONE for this start. */
            Raise(MTK_CAM_SV_IMGO_ERROR);
        }
        CHECK(!(*Cr(MtkCamCamsv, 0x18) & MTK_CAM_SV_IMGO_ERROR));
    } else if (!E->Signaled && FramesOnWait) SimulateFrame();
    if (!E->Signaled && InterruptAtTimeout) {
        /* A DONE can arrive after the wait times out but before Stop
         * masks the device. Leave its DPC pending until after cleanup. */
        CHECK(RunIsr(1u << 12));
        CHECK(FrameDpc->DpcQueued && Ctx->IrqHead != Ctx->IrqTail);
    }
    if (E->Signaled) {
        if (E->Type == SynchronizationEvent) E->Signaled = 0;
        return STATUS_SUCCESS;
    }
    Delay(NULL, (unsigned)(-Timeout->QuadPart / 10));
    return STATUS_TIMEOUT;
}

/* ---- Scenarios ----------------------------------------------------------------------- */

static RESLIST Res;
static void AddTo(RESLIST *List, UCHAR Type, ULONGLONG A, ULONG B, UCHAR Class, UCHAR Kind)
{
    CHECK(List->Count < ARRAYSIZE(List->D));
    CM_PARTIAL_RESOURCE_DESCRIPTOR *D = &List->D[List->Count++];
    memset(D, 0, sizeof(*D));
    D->Type = Type;
    if (Type == CmResourceTypeMemory) { D->u.Memory.Start.QuadPart = (LONGLONG)A; D->u.Memory.Length = B; }
    else if (Type == CmResourceTypeInterrupt) { D->u.Interrupt.Vector = (ULONG)A; D->Flags = CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE; }
    else { D->u.Connection.Class = Class; D->u.Connection.Type = Kind; D->u.Connection.IdLowPart = (ULONG)A; D->u.Connection.IdHighPart = 0; }
}
static void Add(UCHAR Type, ULONGLONG A, ULONG B, UCHAR Class, UCHAR Kind)
{
    AddTo(&Res, Type, A, B, Class, Kind);
}

static void AddMainIspResources(int OmitWindow, int DuplicateWindow, int OmitInterrupt, int DuplicateInterrupt)
{
    for (unsigned I = 0; I < HUB_MAIN_ISP_WINDOWS; ++I) {
        if ((int)I == OmitWindow) continue;
        Add(CmResourceTypeMemory, HubMainIspWindow[I].Base, HubMainIspWindow[I].Length, 0, 0);
        if ((int)I == DuplicateWindow)
            Add(CmResourceTypeMemory, HubMainIspWindow[I].Base, HubMainIspWindow[I].Length, 0, 0);
    }
    for (unsigned I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I) {
        if ((int)I == OmitInterrupt) continue;
        Add(CmResourceTypeInterrupt, HubMainIspGsiv[I], 0, 0, 0);
        Res.D[Res.Count - 1u].ShareDisposition = 1u; /* exclusive */
        if ((int)I == DuplicateInterrupt) {
            Add(CmResourceTypeInterrupt, HubMainIspGsiv[I], 0, 0, 0);
            Res.D[Res.Count - 1u].ShareDisposition = 1u;
        }
    }
}
/* Kinds interleaved on purpose: the hub orders resources within each kind. */
static void Resources(unsigned Gpios, int BadBase, int TwoInterrupts)
{
    unsigned I;
    memset(&Res, 0, sizeof(Res));
    SetupGpios = Gpios;
    for (I = 0; I < Gpios; I++) Add(CmResourceTypeConnection, 0x200 + I, 0, CM_RESOURCE_CONNECTION_CLASS_GPIO, CM_RESOURCE_CONNECTION_TYPE_GPIO_IO);
    for (I = 0; I < MtkCamRegions; I++)
        Add(CmResourceTypeMemory, MtkCamRegionBase[I] + (BadBase && I == 2 ? 0x1000u : 0u), MtkCamRegionLength[I], 0, 0);
    Add(CmResourceTypeInterrupt, 391, 0, 0, 0);
    if (TwoInterrupts) Add(CmResourceTypeInterrupt, 392, 0, 0, 0);
    for (I = 0; I < HUB_LENS_I2C; I++) Add(CmResourceTypeConnection, 0x100 + I, 0, CM_RESOURCE_CONNECTION_CLASS_SERIAL, CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C);
    for (I = 0; I < HUB_BASE_FUNCTION; I++) Add(CmResourceTypeConnection, 0x300 + I, 0, CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG, CM_RESOURCE_CONNECTION_TYPE_FUNCTION_CONFIG);
}

static void AuxResources(void)
{
    Resources(HUB_GPIO, 0, 0);
    for (unsigned I = HUB_LENS_I2C; I < HUB_I2C; ++I)
        Add(CmResourceTypeConnection, 0x100 + I, 0, CM_RESOURCE_CONNECTION_CLASS_SERIAL, CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C);
    Add(CmResourceTypeConnection, 0x300 + MTK_CAMERA_SLOT_AUX_REAR, 0,
        CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG, CM_RESOURCE_CONNECTION_TYPE_FUNCTION_CONFIG);
}

static void Fresh(void)
{
    int PdoDummy = 0;
    if (Dev) free(Dev->Context);
    PoolCount = 0; Dev = Irq = Timer = Work = FrameDpc = NULL; Ctx = NULL;
    Reset();
    BufferAttempts = 0; BufferLimit = HUB_BUFFERS;
    CHECK(!FirmwarePool && !FirmwareRanges);
    PoolReply = PoolAbsent; FirmwareMapAttempts = DmaPoolQueries = 0;
    M.SensorPort = 1;
    memset(Line, 0, sizeof(Line)); memset(Muxed, 0, sizeof(Muxed)); memset(Regs, 0, sizeof(Regs));
    Regs[0][0x300A] = 0x56; Regs[0][0x300B] = 0x0D; Regs[0][0x300C] = 0x42;
    AuxSensor = -1; FailPresence = 0; AcpiCalls = AuxPresence = AuxReadFailures = 0;
    TrimReply = TrimQueries = 0;
    IspReply = IspAbsent; MainIspQueries = 0;
    CHECK(MainIspMapped == 0);
    MainIspMapAttempts = 0;
    MainIspMapFailAt = -1;
    PresenceClient = NULL;
    InterruptAtTimeout = DroppedOutput = ChangeDmaTail = 0;
    RearSensor = 1; NoSpm = SpmQueryFails = SpmReleaseFails = 0; FramesOnWait = 1; FailOpenId = 0;
    GpioOpens = GpioWrites = I2cOpens = ClockPins = 0;
    LensWrites = LensPosition = LensInit = FailLens = 0;
    SceneFocus = SceneHigh = SceneLow = 0;
    FailFirstWrite = -1;
    Writes = Flushes = RegisterWrites = DmaFaultWrites = 0; memset(Written, 0, sizeof(Written));
    memset(&WrittenDmaFault, 0, sizeof(WrittenDmaFault));
    memset(WriteStage, 0, sizeof(WriteStage)); memset(WriteReason, 0, sizeof(WriteReason));
    ItfAdded = DevInterface = 0; ReadyCalls = Frames = Dpcs = 0;
    Fences = 0; FenceStreaming = -1; FenceIntEn = 0xFFFFFFFFu;
    memset(&Slip, 0, sizeof(Slip)); InIsr = InDpc = InTimer = 0;
    Irql = PASSIVE_LEVEL;
    CHECK(DriverEntry((PDRIVER_OBJECT)&PdoDummy, NULL) == STATUS_SUCCESS);
    CHECK(DeviceAdd((WDFDRIVER)&PdoDummy, (PWDFDEVICE_INIT)&PdoDummy) == STATUS_SUCCESS);
    CHECK(ItfAdded && DevInterface && Ctx && Itf.Header.Context == Ctx);
    CHECK(Record()->Magic == MTK_CAMERA_HUB_DIAG_MAGIC && Record()->Reason == MtkCameraHubDiagDeviceAdd);
}
static int Leaks(void)
{
    return Mapped || MainIspMapped || OpenTargets() || BufferLive || FirmwarePool || FirmwareRanges ||
           PathsLive || SpmRefs || SpmLeased || SpmEntered || KeyOpen;
}
static void ReadyCb(PVOID C)
{
    CHECK(C == &ReadyCalls);
    if (Irql > DISPATCH_LEVEL || !Ctx->InD0) ReadyIrqlOk = 0;
    ++ReadyCalls;
}
static int AllLow(void)
{
    unsigned I;
    for (I = 0; I < HUB_GPIO; I++) if (Line[I]) return 0;
    return !Muxed[0] && !Muxed[1] && !Muxed[2];
}

static uint32_t Register(uint32_t Address)
{
    for (unsigned I = 0; I < MTK_CAM_SNAPSHOT_ENTRIES; I++)
        if (Registers[I].Address == Address) return Registers[I].Value;
    CHECK(!"register not recorded");
    return 0;
}

static void TestCsiCalibration(void)
{
    for (unsigned Case = 0; Case < 3; ++Case) {
        Fresh();
        Resources(HUB_BASE_GPIO, 0, 0);
        TrimReply = Case;
        CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
        CHECK(TrimQueries == 1);
        CHECK(Ctx->Hub.Soc.CsiTrim[0] == 0 && Ctx->Hub.Soc.CsiTrim[2] == 0);
        CHECK(Ctx->Hub.Soc.CsiTrim[1] == (Case == 1 ? CsiRearTrim : 0));
        unsigned found = 0;
        const MTK_CAMERA_HUB_DIAG_RECORD *RecordData = Record();
        for (unsigned I = 0; I < MTK_CAMERA_HUB_DIAG_EVENTS; ++I) {
            const MTK_CAMERA_HUB_DIAG_EVENT *Event = &RecordData->Events[I];
            if (Event->Kind == MtkCameraHubEventCsiTrim) {
                ++found;
                CHECK(Event->Value == (Case == 1 ? 2u : 0u));
                CHECK(Event->Status == (uint32_t)(Case == 0 ? STATUS_NOT_SUPPORTED :
                                                  Case == 1 ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR));
            }
        }
        CHECK(found == 1 && !M.Hang);
        CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    }
}

static void TestMainIspDiscovery(void)
{
    static const NTSTATUS Expected[] = {
        [IspAbsent] = STATUS_OBJECT_NAME_NOT_FOUND,
        [IspValid] = STATUS_SUCCESS,
        [IspChecked] = STATUS_SUCCESS,
        [IspTruncated] = STATUS_DEVICE_PROTOCOL_ERROR,
        [IspBadWindow] = STATUS_DEVICE_CONFIGURATION_ERROR,
        [IspBadInterrupt] = STATUS_DEVICE_CONFIGURATION_ERROR,
        [IspDuplicateInterrupt] = STATUS_DEVICE_CONFIGURATION_ERROR,
        [IspBadChecksum] = STATUS_DEVICE_CONFIGURATION_ERROR
    };
    for (unsigned Case = IspAbsent; Case <= IspBadChecksum; ++Case) {
        Fresh();
        Resources(HUB_BASE_GPIO, 0, 0);
        IspReply = Case;
        CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
        CHECK(MainIspQueries == 1 && Mapped == (1u << MtkCamRegions) - 1u);
        unsigned Found = 0;
        const MTK_CAMERA_HUB_DIAG_RECORD *RecordData = Record();
        for (unsigned I = 0; I < MTK_CAMERA_HUB_DIAG_EVENTS; ++I) {
            const MTK_CAMERA_HUB_DIAG_EVENT *Event = &RecordData->Events[I];
            if (Event->Kind == MtkCameraHubEventMainIspResources) {
                ++Found;
                CHECK(Event->Status == (uint32_t)Expected[Case]);
                CHECK(Event->Value == (NT_SUCCESS(Expected[Case]) ? (384u | (385u << 16)) : 0u));
            }
        }
        CHECK(Found == 1 && !M.Hang);
        CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    }
}

static int FindMemoryResource(const RESLIST *List, ULONG Base)
{
    for (ULONG I = 0; I < List->Count; ++I)
        if (List->D[I].Type == CmResourceTypeMemory &&
            (ULONG)List->D[I].u.Memory.Start.QuadPart == Base)
            return (int)I;
    return -1;
}

static int FindInterruptResource(const RESLIST *List, ULONG Vector)
{
    for (ULONG I = 0; I < List->Count; ++I)
        if (List->D[I].Type == CmResourceTypeInterrupt && List->D[I].u.Interrupt.Vector == Vector)
            return (int)I;
    return -1;
}

static void TestMainIspAssignments(void)
{
    /* Paired CAMS profile: eight CIRS windows, the ninth common1 window,
     * then both exclusive level/high interrupts. Nothing is started here. */
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Ctx->MainIspAssigned && Ctx->MainIspMapped && MainIspMapAttempts == HUB_MAIN_ISP_WINDOWS);
    CHECK(MainIspMapped == (1u << HUB_MAIN_ISP_WINDOWS) - 1u);
    CHECK(Ctx->MainIspWindowMask == (1u << HUB_MAIN_ISP_WINDOWS) - 1u &&
          Ctx->MainIspInterruptMask == (1u << HUB_MAIN_ISP_INTERRUPTS) - 1u);
    for (unsigned I = 0; I < HUB_MAIN_ISP_WINDOWS; ++I)
        CHECK(Ctx->MainIspMap[I] == MainIspBacking[I] && MainIspMappedBytes[I] == HubMainIspWindow[I].Length);
    for (unsigned I = 0; I < HUB_MAIN_ISP_INTERRUPTS; ++I)
        CHECK(Ctx->MainIspGsiv[I] == HubMainIspGsiv[I] && Ctx->MainIspVector[I] == HubMainIspGsiv[I]);
    CHECK(Ctx->Hub.Active == -1 && !Ctx->StreamedSlots && !Ctx->Hub.Soc.DmaMayWrite);
    unsigned NativeEvents = 0;
    for (unsigned I = 0; I < MTK_CAMERA_HUB_DIAG_EVENTS; ++I) {
        const MTK_CAMERA_HUB_DIAG_EVENT *Event = &Record()->Events[I];
        if (Event->Kind == MtkCameraHubEventMainIspResources && Event->Detail == 1) {
            ++NativeEvents;
            CHECK(Event->Status == STATUS_SUCCESS);
            CHECK(Event->Value == (((1u << HUB_MAIN_ISP_WINDOWS) - 1u) |
                                   (((1u << HUB_MAIN_ISP_INTERRUPTS) - 1u) << 16)));
        }
    }
    CHECK(NativeEvents == 1);
    unsigned StartsBeforeD0 = Ctx->Starts;
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_NOT_SUPPORTED);
    CHECK(!Ctx->InD0 && !Ctx->IrqLive && !ReadyCalls && Ctx->Starts == StartsBeforeD0 &&
          Ctx->Hub.Active == -1 && !Ctx->Hub.Soc.DmaMayWrite);
    unsigned D0RejectEvents = 0;
    for (unsigned I = 0; I < MTK_CAMERA_HUB_DIAG_EVENTS; ++I) {
        const MTK_CAMERA_HUB_DIAG_EVENT *Event = &Record()->Events[I];
        if (Event->Kind == MtkCameraHubEventMainIspResources && Event->Detail == 3) {
            ++D0RejectEvents;
            CHECK(Event->Status == (uint32_t)STATUS_NOT_SUPPORTED);
        }
    }
    CHECK(D0RejectEvents == 1);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(!Ctx->InD0 && !Ctx->IrqLive && Ctx->Hub.Active == -1 && !Ctx->Hub.Soc.DmaMayWrite);
    unsigned Attempts = BufferAttempts;
    PMTK_CAMERA_CLIENT Native = NULL;
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Native) == STATUS_SUCCESS);
    CHECK(Itf.Start(Native) == STATUS_NOT_SUPPORTED);
    CHECK(BufferAttempts == Attempts && Ctx->Hub.Active == -1 && !Ctx->StreamedSlots && !Ctx->Hub.Soc.DmaMayWrite);
    Itf.Close(Native);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    CHECK(MainIspMapAttempts == HUB_MAIN_ISP_WINDOWS && MainIspMapped == 0);

    /* Missing the ninth common1 window is a partial native set, not legacy. */
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources((int)HUB_MAIN_ISP_WINDOWS - 1, -1, -1, -1);
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());
    CHECK(Ctx->MainIspWindowMask == 0 && Ctx->MainIspInterruptMask == 0);

    /* Missing either assigned IRQ is also a partial set. */
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    --Res.Count; /* remove the final 385 descriptor */
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    /* Duplicate memory and interrupt assignments are rejected before mapping. */
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, 0, -1, -1);
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, 0);
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    /* Raw and translated windows must agree exactly; IRQ policy is level,
     * active high (from CIRS), and exclusive. */
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    RESLIST Raw = Res, Translated = Res;
    int Common1 = FindMemoryResource(&Translated, HubMainIspWindow[HUB_MAIN_ISP_WINDOWS - 1u].Base);
    CHECK(Common1 >= 0);
    if (Common1 >= 0) ++Translated.D[Common1].u.Memory.Start.QuadPart;
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Raw, &Translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    Raw = Res; Translated = Res;
    Common1 = FindMemoryResource(&Translated, HubMainIspWindow[HUB_MAIN_ISP_WINDOWS - 1u].Base);
    CHECK(Common1 >= 0);
    if (Common1 >= 0) --Translated.D[Common1].u.Memory.Length;
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Raw, &Translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    Raw = Res; Translated = Res;
    int IspIrq = FindInterruptResource(&Raw, HubMainIspGsiv[0]);
    CHECK(IspIrq >= 0);
    if (IspIrq >= 0) {
        Raw.D[IspIrq].ShareDisposition = 3u;
        Translated.D[IspIrq].ShareDisposition = 3u;
    }
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Raw, &Translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    Raw = Res; Translated = Res;
    IspIrq = FindInterruptResource(&Raw, HubMainIspGsiv[0]);
    CHECK(IspIrq >= 0);
    if (IspIrq >= 0) Translated.D[IspIrq].u.Interrupt.Vector = HubMainIspGsiv[1];
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Raw, &Translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    Raw = Res; Translated = Res;
    IspIrq = FindInterruptResource(&Raw, HubMainIspGsiv[0]);
    CHECK(IspIrq >= 0);
    if (IspIrq >= 0) {
        Raw.D[IspIrq].Flags = CM_RESOURCE_INTERRUPT_MESSAGE;
        Translated.D[IspIrq].Flags = CM_RESOURCE_INTERRUPT_MESSAGE;
    }
    IspReply = IspValid;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Raw, &Translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(MainIspMapAttempts == 0 && MainIspMapped == 0 && !Leaks());

    /* A failure on common1 unwinds all eight earlier driver-owned mappings. */
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    AddMainIspResources(-1, -1, -1, -1);
    IspReply = IspValid;
    MainIspMapFailAt = (int)HUB_MAIN_ISP_WINDOWS - 1;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(MainIspMapAttempts == HUB_MAIN_ISP_WINDOWS && MainIspMapped == 0 && !Leaks());
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

/* Use the normal interface with two prepared logical slots. The RAW
 * registers and concurrent DMA are exercised by CameraHubTest. */
static void TestLinkedClientRouting(void)
{
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    MTK_HUB_IO Io = Ctx->Hub.Io;
    Io.Soc.Context = &Ctx->SocContext[MtkCamMainB];
    CHECK(MtkCamHubInitialize(&Ctx->HubB, &Io, MTK_CAMERA_SLOT_AUX_REAR) == MtkHubOk);
    Ctx->MainLinked = TRUE;
    Ctx->HubB.MainEnabled = 1;
    Ctx->HubB.SlotMask = 1u << MTK_CAMERA_SLOT_FRONT;
    Ctx->HubB.Present[MTK_CAMERA_SLOT_FRONT] = 1;
    Ctx->HubB.Sensor[MTK_CAMERA_SLOT_FRONT].Desc = MtkSensorCandidate(MTK_CAMERA_SLOT_FRONT, 1);
    CHECK(!Ctx->Hub.Present[MTK_CAMERA_SLOT_FRONT]);

    MTK_CAMERA_SENSOR_INFO Info;
    CHECK(Itf.Query(Ctx, MTK_CAMERA_SLOT_REAR, &Info) == STATUS_SUCCESS && Info.SensorId == OV13B10_SENSOR_ID);
    CHECK(Itf.Query(Ctx, MTK_CAMERA_SLOT_FRONT, &Info) == STATUS_SUCCESS && Info.SensorId == OV08D10_SENSOR_ID);
    CHECK(Info.Width == 1632 && Info.Height == 1224 && Info.Stride == 2048);
    PMTK_CAMERA_CLIENT Rear = NULL, Front = NULL, Duplicate = NULL;
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS && Rear);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_FRONT, ReadyCb, &ReadyCalls, &Front) == STATUS_SUCCESS && Front);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_FRONT, ReadyCb, &ReadyCalls, &Duplicate) == STATUS_DEVICE_BUSY && !Duplicate);
    CHECK(Record()->Slots[MTK_CAMERA_SLOT_FRONT].SensorId == OV08D10_SENSOR_ID);

    Ctx->HubB.BufferCount = 1;
    Ctx->HubB.Buffer[0].State = MtkHubBufferClient;
    Ctx->HubB.Buffer[0].OwnerSlot = MTK_CAMERA_SLOT_FRONT;
    Ctx->Hub.Buffer[0].State = MtkHubBufferClient;
    Ctx->Hub.Buffer[0].OwnerSlot = MTK_CAMERA_SLOT_REAR;
    Itf.ReleaseFrame(Front, 0);
    CHECK(Ctx->HubB.Buffer[0].State == MtkHubBufferFree);
    CHECK(Ctx->Hub.Buffer[0].State == MtkHubBufferClient);
    Ctx->HubB.Buffer[0].State = MtkHubBufferClient;
    Itf.ReleaseFrame(Rear, 0);
    CHECK(Ctx->Hub.Buffer[0].State == MtkHubBufferFree);
    CHECK(Ctx->HubB.Buffer[0].State == MtkHubBufferClient);
    Itf.Close(Rear);
    CHECK(Ctx->HubB.Buffer[0].State == MtkHubBufferClient && Ctx->Clients[MTK_CAMERA_SLOT_FRONT].Open);
    Itf.Close(Front);
    CHECK(Ctx->HubB.Buffer[0].State == MtkHubBufferFree);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestHappyPath(void)
{
    MTK_CAMERA_SENSOR_INFO Info;
    MTK_CAMERA_FRAME F;
    PMTK_CAMERA_CLIENT Rear = NULL, Front = NULL, Again = NULL;
    uint32_t Bytes = 2640u * 1560u, I, FirstFlush, FirstWrite;
    NTSTATUS S;

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Mapped == 0x3F && SpmLeased && SpmRefs == 1 && !SpmEntered && SpmEnters > 0);
    CHECK(AllLow() && GpioWrites >= HUB_BASE_GPIO);
    CHECK(GpioOpens == HUB_BASE_GPIO && I2cOpens == HUB_LENS_I2C && ClockPins == (1u << HUB_BASE_FUNCTION) - 1u);
    CHECK(Ctx->BuffersReserved && Ctx->BufferCount == HUB_BUFFERS && BufferLive == HUB_BUFFERS);
    CHECK(Ctx->BufferBytes == ((Bytes + MTK_CAM_FRAME_HEADER_BYTES + 4095u) & ~4095u));
    CHECK(BufferAttempts == HUB_BUFFERS);
    CHECK(Record()->Reason == MtkCameraHubDiagPrepare && (Record()->Flags & MTK_CAMERA_HUB_DIAG_LEASE));
    CHECK((Record()->StageMask & 0x3FF) == 0x3FF);
    CHECK(Record()->Slots[0].SensorId == OV13B10_SENSOR_ID && (Record()->Slots[0].Probe & 0xFF) == 1);
    CHECK((Record()->Slots[1].Probe & 0xFF) == 0 && Record()->Slots[1].SensorId == 0);
    CHECK(Record()->MemoryCount == 6 && Record()->I2cCount == HUB_LENS_I2C && Record()->GpioCount == 9 && Record()->FunctionCount == 2);
    CHECK(Record()->InterruptVector == 391 && Record()->BufferCount == HUB_BUFFERS);
    CHECK(!M.Hang && !CamDomainOn());

    /* Query and open before the IRQ is connected. Only the post-interrupt
     * callback opens the gate for streaming. */
    CHECK(!Pnp.EvtDeviceD0Entry && !Pnp.EvtDeviceD0Exit &&
          Pnp.EvtDeviceD0EntryPostInterruptsEnabled && Pnp.EvtDeviceD0ExitPreInterruptsDisabled);
    CHECK(Itf.Query(Ctx, MTK_CAMERA_SLOT_REAR, &Info) == STATUS_SUCCESS);
    CHECK(Info.SensorId == OV13B10_SENSOR_ID && !strcmp(Info.Name, "ov13b10"));
    CHECK(Info.Width == 2104 && Info.Height == 1560 && Info.Stride == 2640 && Info.Bytes == Bytes);
    CHECK(Info.Layout == MtkIspRawPacked10 && Info.Order == MtkIspBayerBggr && Info.BlackLevel == 64 && Info.WhiteLevel == 1023);
    CHECK(Info.HasFlash && Info.FlashMaxMs == HUB_FLASH_MAX_MS && Info.FrameInterval100ns > 0 && Info.InitialLines > 0);
    CHECK(Itf.Query(Ctx, MTK_CAMERA_SLOT_FRONT, &Info) == STATUS_NO_SUCH_DEVICE);
    CHECK(Itf.Query(Ctx, MTK_CAMERA_SLOT_AUX_REAR, &Info) == STATUS_NO_SUCH_DEVICE);
    CHECK(Itf.Query(Ctx, MTK_CAMERA_SLOTS, &Info) == STATUS_INVALID_PARAMETER);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_FRONT, ReadyCb, &ReadyCalls, &Front) == STATUS_NO_SUCH_DEVICE && !Front);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS && Rear);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Again) == STATUS_DEVICE_BUSY && !Again);
    CHECK(Itf.Start(Rear) == STATUS_DEVICE_NOT_READY);   /* open client awaiting hub D0 */
    CHECK(!Ctx->Starts && AllLow() && !CamDomainOn());

    I = ReadyCalls;
    FirstFlush = Flushes;
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Record()->Reason == MtkCameraHubDiagD0Entry && AllLow());
    CHECK(ReadyCalls == I + 1 && Flushes == FirstFlush);   /* ready without a hive flush */

    /* Torch and timed flash on the rear slot. */
    CHECK(Itf.SetFlash(Rear, TRUE, 0) == STATUS_SUCCESS && Line[MtkHubLineFlash] == 1 && !Timer->Armed);
    CHECK(Itf.SetFlash(Rear, FALSE, 0) == STATUS_SUCCESS && Line[MtkHubLineFlash] == 0);
    CHECK(Itf.SetFlash(Rear, TRUE, HUB_FLASH_MAX_MS + 1) == STATUS_INVALID_PARAMETER && Line[MtkHubLineFlash] == 0);
    CHECK(Itf.SetFlash(Rear, TRUE, 300) == STATUS_SUCCESS && Line[MtkHubLineFlash] == 1);
    CHECK(Timer->Armed && Timer->Due == WDF_REL_TIMEOUT_IN_MS(300));
    FireTimer();
    CHECK(Work->Queued && Line[MtkHubLineFlash] == 1);
    RunWork();
    CHECK(Line[MtkHubLineFlash] == 0 && !Ctx->FlashTimed);

    /* Successful stage records are visible before hardware access without
     * forcing a synchronous SYSTEM-hive flush. */
    FirstWrite = Writes;
    FirstFlush = Flushes;
    WatchLease = 1; StageAtLease = 0;
    *Cr(MtkCamSeninf, 0x2d30) = (1560u << 16) | 2104u;
    *Cr(MtkCamCamsv, 0x168) = (2104u << 16) | 1561u;
    S = Itf.Start(Rear);
    CHECK(S == STATUS_SUCCESS);
    CHECK(StageAtLease == MtkCameraHubStageCoreBase + MtkHubStageSocPower);
    CHECK(Ctx->BufferCount == HUB_BUFFERS && Ctx->BufferBytes == ((Bytes + MTK_CAM_FRAME_HEADER_BYTES + 4095u) & ~4095u) && BufferLive == HUB_BUFFERS);
    CHECK(Record()->BufferCount == HUB_BUFFERS && (Record()->StageMask & (1u << MtkCameraHubStageBuffers)));
    {
        static const uint8_t Order[] = {MtkHubStageSocPower, MtkHubStageSensorOpen, MtkHubStageExposure,
            MtkHubStageRoute, MtkHubStageCapture, MtkHubStageStreamOn, MtkHubStageFirstFrame, MtkHubStageStreaming};
        CHECK(Writes == FirstWrite + sizeof(Order) + 1 && Flushes == FirstFlush && RegisterWrites == 0);
        for (I = 0; I < sizeof(Order); I++)
            CHECK(WriteReason[(FirstWrite + I) % 256] == MtkCameraHubDiagStage &&
                  WriteStage[(FirstWrite + I) % 256] == (uint32_t)MtkCameraHubStageCoreBase + Order[I]);
        CHECK(WriteReason[(FirstWrite + sizeof(Order)) % 256] == MtkCameraHubDiagStart);
    }
    CHECK(Record()->Reason == MtkCameraHubDiagStart && (Record()->StageMask >> MtkCameraHubStageFrame & 1));
    const MTK_CAMERA_HUB_DIAG_EVENT *Sizes = Record()->Events;
    CHECK(Sizes[(Record()->EventCount - 3u) % MTK_CAMERA_HUB_DIAG_EVENTS].Kind == MtkCameraHubEventGeometry);
    CHECK(Sizes[(Record()->EventCount - 3u) % MTK_CAMERA_HUB_DIAG_EVENTS].Value == (1560u << 16 | 2104u));
    CHECK(Sizes[(Record()->EventCount - 2u) % MTK_CAMERA_HUB_DIAG_EVENTS].Kind == MtkCameraHubEventGeometry);
    CHECK(Sizes[(Record()->EventCount - 2u) % MTK_CAMERA_HUB_DIAG_EVENTS].Value == (2104u << 16 | 1561u));
    CHECK((Record()->StageMask >> (MtkCameraHubStageCoreBase + MtkHubStageStreaming)) & 1);
    CHECK(Ctx->ActiveSlot == 0 && Muxed[0] && Regs[0][0x0100] == 1 && CamDomainOn());
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);  /* already streaming */
    CHECK(!M.Hang);

    /* Frames reach the client from the DPC. */
    I = ReadyCalls;
    CHECK(SimulateFrame());
    CHECK(ReadyCalls == I + 1 && ReadyIrqlOk);
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS);
    CHECK(F.Data && F.Data[0] == 0x3C && F.Data[F.Bytes - 1] == 0x3C && F.Bytes == Bytes);
    CHECK(F.Sequence == 2 && F.Dropped == 0);   /* the frame after the one the start waited for */
    CHECK(F.Data == Ctx->BufferVa[F.Index]);
    Itf.ReleaseFrame(Rear, F.Index);
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_NO_MORE_ENTRIES);
    CHECK(SimulateFrame());
    Irql = DISPATCH_LEVEL;  /* clients may acquire and release from their DPC */
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS);
    Itf.ReleaseFrame(Rear, F.Index);
    Irql = PASSIVE_LEVEL;
    CHECK(Itf.SetExposure(Rear, 1000, 2048) == STATUS_SUCCESS);

    /* The line is level triggered: VS1 alone has no event, but the status
     * read acknowledged it, so it is claimed without a DPC. An empty status
     * is not ours. */
    I = Dpcs;
    CHECK(RunIsr(1u << 0) && !FrameDpc->DpcQueued && *Cr(MtkCamCamsv, 0x1C) == 0);
    CHECK(!RunIsr(0) && !FrameDpc->DpcQueued && Dpcs == I);

    /* Synthetic RAW10 pairs have the strongest contrast at position 512. */
    CHECK(LensWrites == 0 && Ctx->Lens == HUB_DW9714);
    WdfWaitLockAcquire(Ctx->Control, NULL);
    CHECK(HubLensMove(Ctx, 1024) != 0 && LensWrites == 0);
    for (unsigned Frame = 0; Frame < 30 && !Ctx->FocusDone; ++Frame) {
        UCHAR *Raw = Ctx->BufferVa[0];
        ULONG Stride = Ctx->Hub.Stream.Stride;
        for (ULONG Y = Ctx->Hub.Stream.Height / 4; Y < 3 * Ctx->Hub.Stream.Height / 4; Y += 8) {
            for (ULONG X = (Ctx->Hub.Stream.Width / 4) & ~3U; X < 3 * Ctx->Hub.Stream.Width / 4; X += 8) {
                UCHAR *Group = Raw + (SIZE_T)Y * Stride + (X / 4) * 5;
                Group[0] = LensPosition == 512 ? 200 : 100;
                Group[1] = Group[2] = 0;
                Group[3] = 4;
            }
        }
        HubFocusFrame(Ctx, Raw);
    }
    CHECK(Ctx->FocusDone && LensPosition == 512 && LensWrites == 8);
    WdfWaitLockRelease(Ctx->Control);

    /* Removal is refused while a client holds the interface. */
    CHECK(Pnp.EvtDeviceQueryRemove(Dev) == STATUS_SUCCESS);
    Itf.Header.InterfaceReference(Itf.Header.Context);
    CHECK(Pnp.EvtDeviceQueryRemove(Dev) == STATUS_DEVICE_BUSY);
    CHECK(Record()->Reason == MtkCameraHubDiagQueryRemove && Flushes == 0);
    Itf.Header.InterfaceDereference(Itf.Header.Context);

    /* An unreadable status masks the CAMSV source and reports the error. */
    I = Ctx->Hub.Errors;
    CHECK(RunIsr(0xFFFFFFFFu) && *Cr(MtkCamCamsv, 0x18) == 0 && FrameDpc->DpcQueued);
    RunDpcs();
    CHECK(Ctx->Hub.Errors == I + 1 && Ctx->OutputFault == HubOutputProgressLost);
    Irql = DISPATCH_LEVEL;
    CHECK(WdfDpcEnqueue(FrameDpc));
    Irql = PASSIVE_LEVEL;
    RunDpcs();
    CHECK(Ctx->Hub.Errors == I + 1);

    /* Stop powers everything down. The CAMSV interrupt is masked and the
     * ISR fenced before its clocks go. */
    FirstFlush = Flushes;
    I = DpcFlushes;
    unsigned FencesBefore = Fences;
    CHECK(Itf.Stop(Rear) == STATUS_SUCCESS);
    CHECK(DpcFlushes == I + 1 && Ctx->ActiveSlot == -1 && AllLow() && !CamDomainOn() && !SpmEntered);
    CHECK(Flushes == FirstFlush);
    CHECK(Fences == FencesBefore + 1 && FenceStreaming == 0 && FenceIntEn == 0);
    /* Not capturing: the unclocked CAMSV is not read and the line is not ours. */
    CHECK(!RunIsr(1u << 6) && !FrameDpc->DpcQueued && !M.Hang);
    *Cr(MtkCamCamsv, 0x1C) = 0;
    CHECK(LensPosition == 128 && LensWrites == 9);
    CHECK(Record()->Reason == MtkCameraHubDiagStop);
    I = ReadyCalls;
    CHECK(!SimulateFrame() && ReadyCalls == I);
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_NO_MORE_ENTRIES);

    /* No packets: the start fails, records the registers and unwinds. */
    M.SensorPort = -1;
    S = Itf.Start(Rear);
    CHECK(S == STATUS_DEVICE_NOT_CONNECTED && RegisterWrites == 1);
    CHECK(Record()->Reason == MtkCameraHubDiagStartFailed && Record()->FailStatus == (uint32_t)S);
    CHECK(Record()->Reason == MtkCameraHubDiagStartFailed && Flushes == 0);
    CHECK((Register(0x1000616C) >> 23 & 1) && (Register(0x1A092134) & 1));
    CHECK(Register(0x1A006A00) == 0xF && Register(0x1A006ADC) == 0);
    CHECK(Ctx->ActiveSlot == -1 && AllLow() && !CamDomainOn() && !SpmEntered && !M.Hang);

    /* Streaming through D0 exit, with a TG that never goes idle: recorded,
     * stopped, then usable again after D0 entry. */
    M.SensorPort = 1;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    CHECK(SimulateFrame() && Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS);
    FencesBefore = Fences;
    M.TgBusyUs = 1000000000u;
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    M.TgBusyUs = 0;
    CHECK(Ctx->ActiveSlot == -1 && AllLow() && !CamDomainOn() && Record()->Reason == MtkCameraHubDiagD0Exit);
    CHECK((Record()->SocStage >> 8) == (((uint32_t)MtkCamTimeout << 8) | MtkCamStageStop));
    CHECK(Fences == FencesBefore + 1 && FenceStreaming == 0 && !Ctx->IrqLive);
    Itf.ReleaseFrame(Rear, F.Index);
    ULONG StartsBeforeResume = Ctx->Starts;
    CHECK(Itf.Start(Rear) == STATUS_DEVICE_NOT_READY);
    CHECK(Ctx->Starts == StartsBeforeResume && AllLow() && !CamDomainOn());
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && Ctx->ActiveSlot == 0);
    CHECK(SimulateFrame() && Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS);   /* held over Close */
    CHECK(Itf.SetFlash(Rear, TRUE, 0) == STATUS_SUCCESS && Line[MtkHubLineFlash] == 1);
    Itf.Close(Rear);
    CHECK(Ctx->ActiveSlot == -1 && AllLow() && !Ctx->Clients[0].Open && !Ctx->Clients[0].Ready);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    for (I = 0; I < 12; I++) {   /* every buffer cycles back after Close */
        CHECK(SimulateFrame());
        CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS);
        Itf.ReleaseFrame(Rear, F.Index);
    }
    CHECK(Ctx->Hub.NoBuffer == 0);
    Itf.Close(Rear);
    CHECK(Ctx->Opens == 2 && Ctx->Closes == 2 && Record()->Opens == 2 && Record()->Closes == 2);

    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS);
    CHECK(!Leaks() && Record()->Reason == MtkCameraHubDiagRelease && !M.Hang);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    CHECK(SpmViolations == 0);
}

static void TestGpioStartupFailures(void)
{
    for (unsigned I = 0; I < HUB_BASE_GPIO; ++I) {
        Fresh();
        Resources(HUB_BASE_GPIO, 0, 0);
        FailOpenId = 0x200 + I;
        CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_OBJECT_NAME_NOT_FOUND);
        CHECK(GpioOpens == I && GpioWrites == I && !I2cOpens && !ClockPins && !Leaks());
        CHECK(Record()->FailStage == MtkCameraHubStageTargets && Record()->EventCount == 1);
        CHECK(Record()->Events[0].Kind == MtkCameraHubEventTarget && Record()->Events[0].Detail == 16 + I);

        Fresh();
        Resources(HUB_BASE_GPIO, 0, 0);
        FailFirstWrite = (int)I;
        CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_IO_TIMEOUT);
        CHECK(GpioOpens == I + 1 && GpioWrites == I && !I2cOpens && !ClockPins && !Leaks());
        CHECK(Record()->FailStage == MtkCameraHubStageTargets && Record()->EventCount == 1);
        CHECK(Record()->Events[0].Kind == MtkCameraHubEventTarget && Record()->Events[0].Detail == 16 + I);
        CHECK(Record()->Events[0].Status == (uint32_t)STATUS_IO_TIMEOUT);
        CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    }
}

static void FocusFrames(PMTK_CAMERA_CLIENT Rear, unsigned Count)
{
    for (unsigned I = 0; I < Count; ++I) {
        MTK_CAMERA_FRAME Frame;
        CHECK(SimulateFrame());
        CHECK(Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS);
        Itf.ReleaseFrame(Rear, Frame.Index);
    }
}

static void TestRefocus(void)
{
    PMTK_CAMERA_CLIENT Rear;
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    SceneFocus = 512; SceneHigh = 200; SceneLow = 100;
    FocusFrames(Rear, 60);
    CHECK(Ctx->FocusDone && LensPosition == 512 && LensWrites == 8);
    SceneFocus = 768;
    FocusFrames(Rear, 7);
    CHECK(LensPosition == 512 && LensWrites == 8);
    SceneFocus = 512;
    FocusFrames(Rear, 3);
    SceneFocus = 768;
    CHECK(Itf.SetFlash(Rear, 1, 50) == STATUS_SUCCESS);
    FocusFrames(Rear, 10);
    CHECK(LensWrites == 8);
    CHECK(Itf.SetFlash(Rear, 0, 0) == STATUS_SUCCESS);
    FocusFrames(Rear, 65);
    CHECK(Ctx->FocusDone && LensPosition == 768 && LensWrites == 16);
    /* Dimming and a flat scene must not cause repeated sweeps. */
    SceneHigh = SceneLow = 64;
    FocusFrames(Rear, 12);
    CHECK(LensWrites == 16);
    SceneHigh = SceneLow = 100;
    FocusFrames(Rear, 100);
    CHECK(Ctx->FocusDone && LensPosition == 768 && LensWrites == 24);
    /* A failed move after a successful lock is not retried every frame. */
    SceneHigh = 210;
    FocusFrames(Rear, 60);
    SceneFocus = 384;
    FailLens = 1;
    FocusFrames(Rear, 48);
    CHECK(Ctx->FocusFailed && LensWrites == 25 && LensPosition == 768);
    FailLens = 0;
    CHECK(Itf.Stop(Rear) == STATUS_SUCCESS && LensPosition == 128);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && !Ctx->FocusFailed);
    FocusFrames(Rear, 35);
    CHECK(Ctx->FocusDone && LensPosition == 384);
    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestLensCompatibility(void)
{
    PMTK_CAMERA_CLIENT Rear;
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    /* Optional lens targets cannot prevent streaming. */
    FailOpenId = 0x105;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    for (unsigned Index = 0; Index < 6; ++Index) {
        MTK_CAMERA_FRAME Frame;
        CHECK(SimulateFrame());
        CHECK(Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS);
        Itf.ReleaseFrame(Rear, Frame.Index);
    }
    CHECK(!LensWrites && Ctx->FocusDone && !Ctx->LensMoved);
    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    /* Original five-connection firmware still supports imaging. */
    Res.D[Res.Count - 4] = Res.D[Res.Count - 2];
    Res.D[Res.Count - 3] = Res.D[Res.Count - 1];
    Res.Count -= 2;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(I2cOpens == 5 && !LensWrites);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    WdfWaitLockAcquire(Ctx->Control, NULL);
    const MTK_SENSOR_DESC *Saved = Ctx->Hub.Sensor[0].Desc;
    for (unsigned I = 0; I < MTK_SENSOR_CANDIDATES; ++I) {
        const MTK_SENSOR_DESC *Candidate = MtkSensorCandidate(0, I);
        if (Candidate && Candidate->Id == OV13855_SENSOR_ID) Ctx->Hub.Sensor[0].Desc = Candidate;
    }
    Ctx->Lens = HubLensAddress(Ctx->Hub.Sensor[0].Desc->Id);
    CHECK(Ctx->Lens == HUB_CN3969 && !HubLensAddress(0));
    CHECK(HubLensMove(Ctx, 683) == 0 && LensInit == 3 && LensWrites == 4 && LensPosition == 683);
    CHECK(HubLensMove(Ctx, 511) == 0 && LensWrites == 5 && LensPosition == 511);
    WdfWaitLockRelease(Ctx->Control);
    /* Reacquire on the other stock actuator without repeating its setup. */
    Ctx->FocusDone = TRUE;
    Ctx->FocusReference = 32000;
    Ctx->FocusCooldown = Ctx->FocusWait = 0;
    SceneFocus = 256; SceneHigh = 210; SceneLow = 100;
    FocusFrames(Rear, 65);
    CHECK(Ctx->FocusDone && LensPosition == 256 && LensInit == 3 && LensWrites == 13);
    WdfWaitLockAcquire(Ctx->Control, NULL);
    Ctx->Hub.Sensor[0].Desc = Saved;
    CHECK(HubLensMove(Ctx, 255) != 0 && LensWrites == 13);
    Ctx->Lens = HUB_DW9714;
    FailLens = 1;
    CHECK(HubLensMove(Ctx, 512) != 0 && LensPosition == 256);
    WdfWaitLockRelease(Ctx->Control);
    CHECK(Itf.Stop(Rear) == STATUS_SUCCESS && AllLow());
    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestPrepareFailures(void)
{
    MTK_CAMERA_SENSOR_INFO Info;
    PMTK_CAMERA_CLIENT C = NULL;

    /* A memory window at an unknown base. */
    Fresh();
    Resources(HUB_BASE_GPIO, 1, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(Record()->Reason == MtkCameraHubDiagPrepareFailed && Record()->FailStatus == (uint32_t)STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(Record()->Reason == MtkCameraHubDiagPrepareFailed && Flushes == 0);
    CHECK(!Leaks());
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    CHECK(Itf.Query(Ctx, 0, &Info) == STATUS_DEVICE_NOT_READY);
    CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &C) == STATUS_DEVICE_NOT_READY && !C);

    /* One GPIO line missing, and two interrupts. */
    Fresh();
    Resources(HUB_BASE_GPIO - 1, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_CONFIGURATION_ERROR && !Leaks());
    CHECK(Record()->GpioCount == HUB_BASE_GPIO - 1);
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 1);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_CONFIGURATION_ERROR && !Leaks());

    /* No SPM provider: lines already driven low, everything closed. */
    Fresh();
    NoSpm = 1;
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_NOT_READY);
    CHECK(Line[0] == 0 && Line[HUB_BASE_GPIO - 1] == 0 && !Leaks());
    CHECK(Record()->Reason == MtkCameraHubDiagPrepareFailed && Record()->FailStage == MtkCameraHubStageLease);
    CHECK(Record()->Reason == MtkCameraHubDiagPrepareFailed && Flushes == 0);
    CHECK(Record()->LeaseStatus == (uint32_t)STATUS_DEVICE_NOT_READY);

    /* The provider refuses the interface. */
    Fresh();
    SpmQueryFails = 1;
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_NOT_SUPPORTED && !Leaks());
    CHECK(Record()->Events[0].Kind == MtkCameraHubEventLease || Record()->EventCount >= 1);

    /* An I2C target that will not open. */
    Fresh();
    FailOpenId = 0x102;
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_OBJECT_NAME_NOT_FOUND && !Leaks());
    CHECK(Record()->EventCount == 1 && Record()->Events[0].Kind == MtkCameraHubEventTarget &&
          Record()->Events[0].Detail == 2);

    /* No sensor answers: the hub still starts; Query reports the slots empty. */
    Fresh();
    RearSensor = 0;
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Ctx->BufferCount == 0 && BufferLive == 0 && AllLow() && !CamDomainOn());
    CHECK(Itf.Query(Ctx, 0, &Info) == STATUS_NO_SUCH_DEVICE && Itf.Query(Ctx, 1, &Info) == STATUS_NO_SUCH_DEVICE);
    CHECK((Record()->Slots[0].Probe & 0xFF) == 0 && (Record()->Slots[1].Probe & 0xFF) == 0);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestSpmAcquireBusy(void)
{
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    SpmLeased = 1; /* Model an existing CAM owner at the provider. */
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_BUSY);
    CHECK(Record()->Reason == MtkCameraHubDiagPrepareFailed &&
          Record()->FailStage == MtkCameraHubStageLease &&
          Record()->FailStatus == (uint32_t)STATUS_DEVICE_BUSY);
    CHECK(!Ctx->Token && !Ctx->LeaseHeld && !Ctx->SpmQueried && !Ctx->SpmTarget);
    CHECK(SpmLeased && !SpmRefs && !OpenTargets());
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && SpmLeased);

    SpmLeased = 0; /* The previous owner releases its token. */
    CHECK(!Leaks());
    GpioOpens = GpioWrites = I2cOpens = ClockPins = 0;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Ctx->LeaseHeld && Ctx->Token == Token && SpmLeased && SpmRefs == 1);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestSpmIdleToken(void)
{
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(HubReleasePowerToken(Ctx) == STATUS_SUCCESS);
    CHECK(!Ctx->LeaseHeld && !Ctx->Token && !SpmLeased);
    CHECK(Ctx->SpmQueried && Ctx->SpmTarget && SpmRefs == 1);
    CHECK(HubAcquirePowerToken(Ctx) == STATUS_SUCCESS && Ctx->LeaseHeld && SpmLeased);
    CHECK(HubAcquirePowerToken(Ctx) == STATUS_SUCCESS && SpmRefs == 1);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestSpmReleaseFailure(void)
{
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    SpmReleaseFails = 1;
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_DEVICE_BUSY);
    CHECK(Ctx->LeaseHeld && Ctx->SpmQueried && Ctx->SpmTarget && Ctx->Token == Token);
    CHECK(SpmLeased && SpmRefs == 1);
    CHECK(Record()->Reason == MtkCameraHubDiagRelease && Record()->FailStage == MtkCameraHubStageLease);
    CHECK(Record()->FailStatus == (uint32_t)STATUS_DEVICE_BUSY);

    WDFIOTARGET OldSpmTarget = Ctx->SpmTarget;
    SpmQueryFails = 1;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_DEVICE_BUSY);
    CHECK(Ctx->SpmTarget == OldSpmTarget && Ctx->SpmQueried && Ctx->LeaseHeld);
    CHECK(Ctx->Spm.Release == SpmRelease && SpmRefs == 1 && SpmLeased);
    CHECK(Record()->Reason == MtkCameraHubDiagPrepareFailed && Record()->FailStatus == (uint32_t)STATUS_DEVICE_BUSY);

    SpmReleaseFails = SpmQueryFails = 0;
    GpioOpens = GpioWrites = I2cOpens = ClockPins = 0;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Ctx->LeaseHeld && Ctx->SpmQueried && SpmRefs == 1 && SpmLeased);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    CHECK(!Ctx->LeaseHeld && !Ctx->SpmQueried && !Ctx->SpmTarget && !Ctx->Token);
}

static void TestDeferredBuffers(void)
{
    PMTK_CAMERA_CLIENT Rear = NULL;
    MTK_CAMERA_SENSOR_INFO Info;
    MTK_CAMERA_FRAME Frame;
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    BufferLimit = 0;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Query(Ctx, 0, &Info) == STATUS_SUCCESS && Info.Bytes);
    CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    CHECK(!Ctx->BuffersReserved && !BufferLive && BufferAttempts == 1 && !Ctx->BufferCount);
    for (unsigned N = 0; N < MTK_HUB_BUFFERS_MIN; ++N) {
        BufferLimit = N;
        unsigned Before = BufferAttempts;
        CHECK(Itf.Start(Rear) == STATUS_INSUFFICIENT_RESOURCES);
        CHECK(BufferAttempts == Before + N + 1 && !BufferLive && !Ctx->Hub.BufferCount);
        CHECK(Record()->FailStage == MtkCameraHubStageBuffers && !CamDomainOn() && AllLow());
        unsigned Last = (Record()->EventCount - 1u) % MTK_CAMERA_HUB_DIAG_EVENTS;
        CHECK(Record()->Events[Last].Kind == MtkCameraHubEventBuffers && Record()->Events[Last].Detail == N);
        CHECK(Record()->Events[Last].Value >= Info.Bytes + MTK_CAM_FRAME_HEADER_BYTES);
        CHECK(!Ctx->Hub.Streaming && Ctx->ActiveSlot == -1 && Ctx->CoreReady);
    }
    BufferLimit = MTK_HUB_BUFFERS_MIN;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && BufferLive == MTK_HUB_BUFFERS_MIN);
    CHECK(!Ctx->BuffersReserved && Ctx->Hub.BufferCount == MTK_HUB_BUFFERS_MIN && Ctx->BufferCount == BufferLive);
    CHECK(MtkCamHubClearBuffers(&Ctx->Hub) == MtkHubInvalid);
    unsigned Attempts = BufferAttempts;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && BufferAttempts == Attempts);
    for (unsigned N = 0; N < 12; ++N) {
        CHECK(SimulateFrame() && Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS);
        CHECK(Frame.Bytes == Info.Bytes && Frame.Index < MTK_HUB_BUFFERS_MIN);
        if (N < 11) Itf.ReleaseFrame(Rear, Frame.Index);
    }
    CHECK(Itf.Stop(Rear) == STATUS_SUCCESS && MtkCamHubHeld(&Ctx->Hub) == 1);
    CHECK(MtkCamHubClearBuffers(&Ctx->Hub) == MtkHubBusy && BufferLive == BufferLimit);
    CHECK(Frame.Data[0] == 0x3C && Frame.Data[Frame.Bytes - 1] == 0x3C);
    Itf.ReleaseFrame(Rear, Frame.Index);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && BufferAttempts == Attempts);
    Itf.Close(Rear);
    CHECK(!BufferLive && !Ctx->BufferCount && !Ctx->Hub.BufferCount && !Ctx->Hub.BufferBytes);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestFirmwareDmaPool(void)
{
    for (unsigned Case = PoolValid; Case <= PoolRangesFail; ++Case) {
        Fresh();
        Resources(HUB_BASE_GPIO, 0, 0);
        PoolReply = Case;
        BufferLimit = Case == PoolMapFail ? HUB_BUFFERS : 0;
        CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
        CHECK(DmaPoolQueries == 1 && !FirmwareRanges);
        const int Accepted = Case == PoolValid || Case == PoolUnchecked;
        CHECK(FirmwareMapAttempts == (Accepted || Case == PoolMapFail));
        CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);

        PMTK_CAMERA_CLIENT Rear = NULL;
        CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
        if (Accepted) {
            /* The reservation stays untouched until the first stream. */
            CHECK(Ctx->DmaPool == FirmwarePool && Ctx->DmaPoolBase == FirmwareBase);
            CHECK(!Ctx->BufferCount && !Ctx->BuffersReserved && !BufferAttempts && !BufferLive);
            CHECK(FirmwarePool[0] == 0xEE);
            CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
            CHECK(Ctx->BuffersFromFirmware && Ctx->BuffersReserved && !BufferAttempts && !BufferLive);
            CHECK(Ctx->BufferCount == MTK_HUB_BUFFERS_MIN);
            CHECK(Ctx->BufferVa[3][0] == 0 && Ctx->BufferVa[3][Ctx->BufferBytes - 1] == 0);
            for (ULONG I = 0; I < Ctx->BufferCount; ++I) {
                CHECK(Ctx->BufferPa[I].QuadPart == FirmwareBase + I * Ctx->BufferBytes);
                CHECK(Ctx->BufferVa[I] == FirmwarePool + I * Ctx->BufferBytes);
            }
            MTK_CAMERA_FRAME Frame;
            CHECK(SimulateFrame() && Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS);
            CHECK(Frame.Data == Ctx->BufferVa[Frame.Index] && Frame.Data[Frame.Bytes - 1] == 0x3C);
            Itf.ReleaseFrame(Rear, Frame.Index);
            Itf.Close(Rear);
            CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
            CHECK(Ctx->BufferCount == MTK_HUB_BUFFERS_MIN && Ctx->DmaPool == FirmwarePool);
            CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
            CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
            CHECK(Itf.Start(Rear) == STATUS_SUCCESS && !BufferAttempts);
        } else if (Case == PoolMapFail) {
            CHECK(!Ctx->DmaPool && !Ctx->BuffersFromFirmware && Ctx->BufferCount == HUB_BUFFERS);
            CHECK(Itf.Start(Rear) == STATUS_SUCCESS && BufferAttempts == HUB_BUFFERS);
        } else {
            CHECK(!Ctx->DmaPool && !Ctx->BufferCount && !Ctx->BuffersFromFirmware);
            CHECK(Itf.Start(Rear) == STATUS_INSUFFICIENT_RESOURCES && !CamDomainOn());
        }
        Itf.Close(Rear);
        CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
        CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    }
}

/* The real rear fault first reported RCNT=2 and FBC_CNT=2. Reject the
 * same discrepancy before this driver can turn on the producer. */
static void TestFirstDmaSubmission(void)
{
    PMTK_CAMERA_CLIENT Rear = NULL;
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    M.DuplicateArm = 1;
    CHECK(Itf.Start(Rear) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(Ctx->Hub.FailedStage == MtkHubStageCapture && Ctx->Hub.Soc.FailedStage == MtkCamStageCamsvPrime);
    CHECK(Ctx->Hub.Published == 0 && Ctx->Starts == 1 && !CamDomainOn() && AllLow() && !M.Hang);
    unsigned Samples = 0;
    for (unsigned I = 0; I < MTK_CAMERA_HUB_DIAG_EVENTS; ++I) {
        const MTK_CAMERA_HUB_DIAG_EVENT *Event = &Record()->Events[I];
        if (Event->Kind == MtkCameraHubEventFbcStartup && Event->Detail == MtkCamFbcAfterArm) {
            CHECK(Event->Value == 0x00020002u);
            ++Samples;
        }
    }
    CHECK(Samples == 1);
    M.DuplicateArm = 0;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && Ctx->Hub.Published == 1 && !M.Hang);
    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestOutputRetry(void)
{
    PMTK_CAMERA_CLIENT Rear = NULL;
    MTK_CAMERA_FRAME F;
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    DroppedOutput = 1;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    CHECK(Ctx->Starts == 2 && Ctx->StartFailures == 1 && !M.Hang);
    CHECK(Ctx->StreamedSlots == 1 && !Ctx->StartingSlotBit);
    unsigned Retries = 0;
    for (unsigned I = 0; I < MTK_CAMERA_HUB_DIAG_EVENTS; ++I) {
        const MTK_CAMERA_HUB_DIAG_EVENT *Event = &Record()->Events[I];
        if (Event->Kind == MtkCameraHubEventCamsv && Event->Detail == 1) {
            CHECK(Event->Value == MTK_CAM_SV_IMGO_ERROR);
            ++Retries;
        }
    }
    CHECK(Retries == 1);
    if (Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS) {
        CHECK(F.Sequence == 1 && F.Bytes == 2640u * 1560u);
        Itf.ReleaseFrame(Rear, F.Index);
    } else CHECK(0);
    CHECK(Itf.Stop(Rear) == STATUS_SUCCESS);
    DroppedOutput = 3;
    CHECK(Itf.Start(Rear) == STATUS_IO_TIMEOUT);
    CHECK(DroppedOutput == 1 && Ctx->Starts == 4 && Ctx->StartFailures == 3);
    CHECK(!Ctx->Hub.Soc.PowerStarted && Ctx->IrqHead == Ctx->IrqTail && !Ctx->IrqFault && !M.Hang && AllLow());
    DroppedOutput = 0;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && SimulateFrame());
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS);
    uint64_t Last = F.Sequence;
    Itf.ReleaseFrame(Rear, F.Index);
    ULONG Before = Ctx->Starts;
    /* If the next frame completes, there is no power cycle. */
    CamsvSof(); Raise(0);
    Raise(1u << 16);
    CHECK(Ctx->OutputFault);
    CamsvDone(); Raise(0);
    CHECK(SimulateFrame() && !Ctx->OutputFault);
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS && F.Sequence > Last && Ctx->Starts == Before);
    Last = F.Sequence;
    Itf.ReleaseFrame(Rear, F.Index);
    CHECK(Itf.SetExposure(Rear, 700, 2048) == STATUS_SUCCESS);
    CamsvSof(); Raise(0);
    ULONG Wake = ReadyCalls;
    Raise(1u << 16);
    CHECK(ReadyCalls == Wake + 1);
    /* No DONE arrives for the broken frame. A DISPATCH_LEVEL caller
     * cannot run the recovery or wait for fresh pixels. */
    Irql = DISPATCH_LEVEL;
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_NO_MORE_ENTRIES && Ctx->Starts == Before);
    Irql = PASSIVE_LEVEL;
    DroppedOutput = 1;
    NTSTATUS Recovered = Itf.AcquireFrame(Rear, &F);
    CHECK(Recovered == STATUS_SUCCESS && Ctx->Starts == Before + 1 && !DroppedOutput);
    if (Recovered == STATUS_SUCCESS) {
        CHECK(F.Sequence > Last && F.Bytes == 2640u * 1560u);
        CHECK(Ctx->Hub.Sensor[0].Lines == 700 && Ctx->Hub.Sensor[0].Gain == 128);
        Itf.ReleaseFrame(Rear, F.Index);
    }
    DroppedOutput = 0;
    CHECK(SimulateFrame() && !M.Hang);
    /* A second complete stall in the same stream is a bounded failure.
     * The next explicit start gets a clean engine and live interrupt. */
    CamsvSof(); Raise(0); Raise(1u << 16);
    DroppedOutput = 1;
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_IO_TIMEOUT);
    CHECK(Ctx->Starts == Before + 1 && AllLow() && !M.Hang && !Ctx->OutputFault);
    CHECK(!FrameDpc->DpcQueued && Ctx->IrqHead == Ctx->IrqTail && !Ctx->IrqFault && !CamDomainOn());
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && !Ctx->Restarted && Ctx->SequenceBase == 0);
    CHECK(Itf.AcquireFrame(Rear, &F) == STATUS_SUCCESS && F.Sequence == 1);
    Itf.ReleaseFrame(Rear, F.Index);
    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestNoFrames(void)
{
    PMTK_CAMERA_CLIENT Rear = NULL;
    NTSTATUS S;
    /* Packets arrive but no frame. */
    Fresh();
    FramesOnWait = 0;
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    InterruptAtTimeout = 1;
    S = Itf.Start(Rear);
    InterruptAtTimeout = 0;
    CHECK(!FrameDpc->DpcQueued && Ctx->IrqHead == Ctx->IrqTail && !Ctx->IrqFault && !Ctx->IrqDrain && !Ctx->FrameEvent.Signaled);
    CHECK(S == STATUS_IO_TIMEOUT && RegisterWrites == 1 && RegisterSets == 1 && Register(0x1A006ADC) != 0);
    CHECK(Record()->Reason == MtkCameraHubDiagStartFailed && AllLow() && !CamDomainOn() && !M.Hang);
    CHECK(Record()->FailStage == MtkCameraHubStageCoreBase + MtkHubStageFirstFrame);
    CHECK(Record()->Slots[0].Route >> 24 == 1 && (Record()->Capture & 0xFF) == 0);
    FramesOnWait = 1;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS && RegisterWrites == 1);
    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

/* ---- ISR and DPC interleavings ------------------------------------------------------------ */

static PMTK_CAMERA_CLIENT Streamer;
static uint64_t LastSequence;
/* The start of a frame, and its end after the DMA wrote Value, up to the ISR. */
static void Sof(void) { CamsvSof(); RunIsr(0); }
static void Done(uint8_t Value)
{
    BUFFER B = BufferByPa(M.Latched);
    CHECK(B.Va);
    if (B.Va) memset(B.Va, Value, B.Bytes);
    CamsvDone(); RunIsr(0);
}
static void DoneB(void) { Done(0xB2); }
static void QueuedDpc(void) { if (FrameDpc->DpcQueued) RunDpc(); }
/* The client gets the next frame, once, from the buffer its DMA wrote. */
static void Take(uint8_t Value)
{
    MTK_CAMERA_FRAME F;
    NTSTATUS S = Itf.AcquireFrame(Streamer, &F);
    CHECK(S == STATUS_SUCCESS);
    if (S != STATUS_SUCCESS) return;
    CHECK(F.Data[0] == Value && F.Data[F.Bytes - 1] == Value && F.Dropped == 0);
    CHECK(!LastSequence || F.Sequence == LastSequence + 1);
    LastSequence = F.Sequence;
    Itf.ReleaseFrame(Streamer, F.Index);
    CHECK(Itf.AcquireFrame(Streamer, &F) == STATUS_NO_MORE_ENTRIES);
}

enum { SofInDoneDpc, DoneInSofDpc, DoneDpcInSofIsr, SofDpcInDoneIsr, Interleavings };
/* Frame A ends and frame B starts and ends with one routine slipped into
 * another after its At-th interlocked operation; frames C and D follow.
 * Every interrupt is handled exactly once: each frame reaches the client
 * once, in order, from the buffer the DMA wrote it to. Returns whether the
 * slip happened (At is within the routine). */
static int Interleave(int Kind, int At)
{
    uint32_t Sofs, Dones, Discarded, Resyncs, Ready;
    unsigned Before = Failures, V;
    int Slipped;

    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Streamer) == STATUS_SUCCESS);
    CHECK(Itf.Start(Streamer) == STATUS_SUCCESS);
    FramesOnWait = 0;
    LastSequence = 0;
    Take(0x3C);   /* the frame the start waited for */
    Sofs = Ctx->Hub.Sofs; Dones = Ctx->Hub.Dones; Discarded = Ctx->Hub.Discarded; Resyncs = Ctx->Hub.Resyncs;
    Ready = ReadyCalls;
    Slip.At = At;

    Sof(); RunDpcs();
    Done(0xA1);
    switch (Kind) {
    case SofInDoneDpc:      /* B's start preempts the DPC of A's end */
        Slip.Watch = WatchDpc; Slip.Action = Sof;
        RunDpcs();
        Slip.Watch = WatchNone;
        if (!Slip.Done) { Sof(); RunDpcs(); }
        Take(0xA1);
        DoneB(); RunDpcs();
        break;
    case DoneInSofDpc:      /* B's end preempts the DPC of B's start */
        RunDpcs();
        Take(0xA1);
        Sof();
        Slip.Watch = WatchDpc; Slip.Action = DoneB;
        RunDpcs();
        Slip.Watch = WatchNone;
        if (!Slip.Done) { DoneB(); RunDpcs(); }
        break;
    case DoneDpcInSofIsr:   /* the DPC of A's end runs elsewhere during B's start ISR */
        Slip.Watch = WatchIsr; Slip.Action = QueuedDpc;
        Sof();
        Slip.Watch = WatchNone;
        RunDpcs();
        Take(0xA1);
        DoneB(); RunDpcs();
        break;
    default:                /* the DPC of B's start runs elsewhere during B's end ISR */
        RunDpcs();
        Take(0xA1);
        Sof();
        Slip.Watch = WatchIsr; Slip.Action = QueuedDpc;
        DoneB();
        Slip.Watch = WatchNone;
        RunDpcs();
        break;
    }
    Take(0xB2);
    for (V = 0xC3; V <= 0xD4; V += 0x11) { Sof(); RunDpcs(); Done((uint8_t)V); RunDpcs(); Take((uint8_t)V); }
    CHECK(Ctx->Hub.Sofs == Sofs + 4 && Ctx->Hub.Dones == Dones + 4 && ReadyCalls == Ready + 4);
    CHECK(Ctx->Hub.Discarded == Discarded && Ctx->Hub.Resyncs == Resyncs);
    CHECK(Ctx->Hub.NoBuffer == 0 && Ctx->Hub.ArmFailures == 0 && ReadyIrqlOk);
    Slipped = Slip.Done;
    Itf.Close(Streamer);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    if (Failures != Before) fprintf(stderr, "  (interleaving %d after interlocked operation %d)\n", Kind, At);
    return Slipped;
}

static void TestIrqTimelineOverflow(void)
{
    PMTK_CAMERA_CLIENT Rear = NULL;
    MTK_CAMERA_FRAME Frame;
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    CHECK(Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS);
    Itf.ReleaseFrame(Rear, Frame.Index);
    uint32_t Published = Ctx->Hub.Published;
    Sof();
    Done(0xB2);
    /* Simulate a starved DPC. Some status is readable before the gap;
     * the consumer must still reject the incomplete timeline. */
    for (unsigned I = 0; I < HUB_DMA_IRQ_CAPACITY + 2u; ++I)
        CHECK(RunIsr(1u << 6));
    CHECK(Ctx->IrqFault == HubDmaTimelineOverflow);
    CHECK((uint32_t)(Ctx->IrqHead - Ctx->IrqTail) == HUB_DMA_IRQ_CAPACITY);
    RunDpcs();
    CHECK(Ctx->OutputFault && Ctx->Hub.Published == Published);
    CHECK(Ctx->IrqHead == Ctx->IrqTail && !Ctx->IrqDrain);
    CHECK(Itf.Stop(Rear) == STATUS_SUCCESS && !Ctx->IrqFault);
    CHECK(Ctx->IrqHead == 0 && Ctx->IrqTail == 0);
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    CHECK(Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS && Frame.Data[0] == 0x3C);
    Itf.ReleaseFrame(Rear, Frame.Index);
    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestInterleavings(void)
{
    int Kind, At, Slips;
    for (Kind = 0; Kind < Interleavings; Kind++) {
        for (At = 1, Slips = 0; At <= 8; At++) Slips += Interleave(Kind, At);
        CHECK(Slips >= 2);
    }
}

/* ---- Flash pulses ------------------------------------------------------------------------ */

/* A timed pulse ends at its own timeout, never at the timeout of an earlier
 * pulse whose work item was still queued, or whose timer callback had not
 * run yet, when the new pulse began. */
static void TestFlashPulses(void)
{
    PMTK_CAMERA_CLIENT Rear = NULL;
    Fresh();
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);

    /* The first pulse's work item is still queued. */
    CHECK(Itf.SetFlash(Rear, TRUE, 300) == STATUS_SUCCESS && Line[MtkHubLineFlash] == 1);
    FireTimer();
    CHECK(Work->Queued);
    CHECK(Itf.SetFlash(Rear, TRUE, 500) == STATUS_SUCCESS && Timer->Armed && Timer->Due == WDF_REL_TIMEOUT_IN_MS(500));
    RunWork();
    CHECK(Line[MtkHubLineFlash] == 1 && Ctx->FlashTimed && Timer->Armed);
    FireTimer(); RunWork();
    CHECK(Line[MtkHubLineFlash] == 0 && !Ctx->FlashTimed);

    /* The first pulse's timeout elapsed, its callback has not run yet. */
    CHECK(Itf.SetFlash(Rear, TRUE, 300) == STATUS_SUCCESS && Line[MtkHubLineFlash] == 1);
    ExpireTimer();
    CHECK(Itf.SetFlash(Rear, TRUE, 500) == STATUS_SUCCESS && Timer->Armed);
    RunTimerDpc(); RunWork();
    CHECK(Line[MtkHubLineFlash] == 1 && Ctx->FlashTimed && Timer->Armed);
    FireTimer(); RunWork();
    CHECK(Line[MtkHubLineFlash] == 0 && !Ctx->FlashTimed);

    /* The second pulse times out while the first one's work item is still
     * queued: the one run of the work item ends it. */
    CHECK(Itf.SetFlash(Rear, TRUE, 300) == STATUS_SUCCESS);
    FireTimer();
    CHECK(Itf.SetFlash(Rear, TRUE, 20) == STATUS_SUCCESS);
    FireTimer();
    CHECK(Work->Queued);
    RunWork();
    CHECK(Line[MtkHubLineFlash] == 0 && !Ctx->FlashTimed && !Work->Queued);

    /* Torch, and off, after a timed pulse whose work item is queued. */
    CHECK(Itf.SetFlash(Rear, TRUE, 300) == STATUS_SUCCESS);
    FireTimer();
    CHECK(Itf.SetFlash(Rear, TRUE, 0) == STATUS_SUCCESS && !Timer->Armed);
    RunWork();
    CHECK(Line[MtkHubLineFlash] == 1 && !Ctx->FlashTimed);
    CHECK(Itf.SetFlash(Rear, TRUE, 300) == STATUS_SUCCESS);
    ExpireTimer();
    CHECK(Itf.SetFlash(Rear, FALSE, 0) == STATUS_SUCCESS && Line[MtkHubLineFlash] == 0);
    RunTimerDpc(); RunWork();
    CHECK(Line[MtkHubLineFlash] == 0 && !Ctx->FlashTimed && !Work->Queued);

    Itf.Close(Rear);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestAuxiliary(void)
{
    const ULONG Slot = MTK_CAMERA_SLOT_AUX_REAR;
    MTK_CAMERA_SENSOR_INFO Info;
    PMTK_CAMERA_CLIENT Aux, Rear;
    MTK_CAMERA_FRAME Frame;

    Fresh();
    AuxResources();
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(AcpiCalls == 0 && AuxReadFailures >= 2 && Record()->AuxSlot.SensorId == 0);
    CHECK(Itf.Query(Ctx, Slot, &Info) == STATUS_NO_SUCH_DEVICE);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS && !AuxPresence && AcpiCalls == 1);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());

    Fresh();
    AuxResources();
    AuxSensor = 7;
    Regs[7][0xF0] = 0x61; Regs[7][0xF1] = 0x53;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Record()->AuxSlot.SensorId == 0x6153 && Itf.Query(Ctx, Slot, &Info) == STATUS_NO_SUCH_DEVICE);
    CHECK(Itf.Open(Ctx, Slot, ReadyCb, &ReadyCalls, &Aux) == STATUS_NO_SUCH_DEVICE && !Aux);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS && !AuxPresence && AcpiCalls == 1);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());

    Fresh();
    AuxResources();
    FailOpenId = 0x200 + MtkHubLineAuxRst;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(Itf.Query(Ctx, MTK_CAMERA_SLOT_REAR, &Info) == STATUS_SUCCESS);
    CHECK(Itf.Query(Ctx, Slot, &Info) == STATUS_NO_SUCH_DEVICE);
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS && !AuxPresence);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());

    Fresh();
    AuxResources();
    AuxSensor = 8;
    Regs[8][0xF0] = 0x03; Regs[8][0xF1] = 0x0A;
    /* Keep exercising resize with a ring allocated by the stream.
     * In this run, preparation could not reserve contiguous memory. */
    BufferLimit = 0;
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(!Ctx->BuffersReserved && !BufferLive && BufferAttempts == 1);
    BufferLimit = HUB_BUFFERS;
    CHECK(AllLow() && !AcpiCalls && Record()->AuxSlot.SensorId == 0x030A);
    CHECK(Itf.Query(Ctx, Slot, &Info) == STATUS_SUCCESS && Info.Width == 640 && Info.Height == 480 &&
          Info.Bytes == 384000 && !Info.HasFlash);
    FailPresence = 1;
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS && !AuxPresence && AcpiCalls == 1);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS && AcpiCalls == 1);
    FailPresence = 0;
    CHECK(Itf.Open(Ctx, Slot, ReadyCb, &ReadyCalls, &Aux) == STATUS_SUCCESS);
    PresenceClient = Aux;
    CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS && AuxPresence && AcpiCalls == 2);
    PresenceClient = NULL;
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    M.SensorPort = 2; M.SensorWc = 800;
    CHECK(BufferAttempts == 1 && Itf.Start(Aux) == STATUS_SUCCESS);
    CHECK(Ctx->BufferBytes == ((Info.Bytes + MTK_CAM_FRAME_HEADER_BYTES + 4095u) & ~4095u));
    CHECK(!LensWrites && Itf.SetFlash(Aux, TRUE, 0) == STATUS_NOT_SUPPORTED);
    CHECK(SimulateFrame() && Itf.AcquireFrame(Aux, &Frame) == STATUS_SUCCESS && Frame.Bytes == 384000);
    Itf.ReleaseFrame(Rear, Frame.Index);
    Itf.Close(Rear);
    CHECK(MtkCamHubHeld(&Ctx->Hub) == 1 && Frame.Data[0] == 0x3C);
    CHECK(Itf.Stop(Aux) == STATUS_SUCCESS && MtkCamHubHeld(&Ctx->Hub) == 1);
    /* A larger slot must not steal, resize or free a held VGA frame. */
    unsigned Small = Ctx->BufferBytes, Attempts = BufferAttempts;
    CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
    CHECK(Itf.Start(Rear) == STATUS_DEVICE_BUSY && !CamDomainOn());
    CHECK(Frame.Data[Frame.Bytes - 1] == 0x3C && BufferAttempts == Attempts && BufferLive == HUB_BUFFERS);
    Itf.ReleaseFrame(Aux, Frame.Index);
    M.SensorPort = 1; M.SensorWc = 2630;
    CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
    CHECK(Ctx->BufferBytes > Small && BufferLive == HUB_BUFFERS && BufferAttempts == Attempts + HUB_BUFFERS);
    Itf.Close(Rear);
    CHECK(!BufferLive);
    Itf.Close(Aux);
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS && AuxPresence && AcpiCalls == 2);
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !AuxPresence && AcpiCalls == 3 && !Leaks());
}

static void TestLargeCamsvResources(void)
{
    for (unsigned Valid = 0; Valid < 2; ++Valid) {
        Fresh();
        AuxResources();
        Regs[1][0x300B] = 0xD8; Regs[1][0x300C] = 0x55;
        M.SensorWc = 2640;
        BufferLimit = MTK_HUB_BUFFERS_MIN;
        for (unsigned I = 0; I < Res.Count; ++I) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR R = &Res.D[I];
            if (R->Type == CmResourceTypeMemory && R->u.Memory.Start.QuadPart == 0x1A092000) {
                R->u.Memory.Start.QuadPart = 0x1A094000;
                R->u.Memory.Length = 0x1000;
            }
            if (Valid && R->Type == CmResourceTypeInterrupt) R->u.Interrupt.Vector = 393;
        }
        NTSTATUS Status = Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res);
        if (Valid) {
            CHECK(Status == STATUS_SUCCESS);
            CHECK(Ctx->Camsv == MtkCamsv4 && Ctx->Hub.Soc.Io.Camsv == MtkCamsv4);
            CHECK(Record()->InterruptVector == 393 && MappedBytes[MtkCamCamsv] == 0x1000);
            MTK_CAMERA_SENSOR_INFO Info;
            MTK_CAMERA_FRAME Frame;
            PMTK_CAMERA_CLIENT Rear = NULL;
            CHECK(Itf.Query(Ctx, 0, &Info) == STATUS_SUCCESS && Info.SensorId == OV13855_SENSOR_ID);
            CHECK(Info.Width == 1536 && Info.Height == 1568 && Info.Stride == 1920 && Info.Bytes == 1920u * 1568u);
            CHECK(Ctx->BuffersReserved && BufferLive == MTK_HUB_BUFFERS_MIN);
            CHECK(BufferAttempts == MTK_HUB_BUFFERS_MIN + 1);
            unsigned InitialAttempts = BufferAttempts;
            /* Windows can no longer allocate even one buffer after boot. */
            BufferLimit = 0;
            CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
            CHECK(Itf.Open(Ctx, 0, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
            DroppedOutput = 2;
            CHECK(Itf.Start(Rear) == STATUS_IO_TIMEOUT && !CamDomainOn());
            CHECK(Record()->StartFailures == 2 && RegisterWrites == 1 && RegisterSets == 2 && !Record()->Published);
            CHECK(DmaFaultWrites == 1 && WrittenDmaFault.Version == 1 &&
                  WrittenDmaFault.Starts == 2 && WrittenDmaFault.Slot == MTK_CAMERA_SLOT_REAR);
            for (unsigned Attempt = 0; Attempt < 2; ++Attempt) {
                const MTK_CAM_DMA_FAULT *Fault = &WrittenDmaFault.Attempts[Attempt];
                CHECK(Fault->InterruptStatus == MTK_CAM_SV_IMGO_ERROR);
                CHECK(Fault->ReadMask == (1u << MtkCamDmaFaultFields) - 1u);
                CHECK(Fault->Value[MtkCamDmaFaultHeaderAddress] -
                      Fault->Value[MtkCamDmaFaultImageAddress] == Info.Bytes);
            }
            unsigned FirstMux = 0, FirstPack = 0;
            for (unsigned I = MTK_CAM_SNAPSHOT_ENTRIES; I < ARRAYSIZE(Registers); ++I) {
                if (Registers[I].Address == 0x1A004570u) FirstMux = Registers[I].Value & 3u;
                if (Registers[I].Address == 0x1A09404Cu) FirstPack = Registers[I].Value & 0x7fu;
            }
            CHECK(FirstMux == 1 && FirstPack == 0x29 && (Register(0x1A09404Cu) & 0x7fu) == 0x49);
            CHECK(Ctx->BufferBytes == ((Info.Bytes + MTK_CAM_FRAME_HEADER_BYTES + 4095u) & ~4095u));
            CHECK(Register(0x1A094138u) == 0x06000000u && Register(0x1A094430u) == 1919u);
            CHECK(Register(0x1A094438u) == 0x08070780u && Register(0x1A09443Cu) == 0x80000500u);
            CHECK((Register(0x1A004570u) & 3u) == 2 && (Register(0x1A006D04u) & 0x10000300u) == 0x10000200u);
            CHECK(Register(0x1A006D28u) == 0x00E30024u && Register(0x1A00443Cu) == 0x002b0003u);
            /* Both packet-count traces must leave the full vertical grab intact. */
            CHECK(!Ctx->Hub.RearFourPixels && Register(0x1A09413Cu) == 0x06200000u);
            *Cr(MtkCamSeninf, 0x2d30) = 0x06200600;
            *Cr(MtkCamCamsv, 0x168) = 0x06000621;
            M.PacketCounters = 0x06200621;
            DroppedOutput = 2;
            CHECK(Itf.Start(Rear) == STATUS_IO_TIMEOUT && !Ctx->Hub.RearFourPixels);
            CHECK(Register(0x1A09413Cu) == 0x06200000u && !Record()->Published);
            CHECK(DmaFaultWrites == 2 && WrittenDmaFault.Starts == 4);
            for (unsigned Attempt = 0; Attempt < 2; ++Attempt) {
                const MTK_CAM_DMA_FAULT *Fault = &WrittenDmaFault.Attempts[Attempt];
                CHECK((Fault->InterruptStatus & MTK_CAM_SV_IMGO_ERROR) != 0);
                CHECK(Fault->Value[MtkCamDmaFaultTgSize] == 0x06000621u);
                CHECK(Fault->Value[MtkCamDmaFaultFbc] != 0);
            }
            M.PacketCounters = 0x06210621;
            DroppedOutput = 2;
            unsigned BeforeTail = Record()->EventCount;
            ChangeDmaTail = 1;
            /* The measured extra leader line retries with the same bus
             * and a shifted grab. A failed shifted attempt restores row
             * zero and the next open alternates the pixel mode. */
            CHECK(Itf.Start(Rear) == STATUS_IO_TIMEOUT && Ctx->Hub.RearFourPixels);
            CHECK(Register(0x1A09413Cu) == 0x06210001u && !Record()->Published);
            ChangeDmaTail = 0;
            unsigned EndEvent = Record()->EventCount;
            CHECK(EndEvent - BeforeTail <= MTK_CAMERA_HUB_DIAG_EVENTS);
            unsigned TailEvents = 0;
            for (unsigned I = BeforeTail; I < EndEvent; ++I) {
                const MTK_CAMERA_HUB_DIAG_EVENT *E = &Record()->Events[I % MTK_CAMERA_HUB_DIAG_EVENTS];
                if (E->Kind == MtkCameraHubEventDmaTail && (E->Value & 0xFFFFu)) {
                    CHECK((E->Value >> 16) == Info.Stride);
                    ++TailEvents;
                }
            }
            CHECK(TailEvents == 2);
            CHECK(!CamDomainOn() && Ctx->IrqHead == Ctx->IrqTail && !Ctx->IrqFault && !Ctx->OutputFault);
            DroppedOutput = 1;
            CHECK(Itf.Start(Rear) == STATUS_SUCCESS && Ctx->Lens == HUB_CN3969);
            CHECK(Ctx->Hub.RearFourPixels && *Cr(MtkCamCamsv, 0x13C) == 0x06210001u);
            CHECK(Ctx->Hub.Stream.Height == Info.Height && Ctx->Hub.Stream.Stride == Info.Stride);
            CHECK(!Ctx->Hub.Stream.TwoPixels && (*Cr(MtkCamSeninf, 0x570) & 3u) == 2u);
            CHECK(Regs[1][0x3808] == 8 && Regs[1][0x3809] == 0x40 && Regs[1][0x0100] == 1);
            CHECK(Record()->Capture == 0x00010701u && Record()->Slots[0].Size == 0x06200840u);
            unsigned Before = Writes;
            for (unsigned N = 0; N < 30; ++N) {
                CHECK(SimulateFrame());
                CHECK(Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS && Frame.Bytes == Info.Bytes);
                CHECK(Frame.Sequence == N + 2u);
                Itf.ReleaseFrame(Rear, Frame.Index);
            }
            CHECK(Writes == Before && !Flushes && !M.Hang);
            CHECK(Itf.Stop(Rear) == STATUS_SUCCESS && Record()->Published == 31 && !Record()->Errors);
            Itf.Close(Rear);
            CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
            CHECK(Ctx->BuffersReserved && BufferLive == MTK_HUB_BUFFERS_MIN && !CamDomainOn());
            CHECK(Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS);
            CHECK(Itf.Open(Ctx, MTK_CAMERA_SLOT_REAR, ReadyCb, &ReadyCalls, &Rear) == STATUS_SUCCESS);
            CHECK(Itf.Start(Rear) == STATUS_SUCCESS);
            CHECK(SimulateFrame() && Itf.AcquireFrame(Rear, &Frame) == STATUS_SUCCESS && Frame.Bytes == Info.Bytes);
            Itf.ReleaseFrame(Rear, Frame.Index);
            CHECK(BufferAttempts == InitialAttempts);
            Itf.Close(Rear);
            CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
            CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS);
        } else {
            CHECK(Status == STATUS_DEVICE_CONFIGURATION_ERROR);
        }
        CHECK(!Leaks());
    }
}

#if defined(MTK_CAMERA_NATIVE_ISP)
/* The native hub can start and resume with the VCU unavailable. */
static ULONG NativeDmaOpens;
static BOOLEAN NativeDmaAvailable;
NTSTATUS MtkCameraDmaOpen(WDFDEVICE Device, PMTK_CAMERA_DMA Dma)
{
    CHECK(Device == Dev && Dma == &Ctx->MainDma);
    ++NativeDmaOpens;
    return NativeDmaAvailable ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}
NTSTATUS MtkCameraDmaAcquire(PMTK_CAMERA_DMA Dma)
{
    CHECK(Dma == &Ctx->MainDma && NativeDmaAvailable);
    Dma->LeaseAcquired = TRUE;
    return STATUS_SUCCESS;
}
NTSTATUS MtkCameraDmaAllocateFrame(PMTK_CAMERA_DMA Dma, ULONG Bytes, MTK_CAMERA_DMA_BUFFER *Buffer)
{
    (void)Dma; (void)Bytes; (void)Buffer; CHECK(0); return STATUS_NOT_SUPPORTED;
}
NTSTATUS MtkCameraDmaAllocateCq(PMTK_CAMERA_DMA Dma, MTK_CAMERA_DMA_BUFFER *Shadow,
                               MTK_CAMERA_DMA_BUFFER *Entries)
{
    CHECK(Dma == &Ctx->MainDma && Dma->LeaseAcquired && Shadow && Entries);
    return STATUS_INSUFFICIENT_RESOURCES;
}
NTSTATUS MtkCameraDmaFree(PMTK_CAMERA_DMA Dma, PMTK_CAMERA_DMA_BUFFER Buffer)
{
    (void)Dma; (void)Buffer; CHECK(0); return STATUS_NOT_SUPPORTED;
}
NTSTATUS MtkCameraDmaRecover(PMTK_CAMERA_DMA Dma)
{
    CHECK(Dma == &Ctx->MainDma && Dma->LeaseAcquired);
    return STATUS_SUCCESS;
}
NTSTATUS MtkCameraDmaClose(PMTK_CAMERA_DMA Dma)
{
    CHECK(Dma == &Ctx->MainDma && Dma->LeaseAcquired);
    Dma->LeaseAcquired = FALSE;
    return STATUS_SUCCESS;
}

static void PrepareNativeIdle(void)
{
    GpioUnavailable = 0;
    LateGpioWrites = 0;
    Fresh();
    RearSensor = 0;
    Resources(HUB_BASE_GPIO, 0, 0);
    CHECK(Pnp.EvtDevicePrepareHardware(Dev, &Res, &Res) == STATUS_SUCCESS);
    CHECK(SpmLeased && Ctx->LeaseHeld && Ctx->CoreReady && !BufferLive);
    MTK_HUB_IO PeerIo = Ctx->Hub.Io;
    PeerIo.Soc.Context = &Ctx->SocContext[MtkCamMainB];
    CHECK(MtkCamHubInitialize(&Ctx->HubB, &PeerIo, MTK_CAMERA_SLOT_AUX_REAR) == MtkHubOk);
    Ctx->Hub.MainEnabled = Ctx->HubB.MainEnabled = 1;
    Ctx->MainIspAssigned = Ctx->MainLinked = Ctx->InD0 = TRUE;
}

static void TestNativeDmaDeferred(void)
{
    PrepareNativeIdle();
    Ctx->MainInterrupt[0] = New(KInterrupt, Dev);
    Ctx->MainInterrupt[1] = New(KInterrupt, Dev);
    NativeDmaOpens = 0;
    NativeDmaAvailable = FALSE;
    CHECK(HubD0Ready(Dev, WdfPowerDeviceD3) == STATUS_SUCCESS && Ctx->MainInterruptsConnected);
    CHECK(Ctx->InD0 && !Ctx->MainDmaOpened && !Ctx->MainNativeReady[0] &&
          !Ctx->MainNativeReady[1] && !NativeDmaOpens);
    CHECK(HubEnsureMainBuffers(Ctx) == STATUS_DEVICE_NOT_READY && NativeDmaOpens == 1);
    CHECK(Ctx->InD0 && !Ctx->MainDmaOpened && !Ctx->MainQuarantined);

    NativeDmaAvailable = TRUE;
    CHECK(HubEnsureMainBuffers(Ctx) == STATUS_SUCCESS && NativeDmaOpens == 2);
    CHECK(Ctx->MainDmaAcquired && Ctx->MainNativeReady[0] && Ctx->MainNativeReady[1]);
    CHECK(HubEnsureMainBuffers(Ctx) == STATUS_SUCCESS && NativeDmaOpens == 2);
    CHECK(HubReleaseMainDma(Ctx) == STATUS_SUCCESS && !Ctx->MainDmaOpened);

    /* Discovering a sensor does not allocate its capture ring. If the first
     * CQ allocation fails, the stream can try again with a clean lease. */
    Ctx->Hub.Present[MTK_CAMERA_SLOT_REAR] = TRUE;
    Ctx->Hub.Sensor[MTK_CAMERA_SLOT_REAR].Desc = MtkSensorCandidate(MTK_CAMERA_SLOT_REAR, 0);
    CHECK(HubEnsureMainBuffers(Ctx) == STATUS_INSUFFICIENT_RESOURCES && NativeDmaOpens == 3);
    CHECK(!Ctx->MainDmaOpened && !Ctx->MainDmaAcquired && !Ctx->MainQuarantined);

    CHECK(HubD0Stopping(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(HubReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
}

static void TestNativePowerTeardown(void)
{
    PrepareNativeIdle();
    CHECK(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(!Ctx->InD0 && !Ctx->LeaseHeld && !SpmLeased && SpmRefs == 1);
    GpioUnavailable = 1;
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS);
    CHECK(!LateGpioWrites && !Leaks());
    GpioUnavailable = 0;
    if (Leaks()) (void)Pnp.EvtDeviceReleaseHardware(Dev, &Res);

    PrepareNativeIdle();
    GpioUnavailable = 1;
    CHECK(!NT_SUCCESS(Pnp.EvtDeviceD0ExitPreInterruptsDisabled(Dev, WdfPowerDeviceD3Final)));
    CHECK(LateGpioWrites && Ctx->LeaseHeld && SpmLeased && SpmRefs == 1);
    unsigned Writes = LateGpioWrites;
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    CHECK(LateGpioWrites == Writes);
    GpioUnavailable = 0;

    PrepareNativeIdle();
    Ctx->Hub.ClockOn[MTK_CAMERA_SLOT_REAR] = 1; /* Shutdown was never confirmed. */
    GpioUnavailable = 1;
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(!LateGpioWrites && Ctx->LeaseHeld && SpmLeased && SpmRefs == 1);
    Ctx->Hub.ClockOn[MTK_CAMERA_SLOT_REAR] = 0;
    CHECK(Pnp.EvtDeviceReleaseHardware(Dev, &Res) == STATUS_SUCCESS && !Leaks());
    CHECK(!LateGpioWrites);
    GpioUnavailable = 0;
}
#endif

int main(void)
{
    (void)Io;
#if defined(MTK_CAMERA_NATIVE_ISP)
    TestNativeDmaDeferred();
    TestNativePowerTeardown();
#else
    TestLargeCamsvResources();
    TestCsiCalibration();
    TestMainIspDiscovery();
    TestMainIspAssignments();
    TestLinkedClientRouting();
    TestHappyPath();
    TestAuxiliary();
    TestGpioStartupFailures();
    TestRefocus();
    TestLensCompatibility();
    TestPrepareFailures();
    TestSpmAcquireBusy();
    TestSpmIdleToken();
    TestSpmReleaseFailure();
    TestDeferredBuffers();
    TestFirmwareDmaPool();
    TestNoFrames();
    TestFirstDmaSubmission();
    TestOutputRetry();
    TestInterleavings();
    TestIrqTimelineOverflow();
    TestFlashPulses();
#endif
    if (Dev) free(Dev->Context);
    if (Failures) {
        fprintf(stderr, "camera hub driver: %u of %u checks failed\n", Failures, Checks);
        return 1;
    }
    printf("camera hub driver: %u checks passed\n", Checks);
    return 0;
}
