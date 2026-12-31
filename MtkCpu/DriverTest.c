// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include <wdf.h>
#include "CpuPpmCore.h"

static ULONG TestRead(PULONG Address);
static VOID TestWrite(PULONG Address, ULONG Value);
static PVOID TestMap(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protection);
static VOID TestUnmap(PVOID Address, SIZE_T Bytes);
static ULONG SpinLockCalls;
static KIRQL TestIrql;
static BOOLEAN DropNextOpp;
static BOOLEAN RundownInitialized[MTK_CPU_PPM_DOMAINS];
static BOOLEAN RundownOpen[MTK_CPU_PPM_DOMAINS];
static ULONG RundownReferences[MTK_CPU_PPM_DOMAINS];
static ULONG RundownInitializes, RundownReinitializes, RundownWaits, RundownAcquires, RundownReleases;
static VOID TestInitializeRundown(PEX_RUNDOWN_REF Ref);
static VOID TestReinitializeRundown(PEX_RUNDOWN_REF Ref);
static VOID TestWaitRundown(PEX_RUNDOWN_REF Ref);
static BOOLEAN TestAcquireRundown(PEX_RUNDOWN_REF Ref);
static VOID TestReleaseRundown(PEX_RUNDOWN_REF Ref);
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
#undef ExInitializeRundownProtection
#undef ExReInitializeRundownProtection
#undef ExWaitForRundownProtectionRelease
#undef ExAcquireRundownProtection
#undef ExReleaseRundownProtection
#define ExInitializeRundownProtection TestInitializeRundown
#define ExReInitializeRundownProtection TestReinitializeRundown
#define ExWaitForRundownProtectionRelease TestWaitRundown
#define ExAcquireRundownProtection TestAcquireRundown
#define ExReleaseRundownProtection TestReleaseRundown
static ULONG64 TestNow;
static ULONG TestDelays;
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
#undef KeQueryInterruptTime
#define KeQueryInterruptTime() TestNow
#define KeDelayExecutionThread TestDelay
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
#define KeGetCurrentIrql() TestIrql
#include "Driver.c"
#undef KeGetCurrentIrql
#undef DbgPrintEx

#define TEST_DEVICE ((WDFDEVICE)(ULONG_PTR)0x100)
#define TEST_RAW ((WDFCMRESLIST)(ULONG_PTR)0x103)
#define TEST_TRANSLATED ((WDFCMRESLIST)(ULONG_PTR)0x104)
#define CHECK(Condition) do { ++MtkCpuAssertionCount; if (!(Condition) && !Failure) Failure = __LINE__; } while (0)

static WDFFUNC TestWdf[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = TestWdf;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
static CPU_DEVICE Device;
static CM_PARTIAL_RESOURCE_DESCRIPTOR Descriptors[2][ARRAYSIZE(CpuResources)];
static ULONG Registers[MTK_CPU_PPM_DOMAINS][0x120 / sizeof(ULONG)];
static ULONG Version, ScalingMode;
static ULONG Maps, Unmaps, MapFailure, Reads, Count, Writes, EnableWrites;
static ULONG ReadyAfterDelays[MTK_CPU_PPM_DOMAINS];
static ULONG RecordWrites;
static CPU_DVFS_RECORD Record;
__declspec(dllexport) volatile ULONG MtkCpuAssertionCount;
static int Failure;

static ULONG RundownIndex(PEX_RUNDOWN_REF Ref) {
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain)
        if (Ref == &CpuFeedbackRundown[Domain]) return Domain;
    CHECK(FALSE);
    return 0;
}
static VOID TestInitializeRundown(PEX_RUNDOWN_REF Ref) {
    ULONG Domain = RundownIndex(Ref);
    CHECK(RundownReferences[Domain] == 0);
    RundownOpen[Domain] = TRUE;
    RundownInitialized[Domain] = TRUE;
    ++RundownInitializes;
}
static VOID TestReinitializeRundown(PEX_RUNDOWN_REF Ref) {
    ULONG Domain = RundownIndex(Ref);
    CHECK(RundownInitialized[Domain] && !RundownOpen[Domain] && RundownReferences[Domain] == 0);
    RundownOpen[Domain] = TRUE;
    ++RundownReinitializes;
}
static VOID TestWaitRundown(PEX_RUNDOWN_REF Ref) {
    ULONG Domain = RundownIndex(Ref);
    CHECK(RundownInitialized[Domain] && RundownOpen[Domain] && RundownReferences[Domain] == 0);
    RundownOpen[Domain] = FALSE;
    ++RundownWaits;
}
static BOOLEAN TestAcquireRundown(PEX_RUNDOWN_REF Ref) {
    ULONG Domain = RundownIndex(Ref);
    ++RundownAcquires;
    if (!RundownOpen[Domain]) return FALSE;
    RundownReferences[Domain]++;
    return TRUE;
}
static VOID TestReleaseRundown(PEX_RUNDOWN_REF Ref) {
    ULONG Domain = RundownIndex(Ref);
    ++RundownReleases;
    CHECK(RundownOpen[Domain] && RundownReferences[Domain] > 0);
    if (RundownReferences[Domain]) RundownReferences[Domain]--;
}

static ULONG TestRead(PULONG Address) {
    ++Reads;
    if (Address == &Version || Address == &ScalingMode) return *Address;
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
        ULONG_PTR Offset = (ULONG_PTR)Address - (ULONG_PTR)Registers[Domain];
        if (Offset >= sizeof(Registers[Domain])) continue;
        CHECK(Offset < MTK_CPU_PPM_MAX_OPPS * sizeof(ULONG) || Offset == CPU_PERFORMANCE || Offset == CPU_STATE);
        return *Address;
    }
    CHECK(FALSE);
    return MAXULONG;
}

/* The controller takes requests only after ENABLE, and only an index of its
 * table or, with frequency scaling, one of its speeds. */
static VOID TestWrite(PULONG Address, ULONG Value) {
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
        if (Address == &Registers[Domain][CPU_ENABLE / 4]) {
            CHECK(Value == 1);
            ++EnableWrites;
        } else if (Address == &Registers[Domain][CPU_PERFORMANCE / 4]) {
            CHECK(Registers[Domain][CPU_ENABLE / 4] == 1 && (Registers[Domain][CPU_STATE / 4] & CPU_STATE_CPUFREQ));
            CHECK(ScalingMode ? Value == Registers[Domain][0] * 1000 || Value == Registers[Domain][1] * 1000 ||
                Value == Registers[Domain][2] * 1000 : Value < 3);
            ++Writes;
            if (DropNextOpp) { DropNextOpp = FALSE; return; }
        } else continue;
        *Address = Value;
        return;
    }
    CHECK(FALSE);
}

static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval) {
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart == -10000);
    TestNow += 156250; // A 1 ms delay lasts until the next clock tick.
    ++TestDelays;
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain)
        if (ReadyAfterDelays[Domain] && ReadyAfterDelays[Domain] == TestDelays) Registers[Domain][CPU_STATE / 4] = 3;
    return STATUS_SUCCESS;
}

static PVOID TestMap(PHYSICAL_ADDRESS Address, SIZE_T Bytes, ULONG Protection) {
    ULONG Index = Maps++;
    CHECK(Index < ARRAYSIZE(CpuResources));
    CHECK(Protection == (PAGE_NOCACHE | (Index < MTK_CPU_PPM_DOMAINS ? PAGE_READWRITE : PAGE_READONLY)));
    CHECK(Address.QuadPart == CpuResources[Index].Address && Bytes == CpuResources[Index].Length);
    if (Maps == MapFailure) return NULL;
    PULONG Regions[] = {Registers[0], Registers[1], &Version, &ScalingMode};
    return Regions[Index];
}

static VOID TestUnmap(PVOID Address, SIZE_T Bytes) {
    CHECK(!RundownOpen[0] && !RundownOpen[1] && !RundownReferences[0] && !RundownReferences[1]);
    CHECK(!CpuDvfsDomains[0].Registers && !CpuDvfsDomains[1].Registers);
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
static VOID ResetFixture(VOID) {
    TestIrql = PASSIVE_LEVEL;
    DropNextOpp = FALSE;
    CpuInitializePpm();
    RtlZeroMemory(&Device, sizeof(Device));
    RtlZeroMemory(Registers, sizeof(Registers));
    RtlZeroMemory(Descriptors, sizeof(Descriptors));
    RtlZeroMemory(ReadyAfterDelays, sizeof(ReadyAfterDelays));
    Maps = Unmaps = MapFailure = Reads = Version = ScalingMode = Writes = EnableWrites = TestDelays = 0;
    Count = ARRAYSIZE(CpuResources);
    for (ULONG Index = 0; Index < Count; ++Index) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Resource = &Descriptors[0][Index];
        Resource->Type = CmResourceTypeMemory;
        Resource->Flags = Index < MTK_CPU_PPM_DOMAINS ? CM_RESOURCE_MEMORY_READ_WRITE : CM_RESOURCE_MEMORY_READ_ONLY;
        Resource->u.Memory.Start.QuadPart = CpuResources[Index].Address;
        Resource->u.Memory.Length = CpuResources[Index].Length;
        Descriptors[1][Index] = *Resource;
    }
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
        Registers[Domain][CPU_STATE / 4] = 3;
        Registers[Domain][0] = 2000 + 200 * Domain;
        Registers[Domain][1] = 1500 + 200 * Domain;
        Registers[Domain][2] = 500 + 225 * Domain;
        Registers[Domain][3] = Registers[Domain][2]; // The first repeated speed ends the table.
        Registers[Domain][CPU_PERFORMANCE / 4] = 1;
    }
}

static WCHAR CpuIds[CPU_PPM_PROCESSOR_COUNT][16] = {
    L"ACPI\\ACPI0007\\0", L"ACPI\\ACPI0007\\1", L"ACPI\\ACPI0007\\2", L"ACPI\\ACPI0007\\3",
    L"ACPI\\ACPI0007\\4", L"ACPI\\ACPI0007\\5", L"ACPI\\ACPI0007\\6", L"ACPI\\ACPI0007\\7"};
static PEPHANDLE Processors[CPU_PPM_PROCESSOR_COUNT];
static VOID RegisterProcessors(VOID) {
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        UNICODE_STRING Id;
        PEP_PREPARE_DEVICE Prepare = {&Id, FALSE};
        PEP_REGISTER_DEVICE Register = {0};
        PEP_DEVICE_STARTED Started = {0};
        RtlInitUnicodeString(&Id, CpuIds[Uid]);
        CHECK(CpuDpmNotify(PEP_DPM_PREPARE_DEVICE, &Prepare) && Prepare.DeviceAccepted);
        Register.DeviceId = &Id;
        Register.KernelHandle = (POHANDLE)(ULONG_PTR)(0x700 + Uid);
        CHECK(CpuDpmNotify(PEP_DPM_REGISTER_DEVICE, &Register) && Register.DeviceAccepted == PepDeviceAccepted);
        Processors[Uid] = Register.DeviceHandle;
        CHECK(Processors[Uid] == (PEPHANDLE)&CpuPpmProcessors[Uid]);
        Started.DeviceHandle = Processors[Uid];
        CHECK(CpuDpmNotify(PEP_DPM_DEVICE_STARTED, &Started));
    }
}

/* What Windows does with the answers at processor start (MSDN PPM power
 * notifications and Platform Performance Thresholds; the order and the checks
 * are those of fxppm.sys 26100/26300 InitPepPerfStates and
 * RegisterKernelPepPerf). FALSE leaves the processor without DVFS. */
typedef struct {
    ULONG Highest, Nominal, LowestNonlinear, Lowest, NominalMhz, DomainId, DomainMembers;
} INBOX_PERF;
static BOOLEAN InboxStart(PEPHANDLE Processor, INBOX_PERF *Perf) {
    PEP_PPM_QUERY_CAPABILITIES Caps = {0};
    PEP_PPM_QUERY_FEEDBACK_COUNTERS Counters = {0};
    PEP_PPM_QUERY_PERF_CAPABILITIES Range = {0};
    PEP_PPM_PERF_CONSTRAINTS Limit = {0};
    PEP_PPM_FEEDBACK_READ Read = {0};
    if (!CpuPpmNotify(Processor, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps) || !Caps.PerformanceStatesSupported ||
        Caps.FeedbackCounterCount != 1 || Caps.DiscretePerformanceStateCount || Caps.Reserved) return FALSE;
    Counters.Count = Caps.FeedbackCounterCount;
    if (!CpuPpmNotify(Processor, PEP_NOTIFY_PPM_QUERY_FEEDBACK_COUNTERS, &Counters) ||
        Counters.Counters[0].Counter != PROCESSOR_FEEDBACK_COUNTER_FREQUENCY ||
        Counters.Counters[0].Type != PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS || Counters.Counters[0].Affinitized ||
        Counters.Counters[0].DiscountIdle || Counters.Counters[0].Reserved || !Counters.Counters[0].NominalRate) return FALSE;
    if (!CpuPpmNotify(Processor, PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES, &Range) ||
        Range.HighestPerformance < Range.NominalPerformance ||
        Range.NominalPerformance < Range.LowestNonlinearPerformance ||
        Range.LowestNonlinearPerformance < Range.LowestPerformance || !Range.LowestPerformance) return FALSE;
    if (!CpuPpmNotify(Processor, PEP_NOTIFY_PPM_PERF_CONSTRAINTS, &Limit) ||
        Limit.GuaranteedPerformanceLimit > Range.NominalPerformance ||
        Limit.GuaranteedPerformanceLimit < Range.LowestPerformance) return FALSE;
    // The 32-bit products fxppm forms from these numbers.
    if ((ULONG64)Range.HighestPerformance * Counters.Counters[0].NominalRate + Range.NominalPerformance / 2 > MAXULONG ||
        (ULONG64)Range.HighestPerformance * 100 > MAXULONG) return FALSE;
    if (!CpuPpmNotify(Processor, PEP_NOTIFY_PPM_FEEDBACK_READ, &Read) || !Read.InstantaneousValue ||
        Read.InstantaneousValue > Counters.Counters[0].NominalRate) return FALSE;
    *Perf = (INBOX_PERF){Range.HighestPerformance, Range.NominalPerformance, Range.LowestNonlinearPerformance,
        Range.LowestPerformance, Counters.Counters[0].NominalRate, Range.DomainId, Range.DomainMembers};
    return TRUE;
}

// All processors of a domain have to agree (fxppm ValidatePepPerformanceSymmetry).
static VOID CheckDomains(const INBOX_PERF *Perf) {
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        ULONG Domain = Uid < 6 ? 0 : 1;
        CHECK(Perf[Uid].DomainId == Domain && Perf[Uid].DomainMembers == (Domain ? 2u : 6u));
        CHECK(RtlEqualMemory(&Perf[Uid], &Perf[Domain ? 6 : 0], sizeof(*Perf)));
        CHECK(Perf[Uid].NominalMhz == (Domain ? 2200u : 2000u));
        CHECK(Perf[Uid].Highest == (Domain ? 2200u : 748u) && Perf[Uid].Lowest == (Domain ? 725u : 187u));
    }
}

static BOOLEAN SetWindow(ULONG Uid, ULONG Minimum, ULONG Desired, ULONG Maximum) {
    PEP_PPM_PERF_SET_V2 Request = {Minimum, Maximum, Desired, 0, 0, 0};
    return CpuPpmNotify(Processors[Uid], PEP_NOTIFY_PPM_PERF_SET, &Request);
}
static BOOLEAN Set(ULONG Uid, ULONG Desired, ULONG Maximum) {
    return SetWindow(Uid, 0, Desired, Maximum);
}
static ULONG64 Feedback(ULONG Uid, BOOLEAN Expected) {
    const ULONG64 Sentinel = 0x5A5A5A5A5A5A5A5AULL;
    PEP_PPM_FEEDBACK_READ Read = {.InstantaneousValue = Sentinel};
    ULONG Locks = SpinLockCalls, BeforeReads = Reads, Acquires = RundownAcquires;
    ULONG Domain = MTK_CPU_PPM_DOMAIN_OF(Uid);
    BOOLEAN Accepted = CpuPpmNotify(Processors[Uid], PEP_NOTIFY_PPM_FEEDBACK_READ, &Read);
    CHECK(SpinLockCalls == Locks && Accepted == Expected);
    CHECK(RundownReferences[Domain] == 0);
    if (TestIrql > DISPATCH_LEVEL) CHECK(RundownAcquires == Acquires);
    if (!RundownOpen[Domain] || TestIrql > DISPATCH_LEVEL) CHECK(Reads == BeforeReads);
    if (Accepted) CHECK(Reads == BeforeReads + 2 && Read.InstantaneousValue != Sentinel);
    else CHECK(Read.InstantaneousValue == Sentinel);
    return Read.InstantaneousValue;
}

static ULONG64 Speed(ULONG Uid) {
    return Feedback(Uid, TRUE);
}

static VOID TestFeedback(VOID) {
    RtlInitUnicodeString(&CpuIdleParameters, L"\\Registry\\Machine\\System\\MtkCpuTest");
    for (ULONG Mode = 0; Mode < 2; ++Mode) {
        ResetFixture();
        RegisterProcessors();
        ScalingMode = Mode;
        (VOID)Feedback(6, FALSE);
        CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
        Registers[1][CPU_PERFORMANCE / 4] = MAXULONG;
        CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
        (VOID)Feedback(6, FALSE);
        CHECK(Speed(0) == 1500);
        TestIrql = DISPATCH_LEVEL;
        // Hardware may expose an index or kHz regardless of the write format.
        Registers[1][CPU_PERFORMANCE / 4] = 2;
        CHECK(Speed(7) == 725);
        Registers[1][CPU_PERFORMANCE / 4] = 1478000;
        CHECK(Speed(6) == 1478);
        const ULONG Invalid[] = {3, 31, 32, 724999, 2200001, MAXULONG};
        for (ULONG i = 0; i < ARRAYSIZE(Invalid); ++i) {
            Registers[1][CPU_PERFORMANCE / 4] = Invalid[i];
            (VOID)Feedback(6, FALSE);
        }
        Registers[1][CPU_PERFORMANCE / 4] = Mode ? 725000 : 2;
        DropNextOpp = TRUE;
        CHECK(Set(6, 2200, 2200) && Writes == 1 && Speed(7) == 725);
        CHECK(Set(7, 2200, 2200) && Writes == 2 && Speed(6) == 2200);
        CHECK(Set(6, 2200, 2200) && Writes == 2);
        Registers[1][CPU_PERFORMANCE / 4] = Mode ? 1700000 : 1;
        CHECK(Speed(6) == 1700 && Set(7, 2200, 2200) && Writes == 3);
        Registers[1][CPU_STATE / 4] = 0;
        (VOID)Feedback(7, FALSE);
        CHECK(Set(6, 725, 2200) && Writes == 3);
        Registers[1][CPU_STATE / 4] = MAXULONG;
        (VOID)Feedback(6, FALSE);
        CHECK(Set(7, 725, 2200) && Writes == 3);
        Registers[1][CPU_STATE / 4] = 3;
        TestIrql = HIGH_LEVEL;
        (VOID)Feedback(7, FALSE);
        TestIrql = PASSIVE_LEVEL;
        CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
        (VOID)Feedback(6, FALSE);
        Registers[1][CPU_STATE / 4] = MAXULONG;
        ULONG RecordsBefore = RecordWrites;
        CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
        CHECK(RecordWrites == RecordsBefore + 1 && Record.Domain[1].Status == STATUS_DEVICE_NOT_READY && !RundownOpen[1]);
        CHECK(Speed(0) == 1500);
        (VOID)Feedback(6, FALSE);
        CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
        Registers[1][CPU_STATE / 4] = 3;
        CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS && Speed(7) == 725);
        // Release must also be safe without a preceding D0Exit.
        CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
        (VOID)Feedback(7, FALSE);
        (VOID)Feedback(0, FALSE);
    }
    CpuIdleParameters.Buffer = NULL;
}

static CPU_SAMPLE Sample;
static ULONG SampleBytes, SampleCalls;
static NTSTATUS SampleStatus;
static NTSTATUS SampleBuffer(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, size_t Size, PVOID *Data, size_t *Length) {
    (void)Globals; (void)Request; (void)Length;
    CHECK(Size == sizeof(Sample));
    if (SampleBytes < Size) return STATUS_BUFFER_TOO_SMALL;
    *Data = &Sample;
    return STATUS_SUCCESS;
}
static VOID SampleComplete(PWDF_DRIVER_GLOBALS Globals, WDFREQUEST Request, NTSTATUS Status, ULONG_PTR Info) {
    (void)Globals; (void)Request;
    CHECK(Info == (NT_SUCCESS(Status) ? sizeof(Sample) : 0));
    ++SampleCalls;
    SampleStatus = Status;
}
static VOID TestSample(VOID) {
    TestWdf[WdfRequestRetrieveOutputBufferTableIndex] = (WDFFUNC)SampleBuffer;
    TestWdf[WdfRequestCompleteWithInformationTableIndex] = (WDFFUNC)SampleComplete;
    ResetFixture();
    RegisterProcessors();
    SampleBytes = sizeof(Sample) - 1U;
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(SampleStatus == STATUS_BUFFER_TOO_SMALL && !Reads);
    ++SampleBytes;
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE + 4U);
    CHECK(SampleStatus == STATUS_INVALID_DEVICE_REQUEST && !Reads);
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 1, CPU_READ_SAMPLE);
    CHECK(SampleStatus == STATUS_INVALID_DEVICE_REQUEST && SampleCalls == 3 && !Reads);
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(!Sample.Present && !Reads && !Writes);
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Set(6, 2200, 2200));
    Registers[1][CPU_PERFORMANCE / 4] = 2;
    ULONG Before = Writes;
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(SampleStatus == STATUS_SUCCESS && Sample.Version == 2 && Sample.Present == 3);
    CHECK(!Sample.Domain[0].Requests && !Sample.Domain[0].TargetKhz);
    CHECK(Sample.Domain[1].Requests == 1 && Sample.Domain[1].Desired == 2200 &&
          Sample.Domain[1].TargetKhz == 2200000 && Sample.Domain[1].SelectedKhz == 725000 && Before == Writes);
    /* One clock answers both members: CPU7's lower window must not lower
     * what CPU6 asked for (PEP_PPM_PERF_SET is per processor). */
    CHECK(Set(7, 1700, 2200));
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(Sample.Domain[1].Requests == 2 && Sample.Domain[1].TargetKhz == 2200000 &&
          Sample.Domain[1].SelectedKhz == 2200000);
    CHECK(Sample.Member[6].Minimum == 0 && Sample.Member[6].Desired == 2200 && Sample.Member[6].Maximum == 2200);
    CHECK(Sample.Member[7].Minimum == 0 && Sample.Member[7].Desired == 1700 && Sample.Member[7].Maximum == 2200);
    /* A parked-style window (lowest only) leaves the busy request standing. */
    CHECK(SetWindow(7, 725, 725, 725));
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(Sample.Domain[1].Minimum == 725 && Sample.Domain[1].Desired == 2200 &&
          Sample.Domain[1].Maximum == 2200 && Sample.Domain[1].TargetKhz == 2200000 && Speed(6) == 2200);
    /* The floor beats the desire and the parked member's ceiling. */
    CHECK(SetWindow(6, 1700, 725, 725));
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(Sample.Domain[1].Minimum == 1700 && Sample.Domain[1].Desired == 725 &&
          Sample.Domain[1].Maximum == 725 && Sample.Domain[1].TargetKhz == 1700000);
    /* The last idle window returns the cluster to the lowest OPP. */
    CHECK(SetWindow(6, 725, 725, 725));
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(Sample.Domain[1].TargetKhz == 725000 && Speed(6) == 725 && Speed(7) == 725);
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Before = Reads;
    CpuSampleRequest(NULL, (WDFREQUEST)TEST_DEVICE, SampleBytes, 0, CPU_READ_SAMPLE);
    CHECK(Reads == Before && !Sample.Present && !Sample.Domain[1].SelectedKhz && !Sample.Domain[1].TargetKhz);
    CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
}

static VOID TestDvfs(VOID) {
    INBOX_PERF Perf[CPU_PPM_PROCESSOR_COUNT];
    PEP_PPM_FEEDBACK_READ Read = {.CounterIndex = 1};

    RtlInitUnicodeString(&CpuIdleParameters, L"\\Registry\\Machine\\System\\MtkCpuTest");

    // Processors that start before the controller and after it are one domain.
    ResetFixture();
    RegisterProcessors();
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; Uid += 2) CHECK(!InboxStart(Processors[Uid], &Perf[Uid]));
    CHECK(!Reads && !CpuPpmNotify(Processors[0], PEP_NOTIFY_PPM_FEEDBACK_READ, &Read));
    CHECK(Set(6, 725, 2200) && !Writes);
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    Registers[0][0] = 1900; // A slower bin does not change what Windows was told.
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(EnableWrites == 2 && !TestDelays && Writes == 1 && Registers[1][CPU_PERFORMANCE / 4] == 2);
    CHECK(Speed(6) == 725 && Speed(0) == 1500);
    CHECK(RecordWrites == 1 && Record.Domain[0].Status == STATUS_SUCCESS && Record.Domain[0].HardwareState == 3 &&
        Record.Domain[0].Opps == 3 && Record.Domain[0].HighestMhz == 1900 && Record.Domain[1].HighestMhz == 2200);
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) CHECK(InboxStart(Processors[Uid], &Perf[Uid]));
    CheckDomains(Perf);
    CHECK(Set(0, 748, 748) && Registers[0][CPU_PERFORMANCE / 4] == 0 && Speed(5) == 1900);

    // The usual order. An OPP is the slowest one that reaches the request,
    // and the domain follows only its strongest member window.
    ResetFixture();
    RegisterProcessors();
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS && !Writes);
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) CHECK(InboxStart(Processors[Uid], &Perf[Uid]));
    CheckDomains(Perf);
    CHECK(Set(6, 2200, 2200) && Writes == 1 && Registers[1][CPU_PERFORMANCE / 4] == 0 && Speed(7) == 2200);
    CHECK(Set(7, 1701, 2200) && Writes == 1 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    CHECK(Set(7, 1700, 2200) && Writes == 1 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    CHECK(Set(7, 725, 2200) && Writes == 1 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    // A thermal limit between two OPPs takes the slower one. Windows caps the
    // whole domain, so both members carry the limit before it can bind.
    CHECK(Set(6, 2199, 2199) && Writes == 1 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    CHECK(Set(7, 2199, 2199) && Registers[1][CPU_PERFORMANCE / 4] == 1 && Speed(6) == 1700);
    CHECK(Set(6, 1699, 1699) && Writes == 2 && Registers[1][CPU_PERFORMANCE / 4] == 1);
    CHECK(Set(7, 1699, 1699) && Registers[1][CPU_PERFORMANCE / 4] == 2 && Speed(6) == 725);
    CHECK(Set(7, 1, 1) && Writes == 3 && Registers[1][CPU_PERFORMANCE / 4] == 2);
    CHECK(Set(6, 1, 1) && Writes == 3 && Registers[1][CPU_PERFORMANCE / 4] == 2);
    CHECK(Registers[0][CPU_PERFORMANCE / 4] == 1 && Set(3, 748, 748) && Registers[0][CPU_PERFORMANCE / 4] == 0);
    ULONG DomainWrites = Writes;
    CHECK(Set(5, 748, 748) && Writes == DomainWrites && Speed(3) == 2000 && Speed(6) == 725);

    // The table and the request survive a power cycle of the controller.
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ULONG BeforeWrites = Writes, BeforeReads = Reads;
    CHECK(Set(6, 1700, 2200) && Writes == BeforeWrites && Reads == BeforeReads);
    ScalingMode = 1; // Frequency scaling takes kHz.
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Registers[0][CPU_PERFORMANCE / 4] == 2000000 && Registers[1][CPU_PERFORMANCE / 4] == 1700000);
    CHECK(Speed(0) == 2000 && Speed(6) == 1700);
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS && Unmaps == Count);

    // Stock waits 300 ms for both state bits, then needs only the CPUFREQ bit.
    ResetFixture();
    RegisterProcessors();
    CHECK(Set(0, 748, 748) && Set(6, 2200, 2200) && !Writes);
    Registers[0][CPU_STATE / 4] = 1;
    Registers[1][CPU_STATE / 4] = 0;
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(TestDelays == 20 && EnableWrites == 2 && Writes == 1 && Registers[0][CPU_PERFORMANCE / 4] == 0);
    CHECK(!CpuDvfsDomains[1].Registers && !InboxStart(Processors[6], &Perf[6]));
    (VOID)Feedback(6, FALSE);
    CHECK(Record.Domain[1].Status == STATUS_DEVICE_NOT_READY && Speed(0) == 2000);
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    TestDelays = 0;
    ReadyAfterDelays[1] = 13;
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(TestDelays == 20 && Writes == 3 && Registers[1][CPU_PERFORMANCE / 4] == 0);
    CHECK(Record.Domain[0].HardwareState == CPU_STATE_CPUFREQ &&
        Record.Domain[1].HardwareState == (CPU_STATE_CPUFREQ | CPU_STATE_SVS));
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);

    // Table version 2 has a wider MHz field; an empty or unordered table is refused.
    static const struct { ULONG Version, Entries[4], Opps; NTSTATUS Status; } Tables[] = {
        {2, {4500, 1500, 500, 500}, 3, STATUS_SUCCESS},
        {1, {0x17000 | 2000, 0x12000 | 1500, 500, 500}, 3, STATUS_SUCCESS},
        {1, {0, 0, 0, 0}, 0, STATUS_DEVICE_DATA_ERROR},
        {1, {1500, 2000, 500, 500}, 0, STATUS_DEVICE_DATA_ERROR},
        {1, {2000, 1500, 0, 0}, 0, STATUS_DEVICE_DATA_ERROR},
    };
    for (ULONG Index = 0; Index < ARRAYSIZE(Tables); ++Index) {
        ResetFixture();
        Version = Tables[Index].Version;
        RtlCopyMemory(Registers[0], Tables[Index].Entries, sizeof(Tables[Index].Entries));
        CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
        CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
        CHECK(Record.TableVersion == Version && Record.Domain[0].Status == Tables[Index].Status &&
            Record.Domain[0].Opps == Tables[Index].Opps && Record.Domain[1].Opps == 3);
        CHECK(CpuDvfsDomains[0].Registers == (Tables[Index].Opps ? Registers[0] : NULL));
        CHECK(CpuDvfsDomains[0].NominalMhz == (Version == 2 ? 4500u : 2000u));
    }
    // A repeat D0 entry still replays policy, but the unchanged record needs no registry write.
    ResetFixture();
    RegisterProcessors();
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(Set(6, 725, 2200) && Set(7, 2200, 2200) && Speed(6) == 2200);
    ULONG SavedRecords = RecordWrites;
    ULONG OppWrites = Writes;
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(RecordWrites == SavedRecords && Writes == OppWrites + 1);
    CHECK(CpuDpmNotify(PEP_DPM_UNREGISTER_DEVICE, &(PEP_UNREGISTER_DEVICE){Processors[7]}));
    CHECK(Speed(6) == 725 && !CpuPpmProcessors[7].Requested);
    CHECK(CpuDpmNotify(PEP_DPM_UNREGISTER_DEVICE, &(PEP_UNREGISTER_DEVICE){Processors[6]}));
    CHECK(!CpuDvfsDomains[1].Requested && CpuDvfsDomains[1].Desired == 0);
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(CpuRelease(TEST_DEVICE, TEST_TRANSLATED) == STATUS_SUCCESS);
    CpuIdleParameters.Buffer = NULL;
}

static VOID TestPpm(VOID) {
    PEPHANDLE Processor;
    UNICODE_STRING BadId;
    PEP_PREPARE_DEVICE BadPrepare = {&BadId, TRUE};
    PEP_DEVICE_POWER_STATE Power = {0};
    PEP_PPM_ENTER_SYSTEM_STATE Enter = {0};
    PEP_PPM_RESUME_FROM_SYSTEM_STATE Resume = {0};
    PEP_PPM_QUERY_CAPABILITIES Caps = {0};
    ResetFixture();
    RegisterProcessors();
    Processor = Processors[6];
    RtlInitUnicodeString(&BadId, L"ACPI\\ACPI0007\\8");
    CHECK(CpuDpmNotify(PEP_DPM_PREPARE_DEVICE, &BadPrepare) && !BadPrepare.DeviceAccepted);
    {
        /* Notifications that may come with interrupts off never take CpuPpmLock. */
        PEP_PPM_IDLE_EXECUTE Execute = {STATUS_SUCCESS, 0, 0};
        PEP_PPM_TEST_IDLE_STATE TestIdle = {0, 0, 0};
        PEP_PPM_IS_PROCESSOR_HALTED Halted = {TRUE};
        PEP_PPM_INITIATE_WAKE Wake = {FALSE};
        PEP_PPM_IDLE_COMPLETE IdleComplete = {0};
        ULONG Residency[4] = {0x11, 0x22, 0x33, 0x44};
        ULONG BeforeLocks = SpinLockCalls;
        CHECK(CpuPpmNotify(Processor, PEP_NOTIFY_PPM_IDLE_EXECUTE, &Execute) &&
              Execute.Status == STATUS_NOT_SUPPORTED);
        Execute.Status = STATUS_SUCCESS;
        CHECK(CpuPpmNotify(Processor, PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE, &Execute) &&
              Execute.Status == STATUS_NOT_SUPPORTED);
        CHECK(CpuPpmNotify(Processor, PEP_NOTIFY_PPM_TEST_IDLE_STATE, &TestIdle) &&
              TestIdle.VetoReason == CPU_PPM_IDLE_VETO);
        CHECK(CpuPpmNotify(NULL, PEP_NOTIFY_PPM_IS_PROCESSOR_HALTED, &Halted) && !Halted.Halted);
        CHECK(CpuPpmNotify(Processor, PEP_NOTIFY_PPM_INITIATE_WAKE, &Wake) && Wake.NeedInterruptForCompletion);
        CHECK(CpuPpmNotify(Processor, PEP_NOTIFY_PPM_IDLE_COMPLETE, &IdleComplete));
        CHECK(!CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_PLATFORM_STATE_RESIDENCIES, Residency));
        CHECK(Residency[0] == 0x11 && Residency[3] == 0x44);
        CHECK(SpinLockCalls == BeforeLocks);
    }
    {
        /* A required component idle-state notification completes in place for
         * an accepted processor and is refused for any other handle. */
        PEP_NOTIFY_COMPONENT_IDLE_STATE Idle = {Processor, 0, 1, FALSE, FALSE};
        PEP_NOTIFY_COMPONENT_IDLE_STATE Foreign = {(PEPHANDLE)&Idle, 0, 1, FALSE, FALSE};
        CHECK(CpuDpmNotify(PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE, &Idle) && Idle.Completed);
        Idle.DriverNotified = TRUE; Idle.IdleState = 0; Idle.Completed = FALSE;
        CHECK(CpuDpmNotify(PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE, &Idle) && Idle.Completed);
        CHECK(!CpuDpmNotify(PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE, &Foreign) && !Foreign.Completed);
    }
    Power.DeviceHandle = (PEPHANDLE)((ULONG_PTR)Processor + 1);
    CHECK(!CpuDpmNotify(PEP_DPM_DEVICE_POWER_STATE, &Power));
    Power.DeviceHandle = Processor;
    CHECK(CpuDpmNotify(PEP_DPM_DEVICE_POWER_STATE, &Power));
    CHECK(CpuPpmNotify(Processor, PEP_NOTIFY_PPM_ENTER_SYSTEM_STATE, &Enter));
    CHECK(CpuPpmNotify(Processor, PEP_NOTIFY_PPM_RESUME_FROM_SYSTEM_STATE, &Resume));
    CHECK(CpuDpmNotify(PEP_DPM_UNREGISTER_DEVICE, &(PEP_UNREGISTER_DEVICE){Processor}));
    CHECK(!CpuDpmNotify(PEP_DPM_DEVICE_POWER_STATE, &Power));
    CHECK(!CpuPpmNotify(Processor, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps));
    CHECK(!Reads && !Writes);
}

static VOID TestDomainCoordination(VOID) {
    PEP_PPM_QUERY_DOMAIN_INFO Info = {0};
    ResetFixture();
    RegisterProcessors();
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS);
    CHECK(CpuD0Entry(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);

    /* Reject mismatched domain IDs without flipping coordination state. */
    Info.DomainId = 1;
    CHECK(!CpuPpmNotify(Processors[0], PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO, &Info));
    CHECK(!CpuDvfsDomains[0].DomainCoordinated && !CpuDvfsDomains[1].DomainCoordinated);
    Info.DomainId = 0;
    CHECK(!CpuPpmNotify(Processors[6], PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO, &Info));
    CHECK(!CpuDvfsDomains[0].DomainCoordinated && !CpuDvfsDomains[1].DomainCoordinated);

    /* Accept matching domain IDs with SW_ANY and non-affinitized PERF_SET. */
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
        PEPHANDLE Member = Processors[Domain ? 7 : 5];
        RtlFillMemory(&Info, sizeof(Info), 0xA5);
        Info.DomainId = Domain;
        CHECK(CpuPpmNotify(Member, PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO, &Info));
        CHECK(Info.DomainId == Domain &&
              Info.CoordinationType == PROCESSOR_DOMAIN_COORDIANTION_SW_ANY &&
              !Info.IdleProcessorsDiscounted &&
              !Info.SchedulerDirectedTransitionsSupported &&
              !Info.AffinitizePerfSet &&
              Info.WorstCaseTransitionLatency == 0 &&
              Info.WorstCaseTransitionOverhead == 0);
        CHECK(CpuDvfsDomains[Domain].DomainCoordinated);
    }

    /* Under SW_ANY, any member's PERF_SET applies to the whole domain without
     * stale sibling windows holding the clock high. */
    CHECK(Set(6, 2200, 2200) && Speed(6) == 2200 && Speed(7) == 2200);
    CHECK(Set(7, 725, 2200) && Speed(6) == 725 && Speed(7) == 725);
    CHECK(Set(0, 748, 748) && Speed(0) == 2000 && Speed(5) == 2000);
    CHECK(Set(3, 187, 748) && Speed(0) == 500 && Speed(5) == 500);
    CHECK(CpuD0Exit(TEST_DEVICE, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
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
    CHECK(Access == (KEY_READ | KEY_WRITE) && Attributes != NULL &&
        Title == 0 && Class == NULL && Options == REG_OPTION_NON_VOLATILE && Disposition == NULL);
    *Key = (HANDLE)(ULONG_PTR)0x100;
    return STATUS_SUCCESS;
}

static NTSTATUS TestCloseIdleKey(HANDLE Key) {
    CHECK(Key == (HANDLE)(ULONG_PTR)0x100);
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
    static const WCHAR DvfsName[] = L"DvfsRecord";
    UNREFERENCED_PARAMETER(Key);
    UNREFERENCED_PARAMETER(Title);
    if (Name->Length == sizeof(DvfsName) - sizeof(WCHAR) && RtlEqualMemory(Name->Buffer, DvfsName, Name->Length)) {
        CHECK(Type == REG_BINARY && Bytes == sizeof(Record));
        RtlCopyMemory(&Record, Data, sizeof(Record));
        ++RecordWrites;
    }
    if (Name->Length == sizeof(PageName) - sizeof(WCHAR) &&
        RtlEqualMemory(Name->Buffer, PageName, Name->Length)) {
        CHECK(TestIdleGuardHeld && Type == REG_BINARY && Bytes == sizeof(CpuIdleScratch.Page));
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
    ResetFixture();
    CpuPpmProcessors[2].Registered = TRUE;
    CpuPpmProcessors[6].Registered = TRUE;
    CHECK(!CpuIdleStatesReported);
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps) && Caps.IdleStateCount == 0);
    CHECK(!CpuPpmNotify(Big, PEP_NOTIFY_PPM_LPI_SUPPORTED, &Lpi) && !Lpi.OverrideLpiStates);
    Query.Count = MTK_IDLE_STATES;
    CHECK(!CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query));
    CHECK(!CpuPpmNotify(NULL, PEP_NOTIFY_PPM_QUERY_VETO_REASONS, &Reasons));

    /* A previous package's automatically saved policy still boots with WFI. */
    {
        MTK_IDLE_GUARD Existing;
        uint32_t Flags = 0;
        MtkIdleGuardDefaults(&Existing);
        Existing.Confirmed = MTK_IDLE_LEVEL_MAX;
        CHECK(CpuIdleBootLevel(&Existing, &Flags, TRUE, FALSE) == MTK_IDLE_STATE_WFI &&
            Existing.Boots == 1 && Flags == 0);
    }

    /* Opted-in boots still step through the guard and require this boot's timer. */
    for (uint32_t Policy = 1; Policy <= MTK_IDLE_LEVEL_MAX; ++Policy) {
        for (uint32_t Running = 0; Running <= MTK_IDLE_LEVEL_MAX; ++Running) {
            MTK_IDLE_GUARD Existing = {0};
            uint32_t Flags = 0;
            ULONG Expected = Running == 0 ? Policy : MTK_IDLE_STATE_WFI;
            MtkIdleGuardDefaults(&Existing);
            Existing.Policy = Policy;
            Existing.Confirmed = Policy;
            Existing.Running = Running;
            CpuIdleLevel = CpuIdleBootLevel(&Existing, &Flags, TRUE, TRUE);
            CpuIdleStatesReported = CpuIdleLevel != 0;
            CHECK(CpuIdleLevel == Expected && CpuIdleStatesReported == (Expected != 0) &&
                Existing.Running == 0 && Existing.Boots == 1);
            CHECK(((Flags & MTK_IDLE_GUARD_FALLBACK) != 0) == (Running != 0));
            RtlZeroMemory(&Caps, sizeof(Caps));
            Lpi.OverrideLpiStates = FALSE;
            CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps) &&
                Caps.IdleStateCount == (Expected != 0 ? Expected + 1U : 0) && Caps.PerformanceStatesSupported);
            CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_LPI_SUPPORTED, &Lpi) == (Expected != 0) &&
                Lpi.OverrideLpiStates == (Expected != 0));
            Query.Count = MTK_IDLE_STATES;
            CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query) == (Expected != 0));
            if (Expected != 0) CHECK(Query.Count == Expected + 1U);
        }
    }

    /* A normal guard level is still suppressed when TimerActive is false,
       including the actual false result from an uninitialized record page. */
    {
        MTK_IDLE_GUARD Existing = {0};
        uint32_t Flags = 0;
        MtkIdleGuardDefaults(&Existing);
        Existing.Confirmed = MTK_IDLE_LEVEL_MAX - 1u;
        CHECK(CpuIdleBootLevel(&Existing, &Flags, FALSE, TRUE) == MTK_IDLE_STATE_WFI &&
            (Flags & MTK_IDLE_GUARD_NO_TIMER) && Existing.Boots == 1);

        RtlZeroMemory(TestIdlePage, sizeof(TestIdlePage));
        MtkIdleBootAdvance(TestIdlePage);
        CHECK(!MtkIdleTimerActive(TestIdlePage));
        MtkIdleGuardDefaults(&Existing);
        Existing.Confirmed = MTK_IDLE_LEVEL_MAX - 1u;
        Flags = 0;
        CHECK(CpuIdleBootLevel(&Existing, &Flags, MtkIdleTimerActive(TestIdlePage), TRUE) == MTK_IDLE_STATE_WFI &&
            (Flags & MTK_IDLE_GUARD_NO_TIMER) && Existing.Boots == 1);
    }

    /* Exercise an opted-in boot that is capped at cluster power-down. */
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

    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_CAPABILITIES, &Caps) && Caps.IdleStateCount == 3);
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_LPI_SUPPORTED, &Lpi) && Lpi.OverrideLpiStates);
    Query.Count = 2;
    CHECK(!CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query));
    Query.Count = MTK_IDLE_STATES;
    Query.States[3].Ulong = 0xA5;
    CHECK(CpuPpmNotify(Big, PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2, &Query) && Query.Count == 3);
    CHECK(Query.States[0].Ulong == 0x87 && Query.States[1].Ulong == 0x81 && Query.States[3].Ulong == 0xA5);
    CHECK(Query.States[1].Latency == 1500 && Query.States[1].BreakEvenDuration == 14000);
    CHECK(Query.States[2].BreakEvenDuration == 19000);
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

    ULONG Flushes = TestFlushes, Closes = TestIdleKeyCloses;
    UNICODE_STRING OriginalParameters = CpuIdleParameters;
    RtlInitUnicodeString(&CpuIdleParameters, L"\\Registry\\Machine\\System\\MtkCpuTest");
    CpuIdleShutdown(TEST_DEVICE);
    CpuIdleParameters = OriginalParameters;
    CHECK(CpuIdleAllowed == CPU_IDLE_STOPPED && CpuIdleGuard.Running == 0 &&
        TestRunningMarker == 0 && (Session->GuardFlags & MTK_IDLE_GUARD_SHUTDOWN) &&
        TestFlushes == Flushes && TestShutdownPages == 1 && TestIdleKeyCloses == Closes + 1 && !TestIdleGuardHeld);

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
    }
    ResetFixture();
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_SUCCESS && !Reads);
    CHECK(CpuPrepare(TEST_DEVICE, TEST_RAW, TEST_TRANSLATED) == STATUS_DEVICE_CONFIGURATION_ERROR);
    TestDvfs();
    TestDomainCoordination();
    TestFeedback();
    TestSample();
    TestPpm();
    TestDeepIdle();
    CHECK(SpinLockCalls > 0);
    CHECK(RundownReleases && RundownAcquires > RundownReleases && RundownWaits >= RundownInitializes && RundownReinitializes);
    return Failure;
}
