// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkConn"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>

#include "Bootstrap.h"
#include "BtifInterface.h"
#include "Firmware.h"
#include "WlanInterface.h"
#include "ScoInterface.h"
#include "ScoCvsd.h"
#include "RadioPdo.h"
#include "../Tools/T70SystemHive.h"

#ifndef CONN_HIVE_READY
#define CONN_HIVE_READY() T70SystemHiveOnDisk()
#endif

#define CONN_RELATIONS_TAG 'rCnC'
#define CONN_SCO_REGISTER_FIRST 0x50140U
#define CONN_SCO_CONTROL_OFFSET 0x50148U
#define CONN_SCO_SRAM_START 0x80000U
#define CONN_SCO_SRAM_END 0x90000U
#define CONN_SCO_BUS_ASLEEP 0xdeadfeedU
/* Stock mtk-btcvsd BT_CVSD_CLEAR: TX_NREADY, RX_READY, RX_OVERFLOW and the
 * interrupt flag. TX_UNDERFLOW (bit 23) is raised, not cleared, while no TX
 * stream runs. */
#define CONN_SCO_CONTROL_INTERRUPT 0x80000000U
#define CONN_SCO_CONTROL_CLEAR_MASK 0x81600000U
#define CONN_SCO_CONTROL_TX_UNDERFLOW 0x00800000U
/* Stock gen4m soc2_1x1 AXI HIF: CONN_HIF PDMA at bus 0x4000 (PCIE_HIF_BASE);
 * WPDMA_INT_STA is write-1-to-clear (kalDevReadIntStatus) and GSIV 441
 * follows WPDMA_INT_STA & WPDMA_INT_MSK (mt66xx_reg.h). A dead CONN bus
 * reads HIF_DEADFEED_VALUE (kalIsChipDead). */
#define CONN_WLAN_INT_STATUS_OFFSET 0x4200U
#define CONN_WLAN_INT_MASK_OFFSET 0x4204U
#define CONN_WLAN_DEAD_SAMPLE 0xdeadfeedU
#define CONN_BGF_WAKE_ACK_OFFSET 0x000a2064U
#define CONN_PRM_RETRY_MS 100U
/* Start tries of an idle reset (ConnResetIdle), CONN_PRM_RETRY_MS apart. */
#define CONN_RESET_TRIES 10U
#define CONN_PRM_ACQUIRE_BACKOFF_MAX_MS 500U
#define CONN_PRM_RETRY_POLLS 200U
// Three minutes at CONN_PRM_RETRY_MS for the SYSTEM hive to reach its file.
#define CONN_HIVE_RETRY_POLLS 1800U
#define CONN_ACPI_RETRY_POLLS 20U
#define CONN_RADIO_WLAN 1U
#define CONN_RADIO_BT 2U
NTSTATUS MtkConnAcpiPublishReady(WDFDEVICE Device, ULONG Mask);

typedef enum { ConnSoc, ConnGpio, ConnProviderCount } CONN_PROVIDER;

typedef struct {
    WDFWAITLOCK Lock;
    WDFDEVICE Owner;
    ULONGLONG BtifToken, LastBtifToken;
    ULONGLONG LastWlanToken;
    ULONGLONG LastScoToken;
    MTK_CONN_BOOTSTRAP Hardware;
} CONN_DRIVER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONN_DRIVER, ConnDriver)

typedef struct {
    WDFIOTARGET Targets[ConnProviderCount];
    PDEVICE_OBJECT Providers[ConnProviderCount];
    MTK_CONN_FIRMWARE Firmware;
    ULONGLONG BtifSession, RadioMcuSession;
    MTK_CONN_RADIO_CHANNELS RadioChannels;
    MTK_CONN_RADIO_PDOS RadioPdos;
    MTK_CONN_BTIF_RADIO_WAKE *RadioWake;
    PVOID RadioWakeContext;
    KSPIN_LOCK RadioWakeLock;
    KDPC RadioWakeDpc;
    BOOLEAN OwnsHardware;
    BOOLEAN Ready;
    BOOLEAN ProviderLost;
    BOOLEAN Closing;
    BOOLEAN SurpriseRemoved;
    WDFTIMER PrmTimer;
    volatile LONG PrmPending;
    ULONG PrmPolls, AcquireRetries, AcpiPolls, HivePolls;
    // PrepareHardware ran before the SYSTEM hive reached its file, so no
    // guard marker could be durable: CONN registers wait for the hive.
    BOOLEAN HiveWait;
    ULONG ReadyRadioMask;
    BOOLEAN PublishOnly, PrmAcquireRecorded, AcpiReadyConfirmed;
    WDFINTERRUPT ScoInterrupt;
    volatile LONG ScoInterruptReady;
    // Queue, token and the physical gate are protected by ScoInterrupt's lock.
    ULONGLONG ScoToken;
    BOOLEAN ScoPcmMode;
    MTK_SCO_STREAM ScoStream;
    // Staging and codec state belong to passive callers under Driver->Lock.
    UCHAR ScoTxStaging[MTK_SCO_TX_QUEUE * MTK_SCO_TX_BYTES];
    MTK_SCO_RX_BLOCK ScoRxStaging[MTK_SCO_RX_QUEUE];
    uint32_t ScoRxEpochs[MTK_SCO_RX_QUEUE];
    MTK_HFP_CVSD_ENCODER ScoEncoder;
    MTK_HFP_CVSD_DECODER ScoDecoder;
    uint32_t ScoDecoderEpoch;
    BOOLEAN ScoDecoderSynchronized;
    WDFINTERRUPT WakeInterrupt;
    // A radio may be told about a GSIV 442 wake.
    volatile LONG WakeInterruptReady;
    // CONN is up, so the ISR may deassert GSIV 442 at CONN. Set after a
    // successful start; cleared under the interrupt lock before CONN goes down.
    volatile LONG WakeAckReady;
    // Read by the DIRQL ISR: cached at PrepareHardware, never looked up there.
    MTK_CONN_BOOTSTRAP *Hardware;
    // Always-on INFRACFG_AO+0xF00 (BTCVSD IRQ mask), mapped for the ISR only.
    PULONG ScoIrqMask;
    WDFWAITLOCK WlanStopLock;
    CM_PARTIAL_RESOURCE_DESCRIPTOR WlanIrqResource;
    PKINTERRUPT WlanInterrupt;
    KDPC WlanDpc;
    volatile LONG WlanPending;
    MTK_CONN_WLAN_CLIENT WlanClient;
    ULONGLONG WlanToken;
    BOOLEAN WlanRevoking;
    BOOLEAN WlanUnsafe;
    BOOLEAN WlanFirmwareReset;
    // An unquiesced DMA engine or a failed firmware boot requires a CONN
    // reset after the remaining leases drain.
    BOOLEAN ResetPending;
    ULONG Resets;
    // Start attempt in progress, whether its versioned marker is writable.
    BOOLEAN Attempt;
    BOOLEAN AttemptVersioned;
    ULONG Stage;
} CONN_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONN_DEVICE, ConnDevice)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ConnAddDevice;
EVT_WDF_DRIVER_UNLOAD ConnUnload;
EVT_WDF_DEVICE_PREPARE_HARDWARE ConnPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ConnReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ConnD0Entry;
EVT_WDF_DEVICE_D0_EXIT ConnD0Exit;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED ConnD0ExitPreInterruptsDisabled;
EVT_WDF_DEVICE_SURPRISE_REMOVAL ConnSurpriseRemoval;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED ConnD0EntryPostInterruptsEnabled;
EVT_WDF_TIMER ConnPrmReadyTimer;
EVT_WDF_INTERRUPT_ISR ConnScoInterrupt;
EVT_WDF_INTERRUPT_ISR ConnWakeInterrupt;
KSERVICE_ROUTINE ConnWlanInterrupt;
static KDEFERRED_ROUTINE ConnWlanDpc;
static KDEFERRED_ROUTINE ConnRadioWakeDpc;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS ConnQueryRelations;
EVT_WDF_IO_TARGET_QUERY_REMOVE ConnProviderQueryRemove;
EVT_WDF_IO_TARGET_REMOVE_COMPLETE ConnProviderRemoved;

static VOID ConnPublishInterruptReady(WDFINTERRUPT Interrupt, volatile LONG *Ready, BOOLEAN Value)
{
    if (Interrupt) {
        WdfInterruptAcquireLock(Interrupt);
    }
    KeMemoryBarrier();
    InterlockedExchange(Ready, Value ? 1 : 0);
    KeMemoryBarrier();
    if (Interrupt) {
        WdfInterruptReleaseLock(Interrupt);
    }
}

static BOOLEAN ConnSetScoGate(const CONN_DEVICE *Context, BOOLEAN Open, BOOLEAN *Changed);

static NTSTATUS ConnStopScoLocked(CONN_DEVICE *Context, BOOLEAN Mask)
{
    BOOLEAN Changed;
    NTSTATUS Status = STATUS_SUCCESS;
    if (Context->ScoToken && Mask && !ConnSetScoGate(Context, FALSE, &Changed))
        Status = STATUS_IO_DEVICE_ERROR;
    Context->ScoToken = 0;
    Context->ScoPcmMode = FALSE;
    MtkScoStreamStop(&Context->ScoStream);
    return Status;
}

static NTSTATUS ConnQuiesceSco(CONN_DEVICE *Context, BOOLEAN Mask)
{
    if (Context->ScoInterrupt) WdfInterruptAcquireLock(Context->ScoInterrupt);
    InterlockedExchange(&Context->ScoInterruptReady, 0);
    NTSTATUS Status = ConnStopScoLocked(Context, Mask);
    if (Context->ScoInterrupt) WdfInterruptReleaseLock(Context->ScoInterrupt);
    return Status;
}

static VOID ConnSetScoInterruptReady(CONN_DEVICE *Context, BOOLEAN Ready)
{
    if (Ready) ConnPublishInterruptReady(Context->ScoInterrupt, &Context->ScoInterruptReady, TRUE);
    else (void)ConnQuiesceSco(Context, FALSE);
}

static VOID ConnSetWakeInterruptReady(CONN_DEVICE *Context,BOOLEAN Ready)
{
    ConnPublishInterruptReady(Context->WakeInterrupt, &Context->WakeInterruptReady,
                              Context->WakeInterrupt ? Ready : FALSE);
}

/* Clearing takes the GSIV 442 lock, so no ISR still writes CONN once this
 * returns: call it before anything powers CONN down. */
static VOID ConnSetWakeAckReady(CONN_DEVICE *Context, BOOLEAN Ready)
{
    if (!Ready && !InterlockedCompareExchange(&Context->WakeAckReady, 0, 0)) return;
    ConnPublishInterruptReady(Context->WakeInterrupt, &Context->WakeAckReady,
                              Context->WakeInterrupt ? Ready : FALSE);
}

static NTSTATUS ExactStatus(NTSTATUS Status)
{
    return Status != STATUS_SUCCESS && NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
}

static CONN_DRIVER *DriverFor(WDFDEVICE Device)
{
    return ConnDriver(WdfDeviceGetDriver(Device));
}

/*
 * Start attempt marker and start record, all REG_DWORD values under the
 * device's "Device Parameters" key
 * (HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA6796\<instance>):
 *   MtkConnAttemptVersion  packed DriverVer when this attempt starts
 *   MtkConnAttempt  0x100 | MTK_CONN_STAGE while a start stage runs
 *   MtkConnStage    stage where the last start ended (Started on success)
 *   MtkConnStatus   its NTSTATUS
 *   MtkConnDetail   one stage-specific value
 * The marker is written and flushed before each stage and deleted when the
 * attempt returns, on success or failure. The stop that unwinds a failed
 * start is marked too, as 0x100 | MtkConnStageStop | failed stage << 16, in
 * MtkConnStart, in ConnStart and in the D0Exit that follows a start whose
 * stops failed. A marker that survives a reset
 * names a stage that never returned (hang or bugcheck). A marker from this
 * driver version refuses the start before hardware access. A valid marker
 * from an older version gets one retry, but first its new version and the
 * full original marker (including the unwinding stage in its upper bits)
 * are both written and flushed. Another crash in the new version blocks it.
 * Before the SYSTEM hive is attached to its file no flush reaches the disk:
 * PrepareHardware then runs without a marker (it touches no CONN register)
 * and every CONN register access waits for the hive (ConnHiveCheck).
 */
#ifndef MTK_CONN_ATTEMPT_VERSION
#error MTK_CONN_ATTEMPT_VERSION must match the INF DriverVer
#endif
static const WCHAR ConnAttemptName[] = L"MtkConnAttempt";
static const WCHAR ConnAttemptVersionName[] = L"MtkConnAttemptVersion";

static NTSTATUS ConnRecordKey(PDEVICE_OBJECT Pdo, ULONG Access, HANDLE *Key)
{
    *Key = NULL;
    if (!Pdo || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    return IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, Access, Key);
}

/* A malformed marker always refuses. Only a valid older-version marker may
 * be rearmed; the marker from this exact package still prevents a crash
 * loop until an operator diagnoses it or another package is installed.
 * Without a durable hive the rearm could not persist: it is left to
 * ConnHiveCheck, which repeats this check before any CONN register access. */
static NTSTATUS ConnAttemptBegin(PDEVICE_OBJECT Pdo, BOOLEAN Durable, ULONG *Previous)
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    } Value;
    UNICODE_STRING Name;
    HANDLE Key;
    ULONG Length = 0;
    *Previous = 0;
    if (!NT_SUCCESS(ConnRecordKey(Pdo, KEY_QUERY_VALUE, &Key))) {
        return STATUS_DEVICE_NOT_READY;
    }
    RtlInitUnicodeString(&Name, ConnAttemptName);
    NTSTATUS Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Value, sizeof(Value), &Length);
    if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
        ZwClose(Key);
        return STATUS_SUCCESS;
    }
    *Previous = NT_SUCCESS(Status) && Value.Info.Type == REG_DWORD && Value.Info.DataLength == sizeof(ULONG) ?
                *(const ULONG *)Value.Info.Data : MAXULONG;
    if (!*Previous) {
        ZwClose(Key);
        return STATUS_SUCCESS;
    }
    ULONG Stage = *Previous & 0xffU;
    ULONG FailedStage = *Previous >> 16;
    if ((*Previous & 0xff00ff00U) != 0x100U ||
        Stage >= MtkConnStageCount || FailedStage >= MtkConnStageCount ||
        (Stage != MtkConnStageStop && FailedStage != 0)) {
        ZwClose(Key);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlInitUnicodeString(&Name, ConnAttemptVersionName);
    Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Value, sizeof(Value), &Length);
    BOOLEAN Older = Status == STATUS_OBJECT_NAME_NOT_FOUND ||
                    (NT_SUCCESS(Status) && Value.Info.Type == REG_DWORD &&
                     Value.Info.DataLength == sizeof(ULONG) &&
                     *(const ULONG *)Value.Info.Data < MTK_CONN_ATTEMPT_VERSION);
    ZwClose(Key);
    if (!Older) return STATUS_DEVICE_NOT_READY;
    if (!Durable) return STATUS_SUCCESS;
    if (!NT_SUCCESS(ConnRecordKey(Pdo, KEY_SET_VALUE, &Key))) return STATUS_DEVICE_NOT_READY;
    ULONG Version = MTK_CONN_ATTEMPT_VERSION;
    RtlInitUnicodeString(&Name, ConnAttemptVersionName);
    Status = ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Version, sizeof(Version));
    if (NT_SUCCESS(Status)) Status = ZwFlushKey(Key);
    RtlInitUnicodeString(&Name, ConnAttemptName);
    if (NT_SUCCESS(Status)) {
        Status = ZwSetValueKey(Key, &Name, 0, REG_DWORD, Previous, sizeof(*Previous));
        if (NT_SUCCESS(Status)) Status = ZwFlushKey(Key);
    }
    ZwClose(Key);
    return NT_SUCCESS(Status) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static BOOLEAN ConnAttemptStage(PDEVICE_OBJECT Pdo, ULONG Stage)
{
    UNICODE_STRING Name;
    HANDLE Key;
    ULONG Value = 0x100U | Stage;
    if (!NT_SUCCESS(ConnRecordKey(Pdo, KEY_SET_VALUE, &Key))) {
        return FALSE;
    }
    RtlInitUnicodeString(&Name, ConnAttemptName);
    NTSTATUS Status = ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Value, sizeof(Value));
    if (NT_SUCCESS(Status)) Status = ZwFlushKey(Key);
    ZwClose(Key);
    return NT_SUCCESS(Status);
}

static VOID ConnRecordDword(HANDLE Key, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING ValueName;
    RtlInitUnicodeString(&ValueName, Name);
    NTSTATUS Status = ZwSetValueKey(Key, &ValueName, 0, REG_DWORD, &Value, sizeof(Value));
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkConn: diagnostic registry write failed 0x%08lx\n", (ULONG)Status);
    }
}

static VOID ConnAttemptEnd(PDEVICE_OBJECT Pdo)
{
    UNICODE_STRING Name;
    HANDLE Key;
    NTSTATUS Open = ConnRecordKey(Pdo, KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Open)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkConn: guard close registry open failed 0x%08lx\n", (ULONG)Open);
        return;
    }
    RtlInitUnicodeString(&Name, ConnAttemptName);
    NTSTATUS Delete = ZwDeleteValueKey(Key, &Name);
    ConnRecordDword(Key, L"MtkConnGuardDeleteStatus", (ULONG)Delete);
    // Pending means the marker flush was not run or its result was not saved.
    ConnRecordDword(Key, L"MtkConnGuardFlushStatus", (ULONG)STATUS_PENDING);
    NTSTATUS Flush = NT_SUCCESS(Delete) ? ZwFlushKey(Key) : STATUS_PENDING;
    if (NT_SUCCESS(Delete)) {
        ConnRecordDword(Key, L"MtkConnGuardFlushStatus", (ULONG)Flush);
    }
    // On failed delete the guard still exists, so persisting the error is
    // safe. Never retry a failed marker flush from the diagnostic path.
    NTSTATUS LogFlush = !NT_SUCCESS(Delete) ? ZwFlushKey(Key) : STATUS_PENDING;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,
               Delete == STATUS_SUCCESS && Flush == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "MtkConn: guard close delete 0x%08lx flush 0x%08lx log-flush 0x%08lx\n",
               (ULONG)Delete, (ULONG)Flush, (ULONG)LogFlush);
    ZwClose(Key);
}

static VOID ConnRecordStart(PDEVICE_OBJECT Pdo, ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    static const WCHAR *const Names[] = {L"MtkConnStage", L"MtkConnStatus", L"MtkConnDetail"};
    ULONG Values[] = {Stage, (ULONG)Status, Detail};
    HANDLE Key;
    if (NT_SUCCESS(ConnRecordKey(Pdo, KEY_SET_VALUE, &Key))) {
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(Names); ++Index) {
            UNICODE_STRING Name;
            RtlInitUnicodeString(&Name, Names[Index]);
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Values[Index], sizeof(ULONG));
        }
        ZwClose(Key);
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "MtkConn: start stage %lu status 0x%08lx detail 0x%08lx\n", Stage, (ULONG)Status, Detail);
}

static VOID ConnRecordAcpiReady(WDFDEVICE Device, NTSTATUS Status)
{
    HANDLE Key;
    if (NT_SUCCESS(ConnRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, L"MtkConnAcpiReadyStatus");
        (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Status, sizeof(Status));
        ZwClose(Key);
    }
}

static VOID ConnInvalidateAcpiReadyLocked(WDFDEVICE Device, CONN_DEVICE *Context, BOOLEAN NewStart)
{
    if (NewStart || Context->AcpiReadyConfirmed) ConnRecordAcpiReady(Device, STATUS_DEVICE_NOT_READY);
    Context->AcpiReadyConfirmed = FALSE;
}

static VOID ConnMark(WDFDEVICE Device, ULONG Stage)
{
    CONN_DEVICE *Context = ConnDevice(Device);
    ULONG Marker = Stage;
    if (Stage == MtkConnStageStop) {
        // An unwinding stop keeps the failed stage for the record and names
        // both in the marker.
        Marker |= Context->Stage << 16;
    } else {
        Context->Stage = Stage;
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "MtkConn: step %lu current %lu guard 0x%08lx\n", Stage, Context->Stage, Marker);
    if (Context->Attempt && Context->AttemptVersioned &&
        !ConnAttemptStage(WdfDeviceWdmGetPhysicalDevice(Device), Marker)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkConn: guard step 0x%08lx persistence failed\n", Marker);
    }
}

static VOID ConnProgress(PVOID Device, ULONG Stage)
{
    ConnMark((WDFDEVICE)Device, Stage);
}

/* Stage 2 detail codes leave resource counts and GSIVs unambiguous. */
enum {
    ConnGuardOpen = 0x10001,
    ConnGuardVersion,
    ConnGuardMarker,
    ConnGuardFlush
};

static NTSTATUS ConnAttemptArm(WDFDEVICE Device, ULONG Stage, BOOLEAN VersionFlushed, ULONG *Detail)
{
    CONN_DEVICE *Context = ConnDevice(Device);
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    Context->Attempt = FALSE;
    Context->AttemptVersioned = FALSE;
    ULONG Marker = 0x100U | (Stage == MtkConnStageStop ? Stage | (Context->Stage << 16) : Stage);
    *Detail = ConnGuardOpen;
    HANDLE Key;
    NTSTATUS Status = ConnRecordKey(Pdo, KEY_SET_VALUE, &Key);
    if (Status != STATUS_SUCCESS) return Status;

    UNICODE_STRING Name;
    if (!VersionFlushed) {
        *Detail = ConnGuardVersion;
        ULONG Version = MTK_CONN_ATTEMPT_VERSION;
        RtlInitUnicodeString(&Name, ConnAttemptVersionName);
        Status = ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Version, sizeof(Version));
    }
    if (Status == STATUS_SUCCESS) {
        *Detail = ConnGuardMarker;
        RtlInitUnicodeString(&Name, ConnAttemptName);
        Status = ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Marker, sizeof(Marker));
    }
    if (Status == STATUS_SUCCESS) {
        /* Both writes use one handle and one synchronous hive flush. No
           hardware access until the pair is durable. Prior-version rearm
           still flushes its previous marker before it reaches this point. */
        *Detail = ConnGuardFlush;
        Status = ZwFlushKey(Key);
    }
    ZwClose(Key);
    if (Status != STATUS_SUCCESS) return Status;

    *Detail = 0;
    Context->Attempt = Context->AttemptVersioned = TRUE;
    if (Stage != MtkConnStageStop) Context->Stage = Stage;
    return STATUS_SUCCESS;
}

static BOOLEAN ConnAttemptOpen(WDFDEVICE Device, ULONG Stage, BOOLEAN VersionFlushed)
{
    ULONG Detail;
    return ConnAttemptArm(Device, Stage, VersionFlushed, &Detail) == STATUS_SUCCESS;
}

/* Record how the attempt ended and delete its marker. A failure records the
 * current stage; Done records a completed start. The record is written
 * before the delete, whose flush also persists it. */
static VOID ConnAttemptClose(WDFDEVICE Device, NTSTATUS Status, ULONG Detail, BOOLEAN Done)
{
    CONN_DEVICE *Context = ConnDevice(Device);
    if (!Context->Attempt) {
        return;
    }
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    if (Status != STATUS_SUCCESS) {
        ConnRecordStart(Pdo, Context->Stage, Status, Detail);
    } else if (Done) {
        ConnRecordStart(Pdo, MtkConnStageStarted, Status, Detail);
        Context->Stage = MtkConnStageStarted;
    }
    Context->Attempt = FALSE;
    if (Context->AttemptVersioned) ConnAttemptEnd(Pdo);
    Context->AttemptVersioned = FALSE;
}

typedef enum { ConnHiveWaiting, ConnHiveDurable, ConnHiveRefused } CONN_HIVE_STATE;

/* Whether CONN registers may be touched under a durable marker. After a
 * PrepareHardware without one, the first check that finds the hive on disk
 * repeats the marker check, which may now rearm an older-version marker. */
static CONN_HIVE_STATE ConnHiveCheck(WDFDEVICE Device)
{
    CONN_DEVICE *Context = ConnDevice(Device);
    if (!Context->HiveWait) return ConnHiveDurable;
    if (!CONN_HIVE_READY()) return ConnHiveWaiting;
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    ULONG Previous;
    NTSTATUS Status = ConnAttemptBegin(Pdo, TRUE, &Previous);
    if (Status != STATUS_SUCCESS) {
        ConnRecordStart(Pdo, MtkConnStageInterrupted, Status, Previous);
        return ConnHiveRefused;
    }
    Context->HiveWait = FALSE;
    return ConnHiveDurable;
}

/* Called with the driver lock held. A resource or provider removal revokes
 * future access before unmapping, without waiting for the client to detach. */
static BOOLEAN ProvidersAvailable(const CONN_DEVICE *Context)
{
    return Context->OwnsHardware && !Context->SurpriseRemoved &&
           !Context->ProviderLost && !Context->Closing &&
           Context->Providers[ConnSoc] && Context->Providers[ConnGpio];
}

static NTSTATUS BtifAvailable(WDFDEVICE Device, const CONN_DRIVER *Driver, const CONN_DEVICE *Context)
{
    if (Context->SurpriseRemoved || Context->ProviderLost || Context->Closing) {
        return STATUS_DEVICE_REMOVED;
    }
    return Driver->Owner == Device && Context->Ready ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static VOID NTAPI BtifInterfaceReference(PVOID Context)
{
    WdfObjectReference((WDFDEVICE)Context);
}

static VOID NTAPI BtifInterfaceDereference(PVOID Context)
{
    WdfObjectDereference((WDFDEVICE)Context);
}

/* Stable collector reason values (not an interface status contract). */
typedef enum {
    ConnLeaseRemoved = 1, ConnLeaseOwner, ConnLeaseNotReady, ConnLeaseAlreadyHeld,
    ConnLeaseExhausted, ConnLeaseBtClock, ConnLeaseWlanDmaUnsafe, ConnLeaseWlanWindow,
    ConnLeaseWlanEmi, ConnLeaseWlanAdie, ConnLeaseWlanIrq, ConnLeaseWlanFirmwareReset
} CONN_LEASE_REASON;

/* Called with Driver->Lock held, only when BtifAvailable has failed. */
static CONN_LEASE_REASON ConnLeaseAvailabilityReason(WDFDEVICE Device,
    const CONN_DRIVER *Driver, const CONN_DEVICE *Context)
{
    if (Context->SurpriseRemoved || Context->ProviderLost || Context->Closing)
        return ConnLeaseRemoved;
    return Driver->Owner != Device ? ConnLeaseOwner : ConnLeaseNotReady;
}

/* Snapshot reason under the driver lock; registry I/O must be outside it.
   Keep last failure even when a later Acquire succeeds. */
static VOID ConnRecordLeaseFailure(WDFDEVICE Device, BOOLEAN Wlan,
    CONN_LEASE_REASON Reason, NTSTATUS Status, ULONG Uptime)
{
    HANDLE Key;
    if (ConnRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key) != STATUS_SUCCESS)
        return;
    ConnRecordDword(Key, Wlan ? L"MtkConnWlanLeaseStatus" : L"MtkConnBtLeaseStatus", (ULONG)Status);
    ConnRecordDword(Key, Wlan ? L"MtkConnWlanLeaseUptimeDetail" : L"MtkConnBtLeaseUptimeDetail", Uptime);
    ConnRecordDword(Key, Wlan ? L"MtkConnWlanLeaseReason" : L"MtkConnBtLeaseReason", (ULONG)Reason);
    ZwClose(Key);
}

static VOID ConnResetIdle(WDFDEVICE Device);

static NTSTATUS NTAPI BtifAcquire(PVOID InterfaceContext, PULONGLONG Token)
{
    if (!Token || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Token = 0;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    ConnResetIdle(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    CONN_DEVICE *Context = ConnDevice(Device);
    NTSTATUS Status = BtifAvailable(Device, Driver, Context);
    CONN_LEASE_REASON Reason = ConnLeaseBtClock;
    if (Status != STATUS_SUCCESS) {
        Reason = ConnLeaseAvailabilityReason(Device, Driver, Context);
    } else if (Driver->BtifToken) {
        Reason = ConnLeaseAlreadyHeld;
        Status = STATUS_DEVICE_BUSY;
    } else if (Driver->LastBtifToken == (ULONGLONG)-1) {
        Reason = ConnLeaseExhausted;
        Status = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        Status = MtkConnEnableBtifClock(&Driver->Hardware);
        if (Status == STATUS_SUCCESS) *Token = Driver->BtifToken = ++Driver->LastBtifToken;
    }
    ULONGLONG Counter;
    ULONG Uptime = Status == STATUS_SUCCESS ? 0 : (ULONG)(KeQueryInterruptTimePrecise(&Counter) / 10000U);
    WdfWaitLockRelease(Driver->Lock);
    if (Status != STATUS_SUCCESS) ConnRecordLeaseFailure(Device, FALSE, Reason, Status, Uptime);
    return Status;
}

static NTSTATUS NTAPI BtifAccess(PVOID InterfaceContext, ULONGLONG Token,
                                MTK_CONN_BTIF_ACCESS *Operation, PVOID OperationContext)
{
    if (!Token || !Operation || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = BtifAvailable(Device, Driver, ConnDevice(Device));
    if (Status == STATUS_SUCCESS) {
        Status = Token == Driver->BtifToken ? Operation(OperationContext) : STATUS_INVALID_PARAMETER;
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI BtifGetAdie(PVOID InterfaceContext, ULONGLONG Token, PULONG Adie)
{
    if (!Adie || !Token || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    *Adie = 0;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = BtifAvailable(Device, Driver, ConnDevice(Device));
    if (Status == STATUS_SUCCESS) {
        if (Token != Driver->BtifToken) Status = STATUS_INVALID_PARAMETER;
        else if (Driver->Hardware.Adie == 0x6631U || Driver->Hardware.Adie == 0x6635U)
            *Adie = Driver->Hardware.Adie;
        else Status = STATUS_DEVICE_NOT_READY;
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static CONN_DEVICE *RadioDevice(MTK_CONN_RADIO_CHANNELS *Channels)
{
    return (CONN_DEVICE *)((PUCHAR)Channels - FIELD_OFFSET(CONN_DEVICE, RadioChannels));
}

static void ConnRadioReceive(MTK_CONN_RADIO_CHANNELS *Channels, unsigned Function,
                             const uint8_t *Data, size_t Bytes)
{
    if (Function >= 32 || !(Channels->Supported & (1UL << Function))) return;
    MtkRadioReceive(Channels, Function, Data, Bytes);
    MtkConnSignalRadioPdos(&RadioDevice(Channels)->RadioPdos, 0);
}

static void ConnRadioFault(MTK_CONN_RADIO_CHANNELS *Channels)
{
    if (!Channels->Online) return;
    MtkRadioStop(Channels);
    MtkConnSignalRadioPdos(&RadioDevice(Channels)->RadioPdos, MTK_RADIO_EVENT_RESET_FAIL);
}

/* Driver lock held, following the same lifetime as the BTIF lease. */
static VOID ConnRadioDetach(CONN_DEVICE *Context)
{
    MTK_CONN_RADIO_CHANNELS *Channels = &Context->RadioChannels;
    BOOLEAN ReleaseFailed = FALSE;
    KIRQL Irql;
    KeAcquireSpinLock(&Context->RadioWakeLock, &Irql);
    Context->RadioWake = NULL;
    Context->RadioWakeContext = NULL;
    KeReleaseSpinLock(&Context->RadioWakeLock, Irql);
    if (Channels->Online) {
        /* A queued function-on never reached WMT. Undo its board preparation
         * before Stop turns it into an ambiguous reset result. Posted and
         * acknowledged functions retain their resources until CONN stops. */
        for (ULONG Index = 0; Index < MTK_CONN_RADIO_COUNT; ++Index) {
            MTK_RADIO_CHANNEL *Lane = &Channels->Lanes[Index];
            if (Lane->Job != MtkRadioQueued || Lane->Operation != MtkRadioFunctionOn ||
                !Lane->File) continue;
            MTK_CONN_RADIO_HANDLE Handle = Lane->Handle;
            if (MtkRadioCancel(Channels, Lane->File, &Handle, Lane->Ticket) == MtkRadioBusy &&
                MtkConnReleaseRadioFunction(Context->Hardware, Handle.Function) != STATUS_SUCCESS)
                ReleaseFailed = TRUE;
        }
        MtkRadioStop(Channels);
        if (ReleaseFailed) Channels->NeedsReset = TRUE;
        MtkConnSignalRadioPdos(&Context->RadioPdos, MTK_RADIO_EVENT_STOPPING);
    }
}

static bool ConnRadioReply(MTK_CONN_RADIO_CHANNELS *Channels, uint64_t Ticket, bool Accepted)
{
    if (!MtkRadioControlReply(Channels, Ticket, Accepted)) return false;
    for (unsigned Index = 0; Index < MTK_CONN_RADIO_COUNT; ++Index) {
        const MTK_RADIO_CHANNEL *Lane = &Channels->Lanes[Index];
        if (Lane->Ticket != Ticket || Lane->Job != MtkRadioDone) continue;
        if ((Accepted && Lane->Operation == MtkRadioFunctionOff) ||
            (!Accepted && Lane->Operation == MtkRadioFunctionOn)) {
            if (MtkConnReleaseRadioFunction(RadioDevice(Channels)->Hardware,
                                            Lane->Handle.Function) != STATUS_SUCCESS) {
                ConnRadioFault(Channels);
                return false;
            }
        }
        break;
    }
    return true;
}

static VOID ReleaseInterface(INTERFACE *Interface);

/* The caller holds the owner lock. */
static NTSTATUS BtifRadioBindStatus(WDFDEVICE Device, CONN_DRIVER *Driver,
                                   CONN_DEVICE *Context, ULONGLONG Token)
{
    if (Driver->Owner != Device || Driver->BtifToken != Token)
        return STATUS_INVALID_PARAMETER;
    NTSTATUS Status = BtifAvailable(Device, Driver, Context);
    if (Status != STATUS_SUCCESS)
        return Status;

    const MTK_CONN_RADIO_CHANNELS *Channels = &Context->RadioChannels;
    if (!Context->BtifSession ||
        (Channels->NeedsReset && Context->RadioMcuSession == Context->BtifSession))
        return STATUS_DEVICE_NOT_READY;
    return Channels->Online ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}

static NTSTATUS NTAPI BtifBindRadio(PVOID InterfaceContext, ULONGLONG Token,
    MTK_CONN_BTIF_RADIO_WAKE *Wake, PVOID WakeContext, MTK_CONN_BTIF_RADIO *Radio)
{
    if (!Token || (Radio && (!Wake || !WakeContext)) || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Radio) RtlZeroMemory(Radio, sizeof(*Radio));
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    MTK_CONN_BOOTSTRAP *Hardware = &Driver->Hardware;
    WDFIOTARGET Gpio = NULL;
    MTK_GPS_LNA_INTERFACE Lna = {0};
    NTSTATUS LnaStatus = STATUS_NOT_SUPPORTED;

    WdfWaitLockAcquire(Driver->Lock, NULL);
    if (!Radio) {
        const BOOLEAN Owned = Driver->Owner == Device && Driver->BtifToken == Token;
        if (Owned) ConnRadioDetach(Context);
        WdfWaitLockRelease(Driver->Lock);
        return Owned ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    }

    NTSTATUS Status = BtifRadioBindStatus(Device, Driver, Context, Token);
    const ULONG Gps = (1UL << MTK_CONN_RADIO_GPS) | (1UL << MTK_CONN_RADIO_GPS_L5);
    if (Status == STATUS_SUCCESS && Hardware->GpsEmiProtected &&
        (Hardware->RadioAvailable & (1UL << MTK_CONN_RADIO_FM)) &&
        !(Hardware->RadioAvailable & Gps) && Context->Targets[ConnGpio]) {
        // Retry a failed start-time query without holding the owner lock.
        // Pin this target until the query and the post-query checks complete.
        const ULONGLONG Session = Context->BtifSession;
        Gpio = Context->Targets[ConnGpio];
        WdfObjectReference(Gpio);
        WdfWaitLockRelease(Driver->Lock);
        LnaStatus = WdfIoTargetQueryForInterface(Gpio, &GUID_MTK_GPS_LNA_INTERFACE_V1,
            &Lna.Header, sizeof(Lna), MTK_GPS_LNA_INTERFACE_VERSION, NULL);
        WdfWaitLockAcquire(Driver->Lock, NULL);

        Status = BtifRadioBindStatus(Device, Driver, Context, Token);
        if (Status == STATUS_SUCCESS &&
            (Context->BtifSession != Session || Context->Targets[ConnGpio] != Gpio))
            Status = STATUS_DEVICE_NOT_READY;
        if (Status == STATUS_SUCCESS && LnaStatus == STATUS_SUCCESS)
            MtkConnAttachGpsLna(Hardware, &Lna);
    }

    if (Status == STATUS_SUCCESS) {
        MTK_CONN_RADIO_CHANNELS *Channels = &Context->RadioChannels;
        if (MtkRadioStart(Channels, Hardware->RadioAvailable & ~Hardware->RadioUsers) != MtkRadioOk) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            Context->RadioMcuSession = Context->BtifSession;
            KIRQL Irql;
            KeAcquireSpinLock(&Context->RadioWakeLock, &Irql);
            Context->RadioWake = Wake;
            Context->RadioWakeContext = WakeContext;
            KeReleaseSpinLock(&Context->RadioWakeLock, Irql);
            *Radio = (MTK_CONN_BTIF_RADIO){Channels, MtkRadioNextTx, MtkRadioTxPosted,
                                           ConnRadioReply, ConnRadioReceive, ConnRadioFault};
            MtkConnSignalRadioPdos(&Context->RadioPdos, MTK_RADIO_EVENT_RESET_END);
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    if (LnaStatus == STATUS_SUCCESS) ReleaseInterface(&Lna.Header);
    if (Gpio) WdfObjectDereference(Gpio);
    return Status;
}

static NTSTATUS NTAPI BtifRelease(PVOID InterfaceContext, ULONGLONG Token, BOOLEAN Quiesced)
{
    if (!Token || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = STATUS_INVALID_PARAMETER;
    if (Driver->Owner == Device && Token == Driver->BtifToken) {
        ConnRadioDetach(Context);
        Driver->BtifToken = 0;
        Status = BtifAvailable(Device, Driver, Context);
        BOOLEAN Accessible = Status == STATUS_SUCCESS;
        if (Context->ScoInterrupt) {
            WdfInterruptAcquireLock(Context->ScoInterrupt);
            NTSTATUS ScoStatus = ConnStopScoLocked(Context, Accessible);
            WdfInterruptReleaseLock(Context->ScoInterrupt);
            if (Status == STATUS_SUCCESS && ScoStatus != STATUS_SUCCESS) Status = ScoStatus;
        }
        if (!Quiesced) {
            // CONN stays up until it stops (ConnResetIdle or D0Exit), so
            // GSIV 442 is still deasserted (WakeAckReady); only the radio
            // delivery stops.
            Context->Ready = FALSE;
            Context->ResetPending = TRUE;
            ConnSetScoInterruptReady(Context, FALSE);
            ConnSetWakeInterruptReady(Context, FALSE);
        } else if (Accessible) {
            NTSTATUS ClockStatus = MtkConnRestoreBtifClock(&Driver->Hardware);
            if (Status == STATUS_SUCCESS) Status = ClockStatus;
        }
    } else if (Context->SurpriseRemoved || Context->ProviderLost || Context->Closing) {
        Status = STATUS_DEVICE_REMOVED;
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI BtifClaimSession(PVOID InterfaceContext, ULONGLONG Token,
                                      PULONGLONG Session, BOOLEAN *Fresh)
{
    if (!Session || !Fresh || !Token || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Session = 0;
    *Fresh = FALSE;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = BtifAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        if (Driver->BtifToken == Token) {
            if (!Context->BtifSession) {
                Context->BtifSession = Token;
                *Fresh = TRUE;
            }
            *Session = Context->BtifSession;
        } else {
            Status = STATUS_INVALID_PARAMETER;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

/* All WLAN lease operations except the ISR and DPC use the driver lock. */
static NTSTATUS CheckWlanLease(WDFDEVICE Device, CONN_DRIVER *Driver, CONN_DEVICE *Context)
{
    NTSTATUS Status = BtifAvailable(Device, Driver, Context);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    return Context->WlanUnsafe || Context->WlanFirmwareReset ?
        STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
}

static NTSTATUS NTAPI WlanAcquire(PVOID InterfaceContext, const MTK_CONN_WLAN_CLIENT *Client,
    PULONGLONG Token, MTK_CONN_WLAN_LEASE *Lease)
{
    if (!Token || !Lease || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Token = 0;
    ULONG Size = Lease->Size;
    RtlZeroMemory(Lease, sizeof(*Lease));
    if (Size != sizeof(*Lease) || !Client || !Client->Context || !Client->Reference ||
        !Client->Dereference || !Client->Revoke || !Client->Interrupt) {
        return STATUS_INVALID_PARAMETER;
    }

    WDFDEVICE Device = InterfaceContext;
    CONN_DEVICE *Context = ConnDevice(Device);
    CONN_DRIVER *Driver = DriverFor(Device);
    ConnResetIdle(Device);
    Client->Reference(Client->Context);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = BtifAvailable(Device, Driver, Context);
    CONN_LEASE_REASON Reason = ConnLeaseNotReady;
    if (Status != STATUS_SUCCESS) {
        Reason = ConnLeaseAvailabilityReason(Device, Driver, Context);
    } else if (Context->WlanUnsafe) {
        Reason = ConnLeaseWlanDmaUnsafe;
        Status = STATUS_DEVICE_NOT_READY;
    } else if (Context->WlanFirmwareReset) {
        Reason = ConnLeaseWlanFirmwareReset;
        Status = STATUS_DEVICE_NOT_READY;
    } else {
        MTK_CONN_BOOTSTRAP *Hardware = &Driver->Hardware;
        if (Context->WlanToken) {
            Reason = ConnLeaseAlreadyHeld;
            Status = STATUS_DEVICE_BUSY;
        } else if (Driver->LastWlanToken == (ULONGLONG)-1) {
            Reason = ConnLeaseExhausted;
            Status = STATUS_INSUFFICIENT_RESOURCES;
        } else if (!Hardware->Window || !Hardware->Emi ||
                   (Hardware->Adie != 0x6631U && Hardware->Adie != 0x6635U) ||
                   Context->WlanIrqResource.Type != CmResourceTypeInterrupt) {
            Reason = !Hardware->Window ? ConnLeaseWlanWindow :
                !Hardware->Emi ? ConnLeaseWlanEmi :
                (Hardware->Adie != 0x6631U && Hardware->Adie != 0x6635U) ?
                    ConnLeaseWlanAdie : ConnLeaseWlanIrq;
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Context->WlanClient = *Client;
            *Token = Context->WlanToken = ++Driver->LastWlanToken;
            *Lease = (MTK_CONN_WLAN_LEASE){sizeof(*Lease), Hardware->Adie, Hardware->Window,
                0x100000U, MTK_CONN_WLAN_EMI_FIRST, MTK_CONN_WLAN_EMI_END - MTK_CONN_WLAN_EMI_FIRST};
        }
    }
    ULONGLONG Counter;
    ULONG Uptime = Status == STATUS_SUCCESS ? 0 : (ULONG)(KeQueryInterruptTimePrecise(&Counter) / 10000U);
    WdfWaitLockRelease(Driver->Lock);
    if (Status != STATUS_SUCCESS) {
        ConnRecordLeaseFailure(Device, TRUE, Reason, Status, Uptime);
        Client->Dereference(Client->Context);
    }
    return Status;
}

static NTSTATUS NTAPI WlanEmiWrite(PVOID InterfaceContext, ULONGLONG Token, ULONG Offset,
    const VOID *Data, ULONG Bytes)
{
    if (!Token || !Data || !Bytes || Offset < MTK_CONN_WLAN_EMI_FIRST ||
        Offset >= MTK_CONN_WLAN_EMI_END || Bytes > MTK_CONN_WLAN_EMI_END - Offset ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }

    WDFDEVICE Device = InterfaceContext;
    CONN_DEVICE *Context = ConnDevice(Device);
    CONN_DRIVER *Driver = DriverFor(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = CheckWlanLease(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        if (Token == Context->WlanToken) {
            RtlCopyMemory(Driver->Hardware.Emi + Offset, Data, Bytes);
            KeMemoryBarrier();
        } else {
            Status = STATUS_INVALID_PARAMETER;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

/* Never connect GSIV 441 until the WLAN client already owns WFDMA.
 * IoConnectInterruptEx returns the actual result to the lease holder. */
static NTSTATUS WlanConnect(WDFDEVICE Device, CONN_DEVICE *Context)
{
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *Resource = &Context->WlanIrqResource;
    KIRQL Irql = (KIRQL)Resource->u.Interrupt.Level;
    IO_CONNECT_INTERRUPT_PARAMETERS Connect = {0};
    Connect.Version = CONNECT_FULLY_SPECIFIED;
    Connect.FullySpecified.PhysicalDeviceObject = WdfDeviceWdmGetPhysicalDevice(Device);
    Connect.FullySpecified.InterruptObject = &Context->WlanInterrupt;
    Connect.FullySpecified.ServiceRoutine = ConnWlanInterrupt;
    Connect.FullySpecified.ServiceContext = Context;
    Connect.FullySpecified.Vector = Resource->u.Interrupt.Vector;
    Connect.FullySpecified.Irql = Irql;
    Connect.FullySpecified.SynchronizeIrql = Irql;
    Connect.FullySpecified.ProcessorEnableMask = Resource->u.Interrupt.Affinity;
    Connect.FullySpecified.InterruptMode = LevelSensitive;
    NTSTATUS Status = ExactStatus(IoConnectInterruptEx(&Connect));
    if (Status != STATUS_SUCCESS) {
        Context->WlanInterrupt = NULL;
    }
    return Status;
}

static VOID WlanDisconnect(CONN_DEVICE *Context)
{
    if (Context->WlanInterrupt) {
        IO_DISCONNECT_INTERRUPT_PARAMETERS Disconnect = {0};
        Disconnect.Version = CONNECT_FULLY_SPECIFIED;
        Disconnect.ConnectionContext.InterruptObject = Context->WlanInterrupt;
        IoDisconnectInterruptEx(&Disconnect);
        Context->WlanInterrupt = NULL;
        // The DPC and client interrupt callback take no supplier wait lock.
        KeFlushQueuedDpcs();
        InterlockedExchange(&Context->WlanPending, 0);
    }
}

static NTSTATUS NTAPI WlanSetInterrupt(PVOID InterfaceContext, ULONGLONG Token, BOOLEAN Enable)
{
    if (!Token || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    WDFDEVICE Device = InterfaceContext;
    CONN_DEVICE *Context = ConnDevice(Device);
    CONN_DRIVER *Driver = DriverFor(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = STATUS_INVALID_PARAMETER;
    if (Token == Context->WlanToken) {
        if (!Enable) {
            WlanDisconnect(Context);
            Status = STATUS_SUCCESS;
        } else {
            Status = CheckWlanLease(Device, Driver, Context);
            if (Status == STATUS_SUCCESS && !Context->WlanInterrupt) {
                Status = WlanConnect(Device, Context);
            }
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI WlanRelease(PVOID InterfaceContext, ULONGLONG Token, UCHAR Flags)
{
    const UCHAR DmaStopped = MTK_CONN_WLAN_RELEASE_DMA_STOPPED;
    const UCHAR FirmwareReset = MTK_CONN_WLAN_RELEASE_FW_RESET;

    if (!Token || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (Flags != 0 && Flags != DmaStopped && Flags != (DmaStopped | FirmwareReset))) {
        return STATUS_INVALID_PARAMETER;
    }
    WDFDEVICE Device = InterfaceContext;
    CONN_DEVICE *Context = ConnDevice(Device);
    CONN_DRIVER *Driver = DriverFor(Device);
    MTK_CONN_WLAN_CLIENT Client = {0};
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = STATUS_DEVICE_REMOVED;
    if (Token == Context->WlanToken) {
        WlanDisconnect(Context);
        Context->WlanToken = 0;
        if (!(Flags & DmaStopped)) {
            Context->WlanUnsafe = Context->ResetPending = TRUE;
        }
        if (Flags & FirmwareReset) {
            Context->WlanFirmwareReset = Context->ResetPending = TRUE;
        }
        if (!Context->WlanRevoking) {
            Client = Context->WlanClient;
            RtlZeroMemory(&Context->WlanClient, sizeof(Context->WlanClient));
        }
        Status = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(Driver->Lock);
    if (Client.Dereference) {
        Client.Dereference(Client.Context);
    }
    return Status;
}

static VOID RevokeWlanClient(WDFDEVICE Device, BOOLEAN RegistersAccessible)
{
    CONN_DEVICE *Context = ConnDevice(Device);
    CONN_DRIVER *Driver = DriverFor(Device);
    // Only parent teardown paths take this lock. A client may release
    // its lease while Revoke is waiting for the client's lifecycle lock.
    WdfWaitLockAcquire(Context->WlanStopLock, NULL);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    RegistersAccessible = RegistersAccessible && ProvidersAvailable(Context);
    Context->Ready = FALSE;
    Context->WlanRevoking = Context->WlanToken != 0;
    MTK_CONN_WLAN_CLIENT Client = Context->WlanClient;
    WlanDisconnect(Context);
    WdfWaitLockRelease(Driver->Lock);

    if (Client.Revoke) {
        NTSTATUS Status = Client.Revoke(Client.Context, RegistersAccessible);
        WdfWaitLockAcquire(Driver->Lock, NULL);
        if (Status != STATUS_SUCCESS) Context->WlanUnsafe = Context->ResetPending = TRUE;
        Context->WlanToken = 0;
        Context->WlanRevoking = FALSE;
        RtlZeroMemory(&Context->WlanClient, sizeof(Context->WlanClient));
        WdfWaitLockRelease(Driver->Lock);
        Client.Dereference(Client.Context);
    }
    WdfWaitLockRelease(Context->WlanStopLock);
}

NTSTATUS ConnProviderQueryRemove(WDFIOTARGET Target)
{
    // Orderly provider removal requires stopping its dependent WCN0 first.
    UNREFERENCED_PARAMETER(Target);
    return STATUS_DEVICE_BUSY;
}

VOID ConnProviderRemoved(WDFIOTARGET Target)
{
    WDFDEVICE Device = WdfIoTargetGetDevice(Target);
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);

    WdfWaitLockAcquire(Driver->Lock, NULL);
    BOOLEAN Active = !Context->Closing &&
                     (Target == Context->Targets[ConnSoc] || Target == Context->Targets[ConnGpio]);
    if (Active) {
        Context->Ready = FALSE;
        ConnSetScoInterruptReady(Context, FALSE);
        ConnSetWakeInterruptReady(Context, FALSE);
        ConnSetWakeAckReady(Context, FALSE);
        Context->ProviderLost = TRUE;
        ConnInvalidateAcpiReadyLocked(Device, Context, FALSE);
        ConnRadioDetach(Context);
    }
    WdfWaitLockRelease(Driver->Lock);

    if (Active) {
        RevokeWlanClient(Device, FALSE);
    }
    WdfIoTargetClose(Target);
    if (Active) {
        IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
        WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
    }
}

static NTSTATUS OpenProvider(WDFDEVICE Device, const GUID *Class, CONN_PROVIDER Index)
{
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WDFIOTARGET Target = NULL;
    PWSTR Paths = NULL;
    NTSTATUS Status = IoGetDeviceInterfaces(Class, NULL, 0, &Paths);
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    if (!Paths || !*Paths) {
        Status = STATUS_DEVICE_NOT_READY;
    } else {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, Paths);
        if (Paths[Name.Length / sizeof(WCHAR) + 1]) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            Status = WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, &Target);
            if (Status == STATUS_SUCCESS) {
                WdfWaitLockAcquire(Driver->Lock, NULL);
                Context->Targets[Index] = Target;
                WdfWaitLockRelease(Driver->Lock);

                WDF_IO_TARGET_OPEN_PARAMS Params;
                WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Params, &Name, FILE_READ_ATTRIBUTES);
                Params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
                Params.EvtIoTargetQueryRemove = ConnProviderQueryRemove;
                Params.EvtIoTargetRemoveComplete = ConnProviderRemoved;
                Status = WdfIoTargetOpen(Target, &Params);
            }
        }
    }
    if (Paths) {
        ExFreePool(Paths);
    }
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }

    WdfWaitLockAcquire(Driver->Lock, NULL);
    if (Context->ProviderLost) {
        Status = STATUS_DEVICE_REMOVED;
    } else {
        PDEVICE_OBJECT Pdo = WdfIoTargetWdmGetTargetPhysicalDevice(Target);
        if (!Pdo || Pdo == WdfDeviceWdmGetPhysicalDevice(Device) ||
            Pdo == Context->Providers[1U - Index]) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            ObReferenceObject(Pdo);
            Context->Providers[Index] = Pdo;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static BOOLEAN ConnLevelInterrupt(const CM_PARTIAL_RESOURCE_DESCRIPTOR *Resource)
{
    return Resource && Resource->Type == CmResourceTypeInterrupt &&
           Resource->ShareDisposition == CmResourceShareDeviceExclusive &&
           !(Resource->Flags & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE |
                                CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT));
}

static NTSTATUS MapHardware(MTK_CONN_BOOTSTRAP *Hardware, WDFCMRESLIST Raw, WDFCMRESLIST Translated,
                            const CM_PARTIAL_RESOURCE_DESCRIPTOR **ScoRaw,
                            const CM_PARTIAL_RESOURCE_DESCRIPTOR **ScoTranslated,
                            const CM_PARTIAL_RESOURCE_DESCRIPTOR **WlanRaw,
                            const CM_PARTIAL_RESOURCE_DESCRIPTOR **WlanTranslated,
                            const CM_PARTIAL_RESOURCE_DESCRIPTOR **WakeRaw,
                            const CM_PARTIAL_RESOURCE_DESCRIPTOR **WakeTranslated)
{
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawWindow = NULL, *RawReset = NULL;
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *Window = NULL, *Reset = NULL;
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawRecord = NULL, *Record = NULL;
    ULONG Count = WdfCmResourceListGetCount(Raw);
    if (ScoRaw) *ScoRaw = NULL;
    if (ScoTranslated) *ScoTranslated = NULL;
    if (WlanRaw) *WlanRaw = NULL;
    if (WlanTranslated) *WlanTranslated = NULL;
    if (WakeRaw) *WakeRaw = NULL;
    if (WakeTranslated) *WakeTranslated = NULL;
    if (!ScoRaw || !ScoTranslated || !WlanRaw || !WlanTranslated || !WakeRaw || !WakeTranslated ||
        (Count != 5 && Count != 6) || Count != WdfCmResourceListGetCount(Translated)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (ULONG Index = 0; Index < Count; ++Index) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *R = WdfCmResourceListGetDescriptor(Raw, Index);
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *T = WdfCmResourceListGetDescriptor(Translated, Index);
        if (!R || !T || R->Type != T->Type) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (R->Type == CmResourceTypeMemory) {
            if (R->u.Memory.Length == sizeof(ULONG) && !RawReset) {
                RawReset = R;
                Reset = T;
            } else if (R->u.Memory.Length == MTK_CONN_EMI_HANDOFF_BYTES && !RawRecord) {
                RawRecord = R;
                Record = T;
            } else if (R->u.Memory.Length == 0x100000U && !RawWindow) {
                RawWindow = R;
                Window = T;
            } else {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            continue;
        }
        if (!ConnLevelInterrupt(R) || !ConnLevelInterrupt(T)) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (R->u.Interrupt.Vector == 439 && !*ScoRaw) {
            *ScoRaw = R;
            *ScoTranslated = T;
        } else if (R->u.Interrupt.Vector == 441 && !*WlanRaw) {
            *WlanRaw = R;
            *WlanTranslated = T;
        } else if (R->u.Interrupt.Vector == 442 && !*WakeRaw) {
            *WakeRaw = R;
            *WakeTranslated = T;
        } else {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    // Firmware with five resources exposes SCO and WLAN but has no BGF wake.
    if (!*ScoRaw || !*WlanRaw || (Count == 6 && !*WakeRaw) || (Count == 5 && *WakeRaw))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    NTSTATUS Status = MtkConnPrepareHardware(Hardware, RawWindow, Window, RawReset, Reset);
    // Without the firmware-validated LK consys EMI there is nothing CONN may
    // DMA into: fail start here rather than power the island at all.
    return Status == STATUS_SUCCESS ? MtkConnReadEmiHandoff(Hardware, RawRecord, Record) : Status;
}

/* The gate register is in INFRACFG_AO, outside the switchable CONN island.
 * Preserve all other bits and verify the requested state. */
static BOOLEAN ConnSetScoGate(const CONN_DEVICE *Context, BOOLEAN Open, BOOLEAN *Changed)
{
    *Changed = FALSE;
    if (!Context->ScoIrqMask) return FALSE;
    ULONG Previous = READ_REGISTER_ULONG(Context->ScoIrqMask);
    if (Previous == MAXULONG) return FALSE;
    ULONG Target = Open ? Previous & ~MTK_CONN_SCO_IRQ_MASK : Previous | MTK_CONN_SCO_IRQ_MASK;
    if (Target == Previous) return TRUE;
    WRITE_REGISTER_ULONG(Context->ScoIrqMask, Target);
    KeMemoryBarrier();
    ULONG Actual = READ_REGISTER_ULONG(Context->ScoIrqMask);
    if (Actual == MAXULONG || ((Actual ^ Target) & MTK_CONN_SCO_IRQ_MASK)) return FALSE;
    *Changed = TRUE;
    return TRUE;
}

static BOOLEAN ConnCloseScoGate(const CONN_DEVICE *Context)
{
    BOOLEAN Changed;
    return ConnSetScoGate(Context, FALSE, &Changed) && Changed;
}

static BOOLEAN ConnIdleScoAcknowledge(volatile ULONG *Control, ULONG Sample)
{
    if (Sample == MAXULONG || Sample == CONN_SCO_BUS_ASLEEP) return FALSE;
    // Stock idle sequence raises TX_UNDERFLOW before clearing the IRQ.
    WRITE_REGISTER_ULONG(Control, Sample | CONN_SCO_CONTROL_TX_UNDERFLOW);
    KeMemoryBarrier();
    ULONG After = READ_REGISTER_ULONG(Control);
    if (After == MAXULONG || After == CONN_SCO_BUS_ASLEEP) return FALSE;
    WRITE_REGISTER_ULONG(Control, After & ~CONN_SCO_CONTROL_CLEAR_MASK);
    KeMemoryBarrier();
    if (!(Sample & CONN_SCO_CONTROL_INTERRUPT)) return FALSE;
    After = READ_REGISTER_ULONG(Control);
    return After != MAXULONG && After != CONN_SCO_BUS_ASLEEP &&
           !(After & CONN_SCO_CONTROL_INTERRUPT);
}

static bool ConnScoOffset(uint32_t Offset, unsigned Width)
{
    if ((Width != 2 && Width != 4) || (Offset & (Width - 1))) return false;
    return (Width == 4 && Offset >= CONN_SCO_REGISTER_FIRST && Offset <= CONN_SCO_CONTROL_OFFSET) ||
           (Offset >= CONN_SCO_SRAM_START && Offset <= CONN_SCO_SRAM_END - Width);
}

static bool ConnScoRead(void *Window, uint32_t Offset, unsigned Width, uint32_t *Value)
{
    if (!ConnScoOffset(Offset, Width)) return false;
    volatile UCHAR *Address = (volatile UCHAR *)Window + Offset;
    *Value = Width == 4 ? READ_REGISTER_ULONG((volatile ULONG *)Address)
                        : READ_REGISTER_USHORT((volatile USHORT *)Address);
    return true;
}

static bool ConnScoWrite(void *Window, uint32_t Offset, unsigned Width, uint32_t Value)
{
    if (!ConnScoOffset(Offset, Width) ||
        (Offset != CONN_SCO_CONTROL_OFFSET && Offset < CONN_SCO_SRAM_START)) return false;
    volatile UCHAR *Address = (volatile UCHAR *)Window + Offset;
    if (Width == 4) WRITE_REGISTER_ULONG((volatile ULONG *)Address, Value);
    else WRITE_REGISTER_USHORT((volatile USHORT *)Address, (USHORT)Value);
    return true;
}

/* GSIV 439 is level-triggered. Claim only a verified ACK or gate closure. */
BOOLEAN ConnScoInterrupt(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    UNREFERENCED_PARAMETER(MessageId);
    CONN_DEVICE *Context = ConnDevice(WdfInterruptGetDevice(Interrupt));
    MTK_CONN_BOOTSTRAP *Hardware = Context->Hardware;
    BOOLEAN Released = FALSE;
    if (InterlockedCompareExchange(&Context->ScoInterruptReady, 0, 0) != 0 && Hardware && Hardware->Window) {
        if (Context->ScoToken) {
            MTK_SCO_STREAM_IO Io = {(PVOID)Hardware->Window, ConnScoRead, ConnScoWrite};
            MTK_SCO_INTERRUPT_RESULT Result = MtkScoStreamInterrupt(&Context->ScoStream, &Io);
            if (Result == MtkScoInterruptReleased) return TRUE;
            if (Result == MtkScoInterruptNone) return FALSE;
            (void)ConnStopScoLocked(Context, FALSE);
        } else {
            volatile ULONG *Control = (volatile ULONG *)(Hardware->Window + CONN_SCO_CONTROL_OFFSET);
            Released = ConnIdleScoAcknowledge(Control, READ_REGISTER_ULONG(Control));
        }
    }
    return ConnCloseScoGate(Context) || Released;
}

static NTSTATUS ScoAvailable(WDFDEVICE Device, const CONN_DRIVER *Driver, const CONN_DEVICE *Context)
{
    NTSTATUS Status = BtifAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS && (!Context->ScoInterrupt || !Driver->BtifToken || !Driver->Hardware.Window))
        return STATUS_DEVICE_NOT_READY;
    return Status;
}

// Called with the driver and SCO interrupt locks held.
static NTSTATUS ConnOpenScoLocked(CONN_DRIVER *Driver, CONN_DEVICE *Context,
                                  ULONG Directions, ULONG Codec, BOOLEAN Pcm, PULONGLONG Token)
{
    if (!Context->ScoInterruptReady) return STATUS_DEVICE_NOT_READY;
    if (Context->ScoToken) return STATUS_DEVICE_BUSY;
    if (Driver->LastScoToken == (ULONGLONG)-1) return STATUS_INSUFFICIENT_RESOURCES;

    // Drain a stale epoch with the source gated before publishing a stream.
    BOOLEAN Changed;
    if (!ConnSetScoGate(Context, FALSE, &Changed)) return STATUS_IO_DEVICE_ERROR;
    volatile ULONG *Control = (volatile ULONG *)(Driver->Hardware.Window + CONN_SCO_CONTROL_OFFSET);
    ULONG Sample = READ_REGISTER_ULONG(Control);
    if (Sample == MAXULONG || Sample == CONN_SCO_BUS_ASLEEP ||
        ((Sample & CONN_SCO_CONTROL_INTERRUPT) && !ConnIdleScoAcknowledge(Control, Sample)))
        return STATUS_DEVICE_NOT_READY;
    if (!MtkScoStreamStart(&Context->ScoStream, Directions, Codec))
        return STATUS_INVALID_PARAMETER;

    Context->ScoToken = ++Driver->LastScoToken;
    Context->ScoPcmMode = Pcm;
    if (!ConnSetScoGate(Context, TRUE, &Changed)) {
        (void)ConnStopScoLocked(Context, TRUE);
        return STATUS_IO_DEVICE_ERROR;
    }
    *Token = Context->ScoToken;
    return STATUS_SUCCESS;
}

static NTSTATUS ScoAcquireMode(PVOID InterfaceContext, ULONG Directions, ULONG Codec,
                               BOOLEAN Pcm, PULONGLONG Token)
{
    if (!Token || !Directions || (Directions & ~(MTK_SCO_RX | MTK_SCO_TX)) ||
        (Codec != MTK_SCO_CVSD && Codec != MTK_SCO_MSBC) || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *Token = 0;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        WdfInterruptAcquireLock(Context->ScoInterrupt);
        Status = ConnOpenScoLocked(Driver, Context, Directions, Codec, Pcm, Token);
        WdfInterruptReleaseLock(Context->ScoInterrupt);
        if (Status == STATUS_SUCCESS && Pcm) {
            MtkHfpCvsdResetEncoder(&Context->ScoEncoder);
            MtkHfpCvsdResetDecoder(&Context->ScoDecoder);
            Context->ScoDecoderSynchronized = FALSE;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI ScoAcquire(PVOID Context, ULONG Directions, ULONG Codec, PULONGLONG Token)
{
    return ScoAcquireMode(Context, Directions, Codec, FALSE, Token);
}

static NTSTATUS NTAPI ScoPcmAcquire(PVOID Context, ULONG Directions, PULONGLONG Token)
{
    return ScoAcquireMode(Context, Directions, MTK_SCO_CVSD, TRUE, Token);
}

// Called with the SCO interrupt lock held.
static NTSTATUS ScoValidateLease(const CONN_DEVICE *Context, ULONGLONG Token, BOOLEAN Pcm, ULONG Direction)
{
    if (Token != Context->ScoToken || Pcm != Context->ScoPcmMode)
        return STATUS_INVALID_PARAMETER;
    if (Direction & ~Context->ScoStream.Directions)
        return STATUS_INVALID_DEVICE_STATE;
    return STATUS_SUCCESS;
}

static NTSTATUS ScoCheckTxCapacity(CONN_DEVICE *Context, ULONGLONG Token, BOOLEAN Pcm, ULONG Count)
{
    WdfInterruptAcquireLock(Context->ScoInterrupt);
    NTSTATUS Status = ScoValidateLease(Context, Token, Pcm, MTK_SCO_TX);
    if (Status == STATUS_SUCCESS && Count > MTK_SCO_TX_QUEUE - Context->ScoStream.TxCount)
        Status = STATUS_DEVICE_BUSY;
    WdfInterruptReleaseLock(Context->ScoInterrupt);
    return Status;
}

// Called with Driver->Lock held; only the resident staging array is read at DIRQL.
static NTSTATUS ScoQueueStagedTx(CONN_DEVICE *Context, ULONGLONG Token, BOOLEAN Pcm, ULONG Count)
{
    WdfInterruptAcquireLock(Context->ScoInterrupt);
    NTSTATUS Status = ScoValidateLease(Context, Token, Pcm, MTK_SCO_TX);
    if (Status == STATUS_SUCCESS &&
        !MtkScoStreamQueueTx(&Context->ScoStream, Context->ScoTxStaging, Count))
        Status = STATUS_DEVICE_BUSY;
    WdfInterruptReleaseLock(Context->ScoInterrupt);
    return Status;
}

// Called with Driver->Lock held. Dequeue at DIRQL, then consume the snapshot at PASSIVE_LEVEL.
static NTSTATUS ScoReadStagedRx(CONN_DEVICE *Context, ULONGLONG Token, BOOLEAN Pcm,
                                ULONG Capacity, PULONG Count)
{
    WdfInterruptAcquireLock(Context->ScoInterrupt);
    NTSTATUS Status = ScoValidateLease(Context, Token, Pcm, MTK_SCO_RX);
    if (Status == STATUS_SUCCESS)
        *Count = MtkScoStreamReadRx(&Context->ScoStream, Context->ScoRxStaging,
                                    Pcm ? Context->ScoRxEpochs : NULL, Capacity);
    WdfInterruptReleaseLock(Context->ScoInterrupt);
    return Status;
}

static NTSTATUS NTAPI ScoQueueTx(PVOID InterfaceContext, ULONGLONG Token, const UCHAR *Blocks, ULONG Count)
{
    if (!Token || !Blocks || !Count || Count > MTK_SCO_TX_QUEUE || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) Status = ScoCheckTxCapacity(Context, Token, FALSE, Count);
    if (Status == STATUS_SUCCESS) {
        RtlCopyMemory(Context->ScoTxStaging, Blocks, Count * MTK_SCO_TX_BYTES);
        Status = ScoQueueStagedTx(Context, Token, FALSE, Count);
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI ScoPcmQueueTx(PVOID InterfaceContext, ULONGLONG Token, const int16_t *Samples, ULONG Count)
{
    if (!Token || !Samples || !Count || Count > MTK_SCO_TX_QUEUE || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) Status = ScoCheckTxCapacity(Context, Token, TRUE, Count);
    if (Status == STATUS_SUCCESS) {
        // Commit predictor history only with the packet queue operation.
        MTK_HFP_CVSD_ENCODER Encoder = Context->ScoEncoder;
        MtkHfpCvsdEncode(&Encoder, Samples, Context->ScoTxStaging, Count * MTK_CONN_SCO_PCM_TX_FRAMES);
        Status = ScoQueueStagedTx(Context, Token, TRUE, Count);
        if (Status == STATUS_SUCCESS) Context->ScoEncoder = Encoder;
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI ScoReadRx(PVOID InterfaceContext, ULONGLONG Token, MTK_SCO_RX_BLOCK *Blocks,
                              ULONG Capacity, PULONG Count)
{
    if (!Token || !Blocks || !Capacity || !Count || Capacity > MTK_SCO_RX_QUEUE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    *Count = 0;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        ULONG Received = 0;
        Status = ScoReadStagedRx(Context, Token, FALSE, Capacity, &Received);
        if (Status == STATUS_SUCCESS) {
            RtlCopyMemory(Blocks, Context->ScoRxStaging, Received * sizeof(*Blocks));
            *Count = Received;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI ScoPcmReadRx(PVOID InterfaceContext, ULONGLONG Token, int16_t *Samples,
                                  ULONG Capacity, PULONG Count)
{
    if (!Token || !Samples || !Capacity || !Count || Capacity > MTK_SCO_RX_QUEUE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    *Count = 0;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        ULONG Received = 0;
        Status = ScoReadStagedRx(Context, Token, TRUE, Capacity, &Received);
        if (Status == STATUS_SUCCESS) {
            for (ULONG Index = 0; Index < Received; ++Index) {
                const MTK_SCO_RX_BLOCK *Block = &Context->ScoRxStaging[Index];
                const uint32_t Epoch = Context->ScoRxEpochs[Index];
                if (!Context->ScoDecoderSynchronized || Epoch != Context->ScoDecoderEpoch) {
                    // An unqueued packet breaks CVSD predictor continuity.
                    MtkHfpCvsdResetDecoder(&Context->ScoDecoder);
                    Context->ScoDecoderEpoch = Epoch;
                    Context->ScoDecoderSynchronized = TRUE;
                }
                if (Block->Valid)
                    MtkHfpCvsdDecode(&Context->ScoDecoder, Block->Data, Samples, MTK_CONN_SCO_PCM_RX_FRAMES);
                else
                    MtkHfpCvsdConceal(&Context->ScoDecoder, Samples, MTK_CONN_SCO_PCM_RX_FRAMES);
                Samples += MTK_CONN_SCO_PCM_RX_FRAMES;
            }
            *Count = Received;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI ScoPcmGetTxProgress(PVOID InterfaceContext, ULONGLONG Token,
                                         PULONGLONG Frames, PULONG QueuedBlocks)
{
    if (!Token || !Frames || !QueuedBlocks || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        WdfInterruptAcquireLock(Context->ScoInterrupt);
        Status = ScoValidateLease(Context, Token, TRUE, MTK_SCO_TX);
        // One encoded CVSD byte represents one PCM frame.
        ULONGLONG Copied = Context->ScoStream.TxBytesCopied;
        ULONG Queued = Context->ScoStream.TxCount;
        WdfInterruptReleaseLock(Context->ScoInterrupt);
        if (Status == STATUS_SUCCESS) {
            *Frames = Copied;
            *QueuedBlocks = Queued;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI ScoPcmResetDirections(PVOID InterfaceContext, ULONGLONG Token, ULONG Directions)
{
    if (!Token || !Directions || (Directions & ~(MTK_SCO_RX | MTK_SCO_TX)) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        WdfInterruptAcquireLock(Context->ScoInterrupt);
        Status = ScoValidateLease(Context, Token, TRUE, Directions);
        if (Status == STATUS_SUCCESS)
            MtkScoStreamResetDirections(&Context->ScoStream, Directions);
        uint32_t RxEpoch = Context->ScoStream.RxEpoch;
        WdfInterruptReleaseLock(Context->ScoInterrupt);
        // Codec state is passive-only. A subsequent IRQ can advance the
        // RX epoch, which ReadRx will observe in the dequeued batch.
        if (Status == STATUS_SUCCESS) {
            if (Directions & MTK_SCO_TX) MtkHfpCvsdResetEncoder(&Context->ScoEncoder);
            if (Directions & MTK_SCO_RX) {
                MtkHfpCvsdResetDecoder(&Context->ScoDecoder);
                Context->ScoDecoderEpoch = RxEpoch;
                Context->ScoDecoderSynchronized = TRUE;
            }
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS ScoReleaseMode(PVOID InterfaceContext, ULONGLONG Token, BOOLEAN Pcm)
{
    if (!Token || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    WDFDEVICE Device = InterfaceContext;
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS Status = ScoAvailable(Device, Driver, Context);
    if (Status == STATUS_SUCCESS) {
        WdfInterruptAcquireLock(Context->ScoInterrupt);
        Status = ScoValidateLease(Context, Token, Pcm, 0);
        if (Status == STATUS_SUCCESS) Status = ConnStopScoLocked(Context, TRUE);
        WdfInterruptReleaseLock(Context->ScoInterrupt);
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static NTSTATUS NTAPI ScoRelease(PVOID Context, ULONGLONG Token)
{
    return ScoReleaseMode(Context, Token, FALSE);
}

static NTSTATUS NTAPI ScoPcmRelease(PVOID Context, ULONGLONG Token)
{
    return ScoReleaseMode(Context, Token, TRUE);
}

/* The stock MT6789 BGF handler (wmt_plat_bgf_irq_isr) deasserts GSIV 442 at
 * 0x180a2064 and claims the line whenever it runs, then schedules its
 * transport worker. GSIV 442 is an exclusive level line: while CONN is up it
 * is deasserted and claimed even when no radio listens (a BTIF client that
 * left without quiescing leaves CONN up until D0Exit). Only a CONN that is
 * down is left alone; every path that powers it down clears WakeAckReady
 * under this ISR's lock first. */
BOOLEAN ConnWakeInterrupt(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    UNREFERENCED_PARAMETER(MessageId);
    CONN_DEVICE *Context = ConnDevice(WdfInterruptGetDevice(Interrupt));
    MTK_CONN_BOOTSTRAP *Hardware = Context->Hardware;
    if (!InterlockedCompareExchange(&Context->WakeAckReady, 0, 0) || !Hardware || !Hardware->Window)
        return FALSE;
    volatile ULONG *Ack = (volatile ULONG *)(Hardware->Window + CONN_BGF_WAKE_ACK_OFFSET);
    WRITE_REGISTER_ULONG(Ack, 1);
    KeMemoryBarrier();
    if (InterlockedCompareExchange(&Context->WakeInterruptReady, 0, 0))
        KeInsertQueueDpc(&Context->RadioWakeDpc, NULL, NULL);
    return TRUE;
}

static VOID ConnRadioWakeDpc(PKDPC Dpc, PVOID ServiceContext, PVOID Argument1, PVOID Argument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);
    CONN_DEVICE *Context = ServiceContext;
    KIRQL Irql;
    KeAcquireSpinLock(&Context->RadioWakeLock, &Irql);
    if (Context->RadioWake)
        Context->RadioWake(Context->RadioWakeContext);
    KeReleaseSpinLock(&Context->RadioWakeLock, Irql);
}

static BOOLEAN ConnWlanSampleDead(ULONG Sample)
{
    return Sample == MAXULONG || Sample == CONN_WLAN_DEAD_SAMPLE;
}

/* GSIV 441 is an exclusive level line driven by WPDMA_INT_STA & WPDMA_INT_MSK,
 * and MCU2HOST_SW_INT_STA holds its bit 29 until the client clears it. Stock
 * mtk_axi_interrupt masks the line (disable_irq_nosync) and claims it; the
 * service thread acks the sources, then enable_irq. Here the mask is at the
 * device: clear WPDMA_INT_MSK, ack WPDMA_INT_STA, claim, and let the client
 * re-arm WPDMA_INT_MSK after its service (WlanInterface.h). The line is
 * connected only while the client holds driver own, and every client stop
 * masks and disconnects it before CONN goes down, so a dead sample means no
 * source here is reachable to mask. */
BOOLEAN ConnWlanInterrupt(PKINTERRUPT Interrupt, PVOID ServiceContext)
{
    UNREFERENCED_PARAMETER(Interrupt);
    CONN_DEVICE *Context = ServiceContext;
    volatile UCHAR *Window = Context->Hardware->Window;
    volatile ULONG *Status = (volatile ULONG *)(Window + CONN_WLAN_INT_STATUS_OFFSET);
    volatile ULONG *Mask = (volatile ULONG *)(Window + CONN_WLAN_INT_MASK_OFFSET);
    ULONG Sample = READ_REGISTER_ULONG(Status);
    if (ConnWlanSampleDead(Sample)) return FALSE;
    ULONG Enabled = READ_REGISTER_ULONG(Mask);
    if (ConnWlanSampleDead(Enabled)) return FALSE;
    // Nothing latched and nothing that could assert the line: not ours.
    if (!Sample && !Enabled) return FALSE;
    if (Enabled) WRITE_REGISTER_ULONG(Mask, 0);
    if (Sample) WRITE_REGISTER_ULONG(Status, Sample);
    // Read back so both posted writes reach CONN before the EOI.
    (void)READ_REGISTER_ULONG(Mask);
    KeMemoryBarrier();
    InterlockedOr(&Context->WlanPending, (LONG)Sample);
    KeInsertQueueDpc(&Context->WlanDpc, NULL, NULL);
    return TRUE;
}

static VOID ConnWlanDpc(PKDPC Dpc, PVOID ServiceContext, PVOID Argument1, PVOID Argument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);
    CONN_DEVICE *Context = ServiceContext;
    // The ISR left WPDMA_INT_MSK clear: the client re-arms it, so it hears
    // every claimed interrupt, also one that latched no status bit.
    ULONG Pending = (ULONG)InterlockedExchange(&Context->WlanPending, 0);
    Context->WlanClient.Interrupt(Context->WlanClient.Context, Pending);
}

/* End a step that leaves CONN off: close its attempt, or record the failure
 * of a step that ran without one while the SYSTEM hive was not on disk. */
static VOID ConnStepClose(WDFDEVICE Device, NTSTATUS Status, ULONG Detail)
{
    CONN_DEVICE *Context = ConnDevice(Device);
    if (!Context->Attempt && Status != STATUS_SUCCESS)
        ConnRecordStart(WdfDeviceWdmGetPhysicalDevice(Device), Context->Stage, Status, Detail);
    ConnAttemptClose(Device, Status, Detail, FALSE);
}

NTSTATUS ConnPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    // No previous boot's ACPI success may survive a new prepare failure.
    ConnRecordAcpiReady(Device, STATUS_DEVICE_NOT_READY);
    BOOLEAN Durable = CONN_HIVE_READY();
    ULONG Previous;
    NTSTATUS Status = ConnAttemptBegin(Pdo, Durable, &Previous);
    if (Status != STATUS_SUCCESS) {
        // Keep the hardware untouched when an interrupted start cannot be retried.
        ConnRecordStart(Pdo, MtkConnStageInterrupted, Status, Previous);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    ULONG GuardDetail = 0;
    Context->HiveWait = !Durable;
    if (!Durable) {
        /* A PnP start during boot runs before the configuration manager
           attaches the SYSTEM hive to its file, and a flush then fails with
           STATUS_REGISTRY_IO_FAILED. This step touches no CONN register: it
           maps, reads the firmware's DRAM handoff record, creates interrupts,
           opens providers and reads ROM files. Run it without a marker; CONN
           register access waits for the hive (ConnHiveCheck). */
        Context->Attempt = Context->AttemptVersioned = FALSE;
        Context->Stage = MtkConnStageResources;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "MtkConn: SYSTEM hive not on disk, CONN registers wait for it\n");
    } else {
        Status = ConnAttemptArm(Device, MtkConnStageResources, Previous != 0, &GuardDetail);
    }
    if (Status != STATUS_SUCCESS) {
        ConnRecordStart(Pdo, MtkConnStageResources, Status, GuardDetail);
        /* ZwSetValueKey succeeded before the failed flush. Roll back only
           our newly created Resources marker: no mapping, provider or
           hardware access for this attempt has taken place. Do not delete
           a marker originating in an earlier start. Still fail this start. */
        if (Previous == 0 && GuardDetail == ConnGuardFlush) ConnAttemptEnd(Pdo);
        return (NTSTATUS)T70_TRACE_RESULT(Status < 0 ? Status : STATUS_DEVICE_NOT_READY);
    }
    WdfWaitLockAcquire(Driver->Lock, NULL);
    if (Driver->Owner) {
        WdfWaitLockRelease(Driver->Lock);
        ConnStepClose(Device, STATUS_DEVICE_BUSY, 0);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_BUSY);
    }
    Driver->Owner = Device;
    Context->OwnsHardware = TRUE;
    Context->Ready = FALSE;
    Context->ProviderLost = Context->Closing = Context->SurpriseRemoved = FALSE;
    Context->ScoInterrupt = NULL;
    Context->ScoInterruptReady = 0;
    Context->ScoToken = 0;
    Context->ScoPcmMode = FALSE;
    MtkScoStreamStop(&Context->ScoStream);
    Context->WakeInterrupt = NULL;
    Context->WakeInterruptReady = 0;
    Context->WakeAckReady = 0;
    Context->Hardware = &Driver->Hardware;
    Context->ScoIrqMask = NULL;
    Context->WlanInterrupt = NULL;
    Context->WlanPending = 0;
    Context->WlanUnsafe = Context->WlanFirmwareReset = Context->ResetPending = FALSE;
    RtlZeroMemory(&Context->WlanIrqResource, sizeof(Context->WlanIrqResource));
    WdfWaitLockRelease(Driver->Lock);

    const CM_PARTIAL_RESOURCE_DESCRIPTOR *ScoRaw = NULL, *ScoTranslated = NULL;
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *WlanRaw = NULL, *WlanTranslated = NULL;
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *WakeRaw = NULL, *WakeTranslated = NULL;
    // Detail: resource count, failing GSIV (0: SCO mask map), provider index.
    ULONG Detail = WdfCmResourceListGetCount(Raw);
    Status = MapHardware(&Driver->Hardware, Raw, Translated, &ScoRaw, &ScoTranslated,
                         &WlanRaw, &WlanTranslated, &WakeRaw, &WakeTranslated);
    if (Status == STATUS_SUCCESS) {
        ConnMark(Device, MtkConnStageInterrupts);
        Detail = 0;
        // The ISR needs a quiet path that never touches an unpowered CONN.
        PHYSICAL_ADDRESS Mask;
        Mask.QuadPart = (LONGLONG)(MTK_CONN_INFRACFG_AO_BASE + MTK_CONN_SCO_IRQ_MASK_OFFSET);
        Context->ScoIrqMask = MmMapIoSpaceEx(Mask, sizeof(ULONG), PAGE_READWRITE | PAGE_NOCACHE);
        if (!Context->ScoIrqMask) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (Status == STATUS_SUCCESS) {
        Detail = ScoRaw->u.Interrupt.Vector;
        WDF_INTERRUPT_CONFIG Interrupt;
        WDF_INTERRUPT_CONFIG_INIT(&Interrupt, ConnScoInterrupt, NULL);
        Interrupt.InterruptRaw = (PCM_PARTIAL_RESOURCE_DESCRIPTOR)ScoRaw;
        Interrupt.InterruptTranslated = (PCM_PARTIAL_RESOURCE_DESCRIPTOR)ScoTranslated;
        WDFINTERRUPT Handle = NULL;
        Status = WdfInterruptCreate(Device, &Interrupt, WDF_NO_OBJECT_ATTRIBUTES, &Handle);
        if (Status == STATUS_SUCCESS) Context->ScoInterrupt = Handle;
    }
    if (Status == STATUS_SUCCESS && WakeRaw) {
        Detail = WakeRaw->u.Interrupt.Vector;
        WDF_INTERRUPT_CONFIG Interrupt;
        WDF_INTERRUPT_CONFIG_INIT(&Interrupt, ConnWakeInterrupt, NULL);
        Interrupt.InterruptRaw = (PCM_PARTIAL_RESOURCE_DESCRIPTOR)WakeRaw;
        Interrupt.InterruptTranslated = (PCM_PARTIAL_RESOURCE_DESCRIPTOR)WakeTranslated;
        WDFINTERRUPT Handle = NULL;
        Status = WdfInterruptCreate(Device, &Interrupt, WDF_NO_OBJECT_ATTRIBUTES, &Handle);
        if (Status == STATUS_SUCCESS) Context->WakeInterrupt = Handle;
    }
    if (Status == STATUS_SUCCESS) {
        Context->WlanIrqResource = *WlanTranslated;
    }
    if (Status == STATUS_SUCCESS) {
        ConnMark(Device, MtkConnStageProviders);
        Detail = ConnSoc;
        Status = OpenProvider(Device, &GUID_DEVINTERFACE_MTK_CONN_POWER, ConnSoc);
    }
    if (Status == STATUS_SUCCESS) {
        Detail = ConnGpio;
        Status = OpenProvider(Device, &GUID_DEVINTERFACE_MTK_CONN_PINS, ConnGpio);
    }
    if (Status == STATUS_SUCCESS) {
        ConnMark(Device, MtkConnStageFirmware);
        Detail = 0;
        // START is ordered by _DEP. PowerRelations keeps those providers in D0
        // until our global system power transition has quiesced the hardware.
        IoInvalidateDeviceRelations(Pdo, PowerRelations);
        Status = MtkConnLoadFirmware(WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device)),
                                     &Context->Firmware);
    }
    ConnStepClose(Device, Status, Detail);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static VOID ReleaseInterface(INTERFACE *Interface)
{
    if (Interface->InterfaceDereference) {
        Interface->InterfaceDereference(Interface->Context);
    }
}

/* Leave CONN off at a power-up. Stop also stops a hardware journal an
 * earlier teardown could have left, which needs the Entry marker. CONN
 * starts in ConnStart, once KMDF has connected GSIV 439, so its ISR can gate
 * the SCO line before CONN is powered. GSIV 441 stays held (see
 * ConnPrepareHardware). */
static NTSTATUS ConnEnterOff(WDFDEVICE Device, BOOLEAN Stop)
{
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    Context->Ready = FALSE;
    Context->ReadyRadioMask = 0;
    ConnInvalidateAcpiReadyLocked(Device, Context, TRUE);
    NTSTATUS Status = STATUS_DEVICE_NOT_READY;
    if (ProvidersAvailable(Context)) {
        if (Stop && !Driver->BtifToken) ConnSetWakeAckReady(Context, FALSE);
        Status = Driver->BtifToken ? STATUS_DEVICE_BUSY :
                 Stop ? MtkConnStop(&Driver->Hardware) : STATUS_SUCCESS;
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

NTSTATUS ConnD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Prior)
{
    T70_TRACE_POWER(Prior);
    UNREFERENCED_PARAMETER(Prior);
    CONN_DEVICE *Context = ConnDevice(Device);
    // Every power-up is a start attempt. It ends in
    // ConnD0EntryPostInterruptsEnabled, or here or in D0Exit if KMDF does
    // not get that far. While the SYSTEM hive is not on disk CONN stays
    // untouched; the start timer stops and starts it once the hive is.
    CONN_HIVE_STATE Hive = ConnHiveCheck(Device);
    if (Hive == ConnHiveRefused) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
    if (Hive == ConnHiveDurable && !ConnAttemptOpen(Device, MtkConnStageEntry, FALSE)) {
        ConnRecordStart(WdfDeviceWdmGetPhysicalDevice(Device), MtkConnStageEntry,
                        STATUS_DEVICE_NOT_READY, 0);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
    }
    if (Hive == ConnHiveWaiting) Context->Stage = MtkConnStageEntry;
    NTSTATUS Status = ConnEnterOff(Device, Hive == ConnHiveDurable);
    if (Status == STATUS_SUCCESS) {
        ConnMark(Device, MtkConnStageConnect);
    } else {
        ConnStepClose(Device, Status, 0);
    }
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static BOOLEAN ConnPrmMayWait(NTSTATUS Status)
{
    return Status == STATUS_PRM_INTERFACE_INACCESSIBLE ||
           Status == STATUS_PRM_CONCURRENT_OPERATION;
}

static NTSTATUS ConnStart(WDFDEVICE Device, ULONG *Detail, BOOLEAN *RetryAcquire);

/* An unquiesced lease end leaves an engine its client could not stop. Only a
 * CONN stop stops it, and WCN0 has no idle power-down: before this only a
 * WCN0 D0Exit did, so BT and WLAN stayed refused until the next boot. A
 * driver update or a failed client start restarts the client, never WCN0.
 * With no lease left, the next Acquire stops CONN and starts it again in
 * place, as a D0 cycle would. PASSIVE, no lock held. WlanStopLock, then the
 * driver lock, as in RevokeWlanClient: a teardown waits for the reset, and a
 * second Acquire finds it done. A failed start leaves ResetPending set, so
 * the next Acquire tries again; the start guard marker covers each try. */
static VOID ConnResetIdle(WDFDEVICE Device)
{
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Context->WlanStopLock, NULL);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    BOOLEAN Reset = Context->ResetPending && Driver->Owner == Device && !Context->HiveWait &&
        !Driver->BtifToken && !Context->WlanToken && !Context->WlanRevoking &&
        // A deferred start still owns CONN; an ACPI publish (PublishOnly) does not.
        (Context->PublishOnly || !InterlockedCompareExchange(&Context->PrmPending, 0, 0)) &&
        ProvidersAvailable(Context);
    NTSTATUS Status = STATUS_SUCCESS;
    if (Reset) {
        // The D0Exit stop: fence GSIV 442 and SCO off CONN first.
        Context->Ready = FALSE;
        ConnRadioDetach(Context);
        ConnSetWakeInterruptReady(Context, FALSE);
        ConnSetWakeAckReady(Context, FALSE);
        NTSTATUS ScoStatus = ConnQuiesceSco(Context, TRUE);
        Status = MtkConnStop(&Driver->Hardware);
        if (Status == STATUS_SUCCESS) Status = ScoStatus;
    }
    WdfWaitLockRelease(Driver->Lock);
    if (!Reset) {
        WdfWaitLockRelease(Context->WlanStopLock);
        return;
    }
    KeFlushQueuedDpcs();
    ULONG Detail = 0;
    for (ULONG Try = 0; Status == STATUS_SUCCESS; ++Try) {
        BOOLEAN RetryAcquire = FALSE;
        Status = MtkPmicLeaseProbeReady();
        if (Status == STATUS_SUCCESS) {
            if (!ConnAttemptOpen(Device, MtkConnStagePrmWait, FALSE)) {
                Status = STATUS_DEVICE_NOT_READY;
                break;
            }
            Status = ConnStart(Device, &Detail, &RetryAcquire);
            ConnAttemptClose(Device, Status, Detail, TRUE);
        }
        // PMIC contention (another PRM client holds the module) is brief.
        if (Status == STATUS_SUCCESS || Try + 1 >= CONN_RESET_TRIES ||
            !(ConnPrmMayWait(Status) || RetryAcquire)) break;
        LARGE_INTEGER Delay;
        Delay.QuadPart = -10000LL * CONN_PRM_RETRY_MS;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        Status = STATUS_SUCCESS;
    }
    WdfWaitLockAcquire(Driver->Lock, NULL);
    if (Status != STATUS_SUCCESS && !Context->Ready) Context->ResetPending = TRUE;
    ULONG Resets = ++Context->Resets;
    WdfWaitLockRelease(Driver->Lock);
    WdfWaitLockRelease(Context->WlanStopLock);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "MtkConn: idle reset %lu status 0x%08lx\n", Resets, (ULONG)Status);
    HANDLE Key;
    if (NT_SUCCESS(ConnRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
        ConnRecordDword(Key, L"MtkConnResetStatus", (ULONG)Status);
        ConnRecordDword(Key, L"MtkConnResets", Resets);
        ZwClose(Key);
    }
}

static NTSTATUS ConnStart(WDFDEVICE Device, ULONG *Detail, BOOLEAN *RetryAcquire)
{
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    MTK_CONN_BOOTSTRAP *Hardware = &Driver->Hardware;
    NTSTATUS Status;
    *RetryAcquire = FALSE;
    MTK_CONN_POWER_INTERFACE Power = {0};
    MTK_CONN_PINS_INTERFACE Pins = {0};
    MTK_GPS_LNA_INTERFACE Lna = {0};
    ConnMark(Device, MtkConnStageInterfaces);
    *Detail = ConnSoc;
    Status = WdfIoTargetQueryForInterface(Context->Targets[ConnSoc], &GUID_MTK_CONN_POWER_INTERFACE_V1,
                                         &Power.Header, sizeof(Power), MTK_CONN_POWER_INTERFACE_VERSION, NULL);
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    *Detail = ConnGpio;
    Status = WdfIoTargetQueryForInterface(Context->Targets[ConnGpio], &GUID_MTK_CONN_PINS_INTERFACE_V1,
                                         &Pins.Header, sizeof(Pins), MTK_CONN_PINS_INTERFACE_VERSION, NULL);
    NTSTATUS Cleanup = STATUS_SUCCESS;
    if (Status == STATUS_SUCCESS) {
        NTSTATUS LnaStatus = WdfIoTargetQueryForInterface(Context->Targets[ConnGpio],
            &GUID_MTK_GPS_LNA_INTERFACE_V1, &Lna.Header, sizeof(Lna), MTK_GPS_LNA_INTERFACE_VERSION, NULL);
        WdfWaitLockAcquire(Driver->Lock, NULL);
        if (ProvidersAvailable(Context)) {
            // Each MtkConnStart stage moves the attempt marker. Detail: the
            // A-die (0 until probed).
            Hardware->Progress = ConnProgress;
            Hardware->ProgressContext = Device;
            Status = MtkConnStart(Hardware, &Power, &Pins, Context->Firmware.Images);
            Hardware->Progress = NULL;
            Hardware->ProgressContext = NULL;
            *Detail = Hardware->StartAdie;
            if (Hardware->StartPmicFailed) {
                /* Keep the original subcall and failure even when PRM
                   unlock or the hardware unwind overrides the result. */
                ULONG Diag[] = {Hardware->StartPmicStep,
                               (ULONG)Hardware->StartPmicStatus,
                               (ULONG)Hardware->StartPmicUnlockStatus,
                               (ULONG)Hardware->StartPmicLockRawStatus};
                // Only a timing refusal with a proven clean unwind can
                // re-enter the startup state machine, on the first start or
                // any later one, under the same PRM poll budget (each
                // deferral resets it). In particular, never retry an unlock
                // failure or a retained lease.
                *RetryAcquire = Hardware->StartPmicUnwound &&
                    (ConnPrmMayWait(Hardware->StartPmicStatus) || Hardware->StartPmicBusyNotRun) &&
                    Status == Hardware->StartPmicStatus &&
                    Hardware->StartPmicUnlockStatus == STATUS_SUCCESS &&
                    !Hardware->Emi && !Hardware->PowerToken && !Hardware->PinsToken &&
                    !Hardware->Pmic.Lease && !Hardware->Pmic.ModuleLocked &&
                    !Hardware->Pmic.Uncertain && !Hardware->ScoIrqMaskCaptured;
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                           "MtkConn: PMIC step %lu status 0x%08lx raw-lock 0x%08lx unlock 0x%08lx retry %u\n",
                           Diag[0], Diag[1], Diag[3], Diag[2], (unsigned)*RetryAcquire);
                const WCHAR *Names[] = {L"MtkConnPmicStage", L"MtkConnPmicStatus", L"MtkConnPmicUnlockStatus",
                                       L"MtkConnPmicLockRawStatus"};
                HANDLE Key;
                if (NT_SUCCESS(ConnRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
                    for (size_t Index = 0; Index < sizeof(Diag) / sizeof(Diag[0]); ++Index) {
                        UNICODE_STRING Name;
                        RtlInitUnicodeString(&Name, Names[Index]);
                        (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Diag[Index], sizeof(Diag[Index]));
                    }
                    ZwClose(Key);
                }
            }
            if (Status == STATUS_SUCCESS) {
                MtkConnInitRadioHardware(Hardware, LnaStatus == STATUS_SUCCESS ? &Lna : NULL);
                NTSTATUS WlanStatus = MtkConnStageWlanEmi(
                    WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device)),
                    Hardware->Adie, Hardware->Emi, MTK_CONN_EMI_SIZE);
                Context->ReadyRadioMask = CONN_RADIO_BT |
                    (WlanStatus == STATUS_SUCCESS ? CONN_RADIO_WLAN : 0);
                // This status is separate from the parent start result used by BT.
                HANDLE Key;
                if (NT_SUCCESS(ConnRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
                    UNICODE_STRING Name;
                    RtlInitUnicodeString(&Name, L"MtkConnWlanEmiStatus");
                    (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &WlanStatus, sizeof(WlanStatus));
                    ZwClose(Key);
                }
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, WlanStatus == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                           "MtkConn: WLAN runtime EMI A-die %04lx status %08lx\n", Hardware->Adie, (ULONG)WlanStatus);
            }
            Context->Ready = Status == STATUS_SUCCESS;
            if (Context->Ready) ConnSetWakeAckReady(Context, TRUE);
            ConnSetScoInterruptReady(Context, Context->Ready);
            ConnSetWakeInterruptReady(Context, Context->Ready);
            if (Context->Ready) {
                Context->BtifSession = 0;
                Context->WlanUnsafe = Context->WlanFirmwareReset = Context->ResetPending = FALSE;
            }
            if (!Context->Ready && Hardware->Emi) {
                // Undo the partial start here; the D0Exit KMDF calls next
                // finds CONN already stopped.
                ConnMark(Device, MtkConnStageStop);
                Cleanup = MtkConnStop(Hardware);
            }
        } else {
            Status = STATUS_DEVICE_REMOVED;
            *Detail = 0;
        }
        WdfWaitLockRelease(Driver->Lock);
        if (LnaStatus == STATUS_SUCCESS) ReleaseInterface(&Lna.Header);
        ReleaseInterface(&Pins.Header);
    }
    ReleaseInterface(&Power.Header);
    HANDLE Key;
    if (NT_SUCCESS(ConnRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
        ConnRecordDword(Key, L"MtkConnStartOriginalStatus", (ULONG)Status);
        ConnRecordDword(Key, L"MtkConnStartCleanupStatus", (ULONG)Cleanup);
        ZwClose(Key);
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "MtkConn: start returned 0x%08lx cleanup 0x%08lx\n", (ULONG)Status, (ULONG)Cleanup);
    if (Cleanup != STATUS_SUCCESS) {
        WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
        return Cleanup;
    }
    return ExactStatus(Status);
}

static VOID ConnCancelPrm(WDFDEVICE Device)
{
    CONN_DEVICE *Context = ConnDevice(Device);
    InterlockedExchange(&Context->PrmPending, 0);
    if (Context->PrmTimer) {
        (void)WdfTimerStop(Context->PrmTimer, TRUE);
        WdfDeviceSetDeviceInterfaceStateEx(Device, &GUID_DEVINTERFACE_MTK_CONN_BTIF, NULL, FALSE);
    }
    CONN_DRIVER *Driver = DriverFor(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    ConnInvalidateAcpiReadyLocked(Device, Context, FALSE);
    WdfWaitLockRelease(Driver->Lock);
}

static NTSTATUS ConnExposeAcpiRadios(WDFDEVICE Device)
{
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    ULONG Mask = Context->Ready && ProvidersAvailable(Context) ? Context->ReadyRadioMask : 0;
    WdfWaitLockRelease(Driver->Lock);
    if (!Mask || !InterlockedCompareExchange(&Context->PrmPending, 0, 0))
        return STATUS_DEVICE_REMOVED;
    /* Never hold Driver->Lock while notifying ACPI: enumeration may open
       the already-enabled provider interface and call back into CONN. */
    NTSTATUS Status = ExactStatus(MtkConnAcpiPublishReady(Device, Mask));
    WdfWaitLockAcquire(Driver->Lock, NULL);
    if (!Context->Ready || !ProvidersAvailable(Context) || Context->ReadyRadioMask != Mask ||
        !InterlockedCompareExchange(&Context->PrmPending, 0, 0)) {
        Status = STATUS_DEVICE_REMOVED;
    } else {
        Context->AcpiReadyConfirmed = Status == STATUS_SUCCESS;
        ConnRecordAcpiReady(Device, Status);
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

static BOOLEAN ConnRetryAcpiPublication(NTSTATUS Status)
{
    return Status == STATUS_DEVICE_BUSY || Status == STATUS_DEVICE_NOT_READY ||
           Status == STATUS_IO_TIMEOUT;
}

static VOID ConnPublishAcpiTimer(WDFDEVICE Device, CONN_DEVICE *Context, WDFTIMER Timer)
{
    NTSTATUS Status = ConnExposeAcpiRadios(Device);
    if (ConnRetryAcpiPublication(Status) && ++Context->AcpiPolls < CONN_ACPI_RETRY_POLLS &&
        InterlockedCompareExchange(&Context->PrmPending, 0, 0)) {
        (void)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(CONN_PRM_RETRY_MS));
        return;
    }
    InterlockedExchange(&Context->PrmPending, 0);
}

static ULONG ConnAcquireRetryDelayMs(ULONG RetryCount)
{
    ULONG Shift = RetryCount > 3U ? 3U : RetryCount;
    ULONG Delay = CONN_PRM_RETRY_MS << Shift;
    return Delay > CONN_PRM_ACQUIRE_BACKOFF_MAX_MS ? CONN_PRM_ACQUIRE_BACKOFF_MAX_MS : Delay;
}

static BOOLEAN ConnRetryPrmPoll(CONN_DEVICE *Context, WDFTIMER Timer, BOOLEAN AcquireRetry)
{
    if (++Context->PrmPolls >= CONN_PRM_RETRY_POLLS) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkConn: PRM retry budget exhausted at poll %lu\n", Context->PrmPolls);
        return FALSE;
    }
    ULONG DelayMs = AcquireRetry ? ConnAcquireRetryDelayMs(++Context->AcquireRetries)
                                 : CONN_PRM_RETRY_MS;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "MtkConn: PRM retry poll %lu acquire %lu delay %lu ms\n",
               Context->PrmPolls, Context->AcquireRetries, DelayMs);
    if (InterlockedCompareExchange(&Context->PrmPending, 0, 0))
        (void)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(DelayMs));
    return TRUE;
}

/* The deferred part of a power-up whose D0Entry ran before the SYSTEM hive
 * was on disk. TRUE once the Entry stop ran under a durable marker; FALSE
 * while the hive is awaited (the timer is rearmed) or after giving up. */
static BOOLEAN ConnHiveStep(WDFDEVICE Device, CONN_DEVICE *Context, WDFTIMER Timer)
{
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    CONN_HIVE_STATE Hive = ConnHiveCheck(Device);
    if (Hive == ConnHiveWaiting) {
        if (++Context->HivePolls < CONN_HIVE_RETRY_POLLS) {
            if (InterlockedCompareExchange(&Context->PrmPending, 0, 0))
                (void)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(CONN_PRM_RETRY_MS));
            return FALSE;
        }
        ConnRecordStart(Pdo, MtkConnStageHiveWait, STATUS_IO_TIMEOUT, Context->HivePolls);
    } else if (Hive == ConnHiveDurable) {
        if (ConnAttemptOpen(Device, MtkConnStageEntry, FALSE)) {
            NTSTATUS Status = ConnEnterOff(Device, TRUE);
            ConnAttemptClose(Device, Status, 0, FALSE);
            if (Status == STATUS_SUCCESS) return TRUE;
        } else {
            ConnRecordStart(Pdo, MtkConnStageEntry, STATUS_DEVICE_NOT_READY, 0);
        }
    }
    InterlockedExchange(&Context->PrmPending, 0);
    return FALSE;
}

VOID ConnPrmReadyTimer(WDFTIMER Timer)
{
    WDFDEVICE Device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    CONN_DEVICE *Context = ConnDevice(Device);
    if (!InterlockedCompareExchange(&Context->PrmPending, 0, 0)) return;
    if (Context->PublishOnly) {
        ConnPublishAcpiTimer(Device, Context, Timer);
        return;
    }
    if (Context->HiveWait && !ConnHiveStep(Device, Context, Timer)) return;
    NTSTATUS Status = MtkPmicLeaseProbeReady();
    if (ConnPrmMayWait(Status) && ConnRetryPrmPoll(Context, Timer, FALSE)) return;
    if (!InterlockedCompareExchange(&Context->PrmPending, 0, 0)) return;
    if (Status == STATUS_SUCCESS) {
        ULONG Detail = 0;
        if (ConnAttemptOpen(Device, MtkConnStagePrmWait, FALSE)) {
            BOOLEAN RetryAcquire;
            Status = ConnStart(Device, &Detail, &RetryAcquire);
            ConnAttemptClose(Device, Status, Detail, TRUE);
            if (RetryAcquire) {
                Context->PrmAcquireRecorded = TRUE;
                if (ConnRetryPrmPoll(Context, Timer, TRUE)) return;
            }
        } else {
            Status = STATUS_DEVICE_NOT_READY;
            ConnRecordStart(WdfDeviceWdmGetPhysicalDevice(Device), MtkConnStagePrmWait, Status, 0);
        }
        if (Status == STATUS_SUCCESS &&
            InterlockedCompareExchange(&Context->PrmPending, 0, 0)) {
            WdfDeviceSetDeviceInterfaceStateEx(Device, &GUID_DEVINTERFACE_MTK_CONN_BTIF, NULL, TRUE);
            Context->PublishOnly = TRUE;
            Context->AcpiPolls = 0;
            ConnPublishAcpiTimer(Device, Context, Timer);
            return;
        }
    } else if (!Context->PrmAcquireRecorded || !ConnPrmMayWait(Status)) {
        // Do not replace a real acquire-stage record with a transient
        // probe result when the same retry budget expires.
        ConnRecordStart(WdfDeviceWdmGetPhysicalDevice(Device), MtkConnStagePrmWait,
                        Status, Context->PrmPolls);
    }
    /* No start IRP is pending and no device-interface arrives on failure.
       Don't create a boot restart loop; the durable record shows why. */
    InterlockedExchange(&Context->PrmPending, 0);
}

/* Let Windows complete PnP, so the hive can reach its file and global PRM
 * can open; the start timer powers CONN later. The device interface and ACPI
 * children remain unavailable until it has. */
static VOID ConnDeferStart(CONN_DEVICE *Context, BOOLEAN AcquireRecorded)
{
    Context->PrmPolls = 0;
    Context->AcquireRetries = 0;
    Context->HivePolls = 0;
    Context->PublishOnly = FALSE;
    Context->PrmAcquireRecorded = AcquireRecorded;
    InterlockedExchange(&Context->PrmPending, 1);
    (void)WdfTimerStart(Context->PrmTimer, WDF_REL_TIMEOUT_IN_MS(CONN_PRM_RETRY_MS));
}

NTSTATUS ConnD0EntryPostInterruptsEnabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Prior)
{
    T70_TRACE_POWER(Prior);
    UNREFERENCED_PARAMETER(Prior);
    CONN_DEVICE *Context = ConnDevice(Device);
    // Power CONN only now, with GSIV 439 connected and 441 held. A failure
    // here is undone like a failed D0Entry: ConnStart stops what it started,
    // and KMDF then disconnects the interrupts and calls D0Exit.
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG Detail = DriverFor(Device)->Hardware.Adie;
    if (!Context->Ready && Context->HiveWait) {
        ConnRecordStart(WdfDeviceWdmGetPhysicalDevice(Device), MtkConnStageHiveWait, STATUS_PENDING, 0);
        ConnDeferStart(Context, FALSE);
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
    }
    if (!Context->Ready) {
        BOOLEAN RetryAcquire = FALSE;
        Status = MtkPmicLeaseProbeReady();
        BOOLEAN WaitForProbe = ConnPrmMayWait(Status);
        if (Status == STATUS_SUCCESS) Status = ConnStart(Device, &Detail, &RetryAcquire);
        else ConnMark(Device, MtkConnStagePrmWait);
        if (WaitForProbe || RetryAcquire) {
            ConnAttemptClose(Device, Status, Detail, FALSE);
            ConnDeferStart(Context, RetryAcquire);
            return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
        }
    }
    ConnAttemptClose(Device, Status, Detail, TRUE);
    if (Status == STATUS_SUCCESS) {
        WdfDeviceSetDeviceInterfaceStateEx(Device, &GUID_DEVINTERFACE_MTK_CONN_BTIF, NULL, TRUE);
        Context->PublishOnly = TRUE;
        Context->AcpiPolls = 0;
        InterlockedExchange(&Context->PrmPending, 1);
        (void)WdfTimerStart(Context->PrmTimer, WDF_REL_TIMEOUT_IN_MS(1));
    }
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS ConnD0ExitPreInterruptsDisabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
    UNREFERENCED_PARAMETER(Target);
    ConnCancelPrm(Device);
    return (NTSTATUS)T70_TRACE_RESULT(ConnQuiesceSco(ConnDevice(Device), TRUE));
}

NTSTATUS ConnD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    ConnCancelPrm(Device);
    // D0Entry succeeded but KMDF could not connect the interrupts, so
    // ConnD0EntryPostInterruptsEnabled never ran.
    ConnAttemptClose(Device, STATUS_REQUEST_ABORTED, (ULONG)Target, FALSE);
    RevokeWlanClient(Device, TRUE);
    ConnSetWakeInterruptReady(Context, FALSE);
    // KMDF has disconnected GSIV 442 by now. CONN may go down below, or lose
    // power in a sleep state, before the next start sets this again.
    ConnSetWakeAckReady(Context, FALSE);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    NTSTATUS ScoStatus = ConnQuiesceSco(Context,
        Target != WdfPowerDevicePrepareForHibernation && ProvidersAvailable(Context));
    // A failed start whose unwinding stops failed leaves CONN holding its
    // leases. Retrying the stop here touches the island, rails and pins with
    // the same polls, so it is marked like those stops.
    BOOLEAN Unwind = Context->Stage != MtkConnStageStarted && !Context->Ready && Driver->Hardware.Emi;
    Context->Ready = FALSE;
    ConnRadioDetach(Context);
    NTSTATUS Status = STATUS_SUCCESS;
    if (Target != WdfPowerDevicePrepareForHibernation && ProvidersAvailable(Context)) {
        if (Driver->BtifToken) {
            Status = STATUS_DEVICE_BUSY;
        } else if (Context->HiveWait) {
            // CONN has not been touched since PrepareHardware: nothing to stop.
        } else if (Unwind && !ConnAttemptOpen(Device, MtkConnStageStop, FALSE)) {
            // Do not repeat a failed power sequence without the restart guard.
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Status = MtkConnStop(&Driver->Hardware);
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    KeFlushQueuedDpcs();
    // The stop returned: delete the marker and keep the start's record.
    ConnAttemptClose(Device, STATUS_SUCCESS, 0, FALSE);
    if (Status == STATUS_SUCCESS) Status = ScoStatus;
    if (Status != STATUS_SUCCESS) {
        WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
    }
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

VOID ConnSurpriseRemoval(WDFDEVICE Device)
{
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    ConnSetScoInterruptReady(Context, FALSE);
    ConnSetWakeInterruptReady(Context, FALSE);
    ConnSetWakeAckReady(Context, FALSE);
    WdfWaitLockAcquire(Driver->Lock, NULL);
    Context->Ready = FALSE;
    Context->SurpriseRemoved = TRUE;
    ConnRadioDetach(Context);
    WdfWaitLockRelease(Driver->Lock);
    ConnCancelPrm(Device);
    RevokeWlanClient(Device, FALSE);
}

NTSTATUS ConnReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    ConnCancelPrm(Device);
    UNREFERENCED_PARAMETER(Translated);
    CONN_DEVICE *Context = ConnDevice(Device);
    ConnAttemptClose(Device, STATUS_REQUEST_ABORTED, 0, FALSE);
    if (!Context->OwnsHardware) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
    }

    CONN_DRIVER *Driver = DriverFor(Device);
    RevokeWlanClient(Device, FALSE);
    ConnSetScoInterruptReady(Context, FALSE);
    ConnSetWakeInterruptReady(Context, FALSE);
    ConnSetWakeAckReady(Context, FALSE);
    WDFIOTARGET Targets[ConnProviderCount];
    PDEVICE_OBJECT Providers[ConnProviderCount];
    WdfWaitLockAcquire(Driver->Lock, NULL);
    Context->Closing = TRUE;
    Context->Ready = FALSE;
    ConnRadioDetach(Context);
    Driver->BtifToken = 0;
    RtlCopyMemory(Targets, Context->Targets, sizeof(Targets));
    RtlCopyMemory(Providers, Context->Providers, sizeof(Providers));
    RtlZeroMemory(Context->Targets, sizeof(Context->Targets));
    RtlZeroMemory(Context->Providers, sizeof(Context->Providers));
    // The SCO and WLAN interrupts are already disconnected when ReleaseHardware runs.
    PULONG ScoIrqMask = Context->ScoIrqMask;
    Context->ScoIrqMask = NULL;
    NTSTATUS Status = MtkConnReleaseHardware(&Driver->Hardware);
    WdfWaitLockRelease(Driver->Lock);
    KeFlushQueuedDpcs();
    if (ScoIrqMask) {
        MmUnmapIoSpace(ScoIrqMask, sizeof(ULONG));
    }

    IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
    for (unsigned Index = 0; Index < ConnProviderCount; ++Index) {
        if (Targets[Index]) {
            WdfIoTargetClose(Targets[Index]);
            WdfObjectDelete(Targets[Index]);
        }
        if (Providers[Index]) {
            ObDereferenceObject(Providers[Index]);
        }
    }
    MtkConnFreeFirmware(&Context->Firmware);

    WdfWaitLockAcquire(Driver->Lock, NULL);
    Context->OwnsHardware = FALSE;
    Context->ScoInterrupt = NULL;
    Context->WakeInterrupt = NULL;
    RtlZeroMemory(&Context->WlanIrqResource, sizeof(Context->WlanIrqResource));
    Context->Hardware = NULL;
    Driver->Owner = NULL;
    WdfWaitLockRelease(Driver->Lock);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static BOOLEAN ContainsPdo(const DEVICE_RELATIONS *Relations, PDEVICE_OBJECT Pdo)
{
    if (Relations) {
        for (ULONG Index = 0; Index < Relations->Count; ++Index) {
            if (Relations->Objects[Index] == Pdo) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

static NTSTATUS ReportPowerRelations(WDFDEVICE Device, PIRP Irp)
{
    CONN_DRIVER *Driver = DriverFor(Device);
    CONN_DEVICE *Context = ConnDevice(Device);
    WdfWaitLockAcquire(Driver->Lock, NULL);

    PDEVICE_RELATIONS Old = (PDEVICE_RELATIONS)Irp->IoStatus.Information;
    ULONG OldCount = Old ? Old->Count : 0;
    PDEVICE_OBJECT Add[ConnProviderCount];
    ULONG Count = 0;
    if (!Context->ProviderLost && !Context->Closing) {
        for (unsigned Index = 0; Index < ConnProviderCount; ++Index) {
            PDEVICE_OBJECT Pdo = Context->Providers[Index];
            if (Pdo && !ContainsPdo(Old, Pdo)) {
                Add[Count++] = Pdo;
            }
        }
    }
    NTSTATUS Status = STATUS_SUCCESS;
    if (OldCount > MAXULONG - Count) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
    } else if (Count || !Old) {
        SIZE_T Size = FIELD_OFFSET(DEVICE_RELATIONS, Objects) +
                      (SIZE_T)(OldCount + Count) * sizeof(Add[0]);
        PDEVICE_RELATIONS Next = ExAllocatePool2(POOL_FLAG_PAGED, Size, CONN_RELATIONS_TAG);
        if (!Next) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            Next->Count = OldCount + Count;
            if (OldCount) {
                RtlCopyMemory(Next->Objects, Old->Objects, OldCount * sizeof(Add[0]));
            }
            for (ULONG Index = 0; Index < Count; ++Index) {
                ObReferenceObject(Add[Index]);
                Next->Objects[OldCount + Index] = Add[Index];
            }
            if (Old) {
                ExFreePool(Old);
            }
            Irp->IoStatus.Information = (ULONG_PTR)Next;
            Irp->IoStatus.Status = STATUS_SUCCESS;
        }
    }
    WdfWaitLockRelease(Driver->Lock);
    return Status;
}

NTSTATUS ConnQueryRelations(WDFDEVICE Device, PIRP Irp)
{
    if (IoGetCurrentIrpStackLocation(Irp)->Parameters.QueryDeviceRelations.Type == PowerRelations) {
        NTSTATUS Status = ReportPowerRelations(Device, Irp);
        if (!NT_SUCCESS(Status)) {
            Irp->IoStatus.Status = Status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return Status;
        }
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

NTSTATUS ConnAddDevice(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS Callbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Callbacks);
    Callbacks.EvtDevicePrepareHardware = ConnPrepareHardware;
    Callbacks.EvtDeviceReleaseHardware = ConnReleaseHardware;
    Callbacks.EvtDeviceD0Entry = ConnD0Entry;
    Callbacks.EvtDeviceD0EntryPostInterruptsEnabled = ConnD0EntryPostInterruptsEnabled;
    Callbacks.EvtDeviceD0Exit = ConnD0Exit;
    Callbacks.EvtDeviceD0ExitPreInterruptsDisabled = ConnD0ExitPreInterruptsDisabled;
    Callbacks.EvtDeviceSurpriseRemoval = ConnSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Callbacks);

    UCHAR Minor = IRP_MN_QUERY_DEVICE_RELATIONS;
    NTSTATUS Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, ConnQueryRelations, IRP_MJ_PNP, &Minor, 1);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, CONN_DEVICE);
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Attributes.SynchronizationScope = WdfSynchronizationScopeNone;
    WDFDEVICE Device;
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    CONN_DEVICE *Context = ConnDevice(Device);
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfWaitLockCreate(&Attributes, &Context->WlanStopLock);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    KeInitializeDpc(&Context->WlanDpc, ConnWlanDpc, Context);
    KeInitializeDpc(&Context->RadioWakeDpc, ConnRadioWakeDpc, Context);
    KeInitializeSpinLock(&Context->RadioWakeLock);
    MTK_CONN_BTIF_INTERFACE Btif = {
        {FIELD_OFFSET(MTK_CONN_BTIF_INTERFACE, ClaimSession), 1, Device,
         BtifInterfaceReference, BtifInterfaceDereference},
        BtifAcquire, BtifAccess, BtifRelease, BtifClaimSession
    };
    WDF_QUERY_INTERFACE_CONFIG Query;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Btif.Header, &GUID_MTK_CONN_BTIF_INTERFACE_V1, NULL);
    Status = WdfDeviceAddQueryInterface(Device, &Query);
    if (Status == STATUS_SUCCESS) {
        Btif.Header.Size = sizeof(Btif);
        Btif.Header.Version = MTK_CONN_BTIF_INTERFACE_VERSION;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Btif.Header, &GUID_MTK_CONN_BTIF_INTERFACE_V2, NULL);
        Status = WdfDeviceAddQueryInterface(Device, &Query);
    }
    if (Status == STATUS_SUCCESS) {
        MTK_CONN_BTIF_INTERFACE_V3 Full = { Btif, BtifGetAdie };
        Full.V2.Header.Size = sizeof(Full);
        Full.V2.Header.Version = MTK_CONN_BTIF_VERSION_3;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Full.V2.Header, &GUID_MTK_CONN_BTIF_INTERFACE_V3, NULL);
        Status = WdfDeviceAddQueryInterface(Device, &Query);
    }
    if (Status == STATUS_SUCCESS) {
        MTK_CONN_BTIF_INTERFACE_V4 Shared = {{Btif, BtifGetAdie}, BtifBindRadio};
        Shared.V3.V2.Header.Size = sizeof(Shared);
        Shared.V3.V2.Header.Version = MTK_CONN_BTIF_VERSION_4;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Shared.V3.V2.Header, &GUID_MTK_CONN_BTIF_INTERFACE_V4, NULL);
        Status = WdfDeviceAddQueryInterface(Device, &Query);
    }
    if (Status == STATUS_SUCCESS) {
        MTK_CONN_WLAN_INTERFACE Wlan = {
            {sizeof(Wlan), MTK_CONN_WLAN_INTERFACE_VERSION, Device,
             BtifInterfaceReference, BtifInterfaceDereference},
            WlanAcquire, WlanEmiWrite, WlanSetInterrupt, WlanRelease
        };
        WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Wlan.Header, &GUID_MTK_CONN_WLAN_INTERFACE_V2, NULL);
        Status = WdfDeviceAddQueryInterface(Device, &Query);
    }
    if (Status == STATUS_SUCCESS) {
        MTK_CONN_SCO_INTERFACE Sco = {
            {sizeof(Sco), MTK_CONN_SCO_INTERFACE_VERSION, Device,
             BtifInterfaceReference, BtifInterfaceDereference},
            ScoAcquire, ScoQueueTx, ScoReadRx, ScoRelease
        };
        WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Sco.Header, &GUID_MTK_CONN_SCO_INTERFACE_V1, NULL);
        Status = WdfDeviceAddQueryInterface(Device, &Query);
    }
    if (Status == STATUS_SUCCESS) {
        MTK_CONN_SCO_PCM_INTERFACE Pcm = {
            {sizeof(Pcm), MTK_CONN_SCO_PCM_INTERFACE_VERSION, Device,
             BtifInterfaceReference, BtifInterfaceDereference},
            ScoPcmAcquire, ScoPcmQueueTx, ScoPcmReadRx, ScoPcmRelease
        };
        WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Pcm.Header, &GUID_MTK_CONN_SCO_PCM_INTERFACE_V1, NULL);
        Status = WdfDeviceAddQueryInterface(Device, &Query);
    }
    if (Status == STATUS_SUCCESS) {
        MTK_CONN_SCO_PCM_INTERFACE_V2 Pcm = {
            {
                {sizeof(Pcm), MTK_CONN_SCO_PCM_INTERFACE_VERSION_2, Device,
                 BtifInterfaceReference, BtifInterfaceDereference},
                ScoPcmAcquire, ScoPcmQueueTx, ScoPcmReadRx, ScoPcmRelease
            },
            ScoPcmGetTxProgress, ScoPcmResetDirections
        };
        WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, &Pcm.V1.Header, &GUID_MTK_CONN_SCO_PCM_INTERFACE_V2, NULL);
        Status = WdfDeviceAddQueryInterface(Device, &Query);
    }
    if (Status == STATUS_SUCCESS)
        Status = WdfDeviceCreateDeviceInterface(Device, &GUID_DEVINTERFACE_MTK_CONN_BTIF, NULL);
    if (Status == STATUS_SUCCESS) {
        WdfDeviceSetDeviceInterfaceStateEx(Device, &GUID_DEVINTERFACE_MTK_CONN_BTIF, NULL, FALSE);
        WDF_TIMER_CONFIG Timer;
        WDF_TIMER_CONFIG_INIT(&Timer, ConnPrmReadyTimer);
        Timer.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
        Attributes.ParentObject = Device;
        Attributes.ExecutionLevel = WdfExecutionLevelPassive;
        Status = WdfTimerCreate(&Timer, &Attributes, &Context->PrmTimer);
    }
    if (Status == STATUS_SUCCESS) {
        CONN_DEVICE *Context = ConnDevice(Device);
        CONN_DRIVER *Owner = DriverFor(Device);
        Context->RadioPdos = (MTK_CONN_RADIO_PDOS){
            .Lock = Owner->Lock, .Channels = &Context->RadioChannels, .Hardware = &Owner->Hardware,
            .Wake = &Context->RadioWake, .WakeContext = &Context->RadioWakeContext};
        Status = MtkConnCreateRadioPdos(Device, &Context->RadioPdos);
    }
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
}

VOID ConnUnload(WDFDRIVER Driver)
{
    T70_TRACE_ENTRY();
    MTK_CONN_BOOTSTRAP *Hardware = &ConnDriver(Driver)->Hardware;
    if (Hardware->Emi) {
        // Resources are gone. Providers keep any outstanding lease alive.
        // The CONN remap may still reference EMI, so keep those pages pinned.
        ReleaseInterface(&Hardware->GpsLna.Header);
        ReleaseInterface(&Hardware->Pins.Header);
        ReleaseInterface(&Hardware->Power.Header);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "MtkConn: DMA reservation still in use on unload\n");
    }
    T70_TRACE_DONE();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Object, PUNICODE_STRING Path)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, ConnAddDevice);
    Config.EvtDriverUnload = ConnUnload;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, CONN_DRIVER);
    WDFDRIVER Driver;
    NTSTATUS Status = WdfDriverCreate(Object, Path, &Attributes, &Config, &Driver);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Driver;
    return (NTSTATUS)T70_TRACE_RESULT(WdfWaitLockCreate(&Attributes, &ConnDriver(Driver)->Lock));
}

#undef T70_TRACE_DRIVER
