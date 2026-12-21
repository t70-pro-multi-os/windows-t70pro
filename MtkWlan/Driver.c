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
 * Start (Front.c): PrepareHardware opens WCN0 and the interface and creates
 * the DMA region; D0 entry acquires the lease, reads WIFI_RAM_CODE for the
 * lease's A-die from the driver directory, starts the core and applies the
 * MAC address; D0EntryPostInterruptsEnabled reports the WiFiCx capabilities
 * once (they come from the running firmware); WiFiCx then creates the
 * station adapter through WlanCreateAdapter.
 *
 * Diagnostic records (PASSIVE only), under the device's "Device Parameters"
 * key (HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67B0\<instance>):
 *   MtkWlanAttempt  REG_DWORD 0x100 | MTK_WLAN_FRONT_STAGE while a start stage
 *                   runs; written and flushed before each stage, deleted when
 *                   the attempt returns. A surviving marker is recorded as
 *                   an interrupted attempt before the next start proceeds.
 *   MtkWlanStage    REG_DWORD stage where the last start ended (Started = 0)
 *   MtkWlanStatus   REG_DWORD its NTSTATUS
 *   MtkWlanDetail   REG_DWORD stage detail (Started: A-die; Interface: the
 *                   query status; CoreInit: MTK_WLAN_STATUS; CoreStart:
 *                   core-provided source detail)
 *   MtkWlanDiag     REG_BINARY counters, layout in Diag.h
 *   MtkWlanFwdlDiag REG_BINARY failed FWDL snapshot, versioned layout in Diag.h
 *   MtkWlanAddress  REG_BINARY 6 bytes, the locally administered address used
 *                   when the firmware reports none
 */
#include "Device.h"
#define T70_TRACE_DRIVER "MtkWlan"
#include "../Tools/T70DriverTrace.h"

#define WLAN_FIRMWARE_MAX_BYTES (4U * 1024U * 1024U)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD WlanAddDevice;
EVT_WDF_DEVICE_PREPARE_HARDWARE WlanPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE WlanReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY WlanD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED WlanD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT WlanD0Exit;
EVT_WDF_DEVICE_SURPRISE_REMOVAL WlanSurpriseRemoval;
EVT_WDF_OBJECT_CONTEXT_CLEANUP WlanDeviceCleanup;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS WlanQueryRelations;
EVT_WDF_IO_TARGET_QUERY_REMOVE WlanProviderQueryRemove;
EVT_WDF_IO_TARGET_REMOVE_COMPLETE WlanProviderRemoved;
EVT_WIFI_DEVICE_SEND_COMMAND WlanSendCommand;
EVT_WIFI_DEVICE_CREATE_ADAPTER WlanCreateAdapter;
EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE WlanCreateWifiDirectDevice;
EVT_WDF_TIMER WlanTick;
EVT_WDF_TIMER WlanRecordTimer;
EVT_WDF_WORKITEM WlanWork;
KDEFERRED_ROUTINE WlanServiceDpc;
MTK_CONN_WLAN_REVOKE WlanConnRevoke;
MTK_CONN_WLAN_INTERRUPT WlanConnInterrupt;

/* WDI and windot11 values the OS-independent layer uses without the WDK. */
C_ASSERT(STATION_EXEMPT_NONE == DOT11_EXEMPT_NO_EXEMPTION);
C_ASSERT(STATION_EXEMPT_ALWAYS == DOT11_EXEMPT_ALWAYS);
C_ASSERT(STATION_EXEMPT_NO_PAIRWISE_KEY == DOT11_EXEMPT_ON_KEY_MAPPING_KEY_UNAVAILABLE);
C_ASSERT(STATION_HEADER_BYTES == sizeof(WDI_MESSAGE_HEADER));
C_ASSERT(FRONT_STATUS_PENDING == STATUS_PENDING);
C_ASSERT(FRONT_STATUS_DEVICE_NOT_READY == STATUS_DEVICE_NOT_READY);
C_ASSERT(FRONT_STATUS_DEVICE_BUSY == STATUS_DEVICE_BUSY);
C_ASSERT(FRONT_STATUS_REQUEST_ABORTED == STATUS_REQUEST_ABORTED);
C_ASSERT(FRONT_STATUS_INVALID_DEVICE_STATE == STATUS_INVALID_DEVICE_STATE);
C_ASSERT(FRONT_STATUS_INVALID_IMAGE_FORMAT == STATUS_INVALID_IMAGE_FORMAT);
C_ASSERT(FRONT_STATUS_IO_DEVICE_ERROR == STATUS_IO_DEVICE_ERROR);
C_ASSERT(FRONT_STATUS_DEVICE_REMOVED == STATUS_DEVICE_REMOVED);
C_ASSERT(FRONT_STATUS_IO_TIMEOUT == STATUS_IO_TIMEOUT);
C_ASSERT(FRONT_STATUS_NOT_SUPPORTED == STATUS_NOT_SUPPORTED);
C_ASSERT(FRONT_STATUS_INSUFFICIENT_RESOURCES == STATUS_INSUFFICIENT_RESOURCES);
C_ASSERT(MtkWlanFrontStageCount <= 0x100);

static NTSTATUS ExactStatus(NTSTATUS Status)
{
    return Status != STATUS_SUCCESS && NT_SUCCESS(Status) ? STATUS_IO_DEVICE_ERROR : Status;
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

/* Delivers records in order. One drainer at a time keeps M3 before M4. */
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
        } else if (Copy.Kind == OutboxLink && Wlan->Adapter) {
            SetLinkState(Wlan->Adapter, Copy.Status == STATUS_SUCCESS, Copy.Written);
        }
        KeAcquireSpinLock(&Wlan->OutboxLock, &Irql);
        Wlan->OutHead = (Wlan->OutHead + Copy.Size) % WLAN_OUTBOX_BYTES;
        Wlan->OutUsed -= Copy.Size;
    }
    Wlan->OutHead = Wlan->OutTail = 0;
    Wlan->Draining = FALSE;
    KeReleaseSpinLock(&Wlan->OutboxLock, Irql);
}

VOID WlanUnlockCoreAndFlush(WLAN_DEVICE *Wlan)
{
    NETPACKETQUEUE TxQueue = Wlan->TxKick ? Wlan->TxQueue : NULL;
    NETPACKETQUEUE RxQueue = Wlan->RxKick ? Wlan->RxQueue : NULL;
    Wlan->TxKick = Wlan->RxKick = FALSE;
    if (TxQueue) {
        WdfObjectReference(TxQueue);
    }
    if (RxQueue) {
        WdfObjectReference(RxQueue);
    }
    WdfSpinLockRelease(Wlan->CoreLock);
    OutboxDrain(Wlan);
    if (TxQueue) {
        if (InterlockedCompareExchange(&Wlan->TxNotify, 0, 0)) {
            NetTxQueueNotifyMoreCompletedPacketsAvailable(TxQueue);
        }
        WdfObjectDereference(TxQueue);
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

static const WCHAR WlanAttemptName[] = L"MtkWlanAttempt";

static bool OsMarkerRead(void *Context, uint32_t *Value)
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    } Data;
    UNICODE_STRING Name;
    HANDLE Key;
    ULONG Length = 0;
    *Value = 0;
    if (!NT_SUCCESS(WlanRecordKey(Context, KEY_QUERY_VALUE, &Key))) {
        return false;
    }
    RtlInitUnicodeString(&Name, WlanAttemptName);
    NTSTATUS Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Data, sizeof(Data), &Length);
    ZwClose(Key);
    if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
        return false;
    }
    *Value = NT_SUCCESS(Status) && Data.Info.Type == REG_DWORD && Data.Info.DataLength == sizeof(ULONG) ?
             *(const ULONG *)Data.Info.Data : FRONT_MARKER_MALFORMED;
    return true;
}

static void OsMarkerWrite(void *Context, uint32_t Value)
{
    UNICODE_STRING Name;
    HANDLE Key;
    ULONG Data = Value;
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_INFO_LEVEL, "MtkWlan: start guard step 0x%08lx\n", Data);
    if (!NT_SUCCESS(WlanRecordKey(Context, KEY_SET_VALUE, &Key))) {
        return;
    }
    RtlInitUnicodeString(&Name, WlanAttemptName);
    if (NT_SUCCESS(ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Data, sizeof(Data)))) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

static void OsMarkerDelete(void *Context)
{
    UNICODE_STRING Name;
    HANDLE Key;
    if (!NT_SUCCESS(WlanRecordKey(Context, KEY_SET_VALUE, &Key))) {
        return;
    }
    RtlInitUnicodeString(&Name, WlanAttemptName);
    if (NT_SUCCESS(ZwDeleteValueKey(Key, &Name))) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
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
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "MtkWlan: start stage %lu status 0x%08lx detail 0x%08lx\n", Stage, (ULONG)Status, Detail);
}

static VOID WlanRecordLifecycle(WLAN_DEVICE *Wlan, PCWSTR Name, const char *Phase, NTSTATUS Status)
{
    HANDLE Key;
    DbgPrintEx(DPFLTR_IHVNETWORK_ID,
               Status == STATUS_SUCCESS || Status == STATUS_PENDING ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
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
    UCHAR Bytes[sizeof(MTK_WLAN_DIAG)];
    UCHAR FwdlBytes[sizeof(MTK_WLAN_FWDL_DIAG)];
    HANDLE Key;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    WlanLockCore(Wlan);
    Diag = Wlan->Front.Diag;
    FwdlDiag = Wlan->FwdlDiag;
    WlanUnlockCore(Wlan);
    Diag.Interrupts = (uint32_t)InterlockedCompareExchange(&Wlan->Interrupts, 0, 0);
    ULONG Length = MtkWlanDiagSerialize(&Diag, KeQueryInterruptTime() / 10U, Bytes, sizeof(Bytes));
    if (Length && NT_SUCCESS(WlanRecordKey(Wlan, KEY_SET_VALUE, &Key))) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, L"MtkWlanDiag");
        (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, Bytes, Length);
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
    if (NT_SUCCESS(ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Address, MTK_WLAN_ETH_ALEN))) {
        (void)ZwFlushKey(Key);
    }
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
    Wlan->Provider = Pdo;
    // _DEP orders the start; PowerRelations keeps WCN0 in D0 while WLN0 is.
    IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Wlan->Device), PowerRelations);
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
    return STATUS_SUCCESS;
}

static int32_t OsCreateDma(void *Context, uint32_t Bytes, MTK_WLAN_DMA_REGION *Region)
{
    WLAN_DEVICE *Wlan = Context;
    if (Wlan->DmaAdapter || !Bytes || (Bytes & (PAGE_SIZE - 1))) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    // Use a WDM DMA allocation so PnP does not recycle the common buffer
    // after an unverified WFDMA stop. WLN0 declares _CCA=0.
    DEVICE_DESCRIPTION Description = {0};
    Description.Version = DEVICE_DESCRIPTION_VERSION3;
    Description.Master = TRUE;
    Description.ScatterGather = TRUE;
    Description.DmaAddressWidth = 32;
    Description.MaximumLength = Bytes;
    ULONG MapRegisters = 0;
    PDMA_ADAPTER Adapter = IoGetDmaAdapter(WdfDeviceWdmGetPhysicalDevice(Wlan->Device),
                                         &Description, &MapRegisters);
    if (!Adapter) {
        return STATUS_NOT_SUPPORTED;
    }
    PHYSICAL_ADDRESS Address = {0};
    const DMA_OPERATIONS *Ops = Adapter->DmaOperations;
    PVOID Buffer = Ops->AllocateCommonBuffer(Adapter, Bytes, &Address, FALSE);
    if (!Buffer) {
        Ops->PutDmaAdapter(Adapter);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    uint64_t Bus = (uint64_t)Address.QuadPart;
    if (((uintptr_t)Buffer & (PAGE_SIZE - 1)) || (Bus & (PAGE_SIZE - 1)) ||
        Bus >= UINT64_C(0x100000000) || Bytes > UINT64_C(0x100000000) - Bus) {
        Ops->FreeCommonBuffer(Adapter, Bytes, Address, Buffer, FALSE);
        Ops->PutDmaAdapter(Adapter);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    volatile ULONG *Words = Buffer;
    for (ULONG Index = 0; Index < Bytes / sizeof(*Words); ++Index) {
        Words[Index] = 0;
    }
    Wlan->DmaAdapter = Adapter;
    *Region = (MTK_WLAN_DMA_REGION){Buffer, Bus, Bytes};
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

static int32_t OsAcquire(void *Context, uint32_t *Adie)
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
    NTSTATUS Status = Wlan->Conn.Acquire(Wlan->Conn.Header.Context, &Client, &Token, &Lease);
    if (Status == STATUS_SUCCESS &&
        (!Token || Lease.Size != sizeof(Lease) || !Lease.Window || Lease.WindowBytes < 0x100000U ||
         Lease.EmiOffset != MTK_CONN_WLAN_EMI_FIRST ||
         Lease.EmiBytes != MTK_CONN_WLAN_EMI_END - MTK_CONN_WLAN_EMI_FIRST)) {
        if (Token) {
            Wlan->LeaseReleaseStatus = Wlan->Conn.Release(Wlan->Conn.Header.Context, Token, TRUE);
        }
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    Wlan->Token = Token;
    Wlan->Lease = Lease;
    Wlan->Window = Lease.Window;
#if MTK_WLAN_FRONT_PLATFORM_EMI
    // The core routes Wi-Fi RAM regions only inside the lease's EMI window.
    Wlan->Platform.EmiOffset = Lease.EmiOffset;
    Wlan->Platform.EmiBytes = Lease.EmiBytes;
#endif
    *Adie = Lease.Adie;
    return STATUS_SUCCESS;
}

static void OsReleaseLease(void *Context, bool Quiesced, bool FirmwareReset)
{
    WLAN_DEVICE *Wlan = Context;
    ULONGLONG Token = Wlan->Token;
    Wlan->Window = NULL;
    Wlan->Token = 0;
#if MTK_WLAN_FRONT_PLATFORM_EMI
    Wlan->Platform.EmiOffset = 0;
    Wlan->Platform.EmiBytes = 0;
#endif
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
        DbgPrintEx(DPFLTR_IHVNETWORK_ID, Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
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
    WlanUnlockCoreAndFlush(Context);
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

static void PlatformStallUs(void *Context, uint32_t Microseconds)
{
    UNREFERENCED_PARAMETER(Context);
    KeStallExecutionProcessor(Microseconds);
}

static uint64_t PlatformNowUs(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    return KeQueryInterruptTime() / 10U;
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
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        return ConnStatus(Wlan->Conn.SetInterrupt(Wlan->Conn.Header.Context, Wlan->Token, Enable ? TRUE : FALSE));
    }
    // The lease interface is PASSIVE only: switch from the work item.
    InterlockedOr(&Wlan->Work, Enable ? WLAN_WORK_INTERRUPT_ON : WLAN_WORK_INTERRUPT_OFF);
    WdfWorkItemEnqueue(Wlan->Worker);
    return MtkWlanOk;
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

static bool StaReceive(void *Context, const uint8_t *Frame, uint32_t Bytes)
{
    return WlanQueueReceive(Context, Frame, Bytes) != FALSE;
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
    WLAN_DEVICE *Wlan = Context;
    InterlockedOr(&Wlan->Work, WLAN_WORK_RECORD);
    WdfWorkItemEnqueue(Wlan->Worker);
}

static void StaFault(void *Context)
{
    WLAN_DEVICE *Wlan = Context;
    InterlockedOr(&Wlan->Work, WLAN_WORK_FAULT | WLAN_WORK_RECORD);
    WdfWorkItemEnqueue(Wlan->Worker);
}

/* ---- Lease callbacks, interrupt service, timers, work ------------------ */

NTSTATUS NTAPI WlanConnRevoke(PVOID ClientContext, BOOLEAN RegistersAccessible)
{
    WLAN_DEVICE *Wlan = ClientContext;
    // WCN0 is about to stop CONN: the core and data path stop here, before
    // returning, and Window is never used again for this lease.
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS Status = Wlan->Front.DmaQuiesced ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
    if (Wlan->Front.Leased) {
        Status = FrontRevoke(&Wlan->Front, RegistersAccessible != FALSE);
        Wlan->Window = NULL;
        InterlockedOr(&Wlan->Work, WLAN_WORK_REVOKED | WLAN_WORK_RECORD);
        WdfWorkItemEnqueue(Wlan->Worker);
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
    FrontTick(&Wlan->Front, KeQueryInterruptTime() / 10U);
    WlanUnlockCoreAndFlush(Wlan);
}

VOID WlanRecordTimer(WDFTIMER Timer)
{
    WLAN_DEVICE *Wlan = WlanContext(WdfTimerGetParentObject(Timer));
    InterlockedOr(&Wlan->Work, WLAN_WORK_RECORD);
    WdfWorkItemEnqueue(Wlan->Worker);
}

VOID WlanWork(WDFWORKITEM Item)
{
    WLAN_DEVICE *Wlan = WlanContext(WdfWorkItemGetParentObject(Item));
    LONG Work = InterlockedExchange(&Wlan->Work, 0);
    if (Work & (WLAN_WORK_INTERRUPT_ON | WLAN_WORK_INTERRUPT_OFF)) {
        KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
        if (Wlan->Token && Wlan->ConnHeld) {
            BOOLEAN Enable = (Work & WLAN_WORK_INTERRUPT_OFF) == 0;
            (void)Wlan->Conn.SetInterrupt(Wlan->Conn.Header.Context, Wlan->Token, Enable);
        }
        KeReleaseMutex(&Wlan->LifeLock, FALSE);
    }
    if (Work & WLAN_WORK_FAULT) {
        KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
        FrontStopFaulted(&Wlan->Front);
        ULONG Faults = Wlan->Front.Diag.Faults;
        KeReleaseMutex(&Wlan->LifeLock, FALSE);
        // A PnP restart brings up a fresh lease and core; give up after
        // repeated faults in one boot.
        WdfDeviceSetFailed(Wlan->Device, Faults > 3 ? WdfDeviceFailedNoRestart : WdfDeviceFailedAttemptRestart);
    }
    if (Work & WLAN_WORK_REVOKED) {
        WdfDeviceSetFailed(Wlan->Device, WdfDeviceFailedAttemptRestart);
    }
    if (Work & WLAN_WORK_RECORD) {
        WlanWriteDiag(Wlan);
    }
}

/* ---- WiFiCx capabilities ----------------------------------------------- */

typedef struct {
    WDI_CHANNEL_MAPPING_ENTRY Channels[2][MTK_WLAN_MAX_CHANNELS];
    WDI_PHY_TYPE Phys[2][3];
    UINT32 Widths[2][3];
    WIFI_BAND_INFO Bands[2];
    WIFI_PHY_INFO PhyInfo[5];
    DOT11_AUTH_CIPHER_PAIR Unicast[6], Multicast[6], Management[2];
} WLAN_CAPS_STORAGE;

static VOID WlanRates(WIFI_PHY_INFO *Info, WDI_PHY_TYPE Type)
{
    // 500 kb/s units: DSSS/CCK, then OFDM.
    static const UINT16 Cck[] = {2, 4, 11, 22};
    static const UINT16 Ofdm[] = {12, 18, 24, 36, 48, 72, 96, 108};
    Info->PhyType = Type;
    Info->NumberDataRateEntries = 0;
    if (Type == WDI_PHY_TYPE_HRDSSS || Type == WDI_PHY_TYPE_ERP) {
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(Cck); ++Index) {
            Info->DataRateList[Info->NumberDataRateEntries++].DataRateValue = Cck[Index];
        }
    }
    if (Type != WDI_PHY_TYPE_HRDSSS) {
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(Ofdm); ++Index) {
            Info->DataRateList[Info->NumberDataRateEntries++].DataRateValue = Ofdm[Index];
        }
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
        Station.PrivacyExemptionListSize = STATION_MAX_EXEMPTIONS;
        Station.KeyMappingTableSize = 2;
        Station.DefaultKeyTableSize = 4;
        Station.WEPKeyValueMaxLength = 0;
        Station.MaxNumPerSTA = 4;
        Station.SupportedQOSFlags = Caps->Ht ? 1 : 0;   // DOT11_QOS_PROTOCOL_FLAG_WMM
        Station.MFPCapable = Caps->ManagementFrameProtection ? 1 : 0;
        Station.AutoPowerSaveMode = TRUE;
        Station.NumSupportedUnicastAlgorithms = Unicast;
        Station.UnicastAlgorithmsList = S->Unicast;
        Station.NumSupportedMulticastDataAlgorithms = Multicast;
        Station.MulticastDataAlgorithmsList = S->Multicast;
        Station.NumSupportedMulticastMgmtAlgorithms = Management;
        Station.MulticastMgmtAlgorithmsList = Management ? S->Management : NULL;
        Status = WifiDeviceSetStationCapabilities(Wlan->Device, &Station);
    }

    ULONG BandCount = 0, PhyCount = 0;
    if (Status == STATUS_SUCCESS) {
        for (ULONG Band = 0; Band < 2; ++Band) {
            if (!(Caps->Bands & (1U << Band))) {
                continue;
            }
            WIFI_BAND_INFO *Info = &S->Bands[BandCount];
            ULONG Channels = 0, Phys = 0, Widths = 0;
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
            if (Caps->Ht) {
                S->Phys[Band][Phys++] = WDI_PHY_TYPE_HT;
            }
            if (Caps->Vht && Band == MtkWlanBand5G && Phys < 3) {
                S->Phys[Band][Phys++] = WDI_PHY_TYPE_VHT;
            }
            S->Widths[Band][Widths++] = 20;
            if (Caps->Ht) {
                S->Widths[Band][Widths++] = 40;
            }
            if (Caps->Vht && Band == MtkWlanBand5G) {
                S->Widths[Band][Widths++] = 80;
            }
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
        static const WDI_PHY_TYPE Types[] = {WDI_PHY_TYPE_HRDSSS, WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_OFDM,
                                             WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT};
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(Types); ++Index) {
            if ((Types[Index] == WDI_PHY_TYPE_HT && !Caps->Ht) || (Types[Index] == WDI_PHY_TYPE_VHT && !Caps->Vht) ||
                (Types[Index] == WDI_PHY_TYPE_OFDM && !(Caps->Bands & (1U << MtkWlanBand5G))) ||
                (Types[Index] <= WDI_PHY_TYPE_ERP && Types[Index] != WDI_PHY_TYPE_OFDM &&
                 !(Caps->Bands & (1U << MtkWlanBand2G)))) {
                continue;
            }
            WlanRates(&S->PhyInfo[PhyCount++], Types[Index]);
        }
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
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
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
    WlanLockCore(Wlan);
    RtlZeroMemory(&Wlan->FwdlDiag, sizeof(Wlan->FwdlDiag));
    WlanUnlockCore(Wlan);
    Wlan->LeaseReleaseStatus = STATUS_PENDING;
    NTSTATUS Status = Wlan->Removed ? STATUS_DEVICE_REMOVED : FrontD0Entry(&Wlan->Front);
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_TRACE_LEVEL,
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
        WdfTimerStart(Wlan->Tick, WDF_REL_TIMEOUT_IN_MS(WLAN_TICK_MS));
        WdfTimerStart(Wlan->RecordTimer, WDF_REL_TIMEOUT_IN_MS(WLAN_RECORD_MS));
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
    WdfTimerStop(Wlan->Tick, TRUE);
    WdfTimerStop(Wlan->RecordTimer, TRUE);
    KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
    Wlan->LeaseReleaseStatus = STATUS_PENDING;
    NTSTATUS Status = FrontD0Exit(&Wlan->Front, (uint32_t)Target);
    NTSTATUS Release = Wlan->LeaseReleaseStatus;
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    WlanRecordLifecycle(Wlan, L"MtkWlanD0ExitStatus", "D0 exit core stop", Status);
    WlanRecordLifecycle(Wlan, L"MtkWlanD0ExitLeaseReleaseStatus", "D0 exit WCN0 lease", Release);
    KeFlushQueuedDpcs();
    WlanWriteDiag(Wlan);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

VOID WlanSurpriseRemoval(WDFDEVICE Device)
{
    WLAN_DEVICE *Wlan = WlanContext(Device);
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
    WDFIOTARGET Target = Wlan->Target;
    PDEVICE_OBJECT Provider = Wlan->Provider;
    Wlan->Target = NULL;
    Wlan->Provider = NULL;
    WlanDropInterface(Wlan);
    if (Wlan->DmaAdapter && Wlan->Front.DmaQuiesced) {
        PDMA_ADAPTER Adapter = Wlan->DmaAdapter;
        MTK_WLAN_DMA_REGION *Dma = &Wlan->Front.Dma;
        PHYSICAL_ADDRESS Address;
        Address.QuadPart = (LONGLONG)Dma->Bus;
        Adapter->DmaOperations->FreeCommonBuffer(Adapter, Dma->Bytes, Address, (PVOID)Dma->Va, FALSE);
        Adapter->DmaOperations->PutDmaAdapter(Adapter);
        Wlan->DmaAdapter = NULL;
        RtlZeroMemory(Dma, sizeof(*Dma));
    }
    if (Wlan->Firmware) {
        ExFreePoolWithTag(Wlan->Firmware, WLAN_POOL_TAG);
        Wlan->Firmware = NULL;
    }
    KeReleaseMutex(&Wlan->LifeLock, FALSE);
    IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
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
        WLAN_DEVICE *Wlan = WlanContext(Device);
        KeWaitForSingleObject(&Wlan->LifeLock, Executive, KernelMode, FALSE, NULL);
        PDEVICE_OBJECT Provider = Wlan->Removed ? NULL : Wlan->Provider;
        PDEVICE_RELATIONS Old = (PDEVICE_RELATIONS)Irp->IoStatus.Information;
        ULONG OldCount = Old ? Old->Count : 0;
        BOOLEAN Present = FALSE;
        for (ULONG Index = 0; Provider && Index < OldCount; ++Index) {
            Present |= Old->Objects[Index] == Provider;
        }
        NTSTATUS Status = STATUS_SUCCESS;
        if ((Provider && !Present) || !Old) {
            ULONG Count = OldCount + (Provider && !Present ? 1U : 0U);
            PDEVICE_RELATIONS Next = ExAllocatePool2(POOL_FLAG_PAGED,
                FIELD_OFFSET(DEVICE_RELATIONS, Objects) + (SIZE_T)(Count ? Count : 1U) * sizeof(PDEVICE_OBJECT),
                WLAN_POOL_TAG);
            if (!Next) {
                Status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                Next->Count = Count;
                if (OldCount) {
                    RtlCopyMemory(Next->Objects, Old->Objects, OldCount * sizeof(PDEVICE_OBJECT));
                }
                if (Count > OldCount) {
                    ObReferenceObject(Provider);
                    Next->Objects[OldCount] = Provider;
                }
                if (Old) {
                    ExFreePool(Old);
                }
                Irp->IoStatus.Information = (ULONG_PTR)Next;
                Irp->IoStatus.Status = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&Wlan->LifeLock, FALSE);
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

NTSTATUS WlanCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *Init)
{
    WLAN_DEVICE *Wlan = WlanContext(Device);
    if (WifiAdapterInitGetType(Init) != WIFI_ADAPTER_EXTENSIBLE_STATION || Wlan->Adapter) {
        return STATUS_NOT_SUPPORTED;
    }
    NET_ADAPTER_DATAPATH_CALLBACKS Datapath;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&Datapath, WlanCreateTxQueue, WlanCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(Init, &Datapath);
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, WLAN_ADAPTER);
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

    // 1x1 VHT80 MCS9 (433.3 Mb/s) is the fastest link the radio can make.
    NET_ADAPTER_LINK_LAYER_CAPABILITIES LinkLayer;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&LinkLayer, 433300000ULL, 433300000ULL);
    NetAdapterSetLinkLayerCapabilities(Adapter, &LinkLayer);
    NetAdapterSetLinkLayerMtuSize(Adapter, 1500);
    NET_ADAPTER_TX_CAPABILITIES Tx;
    NET_ADAPTER_TX_CAPABILITIES_INIT(&Tx, 1);
    NET_ADAPTER_RX_CAPABILITIES Rx;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&Rx, 2048, 1);
    NetAdapterSetDataPathCapabilities(Adapter, &Tx, &Rx);

    SetLinkState(Adapter, FALSE, 0);
    Status = NetAdapterStart(Adapter);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Wlan->Adapter = Adapter;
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
    KeInitializeDpc(&Wlan->ServiceDpc, WlanServiceDpc, Wlan);
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    KeInitializeMutex(&Wlan->LifeLock, 0);
    Status = WdfSpinLockCreate(&Attributes, &Wlan->CoreLock);
    if (Status == STATUS_SUCCESS) {
        WDF_TIMER_CONFIG Timer;
        WDF_TIMER_CONFIG_INIT_PERIODIC(&Timer, WlanTick, WLAN_TICK_MS);
        Status = WdfTimerCreate(&Timer, &Attributes, &Wlan->Tick);
    }
    if (Status == STATUS_SUCCESS) {
        // The periodic timer queues registry writes to the existing passive worker.
        WDF_OBJECT_ATTRIBUTES TimerAttributes;
        WDF_OBJECT_ATTRIBUTES_INIT(&TimerAttributes);
        TimerAttributes.ParentObject = Device;
        TimerAttributes.ExecutionLevel = WdfExecutionLevelDispatch;
        WDF_TIMER_CONFIG Timer;
        WDF_TIMER_CONFIG_INIT_PERIODIC(&Timer, WlanRecordTimer, WLAN_RECORD_MS);
        Timer.AutomaticSerialization = FALSE;
        Status = WdfTimerCreate(&Timer, &TimerAttributes, &Wlan->RecordTimer);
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
    Wlan->Platform = (MTK_WLAN_PLATFORM){
        .Context = Wlan, .Read32 = PlatformRead32, .Write32 = PlatformWrite32, .Barrier = PlatformBarrier,
        .StallUs = PlatformStallUs, .NowUs = PlatformNowUs, .EmiWrite = PlatformEmiWrite,
        .SetInterrupt = PlatformSetInterrupt, .FwdlFailureDiag = PlatformFwdlFailureDiag};
    Wlan->FrontOs = (FRONT_OS){
        .Context = Wlan, .MarkerRead = OsMarkerRead, .MarkerWrite = OsMarkerWrite,
        .MarkerDelete = OsMarkerDelete, .RecordStart = OsRecordStart, .OpenProvider = OsOpenProvider,
        .QueryInterface = OsQueryInterface, .CreateDma = OsCreateDma, .Acquire = OsAcquire,
        .ReleaseLease = OsReleaseLease, .LoadFirmware = OsLoadFirmware, .AddressLoad = OsAddressLoad,
        .AddressStore = OsAddressStore, .Random = OsRandom, .LockCore = OsLockCore, .UnlockCore = OsUnlockCore};
    Wlan->StationOs = (STATION_OS){
        .Context = Wlan, .Complete = StaComplete, .Indicate = StaIndicate, .Receive = StaReceive,
        .TransmitReady = StaTransmitReady, .Link = StaLink, .Record = StaRecord, .Fault = StaFault};
    FrontInit(&Wlan->Front, &Wlan->FrontOs, Wlan->Core, &Wlan->Platform, &Wlan->StationOs);

    // No S0 idle: without wake-on-WLAN an idle D3 would drop the association.
    WIFI_DEVICE_CONFIG Config;
    WIFI_DEVICE_CONFIG_INIT(&Config, WDI_VERSION_LATEST, WlanSendCommand, WlanCreateAdapter,
                            WlanCreateWifiDirectDevice);
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(WifiDeviceInitialize(Device, &Config)));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Object, PUNICODE_STRING Path)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, WlanAddDevice);
    Config.DriverPoolTag = WLAN_POOL_TAG;
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(WdfDriverCreate(Object, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE)));
}

#undef T70_TRACE_DRIVER
