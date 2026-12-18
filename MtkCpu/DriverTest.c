// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include <wdf.h>

static ULONG TestRead(PULONG Address);
static VOID TestWrite(PULONG Address, ULONG Value);
static PVOID TestMap(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protection);
static VOID TestUnmap(PVOID Address, SIZE_T Bytes);
static ULONG SpinLockCalls;
static VOID TestInitializeSpinLock(PKSPIN_LOCK Lock) { *Lock = 0; }
static VOID TestAcquireSpinLock(PKSPIN_LOCK Lock, PKIRQL OldIrql) {
    UNREFERENCED_PARAMETER(Lock); ++SpinLockCalls; *OldIrql = 0;
}
static VOID TestReleaseSpinLock(PKSPIN_LOCK Lock, KIRQL OldIrql) {
    UNREFERENCED_PARAMETER(Lock); UNREFERENCED_PARAMETER(OldIrql); ++SpinLockCalls;
}

#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#undef KeInitializeSpinLock
#undef KeAcquireSpinLock
#undef KeReleaseSpinLock
#define READ_REGISTER_ULONG TestRead
#define WRITE_REGISTER_ULONG TestWrite
#define MmMapIoSpaceEx TestMap
#define MmUnmapIoSpace TestUnmap
#define KeInitializeSpinLock TestInitializeSpinLock
#define KeAcquireSpinLock TestAcquireSpinLock
#define KeReleaseSpinLock TestReleaseSpinLock
static ULONG64 TestCounter;
static ULONG TestWfiCalls, TestBarriers;
#define CPU_IDLE_COUNTER() (TestCounter += 1000)
#define CPU_IDLE_WFI() (++TestWfiCalls)
#define CPU_IDLE_BARRIER() (++TestBarriers)
static NTSTATUS TestSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG Title, ULONG Type,
                               PVOID Data, ULONG Bytes);
static NTSTATUS TestFlushKey(HANDLE Key);
static NTSTATUS TestCreateIdleKey(PHANDLE Key, ACCESS_MASK Access, POBJECT_ATTRIBUTES Attributes,
                                  ULONG Title, PUNICODE_STRING Class, ULONG Options, PULONG Disposition);
static NTSTATUS TestCloseIdleKey(HANDLE Key);
static NTSTATUS TestWaitIdleGuard(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                                    BOOLEAN Alertable, PLARGE_INTEGER Timeout);
static LONG TestReleaseIdleGuard(PRKMUTEX Mutex, BOOLEAN Wait);
static VOID TestInitUnicodeString(PUNICODE_STRING Name, PCWSTR Source) {
    USHORT Characters = 0;
    while (Source && Source[Characters]) ++Characters;
    Name->Length = (USHORT)(Characters * sizeof(WCHAR));
    Name->MaximumLength = Source ? Name->Length + sizeof(WCHAR) : 0;
    Name->Buffer = (PWSTR)Source;
}
#define RtlInitUnicodeString TestInitUnicodeString
#define ZwSetValueKey TestSetValueKey
#define ZwFlushKey TestFlushKey
#define ZwCreateKey TestCreateIdleKey
#define ZwClose TestCloseIdleKey
#undef KeWaitForSingleObject
#undef KeReleaseMutex
#define KeWaitForSingleObject TestWaitIdleGuard
#define KeReleaseMutex TestReleaseIdleGuard
static ULONG MockLifecycleDebug(ULONG Component,ULONG Level,PCSTR Format,...) {
    (void)Component; (void)Level; (void)Format;
    return 0;
}
#define DbgPrintEx MockLifecycleDebug
#undef KeGetCurrentIrql
#define KeGetCurrentIrql() (PASSIVE_LEVEL)
#include "Driver.c"
#undef KeGetCurrentIrql
#undef DbgPrintEx

#define TEST_DEVICE ((WDFDEVICE)(ULONG_PTR)0x100)
#define TEST_QUEUE ((WDFQUEUE)(ULONG_PTR)0x101)
#define TEST_REQUEST ((WDFREQUEST)(ULONG_PTR)0x102)
#define TEST_RAW ((WDFCMRESLIST)(ULONG_PTR)0x103)
#define TEST_TRANSLATED ((WDFCMRESLIST)(ULONG_PTR)0x104)
#define TEST_TIMER ((WDFTIMER)(ULONG_PTR)0x105)
#define CHECK(Condition) do { ++MtkCpuAssertionCount; if (!(Condition) && !Failure) Failure = __LINE__; } while (0)

static WDFFUNC TestWdf[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = TestWdf;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
static CPU_DEVICE Device;
static CM_PARTIAL_RESOURCE_DESCRIPTOR Descriptors[2][ARRAYSIZE(CpuResources)];
static ULONG Registers[MTK_CPU_DOMAIN_COUNT][0x120 / sizeof(ULONG)];
static ULONG Version, ScalingMode;
static union { ULONG Domain; MTK_CPU_READING Reading; MTK_CPU_TARGET Target; } Buffer;
static ULONG Maps, Unmaps, MapFailure, Reads, Count, Writes;
static ULONG WorkerRequests, TimerStarts, TimerStops, EnableWrites;
static POHANDLE LastWorkerHandle;
static BOOLEAN ChangePerformance, ChangeVersion, LoseReady, ChangeMode, IgnoreWrite, LoseReadyOnWrite;
static NTSTATUS CompletionStatus, BufferStatus;
static ULONG_PTR Completed;
__declspec(dllexport) volatile ULONG MtkCpuAssertionCount;
static int Failure;

static ULONG TestRead(PULONG Address) {
    ++Reads;
    if (Address == &Version) {
        CHECK(Device.Region[CPU_VERSION_RESOURCE] == &Version);
        return Version;
    }
    if (Address == &ScalingMode) {
        CHECK(Device.Region[CPU_MODE_RESOURCE] == &ScalingMode);
        return ScalingMode;
    }
    for (ULONG Domain = 0; Domain < MTK_CPU_DOMAIN_COUNT; ++Domain) {
        ULONG_PTR Offset = (ULONG_PTR)Address - (ULONG_PTR)Registers[Domain];
        if (Offset >= sizeof(Registers[Domain])) continue;
        CHECK(Device.Region[Domain] == Registers[Domain]);
        CHECK(Offset < MTK_CPU_MAX_OPPS * sizeof(ULONG) ||
              Offset == CPU_ENABLE || Offset == CPU_PERFORMANCE || Offset == CPU_STATUS);
        ULONG Value = *Address;
        if (Offset == CPU_PERFORMANCE && ChangePerformance) ++*Address;
        if (Offset == CPU_PERFORMANCE && ChangeVersion) Version = 1;
        if (Offset == CPU_PERFORMANCE && ChangeMode) ScalingMode = 1;
        if (Offset == CPU_PERFORMANCE && LoseReady) Registers[Domain][CPU_STATUS / 4] = 0;
        return Value;
    }
    CHECK(FALSE);
    return MAXULONG;
}

static VOID TestWrite(PULONG Address, ULONG Value) {
    Writes++;
    for (ULONG Domain = 0; Domain < MTK_CPU_DOMAIN_COUNT; ++Domain) {
        if (Address == &Registers[Domain][CPU_ENABLE / 4]) {
            CHECK(Value == 1 && *Address == 0 && Registers[Domain][0]);
            *Address = Value;
            ++EnableWrites;
            --Writes;
            return;
        }
        if (Address != &Registers[Domain][CPU_PERFORMANCE / 4]) continue;
        CHECK(Registers[Domain][CPU_ENABLE / 4] == 1 && Registers[Domain][CPU_STATUS / 4] == 3);
        CHECK(ScalingMode ? (Value == (Registers[Domain][0] & 0x3fff) * 1000 ||
            Value == (Registers[Domain][1] & 0x3fff) * 1000) : Value < 2);
        if (!IgnoreWrite) *Address = Value;
        if (LoseReadyOnWrite) Registers[Domain][CPU_STATUS / 4] = 0;
        return;
    }
    CHECK(FALSE);
}

static PVOID TestMap(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protection) {
    ULONG Index = Maps++;
    CHECK(Index < ARRAYSIZE(CpuResources));
    CHECK(Protection == (PAGE_NOCACHE | (Index < MTK_CPU_DOMAIN_COUNT ? PAGE_READWRITE : PAGE_READONLY)));
    CHECK(Address.QuadPart == CpuResources[Index].Address && Bytes == CpuResources[Index].Length);
    if (Maps == MapFailure) return NULL;
    PULONG Regions[] = {Registers[0], Registers[1], &Version, &ScalingMode};
    return Regions[Index];
}

static VOID TestUnmap(PVOID Address, SIZE_T Bytes) {
    ULONG Index = Unmaps++;
    CHECK(Index < ARRAYSIZE(CpuResources) && Bytes == CpuResources[Index].Length);
    PULONG Regions[] = {Registers[0], Registers[1], &Version, &ScalingMode};
    CHECK(Address == Regions[Index]);
}

static PVOID TestContext(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object, PCWDF_OBJECT_CONTEXT_TYPE_INFO Type) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Object == TEST_DEVICE && Type == WDF_GET_CONTEXT_TYPE_INFO(CPU_DEVICE));
    return &Device;
}
static ULONG TestCount(PWDF_DRIVER_GLOBALS Globals, WDFCMRESLIST List) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(List == TEST_RAW || List == TEST_TRANSLATED);
    return Count;
}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR TestDescriptor(PWDF_DRIVER_GLOBALS Globals, WDFCMRESLIST List, ULONG Index) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK((List == TEST_RAW || List == TEST_TRANSLATED) && Index < Count);
    return &Descriptors[List == TEST_TRANSLATED][Index];
}
static WDFDEVICE TestQueueDevice(PWDF_DRIVER_GLOBALS Globals, WDFQUEUE Queue) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Queue == TEST_QUEUE);
    return TEST_DEVICE;
}
static NTSTATUS TestInput(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, size_t Bytes, PVOID *Address, size_t *Length) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Request == TEST_REQUEST && (Bytes == sizeof(ULONG) || Bytes == sizeof(MTK_CPU_TARGET)) && !Length);
    *Address = &Buffer;
    return BufferStatus;
}
static NTSTATUS TestOutput(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, size_t Bytes, PVOID *Address, size_t *Length) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Request == TEST_REQUEST && Bytes == sizeof(MTK_CPU_READING) && !Length);
    *Address = &Buffer; // METHOD_BUFFERED can reuse the input buffer.
    return BufferStatus;
}
static VOID TestComplete(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, NTSTATUS Status, ULONG_PTR Information) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Request == TEST_REQUEST && CompletionStatus == STATUS_PENDING);
    CompletionStatus = Status;
    Completed = Information;
}
static VOID TestRequestWorker(POHANDLE Handle) {
    ++WorkerRequests;
    LastWorkerHandle = Handle;
}

static BOOLEAN TestTimerStart(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, LONGLONG Delay) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Timer == TEST_TIMER && Delay == WDF_REL_TIMEOUT_IN_MS(CPU_READY_POLL_MS));
    ++TimerStarts;
    return FALSE;
}

static BOOLEAN TestTimerStop(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer, BOOLEAN Wait) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Timer == TEST_TIMER && Wait);
    ++TimerStops;
    return FALSE;
}

static WDFOBJECT TestTimerParent(PWDF_DRIVER_GLOBALS Globals, WDFTIMER Timer) {
    UNREFERENCED_PARAMETER(Globals);
    CHECK(Timer == TEST_TIMER);
    return TEST_DEVICE;
}

static VOID ResetFixture(VOID) {
    CpuPpmDevice = NULL;
    CpuInitializePpm();
    RtlZeroMemory(&Device, sizeof(Device));
    RtlZeroMemory(Registers, sizeof(Registers));
    RtlZeroMemory(Descriptors, sizeof(Descriptors));
    Maps = Unmaps = MapFailure = Reads = Version = ScalingMode = Writes = 0;
    WorkerRequests = TimerStarts = TimerStops = EnableWrites = 0;
    Device.ReadyTimer = TEST_TIMER;
    LastWorkerHandle = NULL;
    ChangePerformance = ChangeVersion = LoseReady = ChangeMode = IgnoreWrite = LoseReadyOnWrite = FALSE;
    BufferStatus = STATUS_SUCCESS;
    Count = ARRAYSIZE(CpuResources);
    for (ULONG Index = 0; Index < Count; ++Index) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Resource = &Descriptors[0][Index];
        Resource->Type = CmResourceTypeMemory;
        Resource->Flags = Index < MTK_CPU_DOMAIN_COUNT ? CM_RESOURCE_MEMORY_READ_WRITE : CM_RESOURCE_MEMORY_READ_ONLY;
        Resource->u.Memory.Start.QuadPart = CpuResources[Index].Address;
        Resource->u.Memory.Length = CpuResources[Index].Length;
        Descriptors[1][Index] = *Resource;
    }
    for (ULONG Domain = 0; Domain < MTK_CPU_DOMAIN_COUNT; ++Domain) {
        Registers[Domain][CPU_ENABLE / 4] = 1;
        Registers[Domain][CPU_STATUS / 4] = 3;
        Registers[Domain][0] = 2000 + 200 * Domain;
        Registers[Domain][1] = 1500 + 200 * Domain;
        Registers[Domain][2] = Registers[Domain][1];
        Registers[Domain][CPU_PERFORMANCE / 4] = 1;
    }
}

static VOID Request(ULONG Domain, ULONG Code, size_t In, size_t Out, NTSTATUS Expected) {
    RtlFillMemory(&Buffer, sizeof(Buffer), 0x5a);
    Buffer.Domain = Domain;
    CompletionStatus = STATUS_PENDING;
    Completed = MAXULONG_PTR;
    CpuIoControl(TEST_QUEUE, TEST_REQUEST, Out, In, Code);
    CHECK(CompletionStatus == Expected);
    CHECK(Completed == (Expected == STATUS_SUCCESS ? sizeof(MTK_CPU_READING) : 0));
    if (Expected != STATUS_SUCCESS)
        CHECK(Buffer.Domain == Domain && Buffer.Reading.RequestedKhz == 0x5a5a5a5a);
}
static VOID Query(ULONG Domain, NTSTATUS Expected) {
    Request(Domain, IOCTL_MTK_CPU_QUERY_DOMAIN, sizeof(ULONG), sizeof(MTK_CPU_READING), Expected);
}

static VOID SetOpp(ULONG Domain, ULONG Khz, NTSTATUS Expected) {
    Buffer.Target = (MTK_CPU_TARGET){Domain, Khz};
    CompletionStatus = STATUS_PENDING;
    Completed = MAXULONG_PTR;
    CpuIoControl(TEST_QUEUE, TEST_REQUEST, 0, sizeof(MTK_CPU_TARGET), IOCTL_MTK_CPU_SET_OPP);
    CHECK(CompletionStatus == Expected && Completed == 0);
    CHECK(Buffer.Target.Domain == Domain && Buffer.Target.FrequencyKhz == Khz);
}

static VOID CheckTargets(VOID) {
    ResetFixture();
    SetOpp(0, 1500000, STATUS_DEVICE_NOT_READY);
    CHECK(!Writes && !Reads);
    Descriptors[0][CPU_VERSION_RESOURCE].u.Memory.Start.QuadPart = 0x0011c7fc;
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(!Maps);
    Descriptors[0][CPU_VERSION_RESOURCE].u.Memory.Start.QuadPart = 0x00114ffc;
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Request(0, IOCTL_MTK_CPU_SET_OPP, sizeof(ULONG), 0, STATUS_INVALID_PARAMETER);
    Request(0, IOCTL_MTK_CPU_SET_OPP, sizeof(MTK_CPU_TARGET), 4, STATUS_INVALID_PARAMETER);
    SetOpp(2, 1500000, STATUS_INVALID_PARAMETER);
    SetOpp(0, 0, STATUS_INVALID_PARAMETER);
    SetOpp(0, 1700000, STATUS_INVALID_PARAMETER);
    SetOpp(0, 1500000, STATUS_SUCCESS);
    CHECK(!Writes);

    SetOpp(0, 2000000, STATUS_SUCCESS);
    CHECK(Writes == 1 && Registers[0][CPU_PERFORMANCE / 4] == 0);
    CHECK(Registers[1][CPU_PERFORMANCE / 4] == 1);
    SetOpp(1, 2200000, STATUS_SUCCESS);
    CHECK(Writes == 2 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    Query(1, STATUS_SUCCESS);
    CHECK(Buffer.Reading.RequestedKhz == 2200000);

    ScalingMode = 1;
    SetOpp(1, 1700000, STATUS_SUCCESS);
    CHECK(Registers[1][CPU_PERFORMANCE / 4] == 1700000 && Writes == 3);
    SetOpp(1, 1800000, STATUS_INVALID_PARAMETER);
    SetOpp(1, 1700000, STATUS_SUCCESS);
    Query(1, STATUS_SUCCESS);
    CHECK(Buffer.Reading.RequestedKhz == 1700000 && Writes == 3);
    ScalingMode = 0;
    Registers[1][CPU_PERFORMANCE / 4] = 0;
    ChangeMode = TRUE;
    SetOpp(1, 1700000, STATUS_RETRY);
    ChangeMode = FALSE;
    ScalingMode = 0;
    Registers[0][CPU_PERFORMANCE / 4] = 1800000;
    SetOpp(0, 1500000, STATUS_NOT_SUPPORTED);
    Registers[0][CPU_PERFORMANCE / 4] = 0;
    Version = 3;
    SetOpp(0, 1500000, STATUS_DEVICE_NOT_READY);
    Version = 2;
    ChangePerformance = TRUE;
    SetOpp(0, 1500000, STATUS_RETRY);
    CHECK(Writes == 3);
    ChangePerformance = FALSE;
    Registers[0][CPU_PERFORMANCE / 4] = 0;

    IgnoreWrite = TRUE;
    SetOpp(0, 1500000, STATUS_IO_DEVICE_ERROR);
    CHECK(Writes == 4 && Registers[0][CPU_PERFORMANCE / 4] == 0);
    IgnoreWrite = FALSE;
    LoseReadyOnWrite = TRUE;
    SetOpp(0, 1500000, STATUS_DEVICE_POWER_FAILURE);
    SetOpp(0, 2000000, STATUS_DEVICE_NOT_READY);
    CHECK(Writes == 5);
    LoseReadyOnWrite = FALSE;
    Registers[0][CPU_STATUS / 4] = 3;
    Query(0, STATUS_SUCCESS);
    CHECK(Buffer.Reading.ControllerValue == 1 && Buffer.Reading.RequestedKhz == 1500000);
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == Count);
    SetOpp(0, 1500000, STATUS_DEVICE_NOT_READY);
    CHECK(Writes == 5);
}

static VOID TestPpm(VOID) {
    static WCHAR Cpu6Id[] = {0x0041,0x0043,0x0050,0x0049,0x005c,0x0041,0x0043,0x0050,
        0x0049,0x0030,0x0030,0x0030,0x0037,0x005c,0x0036};
    static WCHAR BadCpuId[] = {0x0041,0x0043,0x0050,0x0049,0x005c,0x0041,0x0043,0x0050,
        0x0049,0x0030,0x0030,0x0030,0x0037,0x005c,0x0038};
    UNICODE_STRING Id = {sizeof(Cpu6Id), sizeof(Cpu6Id), Cpu6Id};
    UNICODE_STRING BadId = {sizeof(BadCpuId), sizeof(BadCpuId), BadCpuId};
    PEP_PREPARE_DEVICE Prepare = {&Id, FALSE};
    PEP_PREPARE_DEVICE BadPrepare = {&BadId, FALSE};
    PEP_REGISTER_DEVICE Register = {0};
    PEP_DEVICE_STARTED Started = {0};
    PEP_DEVICE_POWER_STATE Power = {0};
    PEP_PPM_ENTER_SYSTEM_STATE Enter = {0};
    PEP_PPM_RESUME_FROM_SYSTEM_STATE Resume = {0};
    PEP_PPM_QUERY_CAPABILITIES Caps = {0};
    PEP_PPM_QUERY_PERF_CAPABILITIES Perf = {0};
    PEP_WORK Work = {0};
    PEP_POWER_CONTROL_COMPLETE WorkComplete = {0};
    PEP_PPM_PERF_SET Set = {0};
    ULONG BeforeWrites;

    ResetFixture();
    CHECK(CpuDpmNotify(PEP_DPM_PREPARE_DEVICE, &Prepare) && Prepare.DeviceAccepted);
    CHECK(CpuDpmNotify(PEP_DPM_PREPARE_DEVICE, &BadPrepare) && !BadPrepare.DeviceAccepted);
    Register.DeviceId = &Id;
    Register.KernelHandle = (POHANDLE)(ULONG_PTR)0x777;
    Register.DeviceAccepted = PepDeviceNotAccepted;
    CHECK(CpuDpmNotify(PEP_DPM_REGISTER_DEVICE, &Register));
    CHECK(Register.DeviceAccepted == PepDeviceAccepted &&
        Register.DeviceHandle == (PEPHANDLE)&CpuPpmProcessors[6]);
    /* Capability flags must be available before device MMIO preparation. */
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps));
    CHECK(Caps.PerformanceStatesSupported && !Caps.DiscretePerformanceStateCount);
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES, &Perf));
    CHECK(Perf.DomainId == 1 && Perf.DomainMembers == 2 &&
          Perf.HighestPerformance == CPU_PPM_EARLY_HIGH_BIG &&
          Perf.NominalPerformance == CPU_PPM_EARLY_HIGH_BIG &&
          Perf.LowestNonlinearPerformance == CPU_PPM_EARLY_LOW_BIG &&
          Perf.LowestPerformance == CPU_PPM_EARLY_LOW_BIG);
    {
        /* Before CPFM starts, perf notifications still get valid answers. */
        PEP_PPM_PERF_CONSTRAINTS Constraints = {0x55, 0x55};
        PEP_PPM_PERF_SET EarlySet = {CPU_PPM_EARLY_LOW_BIG, CPU_PPM_EARLY_HIGH_BIG,
            CPU_PPM_EARLY_HIGH_BIG, 0, 0};
        ULONG BeforeReads = Reads, BeforeWritesEarly = Writes;
        CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_PERF_CONSTRAINTS, &Constraints));
        CHECK(Constraints.GuaranteedPerformanceLimit == 0 && Constraints.LimitReasons == 0);
        CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_PERF_SET, &EarlySet));
        CHECK(Reads == BeforeReads && Writes == BeforeWritesEarly);
    }
    {
        /* Any-IRQL/interrupts-disabled notifications never take CpuPpmLock. */
        PEP_PPM_IDLE_EXECUTE Execute = {STATUS_SUCCESS, 0, 0};
        PEP_PPM_TEST_IDLE_STATE TestIdle = {0, 0, 0};
        PEP_PPM_IS_PROCESSOR_HALTED Halted = {TRUE};
        PEP_PPM_INITIATE_WAKE Wake = {FALSE};
        PEP_PPM_IDLE_COMPLETE IdleComplete = {0};
        ULONG Residency[4] = {0x11, 0x22, 0x33, 0x44};
        ULONG BeforeLocks = SpinLockCalls, BeforeReads = Reads;
        CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) &&
              Execute.Status == STATUS_NOT_SUPPORTED);
        Execute.Status = STATUS_SUCCESS;
        CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE, &Execute) &&
              Execute.Status == STATUS_NOT_SUPPORTED);
        CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_TEST_IDLE_STATE, &TestIdle) &&
              TestIdle.VetoReason == CPU_PPM_IDLE_VETO);
        CHECK(CpuPpmNotify(NULL, PEP_NOTIFY_PPM_IS_PROCESSOR_HALTED, &Halted) && !Halted.Halted);
        CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_INITIATE_WAKE, &Wake) &&
              Wake.NeedInterruptForCompletion);
        CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_IDLE_COMPLETE, &IdleComplete));
        CHECK(!CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_PLATFORM_STATE_RESIDENCIES, Residency));
        CHECK(Residency[0] == 0x11 && Residency[3] == 0x44);
        CHECK(SpinLockCalls == BeforeLocks && Reads == BeforeReads);
    }
    {
        /* A required component idle-state notification completes in place for
         * an accepted processor and is refused for any other handle. */
        PEP_NOTIFY_COMPONENT_IDLE_STATE Idle = {Register.DeviceHandle, 0, 1, FALSE, FALSE};
        PEP_NOTIFY_COMPONENT_IDLE_STATE Foreign = {(PEPHANDLE)&Idle, 0, 1, FALSE, FALSE};
        ULONG BeforeReads = Reads, BeforeWritesIdle = Writes;
        CHECK(CpuDpmNotify(PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE, &Idle) && Idle.Completed);
        Idle.DriverNotified = TRUE; Idle.IdleState = 0; Idle.Completed = FALSE;
        CHECK(CpuDpmNotify(PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE, &Idle) && Idle.Completed);
        CHECK(!CpuDpmNotify(PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE, &Foreign) && !Foreign.Completed);
        CHECK(Reads == BeforeReads && Writes == BeforeWritesIdle && WorkerRequests == 0);
    }
    CpuPpmKernelInformation.RequestWorker = TestRequestWorker;
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(WorkerRequests == 0);
    Registers[0][CPU_ENABLE / 4] = 0;
    Registers[0][CPU_STATUS / 4] = 0; // A55 powers up late.
    Registers[1][CPU_ENABLE / 4] = 0;
    Registers[1][CPU_STATUS / 4] = 1; // A76 CPUFREQ is on, SVS initializing.
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(EnableWrites == 2 && TimerStarts == 1 && Writes == 0);
    /* A ready performance table exists before PEP announces the processor.
     * DEVICE_STARTED must not queue a PoFx worker from inside that callback. */
    Registers[1][CPU_STATUS / 4] = CPU_READY_MASK;
    CpuDvfsTimer(TEST_TIMER);
    CHECK(TimerStarts == 2 && EnableWrites == 2);
    CHECK(Writes == 1 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    CHECK(CpuDvfsDomains[0].Table.Count == 0 && CpuDvfsDomains[1].Table.Count == 2);
    Started.DeviceHandle = Register.DeviceHandle;
    CHECK(CpuDpmNotify(PEP_DPM_DEVICE_STARTED, &Started));
    CHECK(WorkerRequests == 0);
    Power.DeviceHandle = Register.DeviceHandle;
    Power.PowerState = PowerDeviceD0;
    Power.Complete = TRUE;
    CHECK(CpuDpmNotify(PEP_DPM_DEVICE_POWER_STATE, &Power));
    CHECK(WorkerRequests == 1 && LastWorkerHandle == Register.KernelHandle);
    CHECK(CpuDpmNotify(PEP_DPM_WORK, &Work) && Work.NeedWork && Work.WorkInformation);
    CHECK(Work.WorkInformation->WorkType == PepWorkRequestPowerControl &&
          Work.WorkInformation->PowerControl.DeviceHandle == Register.KernelHandle &&
          Work.WorkInformation->PowerControl.PowerControlCode == &CpuPpmPerfConstraintChange &&
          Work.WorkInformation->PowerControl.InBuffer == NULL &&
          Work.WorkInformation->PowerControl.OutBuffer == NULL);
    WorkComplete.DeviceHandle = Register.DeviceHandle;
    WorkComplete.RequestContext = Work.WorkInformation->PowerControl.RequestContext;
    WorkComplete.Status = STATUS_SUCCESS;
    {
        GUID Other = CpuPpmPerfConstraintChange;
        Other.Data1 ^= 1;
        WorkComplete.PowerControlCode = &Other;
        CHECK(!CpuDpmNotify(PEP_DPM_POWER_CONTROL_COMPLETE, &WorkComplete));
        WorkComplete.PowerControlCode = NULL;
        CHECK(!CpuDpmNotify(PEP_DPM_POWER_CONTROL_COMPLETE, &WorkComplete));
    }
    {
        /* PoFx may return a copy of the GUID rather than the PEP's pointer. */
        GUID Copy = CpuPpmPerfConstraintChange;
        WorkComplete.PowerControlCode = &Copy;
        CHECK(CpuDpmNotify(PEP_DPM_POWER_CONTROL_COMPLETE, &WorkComplete));
    }
    CHECK(WorkerRequests == 1);
    Registers[0][CPU_STATUS / 4] = CPU_READY_MASK;
    CpuDvfsTimer(TEST_TIMER);
    CHECK(TimerStarts == 2 && EnableWrites == 2 && Writes == 1);
    CHECK(CpuDvfsDomains[0].Table.Count == 2 && CpuDvfsDomains[1].Table.Count == 2);
    CHECK(WorkerRequests == 1);
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps));
    CHECK(Caps.PerformanceStatesSupported && !Caps.DiscretePerformanceStateCount);
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES, &Perf));
    CHECK(Perf.DomainId == 1 && Perf.DomainMembers == 2);
    CHECK(Perf.HighestPerformance == 2252800 && Perf.LowestPerformance == 1740800);
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_ENTER_SYSTEM_STATE, &Enter));
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_RESUME_FROM_SYSTEM_STATE, &Resume));
    Registers[1][CPU_PERFORMANCE / 4] = 1;

    Set.MinimumPerformance = Perf.LowestPerformance;
    Set.DesiredPerformance = 2200000;
    Set.MaximumPerformance = Perf.HighestPerformance;
    BeforeWrites = Writes;
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_PERF_SET, &Set));
    CHECK(Writes == BeforeWrites + 1 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    Set.MinimumPerformance = Perf.HighestPerformance + 1;
    BeforeWrites = Writes;
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_PERF_SET, &Set));
    CHECK(Writes == BeforeWrites);
    Set.MinimumPerformance = Perf.LowestPerformance;
    Set.PerformanceTolerance = Perf.HighestPerformance + 1;
    BeforeWrites = Writes;
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_PERF_SET, &Set));
    CHECK(Writes == BeforeWrites &&
        Registers[1][CPU_PERFORMANCE / 4] == 0);
    Set.PerformanceTolerance = 0;
    Set.MinimumPerformance = Perf.LowestPerformance + 1;
    Set.MaximumPerformance = Perf.HighestPerformance - 1;
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_PERF_SET, &Set));
    CHECK(Writes == BeforeWrites);
    Set.MinimumPerformance = 0;
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_PERF_SET, &Set));
    CHECK(Writes == BeforeWrites + 1 && Registers[1][CPU_PERFORMANCE / 4] == 1);

    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    BeforeWrites = Writes;
    CpuDvfsTimer(TEST_TIMER);
    CHECK(Writes == BeforeWrites && TimerStops == 1);
    CHECK(CpuDvfsDomains[1].Pending);
    ScalingMode = 1;
    Registers[0][CPU_STATUS / 4] = CPU_READY_MASK;
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Writes == BeforeWrites + 1 && Registers[1][CPU_PERFORMANCE / 4] == 1700000);
    Caps = (PEP_PPM_QUERY_CAPABILITIES){0};
    CHECK(CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps));
    CHECK(Caps.PerformanceStatesSupported && !Caps.DiscretePerformanceStateCount);
    ScalingMode = 0;
    CHECK(CpuDpmNotify(PEP_DPM_UNREGISTER_DEVICE, &(PEP_UNREGISTER_DEVICE){Register.DeviceHandle}));
    CHECK(!CpuPpmNotify(Register.DeviceHandle, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps));
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
}

static ULONG ControlAllocs, ControlCreates, ControlFrees, ControlFinishes;
static BOOLEAN ControlAllocFails;
static NTSTATUS ControlCreateStatus;
#define TEST_DRIVER ((WDFDRIVER)(ULONG_PTR)0x105)
#define TEST_INIT ((PWDFDEVICE_INIT)(ULONG_PTR)0x106)
#define TEST_CONTROL ((WDFDEVICE)(ULONG_PTR)0x107)
static PWDFDEVICE_INIT TestControlInit(PWDF_DRIVER_GLOBALS Globals, WDFDRIVER Driver, CONST UNICODE_STRING *Sddl) {
    UNREFERENCED_PARAMETER(Globals);
    ++ControlAllocs;
    CHECK(Driver == TEST_DRIVER && Sddl == &CpuResidentSddl && Sddl->Length == 3 * sizeof(WCHAR));
    return ControlAllocFails ? NULL : TEST_INIT;
}
static NTSTATUS TestDeviceCreate(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES Attributes, WDFDEVICE *Created) {
    UNREFERENCED_PARAMETER(Globals);
    ++ControlCreates;
    CHECK(Init && *Init == TEST_INIT && Attributes == WDF_NO_OBJECT_ATTRIBUTES && Created);
    if (!NT_SUCCESS(ControlCreateStatus)) return ControlCreateStatus;
    *Init = NULL;
    *Created = TEST_CONTROL;
    return STATUS_SUCCESS;
}
static VOID TestInitFree(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT Init) {
    UNREFERENCED_PARAMETER(Globals);
    ++ControlFrees;
    CHECK(Init == TEST_INIT);
}
static ULONG ShutdownRegistrations;
static VOID TestShutdownSet(PWDF_DRIVER_GLOBALS Globals, PWDFDEVICE_INIT Init,
    PFN_WDF_DEVICE_SHUTDOWN_NOTIFICATION Notification, UCHAR Flags) {
    UNREFERENCED_PARAMETER(Globals);
    ++ShutdownRegistrations;
    CHECK(Init == TEST_INIT && Notification == CpuIdleShutdown && Flags == WdfDeviceShutdown);
}
static VOID TestControlFinish(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Control) {
    UNREFERENCED_PARAMETER(Globals);
    ++ControlFinishes;
    CHECK(Control == TEST_CONTROL);
}
/* The PEP image must never unload: a control device keeps it resident, and a
 * failure to create one is reported before any PEP is registered. */
static VOID TestResident(VOID) {
    TestWdf[WdfControlDeviceInitAllocateTableIndex] = (WDFFUNC)TestControlInit;
    TestWdf[WdfDeviceCreateTableIndex] = (WDFFUNC)TestDeviceCreate;
    TestWdf[WdfDeviceInitFreeTableIndex] = (WDFFUNC)TestInitFree;
    TestWdf[WdfControlFinishInitializingTableIndex] = (WDFFUNC)TestControlFinish;
    TestWdf[WdfControlDeviceInitSetShutdownNotificationTableIndex] = (WDFFUNC)TestShutdownSet;
    CHECK(CpuKeepResident(TEST_DRIVER) == STATUS_SUCCESS);
    CHECK(ControlAllocs == 1 && ControlCreates == 1 && !ControlFrees && ControlFinishes == 1);
    CHECK(ShutdownRegistrations == 1);
    ControlAllocFails = TRUE;
    CHECK(CpuKeepResident(TEST_DRIVER) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(ControlAllocs == 2 && ControlCreates == 1 && !ControlFrees && ControlFinishes == 1);
    ControlAllocFails = FALSE;
    ControlCreateStatus = STATUS_INSUFFICIENT_RESOURCES;
    CHECK(CpuKeepResident(TEST_DRIVER) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(ControlAllocs == 3 && ControlCreates == 2 && ControlFrees == 1 && ControlFinishes == 1);
    ControlCreateStatus = STATUS_SUCCESS;
}

/* Deep idle through the actual PEP callbacks: the kernel's ProcessorHalt is
 * a recorder, the record page a static buffer. */
static ULONG HaltCalls, HaltFlags, HaltPowerState;
static PVOID HaltContextSeen;
static NTSTATUS HaltResult;
static NTSTATUS TestProcessorHalt(ULONG Flags, PVOID Context, PPROCESSOR_HALT_ROUTINE Halt) {
    ++HaltCalls;
    HaltFlags = Flags;
    HaltContextSeen = Context;
    HaltPowerState = *(ULONG *)Context;
    CHECK(Halt == NULL);
    TestCounter += 50000;
    return HaltResult;
}
static __declspec(align(8)) UCHAR TestIdlePage[MTK_IDLE_PAGE_SIZE];
static NTSTATUS TestMarkerStatus, TestFlushStatus;
static BOOLEAN TestShutdownDuringFlush;
static ULONG TestRunningMarker, TestMarkerWrites, TestFlushes;
static ULONG TestShutdownPages, TestIdleKeyCloses;
static BOOLEAN TestIdleGuardHeld;

static NTSTATUS TestCreateIdleKey(PHANDLE Key, ACCESS_MASK Access, POBJECT_ATTRIBUTES Attributes,
                                  ULONG Title, PUNICODE_STRING Class, ULONG Options, PULONG Disposition) {
    CHECK(TestIdleGuardHeld && Access == (KEY_READ | KEY_WRITE) && Attributes != NULL &&
        Title == 0 && Class == NULL && Options == REG_OPTION_NON_VOLATILE && Disposition == NULL);
    *Key = (HANDLE)(ULONG_PTR)0x100;
    return STATUS_SUCCESS;
}

static NTSTATUS TestCloseIdleKey(HANDLE Key) {
    CHECK(TestIdleGuardHeld && Key == (HANDLE)(ULONG_PTR)0x100);
    ++TestIdleKeyCloses;
    return STATUS_SUCCESS;
}

static NTSTATUS TestWaitIdleGuard(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                                  BOOLEAN Alertable, PLARGE_INTEGER Timeout) {
    CHECK(Object == &CpuIdleGuardLock && Reason == Executive && Mode == KernelMode &&
        !Alertable && Timeout == NULL && !TestIdleGuardHeld && CpuIdleAllowed == CPU_IDLE_STOPPED);
    TestIdleGuardHeld = TRUE;
    return STATUS_SUCCESS;
}

static LONG TestReleaseIdleGuard(PRKMUTEX Mutex, BOOLEAN Wait) {
    CHECK(Mutex == &CpuIdleGuardLock && !Wait && TestIdleGuardHeld);
    TestIdleGuardHeld = FALSE;
    return 0;
}

static NTSTATUS TestSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG Title, ULONG Type,
                               PVOID Data, ULONG Bytes) {
    static const WCHAR MarkerName[] = L"DeepIdleRunning";
    static const WCHAR PageName[] = L"DeepIdleSession";
    UNREFERENCED_PARAMETER(Key);
    UNREFERENCED_PARAMETER(Title);
    if (Name->Length == sizeof(PageName) - sizeof(WCHAR) &&
        RtlEqualMemory(Name->Buffer, PageName, Name->Length)) {
        CHECK(TestIdleGuardHeld && Type == REG_BINARY && Bytes == sizeof(CpuIdlePageCopy));
        ++TestShutdownPages;
    }
    if (Name->Length == sizeof(MarkerName) - sizeof(WCHAR) &&
        RtlEqualMemory(Name->Buffer, MarkerName, Name->Length)) {
        if (Type != REG_DWORD || Bytes != sizeof(ULONG)) return STATUS_INVALID_PARAMETER;
        ++TestMarkerWrites;
        ULONG Level = *(const ULONG *)Data;
        if (Level != 0 && !NT_SUCCESS(TestMarkerStatus)) return TestMarkerStatus;
        TestRunningMarker = Level;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS TestFlushKey(HANDLE Key) {
    UNREFERENCED_PARAMETER(Key);
    ++TestFlushes;
    if (TestShutdownDuringFlush) InterlockedExchange(&CpuIdleAllowed, CPU_IDLE_STOPPED);
    return TestFlushStatus;
}

static VOID TestIdleArming(volatile MTK_IDLE_SESSION *Session) {
    HANDLE Key = (HANDLE)(ULONG_PTR)0x100;
    CpuPpmKernelInformation.ProcessorHalt = NULL;
    CHECK(!CpuIdleArmLocked(Key) && TestMarkerWrites == 0 && TestFlushes == 0);
    CpuPpmKernelInformation.ProcessorHalt = TestProcessorHalt;

    TestMarkerStatus = STATUS_ACCESS_DENIED;
    CHECK(!CpuIdleArmLocked(Key) && CpuIdleAllowed == 0 && !Session->Armed &&
        TestFlushes == 0 && TestRunningMarker == 0 && CpuIdleGuard.Running == 0);
    TestMarkerStatus = STATUS_SUCCESS;
    TestFlushStatus = STATUS_IO_DEVICE_ERROR;
    CHECK(!CpuIdleArmLocked(Key) && CpuIdleAllowed == 0 && !Session->Armed &&
        TestFlushes == 1 && TestRunningMarker == 0 && CpuIdleGuard.Running == 0);

    TestFlushStatus = STATUS_SUCCESS;
    TestShutdownDuringFlush = TRUE;
    CHECK(!CpuIdleArmLocked(Key) && CpuIdleAllowed == CPU_IDLE_STOPPED && !Session->Armed &&
        Session->ArmedCounter == 0 && TestFlushes == 2 &&
        TestRunningMarker == 0 && CpuIdleGuard.Running == 0);
    CHECK(CpuIdleCanEnter(MTK_IDLE_STATE_WFI) && !CpuIdleCanEnter(1));

    TestShutdownDuringFlush = FALSE;
    CpuIdleAllowed = 0;
    CHECK(CpuIdleArmLocked(Key) && CpuIdleAllowed == 2 && Session->Armed &&
        TestFlushes == 3 && TestRunningMarker == 2 && CpuIdleGuard.Running == 2);
}

static VOID TestDeepIdle(VOID) {
    PEPHANDLE Little = (PEPHANDLE)&CpuPpmProcessors[2], Big = (PEPHANDLE)&CpuPpmProcessors[6];
    PEP_PPM_QUERY_CAPABILITIES Caps = {0};
    struct { ULONG Count; PEP_PROCESSOR_IDLE_STATE_V2 States[MTK_IDLE_STATES]; } Query;
    PEP_PPM_LPI_SUPPORTED Lpi = {FALSE};
    PEP_PPM_TEST_IDLE_STATE Test = {0};
    PEP_PPM_IDLE_EXECUTE_V2 Execute = {0};
    PEP_PPM_QUERY_VETO_REASONS Reasons = {0};
    WCHAR Name[64];
    PEP_PPM_QUERY_VETO_REASON Reason = {CPU_IDLE_VETO_NOT_ARMED, 0, NULL};
    volatile MTK_IDLE_SESSION *Session;

    /* Without the always-on timer nothing changes: no states, LPI kept. */
    CpuPpmProcessors[2].Registered = TRUE;
    CpuPpmProcessors[6].Registered = TRUE;
    CHECK(!CpuIdleStatesReported);
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps) && Caps.IdleStateCount == 0);
    CHECK(!CpuPpmNotify(Big, PEP_NOTIFY_PPM_LPI_SUPPORTED, &Lpi) && !Lpi.OverrideLpiStates);
    Query.Count = MTK_IDLE_STATES;
    CHECK(!CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query));
    CHECK(!CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_VETO_REASONS, &Reasons));

    /* A prior release's automatically persisted policy is not an opt-in.
       Test an active always-on timer and both clean and interrupted upgrades. */
    for (uint32_t Policy = 1; Policy <= MTK_IDLE_LEVEL_MAX; ++Policy) {
        for (uint32_t Running = 0; Running <= MTK_IDLE_LEVEL_MAX; ++Running) {
            MTK_IDLE_GUARD Existing = {0};
            uint32_t Flags = 0;
            MtkIdleGuardDefaults(&Existing);
            Existing.Policy = Policy;
            Existing.Confirmed = Policy;
            Existing.Running = Running;
            CpuIdleLevel = CpuIdleStableBootLevel(&Existing, &Flags, TRUE);
            CpuIdleStatesReported = CpuIdleLevel != 0;
            CHECK(CpuIdleLevel == MTK_IDLE_STATE_WFI && !CpuIdleStatesReported &&
                Existing.Running == 0 && Existing.Boots == 1);
            CHECK(((Flags & MTK_IDLE_GUARD_FALLBACK) != 0) == (Running != 0));
            CpuPpmKernelInformation.ProcessorHalt = TestProcessorHalt;
            CHECK(!CpuIdleArmLocked((HANDLE)(ULONG_PTR)0x100) && !TestMarkerWrites);
            CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps) &&
                Caps.IdleStateCount == 0 && Caps.PerformanceStatesSupported);
            CHECK(!CpuPpmNotify(Big, PEP_NOTIFY_PPM_LPI_SUPPORTED, &Lpi) && !Lpi.OverrideLpiStates);
            Execute.ProcessorState = Policy;
            CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) &&
                Execute.Status == STATUS_NOT_SUPPORTED && HaltCalls == 0);
        }
    }

    /* Exercise the retained lab machinery in isolation: this synthetic
       state is not reachable through the stable boot path above. */
    CpuIdleCounterHz = 13000000;
    for (ULONG Cluster = 0; Cluster < 2; ++Cluster)
        for (ULONG State = 0; State < MTK_IDLE_STATES; ++State) {
            CpuIdlePowerState[Cluster][State] = MtkIdleStateDesc(Cluster * 6U, State)->PowerState;
            CpuIdleBreakEven[Cluster][State] = MtkIdleStateDesc(Cluster * 6U, State)->BreakEvenUs * 13ULL;
        }
    CpuIdlePage = TestIdlePage;
    MtkIdleBootAdvance(TestIdlePage);
    Session = (volatile MTK_IDLE_SESSION *)(TestIdlePage + MTK_IDLE_SESSION_OFFSET);
    MtkIdleSessionStart(Session, 1, 2, 0, 13000000);
    CpuIdleSession = Session;
    CpuIdleLevel = 2;
    CpuIdleStatesReported = TRUE;
    CpuIdleAllowed = 0;
    CpuPpmKernelInformation.ProcessorHalt = TestProcessorHalt;

    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps) && Caps.IdleStateCount == MTK_IDLE_STATES);
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_LPI_SUPPORTED, &Lpi) && Lpi.OverrideLpiStates);
    Query.Count = MTK_IDLE_STATES - 1;
    CHECK(!CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query));
    Query.Count = MTK_IDLE_STATES;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query) && Query.Count == MTK_IDLE_STATES);
    CHECK(Query.States[0].Ulong == 0x87 && Query.States[1].Ulong == 0x81 && Query.States[3].Ulong == 0x81);
    CHECK(Query.States[1].Latency == 1500 && Query.States[1].BreakEvenDuration == 14000);
    CHECK(Query.States[2].BreakEvenDuration == 19000 && Query.States[3].Latency == 10500);
    CHECK(CpuPpmNotify(Little, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query) &&
        Query.States[1].BreakEvenDuration == 16000 && Query.States[2].BreakEvenDuration == 21000);

    CHECK(CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_VETO_REASONS, &Reasons) && Reasons.VetoReasonCount == 1);
    CHECK(CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_VETO_REASON, &Reason) && Reason.NameSize == sizeof(CpuIdleVetoName));
    Reason.Name = Name; Reason.NameSize = sizeof(Name);
    CHECK(CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_VETO_REASON, &Reason) && Name[0] == L'D' &&
        Name[ARRAYSIZE(CpuIdleVetoName) - 1] == 0);
    Reason.VetoReason = 2;
    CHECK(!CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_VETO_REASON, &Reason));

    /* Before the guard marker is durable only WFI passes the test. */
    Test.ProcessorState = 0;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_TEST_IDLE_STATE, &Test) && Test.VetoReason == 0);
    Test.ProcessorState = 1;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_TEST_IDLE_STATE, &Test) && Test.VetoReason == CPU_IDLE_VETO_NOT_ARMED);
    /* A vetoed state the kernel still asks for idles as WFI and says so. */
    Execute.ProcessorState = 1;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) && Execute.Status == STATUS_UNSUCCESSFUL);
    CHECK(HaltCalls == 0 && TestWfiCalls == 1 && Session->Cpu[6].State[0].Entries == 1 &&
        Session->Cpu[6].State[1].Entries == 0 && Session->Cpu[6].Current == 0);

    Test.ProcessorState = MAXULONG;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_TEST_IDLE_STATE, &Test) &&
        Test.VetoReason == CPU_IDLE_VETO_NOT_ARMED);
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE, &Execute) &&
        Execute.Status == STATUS_NOT_SUPPORTED);

    TestIdleArming(Session);
    Test.ProcessorState = 2;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_TEST_IDLE_STATE, &Test) && Test.VetoReason == 0);
    Test.ProcessorState = 3;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_TEST_IDLE_STATE, &Test) && Test.VetoReason == CPU_IDLE_VETO_NOT_ARMED);
    HaltResult = STATUS_SUCCESS;
    Execute.ProcessorState = 1;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) && Execute.Status == STATUS_SUCCESS);
    CHECK(HaltCalls == 1 && HaltFlags == 0x11 && HaltPowerState == 0x00010002 &&
        HaltContextSeen == &CpuIdlePowerState[1][1]);
    CHECK(Session->Cpu[6].State[1].Resumed == 1 && Session->Cpu[6].State[1].Ticks == 51000 &&
        Session->Cpu[6].State[1].Short == 0 && Session->Cpu[6].Last == 1);
    /* PSCI returned at once (wake pending): passed back, counted apart. */
    HaltResult = STATUS_UNSUCCESSFUL;
    Execute.ProcessorState = 2;
    CHECK(CpuPpmNotify(Little, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) && Execute.Status == STATUS_UNSUCCESSFUL);
    CHECK(HaltPowerState == 0x01010101 && Session->Cpu[2].State[2].Returned == 1);
    /* Deeper than the level: WFI. Out of range or unknown handle: refused. */
    Execute.ProcessorState = 3;
    CHECK(CpuPpmNotify(Little, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) && Execute.Status == STATUS_UNSUCCESSFUL &&
        HaltCalls == 2 && TestWfiCalls == 2);
    Execute.ProcessorState = 4;
    CHECK(CpuPpmNotify(Little, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) && Execute.Status == STATUS_INVALID_PARAMETER);
    Execute.ProcessorState = 1;
    CHECK(CpuPpmNotify((PEPHANDLE)&CpuPpmProcessors[5], PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) &&
        Execute.Status == STATUS_INVALID_PARAMETER && HaltCalls == 2);
    /* Every request leaves its slot "not inside" and the stores fenced. */
    CHECK(MtkIdleInsideMask(Session) == 0 && TestBarriers == 2 * 4);
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE, &Execute) && Execute.Status == STATUS_SUCCESS);

    ULONG Flushes = TestFlushes;
    UNICODE_STRING OriginalParameters = CpuIdleParameters;
    RtlInitUnicodeString(&CpuIdleParameters, L"\\Registry\\Machine\\System\\MtkCpuTest");
    CpuIdleShutdown(TEST_DEVICE);
    CpuIdleParameters = OriginalParameters;
    CHECK(CpuIdleAllowed == CPU_IDLE_STOPPED && CpuIdleGuard.Running == 0 &&
        TestRunningMarker == 0 && (Session->GuardFlags & MTK_IDLE_GUARD_SHUTDOWN) &&
        TestFlushes == Flushes && TestShutdownPages == 1 && TestIdleKeyCloses == 1 && !TestIdleGuardHeld);

    CpuIdleStatesReported = FALSE;
    CpuIdleSession = NULL;
    CpuIdlePage = NULL;
    CpuIdleAllowed = 0;
    CpuPpmProcessors[2].Registered = FALSE;
    CpuPpmProcessors[6].Registered = FALSE;
}

int TestMain(VOID) {
    TestInitializeSpinLock(&CpuPpmLock);
    CpuInitializePpm();
    TestWdf[WdfObjectGetTypedContextWorkerTableIndex] = (WDFFUNC)TestContext;
    TestWdf[WdfCmResourceListGetCountTableIndex] = (WDFFUNC)TestCount;
    TestWdf[WdfCmResourceListGetDescriptorTableIndex] = (WDFFUNC)TestDescriptor;
    TestWdf[WdfIoQueueGetDeviceTableIndex] = (WDFFUNC)TestQueueDevice;
    TestWdf[WdfRequestRetrieveInputBufferTableIndex] = (WDFFUNC)TestInput;
    TestWdf[WdfRequestRetrieveOutputBufferTableIndex] = (WDFFUNC)TestOutput;
    TestWdf[WdfRequestCompleteWithInformationTableIndex] = (WDFFUNC)TestComplete;
    TestWdf[WdfTimerStartTableIndex] = (WDFFUNC)TestTimerStart;
    TestWdf[WdfTimerStopTableIndex] = (WDFFUNC)TestTimerStop;
    TestWdf[WdfTimerGetParentObjectTableIndex] = (WDFFUNC)TestTimerParent;
    TestResident();

    for (ULONG Index = 0; Index < ARRAYSIZE(CpuResources); ++Index) {
        ResetFixture();
        Descriptors[1][Index].u.Memory.Start.QuadPart += 4;
        CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(!Maps && !Reads);
        ResetFixture();
        Descriptors[0][Index].Flags ^= CM_RESOURCE_MEMORY_READ_ONLY;
        CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(!Maps && !Reads);
        ResetFixture();
        Descriptors[1][Index].Flags |= CM_RESOURCE_MEMORY_PREFETCHABLE;
        CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS && !Reads);
        CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
        ResetFixture();
        MapFailure = Index + 1;
        CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_INSUFFICIENT_RESOURCES);
        CHECK(Unmaps == Index && !Reads);
        Query(0, STATUS_DEVICE_NOT_READY);
        CHECK(!Reads);
    }

    ResetFixture();
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS && !Reads);
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    Request(0, 0, sizeof(ULONG), sizeof(MTK_CPU_READING), STATUS_INVALID_DEVICE_REQUEST);
    Request(0, IOCTL_MTK_CPU_QUERY_DOMAIN, 0, sizeof(MTK_CPU_READING), STATUS_INVALID_PARAMETER);
    Request(0, IOCTL_MTK_CPU_QUERY_DOMAIN, sizeof(ULONG), 4, STATUS_BUFFER_TOO_SMALL);
    BufferStatus = STATUS_BUFFER_TOO_SMALL;
    Query(0, STATUS_BUFFER_TOO_SMALL);
    BufferStatus = STATUS_SUCCESS;
    CHECK(!Reads);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Query(2, STATUS_INVALID_PARAMETER);

    for (ULONG Domain = 0; Domain < MTK_CPU_DOMAIN_COUNT; ++Domain) {
        Query(Domain, STATUS_SUCCESS);
        CHECK(Buffer.Reading.ControllerValue == 1 && Buffer.Reading.FrequencyCount == 2);
        CHECK(Buffer.Reading.FrequenciesKhz[0] == 2000000 + 200000 * Domain);
        CHECK(Buffer.Reading.RequestedKhz == 1500000 + 200000 * Domain);
        CHECK(Buffer.Reading.FrequenciesKhz[2] == 0);
    }

    PULONG R = Registers[0];
    R[0] |= 0x1000;
    Query(0, STATUS_SUCCESS);
    CHECK(Buffer.Reading.FrequenciesKhz[0] == 2000000);
    Version = 2;
    Query(0, STATUS_SUCCESS);
    CHECK(Buffer.Reading.FrequenciesKhz[0] == 6096000);
    R[CPU_PERFORMANCE / 4] = 1800000;
    Query(0, STATUS_SUCCESS);
    CHECK(Buffer.Reading.RequestedKhz == 1800000 && Buffer.Reading.ControllerValue == 1800000);

    R[CPU_PERFORMANCE / 4] = 1499999;
    Query(0, STATUS_DEVICE_DATA_ERROR);
    R[CPU_PERFORMANCE / 4] = 6096001;
    Query(0, STATUS_DEVICE_DATA_ERROR);
    R[CPU_PERFORMANCE / 4] = 2;
    Query(0, STATUS_DEVICE_DATA_ERROR);
    R[CPU_PERFORMANCE / 4] = 1;
    R[1] = 0;
    Query(0, STATUS_DEVICE_DATA_ERROR);
    R[1] = MAXULONG;
    Query(0, STATUS_DEVICE_DATA_ERROR);
    R[1] = 7000;
    Query(0, STATUS_DEVICE_DATA_ERROR);
    for (ULONG Index = 0; Index < MTK_CPU_MAX_OPPS; ++Index) R[Index] = 2000 - 10 * Index;
    R[CPU_PERFORMANCE / 4] = 31;
    Query(0, STATUS_SUCCESS);
    CHECK(Buffer.Reading.RequestedKhz == 1690000 && Buffer.Reading.FrequencyCount == 32);

    R[CPU_ENABLE / 4] = 0;
    ULONG Before = Reads;
    Query(0, STATUS_DEVICE_NOT_READY);
    CHECK(Reads == Before + 2);
    R[CPU_ENABLE / 4] = 1;
    R[CPU_STATUS / 4] = MAXULONG;
    Query(0, STATUS_DEVICE_NOT_READY);
    R[CPU_STATUS / 4] = 3;
    Version = 3;
    Query(0, STATUS_DEVICE_NOT_READY);
    Version = 2;
    R[CPU_PERFORMANCE / 4] = 0;
    ChangePerformance = TRUE;
    Query(0, STATUS_RETRY);
    ChangePerformance = FALSE;
    ChangeVersion = TRUE;
    Query(0, STATUS_RETRY);
    ChangeVersion = FALSE;
    LoseReady = TRUE;
    Query(0, STATUS_RETRY);

    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == Count);
    Before = Reads;
    Query(0, STATUS_DEVICE_NOT_READY);
    CHECK(Reads == Before);
    CheckTargets();
    TestPpm();
    TestDeepIdle();
    CHECK(SpinLockCalls > 0);
    return Failure;
}
