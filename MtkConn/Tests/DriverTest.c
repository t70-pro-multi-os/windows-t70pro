// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "../ScoCvsd.h"
#include <ntddk.h>

typedef const char *PCSTR;
typedef KEVENT *PKEVENT;

static void EncodeDuringDriverTest(MTK_HFP_CVSD_ENCODER *, const int16_t *, uint8_t *, size_t);
#define MtkHfpCvsdEncode EncodeDuringDriverTest
#define STATUS_NOT_FOUND ((NTSTATUS)0xC0000225L)
#define RtlEqualMemory(A,B,N) (memcmp((A),(B),(N)) == 0)
#include "../Driver.c"

VOID MtkPmicClientAttach(PDRIVER_OBJECT Driver) { (void)Driver; }
VOID MtkPmicClientDetach(VOID) {}


static unsigned NvramReads;
static MTK_CONN_RADIO_NVRAM_INTERFACE NvramInterface;

NTSTATUS MtkNvReadRadioRecords(MTK_NV_RADIO_DATA *Data)
{
    if (++NvramReads == 1)
        return STATUS_DEVICE_NOT_READY;
    Data->WlanStatus = STATUS_SUCCESS;
    Data->BtStatus = STATUS_NOT_SUPPORTED;
    memset(Data->Wlan, 0x5a, sizeof(Data->Wlan));
    return STATUS_SUCCESS;
}

#undef MtkHfpCvsdEncode

typedef struct {
    ULONG Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR Descriptors[6];
} RESOURCE_LIST;

typedef struct {
    BOOLEAN Created, Open;
    CONN_PROVIDER Index;
    unsigned References;
    WDF_IO_TARGET_OPEN_PARAMS Callbacks;
} TARGET;

static CONN_DRIVER DriverState;
static CONN_DEVICE DeviceState[2];
static WDF_DRIVER_CONFIG DriverCallbacks;
static WDF_PNPPOWER_EVENT_CALLBACKS PowerCallbacks;
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS *Preprocess;
static TARGET Targets[ConnProviderCount];
static unsigned Pdos[5], PdoRefs[5], InterfaceRefs[ConnProviderCount];
static unsigned DriverObject, Init, Lock, WlanStopLock, NvramLock;
static unsigned Invalidations, Failures, Starts, Stops, Releases, Loads, Frees;
static BOOLEAN ReadyTimerArmed, ReadyLink;
static BOOLEAN LegacySpm;
static ULONGLONG DirectBase;
static BOOLEAN NoGpio, DuplicateSoc, FailGpioQuery, FailFirmware, FailStop, FailScoInterruptCreate;
static BOOLEAN LateLnaAvailable, LoseProviderDuringLnaQuery;
static unsigned LateLnaQueries, LateLnaAttaches;
static NTSTATUS StartStatus;
static BOOLEAN TestPmicAcquireFailure, TestDirtyPmic, TestPmicBusyNotRun;
static BOOLEAN FailRelationsAllocation;
static unsigned ScoInterruptLockDepth;
static ULONG Reset;
static MTK_CONN_BTIF_INTERFACE BtifInterface;
static unsigned BtifRefs, BtifEnables, BtifRestores, BtifVisits;
static BOOLEAN BtifPublished, FailBtifEnable, FailBtifRestore;
static unsigned PdmaForced, PdmaReleased, EfuseEnds, ResetCalls;
static UCHAR RaisedIrql;
static ULONG Aperture[0x100000U / sizeof(ULONG)];
static UCHAR Emi[MTK_CONN_EMI_SIZE], Rom;
static WDF_INTERRUPT_CONFIG ScoInterruptConfig;
static WDFINTERRUPT ScoInterruptHandle;
static WDF_INTERRUPT_CONFIG WakeInterruptConfig;
static WDFINTERRUPT WakeInterruptHandle;
static unsigned ScoInterruptCreates,ScoMmioReads,ScoMmioWrites;
static unsigned WakeInterruptCreates,WakeMmioWrites,WakeCalls,WakeSpinDepth;
static BOOLEAN FailWakeInterruptCreate;
static ULONG InfraScoMask;
static unsigned InfraMaps,InfraUnmaps,InfraReads,InfraWrites;
static BOOLEAN FailInfraMap;
// Hardware that ignores an acknowledgement or a gate write.
static ULONG ScoStickyBits;
static BOOLEAN InfraWriteIgnored;
static KINTERRUPT WlanInterruptObject;
static MTK_CONN_WLAN_INTERFACE WlanInterface;
static MTK_CONN_WLAN_RECOVERY_INTERFACE WlanRecovery;
static MTK_CONN_SCO_INTERFACE ScoInterface;
static MTK_CONN_SCO_PCM_INTERFACE ScoPcmInterface;
static MTK_CONN_SCO_PCM_INTERFACE_V2 ScoPcmV2;
static BOOLEAN InterruptWhileEncoding;
static unsigned ScoSramReads16, ScoSramReads32, ScoSramWrites16, ScoSramWrites32;
static unsigned WlanInterruptCreates, WlanMmioReads, WlanMmioWrites;
static BOOLEAN FailWlanInterruptCreate, WlanConnected;
#define WLAN_STATUS ((volatile ULONG *)(Aperture + CONN_WLAN_INT_STATUS_OFFSET / sizeof(ULONG)))
#define WLAN_MASK ((volatile ULONG *)(Aperture + CONN_WLAN_INT_MASK_OFFSET / sizeof(ULONG)))
#define BGF_WAKE_ACK ((volatile ULONG *)(Aperture + CONN_BGF_WAKE_ACK_OFFSET / sizeof(ULONG)))
// WPDMA_INT_STA bits a write-1-to-clear leaves set: bit 29 follows
// MCU2HOST_SW_INT_STA, which only the WLAN client clears.
static ULONG WlanStickyStatus;
// The interrupt-time view of every BGF wake write: CONN must be up.
static BOOLEAN WakeConnUp;

static RESOURCE_LIST Raw = {6, {
    {.Type = CmResourceTypeMemory, .u.Memory = {{0x18000000}, 0x100000}},
    {.Type = CmResourceTypeMemory, .u.Memory = {{0x10007018}, 4}},
    {.Type = CmResourceTypeInterrupt, .ShareDisposition = CmResourceShareDeviceExclusive,
     .u.Interrupt = {439, 439, 1}},
    {.Type = CmResourceTypeInterrupt, .ShareDisposition = CmResourceShareDeviceExclusive,
     .u.Interrupt = {.Level = 5, .Vector = 441, .Affinity = 1}},
    {.Type = CmResourceTypeMemory, .Flags = CM_RESOURCE_MEMORY_READ_ONLY,
     .u.Memory = {{0x43f7f1c0}, 0x40}},
    {.Type = CmResourceTypeInterrupt, .ShareDisposition = CmResourceShareDeviceExclusive,
     .u.Interrupt = {.Level = 5, .Vector = 442, .Affinity = 1}}
}};
static BOOLEAN FailEmiHandoff;
static unsigned EmiHandoffReads;

/* Device Parameters per PDO. The simulated lazy writer may have left the
 * last completed start on disk or written the stage before a reset. */
typedef struct {
    BOOLEAN Recorded;
    ULONG Record[3], DurableRecord[3], Interrupted, PmicRecord[4], FailureRecord[2], WlanEmiStatus, MdDirect;
    ULONG LeaseRecord[6];
    ULONG ResetRecord[2];
    unsigned Writes;
} KEY_STATE;
static KEY_STATE Keys[2];
static unsigned KeyOpens, KeyCloses;
static BOOLEAN KeyFail, SetFail, BootDiagnostics = TRUE;
static char Fdo;
/* Simulated reset once stage CrashAt is recorded, with or without that state on disk. */
static ULONG CrashAt;
static BOOLEAN Crashed, CrashWritten;
static ULONG CrashRecord[3];
/* Running stage recorded before each hardware or provider step while Track is set. */
static BOOLEAN Track;
static ULONG Seen[64];
static unsigned SeenCount;
/* Mocked MtkConnStart: report stages up to StartLast, then fail with StartStatus. */
static ULONG StartLast = MtkConnStageCheck;
#define START_ADIE 0x6635U
static BOOLEAN StartSawCleared;
static POWER_ACTION SystemAction;
static BOOLEAN WakeIsr(VOID);

PVOID TestWdfContext(WDFOBJECT Object) { return Object; }
UCHAR KeGetCurrentIrql(VOID) { return RaisedIrql; }
POWER_ACTION WdfDeviceGetSystemPowerAction(WDFDEVICE Device)
{
    assert(Device == &DeviceState[0]);
    return SystemAction;
}

/* The running stage a reset would leave, 0 with none running. */
static ULONG Running(const ULONG *Record)
{
    if (Record[1] != (ULONG)STATUS_PENDING) return 0;
    return Record[0] == MtkConnStageStop ? Record[0] | (Record[2] << 16) : Record[0];
}

static VOID Observe(VOID)
{
    if (Track) {
        assert(SeenCount < RTL_NUMBER_OF(Seen));
        Seen[SeenCount++] = Running(Keys[0].Record);
    }
}

VOID KeInitializeEvent(KEVENT *Event, int Type, BOOLEAN State)
{
    assert(Type == NotificationEvent);
    Event->Signaled = State;
}

LONG KeSetEvent(KEVENT *Event, LONG Increment, BOOLEAN Wait)
{
    LONG Previous = Event->Signaled;
    assert(!Increment && !Wait);
    Event->Signaled = 1;
    return Previous;
}

VOID KeClearEvent(KEVENT *Event) { Event->Signaled = 0; }
LONG KeReadStateEvent(KEVENT *Event) { return Event->Signaled; }

/* A waiter holds no lock. WmtWait runs what another thread does meanwhile. */
static VOID (*WmtWait)(VOID);
static unsigned WmtWaits;
NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, LARGE_INTEGER *Timeout)
{
    KEVENT *Event = Object;
    assert(!RaisedIrql && Reason == Executive && Mode == KernelMode && !Alertable && !Lock && !WlanStopLock);
    if (Event == &DeviceState[0].WmtReady) {
        assert(Timeout && Timeout->QuadPart == -18500LL * 10000);
        if (!Event->Signaled) {
            ++WmtWaits;
            if (WmtWait) WmtWait();
        }
    } else {
        assert(Event == &DeviceState[0].StartDone && !Timeout);
        if (!Event->Signaled) {
            ReadyTimerArmed = FALSE;
            ConnPrmReadyTimer(DeviceState[0].PrmTimer);
        }
        assert(Event->Signaled);
    }
    return Event->Signaled ? STATUS_SUCCESS : (NTSTATUS)0x102;
}

LONG InterlockedExchange(volatile LONG *Target,LONG Exchange)
{
    LONG Previous=*Target;*Target=Exchange;return Previous;
}

LONG InterlockedOr(volatile LONG *Target, LONG Mask)
{
    LONG Previous = *Target;
    *Target |= Mask;
    return Previous;
}

LONG InterlockedCompareExchange(volatile LONG *Target,LONG Exchange,LONG Comparand)
{
    LONG Previous=*Target;if(Previous==Comparand)*Target=Exchange;return Previous;
}

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Start, SIZE_T Bytes, ULONG Protect)
{
    assert(Start.QuadPart == 0x10001f00LL && Bytes == sizeof(ULONG) &&
           Protect == (PAGE_READWRITE | PAGE_NOCACHE) && !Lock && InfraMaps == InfraUnmaps);
    Observe();
    if (FailInfraMap) return NULL;
    ++InfraMaps;
    return &InfraScoMask;
}

VOID MmUnmapIoSpace(PVOID Address, SIZE_T Bytes)
{
    assert(Address == &InfraScoMask && Bytes == sizeof(ULONG) && !Lock && InfraUnmaps < InfraMaps);
    ++InfraUnmaps;
}

static BOOLEAN IsScoSram(const volatile void *Address, SIZE_T Width)
{
    uintptr_t Offset = (uintptr_t)Address - (uintptr_t)Aperture;
    return Offset >= CONN_SCO_SRAM_START && Offset <= CONN_SCO_SRAM_END - Width;
}

USHORT READ_REGISTER_USHORT(volatile USHORT *Address)
{
    assert(RaisedIrql > DISPATCH_LEVEL && IsScoSram(Address, sizeof(*Address)));
    ScoSramReads16++;
    USHORT Value;
    memcpy(&Value, (const void *)Address, sizeof(Value));
    return Value;
}

VOID WRITE_REGISTER_USHORT(volatile USHORT *Address, USHORT Value)
{
    assert(RaisedIrql > DISPATCH_LEVEL && IsScoSram(Address, sizeof(*Address)));
    ScoSramWrites16++;
    memcpy((void *)Address, &Value, sizeof(Value));
}

ULONG READ_REGISTER_ULONG(volatile ULONG *Address)
{
    if (Address == WLAN_STATUS || Address == WLAN_MASK) {
        assert(WlanConnected && RaisedIrql > DISPATCH_LEVEL);
        WlanMmioReads++;
        return *Address;
    }
    if (Address == &InfraScoMask) {
        assert(InfraMaps == InfraUnmaps + 1);
        InfraReads++;
        return *Address;
    }
    if (IsScoSram(Address, sizeof(*Address))) {
        assert(RaisedIrql > DISPATCH_LEVEL);
        ScoSramReads32++;
        return *Address;
    }
    assert(Address >= (volatile ULONG *)(Aperture + CONN_SCO_REGISTER_FIRST / sizeof(ULONG)) &&
           Address <= (volatile ULONG *)(Aperture + CONN_SCO_CONTROL_OFFSET / sizeof(ULONG)));
    ScoMmioReads++;
    return *Address;
}

VOID WRITE_REGISTER_ULONG(volatile ULONG *Address, ULONG Value)
{
    if (Address == WLAN_STATUS) {
        assert(WlanConnected && RaisedIrql > DISPATCH_LEVEL);
        WlanMmioWrites++;
        *Address &= ~(Value & ~WlanStickyStatus); // write-1-to-clear; level bits stay
        return;
    }
    if (Address == WLAN_MASK) {
        // The ISR only ever masks; the client re-arms through its own lease.
        assert(WlanConnected && RaisedIrql > DISPATCH_LEVEL && !Value);
        WlanMmioWrites++;
        *Address = Value;
        return;
    }
    if (Address == &InfraScoMask) {
        assert(InfraMaps == InfraUnmaps + 1);
        InfraWrites++;
        if (!InfraWriteIgnored) *Address = Value;
        return;
    }
    if (Address == BGF_WAKE_ACK) {
        assert(RaisedIrql > DISPATCH_LEVEL && Value == 1);
        // Only a started, not yet stopped CONN is written.
        assert(WakeConnUp && DriverState.Hardware.Emi && DriverState.Hardware.Window == (PUCHAR)Aperture);
        WakeMmioWrites++;
        *Address = Value;
        return;
    }
    if (IsScoSram(Address, sizeof(*Address))) {
        assert(RaisedIrql > DISPATCH_LEVEL);
        ScoSramWrites32++;
        *Address = Value;
        return;
    }
    assert(Address == (volatile ULONG *)(Aperture + CONN_SCO_CONTROL_OFFSET / sizeof(ULONG)));
    ScoMmioWrites++;
    *Address = Value | ScoStickyBits;
}

VOID KeMemoryBarrier(VOID) { }

VOID WdfInterruptAcquireLock(WDFINTERRUPT Interrupt)
{
    assert((Interrupt == ScoInterruptHandle || Interrupt == WakeInterruptHandle) && !ScoInterruptLockDepth);
    ++ScoInterruptLockDepth;
}

VOID WdfInterruptReleaseLock(WDFINTERRUPT Interrupt)
{
    assert((Interrupt == ScoInterruptHandle || Interrupt == WakeInterruptHandle) && ScoInterruptLockDepth == 1);
    --ScoInterruptLockDepth;
}

VOID KeInitializeDpc(PKDPC Dpc, KDEFERRED_ROUTINE *Callback, PVOID Context)
{
    assert(Context == &DeviceState[0] &&
           ((Dpc == &DeviceState[0].WlanDpc && Callback == ConnWlanDpc) ||
            (Dpc == &DeviceState[0].RadioWakeDpc && Callback == ConnRadioWakeDpc)));
    *Dpc = (KDPC){Callback, Context, FALSE};
}

VOID KeInitializeSpinLock(KSPIN_LOCK *Spin)
{
    assert(Spin == &DeviceState[0].RadioWakeLock);
    *Spin = 0;
}

VOID KeAcquireSpinLock(KSPIN_LOCK *Spin, KIRQL *Old)
{
    assert(Spin == &DeviceState[0].RadioWakeLock && Old && !WakeSpinDepth);
    *Old = RaisedIrql;
    RaisedIrql = DISPATCH_LEVEL;
    WakeSpinDepth = 1;
}

VOID KeReleaseSpinLock(KSPIN_LOCK *Spin, KIRQL Old)
{
    assert(Spin == &DeviceState[0].RadioWakeLock && WakeSpinDepth);
    WakeSpinDepth = 0;
    RaisedIrql = Old;
}

BOOLEAN KeInsertQueueDpc(PKDPC Dpc, PVOID Argument1, PVOID Argument2)
{
    assert((Dpc == &DeviceState[0].WlanDpc || Dpc == &DeviceState[0].RadioWakeDpc) &&
           RaisedIrql > DISPATCH_LEVEL &&
           !Argument1 && !Argument2);
    BOOLEAN NewlyQueued = !Dpc->Queued;
    Dpc->Queued = TRUE;
    return NewlyQueued;
}

static VOID RunWlanDpc(VOID)
{
    PKDPC Dpc = &DeviceState[0].WlanDpc;
    if (Dpc->Queued) {
        Dpc->Queued = FALSE;
        RaisedIrql = DISPATCH_LEVEL;
        Dpc->Callback(Dpc, Dpc->Context, NULL, NULL);
        RaisedIrql = PASSIVE_LEVEL;
    }
}

static VOID RunWakeDpc(VOID)
{
    PKDPC Dpc = &DeviceState[0].RadioWakeDpc;
    if (Dpc->Queued) {
        Dpc->Queued = FALSE;
        RaisedIrql = DISPATCH_LEVEL;
        Dpc->Callback(Dpc, Dpc->Context, NULL, NULL);
        RaisedIrql = PASSIVE_LEVEL;
    }
}

VOID KeFlushQueuedDpcs(VOID)
{
    assert(!RaisedIrql && !WlanConnected);
    RunWlanDpc();
    RunWakeDpc();
}

NTSTATUS IoConnectInterruptEx(IO_CONNECT_INTERRUPT_PARAMETERS *Connect)
{
    assert(Connect->Version == CONNECT_FULLY_SPECIFIED && Lock && !RaisedIrql && !WlanConnected);
    assert(Connect->FullySpecified.PhysicalDeviceObject == &Pdos[0] &&
           Connect->FullySpecified.InterruptObject == &DeviceState[0].WlanInterrupt &&
           Connect->FullySpecified.ServiceRoutine == ConnWlanInterrupt &&
           Connect->FullySpecified.ServiceContext == &DeviceState[0] &&
           Connect->FullySpecified.Vector == 441 && Connect->FullySpecified.Irql == 5 &&
           Connect->FullySpecified.SynchronizeIrql == 5 &&
           Connect->FullySpecified.ProcessorEnableMask == 1 &&
           Connect->FullySpecified.InterruptMode == LevelSensitive);
    ++WlanInterruptCreates;
    if (FailWlanInterruptCreate) return STATUS_INSUFFICIENT_RESOURCES;
    *Connect->FullySpecified.InterruptObject = &WlanInterruptObject;
    WlanConnected = TRUE;
    return STATUS_SUCCESS;
}

VOID IoDisconnectInterruptEx(IO_DISCONNECT_INTERRUPT_PARAMETERS *Disconnect)
{
    assert(Disconnect->Version == CONNECT_FULLY_SPECIFIED && Lock && !RaisedIrql &&
           WlanConnected && Disconnect->ConnectionContext.InterruptObject == &WlanInterruptObject);
    WlanConnected = FALSE;
}

VOID IoCompleteRequest(PIRP Irp, KPRIORITY PriorityBoost)
{
    (void)PriorityBoost;
    assert(Irp && !Irp->Completed);
    Irp->Completed = 1;
}

WDFDEVICE WdfInterruptGetDevice(WDFINTERRUPT Interrupt)
{
    assert(Interrupt && (Interrupt == ScoInterruptHandle || Interrupt == WakeInterruptHandle));
    return &DeviceState[0];
}

NTSTATUS WdfInterruptCreate(WDFDEVICE Device, WDF_INTERRUPT_CONFIG *Config,
                            WDF_OBJECT_ATTRIBUTES *Attributes, WDFINTERRUPT *Result)
{
    assert(Device == &DeviceState[0] && !Attributes && Config && Result && !Lock);
    assert(Config->InterruptRaw && Config->InterruptTranslated && !Config->PassiveHandling);
    if (Config->InterruptRaw->u.Interrupt.Vector == 442) {
        assert(Config->EvtInterruptIsr == ConnWakeInterrupt &&
               Config->InterruptTranslated->u.Interrupt.Vector == 442);
        ++WakeInterruptCreates;
        if (FailWakeInterruptCreate) return STATUS_INSUFFICIENT_RESOURCES;
        WakeInterruptConfig = *Config;
        WakeInterruptHandle = &WakeInterruptConfig;
        *Result = WakeInterruptHandle;
        return STATUS_SUCCESS;
    }
    Observe();
    assert(Config->EvtInterruptIsr == ConnScoInterrupt);
    assert(Config->InterruptRaw->u.Interrupt.Vector == 439 &&
           Config->InterruptTranslated->u.Interrupt.Vector == 439);
    ++ScoInterruptCreates;
    if (FailScoInterruptCreate) return STATUS_INSUFFICIENT_RESOURCES;
    ScoInterruptConfig = *Config;
    ScoInterruptHandle = &ScoInterruptConfig;
    *Result = ScoInterruptHandle;
    return STATUS_SUCCESS;
}

VOID WdfObjectReference(WDFOBJECT Object)
{
    if (Object == &Targets[ConnGpio]) {
        assert(Lock == 1 && Targets[ConnGpio].Open);
        ++Targets[ConnGpio].References;
        return;
    }
    assert(Object == &DeviceState[0] && !Lock);
    ++BtifRefs;
}

VOID WdfObjectDereference(WDFOBJECT Object)
{
    if (Object == &Targets[ConnGpio]) {
        assert(!Lock && Targets[ConnGpio].References);
        --Targets[ConnGpio].References;
        return;
    }
    assert(Object == &DeviceState[0] && BtifRefs && !Lock);
    --BtifRefs;
}

NTSTATUS WdfDeviceAddQueryInterface(WDFDEVICE Device, WDF_QUERY_INTERFACE_CONFIG *Query)
{
    assert(Device == &DeviceState[0] && !BtifPublished && !Lock);
    assert(Query->Interface->Context == Device);
    if (!memcmp(Query->InterfaceType, &GUID_MTK_CONN_RADIO_NVRAM_INTERFACE, sizeof(GUID))) {
        assert(BtifInterface.Acquire && Query->Interface->Size == sizeof(NvramInterface) &&
               Query->Interface->Version == MTK_CONN_RADIO_NVRAM_VERSION);
        memcpy(&NvramInterface, Query->Interface, sizeof(NvramInterface));
        return STATUS_SUCCESS;
    }
    if (!memcmp(Query->InterfaceType, &GUID_MTK_CONN_WLAN_INTERFACE_V2, sizeof(GUID))) {
        assert(BtifInterface.Acquire && Query->Interface->Size == sizeof(WlanInterface) &&
               Query->Interface->Version == MTK_CONN_WLAN_INTERFACE_VERSION);
        memcpy(&WlanInterface, Query->Interface, sizeof(WlanInterface));
        return STATUS_SUCCESS;
    }
    if (!memcmp(Query->InterfaceType, &GUID_MTK_CONN_WLAN_RECOVERY_INTERFACE, sizeof(GUID))) {
        assert(Query->Interface->Size == sizeof(WlanRecovery) &&
               Query->Interface->Version == MTK_CONN_WLAN_RECOVERY_VERSION);
        memcpy(&WlanRecovery, Query->Interface, sizeof(WlanRecovery));
        assert(WlanRecovery.AcquireWhenReady && WlanRecovery.CancelReady);
        return STATUS_SUCCESS;
    }
    if (!memcmp(Query->InterfaceType, &GUID_MTK_CONN_WLAN_FIRMWARE_INTERFACE, sizeof(GUID))) {
        const MTK_CONN_WLAN_FIRMWARE_INTERFACE *Firmware = (const void *)Query->Interface;
        assert(Firmware->Header.Size == sizeof(*Firmware) &&
               Firmware->Header.Version == MTK_CONN_WLAN_FIRMWARE_VERSION && Firmware->GetImage);
        return STATUS_SUCCESS;
    }
    if (!memcmp(Query->InterfaceType, &GUID_MTK_CONN_SCO_INTERFACE_V1, sizeof(GUID))) {
        assert(WlanInterface.Acquire && Query->Interface->Size == sizeof(ScoInterface) &&
               Query->Interface->Version == MTK_CONN_SCO_INTERFACE_VERSION);
        memcpy(&ScoInterface, Query->Interface, sizeof(ScoInterface));
        assert(ScoInterface.Acquire && ScoInterface.QueueTx && ScoInterface.ReadRx && ScoInterface.Release);
        return STATUS_SUCCESS;
    }
    if (!memcmp(Query->InterfaceType, &GUID_MTK_CONN_SCO_PCM_INTERFACE_V1, sizeof(GUID))) {
        assert(ScoInterface.Acquire && Query->Interface->Size == sizeof(ScoPcmInterface) &&
               Query->Interface->Version == MTK_CONN_SCO_PCM_INTERFACE_VERSION);
        memcpy(&ScoPcmInterface, Query->Interface, sizeof(ScoPcmInterface));
        assert(ScoPcmInterface.Acquire && ScoPcmInterface.QueueTx &&
               ScoPcmInterface.ReadRx && ScoPcmInterface.Release);
        return STATUS_SUCCESS;
    }
    if (!memcmp(Query->InterfaceType, &GUID_MTK_CONN_SCO_PCM_INTERFACE_V2, sizeof(GUID))) {
        assert(ScoPcmInterface.Acquire && Query->Interface->Size == sizeof(ScoPcmV2) &&
               Query->Interface->Version == MTK_CONN_SCO_PCM_INTERFACE_VERSION_2);
        memcpy(&ScoPcmV2, Query->Interface, sizeof(ScoPcmV2));
        assert(ScoPcmV2.V1.Acquire == ScoPcmInterface.Acquire &&
               ScoPcmV2.V1.QueueTx == ScoPcmInterface.QueueTx &&
               ScoPcmV2.V1.ReadRx == ScoPcmInterface.ReadRx &&
               ScoPcmV2.V1.Release == ScoPcmInterface.Release &&
               ScoPcmV2.GetTxProgress && ScoPcmV2.ResetDirections);
        return STATUS_SUCCESS;
    }
    assert(!BtifInterface.Acquire &&
           memcmp(Query->InterfaceType, &GUID_MTK_CONN_BTIF_INTERFACE, sizeof(GUID)) == 0);
    assert(Query->Interface->Size == sizeof(BtifInterface) &&
           Query->Interface->Version == MTK_CONN_BTIF_INTERFACE_VERSION);
    memcpy(&BtifInterface, Query->Interface, sizeof(BtifInterface));
    assert(BtifInterface.Acquire && BtifInterface.Access && BtifInterface.Release &&
           BtifInterface.ClaimSession && BtifInterface.GetAdie && BtifInterface.WmtReady &&
           BtifInterface.BindRadio);
    return STATUS_SUCCESS;
}

static LONGLONG LastTimerDue;
static ULONG AcpiReadyMask, AcpiAttempts, AcpiRegStatus;
static NTSTATUS AcpiPublishStatus;
static BOOLEAN CancelDuringAcpi, WmtDuringAcpi;
static VOID WmtDone(VOID);
static BOOLEAN TestWlanFirmwareReady;
static NTSTATUS ProbePrm = STATUS_SUCCESS;
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *Conf, WDF_OBJECT_ATTRIBUTES *Attr, WDFTIMER *Timer)
{
    assert(Conf->Callback == ConnPrmReadyTimer && !Conf->AutomaticSerialization);
    assert(Attr->ParentObject == &DeviceState[0] && Attr->ExecutionLevel == WdfExecutionLevelPassive);
    *Timer = Attr->ParentObject;
    return STATUS_SUCCESS;
}
BOOLEAN WdfTimerStart(WDFTIMER Timer, LONGLONG Due)
{
    assert(Timer == &DeviceState[0] && Due < 0);
    BOOLEAN Old = ReadyTimerArmed;
    LastTimerDue = Due;
    ReadyTimerArmed = TRUE;
    return Old;
}
BOOLEAN WdfTimerStop(WDFTIMER Timer, BOOLEAN Wait)
{
    assert(Timer == &DeviceState[0] && Wait && !Lock);
    BOOLEAN Old = ReadyTimerArmed;
    ReadyTimerArmed = FALSE;
    return Old;
}
WDFOBJECT WdfTimerGetParentObject(WDFTIMER Timer) { return Timer; }
VOID WdfDeviceSetDeviceInterfaceStateEx(WDFDEVICE Device, const GUID *Guid,
    const UNICODE_STRING *Name, BOOLEAN Enable)
{
    assert(Device == &DeviceState[0] && !Name && !Lock &&
           !memcmp(Guid, &GUID_DEVINTERFACE_MTK_CONN_BTIF, sizeof(GUID)));
    ReadyLink = Enable;
}
NTSTATUS MtkConnAcpiPublishReady(WDFDEVICE Device, ULONG Mask)
{
    assert(Device == &DeviceState[0] && ReadyLink && !Lock && Mask && Mask <= 3);
    ++AcpiAttempts;
    if (WmtDuringAcpi) {
        WmtDuringAcpi = FALSE;
        WmtDone();
    }
    if (CancelDuringAcpi) InterlockedExchange(&DeviceState[0].PrmPending, 0);
    if (AcpiPublishStatus == STATUS_SUCCESS) AcpiReadyMask |= Mask;
    return AcpiPublishStatus;
}
NTSTATUS MtkPmicLeaseProbeReady(VOID) { assert(!Lock); return ProbePrm; }
/* A chip reset waits between start tries; ResetProbeClears ends the PRM
 * contention there. */
static unsigned ResetDelays;
static BOOLEAN ResetProbeClears;
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, const LARGE_INTEGER *Interval)
{
    assert(Mode == KernelMode && !Alertable && Interval->QuadPart == -10000LL * CONN_PRM_RETRY_MS &&
           !Lock && WlanStopLock);
    ++ResetDelays;
    if (ResetProbeClears) ProbePrm = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE Device, const GUID *Guid, const UNICODE_STRING *Name)
{
    assert(Device == &DeviceState[0] && BtifInterface.Acquire && !BtifPublished && !Lock && !Name);
    assert(memcmp(Guid, &GUID_DEVINTERFACE_MTK_CONN_BTIF, sizeof(GUID)) == 0);
    BtifPublished = TRUE;
    return STATUS_SUCCESS;
}

WDFDRIVER WdfDeviceGetDriver(WDFDEVICE Device)
{
    assert(Device == &DeviceState[0] || Device == &DeviceState[1]);
    return &DriverState;
}

WDFDEVICE WdfIoTargetGetDevice(WDFIOTARGET Target)
{
    assert(Target == &Targets[ConnSoc] || Target == &Targets[ConnGpio]);
    return &DeviceState[0];
}

PDEVICE_OBJECT WdfDeviceWdmGetPhysicalDevice(WDFDEVICE Device)
{
    assert(Device == &DeviceState[0] || Device == &DeviceState[1]);
    return &Pdos[Device == &DeviceState[0] ? 0 : 4];
}

PDEVICE_OBJECT WdfDeviceWdmGetDeviceObject(WDFDEVICE Device)
{
    assert(Device == &DeviceState[0]);
    return &Fdo;
}

PDRIVER_OBJECT WdfDriverWdmGetDriverObject(WDFDRIVER Driver)
{
    assert(Driver == &DriverState);
    return &DriverObject;
}

NTSTATUS WdfWaitLockCreate(WDF_OBJECT_ATTRIBUTES *Attributes, WDFWAITLOCK *Result)
{
    assert(Attributes->ParentObject == &DriverState || Attributes->ParentObject == &DeviceState[0]);
    *Result = Attributes->ParentObject == &DriverState ? &Lock :
        Result == &DeviceState[0].NvramLock ? &NvramLock : &WlanStopLock;
    return STATUS_SUCCESS;
}

VOID WdfWaitLockAcquire(WDFWAITLOCK Handle, const LARGE_INTEGER *Timeout)
{
    assert((Handle == &Lock || Handle == &WlanStopLock || Handle == &NvramLock) && !*(unsigned *)Handle &&
           !Timeout && !RaisedIrql);
    if (Handle == &WlanStopLock) assert(!Lock);
    ++*(unsigned *)Handle;
}

VOID WdfWaitLockRelease(WDFWAITLOCK Handle)
{
    assert((Handle == &Lock || Handle == &WlanStopLock || Handle == &NvramLock) && *(unsigned *)Handle == 1);
    --*(unsigned *)Handle;
}

NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PWSTR *Names)
{
    assert(!Pdo && !Flags && Lock == 0);
    Observe();
    const WCHAR Soc[] = L"Soc\0", Gpio[] = L"Gpio\0", Duplicate[] = L"Soc\0Soc2\0";
    BOOLEAN IsSoc = memcmp(Class, &GUID_DEVINTERFACE_MTK_CONN_POWER, sizeof(*Class)) == 0;
    assert(IsSoc || memcmp(Class, &GUID_DEVINTERFACE_MTK_CONN_PINS, sizeof(*Class)) == 0);
    size_t Bytes = IsSoc ? (DuplicateSoc ? sizeof(Duplicate) : sizeof(Soc)) :
                           (NoGpio ? sizeof(WCHAR) : sizeof(Gpio));
    *Names = malloc(Bytes);
    assert(*Names);
    memcpy(*Names, IsSoc ? (DuplicateSoc ? Duplicate : Soc) : (NoGpio ? L"" : Gpio), Bytes);
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoTargetCreate(WDFDEVICE Device, WDF_OBJECT_ATTRIBUTES *Attributes, WDFIOTARGET *Result)
{
    assert(Device == &DeviceState[0] && !Attributes && Lock == 0);
    CONN_PROVIDER Index = Targets[ConnSoc].Created ? ConnGpio : ConnSoc;
    assert(!Targets[Index].Created);
    Targets[Index] = (TARGET){.Created = TRUE, .Index = Index};
    *Result = &Targets[Index];
    return STATUS_SUCCESS;
}

NTSTATUS WdfIoTargetOpen(WDFIOTARGET Handle, WDF_IO_TARGET_OPEN_PARAMS *Parameters)
{
    TARGET *Target = Handle;
    assert(Target->Created && !Target->Open && Lock == 0);
    assert(DeviceState[0].Targets[Target->Index] == Target);
    assert(wcscmp(Parameters->Name.Buffer, Target->Index == ConnSoc ? L"Soc" : L"Gpio") == 0);
    assert(Parameters->Access == FILE_READ_ATTRIBUTES &&
           Parameters->ShareAccess == (FILE_SHARE_READ | FILE_SHARE_WRITE));
    Target->Callbacks = *Parameters;
    Target->Open = TRUE;
    assert(Target->Callbacks.EvtIoTargetQueryRemove(Target) == STATUS_DEVICE_BUSY);
    return STATUS_SUCCESS;
}

PDEVICE_OBJECT WdfIoTargetWdmGetTargetPhysicalDevice(WDFIOTARGET Handle)
{
    TARGET *Target = Handle;
    assert(Target->Created && Target->Open && Lock == 1);
    return &Pdos[Target->Index + 1];
}

static VOID ReferenceInterface(PVOID Context) { ++*(unsigned *)Context; }

static VOID DereferenceInterface(PVOID Context)
{
    assert(*(unsigned *)Context);
    --*(unsigned *)Context;
}

NTSTATUS WdfIoTargetQueryForInterface(WDFIOTARGET Handle, const GUID *Id, INTERFACE *Interface,
                                     USHORT Size, USHORT Version, void *Specific)
{
    TARGET *Target = Handle;
    assert(Target->Created && Target->Open && Lock == 0 && !Specific);
    if (Version == MTK_CONN_POWER_DIRECT_VERSION) {
        assert(Target->Index == ConnSoc && Size == sizeof(MTK_CONN_POWER_INTERFACE_V2));
        if (LegacySpm) return STATUS_NOT_SUPPORTED;
        ((MTK_CONN_POWER_INTERFACE_V2 *)Interface)->MdDirectBase = DirectBase;
    } else {
        assert(Version == 1 && (Target->Index != ConnSoc || LegacySpm));
    }
    if (memcmp(Id, &GUID_MTK_GPS_LNA_INTERFACE_V1, sizeof(*Id)) == 0) {
        assert(Target->Index == ConnGpio && Size == sizeof(MTK_GPS_LNA_INTERFACE));
        ++LateLnaQueries;
        if (!LateLnaAvailable) return STATUS_DEVICE_NOT_READY;
        assert(Target->References == 1);
        if (LoseProviderDuringLnaQuery) {
            WdfWaitLockAcquire(DriverState.Lock, NULL);
            DeviceState[0].ProviderLost = TRUE;
            WdfWaitLockRelease(DriverState.Lock);
        }
        *Interface = (INTERFACE){Size, Version, &InterfaceRefs[Target->Index],
                                 ReferenceInterface, DereferenceInterface};
        ReferenceInterface(Interface->Context);
        return STATUS_SUCCESS;
    }
    Observe();
    if (Target->Index == ConnSoc) {
        assert(Size == (LegacySpm ? sizeof(MTK_CONN_POWER_INTERFACE) : sizeof(MTK_CONN_POWER_INTERFACE_V2)));
        assert(memcmp(Id, &GUID_MTK_CONN_POWER_INTERFACE_V1, sizeof(*Id)) == 0);
    } else {
        assert(Size == sizeof(MTK_CONN_PINS_INTERFACE));
        assert(memcmp(Id, &GUID_MTK_CONN_PINS_INTERFACE_V1, sizeof(*Id)) == 0);
        if (FailGpioQuery) {
            return STATUS_NOT_SUPPORTED;
        }
    }
    *Interface = (INTERFACE){Size, Version, &InterfaceRefs[Target->Index],
                             ReferenceInterface, DereferenceInterface};
    ReferenceInterface(Interface->Context);
    return STATUS_SUCCESS;
}

VOID WdfIoTargetClose(WDFIOTARGET Handle)
{
    TARGET *Target = Handle;
    assert(Target->Created && Lock == 0);
    Target->Open = FALSE;
}

VOID WdfObjectDelete(WDFOBJECT Handle)
{
    TARGET *Target = Handle;
    assert(Target->Created && !Target->Open && Lock == 0);
    Target->Created = FALSE;
}

VOID WdfDeviceSetFailed(WDFDEVICE Device, ULONG Action)
{
    assert(Device == &DeviceState[0] && Action == WdfDeviceFailedNoRestart && Lock == 0);
    ++Failures;
}

ULONG WdfCmResourceListGetCount(WDFCMRESLIST List) { return ((RESOURCE_LIST *)List)->Count; }

PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST List, ULONG Index)
{
    RESOURCE_LIST *Resources = List;
    assert(Index < Resources->Count);
    return &Resources->Descriptors[Index];
}

VOID WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT DeviceInit, WDF_PNPPOWER_EVENT_CALLBACKS *Callbacks)
{
    assert(DeviceInit == &Init);
    PowerCallbacks = *Callbacks;
}

NTSTATUS WdfDeviceInitAssignWdmIrpPreprocessCallback(PWDFDEVICE_INIT DeviceInit,
    EVT_WDFDEVICE_WDM_IRP_PREPROCESS *Callback, UCHAR Major, UCHAR *Minor, ULONG Count)
{
    assert(DeviceInit == &Init && Major == IRP_MJ_PNP && Count == 1 && *Minor == IRP_MN_QUERY_DEVICE_RELATIONS);
    Preprocess = Callback;
    return STATUS_SUCCESS;
}

NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *DeviceInit, WDF_OBJECT_ATTRIBUTES *Attributes, WDFDEVICE *Device)
{
    assert(*DeviceInit == &Init && Attributes->ContextSize == sizeof(CONN_DEVICE));
    assert(Attributes->ExecutionLevel == WdfExecutionLevelPassive);
    assert(Attributes->SynchronizationScope == WdfSynchronizationScopeNone);
    *Device = &DeviceState[0];
    *DeviceInit = NULL;
    return STATUS_SUCCESS;
}

NTSTATUS WdfDriverCreate(PDRIVER_OBJECT Object, PUNICODE_STRING Path,
    WDF_OBJECT_ATTRIBUTES *Attributes, WDF_DRIVER_CONFIG *Config, WDFDRIVER *Driver)
{
    assert(Object == &DriverObject && Path && Attributes->ContextSize == sizeof(CONN_DRIVER));
    DriverCallbacks = *Config;
    *Driver = &DriverState;
    return STATUS_SUCCESS;
}

VOID IoInvalidateDeviceRelations(PDEVICE_OBJECT Pdo, DEVICE_RELATION_TYPE Relation)
{
    assert(Pdo == &Pdos[0] && Relation == PowerRelations && Lock == 0);
    ++Invalidations;
}

VOID ObReferenceObject(PDEVICE_OBJECT Pdo) { ++PdoRefs[(unsigned *)Pdo - Pdos]; }

VOID ObDereferenceObject(PDEVICE_OBJECT Pdo)
{
    unsigned Index = (unsigned *)Pdo - Pdos;
    assert(PdoRefs[Index]);
    --PdoRefs[Index];
}

PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Bytes, ULONG Tag)
{
    assert(Flags == POOL_FLAG_PAGED && Tag == CONN_RELATIONS_TAG);
    return FailRelationsAllocation ? NULL : calloc(1, Bytes);
}

VOID ExFreePool(PVOID Memory) { free(Memory); }

VOID RtlCopyMemory(PVOID Destination, const void *Source, SIZE_T Size) { memcpy(Destination, Source, Size); }

ULONG DbgPrintEx(ULONG Component, ULONG Level, const char *Format, ...)
{
    (void)Component;
    (void)Level;
    (void)Format;
    return 0;
}

static BOOLEAN NameIs(const UNICODE_STRING *Name, const wchar_t *Text)
{
    return Name && Name->Length == wcslen(Text) * sizeof(wchar_t) &&
           !memcmp(Name->Buffer, Text, Name->Length);
}

static KEY_STATE *KeyOf(HANDLE Handle)
{
    assert(Handle == (HANDLE)&Keys[0] || Handle == (HANDLE)&Keys[1]);
    return Handle;
}

NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT Pdo, ULONG Type, ULONG Access, HANDLE *Key)
{
    assert((Pdo == &Pdos[0] || Pdo == &Pdos[4]) && Type == PLUGPLAY_REGKEY_DEVICE && Key && !RaisedIrql);
    assert(Access == KEY_SET_VALUE || Access == (KEY_QUERY_VALUE | KEY_SET_VALUE));
    if (KeyFail) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ++KeyOpens;
    *Key = &Keys[Pdo == &Pdos[0] ? 0 : 1];
    return STATUS_SUCCESS;
}

NTSTATUS ZwClose(HANDLE Handle)
{
    KEY_STATE *Key = KeyOf(Handle);
    assert(KeyCloses < KeyOpens);
    ++KeyCloses;
    if (Key == &Keys[0] && CrashAt && !Crashed && Running(Key->Record) == CrashAt) {
        Crashed = TRUE;
        memcpy(CrashRecord, CrashWritten ? Key->Record : Key->DurableRecord, sizeof(CrashRecord));
    }
    return STATUS_SUCCESS;
}

NTSTATUS ZwQueryValueKey(HANDLE Handle, UNICODE_STRING *Name, KEY_VALUE_INFORMATION_CLASS Class,
                         PVOID Output, ULONG Length, ULONG *Result)
{
    KEY_STATE *Key = KeyOf(Handle);
    static const wchar_t *const Record[] = {L"MtkConnStage", L"MtkConnStatus", L"MtkConnDetail"};
    assert(Class == KeyValuePartialInformation && Output && Result);
    assert(Length == sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG));
    if (NameIs(Name, L"MtkConnBootDiagnostics")) {
        KEY_VALUE_PARTIAL_INFORMATION *Info = Output;
        ULONG Enabled = BootDiagnostics ? 1 : 0;
        Info->Type = REG_DWORD;
        Info->DataLength = sizeof(Enabled);
        memcpy(Info->Data, &Enabled, sizeof(Enabled));
        *Result = Length;
        return STATUS_SUCCESS;
    }
    if (!Key->Recorded) return STATUS_OBJECT_NAME_NOT_FOUND;
    unsigned Index = 0;
    while (!NameIs(Name, Record[Index])) assert(++Index < RTL_NUMBER_OF(Record));
    KEY_VALUE_PARTIAL_INFORMATION *Info = Output;
    Info->TitleIndex = 0;
    Info->Type = REG_DWORD;
    Info->DataLength = sizeof(ULONG);
    memcpy(Info->Data, &Key->Record[Index], sizeof(ULONG));
    *Result = Length;
    return STATUS_SUCCESS;
}

NTSTATUS ZwSetValueKey(HANDLE Handle, UNICODE_STRING *Name, ULONG TitleIndex, ULONG Type, PVOID Data, ULONG Size)
{
    if (NameIs(Name, L"MtkConnAcpiReadyStatus")) {
        assert(Type == REG_DWORD && Size == sizeof(ULONG));
        if (KeyOf(Handle) == &Keys[0]) AcpiRegStatus = *(ULONG *)Data;
        return STATUS_SUCCESS;
    }
    static const wchar_t *const Record[] = {L"MtkConnStage", L"MtkConnStatus", L"MtkConnDetail"};
    KEY_STATE *Key = KeyOf(Handle);
    assert(!TitleIndex && Type == REG_DWORD && Data && Size == sizeof(ULONG));
    if (SetFail) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ++Key->Writes;
    if (NameIs(Name, L"MtkConnWlanEmiStatus")) {
        memcpy(&Key->WlanEmiStatus, Data, sizeof(ULONG));
        return STATUS_SUCCESS;
    }
    if (NameIs(Name, L"MtkConnInterrupted")) {
        memcpy(&Key->Interrupted, Data, sizeof(ULONG));
        return STATUS_SUCCESS;
    }
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Record); ++Index) {
        if (NameIs(Name, Record[Index])) {
            memcpy(&Key->Record[Index], Data, sizeof(ULONG));
            Key->Recorded = TRUE;
            return STATUS_SUCCESS;
        }
    }
    static const wchar_t *const PmicNames[] = {
        L"MtkConnPmicStage", L"MtkConnPmicStatus", L"MtkConnPmicUnlockStatus", L"MtkConnPmicLockRawStatus"};
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(PmicNames); ++Index) {
        if (NameIs(Name, PmicNames[Index])) {
            memcpy(&Key->PmicRecord[Index], Data, sizeof(ULONG));
            return STATUS_SUCCESS;
        }
    }
    static const wchar_t *const LeaseNames[] = {L"MtkConnBtLeaseReason", L"MtkConnBtLeaseStatus",
        L"MtkConnBtLeaseUptimeDetail", L"MtkConnWlanLeaseReason", L"MtkConnWlanLeaseStatus",
        L"MtkConnWlanLeaseUptimeDetail"};
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(LeaseNames); ++Index) {
        if (NameIs(Name, LeaseNames[Index])) {
            assert(Lock == 0);
            memcpy(&Key->LeaseRecord[Index], Data, sizeof(ULONG));
            return STATUS_SUCCESS;
        }
    }
    static const wchar_t *const ResetNames[] = {L"MtkConnResetStatus", L"MtkConnResets"};
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(ResetNames); ++Index) {
        if (NameIs(Name, ResetNames[Index])) {
            assert(Lock == 0 && !WlanStopLock);
            memcpy(&Key->ResetRecord[Index], Data, sizeof(ULONG));
            return STATUS_SUCCESS;
        }
    }
    if (NameIs(Name, L"MtkConnMdDirect")) {
        memcpy(&Key->MdDirect, Data, sizeof(ULONG));
        return STATUS_SUCCESS;
    }
    static const wchar_t *const FailureNames[] = {L"MtkConnStartOriginalStatus", L"MtkConnStartCleanupStatus"};
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(FailureNames); ++Index) {
        if (NameIs(Name, FailureNames[Index])) {
            memcpy(&Key->FailureRecord[Index], Data, sizeof(ULONG));
            return STATUS_SUCCESS;
        }
    }
    assert(0);
    return STATUS_INVALID_PARAMETER;
}

ULONGLONG KeQueryInterruptTimePrecise(ULONGLONG *Counter)
{
    *Counter = 0;
    return 12340000ULL;
}

/* The next boot sees only what was on disk when the reset hit. */
static VOID Reboot(VOID)
{
    assert(Crashed);
    memcpy(Keys[0].Record, CrashRecord, sizeof(CrashRecord));
    CrashAt = 0;
    Crashed = FALSE;
}

static VOID Recorded(ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    assert(Keys[0].Recorded && Keys[0].Record[0] == Stage && Keys[0].Record[1] == (ULONG)Status &&
           Keys[0].Record[2] == Detail);
}

/* No start is running. */
static VOID Ended(VOID)
{
    assert(!DeviceState[0].Starting && Keys[0].Record[1] != (ULONG)STATUS_PENDING);
    assert(KeyOpens == KeyCloses);
}

NTSTATUS WdfDeviceWdmDispatchPreprocessedIrp(WDFDEVICE Device, PIRP Irp)
{
    assert(Device == &DeviceState[0] && Irp->Skipped == 1 && Lock == 0);
    return Irp->IoStatus.Status;
}

NTSTATUS MtkConnPrepareHardware(MTK_CONN_BOOTSTRAP *Hardware, const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawWindow,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *Window, const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawReset,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *ResetResource)
{
    assert(Hardware == &DriverState.Hardware && !Hardware->Window && !Hardware->Reset);
    Observe();
    if (!RawWindow || !Window || !RawReset || !ResetResource) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    assert(RawWindow->u.Memory.Start.QuadPart == 0x18000000 && Window->u.Memory.Length == 0x100000);
    assert(RawReset->u.Memory.Start.QuadPart == 0x10007018 && ResetResource->u.Memory.Length == 4);
    Hardware->Window = (PUCHAR)Aperture;
    Hardware->Reset = &Reset;
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnReadEmiHandoff(MTK_CONN_BOOTSTRAP *Hardware, const CM_PARTIAL_RESOURCE_DESCRIPTOR *Record,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *Translated)
{
    assert(Hardware == &DriverState.Hardware && Hardware->Window == (PUCHAR)Aperture && Record && Translated);
    assert(Record->u.Memory.Start.QuadPart == 0x43f7f1c0 && Record->u.Memory.Length == 0x40);
    Observe();
    ++EmiHandoffReads;
    Hardware->EmiHandoffValid = !FailEmiHandoff;
    return FailEmiHandoff ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
}

NTSTATUS MtkConnStart(MTK_CONN_BOOTSTRAP *Hardware, const MTK_CONN_POWER_INTERFACE *Power,
    const MTK_CONN_PINS_INTERFACE *Pins, const MTK_CONN_ROM_SET Images[2])
{
    assert(Lock == 1 && Hardware->Window == (PUCHAR)Aperture && Hardware->Reset == &Reset && !Hardware->Emi);
    assert(Power->Header.Version == MTK_CONN_POWER_INTERFACE_VERSION && Power->Header.Size == sizeof(*Power));
    assert(Hardware->MdDirectBase == (LegacySpm ? 0 : DirectBase));
    assert(InterfaceRefs[ConnSoc] == 1 && InterfaceRefs[ConnGpio] == (LateLnaAvailable ? 2 : 1));
    assert(Images[0].Image[0].Data == &Rom && Images[1].Image[0].Data == &Rom);
    // The driver reports each start stage while it holds the lock.
    assert(Hardware->Progress == ConnProgress && Hardware->ProgressContext == &DeviceState[0]);
    Observe();
    StartSawCleared = Hardware->EmiCleared;
    Hardware->EmiCleared = TRUE;
    Hardware->StartAdie = 0;
    Hardware->StartStopStatus = STATUS_SUCCESS;
    Hardware->StartPmicFailed = Hardware->StartPmicUnwound = Hardware->StartPmicBusyNotRun = FALSE;
    Hardware->Power = *Power;
    Hardware->Pins = *Pins;
    ReferenceInterface(Power->Header.Context);
    ReferenceInterface(Pins->Header.Context);
    Hardware->Emi = Emi;
    ++Starts;
    for (ULONG Stage = MtkConnStageEmi; Stage <= StartLast; ++Stage) {
        if (Stage == MtkConnStageSocLease) {
            Hardware->Progress(Hardware->ProgressContext, MtkConnStagePmicAdmission);
            assert(Lock == 1 && DeviceState[0].Stage == MtkConnStagePmicAdmission);
            Observe();
        }
        if (Stage == MtkConnStagePowerOn) {
            Hardware->StartAdie = START_ADIE;
            WakeConnUp = TRUE;
        }
        Hardware->Progress(Hardware->ProgressContext, Stage);
        assert(Lock == 1 && DeviceState[0].Stage == Stage);
        Observe();
        // The MCU can assert GSIV 442 as soon as it runs. Nobody else would
        // deassert it, and no radio listens yet.
        const BOOLEAN Running = Stage >= MtkConnStageMcuBoot && WakeInterruptHandle;
        assert(DeviceState[0].WakeAckReady == Running && !DeviceState[0].WakeInterruptReady);
        if (Running) {
            unsigned Acks = WakeMmioWrites;
            assert(WakeIsr() && WakeMmioWrites == Acks + 1 && !DeviceState[0].RadioWakeDpc.Queued);
        }
    }
    if (TestPmicAcquireFailure) {
        assert(StartLast == MtkConnStagePinLease && StartStatus != STATUS_SUCCESS);
        Hardware->StartPmicFailed = TRUE;
        Hardware->StartPmicStep = MtkPmicLeaseStepAcquire;
        Hardware->StartPmicStatus = StartStatus;
        Hardware->StartPmicBusyNotRun = TestPmicBusyNotRun;
        Hardware->StartPmicUnlockStatus = STATUS_SUCCESS;
    }
    if (StartStatus == STATUS_SUCCESS) {
        Hardware->Adie = Hardware->StartAdie;
        return STATUS_SUCCESS;
    }
    // A failed start stops CONN itself and still returns why it failed.
    Hardware->Progress(Hardware->ProgressContext, MtkConnStageStop);
    Hardware->StartStopStatus = MtkConnStop(Hardware);
    Hardware->StartPmicUnwound = Hardware->StartPmicFailed && Hardware->StartStopStatus == STATUS_SUCCESS;
    if (TestDirtyPmic) Hardware->Pmic.Uncertain = TRUE;
    return StartStatus;
}

NTSTATUS MtkConnEnableBtifClock(MTK_CONN_BOOTSTRAP *Hardware)
{
    assert(Hardware == &DriverState.Hardware && Hardware->Window == (PUCHAR)Aperture && Hardware->Emi && Lock == 1);
    ++BtifEnables;
    if (FailBtifEnable) {
        return STATUS_DEVICE_NOT_READY;
    }
    Hardware->BtifRestore = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnRestoreBtifClock(MTK_CONN_BOOTSTRAP *Hardware)
{
    assert(Hardware == &DriverState.Hardware && Hardware->Window == (PUCHAR)Aperture && Hardware->Emi && Lock == 1);
    ++BtifRestores;
    if (FailBtifRestore) {
        return STATUS_IO_TIMEOUT;
    }
    Hardware->BtifRestore = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnStop(MTK_CONN_BOOTSTRAP *Hardware)
{
    assert(Lock == 1 && !DriverState.BtifToken);
    // Fenced first: no GSIV 442 ISR writes CONN while it goes down.
    assert(!DeviceState[0].WakeAckReady && !ScoInterruptLockDepth);
    Observe();
    ++Stops;
    Hardware->Adie = 0;
    if (!Hardware->Emi) {
        return STATUS_SUCCESS;
    }
    WakeConnUp = FALSE;
    assert(Hardware->Window == (PUCHAR)Aperture && Hardware->Reset == &Reset);
    if (FailStop) {
        return STATUS_IO_TIMEOUT;
    }
    if (Hardware->BtifRestore) {
        NTSTATUS Status = MtkConnRestoreBtifClock(Hardware);
        if (Status != STATUS_SUCCESS) {
            return Status;
        }
    }
    DereferenceInterface(Hardware->Power.Header.Context);
    DereferenceInterface(Hardware->Pins.Header.Context);
    Hardware->Emi = NULL;
    return STATUS_SUCCESS;
}

VOID MtkConnForcePdmaReady(MTK_CONN_BOOTSTRAP *Hardware, BOOLEAN On)
{
    assert(Hardware == &DriverState.Hardware && Lock && WlanStopLock);
    // Stock brackets the power cycle: forced while CONN is still up, released after.
    if (On) ++PdmaForced;
    else {
        assert(Hardware->Adie);
        ++PdmaReleased;
    }
}

NTSTATUS MtkConnEndEfuse(MTK_CONN_BOOTSTRAP *Hardware)
{
    assert(Hardware == &DriverState.Hardware && Lock && Hardware->Adie);
    ++EfuseEnds;
    return STATUS_SUCCESS;
}

VOID MtkConnInitRadioHardware(MTK_CONN_BOOTSTRAP *Hardware, const MTK_GPS_LNA_INTERFACE *Lna)
{
    assert(Lock && Hardware == &DriverState.Hardware);
    Hardware->RadioAvailable = 1U << MTK_CONN_RADIO_FM;
    Hardware->GpsEmiProtected = TRUE;
    if (Lna) MtkConnAttachGpsLna(Hardware, Lna);
}

VOID MtkConnAttachGpsLna(MTK_CONN_BOOTSTRAP *Hardware, const MTK_GPS_LNA_INTERFACE *Lna)
{
    const ULONG Gps = (1U << MTK_CONN_RADIO_GPS) | (1U << MTK_CONN_RADIO_GPS_L5);
    assert(Lock && Hardware == &DriverState.Hardware && Lna);
    if (!(Hardware->RadioAvailable & Gps)) ++LateLnaAttaches;
    Hardware->RadioAvailable |= Gps;
}

NTSTATUS MtkConnReleaseRadioFunction(MTK_CONN_BOOTSTRAP *Hardware, ULONG Function)
{
    assert(Lock && Hardware == &DriverState.Hardware);
    Hardware->RadioUsers &= ~(1U << Function);
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnReleaseHardware(MTK_CONN_BOOTSTRAP *Hardware)
{
    assert(Hardware == &DriverState.Hardware && Lock == 1 && !DriverState.BtifToken);
    assert(!DeviceState[0].WakeAckReady);
    ++Releases;
    Hardware->Window = NULL;
    Hardware->Reset = NULL;
    return Hardware->Emi ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}

VOID MtkConnFreeWlanFirmware(MTK_CONN_WLAN_FIRMWARE *Firmware) { memset(Firmware, 0, sizeof(*Firmware)); }

NTSTATUS MtkConnStageWlanEmi(PDRIVER_OBJECT Object, ULONG Adie, PUCHAR Memory, SIZE_T Bytes,
                            MTK_CONN_WLAN_FIRMWARE *Firmware)
{
    assert(Firmware == &DeviceState[0].WlanFirmware);
    assert(Object == &DriverObject && Lock == 1 && Adie == START_ADIE && Memory == Emi);
    assert(Bytes == MTK_CONN_EMI_SIZE && !DeviceState[0].Ready && !DriverState.BtifToken);
    // An unavailable WLAN image must still allow the BT interface to start.
    return TestWlanFirmwareReady ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS MtkConnLoadFirmware(PDRIVER_OBJECT Object, MTK_CONN_FIRMWARE *Firmware)
{
    assert(Object == &DriverObject && !Firmware->Images[0].Image[0].Data);
    Observe();
    ++Loads;
    if (FailFirmware) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    Firmware->Images[0].Image[0].Data = Firmware->Images[1].Image[0].Data = &Rom;
    return STATUS_SUCCESS;
}

VOID MtkConnFreeFirmware(MTK_CONN_FIRMWARE *Firmware)
{
    if (Firmware->Images[0].Image[0].Data) {
        ++Frees;
    }
    RtlZeroMemory(Firmware, sizeof(*Firmware));
}

NTSTATUS MtkConnCreateRadioPdos(WDFDEVICE Device, MTK_CONN_RADIO_PDOS *Pdos)
{
    assert(Device == &DeviceState[0] && Pdos == &DeviceState[0].RadioPdos && Pdos->Lock == &Lock);
    assert(Pdos->Channels == &DeviceState[0].RadioChannels && Pdos->Hardware == &DriverState.Hardware);
    return STATUS_SUCCESS;
}

VOID MtkConnSignalRadioPdos(MTK_CONN_RADIO_PDOS *Pdos, ULONG Event)
{
    assert(Pdos == &DeviceState[0].RadioPdos && Lock);
    if (Event) ++Pdos->Sequence;
}

static VOID RadioWake(PVOID Context)
{
    assert(Context == &DeviceState[0] && (Lock || WakeSpinDepth));
    ++WakeCalls;
}

static BOOLEAN WakeIsr(VOID)
{
    assert(!RaisedIrql && WakeInterruptHandle);
    RaisedIrql = DISPATCH_LEVEL + 1;
    BOOLEAN Claimed = WakeInterruptConfig.EvtInterruptIsr(WakeInterruptHandle, 0);
    RaisedIrql = PASSIVE_LEVEL;
    return Claimed;
}

static VOID CheckScoInterrupt(VOID)
{
    volatile ULONG *Control = (volatile ULONG *)(Aperture + CONN_SCO_CONTROL_OFFSET / sizeof(ULONG));
    assert(DeviceState[0].ScoInterruptReady);
    // Stock idle-path acknowledgement (the mtk-btcvsd.ko masks 0x7e9fffff and
    // 0x800000) behind the gate CONN start set: no gate write.
    _Static_assert(CONN_SCO_CONTROL_CLEAR_MASK == 0x81600000U && CONN_SCO_CONTROL_TX_UNDERFLOW == 0x00800000U,
                   "stock BT_CVSD_CLEAR and TX_UNDERFLOW");
    ULONG Initial = 0x81654321U;
    *Control = Initial;
    InfraScoMask = MTK_CONN_SCO_IRQ_MASK;
    unsigned InfraBefore = InfraWrites, WindowWrites = ScoMmioWrites;
    assert(ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    assert(*Control == 0x00854321U && InfraWrites == InfraBefore && ScoMmioWrites == WindowWrites + 2);
    // Stock acknowledges the same way with bit 31 clear; that released
    // nothing, so the entry is not claimed.
    Initial = 0x00754321U;
    *Control = Initial;
    assert(!ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    assert(*Control == 0x00954321U && InfraWrites == InfraBefore);
    // No SCO client: a gate found open is closed again, after the acknowledgement.
    InfraScoMask = 0x00000400U;
    *Control = CONN_SCO_CONTROL_INTERRUPT;
    assert(ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    assert(*Control == CONN_SCO_CONTROL_TX_UNDERFLOW && InfraScoMask == 0x00000c00U &&
           InfraWrites == InfraBefore + 1);
    // An acknowledgement that does not take is claimed only when the gate closes.
    ScoStickyBits = CONN_SCO_CONTROL_INTERRUPT;
    *Control = CONN_SCO_CONTROL_INTERRUPT;
    InfraScoMask = 0;
    assert(ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    assert(*Control == (CONN_SCO_CONTROL_INTERRUPT | CONN_SCO_CONTROL_TX_UNDERFLOW) &&
           InfraScoMask == MTK_CONN_SCO_IRQ_MASK);
    // A line that fires again behind a closed gate released nothing.
    assert(!ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    assert(InfraWrites == InfraBefore + 2);
    // Nothing released the line: not claimed, so the kernel storm check sees it.
    InfraWriteIgnored = TRUE;
    InfraScoMask = 0;
    assert(!ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0) && InfraScoMask == 0);
    InfraScoMask = MAXULONG;
    assert(!ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    InfraWriteIgnored = FALSE;
    ScoStickyBits = 0;
    // An all-ones window is not trusted: quiet the line at INFRACFG_AO instead.
    *Control = MAXULONG;
    InfraScoMask = 0x00000400U;
    WindowWrites = ScoMmioWrites;
    assert(ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    assert(ScoMmioWrites == WindowWrites && InfraScoMask == 0x00000c00U);
    InfraScoMask = 0;
}

static VOID NTAPI ResetRequested(PVOID Context)
{
    assert(Context == &ResetCalls && Lock);
    ++ResetCalls;
}

/* What MtkBtif does after CONN start: lease, session, WMT software init. */
static ULONGLONG BtLease;
static VOID WmtDone(VOID)
{
    ULONGLONG Session;
    BOOLEAN Fresh;
    PVOID Context = BtifInterface.Header.Context;
    assert(BtifInterface.Acquire(Context, &BtLease) == STATUS_SUCCESS);
    assert(BtifInterface.ClaimSession(Context, BtLease, &Session, &Fresh) == STATUS_SUCCESS);
    assert(BtifInterface.WmtReady(Context, BtLease, ResetRequested, &ResetCalls) == STATUS_SUCCESS);
}

static VOID EndBt(BOOLEAN Quiesced)
{
    assert(BtifInterface.Release(BtifInterface.Header.Context, BtLease, Quiesced) == STATUS_SUCCESS);
    BtLease = 0;
}

static NTSTATUS Prepare(VOID)
{
    return PowerCallbacks.EvtDevicePrepareHardware(&DeviceState[0], &Raw, &Raw);
}

static NTSTATUS Enter(VOID)
{
    NTSTATUS Status = PowerCallbacks.EvtDeviceD0Entry(&DeviceState[0], WdfPowerDeviceD3);
    if (Status == STATUS_SUCCESS) {
        // D0Entry leaves CONN off; CONN starts after KMDF connects the lines.
        assert(!DeviceState[0].Ready && !DriverState.Hardware.Emi);
        assert(!WlanConnected);
        Status = PowerCallbacks.EvtDeviceD0EntryPostInterruptsEnabled(&DeviceState[0], WdfPowerDeviceD3);
        assert(!WlanConnected);
        if (Status != STATUS_SUCCESS) {
            // KMDF undoes a failed post-interrupt step: disconnect, then D0Exit.
            assert(!DeviceState[0].Ready);
            (VOID)PowerCallbacks.EvtDeviceD0Exit(&DeviceState[0], WdfPowerDeviceD3);
        }
    }
    return Status;
}

static NTSTATUS Exit(VOID)
{
    // KMDF calls the pre-interrupt callback before disconnecting any IRQ.
    NTSTATUS Status = PowerCallbacks.EvtDeviceD0ExitPreInterruptsDisabled(&DeviceState[0], WdfPowerDeviceD3);
    if (Status != STATUS_SUCCESS) return Status;
    return PowerCallbacks.EvtDeviceD0Exit(&DeviceState[0], WdfPowerDeviceD3);
}

static VOID Release(NTSTATUS Expected)
{
    assert(PowerCallbacks.EvtDeviceReleaseHardware(&DeviceState[0], &Raw) == Expected);
    assert(!Targets[ConnSoc].Created && !Targets[ConnGpio].Created);
    assert(!DriverState.Owner && !DriverState.Hardware.Window && !DriverState.Hardware.Reset);
    assert(!DeviceState[0].OwnsHardware && !DeviceState[0].ScoInterrupt &&
           !DeviceState[0].WakeInterrupt && !DeviceState[0].RadioWakeDpc.Queued &&
           !DeviceState[0].WlanInterrupt && !DeviceState[0].WlanToken &&
           !DeviceState[0].Firmware.Images[0].Image[0].Data);
    assert(!PdoRefs[1] && !PdoRefs[2]);
    assert(InterfaceRefs[ConnSoc] == (Expected == STATUS_DEVICE_BUSY));
    assert(InterfaceRefs[ConnGpio] == InterfaceRefs[ConnSoc]);
    assert(!ScoInterruptLockDepth && !WakeSpinDepth && !WlanConnected && !WlanStopLock);
    ScoInterruptHandle = NULL;
    WakeInterruptHandle = NULL;
}

static VOID Relations(BOOLEAN Ready)
{
    DEVICE_RELATIONS *Before = malloc(FIELD_OFFSET(DEVICE_RELATIONS, Objects) + 2 * sizeof(PDEVICE_OBJECT));
    assert(Before);
    Before->Count = Ready ? 2 : 1;
    Before->Objects[0] = &Pdos[3];
    ObReferenceObject(Before->Objects[0]);
    if (Ready) {
        Before->Objects[1] = &Pdos[1];
        ObReferenceObject(Before->Objects[1]);
    }
    IRP Irp = {.IoStatus = {STATUS_SUCCESS, (ULONG_PTR)Before}};
    Irp.Current.Parameters.QueryDeviceRelations.Type = PowerRelations;
    assert(Preprocess(&DeviceState[0], &Irp) == STATUS_SUCCESS);
    DEVICE_RELATIONS *After = (DEVICE_RELATIONS *)Irp.IoStatus.Information;
    assert(After->Count == (Ready ? 3U : 1U) && After->Objects[0] == &Pdos[3]);
    if (Ready) {
        assert(After->Objects[1] == &Pdos[1] && After->Objects[2] == &Pdos[2]);
    }
    for (ULONG Index = 0; Index < After->Count; ++Index) {
        ObDereferenceObject(After->Objects[Index]);
    }
    free(After);
    assert(!PdoRefs[3] && PdoRefs[1] == (DeviceState[0].Providers[ConnSoc] != NULL));
    assert(PdoRefs[2] == (DeviceState[0].Providers[ConnGpio] != NULL));
}

static NTSTATUS NTAPI VisitBtif(PVOID Argument)
{
    assert(Argument == &BtifVisits && Lock == 1);
    ++BtifVisits;
    return STATUS_IO_TIMEOUT;
}

static void TestBtifLifetime(void)
{
    assert(BtifPublished && !BtifRefs);
    INTERFACE *Header = &BtifInterface.Header;
    PVOID Context = Header->Context;
    Header->InterfaceReference(Context);
    assert(BtifRefs == 1);
    ULONGLONG Token = 99, Other = 99;

    assert(Prepare() == STATUS_SUCCESS);
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_DEVICE_NOT_READY && !Token && !BtifEnables);
    assert(Keys[0].LeaseRecord[0] == ConnLeaseNotReady &&
           Keys[0].LeaseRecord[1] == (ULONG)STATUS_DEVICE_NOT_READY && Keys[0].LeaseRecord[2] == 1234);
    // CONN is down before the start: GSIV 442 leaves CONN alone.
    unsigned WakeWrites = WakeMmioWrites;
    assert(!DeviceState[0].WakeAckReady && !WakeIsr() && WakeMmioWrites == WakeWrites);
    assert(Enter() == STATUS_SUCCESS);
    assert(DeviceState[0].WakeAckReady && DeviceState[0].WakeInterruptReady);
    FailBtifEnable = TRUE;
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_DEVICE_NOT_READY && !Token);
    assert(Keys[0].LeaseRecord[0] == ConnLeaseBtClock);
    FailBtifEnable = FALSE;
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_SUCCESS && Token && BtifEnables == 2);
    assert(Keys[0].LeaseRecord[0] == ConnLeaseBtClock);
    assert(BtifInterface.Acquire(Context, &Other) == STATUS_DEVICE_BUSY && !Other && BtifEnables == 2);
    assert(BtifInterface.Access(Context, Token + 1, VisitBtif, &BtifVisits) == STATUS_INVALID_PARAMETER);
    RaisedIrql = 2;
    assert(BtifInterface.Access(Context, Token, VisitBtif, &BtifVisits) == STATUS_INVALID_PARAMETER);
    RaisedIrql = 0;
    assert(!BtifVisits);
    assert(BtifInterface.Access(Context, Token, VisitBtif, &BtifVisits) == STATUS_IO_TIMEOUT && BtifVisits == 1);

    ULONG RealAdie = 0;
    assert(BtifInterface.GetAdie(Context, Token, &RealAdie) == STATUS_SUCCESS && RealAdie == START_ADIE);
    assert(BtifInterface.GetAdie(Context, Token + 1, &RealAdie) == STATUS_INVALID_PARAMETER && !RealAdie);
    MTK_CONN_BTIF_RADIO Radio;
    unsigned LnaQueriesBeforeInvalidBind = LateLnaQueries;
    assert(BtifInterface.BindRadio(Context, Token + 1, RadioWake, &DeviceState[0], &Radio) == STATUS_INVALID_PARAMETER);
    assert(LateLnaQueries == LnaQueriesBeforeInvalidBind);
    ULONGLONG RadioSession;
    BOOLEAN RadioFresh;
    assert(BtifInterface.ClaimSession(Context, Token, &RadioSession, &RadioFresh) == STATUS_SUCCESS &&
           RadioSession == Token && RadioFresh);
    assert(DriverState.Hardware.RadioAvailable == (1UL << MTK_CONN_RADIO_FM));
    unsigned LnaQueriesBeforeBind = LateLnaQueries;
    LateLnaAvailable = TRUE;
    LoseProviderDuringLnaQuery = TRUE;
    assert(BtifInterface.BindRadio(Context, Token, RadioWake, &DeviceState[0], &Radio) == STATUS_DEVICE_REMOVED);
    assert(!LateLnaAttaches && !DeviceState[0].RadioChannels.Online &&
           !Targets[ConnGpio].References && InterfaceRefs[ConnGpio] == 1);
    LoseProviderDuringLnaQuery = FALSE;
    DeviceState[0].ProviderLost = FALSE;
    assert(BtifInterface.BindRadio(Context, Token, RadioWake, &DeviceState[0], &Radio) == STATUS_SUCCESS);
    assert(LateLnaQueries == LnaQueriesBeforeBind + 2 && LateLnaAttaches == 1 &&
           !Targets[ConnGpio].References && InterfaceRefs[ConnGpio] == 1);
    LateLnaAvailable = FALSE;
    assert(Radio.Context->Online && Radio.Context->Supported ==
           ((1UL << MTK_RADIO_FUNCTION_FM) | (1UL << MTK_RADIO_FUNCTION_GPS) |
            (1UL << MTK_RADIO_FUNCTION_GPS_L5)) &&
           !Radio.Context->NeedsReset);
    unsigned WakeBefore = WakeMmioWrites;
    assert(WakeIsr());
    assert(WakeMmioWrites == WakeBefore + 1 && DeviceState[0].RadioWakeDpc.Queued);
    RunWakeDpc();
    assert(WakeCalls == 1 && !WakeSpinDepth);
    /* BTIF can leave D0 after a PDO has prepared FM but before it posts WMT.
     * That unposted OPEN must not consume the next radio bind's FM mask. */
    MTK_CONN_RADIO_HANDLE QueuedHandle;
    uint64_t QueuedTicket;
    WdfWaitLockAcquire(DriverState.Lock, NULL);
    assert(MtkRadioBeginOpen(Radio.Context, &Radio, MTK_RADIO_FUNCTION_FM,
                             &QueuedHandle, &QueuedTicket) == MtkRadioPending);
    DriverState.Hardware.RadioUsers |= 1UL << MTK_RADIO_FUNCTION_FM;
    WdfWaitLockRelease(DriverState.Lock);
    assert(BtifInterface.BindRadio(Context, Token, NULL, NULL, NULL) == STATUS_SUCCESS);
    assert(!DriverState.Hardware.RadioUsers && !Radio.Context->NeedsReset);
    assert(MtkRadioGetResult(Radio.Context, &Radio, &QueuedHandle, QueuedTicket) ==
           MtkRadioInvalidHandle);
    assert(BtifInterface.BindRadio(Context, Token, RadioWake, &DeviceState[0], &Radio) == STATUS_SUCCESS);
    assert(Radio.Context->Supported == ((1UL << MTK_RADIO_FUNCTION_FM) |
           (1UL << MTK_RADIO_FUNCTION_GPS) | (1UL << MTK_RADIO_FUNCTION_GPS_L5)));
    assert(BtifInterface.BindRadio(Context, Token, NULL, NULL, NULL) == STATUS_SUCCESS);
    assert(!Radio.Context->Online && !DeviceState[0].RadioWake);
    FailBtifRestore = TRUE;
    assert(BtifInterface.Release(Context, Token, TRUE) == STATUS_IO_TIMEOUT && BtifRestores == 1);
    assert(!DriverState.BtifToken && DriverState.Hardware.BtifRestore);
    assert(BtifInterface.Release(Context, Token, TRUE) == STATUS_INVALID_PARAMETER && BtifRestores == 1);
    FailBtifRestore = FALSE;
    assert(Exit() == STATUS_SUCCESS && BtifRestores == 2);
    assert(Enter() == STATUS_SUCCESS);
    assert(BtifInterface.Acquire(Context, &Other) == STATUS_SUCCESS && Other > Token);
    assert(BtifInterface.Access(Context, Token, VisitBtif, &BtifVisits) == STATUS_INVALID_PARAMETER);
    assert(BtifInterface.Release(Context, Other, FALSE) == STATUS_SUCCESS && BtifRestores == 2);
    assert(BtifInterface.Access(Context, Other, VisitBtif, &BtifVisits) == STATUS_DEVICE_NOT_READY);
    // An unquiesced BTIF release leaves CONN up until it stops (the next
    // Acquire or D0Exit). A BGF wake is still deasserted and claimed there;
    // no radio is told.
    assert(!DeviceState[0].Ready && !DeviceState[0].WakeInterruptReady && DeviceState[0].WakeAckReady &&
           DeviceState[0].ResetPending);
    WakeWrites = WakeMmioWrites;
    unsigned WakeCallsBefore = WakeCalls;
    assert(WakeIsr() && WakeMmioWrites == WakeWrites + 1 && !DeviceState[0].RadioWakeDpc.Queued);
    assert(WakeIsr() && WakeMmioWrites == WakeWrites + 2 && WakeCalls == WakeCallsBefore);
    // Leaving D0 keeps the start record.
    unsigned RecordWrites = Keys[0].Writes;
    assert(Exit() == STATUS_SUCCESS && BtifRestores == 3 && Keys[0].Writes == RecordWrites);
    assert(!DeviceState[0].WakeAckReady && !WakeIsr() && WakeMmioWrites == WakeWrites + 2);
    assert(Enter() == STATUS_SUCCESS);
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_SUCCESS && Token > Other);

    unsigned PriorStops = Stops;
    assert(Exit() == STATUS_DEVICE_BUSY && Stops == PriorStops && DriverState.BtifToken == Token);
    assert(BtifInterface.Access(Context, Token, VisitBtif, &BtifVisits) == STATUS_DEVICE_NOT_READY);
    assert(BtifInterface.Release(Context, Token, FALSE) == STATUS_DEVICE_NOT_READY && BtifRestores == 3);
    assert(Exit() == STATUS_SUCCESS && BtifRestores == 4);
    assert(Enter() == STATUS_SUCCESS && BtifInterface.Acquire(Context, &Other) == STATUS_SUCCESS);
    assert(DeviceState[0].WakeAckReady);
    Targets[ConnSoc].Callbacks.EvtIoTargetRemoveComplete(&Targets[ConnSoc]);
    // The power provider is gone: CONN may be off, so never write it.
    WakeWrites = WakeMmioWrites;
    assert(!DeviceState[0].WakeAckReady && !WakeIsr() && WakeMmioWrites == WakeWrites);
    assert(BtifInterface.Access(Context, Other, VisitBtif, &BtifVisits) == STATUS_DEVICE_REMOVED);
    assert(BtifInterface.Release(Context, Other, TRUE) == STATUS_DEVICE_REMOVED && BtifRestores == 4);
    assert(BtifVisits == 1 && Exit() == STATUS_SUCCESS);
    Release(STATUS_DEVICE_BUSY);
    Header->InterfaceDereference(Context);
    assert(!BtifRefs);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && BtifRestores == 5);
    Header->InterfaceReference(Context);
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_SUCCESS && Token > Other);
    assert(DeviceState[0].WakeAckReady);
    WakeWrites = WakeMmioWrites;
    PowerCallbacks.EvtDeviceSurpriseRemoval(&DeviceState[0]);
    assert(!DeviceState[0].WakeAckReady && !WakeIsr() && WakeMmioWrites == WakeWrites);
    Release(STATUS_DEVICE_BUSY);
    assert(BtifInterface.Access(Context, Token, VisitBtif, &BtifVisits) == STATUS_DEVICE_REMOVED);
    assert(BtifInterface.Release(Context, Token, TRUE) == STATUS_DEVICE_REMOVED && BtifRestores == 5);
    Header->InterfaceDereference(Context);
    assert(!BtifRefs);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && BtifRestores == 6);
    Header->InterfaceReference(Context);
    ULONGLONG Session = 99;
    BOOLEAN Fresh = TRUE;
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_SUCCESS);
    assert(BtifInterface.ClaimSession(Context, Token + 1, &Session, &Fresh) == STATUS_INVALID_PARAMETER);
    assert(!Session && !Fresh && !DeviceState[0].BtifSession);
    assert(BtifInterface.ClaimSession(Context, Token, &Session, &Fresh) == STATUS_SUCCESS &&
           Fresh && Session == Token);
    assert(BtifInterface.ClaimSession(Context, Token, &Session, &Fresh) == STATUS_SUCCESS &&
           !Fresh && Session == Token);
    assert(BtifInterface.Release(Context, Token, TRUE) == STATUS_SUCCESS);
    assert(BtifInterface.Acquire(Context, &Other) == STATUS_SUCCESS && Other > Token);
    assert(BtifInterface.ClaimSession(Context, Other, &Session, &Fresh) == STATUS_SUCCESS &&
           !Fresh && Session == Token);
    assert(BtifInterface.Release(Context, Other, TRUE) == STATUS_SUCCESS);
    assert(Exit() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_SUCCESS && Token > Other);
    assert(BtifInterface.ClaimSession(Context, Token, &Session, &Fresh) == STATUS_SUCCESS &&
           Fresh && Session == Token);
    assert(BtifInterface.Release(Context, Token, TRUE) == STATUS_SUCCESS);
    // A lease that ended mid-frame (not quiesced) used to refuse BT and WLAN
    // until the next boot: a client restart (driver update) never cycles
    // WCN0. The next Acquire stops CONN and starts it in place instead.
    unsigned ResetStops = Stops, ResetStarts = Starts, ResetWrites = Keys[0].Writes;
    assert(BtifInterface.Acquire(Context, &Other) == STATUS_SUCCESS && Other > Token);
    assert(BtifInterface.Release(Context, Other, FALSE) == STATUS_SUCCESS);
    assert(!DeviceState[0].Ready && DeviceState[0].ResetPending && Stops == ResetStops);
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_SUCCESS && Token > Other);
    assert(Stops == ResetStops + 1 && Starts == ResetStarts + 1 && DeviceState[0].Ready &&
           !DeviceState[0].ResetPending && DeviceState[0].WakeAckReady &&
           DeviceState[0].WakeInterruptReady && DeviceState[0].Resets == 1);
    assert(Keys[0].ResetRecord[0] == STATUS_SUCCESS && Keys[0].ResetRecord[1] == 1 &&
           Keys[0].Writes > ResetWrites && PdmaForced == 1 && PdmaReleased == 1);
    assert(Keys[0].Record[0] == MtkConnStageStarted && Keys[0].Record[1] == STATUS_SUCCESS);
    // The restarted CONN runs a fresh BT session.
    assert(BtifInterface.ClaimSession(Context, Token, &Session, &Fresh) == STATUS_SUCCESS &&
           Fresh && Session == Token);
    // A start that fails leaves the reset pending for the next Acquire.
    assert(BtifInterface.Release(Context, Token, FALSE) == STATUS_SUCCESS);
    StartStatus = STATUS_IO_TIMEOUT;
    assert(BtifInterface.Acquire(Context, &Other) == STATUS_DEVICE_NOT_READY && !Other);
    assert(!DeviceState[0].Ready && DeviceState[0].ResetPending && DeviceState[0].Resets == 2 &&
           Keys[0].ResetRecord[0] == (ULONG)STATUS_IO_TIMEOUT && Keys[0].ResetRecord[1] == 2 &&
           PdmaForced == 2 && PdmaReleased == 1);
    StartStatus = STATUS_SUCCESS;
    assert(BtifInterface.Acquire(Context, &Other) == STATUS_SUCCESS && Other > Token &&
           DeviceState[0].Ready && !DeviceState[0].ResetPending && DeviceState[0].Resets == 3);
    // PMIC contention (another PRM client holds the module) delays the start.
    assert(BtifInterface.Release(Context, Other, FALSE) == STATUS_SUCCESS);
    ProbePrm = STATUS_PRM_CONCURRENT_OPERATION;
    ResetProbeClears = TRUE;
    unsigned Delays = ResetDelays;
    assert(BtifInterface.Acquire(Context, &Token) == STATUS_SUCCESS && Token > Other &&
           ResetDelays == Delays + 1 && DeviceState[0].Ready && DeviceState[0].Resets == 4);
    ResetProbeClears = FALSE;
    assert(BtifInterface.Release(Context, Token, TRUE) == STATUS_SUCCESS);
    Header->InterfaceDereference(Context);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
}

static unsigned WlanRefs, WlanCallbacks, WlanRevokes, WlanReadyCalls, OtherRefs;
static BOOLEAN RearmInRevoke;
static VOID AwaitWlanReady(VOID);
static ULONG WlanStatus;
static BOOLEAN WlanAccessible, ReleaseInRevoke;
static ULONGLONG WlanTestToken;

static VOID WlanTestReference(PVOID Context)
{
    assert((Context == &WlanRefs || Context == &OtherRefs) && !Lock && !RaisedIrql);
    ++*(unsigned *)Context;
}

static VOID WlanTestDereference(PVOID Context)
{
    assert((Context == &WlanRefs || Context == &OtherRefs) && !Lock && !RaisedIrql);
    assert(*(unsigned *)Context);
    --*(unsigned *)Context;
}

static NTSTATUS WlanTestRevoke(PVOID Context, BOOLEAN RegistersAccessible)
{
    assert(Context == &WlanRefs && WlanRefs && WlanStopLock && !Lock &&
           !WlanConnected && !DeviceState[0].WlanDpc.Queued && !RaisedIrql &&
           DriverState.Hardware.Window && DriverState.Hardware.Emi);
    WlanAccessible = RegistersAccessible;
    ++WlanRevokes;
    assert(WlanInterface.SetInterrupt(WlanInterface.Header.Context, WlanTestToken, TRUE) != STATUS_SUCCESS);
    if (ReleaseInRevoke) {
        assert(WlanInterface.Release(WlanInterface.Header.Context, WlanTestToken, TRUE) == STATUS_SUCCESS);
        assert(WlanRefs == 1);
    }
    if (RearmInRevoke) {
        /* A queued work item can run before the supplier drops WlanStopLock. */
        AwaitWlanReady();
        assert(WlanRefs == 2);
    }
    return STATUS_SUCCESS;
}

static VOID WlanTestInterrupt(PVOID Context, ULONG Status)
{
    assert(Context == &WlanRefs && WlanRefs && RaisedIrql == DISPATCH_LEVEL);
    WlanStatus = Status;
    ++WlanCallbacks;
}

static const MTK_CONN_WLAN_CLIENT TestClient = {
    &WlanRefs, WlanTestReference, WlanTestDereference, WlanTestRevoke, WlanTestInterrupt
};

static VOID NTAPI WlanTestReady(PVOID Context)
{
    assert(Context == &WlanRefs && WlanRefs && !RaisedIrql);
    ++WlanReadyCalls;
}

static VOID AwaitWlanReady(VOID)
{
    const unsigned Waits = WmtWaits;
    ULONGLONG Token = 1;
    MTK_CONN_WLAN_LEASE Lease = {.Size = sizeof(Lease)};
    assert(WlanRecovery.AcquireWhenReady(WlanRecovery.Header.Context, &TestClient,
        WlanTestReady, &Token, &Lease) == STATUS_PENDING);
    assert(!Token && !Lease.Window && WmtWaits == Waits);
}

static ULONGLONG TestAcquireWlan(VOID)
{
    ULONGLONG Token = 0;
    MTK_CONN_WLAN_LEASE Lease = {.Size = sizeof(Lease)};
    assert(WlanInterface.Acquire(WlanInterface.Header.Context, &TestClient, &Token, &Lease) ==
           STATUS_SUCCESS && Token && WlanRefs == 1);
    assert(Lease.Size == sizeof(Lease) && Lease.Adie == START_ADIE &&
           Lease.Window == (PUCHAR)Aperture && Lease.WindowBytes == sizeof(Aperture) &&
           Lease.EmiOffset == MTK_CONN_WLAN_EMI_FIRST &&
           Lease.EmiBytes == MTK_CONN_WLAN_EMI_END - MTK_CONN_WLAN_EMI_FIRST);
    WlanTestToken = Token;
    return Token;
}

/* WPDMA_INT_MSK as MtkWlan arms it: RX 0/1, TX 0/1/3/15 done, MCU2HOST_SW. */
#define TEST_WLAN_ARMED 0x200800b3U

static BOOLEAN WlanIsr(ULONG Sample, ULONG Mask)
{
    assert(WlanConnected && !RaisedIrql);
    *WLAN_STATUS = Sample;
    *WLAN_MASK = Mask;
    RaisedIrql = 5;
    BOOLEAN Handled = ConnWlanInterrupt(&WlanInterruptObject, &DeviceState[0]);
    RaisedIrql = PASSIVE_LEVEL;
    return Handled;
}

/* GSIV 441 as the GIC sees it after the ISR returned. */
static BOOLEAN WlanLineAsserted(VOID)
{
    return (*WLAN_STATUS & *WLAN_MASK) != 0;
}

static VOID TestWlanInterrupt(VOID)
{
    PVOID Context = WlanInterface.Header.Context;
    assert(WlanInterface.Acquire && WlanInterface.EmiWrite &&
           WlanInterface.SetInterrupt && WlanInterface.Release);
    USHORT SavedFlags = Raw.Descriptors[3].Flags;
    Raw.Descriptors[3].Flags |= CM_RESOURCE_INTERRUPT_LATCHED;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Release(STATUS_SUCCESS);
    Raw.Descriptors[3].Flags = SavedFlags;
    UCHAR SavedShare = Raw.Descriptors[3].ShareDisposition;
    Raw.Descriptors[3].ShareDisposition = CmResourceShareShared;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Release(STATUS_SUCCESS);
    Raw.Descriptors[3].ShareDisposition = SavedShare;

    unsigned Creates = WlanInterruptCreates;
    assert(Prepare() == STATUS_SUCCESS && !WlanConnected && WlanInterruptCreates == Creates);
    ULONGLONG Rejected = 99;
    MTK_CONN_WLAN_LEASE Lease = {.Size = sizeof(Lease)};
    const unsigned BeforeStart = WmtWaits;
    assert(WlanInterface.Acquire(Context, &TestClient, &Rejected, &Lease) == STATUS_DEVICE_NOT_READY &&
           !Rejected && !Lease.Window && !WlanRefs && WmtWaits == BeforeStart);
    assert(Keys[0].LeaseRecord[3] == ConnLeaseNotReady &&
           Keys[0].LeaseRecord[4] == (ULONG)STATUS_DEVICE_NOT_READY && Keys[0].LeaseRecord[5] == 1234);
    assert(Enter() == STATUS_SUCCESS && !WlanConnected && WlanInterruptCreates == Creates);
    CheckScoInterrupt();

    // CONN is up, but no radio may start before the WMT software init.
    unsigned Waits = WmtWaits;
    Lease.Size = sizeof(Lease);
    assert(WlanInterface.Acquire(Context, &TestClient, &Rejected, &Lease) == STATUS_DEVICE_NOT_READY &&
           !Rejected && !WlanRefs && WmtWaits == Waits + 1 && Keys[0].LeaseRecord[3] == ConnLeaseWmtNotReady);
    // The BTIF client completes it while WLAN waits.
    WmtWait = WmtDone;
    unsigned Efuses = EfuseEnds;
    ULONGLONG Token = TestAcquireWlan();
    WmtWait = NULL;
    assert(WmtWaits == Waits + 2 && EfuseEnds == Efuses + 1);
    // WMT survives an orderly end of the BTIF lease.
    EndBt(TRUE);
    Lease.Size = sizeof(Lease);
    assert(WlanInterface.Acquire(Context, &TestClient, &Rejected, &Lease) == STATUS_DEVICE_BUSY &&
           !Rejected && !Lease.Window && WlanRefs == 1);
    UCHAR Data[3] = {0x51, 0x32, 0x13};
    assert(WlanInterface.EmiWrite(Context, Token, MTK_CONN_WLAN_EMI_END - sizeof(Data), Data,
                                  sizeof(Data)) == STATUS_SUCCESS);
    assert(!memcmp(Emi + MTK_CONN_WLAN_EMI_END - sizeof(Data), Data, sizeof(Data)));
    assert(WlanInterface.EmiWrite(Context, Token, MTK_CONN_WLAN_EMI_FIRST - 1, Data, 1) ==
           STATUS_INVALID_PARAMETER);
    assert(WlanInterface.EmiWrite(Context, Token, MTK_CONN_WLAN_EMI_END - 1, Data, 2) ==
           STATUS_INVALID_PARAMETER);
    assert(WlanInterface.EmiWrite(Context, Token + 1, MTK_CONN_WLAN_EMI_FIRST, Data, 1) ==
           STATUS_INVALID_PARAMETER);
    assert(WlanInterface.EmiWrite(Context, Token, MAXULONG, Data, sizeof(Data)) ==
           STATUS_INVALID_PARAMETER);

    FailWlanInterruptCreate = TRUE;
    assert(WlanInterface.SetInterrupt(Context, Token, TRUE) == STATUS_INSUFFICIENT_RESOURCES &&
           !WlanConnected && !DeviceState[0].WlanInterrupt && WlanRefs == 1);
    FailWlanInterruptCreate = FALSE;
    assert(WlanInterface.SetInterrupt(Context, Token, TRUE) == STATUS_SUCCESS && WlanConnected);
    assert(WlanInterface.SetInterrupt(Context, Token, TRUE) == STATUS_SUCCESS && WlanInterruptCreates == Creates + 2);
    assert(WlanInterface.SetInterrupt(Context, Token + 1, FALSE) == STATUS_INVALID_PARAMETER && WlanConnected);
    unsigned Reads = WlanMmioReads, Writes = WlanMmioWrites;
    // Nothing latched and nothing armed: the only FALSE with a live bus.
    assert(!WlanIsr(0, 0) && !DeviceState[0].WlanDpc.Queued);
    assert(WlanMmioReads == Reads + 2 && WlanMmioWrites == Writes);
    // A completion: masked at WFDMA, acked, read back, claimed.
    assert(WlanIsr(0x1000U, TEST_WLAN_ARMED) && !*WLAN_STATUS && !*WLAN_MASK && !WlanLineAsserted());
    assert(WlanMmioReads == Reads + 5 && WlanMmioWrites == Writes + 2 && DeviceState[0].WlanDpc.Queued);
    // MCU2HOST_SW_INT_STA holds bit 29 through the ack: acking alone leaves
    // the line up, the mask drops it.
    WlanStickyStatus = 1U << 29;
    assert(WlanIsr(1U << 29, TEST_WLAN_ARMED) && *WLAN_STATUS == 1U << 29 && !*WLAN_MASK &&
           !WlanLineAsserted());
    // A re-delivery before the client re-armed still acks what latched.
    assert(WlanIsr((1U << 29) | 0x2000U, 0) && *WLAN_STATUS == 1U << 29 && !*WLAN_MASK);
    WlanStickyStatus = 0;
    // Armed with nothing latched (a source outside WPDMA_INT_STA): mask, claim,
    // and still tell the client, which re-arms.
    Writes = WlanMmioWrites;
    assert(WlanIsr(0, TEST_WLAN_ARMED) && !*WLAN_MASK && WlanMmioWrites == Writes + 1);
    // A dead bus cannot be masked here; the client's stop masked and
    // disconnected the line before CONN went down.
    Reads = WlanMmioReads;
    Writes = WlanMmioWrites;
    assert(!WlanIsr(MAXULONG, TEST_WLAN_ARMED) && *WLAN_STATUS == MAXULONG && *WLAN_MASK == TEST_WLAN_ARMED);
    assert(!WlanIsr(CONN_WLAN_DEAD_SAMPLE, TEST_WLAN_ARMED) && *WLAN_STATUS == CONN_WLAN_DEAD_SAMPLE);
    assert(!WlanIsr(0x1000U, MAXULONG) && *WLAN_STATUS == 0x1000U);
    assert(!WlanIsr(0x1000U, CONN_WLAN_DEAD_SAMPLE) && *WLAN_STATUS == 0x1000U);
    assert(WlanMmioReads == Reads + 6 && WlanMmioWrites == Writes &&
           !WlanCallbacks && DeviceState[0].WlanDpc.Queued);
    *WLAN_STATUS = 0;
    *WLAN_MASK = 0;

    // Release drains pending delivery before it drops the client reference.
    assert(WlanInterface.Release(Context, Token, TRUE) == STATUS_SUCCESS &&
           !WlanConnected && !WlanRefs && WlanCallbacks == 1 && WlanStatus == 0x20003000U);
    assert(WlanInterface.SetInterrupt(Context, Token, TRUE) == STATUS_INVALID_PARAMETER);
    assert(TestAcquireWlan() != Token);
    assert(WlanInterface.SetInterrupt(Context, WlanTestToken, TRUE) == STATUS_SUCCESS);
    // The DPC reports a claim that latched no status too: only the client
    // can re-arm WPDMA_INT_MSK.
    assert(WlanIsr(0, TEST_WLAN_ARMED) && !*WLAN_MASK);
    RunWlanDpc();
    assert(WlanCallbacks == 2 && !WlanStatus && !DeviceState[0].WlanPending);
    ReleaseInRevoke = TRUE;
    assert(Exit() == STATUS_SUCCESS && WlanRevokes == 1 && WlanAccessible &&
           !WlanConnected && !WlanRefs && !DriverState.Hardware.Emi);
    ReleaseInRevoke = FALSE;
    assert(!DeviceState[0].WmtReady.Signaled);

    /* An unresolved DMA stop or failed firmware boot asks the BTIF client for
     * a chip reset, which its next Acquire carries out. */
    const UCHAR ReleaseFlags[] = {
        0, MTK_CONN_WLAN_RELEASE_DMA_STOPPED | MTK_CONN_WLAN_RELEASE_FW_RESET
    };
    assert(Enter() == STATUS_SUCCESS);
    for (size_t Case = 0; Case < sizeof(ReleaseFlags) / sizeof(ReleaseFlags[0]); ++Case) {
        if (!BtLease) WmtDone();
        Token = TestAcquireWlan();
        unsigned Calls = ResetCalls, DmaStops = Stops, DmaStarts = Starts;
        assert(WlanInterface.Release(Context, Token, ReleaseFlags[Case]) == STATUS_SUCCESS);
        assert(ResetCalls == Calls + 1 && DeviceState[0].ResetPending && !DeviceState[0].WmtReady.Signaled);
        Lease.Size = sizeof(Lease);
        assert(WlanInterface.Acquire(Context, &TestClient, &Rejected, &Lease) == STATUS_DEVICE_NOT_READY &&
               !Rejected && !WlanRefs && Stops == DmaStops && Keys[0].LeaseRecord[3] == ConnLeaseWmtNotReady);
        // The request reaches the BTIF client once.
        assert(ResetCalls == Calls + 1);
        // A client that ignored it cannot declare WMT ready.
        assert(BtifInterface.WmtReady(Context, BtLease, ResetRequested, &ResetCalls) ==
               STATUS_DEVICE_NOT_READY);
        EndBt(FALSE);
        WmtDone();
        Token = TestAcquireWlan();
        assert(Stops == DmaStops + 1 && Starts == DmaStarts + 1 && !DeviceState[0].WlanUnsafe &&
               !DeviceState[0].WlanFirmwareReset && !DeviceState[0].ResetPending);
        if (Case == 0) {
            assert(WlanInterface.Release(Context, Token, MTK_CONN_WLAN_RELEASE_DMA_STOPPED) == STATUS_SUCCESS);
        }
    }
    // A lost STP link resets CONN under a running WLAN client, which is revoked first.
    unsigned Revokes = WlanRevokes, LinkStops = Stops;
    assert(WlanInterface.SetInterrupt(Context, Token, TRUE) == STATUS_SUCCESS && WlanConnected);
    EndBt(FALSE);
    assert(WlanRefs == 1 && WlanRevokes == Revokes);
    WmtDone();
    assert(WlanRevokes == Revokes + 1 && WlanAccessible && !WlanConnected && !WlanRefs && Stops == LinkStops + 1);
    WlanRevokes = Revokes;
    Token = TestAcquireWlan();
    EndBt(TRUE);
    assert(WlanInterface.SetInterrupt(Context, Token, TRUE) == STATUS_SUCCESS &&
           WlanIsr(1, TEST_WLAN_ARMED) && !*WLAN_MASK);
    Targets[ConnSoc].Callbacks.EvtIoTargetRemoveComplete(&Targets[ConnSoc]);
    assert(WlanRevokes == 2 && !WlanAccessible && WlanCallbacks == 3 && WlanStatus == 1 &&
           !WlanConnected && !WlanRefs);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_DEVICE_BUSY);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    WmtDone();
    Token = TestAcquireWlan();
    EndBt(TRUE);
    assert(WlanInterface.SetInterrupt(Context, Token, TRUE) == STATUS_SUCCESS);
    PowerCallbacks.EvtDeviceSurpriseRemoval(&DeviceState[0]);
    assert(WlanRevokes == 3 && !WlanAccessible && !WlanConnected && !WlanRefs);
    // A removal wakes every WMT waiter at once.
    unsigned RemovedWaits = WmtWaits;
    Lease.Size = sizeof(Lease);
    assert(WlanInterface.Acquire(Context, &TestClient, &Rejected, &Lease) == STATUS_DEVICE_REMOVED &&
           WmtWaits == RemovedWaits && !WlanRefs);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_DEVICE_BUSY);
}

static VOID TestWlanRecovery(VOID)
{
    PVOID Context = WlanRecovery.Header.Context;
    const unsigned Waits = WmtWaits;
    MTK_CONN_WLAN_LEASE Lease = {.Size = sizeof(Lease)};
    ULONGLONG Token = 0;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    AwaitWlanReady();
    AwaitWlanReady();
    assert(WlanRefs == 1 && !WlanReadyCalls);
    MTK_CONN_WLAN_CLIENT Other = TestClient;
    Other.Context = &OtherRefs;
    assert(WlanRecovery.AcquireWhenReady(Context, &Other, WlanTestReady,
                                         &Token, &Lease) == STATUS_DEVICE_BUSY);
    WlanRecovery.CancelReady(Context, Other.Context);
    assert(WlanRefs == 1 && !OtherRefs && !Token);
    WlanRecovery.CancelReady(Context, TestClient.Context);
    WlanRecovery.CancelReady(Context, TestClient.Context);
    assert(!WlanRefs);
    WmtDone();
    assert(!WlanReadyCalls);

    /* Revoke, then request the next lease before CONN finishes the reset. */
    Token = TestAcquireWlan();
    EndBt(FALSE);
    ReleaseInRevoke = RearmInRevoke = TRUE;
    WmtDone();
    ReleaseInRevoke = RearmInRevoke = FALSE;
    assert(WlanReadyCalls == 1 && !WlanRefs && !DeviceState[0].WlanToken);

    /* A second reset races the queued notification and must rearm it. */
    EndBt(FALSE);
    AwaitWlanReady();
    assert(WlanRefs == 1);
    WmtDone();
    assert(WlanReadyCalls == 2 && !WlanRefs);
    Lease.Size = sizeof(Lease);
    assert(WlanRecovery.AcquireWhenReady(Context, &TestClient, WlanTestReady,
                                         &Token, &Lease) == STATUS_SUCCESS);
    assert(Token && Token != WlanTestToken && Lease.Window == (PUCHAR)Aperture && WlanRefs == 1);
    assert(WlanInterface.Release(Context, Token, MTK_CONN_WLAN_RELEASE_DMA_STOPPED) == STATUS_SUCCESS);
    EndBt(FALSE);
    AwaitWlanReady();
    PowerCallbacks.EvtDeviceSurpriseRemoval(&DeviceState[0]);
    assert(!WlanRefs && WlanReadyCalls == 2 && WmtWaits == Waits);
    Lease.Size = sizeof(Lease);
    assert(WlanRecovery.AcquireWhenReady(Context, &TestClient, WlanTestReady,
                                         &Token, &Lease) == STATUS_DEVICE_REMOVED);
    assert(!Token && !Lease.Window && !WlanRefs && WmtWaits == Waits);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_DEVICE_BUSY);
}

/* Recorded running stage at each step of a full start, in order. */
static const ULONG FullStart[] = {
    2, 2,                               // CONN window and RGU reset, EMI record
    3, 3,                               // SCO mask map and interrupt 439
    4, 4,                               // SoC power and GPIO pin providers
    5,                                  // ROM images
    6,                                  // D0Entry stop of a leftover journal
    8, 8, 8,                            // provider interfaces, MtkConnStart entry
    9, MtkConnStagePmicAdmission,       // EMI, PRM admission
    10, 11, 12, 13,                     // SoC lease, pin lease, A-die, power-on
    14, 15, 16,                         // BT, WIFI, MCU ROM
    17, 18                              // MCU reset release, check
};

static VOID StartStop(ULONG Interrupted)
{
    assert(Prepare() == STATUS_SUCCESS && Keys[0].Interrupted == Interrupted);
    assert(Enter() == STATUS_SUCCESS);
    assert(Keys[0].WlanEmiStatus == (ULONG)STATUS_OBJECT_NAME_NOT_FOUND);
    Recorded(MtkConnStageStarted, STATUS_SUCCESS, START_ADIE);
    Ended();
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    Ended();
}

static void TestStartRecord(void)
{
    BootDiagnostics = FALSE;
    CrashWritten = TRUE;
    CrashAt = MtkConnStageInterfaces;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && Exit() == STATUS_SUCCESS);
    assert(!Crashed);
    Recorded(MtkConnStageStarted, STATUS_SUCCESS, START_ADIE);
    Release(STATUS_SUCCESS);
    CrashAt = 0;
    BootDiagnostics = TRUE;

    // Each stage is recorded as pending before it runs.
    Track = TRUE;
    SeenCount = 0;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    Track = FALSE;
    Ended();
    assert(SeenCount == RTL_NUMBER_OF(FullStart) && !memcmp(Seen, FullStart, sizeof(FullStart)));
    Recorded(MtkConnStageStarted, STATUS_SUCCESS, START_ADIE);
    // Leaving D0 after a completed start writes nothing.
    unsigned Writes = Keys[0].Writes;
    assert(Exit() == STATUS_SUCCESS && Keys[0].Writes == Writes);
    // Only a resume from S4 loses and clears the entire EMI.
    assert(Enter() == STATUS_SUCCESS && StartSawCleared && Exit() == STATUS_SUCCESS);
    SystemAction = PowerActionSleep;
    assert(Enter() == STATUS_SUCCESS && StartSawCleared && Exit() == STATUS_SUCCESS);
    SystemAction = PowerActionHibernate;
    assert(Enter() == STATUS_SUCCESS && !StartSawCleared && Exit() == STATUS_SUCCESS);
    SystemAction = PowerActionNone;
    Release(STATUS_SUCCESS);
    Ended();

    // A clean failure records its stage; the next power-up starts again.
    assert(Prepare() == STATUS_SUCCESS);
    StartLast = MtkConnStageRomWifi;
    StartStatus = STATUS_IO_TIMEOUT;
    assert(Enter() == STATUS_IO_TIMEOUT);
    Recorded(MtkConnStageRomWifi, STATUS_IO_TIMEOUT, START_ADIE);
    Ended();
    StartLast = MtkConnStageSocLease;
    assert(Enter() == STATUS_IO_TIMEOUT);
    Recorded(MtkConnStageSocLease, STATUS_IO_TIMEOUT, 0);
    Ended();
    StartLast = MtkConnStageCheck;
    StartStatus = STATUS_SUCCESS;
    assert(Enter() == STATUS_SUCCESS);
    Recorded(MtkConnStageStarted, STATUS_SUCCESS, START_ADIE);
    Ended();
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);

    // KMDF could not connect the interrupts: D0Exit ends the start.
    assert(Prepare() == STATUS_SUCCESS);
    assert(PowerCallbacks.EvtDeviceD0Entry(&DeviceState[0], WdfPowerDeviceD3) == STATUS_SUCCESS);
    assert(DeviceState[0].Starting && Running(Keys[0].Record) == MtkConnStageConnect);
    assert(PowerCallbacks.EvtDeviceD0Exit(&DeviceState[0], WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Recorded(MtkConnStageConnect, STATUS_REQUEST_ABORTED, WdfPowerDeviceD3Final);
    Ended();
    Release(STATUS_SUCCESS);

    // The stop that unwinds a failed stage is recorded apart from it, naming
    // both; the final record keeps the failed stage.
    const ULONG UnwindRomWifi = MtkConnStageStop | (MtkConnStageRomWifi << 16);
    assert(Prepare() == STATUS_SUCCESS);
    StartLast = MtkConnStageRomWifi;
    StartStatus = STATUS_IO_TIMEOUT;
    Track = TRUE;
    SeenCount = 0;
    assert(Enter() == STATUS_IO_TIMEOUT);
    Track = FALSE;
    // ...RomWifi stage, its unwinding stop, then D0Exit finds CONN stopped.
    assert(SeenCount >= 3 && Seen[SeenCount - 3] == MtkConnStageRomWifi &&
           Seen[SeenCount - 2] == UnwindRomWifi && Seen[SeenCount - 1] == 0);
    Recorded(MtkConnStageRomWifi, STATUS_IO_TIMEOUT, START_ADIE);
    Ended();
    // A reset inside that stop is reported by the next start, which runs.
    CrashWritten = TRUE;
    CrashAt = UnwindRomWifi;
    assert(Enter() == STATUS_IO_TIMEOUT);
    Release(STATUS_SUCCESS);
    StartLast = MtkConnStageCheck;
    StartStatus = STATUS_SUCCESS;
    Reboot();
    StartStop(UnwindRomWifi);

    // When those stops fail, D0Exit retries them and keeps the record.
    unsigned PriorFailures = Failures;
    assert(Prepare() == STATUS_SUCCESS);
    StartLast = MtkConnStageMcuBoot;
    StartStatus = STATUS_DEVICE_NOT_READY;
    FailStop = TRUE;
    unsigned PriorStops = Stops;
    // The stops of D0Entry (nothing to do), of the failed start and of D0Exit.
    assert(Enter() == STATUS_DEVICE_NOT_READY && Stops == PriorStops + 3);
    assert(Failures == PriorFailures + 2 && DriverState.Hardware.Emi);
    Recorded(MtkConnStageMcuBoot, STATUS_DEVICE_NOT_READY, START_ADIE);
    assert(Keys[0].FailureRecord[0] == (ULONG)STATUS_DEVICE_NOT_READY &&
           Keys[0].FailureRecord[1] == (ULONG)STATUS_IO_TIMEOUT);
    Ended();
    // The leases the failed stops kept are released by the next stop that works.
    FailStop = FALSE;
    StartLast = MtkConnStageCheck;
    StartStatus = STATUS_SUCCESS;
    Release(STATUS_DEVICE_BUSY);
    StartStop(0);

    // A reset inside any stage never refuses the next start: that start
    // reports the stage once if Windows had persisted it before the reset.
    for (ULONG Stage = MtkConnStageResources; Stage <= MtkConnStageCheck; ++Stage) {
        for (unsigned Case = 0; Case < 2; ++Case) {
            CrashWritten = Case == 1;
            // A completed start is on disk by the time of the next boot.
            memcpy(Keys[0].DurableRecord, Keys[0].Record, sizeof(Keys[0].Record));
            CrashAt = Stage;
            assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && Exit() == STATUS_SUCCESS);
            Release(STATUS_SUCCESS);
            Reboot();
            StartStop(CrashWritten ? Stage : 0);
            StartStop(0);
        }
    }

    // The registry only keeps the record: its failures never stop a start.
    KeyFail = TRUE;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    KeyFail = FALSE;
    SetFail = TRUE;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    SetFail = FALSE;
    // Above PASSIVE_LEVEL the registry is never opened.
    unsigned Opens = KeyOpens;
    RaisedIrql = 2;
    ConnRecordStart(&DeviceState[0], MtkConnStageEmi, STATUS_IO_TIMEOUT, 0);
    RaisedIrql = 0;
    assert(KeyOpens == Opens);
    StartStop(0);
}

static BOOLEAN FireScoInterrupt(VOID)
{
    assert(RaisedIrql == PASSIVE_LEVEL);
    RaisedIrql = DISPATCH_LEVEL + 1;
    BOOLEAN Claimed = ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0);
    RaisedIrql = PASSIVE_LEVEL;
    return Claimed;
}

static void EncodeDuringDriverTest(MTK_HFP_CVSD_ENCODER *State, const int16_t *Samples,
                                   uint8_t *Bytes, size_t Frames)
{
    assert(Lock && RaisedIrql == PASSIVE_LEVEL && !ScoInterruptLockDepth);
    MtkHfpCvsdEncode(State, Samples, Bytes, Frames);
    if (InterruptWhileEncoding) {
        InterruptWhileEncoding = FALSE;
        volatile ULONG *Control = (volatile ULONG *)((PUCHAR)Aperture + CONN_SCO_CONTROL_OFFSET);
        *Control = CONN_SCO_BUS_ASLEEP;
        assert(FireScoInterrupt());
    }
}

static VOID CheckScoStreamInterface(VOID)
{
    const ULONG RxOffset = 0x0120U, TxOffset = 0x0420U;
    UCHAR *Sram = (UCHAR *)Aperture + CONN_SCO_SRAM_START;
    volatile ULONG *Pointers = (volatile ULONG *)((UCHAR *)Aperture + CONN_SCO_REGISTER_FIRST);
    volatile ULONG *Control = (volatile ULONG *)((UCHAR *)Aperture + CONN_SCO_CONTROL_OFFSET);
    UCHAR Tx[3 * MTK_SCO_TX_BYTES];
    MTK_SCO_RX_BLOCK Rx[6];
    ULONG Count = 8;
    ULONGLONG Token, Next, Btif;
    for (ULONG Index = 0; Index < sizeof(Tx); Index++) Tx[Index] = (UCHAR)(Index + 1);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    PVOID Device = ScoInterface.Header.Context;
    ScoInterface.Header.InterfaceReference(Device);
    assert(ScoInterface.Acquire(Device, MTK_SCO_RX | MTK_SCO_TX, MTK_SCO_CVSD, &Token) ==
           STATUS_DEVICE_NOT_READY && !Token);
    assert(BtifInterface.Acquire(BtifInterface.Header.Context, &Btif) == STATUS_SUCCESS && Btif);

    InfraScoMask = MTK_CONN_SCO_IRQ_MASK | 0x400U;
    *Control = CONN_SCO_CONTROL_INTERRUPT;
    InfraWriteIgnored = TRUE;
    assert(ScoInterface.Acquire(Device, MTK_SCO_RX | MTK_SCO_TX, MTK_SCO_CVSD, &Token) ==
           STATUS_IO_DEVICE_ERROR && !Token && !DeviceState[0].ScoToken);
    InfraWriteIgnored = FALSE;
    *Control = CONN_SCO_CONTROL_INTERRUPT;
    assert(ScoInterface.Acquire(Device, MTK_SCO_RX | MTK_SCO_TX, MTK_SCO_CVSD, &Token) ==
           STATUS_SUCCESS && Token && InfraScoMask == 0x400U && !(*Control & CONN_SCO_CONTROL_INTERRUPT));
    assert(ScoInterface.Acquire(Device, MTK_SCO_TX, MTK_SCO_CVSD, &Next) == STATUS_DEVICE_BUSY && !Next);
    assert(!FireScoInterrupt() && DeviceState[0].ScoToken == Token && InfraScoMask == 0x400U);

    Pointers[0] = 0x18080000U | RxOffset;
    Pointers[1] = 0x18080000U | TxOffset;
    memset(Sram + RxOffset, 0x55, sizeof(Tx));
    memset(Sram + TxOffset, 0, sizeof(Tx));
    assert(ScoInterface.QueueTx(Device, Token, Tx, 3) == STATUS_SUCCESS);
    *Control = CONN_SCO_CONTROL_INTERRUPT | (1U << 25) | (1U << 18) | 7U; // 3 contiguous 60-byte slots.
    unsigned PriorWrites = ScoSramWrites32;
    assert(FireScoInterrupt() && !(*Control & (CONN_SCO_CONTROL_INTERRUPT | CONN_SCO_CONTROL_TX_UNDERFLOW)));
    assert(InfraScoMask == 0x400U && ScoSramWrites32 == PriorWrites + sizeof(Tx)/4);
    assert(!memcmp(Sram + TxOffset, Tx, sizeof(Tx)));
    // The initial IRQ can contain a stale packet left by the firmware.
    assert(ScoInterface.ReadRx(Device, Token, Rx, RTL_NUMBER_OF(Rx), &Count) == STATUS_SUCCESS && !Count);

    memset(Sram + RxOffset, 0xcc, 6 * 32);
    memset(Sram + TxOffset, 0xa5, 6 * 32);
    for (ULONG Slot = 0; Slot < 6; Slot++) memset(Sram + RxOffset + Slot * 32, (int)(Slot + 0x31), 30);
    assert(ScoInterface.QueueTx(Device, Token, Tx, 3) == STATUS_SUCCESS);
    *Control = CONN_SCO_CONTROL_INTERRUPT | (1U << 25) | 0x00600015U; // 6 padded 30-byte slots.
    PriorWrites = ScoSramWrites16;
    unsigned PriorReads = ScoSramReads16;
    assert(FireScoInterrupt() && InfraScoMask == 0x400U);
    assert(!(*Control & CONN_SCO_CONTROL_CLEAR_MASK));
    assert(ScoSramReads16 == PriorReads + 90 && ScoSramWrites16 == PriorWrites + 90);
    for (ULONG Slot = 0; Slot < 6; Slot++) {
        assert(!memcmp(Sram + TxOffset + Slot * 32, Tx + Slot * 30, 30));
        assert(Sram[TxOffset + Slot * 32 + 30] == 0xa5 && Sram[TxOffset + Slot * 32 + 31] == 0xa5);
    }
    assert(ScoInterface.ReadRx(Device, Token, Rx, RTL_NUMBER_OF(Rx), &Count) == STATUS_SUCCESS && Count == 6);
    for (ULONG Slot = 0; Slot < Count; Slot++) {
        assert(Rx[Slot].Data[0] == Slot + 0x31 && Rx[Slot].Data[29] == Slot + 0x31);
        assert(Rx[Slot].Valid == ((Slot & 1U) ? 0 : 1));
    }

    // A firmware ACK that does not take must close the always-on gate before
    // the level interrupt can repeat at DIRQL. The old token is withdrawn.
    ScoStickyBits = CONN_SCO_CONTROL_INTERRUPT;
    *Control = CONN_SCO_CONTROL_INTERRUPT | (1U << 25) | 7U;
    assert(FireScoInterrupt() && InfraScoMask == (MTK_CONN_SCO_IRQ_MASK | 0x400U));
    assert(!DeviceState[0].ScoToken &&
           ScoInterface.QueueTx(Device, Token, Tx, 3) == STATUS_INVALID_PARAMETER);
    ScoStickyBits = 0;
    *Control = 0;
    assert(ScoInterface.Acquire(Device, MTK_SCO_RX, MTK_SCO_MSBC, &Next) == STATUS_SUCCESS && Next > Token);
    assert(ScoInterface.Release(Device, Next) == STATUS_SUCCESS &&
           InfraScoMask == (MTK_CONN_SCO_IRQ_MASK | 0x400U));
    assert(ScoInterface.Acquire(Device, MTK_SCO_RX, MTK_SCO_MSBC, &Next) == STATUS_SUCCESS);
    InfraWriteIgnored = TRUE;
    assert(ScoInterface.Release(Device, Next) == STATUS_IO_DEVICE_ERROR &&
           !DeviceState[0].ScoToken && InfraScoMask == 0x400U);
    InfraWriteIgnored = FALSE;
    assert(FireScoInterrupt() && InfraScoMask == (MTK_CONN_SCO_IRQ_MASK | 0x400U));

    assert(ScoInterface.Acquire(Device, MTK_SCO_RX, MTK_SCO_CVSD, &Next) == STATUS_SUCCESS);
    unsigned WindowWrites = ScoMmioWrites;
    assert(PowerCallbacks.EvtDeviceD0ExitPreInterruptsDisabled(&DeviceState[0], WdfPowerDeviceD3) == STATUS_SUCCESS);
    assert(!DeviceState[0].ScoToken && !DeviceState[0].ScoInterruptReady &&
           InfraScoMask == (MTK_CONN_SCO_IRQ_MASK | 0x400U) && ScoMmioWrites == WindowWrites);
    assert(ScoInterface.Acquire(Device, MTK_SCO_RX, MTK_SCO_CVSD, &Token) == STATUS_DEVICE_NOT_READY && !Token);
    assert(BtifInterface.Release(BtifInterface.Header.Context, Btif, TRUE) == STATUS_SUCCESS);
    assert(Exit() == STATUS_SUCCESS);
    ScoInterface.Header.InterfaceDereference(Device);
    Release(STATUS_SUCCESS);
}

static VOID CheckScoPcmInterface(VOID)
{
    UCHAR *Sram = (UCHAR *)Aperture + CONN_SCO_SRAM_START;
    const ULONG RxOffset = 0x0120U, TxOffset = 0x0420U;
    volatile ULONG *Pointers = (volatile ULONG *)((PUCHAR)Aperture + CONN_SCO_REGISTER_FIRST);
    volatile ULONG *Control = (volatile ULONG *)((PUCHAR)Aperture + CONN_SCO_CONTROL_OFFSET);
    const ULONG Profile = CONN_SCO_CONTROL_INTERRUPT | (1U << 25) | (1U << 18);
    const ULONG TxFrames = 3 * MTK_CONN_SCO_PCM_TX_FRAMES, RxFrames = 6 * MTK_CONN_SCO_PCM_RX_FRAMES;
    int16_t Tx[MTK_SCO_TX_QUEUE * MTK_CONN_SCO_PCM_TX_FRAMES];
    int16_t Rx[6 * MTK_CONN_SCO_PCM_RX_FRAMES], ExpectedRx[6 * MTK_CONN_SCO_PCM_RX_FRAMES];
    UCHAR Encoded[MTK_SCO_TX_QUEUE * MTK_SCO_TX_BYTES], Tail[3 * MTK_SCO_TX_BYTES];
    MTK_HFP_CVSD_ENCODER Encoder;
    MTK_HFP_CVSD_DECODER Decoder;
    ULONG Count = 7;
    ULONGLONG Token, Next, Btif;

    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Tx); Index++)
        Tx[Index] = (int16_t)(((int)(Index % 37) - 18) * 800);
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    assert(BtifInterface.Acquire(BtifInterface.Header.Context, &Btif) == STATUS_SUCCESS);
    PVOID Device = ScoPcmInterface.Header.Context;
    ScoPcmInterface.Header.InterfaceReference(Device);
    InfraScoMask = MTK_CONN_SCO_IRQ_MASK;
    *Control = 0;
    assert(ScoPcmInterface.Acquire(Device, MTK_SCO_RX | MTK_SCO_TX, &Token) == STATUS_SUCCESS && Token);
    assert(ScoInterface.QueueTx(Device, Token, Encoded, 1) == STATUS_INVALID_PARAMETER);
    assert(ScoInterface.Release(Device, Token) == STATUS_INVALID_PARAMETER);

    MtkHfpCvsdResetEncoder(&Encoder);
    MtkHfpCvsdEncode(&Encoder, Tx, Encoded, TxFrames);
    assert(ScoPcmInterface.QueueTx(Device, Token, Tx, 1) == STATUS_SUCCESS);
    assert(ScoPcmInterface.QueueTx(Device, Token, Tx + MTK_CONN_SCO_PCM_TX_FRAMES, 2) == STATUS_SUCCESS);
    Pointers[0] = 0x18080000U | RxOffset;
    Pointers[1] = 0x18080000U | TxOffset;
    memcpy(Sram + RxOffset, Encoded, RxFrames);
    *Control = Profile | 7U;
    assert(FireScoInterrupt() && !memcmp(Sram + TxOffset, Encoded, TxFrames));
    assert(ScoPcmInterface.ReadRx(Device, Token, Rx, 6, &Count) == STATUS_SUCCESS && !Count);

    *Control = Profile | 3U; // Two invalid RX blocks at the tail of the batch.
    assert(FireScoInterrupt());
    MtkHfpCvsdResetDecoder(&Decoder);
    MtkHfpCvsdDecode(&Decoder, Encoded, ExpectedRx, 4 * MTK_CONN_SCO_PCM_RX_FRAMES);
    MtkHfpCvsdConceal(&Decoder, ExpectedRx + 4 * MTK_CONN_SCO_PCM_RX_FRAMES,
                      2 * MTK_CONN_SCO_PCM_RX_FRAMES);
    assert(ScoPcmInterface.ReadRx(Device, Token, Rx, 2, &Count) == STATUS_SUCCESS && Count == 2);
    assert(ScoPcmInterface.ReadRx(Device, Token, Rx + 2 * MTK_CONN_SCO_PCM_RX_FRAMES,
                                  4, &Count) == STATUS_SUCCESS && Count == 4);
    assert(!memcmp(Rx, ExpectedRx, sizeof(Rx)));

    Pointers[0] = CONN_SCO_BUS_ASLEEP;
    *Control = Profile | 7U;
    assert(FireScoInterrupt());
    Pointers[0] = 0x18080000U | RxOffset;
    *Control = Profile | 7U;
    assert(FireScoInterrupt());
    MtkHfpCvsdResetDecoder(&Decoder);
    MtkHfpCvsdDecode(&Decoder, Encoded, ExpectedRx, RxFrames);
    assert(ScoPcmInterface.ReadRx(Device, Token, Rx, 6, &Count) == STATUS_SUCCESS && Count == 6);
    assert(!memcmp(Rx, ExpectedRx, sizeof(Rx)));  // The lost batch reset decoder history.

    // The failed write must leave the predictor unchanged for the next accepted data.
    assert(ScoPcmInterface.QueueTx(Device, Token, Tx, MTK_SCO_TX_QUEUE) == STATUS_SUCCESS);
    MtkHfpCvsdEncode(&Encoder, Tx, Encoded, RTL_NUMBER_OF(Tx));
    assert(ScoPcmInterface.QueueTx(Device, Token, Tx + TxFrames, 1) == STATUS_DEVICE_BUSY);
    *Control = Profile | 7U;
    assert(FireScoInterrupt() && !memcmp(Sram + TxOffset, Encoded, TxFrames));
    MtkHfpCvsdEncode(&Encoder, Tx, Tail, TxFrames);
    assert(ScoPcmInterface.QueueTx(Device, Token, Tx, 3) == STATUS_SUCCESS);
    for (ULONG Index = 1; Index < MTK_SCO_TX_QUEUE / 3; Index++) {
        *Control = Profile | 7U;
        assert(FireScoInterrupt() && !memcmp(Sram + TxOffset, Encoded + Index * TxFrames, TxFrames));
    }
    *Control = Profile | 7U;
    assert(FireScoInterrupt() && !memcmp(Sram + TxOffset, Tail, sizeof(Tail)));
    assert(ScoPcmInterface.Release(Device, Token) == STATUS_SUCCESS);

    assert(ScoPcmInterface.Acquire(Device, MTK_SCO_TX, &Next) == STATUS_SUCCESS && Next > Token);
    assert(ScoPcmInterface.ReadRx(Device, Next, Rx, 6, &Count) == STATUS_INVALID_DEVICE_STATE && !Count);
    InterruptWhileEncoding = TRUE;
    unsigned PriorWrites = ScoSramWrites16 + ScoSramWrites32;
    assert(ScoPcmInterface.QueueTx(Device, Next, Tx, 3) == STATUS_INVALID_PARAMETER &&
           !InterruptWhileEncoding && !DeviceState[0].ScoToken && !DeviceState[0].ScoStream.TxCount &&
           ScoSramWrites16 + ScoSramWrites32 == PriorWrites);
    *Control = 0;
    assert(ScoPcmInterface.Acquire(Device, MTK_SCO_TX, &Next) == STATUS_SUCCESS && Next > Token);
    assert(ScoPcmInterface.QueueTx(Device, Next, Tx, 3) == STATUS_SUCCESS);
    MtkHfpCvsdResetEncoder(&Encoder);
    MtkHfpCvsdEncode(&Encoder, Tx, Encoded, TxFrames);
    *Control = Profile | 7U;
    assert(FireScoInterrupt() && !memcmp(Sram + TxOffset, Encoded, TxFrames));
    assert(PowerCallbacks.EvtDeviceD0ExitPreInterruptsDisabled(&DeviceState[0], WdfPowerDeviceD3) == STATUS_SUCCESS);
    assert(InfraScoMask == MTK_CONN_SCO_IRQ_MASK && !DeviceState[0].ScoToken);
    assert(BtifInterface.Release(BtifInterface.Header.Context, Btif, TRUE) == STATUS_SUCCESS);
    assert(Exit() == STATUS_SUCCESS);
    ScoPcmInterface.Header.InterfaceDereference(Device);
    Release(STATUS_SUCCESS);
}

static VOID CheckScoPcmProgress(PVOID Device, ULONGLONG Token, ULONGLONG ExpectedFrames, ULONG ExpectedQueue)
{
    ULONGLONG Frames = (ULONGLONG)-1;
    ULONG Queued = MAXULONG;
    assert(ScoPcmV2.GetTxProgress(Device, Token, &Frames, &Queued) == STATUS_SUCCESS);
    assert(Frames == ExpectedFrames && Queued == ExpectedQueue);
}

static VOID CheckScoPcmReset(PVOID Device, ULONGLONG Token, ULONG Directions)
{
    unsigned Reads = ScoMmioReads, Writes = ScoMmioWrites;
    unsigned AonReads = InfraReads, AonWrites = InfraWrites;
    assert(ScoPcmV2.ResetDirections(Device, Token, Directions) == STATUS_SUCCESS);
    assert(ScoMmioReads == Reads && ScoMmioWrites == Writes &&
           InfraReads == AonReads && InfraWrites == AonWrites);
}

static VOID CheckScoPcmV2(VOID)
{
    enum { TxFrames = 3 * MTK_CONN_SCO_PCM_TX_FRAMES, RxFrames = 6 * MTK_CONN_SCO_PCM_RX_FRAMES };
    const ULONG RxOffset = 0x0120U, TxOffset = 0x0420U;
    const ULONG Profile = CONN_SCO_CONTROL_INTERRUPT | (1U << 25) | (1U << 18) | 7U;
    UCHAR *Sram = (UCHAR *)Aperture + CONN_SCO_SRAM_START;
    volatile ULONG *Pointers = (volatile ULONG *)((PUCHAR)Aperture + CONN_SCO_REGISTER_FIRST);
    volatile ULONG *Control = (volatile ULONG *)((PUCHAR)Aperture + CONN_SCO_CONTROL_OFFSET);
    int16_t Tx[2 * TxFrames], Rx[RxFrames], ExpectedRx[RxFrames];
    UCHAR Encoded[TxFrames], Incoming[RxFrames];
    MTK_HFP_CVSD_ENCODER Encoder;
    MTK_HFP_CVSD_DECODER Decoder;
    ULONGLONG Token, Next, Btif;
    ULONG Count;

    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Tx); ++Index)
        Tx[Index] = (int16_t)(((int)(Index % 41) - 20) * 590);
    for (ULONG Index = 0; Index < sizeof(Incoming); ++Index)
        Incoming[Index] = (UCHAR)(Index * 73U + 0x12U);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    assert(BtifInterface.Acquire(BtifInterface.Header.Context, &Btif) == STATUS_SUCCESS);
    const MTK_CONN_SCO_PCM_INTERFACE *Pcm = &ScoPcmV2.V1;
    PVOID Device = Pcm->Header.Context;
    Pcm->Header.InterfaceReference(Device);
    InfraScoMask = MTK_CONN_SCO_IRQ_MASK | 0x400U;
    *Control = 0;
    assert(Pcm->Acquire(Device, MTK_SCO_RX | MTK_SCO_TX, &Token) == STATUS_SUCCESS && Token);
    CheckScoPcmProgress(Device, Token, 0, 0);
    assert(ScoPcmV2.ResetDirections(Device, Token, 0) == STATUS_INVALID_PARAMETER);
    assert(ScoPcmV2.ResetDirections(Device, Token, 4) == STATUS_INVALID_PARAMETER);

    // A V1 queue call can use the same PCM lease. Admission and a missed
    // controller TX pointer leave the playback position unchanged.
    assert(ScoPcmInterface.QueueTx(Device, Token, Tx, 3) == STATUS_SUCCESS);
    CheckScoPcmProgress(Device, Token, 0, 3);
    Pointers[0] = 0x18080000U | RxOffset;
    Pointers[1] = CONN_SCO_BUS_ASLEEP;
    memcpy(Sram + RxOffset, Incoming, sizeof(Incoming));
    unsigned TxWrites = ScoSramWrites32;
    *Control = Profile;
    assert(FireScoInterrupt() && ScoSramWrites32 == TxWrites);
    CheckScoPcmProgress(Device, Token, 0, 3);

    Pointers[1] = 0x18080000U | TxOffset;
    MtkHfpCvsdResetEncoder(&Encoder);
    MtkHfpCvsdEncode(&Encoder, Tx, Encoded, TxFrames);
    *Control = Profile;
    assert(FireScoInterrupt() && !memcmp(Sram + TxOffset, Encoded, sizeof(Encoded)));
    CheckScoPcmProgress(Device, Token, TxFrames, 0);

    MtkHfpCvsdResetDecoder(&Decoder);
    MtkHfpCvsdDecode(&Decoder, Incoming, ExpectedRx, RxFrames);
    assert(Pcm->ReadRx(Device, Token, Rx, 2, &Count) == STATUS_SUCCESS && Count == 2);
    const ULONG Prefix = 2 * MTK_CONN_SCO_PCM_RX_FRAMES;
    assert(!memcmp(Rx, ExpectedRx, Prefix * sizeof(Rx[0])));

    // TX reset discards admitted data, resets its predictor, and leaves the
    // unread RX data and already-running decoder intact.
    assert(Pcm->QueueTx(Device, Token, Tx, 3) == STATUS_SUCCESS);
    CheckScoPcmReset(Device, Token, MTK_SCO_TX);
    CheckScoPcmProgress(Device, Token, TxFrames, 0);
    assert(Pcm->ReadRx(Device, Token, Rx, 6, &Count) == STATUS_SUCCESS && Count == 4);
    assert(!memcmp(Rx, ExpectedRx + Prefix, (RxFrames - Prefix) * sizeof(Rx[0])));
    MtkHfpCvsdResetEncoder(&Encoder);
    MtkHfpCvsdEncode(&Encoder, Tx + TxFrames, Encoded, TxFrames);
    assert(Pcm->QueueTx(Device, Token, Tx + TxFrames, 3) == STATUS_SUCCESS);
    *Control = Profile;
    assert(FireScoInterrupt() && !memcmp(Sram + TxOffset, Encoded, sizeof(Encoded)));
    CheckScoPcmProgress(Device, Token, 2 * TxFrames, 0);

    // RX reset drops the queued RX data and skips the next stale packet.
    // The queued TX batch still transfers with its original encoder history.
    MtkHfpCvsdEncode(&Encoder, Tx, Encoded, TxFrames);
    assert(Pcm->QueueTx(Device, Token, Tx, 3) == STATUS_SUCCESS);
    CheckScoPcmReset(Device, Token, MTK_SCO_RX);
    CheckScoPcmProgress(Device, Token, 2 * TxFrames, 3);
    assert(Pcm->ReadRx(Device, Token, Rx, 6, &Count) == STATUS_SUCCESS && !Count);
    unsigned RxReads = ScoSramReads32;
    *Control = Profile;
    assert(FireScoInterrupt() && ScoSramReads32 == RxReads &&
           !memcmp(Sram + TxOffset, Encoded, sizeof(Encoded)));
    CheckScoPcmProgress(Device, Token, 3 * TxFrames, 0);
    assert(Pcm->ReadRx(Device, Token, Rx, 6, &Count) == STATUS_SUCCESS && !Count);
    *Control = Profile;
    assert(FireScoInterrupt());
    assert(Pcm->ReadRx(Device, Token, Rx, 6, &Count) == STATUS_SUCCESS && Count == 6);
    assert(!memcmp(Rx, ExpectedRx, sizeof(Rx)));
    CheckScoPcmProgress(Device, Token, 3 * TxFrames, 0);

    // An IRQ fault retires the token even if the payload had reached SRAM.
    assert(Pcm->QueueTx(Device, Token, Tx, 3) == STATUS_SUCCESS);
    ScoStickyBits = CONN_SCO_CONTROL_INTERRUPT;
    *Control = Profile;
    assert(FireScoInterrupt() && (InfraScoMask & MTK_CONN_SCO_IRQ_MASK));
    ULONGLONG Frames = (ULONGLONG)-1;
    ULONG Queued = MAXULONG;
    assert(ScoPcmV2.GetTxProgress(Device, Token, &Frames, &Queued) == STATUS_INVALID_PARAMETER);
    assert(Frames == (ULONGLONG)-1 && Queued == MAXULONG);
    assert(ScoPcmV2.ResetDirections(Device, Token, MTK_SCO_TX) == STATUS_INVALID_PARAMETER);
    ScoStickyBits = 0;
    *Control = 0;
    assert(Pcm->Acquire(Device, MTK_SCO_RX, &Next) == STATUS_SUCCESS && Next > Token);
    assert(ScoPcmV2.ResetDirections(Device, Next, MTK_SCO_RX | MTK_SCO_TX) == STATUS_INVALID_DEVICE_STATE);
    assert(ScoPcmV2.GetTxProgress(Device, Next, &Frames, &Queued) == STATUS_INVALID_DEVICE_STATE);
    assert(Pcm->Release(Device, Next) == STATUS_SUCCESS);
    assert(Pcm->Acquire(Device, MTK_SCO_TX, &Next) == STATUS_SUCCESS);
    CheckScoPcmProgress(Device, Next, 0, 0);
    assert(ScoPcmInterface.Release(Device, Next) == STATUS_SUCCESS);
    assert(BtifInterface.Release(BtifInterface.Header.Context, Btif, TRUE) == STATUS_SUCCESS);
    assert(Exit() == STATUS_SUCCESS);
    Pcm->Header.InterfaceDereference(Device);
    Release(STATUS_SUCCESS);
}

int main(void)
{
    UNICODE_STRING Path;
    RtlInitUnicodeString(&Path, L"Mock");
    assert(DriverEntry(&DriverObject, &Path) == STATUS_SUCCESS);
    assert(DriverCallbacks.EvtDriverDeviceAdd(&DriverState, &Init) == STATUS_SUCCESS);
    UCHAR Wlan[MTK_NV_WLAN_BYTES], Bt[MTK_NV_BT_ADDRESS_BYTES];
    PVOID Conn = NvramInterface.Header.Context;
    memset(Bt, 0x77, sizeof(Bt));
    assert(NvramInterface.Read(Conn, ConnNvramWlan, Wlan, sizeof(Wlan)) == STATUS_DEVICE_NOT_READY);
    assert(NvramInterface.Read(Conn, ConnNvramBtAddress, Bt, sizeof(Bt)) == STATUS_NOT_SUPPORTED &&
           Bt[0] == 0x77 && Bt[sizeof(Bt) - 1] == 0x77);
    assert(NvramInterface.Read(Conn, ConnNvramWlan, Wlan, sizeof(Wlan)) == STATUS_SUCCESS &&
           NvramReads == 2 && Wlan[0] == 0x5a && Wlan[sizeof(Wlan) - 1] == 0x5a);

    Raw.Descriptors[0].Type = 0;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Recorded(MtkConnStageResources, STATUS_DEVICE_CONFIGURATION_ERROR, 6);
    Ended();
    Release(STATUS_SUCCESS);
    Raw.Descriptors[0].Type = CmResourceTypeMemory;

    ULONG SavedScoVector = Raw.Descriptors[2].u.Interrupt.Vector;
    Raw.Descriptors[2].u.Interrupt.Vector = 440;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Release(STATUS_SUCCESS);
    Raw.Descriptors[2].u.Interrupt.Vector = SavedScoVector;
    ULONG SavedWlanVector = Raw.Descriptors[3].u.Interrupt.Vector;
    Raw.Descriptors[3].u.Interrupt.Vector = 439;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Release(STATUS_SUCCESS);
    Raw.Descriptors[3].u.Interrupt.Vector = SavedWlanVector;
    ULONG SavedWakeVector = Raw.Descriptors[5].u.Interrupt.Vector;
    Raw.Descriptors[5].u.Interrupt.Vector = 441;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Release(STATUS_SUCCESS);
    Raw.Descriptors[5].u.Interrupt.Vector = SavedWakeVector;
    UCHAR SavedShare = Raw.Descriptors[2].ShareDisposition;
    Raw.Descriptors[2].ShareDisposition = CmResourceShareShared;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Release(STATUS_SUCCESS);
    Raw.Descriptors[2].ShareDisposition = SavedShare;
    FailScoInterruptCreate = TRUE;
    assert(Prepare() == STATUS_INSUFFICIENT_RESOURCES);
    Recorded(MtkConnStageInterrupts, STATUS_INSUFFICIENT_RESOURCES, 439);
    Release(STATUS_SUCCESS);
    FailScoInterruptCreate = FALSE;
    FailWakeInterruptCreate = TRUE;
    assert(Prepare() == STATUS_INSUFFICIENT_RESOURCES);
    Recorded(MtkConnStageInterrupts, STATUS_INSUFFICIENT_RESOURCES, 442);
    Release(STATUS_SUCCESS);
    FailWakeInterruptCreate = FALSE;

    DuplicateSoc = TRUE;
    assert(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR);
    Recorded(MtkConnStageProviders, STATUS_DEVICE_CONFIGURATION_ERROR, ConnSoc);
    Release(STATUS_SUCCESS);
    DuplicateSoc = FALSE;

    NoGpio = TRUE;
    assert(Prepare() == STATUS_DEVICE_NOT_READY && PdoRefs[1] == 1 && !PdoRefs[2]);
    Recorded(MtkConnStageProviders, STATUS_DEVICE_NOT_READY, ConnGpio);
    Release(STATUS_SUCCESS);
    NoGpio = FALSE;

    FailFirmware = TRUE;
    assert(Prepare() == STATUS_OBJECT_NAME_NOT_FOUND);
    Recorded(MtkConnStageFirmware, STATUS_OBJECT_NAME_NOT_FOUND, 0);
    Ended();
    Release(STATUS_SUCCESS);
    FailFirmware = FALSE;

    unsigned InterruptsBeforeReadyPrepare = ScoInterruptCreates;
    unsigned WakeCreatesBeforeReadyPrepare = WakeInterruptCreates;
    assert(Prepare() == STATUS_SUCCESS);
    assert(ScoInterruptCreates == InterruptsBeforeReadyPrepare + 1 && ScoInterruptHandle);
    assert(WakeInterruptCreates == WakeCreatesBeforeReadyPrepare + 1 && WakeInterruptHandle);
    unsigned WakeWritesBeforeStart = WakeMmioWrites;
    RaisedIrql = DISPATCH_LEVEL + 1;
    assert(!WakeInterruptConfig.EvtInterruptIsr(WakeInterruptHandle, 0));
    RaisedIrql = PASSIVE_LEVEL;
    assert(WakeMmioWrites == WakeWritesBeforeStart);
    // Before CONN start the window is never touched; the infra mask quiets it.
    unsigned ReadsBeforeStart = ScoMmioReads, WritesBeforeStart = ScoMmioWrites;
    InfraScoMask = 0;
    assert(ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle, 0));
    assert(InfraScoMask == MTK_CONN_SCO_IRQ_MASK && ScoMmioReads == ReadsBeforeStart &&
           ScoMmioWrites == WritesBeforeStart);
    InfraScoMask = 0;
    assert(PowerCallbacks.EvtDevicePrepareHardware(&DeviceState[1], &Raw, &Raw) == STATUS_DEVICE_BUSY);
    // The second instance uses its own key.
    assert(Keys[1].Recorded &&
           Keys[1].Record[0] == MtkConnStageResources && Keys[1].Record[1] == (ULONG)STATUS_DEVICE_BUSY);
    unsigned PriorReleases = Releases;
    assert(PowerCallbacks.EvtDeviceReleaseHardware(&DeviceState[1], &Raw) == STATUS_SUCCESS);
    assert(Releases == PriorReleases && DriverState.Owner == &DeviceState[0]);
    Relations(TRUE);
    FailRelationsAllocation = TRUE;
    IRP FailedRelations = {.IoStatus = {STATUS_SUCCESS, 0}};
    FailedRelations.Current.Parameters.QueryDeviceRelations.Type = PowerRelations;
    assert(Preprocess(&DeviceState[0], &FailedRelations) == STATUS_INSUFFICIENT_RESOURCES);
    assert(FailedRelations.Completed && FailedRelations.Skipped == 0 &&
           FailedRelations.IoStatus.Status == STATUS_INSUFFICIENT_RESOURCES);
    FailRelationsAllocation = FALSE;

    DirectBase = 0x91600001ULL;
    assert(Enter() == STATUS_INVALID_PARAMETER && !Starts);
    Recorded(MtkConnStageInterfaces, STATUS_INVALID_PARAMETER, ConnSoc);
    Ended();
    assert(!InterfaceRefs[ConnSoc] && !InterfaceRefs[ConnGpio]);
    DirectBase = 0;

    FailGpioQuery = TRUE;
    assert(Enter() == STATUS_NOT_SUPPORTED && !Starts);
    Recorded(MtkConnStageInterfaces, STATUS_NOT_SUPPORTED, ConnGpio);
    Ended();
    assert(!InterfaceRefs[ConnSoc] && !InterfaceRefs[ConnGpio]);
    FailGpioQuery = FALSE;

    StartStatus = STATUS_IO_TIMEOUT;
    assert(Enter() == STATUS_IO_TIMEOUT && !DriverState.Hardware.Emi);
    Recorded(MtkConnStageCheck, STATUS_IO_TIMEOUT, START_ADIE);
    Ended();
    assert(!InterfaceRefs[ConnSoc] && !InterfaceRefs[ConnGpio]);
    StartStatus = STATUS_SUCCESS;
    DirectBase = 0x91600000ULL;
    assert(Enter() == STATUS_SUCCESS && Starts == 2 && Keys[0].MdDirect == 1);
    CheckScoInterrupt();
    assert(Exit() == STATUS_SUCCESS && !DriverState.Hardware.Emi && !DeviceState[0].ScoInterruptReady);
    LegacySpm = TRUE;
    assert(Enter() == STATUS_SUCCESS && Starts == 3 && Keys[0].MdDirect == 2);
    LegacySpm = FALSE;
    DirectBase = 0;

    unsigned PriorStops = Stops;
    PowerCallbacks.EvtDeviceSurpriseRemoval(&DeviceState[0]);
    assert(Exit() == STATUS_SUCCESS && Stops == PriorStops);
    Release(STATUS_DEVICE_BUSY);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && Starts == 4);
    assert(DriverState.Hardware.Emi == Emi);
    PriorStops = Stops;
    Targets[ConnGpio].Callbacks.EvtIoTargetRemoveComplete(&Targets[ConnGpio]);
    assert(Failures == 1 && !Targets[ConnGpio].Open && !DeviceState[0].ScoInterruptReady);
    unsigned ReadsAfterProviderLoss = ScoMmioReads, WritesAfterProviderLoss = ScoMmioWrites;
    InfraScoMask = 0;
    assert(ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle,0));
    assert(ScoMmioReads==ReadsAfterProviderLoss && ScoMmioWrites==WritesAfterProviderLoss);
    assert(InfraScoMask == MTK_CONN_SCO_IRQ_MASK);
    // Already masked: nothing left to release, so not claimed and not rewritten.
    unsigned MaskWrites = InfraWrites;
    assert(!ScoInterruptConfig.EvtInterruptIsr(ScoInterruptHandle,0) && InfraWrites == MaskWrites);
    InfraScoMask = 0;
    Relations(FALSE);
    assert(Exit() == STATUS_SUCCESS && Stops == PriorStops);
    assert(Enter() == STATUS_DEVICE_NOT_READY);
    Recorded(MtkConnStageEntry, STATUS_DEVICE_NOT_READY, 0);
    Ended();
    Release(STATUS_DEVICE_BUSY);

    assert(Prepare() == STATUS_SUCCESS);
    FailStop = TRUE;
    assert(Enter() == STATUS_IO_TIMEOUT && Starts == 4);
    Recorded(MtkConnStageEntry, STATUS_IO_TIMEOUT, 0);
    Ended();
    Release(STATUS_DEVICE_BUSY);
    FailStop = FALSE;

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && Starts == 5);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);

    assert(Failures == 1 && Loads == 5 && Frees == 4 && Invalidations == 20);
    TestBtifLifetime();
    assert(InfraMaps && InfraMaps == InfraUnmaps);
    // A failed INFRACFG mapping fails PrepareHardware before the ISR exists.
    unsigned CreatesBeforeMapFailure = ScoInterruptCreates;
    FailInfraMap = TRUE;
    assert(Prepare() == STATUS_INSUFFICIENT_RESOURCES && ScoInterruptCreates == CreatesBeforeMapFailure);
    Recorded(MtkConnStageInterrupts, STATUS_INSUFFICIENT_RESOURCES, 0);
    Release(STATUS_SUCCESS);
    FailInfraMap = FALSE;
    assert(InfraMaps == InfraUnmaps && !DeviceState[0].ScoIrqMask && !DeviceState[0].Hardware);
    // Without the firmware LK consys EMI record CONN never prepares or starts.
    unsigned ReadsBeforeMissingRecord = EmiHandoffReads, CreatesBeforeMissingRecord = ScoInterruptCreates;
    FailEmiHandoff = TRUE;
    assert(Prepare() == STATUS_DEVICE_NOT_READY && EmiHandoffReads == ReadsBeforeMissingRecord + 1 &&
           ScoInterruptCreates == CreatesBeforeMissingRecord && !DriverState.Hardware.EmiHandoffValid);
    Recorded(MtkConnStageResources, STATUS_DEVICE_NOT_READY, 6);
    Release(STATUS_SUCCESS);
    FailEmiHandoff = FALSE;
    TestWlanInterrupt();
    TestWlanRecovery();
    /* A refused PRM call reaches KMDF as the exact startup error after
     * partial resources are released. A later D0 attempt can still start. */
    assert(Prepare() == STATUS_SUCCESS);
    StartStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    assert(Enter() == STATUS_PRM_INTERFACE_INACCESSIBLE && !DriverState.Hardware.Emi);
    Recorded(MtkConnStageCheck, STATUS_PRM_INTERFACE_INACCESSIBLE, START_ADIE);
    Ended();
    assert(!InterfaceRefs[ConnSoc] && !InterfaceRefs[ConnGpio]);
    assert(!DeviceState[0].Ready && !DeviceState[0].ScoInterruptReady && !WlanConnected);
    StartStatus = STATUS_SUCCESS;
    assert(Enter() == STATUS_SUCCESS && DeviceState[0].Ready);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    TestStartRecord();

    /* A closed PRM gate must not perform the hardware start. Resume by a
       timer after PnP has completed. */
    assert(Prepare() == STATUS_SUCCESS);
    unsigned BeforePrmStart = Starts;
    ProbePrm = STATUS_PRM_INTERFACE_INACCESSIBLE;
    assert(Enter() == STATUS_SUCCESS && Starts == BeforePrmStart &&
           !ReadyLink && ReadyTimerArmed && !DeviceState[0].Ready);
    Recorded(MtkConnStagePrmWait, STATUS_PRM_INTERFACE_INACCESSIBLE, 0);
    Ended();
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(Starts == BeforePrmStart && !AcpiReadyMask && ReadyTimerArmed &&
           LastTimerDue == WDF_REL_TIMEOUT_IN_MS(CONN_PRM_RETRY_MS));
    ProbePrm = STATUS_SUCCESS;
    // A BTIF client that stayed open waits for the deferred start.
    WmtDone();
    assert(Starts == BeforePrmStart + 1 && DeviceState[0].Ready && ReadyLink &&
           AcpiReadyMask == CONN_RADIO_BT);
    EndBt(TRUE);
    assert(Exit() == STATUS_SUCCESS && !ReadyLink && !ReadyTimerArmed);
    Release(STATUS_SUCCESS);

    TestWlanFirmwareReady = TRUE;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    // The BT child is published first; it brings WMT up. WLAN follows.
    AcpiReadyMask = 0;
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(AcpiReadyMask == CONN_RADIO_BT && !DeviceState[0].PrmPending && !ReadyTimerArmed);
    WmtDone();
    assert(ReadyTimerArmed && LastTimerDue == WDF_REL_TIMEOUT_IN_MS(1));
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(AcpiReadyMask == (CONN_RADIO_WLAN | CONN_RADIO_BT) && !DeviceState[0].PrmPending &&
           !ReadyTimerArmed && AcpiRegStatus == STATUS_SUCCESS && DeviceState[0].AcpiReadyConfirmed);
    EndBt(TRUE);
    // WMT becoming ready while the BT mask is still being published.
    assert(Exit() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    AcpiReadyMask = 0;
    ReadyTimerArmed = FALSE;
    WmtDuringAcpi = TRUE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(AcpiReadyMask == CONN_RADIO_BT && DeviceState[0].PrmPending && ReadyTimerArmed);
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(AcpiReadyMask == (CONN_RADIO_WLAN | CONN_RADIO_BT) && !DeviceState[0].PrmPending &&
           !ReadyTimerArmed);
    EndBt(TRUE);
    TestWlanFirmwareReady = FALSE;
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    BeforePrmStart = Starts - 1;

    assert(Prepare() == STATUS_SUCCESS);
    ProbePrm = STATUS_PRM_INTERFACE_INACCESSIBLE;
    assert(Enter() == STATUS_SUCCESS && ReadyTimerArmed);
    DeviceState[0].PrmPolls = CONN_PRM_RETRY_POLLS - 1;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    Recorded(MtkConnStagePrmWait, STATUS_PRM_INTERFACE_INACCESSIBLE, CONN_PRM_RETRY_POLLS);
    assert(!DeviceState[0].PrmPending && !ReadyLink && Starts == BeforePrmStart + 1);
    assert(Exit() == STATUS_SUCCESS && !ReadyTimerArmed);
    Release(STATUS_SUCCESS);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS && ReadyTimerArmed);
    assert(Exit() == STATUS_SUCCESS);
    ProbePrm = STATUS_SUCCESS;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(!DeviceState[0].PrmPending && !ReadyLink && Starts == BeforePrmStart + 1);
    Release(STATUS_SUCCESS);

    /* ExGet succeeded but reserving PMIC rails was not yet available.
       Repeated clean refusals keep stage and original PRM return, and
       eventually expose the radios only after a successful retry. */
    assert(Prepare() == STATUS_SUCCESS);
    BeforePrmStart = Starts;
    StartLast = MtkConnStagePinLease;
    StartStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    TestPmicAcquireFailure = TRUE;
    assert(Enter() == STATUS_SUCCESS && Starts == BeforePrmStart + 1 &&
           ReadyTimerArmed && !ReadyLink && !DriverState.Hardware.Emi);
    Recorded(MtkConnStagePinLease, STATUS_PRM_INTERFACE_INACCESSIBLE, 0);
    assert(Keys[0].PmicRecord[0] == MtkPmicLeaseStepAcquire &&
           Keys[0].PmicRecord[1] == (ULONG)STATUS_PRM_INTERFACE_INACCESSIBLE &&
           Keys[0].PmicRecord[2] == (ULONG)STATUS_SUCCESS);
    Ended();
    ReadyTimerArmed = FALSE; // The one-shot has fired.
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(ReadyTimerArmed && !ReadyLink && DeviceState[0].PrmPolls == 1U &&
           Starts == BeforePrmStart + 2 && !DriverState.Hardware.Emi);
    Recorded(MtkConnStagePinLease, STATUS_PRM_INTERFACE_INACCESSIBLE, 0);
    TestPmicAcquireFailure = FALSE;
    StartLast = MtkConnStageCheck;
    StartStatus = STATUS_SUCCESS;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(Starts == BeforePrmStart + 3 && ReadyLink && DeviceState[0].Ready);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);

    /* A retained or uncertain PMIC must never re-enter initialization. */
    assert(Prepare() == STATUS_SUCCESS);
    BeforePrmStart = Starts;
    TestPmicAcquireFailure = TestDirtyPmic = TRUE;
    StartLast = MtkConnStagePinLease;
    StartStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    assert(Enter() == STATUS_PRM_INTERFACE_INACCESSIBLE && !ReadyTimerArmed &&
           !ReadyLink && Starts == BeforePrmStart + 1);
    DeviceState[0].Hardware->Pmic.Uncertain = FALSE;
    Release(STATUS_SUCCESS);
    TestDirtyPmic = FALSE;

    /* The original acquire record survives timeout of the same poll budget. */
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    DeviceState[0].PrmPolls = CONN_PRM_RETRY_POLLS - 1;
    ProbePrm = STATUS_PRM_INTERFACE_INACCESSIBLE;
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    Recorded(MtkConnStagePinLease, STATUS_PRM_INTERFACE_INACCESSIBLE, 0);
    assert(!ReadyTimerArmed && !DeviceState[0].PrmPending && !ReadyLink);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    ProbePrm = STATUS_SUCCESS;
    StartLast = MtkConnStageCheck;
    TestPmicAcquireFailure = FALSE;
    StartStatus = STATUS_SUCCESS;
    Ended();

    /* Busy is retryable only when the PMIC client proved nothing ran.
       Repeated acquire retries, each a whole start attempt, back off to
       500 ms, while probe waits stay at 100 ms. */
    assert(Prepare() == STATUS_SUCCESS);
    BeforePrmStart = Starts;
    StartLast = MtkConnStagePinLease;
    StartStatus = STATUS_DEVICE_BUSY;
    TestPmicAcquireFailure = TestPmicBusyNotRun = TRUE;
    assert(Enter() == STATUS_SUCCESS && Starts == BeforePrmStart + 1 && ReadyTimerArmed &&
           LastTimerDue == WDF_REL_TIMEOUT_IN_MS(CONN_PRM_RETRY_MS) &&
           !ReadyLink && !DriverState.Hardware.Emi);
    Recorded(MtkConnStagePinLease, STATUS_DEVICE_BUSY, 0);
    const ULONG ExpectedBackoffMs[] = {200U, 400U, 500U, 500U};
    for (unsigned I = 0; I < 4U; ++I) {
        ReadyTimerArmed = FALSE;
        ConnPrmReadyTimer(DeviceState[0].PrmTimer);
        assert(ReadyTimerArmed && !ReadyLink && !DriverState.Hardware.Emi &&
               DeviceState[0].AcquireRetries == I + 1U &&
               LastTimerDue == WDF_REL_TIMEOUT_IN_MS(ExpectedBackoffMs[I]));
    }
    ProbePrm = STATUS_PRM_INTERFACE_INACCESSIBLE;
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(ReadyTimerArmed && LastTimerDue == WDF_REL_TIMEOUT_IN_MS(CONN_PRM_RETRY_MS) &&
           DeviceState[0].AcquireRetries == 4U);
    ProbePrm = STATUS_SUCCESS;
    TestPmicAcquireFailure = TestPmicBusyNotRun = FALSE;
    StartStatus = STATUS_SUCCESS;
    StartLast = MtkConnStageCheck;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(Starts == BeforePrmStart + 6 && ReadyLink && DeviceState[0].Ready);
    assert(Exit() == STATUS_SUCCESS);

    /* A later start of the same hardware (D0 again after a successful
       start) gets the same retry, under a fresh copy of the same budget. */
    BeforePrmStart = Starts;
    StartLast = MtkConnStagePinLease;
    StartStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    TestPmicAcquireFailure = TRUE;
    assert(Enter() == STATUS_SUCCESS && Starts == BeforePrmStart + 1 && ReadyTimerArmed &&
           !ReadyLink && !DriverState.Hardware.Emi && !DeviceState[0].PrmPolls &&
           !DeviceState[0].AcquireRetries);
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(ReadyTimerArmed && DeviceState[0].PrmPolls == 1U && Starts == BeforePrmStart + 2);
    TestPmicAcquireFailure = FALSE;
    StartStatus = STATUS_SUCCESS;
    StartLast = MtkConnStageCheck;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(Starts == BeforePrmStart + 3 && ReadyLink && DeviceState[0].Ready);
    assert(Exit() == STATUS_SUCCESS);
    StartLast = MtkConnStagePinLease;
    StartStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    TestPmicAcquireFailure = TRUE;
    assert(Enter() == STATUS_SUCCESS && ReadyTimerArmed && !DeviceState[0].PrmPolls);
    DeviceState[0].PrmPolls = CONN_PRM_RETRY_POLLS - 1;
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(!ReadyTimerArmed && !DeviceState[0].PrmPending && !ReadyLink && !DeviceState[0].Ready &&
           Starts == BeforePrmStart + 5);
    TestPmicAcquireFailure = FALSE;
    StartStatus = STATUS_SUCCESS;
    StartLast = MtkConnStageCheck;
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);

    assert(Prepare() == STATUS_SUCCESS);
    StartLast = MtkConnStagePinLease;
    StartStatus = STATUS_DEVICE_BUSY;
    TestPmicAcquireFailure = TRUE; // No proof of a nonexecuted PMIC job.
    assert(Enter() == STATUS_DEVICE_BUSY && !ReadyTimerArmed && !ReadyLink);
    Release(STATUS_SUCCESS);
    StartStatus = STATUS_SUCCESS;
    StartLast = MtkConnStageCheck;
    TestPmicAcquireFailure = FALSE;

    /* A WLRD-only retry can neither restart the rails nor reuse old success. */
    unsigned BeforeAcpi = AcpiAttempts;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    BeforePrmStart = Starts;
    assert(AcpiRegStatus == (ULONG)STATUS_DEVICE_NOT_READY && !DeviceState[0].AcpiReadyConfirmed);
    ReadyTimerArmed = FALSE;
    AcpiPublishStatus = STATUS_IO_TIMEOUT;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(AcpiAttempts == BeforeAcpi + 1 && Starts == BeforePrmStart && ReadyTimerArmed &&
           AcpiRegStatus == (ULONG)STATUS_IO_TIMEOUT && !DeviceState[0].AcpiReadyConfirmed);
    ReadyTimerArmed = FALSE;
    AcpiPublishStatus = STATUS_SUCCESS;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(AcpiAttempts == BeforeAcpi + 2 && Starts == BeforePrmStart && !ReadyTimerArmed &&
           AcpiRegStatus == STATUS_SUCCESS && DeviceState[0].AcpiReadyConfirmed);
    assert(Exit() == STATUS_SUCCESS && AcpiRegStatus == (ULONG)STATUS_DEVICE_NOT_READY);
    Release(STATUS_SUCCESS);

    /* Cancellation while AML is returning masks success and never rearms. */
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    CancelDuringAcpi = TRUE;
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    CancelDuringAcpi = FALSE;
    assert(!DeviceState[0].PrmPending && !ReadyTimerArmed && !DeviceState[0].AcpiReadyConfirmed &&
           AcpiRegStatus == (ULONG)STATUS_DEVICE_NOT_READY);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    BeforeAcpi = AcpiAttempts;
    BeforePrmStart = Starts;
    AcpiPublishStatus = STATUS_DEVICE_NOT_READY;
    for (ULONG Poll = 0; Poll < CONN_ACPI_RETRY_POLLS; ++Poll) {
        assert(ReadyTimerArmed);
        ReadyTimerArmed = FALSE;
        ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    }
    assert(!DeviceState[0].PrmPending && !ReadyTimerArmed && !DeviceState[0].AcpiReadyConfirmed &&
           AcpiAttempts == BeforeAcpi + CONN_ACPI_RETRY_POLLS && Starts == BeforePrmStart);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);

    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    AcpiPublishStatus = STATUS_OBJECT_NAME_NOT_FOUND;
    ReadyTimerArmed = FALSE;
    ConnPrmReadyTimer(DeviceState[0].PrmTimer);
    assert(!DeviceState[0].PrmPending && !ReadyTimerArmed &&
           AcpiRegStatus == (ULONG)STATUS_OBJECT_NAME_NOT_FOUND);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    AcpiPublishStatus = STATUS_SUCCESS;

    // New drivers can start on the preceding five-resource firmware before
    // GSIV 442 is installed. The SCO and WLAN interrupts are still required.
    assert(Raw.Count == 6 && Raw.Descriptors[5].u.Interrupt.Vector == 442);
    Raw.Count = 5;
    unsigned PriorWakeCreates = WakeInterruptCreates;
    assert(Prepare() == STATUS_SUCCESS && Enter() == STATUS_SUCCESS);
    assert(DeviceState[0].Ready && DeviceState[0].ScoInterruptReady &&
           DeviceState[0].WlanIrqResource.u.Interrupt.Vector == 441);
    assert(!DeviceState[0].WakeInterrupt && !DeviceState[0].WakeInterruptReady &&
           WakeInterruptCreates == PriorWakeCreates);
    assert(Exit() == STATUS_SUCCESS);
    Release(STATUS_SUCCESS);
    Raw.Count = 6;
    CheckScoStreamInterface();
    CheckScoPcmInterface();
    CheckScoPcmV2();
    DriverCallbacks.EvtDriverUnload(&DriverState);
    puts("Windows WCN0 KMDF: PnP, power, BTIF rundown, SCO GSIV 439, WLAN GSIV 441, BGF wake GSIV 442 "
         "resource/ISR, start record, WMT gate and chip reset checks passed");
    return 0;
}
