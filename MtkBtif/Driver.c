// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkBtif"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <Library/MtkBtifCore.h>
#include <Library/MtkWmtMode.h>
#include "HciTransport.h"
#include "VendorInit.h"
#include <bcrypt.h>
#include "BtifDma.h"
#include "Thermal.h"
#include "../MtkConn/BtifInterface.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BtifDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BtifPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BtifRelease;
EVT_WDF_DEVICE_D0_ENTRY BtifD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED BtifD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT BtifD0Exit;
EVT_WDF_DEVICE_SURPRISE_REMOVAL BtifSurpriseRemoval;
EVT_WDF_INTERRUPT_ISR BtifInterrupt;
EVT_WDF_INTERRUPT_WORKITEM BtifInterruptFailure;
EVT_WDF_TIMER BtifRetryTimeout;
EVT_WDF_IO_TARGET_QUERY_REMOVE BtifProviderQueryRemove;
EVT_WDF_IO_TARGET_REMOVE_COMPLETE BtifProviderRemoved;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BtifQueryRelations;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtifChildIoctl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtifParentIoctl;
EVT_WDF_IO_QUEUE_IO_CANCELED_ON_QUEUE BtifWriteCanceled;
EVT_WDF_IO_QUEUE_IO_CANCELED_ON_QUEUE BtifReadCanceledOnQueue;

typedef struct {
    WDFWAITLOCK Lock;
    WDFTIMER RetryTimer;
    WDFIOTARGET Target;
    PDEVICE_OBJECT Provider;
    MTK_CONN_BTIF_INTERFACE Conn;
    MTK_CONN_BTIF_ADIE *GetAdie;
    MTK_CONN_BTIF_RADIO_BIND *BindRadio;
    MTK_CONN_BTIF_RADIO SharedRadio;
    MTK_WMT_FULL_CONTROL SharedControl;
    ULONGLONG SharedTicket;
    // Owner->Lock protects all thermal state. No caller buffer crosses a wait.
    ULONGLONG ThermalSession, ThermalToken, ThermalBlockedSession;
    UCHAR ThermalCommand, ThermalRaw;
    BOOLEAN ThermalActive, ThermalSent;
    NTSTATUS ThermalStatus;
    BOOLEAN SharedUncertain, LastTxWasShared;
    MTK_BT_VENDOR_INIT Vendor;
    ULONG VendorAttempts;
    UCHAR VendorAddressSource;
    ULONGLONG VendorSession;
    BOOLEAN VendorReady;
    ULONGLONG Token, ModeSession;
    PVOID Mapping[3];
    MTK_BTIF_CORE Fifo;
    MTK_WMT_MODE Mode;
    MTK_WMT_FULL_CONTROL Radio;
    BOOLEAN RadioReady;
    MTK_BT_HCI_TRANSPORT Hci;
    ULONG HciEpoch;
    WDFDEVICE BthxChild;
    WDFQUEUE ParentQueue, ReadEventQueue, ReadAclQueue, WriteQueue;
    MTK_STP_FRAME PendingHciFrame;
    ULONG PendingHciFrameOffset, PendingHciFrameLength;
    UCHAR PendingHciRaw[MTK_BTIF_RX_BUDGET];
    ULONG PendingHciRawLength;
    BOOLEAN PendingHciFrameActive, RxPaused;
    WDFINTERRUPT Interrupts[3];
    WDFDMAENABLER DmaEnabler;
    MTK_BTIF_DMA Dma;
    BOOLEAN Prepared;
    BOOLEAN Removed;
    BOOLEAN Faulted;
    // Start attempt in progress (marker written), its stage, and the detail
    // recorded when it completes.
    BOOLEAN Attempt;
    ULONG Stage, StartDetail;
} BTIF_OWNER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BTIF_OWNER, BtifContext)

static VOID BtifCompleteReadQueue(BTIF_OWNER *Owner, UCHAR Type);
static VOID BtifCompleteWrite(WDFREQUEST Request, ULONG Written, NTSTATUS TransferStatus);

/* DMA accounting releases the HCI write slot. Detach its request under the
 * same lock, before a new write or cancellation can change the queue. */
static WDFREQUEST BtifTakeWrite(BTIF_OWNER *Owner)
{
    WDFREQUEST Request = NULL;
    if (WdfIoQueueRetrieveNextRequest(Owner->WriteQueue, &Request) != STATUS_SUCCESS) return NULL;
    return Request;
}
static VOID BtifFailQueuedRequests(BTIF_OWNER *Owner, NTSTATUS Status);
static ULONG BtifQuietLocked(BTIF_OWNER *Owner, ULONGLONG Token);

static const ULONGLONG BtifBase[3] = {0x1100c000, 0x10217b00, 0x10217b80};
static const ULONG BtifLength[3] = {0x1000, 0x80, 0x80};
// Stock IRQ indices 0/1/2: BTIF, APDMA TX, APDMA RX (hal_dma_set_default_setting).
static const ULONG BtifGsi[3] = {222, 216, 217};
#define BTIF_LINE_BIT(Line) (1UL << (Line))
// An RX VFF holds 8192 bytes and one pass consumes MTK_BTIF_RX_BUDGET. Twice
// that many passes without draining means bytes arrived after the RX flag was
// cleared, so the threshold flag is set again and the line refires.
#define BTIF_SERVICE_PASSES (2U * MTK_BTIF_DMA_VFF_BYTES / MTK_BTIF_RX_BUDGET)
/* MediaTek WMT source enum assigns WMTDRV_TYPE_BT = 0. */
#define MTK_WMT_FUNCTION_BT 0U

/*
 * BTI0 start stages, in order. The attempt marker holds 0x100 | stage while a
 * stage runs. Started and Interrupted are record values only.
 */
typedef enum {
    MtkBtifStageStarted,        // record: start completed, detail 1 = new WMT session
    MtkBtifStageInterrupted,    // record: a previous attempt did not close
    /* PrepareHardware */
    MtkBtifStageResources,      // validate and map the BTIF, APDMA TX and RX windows
    MtkBtifStageProvider,       // open the WCN0 BTIF interface
    MtkBtifStageInterrupts,     // create the GSIV 222/216/217 passive interrupts
    MtkBtifStageDma,            // DMA enabler, VFF common buffers, APDMA attach
    /* D0 entry */
    MtkBtifStageLease,          // WCN0 lease: CONN running, BTIF clock gate open
    MtkBtifStageFifo,           // BTIF controller and APDMA TX/RX start
    MtkBtifStageSession,        // claim the WCN0 MCU session, WMT state init
    MtkBtifStageMode,           // WMT/STP mode handshake (new MCU session only)
    MtkBtifStageHci,            // HCI transport open
    MtkBtifStageRadio,          // WMT BT function-on
    MtkBtifStageConnect,        // KMDF connects GSIV 222/216/217
    MtkBtifStageVendor,         // post-WMT HCI vendor configuration, detail = opcode/status
    MtkBtifStageCount
} MTK_BTIF_STAGE;
C_ASSERT(MtkBtifStageCount <= 0x100);

/*
 * Start attempt marker and start record, all REG_DWORD values under the
 * device's "Device Parameters" key
 * (HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA6795\<instance>):
 *   MtkBtifAttempt  0x100 | MTK_BTIF_STAGE while a start stage runs
 *   MtkBtifStage    stage where the last start ended (Started on success)
 *   MtkBtifStatus   its NTSTATUS
 *   MtkBtifDetail   one stage-specific value
 * The marker is written and flushed before each stage and deleted when the
 * attempt returns, on success or failure. A marker that survives a reset
 * identifies an earlier attempt that did not close. PrepareHardware records
 * MtkBtifStageInterrupted with the marker as detail and starts normally.
 * A device key that cannot be opened, or a failed write, does not block start.
 */
static const WCHAR BtifAttemptName[] = L"MtkBtifAttempt";

static NTSTATUS BtifRecordKey(PDEVICE_OBJECT Pdo, ULONG Access, HANDLE *Key)
{
    *Key = NULL;
    if (!Pdo || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    return IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, Access, Key);
}

/* Read a surviving marker for diagnostics. A marker that is not a DWORD
 * is recorded as MAXULONG. */
static NTSTATUS BtifAttemptBegin(PDEVICE_OBJECT Pdo, ULONG *Previous)
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    } Value;
    UNICODE_STRING Name;
    HANDLE Key;
    ULONG Length = 0;
    *Previous = 0;
    if (!NT_SUCCESS(BtifRecordKey(Pdo, KEY_QUERY_VALUE, &Key))) {
        return STATUS_SUCCESS;
    }
    RtlInitUnicodeString(&Name, BtifAttemptName);
    NTSTATUS Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Value, sizeof(Value), &Length);
    ZwClose(Key);
    if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
        return STATUS_SUCCESS;
    }
    *Previous = NT_SUCCESS(Status) && Value.Info.Type == REG_DWORD && Value.Info.DataLength == sizeof(ULONG) ?
                *(const ULONG *)Value.Info.Data : MAXULONG;
    return STATUS_SUCCESS;
}

static VOID BtifAttemptStage(PDEVICE_OBJECT Pdo, ULONG Stage)
{
    UNICODE_STRING Name;
    HANDLE Key;
    ULONG Value = 0x100U | Stage;
    if (!NT_SUCCESS(BtifRecordKey(Pdo, KEY_SET_VALUE, &Key))) {
        return;
    }
    RtlInitUnicodeString(&Name, BtifAttemptName);
    if (NT_SUCCESS(ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Value, sizeof(Value)))) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

static VOID BtifAttemptEnd(PDEVICE_OBJECT Pdo)
{
    UNICODE_STRING Name;
    HANDLE Key;
    if (!NT_SUCCESS(BtifRecordKey(Pdo, KEY_SET_VALUE, &Key))) {
        return;
    }
    RtlInitUnicodeString(&Name, BtifAttemptName);
    if (NT_SUCCESS(ZwDeleteValueKey(Key, &Name))) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

static VOID BtifRecordStart(PDEVICE_OBJECT Pdo, ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    static const WCHAR *const Names[] = {L"MtkBtifStage", L"MtkBtifStatus", L"MtkBtifDetail"};
    ULONG Values[] = {Stage, (ULONG)Status, Detail};
    HANDLE Key;
    if (NT_SUCCESS(BtifRecordKey(Pdo, KEY_SET_VALUE, &Key))) {
        for (ULONG Index = 0; Index < RTL_NUMBER_OF(Names); ++Index) {
            UNICODE_STRING Name;
            RtlInitUnicodeString(&Name, Names[Index]);
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Values[Index], sizeof(ULONG));
        }
        ZwClose(Key);
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "MtkBtif: start stage %lu status 0x%08lx detail 0x%08lx\n", Stage, (ULONG)Status, Detail);
}

/* Remove a previous failure sample before entering a new WMT handshake. The
 * existing stage-marker flush persists this deletion; no extra hive flush is
 * issued for diagnostics. */
static VOID BtifDeleteWmtDiag(PDEVICE_OBJECT Pdo)
{
    HANDLE Key;
    if (NT_SUCCESS(BtifRecordKey(Pdo, KEY_SET_VALUE, &Key))) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, L"MtkBtifWmtDiag");
        NTSTATUS Status = ZwDeleteValueKey(Key, &Name);
        ZwClose(Key);
        if (Status != STATUS_SUCCESS && Status != STATUS_OBJECT_NAME_NOT_FOUND) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "MtkBtif: WMT diagnostic delete failed 0x%08lx\n", (ULONG)Status);
        }
    }
}

/* One fixed-layout record, persisted by the existing attempt-close flush. */
static VOID BtifRecordWmtDiag(PDEVICE_OBJECT Pdo, const MTK_BTIF_WMT_DIAG *Diag)
{
    HANDLE Key;
    NTSTATUS Status = BtifRecordKey(Pdo, KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) return;
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, L"MtkBtifWmtDiag");
    Status = ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Diag, sizeof(*Diag));
    ZwClose(Key);
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkBtif: WMT diagnostic write failed 0x%08lx\n", (ULONG)Status);
        return;
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "MtkBtif: WMT diag v%lu uptime100ns=0x%I64x session=0x%I64x status=0x%08lx stage=%lu failure=%lu reply=%lu capture=0x%08lx mask=0x%08lx\n",
               Diag->Version, Diag->Uptime100ns, Diag->WcnSession, Diag->ModeStatus,
               Diag->ModeStage, Diag->ModeFailure, Diag->ModeReplyBytes,
               Diag->CaptureStatus, Diag->ReadMask);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "MtkBtif: WMT diag BTIF IER=0x%08lx DMA=0x%08lx TX en=0x%08lx ier=0x%08lx wpt=0x%08lx rpt=0x%08lx valid=0x%08lx left=0x%08lx\n",
               Diag->BtifIer, Diag->BtifDmaEnable, Diag->TxDmaEnable,
               Diag->TxInterruptEnable, Diag->TxWpt, Diag->TxRpt,
               Diag->TxValid, Diag->TxLeft);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "MtkBtif: WMT diag RX en=0x%08lx ier=0x%08lx wpt=0x%08lx rpt=0x%08lx valid=0x%08lx left=0x%08lx\n",
               Diag->RxDmaEnable, Diag->RxInterruptEnable, Diag->RxWpt,
               Diag->RxRpt, Diag->RxValid, Diag->RxLeft);
}

static VOID BtifMark(WDFDEVICE Device, ULONG Stage)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    Owner->Stage = Stage;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "MtkBtif: advancing to start stage %lu\n", Stage);
    if (Stage == MtkBtifStageMode) {
        BtifDeleteWmtDiag(WdfDeviceWdmGetPhysicalDevice(Device));
    }
    if (Owner->Attempt) {
        BtifAttemptStage(WdfDeviceWdmGetPhysicalDevice(Device), Stage);
    }
}

static VOID BtifAttemptOpen(WDFDEVICE Device, ULONG Stage)
{
    BtifContext(Device)->Attempt = TRUE;
    BtifMark(Device, Stage);
}

/* Record how the attempt ended and delete its marker. A failure records the
 * current stage; Done records a completed start. The record is written
 * before the delete, whose flush also persists it. */
static VOID BtifAttemptClose(WDFDEVICE Device, NTSTATUS Status, ULONG Detail, BOOLEAN Done)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    if (!Owner->Attempt) {
        return;
    }
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    if (Status != STATUS_SUCCESS) {
        BtifRecordStart(Pdo, Owner->Stage, Status, Detail);
    } else if (Done) {
        BtifRecordStart(Pdo, MtkBtifStageStarted, Status, Detail);
    }
    Owner->Attempt = FALSE;
    BtifAttemptEnd(Pdo);
}

static NTSTATUS BtifValidate(WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    ULONG Pass, Index;
    if (!Raw || !Translated || WdfCmResourceListGetCount(Raw) != 6 ||
        WdfCmResourceListGetCount(Translated) != 6) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (Pass = 0; Pass < 2; ++Pass) {
        for (Index = 0; Index < 6; ++Index) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR R = WdfCmResourceListGetDescriptor(Pass ? Translated : Raw, Index);
            if (!R) return STATUS_DEVICE_CONFIGURATION_ERROR;
            if (Index < 3) {
                if (R->Type != CmResourceTypeMemory ||
                    R->u.Memory.Start.QuadPart != (LONGLONG)BtifBase[Index] ||
                    R->u.Memory.Length != BtifLength[Index] ||
                    // Access bits only, as MtkUsb checks: Windows may add other memory flags.
                    (R->Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)) !=
                        CM_RESOURCE_MEMORY_READ_WRITE)
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
            } else {
                if (R->Type != CmResourceTypeInterrupt ||
                    (R->ShareDisposition != CmResourceShareDeviceExclusive &&
                     R->ShareDisposition != CmResourceShareDriverExclusive) ||
                    (R->Flags & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE |
                                 CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT)) ||
                    (!Pass && R->u.Interrupt.Vector != BtifGsi[Index - 3]))
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                // Translated vector/level/affinity are OS-assigned, not GSIVs.
            }
        }
    }
    return STATUS_SUCCESS;
}

static VOID BtifDropMappings(BTIF_OWNER *Owner)
{
    for (ULONG Index = 3; Index != 0; --Index) {
        PVOID Mapping = Owner->Mapping[Index - 1];
        Owner->Mapping[Index - 1] = NULL;
        if (Mapping) {
            MmUnmapIoSpace(Mapping, BtifLength[Index - 1]);
        }
    }
}

// These functions are reachable only inside a WCN0 Access callback.
static int BtifRead(void *Context, unsigned Region, unsigned Offset, unsigned Width, unsigned *Value)
{
    BTIF_OWNER *Owner = Context;
    if (Region >= RTL_NUMBER_OF(BtifLength) || !Owner->Mapping[Region] ||
        (Width == 1 ? (Region != 0 || Offset != 0) :
         (Width != 4 || (Offset & 3) || Offset > BtifLength[Region] - 4))) {
        return -1;
    }
    volatile UCHAR *Address = (volatile UCHAR *)Owner->Mapping[Region] + Offset;
    *Value = Width == 1 ? READ_REGISTER_UCHAR(Address) : READ_REGISTER_ULONG((volatile ULONG *)Address);
    return 0;
}

static int BtifWrite(void *Context, unsigned Region, unsigned Offset, unsigned Width, unsigned Value)
{
    BTIF_OWNER *Owner = Context;
    if (Region != 0 || !Owner->Mapping[0] ||
        (Width == 1 ? (Offset != 0 || Value > MAXUCHAR) :
         (Width != 4 || (Offset & 3) || Offset > BtifLength[0] - 4))) {
        return -1;
    }
    volatile UCHAR *Address = (volatile UCHAR *)Owner->Mapping[0] + Offset;
    if (Width == 1) {
        WRITE_REGISTER_UCHAR(Address, (UCHAR)Value);
    } else {
        WRITE_REGISTER_ULONG((volatile ULONG *)Address, Value);
    }
    return 0;
}

static void BtifBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    __dsb(15);
}

// MtkBtifCore's view of the controller. While DMA owns the data path the BTIF
// IER bits 0/1 stay masked in hardware (stock keeps the BTIF IRQ disabled in
// DMA mode); the core's IER writes land in a shadow, and byte FIFO access is
// refused so PIO can never take bytes from the DMA stream.
static int BtifCoreRead(void *Context, unsigned Region, unsigned Offset, unsigned Width, unsigned *Value)
{
    BTIF_OWNER *Owner = Context;
    if (Width == 1 && Owner->Dma.Live) return -1;
    int Failed = BtifRead(Owner, Region, Offset, Width, Value);
    if (!Failed && Owner->Dma.Shadow && Region == 0 && Offset == 4 && Width == 4 && *Value != MAXULONG)
        *Value = (*Value & ~3U) | Owner->Dma.CoreIer;
    return Failed;
}

static int BtifCoreWrite(void *Context, unsigned Region, unsigned Offset, unsigned Width, unsigned Value)
{
    BTIF_OWNER *Owner = Context;
    if (Width == 1 && Owner->Dma.Live) return -1;
    if (Owner->Dma.Shadow && Region == 0 && Offset == 4 && Width == 4) {
        Owner->Dma.CoreIer = Value & 3U;
        Value &= ~3U;
    }
    return BtifWrite(Owner, Region, Offset, Width, Value);
}

static int BtifDmaRead(void *Context, unsigned Region, unsigned Offset, unsigned *Value)
{
    return BtifRead(Context, Region, Offset, 4, Value);
}

// APDMA channel registers, plus the two BTIF controls DMA mode owns: IER and DMA_EN.
static int BtifDmaWrite(void *Context, unsigned Region, unsigned Offset, unsigned Value)
{
    BTIF_OWNER *Owner = Context;
    if (Region >= RTL_NUMBER_OF(BtifLength) || !Owner->Mapping[Region] || (Offset & 3) ||
        Offset > BtifLength[Region] - 4 || (Region == 0 && Offset != 4 && Offset != 0x4c)) {
        return -1;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Owner->Mapping[Region] + Offset), Value);
    return 0;
}

static void BtifStall(void *Context, unsigned Microseconds)
{
    UNREFERENCED_PARAMETER(Context);
    KeStallExecutionProcessor(Microseconds);
}

static NTSTATUS ExactStatus(NTSTATUS Status)
{
    return Status == STATUS_SUCCESS || !NT_SUCCESS(Status) ? Status : STATUS_DEVICE_NOT_READY;
}

NTSTATUS BtifProviderQueryRemove(WDFIOTARGET Target)
{
    UNREFERENCED_PARAMETER(Target);
    return STATUS_DEVICE_BUSY;
}

VOID BtifProviderRemoved(WDFIOTARGET Target)
{
    WDFDEVICE Device = WdfIoTargetGetDevice(Target);
    BTIF_OWNER *Owner = BtifContext(Device);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    BOOLEAN Active = Owner->Target == Target && !Owner->Removed;
    if (Active) {
        Owner->Removed = TRUE;
        // CONN access is withdrawn, but the held lease keeps the clock on.
        (void)BtifQuietLocked(Owner, Owner->Token);
        if (Owner->HciEpoch != 0) {
            (void)MtkBtHciClose(&Owner->Hci, Owner->HciEpoch);
            Owner->HciEpoch = 0;
        }
    }
    WdfWaitLockRelease(Owner->Lock);

    WdfIoTargetClose(Target);
    if (Active) {
        BtifFailQueuedRequests(Owner, STATUS_DEVICE_NOT_CONNECTED);
        IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
        WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
    }
}

static NTSTATUS BtifOpenProvider(WDFDEVICE Device)
{
    BTIF_OWNER *Owner = BtifContext(Device);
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
             WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, &Target);
    if (Status == STATUS_SUCCESS) {
        WdfWaitLockAcquire(Owner->Lock, NULL);
        Owner->Target = Target;
        WdfWaitLockRelease(Owner->Lock);
        WDF_IO_TARGET_OPEN_PARAMS Params;
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Params, &Name, FILE_READ_ATTRIBUTES);
        Params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
        Params.EvtIoTargetQueryRemove = BtifProviderQueryRemove;
        Params.EvtIoTargetRemoveComplete = BtifProviderRemoved;
        Status = WdfIoTargetOpen(Target, &Params);
    }
    ExFreePool(Paths);
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }

    MTK_CONN_BTIF_INTERFACE_V4 Full = {0};
    MTK_CONN_BTIF_INTERFACE *Conn = &Full.V3.V2;
    USHORT Size = 0, Version = 0;
    static const struct { const GUID *Id; USHORT Size, Version; } Interfaces[] = {
        {&GUID_MTK_CONN_BTIF_INTERFACE_V4, sizeof(MTK_CONN_BTIF_INTERFACE_V4), MTK_CONN_BTIF_VERSION_4},
        {&GUID_MTK_CONN_BTIF_INTERFACE_V3, sizeof(MTK_CONN_BTIF_INTERFACE_V3), MTK_CONN_BTIF_VERSION_3},
        {&GUID_MTK_CONN_BTIF_INTERFACE_V2, sizeof(MTK_CONN_BTIF_INTERFACE), MTK_CONN_BTIF_INTERFACE_VERSION}
    };
    for (ULONG I = 0; I < RTL_NUMBER_OF(Interfaces); ++I) {
        RtlZeroMemory(&Full, sizeof(Full));
        Size = Interfaces[I].Size;
        Version = Interfaces[I].Version;
        Status = WdfIoTargetQueryForInterface(Target, Interfaces[I].Id,
                                             &Conn->Header, Size, Version, NULL);
        if (Status != STATUS_NOT_SUPPORTED) break;
    }
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    WdfWaitLockAcquire(Owner->Lock, NULL);
    // The target can disappear during the synchronous query.
    if (Owner->Removed) {
        Status = STATUS_DEVICE_REMOVED;
    } else {
        PDEVICE_OBJECT Pdo = WdfIoTargetWdmGetTargetPhysicalDevice(Target);
        if (Conn->Header.Size != Size || Conn->Header.Version != Version ||
            !Conn->Header.Context || !Conn->Header.InterfaceReference || !Conn->Header.InterfaceDereference ||
            !Conn->Acquire || !Conn->Access || !Conn->Release || !Conn->ClaimSession || !Pdo ||
            (Version >= MTK_CONN_BTIF_VERSION_3 && !Full.V3.GetAdie) ||
            (Version == MTK_CONN_BTIF_VERSION_4 && !Full.BindRadio) ||
            Pdo == WdfDeviceWdmGetPhysicalDevice(Device)) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            ObReferenceObject(Pdo);
            Owner->Provider = Pdo;
            Owner->Conn = *Conn;
            Owner->GetAdie = Version >= MTK_CONN_BTIF_VERSION_3 ? Full.V3.GetAdie : NULL;
            Owner->BindRadio = Version == MTK_CONN_BTIF_VERSION_4 ? Full.BindRadio : NULL;
        }
    }
    WdfWaitLockRelease(Owner->Lock);
    if (Status != STATUS_SUCCESS && Conn->Header.Context && Conn->Header.InterfaceDereference) {
        Conn->Header.InterfaceDereference(Conn->Header.Context);
    }
    return Status;
}

// Stock _btif_vfifo_init: one 8 KiB VFF per direction from dma_alloc_coherent
// with GFP_DMA | GFP_DMA32, VFF_ADDR masked by 0xfffffff8. The packet profile
// is a 32-bit bus master, so the common buffers sit below 4 GiB; BTI0 declares
// no _CCA, so the HAL treats the device as non-coherent and maps them uncached.
static NTSTATUS BtifCreateDma(WDFDEVICE Device, BTIF_OWNER *Owner)
{
    WDF_DMA_ENABLER_CONFIG Config;
    WDFDMAENABLER Enabler = NULL;
    WDFCOMMONBUFFER Buffers[2] = {NULL, NULL};
    WdfDeviceSetAlignmentRequirement(Device, FILE_OCTA_ALIGNMENT);
    WDF_DMA_ENABLER_CONFIG_INIT(&Config, WdfDmaProfilePacket, MTK_BTIF_DMA_VFF_BYTES);
    NTSTATUS Status = WdfDmaEnablerCreate(Device, &Config, WDF_NO_OBJECT_ATTRIBUTES, &Enabler);
    for (ULONG Index = 0; Status == STATUS_SUCCESS && Index < RTL_NUMBER_OF(Buffers); ++Index) {
        Status = WdfCommonBufferCreate(Enabler, MTK_BTIF_DMA_VFF_BYTES, WDF_NO_OBJECT_ATTRIBUTES,
                                       &Buffers[Index]);
        if (Status == STATUS_SUCCESS &&
            WdfCommonBufferGetLength(Buffers[Index]) < MTK_BTIF_DMA_VFF_BYTES) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (Status == STATUS_SUCCESS) {
        const MTK_BTIF_DMA_IO Io = {Owner, BtifDmaRead, BtifDmaWrite, BtifBarrier, BtifStall};
        WdfWaitLockAcquire(Owner->Lock, NULL);
        Status = MtkBtifDmaAttach(&Owner->Dma, &Io,
            WdfCommonBufferGetAlignedVirtualAddress(Buffers[0]),
            (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(Buffers[0]).QuadPart,
            WdfCommonBufferGetAlignedVirtualAddress(Buffers[1]),
            (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(Buffers[1]).QuadPart);
        if (Status == STATUS_SUCCESS) {
            Owner->DmaEnabler = Enabler;
        }
        WdfWaitLockRelease(Owner->Lock);
    }
    if (Status != STATUS_SUCCESS && Enabler) {
        // No channel has been programmed; the buffers were never visible to hardware.
        WdfObjectDelete(Enabler);
    }
    return ExactStatus(Status);
}

// Detail: the raw resource count, or the GSIV whose interrupt failed.
static NTSTATUS BtifPrepareHardware(WDFDEVICE Device, BTIF_OWNER *Owner, WDFCMRESLIST Raw,
                                    WDFCMRESLIST Translated, ULONG *Detail)
{
    *Detail = Raw ? WdfCmResourceListGetCount(Raw) : 0;
    // A DMA channel that could not be stopped keeps its VFF memory and blocks reuse.
    if (Owner->Prepared || Owner->Mapping[0] || Owner->Target || Owner->DmaEnabler || Owner->Dma.Live) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    NTSTATUS Status = BtifValidate(Raw, Translated);
    if (Status != STATUS_SUCCESS) {
        return Status;
    }
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(BtifBase); ++Index) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR R = WdfCmResourceListGetDescriptor(Translated, Index);
        Owner->Mapping[Index] = MmMapIoSpaceEx(R->u.Memory.Start, BtifLength[Index], PAGE_READWRITE | PAGE_NOCACHE);
        if (!Owner->Mapping[Index]) {
            BtifDropMappings(Owner);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    BtifMark(Device, MtkBtifStageProvider);
    *Detail = 0;
    Status = BtifOpenProvider(Device);
    if (Status == STATUS_SUCCESS) {
        BtifMark(Device, MtkBtifStageInterrupts);
    }
    // Resources 3/4/5: BTIF (GSIV222), APDMA TX (GSIV216), APDMA RX (GSIV217).
    for (ULONG Index = 0; Status == STATUS_SUCCESS && Index < RTL_NUMBER_OF(Owner->Interrupts); ++Index) {
        *Detail = BtifGsi[Index];
        WDF_INTERRUPT_CONFIG Config;
        WDFINTERRUPT Interrupt = NULL;
        WDF_INTERRUPT_CONFIG_INIT(&Config, BtifInterrupt, NULL);
        // If the OS refuses a passive connection for any of these GIC lines,
        // KMDF's PowerConnectInterruptFailed force-disconnects and calls
        // BtifD0Exit(WdfPowerDeviceD3Final), which stops or halts the FIFO and
        // both DMA channels and releases the lease: D0 fails with no live source.
        Config.PassiveHandling = TRUE;
        Config.WaitLock = NULL;
        Config.EvtInterruptWorkItem = BtifInterruptFailure;
        Config.InterruptRaw = WdfCmResourceListGetDescriptor(Raw, 3 + Index);
        Config.InterruptTranslated = WdfCmResourceListGetDescriptor(Translated, 3 + Index);
        Status = WdfInterruptCreate(Device, &Config, WDF_NO_OBJECT_ATTRIBUTES, &Interrupt);
        if (Status == STATUS_SUCCESS) {
            Owner->Interrupts[Index] = Interrupt;
        }
    }
    if (Status == STATUS_SUCCESS) {
        BtifMark(Device, MtkBtifStageDma);
        *Detail = 0;
        Status = BtifCreateDma(Device, Owner);
    }
    // KMDF calls ReleaseHardware even when PrepareHardware fails.
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Status == STATUS_SUCCESS && Owner->Removed) {
        Status = STATUS_DEVICE_REMOVED;
    }
    Owner->Prepared = Status == STATUS_SUCCESS;
    WdfWaitLockRelease(Owner->Lock);
    if (Status == STATUS_SUCCESS) {
        IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
    }
    return ExactStatus(Status);
}

NTSTATUS BtifPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    PDEVICE_OBJECT Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    ULONG Previous, Detail;
    NTSTATUS Status = BtifAttemptBegin(Pdo, &Previous);
    if (Previous) {
        BtifRecordStart(Pdo, MtkBtifStageInterrupted, STATUS_REQUEST_ABORTED, Previous);
    }
    BtifAttemptOpen(Device, MtkBtifStageResources);
    Status = BtifPrepareHardware(Device, BtifContext(Device), Raw, Translated, &Detail);
    BtifAttemptClose(Device, Status, Detail, FALSE);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS BtifCoreStatus(MTK_BTIF_STATUS Status)
{
    switch (Status) {
    case MtkBtifOk:
        return STATUS_SUCCESS;
    case MtkBtifBusy:
        return STATUS_DEVICE_BUSY;
    default:
        return STATUS_IO_DEVICE_ERROR;
    }
}

// Stock _btif_init: hal_btif_hw_init (MtkBtifCore), then the TX and RX DMA
// channels (ENABLE_BTIF_TX_DMA/ENABLE_BTIF_RX_DMA select DMA for both).
static NTSTATUS NTAPI BtifStartFifo(PVOID Context)
{
    BTIF_OWNER *Owner = Context;
    NTSTATUS Status = BtifCoreStatus(MtkBtifStart(&Owner->Fifo, MTK_BTIF_TX_TRIGGER,
                                                  MTK_BTIF_RX_TRIGGER));
    return Status == STATUS_SUCCESS ? ExactStatus(MtkBtifDmaStart(&Owner->Dma)) : Status;
}

// Both channels must be idle and disabled, and BTIF back in PIO mode, before
// MtkBtifCore restores the controls it saved at Start.
static NTSTATUS NTAPI BtifStopFifo(PVOID Context)
{
    BTIF_OWNER *Owner = Context;
    NTSTATUS Status = ExactStatus(MtkBtifDmaStop(&Owner->Dma, &Owner->Fifo));
    if (Status == STATUS_SUCCESS) {
        Status = BtifCoreStatus(MtkBtifStop(&Owner->Fifo));
    }
    if (Status == STATUS_SUCCESS) {
        Owner->Dma.Shadow = FALSE;
        Owner->Dma.CoreIer = 0;
    }
    return Status;
}

static NTSTATUS BtifMaskControllerIer(PVOID Context)
{
    unsigned Value;
    if (BtifRead(Context, 0, 4, 4, &Value) || Value == MAXULONG ||
        BtifWrite(Context, 0, 4, 4, Value & ~3U)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    BtifBarrier(Context);
    unsigned Actual;
    return !BtifRead(Context, 0, 4, 4, &Actual) && Actual == (Value & ~3U) ?
           STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

// RX backpressure skips service passes, so no source may stay live: the
// controller IER (already masked in DMA mode) and both channel IERs.
static NTSTATUS BtifMaskFifoInterrupts(BTIF_OWNER *Owner)
{
    NTSTATUS Status = BtifMaskControllerIer(Owner);
    return Status == STATUS_SUCCESS ? ExactStatus(MtkBtifDmaMask(&Owner->Dma)) : Status;
}

static NTSTATUS BtifRestoreFifoInterrupts(BTIF_OWNER *Owner)
{
    return ExactStatus(MtkBtifDmaUnmask(&Owner->Dma));
}

typedef struct {
    BTIF_OWNER *Owner;
    ULONG Live;
    BOOLEAN Ran;
} BTIF_QUIET;

static NTSTATUS NTAPI BtifQuietFifo(PVOID Context)
{
    BTIF_QUIET *Quiet = Context;
    BOOLEAN TxLive = FALSE, RxLive = FALSE;
    unsigned Value;
    NTSTATUS Status = STATUS_SUCCESS;
    Quiet->Ran = TRUE;
    Quiet->Live = 0;
    if (BtifRead(Quiet->Owner, 0, 4, 4, &Value) || Value == MAXULONG) {
        Status = STATUS_IO_DEVICE_ERROR;
    } else if (Value & 3U) {
        Quiet->Live |= BTIF_LINE_BIT(MTK_BTIF_LINE_BTIF);
        Status = BtifMaskControllerIer(Quiet->Owner);
    }
    // Mask both APDMA lines even if the controller could not be reached.
    NTSTATUS Dma = ExactStatus(MtkBtifDmaQuiet(&Quiet->Owner->Dma, &TxLive, &RxLive));
    if (TxLive) Quiet->Live |= BTIF_LINE_BIT(MTK_BTIF_LINE_TX_DMA);
    if (RxLive) Quiet->Live |= BTIF_LINE_BIT(MTK_BTIF_LINE_RX_DMA);
    return Status == STATUS_SUCCESS ? Dma : Status;
}

// The caller holds Lock. Token must be the BTIF lease still held from WCN0:
// until it is released, CONN keeps the BTIF clock gate open (it restores the
// gate only after the lease is gone), and WCN0 verified the AP_DMA clock when
// it granted the lease. Prefer the CONN-serialized path; once removal has
// withdrawn that path, mask through the still-mapped windows.
// The result has BTIF_LINE_BIT set for each line whose source this call found
// enabled or flagged and then masked and acknowledged, also when another
// register access failed: that line may have been raised and is now quiet.
// Zero means nothing was pending or the hardware cannot be reached safely.
// A quiet that ran under CONN is not repeated: its masks already cleared the
// enables a second pass would look for.
static ULONG BtifQuietLocked(BTIF_OWNER *Owner, ULONGLONG Token)
{
    BTIF_QUIET Quiet = { Owner, 0, FALSE };
    if (!Token || !Owner->Mapping[0]) {
        return 0;
    }
    if (!Owner->Removed && Owner->Conn.Access) {
        (void)Owner->Conn.Access(Owner->Conn.Header.Context, Token, BtifQuietFifo, &Quiet);
        if (Quiet.Ran) {
            return Quiet.Live;
        }
    }
    (void)BtifQuietFifo(&Quiet);
    return Quiet.Live;
}

typedef struct {
    BTIF_OWNER *Owner;
    BOOLEAN Ran;
    NTSTATUS Status;
} BTIF_HALT;

static NTSTATUS NTAPI BtifHaltFifo(PVOID Context)
{
    BTIF_HALT *Halt = Context;
    Halt->Ran = TRUE;
    Halt->Status = ExactStatus(MtkBtifDmaHalt(&Halt->Owner->Dma));
    return Halt->Status;
}

// The caller holds Lock and the lease Token, as for BtifQuietLocked. Stop both
// channels and BTIF's DMA requests before the VFF memory can be released, even
// when the clean stop was refused. A halt that ran is not repeated.
static NTSTATUS BtifHaltDmaLocked(BTIF_OWNER *Owner, ULONGLONG Token)
{
    BTIF_HALT Halt = { Owner, FALSE, STATUS_SUCCESS };
    if (!Owner->Dma.Live) {
        return STATUS_SUCCESS;
    }
    if (!Token || !Owner->Mapping[0] || !Owner->Mapping[1] || !Owner->Mapping[2]) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!Owner->Removed && Owner->Conn.Access) {
        (void)Owner->Conn.Access(Owner->Conn.Header.Context, Token, BtifHaltFifo, &Halt);
        if (Halt.Ran) {
            return Halt.Status;
        }
    }
    return BtifHaltFifo(&Halt);
}

static ULONGLONG BtifNowMs(void)
{
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter) / 10000;
}

// The caller holds Lock. A failed attempt can leave the CONN clock journal
// active, but never leaves a client token available to the ISR.
static VOID NTAPI BtifWakeSharedRadio(PVOID Context)
{
    (void)WdfTimerStart((WDFTIMER)Context, WDF_REL_TIMEOUT_IN_MS(1));
}

static VOID BtifUnbindSharedRadio(BTIF_OWNER *Owner)
{
    if (Owner->SharedRadio.Context) {
        (void)Owner->BindRadio(Owner->Conn.Header.Context, Owner->Token, NULL, NULL, NULL);
        RtlZeroMemory(&Owner->SharedRadio, sizeof(Owner->SharedRadio));
    }
}

static NTSTATUS BtifEndLease(BTIF_OWNER *Owner, BOOLEAN TryStop)
{
    if (!Owner->Token) {
        return STATUS_SUCCESS;
    }
    ULONGLONG Token = Owner->Token;
    BtifUnbindSharedRadio(Owner);
    if (Owner->SharedTicket || Owner->SharedUncertain) TryStop = FALSE;
    Owner->SharedTicket = 0;
    Owner->SharedUncertain = Owner->LastTxWasShared = FALSE;
    Owner->Token = 0;
    MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
    NTSTATUS Status = STATUS_DEVICE_REMOVED;
    if (!Owner->Removed) {
        Status = STATUS_IO_DEVICE_ERROR;
        const MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
        if (TryStop && !Owner->Faulted && !Owner->Mode.Decoder.State &&
            !Link->HeaderUsed && !Link->OfferedLength && !Link->Resync &&
            !Link->AckPending && !Link->TxLength) {
            Status = ExactStatus(Conn->Access(Conn->Header.Context, Token, BtifStopFifo, Owner));
        }
    }
    if (Status != STATUS_SUCCESS && (Owner->Fifo.Owned || Owner->Dma.Live)) {
        // Stop failed or was skipped before disabling the controller source.
        // The lease is still held here, so the BTIF clock gate is open.
        (void)BtifQuietLocked(Owner, Token);
        (void)BtifHaltDmaLocked(Owner, Token);
    }
    NTSTATUS Release = ExactStatus(Conn->Release(Conn->Header.Context, Token, Status == STATUS_SUCCESS));
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, Status || Release ? DPFLTR_ERROR_LEVEL : DPFLTR_INFO_LEVEL,
               "MtkBtif: WCN0 lease end try-stop %u stop-status 0x%08lx release-status 0x%08lx\n",
               (unsigned)TryStop, (ULONG)Status, (ULONG)Release);
    if (Status == STATUS_SUCCESS) {
        Status = Release;
    }
    if (Status != STATUS_SUCCESS) {
        Owner->Faulted = TRUE;
    }
    return Owner->Removed ? STATUS_SUCCESS : Status;
}

static VOID BtifClearPausedRx(BTIF_OWNER *Owner)
{
    Owner->PendingHciFrameActive = FALSE;
    Owner->PendingHciFrameOffset = 0U;
    Owner->PendingHciFrameLength = 0U;
    Owner->PendingHciRawLength = 0U;
    Owner->RxPaused = FALSE;
    RtlZeroMemory(&Owner->PendingHciFrame, sizeof(Owner->PendingHciFrame));
    RtlZeroMemory(Owner->PendingHciRaw, sizeof(Owner->PendingHciRaw));
}

/* Lock held. A quiet BTIF line cannot wake the driver to retransmit STP.
 * Use the link's original deadlines even when other interrupts keep arriving. */
static VOID BtifArmRetry(BTIF_OWNER *Owner, BOOLEAN SharedRetry)
{
    const MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    if (!Owner->RadioReady || Owner->Faulted) return;
    ULONGLONG Now = BtifNowMs();
    BOOLEAN ThermalRetry = Owner->ThermalActive && !Owner->ThermalSent &&
                           Owner->ThermalStatus == STATUS_PENDING && !Owner->RxPaused;
    ULONGLONG Next = (SharedRetry || ThermalRetry) ? Now + 1U : (ULONGLONG)-1;
    if (Link->TxLength && !Owner->RxPaused) {
        ULONGLONG Retry = Link->LastSendMs + MTK_STP_FULL_ACK_MS;
        ULONGLONG Limit = Link->FirstSendMs + MTK_STP_FULL_ACK_MS * (MTK_STP_FULL_RETRIES + 1U);
        // A full host FIFO can defer a retry beyond its due time.
        if (Retry <= Now) Retry = Now + 10U;
        if (Retry > Limit) Retry = Limit;
        if (Retry < Next) Next = Retry;
    }
    if (Owner->SharedTicket) {
        ULONGLONG Limit = Owner->SharedControl.SinceMs + MTK_WMT_FULL_CONTROL_TIMEOUT_MS;
        if (Limit < Next) Next = Limit;
    }
    if (Next != (ULONGLONG)-1)
        (void)WdfTimerStart(Owner->RetryTimer, WDF_REL_TIMEOUT_IN_MS(Next > Now ? Next - Now : 1U));
}

static NTSTATUS BtifStartMode(WDFDEVICE Device, BTIF_OWNER *Owner, ULONGLONG Token, ULONGLONG Session);
static NTSTATUS BtifStartRadio(BTIF_OWNER *Owner, ULONGLONG Token);
static NTSTATUS BtifConfigureVendor(WDFDEVICE Device, ULONGLONG Token, ULONGLONG Session);

// WMT mode handshake state: stage, failure, reply bytes.
static ULONG BtifModeDetail(const BTIF_OWNER *Owner)
{
    return ((ULONG)Owner->Mode.Stage & 0xffU) << 24 | ((ULONG)Owner->Mode.Failure & 0xffU) << 16 |
           (Owner->Mode.ReplyBytes & 0xffffU);
}

// WMT BT function-on state: firmware status and the control flags.
static ULONG BtifRadioDetail(const BTIF_OWNER *Owner)
{
    const MTK_WMT_FULL_CONTROL *Radio = &Owner->Radio;
    return (Radio->FirmwareStatus & 0xffffU) | (Radio->Pending ? 1UL << 16 : 0) |
           (Radio->Faulted ? 1UL << 17 : 0) | (Radio->Confirmed ? 1UL << 18 : 0) |
           (Owner->RadioReady ? 1UL << 19 : 0);
}

NTSTATUS BtifD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    T70_TRACE_POWER(PreviousState);
    UNREFERENCED_PARAMETER(PreviousState);
    BTIF_OWNER *Owner = BtifContext(Device);
    ULONGLONG Token = 0, Session = 0;
    BOOLEAN Fresh = FALSE;
    ULONG Detail = 0;
    NTSTATUS Cleanup = STATUS_PENDING;
    // Every power-up is a start attempt. It ends in
    // BtifD0EntryPostInterruptsEnabled, or here or in D0Exit if KMDF does not
    // get that far.
    BtifAttemptOpen(Device, MtkBtifStageLease);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    BtifClearPausedRx(Owner);
    Owner->VendorReady = FALSE;
    NTSTATUS Status = STATUS_DEVICE_NOT_READY;
    if (Owner->Removed) {
        Status = STATUS_DEVICE_REMOVED;
    } else if (Owner->Prepared && !Owner->Faulted && !Owner->Token) {
        MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
        Status = ExactStatus(Conn->Acquire(Conn->Header.Context, &Owner->Token));
        if (Status == STATUS_SUCCESS && Owner->Token) {
            Token = Owner->Token;
            BtifMark(Device, MtkBtifStageFifo);
            Status = ExactStatus(Conn->Access(Conn->Header.Context, Owner->Token, BtifStartFifo, Owner));
            if (Status == STATUS_SUCCESS) {
                BtifMark(Device, MtkBtifStageSession);
                Status = ExactStatus(Conn->ClaimSession(Conn->Header.Context, Token, &Session, &Fresh));
            }
            if (Status == STATUS_SUCCESS && (!Session || (!Fresh && Session != Owner->ModeSession))) {
                // A lost client may have left the peer in full mode with live sequence numbers.
                Status = STATUS_DEVICE_NOT_READY;
            }
            if (Status == STATUS_SUCCESS && Fresh) {
                Owner->ModeSession = 0;
                MtkWmtModeInit(&Owner->Mode, &Owner->Fifo, MtkBtifStpWrite,
                               MtkBtifFullStpWrite, BtifNowMs());
            }
            if (Status != STATUS_SUCCESS) {
                // Only attempt the transactional restore if Start took ownership.
                Cleanup = BtifEndLease(Owner, Owner->Fifo.Owned != 0);
            }
        } else if (Status == STATUS_SUCCESS) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    WdfWaitLockRelease(Owner->Lock);
    if (Status == STATUS_SUCCESS && Fresh) {
        BtifMark(Device, MtkBtifStageMode);
        Status = BtifStartMode(Device, Owner, Token, Session);
        if (Status == STATUS_SUCCESS) {
            WdfWaitLockAcquire(Owner->Lock, NULL);
            ULONG ChipId = Owner->Mode.ChipId;
            ULONG HardwareVersion = Owner->Mode.HardwareVersion;
            ULONG FirmwareVersion = Owner->Mode.FirmwareVersion;
            MTK_WMT_STATUS ChipSetup = Owner->Mode.ChipSetupStatus;
            WdfWaitLockRelease(Owner->Lock);
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, ChipSetup == MtkWmtOk ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                       "MtkBtif: WMT chip 0x%08lx hardware 0x%08lx firmware 0x%08lx setup %u\n",
                       ChipId, HardwareVersion, FirmwareVersion, (unsigned)ChipSetup);
        }
        if (Status != STATUS_SUCCESS) {
            WdfWaitLockAcquire(Owner->Lock, NULL);
            Detail = BtifModeDetail(Owner);
            WdfWaitLockRelease(Owner->Lock);
        }
    }
    if (Status == STATUS_SUCCESS) {
        BtifMark(Device, MtkBtifStageHci);
        // A clean D0 exit closes the HCI epoch while preserving STP sequence
        // state for the same MCU session. Rebind on both cold start and resume.
        WdfWaitLockAcquire(Owner->Lock, NULL);
        Owner->Hci.NowMs = BtifNowMs();
        Status = MtkBtHciOpen(&Owner->Hci, &Owner->Mode.Link, &Owner->Fifo,
                              &Owner->HciEpoch);
        WdfWaitLockRelease(Owner->Lock);
    }
    if (Status == STATUS_SUCCESS) {
        BtifMark(Device, MtkBtifStageRadio);
        Status = BtifStartRadio(Owner, Token);
        WdfWaitLockAcquire(Owner->Lock, NULL);
        Detail = BtifRadioDetail(Owner);
        WdfWaitLockRelease(Owner->Lock);
    }
    if (Status == STATUS_SUCCESS) {
        WdfWaitLockAcquire(Owner->Lock, NULL);
        BOOLEAN Configure = Owner->GetAdie && Owner->VendorSession != Session;
        WdfWaitLockRelease(Owner->Lock);
        if (Configure) {
            BtifMark(Device, MtkBtifStageVendor);
            RtlZeroMemory(&Owner->Vendor, sizeof(Owner->Vendor));
            Owner->VendorAddressSource = MtkBtAddressNone;
            if (Owner->VendorAttempts != MAXULONG) ++Owner->VendorAttempts;
            Status = BtifConfigureVendor(Device, Token, Session);
            Detail = ((ULONG)Owner->Vendor.Opcode << 16) | Owner->Vendor.HciStatus;
            HANDLE Key;
            if (NT_SUCCESS(BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
                MTK_BT_VENDOR_DIAG Diag;
                UNICODE_STRING Name;
                MtkBtVendorDiag(&Owner->Vendor, Status, Owner->VendorAddressSource, Owner->VendorAttempts, &Diag);
                RtlInitUnicodeString(&Name, L"MtkBtifVendorDiag");
                (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, &Diag, sizeof(Diag));
                ZwClose(Key);
            }
        }
    }
    if (Status == STATUS_SUCCESS) {
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Owner->Removed || Owner->Token != Token) Status = STATUS_DEVICE_REMOVED;
        else Owner->VendorReady = TRUE;
        WdfWaitLockRelease(Owner->Lock);
    }
    if (Status != STATUS_SUCCESS && Token) {
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Owner->Token == Token) {
            if (Owner->HciEpoch) {
                (void)MtkBtHciClose(&Owner->Hci, Owner->HciEpoch);
                Owner->HciEpoch = 0;
            }
            Owner->RadioReady = FALSE;
            Owner->ModeSession = 0;
            Owner->Faulted = TRUE;
            Cleanup = BtifEndLease(Owner, FALSE);
        }
        WdfWaitLockRelease(Owner->Lock);
    }
    if (Status == STATUS_SUCCESS) {
        // Detail of the completed start: 1 when this start negotiated WMT
        // mode for a new MCU session.
        Owner->StartDetail = Fresh ? 1U : 0U;
        BtifMark(Device, MtkBtifStageConnect);
    } else {
        HANDLE Key;
        if (NT_SUCCESS(BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
            UNICODE_STRING Name;
            RtlInitUnicodeString(&Name, L"MtkBtifStartCleanupStatus");
            (void)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Cleanup, sizeof(Cleanup));
            ZwClose(Key);
        }
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkBtif: D0 start status 0x%08lx cleanup 0x%08lx\n", (ULONG)Status, (ULONG)Cleanup);
        BtifAttemptClose(Device, Status, Detail, FALSE);
    }
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS BtifD0EntryPostInterruptsEnabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    T70_TRACE_POWER(PreviousState);
    UNREFERENCED_PARAMETER(PreviousState);
    BTIF_OWNER *Owner = BtifContext(Device);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Owner->BindRadio && Owner->Token && Owner->VendorReady && !Owner->Removed) {
        MTK_CONN_BTIF_RADIO Shared = {0};
        NTSTATUS Status = Owner->BindRadio(Owner->Conn.Header.Context, Owner->Token,
                                           BtifWakeSharedRadio, Owner->RetryTimer, &Shared);
        if (Status == STATUS_SUCCESS) {
            if (Shared.Context && Shared.Next && Shared.Posted && Shared.Reply && Shared.Receive && Shared.Stop)
                Owner->SharedRadio = Shared;
            else
                (void)Owner->BindRadio(Owner->Conn.Header.Context, Owner->Token, NULL, NULL, NULL);
        }
    }
    WdfWaitLockRelease(Owner->Lock);
    // KMDF connected the passive BTIF and APDMA interrupts: the start is done.
    BtifAttemptClose(Device, STATUS_SUCCESS, Owner->StartDetail, TRUE);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS BtifD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    T70_TRACE_POWER(TargetState);
    BTIF_OWNER *Owner = BtifContext(Device);
    // D0Entry succeeded but KMDF could not connect the interrupts, so
    // BtifD0EntryPostInterruptsEnabled never ran.
    BtifAttemptClose(Device, STATUS_REQUEST_ABORTED, (ULONG)TargetState, FALSE);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Owner->HciEpoch != 0) {
        (void)MtkBtHciClose(&Owner->Hci, Owner->HciEpoch);
        Owner->HciEpoch = 0;
    }
    Owner->RadioReady = Owner->VendorReady = FALSE;
    BtifClearPausedRx(Owner);
    NTSTATUS Status = BtifEndLease(Owner, TRUE);
    WdfWaitLockRelease(Owner->Lock);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, Status ? DPFLTR_ERROR_LEVEL : DPFLTR_INFO_LEVEL,
               "MtkBtif: D0 exit target %lu status 0x%08lx\n", (ULONG)TargetState, (ULONG)Status);
    // The closed epoch prevents rearming. Wait outside the lock used by the timer.
    (void)WdfTimerStop(Owner->RetryTimer, TRUE);
    BtifFailQueuedRequests(Owner, STATUS_DEVICE_NOT_CONNECTED);
    return (NTSTATUS)T70_TRACE_RESULT(Status);
}

VOID BtifSurpriseRemoval(WDFDEVICE Device)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Removed = TRUE;
    (void)BtifQuietLocked(Owner, Owner->Token);
    if (Owner->HciEpoch != 0) {
        (void)MtkBtHciClose(&Owner->Hci, Owner->HciEpoch);
        Owner->HciEpoch = 0;
    }
    WdfWaitLockRelease(Owner->Lock);
    BtifFailQueuedRequests(Owner, STATUS_DEVICE_NOT_CONNECTED);
}

NTSTATUS BtifRelease(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Translated);
    BTIF_OWNER *Owner = BtifContext(Device);
    BtifAttemptClose(Device, STATUS_REQUEST_ABORTED, 0, FALSE);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Prepared = FALSE;
    Owner->Removed = TRUE;
    BtifEndLease(Owner, FALSE);
    WDFIOTARGET Target = Owner->Target;
    PDEVICE_OBJECT Provider = Owner->Provider;
    INTERFACE Header = Owner->Conn.Header;
    Owner->Target = NULL;
    Owner->Provider = NULL;
    Owner->ModeSession = Owner->VendorSession = 0;
    Owner->VendorReady = FALSE;
    Owner->GetAdie = NULL;
    Owner->BindRadio = NULL;
    if (Owner->HciEpoch != 0) {
        (void)MtkBtHciClose(&Owner->Hci, Owner->HciEpoch);
        Owner->HciEpoch = 0;
    }
    RtlZeroMemory(&Owner->Conn, sizeof(Owner->Conn));
    // Interrupt objects created in PrepareHardware are deleted by KMDF.
    RtlZeroMemory(Owner->Interrupts, sizeof(Owner->Interrupts));
    // VFF memory is released only after both channels stopped; a channel that
    // could not be stopped keeps it (BTIF no longer feeds it) until removal.
    WDFDMAENABLER Enabler = Owner->Dma.Live ? NULL : Owner->DmaEnabler;
    if (Enabler) {
        (void)MtkBtifDmaDetach(&Owner->Dma);
        Owner->DmaEnabler = NULL;
    }
    BtifDropMappings(Owner);
    Owner->Removed = FALSE;
    WdfWaitLockRelease(Owner->Lock);

    if (Enabler) {
        WdfObjectDelete(Enabler);
    }

    if (Provider) {
        IoInvalidateDeviceRelations(WdfDeviceWdmGetPhysicalDevice(Device), PowerRelations);
        ObDereferenceObject(Provider);
    }
    if (Header.InterfaceDereference) {
        Header.InterfaceDereference(Header.Context);
    }
    if (Target) {
        WdfObjectDelete(Target);
    }
    BtifFailQueuedRequests(Owner, STATUS_DEVICE_NOT_CONNECTED);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

typedef struct {
    BTIF_OWNER *Owner;
    BOOLEAN Negotiating;
    ULONG Line;            // MTK_BTIF_LINE_*, acknowledged on the First pass
    BOOLEAN First, Claimed;
    UCHAR Bytes[MTK_BTIF_RX_BUDGET];
    MTK_BTIF_SERVICE Service;
    ULONG HciWritten;
    BOOLEAN EventsAvailable, AclAvailable, SharedRetry;
} BTIF_INTERRUPT_IO;

/* Serialized by the same two locks as WMT and Bluetooth HCI. An
 * unresolved WMT response cannot be matched to a later control operation. */
static VOID BtifExpireSharedRadio(BTIF_OWNER *Owner, ULONGLONG Now)
{
    if (Owner->SharedTicket && MtkWmtFullControlExpire(&Owner->SharedControl, Now) != MtkWmtPending) {
        Owner->SharedRadio.Stop(Owner->SharedRadio.Context);
        Owner->SharedTicket = 0;
        Owner->SharedUncertain = TRUE;
    }
}

/* Stock wmt_drv.ko WMT_THERM_CMD and WMT_THERM_{CTRL,READ}_EVT.
 * Serialize the three commands with the normal WMT function controls.
 * The STP owner remains responsible for ACKs, retries and DMA. */
static BOOLEAN BtifThermalLive(const BTIF_OWNER *Owner)
{
    return Owner->Prepared && !Owner->Faulted && !Owner->Removed &&
           Owner->Token && Owner->Token == Owner->ThermalToken &&
           Owner->ModeSession && Owner->ModeSession == Owner->ThermalSession &&
           Owner->HciEpoch && Owner->RadioReady && Owner->VendorReady &&
           Owner->SharedRadio.Context && !Owner->SharedTicket && !Owner->SharedUncertain;
}

static VOID BtifThermalEvent(BTIF_OWNER *Owner, const MTK_STP_FRAME *Frame)
{
    if (!Owner->ThermalActive || !Owner->ThermalSent || !BtifThermalLive(Owner) ||
        Owner->ThermalStatus != STATUS_PENDING) return;
    unsigned Length = Owner->ThermalCommand == 2 ? 6U : 5U;
    if (Frame->Length != Length || Frame->Data[0] != 2 ||
        Frame->Data[2] != Length - 4 || Frame->Data[3] != 0 || Frame->Data[4] != 0) {
        Owner->ThermalStatus = STATUS_DEVICE_DATA_ERROR;
        return;
    }
    if (Length == 6) Owner->ThermalRaw = Frame->Data[5];
    Owner->ThermalStatus = STATUS_SUCCESS;
}

static VOID BtifThermalTx(BTIF_OWNER *Owner)
{
    if (!BtifThermalLive(Owner) || Owner->ThermalSent ||
        Owner->ThermalStatus != STATUS_PENDING || Owner->Mode.Link.TxLength) return;
    UCHAR Command[] = {1, 0x11, 1, 0, Owner->ThermalCommand};
    MTK_STP_STATUS Sent = MtkStpFullTransmit(&Owner->Mode.Link, MTK_STP_WMT_CHANNEL,
                                            Command, sizeof(Command), Owner->Hci.NowMs);
    if (Sent == MtkStpOk) Owner->ThermalSent = TRUE;
    else if (Sent != MtkStpFull) Owner->ThermalStatus = STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS BtifSharedTx(BTIF_OWNER *Owner, BOOLEAN *Repeat)
{
    MTK_CONN_BTIF_RADIO *Shared = &Owner->SharedRadio;
    MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    MTK_RADIO_TX_VIEW View;
    BOOLEAN Thermal = Owner->ThermalActive && BtifThermalLive(Owner);
    if (Thermal) BtifThermalTx(Owner);
    if (!Shared->Context || Link->TxLength || Owner->SharedUncertain ||
        !Shared->Next(Shared->Context, &View)) return STATUS_SUCCESS;

    // A pending temperature reply serializes WMT controls only. Normal
    // FM/GPS data can still occupy an available STP transmission slot.
    if (Thermal && View.Operation != MtkRadioData) return STATUS_SUCCESS;
    const ULONGLONG Now = Owner->Hci.NowMs;
    if (View.Operation == MtkRadioData) {
        MTK_STP_STATUS Sent = MtkStpFullTransmit(Link, View.Function, View.Data, (unsigned)View.Bytes, Now);
        if (Sent == MtkStpFull) {
            *Repeat = TRUE;
            return STATUS_SUCCESS;
        }
        if (Sent != MtkStpOk) return STATUS_IO_DEVICE_ERROR;
    } else {
        if (View.Function == MTK_CONN_RADIO_GPS_L5 && View.Operation == MtkRadioFunctionOn) {
            MTK_STP_STATUS Mode = MtkStpFullEnableGpsL5(Link);
            if (Mode == MtkStpFull) {
                *Repeat = TRUE;
                return STATUS_SUCCESS;
            }
            if (Mode != MtkStpOk) return STATUS_IO_DEVICE_ERROR;
        }
        if (Owner->SharedTicket || MtkWmtFullControlInit(&Owner->SharedControl, Link) != MtkWmtOk)
            return STATUS_IO_DEVICE_ERROR;
        MTK_WMT_STATUS Sent = MtkWmtFullControlBegin(&Owner->SharedControl, View.Function,
                                                    View.Operation == MtkRadioFunctionOn, Now);
        if (Sent == MtkWmtBusy) {
            *Repeat = TRUE;
            return STATUS_SUCCESS;
        }
        if (Sent != MtkWmtPending) return STATUS_IO_DEVICE_ERROR;
        Owner->SharedTicket = View.Ticket;
    }
    Owner->LastTxWasShared = TRUE;
    return Shared->Posted(Shared->Context, View.Ticket) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS BtifPumpTx(BTIF_OWNER *Owner, BOOLEAN *Repeat)
{
    if (Owner->Mode.Link.TxLength) return STATUS_SUCCESS;
    if (!Owner->Hci.QueuedTxBytes || !Owner->LastTxWasShared) {
        NTSTATUS Status = BtifSharedTx(Owner, Repeat);
        if (Status != STATUS_SUCCESS || Owner->Mode.Link.TxLength) return Status;
    }
    if (!Owner->Hci.QueuedTxBytes) return STATUS_SUCCESS;
    NTSTATUS Status = MtkBtHciPostQueued(&Owner->Hci, Owner->HciEpoch);
    if (Status == STATUS_DEVICE_BUSY) {
        *Repeat = TRUE;
        return STATUS_SUCCESS;
    }
    if (Status == STATUS_SUCCESS) Owner->LastTxWasShared = FALSE;
    return Status;
}

static VOID BtifSharedEvent(BTIF_OWNER *Owner, const MTK_STP_FRAME *Frame)
{
    MTK_WMT_STATUS Result = MtkWmtFullControlEvent(&Owner->SharedControl, Frame);
    if (Result == MtkWmtUnrelated) return;
    if (Result == MtkWmtOk || Result == MtkWmtRejected) {
        if (!Owner->SharedRadio.Reply(Owner->SharedRadio.Context, Owner->SharedTicket, Result == MtkWmtOk))
            Owner->SharedUncertain = TRUE;
    } else {
        Owner->SharedRadio.Stop(Owner->SharedRadio.Context);
        Owner->SharedUncertain = TRUE;
    }
    Owner->SharedTicket = 0;
}

static NTSTATUS BtifProcessFullBytes(BTIF_OWNER *Owner, const UCHAR *Bytes,
                                     ULONG Length, BTIF_INTERRUPT_IO *Io)
{
    MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    for (ULONG Position = 0; Position < Length;) {
        unsigned RawConsumed = 0;
        ULONG HciConsumed = 0;
        MTK_STP_FRAME Frame;
        MTK_STP_STATUS Rx = MtkStpFullReceive(Link, Bytes + Position,
                                             Length - Position, &RawConsumed, &Frame);
        if (Rx != MtkStpNeedMore && Rx != MtkStpFrameReady) return STATUS_DATA_ERROR;
        if (Rx == MtkStpFrameReady) {
            if (Owner->HciEpoch != 0 && Frame.Channel == MTK_BT_STP_CHANNEL) {
                NTSTATUS HciStatus = MtkBtHciReceive(&Owner->Hci, Owner->HciEpoch,
                                                     &Frame, &HciConsumed);
                if (HciStatus != STATUS_SUCCESS &&
                    !(HciStatus == STATUS_DEVICE_BUSY && HciConsumed == Frame.Length)) {
                    if (HciStatus != STATUS_DEVICE_BUSY) return HciStatus;
                    Owner->PendingHciFrame = Frame;
                    Owner->PendingHciFrameOffset = HciConsumed;
                    Owner->PendingHciFrameLength = Frame.Length;
                    Owner->PendingHciFrameActive = TRUE;
                    ULONG TailBytes = Length - Position - RawConsumed;
                    if (TailBytes > sizeof(Owner->PendingHciRaw)) return STATUS_BUFFER_OVERFLOW;
                    if (TailBytes) RtlCopyMemory(Owner->PendingHciRaw,
                                                 Bytes + Position + RawConsumed, TailBytes);
                    Owner->PendingHciRawLength = TailBytes;
                    Owner->RxPaused = TRUE;
                    if (Io) {
                        Io->EventsAvailable = Owner->Hci.Events.Count != 0;
                        Io->AclAvailable = Owner->Hci.Acl.Count != 0;
                    }
                    return BtifMaskFifoInterrupts(Owner);
                }
                if (Io) {
                    Io->EventsAvailable = Owner->Hci.Events.Count != 0;
                    Io->AclAvailable = Owner->Hci.Acl.Count != 0;
                }
            } else if (Frame.Channel == MTK_STP_WMT_CHANNEL && Frame.Length >= 2 &&
                       Frame.Data[1] == 0x11) {
                BtifThermalEvent(Owner, &Frame);
            } else if (Frame.Channel == MTK_STP_WMT_CHANNEL && Owner->SharedRadio.Context &&
                       (Owner->SharedTicket || (Owner->SharedUncertain && Frame.Length >= 2 && Frame.Data[1] == 6))) {
                if (Owner->SharedTicket) BtifSharedEvent(Owner, &Frame);
            } else if (Frame.Channel == MTK_STP_WMT_CHANNEL && Owner->Radio.Link) {
                MTK_WMT_STATUS Wmt = MtkWmtFullControlEvent(&Owner->Radio, &Frame);
                if (Wmt == MtkWmtOk) {
                    if (Owner->Radio.Function != MTK_WMT_FUNCTION_BT || !Owner->Radio.Enable)
                        return STATUS_DEVICE_DATA_ERROR;
                    Owner->RadioReady = TRUE;
                } else if (Wmt != MtkWmtUnrelated) {
                    return Wmt == MtkWmtRejected ? STATUS_DEVICE_NOT_READY :
                           Wmt == MtkWmtMalformed ? STATUS_DATA_ERROR : STATUS_IO_DEVICE_ERROR;
                }
            } else if (Owner->SharedRadio.Context) {
                Owner->SharedRadio.Receive(Owner->SharedRadio.Context, Frame.Channel, Frame.Data, Frame.Length);
            }
            MTK_STP_STATUS Accepted = MtkStpFullAccept(Link);
            if (Accepted != MtkStpOk) return STATUS_DATA_ERROR;
        }
        if (!RawConsumed) return STATUS_DATA_ERROR;
        Position += RawConsumed;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI BtifResumePendingRx(PVOID Context)
{
    BTIF_OWNER *Owner = Context;
    if (!Owner->RxPaused) return STATUS_SUCCESS;
    if (Owner->PendingHciFrameActive) {
        MTK_STP_FRAME Remaining = Owner->PendingHciFrame;
        if (Owner->PendingHciFrameOffset > Owner->PendingHciFrameLength)
            return STATUS_DATA_ERROR;
        Remaining.Data += Owner->PendingHciFrameOffset;
        Remaining.Length = Owner->PendingHciFrameLength - Owner->PendingHciFrameOffset;
        ULONG Consumed = 0;
        NTSTATUS Status = MtkBtHciReceive(&Owner->Hci, Owner->HciEpoch,
                                          &Remaining, &Consumed);
        Owner->PendingHciFrameOffset += Consumed;
        if (Status == STATUS_DEVICE_BUSY &&
            Owner->PendingHciFrameOffset < Owner->PendingHciFrameLength)
            return STATUS_SUCCESS;
        if (Status != STATUS_SUCCESS &&
            !(Status == STATUS_DEVICE_BUSY &&
              Owner->PendingHciFrameOffset == Owner->PendingHciFrameLength))
            return Status;
        if (Owner->PendingHciFrameOffset != Owner->PendingHciFrameLength)
            return STATUS_DATA_ERROR;
        if (MtkStpFullAccept(&Owner->Mode.Link) != MtkStpOk) return STATUS_DATA_ERROR;
        Owner->PendingHciFrameActive = FALSE;
        Owner->PendingHciFrameOffset = Owner->PendingHciFrameLength = 0;
    }
    if (Owner->PendingHciRawLength) {
        UCHAR Pending[MTK_BTIF_RX_BUDGET];
        ULONG Length = Owner->PendingHciRawLength;
        RtlCopyMemory(Pending, Owner->PendingHciRaw, Length);
        Owner->PendingHciRawLength = 0;
        BTIF_INTERRUPT_IO Io = { .Owner = Owner };
        NTSTATUS Status = BtifProcessFullBytes(Owner, Pending, Length, &Io);
        if (!NT_SUCCESS(Status)) return Status;
    }
    if (Owner->PendingHciFrameActive) return STATUS_SUCCESS;
    Owner->Hci.NowMs = BtifNowMs();
    MTK_STP_STATUS Tx = MtkStpFullService(&Owner->Mode.Link, Owner->Hci.NowMs);
    if (Tx != MtkStpOk && Tx != MtkStpFull) return STATUS_IO_DEVICE_ERROR;
    Owner->RxPaused = FALSE;
    return BtifRestoreFifoInterrupts(Owner);
}

static NTSTATUS BtifResumeRx(BTIF_OWNER *Owner)
{
    NTSTATUS Status = STATUS_SUCCESS;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Owner->RxPaused && Owner->HciEpoch != 0 && Owner->Token != 0)
        Status = ExactStatus(Owner->Conn.Access(Owner->Conn.Header.Context,
                                                Owner->Token,
                                                BtifResumePendingRx, Owner));
    if (!NT_SUCCESS(Status)) {
        // A partial restore can leave RX enabled; never leave it live once
        // the ISR treats the owner as faulted. The caller fails the device.
        Owner->Faulted = TRUE;
        (void)BtifQuietLocked(Owner, Owner->Token);
    }
    WdfWaitLockRelease(Owner->Lock);
    return Status;
}

// Move the core's queued STP bytes into the TX VFF and account HCI progress.
// Every move is accounted, so a BTHX write completes exactly when its whole
// frame has left the BTIF TX queue, as it did when PIO drained it.
static NTSTATUS BtifSendDma(BTIF_OWNER *Owner, BTIF_INTERRUPT_IO *Io)
{
    ULONG Moved = 0, Written = 0;
    NTSTATUS Status = ExactStatus(MtkBtifDmaSend(&Owner->Dma, &Owner->Fifo, &Moved));
    if (Status != STATUS_SUCCESS) return Status;
    Io->Service.Transmitted += Moved;
    if (Io->Negotiating || !Owner->HciEpoch) return STATUS_SUCCESS;
    Status = MtkBtBthxAccount(&Owner->Hci, Owner->HciEpoch, Moved, &Written);
    if (Status != STATUS_SUCCESS) return Status;
    Io->HciWritten += Written;
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI BtifServiceFifo(PVOID Context)
{
    BTIF_INTERRUPT_IO *Io = Context;
    BTIF_OWNER *Owner = Io->Owner;
    MTK_BTIF_DMA_SERVICE Dma;
    RtlZeroMemory(&Io->Service, sizeof(Io->Service));
    if (!Io->Negotiating && Owner->RxPaused) {
        // Backpressure masked every source; the resume path runs the next pass.
        // The flags stay set for it, so nothing is acknowledged here. A source
        // found enabled behind the mask would keep its level line raised:
        // fail, so the caller masks and claims it.
        BOOLEAN Live;
        NTSTATUS Status = ExactStatus(MtkBtifDmaAsserted(&Owner->Dma, Io->Line, &Live));
        if (Status != STATUS_SUCCESS) return Status;
        if (Live) return STATUS_INVALID_DEVICE_STATE;
        BtifExpireSharedRadio(Owner, BtifNowMs());
        return STATUS_SUCCESS;
    }

    NTSTATUS Status = ExactStatus(MtkBtifDmaService(&Owner->Dma, Io->Line, Io->First,
                                                    Io->Bytes, sizeof(Io->Bytes), &Dma));
    Io->Claimed = Dma.Claimed;
    if (Status != STATUS_SUCCESS) return Status;
    Io->Service.Received = Dma.Received;
    Io->Service.More = Dma.More;
    Io->Service.Handled = Dma.Claimed || Dma.Received;

    if (Io->Negotiating) {
        ULONGLONG Now = BtifNowMs();
        MTK_WMT_STATUS Wmt = MtkWmtModeReceive(&Owner->Mode, Io->Bytes, Io->Service.Received, Now);
        if (Wmt == MtkWmtPending) Wmt = MtkWmtModeService(&Owner->Mode, Now);
        Status = BtifSendDma(Owner, Io);
        if (Status != STATUS_SUCCESS) return Status;
        switch (Wmt) {
        case MtkWmtOk:
            if (!Owner->Fifo.Count) return STATUS_SUCCESS;
            return Now - Owner->Mode.SinceMs >= MTK_WMT_MODE_TIMEOUT_MS ?
                STATUS_IO_TIMEOUT : STATUS_PENDING;
        case MtkWmtPending:
            return STATUS_PENDING;
        case MtkWmtRejected:
        case MtkWmtMalformed:
            return STATUS_DATA_ERROR;
        default:
            return Now - Owner->Mode.SinceMs >= MTK_WMT_MODE_TIMEOUT_MS ?
                STATUS_IO_TIMEOUT : STATUS_IO_DEVICE_ERROR;
        }
    }

    Status = BtifProcessFullBytes(Owner, Io->Bytes, Io->Service.Received, Io);
    if (!NT_SUCCESS(Status)) return Status;
    Owner->Hci.NowMs = BtifNowMs();
    MTK_STP_STATUS Tx = MtkStpFullService(&Owner->Mode.Link, Owner->Hci.NowMs);
    if (Tx != MtkStpOk && Tx != MtkStpFull) return STATUS_IO_DEVICE_ERROR;
    BtifExpireSharedRadio(Owner, Owner->Hci.NowMs);
    // A send re-enables the TX IER, which must stay masked while paused.
    if (Owner->RxPaused) return STATUS_SUCCESS;
    Status = BtifPumpTx(Owner, &Io->SharedRetry);
    if (Status != STATUS_SUCCESS) return Status;
    Status = BtifSendDma(Owner, Io);
    if (Status == STATUS_SUCCESS && Io->First && Io->Line == MTK_BTIF_LINE_RX_DMA) {
        Status = ExactStatus(MtkBtifDmaRearmRx(&Owner->Dma));
    }
    return Status;
}

/* Store the Windows controller address once per ACPI instance so bonds survive
 * a reboot. Vendor defaults use the same placeholder on every board. */
static NTSTATUS BtifLoadAddress(WDFDEVICE Device, UCHAR Address[MTK_BT_ADDRESS_BYTES], UCHAR *Source)
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + MTK_BT_ADDRESS_BYTES];
    } Value;
    HANDLE Key;
    NTSTATUS Status = BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device),
                                    KEY_QUERY_VALUE | KEY_SET_VALUE, &Key);
    if (Status != STATUS_SUCCESS) return ExactStatus(Status);
    UNICODE_STRING Name;
    ULONG Returned = 0;
    RtlInitUnicodeString(&Name, L"BdAddr");
    Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Value, sizeof(Value), &Returned);
    if (Status == STATUS_SUCCESS && Returned >= FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + MTK_BT_ADDRESS_BYTES &&
        Value.Info.Type == REG_BINARY &&
        Value.Info.DataLength == MTK_BT_ADDRESS_BYTES && MtkBtAddressValid(Value.Info.Data)) {
        RtlCopyMemory(Address, Value.Info.Data, MTK_BT_ADDRESS_BYTES);
        *Source = MtkBtAddressStored;
    } else if (Status == STATUS_SUCCESS || Status == STATUS_OBJECT_NAME_NOT_FOUND ||
               Status == STATUS_BUFFER_OVERFLOW || Status == STATUS_BUFFER_TOO_SMALL) {
        UCHAR Random[MTK_BT_ADDRESS_BYTES];
        UCHAR NewSource = Status == STATUS_OBJECT_NAME_NOT_FOUND ? MtkBtAddressGenerated : MtkBtAddressReplaced;
        Status = STATUS_IO_DEVICE_ERROR;
        for (ULONG Attempt = 0; Attempt < 4; ++Attempt) {
            Status = BCryptGenRandom(NULL, Random, sizeof(Random), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            if (Status != STATUS_SUCCESS) break;
            if (!MtkBtAddressFromRandom(Random, Address)) {
                Status = STATUS_IO_DEVICE_ERROR;
                continue;
            }
            Status = ZwSetValueKey(Key, &Name, 0, REG_BINARY, Address, MTK_BT_ADDRESS_BYTES);
            if (Status == STATUS_SUCCESS) Status = ZwFlushKey(Key);
            *Source = Status == STATUS_SUCCESS ? NewSource : MtkBtAddressUnsaved;
            break;
        }
    }
    ZwClose(Key);
    return ExactStatus(Status);
}

/* Called with both transport leases held. No BTHX write is admitted until
 * the vendor script completes. The existing H4 parser handles split events. */
static NTSTATUS NTAPI BtifVendorPass(PVOID Context)
{
    BTIF_OWNER *Owner = Context;
    MTK_BT_VENDOR_INIT *Vendor = &Owner->Vendor;
    ULONGLONG Now = BtifNowMs();
    if (MtkBtVendorPoll(Vendor, Now) == MtkBtVendorTimeout) return STATUS_IO_TIMEOUT;
    if (Vendor->State == MtkBtVendorSend && !Owner->Hci.TxRemaining && !Owner->Mode.Link.TxLength) {
        UCHAR Raw[FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + MTK_BT_VENDOR_COMMAND_MAX];
        PBTHX_HCI_READ_WRITE_CONTEXT Packet = (PBTHX_HCI_READ_WRITE_CONTEXT)Raw;
        ULONG Bytes, Written;
        NTSTATUS Status = MtkBtVendorCommand(Vendor, Packet->Data, MTK_BT_VENDOR_COMMAND_MAX, &Bytes);
        if (Status != STATUS_SUCCESS) return Status;
        Packet->Type = HciPacketCommand;
        Packet->DataLen = Bytes;
        Owner->Hci.NowMs = Now;
        Status = MtkBtHciWrite(&Owner->Hci, Owner->HciEpoch, Packet, sizeof(Raw), &Written);
        if (Status == STATUS_SUCCESS) {
            if (Written != Bytes || MtkBtVendorSent(Vendor) != MtkBtVendorWait) return STATUS_DATA_ERROR;
        } else if (Status != STATUS_DEVICE_BUSY) {
            return Status;
        }
    }
    BTIF_INTERRUPT_IO Io = { .Owner = Owner };
    NTSTATUS Status = BtifServiceFifo(&Io);
    if (Status != STATUS_SUCCESS) return Status;

    while (Owner->Hci.Events.Count) {
        UCHAR Raw[FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 257U];
        PBTHX_HCI_READ_WRITE_CONTEXT Event = (PBTHX_HCI_READ_WRITE_CONTEXT)Raw;
        SIZE_T Returned;
        Status = MtkBtHciRead(&Owner->Hci, Owner->HciEpoch, HciPacketEvent, Event, sizeof(Raw), &Returned);
        if (Status != STATUS_SUCCESS) return Status;
        MTK_BT_VENDOR_STATUS Result = MtkBtVendorEvent(Vendor, Event->Data, Event->DataLen, BtifNowMs());
        if (Result == MtkBtVendorRejected || Result == MtkBtVendorMalformed) return STATUS_DEVICE_DATA_ERROR;
    }
    if (Vendor->State == MtkBtVendorDone && !Owner->Hci.TxRemaining &&
        !Owner->Mode.Link.TxLength && !Owner->Mode.Link.AckPending && !Owner->Fifo.Count)
        return STATUS_SUCCESS;
    return STATUS_PENDING;
}

static NTSTATUS BtifConfigureVendor(WDFDEVICE Device, ULONGLONG Token, ULONGLONG Session)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    MTK_BT_VENDOR_CONFIG Config = {0};
    NTSTATUS Status = BtifLoadAddress(Device, Config.Address, &Owner->VendorAddressSource);
    if (Status != STATUS_SUCCESS) return Status;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Owner->Removed || Owner->Token != Token || !Owner->GetAdie) Status = STATUS_DEVICE_REMOVED;
    else Status = Owner->GetAdie(Owner->Conn.Header.Context, Token, &Config.Adie);
    const ULONGLONG Start = BtifNowMs();
    if (Status == STATUS_SUCCESS &&
        MtkBtVendorBegin(&Owner->Vendor, &Config, Start) != MtkBtVendorSend)
        Status = STATUS_INVALID_PARAMETER;
    WdfWaitLockRelease(Owner->Lock);
    if (Status != STATUS_SUCCESS) return ExactStatus(Status);

    do {
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Owner->Removed || !Owner->Prepared || Owner->Faulted || Owner->Token != Token ||
            !Owner->HciEpoch || !Owner->RadioReady) {
            Status = STATUS_DEVICE_NOT_CONNECTED;
        } else {
            Status = Owner->Conn.Access(Owner->Conn.Header.Context, Token, BtifVendorPass, Owner);
            if (Status == STATUS_SUCCESS) Owner->VendorSession = Session;
            if (Status == STATUS_PENDING &&
                BtifNowMs() - Start >= (MTK_BT_VENDOR_STEPS + 1U) * MTK_BT_VENDOR_TIMEOUT_MS)
                Status = STATUS_IO_TIMEOUT;
        }
        WdfWaitLockRelease(Owner->Lock);
        if (Status != STATUS_PENDING) return ExactStatus(Status);
        LARGE_INTEGER Delay = { .QuadPart = -10000 };
        Status = KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    } while (Status == STATUS_SUCCESS);
    return ExactStatus(Status);
}

static NTSTATUS NTAPI BtifBeginRadio(PVOID Context)
{
    BTIF_OWNER *Owner = Context;
    MTK_WMT_STATUS Status = MtkWmtFullControlInit(&Owner->Radio, &Owner->Mode.Link);
    if (Status != MtkWmtOk) return STATUS_DEVICE_NOT_READY;
    Owner->RadioReady = FALSE;
    Status = MtkWmtFullControlBegin(&Owner->Radio, MTK_WMT_FUNCTION_BT, 1U, BtifNowMs());
    if (Status == MtkWmtPending) return STATUS_SUCCESS;
    if (Status == MtkWmtBusy) return STATUS_DEVICE_BUSY;
    if (Status == MtkWmtInvalid) return STATUS_INVALID_PARAMETER;
    return Status == MtkWmtUncertain ? STATUS_IO_DEVICE_ERROR : STATUS_DEVICE_NOT_READY;
}

static NTSTATUS BtifStartRadio(BTIF_OWNER *Owner, ULONGLONG Token)
{
    ULONGLONG Started, Now = 0;
    NTSTATUS Status;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Started = BtifNowMs();
    if (!Owner->Prepared || Owner->Removed || Owner->Faulted ||
        Owner->Token != Token || !Owner->HciEpoch) {
        Status = STATUS_DEVICE_NOT_READY;
    } else {
        Status = Owner->Conn.Access(Owner->Conn.Header.Context, Token,
                                    BtifBeginRadio, Owner);
    }
    WdfWaitLockRelease(Owner->Lock);
    if (Status != STATUS_SUCCESS) return ExactStatus(Status);

    for (;;) {
        BTIF_INTERRUPT_IO Io = { .Owner = Owner };
        MTK_WMT_STATUS Expiry;
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (!Owner->Prepared || Owner->Removed || Owner->Faulted ||
            Owner->Token != Token || !Owner->HciEpoch) {
            Status = STATUS_DEVICE_REMOVED;
            Now = BtifNowMs();
        } else if (Owner->RadioReady && Owner->Radio.Confirmed &&
                   !Owner->Fifo.Count && !Owner->Mode.Link.TxLength &&
                   !Owner->Mode.Link.AckPending && !Owner->Mode.Link.OfferedLength) {
            Status = STATUS_SUCCESS;
            Now = BtifNowMs();
        } else {
            Status = Owner->Conn.Access(Owner->Conn.Header.Context, Token,
                                        BtifServiceFifo, &Io);
            Now = BtifNowMs();
            if (Status == STATUS_SUCCESS && Owner->RadioReady && Owner->Radio.Confirmed &&
                !Owner->Fifo.Count && !Owner->Mode.Link.TxLength &&
                !Owner->Mode.Link.AckPending && !Owner->Mode.Link.OfferedLength) {
                Status = STATUS_SUCCESS;
            } else if (Status == STATUS_SUCCESS && Owner->Radio.Pending) {
                Expiry = MtkWmtFullControlExpire(&Owner->Radio, Now);
                Status = Expiry == MtkWmtPending ? STATUS_PENDING : STATUS_IO_TIMEOUT;
            } else if (Status == STATUS_SUCCESS) {
                Status = STATUS_PENDING;
            }
        }
        WDFREQUEST Write = Io.HciWritten ? BtifTakeWrite(Owner) : NULL;
        WdfWaitLockRelease(Owner->Lock);
        if (Write) BtifCompleteWrite(Write, Io.HciWritten, STATUS_SUCCESS);
        if (Io.EventsAvailable) BtifCompleteReadQueue(Owner, HciPacketEvent);
        if (Io.AclAvailable) BtifCompleteReadQueue(Owner, HciPacketAclData);
        if (Status != STATUS_PENDING) return ExactStatus(Status);
        if (Now >= Started && Now - Started >= MTK_WMT_FULL_CONTROL_TIMEOUT_MS)
            return STATUS_IO_TIMEOUT;
        LARGE_INTEGER Delay = { .QuadPart = -10000 };
        NTSTATUS Wait = KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        if (Wait != STATUS_SUCCESS) return ExactStatus(Wait);
    }
}

typedef struct {
    BTIF_OWNER *Owner;
    MTK_BTIF_WMT_DIAG *Diag;
    ULONG ModeStatus;
    NTSTATUS SnapshotStatus;
    BOOLEAN Captured;
} BTIF_WMT_DIAG_CAPTURE;

/* Run under the WCN0 provider access lock so diagnostic MMIO reads obey the
 * same lease and parent serialization as normal BTIF service. */
static NTSTATUS NTAPI BtifCaptureWmtDiag(PVOID Context)
{
    BTIF_WMT_DIAG_CAPTURE *Capture = Context;
    BTIF_OWNER *Owner = Capture->Owner;
    Capture->SnapshotStatus = MtkBtifDmaSnapshot(&Owner->Dma, Capture->ModeStatus,
        (ULONG)Owner->Mode.Stage, (ULONG)Owner->Mode.Failure, Owner->Mode.ReplyBytes,
        Capture->Diag);
    Capture->Captured = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS BtifStartMode(WDFDEVICE Device, BTIF_OWNER *Owner, ULONGLONG Token, ULONGLONG Session)
{
    NTSTATUS Status;
    NTSTATUS DiagCaptureStatus = STATUS_PENDING;
    MTK_BTIF_WMT_DIAG Diag;
    BOOLEAN HaveDiag = FALSE;
    ULONG LastTraceStage = MAXULONG;
    do {
        ULONG TraceStage = MtkWmtModeReadChipId, TraceDetail = 0, RxBytes = 0, TxBytes = 0;
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (!Owner->Prepared || Owner->Removed || Owner->Token != Token) {
            Status = STATUS_DEVICE_REMOVED;
        } else {
            MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
            /* D0 entry runs before interrupt delivery. Poll TX as well as RX
               so the stock under-eight-byte tail flush can finish here. */
            BTIF_INTERRUPT_IO Io = { .Owner = Owner, .Line = MTK_BTIF_LINE_TX_DMA,
                                     .First = TRUE, .Negotiating = TRUE };
            Status = Conn->Access(Conn->Header.Context, Token, BtifServiceFifo, &Io);
            RxBytes = Io.Service.Received;
            TxBytes = Io.Service.Transmitted;
            TraceStage = Owner->Mode.Stage;
            TraceDetail = BtifModeDetail(Owner);
            if (Status == STATUS_SUCCESS) {
                Owner->ModeSession = Session;
            }
        }
        WdfWaitLockRelease(Owner->Lock);
        if (TraceStage != LastTraceStage || RxBytes || TxBytes) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
                       "MtkBtif: WMT stage=%lu status=0x%08lx detail=0x%08lx rx=%lu tx=%lu\n",
                       TraceStage, (ULONG)Status, TraceDetail, RxBytes, TxBytes);
            LastTraceStage = TraceStage;
        }
        if (Status == STATUS_PENDING) {
            // D0 entry runs before interrupt delivery. Poll without either lock held.
            LARGE_INTEGER Delay = { .QuadPart = -10000 };
            NTSTATUS Wait = KeDelayExecutionThread(KernelMode, FALSE, &Delay);
            if (Wait != STATUS_SUCCESS) {
                Status = ExactStatus(Wait);
            }
        }
    } while (Status == STATUS_PENDING);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    ULONG FinalStage = Owner->Mode.Stage;
    ULONG FinalDetail = BtifModeDetail(Owner);
    WdfWaitLockRelease(Owner->Lock);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
               "MtkBtif: WMT complete stage=%lu status=0x%08lx detail=0x%08lx\n",
               FinalStage, (ULONG)Status, FinalDetail);

    if (Status != STATUS_SUCCESS) {
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Owner->Token == Token) {
            /* Capture only a protocol timeout while the DMA channels and
               lease are still live. A teardown/removal failure must not
               trigger fresh MMIO reads from an unavailable parent. */
            if (Status == STATUS_IO_TIMEOUT && Owner->Mode.Failure != MtkWmtOk &&
                Owner->Dma.Live && Owner->Dma.Running && !Owner->Dma.Faulted && !Owner->Removed) {
                BTIF_WMT_DIAG_CAPTURE Capture = {Owner, &Diag, (ULONG)Status,
                                                  STATUS_PENDING, FALSE};
                MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
                (void)Conn->Access(Conn->Header.Context, Token, BtifCaptureWmtDiag, &Capture);
                if (Capture.Captured) {
                    DiagCaptureStatus = Capture.SnapshotStatus;
                    Diag.CaptureStatus = (ULONG)DiagCaptureStatus;
                    ULONGLONG Counter;
                    Diag.Uptime100ns = KeQueryInterruptTimePrecise(&Counter);
                    Diag.WcnSession = Session;
                    HaveDiag = TRUE;
                }
            }
            Owner->Faulted = TRUE;
            BtifEndLease(Owner, FALSE);
        }
        WdfWaitLockRelease(Owner->Lock);
        if (HaveDiag) {
            BtifRecordWmtDiag(WdfDeviceWdmGetPhysicalDevice(Device), &Diag);
        }
    }
    return ExactStatus(Status);
}

static ULONG BtifLineOf(const BTIF_OWNER *Owner, WDFINTERRUPT Interrupt)
{
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Owner->Interrupts); ++Index) {
        if (Owner->Interrupts[Index] == Interrupt) return MTK_BTIF_LINE_BTIF + Index;
    }
    return MTK_BTIF_LINE_NONE;
}

// Bounded service passes for one interrupt line, or for a request path when
// Interrupt is NULL. Only the first pass acknowledges the line; later passes
// drain RX VFF bytes beyond one MTK_BTIF_RX_BUDGET. A failure latches Faulted
// and masks every source; the ISR queues device failure, a request path
// receives the status and fails the device itself.
static NTSTATUS BtifServiceLoop(BTIF_OWNER *Owner, WDFINTERRUPT Interrupt, ULONG Line,
                                BOOLEAN RetryOnly, BOOLEAN *Claimed)
{
    const ULONG Bit = Line != MTK_BTIF_LINE_NONE ? BTIF_LINE_BIT(Line) : 0;
    *Claimed = FALSE;
    for (ULONG Pass = 0; Pass < BTIF_SERVICE_PASSES; ++Pass) {
        BTIF_INTERRUPT_IO Io = { .Owner = Owner, .Line = Line, .First = Pass == 0 };
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (RetryOnly && (!Owner->Prepared || Owner->Removed || Owner->Faulted || !Owner->Token ||
                          !Owner->HciEpoch || !Owner->RadioReady ||
                          (Pass == 0 && !Owner->SharedRadio.Context &&
                           (!Owner->Mode.Link.TxLength || Owner->RxPaused)))) {
            WdfWaitLockRelease(Owner->Lock);
            return STATUS_SUCCESS;
        }
        if (!Owner->Prepared || Owner->Removed || Owner->Faulted || !Owner->Token || !Owner->ModeSession) {
            // No service is admitted, but a level line must not be left raised
            // and unclaimed: while the lease keeps the clock gate open, mask
            // and acknowledge every source, and claim this line if its source
            // was enabled or flagged. KMDF connects the lines only between
            // D0Entry and D0Exit, which hold the lease throughout.
            BOOLEAN Quieted = (BtifQuietLocked(Owner, Owner->Token) & Bit) != 0;
            if (Quieted && Interrupt && Owner->Faulted && !Owner->Removed) {
                WdfInterruptQueueWorkItemForIsr(Interrupt);
            }
            WdfWaitLockRelease(Owner->Lock);
            *Claimed = *Claimed || Quieted;
            return STATUS_SUCCESS;
        }
        MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
        NTSTATUS Status = ExactStatus(Conn->Access(Conn->Header.Context, Owner->Token,
                                                   BtifServiceFifo, &Io));
        if (Io.Claimed) *Claimed = TRUE;
        if (Status != STATUS_SUCCESS) {
            Owner->Faulted = TRUE;
            BtifUnbindSharedRadio(Owner);
            if (BtifQuietLocked(Owner, Owner->Token) & Bit) *Claimed = TRUE;
            if (Interrupt) WdfInterruptQueueWorkItemForIsr(Interrupt);
        }
        WDFREQUEST Write = (Io.HciWritten || Status != STATUS_SUCCESS) ? BtifTakeWrite(Owner) : NULL;
        if (Status == STATUS_SUCCESS) BtifArmRetry(Owner, Io.SharedRetry);
        WdfWaitLockRelease(Owner->Lock);
        if (Write) BtifCompleteWrite(Write, Io.HciWritten, Status);
        if (Status != STATUS_SUCCESS) return Status;
        if (Io.EventsAvailable) BtifCompleteReadQueue(Owner, HciPacketEvent);
        if (Io.AclAvailable) BtifCompleteReadQueue(Owner, HciPacketAclData);
        if (Owner->RxPaused) {
            Status = BtifResumeRx(Owner);
            if (Status != STATUS_SUCCESS) {
                if (Interrupt) {
                    WdfWaitLockAcquire(Owner->Lock, NULL);
                    WdfInterruptQueueWorkItemForIsr(Interrupt);
                    WdfWaitLockRelease(Owner->Lock);
                }
                return Status;
            }
            // Still paused: the next completed BTHX read resumes and drains.
            if (Owner->RxPaused) return STATUS_SUCCESS;
            continue;
        }
        if (!Io.Service.More) return STATUS_SUCCESS;
    }
    return STATUS_SUCCESS;
}

VOID BtifRetryTimeout(WDFTIMER Timer)
{
    WDFDEVICE Device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    BTIF_OWNER *Owner = BtifContext(Device);
    BOOLEAN Ignored;
    NTSTATUS Status = BtifServiceLoop(Owner, NULL, MTK_BTIF_LINE_NONE, TRUE, &Ignored);
    if (Status != STATUS_SUCCESS) {
        BtifFailQueuedRequests(Owner, Status);
        WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
    }
}

BOOLEAN BtifInterrupt(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    UNREFERENCED_PARAMETER(MessageId);
    BTIF_OWNER *Owner = BtifContext(WdfInterruptGetDevice(Interrupt));
    BOOLEAN Claimed;
    (void)BtifServiceLoop(Owner, Interrupt, BtifLineOf(Owner, Interrupt), FALSE, &Claimed);
    return Claimed;
}

VOID BtifInterruptFailure(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(AssociatedObject);
    WDFDEVICE Device = WdfInterruptGetDevice(Interrupt);
    BTIF_OWNER *Owner = BtifContext(Device);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    BOOLEAN Faulted = Owner->Prepared && !Owner->Removed && Owner->Faulted;
    WdfWaitLockRelease(Owner->Lock);
    if (Faulted) {
        WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
    }
}

NTSTATUS BtifQueryRelations(WDFDEVICE Device, PIRP Irp)
{
    if (IoGetCurrentIrpStackLocation(Irp)->Parameters.QueryDeviceRelations.Type == PowerRelations) {
        BTIF_OWNER *Owner = BtifContext(Device);
        WdfWaitLockAcquire(Owner->Lock, NULL);
        PDEVICE_RELATIONS Old = (PDEVICE_RELATIONS)Irp->IoStatus.Information;
        ULONG Count = Old ? Old->Count : 0;
        PDEVICE_OBJECT Provider = Owner->Prepared && !Owner->Removed ? Owner->Provider : NULL;
        for (ULONG Index = 0; Index < Count && Provider; ++Index) {
            if (Old->Objects[Index] == Provider) {
                Provider = NULL;
            }
        }
        if (Provider && Count < MAXULONG) {
            SIZE_T Size = FIELD_OFFSET(DEVICE_RELATIONS, Objects) + ((SIZE_T)Count + 1) * sizeof(Provider);
            PDEVICE_RELATIONS Next = ExAllocatePool2(POOL_FLAG_PAGED, Size, 'rftB');
            if (Next) {
                Next->Count = Count + 1;
                if (Old) {
                    RtlCopyMemory(Next->Objects, Old->Objects, Count * sizeof(Provider));
                    ExFreePool(Old);
                }
                ObReferenceObject(Provider);
                Next->Objects[Count] = Provider;
                Irp->IoStatus.Information = (ULONG_PTR)Next;
                Irp->IoStatus.Status = STATUS_SUCCESS;
            }
        }
        WdfWaitLockRelease(Owner->Lock);
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}


static BOOLEAN BtifIsBthxIoctl(ULONG Code)
{
    return Code == IOCTL_BTHX_GET_VERSION || Code == IOCTL_BTHX_SET_VERSION ||
           Code == IOCTL_BTHX_QUERY_CAPABILITIES || Code == IOCTL_BTHX_READ_HCI ||
           Code == IOCTL_BTHX_WRITE_HCI;
}

VOID BtifChildIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
                    size_t InputLength, ULONG Code)
{
    UNREFERENCED_PARAMETER(OutputLength);
    UNREFERENCED_PARAMETER(InputLength);
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    if (BtifIsBthxIoctl(Code)) {
        WDFDEVICE Child = WdfIoQueueGetDevice(Queue);
        WDFDEVICE Parent = WdfPdoGetParent(Child);
        WDF_REQUEST_FORWARD_OPTIONS Options;
        WDF_REQUEST_FORWARD_OPTIONS_INIT(&Options);
        Options.Flags = WDF_REQUEST_FORWARD_OPTION_SEND_AND_FORGET;
        Status = WdfRequestForwardToParentDeviceIoQueue(
                   Request, WdfDeviceGetDefaultQueue(Parent), &Options);
    }
    if (!NT_SUCCESS(Status)) WdfRequestComplete(Request, Status);
}

typedef struct {
    BTIF_OWNER *Owner;
    ULONG Code;
    const VOID *Input;
    SIZE_T InputBytes;
    VOID *Output;
    SIZE_T OutputBytes;
    SIZE_T Returned;
} BTIF_BTHX_ACCESS;

static NTSTATUS NTAPI BtifBthxAccess(PVOID Context)
{
    BTIF_BTHX_ACCESS *Operation = Context;
    BTIF_OWNER *Owner = Operation->Owner;
    Owner->Hci.NowMs = BtifNowMs();
    const MTK_CONN_RADIO_CHANNELS *Shared = Owner->SharedRadio.Context;
    Owner->Hci.QueueIfBusy = Shared && Shared->Online && Shared->Supported;
    NTSTATUS Status = MtkBtBthxRequest(&Owner->Hci, Owner->HciEpoch, Operation->Code,
                            Operation->Input, Operation->InputBytes,
                            Operation->Output, Operation->OutputBytes,
                            &Operation->Returned);
    if (Status == STATUS_PENDING && !Owner->Hci.QueuedTxBytes) Owner->LastTxWasShared = FALSE;
    return Status;
}

VOID BtifReadCanceledOnQueue(WDFQUEUE Queue, WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Queue);
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

VOID BtifWriteCanceled(WDFQUEUE Queue, WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Queue);
    // The accepted STP frame remains ordered in the shared stream. Let it
    // drain; canceling its bookkeeping here could bind its completion to a
    // later request and this queue callback can run above PASSIVE_LEVEL.
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

static VOID BtifFailQueuedRequests(BTIF_OWNER *Owner, NTSTATUS Status)
{
    WDFQUEUE Queues[] = {Owner->ReadEventQueue, Owner->ReadAclQueue, Owner->WriteQueue};
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Queues); ++Index) {
        WDFREQUEST Request;
        while (WdfIoQueueRetrieveNextRequest(Queues[Index], &Request) == STATUS_SUCCESS)
            WdfRequestComplete(Request, Status);
    }
}

static VOID BtifCompleteReadQueue(BTIF_OWNER *Owner, UCHAR Type)
{
    WDFQUEUE Queue = Type == HciPacketEvent ? Owner->ReadEventQueue : Owner->ReadAclQueue;
    const MTK_BT_HCI_QUEUE *Packets = Type == HciPacketEvent ? &Owner->Hci.Events : &Owner->Hci.Acl;
    for (;;) {
        WDFREQUEST Request;
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (!Owner->HciEpoch || !Packets->Count ||
            WdfIoQueueRetrieveNextRequest(Queue, &Request) != STATUS_SUCCESS) {
            WdfWaitLockRelease(Owner->Lock);
            return;
        }
        // Pair one packet with one queued request before a competing reader or D0 exit.
        PVOID Input = NULL, Output = NULL;
        SIZE_T InputBytes = 0, OutputBytes = 0, Returned = 0;
        NTSTATUS Status = WdfRequestRetrieveInputBuffer(Request, sizeof(UCHAR), &Input, &InputBytes);
        if (NT_SUCCESS(Status))
            Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BTHX_HCI_READ_WRITE_CONTEXT),
                                                    &Output, &OutputBytes);
        if (NT_SUCCESS(Status))
            Status = MtkBtBthxRequest(&Owner->Hci, Owner->HciEpoch, IOCTL_BTHX_READ_HCI,
                                      Input, InputBytes, Output, OutputBytes, &Returned);
        WdfWaitLockRelease(Owner->Lock);
        WdfRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? Returned : 0);
    }
}

static VOID BtifCompleteWrite(WDFREQUEST Request, ULONG Written, NTSTATUS TransferStatus)
{
    NTSTATUS Status;
    if (TransferStatus == STATUS_SUCCESS && Written != 0) {
        PULONG BytesWritten;
        size_t Length;
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*BytesWritten),
                                                (PVOID *)&BytesWritten, &Length);
        if (NT_SUCCESS(Status)) {
            *BytesWritten = Written;
            Status = STATUS_SUCCESS;
        }
    } else {
        Status = TransferStatus == STATUS_SUCCESS ? STATUS_DEVICE_DATA_ERROR : TransferStatus;
    }
    WdfRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? sizeof(ULONG) : 0);
}

/* Called at PASSIVE_LEVEL with the lock held. Never sleep under it.
 * Wake the normal service timer. Backpressure or a suspended radio can
 * make the sample unavailable without resetting the shared transport. */
static NTSTATUS BtifThermalStep(BTIF_OWNER *Owner, UCHAR Command)
{
    Owner->ThermalCommand = Command;
    Owner->ThermalSent = FALSE;
    Owner->ThermalStatus = STATUS_PENDING;
    BOOLEAN Kicked = FALSE;
    ULONGLONG Started = BtifNowMs();
    for (;;) {
        if (!BtifThermalLive(Owner)) return STATUS_DEVICE_NOT_CONNECTED;
        if (Owner->ThermalStatus != STATUS_PENDING) return Owner->ThermalStatus;
        if (BtifNowMs() - Started >= 150U) return STATUS_IO_TIMEOUT;
        // Do not keep pushing the same pending timer back one millisecond.
        if (!Owner->ThermalSent && !Owner->RxPaused && !Kicked) {
            BtifWakeSharedRadio(Owner->RetryTimer);
            Kicked = TRUE;
        }
        WdfWaitLockRelease(Owner->Lock);
        LARGE_INTEGER Delay = { .QuadPart = -10000 };
        NTSTATUS Wait = KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Wait != STATUS_SUCCESS) return ExactStatus(Wait);
    }
}

static NTSTATUS BtifReadTemperature(BTIF_OWNER *Owner, LONG *Celsius)
{
    NTSTATUS Status = STATUS_DEVICE_NOT_CONNECTED;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Owner->ThermalActive) {
        Status = STATUS_DEVICE_BUSY;
    } else if (Owner->ModeSession && Owner->ThermalBlockedSession != Owner->ModeSession) {
        Owner->ThermalSession = Owner->ModeSession;
        Owner->ThermalToken = Owner->Token;
        if (BtifThermalLive(Owner) && !Owner->RxPaused) {
            Owner->ThermalActive = TRUE;
            Status = BtifThermalStep(Owner, 1);
            BOOLEAN Started = Owner->ThermalSent;
            if (Status == STATUS_SUCCESS) Status = BtifThermalStep(Owner, 2);
            // An enable may have reached firmware even when its reply was lost.
            if (Started) {
                NTSTATUS Off = BtifThermalStep(Owner, 3);
                if (Off != STATUS_SUCCESS || Status != STATUS_SUCCESS) {
                    // The protocol has no sequence field for late control replies.
                    Owner->ThermalBlockedSession = Owner->ThermalSession;
                    if (Status == STATUS_SUCCESS) Status = Off;
                }
            }
            if (Status == STATUS_SUCCESS) {
                UCHAR Raw = Owner->ThermalRaw;
                LONG Value = (Raw & 0x80U) ? -(LONG)(Raw & 0x7fU) : (LONG)Raw;
                if (Value < -40 || Value > 125) Status = STATUS_DEVICE_DATA_ERROR;
                else *Celsius = Value;
            }
            Owner->ThermalActive = FALSE;
            if (BtifThermalLive(Owner)) BtifWakeSharedRadio(Owner->RetryTimer);
        }
    }
    WdfWaitLockRelease(Owner->Lock);
    return Status;
}

VOID BtifParentIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
                     size_t InputLength, ULONG Code)
{
    WDFDEVICE Device = WdfIoQueueGetDevice(Queue);
    BTIF_OWNER *Owner = BtifContext(Device);
    PVOID Input = NULL, Output = NULL;
    SIZE_T InputBytes = 0, OutputBytes = 0, Returned = 0;
    NTSTATUS Status;
    BOOLEAN Forwarded = FALSE;
    if (Code == IOCTL_MTK_BTIF_TEMPERATURE) {
        Status = STATUS_INVALID_DEVICE_REQUEST;
        if (!InputLength && OutputLength == sizeof(LONG) &&
            WdfRequestGetRequestorMode(Request) == KernelMode && KeGetCurrentIrql() == PASSIVE_LEVEL) {
            Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LONG), &Output, &OutputBytes);
            if (Status == STATUS_SUCCESS) Status = BtifReadTemperature(Owner, Output);
        }
        WdfRequestCompleteWithInformation(Request, Status, Status == STATUS_SUCCESS ? sizeof(LONG) : 0);
        return;
    }
    if (!BtifIsBthxIoctl(Code)) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    if (InputLength != 0) {
        Status = WdfRequestRetrieveInputBuffer(Request, InputLength, &Input, &InputBytes);
        if (!NT_SUCCESS(Status)) {
            WdfRequestComplete(Request, Status);
            return;
        }
    }
    if (OutputLength != 0) {
        Status = WdfRequestRetrieveOutputBuffer(Request, OutputLength, &Output, &OutputBytes);
        if (!NT_SUCCESS(Status)) {
            WdfRequestComplete(Request, Status);
            return;
        }
    }

    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Code == IOCTL_BTHX_GET_VERSION || Code == IOCTL_BTHX_SET_VERSION ||
        Code == IOCTL_BTHX_QUERY_CAPABILITIES) {
        Status = MtkBtBthxRequest(&Owner->Hci, Owner->HciEpoch, Code,
                                  Input, InputBytes, Output, OutputBytes, &Returned);
    } else if (Owner->Removed || Owner->Faulted || !Owner->RadioReady || !Owner->VendorReady || Owner->HciEpoch == 0 || !Owner->Token) {
        Status = STATUS_DEVICE_NOT_CONNECTED;
    } else if (Code == IOCTL_BTHX_READ_HCI) {
        Status = MtkBtBthxRequest(&Owner->Hci, Owner->HciEpoch, Code,
                                  Input, InputBytes, Output, OutputBytes, &Returned);
        if (Status == STATUS_NO_MORE_ENTRIES && Input && InputBytes >= sizeof(UCHAR)) {
            UCHAR Type = *(const UCHAR *)Input;
            WDFQUEUE ReadQueue = Type == HciPacketEvent ? Owner->ReadEventQueue :
                                 Type == HciPacketAclData ? Owner->ReadAclQueue : NULL;
            if (ReadQueue) {
                Status = WdfRequestForwardToIoQueue(Request, ReadQueue);
                Forwarded = NT_SUCCESS(Status);
            }
        }
    } else {
        BTIF_BTHX_ACCESS Operation = {Owner, Code, Input, InputBytes,
                                      Output, OutputBytes, 0};
        NTSTATUS AccessStatus = Owner->Conn.Access(Owner->Conn.Header.Context, Owner->Token,
                                                   BtifBthxAccess, &Operation);
        Status = AccessStatus == STATUS_PENDING ? STATUS_PENDING : ExactStatus(AccessStatus);
        Returned = Operation.Returned;
        if (Status == STATUS_PENDING) {
            BtifArmRetry(Owner, FALSE);
            Status = WdfRequestForwardToIoQueue(Request, Owner->WriteQueue);
            Forwarded = NT_SUCCESS(Status);
            if (!Forwarded) (void)MtkBtBthxCancelWrite(&Owner->Hci, Owner->HciEpoch);
        }
    }
    WdfWaitLockRelease(Owner->Lock);
    BOOLEAN Ignored;
    if (Forwarded) {
        // DMA mode has no controller TX doorbell: move the accepted frame now.
        // Its completion is delivered from the write queue by the pass.
        if (Code == IOCTL_BTHX_WRITE_HCI &&
            BtifServiceLoop(Owner, NULL, MTK_BTIF_LINE_NONE, FALSE, &Ignored) != STATUS_SUCCESS)
            WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
        return;
    }
    WdfRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? Returned : 0);
    // Unread RX VFF bytes do not raise another threshold interrupt: drain them.
    if (Code == IOCTL_BTHX_READ_HCI && NT_SUCCESS(Status) && Owner->RxPaused &&
        (BtifResumeRx(Owner) != STATUS_SUCCESS ||
         BtifServiceLoop(Owner, NULL, MTK_BTIF_LINE_NONE, FALSE, &Ignored) != STATUS_SUCCESS))
        WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
}


static NTSTATUS BtifCreateBthxChild(WDFDEVICE Parent)
{
    static const WCHAR HardwareIdBuffer[] = L"MTKBTHX\\HCI";
    static const WCHAR CompatibleIdBuffer[] = L"MS_BTHX_BTHMINI";
    static const WCHAR InstanceIdBuffer[] = L"0";
    // The radio is part of the SoC: the internal container ID keeps the
    // Bluetooth radio grouped with the computer instead of an external device.
    static const WCHAR ContainerIdBuffer[] = L"{00000000-0000-0000-ffff-ffffffffffff}";
    BTIF_OWNER *Owner = BtifContext(Parent);
    PWDFDEVICE_INIT Init = WdfPdoInitAllocate(Parent);
    if (!Init) return STATUS_INSUFFICIENT_RESOURCES;

    UNICODE_STRING HardwareId, CompatibleId, InstanceId, ContainerId;
    RtlInitUnicodeString(&HardwareId, HardwareIdBuffer);
    RtlInitUnicodeString(&CompatibleId, CompatibleIdBuffer);
    RtlInitUnicodeString(&InstanceId, InstanceIdBuffer);
    RtlInitUnicodeString(&ContainerId, ContainerIdBuffer);
    NTSTATUS Status = WdfPdoInitAssignDeviceID(Init, &HardwareId);
    if (NT_SUCCESS(Status)) Status = WdfPdoInitAddHardwareID(Init, &HardwareId);
    if (NT_SUCCESS(Status)) Status = WdfPdoInitAddCompatibleID(Init, &CompatibleId);
    if (NT_SUCCESS(Status)) Status = WdfPdoInitAssignInstanceID(Init, &InstanceId);
    if (NT_SUCCESS(Status)) Status = WdfPdoInitAssignContainerID(Init, &ContainerId);
    if (NT_SUCCESS(Status)) WdfPdoInitAllowForwardingRequestToParent(Init);
    if (!NT_SUCCESS(Status)) {
        WdfDeviceInitFree(Init);
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    WDFDEVICE Child = NULL;
    Status = WdfDeviceCreate(&Init, &Attributes, &Child);
    if (!NT_SUCCESS(Status)) {
        if (Init) WdfDeviceInitFree(Init);
        return Status;
    }

    WDF_DEVICE_PNP_CAPABILITIES Capabilities;
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&Capabilities);
    Capabilities.Removable = WdfFalse;
    Capabilities.SurpriseRemovalOK = WdfTrue;
    Capabilities.Address = 0;
    Capabilities.UINumber = 0;
    WdfDeviceSetPnpCapabilities(Child, &Capabilities);

    WDF_IO_QUEUE_CONFIG Queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchParallel);
    Queue.PowerManaged = WdfFalse;
    Queue.EvtIoDeviceControl = BtifChildIoctl;
    WDFQUEUE ChildQueue = NULL;
    Status = WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &ChildQueue);
    if (NT_SUCCESS(Status)) Status = WdfFdoAddStaticChild(Parent, Child);
    if (!NT_SUCCESS(Status)) {
        WdfObjectDelete(Child);
        return Status;
    }
    Owner->BthxChild = Child;
    return STATUS_SUCCESS;
}

NTSTATUS BtifDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS Callbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Callbacks);
    Callbacks.EvtDevicePrepareHardware = BtifPrepare;
    Callbacks.EvtDeviceReleaseHardware = BtifRelease;
    Callbacks.EvtDeviceD0Entry = BtifD0Entry;
    Callbacks.EvtDeviceD0EntryPostInterruptsEnabled = BtifD0EntryPostInterruptsEnabled;
    Callbacks.EvtDeviceD0Exit = BtifD0Exit;
    Callbacks.EvtDeviceSurpriseRemoval = BtifSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Callbacks);
    UCHAR Minor = IRP_MN_QUERY_DEVICE_RELATIONS;
    NTSTATUS Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, BtifQueryRelations, IRP_MJ_PNP, &Minor, 1);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }

    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, BTIF_OWNER);
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Attributes.SynchronizationScope = WdfSynchronizationScopeNone;
    WDFDEVICE Device;
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    BTIF_OWNER *Owner = BtifContext(Device);
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfWaitLockCreate(&Attributes, &Owner->Lock);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    WDF_TIMER_CONFIG Timer;
    WDF_TIMER_CONFIG_INIT(&Timer, BtifRetryTimeout);
    Timer.AutomaticSerialization = FALSE;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfTimerCreate(&Timer, &Attributes, &Owner->RetryTimer);
    if (Status != STATUS_SUCCESS) return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    const MTK_BTIF_IO Io = {Owner, BtifCoreRead, BtifCoreWrite, BtifBarrier};
    Status = BtifCoreStatus(MtkBtifInit(&Owner->Fifo, &Io));
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    WDF_IO_QUEUE_CONFIG Queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchParallel);
    Queue.PowerManaged = WdfFalse;
    Status = WdfDeviceCreateDeviceInterface(Device, &MtkBtifTemperatureInterface, NULL);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    Queue.EvtIoDeviceControl = BtifParentIoctl;
    Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Owner->ParentQueue);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    WDF_IO_QUEUE_CONFIG_INIT(&Queue, WdfIoQueueDispatchManual);
    Queue.PowerManaged = WdfFalse;
    Queue.EvtIoCanceledOnQueue = BtifReadCanceledOnQueue;
    Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Owner->ReadEventQueue);
    if (NT_SUCCESS(Status)) Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Owner->ReadAclQueue);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    Queue.EvtIoCanceledOnQueue = BtifWriteCanceled;
    Status = WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Owner->WriteQueue);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(BtifCreateBthxChild(Device)));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Path)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, BtifDeviceAdd);
    return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
