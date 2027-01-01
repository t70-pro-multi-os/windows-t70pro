// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntifs.h>
#define T70_TRACE_DRIVER "MtkBtif"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <initguid.h>
#include <wdmguid.h>
#include <Library/MtkBtifCore.h>
#include <Library/MtkWmtMode.h>
#include "HciTransport.h"
#include "VendorInit.h"
#include <bcrypt.h>
#include "BtifDma.h"
#include "Thermal.h"
#include "../MtkConn/BtifInterface.h"
#include "../MtkNvData/MtkNvData.h"
#include "../MtkConn/RadioNvramInterface.h"
#include "../Tools/T70Delay.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BtifDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BtifPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BtifRelease;
EVT_WDF_DEVICE_D0_ENTRY BtifD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED BtifD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT BtifD0Exit;
EVT_WDF_DEVICE_SURPRISE_REMOVAL BtifSurpriseRemoval;
EVT_WDF_INTERRUPT_ISR BtifInterrupt;
KSTART_ROUTINE BtifWorker;
EVT_WDF_TIMER BtifRetryTimeout;
EVT_WDF_IO_TARGET_QUERY_REMOVE BtifProviderQueryRemove;
EVT_WDF_IO_TARGET_REMOVE_COMPLETE BtifProviderRemoved;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BtifQueryRelations;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtifThermalIoctl;
EVT_WDF_CHILD_LIST_CREATE_DEVICE BtifCreateChild;
EVT_WDF_DEVICE_D0_ENTRY BtifChildD0Entry;
EVT_WDF_DEVICE_D0_EXIT BtifChildD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtifChildIoctl;
DEVICE_RESET_HANDLER BtifChildReset;

typedef struct {
    WDFWAITLOCK Lock;
    WDFWAITLOCK StartLock;  // one bring-up or teardown at a time; taken before Lock
    HANDLE Worker;          // BtifWorker, while the hardware is prepared
    KEVENT Work;            // a bring-up, a recovery or the end is due
    BOOLEAN WorkerExit;
    KEVENT Settled;         // the bring-up of this D0 entry has ended
    KEVENT ControlProgress; // TX or RX DMA serviced during a control exchange
    WDFTIMER RetryTimer;
    KSPIN_LOCK RetryTimerLock;
    BOOLEAN RetryTimerArmed, RetryTimerStopping, SharedWakePending;
    WDFIOTARGET Target;
    PDEVICE_OBJECT Provider;
    MTK_CONN_BTIF_INTERFACE Conn;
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
    UCHAR FactoryAddress[MTK_BT_ADDRESS_BYTES];
    BOOLEAN FactoryAddressRead;
    BOOLEAN VendorReady;  // Bluetooth is open to BTHX
    ULONGLONG Token, ModeSession;
    PVOID Mapping[3];
    MTK_BTIF_CORE Fifo;
    MTK_WMT_MODE Mode;
    MTK_WMT_FULL_CONTROL Radio;
    BOOLEAN RadioReady;
    MTK_BT_HCI_TRANSPORT Hci;
    ULONG HciEpoch;
    WDFDEVICE Child;      // the Bluetooth child in D0, whose requests are served
    BOOLEAN ChildLate;    // its D0 entry failed: the bring-up took longer than its wait
    BOOLEAN Reading[2];   // a thread completes HCI event or ACL reads
    WDFINTERRUPT Interrupts[2];  // APDMA TX, RX
    WDFDMAENABLER DmaEnabler;
    MTK_BTIF_DMA Dma;
    BOOLEAN Prepared;
    BOOLEAN Removed;
    BOOLEAN Stopped;      // outside D0, or the bring-up gave up
    BOOLEAN Negotiating;  // the WMT software init takes every received byte
    BOOLEAN Online;       // WMT is up and shared with FM, GPS and thermal
    BOOLEAN Faulted;
    volatile LONG ResetRequested;  // BTIF_RESET_*
    NTSTATUS FaultStatus;
    ULONG FaultDetail, Faults;
    BOOLEAN Starting;     // the start record is open
    BOOLEAN FaultRecorded, BootDiagnostics;
    ULONG Stage;
} BTIF_OWNER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BTIF_OWNER, BtifContext)

/* HCI requests that wait for a packet or for STP. BthMini cancels its own
 * before the child leaves D0. */
typedef struct {
    WDFQUEUE Events, Acl, Writes;
} BTIF_CHILD;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BTIF_CHILD, BtifChildContext)

/* Who asked for a chip reset. */
#define BTIF_RESET_CONN 1  // WCN0
#define BTIF_RESET_HOST 2  // the Bluetooth stack

static BOOLEAN BtifServiceLoop(BTIF_OWNER *Owner, ULONG Line);
static VOID BtifCompleteReads(BTIF_OWNER *Owner, UCHAR Type);
static VOID BtifCompleteWrite(WDFREQUEST Request, NTSTATUS Status, ULONG Written);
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

/* RETRYTIMES of wmt_lib_cmb_rst (wmt_lib.c:2349). */
#define BTIF_START_TRIES 10U
/* MAX_FUNC_ON_TIME (wmt_lib.h:86): how long stock lets a user of the radio wait. */
#define BTIF_START_WAIT_MS 18500U

// BTI0 start stages, in order.
typedef enum {
    MtkBtifStageStarted = 0,
    /* PrepareHardware */
    MtkBtifStageResources = 2,  // validate and map the BTIF, APDMA TX and RX windows
    MtkBtifStageProvider = 3,   // open the WCN0 BTIF interface
    MtkBtifStageInterrupts = 4, // create the GSIV 216/217 passive interrupts
    MtkBtifStageDma = 5,        // DMA enabler, VFF common buffers, APDMA attach
    /* D0 entry */
    MtkBtifStageConnect = 12,   // KMDF connects GSIV 216/217
    /* bring-up, at D0 entry and after a lost session */
    MtkBtifStageLease = 6,      // WCN0 lease: CONN running, BTIF clock gate open
    MtkBtifStageFifo = 7,       // BTIF controller and APDMA TX/RX start
    MtkBtifStageSession = 8,    // claim the WCN0 MCU session
    MtkBtifStageMode = 9,       // WMT software init (new MCU session only)
    MtkBtifStageHci = 10,       // HCI transport open
    MtkBtifStageRadio = 11,     // WMT BT function-on
    MtkBtifStageVendor = 13,    // post-WMT HCI vendor configuration, detail = opcode/status
    MtkBtifStageChild = 14      // the Bluetooth child could not be created
} MTK_BTIF_STAGE;

/*
 * Start record, REG_DWORD values under the device's "Device Parameters" key
 * (HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA6795\<instance>):
 *   MtkBtifStage   MTK_BTIF_STAGE running or where the last start ended
 *   MtkBtifStatus  its NTSTATUS, STATUS_PENDING while the stage runs
 *   MtkBtifDetail  one stage-specific value
 *   MtkBtifInterrupted  last stage on disk of a previous start that hung or
 *                  bugchecked, 0 if it returned
 *   MtkBtifFaults  sessions lost and starts tried in vain since
 *                  PrepareHardware, each ended by a chip reset
 *   MtkBtifFault{Stage,Status,Detail}, MtkBtifWmtDiag, MtkBtifAssert  the
 *                  first of the last series of them. Stage 0 is a session lost
 *                  while running: the detail is the last STP header, or
 *                  BTIF_RESET_* with STATUS_DEVICE_RESET_REQUIRED.
 *                  MtkBtifAssert (REG_BINARY) is the text of a firmware
 *                  assert, as far as it had arrived
 * A start that ends at Hci, Radio, Vendor or Child runs without Bluetooth: WMT
 * stays up for WLAN, FM and GPS. MtkBtifBootDiagnostics (Device Parameters
 * DWORD 1) also records pending stages. Windows persists these records
 * through the registry lazy writer.
 */
static NTSTATUS BtifRecordKey(PDEVICE_OBJECT Pdo, ULONG Access, HANDLE *Key)
{
    *Key = NULL;
    if (!Pdo || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    return IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, Access, Key);
}

static VOID BtifRecordDword(HANDLE Key, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING ValueName;
    RtlInitUnicodeString(&ValueName, Name);
    NTSTATUS Status = ZwSetValueKey(Key, &ValueName, 0, REG_DWORD, &Value, sizeof(Value));
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "MtkBtif: diagnostic registry write failed 0x%08lx\n", (ULONG)Status);
    }
}

/* Without data the value of an earlier failure goes away. */
static VOID BtifRecordBinary(HANDLE Key, PCWSTR Name, PVOID Data, ULONG Bytes)
{
    UNICODE_STRING ValueName;
    RtlInitUnicodeString(&ValueName, Name);
    if (Bytes) (void)ZwSetValueKey(Key, &ValueName, 0, REG_BINARY, Data, Bytes);
    else (void)ZwDeleteValueKey(Key, &ValueName);
}

static ULONG BtifReadDword(HANDLE Key, PCWSTR Name)
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    } Value;
    UNICODE_STRING ValueName;
    ULONG Length = 0;
    RtlInitUnicodeString(&ValueName, Name);
    NTSTATUS Status = ZwQueryValueKey(Key, &ValueName, KeyValuePartialInformation, &Value, sizeof(Value), &Length);
    return NT_SUCCESS(Status) && Value.Info.Type == REG_DWORD && Value.Info.DataLength == sizeof(ULONG) ?
           *(const ULONG *)Value.Info.Data : 0;
}

static VOID BtifRecordStart(WDFDEVICE Device, ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    HANDLE Key;
    if ((Status != STATUS_PENDING || BtifContext(Device)->BootDiagnostics) && NT_SUCCESS(BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
        BtifRecordDword(Key, L"MtkBtifStage", Stage);
        BtifRecordDword(Key, L"MtkBtifStatus", (ULONG)Status);
        BtifRecordDword(Key, L"MtkBtifDetail", Detail);
        ZwClose(Key);
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, NT_SUCCESS(Status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "MtkBtif: start stage %lu status 0x%08lx detail 0x%08lx\n", Stage, (ULONG)Status, Detail);
}

/* MSDN "System Worker Threads": what takes long needs a thread of its own. */
static NTSTATUS BtifCreateThread(WDFDEVICE Device, PKSTART_ROUTINE Routine, PVOID Context, HANDLE *Thread)
{
    OBJECT_ATTRIBUTES Attributes;
    InitializeObjectAttributes(&Attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    return IoCreateSystemThread(WdfDeviceWdmGetDeviceObject(Device), Thread, THREAD_ALL_ACCESS,
                                &Attributes, NULL, NULL, Routine, Context);
}

static VOID BtifRecordInterrupted(WDFDEVICE Device)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    HANDLE Key;
    Owner->Faults = 0;
    Owner->FaultRecorded = Owner->BootDiagnostics = FALSE;
    if (!NT_SUCCESS(BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_QUERY_VALUE | KEY_SET_VALUE, &Key)))
        return;
    Owner->BootDiagnostics = BtifReadDword(Key, L"MtkBtifBootDiagnostics") == 1;
    BtifRecordDword(Key, L"MtkBtifInterrupted",
                    BtifReadDword(Key, L"MtkBtifStatus") == (ULONG)STATUS_PENDING ?
                    BtifReadDword(Key, L"MtkBtifStage") : 0);
    BtifRecordDword(Key, L"MtkBtifFaults", 0);
    ZwClose(Key);
}

typedef struct {
    BTIF_OWNER *Owner;
    NTSTATUS Status;
    MTK_BTIF_WMT_DIAG Diag;
    UCHAR *Assert;
    ULONG AssertBytes;
} BTIF_SAMPLE;

/* The firmware asserts with a text of file, line and task in a frame of STP
 * task 5 (stp_dbg_parser_assert_str, stp_dbg.c:1796). The parser kept what came
 * with the header, and the RX VFF has the rest. */
static VOID BtifSampleAssert(BTIF_SAMPLE *Sample)
{
    BTIF_OWNER *Owner = Sample->Owner;
    MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    MTK_STP_DECODER *Decoder = &Owner->Mode.Decoder;
    MTK_BTIF_DMA_SERVICE Rx = { .More = TRUE };
    ULONG Used, Length;
    if (!Owner->ModeSession) return;
    if (Link->Faulted && Link->HeaderUsed == sizeof(Link->Header) && (Link->Header[1] >> 4 & 7) == 5) {
        Sample->Assert = Link->Body;
        Used = Link->BodyUsed;
        Length = (Link->Header[1] & 15UL) << 8 | Link->Header[2];
    } else if (Decoder->Faulted && Decoder->Channel == 5) {
        Sample->Assert = Decoder->Payload;
        Used = Decoder->Used;
        Length = Decoder->Length;
    } else {
        return;
    }
    while (Used < Length && Rx.More) {
        const ULONG Left = Length - Used;
        (void)MtkBtifDmaService(&Owner->Dma, MTK_BTIF_LINE_NONE, FALSE, Sample->Assert + Used,
                                Left < MTK_BTIF_RX_BUDGET ? Left : MTK_BTIF_RX_BUDGET, &Rx);
        Used += Rx.Received;
    }
    Sample->AssertBytes = Used;
}

static NTSTATUS NTAPI BtifSampleDma(PVOID Context)
{
    BTIF_SAMPLE *Sample = Context;
    const BTIF_OWNER *Owner = Sample->Owner;
    MTK_BTIF_WMT_DIAG *Diag = &Sample->Diag;
    ULONGLONG Counter;
    const NTSTATUS Status = MtkBtifDmaSnapshot(&Owner->Dma, (ULONG)Sample->Status, (ULONG)Owner->Mode.Stage,
                                               (ULONG)Owner->Mode.Failure, Owner->Mode.ReplyBytes, Diag);
    Diag->CaptureStatus = (ULONG)Status;
    Diag->Uptime100ns = KeQueryInterruptTimePrecise(&Counter);
    Diag->WcnSession = Owner->ModeSession;
    BtifSampleAssert(Sample);
    return STATUS_SUCCESS;
}

/* StartLock held, before the lease ends. */
static VOID BtifRecordFault(WDFDEVICE Device, ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    HANDLE Key;
    ++Owner->Faults;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "MtkBtif: session lost %lu stage %lu status 0x%08lx detail 0x%08lx\n",
               Owner->Faults, Stage, (ULONG)Status, Detail);
    if (!NT_SUCCESS(BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) return;
    BtifRecordDword(Key, L"MtkBtifFaults", Owner->Faults);
    if (!Owner->FaultRecorded) {
        BTIF_SAMPLE Sample = { .Owner = Owner, .Status = Status };
        WdfWaitLockAcquire(Owner->Lock, NULL);
        const ULONG TxIrqRepeats = Owner->Dma.TxRepeats;
        if (Owner->Token && !Owner->Removed)
            (void)Owner->Conn.Access(Owner->Conn.Header.Context, Owner->Token, BtifSampleDma, &Sample);
        WdfWaitLockRelease(Owner->Lock);
        BtifRecordDword(Key, L"MtkBtifFaultTxIrqRepeats", TxIrqRepeats);
        BtifRecordDword(Key, L"MtkBtifFaultStage", Stage);
        BtifRecordDword(Key, L"MtkBtifFaultStatus", (ULONG)Status);
        BtifRecordDword(Key, L"MtkBtifFaultDetail", Detail);
        BtifRecordBinary(Key, L"MtkBtifWmtDiag", &Sample.Diag, Sample.Diag.Size);
        BtifRecordBinary(Key, L"MtkBtifAssert", Sample.Assert, Sample.AssertBytes);
        Owner->FaultRecorded = TRUE;
    }
    ZwClose(Key);
}

static VOID BtifMark(WDFDEVICE Device, ULONG Stage)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    Owner->Stage = Stage;
    Owner->Starting = TRUE;
    BtifRecordStart(Device, Stage, STATUS_PENDING, 0);
}

/* Record how the start in progress ended. */
static VOID BtifFinish(WDFDEVICE Device, NTSTATUS Status, ULONG Detail)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    if (!Owner->Starting) return;
    Owner->Starting = FALSE;
    if (Status == STATUS_SUCCESS) Owner->Stage = MtkBtifStageStarted;
    BtifRecordStart(Device, Owner->Stage, Status, Detail);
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
static volatile ULONG *BtifRegister(const BTIF_OWNER *Owner, unsigned Region, unsigned Offset, unsigned Width)
{
    if (Width != 4 || Region >= RTL_NUMBER_OF(BtifLength) || !Owner->Mapping[Region] || (Offset & 3) ||
        Offset > BtifLength[Region] - 4) return NULL;
    return (volatile ULONG *)((volatile UCHAR *)Owner->Mapping[Region] + Offset);
}

static int BtifRead(void *Context, unsigned Region, unsigned Offset, unsigned Width, unsigned *Value)
{
    volatile ULONG *Register = BtifRegister(Context, Region, Offset, Width);
    if (!Register) return -1;
    *Value = READ_REGISTER_ULONG(Register);
    return 0;
}

static int BtifWrite(void *Context, unsigned Region, unsigned Offset, unsigned Width, unsigned Value)
{
    volatile ULONG *Register = BtifRegister(Context, Region, Offset, Width);
    if (!Register) return -1;
    WRITE_REGISTER_ULONG(Register, Value);
    return 0;
}

static void BtifBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    __dsb(15);
}

// MtkBtifCore enables the TX interrupt for each frame it queues. That one
// serves PIO: stock leaves the IER alone while the DMA channels carry the data.
static int BtifCoreWrite(void *Context, unsigned Region, unsigned Offset, unsigned Width, unsigned Value)
{
    const BTIF_OWNER *Owner = Context;
    return Owner->Dma.Running && Offset == 4 ? 0 : BtifWrite(Context, Region, Offset, Width, Value);
}

static int BtifDmaRead(void *Context, unsigned Region, unsigned Offset, unsigned *Value)
{
    return BtifRead(Context, Region, Offset, 4, Value);
}

static int BtifDmaWrite(void *Context, unsigned Region, unsigned Offset, unsigned Value)
{
    return BtifWrite(Context, Region, Offset, 4, Value);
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

static VOID BtifCloseHci(BTIF_OWNER *Owner)
{
    Owner->VendorReady = FALSE;
    if (Owner->HciEpoch) (void)MtkBtHciClose(&Owner->Hci, Owner->HciEpoch);
    Owner->HciEpoch = 0;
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
        Owner->Online = FALSE;
        // CONN access is withdrawn, but the held lease keeps the clock on.
        (void)BtifQuietLocked(Owner, Owner->Token);
        BtifCloseHci(Owner);
    }
    WdfWaitLockRelease(Owner->Lock);

    WdfIoTargetClose(Target);
    if (Active) {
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

    MTK_CONN_BTIF_INTERFACE Conn = {0};
    Status = WdfIoTargetQueryForInterface(Target, &GUID_MTK_CONN_BTIF_INTERFACE, &Conn.Header,
                                          sizeof(Conn), MTK_CONN_BTIF_INTERFACE_VERSION, NULL);
    if (Status != STATUS_SUCCESS) {
        return ExactStatus(Status);
    }
    WdfWaitLockAcquire(Owner->Lock, NULL);
    // The target can disappear during the synchronous query.
    if (Owner->Removed) {
        Status = STATUS_DEVICE_REMOVED;
    } else {
        PDEVICE_OBJECT Pdo = WdfIoTargetWdmGetTargetPhysicalDevice(Target);
        if (Conn.Header.Size != sizeof(Conn) || Conn.Header.Version != MTK_CONN_BTIF_INTERFACE_VERSION ||
            !Conn.Header.Context || !Conn.Header.InterfaceReference || !Conn.Header.InterfaceDereference ||
            !Conn.Acquire || !Conn.Access || !Conn.Release || !Conn.ClaimSession || !Conn.GetAdie ||
            !Conn.WmtReady || !Conn.BindRadio || !Pdo || Pdo == WdfDeviceWdmGetPhysicalDevice(Device)) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            ObReferenceObject(Pdo);
            Owner->Provider = Pdo;
            Owner->Conn = Conn;
        }
    }
    WdfWaitLockRelease(Owner->Lock);
    if (Status != STATUS_SUCCESS && Conn.Header.Context && Conn.Header.InterfaceDereference) {
        Conn.Header.InterfaceDereference(Conn.Header.Context);
    }
    return Status;
}

// Stock _btif_vfifo_init: one 8 KiB VFF per direction from dma_alloc_coherent
// with GFP_DMA | GFP_DMA32, VFF_ADDR masked by 0xfffffff8. The packet profile
// is a 32-bit bus master, so the common buffers sit below 4 GiB; BTI0 has _CCA
// zero, so the HAL maps them uncached.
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
    if (Owner->Prepared || Owner->Mapping[0] || Owner->Target) {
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
    // Resources 4/5: APDMA TX (GSIV216) and RX (GSIV217). Stock keeps the BTIF
    // line, resource 3, disabled in DMA mode (mtk_btif.c:1506).
    for (ULONG Index = 0; Status == STATUS_SUCCESS && Index < RTL_NUMBER_OF(Owner->Interrupts); ++Index) {
        *Detail = BtifGsi[1 + Index];
        WDF_INTERRUPT_CONFIG Config;
        WDFINTERRUPT Interrupt = NULL;
        WDF_INTERRUPT_CONFIG_INIT(&Config, BtifInterrupt, NULL);
        Config.PassiveHandling = TRUE;
        Config.WaitLock = NULL;
        Config.InterruptRaw = WdfCmResourceListGetDescriptor(Raw, 4 + Index);
        Config.InterruptTranslated = WdfCmResourceListGetDescriptor(Translated, 4 + Index);
        Status = WdfInterruptCreate(Device, &Config, WDF_NO_OBJECT_ATTRIBUTES, &Interrupt);
        if (Status == STATUS_SUCCESS) {
            Owner->Interrupts[Index] = Interrupt;
        }
    }
    if (Status == STATUS_SUCCESS) {
        BtifMark(Device, MtkBtifStageDma);
        *Detail = 0;
        // A channel that could not be stopped kept its VFF memory; the next
        // start resets it.
        if (!Owner->DmaEnabler) Status = BtifCreateDma(Device, Owner);
    }
    if (Status == STATUS_SUCCESS) {
        HANDLE Worker;
        Status = BtifCreateThread(Device, BtifWorker, Device, &Worker);
        if (NT_SUCCESS(Status)) Owner->Worker = Worker;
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

/* Set_Local_BD_Addr uses the opening six bytes of ap_nvram_btradio_struct.
 * Load this unit's identity once before any radio power lease. */
static VOID BtifReadFactoryAddress(BTIF_OWNER *Owner)
{
    RtlZeroMemory(Owner->FactoryAddress, sizeof(Owner->FactoryAddress));
    UCHAR Address[MTK_BT_ADDRESS_BYTES] = {0};
    MTK_CONN_RADIO_NVRAM_INTERFACE Nvram;
    NTSTATUS Status = ConnQueryRadioNvram(Owner->Target, &Nvram);
    if (Status == STATUS_SUCCESS) {
        Status = Nvram.Read(Nvram.Header.Context, ConnNvramBtAddress, Address, sizeof(Address));
        Nvram.Header.InterfaceDereference(Nvram.Header.Context);
    } else if (Status == STATUS_NOT_SUPPORTED) {
        UCHAR *Data = ExAllocatePool2(POOL_FLAG_PAGED, MTK_BT_NVRAM_RECORD_BYTES, 'aB70');
        if (!Data) return;
        MTK_NV_RECORD Record;
        Status = MtkNvReadRecord(NULL, "APCFG/APRDEB/BT_Addr", Data,
                                 MTK_BT_NVRAM_RECORD_BYTES, NULL, 0, &Record);
        if (Status == STATUS_SUCCESS) RtlCopyMemory(Address, Data, sizeof(Address));
        RtlSecureZeroMemory(Data, MTK_BT_NVRAM_RECORD_BYTES);
        ExFreePool(Data);
    }
    const BOOLEAN Usable = Status == STATUS_SUCCESS && MtkBtAddressValid(Address);
    if (Usable) RtlCopyMemory(Owner->FactoryAddress, Address, sizeof(Address));
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
        "MtkBtif: factory address record status 0x%08lx usable %u\n", (ULONG)Status, (unsigned)Usable);
    Owner->FactoryAddressRead = TRUE;
}

NTSTATUS BtifPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    ULONG Detail;
    BtifRecordInterrupted(Device);
    BtifMark(Device, MtkBtifStageResources);
    BTIF_OWNER *Owner = BtifContext(Device);
    NTSTATUS Status = BtifPrepareHardware(Device, Owner, Raw, Translated, &Detail);
    if (Status == STATUS_SUCCESS) Owner->FactoryAddressRead = FALSE;
    else BtifFinish(Device, Status, Detail);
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

// Stock btif_close (mtk_btif.c:1587) frees the BTIF IRQ, then the TX and the
// RX channel. That IRQ is not connected here, so the controller can end last.
static NTSTATUS NTAPI BtifStopFifo(PVOID Context)
{
    BTIF_OWNER *Owner = Context;
    NTSTATUS Status = ExactStatus(MtkBtifDmaStop(&Owner->Dma, &Owner->Fifo));
    return Status == STATUS_SUCCESS ? BtifCoreStatus(MtkBtifStop(&Owner->Fifo)) : Status;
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
    Quiet->Ran = TRUE;
    NTSTATUS Status = ExactStatus(MtkBtifDmaQuiet(&Quiet->Owner->Dma, &TxLive, &RxLive));
    Quiet->Live = (TxLive ? BTIF_LINE_BIT(MTK_BTIF_LINE_TX_DMA) : 0) |
                  (RxLive ? BTIF_LINE_BIT(MTK_BTIF_LINE_RX_DMA) : 0);
    return Status;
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

/* wmt_core.c:933 takes the wall clock; the core adds the time since NowMs. */
static ULONGLONG BtifUtcUs(void)
{
    LARGE_INTEGER Time;
    KeQuerySystemTimePrecise(&Time);
    return (ULONGLONG)(Time.QuadPart - 116444736000000000LL) / 10U;
}

static VOID BtifWaitForControl(BTIF_OWNER *Owner)
{
    /* Like the stock RX completion, wake on DMA progress. The timed poll
     * still serves short tails below the RX threshold and advances deadlines
     * when the peer sends nothing. The event latches an IRQ before the wait. */
    LARGE_INTEGER Timeout = { .QuadPart = -10000 };
    T70WaitEvent(&Owner->ControlProgress, &Timeout);
}

static VOID NTAPI BtifWakeSharedRadio(PVOID Context)
{
    WDFTIMER Timer = (WDFTIMER)Context;
    BTIF_OWNER *Owner = BtifContext((WDFDEVICE)WdfTimerGetParentObject(Timer));
    KIRQL Irql;
    KeAcquireSpinLock(&Owner->RetryTimerLock, &Irql);
    if (!Owner->RetryTimerStopping) {
        Owner->SharedWakePending = TRUE;
        (void)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(1));
        Owner->RetryTimerArmed = TRUE;
    }
    KeReleaseSpinLock(&Owner->RetryTimerLock, Irql);
}

/* Lock held. The reply to a command that is still out will find no owner. */
static VOID BtifUnbindSharedRadio(BTIF_OWNER *Owner)
{
    if (Owner->SharedRadio.Context) {
        (void)Owner->Conn.BindRadio(Owner->Conn.Header.Context, Owner->Token, NULL, NULL, NULL);
        RtlZeroMemory(&Owner->SharedRadio, sizeof(Owner->SharedRadio));
    }
    if (Owner->SharedTicket) Owner->SharedUncertain = TRUE;
    Owner->SharedTicket = 0;
}

/* Lock held. Bind while Online: the ISR or the retry timer serves the queues. */
static VOID BtifBindSharedRadio(BTIF_OWNER *Owner)
{
    MTK_CONN_BTIF_RADIO Shared = {0};
    if (!Owner->Online || Owner->Faulted || Owner->SharedRadio.Context ||
        Owner->Conn.BindRadio(Owner->Conn.Header.Context, Owner->Token, BtifWakeSharedRadio,
                              Owner->RetryTimer, &Shared) != STATUS_SUCCESS) return;
    Owner->SharedRadio = Shared;
}

/* Lock held. Unless both FIFOs and the STP link stop idle, the peer is left in
 * an unknown state and the next Acquire resets CONN. */
static VOID BtifEndLease(BTIF_OWNER *Owner, BOOLEAN TryStop)
{
    const ULONGLONG Token = Owner->Token;
    if (!Token) {
        return;
    }
    MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
    const MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    NTSTATUS Status = STATUS_REQUEST_ABORTED;
    BtifUnbindSharedRadio(Owner);
    if (TryStop && !Owner->SharedUncertain && !Owner->Removed &&
        !Owner->Faulted && !Owner->ResetRequested && !Owner->Mode.Decoder.State &&
        !Link->HeaderUsed && !Link->OfferedLength && !Link->Resync &&
        !Link->AckPending && !Link->TxLength) {
        Status = ExactStatus(Conn->Access(Conn->Header.Context, Token, BtifStopFifo, Owner));
    }
    Owner->SharedUncertain = Owner->LastTxWasShared = FALSE;
    Owner->Token = 0;
    if (Status != STATUS_SUCCESS) {
        // The lease is still held here, so the BTIF clock gate is open.
        if (Owner->Fifo.Owned || Owner->Dma.Live) {
            (void)BtifQuietLocked(Owner, Token);
            (void)BtifHaltDmaLocked(Owner, Token);
        }
        Owner->ModeSession = 0;
    }
    NTSTATUS Release = ExactStatus(Conn->Release(Conn->Header.Context, Token, Status == STATUS_SUCCESS));
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, Status || Release ? DPFLTR_ERROR_LEVEL : DPFLTR_INFO_LEVEL,
               "MtkBtif: WCN0 lease end try-stop %u stop-status 0x%08lx release-status 0x%08lx\n",
               (unsigned)TryStop, (ULONG)Status, (ULONG)Release);
}

/* Lock held. A quiet BTIF line cannot wake the driver to retransmit STP.
 * Use the link's original deadlines even when other interrupts keep arriving. */
static VOID BtifArmRetry(BTIF_OWNER *Owner, BOOLEAN Retry)
{
    const MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    if (!Owner->Online || Owner->Faulted) return;
    ULONGLONG Now = BtifNowMs();
    BOOLEAN ThermalRetry = Owner->ThermalActive && !Owner->ThermalSent &&
                           Owner->ThermalStatus == STATUS_PENDING;
    ULONGLONG Next = (Retry || ThermalRetry) ? Now + 1U : (ULONGLONG)-1;
    if (Link->TxLength) {
        ULONGLONG Resend = Link->LastSendMs + MTK_STP_FULL_ACK_MS;
        ULONGLONG Limit = Link->FirstSendMs + MTK_STP_FULL_ACK_MS * (MTK_STP_FULL_RETRIES + 1U);
        // A full host FIFO can defer a retry beyond its due time.
        if (Resend <= Now) Resend = Now + 10U;
        if (Resend > Limit) Resend = Limit;
        if (Resend < Next) Next = Resend;
    }
    if (Owner->SharedTicket) {
        ULONGLONG Limit = Owner->SharedControl.SinceMs + MTK_WMT_FULL_CONTROL_TIMEOUT_MS;
        if (Limit < Next) Next = Limit;
    }
    KIRQL Irql;
    KeAcquireSpinLock(&Owner->RetryTimerLock, &Irql);
    if (!Owner->RetryTimerStopping) {
        if (Owner->SharedWakePending && (Next == (ULONGLONG)-1 || Next > Now + 1U))
            Next = Now + 1U;
        if (Next != (ULONGLONG)-1) {
            (void)WdfTimerStart(Owner->RetryTimer, WDF_REL_TIMEOUT_IN_MS(Next > Now ? Next - Now : 1U));
            Owner->RetryTimerArmed = TRUE;
        } else if (Owner->RetryTimerArmed) {
            // Cancel a stale one-shot after its last protocol deadline cleared.
            // Keep the WCN0 callback synchronized and never wait under Owner->Lock.
            Owner->RetryTimerArmed = FALSE;
            (void)WdfTimerStop(Owner->RetryTimer, FALSE);
        }
    }
    KeReleaseSpinLock(&Owner->RetryTimerLock, Irql);
}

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

/* Lock held. Only a chip reset restores an STP link after lost bytes. The last
 * header tells an assert of the firmware (channel 5 or 6) from a silent peer. */
static VOID BtifFault(BTIF_OWNER *Owner, NTSTATUS Status)
{
    if (!Owner->Faulted) {
        const unsigned char *Header = Owner->Mode.Link.Header;
        Owner->FaultStatus = Status;
        Owner->FaultDetail = Header[0] | (ULONG)Header[1] << 8 | (ULONG)Header[2] << 16 | (ULONG)Header[3] << 24;
    }
    Owner->Faulted = TRUE;
    BtifUnbindSharedRadio(Owner);
    if (!Owner->Removed && !Owner->Stopped) (void)KeSetEvent(&Owner->Work, IO_NO_INCREMENT, FALSE);
}

/* WCN0 holds its own lock: only schedule the recovery. */
static VOID NTAPI BtifResetRequest(PVOID Context)
{
    BTIF_OWNER *Owner = Context;
    InterlockedExchange(&Owner->ResetRequested, BTIF_RESET_CONN);
    (void)KeSetEvent(&Owner->Work, IO_NO_INCREMENT, FALSE);
}

typedef struct {
    BTIF_OWNER *Owner;
    BOOLEAN Negotiating;
    ULONG Line;            // MTK_BTIF_LINE_*, acknowledged on the First pass
    BOOLEAN First, Claimed;
    BOOLEAN More;          // unread RX VFF bytes remain
    BOOLEAN Retry;         // a sender waits for room in the host FIFO
    WDFREQUEST Write;      // a BTHX write to complete, with the bytes STP took
    ULONG Written;
    UCHAR Bytes[MTK_BTIF_RX_BUDGET];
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
           Owner->Online && !Owner->SharedTicket && !Owner->SharedUncertain;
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

static NTSTATUS BtifSharedTx(BTIF_OWNER *Owner, BTIF_INTERRUPT_IO *Io)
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
            Io->Retry = TRUE;
            return STATUS_SUCCESS;
        }
        if (Sent != MtkStpOk) return STATUS_IO_DEVICE_ERROR;
    } else {
        if (View.Function == MTK_CONN_RADIO_GPS_L5 && View.Operation == MtkRadioFunctionOn) {
            MTK_STP_STATUS Mode = MtkStpFullEnableGpsL5(Link);
            if (Mode == MtkStpFull) {
                Io->Retry = TRUE;
                return STATUS_SUCCESS;
            }
            if (Mode != MtkStpOk) return STATUS_IO_DEVICE_ERROR;
        }
        if (Owner->SharedTicket || MtkWmtFullControlInit(&Owner->SharedControl, Link) != MtkWmtOk)
            return STATUS_IO_DEVICE_ERROR;
        MTK_WMT_STATUS Sent = MtkWmtFullControlBegin(&Owner->SharedControl, View.Function,
                                                    View.Operation == MtkRadioFunctionOn, Now);
        if (Sent == MtkWmtBusy) {
            Io->Retry = TRUE;
            return STATUS_SUCCESS;
        }
        if (Sent != MtkWmtPending) return STATUS_IO_DEVICE_ERROR;
        Owner->SharedTicket = View.Ticket;
    }
    Owner->LastTxWasShared = TRUE;
    return Shared->Posted(Shared->Context, View.Ticket) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

/* Stock __bt_write (stp_chrdev_bt.c:432) ends a write once STP holds the frame;
 * a full window makes its caller wait (mtk_wcn_stp_send_data, stp_core.c:2585).
 * Here the request waits in its queue until STP can take a whole frame. */
static NTSTATUS BtifHciTx(BTIF_OWNER *Owner, BTIF_INTERRUPT_IO *Io)
{
    PVOID Input;
    size_t Bytes;
    if (!Owner->VendorReady || !Owner->Child) return STATUS_SUCCESS;
    if (MTK_BTIF_TX_BYTES - Owner->Fifo.Count < MTK_STP_TX_MAX + 6U) {
        Io->Retry = TRUE;
        return STATUS_SUCCESS;
    }
    if (WdfIoQueueRetrieveNextRequest(BtifChildContext(Owner->Child)->Writes, &Io->Write) != STATUS_SUCCESS) {
        Io->Write = NULL;
        return STATUS_SUCCESS;
    }
    // BtifChildIoctl checked the request.
    NTSTATUS Status = WdfRequestRetrieveInputBuffer(Io->Write, 1, &Input, &Bytes);
    if (Status == STATUS_SUCCESS)
        Status = MtkBtHciWrite(&Owner->Hci, Owner->HciEpoch, Input, Bytes, &Io->Written);
    if (Status == STATUS_SUCCESS) Owner->LastTxWasShared = FALSE;
    return ExactStatus(Status);
}

/* STP holds one frame at a time: the other radios and HCI take turns. */
static NTSTATUS BtifPumpTx(BTIF_OWNER *Owner, BTIF_INTERRUPT_IO *Io)
{
    NTSTATUS Status = STATUS_SUCCESS;
    BOOLEAN Shared = !Owner->LastTxWasShared;
    for (ULONG Turn = 0; Turn < 2 && Status == STATUS_SUCCESS && !Owner->Mode.Link.TxLength; ++Turn) {
        Status = Shared ? BtifSharedTx(Owner, Io) : BtifHciTx(Owner, Io);
        Shared = !Shared;
    }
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

static NTSTATUS BtifWmtEvent(BTIF_OWNER *Owner, const MTK_STP_FRAME *Event)
{
    const unsigned Opcode = Event->Length >= 2 ? Event->Data[1] : 0;
    if (Opcode == 0x11) {
        BtifThermalEvent(Owner, Event);
    } else if (Owner->SharedTicket) {
        BtifSharedEvent(Owner, Event);
    } else if (Owner->Radio.Link && !(Owner->SharedUncertain && Opcode == 6)) {
        MTK_WMT_STATUS Wmt = MtkWmtFullControlEvent(&Owner->Radio, Event);
        if (Wmt == MtkWmtOk) Owner->RadioReady = Owner->Radio.Enable != 0;
        else if (Wmt == MtkWmtMalformed) return STATUS_DATA_ERROR;
        else if (Wmt != MtkWmtUnrelated && Wmt != MtkWmtRejected) return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS BtifProcessFullBytes(BTIF_OWNER *Owner, const UCHAR *Bytes, ULONG Length)
{
    MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    for (ULONG Position = 0; Position < Length;) {
        unsigned RawConsumed = 0;
        MTK_STP_FRAME Frame;
        MTK_STP_STATUS Rx = MtkStpFullReceive(Link, Bytes + Position,
                                             Length - Position, &RawConsumed, &Frame);
        if (Rx != MtkStpNeedMore && Rx != MtkStpFrameReady) return STATUS_DATA_ERROR;
        if (Rx == MtkStpFrameReady) {
            if (Frame.Channel == MTK_BT_STP_CHANNEL && Owner->HciEpoch != 0) {
                NTSTATUS Status = MtkBtHciReceive(&Owner->Hci, Owner->HciEpoch, &Frame);
                if (Status != STATUS_SUCCESS) return Status;
            } else if (Frame.Channel == MTK_STP_WMT_CHANNEL) {
                MTK_STP_FRAME Event;
                for (unsigned Next = 0; MtkWmtNextMessage(&Frame, &Next, &Event);) {
                    NTSTATUS Status = BtifWmtEvent(Owner, &Event);
                    if (Status != STATUS_SUCCESS) return Status;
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

/* ACKs, and the retries of a frame that got none. */
static NTSTATUS BtifServiceLink(BTIF_OWNER *Owner)
{
    Owner->Hci.NowMs = BtifNowMs();
    switch (MtkStpFullService(&Owner->Mode.Link, Owner->Hci.NowMs)) {
    case MtkStpOk:
    case MtkStpFull:
        return STATUS_SUCCESS;
    case MtkStpFaulted:
        return STATUS_IO_TIMEOUT;
    default:
        return STATUS_IO_DEVICE_ERROR;
    }
}

// Move the core's queued STP bytes into the TX VFF.
static NTSTATUS BtifSendDma(BTIF_OWNER *Owner)
{
    ULONG Moved;
    return ExactStatus(MtkBtifDmaSend(&Owner->Dma, &Owner->Fifo, &Moved));
}

static NTSTATUS NTAPI BtifServiceFifo(PVOID Context)
{
    BTIF_INTERRUPT_IO *Io = Context;
    BTIF_OWNER *Owner = Io->Owner;
    MTK_BTIF_DMA_SERVICE Dma = {0};
    NTSTATUS Status = STATUS_SUCCESS;
    // What follows a WMT failure stays in the RX VFF for BtifSampleAssert.
    if (!Io->Negotiating || Owner->Mode.Failure == MtkWmtOk)
        Status = ExactStatus(MtkBtifDmaService(&Owner->Dma, Io->Line, Io->First,
                                               Io->Bytes, sizeof(Io->Bytes), &Dma));
    Io->Claimed = Dma.Claimed;
    if (Status != STATUS_SUCCESS) return Status;
    Io->More = Dma.More;

    if (Io->Negotiating) {
        ULONGLONG Now = BtifNowMs();
        MTK_WMT_STATUS Wmt = MtkWmtModeReceive(&Owner->Mode, Io->Bytes, Dma.Received, Now);
        if (Wmt == MtkWmtPending) Wmt = MtkWmtModeService(&Owner->Mode, Now);
        Status = BtifSendDma(Owner);
        if (Status == STATUS_SUCCESS && Io->First && Io->Line == MTK_BTIF_LINE_RX_DMA) {
            Status = ExactStatus(MtkBtifDmaRearmRx(&Owner->Dma));
        }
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

    Status = BtifProcessFullBytes(Owner, Io->Bytes, Dma.Received);
    if (!NT_SUCCESS(Status)) return Status;
    Status = BtifServiceLink(Owner);
    if (Status != STATUS_SUCCESS) return Status;
    BtifExpireSharedRadio(Owner, Owner->Hci.NowMs);
    Status = BtifPumpTx(Owner, Io);
    if (Status != STATUS_SUCCESS) return Status;
    Status = BtifSendDma(Owner);
    if (Status == STATUS_SUCCESS && Io->First && Io->Line == MTK_BTIF_LINE_RX_DMA) {
        Status = ExactStatus(MtkBtifDmaRearmRx(&Owner->Dma));
    }
    return Status;
}

/* Prefer the tablet's factory identity. The registry preserves it, or
 * a generated fallback, across starts without a usable stock record. */
static NTSTATUS BtifLoadAddress(WDFDEVICE Device, UCHAR Address[MTK_BT_ADDRESS_BYTES], UCHAR *Source)
{
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + MTK_BT_ADDRESS_BYTES];
    } Value;
    const UCHAR *Factory = BtifContext(Device)->FactoryAddress;
    const BOOLEAN HasFactory = MtkBtAddressValid(Factory);
    HANDLE Key;
    NTSTATUS Status = BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device),
                                    KEY_QUERY_VALUE | KEY_SET_VALUE, &Key);
    if (Status != STATUS_SUCCESS) {
        if (!HasFactory) return ExactStatus(Status);
        RtlCopyMemory(Address, Factory, MTK_BT_ADDRESS_BYTES);
        *Source = MtkBtAddressFactory;
        return STATUS_SUCCESS;
    }
    UNICODE_STRING Name;
    ULONG Returned = 0;
    RtlInitUnicodeString(&Name, L"BdAddr");
    Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Value, sizeof(Value), &Returned);
    const BOOLEAN Stored = Status == STATUS_SUCCESS &&
        Returned >= FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + MTK_BT_ADDRESS_BYTES &&
        Value.Info.Type == REG_BINARY && Value.Info.DataLength == MTK_BT_ADDRESS_BYTES &&
        MtkBtAddressValid(Value.Info.Data);
    if (HasFactory) {
        RtlCopyMemory(Address, Factory, MTK_BT_ADDRESS_BYTES);
        *Source = MtkBtAddressFactory;
        if (!Stored || RtlCompareMemory(Factory, Value.Info.Data, MTK_BT_ADDRESS_BYTES) != MTK_BT_ADDRESS_BYTES)
            (void)ZwSetValueKey(Key, &Name, 0, REG_BINARY, Address, MTK_BT_ADDRESS_BYTES);
        Status = STATUS_SUCCESS;
    } else if (Stored) {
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
    if (Vendor->State == MtkBtVendorSend && !Owner->Mode.Link.TxLength) {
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
    BTIF_INTERRUPT_IO Io = { .Owner = Owner, .Line = MTK_BTIF_LINE_NONE, .First = TRUE };
    NTSTATUS Status = BtifServiceFifo(&Io);
    if (Status != STATUS_SUCCESS) {
        BtifFault(Owner, Status);
        return Status;
    }

    while (Owner->Hci.Events.Count) {
        UCHAR Raw[FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + 257U];
        PBTHX_HCI_READ_WRITE_CONTEXT Event = (PBTHX_HCI_READ_WRITE_CONTEXT)Raw;
        SIZE_T Returned;
        Status = MtkBtHciRead(&Owner->Hci, Owner->HciEpoch, HciPacketEvent, Event, sizeof(Raw), &Returned);
        if (Status != STATUS_SUCCESS) return Status;
        MTK_BT_VENDOR_STATUS Result = MtkBtVendorEvent(Vendor, Event->Data, Event->DataLen, BtifNowMs());
        if (Result == MtkBtVendorRejected || Result == MtkBtVendorMalformed) return STATUS_DEVICE_DATA_ERROR;
    }
    if (Vendor->State == MtkBtVendorDone && !Owner->Mode.Link.TxLength &&
        !Owner->Mode.Link.AckPending && !Owner->Fifo.Count)
        return STATUS_SUCCESS;
    return STATUS_PENDING;
}

static NTSTATUS BtifConfigureVendor(WDFDEVICE Device)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    MTK_BT_VENDOR_CONFIG Config = {0};
    NTSTATUS Status = BtifLoadAddress(Device, Config.Address, &Owner->VendorAddressSource);
    if (Status != STATUS_SUCCESS) return Status;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Status = ExactStatus(Owner->Conn.GetAdie(Owner->Conn.Header.Context, Owner->Token, &Config.Adie));
    const ULONGLONG Start = BtifNowMs();
    if (Status == STATUS_SUCCESS &&
        MtkBtVendorBegin(&Owner->Vendor, &Config, Start) != MtkBtVendorSend)
        Status = STATUS_INVALID_PARAMETER;
    WdfWaitLockRelease(Owner->Lock);

    while (Status == STATUS_SUCCESS) {
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Owner->Removed || Owner->Stopped || Owner->Faulted || !Owner->HciEpoch) {
            Status = STATUS_DEVICE_NOT_CONNECTED;
        } else {
            Status = Owner->Conn.Access(Owner->Conn.Header.Context, Owner->Token, BtifVendorPass, Owner);
            if (Status == STATUS_PENDING &&
                BtifNowMs() - Start >= (MTK_BT_VENDOR_STEPS + 1U) * MTK_BT_VENDOR_TIMEOUT_MS)
                Status = STATUS_IO_TIMEOUT;
        }
        WdfWaitLockRelease(Owner->Lock);
        if (Status != STATUS_PENDING) return ExactStatus(Status);
        BtifWaitForControl(Owner);
        Status = STATUS_SUCCESS;
    }
    return Status;
}

typedef struct {
    BTIF_INTERRUPT_IO Io;
    BOOLEAN Enable, Sent;
} BTIF_RADIO_SWITCH;

/* wmt_core_func_ctrl_cmd (wmt_core.c:446): one command, one event. */
static NTSTATUS NTAPI BtifRadioPass(PVOID Context)
{
    BTIF_RADIO_SWITCH *Switch = Context;
    BTIF_OWNER *Owner = Switch->Io.Owner;
    const MTK_STP_FULL_LINK *Link = &Owner->Mode.Link;
    if (!Switch->Sent) {
        MTK_WMT_STATUS Sent = MtkWmtFullControlInit(&Owner->Radio, &Owner->Mode.Link);
        if (Sent == MtkWmtOk)
            Sent = MtkWmtFullControlBegin(&Owner->Radio, MTK_WMT_FUNCTION_BT, Switch->Enable, BtifNowMs());
        if (Sent != MtkWmtPending && Sent != MtkWmtBusy) return STATUS_IO_DEVICE_ERROR;
        Switch->Sent = Sent == MtkWmtPending;
    }
    NTSTATUS Status = BtifServiceFifo(&Switch->Io);
    if (Status != STATUS_SUCCESS) return Status;
    if (Switch->Sent && !Owner->Radio.Pending && !Owner->Fifo.Count &&
        !Link->TxLength && !Link->AckPending && !Link->OfferedLength) return STATUS_SUCCESS;
    return Switch->Sent && BtifNowMs() - Owner->Radio.SinceMs >= MTK_WMT_FULL_CONTROL_TIMEOUT_MS ?
           STATUS_IO_TIMEOUT : STATUS_PENDING;
}

/* A rejected switch leaves the transport usable; any other failure is one of
 * the transport or of the MCU behind it. */
static NTSTATUS BtifSwitchRadio(BTIF_OWNER *Owner, BOOLEAN Enable)
{
    BTIF_RADIO_SWITCH Switch = {
        .Io = { .Owner = Owner, .Line = MTK_BTIF_LINE_NONE, .First = TRUE }, .Enable = Enable
    };
    for (;;) {
        NTSTATUS Status = STATUS_DEVICE_NOT_CONNECTED;
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Owner->Token && !Owner->Removed && !Owner->Faulted && !(Enable && Owner->Stopped))
            Status = Owner->Conn.Access(Owner->Conn.Header.Context, Owner->Token, BtifRadioPass, &Switch);
        if (Status != STATUS_PENDING) {
            Status = ExactStatus(Status);
            Owner->Radio.Link = NULL;  // a stray event answers nothing
            if (Status != STATUS_SUCCESS) BtifFault(Owner, Status);
            else if (!Owner->Radio.Confirmed) Status = STATUS_DEVICE_NOT_READY;
        }
        WdfWaitLockRelease(Owner->Lock);
        if (Status != STATUS_PENDING) return Status;
        BtifWaitForControl(Owner);
    }
}

/* Service both DMA channels during the WMT handshake, until an IRQ or the
 * timed fallback wakes the next pass. */
static NTSTATUS BtifStartMode(BTIF_OWNER *Owner)
{
    MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
    for (;;) {
        NTSTATUS Status = STATUS_REQUEST_ABORTED;
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (!Owner->Removed && !Owner->Stopped) {
            BTIF_INTERRUPT_IO Io = { .Owner = Owner, .Line = MTK_BTIF_LINE_NONE,
                                     .First = TRUE, .Negotiating = TRUE };
            Status = Conn->Access(Conn->Header.Context, Owner->Token, BtifServiceFifo, &Io);
            if (Status == STATUS_SUCCESS) Owner->Negotiating = FALSE;
        }
        WdfWaitLockRelease(Owner->Lock);
        if (Status != STATUS_PENDING) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, Status == STATUS_SUCCESS ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                       "MtkBtif: WMT status 0x%08lx detail 0x%08lx chip 0x%08lx hardware 0x%08lx firmware 0x%08lx failed steps 0x%08lx\n",
                       (ULONG)Status, BtifModeDetail(Owner), (ULONG)Owner->Mode.ChipId, (ULONG)Owner->Mode.HardwareVersion,
                       (ULONG)Owner->Mode.FirmwareVersion, (ULONG)Owner->Mode.FailedSteps);
            return ExactStatus(Status);
        }
        BtifWaitForControl(Owner);
    }
}

/* One WMT power-on on a CONN lease (stock opfunc_pwr_on, wmt_core_stp_init).
 * Detail: the failure, a session whose link state is lost, or for a new MCU
 * session bit 0 plus the bits of the WMT stages that failed where stock goes on. */
static NTSTATUS BtifAttach(WDFDEVICE Device, BTIF_OWNER *Owner, ULONG *Detail)
{
    MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
    ULONGLONG Token = 0, Session = 0;
    BOOLEAN Fresh = FALSE;
    *Detail = 0;
    BtifMark(Device, MtkBtifStageLease);
    NTSTATUS Status = ExactStatus(Conn->Acquire(Conn->Header.Context, &Token));
    if (Status != STATUS_SUCCESS) return Status;
    BtifMark(Device, MtkBtifStageFifo);
    // One lock hold, so that the ISR never meets the previous session's WMT state.
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Token = Token;
    Owner->Faulted = Owner->RadioReady = FALSE;
    InterlockedExchange(&Owner->ResetRequested, 0);
    Status = Owner->Removed ? STATUS_DEVICE_REMOVED :
             ExactStatus(Conn->Access(Conn->Header.Context, Token, BtifStartFifo, Owner));
    if (Status == STATUS_SUCCESS) {
        Owner->Stage = MtkBtifStageSession;
        Status = ExactStatus(Conn->ClaimSession(Conn->Header.Context, Token, &Session, &Fresh));
    }
    if (Status == STATUS_SUCCESS && Fresh) {
        Owner->ModeSession = Session;
        Owner->Negotiating = TRUE;
        (void)MtkWmtModeInit(&Owner->Mode, &Owner->Fifo, MtkBtifStpWrite, MtkBtifFullStpWrite,
                             BtifNowMs(), BtifUtcUs());
    } else if (Status == STATUS_SUCCESS && Session != Owner->ModeSession) {
        // The STP sequence state of this MCU session is lost.
        *Detail = (ULONG)Session;
        Status = STATUS_DEVICE_NOT_READY;
    }
    if (Status != STATUS_SUCCESS) Owner->ModeSession = 0;
    WdfWaitLockRelease(Owner->Lock);
    if (Status == STATUS_SUCCESS && Fresh) {
        BtifMark(Device, MtkBtifStageMode);
        Status = BtifStartMode(Owner);
        *Detail = Status == STATUS_SUCCESS ? Owner->Mode.FailedSteps | 1U : BtifModeDetail(Owner);
    }
    if (Status == STATUS_SUCCESS)
        Status = ExactStatus(Conn->WmtReady(Conn->Header.Context, Token, BtifResetRequest, Owner));
    return Status;
}

/* BT function-on, then the script the stock HAL runs at each open. As in
 * stock, a failure of Bluetooth alone keeps WMT up for WLAN, FM and GPS. */
static NTSTATUS BtifStartBluetooth(WDFDEVICE Device, BTIF_OWNER *Owner, ULONG *Detail)
{
    ULONG Failure = 0;
    BtifMark(Device, MtkBtifStageHci);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Hci.NowMs = BtifNowMs();
    NTSTATUS Status = MtkBtHciOpen(&Owner->Hci, &Owner->Mode.Link, &Owner->Fifo, &Owner->HciEpoch);
    WdfWaitLockRelease(Owner->Lock);
    if (Status == STATUS_SUCCESS) {
        BtifMark(Device, MtkBtifStageRadio);
        Status = BtifSwitchRadio(Owner, TRUE);
        Failure = BtifRadioDetail(Owner);
    }
    if (Status == STATUS_SUCCESS) {
        BtifMark(Device, MtkBtifStageVendor);
        RtlZeroMemory(&Owner->Vendor, sizeof(Owner->Vendor));
        Owner->VendorAddressSource = MtkBtAddressNone;
        if (Owner->VendorAttempts != MAXULONG) ++Owner->VendorAttempts;
        Status = BtifConfigureVendor(Device);
        Failure = ((ULONG)Owner->Vendor.Opcode << 16) | Owner->Vendor.HciStatus;
        HANDLE Key;
        if (NT_SUCCESS(BtifRecordKey(WdfDeviceWdmGetPhysicalDevice(Device), KEY_SET_VALUE, &Key))) {
            MTK_BT_VENDOR_DIAG Diag;
            MtkBtVendorDiag(&Owner->Vendor, Status, Owner->VendorAddressSource, Owner->VendorAttempts, &Diag);
            BtifRecordBinary(Key, L"MtkBtifVendorDiag", &Diag, sizeof(Diag));
            ZwClose(Key);
        }
    }
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Status == STATUS_SUCCESS) {
        Owner->VendorReady = TRUE;
    } else {
        *Detail = Failure;
        BtifCloseHci(Owner);
    }
    BOOLEAN Off = Status != STATUS_SUCCESS && Owner->RadioReady;
    WdfWaitLockRelease(Owner->Lock);
    if (Off) (void)BtifSwitchRadio(Owner, FALSE);
    return Status;
}

static VOID BtifDetach(BTIF_OWNER *Owner)
{
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Online = Owner->Negotiating = FALSE;
    BtifCloseHci(Owner);
    Owner->RadioReady = FALSE;
    BtifEndLease(Owner, FALSE);
    WdfWaitLockRelease(Owner->Lock);
}

/* MSDN "Bluetooth radio reset and recovery": a chip reset takes the radio off
 * its bus and enumerates it again, which makes the stack initialize it. */
static NTSTATUS BtifReportChild(WDFDEVICE Device, BOOLEAN Present)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Radio;
    WDFCHILDLIST List = WdfFdoGetDefaultChildList(Device);
    WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER_INIT(&Radio, sizeof(Radio));
    if (Present) return WdfChildListAddOrUpdateChildDescriptionAsPresent(List, &Radio, NULL);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Child = NULL;
    WdfWaitLockRelease(Owner->Lock);
    return WdfChildListUpdateChildDescriptionAsMissing(List, &Radio);
}

/* StartLock held. As stock (wmt_lib_cmb_rst, wmt_lib.c:2349), reset the chip
 * and start over: the unquiesced release makes the next Acquire reset CONN.
 * FALSE once the last try has failed. */
static BOOLEAN BtifBringUp(WDFDEVICE Device)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    for (ULONG Try = 1;; ++Try) {
        ULONG Detail;
        NTSTATUS Bluetooth = STATUS_SUCCESS;
        NTSTATUS Status = BtifAttach(Device, Owner, &Detail);
        if (Status == STATUS_SUCCESS) Bluetooth = BtifStartBluetooth(Device, Owner, &Detail);
        WdfWaitLockAcquire(Owner->Lock, NULL);
        if (Status == STATUS_SUCCESS && Owner->Faulted) Status = Owner->FaultStatus;
        if (Status == STATUS_SUCCESS && Owner->ResetRequested) Status = STATUS_DEVICE_RESET_REQUIRED;
        const BOOLEAN Aborted = Owner->Removed || Owner->Stopped;
        Owner->Online = Status == STATUS_SUCCESS && !Aborted;
        const BOOLEAN Late = Owner->Online && Owner->ChildLate;
        if (Late) Owner->ChildLate = FALSE;
        BtifBindSharedRadio(Owner);
        WdfWaitLockRelease(Owner->Lock);
        if (Status == STATUS_SUCCESS && !Aborted) {
            Owner->FaultRecorded = FALSE;
            BtifFinish(Device, Bluetooth, Detail);
            // A radio whose D0 entry failed stays failed: enumerate it again.
            if (Late) (void)BtifReportChild(Device, FALSE);
            Status = BtifReportChild(Device, Bluetooth == STATUS_SUCCESS);
            if (Bluetooth == STATUS_SUCCESS && !NT_SUCCESS(Status))
                BtifRecordStart(Device, MtkBtifStageChild, Status, 0);
            return TRUE;
        }
        // D0 exit closes the record and a session that still runs.
        if (Aborted && Status == STATUS_SUCCESS) return TRUE;
        if (!Aborted) BtifRecordFault(Device, Owner->Stage, Status, Detail);
        BtifDetach(Owner);
        if (Aborted) return TRUE;
        if (Try == BTIF_START_TRIES) {
            WdfWaitLockAcquire(Owner->Lock, NULL);
            Owner->Stopped = TRUE;
            WdfWaitLockRelease(Owner->Lock);
            BtifFinish(Device, Status, Detail);
            return FALSE;
        }
    }
}

NTSTATUS BtifD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    T70_TRACE_POWER(PreviousState);
    UNREFERENCED_PARAMETER(PreviousState);
    BtifMark(Device, MtkBtifStageConnect);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* Ten chip resets can take minutes: neither PnP nor the power manager waits
 * for them. Stock runs them in its stp_btm thread (wmt_lib.c:2129). */
NTSTATUS BtifD0EntryPostInterruptsEnabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    T70_TRACE_POWER(PreviousState);
    UNREFERENCED_PARAMETER(PreviousState);
    BTIF_OWNER *Owner = BtifContext(Device);
    BtifMark(Device, MtkBtifStageLease);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Stopped = FALSE;
    KeClearEvent(&Owner->Settled);
    WdfWaitLockRelease(Owner->Lock);
    KIRQL TimerIrql;
    KeAcquireSpinLock(&Owner->RetryTimerLock, &TimerIrql);
    Owner->RetryTimerStopping = FALSE;
    Owner->RetryTimerArmed = FALSE;
    Owner->SharedWakePending = FALSE;
    KeReleaseSpinLock(&Owner->RetryTimerLock, TimerIrql);
    (void)KeSetEvent(&Owner->Work, IO_NO_INCREMENT, FALSE);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* The bring-up of a D0 entry, or the whole-chip reset of stock
 * wmt_lib_cmb_rst for a session that was lost. */
static VOID BtifRecover(WDFDEVICE Device)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    BOOLEAN Usable = TRUE;
    WdfWaitLockAcquire(Owner->StartLock, NULL);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    const BOOLEAN Lost = Owner->Online && (Owner->Faulted || Owner->ResetRequested);
    const BOOLEAN Run = !Owner->Removed && !Owner->Stopped && (Lost || !Owner->Online);
    const NTSTATUS Status = Owner->Faulted ? Owner->FaultStatus : STATUS_DEVICE_RESET_REQUIRED;
    const ULONG Detail = Owner->Faulted ? Owner->FaultDetail : (ULONG)Owner->ResetRequested;
    if (!Run) (void)KeSetEvent(&Owner->Settled, IO_NO_INCREMENT, FALSE);
    WdfWaitLockRelease(Owner->Lock);
    if (Run) {
        if (Lost) {
            (void)BtifReportChild(Device, FALSE);
            BtifRecordFault(Device, MtkBtifStageStarted, Status, Detail);
            BtifDetach(Owner);
        }
        if (!Owner->FactoryAddressRead) BtifReadFactoryAddress(Owner);
        Usable = BtifBringUp(Device);
        (void)KeSetEvent(&Owner->Settled, IO_NO_INCREMENT, FALSE);
    }
    WdfWaitLockRelease(Owner->StartLock);
    if (!Usable) WdfDeviceSetFailed(Device, WdfDeviceFailedNoRestart);
    // A child that stopped waiting (BTIF_START_WAIT_MS) may have sent before.
    else if (Run) (void)BtifServiceLoop(Owner, MTK_BTIF_LINE_NONE);
}

VOID BtifWorker(PVOID Context)
{
    BTIF_OWNER *Owner = BtifContext((WDFDEVICE)Context);
    for (;;) {
        (void)KeWaitForSingleObject(&Owner->Work, Executive, KernelMode, FALSE, NULL);
        if (Owner->WorkerExit) return;
        BtifRecover((WDFDEVICE)Context);
    }
}

NTSTATUS BtifD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    T70_TRACE_POWER(TargetState);
    BTIF_OWNER *Owner = BtifContext(Device);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Stopped = TRUE;
    WdfWaitLockRelease(Owner->Lock);
    // A bring-up that runs ends at its next step.
    WdfWaitLockAcquire(Owner->StartLock, NULL);
    // It was cut short, or KMDF could not connect the interrupts.
    BtifFinish(Device, STATUS_REQUEST_ABORTED, (ULONG)TargetState);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Online = FALSE;
    BtifUnbindSharedRadio(Owner);
    BtifCloseHci(Owner);
    BOOLEAN Clean = !Owner->SharedUncertain && !Owner->Faulted && !Owner->ResetRequested;
    BOOLEAN Off = Clean && Owner->RadioReady;
    WdfWaitLockRelease(Owner->Lock);
    if (Off) Clean = BtifSwitchRadio(Owner, FALSE) == STATUS_SUCCESS;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->RadioReady = FALSE;
    BtifEndLease(Owner, Clean);
    WdfWaitLockRelease(Owner->Lock);
    // Online is clear and the WCN0 callback was unbound. Close the timer gate
    // before waiting so neither an in-flight callback nor new wake can rearm it.
    KIRQL TimerIrql;
    KeAcquireSpinLock(&Owner->RetryTimerLock, &TimerIrql);
    Owner->RetryTimerStopping = TRUE;
    Owner->RetryTimerArmed = FALSE;
    Owner->SharedWakePending = FALSE;
    KeReleaseSpinLock(&Owner->RetryTimerLock, TimerIrql);
    (void)WdfTimerStop(Owner->RetryTimer, TRUE);
    WdfWaitLockRelease(Owner->StartLock);
    // A session lost here is reset by the next Acquire.
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

VOID BtifSurpriseRemoval(WDFDEVICE Device)
{
    BTIF_OWNER *Owner = BtifContext(Device);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Removed = TRUE;
    Owner->Online = FALSE;
    (void)BtifQuietLocked(Owner, Owner->Token);
    BtifCloseHci(Owner);
    WdfWaitLockRelease(Owner->Lock);
}

NTSTATUS BtifRelease(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Translated);
    BTIF_OWNER *Owner = BtifContext(Device);
    if (Owner->Worker) {
        Owner->WorkerExit = TRUE;
        (void)KeSetEvent(&Owner->Work, IO_NO_INCREMENT, FALSE);
        (void)ZwWaitForSingleObject(Owner->Worker, FALSE, NULL);
        ZwClose(Owner->Worker);
        Owner->Worker = NULL;
        Owner->WorkerExit = FALSE;
    }
    BtifFinish(Device, STATUS_REQUEST_ABORTED, 0);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    Owner->Prepared = Owner->Online = FALSE;
    Owner->Removed = TRUE;
    BtifCloseHci(Owner);
    BtifEndLease(Owner, FALSE);
    WDFIOTARGET Target = Owner->Target;
    PDEVICE_OBJECT Provider = Owner->Provider;
    INTERFACE Header = Owner->Conn.Header;
    Owner->Target = NULL;
    Owner->Provider = NULL;
    Owner->ModeSession = 0;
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
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static ULONG BtifLineOf(const BTIF_OWNER *Owner, WDFINTERRUPT Interrupt)
{
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Owner->Interrupts); ++Index) {
        if (Owner->Interrupts[Index] == Interrupt) return MTK_BTIF_LINE_TX_DMA + Index;
    }
    return MTK_BTIF_LINE_NONE;
}

// Bounded service passes for one interrupt line, or for the timer or a request
// with MTK_BTIF_LINE_NONE. Only the first pass acknowledges the line; later
// passes drain RX VFF bytes beyond one MTK_BTIF_RX_BUDGET. A failure masks
// every source and starts the recovery. TRUE if the line was ours.
static BOOLEAN BtifServiceLoop(BTIF_OWNER *Owner, ULONG Line)
{
    const ULONG Bit = Line != MTK_BTIF_LINE_NONE ? BTIF_LINE_BIT(Line) : 0;
    BOOLEAN Claimed = FALSE;
    for (ULONG Pass = 0; Pass < BTIF_SERVICE_PASSES; ++Pass) {
        BTIF_INTERRUPT_IO Io = { .Owner = Owner, .Line = Line, .First = Pass == 0 };
        WdfWaitLockAcquire(Owner->Lock, NULL);
        Io.Negotiating = Owner->Negotiating;
        if (!Owner->Prepared || Owner->Removed || Owner->Faulted || !Owner->Token ||
            (!Owner->ModeSession && !Io.Negotiating)) {
            // No service is admitted, but a level line must not be left raised
            // and unclaimed: while the lease keeps the clock gate open, mask
            // and acknowledge every source, and claim this line if its source
            // was enabled or flagged.
            if (BtifQuietLocked(Owner, Owner->Token) & Bit) Claimed = TRUE;
            WdfWaitLockRelease(Owner->Lock);
            return Claimed;
        }
        // Consume only after acquiring the service lock and immediately before
        // the FIFO pass. A concurrent WCN0 DPC leaves the new wake latched.
        KIRQL TimerIrql;
        KeAcquireSpinLock(&Owner->RetryTimerLock, &TimerIrql);
        Owner->SharedWakePending = FALSE;
        KeReleaseSpinLock(&Owner->RetryTimerLock, TimerIrql);
        MTK_CONN_BTIF_INTERFACE *Conn = &Owner->Conn;
        NTSTATUS Status = Conn->Access(Conn->Header.Context, Owner->Token, BtifServiceFifo, &Io);
        if (Io.Claimed) {
            Claimed = TRUE;
            if (Bit && (Io.Negotiating || Owner->Radio.Link || (!Owner->Online && Owner->HciEpoch)))
                (void)KeSetEvent(&Owner->ControlProgress, IO_NO_INCREMENT, FALSE);
        }
        if (Io.Negotiating) {
            // BtifStartMode meets the same latched result in its next poll.
            if (Status != STATUS_SUCCESS && Status != STATUS_PENDING &&
                (BtifQuietLocked(Owner, Owner->Token) & Bit)) Claimed = TRUE;
            WdfWaitLockRelease(Owner->Lock);
            return Claimed;
        }
        Status = ExactStatus(Status);
        if (Status != STATUS_SUCCESS) {
            BtifFault(Owner, Status);
            if (BtifQuietLocked(Owner, Owner->Token) & Bit) Claimed = TRUE;
        } else {
            BtifArmRetry(Owner, Io.Retry);
        }
        const BOOLEAN Events = Owner->Hci.Events.Count != 0, Acl = Owner->Hci.Acl.Count != 0;
        WdfWaitLockRelease(Owner->Lock);
        if (Io.Write) BtifCompleteWrite(Io.Write, Status, Io.Written);
        if (Status != STATUS_SUCCESS) return Claimed;
        if (Events) BtifCompleteReads(Owner, HciPacketEvent);
        if (Acl) BtifCompleteReads(Owner, HciPacketAclData);
        if (!Io.More) return Claimed;
    }
    return Claimed;
}

VOID BtifRetryTimeout(WDFTIMER Timer)
{
    (void)BtifServiceLoop(BtifContext((WDFDEVICE)WdfTimerGetParentObject(Timer)), MTK_BTIF_LINE_NONE);
}

BOOLEAN BtifInterrupt(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    UNREFERENCED_PARAMETER(MessageId);
    BTIF_OWNER *Owner = BtifContext(WdfInterruptGetDevice(Interrupt));
    return BtifServiceLoop(Owner, BtifLineOf(Owner, Interrupt));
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

/* The stack must see packets in the order they arrived: one thread at a time
 * completes the reads of a type, and looks again before it leaves. */
static VOID BtifCompleteReads(BTIF_OWNER *Owner, UCHAR Type)
{
    const ULONG Index = Type == HciPacketAclData;
    const MTK_BT_HCI_QUEUE *Packets = Index ? &Owner->Hci.Acl : &Owner->Hci.Events;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (!Owner->Reading[Index]) {
        Owner->Reading[Index] = TRUE;
        while (Owner->VendorReady && !Owner->Faulted && Owner->Child && Packets->Count) {
            const BTIF_CHILD *Queues = BtifChildContext(Owner->Child);
            WDFREQUEST Request;
            PVOID Output;
            size_t Bytes;
            SIZE_T Returned = 0;
            if (WdfIoQueueRetrieveNextRequest(Index ? Queues->Acl : Queues->Events, &Request) != STATUS_SUCCESS)
                break;
            NTSTATUS Status = WdfRequestRetrieveOutputBuffer(Request, 1, &Output, &Bytes);
            if (NT_SUCCESS(Status))
                Status = MtkBtHciRead(&Owner->Hci, Owner->HciEpoch, Type, Output, Bytes, &Returned);
            WdfWaitLockRelease(Owner->Lock);
            WdfRequestCompleteWithInformation(Request, Status, Returned);
            WdfWaitLockAcquire(Owner->Lock, NULL);
        }
        Owner->Reading[Index] = FALSE;
    }
    WdfWaitLockRelease(Owner->Lock);
}

static VOID BtifCompleteWrite(WDFREQUEST Request, NTSTATUS Status, ULONG Written)
{
    // STP has queued the frame, but posting it to APDMA can still fail.
    if (Status != STATUS_SUCCESS) {
        WdfRequestCompleteWithInformation(Request, Status, 0);
        return;
    }
    PULONG Output;
    size_t Bytes;
    Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*Output), (PVOID *)&Output, &Bytes);
    if (NT_SUCCESS(Status)) *Output = Written;
    WdfRequestCompleteWithInformation(Request, Status, NT_SUCCESS(Status) ? sizeof(*Output) : 0);
}

/* The queue is sequential: it hands out a request only after the one before it
 * went on, so HCI packets keep the order in which the stack sent them. */
VOID BtifChildIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
                    size_t InputLength, ULONG Code)
{
    const BTIF_CHILD *Queues = BtifChildContext(WdfIoQueueGetDevice(Queue));
    BTIF_OWNER *Owner = BtifContext(WdfPdoGetParent(WdfIoQueueGetDevice(Queue)));
    PVOID Input = NULL, Output = NULL;
    size_t InputBytes = 0, OutputBytes = 0;
    SIZE_T Returned = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    if (InputLength) Status = WdfRequestRetrieveInputBuffer(Request, InputLength, &Input, &InputBytes);
    if (NT_SUCCESS(Status) && OutputLength)
        Status = WdfRequestRetrieveOutputBuffer(Request, OutputLength, &Output, &OutputBytes);
    if (NT_SUCCESS(Status)) Status = MtkBtBthxRequest(Code, Input, InputBytes, Output, OutputBytes, &Returned);
    if (Status != STATUS_PENDING) {
        WdfRequestCompleteWithInformation(Request, Status, Returned);
        return;
    }
    const BOOLEAN Write = Code == IOCTL_BTHX_WRITE_HCI;
    const UCHAR Type = Write ? 0 : *(const UCHAR *)Input;
    Status = WdfRequestForwardToIoQueue(Request, Write ? Queues->Writes :
                                        Type == HciPacketEvent ? Queues->Events : Queues->Acl);
    if (!NT_SUCCESS(Status)) {
        WdfRequestComplete(Request, Status);
        return;
    }
    // DMA mode has no TX doorbell: send now.
    if (Write) (void)BtifServiceLoop(Owner, MTK_BTIF_LINE_NONE);
    else BtifCompleteReads(Owner, Type);
}

/* MSDN "Bluetooth core driver layer": the stack initializes the radio again
 * after D3, once the transport is back. */
NTSTATUS BtifChildD0Entry(WDFDEVICE Child, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(PreviousState);
    BTIF_OWNER *Owner = BtifContext(WdfPdoGetParent(Child));
    LARGE_INTEGER Timeout = { .QuadPart = -10000LL * BTIF_START_WAIT_MS };
    // A timed-out wait means the transport never settled after S4 resume.
    // Failing D0 keeps the stack from initializing over a dead link and forcing
    // reset storms (audit 26); the end of the bring-up enumerates the radio again.
    const NTSTATUS Waited = KeWaitForSingleObject(&Owner->Settled, Executive, KernelMode, FALSE, &Timeout);
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (!Owner->Online || !Owner->VendorReady || Owner->Stopped || Owner->Removed) {
        // Settled also signals a failed bring-up. There is no BTHX
        // transport to attach until the vendor script completes.
        if (Waited == STATUS_TIMEOUT && !Owner->Stopped && !Owner->Removed)
            Owner->ChildLate = TRUE;
        WdfWaitLockRelease(Owner->Lock);
        return STATUS_DEVICE_NOT_READY;
    }
    Owner->Child = Child;
    MtkBtHciFlush(&Owner->Hci);
    WdfWaitLockRelease(Owner->Lock);
    return STATUS_SUCCESS;
}

NTSTATUS BtifChildD0Exit(WDFDEVICE Child, WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);
    BTIF_OWNER *Owner = BtifContext(WdfPdoGetParent(Child));
    WdfWaitLockAcquire(Owner->Lock, NULL);
    if (Owner->Child == Child) Owner->Child = NULL;
    WdfWaitLockRelease(Owner->Lock);
    return STATUS_SUCCESS;
}

/* The stack resets a radio that does not answer. It leaves its bus at once, and
 * the next successful bring-up enumerates it again. */
NTSTATUS BtifChildReset(PVOID Context, DEVICE_RESET_TYPE Type, ULONG Flags, PVOID Parameters)
{
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Parameters);
    WDFDEVICE Device = WdfPdoGetParent((WDFDEVICE)Context);
    BTIF_OWNER *Owner = BtifContext(Device);
    if (Type != PlatformLevelDeviceReset) return STATUS_NOT_SUPPORTED;
    WdfWaitLockAcquire(Owner->Lock, NULL);
    // Another child, or none, means that this radio already went.
    const BOOLEAN Current = Owner->Child == Context;
    if (Current) InterlockedExchange(&Owner->ResetRequested, BTIF_RESET_HOST);
    WdfWaitLockRelease(Owner->Lock);
    if (Current) {
        (void)BtifReportChild(Device, FALSE);
        (void)KeSetEvent(&Owner->Work, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS BtifCreateChildDevice(PWDFDEVICE_INIT Init)
{
    static const WCHAR HardwareIdBuffer[] = L"MTKBTHX\\HCI";
    static const WCHAR CompatibleIdBuffer[] = L"MS_BTHX_BTHMINI";
    static const WCHAR InstanceIdBuffer[] = L"0";
    // The radio is part of the SoC: the internal container ID keeps the
    // Bluetooth radio grouped with the computer instead of an external device.
    static const WCHAR ContainerIdBuffer[] = L"{00000000-0000-0000-ffff-ffffffffffff}";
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
    if (!NT_SUCCESS(Status)) return Status;

    WDF_PNPPOWER_EVENT_CALLBACKS Callbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Callbacks);
    Callbacks.EvtDeviceD0Entry = BtifChildD0Entry;
    Callbacks.EvtDeviceD0Exit = BtifChildD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Callbacks);
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, BTIF_CHILD);
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Attributes.SynchronizationScope = WdfSynchronizationScopeNone;
    WDFDEVICE Child;
    Status = WdfDeviceCreate(&Init, &Attributes, &Child);
    if (!NT_SUCCESS(Status)) return Status;

    WDF_DEVICE_PNP_CAPABILITIES Pnp;
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&Pnp);
    Pnp.Removable = WdfFalse;
    Pnp.SurpriseRemovalOK = WdfTrue;
    Pnp.Address = 0;
    Pnp.UINumber = 0;
    WdfDeviceSetPnpCapabilities(Child, &Pnp);
    WDF_DEVICE_POWER_CAPABILITIES Power;
    WDF_DEVICE_POWER_CAPABILITIES_INIT(&Power);
    Power.DeviceD1 = Power.DeviceD2 = WdfFalse;
    Power.WakeFromD0 = Power.WakeFromD1 = Power.WakeFromD2 = Power.WakeFromD3 = WdfFalse;
    Power.DeviceState[PowerSystemWorking] = PowerDeviceD0;
    for (ULONG State = PowerSystemSleeping1; State <= PowerSystemShutdown; ++State)
        Power.DeviceState[State] = PowerDeviceD3;
    WdfDeviceSetPowerCapabilities(Child, &Power);

    // The version 1 part, which every caller knows. The caller holds the stack,
    // so the interface needs no reference count.
    DEVICE_RESET_INTERFACE_STANDARD Reset = {
        .Size = FIELD_OFFSET(DEVICE_RESET_INTERFACE_STANDARD, QueryBusSpecificResetInfo),
        .Version = DEVICE_RESET_INTERFACE_VERSION_1,
        .Context = Child,
        .InterfaceReference = WdfDeviceInterfaceReferenceNoOp,
        .InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp,
        .DeviceReset = BtifChildReset,
        .SupportedResetTypes = 1UL << PlatformLevelDeviceReset
    };
    WDF_QUERY_INTERFACE_CONFIG Query;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&Query, (PINTERFACE)&Reset, &GUID_DEVICE_RESET_INTERFACE_STANDARD, NULL);
    Status = WdfDeviceAddQueryInterface(Child, &Query);
    if (!NT_SUCCESS(Status)) return Status;

    // Not power managed: BthMini asks for the version and the capabilities
    // before the child enters D0.
    BTIF_CHILD *Queues = BtifChildContext(Child);
    WDF_IO_QUEUE_CONFIG Queue;
    WDF_IO_QUEUE_CONFIG_INIT(&Queue, WdfIoQueueDispatchManual);
    Queue.PowerManaged = WdfFalse;
    Status = WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Queues->Events);
    if (NT_SUCCESS(Status)) Status = WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Queues->Acl);
    if (NT_SUCCESS(Status)) Status = WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Queues->Writes);
    if (!NT_SUCCESS(Status)) return Status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchSequential);
    Queue.PowerManaged = WdfFalse;
    Queue.EvtIoDeviceControl = BtifChildIoctl;
    return WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

NTSTATUS BtifCreateChild(WDFCHILDLIST List, PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER Description,
                         PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Description);
    // The framework deletes the device of a failed creation.
    NTSTATUS Status = BtifCreateChildDevice(Init);
    if (!NT_SUCCESS(Status)) BtifRecordStart(WdfChildListGetDevice(List), MtkBtifStageChild, Status, 0);
    return Status;
}

/* Called at PASSIVE_LEVEL with the lock held. Never sleep under it.
 * Wake the normal service timer. A suspended radio can make the sample
 * unavailable without resetting the shared transport. */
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
        if (BtifNowMs() - Started >= MTK_WMT_FULL_CONTROL_TIMEOUT_MS) return STATUS_IO_TIMEOUT;
        // Do not keep pushing the same pending timer back one millisecond.
        if (!Owner->ThermalSent && !Kicked) {
            BtifWakeSharedRadio(Owner->RetryTimer);
            Kicked = TRUE;
        }
        WdfWaitLockRelease(Owner->Lock);
        LARGE_INTEGER Delay = { .QuadPart = -10000 };
        NTSTATUS Wait = T70DelayThread(KernelMode, FALSE, &Delay);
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
        if (BtifThermalLive(Owner)) {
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

VOID BtifThermalIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
                      size_t InputLength, ULONG Code)
{
    PVOID Output;
    size_t OutputBytes;
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    if (Code == IOCTL_MTK_BTIF_TEMPERATURE && !InputLength && OutputLength == sizeof(LONG) &&
        WdfRequestGetRequestorMode(Request) == KernelMode && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LONG), &Output, &OutputBytes);
        if (Status == STATUS_SUCCESS)
            Status = BtifReadTemperature(BtifContext(WdfIoQueueGetDevice(Queue)), Output);
    }
    WdfRequestCompleteWithInformation(Request, Status, Status == STATUS_SUCCESS ? sizeof(LONG) : 0);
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
    // One child, so the description needs nothing but its header.
    WDF_CHILD_LIST_CONFIG Children;
    WDF_CHILD_LIST_CONFIG_INIT(&Children, sizeof(WDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER), BtifCreateChild);
    WdfFdoInitSetDefaultChildListConfig(Init, &Children, WDF_NO_OBJECT_ATTRIBUTES);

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
    Owner->Stopped = TRUE;
    KeInitializeSpinLock(&Owner->RetryTimerLock);
    KeInitializeEvent(&Owner->Work, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Owner->Settled, NotificationEvent, FALSE);
    KeInitializeEvent(&Owner->ControlProgress, SynchronizationEvent, FALSE);
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfWaitLockCreate(&Attributes, &Owner->Lock);
    if (Status == STATUS_SUCCESS) Status = WdfWaitLockCreate(&Attributes, &Owner->StartLock);
    if (Status != STATUS_SUCCESS) {
        return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    }
    WDF_TIMER_CONFIG Timer;
    WDF_TIMER_CONFIG_INIT(&Timer, BtifRetryTimeout);
    Timer.UseHighResolutionTimer = WdfTrue; // 1 ms retries; idle while nothing is due
    Timer.AutomaticSerialization = FALSE;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfTimerCreate(&Timer, &Attributes, &Owner->RetryTimer);
    if (Status != STATUS_SUCCESS) return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    const MTK_BTIF_IO Io = {Owner, BtifRead, BtifCoreWrite, BtifBarrier};
    Status = BtifCoreStatus(MtkBtifInit(&Owner->Fifo, &Io));
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    Status = WdfDeviceCreateDeviceInterface(Device, &MtkBtifTemperatureInterface, NULL);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(Status));
    WDF_IO_QUEUE_CONFIG Queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchParallel);
    Queue.PowerManaged = WdfFalse;
    Queue.EvtIoDeviceControl = BtifThermalIoctl;
    return (NTSTATUS)T70_TRACE_RESULT(ExactStatus(WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES,
                                                                   WDF_NO_HANDLE)));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Path)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    WDF_DRIVER_CONFIG_INIT(&Config, BtifDeviceAdd);
    return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
