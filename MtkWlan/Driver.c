// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * MT6789 Wi-Fi station (WLN0, ACPI\HANA67B0): KMDF + NetAdapterCx + WiFiCx
 * front end over the portable station core (WlanCore.h).
 *
 * WLN0 has no resources of its own. It opens WCN0 (MtkConn) through the
 * GUID_DEVINTERFACE_MTK_CONN_BTIF device interface, queries the CONN WLAN
 * lease interface (ConnWlanInterface.h) and, while in D0, borrows WCN0's
 * CONN aperture, consys EMI window and WLAN interrupt through that lease.
 * WCN0 is reported in PowerRelations so it stays in D0 until WLN0 left it.
 *
 * Start (Front.c): PrepareHardware opens WCN0 and the interface and maps
 * LK's Wi-Fi reservation for WFDMA; D0 entry acquires the lease, reads
 * WIFI_RAM_CODE for the lease's A-die from the driver directory, starts the
 * core and applies the MAC address; D0EntryPostInterruptsEnabled reports
 * the WiFiCx capabilities once (they come from the running firmware); WiFiCx
 * then creates the station adapter through WlanCreateAdapter.
 *
 * Diagnostic records (PASSIVE only), under the device's "Device Parameters"
 * key (HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67B0\<instance>):
 *   MtkWlanStage    REG_DWORD stage where the last start ended (Started = 0)
 *   MtkWlanStatus   REG_DWORD its NTSTATUS
 *   MtkWlanDetail   REG_DWORD stage detail (Started: A-die; Interface: the
 *                   query status; Dma: WLAN_RESERVED_RESULT; CoreInit:
 *                   MTK_WLAN_STATUS; CoreStart: core-provided detail)
 *   MtkWlanNvramStatus REG_DWORD last read of the device calibration record
 *   MtkWlanDiag     REG_BINARY counters, layout in Diag.h
 *   MtkWlanFwdlDiag REG_BINARY failed FWDL snapshot, versioned layout in Diag.h
 *   MtkWlanAddress  REG_BINARY 6 bytes, the locally administered address used
 *                   when the firmware reports none
 */
#include "Device.h"
#include "ReservedMemory.h"
#include "../MtkNvData/MtkNvData.h"
#include "../MtkConn/RadioNvramInterface.h"
#define T70_TRACE_DRIVER "MtkWlan"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"

#define WLAN_FIRMWARE_MAX_BYTES (4U * 1024U * 1024U)

/* Boot handoff page: magic, then address and size of the device tree LK
 * passed on. UEFI keeps the page, the tree and every /reserved-memory child
 * out of the OS memory map (t70proPkg MemoryMapLib). */
#define WLAN_HANDOFF 0x43f7f000LL
#define WLAN_HANDOFF_MAGIC 0x0000000148303754ULL
#define WLAN_TREE_FIRST 0x47c80000ULL
#define WLAN_TREE_END 0x48080000ULL
#define WLAN_TREE_MAX_BYTES 0x200000ULL

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD WlanAddDevice;
EVT_WDF_DEVICE_PREPARE_HARDWARE WlanPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE WlanReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY WlanD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED WlanD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT WlanD0Exit;
EVT_WDF_DEVICE_SURPRISE_REMOVAL WlanSurpriseRemoval;
EVT_WDF_OBJECT_CONTEXT_CLEANUP WlanDeviceCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP WlanAdapterCleanup;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS WlanQueryRelations;
EVT_WDF_IO_TARGET_QUERY_REMOVE WlanProviderQueryRemove;
EVT_WDF_IO_TARGET_REMOVE_COMPLETE WlanProviderRemoved;
EVT_WIFI_DEVICE_SEND_COMMAND WlanSendCommand;
EVT_WIFI_DEVICE_CREATE_ADAPTER WlanCreateAdapter;
EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE WlanCreateWifiDirectDevice;
EVT_WDF_TIMER WlanTick;
static EVT_WDF_TIMER WlanLifecycleTimer;
EVT_WDF_WORKITEM WlanWork;
KDEFERRED_ROUTINE WlanServiceDpc;
MTK_CONN_WLAN_REVOKE WlanConnRevoke;
static MTK_CONN_WLAN_READY WlanRecoveryReady;
MTK_CONN_WLAN_INTERRUPT WlanConnInterrupt;

/* WDI and windot11 values the OS-independent layer uses without the WDK. */
C_ASSERT(STATION_HEADER_BYTES == sizeof(WDI_MESSAGE_HEADER));
C_ASSERT(FRONT_STATUS_PENDING == STATUS_PENDING);
C_ASSERT(FRONT_STATUS_DEVICE_NOT_READY == STATUS_DEVICE_NOT_READY);
C_ASSERT(FRONT_STATUS_DEVICE_BUSY == STATUS_DEVICE_BUSY);
C_ASSERT(FRONT_STATUS_INVALID_DEVICE_STATE == STATUS_INVALID_DEVICE_STATE);
C_ASSERT(FRONT_STATUS_INVALID_IMAGE_FORMAT == STATUS_INVALID_IMAGE_FORMAT);
C_ASSERT(FRONT_STATUS_IO_DEVICE_ERROR == STATUS_IO_DEVICE_ERROR);
C_ASSERT(FRONT_STATUS_DEVICE_REMOVED == STATUS_DEVICE_REMOVED);
C_ASSERT(FRONT_STATUS_IO_TIMEOUT == STATUS_IO_TIMEOUT);
C_ASSERT(FRONT_STATUS_NOT_SUPPORTED == STATUS_NOT_SUPPORTED);
C_ASSERT(FRONT_STATUS_INSUFFICIENT_RESOURCES == STATUS_INSUFFICIENT_RESOURCES);

static NTSTATUS ExactStatus(NTSTATUS Status)
{
    return Status != STATUS_SUCCESS && NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
}

static uint64_t WlanNowUs(void)
{
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter) / 10U;
}

/* ---- Core lock and deferred delivery ----------------------------------- */

typedef enum { OutboxComplete = 1, OutboxIndicate, OutboxLink } OUTBOX_KIND;

typedef struct {
    ULONG Kind;
    ULONG Size;             // record bytes, multiple of 8
    WIFIREQUEST Request;
    NTSTATUS Status;
    ULONG Written;
    ULONG Needed;
    USHORT MessageId;
    USHORT Reserved;
    ULONG DataBytes;
} OUTBOX_RECORD;
C_ASSERT(sizeof(OUTBOX_RECORD) % 8 == 0);

/* The D0 datapath can call these helpers at DISPATCH_LEVEL. Keep the
 * firmware driver-owned for D0; the LPCTL acquire poll belongs only in the
 * serialized lifecycle path, never under this spin lock. */
VOID WlanLockCore(WLAN_DEVICE *Wlan)
{
    WdfSpinLockAcquire(Wlan->CoreLock);
}

VOID WlanUnlockCore(WLAN_DEVICE *Wlan)
{
    WdfSpinLockRelease(Wlan->CoreLock);
}

/* Appends a record; completions may use the reserve, indications may not. */
static BOOLEAN OutboxPut(WLAN_DEVICE *Wlan, const OUTBOX_RECORD *Record, const VOID *Data)
{
    ULONG Size = (ULONG)((sizeof(OUTBOX_RECORD) + Record->DataBytes + 7U) & ~7U);
    ULONG Limit = WLAN_OUTBOX_BYTES - (Record->Kind == OutboxIndicate ? WLAN_OUTBOX_RESERVE : 0U);
    KIRQL Irql;
    BOOLEAN Stored = FALSE;
    if (Record->DataBytes > WLAN_OUTBOX_BYTES) {
        return FALSE;
    }
    KeAcquireSpinLock(&Wlan->OutboxLock, &Irql);
    ULONG Waste = Wlan->OutTail + Size > WLAN_OUTBOX_BYTES ? WLAN_OUTBOX_BYTES - Wlan->OutTail : 0U;
    if (Wlan->OutUsed + Waste + Size <= Limit) {
        if (Waste) {
            // The consumer skips the tail end when its head reaches it.
            if (Waste >= sizeof(OUTBOX_RECORD)) {
                OUTBOX_RECORD *Skip = (OUTBOX_RECORD *)(Wlan->Outbox + Wlan->OutTail);
                RtlZeroMemory(Skip, sizeof(*Skip));
                Skip->Size = Waste;
            }
            Wlan->OutUsed += Waste;
            Wlan->OutTail = 0;
        }
        OUTBOX_RECORD *Slot = (OUTBOX_RECORD *)(Wlan->Outbox + Wlan->OutTail);
        *Slot = *Record;
        Slot->Size = Size;
        if (Record->DataBytes) {
            RtlCopyMemory(Slot + 1, Data, Record->DataBytes);
        }
        Wlan->OutTail = (Wlan->OutTail + Size) % WLAN_OUTBOX_BYTES;
        Wlan->OutUsed += Size;
        Stored = TRUE;
    }
    KeReleaseSpinLock(&Wlan->OutboxLock, Irql);
    return Stored;
}

static VOID SetLinkState(NETADAPTER Adapter, BOOLEAN Up, uint32_t Kbps)
{
    NET_ADAPTER_LINK_STATE State;
    if (Up) {
        ULONG64 Bits = Kbps ? (ULONG64)Kbps * 1000U : NET_ADAPTER_LINK_SPEED_UNKNOWN;
        NET_ADAPTER_LINK_STATE_INIT(&State, Bits, MediaConnectStateConnected, MediaDuplexStateUnknown,
                                    NetAdapterPauseFunctionTypeUnsupported, NetAdapterAutoNegotiationFlagNone);
    } else {
        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&State);
    }
    NetAdapterSetLinkState(Adapter, &State);
}

/* Delivers records in order. One drainer at a time keeps M3 before M4. */
static VOID OutboxDrain(WLAN_DEVICE *Wlan)
{
    KIRQL Irql;
    KeAcquireSpinLock(&Wlan->OutboxLock, &Irql);
    if (Wlan->Draining) {
        KeReleaseSpinLock(&Wlan->OutboxLock, Irql);
        return;
    }
    Wlan->Draining = TRUE;
    for (;;) {
        if (!Wlan->OutUsed) {
            break;
        }
        if (WLAN_OUTBOX_BYTES - Wlan->OutHead < sizeof(OUTBOX_RECORD)) {
            Wlan->OutUsed -= WLAN_OUTBOX_BYTES - Wlan->OutHead;
            Wlan->OutHead = 0;
            continue;
        }
        OUTBOX_RECORD *Record = (OUTBOX_RECORD *)(Wlan->Outbox + Wlan->OutHead);
        OUTBOX_RECORD Copy = *Record;
        NETADAPTER Adapter = Copy.Kind == OutboxLink ? Wlan->Adapter : NULL;
        if (Adapter) {
            WdfObjectReference(Adapter);
        }
        KeReleaseSpinLock(&Wlan->OutboxLock, Irql);
        if (Copy.Kind == OutboxComplete) {
            if (Copy.Needed) {
                WifiRequestSetBytesNeeded(Copy.Request, Copy.Needed);
            }
            WifiRequestComplete(Copy.Request, Copy.Status, Copy.Written);
        } else if (Copy.Kind == OutboxIndicate) {
            WDF_OBJECT_ATTRIBUTES Attributes;
            WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
            Attributes.ParentObject = Wlan->Device;
            WDFMEMORY Memory;
            // The record stays in place until the indication returns.
            if (NT_SUCCESS(WdfMemoryCreatePreallocated(&Attributes, Record + 1, Copy.DataBytes, &Memory))) {
                WifiDeviceReceiveIndication(Wlan->Device, Copy.MessageId, Memory);
                WdfObjectDelete(Memory);
            }
        } else if (Adapter) {
            SetLinkState(Adapter, Copy.Status == STATUS_SUCCESS, Copy.Written);
            WdfObjectDereference(Adapter);
        }
        KeAcquireSpinLock(&Wlan->OutboxLock, &Irql);
        Wlan->OutHead = (Wlan->OutHead + Copy.Size) % WLAN_OUTBOX_BYTES;
        Wlan->OutUsed -= Copy.Size;
    }
    Wlan->OutHead = Wlan->OutTail = 0;
    Wlan->Draining = FALSE;
    KeReleaseSpinLock(&Wlan->OutboxLock, Irql);
}

/* CoreLock is held. Re-arm only when the absolute due time changed, so a
 * packet interrupt does not restart an otherwise stable idle-quality timer. */
static VOID WlanScheduleTickLocked(WLAN_DEVICE *Wlan)
{
    if (!Wlan->Tick || Wlan->TickStopping)
        return;
    const uint64_t Due = InterlockedCompareExchange(&Wlan->D0Active, 0, 0) && !Wlan->Removed ?
                         FrontNextTickDueUs(&Wlan->Front) : 0;
    if (!Due) {
        if (Wlan->TickArmed)
            WdfTimerStop(Wlan->Tick, FALSE);
        Wlan->TickArmed = FALSE;
        Wlan->TickDueUs = 0;
        return;
    }
    /* An already-armed earlier tick can satisfy a later deadline too. This
     * keeps recurring retry hints from restarting the timer on every packet. */
    if (Wlan->TickArmed && Wlan->TickDueUs <= Due)
        return;
    const uint64_t Now = WlanNowUs();
    uint64_t DelayMs = Due <= Now ? 1U : (Due - Now + 999U) / 1000U;
    if (DelayMs > MAXULONG)
        DelayMs = MAXULONG;
    Wlan->TickDueUs = Due;
    Wlan->TickArmed = TRUE;
    WdfTimerStart(Wlan->Tick, WDF_REL_TIMEOUT_IN_MS((ULONG)DelayMs));
}

VOID WlanUnlockCoreAndFlush(WLAN_DEVICE *Wlan)
{
    NETPACKETQUEUE TxQueues[WLAN_TX_DEMUX_QUEUES] = {0};
    NETPACKETQUEUE RxQueue = Wlan->RxKick ? Wlan->RxQueue : NULL;
    if (Wlan->TxKick) {
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(TxQueues); ++Index) {
            if (Wlan->TxQueueNotify[Index] && Wlan->TxQueues[Index]) {
                TxQueues[Index] = Wlan->TxQueues[Index];
                WdfObjectReference(TxQueues[Index]);
            }
        }
    }
    Wlan->TxKick = FALSE;
    Wlan->RxKick = FALSE;
    if (RxQueue) {
        WdfObjectReference(RxQueue);
    }
    WlanScheduleTickLocked(Wlan);
    WdfSpinLockRelease(Wlan->CoreLock);
    OutboxDrain(Wlan);
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(TxQueues); ++Index) {
        if (TxQueues[Index]) {
            NetTxQueueNotifyMoreCompletedPacketsAvailable(TxQueues[Index]);
            WdfObjectDereference(TxQueues[Index]);
        }
    }
    if (RxQueue) {
        if (InterlockedCompareExchange(&Wlan->RxNotify, 0, 0)) {
            NetRxQueueNotifyMoreReceivedPacketsAvailable(RxQueue);
        }
        WdfObjectDereference(RxQueue);
    }
}

/* ---- Records ----------------------------------------------------------- */

static NTSTATUS WlanRecordKey(WLAN_DEVICE *Wlan, ULONG Access, HANDLE *Key)
{
    *Key = NULL;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    return IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(Wlan->Device), PLUGPLAY_REGKEY_DEVICE,
                                   Access, Key);
}

static void OsRecordStart(void *Context, uint32_t Stage, int32_t Status, uint32_t Detail)
{
    static const WCHAR *const Names[] = {L"MtkWlanStage", L"MtkWlanStatus", L"MtkWlanDetail"};
    ULONG Values[] = {Stage, (ULONG)Status, Detail};
    HANDLE Key;
    if (NT_SUCCESS(WlanRecordKey(Context, KEY_SET_VALUE, &Key))) {
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(Names); ++Index) {
            UNICODE_STRING Name;
            RtlInitUnicodeString(&Name, Names[Index]);
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Values[Index], sizeof(ULONG));
        }
        ZwClose(Key);
    }
    if (!NT_SUCCESS(Status))
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
                   "MtkWlan: start stage %lu status 0x%08lx detail 0x%08lx\n", Stage, (ULONG)Status, Detail);
}

static VOID WlanRecordLifecycle(WLAN_DEVICE *Wlan, PCWSTR Name, const char *Phase, NTSTATUS Status)
{
    HANDLE Key;
    if (!NT_SUCCESS(Status))
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
                   "MtkWlan: %s status 0x%08lx\n", Phase, (ULONG)Status);
    if (NT_SUCCESS(WlanRecordKey(Wlan, KEY_SET_VALUE, &Key))) {
        UNICODE_STRING ValueName;
        RtlInitUnicodeString(&ValueName, Name);
        (void)ZwSetValueKey(Key, &ValueName, 0, REG_DWORD, &Status, sizeof(Status));
        ZwClose(Key);
    }
}

static VOID WlanWriteDiag(WLAN_DEVICE *Wlan)
{
    MTK_WLAN_DIAG Diag;
    MTK_WLAN_FWDL_DIAG FwdlDiag;
    BOOLEAN ConnectRecordValid;
    ULONG ConnectRecordStage, ConnectRecordStatus, ConnectRecordCandidates;
    ULONG ConnectRecordHostBss, ConnectRecordMissingBssData;
    UCHAR Bytes[sizeof(MTK_WLAN_DIAG)];
    UCHAR FwdlBytes[sizeof(MTK_WLAN_FWDL_DIAG)];
    HANDLE Key;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    WlanLockCore(Wlan);
    Diag = Wlan->Front.Diag;
    FwdlDiag = Wlan->FwdlDiag;
    ConnectRecordValid = Wlan->Front.Station.ConnectRecordValid;
    ConnectRecordStage = Wlan->Front.Station.ConnectRecordStage;
    ConnectRecordStatus = Wlan->Front.Station.ConnectRecordStatus;
    ConnectRecordCandidates = Wlan->Front.Station.ConnectRecordCandidates;
    ConnectRecordHostBss = Wlan->Front.Station.ConnectRecordHostBss;
    ConnectRecordMissingBssData = Wlan->Front.Station.ConnectRecordMissingBssData;
    WlanUnlockCore(Wlan);
    Diag.Interrupts = (uint32_t)InterlockedCompareExchange(&Wlan->Interrupts, 0, 0);
    ULONG Length = MtkWlanDiagSerialize(&Diag, WlanNowUs(), Bytes, sizeof(Bytes));
    if (Length && NT_SUCCESS(WlanRecordKey(Wlan, KEY_SET_VALUE, &Key))) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, L"MtkWlanDiag");
        (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, Bytes, Length);
        if (ConnectRecordValid) {
            RtlInitUnicodeString(&Name, L"MtkWlanConnectStage");
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &ConnectRecordStage, sizeof(ConnectRecordStage));
            RtlInitUnicodeString(&Name, L"MtkWlanConnectTaskStatus");
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &ConnectRecordStatus, sizeof(ConnectRecordStatus));
            RtlInitUnicodeString(&Name, L"MtkWlanConnectCandidateCount");
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &ConnectRecordCandidates,
                                sizeof(ConnectRecordCandidates));
            RtlInitUnicodeString(&Name, L"MtkWlanConnectHostBssCount");
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &ConnectRecordHostBss, sizeof(ConnectRecordHostBss));
            RtlInitUnicodeString(&Name, L"MtkWlanConnectMissingBssDataCount");
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &ConnectRecordMissingBssData,
                                sizeof(ConnectRecordMissingBssData));
        }
        RtlInitUnicodeString(&Name, L"MtkWlanFwdlDiag");
        if (FwdlDiag.Valid) {
            ULONG FwdlLength = MtkWlanFwdlDiagSerialize(&FwdlDiag, FwdlBytes, sizeof(FwdlBytes));
            if (FwdlLength != 0) {
                (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, FwdlBytes, FwdlLength);
            }
        } else {
            (void)ZwDeleteValueKey(Key, &Name);
        }
        ZwClose(Key);
    }
}

/* Called by the core before failed-start cleanup stops WFDMA. Copy only;
 * WlanWriteDiag persists this separate record after cleanup returns. */
static VOID PlatformFwdlFailureDiag(void *Context, const MTK_WLAN_FWDL_DIAG *Diag)
{
    WLAN_DEVICE *Wlan = Context;
    WlanLockCore(Wlan);
    Wlan->FwdlDiag = *Diag;
    Wlan->FwdlDiag.Attempt = Wlan->Front.Diag.StartFailures + 1U;
    WlanUnlockCore(Wlan);
}

static bool OsAddressLoad(void *Context, uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + MTK_WLAN_ETH_ALEN];
    } Data;
    UNICODE_STRING Name;
    HANDLE Key;
    ULONG Length = 0;
    if (!NT_SUCCESS(WlanRecordKey(Context, KEY_QUERY_VALUE, &Key))) {
        return false;
    }
    RtlInitUnicodeString(&Name, L"MtkWlanAddress");
    NTSTATUS Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Data, sizeof(Data), &Length);
    ZwClose(Key);
    if (!NT_SUCCESS(Status) || Data.Info.Type != REG_BINARY || Data.Info.DataLength != MTK_WLAN_ETH_ALEN) {
        return false;
    }
    RtlCopyMemory(Address, Data.Info.Data, MTK_WLAN_ETH_ALEN);
    return true;
}

static void OsAddressStore(void *Context, const uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    UNICODE_STRING Name;
    HANDLE Key;
    if (!NT_SUCCESS(WlanRecordKey(Context, KEY_SET_VALUE, &Key))) {
        return;
    }
    RtlInitUnicodeString(&Name, L"MtkWlanAddress");
    (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Address, MTK_WLAN_ETH_ALEN);
    ZwClose(Key);
}

/* ntoskrnl export, declared in ntifs.h (not included next to wdf.h). */
NTSYSAPI ULONG NTAPI RtlRandomEx(_Inout_ PULONG Seed);

static void OsRandom(void *Context, uint8_t *Bytes, uint32_t Count)
{
    UNREFERENCED_PARAMETER(Context);
    ULONG Seed = (ULONG)KeQueryPerformanceCounter(NULL).QuadPart ^ (ULONG)KeQueryInterruptTime() ^
                 (ULONG)(ULONG_PTR)Bytes;
    for (uint32_t Index = 0; Index < Count; ++Index) {
        Bytes[Index] = (uint8_t)(RtlRandomEx(&Seed) >> 7);
    }
}

/* ---- WCN0 provider, interface and lease --------------------------------- */

NTSTATUS WlanProviderQueryRemove(WDFIOTARGET Target)
{
    // WCN0 is removed only after its dependents (WLN0) stopped.
    UNREFERENCED_PARAMETER(Target);
    return STATUS_DEVICE_BUSY;
}

static VOID WlanDropInterface(WLAN_DEVICE *Wlan)
{
    if (Wlan->FirmwareProvider.Header.InterfaceDereference) {
        Wlan->FirmwareProvider.Header.InterfaceDereference(Wlan->FirmwareProvider.Header.Context);
        RtlZeroMemory(&Wlan->FirmwareProvider, sizeof(Wlan->FirmwareProvider));
    }
    if (Wlan->Recovery.Header.InterfaceDereference) {
        Wlan->Recovery.Header.InterfaceDereference(Wlan->Recovery.Header.Context);
        RtlZeroMemory(&Wlan->Recovery, sizeof(Wlan->Recovery));
    }
    if (Wlan->ConnHeld && Wlan->Conn.Header.InterfaceDereference) {
        Wlan->Conn.Header.InterfaceDereference(Wlan->Conn.Header.Context);
    }
    Wlan->ConnHeld = FALSE;
    RtlZeroMemory(&Wlan->Conn, sizeof(Wlan->Conn));
}

VOID WlanProviderRemoved(WDFIOTARGET Target)
{
    WLAN_DEVICE *Wlan = WlanContext(WdfIoTargetGetDevice(Target));
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    BOOLEAN Active = Wlan->Target == Target && !Wlan->Removed;
    if (Active) {
        Wlan->Removed = TRUE;
        // WCN0 vanished: its aperture is gone. Stop without touching it.
        Wlan->Window = NULL;
        (void)FrontRevoke(&Wlan->Front, false);
    }
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    WdfIoTargetClose(Target);
    if (Active) {
        IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Wlan->Device), PowerRelations);
        WdfDeviceSetFailed(Wlan->Device, WdfDeviceFailedNoRestart);
    }
}

/* The provider WlanQueryRelations reports. */
static PDEVICE_OBJECT WlanSetProvider(WLAN_DEVICE *Wlan, PDEVICE_OBJECT Provider)
{
    KIRQL Irql;
    KeAcquireSpinLock(&Wlan->ProviderLock, &Irql);
    PDEVICE_OBJECT Previous = Wlan->Provider;
    Wlan->Provider = Provider;
    KeReleaseSpinLock(&Wlan->ProviderLock, Irql);
    IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Wlan->Device), PowerRelations);
    return Previous;
}

static int32_t OsOpenProvider(void *Context)
{
    WLAN_DEVICE *Wlan = Context;
    PWSTR Paths = NULL;
    NTSTATUS Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_CONN_BTIF, NULL, 0, &Paths);
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    if (!Paths || !*Paths) {
        if (Paths) {
            ExFreePool(Paths);
        }
        return STATUS_DEVICE_NOT_READY;
    }
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, Paths);
    WDFIOTARGET Target = NULL;
    Status = Paths[Name.Length / sizeof(WCHAR) + 1] ? STATUS_DEVICE_CONFIGURATION_ERROR :
             WdfIoTargetCreate(Wlan->Device, WDF_NO_OBJECT_ATTRIBUTES, &Target);
    if (Status == STATUS_SUCCESS) {
        Wlan->Target = Target;
        WDF_IO_TARGET_OPEN_PARAMS Params;
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Params, &Name, FILE_READ_ATTRIBUTES);
        Params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
        Params.EvtIoTargetQueryRemove = WlanProviderQueryRemove;
        Params.EvtIoTargetRemoveComplete = WlanProviderRemoved;
        Status = WdfIoTargetOpen(Target, &Params);
    }
    ExFreePool(Paths);
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    PDEVICE_OBJECT Pdo = WdfIoTargetWdmGetTargetPhysicalDevice(Target);
    if (Wlan->Removed) {
        return STATUS_DEVICE_REMOVED;
    }
    if (!Pdo || Pdo == WdfDeviceWdmGetPhysicalDevice(Wlan->Device)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    ObReferenceObject(Pdo);
    // _DEP orders the start; PowerRelations keeps WCN0 in D0 while WLN0 is.
    (void)WlanSetProvider(Wlan, Pdo);
    return STATUS_SUCCESS;
}

static int32_t OsQueryInterface(void *Context)
{
    WLAN_DEVICE *Wlan = Context;
    MTK_CONN_WLAN_INTERFACE Conn;
    RtlZeroMemory(&Conn, sizeof(Conn));
    NTSTATUS Status = WdfIoTargetQueryForInterface(Wlan->Target, &GUID_MTK_CONN_WLAN_INTERFACE_V2,
                                                   &Conn.Header, sizeof(Conn), MTK_CONN_WLAN_INTERFACE_VERSION,
                                                   NULL);
    if (Status == STATUS_SUCCESS &&
        (Conn.Header.Size != sizeof(Conn) || Conn.Header.Version != MTK_CONN_WLAN_INTERFACE_VERSION ||
         !Conn.Header.Context || !Conn.Header.InterfaceReference || !Conn.Header.InterfaceDereference ||
         !Conn.Acquire || !Conn.EmiWrite || !Conn.SetInterrupt || !Conn.Release)) {
        if (Conn.Header.InterfaceDereference) {
            Conn.Header.InterfaceDereference(Conn.Header.Context);
        }
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Status != STATUS_SUCCESS) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
                   "MtkWlan: CONN WLAN interface missing (0x%08lx)\n", (ULONG)Status);
        return ExactStatus(Status);
    }
    Wlan->Conn = Conn;
    Wlan->ConnHeld = TRUE;
    MTK_CONN_WLAN_FIRMWARE_INTERFACE Firmware = {0};
    Status = WdfIoTargetQueryForInterface(Wlan->Target, &GUID_MTK_CONN_WLAN_FIRMWARE_INTERFACE,
        &Firmware.Header, sizeof(Firmware), MTK_CONN_WLAN_FIRMWARE_VERSION, NULL);
    if (Status == STATUS_SUCCESS &&
        Firmware.Header.Size == sizeof(Firmware) &&
        Firmware.Header.Version == MTK_CONN_WLAN_FIRMWARE_VERSION &&
        Firmware.Header.Context && Firmware.Header.InterfaceDereference && Firmware.GetImage) {
        Wlan->FirmwareProvider = Firmware;
    } else if (Status == STATUS_SUCCESS && Firmware.Header.InterfaceDereference) {
        Firmware.Header.InterfaceDereference(Firmware.Header.Context);
    }

    /* Older suppliers still provide normal D0 startup. A reset on those
     * versions uses the framework's device restart instead of a blocking
     * Acquire on a system worker. */
    MTK_CONN_WLAN_RECOVERY_INTERFACE Recovery = {0};
    Status = WdfIoTargetQueryForInterface(Wlan->Target, &GUID_MTK_CONN_WLAN_RECOVERY_INTERFACE,
                                          &Recovery.Header, sizeof(Recovery),
                                          MTK_CONN_WLAN_RECOVERY_VERSION, NULL);
    if (Status == STATUS_NOT_SUPPORTED)
        return STATUS_SUCCESS;
    if (Status != STATUS_SUCCESS)
        return ExactStatus(Status);
    if (Recovery.Header.Size != sizeof(Recovery) ||
        Recovery.Header.Version != MTK_CONN_WLAN_RECOVERY_VERSION ||
        !Recovery.Header.Context || !Recovery.Header.InterfaceReference ||
        !Recovery.Header.InterfaceDereference || !Recovery.AcquireWhenReady || !Recovery.CancelReady) {
        if (Recovery.Header.InterfaceDereference)
            Recovery.Header.InterfaceDereference(Recovery.Header.Context);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Wlan->Recovery = Recovery;
    return STATUS_SUCCESS;
}

static WLAN_RESERVED_RESULT WlanReservation(ULONG Need, uint64_t *Base, uint64_t *Size)
{
    PHYSICAL_ADDRESS Address = {.QuadPart = WLAN_HANDOFF};
    const volatile ULONGLONG *Handoff = MmMapIoSpaceEx(Address, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    if (!Handoff) {
        return WlanReservedMapping;
    }
    const ULONGLONG Magic = Handoff[0], Tree = Handoff[1], Bytes = Handoff[2];
    MmUnmapIoSpace((PVOID)Handoff, PAGE_SIZE);
    if (Magic != WLAN_HANDOFF_MAGIC || (Tree & 7U) || Tree < WLAN_TREE_FIRST || Tree >= WLAN_TREE_END ||
        !Bytes || Bytes > WLAN_TREE_MAX_BYTES || Bytes > WLAN_TREE_END - Tree) {
        return WlanReservedHandoff;
    }
    const ULONG Words = (ULONG)((Bytes + 3U) / sizeof(ULONG));
    Address.QuadPart = (LONGLONG)Tree;
    const volatile ULONG *Source = MmMapIoSpaceEx(Address, Words * sizeof(ULONG), PAGE_READONLY | PAGE_NOCACHE);
    ULONG *Copy = ExAllocatePool2(POOL_FLAG_PAGED, Words * sizeof(ULONG), WLAN_POOL_TAG);
    WLAN_RESERVED_RESULT Result = WlanReservedMapping;
    if (Source && Copy) {
        for (ULONG Index = 0; Index < Words; ++Index) {
            Copy[Index] = Source[Index];
        }
        Result = WlanReservedFind((const uint8_t *)Copy, (uint32_t)Bytes, Need, Base, Size);
    }
    if (Copy) {
        ExFreePoolWithTag(Copy, WLAN_POOL_TAG);
    }
    if (Source) {
        MmUnmapIoSpace((PVOID)Source, Words * sizeof(ULONG));
    }
    return Result;
}

static BOOLEAN WlanOsOwns(uint64_t Base, uint64_t Size)
{
    PPHYSICAL_MEMORY_RANGE Ranges = MmGetPhysicalMemoryRanges();
    BOOLEAN Owned = !Ranges;
    for (ULONG Index = 0; Ranges && Ranges[Index].NumberOfBytes.QuadPart; ++Index) {
        const uint64_t First = (uint64_t)Ranges[Index].BaseAddress.QuadPart;
        Owned |= First < Base + Size && Base < First + (uint64_t)Ranges[Index].NumberOfBytes.QuadPart;
    }
    if (Ranges) {
        ExFreePool(Ranges);
    }
    return Owned;
}

/* The EMI MPU opens only LK's Wi-Fi reservation to WFDMA (ReservedMemory.h). */
static int32_t OsCreateDma(void *Context, uint32_t Bytes, MTK_WLAN_DMA_REGION *Region, uint32_t *Detail)
{
    UNREFERENCED_PARAMETER(Context);
    uint64_t Base = 0, Size = 0;
    volatile ULONG *Words = NULL;
    WLAN_RESERVED_RESULT Result = WlanReservation(Bytes, &Base, &Size);
    if (Result == WlanReservedOk && WlanOsOwns(Base, Size)) {
        Result = WlanReservedOsMemory;
    }
    if (Result == WlanReservedOk) {
        PHYSICAL_ADDRESS Address = {.QuadPart = (LONGLONG)Base};
        // Normal non-cacheable, as dma_alloc_coherent: WFDMA is not coherent.
        Words = MmMapIoSpaceEx(Address, Bytes, PAGE_READWRITE | PAGE_WRITECOMBINE);
        Result = Words ? WlanReservedOk : WlanReservedMapping;
    }
    *Detail = (uint32_t)Result;
    if (!Words) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (ULONG Index = 0; Index < Bytes / sizeof(*Words); ++Index) {
        Words[Index] = 0;
    }
    *Region = (MTK_WLAN_DMA_REGION){(volatile uint8_t *)Words, Base, Bytes};
    return STATUS_SUCCESS;
}

static VOID NTAPI WlanLeaseReference(PVOID Context)
{
    WdfObjectReference(((WLAN_DEVICE *)Context)->Device);
}

static VOID NTAPI WlanLeaseDereference(PVOID Context)
{
    WdfObjectDereference(((WLAN_DEVICE *)Context)->Device);
}

/* KMDF permits successive EvtWorkItem callbacks to overlap. Signal only
 * on idle -> pending. A running callback schedules the next batch on exit. */
static VOID WlanQueueWork(WLAN_DEVICE *Wlan, LONG Actions)
{
    if (InterlockedOr(&Wlan->Work, Actions) == 0)
        WdfWorkItemEnqueue(Wlan->Worker);
}

/* CONN owns the notification until it calls this routine or CancelReady
 * returns. Only queue work here. The supplier may still hold its lock. */
static VOID NTAPI WlanRecoveryReady(PVOID Context)
{
    WLAN_DEVICE *Wlan = Context;
    if (InterlockedCompareExchange(&Wlan->D0Active, 0, 0))
        WlanQueueWork(Wlan, WLAN_WORK_RECOVER | WLAN_WORK_RECORD);
}

static void OsCancelReady(void *Context)
{
    WLAN_DEVICE *Wlan = Context;
    /* An older supplier has no recovery interface: its resets go through
     * the framework's device restart, so there is nothing to cancel. */
    if (Wlan->Recovery.CancelReady)
        Wlan->Recovery.CancelReady(Wlan->Recovery.Header.Context, Wlan);
}

static int32_t OsAcquire(void *Context, uint32_t *Adie, bool Recovery)
{
    WLAN_DEVICE *Wlan = Context;
    MTK_CONN_WLAN_LEASE Lease;
    ULONGLONG Token = 0;
    RtlZeroMemory(&Lease, sizeof(Lease));
    Lease.Size = sizeof(Lease);
    if (!Wlan->ConnHeld || Wlan->Removed) {
        return STATUS_DEVICE_NOT_READY;
    }
    const MTK_CONN_WLAN_CLIENT Client = {
        Wlan, WlanLeaseReference, WlanLeaseDereference, WlanConnRevoke, WlanConnInterrupt
    };
    NTSTATUS Status;
    if (Recovery) {
        Status = Wlan->Recovery.AcquireWhenReady(Wlan->Recovery.Header.Context, &Client,
                                                 WlanRecoveryReady, &Token, &Lease);
        if (Status == STATUS_PENDING)
            return STATUS_PENDING;
    } else {
        Status = Wlan->Conn.Acquire(Wlan->Conn.Header.Context, &Client, &Token, &Lease);
    }
    if (Status == STATUS_SUCCESS &&
        (!Token || Lease.Size != sizeof(Lease) || !Lease.Window || Lease.WindowBytes < 0x100000U ||
         Lease.EmiOffset != MTK_CONN_WLAN_EMI_FIRST ||
         Lease.EmiBytes != MTK_CONN_WLAN_EMI_END - MTK_CONN_WLAN_EMI_FIRST)) {
        if (Token) {
            Wlan->LeaseReleaseStatus = Wlan->Conn.Release(Wlan->Conn.Header.Context, Token,
                                                            MTK_CONN_WLAN_RELEASE_DMA_STOPPED);
        }
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    Wlan->Token = Token;
    Wlan->Lease = Lease;
    Wlan->Window = Lease.Window;
    // The core routes Wi-Fi RAM regions only inside the lease's EMI window.
    Wlan->Platform.EmiOffset = Lease.EmiOffset;
    Wlan->Platform.EmiBytes = Lease.EmiBytes;
    *Adie = Lease.Adie;
    return STATUS_SUCCESS;
}

static void OsReleaseLease(void *Context, bool Quiesced, bool FirmwareReset)
{
    WLAN_DEVICE *Wlan = Context;
    ULONGLONG Token = Wlan->Token;
    Wlan->Window = NULL;
    Wlan->Token = 0;
    Wlan->Platform.EmiOffset = 0;
    Wlan->Platform.EmiBytes = 0;
    if (Token && Wlan->ConnHeld) {
        UCHAR Flags = 0;
        if (Quiesced) {
            Flags = MTK_CONN_WLAN_RELEASE_DMA_STOPPED;
            if (FirmwareReset) {
                Flags |= MTK_CONN_WLAN_RELEASE_FW_RESET;
            }
        }
        NTSTATUS Status = Wlan->Conn.Release(Wlan->Conn.Header.Context, Token, Flags);
        Wlan->LeaseReleaseStatus = Status;
        if (!NT_SUCCESS(Status))
            DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
                       "MtkWlan: WCN0 lease release flags 0x%x status 0x%08lx\n",
                       (unsigned)Flags, (ULONG)Status);
    }
}

static NTSTATUS WlanReadFile(HANDLE Directory, PCWSTR Filename, PUCHAR *Data, SIZE_T *Bytes)
{
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, Filename);
    OBJECT_ATTRIBUTES Attributes;
    InitializeObjectAttributes(&Attributes, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_DONT_REPARSE,
                               Directory, NULL);
    HANDLE File;
    IO_STATUS_BLOCK IoStatus;
    NTSTATUS Status = ZwOpenFile(&File, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &Attributes,
                                 &IoStatus, FILE_SHARE_READ, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    FILE_STANDARD_INFORMATION Information;
    PUCHAR Buffer = NULL;
    ULONG Size = 0;
    Status = ZwQueryInformationFile(File, &IoStatus, &Information, sizeof(Information), FileStandardInformation);
    if (Status == STATUS_SUCCESS && (IoStatus.Information < sizeof(Information) || Information.Directory ||
        Information.EndOfFile.QuadPart <= 0 || Information.EndOfFile.QuadPart > WLAN_FIRMWARE_MAX_BYTES)) {
        Status = STATUS_INVALID_IMAGE_FORMAT;
    }
    if (Status == STATUS_SUCCESS) {
        Size = (ULONG)Information.EndOfFile.QuadPart;
        Buffer = ExAllocatePool2(POOL_FLAG_PAGED, Size, WLAN_POOL_TAG);
        Status = Buffer ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    }
    if (Status == STATUS_SUCCESS) {
        LARGE_INTEGER Offset = {.QuadPart = 0};
        Status = ZwReadFile(File, NULL, NULL, NULL, &IoStatus, Buffer, Size, &Offset, NULL);
        if (Status == STATUS_SUCCESS && IoStatus.Information != Size) {
            Status = STATUS_END_OF_FILE;
        }
    }
    ZwClose(File);
    if (Status != STATUS_SUCCESS) {
        if (Buffer) {
            ExFreePoolWithTag(Buffer, WLAN_POOL_TAG);
        }
        return ExactStatus(Status);
    }
    *Data = Buffer;
    *Bytes = Size;
    return STATUS_SUCCESS;
}

static int32_t OsLoadFirmware(void *Context, uint32_t Adie, const uint8_t **Image, size_t *Bytes)
{
    WLAN_DEVICE *Wlan = Context;
    if (Wlan->FirmwareProvider.GetImage) {
        NTSTATUS Status = Wlan->FirmwareProvider.GetImage(Wlan->FirmwareProvider.Header.Context,
                                                           Wlan->Token, Adie, Image, Bytes);
        if (Status != STATUS_NOT_FOUND) return ExactStatus(Status);
    }
    // Stock gen4m soc2_2: A-die 0x6631 is flavor 1d, 0x6635 flavor 1e.
    PCWSTR Name = Adie == 0x6631U ? L"WIFI_RAM_CODE_soc2_2_1d_1.bin" :
                  Adie == 0x6635U ? L"WIFI_RAM_CODE_soc2_2_1e_1.bin" : NULL;
    if (!Name) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Wlan->Firmware && Wlan->FirmwareAdie != Adie) {
        ExFreePoolWithTag(Wlan->Firmware, WLAN_POOL_TAG);
        Wlan->Firmware = NULL;
    }
    if (!Wlan->Firmware) {
        HANDLE Directory;
        NTSTATUS Status = IoGetDriverDirectory(WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Wlan->Device)),
                                               DriverDirectoryImage, 0, &Directory);
        if (Status != STATUS_SUCCESS) {
            return ExactStatus(Status);
        }
        Status = WlanReadFile(Directory, Name, &Wlan->Firmware, &Wlan->FirmwareBytes);
        ZwClose(Directory);
        if (Status != STATUS_SUCCESS) {
            return Status;
        }
        Wlan->FirmwareAdie = Adie;
    }
    *Image = Wlan->Firmware;
    *Bytes = Wlan->FirmwareBytes;
    return STATUS_SUCCESS;
}

static void OsLockCore(void *Context)
{
    WlanLockCore(Context);
}

static void OsUnlockCore(void *Context)
{
    WLAN_DEVICE *Wlan = Context;
    if (!Wlan->Front.Running) {
        /* The adapter survives a CONN reset. Frames from the old association
         * must not be returned by the next RxAdvance on that adapter. */
        Wlan->Front.Diag.RxDrops += Wlan->RxCount;
        Wlan->RxHead = Wlan->RxCount = 0;
        Wlan->RxHeld = Wlan->RxKick = FALSE;
    }
    WlanUnlockCoreAndFlush(Wlan);
}

/* ---- Platform for the core --------------------------------------------- */

static uint32_t PlatformRead32(void *Context, uint32_t Offset)
{
    WLAN_DEVICE *Wlan = Context;
    volatile UCHAR *Window = Wlan->Window;
    if (!Window || (Offset & 3U) || Offset > Wlan->Lease.WindowBytes - sizeof(ULONG)) {
        return MAXULONG;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(Window + Offset));
}

static void PlatformWrite32(void *Context, uint32_t Offset, uint32_t Value)
{
    WLAN_DEVICE *Wlan = Context;
    volatile UCHAR *Window = Wlan->Window;
    if (Window && !(Offset & 3U) && Offset <= Wlan->Lease.WindowBytes - sizeof(ULONG)) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Window + Offset), Value);
    }
}

static void PlatformBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    // Full-system barrier: orders non-cacheable DMA memory against the
    // CONN registers in both directions.
    MemoryBarrier();
}

static VOID WlanLifecycleTimer(WDFTIMER Timer)
{
    WLAN_DEVICE *Wlan = WlanContext(WdfTimerGetParentObject(Timer));
    KeSetEvent(&Wlan->LifecycleDelayDone, IO_NO_INCREMENT, FALSE);
}

static void PlatformStallUs(void *Context, uint32_t Microseconds)
{
    WLAN_DEVICE *Wlan = Context;
    // Short DMA waits can run in the DPC. The millisecond waits run in
    // start/stop/recovery at PASSIVE_LEVEL, serialized by LifeLock.
    if (Microseconds < 50U) {
        KeStallExecutionProcessor(Microseconds);
    } else if (Wlan->LifecycleTimer) {
        (void)WdfTimerStart(Wlan->LifecycleTimer, -10LL * Microseconds);
        (void)KeWaitForSingleObject(&Wlan->LifecycleDelayDone, Executive, KernelMode, FALSE, NULL);
    } else {
        LARGE_INTEGER Interval = {.QuadPart = -10LL * Microseconds};
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Interval);
    }
}

static uint64_t PlatformNowUs(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    return WlanNowUs();
}

static MTK_WLAN_STATUS ConnStatus(NTSTATUS Status)
{
    return Status == STATUS_SUCCESS ? MtkWlanOk :
           Status == STATUS_DEVICE_REMOVED || Status == STATUS_INVALID_PARAMETER ? MtkWlanRemoved :
           Status == STATUS_DEVICE_NOT_READY ? MtkWlanNotReady : MtkWlanDeviceError;
}

static MTK_WLAN_STATUS PlatformEmiWrite(void *Context, uint32_t Offset, const void *Data, uint32_t Bytes)
{
    WLAN_DEVICE *Wlan = Context;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Wlan->Token || !Wlan->ConnHeld) {
        return MtkWlanNotReady;
    }
    return ConnStatus(Wlan->Conn.EmiWrite(Wlan->Conn.Header.Context, Wlan->Token, Offset, Data, Bytes));
}

static MTK_WLAN_STATUS PlatformSetInterrupt(void *Context, bool Enable)
{
    WLAN_DEVICE *Wlan = Context;
    if (!Wlan->Token || !Wlan->ConnHeld) {
        return Enable ? MtkWlanNotReady : MtkWlanOk;
    }
    return ConnStatus(Wlan->Conn.SetInterrupt(Wlan->Conn.Header.Context, Wlan->Token, Enable ? TRUE : FALSE));
}

/* ---- Station OS callbacks (under CoreLock) ------------------------------ */

static void StaComplete(void *Context, void *Request, int32_t Status, uint32_t Bytes, uint32_t BytesNeeded)
{
    OUTBOX_RECORD Record;
    RtlZeroMemory(&Record, sizeof(Record));
    Record.Kind = OutboxComplete;
    Record.Request = (WIFIREQUEST)Request;
    Record.Status = Status;
    Record.Written = Bytes;
    Record.Needed = BytesNeeded;
    if (!OutboxPut(Context, &Record, NULL)) {
        // Cannot happen while the reserve holds; never lose an M3.
        NT_ASSERT(FALSE);
    }
}

static void StaIndicate(void *Context, uint16_t MessageId, const uint8_t *Message, uint32_t Bytes)
{
    OUTBOX_RECORD Record;
    RtlZeroMemory(&Record, sizeof(Record));
    Record.Kind = OutboxIndicate;
    Record.MessageId = MessageId;
    Record.DataBytes = Bytes;
    if (!OutboxPut(Context, &Record, Message)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL, "MtkWlan: indication %u dropped\n", MessageId);
    }
}

static bool StaReceiveFull(void *Context)
{
    return WlanReceiveFull(Context) != FALSE;
}

static void StaTransmitReady(void *Context)
{
    ((WLAN_DEVICE *)Context)->TxKick = TRUE;
}

static void StaLink(void *Context, bool Up, uint32_t Kbps)
{
    OUTBOX_RECORD Record = {.Kind = OutboxLink, .Written = Kbps,
                             .Status = Up ? STATUS_SUCCESS : STATUS_DEVICE_NOT_CONNECTED};
    (void)OutboxPut(Context, &Record, NULL);
}

static void StaRecord(void *Context)
{
    WlanQueueWork(Context, WLAN_WORK_RECORD);
}

static void StaFault(void *Context)
{
    WlanQueueWork(Context, WLAN_WORK_FAILED | WLAN_WORK_RECORD);
}

/* ---- Lease callbacks, interrupt service, timers, work ------------------ */

NTSTATUS NTAPI WlanConnRevoke(PVOID ClientContext, BOOLEAN RegistersAccessible)
{
    WLAN_DEVICE *Wlan = ClientContext;
    // WCN0 is about to stop CONN: the core and data path stop here, before
    // returning, and Window is never used again for this lease.
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS Status = STATUS_SUCCESS;
    if (Wlan->Front.Leased) {
        Status = FrontRevoke(&Wlan->Front, RegistersAccessible != FALSE);
        Wlan->Window = NULL;
        const LONG Recovery = RegistersAccessible && Status == STATUS_SUCCESS &&
                              Wlan->Recovery.AcquireWhenReady ? WLAN_WORK_RECOVER : WLAN_WORK_FAILED;
        WlanQueueWork(Wlan, Recovery | WLAN_WORK_RECORD);
    }
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    return Status;
}

/* WCN0's ISR left WPDMA_INT_MSK clear; the service re-arms it, so queue it
 * for every callback, also one with Status 0. */
VOID NTAPI WlanConnInterrupt(PVOID ClientContext, ULONG Status)
{
    WLAN_DEVICE *Wlan = ClientContext;
    InterlockedOr(&Wlan->PendingStatus, (LONG)Status);
    InterlockedIncrement(&Wlan->Interrupts);
    KeInsertQueueDpc(&Wlan->ServiceDpc, NULL, NULL);
}

VOID WlanServiceDpc(KDPC *Dpc, PVOID Context, PVOID Argument1, PVOID Argument2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);
    WLAN_DEVICE *Wlan = Context;
    WlanLockCore(Wlan);
    // Status that arrives before the core runs stays pending, and GSIV 441
    // stays masked, until the first service after the start (D0Entry queues
    // it). A stopping or faulted core leaves the line masked.
    if (FrontRunning(&Wlan->Front)) {
        ULONG Status = (ULONG)InterlockedExchange(&Wlan->PendingStatus, 0);
        FrontService(&Wlan->Front, Status);
    }
    WlanUnlockCoreAndFlush(Wlan);
}

VOID WlanTick(WDFTIMER Timer)
{
    WLAN_DEVICE *Wlan = WlanContext(WdfTimerGetParentObject(Timer));
    WlanLockCore(Wlan);
    if (!InterlockedCompareExchange(&Wlan->D0Active, 0, 0) || Wlan->TickStopping) {
        Wlan->TickArmed = FALSE;
        Wlan->TickDueUs = 0;
        WlanUnlockCoreAndFlush(Wlan);
        return;
    }
    const uint64_t Now = WlanNowUs();
    if (Wlan->TickArmed && Wlan->TickDueUs > Now) {
        /* If WDF fires early, clear the cached arm so the same absolute
         * deadline is queued again on unlock. */
        Wlan->TickArmed = FALSE;
        Wlan->TickDueUs = 0;
        WlanUnlockCoreAndFlush(Wlan);
        return;
    }
    Wlan->TickArmed = FALSE;
    Wlan->TickDueUs = 0;
    FrontTick(&Wlan->Front);
    WlanUnlockCoreAndFlush(Wlan);
}

/* LifeLock held, before the first call using a newly acquired lease. */
static VOID WlanPrepareCoreStart(WLAN_DEVICE *Wlan)
{
    WlanLockCore(Wlan);
    RtlZeroMemory(&Wlan->FwdlDiag, sizeof(Wlan->FwdlDiag));
    WlanUnlockCore(Wlan);
    Wlan->LeaseReleaseStatus = STATUS_PENDING;
    InterlockedExchange(&Wlan->PendingStatus, 0);
}

VOID WlanWork(WDFWORKITEM Item)
{
    WLAN_DEVICE *Wlan = WlanContext(WdfWorkItemGetParentObject(Item));
    const LONG Work = InterlockedExchange(&Wlan->Work, WLAN_WORK_RUNNING);
    if (Work & (WLAN_WORK_FAILED | WLAN_WORK_RECOVER)) {
        bool Failed = false;
        NTSTATUS Recovery = STATUS_PENDING;
        KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
        if (!Wlan->Removed && InterlockedCompareExchange(&Wlan->D0Active, 0, 0)) {
            if ((Work & WLAN_WORK_RECOVER) && Wlan->Front.Revoked && Wlan->Front.DmaQuiesced &&
                Wlan->Recovery.AcquireWhenReady) {
                WlanPrepareCoreStart(Wlan);
                Recovery = FrontRecoverRevoked(&Wlan->Front);
                Failed = Recovery != STATUS_SUCCESS && Recovery != STATUS_PENDING;
                if (Recovery == STATUS_SUCCESS)
                    KeInsertQueueDpc(&Wlan->ServiceDpc, NULL, NULL);
            } else if (Work & WLAN_WORK_FAILED) {
                Failed = FrontFailed(&Wlan->Front);
            }
        }
        KeReleaseMutex(&Wlan->LifeLock, FALSE);
        if (Recovery != STATUS_PENDING)
            WlanRecordLifecycle(Wlan, L"MtkWlanLeaseRecoveryStatus", "recover revoked lease", Recovery);
        if (Failed && InterlockedCompareExchange(&Wlan->D0Active, 0, 0)) {
            // Escalate an unsafe revoke or failed local recovery to KMDF.
            WdfDeviceSetFailed(Wlan->Device, WdfDeviceFailedAttemptRestart);
        }
    }
    if (Work & WLAN_WORK_RECORD)
        WlanWriteDiag(Wlan);
    if (InterlockedCompareExchange(&Wlan->Work, 0, WLAN_WORK_RUNNING) != WLAN_WORK_RUNNING)
        WdfWorkItemEnqueue(Wlan->Worker);
}

/* ---- WiFiCx capabilities ----------------------------------------------- */

typedef struct {
    WDI_CHANNEL_MAPPING_ENTRY Channels[2][MTK_WLAN_MAX_CHANNELS];
    WDI_PHY_TYPE Phys[2][3];
    UINT32 Widths[2][3];
    WIFI_BAND_INFO Bands[2];
    WIFI_PHY_INFO PhyInfo[5];
    DOT11_AUTH_CIPHER_PAIR Unicast[6], Multicast[6], Management[2];
    RSNA_AKM_SUITE Akms[2];
} WLAN_CAPS_STORAGE;

static VOID WlanRates(WIFI_PHY_INFO *Info, WDI_PHY_TYPE Type, UCHAR MaxWidth)
{
    Info->PhyType = Type;
    if (Type == WDI_PHY_TYPE_HT || Type == WDI_PHY_TYPE_VHT) {
        // One stream, MCS 0-7, long guard interval, 500 kb/s units.
        static const UINT16 Rates[][8] = {
            {13, 26, 39, 52, 78, 104, 117, 130},
            {27, 54, 81, 108, 162, 216, 243, 270},
            {58, 117, 175, 234, 351, 468, 526, 585}
        };
        const ULONG Widths = MaxWidth >= 80 && Type == WDI_PHY_TYPE_VHT ? 3 : MaxWidth >= 40 ? 2 : 1;
        for (ULONG Width = 0; Width < Widths; ++Width)
            for (ULONG Mcs = 0; Mcs < RTL_NUMBER_OF(Rates[0]); ++Mcs)
                Info->DataRateList[Info->NumberDataRateEntries++] =
                    (WDI_DATA_RATE_ENTRY){WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, Rates[Width][Mcs]};
        return;
    }
    // 500 kb/s units: DSSS/CCK, then OFDM.
    static const UINT16 Rates[] = {2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108};
    const ULONG First = Type == WDI_PHY_TYPE_OFDM ? 4 : 0;
    const ULONG End = Type == WDI_PHY_TYPE_HRDSSS ? 4 : RTL_NUMBER_OF(Rates);
    Info->NumberDataRateEntries = End - First;
    for (ULONG Index = First; Index < End; ++Index) {
        Info->DataRateList[Index - First] =
            (WDI_DATA_RATE_ENTRY){WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, Rates[Index]};
    }
}

static NTSTATUS WlanSetCapabilities(WLAN_DEVICE *Wlan)
{
    const MTK_WLAN_CAPABILITIES *Caps = &Wlan->Front.Caps;
    WLAN_CAPS_STORAGE *S = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*S), WLAN_POOL_TAG);
    if (!S) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WIFI_DEVICE_CAPABILITIES Device;
    WIFI_DEVICE_CAPABILITIES_INIT(&Device);
    Device.HardwareRadioState = TRUE;
    Device.SoftwareRadioState = Wlan->Front.Station.RadioOn ? TRUE : FALSE;
    RtlCopyMemory(Device.FirmwareVersion, Caps->FirmwareBuild,
                  min(sizeof(Caps->FirmwareBuild), sizeof(Device.FirmwareVersion) - 1));
    Device.NumRxStreams = Device.NumTxStreams = Caps->SpatialStreams ? Caps->SpatialStreams : 1;
    Device.BluetoothCoexistenceSupport = WDI_BLUETOOTH_COEXISTENCE_UNKNOWN;
    Device.SAEAuthenticationSupported = Caps->Sae && Caps->ManagementFrameProtection;
    Device.NumRadios = 1;
    NTSTATUS Status = WifiDeviceSetDeviceCapabilities(Wlan->Device, &Device);

    ULONG Unicast = 0, Multicast = 0, Management = 0;
    if (Status == STATUS_SUCCESS) {
        S->Unicast[Unicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE};
        S->Unicast[Unicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP};
        S->Multicast[Multicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE};
        S->Multicast[Multicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP};
        if (Caps->Gcmp) {
            S->Unicast[Unicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_GCMP};
            S->Multicast[Multicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_GCMP};
        }
        if (Device.SAEAuthenticationSupported) {
            S->Unicast[Unicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_CCMP};
            S->Multicast[Multicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_CCMP};
            if (Caps->Gcmp) {
                S->Unicast[Unicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_GCMP};
                S->Multicast[Multicast++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_GCMP};
            }
        }
        if (Caps->ManagementFrameProtection) {
            S->Management[Management++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_BIP};
            if (Device.SAEAuthenticationSupported) {
                S->Management[Management++] = (DOT11_AUTH_CIPHER_PAIR){DOT11_AUTH_ALGO_WPA3_SAE, DOT11_CIPHER_ALGO_BIP};
            }
        }
        WIFI_STATION_CAPABILITIES Station;
        WIFI_STATION_CAPABILITIES_INIT(&Station);
        Station.ScanSSIDListSize = Caps->MaxScanSsids ? min(Caps->MaxScanSsids, MTK_WLAN_MAX_SCAN_SSIDS) : 1;
        Station.DesiredSSIDListSize = 1;
        Station.PrivacyExemptionListSize = 8;
        Station.KeyMappingTableSize = 2;
        Station.DefaultKeyTableSize = 4;
        Station.WEPKeyValueMaxLength = 0;
        Station.MaxNumPerSTA = 4;
        Station.SupportedQOSFlags = DOT11_QOS_PROTOCOL_FLAG_WMM;
        Station.MFPCapable = Caps->ManagementFrameProtection ? 1 : 0;
        Station.AutoPowerSaveMode = TRUE;
        Station.NumSupportedUnicastAlgorithms = Unicast;
        Station.UnicastAlgorithmsList = S->Unicast;
        Station.NumSupportedMulticastDataAlgorithms = Multicast;
        Station.MulticastDataAlgorithmsList = S->Multicast;
        Station.NumSupportedMulticastMgmtAlgorithms = Management;
        Station.MulticastMgmtAlgorithmsList = Management ? S->Management : NULL;
        S->Akms[Station.NumAkmsSupported++] = rsna_akm_psk;
        if (Device.SAEAuthenticationSupported) {
            S->Akms[Station.NumAkmsSupported++] = rsna_akm_sae_pmk256;
        }
        Station.AkmsList = S->Akms;
        Status = WifiDeviceSetStationCapabilities(Wlan->Device, &Station);
    }

    ULONG BandCount = 0, PhyCount = 0;
    if (Status == STATUS_SUCCESS) {
        for (ULONG Band = 0; Band < 2; ++Band) {
            if (!(Caps->Bands & (1U << Band))) {
                continue;
            }
            WIFI_BAND_INFO *Info = &S->Bands[BandCount];
            ULONG Channels = 0, Phys = 0;
            for (ULONG Index = 0; Index < Caps->ChannelCount; ++Index) {
                const MTK_WLAN_CHANNEL *Channel = &Caps->Channels[Index];
                if (Channel->Band != Band) {
                    continue;
                }
                S->Channels[Band][Channels].ChannelNumber = Channel->Number;
                S->Channels[Band][Channels++].ChannelCenterFrequency =
                    Band == MtkWlanBand2G ? (Channel->Number == 14 ? 2484U : 2407U + 5U * Channel->Number) :
                                            5000U + 5U * Channel->Number;
            }
            if (Band == MtkWlanBand2G) {
                S->Phys[Band][Phys++] = WDI_PHY_TYPE_HRDSSS;
                S->Phys[Band][Phys++] = WDI_PHY_TYPE_ERP;
            } else {
                S->Phys[Band][Phys++] = WDI_PHY_TYPE_OFDM;
            }
            if (Caps->Ht)
                S->Phys[Band][Phys++] = WDI_PHY_TYPE_HT;
            if (Band == MtkWlanBand5G && Caps->Vht)
                S->Phys[Band][Phys++] = WDI_PHY_TYPE_VHT;
            ULONG Widths = 0;
            S->Widths[Band][Widths++] = 20;
            if (Band == MtkWlanBand5G && Caps->Ht && Caps->MaxChannelWidth >= 40)
                S->Widths[Band][Widths++] = 40;
            if (Band == MtkWlanBand5G && Caps->Vht && Caps->MaxChannelWidth >= 80)
                S->Widths[Band][Widths++] = 80;
            Info->BandID = Band == MtkWlanBand2G ? WDI_BAND_ID_2400 : WDI_BAND_ID_5000;
            Info->BandState = TRUE;
            Info->NumValidPhyTypes = Phys;
            Info->ValidPhyTypeList = S->Phys[Band];
            Info->NumValidChannelTypes = Channels;
            Info->ValidChannelTypes = S->Channels[Band];
            Info->NumChannelWidths = Widths;
            Info->ChannelWidthList = S->Widths[Band];
            ++BandCount;
        }
        WIFI_BAND_CAPABILITIES Bands;
        WIFI_BAND_CAPABILITIES_INIT(&Bands);
        Bands.NumBands = BandCount;
        Bands.BandInfoList = S->Bands;
        Status = BandCount ? WifiDeviceSetBandCapabilities(Wlan->Device, &Bands) : STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Status == STATUS_SUCCESS) {
        if (Caps->Bands & (1U << MtkWlanBand2G)) {
            WlanRates(&S->PhyInfo[PhyCount++], WDI_PHY_TYPE_HRDSSS, 20);
            WlanRates(&S->PhyInfo[PhyCount++], WDI_PHY_TYPE_ERP, 20);
        }
        if (Caps->Bands & (1U << MtkWlanBand5G))
            WlanRates(&S->PhyInfo[PhyCount++], WDI_PHY_TYPE_OFDM, 20);

        // HT and VHT are PHY-wide entries shared by both bands. WDI_PHY_CAPABILITIES
        // has five entries here: DSSS, ERP, OFDM, HT and VHT.
        if (Caps->Ht)
            WlanRates(&S->PhyInfo[PhyCount++], WDI_PHY_TYPE_HT, Caps->MaxChannelWidth);
        if (Caps->Vht)
            WlanRates(&S->PhyInfo[PhyCount++], WDI_PHY_TYPE_VHT, Caps->MaxChannelWidth);
        WIFI_PHY_CAPABILITIES Phy;
        WIFI_PHY_CAPABILITIES_INIT(&Phy);
        Phy.NumPhyTypes = PhyCount;
        Phy.PhyInfoList = S->PhyInfo;
        Status = WifiDeviceSetPhyCapabilities(Wlan->Device, &Phy);
    }
    ExFreePoolWithTag(S, WLAN_POOL_TAG);
    return ExactStatus(Status);
}

/* ---- PnP and power ----------------------------------------------------- */

NTSTATUS WlanPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    WLAN_DEVICE *Wlan = WlanContext(Device);
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS Status = Wlan->Removed ? STATUS_DEVICE_REMOVED : FrontPrepare(&Wlan->Front);
    MTK_CONN_RADIO_NVRAM_INTERFACE Nvram;
    NTSTATUS NvStatus = Status == STATUS_SUCCESS ? ConnQueryRadioNvram(Wlan->Target, &Nvram) : Status;
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    if (Status == STATUS_SUCCESS) {
        /* BTIF has usually loaded the records before CONN exposes WLAN.
         * The interface reference lets a cache miss read disk outside LifeLock. */
        if (NvStatus == STATUS_SUCCESS) {
            NvStatus = Nvram.Read(Nvram.Header.Context, ConnNvramWlan, Wlan->Nvram, sizeof(Wlan->Nvram));
            Nvram.Header.InterfaceDereference(Nvram.Header.Context);
        } else if (NvStatus == STATUS_NOT_SUPPORTED) {
            MTK_NV_RECORD Record;
            NvStatus = MtkNvReadRecord(NULL, "APCFG/APRDEB/WIFI", Wlan->Nvram,
                                        sizeof(Wlan->Nvram), NULL, 0, &Record);
        }
        Wlan->Platform.Nvram = NvStatus == STATUS_SUCCESS ? Wlan->Nvram : NULL;
        WlanRecordLifecycle(Wlan, L"MtkWlanNvramStatus", "read calibration", NvStatus);
    }
    WlanWriteDiag(Wlan);
    // KMDF calls ReleaseHardware after a failed PrepareHardware.
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
}

NTSTATUS WlanD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
    UNREFERENCED_PARAMETER(Previous);
    WLAN_DEVICE *Wlan = WlanContext(Device);
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    WlanPrepareCoreStart(Wlan);
    // On resume WiFiCx already has the firmware capabilities. Let the
    // existing recovery worker take the lease when WMT signals readiness.
    const BOOLEAN Defer = !Wlan->Removed && Wlan->CapabilitiesSet && Wlan->Recovery.AcquireWhenReady;
    if (Defer) InterlockedExchange(&Wlan->D0Active, 1);
    NTSTATUS Status = Wlan->Removed ? STATUS_DEVICE_REMOVED : FrontD0Entry(&Wlan->Front, Defer != FALSE);
    if (Defer && Status == STATUS_PENDING) Status = STATUS_SUCCESS;
    InterlockedExchange(&Wlan->D0Active, Status == STATUS_SUCCESS);
    if (!NT_SUCCESS(Status))
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL,
                   "MtkWlan: D0 core-stage=%lu status=0x%08lx detail=0x%08lx\n",
                   Wlan->Front.Diag.CoreStage, (ULONG)Status, Wlan->Front.CoreDetail);
    NTSTATUS Cleanup = Wlan->Removed ? STATUS_PENDING : Wlan->Front.StartCleanupStatus;
    NTSTATUS Release = Wlan->LeaseReleaseStatus;
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    WlanRecordLifecycle(Wlan, L"MtkWlanD0EntryStatus", "D0 entry", Status);
    if (Status != STATUS_SUCCESS) {
        WlanRecordLifecycle(Wlan, L"MtkWlanStartCleanupStatus", "start unwind: core stop", Cleanup);
        WlanRecordLifecycle(Wlan, L"MtkWlanStartLeaseReleaseStatus", "start unwind: WCN0 lease", Release);
    }
    if (Status == STATUS_SUCCESS) {
        // The one-shot tick is armed only when a timeout or report is due.
        WlanLockCore(Wlan);
        Wlan->TickStopping = FALSE;
        Wlan->TickArmed = FALSE;
        Wlan->TickDueUs = 0;
        WlanScheduleTickLocked(Wlan);
        WlanUnlockCore(Wlan);
        // Serve WFDMA status that arrived during the start.
        KeInsertQueueDpc(&Wlan->ServiceDpc, NULL, NULL);
    }
    WlanWriteDiag(Wlan);
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
}

NTSTATUS WlanD0EntryPostInterruptsEnabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
    UNREFERENCED_PARAMETER(Previous);
    WLAN_DEVICE *Wlan = WlanContext(Device);
    if (Wlan->CapabilitiesSet) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
    }
    // Capabilities come from the running firmware (first start only).
    NTSTATUS Status = WlanSetCapabilities(Wlan);
    Wlan->CapabilitiesSet = Status == STATUS_SUCCESS;
    WlanRecordLifecycle(Wlan, L"MtkWlanCapabilitiesStatus", "WiFiCx capabilities", Status);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS WlanD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
    WLAN_DEVICE *Wlan = WlanContext(Device);
    InterlockedExchange(&Wlan->D0Active, 0);
    WlanLockCore(Wlan);
    Wlan->TickStopping = TRUE;
    Wlan->TickArmed = FALSE;
    Wlan->TickDueUs = 0;
    WlanUnlockCore(Wlan);
    WdfTimerStop(Wlan->Tick, TRUE);
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    Wlan->LeaseReleaseStatus = STATUS_PENDING;
    NTSTATUS Status = FrontD0Exit(&Wlan->Front, (uint32_t)Target);
    NTSTATUS Release = Wlan->LeaseReleaseStatus;
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    WlanRecordLifecycle(Wlan, L"MtkWlanD0ExitStatus", "D0 exit core stop", Status);
    WlanRecordLifecycle(Wlan, L"MtkWlanD0ExitLeaseReleaseStatus", "D0 exit WCN0 lease", Release);
    KeFlushQueuedDpcs();
    WlanWriteDiag(Wlan);
    // A failure here would take the device away for good, but the stop needs
    // nothing more: CONN resets the chip before it leases WLAN again.
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

VOID WlanSurpriseRemoval(WDFDEVICE Device)
{
    WLAN_DEVICE *Wlan = WlanContext(Device);
    InterlockedExchange(&Wlan->D0Active, 0);
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    Wlan->Removed = TRUE;
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
}

NTSTATUS WlanReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Translated);
    WLAN_DEVICE *Wlan = WlanContext(Device);
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS Status = FrontRelease(&Wlan->Front);
    Wlan->Platform.Nvram = NULL;
    RtlSecureZeroMemory(Wlan->Nvram, sizeof(Wlan->Nvram));
    WDFIOTARGET Target = Wlan->Target;
    Wlan->Target = NULL;
    PDEVICE_OBJECT Provider = WlanSetProvider(Wlan, NULL);
    WlanDropInterface(Wlan);
    MTK_WLAN_DMA_REGION *Dma = &Wlan->Front.Dma;
    if (Dma->Va) {
        MmUnmapIoSpace((PVOID)Dma->Va, Dma->Bytes);
        RtlZeroMemory(Dma, sizeof(*Dma));
    }
    if (Wlan->Firmware) {
        ExFreePoolWithTag(Wlan->Firmware, WLAN_POOL_TAG);
        Wlan->Firmware = NULL;
    }
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    if (Target) {
        WdfIoTargetClose(Target);
        WdfObjectDelete(Target);
    }
    if (Provider) {
        ObDereferenceObject(Provider);
    }
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS WlanQueryRelations(WDFDEVICE Device, PIRP Irp)
{
    if (IoGetCurrentIrpStackLocation(Irp)->Parameters.QueryDeviceRelations.Type == PowerRelations) {
        // Without LifeLock: D0 entry holds it while it waits for the lease,
        // and PnP may have to finish this query before CONN can grant one.
        WLAN_DEVICE *Wlan = WlanContext(Device);
        KIRQL Irql;
        KeAcquireSpinLock(&Wlan->ProviderLock, &Irql);
        PDEVICE_OBJECT Provider = Wlan->Removed ? NULL : Wlan->Provider;
        if (Provider) {
            ObReferenceObject(Provider);
        }
        KeReleaseSpinLock(&Wlan->ProviderLock, Irql);
        PDEVICE_RELATIONS Old = (PDEVICE_RELATIONS)Irp->IoStatus.Information;
        const ULONG Count = Old ? Old->Count : 0;
        BOOLEAN Missing = Provider != NULL;
        for (ULONG Index = 0; Index < Count; ++Index) {
            Missing = Missing && Old->Objects[Index] != Provider;
        }
        NTSTATUS Status = STATUS_SUCCESS;
        if (Missing) {
            PDEVICE_RELATIONS Next = ExAllocatePool2(POOL_FLAG_PAGED,
                FIELD_OFFSET(DEVICE_RELATIONS, Objects) + (Count + 1ULL) * sizeof(PDEVICE_OBJECT), WLAN_POOL_TAG);
            if (Next) {
                if (Old) {
                    RtlCopyMemory(Next->Objects, Old->Objects, Count * sizeof(PDEVICE_OBJECT));
                    ExFreePool(Old);
                }
                Next->Count = Count + 1;
                Next->Objects[Count] = Provider;        // with its reference
                Provider = NULL;
                Irp->IoStatus.Information = (ULONG_PTR)Next;
                Irp->IoStatus.Status = STATUS_SUCCESS;
            } else {
                Status = STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        if (Provider) {
            ObDereferenceObject(Provider);
        }
        if (!NT_SUCCESS(Status)) {
            Irp->IoStatus.Status = Status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return Status;
        }
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

/* ---- WiFiCx ------------------------------------------------------------ */

VOID WlanSendCommand(WDFDEVICE Device, WIFIREQUEST Request)
{
    WLAN_DEVICE *Wlan = WlanContext(Device);
    UINT16 MessageId = WifiRequestGetMessageId(Request);
    UINT InBytes = 0, OutBytes = 0;
    PVOID Buffer = WifiRequestGetInOutBuffer(Request, &InBytes, &OutBytes);
    WlanLockCore(Wlan);
    Wlan->Front.Diag.Commands++;
    StationCommand(&Wlan->Front.Station, Request, MessageId, Buffer, Buffer ? InBytes : 0,
                   Buffer ? OutBytes : 0);
    WlanUnlockCoreAndFlush(Wlan);
}

NTSTATUS WlanCreateWifiDirectDevice(WDFDEVICE Device, WIFIDIRECT_DEVICE_INIT *Init)
{
    // Station port only: no Wi-Fi Direct capabilities are reported, so no
    // Wi-Fi Direct device is created (as the WiFiCx sample does).
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Init);
    return STATUS_SUCCESS;
}

/* WiFiCx deletes the adapter when the device stops and creates another one
 * when the same device starts again. */
VOID WlanAdapterCleanup(WDFOBJECT Object)
{
    WLAN_DEVICE *Wlan = WlanAdapterContext(Object)->Wlan;
    KIRQL Irql;
    if (!Wlan) {            // NetAdapterCreate failed
        return;
    }
    KeAcquireSpinLock(&Wlan->OutboxLock, &Irql);
    if (Wlan->Adapter == Object) {
        Wlan->Adapter = NULL;
    }
    KeReleaseSpinLock(&Wlan->OutboxLock, Irql);
}

NTSTATUS WlanCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *Init)
{
    WLAN_DEVICE *Wlan = WlanContext(Device);
    if (WifiAdapterInitGetType(Init) != WIFI_ADAPTER_EXTENSIBLE_STATION || Wlan->Adapter) {
        return STATUS_NOT_SUPPORTED;
    }
    NET_ADAPTER_DATAPATH_CALLBACKS Datapath;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&Datapath, WlanCreateTxQueue, WlanCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(Init, &Datapath);
    WIFI_ADAPTER_TX_DEMUX WmmDemux;
    WIFI_ADAPTER_TX_WMMINFO_DEMUX_INIT(&WmmDemux);
    WifiAdapterInitAddTxDemux(Init, &WmmDemux);
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, WLAN_ADAPTER);
    Attributes.EvtCleanupCallback = WlanAdapterCleanup;
    NETADAPTER Adapter;
    NTSTATUS Status = NetAdapterCreate(Init, &Attributes, &Adapter);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    WlanAdapterContext(Adapter)->Wlan = Wlan;
    Status = WifiAdapterInitialize(Adapter);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    UCHAR Mac[MTK_WLAN_ETH_ALEN];
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    FrontAdapterAddress(&Wlan->Front, Mac);
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    NET_ADAPTER_LINK_LAYER_ADDRESS Address;
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&Address, sizeof(Mac), Mac);
    NetAdapterSetPermanentLinkLayerAddress(Adapter, &Address);
    NetAdapterSetCurrentLinkLayerAddress(Adapter, &Address);

    // One stream at VHT80 MCS7 with a long guard interval.
    NET_ADAPTER_LINK_LAYER_CAPABILITIES LinkLayer;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&LinkLayer, 292500000ULL, 292500000ULL);
    NetAdapterSetLinkLayerCapabilities(Adapter, &LinkLayer);
    NetAdapterSetLinkLayerMtuSize(Adapter, 1500);
    NET_ADAPTER_TX_CAPABILITIES Tx;
    NET_ADAPTER_TX_CAPABILITIES_INIT(&Tx, WLAN_TX_DEMUX_QUEUES);
    NET_ADAPTER_RX_CAPABILITIES Rx;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&Rx, 2048, 1);
    NetAdapterSetDataPathCapabilities(Adapter, &Tx, &Rx);

    SetLinkState(Adapter, FALSE, 0);
    Status = NetAdapterStart(Adapter);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    KIRQL Irql;
    KeAcquireSpinLock(&Wlan->OutboxLock, &Irql);
    Wlan->Adapter = Adapter;
    KeReleaseSpinLock(&Wlan->OutboxLock, Irql);
    Wlan->PortId = WifiAdapterGetPortId(Adapter);
    WlanLockCore(Wlan);
    StationSetPort(&Wlan->Front.Station, (uint16_t)Wlan->PortId);
    WlanUnlockCoreAndFlush(Wlan);
    return STATUS_SUCCESS;
}

/* ---- Device and driver ------------------------------------------------- */

VOID WlanDeviceCleanup(WDFOBJECT Object)
{
    WLAN_DEVICE *Wlan = WlanContext(Object);
    if (Wlan->Core) {
        ExFreePoolWithTag(Wlan->Core, WLAN_POOL_TAG);
        Wlan->Core = NULL;
    }
}

NTSTATUS WlanAddDevice(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Driver);
    NTSTATUS Status = NetDeviceInitConfig(Init);
    if (Status == STATUS_SUCCESS) {
        Status = WifiDeviceInitConfig(Init);
    }
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    WDF_PNPPOWER_EVENT_CALLBACKS Callbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Callbacks);
    Callbacks.EvtDevicePrepareHardware = WlanPrepareHardware;
    Callbacks.EvtDeviceReleaseHardware = WlanReleaseHardware;
    Callbacks.EvtDeviceD0Entry = WlanD0Entry;
    Callbacks.EvtDeviceD0EntryPostInterruptsEnabled = WlanD0EntryPostInterruptsEnabled;
    Callbacks.EvtDeviceD0Exit = WlanD0Exit;
    Callbacks.EvtDeviceSurpriseRemoval = WlanSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Callbacks);
    UCHAR Minor = IRP_MN_QUERY_DEVICE_RELATIONS;
    Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, WlanQueryRelations, IRP_MJ_PNP, &Minor, 1);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }

    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, WLAN_DEVICE);
    Attributes.EvtCleanupCallback = WlanDeviceCleanup;
    WDFDEVICE Device;
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    WLAN_DEVICE *Wlan = WlanContext(Device);
    Wlan->Device = Device;
    KeInitializeSpinLock(&Wlan->OutboxLock);
    KeInitializeSpinLock(&Wlan->ProviderLock);
    KeInitializeDpc(&Wlan->ServiceDpc, WlanServiceDpc, Wlan);
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    KeInitializeMutex(&Wlan->LifeLock, 0);
    Status = WdfSpinLockCreate(&Attributes, &Wlan->CoreLock);
    if (Status == STATUS_SUCCESS) {
        WDF_TIMER_CONFIG Timer;
        WDF_TIMER_CONFIG_INIT(&Timer, WlanTick);
        Timer.AutomaticSerialization = FALSE;
        Status = WdfTimerCreate(&Timer, &Attributes, &Wlan->Tick);
    }
    if (Status == STATUS_SUCCESS) {
        WDF_WORKITEM_CONFIG Work;
        WDF_WORKITEM_CONFIG_INIT(&Work, WlanWork);
        Work.AutomaticSerialization = FALSE;
        Status = WdfWorkItemCreate(&Work, &Attributes, &Wlan->Worker);
    }
    if (Status == STATUS_SUCCESS) {
        Wlan->Core = ExAllocatePool2(POOL_FLAG_NON_PAGED, MtkWlanCoreBytes(), WLAN_POOL_TAG);
        Status = Wlan->Core ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    }
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    /* Firmware polling requests 1-5 ms waits. Keep the optional timer
     * disarmed after startup and retain the coarse fallback if unavailable. */
    WDF_TIMER_CONFIG LifecycleTimer;
    WDF_OBJECT_ATTRIBUTES TimerAttributes;
    WDF_TIMER_CONFIG_INIT(&LifecycleTimer, WlanLifecycleTimer);
    LifecycleTimer.AutomaticSerialization = FALSE;
    LifecycleTimer.UseHighResolutionTimer = WdfTrue;
    WDF_OBJECT_ATTRIBUTES_INIT(&TimerAttributes);
    TimerAttributes.ParentObject = Device;
    TimerAttributes.ExecutionLevel = WdfExecutionLevelDispatch;
    KeInitializeEvent(&Wlan->LifecycleDelayDone, SynchronizationEvent, FALSE);
    if (!NT_SUCCESS(WdfTimerCreate(&LifecycleTimer, &TimerAttributes, &Wlan->LifecycleTimer)))
        Wlan->LifecycleTimer = NULL;

    Wlan->Platform = (MTK_WLAN_PLATFORM){
        .Context = Wlan, .Read32 = PlatformRead32, .Write32 = PlatformWrite32, .Barrier = PlatformBarrier,
        .StallUs = PlatformStallUs, .NowUs = PlatformNowUs, .EmiWrite = PlatformEmiWrite,
        .SetInterrupt = PlatformSetInterrupt, .FwdlFailureDiag = PlatformFwdlFailureDiag};
    Wlan->FrontOs = (FRONT_OS){
        .Context = Wlan, .RecordStart = OsRecordStart, .OpenProvider = OsOpenProvider,
        .QueryInterface = OsQueryInterface, .CreateDma = OsCreateDma, .Acquire = OsAcquire,
        .CancelReady = OsCancelReady, .ReleaseLease = OsReleaseLease,
        .LoadFirmware = OsLoadFirmware, .AddressLoad = OsAddressLoad,
        .AddressStore = OsAddressStore, .Random = OsRandom, .LockCore = OsLockCore, .UnlockCore = OsUnlockCore};
    Wlan->StationOs = (STATION_OS){
        .Context = Wlan, .NowUs = PlatformNowUs, .Complete = StaComplete, .Indicate = StaIndicate,
        .ReserveReceive = WlanReserveReceive, .CommitReceive = WlanCommitReceive,
        .ReceiveFull = StaReceiveFull, .TransmitReady = StaTransmitReady, .Link = StaLink, .Record = StaRecord,
        .Fault = StaFault};
    FrontInit(&Wlan->Front, &Wlan->FrontOs, Wlan->Core, &Wlan->Platform, &Wlan->StationOs);

    // No S0 idle: without wake-on-WLAN an idle D3 would drop the association.
    WIFI_DEVICE_CONFIG Config;
    WIFI_DEVICE_CONFIG_INIT(&Config, WDI_VERSION_LATEST, WlanSendCommand, WlanCreateAdapter,
                            WlanCreateWifiDirectDevice);
    Status = WifiDeviceInitialize(Device, &Config);
    if (Status == STATUS_SUCCESS) {
        StationSetWdiVersion(WifiDeviceGetOsWdiVersion(Device));
    }
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Object, PUNICODE_STRING Path)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, WlanAddDevice);
    Config.DriverPoolTag = WLAN_POOL_TAG;
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(WdfDriverCreate(Object, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE)));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
