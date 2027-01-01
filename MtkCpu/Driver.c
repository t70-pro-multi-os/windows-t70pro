// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkCpu"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#define PEP_KERNEL_INFORMATION_VERSION PEP_KERNEL_INFORMATION_V3
#include <pep_x.h>
#include "CpuIo.h"
#include "CpuPpmCore.h"
#include "DeepIdleCore.h"
#include "../Tools/T70SystemHive.h"
#include "../Tools/T70Delay.h"

// The two domain windows and the CSRAM range come from the effective MT6789 DTB.
static const struct {
    ULONG Address;
    ULONG Length;
    USHORT Access;
} CpuResources[] = {
    {0x0011bc10, 0x120, CM_RESOURCE_MEMORY_READ_WRITE},
    {0x0011bd30, 0x120, CM_RESOURCE_MEMORY_READ_WRITE},
    {0x00114ffc, sizeof(ULONG), CM_RESOURCE_MEMORY_READ_ONLY}, // USRAM + 0xbfc.
    {0x0011c0cc, sizeof(ULONG), CM_RESOURCE_MEMORY_READ_ONLY}, // CSRAM + 0x4cc.
};
#define CPU_VERSION_RESOURCE MTK_CPU_PPM_DOMAINS
#define CPU_MODE_RESOURCE (CPU_VERSION_RESOURCE + 1)
C_ASSERT(ARRAYSIZE(CpuResources) == CPU_MODE_RESOURCE + 1);
C_ASSERT(CPU_LUT + MTK_CPU_PPM_MAX_OPPS * sizeof(ULONG) <= CPU_ENABLE);

#define CPU_PPM_PROCESSOR_SIGNATURE 0x70303763u
#define CPU_PPM_PROCESSOR_COUNT 8u
typedef struct {
    ULONG Signature;
    ULONG Uid;
    POHANDLE KernelHandle;
    BOOLEAN Registered;
    /* The processor's own PERF_SET window, composed into its domain. */
    BOOLEAN Requested;
    ULONG Minimum, Desired, Maximum;
} CPU_PPM_PROCESSOR;

// Stock DT cpu@*: performance-domains and capacity-dmips-mhz. The range is
// that of the stock policies; it stands in until the firmware's table is read.
static const struct {
    ULONG Processors;
    uint32_t CapacityDmipsMhz;
    uint32_t RangeKhz[2];
} CpuDomains[MTK_CPU_PPM_DOMAINS] = {
    {6, 383, {2000000, 500000}},
    {2, 1024, {2200000, 725000}},
};

typedef struct {
    PULONG Registers;          // NULL while the controller takes no request
    MTK_CPU_PPM_DOMAIN Table;
    ULONG Highest, Lowest, NominalMhz;
    BOOLEAN Reported;          // Windows has the three values above
    BOOLEAN DomainCoordinated; // Windows queried SW_ANY domain coordination
    BOOLEAN Requested;
    ULONG Requests, Minimum, Desired, Maximum;    // the last PEP_NOTIFY_PPM_PERF_SET
    ULONG TargetIndex;
} CPU_DVFS_DOMAIN;

// Parameters\DvfsRecord, refreshed when the controller configuration changes.
typedef struct {
    ULONG TableVersion, FrequencyScaling;
    struct {
        NTSTATUS Status;
        ULONG HardwareState, Opps, HighestMhz;
    } Domain[MTK_CPU_PPM_DOMAINS];
} CPU_DVFS_RECORD;

typedef struct {
    PULONG Region[ARRAYSIZE(CpuResources)];
    CPU_DVFS_RECORD LastRecord;
    BOOLEAN RecordSaved;
} CPU_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CPU_DEVICE, CpuDevice)

static KSPIN_LOCK CpuPpmLock;
static CPU_PPM_PROCESSOR CpuPpmProcessors[CPU_PPM_PROCESSOR_COUNT];
static CPU_DVFS_DOMAIN CpuDvfsDomains[MTK_CPU_PPM_DOMAINS];
static BOOLEAN CpuDvfsByFrequency;
static EX_RUNDOWN_REF CpuFeedbackRundown[MTK_CPU_PPM_DOMAINS];
static PEP_KERNEL_INFORMATION CpuPpmKernelInformation;

/* Deep idle (Docs/CPU-DEEP-IDLE.md). The PEP offers WFI, cpuoff, clusteroff
 * and mcusysoff only when the always-on timer HAL extension is active in this
 * boot, deep idle is opted into and the guard allows a level. It enters the power-down states
 * through the kernel's ProcessorHalt with PSCI CPU_SUSPEND, so the HAL saves
 * context and moves the clock timer to the always-on timer. Deep states stay
 * vetoed until the guard marker for this boot is on disk. */
#ifndef CPU_IDLE_COUNTER
#define CPU_IDLE_COUNTER() (_InstructionSynchronizationBarrier(), (ULONG64)_ReadStatusReg(ARM64_CNTVCT))
#endif
#ifndef CPU_IDLE_WFI
#define CPU_IDLE_WFI() __builtin_arm_wfi()
#endif
#define CPU_IDLE_CNTFRQ ARM64_SYSREG(3, 3, 14, 0, 0)
// Declared by the WDK only for newer NTDDI targets; exported since 1607.
NTKERNELAPI NTSTATUS ExGetSystemFirmwareTable(ULONG FirmwareTableProviderSignature,
    ULONG FirmwareTableID, PVOID FirmwareTableBuffer, ULONG BufferLength, PULONG ReturnLength);

#ifndef CPU_IDLE_BARRIER
#define CPU_IDLE_BARRIER() __dsb(_ARM64_BARRIER_SY)
#endif
#ifndef CPU_IDLE_HIVE_READY
#define CPU_IDLE_HIVE_READY() T70SystemHiveOnDisk()
#endif
#define CPU_IDLE_VETO_NOT_ARMED 1u
#define CPU_IDLE_STOPPED (-1L)
#define CPU_IDLE_ARM_DELAY_SECONDS 60
#define CPU_IDLE_SNAPSHOT_SECONDS 600
#define CPU_IDLE_HALT_FLAGS (PROCESSOR_HALT_VIA_PSCI_CPU_SUSPEND | PROCESSOR_HALT_CACHE_FLUSH_OVERRIDE)
static const WCHAR CpuIdleVetoName[] = L"Deep idle not armed by the boot guard";
static volatile UCHAR *CpuIdlePage;
static volatile MTK_IDLE_SESSION *CpuIdleSession;
static BOOLEAN CpuIdleStatesReported;
static volatile LONG CpuIdleAllowed;
static ULONG CpuIdleLevel;
static ULONG64 CpuIdleCounterHz;
static ULONG CpuIdlePowerState[2][MTK_IDLE_STATES];
static ULONG64 CpuIdleBreakEven[2][MTK_IDLE_STATES];
static MTK_IDLE_GUARD CpuIdleGuard;
static KMUTEX CpuIdleGuardLock;
static UNICODE_STRING CpuIdleParameters;
static WCHAR CpuIdleParametersBuffer[512];
/* The CSRT is consumed before the first snapshot. Subsequent snapshots
 * share this buffer under CpuIdleGuardLock at PASSIVE_LEVEL. */
#pragma section("PAGEDATA", read, write)
__declspec(allocate("PAGEDATA")) static union {
    ULONG Page[MTK_IDLE_PAGE_SIZE / sizeof(ULONG)];
    UCHAR Csrt[1024];
} CpuIdleScratch;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD CpuAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE CpuPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE CpuRelease;
EVT_WDF_DEVICE_D0_ENTRY CpuD0Entry;
EVT_WDF_DEVICE_D0_EXIT CpuD0Exit;

static VOID CpuUnmap(CPU_DEVICE *Device) {
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuResources); ++Index) {
        if (Device->Region[Index]) {
            MmUnmapIoSpace(Device->Region[Index], CpuResources[Index].Length);
            Device->Region[Index] = NULL;
        }
    }
}

static BOOLEAN CpuResourceMatches(PCM_PARTIAL_RESOURCE_DESCRIPTOR Resource, ULONG Index) {
    // Only the writability bits are contractual; ACPI may add other memory flags.
    return Resource && Resource->Type == CmResourceTypeMemory &&
        (Resource->Flags & CM_RESOURCE_MEMORY_WRITEABILITY_MASK) == CpuResources[Index].Access &&
        Resource->u.Memory.Start.QuadPart == CpuResources[Index].Address &&
        Resource->u.Memory.Length == CpuResources[Index].Length;
}

static VOID CpuDvfsUpdateCapabilities(CPU_DVFS_DOMAIN *Dvfs) {
    // fxppm reads these once and wants one answer from all processors of a domain.
    if (Dvfs->Reported) return;
    Dvfs->Highest = Dvfs->Table.Performance[0];
    Dvfs->Lowest = Dvfs->Table.Performance[Dvfs->Table.Count - 1];
    Dvfs->NominalMhz = Dvfs->Table.FrequencyKhz[0] / 1000;
}

static VOID CpuInitializePpm(VOID) {
    RtlZeroMemory(CpuPpmProcessors, sizeof(CpuPpmProcessors));
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        CpuPpmProcessors[Uid].Signature = CPU_PPM_PROCESSOR_SIGNATURE;
        CpuPpmProcessors[Uid].Uid = Uid;
    }
    RtlZeroMemory(CpuDvfsDomains, sizeof(CpuDvfsDomains));
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
        CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
        // Capabilities exist before CPFM starts. A live frequency does not.
        ExInitializeRundownProtection(&CpuFeedbackRundown[Domain]);
        ExWaitForRundownProtectionRelease(&CpuFeedbackRundown[Domain]);
        (VOID)MtkCpuPpmBuild(CpuDomains[Domain].RangeKhz, ARRAYSIZE(CpuDomains[Domain].RangeKhz),
            CpuDomains[Domain].CapacityDmipsMhz, &Dvfs->Table);
        CpuDvfsUpdateCapabilities(Dvfs);
    }
    RtlZeroMemory(&CpuPpmKernelInformation, sizeof(CpuPpmKernelInformation));
}

static NTSTATUS CpuLifecycleStatus(PCSTR Stage,ULONG Detail,NTSTATUS Status) {
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,Status==STATUS_SUCCESS?DPFLTR_INFO_LEVEL:DPFLTR_ERROR_LEVEL,
               "MtkCpu: %s detail %lu status 0x%08lx\n",Stage,Detail,(ULONG)Status);
    return Status;
}

NTSTATUS CpuPrepare(WDFDEVICE Handle, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
    CPU_DEVICE *Device = CpuDevice(Handle);
    if (Device->Region[0] || WdfCmResourceListGetCount(Raw) != ARRAYSIZE(CpuResources) ||
        WdfCmResourceListGetCount(Translated) != ARRAYSIZE(CpuResources)) {
        return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("prepare resources",0,STATUS_DEVICE_CONFIGURATION_ERROR));
    }

    for (ULONG Index = 0; Index < ARRAYSIZE(CpuResources); ++Index) {
        if (!CpuResourceMatches(WdfCmResourceListGetDescriptor(Raw, Index), Index) ||
            !CpuResourceMatches(WdfCmResourceListGetDescriptor(Translated, Index), Index)) {
            return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("prepare descriptor",Index,STATUS_DEVICE_CONFIGURATION_ERROR));
        }
    }
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuResources); ++Index) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Resource = WdfCmResourceListGetDescriptor(Translated, Index);
        ULONG Protection = CpuResources[Index].Access == CM_RESOURCE_MEMORY_READ_WRITE ?
            PAGE_READWRITE : PAGE_READONLY;
        Device->Region[Index] = MmMapIoSpaceEx(Resource->u.Memory.Start, CpuResources[Index].Length,
            Protection | PAGE_NOCACHE);
        if (!Device->Region[Index]) {
            CpuUnmap(Device);
            return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("prepare MMIO, unwound",Index,STATUS_INSUFFICIENT_RESOURCES));
        }
    }
    return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("prepare complete",ARRAYSIZE(CpuResources),STATUS_SUCCESS));
}

/* KMDF serializes the power callbacks for the one CPFM controller.
 * Stop new feedback reads and drain existing ones at PASSIVE_LEVEL.
 * PERF_SET is serialized by CpuPpmLock. Never hold it while waiting. */
static VOID CpuDvfsDisconnect(VOID) {
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
        KIRQL OldIrql;
        CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
        if (Dvfs->Registers == NULL) continue;
        ExWaitForRundownProtectionRelease(&CpuFeedbackRundown[Domain]);
        KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
        Dvfs->Registers = NULL;
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    }
}

NTSTATUS CpuRelease(WDFDEVICE Handle, WDFCMRESLIST Translated) {
    UNREFERENCED_PARAMETER(Translated);
    CpuDvfsDisconnect();
    CpuUnmap(CpuDevice(Handle));
    return CpuLifecycleStatus("release",0,STATUS_SUCCESS);
}

static BOOLEAN CpuPpmUid(PCUNICODE_STRING DeviceId, PULONG Uid) {
    uint32_t ParsedUid;
    if (DeviceId == NULL || DeviceId->Buffer == NULL || Uid == NULL ||
        (DeviceId->Length % sizeof(WCHAR)) != 0)
        return FALSE;
    if (!MtkCpuPpmUidFromDeviceId((const uint16_t *)DeviceId->Buffer,
        DeviceId->Length / sizeof(WCHAR), &ParsedUid))
        return FALSE;
    *Uid = (ULONG)ParsedUid;
    return TRUE;
}

static CPU_PPM_PROCESSOR *CpuPpmProcessorFromHandle(PEPHANDLE Handle) {
    ULONG_PTR Offset = (ULONG_PTR)Handle - (ULONG_PTR)CpuPpmProcessors;
    if (Offset >= sizeof(CpuPpmProcessors) || Offset % sizeof(CPU_PPM_PROCESSOR) != 0)
        return NULL;
    CPU_PPM_PROCESSOR *Processor = &CpuPpmProcessors[Offset / sizeof(CPU_PPM_PROCESSOR)];
    return Processor->Signature == CPU_PPM_PROCESSOR_SIGNATURE && Processor->Registered ? Processor : NULL;
}

static NTSTATUS CpuOpenParameters(PHANDLE Key) {
    OBJECT_ATTRIBUTES Attributes;
    if (CpuIdleParameters.Buffer == NULL) return STATUS_DEVICE_NOT_READY;
    InitializeObjectAttributes(&Attributes, &CpuIdleParameters,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    return ZwCreateKey(Key, KEY_READ | KEY_WRITE, &Attributes, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
}

static NTSTATUS CpuWriteValue(HANDLE Key, PCWSTR Name, ULONG Type, const VOID *Data, ULONG Bytes) {
    UNICODE_STRING Value;
    RtlInitUnicodeString(&Value, Name);
    return ZwSetValueKey(Key, &Value, 0, Type, (PVOID)Data, Bytes);
}

static BOOLEAN CpuDvfsReady(ULONG State) {
    return State != MAXULONG && (State & CPU_STATE_CPUFREQ) != 0;
}

/* Linux mtk_cpufreq_hw_get accepts either encoding on read, irrespective
 * of the encoding for writes. The selected rate can differ from measured cycles.
 * The caller holds CpuPpmLock or a rundown reference on the live table. */
static ULONG CpuDvfsReadKhz(const CPU_DVFS_DOMAIN *Dvfs) {
    const MTK_CPU_PPM_DOMAIN *Table = &Dvfs->Table;
    ULONG Value = READ_REGISTER_ULONG(Dvfs->Registers + CPU_PERFORMANCE / sizeof(ULONG));
    if (Value < MTK_CPU_PPM_MAX_OPPS)
        return Value < Table->Count ? Table->FrequencyKhz[Value] : 0;
    if (Value >= Table->FrequencyKhz[Table->Count - 1U] && Value <= Table->FrequencyKhz[0]) return Value;
    return 0;
}

// Suppress duplicate requests only while the hardware still selects that rate.
static VOID CpuDvfsApplyLocked(CPU_DVFS_DOMAIN *Dvfs, BOOLEAN Restore) {
    ULONG Index = Dvfs->TargetIndex;
    ULONG Target = CpuDvfsByFrequency ? Dvfs->Table.FrequencyKhz[Index] : Index;
    if (!CpuDvfsReady(READ_REGISTER_ULONG(Dvfs->Registers + CPU_STATE / sizeof(ULONG)))) return;
    // After a power cycle the controller needs the saved policy replayed.
    if (!Restore && READ_REGISTER_ULONG(Dvfs->Registers + CPU_PERFORMANCE / sizeof(ULONG)) == Target) return;
    WRITE_REGISTER_ULONG(Dvfs->Registers + CPU_PERFORMANCE / sizeof(ULONG), Target);
}

static VOID CpuDvfsSetRequestLocked(CPU_DVFS_DOMAIN *Dvfs, ULONG Minimum, ULONG Desired, ULONG Maximum) {
    if (Dvfs->Requested && Dvfs->Minimum == Minimum && Dvfs->Desired == Desired && Dvfs->Maximum == Maximum)
        return;
    Dvfs->Minimum = Minimum;
    Dvfs->Desired = Desired;
    Dvfs->Maximum = Maximum;
    Dvfs->TargetIndex = MtkCpuPpmSelect(&Dvfs->Table, Minimum, Desired, Maximum);
    Dvfs->Requested = TRUE;
}

static VOID CpuDvfsComposeRequestLocked(ULONG Domain, CPU_DVFS_DOMAIN *Dvfs) {
    ULONG Minimum = 0, Desired = 0, Maximum = 0;
    BOOLEAN Requested = FALSE;
    ULONG First = Domain == 0 ? 0 : CpuDomains[0].Processors;
    ULONG End = First + CpuDomains[Domain].Processors;
    for (ULONG Uid = First; Uid < End; ++Uid) {
        const CPU_PPM_PROCESSOR *Member = &CpuPpmProcessors[Uid];
        if (!Member->Requested) continue;
        Requested = TRUE;
        if (Member->Minimum > Minimum) Minimum = Member->Minimum;
        if (Member->Desired > Desired) Desired = Member->Desired;
        if (Member->Maximum > Maximum) Maximum = Member->Maximum;
    }
    if (Requested) {
        CpuDvfsSetRequestLocked(Dvfs, Minimum, Desired, Maximum);
    } else {
        Dvfs->Requested = FALSE;
        Dvfs->Minimum = Dvfs->Desired = Dvfs->Maximum = 0;
    }
}

static NTSTATUS CpuDvfsEnableDomain(ULONG Domain, PULONG Registers, ULONG Mask, MTK_CPU_PPM_DOMAIN *Table) {
    uint32_t Khz[MTK_CPU_PPM_MAX_OPPS];
    ULONG Count;
    for (Count = 0; Count < MTK_CPU_PPM_MAX_OPPS; ++Count) {
        Khz[Count] = (READ_REGISTER_ULONG(Registers + CPU_LUT / sizeof(ULONG) + Count) & Mask) * 1000u;
        if (Khz[Count] == (Count ? Khz[Count - 1] : 0)) break;
    }
    if (!MtkCpuPpmBuild(Khz, Count, CpuDomains[Domain].CapacityDmipsMhz, Table)) return STATUS_DEVICE_DATA_ERROR;
    WRITE_REGISTER_ULONG(Registers + CPU_ENABLE / sizeof(ULONG), 1);
    return STATUS_SUCCESS;
}

static VOID CpuDvfsConnect(ULONG Domain, PULONG Registers, const MTK_CPU_PPM_DOMAIN *Table) {
    CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    Dvfs->Table = *Table;
    CpuDvfsUpdateCapabilities(Dvfs);
    Dvfs->Registers = Registers;
    if (Dvfs->Requested) {
        Dvfs->TargetIndex = MtkCpuPpmSelect(Table, Dvfs->Minimum, Dvfs->Desired, Dvfs->Maximum);
        CpuDvfsApplyLocked(Dvfs, TRUE);
    }
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    ExReInitializeRundownProtection(&CpuFeedbackRundown[Domain]);
}

/* Start both clusters before polling. Each ready cluster becomes available
 * immediately. After the stock timeout the CPUFREQ bit alone is sufficient. */
static VOID CpuDvfsStart(CPU_DEVICE *Device, CPU_DVFS_RECORD *Record, ULONG Mask) {
    MTK_CPU_PPM_DOMAIN Tables[MTK_CPU_PPM_DOMAINS];
    ULONG Pending = 0;
    for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
        Record->Domain[Domain].Status = CpuDvfsEnableDomain(Domain, Device->Region[Domain], Mask, &Tables[Domain]);
        if (NT_SUCCESS(Record->Domain[Domain].Status)) Pending |= 1U << Domain;
    }

    const ULONG Ready = CPU_STATE_CPUFREQ | CPU_STATE_SVS;
    LARGE_INTEGER Poll = {.QuadPart = -10000};
    ULONG64 End = KeQueryInterruptTime() + CPU_STATE_TIMEOUT_MS * 10000ULL;
    BOOLEAN Expired = FALSE;
    while (Pending != 0) {
        for (ULONG Domain = 0; Domain < MTK_CPU_PPM_DOMAINS; ++Domain) {
            ULONG Bit = 1U << Domain;
            if (!(Pending & Bit)) continue;
            PULONG Registers = Device->Region[Domain];
            ULONG State = READ_REGISTER_ULONG(Registers + CPU_STATE / sizeof(ULONG));
            if (!Expired && (State & Ready) != Ready) continue;
            Pending &= ~Bit;
            Record->Domain[Domain].HardwareState = State;
            if (!CpuDvfsReady(State)) {
                Record->Domain[Domain].Status = STATUS_DEVICE_NOT_READY;
                continue;
            }
            CpuDvfsConnect(Domain, Registers, &Tables[Domain]);
            Record->Domain[Domain].Opps = Tables[Domain].Count;
            Record->Domain[Domain].HighestMhz = Tables[Domain].FrequencyKhz[0] / 1000;
        }
        if (Pending != 0) {
            T70DelayThread(KernelMode, FALSE, &Poll);
            Expired = KeQueryInterruptTime() >= End;
        }
    }
}

NTSTATUS CpuD0Entry(WDFDEVICE Handle, WDF_POWER_DEVICE_STATE PreviousState) {
    T70_TRACE_POWER(PreviousState);
    CpuDvfsDisconnect();
    CPU_DEVICE *Device = CpuDevice(Handle);
    CPU_DVFS_RECORD Record = {0};
    HANDLE Key;
    // The stock probe reads both words once (lines 642 and 669).
    Record.TableVersion = READ_REGISTER_ULONG(Device->Region[CPU_VERSION_RESOURCE]);
    Record.FrequencyScaling = READ_REGISTER_ULONG(Device->Region[CPU_MODE_RESOURCE]);
    CpuDvfsByFrequency = Record.FrequencyScaling != 0;
    CpuDvfsStart(Device, &Record, Record.TableVersion == 2 ? CPU_LUT_MHZ_V2 : CPU_LUT_MHZ);
    if ((!Device->RecordSaved || !RtlEqualMemory(&Device->LastRecord, &Record, sizeof(Record))) &&
        NT_SUCCESS(CpuOpenParameters(&Key))) {
        if (NT_SUCCESS(CpuWriteValue(Key, L"DvfsRecord", REG_BINARY, &Record, sizeof(Record)))) {
            Device->LastRecord = Record;
            Device->RecordSaved = TRUE;
        }
        ZwClose(Key);
    }
    return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("D0 entry",(ULONG)PreviousState,STATUS_SUCCESS));
}

NTSTATUS CpuD0Exit(WDFDEVICE Handle, WDF_POWER_DEVICE_STATE TargetState) {
    UNREFERENCED_PARAMETER(Handle);
    T70_TRACE_POWER(TargetState);
    CpuDvfsDisconnect();
    return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("D0 exit",(ULONG)TargetState,STATUS_SUCCESS));
}

static BOOLEAN CpuDpmNotify(ULONG Notification, PVOID Data) {
    ULONG Uid;
    KIRQL OldIrql;
    if (Data == NULL) return FALSE;
    switch (Notification) {
    case PEP_DPM_PREPARE_DEVICE: {
        PPEP_PREPARE_DEVICE Prepare = (PPEP_PREPARE_DEVICE)Data;
        Prepare->DeviceAccepted = CpuPpmUid(Prepare->DeviceId, &Uid);
        return TRUE;
    }
    case PEP_DPM_ABANDON_DEVICE: {
        PPEP_ABANDON_DEVICE Abandon = (PPEP_ABANDON_DEVICE)Data;
        Abandon->DeviceAccepted = CpuPpmUid(Abandon->DeviceId, &Uid);
        return TRUE;
    }
    case PEP_DPM_REGISTER_DEVICE: {
        PPEP_REGISTER_DEVICE Register = (PPEP_REGISTER_DEVICE)Data;
        Register->DeviceHandle = NULL;
        Register->DeviceAccepted = PepDeviceNotAccepted;
        if (!CpuPpmUid(Register->DeviceId, &Uid)) return TRUE;
        KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
        CPU_PPM_PROCESSOR *Processor = &CpuPpmProcessors[Uid];
        if (Processor->Signature == CPU_PPM_PROCESSOR_SIGNATURE &&
            (!Processor->Registered || Processor->KernelHandle == Register->KernelHandle)) {
            Processor->Uid = Uid;
            Processor->KernelHandle = Register->KernelHandle;
            Processor->Registered = TRUE;
            Register->DeviceHandle = (PEPHANDLE)Processor;
            Register->DeviceAccepted = PepDeviceAccepted;
        }
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        return TRUE;
    }
    case PEP_DPM_UNREGISTER_DEVICE: {
        PPEP_UNREGISTER_DEVICE Unregister = (PPEP_UNREGISTER_DEVICE)Data;
        KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
        CPU_PPM_PROCESSOR *Processor = CpuPpmProcessorFromHandle(Unregister->DeviceHandle);
        if (Processor != NULL) {
            Processor->Registered = FALSE;
            Processor->KernelHandle = NULL;
            if (Processor->Requested) {
                ULONG Domain = MTK_CPU_PPM_DOMAIN_OF(Processor->Uid);
                CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
                Processor->Requested = FALSE;
                if (!Dvfs->DomainCoordinated) {
                    CpuDvfsComposeRequestLocked(Domain, Dvfs);
                    if (Dvfs->Requested && Dvfs->Registers != NULL) CpuDvfsApplyLocked(Dvfs, FALSE);
                }
            }
        }
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        return Processor != NULL;
    }
    case PEP_DPM_DEVICE_STARTED:
        return CpuPpmProcessorFromHandle(((PPEP_DEVICE_STARTED)Data)->DeviceHandle) != NULL;
    case PEP_DPM_DEVICE_POWER_STATE:
        return CpuPpmProcessorFromHandle(((PPEP_DEVICE_POWER_STATE)Data)->DeviceHandle) != NULL;
    case PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE: {
        /* Microsoft: "The PEP must handle this notification." A component left
         * uncompleted waits for PepWorkCompleteIdleState forever. This PEP
         * owns no clock or rail behind a processor component, so every F-state
         * change of an accepted processor completes synchronously. */
        PPEP_NOTIFY_COMPONENT_IDLE_STATE Idle = (PPEP_NOTIFY_COMPONENT_IDLE_STATE)Data;
        KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
        CPU_PPM_PROCESSOR *Processor = CpuPpmProcessorFromHandle(Idle->DeviceHandle);
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        if (Processor == NULL) return FALSE;
        Idle->Completed = TRUE;
        return TRUE;
    }
    default:
        return FALSE;
    }
}

/* Idle, halt, wake, residency and feedback notifications may arrive with
 * interrupts disabled (Microsoft PPM notification reference), so they never
 * take CpuPpmLock. Without deep idle this PEP reports no idle states and
 * refuses each transition with the documented error/veto/wake answers.
 * Returns TRUE if consumed. */
#define CPU_PPM_IDLE_VETO 1u

/* HIGH_LEVEL, interrupts disabled, on the processor that idles. Each
 * processor writes only its own record slot. */
static BOOLEAN CpuIdleCanEnter(ULONG State) {
    return State == MTK_IDLE_STATE_WFI ||
        (State < MTK_IDLE_STATES && (LONG)State <= ReadNoFence(&CpuIdleAllowed) &&
         CpuPpmKernelInformation.ProcessorHalt != NULL);
}

static VOID CpuIdleExecute(PEPHANDLE Handle, PPEP_PPM_IDLE_EXECUTE Execute) {
    CPU_PPM_PROCESSOR *Processor = CpuPpmProcessorFromHandle(Handle);
    ULONG State = Execute->ProcessorState, Run, Cluster;
    volatile MTK_IDLE_CPU_RECORD *Cpu;
    NTSTATUS Status;
    if (Processor == NULL || State >= MTK_IDLE_STATES || CpuIdleSession == NULL) {
        Execute->Status = STATUS_INVALID_PARAMETER;
        return;
    }
    Cluster = MTK_CPU_PPM_DOMAIN_OF(Processor->Uid);
    Cpu = &CpuIdleSession->Cpu[Processor->Uid];
    /* A state the guard does not allow (yet) still idles, as WFI. */
    Run = CpuIdleCanEnter(State) ? State : MTK_IDLE_STATE_WFI;
    MtkIdleEnter(Cpu, Run, CPU_IDLE_COUNTER());
    CPU_IDLE_BARRIER();
    if (Run == 0U) {
        CPU_IDLE_WFI();
        Status = STATUS_SUCCESS;
    } else {
        /* Context is the PSCI power_state; the HAL decodes the power-down
         * bit, saves context, switches the clock timer to the always-on
         * timer and calls CPU_SUSPEND with its restart entry. */
        Status = CpuPpmKernelInformation.ProcessorHalt(CPU_IDLE_HALT_FLAGS,
            (PVOID)&CpuIdlePowerState[Cluster][Run], NULL);
    }
    MtkIdleExit(Cpu, Run, CPU_IDLE_COUNTER(), Status, CpuIdleBreakEven[Cluster][Run]);
    CPU_IDLE_BARRIER();
    Execute->Status = Run == State ? Status : STATUS_UNSUCCESSFUL;
}

static BOOLEAN CpuPpmNotifyAnyIrql(PEPHANDLE Handle, ULONG Notification, PVOID Data, BOOLEAN *Accepted) {
    switch (Notification) {
    case PEP_NOTIFY_PPM_IDLE_EXECUTE:
        if (CpuIdleStatesReported) CpuIdleExecute(Handle, (PPEP_PPM_IDLE_EXECUTE)Data);
        // V1 and V2 both start with Status; an error status means "not entered".
        else ((PPEP_PPM_IDLE_EXECUTE)Data)->Status = STATUS_NOT_SUPPORTED;
        *Accepted = TRUE;
        return TRUE;
    case PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE: {
        PPEP_PPM_IDLE_EXECUTE Execute = (PPEP_PPM_IDLE_EXECUTE)Data;
        Execute->Status = CpuIdleStatesReported && CpuIdleCanEnter(Execute->ProcessorState) ?
            STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
        *Accepted = TRUE;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_TEST_IDLE_STATE: {
        PPEP_PPM_TEST_IDLE_STATE Test = (PPEP_PPM_TEST_IDLE_STATE)Data;
        Test->VetoReason = !CpuIdleStatesReported ? CPU_PPM_IDLE_VETO :
            CpuIdleCanEnter(Test->ProcessorState) ? 0U : CPU_IDLE_VETO_NOT_ARMED;
        *Accepted = TRUE;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_QUERY_VETO_REASONS:
        if (!CpuIdleStatesReported) return FALSE;
        ((PPEP_PPM_QUERY_VETO_REASONS)Data)->VetoReasonCount = 1;
        *Accepted = TRUE;
        return TRUE;
    case PEP_NOTIFY_PPM_QUERY_VETO_REASON: {
        PPEP_PPM_QUERY_VETO_REASON Reason = (PPEP_PPM_QUERY_VETO_REASON)Data;
        if (!CpuIdleStatesReported || Reason->VetoReason != CPU_IDLE_VETO_NOT_ARMED) return FALSE;
        if (Reason->Name != NULL && Reason->NameSize >= sizeof(CpuIdleVetoName))
            RtlCopyMemory(Reason->Name, CpuIdleVetoName, sizeof(CpuIdleVetoName));
        Reason->NameSize = (USHORT)sizeof(CpuIdleVetoName);
        *Accepted = TRUE;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_IS_PROCESSOR_HALTED:
        ((PPEP_PPM_IS_PROCESSOR_HALTED)Data)->Halted = FALSE;
        *Accepted = TRUE;
        return TRUE;
    case PEP_NOTIFY_PPM_INITIATE_WAKE:
        ((PPEP_PPM_INITIATE_WAKE)Data)->NeedInterruptForCompletion = TRUE;
        *Accepted = TRUE;
        return TRUE;
    case PEP_NOTIFY_PPM_IDLE_COMPLETE:
        *Accepted = TRUE;
        return TRUE;
    case PEP_NOTIFY_PPM_QUERY_PLATFORM_STATE_RESIDENCIES:
        *Accepted = FALSE;
        return TRUE;
    case PEP_NOTIFY_PPM_FEEDBACK_READ: {
        PPEP_PPM_FEEDBACK_READ Read = (PPEP_PPM_FEEDBACK_READ)Data;
        CPU_PPM_PROCESSOR *Processor;
        ULONG Domain;
        *Accepted = FALSE;
        /* PoFx can call at DISPATCH_LEVEL. Rundown and the two MMIO reads
           are the complete lock-free path; no PPM lock, wait, or stale cache. */
        if (KeGetCurrentIrql() > DISPATCH_LEVEL || Read->CounterIndex != 0) return TRUE;
        Processor = CpuPpmProcessorFromHandle(Handle);
        if (Processor == NULL) return TRUE;
        Domain = MTK_CPU_PPM_DOMAIN_OF(Processor->Uid);
        if (!ExAcquireRundownProtection(&CpuFeedbackRundown[Domain])) return TRUE;
        const CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
        if (CpuDvfsReady(READ_REGISTER_ULONG(Dvfs->Registers + CPU_STATE / sizeof(ULONG)))) {
            ULONG Khz = CpuDvfsReadKhz(Dvfs);
            if (Khz != 0) {
                Read->InstantaneousValue = Khz / 1000U;
                *Accepted = TRUE;
            }
        }
        ExReleaseRundownProtection(&CpuFeedbackRundown[Domain]);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

static BOOLEAN CpuPpmNotify(PEPHANDLE Handle, ULONG Notification, PVOID Data) {
    KIRQL OldIrql;
    BOOLEAN Accepted = FALSE;
    if (Data == NULL) return FALSE;
    if (CpuPpmNotifyAnyIrql(Handle, Notification, Data, &Accepted)) return Accepted;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    CPU_PPM_PROCESSOR *Processor = CpuPpmProcessorFromHandle(Handle);
    if (Processor == NULL) goto Done;
    ULONG Domain = MTK_CPU_PPM_DOMAIN_OF(Processor->Uid);
    CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
    switch (Notification) {
    case PEP_NOTIFY_PPM_ENTER_SYSTEM_STATE:
    case PEP_NOTIFY_PPM_RESUME_FROM_SYSTEM_STATE:
        Accepted = TRUE; // CPFM leaves and enters D0 around it.
        break;
    case PEP_NOTIFY_PPM_QUERY_CAPABILITIES: {
        PPEP_PPM_QUERY_CAPABILITIES Capabilities = (PPEP_PPM_QUERY_CAPABILITIES)Data;
        // Without a feedback counter fxppm drops the performance states.
        Capabilities->FeedbackCounterCount = 1;
        Capabilities->IdleStateCount = CpuIdleStatesReported ? CpuIdleLevel + 1U : 0;
        Capabilities->PerformanceStatesSupported = TRUE;
        Capabilities->ParkingSupported = FALSE;
        Capabilities->DiscretePerformanceStateCount = 0;
        Capabilities->Reserved = 0;
        Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_LPI_SUPPORTED:
        /* The PEP's states replace the firmware _LPI (WFI only) this boot. */
        if (!CpuIdleStatesReported) break;
        ((PPEP_PPM_LPI_SUPPORTED)Data)->OverrideLpiStates = TRUE;
        Accepted = TRUE;
        break;
    case PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2: {
        PPEP_PPM_QUERY_IDLE_STATES_V2 Query = (PPEP_PPM_QUERY_IDLE_STATES_V2)Data;
        ULONG Count = CpuIdleLevel + 1U;
        if (!CpuIdleStatesReported || Query->Count < Count) break;
        for (ULONG State = 0; State < Count; ++State) {
            const MTK_IDLE_STATE_DESC *Desc = MtkIdleStateDesc(Processor->Uid, State);
            PEP_PROCESSOR_IDLE_STATE_V2 *Out = &Query->IdleStates[State];
            Out->Ulong = 0;
            Out->Interruptible = 1;
            /* Same kernel flags fxppm derives from an Arm _LPI state:
             * retention keeps coherency and context, power-down loses both. */
            Out->CacheCoherent = State == MTK_IDLE_STATE_WFI;
            Out->ThreadContextRetained = State == MTK_IDLE_STATE_WFI;
            Out->WakesSpuriously = 1;
            Out->Latency = Desc->LatencyUs * 10U;           // 100 ns units
            Out->BreakEvenDuration = Desc->BreakEvenUs * 10U;
        }
        Query->Count = Count;
        Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_QUERY_FEEDBACK_COUNTERS: {
        // The clock speed in MHz, like the stock mtk_cpufreq_hw_get.
        PPEP_PPM_QUERY_FEEDBACK_COUNTERS Query = (PPEP_PPM_QUERY_FEEDBACK_COUNTERS)Data;
        if (Query->Count != 1) break;
        RtlZeroMemory(&Query->Counters[0], sizeof(Query->Counters[0]));
        Query->Counters[0].Type = PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        Query->Counters[0].Counter = PROCESSOR_FEEDBACK_COUNTER_FREQUENCY;
        Query->Counters[0].NominalRate = Dvfs->NominalMhz;
        Dvfs->Reported = Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES: {
        // The stock table names neither a boost nor a nonlinear threshold.
        PPEP_PPM_QUERY_PERF_CAPABILITIES Capabilities = (PPEP_PPM_QUERY_PERF_CAPABILITIES)Data;
        Capabilities->HighestPerformance = Capabilities->NominalPerformance = Dvfs->Highest;
        Capabilities->LowestNonlinearPerformance = Capabilities->LowestPerformance = Dvfs->Lowest;
        Capabilities->DomainId = Domain;
        Capabilities->DomainMembers = CpuDomains[Domain].Processors;
        Dvfs->Reported = Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO: {
        // One CSRAM selector per cluster, writable from any CPU: SW_ANY, non-affinitized.
        PPEP_PPM_QUERY_DOMAIN_INFO Info = (PPEP_PPM_QUERY_DOMAIN_INFO)Data;
        if (Info->DomainId != Domain) break;
        Info->CoordinationType = PROCESSOR_DOMAIN_COORDIANTION_SW_ANY;
        Info->IdleProcessorsDiscounted = FALSE;
        Info->SchedulerDirectedTransitionsSupported = FALSE;
        Info->AffinitizePerfSet = FALSE;
        Info->WorstCaseTransitionLatency = 0;
        Info->WorstCaseTransitionOverhead = 0;
        Dvfs->DomainCoordinated = TRUE;
        Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_PERF_CONSTRAINTS: {
        // No limit. The level must lie in [lowest, nominal] (MSDN, Platform
        // Performance Thresholds); fxppm drops the performance states otherwise.
        PPEP_PPM_PERF_CONSTRAINTS Constraints = (PPEP_PPM_PERF_CONSTRAINTS)Data;
        Constraints->GuaranteedPerformanceLimit = Dvfs->Highest;
        Constraints->LimitReasons = 0;
        Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_PERF_SET: {
        // DISPATCH_LEVEL. CpuDvfsStart applies a request that comes before D0.
        PPEP_PPM_PERF_SET Set = (PPEP_PPM_PERF_SET)Data;
        BOOLEAN Changed = !Processor->Requested || Processor->Minimum != Set->MinimumPerformance ||
            Processor->Desired != Set->DesiredPerformance || Processor->Maximum != Set->MaximumPerformance;
        if (Changed) {
            Processor->Minimum = Set->MinimumPerformance;
            Processor->Desired = Set->DesiredPerformance;
            Processor->Maximum = Set->MaximumPerformance;
            Processor->Requested = TRUE;
        }
        Dvfs->Requests++;
        if (Dvfs->DomainCoordinated) {
            // SW_ANY: Windows already aggregated the requests from this domain.
            CpuDvfsSetRequestLocked(Dvfs, Set->MinimumPerformance, Set->DesiredPerformance, Set->MaximumPerformance);
        } else if (Changed) {
            CpuDvfsComposeRequestLocked(Domain, Dvfs);
        }
        if (Dvfs->Registers != NULL) CpuDvfsApplyLocked(Dvfs, FALSE);
        Accepted = TRUE;
        break;
    }
    default:
        break;
    }
Done:
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    return Accepted;
}

/* On-demand read only. The interface belongs to the CPFM PnP device,
 * whose INF restricts access to SYSTEM and administrators. No user-supplied
 * index, address or power setting is accepted. Sampling adds no timer. */
static const GUID CpuSampleInterface =
    {0xda65500a,0x83a6,0x40ef,{0x8d,0x97,0x85,0x72,0x14,0x63,0x70,0x99}};
#define CPU_READ_SAMPLE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8A0, METHOD_BUFFERED, FILE_READ_DATA)
typedef struct {
    ULONG Version, Present;
    struct {
        ULONG Requests, Minimum, Desired, Maximum;
        ULONG TargetKhz, SelectedKhz, Highest, Lowest;
    } Domain[MTK_CPU_PPM_DOMAINS];
    struct {
        ULONG Minimum, Desired, Maximum;    // last PERF_SET, zero when none
    } Member[CPU_PPM_PROCESSOR_COUNT];
} CPU_SAMPLE;
C_ASSERT(sizeof(CPU_SAMPLE) == 168);
C_ASSERT(CPU_READ_SAMPLE == 0x226280);

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL CpuSampleRequest;
static VOID CpuSampleRequest(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputBytes,
                             size_t InputBytes, ULONG Code) {
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBytes);
    CPU_SAMPLE *Out = NULL;
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    if (Code == CPU_READ_SAMPLE && !InputBytes)
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*Out), (PVOID *)&Out, NULL);
    if (!NT_SUCCESS(Status)) {
        WdfRequestCompleteWithInformation(Request, Status, 0);
        return;
    }
    RtlZeroMemory(Out, sizeof(*Out));
    Out->Version = 2;
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        const CPU_PPM_PROCESSOR *P = &CpuPpmProcessors[Uid];
        if (!P->Requested) continue;
        Out->Member[Uid].Minimum = P->Minimum;
        Out->Member[Uid].Desired = P->Desired;
        Out->Member[Uid].Maximum = P->Maximum;
    }
    for (ULONG I = 0; I < MTK_CPU_PPM_DOMAINS; ++I) {
        const CPU_DVFS_DOMAIN *D = &CpuDvfsDomains[I];
        Out->Domain[I].Requests = D->Requests;
        Out->Domain[I].Minimum = D->Minimum;
        Out->Domain[I].Desired = D->Desired;
        Out->Domain[I].Maximum = D->Maximum;
        Out->Domain[I].Highest = D->Highest;
        Out->Domain[I].Lowest = D->Lowest;
        if (!D->Registers || !CpuDvfsReady(READ_REGISTER_ULONG(D->Registers + CPU_STATE / sizeof(ULONG))))
            continue;
        Out->Present |= 1U << I;
        if (D->Requested) Out->Domain[I].TargetKhz = D->Table.FrequencyKhz[D->TargetIndex];
        Out->Domain[I].SelectedKhz = CpuDvfsReadKhz(D);
    }
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*Out));
}

NTSTATUS CpuAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS Power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Power);
    Power.EvtDevicePrepareHardware = CpuPrepare;
    Power.EvtDeviceReleaseHardware = CpuRelease;
    Power.EvtDeviceD0Entry = CpuD0Entry;
    Power.EvtDeviceD0Exit = CpuD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Power);

    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, CPU_DEVICE);
    WDFDEVICE Device;
    NTSTATUS Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) return Status;
    WDF_IO_QUEUE_CONFIG Queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchSequential);
    Queue.PowerManaged = WdfTrue;
    Queue.EvtIoDeviceControl = CpuSampleRequest;
    Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (NT_SUCCESS(Status))
        Status = WdfDeviceCreateDeviceInterface(Device, &CpuSampleInterface, NULL);
    // Failure to expose diagnostics must not take processor power management down.
    if (!NT_SUCCESS(Status)) (VOID)CpuLifecycleStatus("sample interface", 0, Status);
    return STATUS_SUCCESS;
}

/* PoFx has no PEP-unregister API, so once the PEP is registered this image
 * must stay loaded for the life of the system. Clearing DriverUnload is not
 * enough: the KMDF stub installs its own unload routine after DriverEntry,
 * and the I/O manager unloads a PnP driver as soon as its last device object
 * is gone (a failed start, a disabled device or a driver update). PoFx then
 * calls into the unloaded image: PAGE_FAULT_IN_NONPAGED_AREA in MtkCpu.sys on
 * every boot. An unnamed, never-deleted control device keeps a device object
 * for the life of the system, which is KMDF's way to stay resident. */
static const WCHAR CpuResidentSddlText[] = L"D:P";
static const UNICODE_STRING CpuResidentSddl = {
    sizeof(CpuResidentSddlText) - sizeof(WCHAR), sizeof(CpuResidentSddlText), (PWCH)CpuResidentSddlText};
EVT_WDF_DEVICE_SHUTDOWN_NOTIFICATION CpuIdleShutdown;
static NTSTATUS CpuKeepResident(WDFDRIVER Driver) {
    PWDFDEVICE_INIT Init = WdfControlDeviceInitAllocate(Driver, &CpuResidentSddl);
    if (Init == NULL) return CpuLifecycleStatus("allocate resident control",0,STATUS_INSUFFICIENT_RESOURCES);
    WdfControlDeviceInitSetShutdownNotification(Init, CpuIdleShutdown, WdfDeviceShutdown);
    WDFDEVICE Control;
    NTSTATUS Status = WdfDeviceCreate(&Init, WDF_NO_OBJECT_ATTRIBUTES, &Control);
    if (!NT_SUCCESS(Status)) {
        if (Init != NULL) WdfDeviceInitFree(Init);
        return CpuLifecycleStatus("create resident control",0,Status);
    }
    WdfControlFinishInitializing(Control);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------ boot guard */

static const PCWSTR CpuIdleGuardNames[] = {
    L"DeepIdlePolicy", L"DeepIdleCap", L"DeepIdleConfirmed", L"DeepIdleRunning",
    L"DeepIdleStrikes", L"DeepIdleFallbacks", L"DeepIdleLastFailure", L"DeepIdleBoots"};
C_ASSERT(sizeof(MTK_IDLE_GUARD) == ARRAYSIZE(CpuIdleGuardNames) * sizeof(ULONG));

static ULONG CpuIdleReadDword(HANDLE Key, PCWSTR Name, ULONG Default) {
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING Value;
    ULONG Length;
    RtlInitUnicodeString(&Value, Name);
    if (NT_SUCCESS(ZwQueryValueKey(Key, &Value, KeyValuePartialInformation, Info, sizeof(Buffer), &Length)) &&
        Info->Type == REG_DWORD && Info->DataLength == sizeof(ULONG))
        return *(ULONG UNALIGNED *)Info->Data;
    return Default;
}

static VOID CpuIdleReadGuard(HANDLE Key) {
    ULONG *Fields = (ULONG *)&CpuIdleGuard;
    MtkIdleGuardDefaults(&CpuIdleGuard);
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuIdleGuardNames); ++Index)
        Fields[Index] = CpuIdleReadDword(Key, CpuIdleGuardNames[Index], Fields[Index]);
}

static VOID CpuIdleWriteGuard(HANDLE Key) {
    const ULONG *Fields = (const ULONG *)&CpuIdleGuard;
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuIdleGuardNames); ++Index)
        CpuWriteValue(Key, CpuIdleGuardNames[Index], REG_DWORD, &Fields[Index], sizeof(ULONG));
}

/* The page is uncached device-visible RAM: copy it word by word. */
static VOID CpuIdleWritePage(HANDLE Key, PCWSTR Name) {
    if (CpuIdlePage == NULL) return;
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuIdleScratch.Page); ++Index)
        CpuIdleScratch.Page[Index] = ((volatile ULONG *)CpuIdlePage)[Index];
    CpuWriteValue(Key, Name, REG_BINARY, CpuIdleScratch.Page, sizeof(CpuIdleScratch.Page));
}

static VOID CpuIdleSleep(LONG Seconds) {
    LARGE_INTEGER Delay;
    Delay.QuadPart = -10000000LL * Seconds;
    KeDelayExecutionThread(KernelMode, FALSE, &Delay);
}

/* Called under CpuIdleGuardLock at PASSIVE_LEVEL. Shutdown closes the
 * gate before waiting on the mutex, including while this thread is flushing. */
static BOOLEAN CpuIdleArmLocked(HANDLE Key) {
    if (CpuIdleLevel == 0 || CpuPpmKernelInformation.ProcessorHalt == NULL ||
        ReadNoFence(&CpuIdleAllowed) != 0)
        return FALSE;

    CpuIdleGuard.Running = CpuIdleLevel;
    if (NT_SUCCESS(CpuWriteValue(Key, L"DeepIdleRunning", REG_DWORD,
        &CpuIdleGuard.Running, sizeof(CpuIdleGuard.Running))) && NT_SUCCESS(ZwFlushKey(Key))) {
        CpuIdleSession->ArmedCounter = CPU_IDLE_COUNTER();
        CpuIdleSession->Armed = 1;
        if (InterlockedCompareExchange(&CpuIdleAllowed, (LONG)CpuIdleLevel, 0) == 0)
            return TRUE;
        CpuIdleSession->Armed = 0;
        CpuIdleSession->ArmedCounter = 0;
    }

    CpuIdleGuard.Running = 0;
    CpuIdleWriteGuard(Key);
    return FALSE;
}

static VOID CpuIdleArmThread(PVOID Context) {
    HANDLE Key;
    BOOLEAN Armed = FALSE;
    UNREFERENCED_PARAMETER(Context);
    CpuIdleSleep(CPU_IDLE_ARM_DELAY_SECONDS);
    while (ReadNoFence(&CpuIdleAllowed) != CPU_IDLE_STOPPED && !CPU_IDLE_HIVE_READY()) CpuIdleSleep(10);
    KeWaitForSingleObject(&CpuIdleGuardLock, Executive, KernelMode, FALSE, NULL);
    if (ReadNoFence(&CpuIdleAllowed) != CPU_IDLE_STOPPED && NT_SUCCESS(CpuOpenParameters(&Key))) {
        Armed = CpuIdleArmLocked(Key);
        ZwClose(Key);
    }
    if (!Armed) CpuIdleSession->GuardFlags |= MTK_IDLE_GUARD_ARM_FAILED;
    KeReleaseMutex(&CpuIdleGuardLock, FALSE);
    while (Armed && ReadNoFence(&CpuIdleAllowed) != CPU_IDLE_STOPPED) {
        CpuIdleSleep(CPU_IDLE_SNAPSHOT_SECONDS);
        KeWaitForSingleObject(&CpuIdleGuardLock, Executive, KernelMode, FALSE, NULL);
        if (ReadNoFence(&CpuIdleAllowed) != CPU_IDLE_STOPPED && NT_SUCCESS(CpuOpenParameters(&Key))) {
            CpuIdleWritePage(Key, L"DeepIdleSession");
            ZwClose(Key);
        }
        KeReleaseMutex(&CpuIdleGuardLock, FALSE);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* Clean shutdown or restart: back to WFI, then record a clean end. */
VOID CpuIdleShutdown(WDFDEVICE Device) {
    HANDLE Key;
    UNREFERENCED_PARAMETER(Device);
    if (CpuIdleSession == NULL) return;
    InterlockedExchange(&CpuIdleAllowed, CPU_IDLE_STOPPED);
    KeWaitForSingleObject(&CpuIdleGuardLock, Executive, KernelMode, FALSE, NULL);
    CpuIdleSession->GuardFlags |= MTK_IDLE_GUARD_SHUTDOWN;
    MtkIdleGuardClean(&CpuIdleGuard, CpuIdleLevel, MtkIdleResumes(CpuIdleSession, CpuIdleLevel));
    if (NT_SUCCESS(CpuOpenParameters(&Key))) {
        CpuIdleWriteGuard(Key);
        CpuIdleWritePage(Key, L"DeepIdleSession");
        /* Windows persists registry changes during normal shutdown. */
        ZwClose(Key);
    }
    KeReleaseMutex(&CpuIdleGuardLock, FALSE);
}

/* Status kept in the registry as DeepIdleRecordStatus: why a boot offered
 * no deep states when the record page could not be found or mapped. */
static NTSTATUS CpuIdleMapRecord(volatile UCHAR **Page) {
    ULONG Length = 0;
    UINT64 Address = 0;
    PHYSICAL_ADDRESS Physical;
    const ULONG Acpi = 'ACPI', Table = 'TRSC';   // "CSRT" as a little-endian DWORD
    NTSTATUS Status = ExGetSystemFirmwareTable(Acpi, Table, CpuIdleScratch.Csrt, sizeof(CpuIdleScratch.Csrt), &Length);
    *Page = NULL;
    if (!NT_SUCCESS(Status)) return Status;
    if (Length > sizeof(CpuIdleScratch.Csrt) || !MtkIdleFindRecordPage(CpuIdleScratch.Csrt, Length, &Address))
        return STATUS_NOT_FOUND;
    Physical.QuadPart = (LONGLONG)Address;
    *Page = (volatile UCHAR *)MmMapIoSpaceEx(Physical, MTK_IDLE_PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    return *Page != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* Older packages populated DeepIdlePolicy automatically. An explicit opt-in
 * and an initialized always-on timer are required before using CPU_SUSPEND. */
static ULONG CpuIdleBootLevel(MTK_IDLE_GUARD *Guard, uint32_t *Flags, BOOLEAN TimerActive, BOOLEAN OptedIn) {
    ULONG Level = MtkIdleGuardBoot(Guard, Flags);
    if (!TimerActive) *Flags |= MTK_IDLE_GUARD_NO_TIMER;
    return TimerActive && OptedIn ? Level : MTK_IDLE_STATE_WFI;
}

/* PASSIVE_LEVEL, before the PEP registers: decides what this boot offers. */
static VOID CpuIdleInitialize(PCUNICODE_STRING Path) {
    static const WCHAR Suffix[] = L"\\Parameters";
    HANDLE Key;
    uint32_t Flags = 0, Level;
    ULONG Bytes;
    NTSTATUS RecordStatus;
    BOOLEAN TimerActive;
    KeInitializeMutex(&CpuIdleGuardLock, 0);
    CpuIdleCounterHz = (ULONG64)_ReadStatusReg(CPU_IDLE_CNTFRQ) & 0xFFFFFFFFULL;
    for (ULONG Cpu = 0; Cpu < 2; ++Cpu)
        for (ULONG State = 0; State < MTK_IDLE_STATES; ++State) {
            const MTK_IDLE_STATE_DESC *Desc = MtkIdleStateDesc(Cpu * 6U, State);
            CpuIdlePowerState[Cpu][State] = Desc->PowerState;
            CpuIdleBreakEven[Cpu][State] = (ULONG64)Desc->BreakEvenUs * CpuIdleCounterHz / 1000000ULL;
        }
    Bytes = Path->Length + sizeof(Suffix);
    if (Bytes > sizeof(CpuIdleParametersBuffer)) return;
    CpuIdleParameters.Buffer = CpuIdleParametersBuffer;
    CpuIdleParameters.Length = 0;
    CpuIdleParameters.MaximumLength = (USHORT)sizeof(CpuIdleParametersBuffer);
    RtlCopyUnicodeString(&CpuIdleParameters, Path);
    (VOID)RtlAppendUnicodeToString(&CpuIdleParameters, Suffix);
    if (!NT_SUCCESS(CpuOpenParameters(&Key))) return;

    RecordStatus = CpuIdleMapRecord(&CpuIdlePage);
    TimerActive = CpuIdlePage != NULL && CpuIdleCounterHz != 0 && MtkIdleTimerActive(CpuIdlePage);
    if (CpuIdlePage != NULL && MtkIdlePreviousSession(CpuIdlePage)) {
        // Whatever the last boot left, including CPUs inside a state at a hang.
        Flags |= MTK_IDLE_GUARD_PREVIOUS;
        CpuIdleWritePage(Key, L"DeepIdlePrevious");
    }
    CpuIdleReadGuard(Key);
    BOOLEAN OptedIn = CpuIdleReadDword(Key, L"DeepIdleOptIn", 0) == 1;
    Level = CpuIdleBootLevel(&CpuIdleGuard, &Flags, TimerActive, OptedIn);
    CpuIdleWriteGuard(Key);
    CpuWriteValue(Key, L"DeepIdleBootFlags", REG_DWORD, &Flags, sizeof(Flags));
    CpuWriteValue(Key, L"DeepIdleBootLevel", REG_DWORD, &Level, sizeof(Level));
    CpuWriteValue(Key, L"DeepIdleRecordStatus", REG_DWORD, &RecordStatus, sizeof(RecordStatus));
    ZwClose(Key);
    if (CpuIdlePage == NULL) return;
    CpuIdleSession = (volatile MTK_IDLE_SESSION *)(CpuIdlePage + MTK_IDLE_SESSION_OFFSET);
    MtkIdleSessionStart(CpuIdleSession,
        ((volatile MTK_IDLE_BOOT_HEADER *)(CpuIdlePage + MTK_IDLE_BOOT_OFFSET))->Sequence,
        Level, Flags, CpuIdleCounterHz);
    CpuIdleLevel = Level;
    CpuIdleStatesReported = Level != 0;
}

static VOID CpuIdleStartArming(VOID) {
    HANDLE Thread;
    if (!CpuIdleStatesReported) return;
    if (NT_SUCCESS(PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, NULL, NULL, NULL,
        CpuIdleArmThread, NULL)))
        ZwClose(Thread);
    else
        CpuIdleSession->GuardFlags |= MTK_IDLE_GUARD_ARM_FAILED;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Path) {
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, CpuAdd);
    KeInitializeSpinLock(&CpuPpmLock);
    CpuInitializePpm();
    WDFDRIVER WdfDriver;
    NTSTATUS Status = WdfDriverCreate(Driver, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, &WdfDriver);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("driver create",0,Status));
    // Before the PEP exists: if this fails, nothing is registered yet.
    Status = CpuKeepResident(WdfDriver);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    CpuIdleInitialize(Path);

    PEP_INFORMATION PepInformation = {0};
    PEP_KERNEL_INFORMATION KernelInformation = {0};
    PepInformation.Version = PEP_INFORMATION_VERSION;
    PepInformation.Size = sizeof(PepInformation);
    PepInformation.AcceptDeviceNotification = CpuDpmNotify;
    PepInformation.AcceptProcessorNotification = CpuPpmNotify;
    KernelInformation.Version = PEP_KERNEL_INFORMATION_VERSION;
    KernelInformation.Size = sizeof(KernelInformation);
    Status = PoFxRegisterPluginEx(&PepInformation, 0, &KernelInformation);
    if (NT_SUCCESS(Status)) {
        CpuPpmKernelInformation = KernelInformation;
        CpuIdleStartArming();
    }
    return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("PEP register",0,Status));
}

#undef T70_TRACE_DRIVER
