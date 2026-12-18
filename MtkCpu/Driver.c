// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkCpu"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#define PEP_KERNEL_INFORMATION_VERSION PEP_KERNEL_INFORMATION_V3
#include <pep_x.h>
#include <initguid.h>
#include "CpuIo.h"
#include "CpuPpmCore.h"
#include "DeepIdleCore.h"

// Stock mediatek-cpufreq-hw.ko, cpufreq_mtk_offsets.
// The two domain windows and the CSRAM range come from the effective MT6789 DTB.
#define CPU_LUT 0x00
#define CPU_ENABLE 0x84
#define CPU_PERFORMANCE 0x88
#define CPU_STATUS 0x8c
#define CPU_TABLE_VERSION 2
#define CPU_READY_MASK 3u
#define CPU_READY_POLL_MS 15u
#define CPU_READY_TIMEOUT_MS 300u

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
#define CPU_VERSION_RESOURCE MTK_CPU_DOMAIN_COUNT
#define CPU_MODE_RESOURCE (CPU_VERSION_RESOURCE + 1)
C_ASSERT(ARRAYSIZE(CpuResources) == CPU_MODE_RESOURCE + 1);
C_ASSERT(CPU_LUT + MTK_CPU_MAX_OPPS * sizeof(ULONG) <= CPU_ENABLE);

typedef struct {
    PULONG Region[ARRAYSIZE(CpuResources)];
    WDFTIMER ReadyTimer;
    BOOLEAN Powered;
    BOOLEAN TimerScheduled;
    ULONG PollsRemaining;
} CPU_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CPU_DEVICE, CpuDevice)

#define CPU_PPM_PROCESSOR_SIGNATURE 0x70303763u
#define CPU_PPM_PROCESSOR_COUNT 8u
#define CPU_CAPACITY_LITTLE 383U
#define CPU_CAPACITY_BIG 1024U
// Bootstrap ranges from the T70 Pro stock cpufreq policies. Once CPFM
// is available, use the firmware's current table for capabilities and writes.
#define CPU_PPM_EARLY_HIGH_LITTLE (2000U * CPU_CAPACITY_LITTLE)
#define CPU_PPM_EARLY_LOW_LITTLE (500U * CPU_CAPACITY_LITTLE)
#define CPU_PPM_EARLY_HIGH_BIG (2200U * CPU_CAPACITY_BIG)
#define CPU_PPM_EARLY_LOW_BIG (725U * CPU_CAPACITY_BIG)
typedef struct {
    ULONG Signature;
    ULONG Uid;
    POHANDLE KernelHandle;
    BOOLEAN Registered;
    BOOLEAN Started;
    BOOLEAN RefreshPending;
    BOOLEAN RefreshOutstanding;
    BOOLEAN RefreshComplete;
} CPU_PPM_PROCESSOR;

static KSPIN_LOCK CpuPpmLock;
static CPU_DEVICE *CpuPpmDevice;
static CPU_PPM_PROCESSOR CpuPpmProcessors[CPU_PPM_PROCESSOR_COUNT];
typedef struct {
    MTK_CPU_PPM_DOMAIN Table;
    ULONG TableVersion;
    PEP_PPM_PERF_SET Request;
    BOOLEAN RequestValid;
    BOOLEAN Pending;
} CPU_DVFS_DOMAIN;

static CPU_DVFS_DOMAIN CpuDvfsDomains[MTK_CPU_PPM_DOMAINS];
static PEP_KERNEL_INFORMATION CpuPpmKernelInformation;
static ULONG CpuPpmRefreshCursor;
static const GUID CpuPpmPerfConstraintChange =
    {0x29181fa1,0x4bf3,0x4c2e,{0xb3,0x14,0xa6,0xd2,0x26,0x32,0x2b,0x00}};

static VOID CpuPpmRequestNextRefresh(VOID);

/* Deep idle (Docs/CPU-DEEP-IDLE.md). The PEP offers WFI, cpuoff, clusteroff
 * and mcusysoff only when the always-on timer HAL extension is active in this
 * boot and the boot guard allows a level; it enters the power-down states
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
#define CPU_IDLE_HIVE_READY() CpuIdleSystemHiveOnDisk()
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
/* Static buffers: DriverEntry, the arming thread and shutdown are the only
 * users, serialized by CpuIdleGuardLock after DriverEntry. */
static WCHAR CpuIdleParametersBuffer[512];
static ULONG CpuIdlePageCopy[MTK_IDLE_PAGE_SIZE / sizeof(ULONG)];
static UCHAR CpuIdleCsrt[1024];

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD CpuAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE CpuPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE CpuRelease;
EVT_WDF_DEVICE_D0_ENTRY CpuD0Entry;
EVT_WDF_DEVICE_D0_EXIT CpuD0Exit;
EVT_WDF_TIMER CpuDvfsTimer;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL CpuIoControl;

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

static VOID CpuInitializePpm(VOID) {
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        CpuPpmProcessors[Uid].Signature = CPU_PPM_PROCESSOR_SIGNATURE;
        CpuPpmProcessors[Uid].Uid = Uid;
        CpuPpmProcessors[Uid].KernelHandle = NULL;
        CpuPpmProcessors[Uid].Registered = FALSE;
        CpuPpmProcessors[Uid].Started = FALSE;
        CpuPpmProcessors[Uid].RefreshPending = FALSE;
        CpuPpmProcessors[Uid].RefreshOutstanding = FALSE;
        CpuPpmProcessors[Uid].RefreshComplete = FALSE;
    }
    RtlZeroMemory(CpuDvfsDomains, sizeof(CpuDvfsDomains));
    RtlZeroMemory(&CpuPpmKernelInformation, sizeof(CpuPpmKernelInformation));
    CpuPpmRefreshCursor = 0;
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
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    if (CpuPpmDevice != NULL) {
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        CpuUnmap(Device);
        return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("prepare existing owner, unwound",0,STATUS_DEVICE_BUSY));
    }
    CpuPpmDevice = Device;
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("prepare complete",ARRAYSIZE(CpuResources),STATUS_SUCCESS));
}

NTSTATUS CpuRelease(WDFDEVICE Handle, WDFCMRESLIST Translated) {
    UNREFERENCED_PARAMETER(Translated);
    CPU_DEVICE *Device = CpuDevice(Handle);
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    if (CpuPpmDevice == Device) {
        CpuPpmDevice = NULL;
    }
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    CpuUnmap(Device);
    return CpuLifecycleStatus("release",0,STATUS_SUCCESS);
}

static BOOLEAN CpuReady(PULONG Registers) {
    ULONG Enable = READ_REGISTER_ULONG(Registers + CPU_ENABLE / sizeof(ULONG));
    ULONG Status = READ_REGISTER_ULONG(Registers + CPU_STATUS / sizeof(ULONG));
    return Enable == 1 && Status != MAXULONG && (Status & CPU_READY_MASK) == CPU_READY_MASK;
}

static NTSTATUS CpuReadLut(PULONG Registers, ULONG Version, MTK_CPU_READING *Reading) {
    ULONG Mask = Version == CPU_TABLE_VERSION ? 0x3fffu : 0xfffu;
    // The first repeated frequency terminates the stock SRAM table. Validate
    // the order used by the stock raw-frequency bounds before using it.
    ULONG Count = 0;
    ULONG Previous = 0;
    for (; Count < MTK_CPU_MAX_OPPS; ++Count) {
        ULONG Entry = READ_REGISTER_ULONG(Registers + CPU_LUT / sizeof(ULONG) + Count);
        ULONG Khz = (Entry & Mask) * 1000u;
        if (Entry == MAXULONG || !Khz) return STATUS_DEVICE_DATA_ERROR;
        if (Khz == Previous) break;
        if (Count && Khz > Previous) return STATUS_DEVICE_DATA_ERROR;

        Reading->FrequenciesKhz[Count] = Khz;
        Previous = Khz;
    }

    Reading->FrequencyCount = Count;
    return STATUS_SUCCESS;
}

static NTSTATUS CpuReadLocked(const CPU_DEVICE *Device, ULONG Domain, MTK_CPU_READING *Reading,
                              PULONG TableVersion) {
    if (Domain >= MTK_CPU_DOMAIN_COUNT) return STATUS_INVALID_PARAMETER;
    PULONG Registers = Device->Region[Domain];
    PULONG VersionRegister = Device->Region[CPU_VERSION_RESOURCE];
    if (!Registers || !VersionRegister || !CpuReady(Registers)) return STATUS_DEVICE_NOT_READY;

    ULONG Version = READ_REGISTER_ULONG(VersionRegister);
    if (Version > CPU_TABLE_VERSION) return STATUS_DEVICE_NOT_READY;
    ULONG Value = READ_REGISTER_ULONG(Registers + CPU_PERFORMANCE / sizeof(ULONG));
    NTSTATUS Status = CpuReadLut(Registers, Version, Reading);
    if (!NT_SUCCESS(Status)) return Status;

    // mtk_cpufreq_hw_get interprets 0..31 as an index. Larger words are kHz.
    if (Value < MTK_CPU_MAX_OPPS) {
        if (Value >= Reading->FrequencyCount) return STATUS_DEVICE_DATA_ERROR;
        Reading->RequestedKhz = Reading->FrequenciesKhz[Value];
    } else {
        if (Value > Reading->FrequenciesKhz[0] || Value < Reading->FrequenciesKhz[Reading->FrequencyCount - 1]) return STATUS_DEVICE_DATA_ERROR;
        Reading->RequestedKhz = Value;
    }

    if (!CpuReady(Registers) || READ_REGISTER_ULONG(VersionRegister) != Version ||
        READ_REGISTER_ULONG(Registers + CPU_PERFORMANCE / sizeof(ULONG)) != Value) {
        return STATUS_RETRY;
    }

    Reading->ControllerValue = Value;
    if (TableVersion) *TableVersion = Version;
    return STATUS_SUCCESS;
}

static NTSTATUS CpuSetOppLocked(const CPU_DEVICE *Device, const MTK_CPU_TARGET *Target) {
    if (Target->Domain >= MTK_CPU_DOMAIN_COUNT || !Target->FrequencyKhz)
        return STATUS_INVALID_PARAMETER;
    PULONG Mode = Device->Region[CPU_MODE_RESOURCE];
    if (!Mode) return STATUS_DEVICE_NOT_READY;
    // This board has no FDVFS node. The stock target_index writes an OPP
    // index in fixed-table mode and kHz when CSRAM frequency scaling is enabled.
    ULONG Scaling = READ_REGISTER_ULONG(Mode);
    if (Scaling == MAXULONG) return STATUS_DEVICE_NOT_READY;

    MTK_CPU_READING Reading;
    ULONG Version;
    NTSTATUS Status = CpuReadLocked(Device, Target->Domain, &Reading, &Version);
    if (!NT_SUCCESS(Status)) return Status;
    if (!Scaling && Reading.ControllerValue >= MTK_CPU_MAX_OPPS) return STATUS_NOT_SUPPORTED;

    ULONG Index = 0;
    while (Index < Reading.FrequencyCount && Reading.FrequenciesKhz[Index] != Target->FrequencyKhz)
        ++Index;
    if (Index == Reading.FrequencyCount) return STATUS_INVALID_PARAMETER;

    PULONG Registers = Device->Region[Target->Domain];
    PULONG Performance = Registers + CPU_PERFORMANCE / sizeof(ULONG);
    ULONG Entry = READ_REGISTER_ULONG(Registers + CPU_LUT / sizeof(ULONG) + Index);
    ULONG Mask = Version == CPU_TABLE_VERSION ? 0x3fffu : 0xfffu;
    if (Entry == MAXULONG || (Entry & Mask) * 1000u != Target->FrequencyKhz ||
        !CpuReady(Registers) || READ_REGISTER_ULONG(Mode) != Scaling ||
        READ_REGISTER_ULONG(Device->Region[CPU_VERSION_RESOURCE]) != Version ||
        READ_REGISTER_ULONG(Performance) != Reading.ControllerValue)
        return STATUS_RETRY;

    ULONG Value = Scaling ? Target->FrequencyKhz : Index;
    if (Value == Reading.ControllerValue) return STATUS_SUCCESS;
    WRITE_REGISTER_ULONG(Performance, Value);
    if (!CpuReady(Registers)) return STATUS_DEVICE_POWER_FAILURE;
    if (READ_REGISTER_ULONG(Mode) != Scaling || READ_REGISTER_ULONG(Device->Region[CPU_VERSION_RESOURCE]) != Version)
        return STATUS_RETRY;
    return READ_REGISTER_ULONG(Performance) == Value ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS CpuRead(const CPU_DEVICE *Device, ULONG Domain, MTK_CPU_READING *Reading,
                        PULONG TableVersion) {
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    NTSTATUS Status = Device == CpuPpmDevice && Device->Powered ?
        CpuReadLocked(Device, Domain, Reading, TableVersion) : STATUS_DEVICE_NOT_READY;
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    return Status;
}

static NTSTATUS CpuSetOpp(const CPU_DEVICE *Device, const MTK_CPU_TARGET *Target) {
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    NTSTATUS Status = Device == CpuPpmDevice && Device->Powered ?
        CpuSetOppLocked(Device, Target) : STATUS_DEVICE_NOT_READY;
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    return Status;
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
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        if (Handle == (PEPHANDLE)&CpuPpmProcessors[Uid] &&
            CpuPpmProcessors[Uid].Signature == CPU_PPM_PROCESSOR_SIGNATURE &&
            CpuPpmProcessors[Uid].Registered)
            return &CpuPpmProcessors[Uid];
    }
    return NULL;
}

static VOID CpuPpmRequestNextRefresh(VOID) {
    KIRQL OldIrql;
    POHANDLE KernelHandle = NULL;
    if (CpuPpmKernelInformation.RequestWorker == NULL) return;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        if (CpuPpmProcessors[Uid].RefreshPending || CpuPpmProcessors[Uid].RefreshOutstanding)
            goto Unlock;
    }
    for (ULONG Offset = 0; Offset < CPU_PPM_PROCESSOR_COUNT; ++Offset) {
        ULONG Uid = (CpuPpmRefreshCursor + Offset) % CPU_PPM_PROCESSOR_COUNT;
        CPU_PPM_PROCESSOR *Processor = &CpuPpmProcessors[Uid];
        if (!Processor->Registered || !Processor->Started || Processor->RefreshPending ||
            Processor->RefreshOutstanding || Processor->RefreshComplete ||
            Processor->KernelHandle == NULL ||
            !CpuDvfsDomains[Uid < 6U ? 0U : 1U].Table.Count) continue;
        Processor->RefreshPending = TRUE;
        CpuPpmRefreshCursor = Uid;
        KernelHandle = Processor->KernelHandle;
        break;
    }
Unlock:
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    if (KernelHandle != NULL)
        CpuPpmKernelInformation.RequestWorker(KernelHandle);
}

static BOOLEAN CpuPpmQueueRefreshWork(PEP_WORK *Work) {
    KIRQL OldIrql;
    CPU_PPM_PROCESSOR *Processor = NULL;
    if (Work == NULL) return FALSE;
    Work->WorkInformation = NULL;
    Work->NeedWork = FALSE;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid) {
        if (CpuPpmProcessors[Uid].Registered && CpuPpmProcessors[Uid].RefreshPending) {
            Processor = &CpuPpmProcessors[Uid];
            Processor->RefreshPending = FALSE;
            Processor->RefreshOutstanding = TRUE;
            break;
        }
    }
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    if (Processor == NULL) return TRUE;

    static PEP_WORK_INFORMATION WorkInformation;
    RtlZeroMemory(&WorkInformation, sizeof(WorkInformation));
    WorkInformation.WorkType = PepWorkRequestPowerControl;
    WorkInformation.PowerControl.DeviceHandle = Processor->KernelHandle;
    WorkInformation.PowerControl.PowerControlCode = &CpuPpmPerfConstraintChange;
    WorkInformation.PowerControl.RequestContext = (PVOID)(ULONG_PTR)(Processor->Uid + 1U);
    WorkInformation.PowerControl.InBuffer = NULL;
    WorkInformation.PowerControl.InBufferSize = 0;
    WorkInformation.PowerControl.OutBuffer = NULL;
    WorkInformation.PowerControl.OutBufferSize = 0;
    Work->WorkInformation = &WorkInformation;
    Work->NeedWork = TRUE;
    return TRUE;
}

static BOOLEAN CpuPpmBuildDomainLocked(CPU_DEVICE *Device, ULONG Domain) {
    static const uint32_t CapacityDmipsMhz[MTK_CPU_PPM_DOMAINS] = {
        CPU_CAPACITY_LITTLE, CPU_CAPACITY_BIG
    };
    CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
    if (Device == NULL || !Device->Powered) return FALSE;

    ULONG Version = READ_REGISTER_ULONG(Device->Region[CPU_VERSION_RESOURCE]);
    ULONG Scaling = READ_REGISTER_ULONG(Device->Region[CPU_MODE_RESOURCE]);
    if (Version <= CPU_TABLE_VERSION && Scaling != MAXULONG &&
        Dvfs->Table.Count && Dvfs->TableVersion == Version && CpuReady(Device->Region[Domain]))
        return TRUE;

    Dvfs->Table.Count = 0;
    if (Version > CPU_TABLE_VERSION || Scaling == MAXULONG) return FALSE;
    MTK_CPU_READING Reading = {0};
    if (!NT_SUCCESS(CpuReadLocked(Device, Domain, &Reading, &Version)) ||
        READ_REGISTER_ULONG(Device->Region[CPU_MODE_RESOURCE]) != Scaling ||
        (!Scaling && Reading.ControllerValue >= MTK_CPU_MAX_OPPS))
        return FALSE;

    uint32_t Frequencies[MTK_CPU_PPM_MAX_OPPS];
    for (ULONG Index = 0; Index < Reading.FrequencyCount; ++Index)
        Frequencies[Index] = Reading.FrequenciesKhz[Index];
    if (!MtkCpuPpmBuild(Frequencies, Reading.FrequencyCount, CapacityDmipsMhz[Domain], &Dvfs->Table))
        return FALSE;

    Dvfs->TableVersion = Version;
    for (ULONG Uid = 0; Uid < CPU_PPM_PROCESSOR_COUNT; ++Uid)
        if ((Uid < 6U ? 0U : 1U) == Domain) CpuPpmProcessors[Uid].RefreshComplete = FALSE;
    return TRUE;
}

static NTSTATUS CpuDvfsApplyLocked(CPU_DEVICE *Device, ULONG Domain) {
    CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];
    const PEP_PPM_PERF_SET *Request = &Dvfs->Request;
    uint32_t Minimum = Request->MinimumPerformance > Request->PerformanceTolerance ?
        Request->MinimumPerformance : Request->PerformanceTolerance;
    uint32_t FrequencyKhz;
    if (!MtkCpuPpmSelect(&Dvfs->Table, Minimum, Request->DesiredPerformance,
        Request->MaximumPerformance, &FrequencyKhz)) {
        Dvfs->Pending = FALSE; // No stock OPP satisfies this policy window.
        return STATUS_INVALID_PARAMETER;
    }

    MTK_CPU_TARGET Target = {Domain, (ULONG)FrequencyKhz};
    NTSTATUS Status = CpuSetOppLocked(Device, &Target);
    Dvfs->Pending = !NT_SUCCESS(Status);
    if (Dvfs->Pending) Dvfs->Table.Count = 0;
    return Status;
}

static VOID CpuDvfsScheduleLocked(CPU_DEVICE *Device) {
    if (Device->Powered && !Device->TimerScheduled && Device->PollsRemaining) {
        Device->TimerScheduled = TRUE;
        WdfTimerStart(Device->ReadyTimer, WDF_REL_TIMEOUT_IN_MS(CPU_READY_POLL_MS));
    }
}

static VOID CpuDvfsPollLocked(CPU_DEVICE *Device) {
    BOOLEAN Retry = FALSE;
    for (ULONG Domain = 0; Domain < MTK_CPU_DOMAIN_COUNT; ++Domain) {
        PULONG Registers = Device->Region[Domain];
        ULONG Enable = READ_REGISTER_ULONG(Registers + CPU_ENABLE / sizeof(ULONG));
        if (Enable == 0 && READ_REGISTER_ULONG(Registers + CPU_STATUS / sizeof(ULONG)) != MAXULONG &&
            READ_REGISTER_ULONG(Device->Region[CPU_MODE_RESOURCE]) != MAXULONG) {
            // Like the stock probe, validate the SRAM table before setting ENABLE.
            ULONG Version = READ_REGISTER_ULONG(Device->Region[CPU_VERSION_RESOURCE]);
            MTK_CPU_READING Reading;
            if (Version <= CPU_TABLE_VERSION && NT_SUCCESS(CpuReadLut(Registers, Version, &Reading)) &&
                READ_REGISTER_ULONG(Device->Region[CPU_VERSION_RESOURCE]) == Version)
                WRITE_REGISTER_ULONG(Registers + CPU_ENABLE / sizeof(ULONG), 1);
        }
        // SVS must be ready before a frequency request can change its OPP.
        if (!CpuPpmBuildDomainLocked(Device, Domain)) {
            Retry = TRUE;
            continue;
        }
        if (CpuDvfsDomains[Domain].Pending) (VOID)CpuDvfsApplyLocked(Device, Domain);
        if (CpuDvfsDomains[Domain].Pending) Retry = TRUE;
    }
    if (Retry) CpuDvfsScheduleLocked(Device);
}

VOID CpuDvfsTimer(WDFTIMER Timer) {
    CPU_DEVICE *Device = CpuDevice((WDFDEVICE)WdfTimerGetParentObject(Timer));
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    Device->TimerScheduled = FALSE;
    if (Device == CpuPpmDevice && Device->Powered && Device->PollsRemaining) {
        --Device->PollsRemaining;
        CpuDvfsPollLocked(Device);
    }
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    CpuPpmRequestNextRefresh();
}

NTSTATUS CpuD0Entry(WDFDEVICE Handle, WDF_POWER_DEVICE_STATE PreviousState) {
    T70_TRACE_POWER(PreviousState);
    CPU_DEVICE *Device = CpuDevice(Handle);
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    Device->Powered = TRUE;
    Device->PollsRemaining = CPU_READY_TIMEOUT_MS / CPU_READY_POLL_MS;
    CpuDvfsPollLocked(Device);
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    CpuPpmRequestNextRefresh();
    return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("D0 entry, readiness polling started",(ULONG)PreviousState,STATUS_SUCCESS));
}

NTSTATUS CpuD0Exit(WDFDEVICE Handle, WDF_POWER_DEVICE_STATE TargetState) {
    T70_TRACE_POWER(TargetState);
    CPU_DEVICE *Device = CpuDevice(Handle);
    KIRQL OldIrql;
    KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
    Device->Powered = FALSE;
    for (ULONG Domain = 0; Domain < MTK_CPU_DOMAIN_COUNT; ++Domain) {
        CpuDvfsDomains[Domain].Table.Count = 0;
        CpuDvfsDomains[Domain].Pending = CpuDvfsDomains[Domain].RequestValid;
    }
    Device->TimerScheduled = FALSE;
    KeReleaseSpinLock(&CpuPpmLock, OldIrql);
    WdfTimerStop(Device->ReadyTimer, TRUE);
    return (NTSTATUS)T70_TRACE_RESULT(CpuLifecycleStatus("D0 exit, timer stopped",(ULONG)TargetState,STATUS_SUCCESS));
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
            Processor->Started = FALSE;
            Processor->RefreshPending = FALSE;
            Processor->RefreshOutstanding = FALSE;
            Processor->RefreshComplete = FALSE;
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
            Processor->Started = FALSE;
            Processor->KernelHandle = NULL;
            Processor->RefreshPending = FALSE;
            Processor->RefreshOutstanding = FALSE;
            Processor->RefreshComplete = FALSE;
        }
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        return Processor != NULL;
    }
    case PEP_DPM_DEVICE_STARTED: {
        PPEP_DEVICE_STARTED Started = (PPEP_DEVICE_STARTED)Data;
        KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
        CPU_PPM_PROCESSOR *Processor = CpuPpmProcessorFromHandle(Started->DeviceHandle);
        if (Processor != NULL) Processor->Started = TRUE;
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        /* The D0 entry and power-state notifications schedule refreshes. Do
         * not call RequestWorker while handling DEVICE_STARTED itself. */
        return Processor != NULL;
    }
    case PEP_DPM_DEVICE_POWER_STATE: {
        PPEP_DEVICE_POWER_STATE Power = (PPEP_DEVICE_POWER_STATE)Data;
        BOOLEAN Refresh = FALSE;
        KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
        CPU_PPM_PROCESSOR *Processor = CpuPpmProcessorFromHandle(Power->DeviceHandle);
        if (Processor != NULL && Power->Complete && Power->PowerState == PowerDeviceD0) {
            Refresh = TRUE;
        }
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        if (Refresh) CpuPpmRequestNextRefresh();
        return Processor != NULL;
    }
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
    case PEP_DPM_WORK:
        return CpuPpmQueueRefreshWork((PEP_WORK *)Data);
    case PEP_DPM_POWER_CONTROL_COMPLETE: {
        PEP_POWER_CONTROL_COMPLETE *Complete = (PEP_POWER_CONTROL_COMPLETE *)Data;
        ULONG EncodedUid = (ULONG)(ULONG_PTR)Complete->RequestContext;
        // PoFx may hand back its own copy of the control code: compare by value.
        if (Complete->PowerControlCode == NULL ||
            !RtlEqualMemory(Complete->PowerControlCode, &CpuPpmPerfConstraintChange, sizeof(GUID)) ||
            EncodedUid == 0 || EncodedUid > CPU_PPM_PROCESSOR_COUNT) return FALSE;
        KeAcquireSpinLock(&CpuPpmLock, &OldIrql);
        CPU_PPM_PROCESSOR *Processor = &CpuPpmProcessors[EncodedUid - 1U];
        if (!Processor->Registered ||
            Complete->DeviceHandle != (PEPHANDLE)Processor ||
            !Processor->RefreshOutstanding) {
            KeReleaseSpinLock(&CpuPpmLock, OldIrql);
            return FALSE;
        }
        Processor->RefreshOutstanding = FALSE;
        Processor->RefreshComplete = TRUE;
        CpuPpmRefreshCursor = Processor->Uid + 1U;
        KeReleaseSpinLock(&CpuPpmLock, OldIrql);
        CpuPpmRequestNextRefresh();
        return TRUE;
    }
    default:
        return FALSE;
    }
}

/* Idle, halt, wake and residency notifications may arrive at any IRQL up to
 * HIGH_LEVEL or with interrupts disabled (Microsoft PPM notification
 * reference). They never take CpuPpmLock or touch shared state. This PEP
 * reports no processor or platform idle states, so it refuses each transition
 * with the documented error/veto/wake answers. Returns TRUE if consumed. */
#define CPU_PPM_IDLE_VETO 1u
static CPU_PPM_PROCESSOR *CpuPpmProcessorFromHandle(PEPHANDLE Handle);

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
    Cluster = Processor->Uid < 6U ? 0U : 1U;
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
    if (Notification == PEP_NOTIFY_PPM_ENTER_SYSTEM_STATE) {
        Accepted = TRUE;
        goto Done;
    }
    if (Notification == PEP_NOTIFY_PPM_RESUME_FROM_SYSTEM_STATE) {
        // The CPFM D0 exit/entry pair invalidates and reloads the hardware table.
        Accepted = TRUE;
        goto Done;
    }
    if (Notification == PEP_NOTIFY_PPM_QUERY_CAPABILITIES) {
        PPEP_PPM_QUERY_CAPABILITIES Capabilities =
            (PPEP_PPM_QUERY_CAPABILITIES)Data;
        Capabilities->FeedbackCounterCount = 0;
        Capabilities->IdleStateCount = CpuIdleStatesReported ? MTK_IDLE_STATES : 0;
        Capabilities->PerformanceStatesSupported = TRUE;
        Capabilities->ParkingSupported = FALSE;
        Capabilities->DiscretePerformanceStateCount = 0;
        Capabilities->Reserved = 0;
        Accepted = TRUE;
        goto Done;
    }
    if (Notification == PEP_NOTIFY_PPM_LPI_SUPPORTED) {
        /* The PEP's states replace the firmware _LPI (WFI only) this boot. */
        if (CpuIdleStatesReported) {
            ((PPEP_PPM_LPI_SUPPORTED)Data)->OverrideLpiStates = TRUE;
            Accepted = TRUE;
        }
        goto Done;
    }
    if (Notification == PEP_NOTIFY_PPM_QUERY_IDLE_STATES_V2) {
        PPEP_PPM_QUERY_IDLE_STATES_V2 Query = (PPEP_PPM_QUERY_IDLE_STATES_V2)Data;
        if (!CpuIdleStatesReported || Query->Count < MTK_IDLE_STATES) goto Done;
        for (ULONG State = 0; State < MTK_IDLE_STATES; ++State) {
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
        Query->Count = MTK_IDLE_STATES;
        Accepted = TRUE;
        goto Done;
    }
    ULONG Domain = Processor->Uid < 6U ? 0U : 1U;
    CPU_DVFS_DOMAIN *Dvfs = &CpuDvfsDomains[Domain];

    // PEP perf notifications return capabilities or accept the new request.
    // Requests arriving before CPFM or SVS is ready are replayed in D0.

    switch (Notification) {
    case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES: {
        PPEP_PPM_QUERY_PERF_CAPABILITIES Capabilities =
            (PPEP_PPM_QUERY_PERF_CAPABILITIES)Data;
        if (CpuPpmBuildDomainLocked(CpuPpmDevice, Domain)) {
            Capabilities->HighestPerformance = Dvfs->Table.HighestPerformance;
            Capabilities->NominalPerformance = Dvfs->Table.NominalPerformance;
            Capabilities->LowestNonlinearPerformance = Dvfs->Table.LowestNonlinearPerformance;
            Capabilities->LowestPerformance = Dvfs->Table.LowestPerformance;
        } else {
            Capabilities->HighestPerformance = Domain == 0U ?
                CPU_PPM_EARLY_HIGH_LITTLE : CPU_PPM_EARLY_HIGH_BIG;
            Capabilities->NominalPerformance = Capabilities->HighestPerformance;
            Capabilities->LowestNonlinearPerformance = Domain == 0U ?
                CPU_PPM_EARLY_LOW_LITTLE : CPU_PPM_EARLY_LOW_BIG;
            Capabilities->LowestPerformance = Capabilities->LowestNonlinearPerformance;
        }
        Capabilities->DomainId = Domain;
        Capabilities->DomainMembers = Domain == 0U ? 6U : 2U;
        Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_PERF_CONSTRAINTS: {
        PPEP_PPM_PERF_CONSTRAINTS Constraints = (PPEP_PPM_PERF_CONSTRAINTS)Data;
        // The stock OPP data does not specify a sustained thermal/power threshold.
        Constraints->GuaranteedPerformanceLimit = 0;
        Constraints->LimitReasons = 0;
        Accepted = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_PERF_SET: {
        CPU_DEVICE *Device = CpuPpmDevice;
        Dvfs->Request = *(PPEP_PPM_PERF_SET)Data;
        Dvfs->RequestValid = Dvfs->Pending = TRUE;
        if (CpuPpmBuildDomainLocked(Device, Domain))
            (VOID)CpuDvfsApplyLocked(Device, Domain);
        if (Device && Dvfs->Pending) CpuDvfsScheduleLocked(Device);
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

VOID CpuIoControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength, size_t InputLength, ULONG Code) {
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR Completed = 0;
    if (Code == IOCTL_MTK_CPU_SET_OPP) {
        if (InputLength != sizeof(MTK_CPU_TARGET) || OutputLength) {
            Status = STATUS_INVALID_PARAMETER;
        } else {
            MTK_CPU_TARGET *Target;
            Status = WdfRequestRetrieveInputBuffer(Request, sizeof(*Target), (PVOID *)&Target, NULL);
            if (NT_SUCCESS(Status))
                Status = CpuSetOpp(CpuDevice(WdfIoQueueGetDevice(Queue)), Target);
        }
    } else if (Code == IOCTL_MTK_CPU_QUERY_DOMAIN) {
        if (InputLength != sizeof(ULONG)) {
            Status = STATUS_INVALID_PARAMETER;
        } else if (OutputLength < sizeof(MTK_CPU_READING)) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            PVOID Input;
            Status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), &Input, NULL);
            if (NT_SUCCESS(Status)) {
                ULONG Domain = *(PULONG)Input;
                PVOID Output;
                Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(MTK_CPU_READING), &Output, NULL);
                if (NT_SUCCESS(Status)) {
                    MTK_CPU_READING Reading = {0};
                    Status = CpuRead(CpuDevice(WdfIoQueueGetDevice(Queue)), Domain, &Reading, NULL);
                    if (NT_SUCCESS(Status)) {
                        RtlCopyMemory(Output, &Reading, sizeof(Reading));
                        Completed = sizeof(Reading);
                    }
                }
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, Status, Completed);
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

    WDF_TIMER_CONFIG Timer;
    WDF_TIMER_CONFIG_INIT(&Timer, CpuDvfsTimer);
    Timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES TimerAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&TimerAttributes);
    TimerAttributes.ParentObject = Device;
    Status = WdfTimerCreate(&Timer, &TimerAttributes, &CpuDevice(Device)->ReadyTimer);
    if (!NT_SUCCESS(Status)) return Status;

    WDF_IO_QUEUE_CONFIG Queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchSequential);
    Queue.PowerManaged = WdfTrue;
    Queue.EvtIoDeviceControl = CpuIoControl;
    Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(Status)) return Status;

    return WdfDeviceCreateDeviceInterface(Device, &GUID_DEVINTERFACE_MTK_CPU, NULL);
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

static NTSTATUS CpuIdleOpenKey(PHANDLE Key) {
    OBJECT_ATTRIBUTES Attributes;
    if (CpuIdleParameters.Buffer == NULL) return STATUS_DEVICE_NOT_READY;
    InitializeObjectAttributes(&Attributes, &CpuIdleParameters,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    return ZwCreateKey(Key, KEY_READ | KEY_WRITE, &Attributes, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
}

static NTSTATUS CpuIdleWriteValue(HANDLE Key, PCWSTR Name, ULONG Type, const VOID *Data, ULONG Bytes) {
    UNICODE_STRING Value;
    RtlInitUnicodeString(&Value, Name);
    return ZwSetValueKey(Key, &Value, 0, Type, (PVOID)Data, Bytes);
}

static VOID CpuIdleReadGuard(HANDLE Key) {
    ULONG *Fields = (ULONG *)&CpuIdleGuard;
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    MtkIdleGuardDefaults(&CpuIdleGuard);
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuIdleGuardNames); ++Index) {
        PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
        UNICODE_STRING Value;
        ULONG Length;
        RtlInitUnicodeString(&Value, CpuIdleGuardNames[Index]);
        if (NT_SUCCESS(ZwQueryValueKey(Key, &Value, KeyValuePartialInformation, Info, sizeof(Buffer), &Length)) &&
            Info->Type == REG_DWORD && Info->DataLength == sizeof(ULONG))
            Fields[Index] = *(ULONG UNALIGNED *)Info->Data;
    }
}

static VOID CpuIdleWriteGuard(HANDLE Key) {
    const ULONG *Fields = (const ULONG *)&CpuIdleGuard;
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuIdleGuardNames); ++Index)
        CpuIdleWriteValue(Key, CpuIdleGuardNames[Index], REG_DWORD, &Fields[Index], sizeof(ULONG));
}

/* The page is uncached device-visible RAM: copy it word by word. */
static VOID CpuIdleWritePage(HANDLE Key, PCWSTR Name) {
    if (CpuIdlePage == NULL) return;
    for (ULONG Index = 0; Index < ARRAYSIZE(CpuIdlePageCopy); ++Index)
        CpuIdlePageCopy[Index] = ((volatile ULONG *)CpuIdlePage)[Index];
    CpuIdleWriteValue(Key, Name, REG_BINARY, CpuIdlePageCopy, sizeof(CpuIdlePageCopy));
}

static BOOLEAN CpuIdleSystemHiveOnDisk(VOID) {
    /* The configuration manager lists a hive under hivelist once it has
     * attached the hive to its file; before that a flush cannot reach the
     * disk and a marker written then would not survive a hang. */
    UNICODE_STRING Name, Value;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key;
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION)];
    ULONG Length;
    NTSTATUS Status;
    RtlInitUnicodeString(&Name, L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\hivelist");
    RtlInitUnicodeString(&Value, L"\\REGISTRY\\MACHINE\\SYSTEM");
    InitializeObjectAttributes(&Attributes, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&Key, KEY_QUERY_VALUE, &Attributes))) return FALSE;
    Status = ZwQueryValueKey(Key, &Value, KeyValuePartialInformation, Buffer, sizeof(Buffer), &Length);
    ZwClose(Key);
    return NT_SUCCESS(Status) || Status == STATUS_BUFFER_OVERFLOW || Status == STATUS_BUFFER_TOO_SMALL;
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
    if (NT_SUCCESS(CpuIdleWriteValue(Key, L"DeepIdleRunning", REG_DWORD,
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
    if (ReadNoFence(&CpuIdleAllowed) != CPU_IDLE_STOPPED && NT_SUCCESS(CpuIdleOpenKey(&Key))) {
        Armed = CpuIdleArmLocked(Key);
        ZwClose(Key);
    }
    if (!Armed) CpuIdleSession->GuardFlags |= MTK_IDLE_GUARD_ARM_FAILED;
    KeReleaseMutex(&CpuIdleGuardLock, FALSE);
    while (ReadNoFence(&CpuIdleAllowed) != CPU_IDLE_STOPPED) {
        CpuIdleSleep(CPU_IDLE_SNAPSHOT_SECONDS);
        KeWaitForSingleObject(&CpuIdleGuardLock, Executive, KernelMode, FALSE, NULL);
        if (ReadNoFence(&CpuIdleAllowed) != CPU_IDLE_STOPPED && NT_SUCCESS(CpuIdleOpenKey(&Key))) {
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
    if (NT_SUCCESS(CpuIdleOpenKey(&Key))) {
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
    NTSTATUS Status = ExGetSystemFirmwareTable(Acpi, Table, CpuIdleCsrt, sizeof(CpuIdleCsrt), &Length);
    *Page = NULL;
    if (!NT_SUCCESS(Status)) return Status;
    if (Length > sizeof(CpuIdleCsrt) || !MtkIdleFindRecordPage(CpuIdleCsrt, Length, &Address))
        return STATUS_NOT_FOUND;
    Physical.QuadPart = (LONGLONG)Address;
    *Page = (volatile UCHAR *)MmMapIoSpaceEx(Physical, MTK_IDLE_PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    return *Page != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* This release does not override the firmware's WFI-only ACPI _LPI.
 * Older packages stored Policy=3 automatically, so a registry value cannot
 * be an opt-in to CPU_SUSPEND. Keep accounting for a previous armed boot
 * for diagnostics, but never let it advertise or enable deep states. */
static ULONG CpuIdleStableBootLevel(MTK_IDLE_GUARD *Guard, uint32_t *Flags, BOOLEAN TimerActive) {
    (VOID)MtkIdleGuardBoot(Guard, Flags);
    if (!TimerActive) *Flags |= MTK_IDLE_GUARD_NO_TIMER;
    return MTK_IDLE_STATE_WFI;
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
    if (!NT_SUCCESS(CpuIdleOpenKey(&Key))) return;

    RecordStatus = CpuIdleMapRecord(&CpuIdlePage);
    TimerActive = CpuIdlePage != NULL && CpuIdleCounterHz != 0 && MtkIdleTimerActive(CpuIdlePage);
    if (CpuIdlePage != NULL && MtkIdlePreviousSession(CpuIdlePage)) {
        // Whatever the last boot left, including CPUs inside a state at a hang.
        Flags |= MTK_IDLE_GUARD_PREVIOUS;
        CpuIdleWritePage(Key, L"DeepIdlePrevious");
    }
    CpuIdleReadGuard(Key);
    Level = CpuIdleStableBootLevel(&CpuIdleGuard, &Flags, TimerActive);
    CpuIdleWriteGuard(Key);
    CpuIdleWriteValue(Key, L"DeepIdleBootFlags", REG_DWORD, &Flags, sizeof(Flags));
    CpuIdleWriteValue(Key, L"DeepIdleBootLevel", REG_DWORD, &Level, sizeof(Level));
    CpuIdleWriteValue(Key, L"DeepIdleRecordStatus", REG_DWORD, &RecordStatus, sizeof(RecordStatus));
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
