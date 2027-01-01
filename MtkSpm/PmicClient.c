/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PmicInterface.h"
#include "ConnPowerInterface.h"
#include "PmicClientLifetime.h"

/* Calls that did not reach MtkSpm: to the caller they look like a closed PRM.
 * Diagnostic only and without a lock, as the trace they are handed out with. */
static struct {
    ULONG Calls, Step;
    NTSTATUS Status;
} PmicLookup;

/* Keep a copy of the interface name, never a file or device reference.
 * The PnP callback invalidates it on either arrival or departure. One copy
 * and subscription serve all instances of this consumer driver image. */
static EX_PUSH_LOCK PmicPathLock;
static ULONG PmicClients;
static PVOID PmicPnPNotification;
static volatile LONG64 PmicPnPGeneration;
static LONG64 PmicPathGeneration;
static USHORT PmicPathLength;
static WCHAR PmicPath[256];

static DRIVER_NOTIFICATION_CALLBACK_ROUTINE PmicPathChanged;

static NTSTATUS PmicPathChanged(PVOID Notification, PVOID Context)
{
    UNREFERENCED_PARAMETER(Notification);
    UNREFERENCED_PARAMETER(Context);
    InterlockedIncrement64(&PmicPnPGeneration);
    return STATUS_SUCCESS;
}

VOID MtkPmicClientAttach(PDRIVER_OBJECT Driver)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&PmicPathLock);
    ++PmicClients;
    if (!PmicPnPNotification) {
        PVOID Notification = NULL;
        if (IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, 0,
                (PVOID)&GUID_DEVINTERFACE_MTK_CONN_POWER, Driver, PmicPathChanged, NULL,
                &Notification) == STATUS_SUCCESS) {
            PmicPnPNotification = Notification;
            PmicPathLength = 0;
        }
    }
    ExReleasePushLockExclusive(&PmicPathLock);
    KeLeaveCriticalRegion();
}

VOID MtkPmicClientDetach(VOID)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&PmicPathLock);
    if (--PmicClients == 0 && PmicPnPNotification) {
        /* PmicPathChanged does not acquire this lock. */
        (void)IoUnregisterPlugPlayNotificationEx(PmicPnPNotification);
        PmicPnPNotification = NULL;
        PmicPathLength = 0;
        InterlockedIncrement64(&PmicPnPGeneration);
    }
    ExReleasePushLockExclusive(&PmicPathLock);
    KeLeaveCriticalRegion();
}

static LONG64 PmicGeneration(void)
{
    return InterlockedCompareExchange64(&PmicPnPGeneration, 0, 0);
}

static USHORT PmicReadPath(WCHAR *Buffer, LONG64 Generation)
{
    USHORT Length = 0;
    KeEnterCriticalRegion();
    ExAcquirePushLockShared(&PmicPathLock);
    if (PmicPathGeneration == Generation) {
        Length = PmicPathLength;
        RtlCopyMemory(Buffer, PmicPath, Length);
    }
    ExReleasePushLockShared(&PmicPathLock);
    KeLeaveCriticalRegion();
    return Length;
}

static void PmicWritePath(PCWSTR Buffer, USHORT Length, LONG64 Generation)
{
    if (Length > sizeof(PmicPath)) return;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&PmicPathLock);
    if (PmicPnPNotification && PmicGeneration() == Generation) {
        if (Length) RtlCopyMemory(PmicPath, Buffer, Length);
        PmicPathLength = Length;
        PmicPathGeneration = Generation;
    }
    ExReleasePushLockExclusive(&PmicPathLock);
    KeLeaveCriticalRegion();
}

static NTSTATUS PmicQueryComplete(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Open the current provider for each operation. The returned interface
 * reference pins it across the call and is released before the file object.
 * An unavailable provider can appear later without requiring device restart. */
MALI_RESULT MtkPmicCall(MTK_PMIC_REQUEST *Request)
{
    PWSTR Paths = NULL;
    PFILE_OBJECT File = NULL;
    PDEVICE_OBJECT Device = NULL;
    PIRP Irp = NULL;
    KEVENT Event;
    MTK_PMIC_INTERFACE Interface = {0};
    MALI_RESULT Result = MaliOffline;
    NTSTATUS Status;
    ULONG Length = 0, Step = MtkPmicLookupInterface;

    if (!Request || KeGetCurrentIrql() != PASSIVE_LEVEL) return MaliInvalid;
    WCHAR Cached[RTL_NUMBER_OF(PmicPath)];
    LONG64 Generation = PmicGeneration();
    USHORT CachedLength = PmicReadPath(Cached, Generation);
    UNICODE_STRING Name = {CachedLength, CachedLength, Cached};
    if (CachedLength) {
        Status = IoGetDeviceObjectPointer(&Name, FILE_READ_ATTRIBUTES, &File, &Device);
        if (Status != STATUS_SUCCESS)
            File = NULL;
        else if (PmicGeneration() != Generation) {
            ObDereferenceObject(File);
            File = NULL;
        }
        if (!File) PmicWritePath(NULL, 0, Generation);
    }
    if (!File) {
        Generation = PmicGeneration();
        Status = IoGetDeviceInterfaces((LPGUID)&GUID_DEVINTERFACE_MTK_CONN_POWER,
                                       NULL, 0, &Paths);
        if (Status != STATUS_SUCCESS || !Paths) goto Exit;
        while (Length < 32766U && Paths[Length]) ++Length;
        if (!Length || Length == 32766U || Paths[Length + 1]) goto Exit;
        Name.Buffer = Paths;
        Name.Length = (USHORT)(Length * sizeof(WCHAR));
        Name.MaximumLength = (USHORT)(Name.Length + sizeof(WCHAR));
        Step = MtkPmicLookupOpen;
        Status = IoGetDeviceObjectPointer(&Name, FILE_READ_ATTRIBUTES, &File, &Device);
        if (Status != STATUS_SUCCESS) goto Exit;
    }
    Step = MtkPmicLookupIrp;
    Irp = IoAllocateIrp(Device->StackSize, FALSE);
    if (!Irp) goto Exit;
    Step = MtkPmicLookupQuery;
    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    Irp->RequestorMode = KernelMode;
    PIO_STACK_LOCATION Stack = IoGetNextIrpStackLocation(Irp);
    Stack->MajorFunction = IRP_MJ_PNP;
    Stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    Stack->Parameters.QueryInterface.InterfaceType = &GUID_MTK_PMIC_INTERFACE_V1;
    Stack->Parameters.QueryInterface.Size = sizeof(Interface);
    Stack->Parameters.QueryInterface.Version = MTK_PMIC_INTERFACE_VERSION;
    Stack->Parameters.QueryInterface.Interface = &Interface.Header;
    Stack->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    IoSetCompletionRoutine(Irp, PmicQueryComplete, &Event, TRUE, TRUE, TRUE);
    Status = IoCallDriver(Device, Irp);
    if (Status == STATUS_PENDING)
        (void)KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
    Status = Irp->IoStatus.Status;
    if (Status == STATUS_SUCCESS) {
        if (Interface.Header.Size == sizeof(Interface) &&
            Interface.Header.Version == MTK_PMIC_INTERFACE_VERSION &&
            Interface.Header.Context && Interface.Header.InterfaceDereference && Interface.Execute) {
            if (Paths) PmicWritePath(Name.Buffer, Name.Length, Generation);
            Step = MtkPmicLookupReached;
            Result = Interface.Execute(Interface.Header.Context, Request);
        }
        if (Interface.Header.Context && Interface.Header.InterfaceDereference)
            Interface.Header.InterfaceDereference(Interface.Header.Context);
    }

Exit:
    if (Step != MtkPmicLookupReached) {
        ++PmicLookup.Calls;
        PmicLookup.Step = Step;
        PmicLookup.Status = Status;
    }
    if (Irp) IoFreeIrp(Irp);
    if (File) ObDereferenceObject(File);
    if (Paths) ExFreePool(Paths);
    return Result;
}

MALI_RESULT MtkSpmPmicPrmRead16(uint32_t Address, uint16_t *Value)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicRead16, .Data.Read = {Address, Value}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmDrainKnownLock(void)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicDrain};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmQueryKeyIrq(void)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicQueryKey};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmAcquireKeyIrqLease(uint64_t *LeaseToken)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicAcquireKey, .Data.AcquireKey = {LeaseToken}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReleaseKeyIrqLease(uint64_t LeaseToken)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicReleaseKey, .Data.ReleaseKey = {LeaseToken}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadKeyIrqSnapshot(uint64_t LeaseToken, MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicReadKey, .Data.ReadKey = {LeaseToken, Snapshot}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmAckKeyIrqSnapshot(const MTK_PMIC_KEY_IRQ_SNAPSHOT *Snapshot)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicAckKey, .Data.AckKey = {Snapshot}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadThermalSite(uint32_t Site, uint16_t *Raw, uint16_t *Trim)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicThermal, .Data.Thermal = {Site, Raw, Trim}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmConfigureAccdet(uint8_t Enable, uint8_t *RestorePending)
{
    MTK_PMIC_REQUEST Request = {
        .Operation = MtkPmicConfigureAccdet, .Data.ConfigureAccdet = {Enable, RestorePending}
    };
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadAccdetState(uint8_t *Ab)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicReadAccdet, .Data.Byte = {Ab}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadAccdetTrim(uint8_t *Trim)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicReadAccdetTrim, .Data.Byte = {Trim}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadAccdetMv(uint16_t *Millivolts)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicReadAccdetMv, .Data.Word = {Millivolts}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadBatteryVoltageMv(uint16_t *Millivolts)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicBatteryVoltage, .Data.Word = {Millivolts}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadBatteryTemperatureDeciC(int32_t *DeciCelsius)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicBatteryTemperature, .Data.Signed = {DeciCelsius}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadBatteryCurrentStockUnits(int32_t *StockUnits)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicBatteryCurrent, .Data.Signed = {StockUnits}};
    return MtkPmicCall(&Request);
}

MALI_RESULT MtkSpmPmicPrmReadBatterySnapshotSeed(
    MTK_PMIC_BATTERY_SNAPSHOT *Snapshot, uint8_t *TemperatureInvalid,
    uint8_t *VoltageOnly, uint8_t *StoredSocPercent)
{
    MTK_PMIC_REQUEST Request = {
        .Operation = MtkPmicBatterySnapshot,
        .Data.BatterySnapshot = {Snapshot, TemperatureInvalid, VoltageOnly, StoredSocPercent}
    };
    return MtkPmicCall(&Request);
}

void MtkSpmPmicPrmReadBusyTrace(MTK_PMIC_BUSY_TRACE *Trace)
{
    if (!Trace) return;
    RtlZeroMemory(Trace, sizeof(*Trace));
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicReadTrace, .Data.Trace = {Trace}};
    if (MtkPmicCall(&Request) != MaliOk) {
        Trace->Magic = MTK_PMIC_BUSY_TRACE_MAGIC;
        Trace->Version = MTK_PMIC_BUSY_TRACE_VERSION;
        Trace->Size = sizeof(*Trace);
        Trace->InvokeNotRun = PmicLookup.Calls;
        Trace->LastInvokeStatus = (uint32_t)PmicLookup.Status;
    }
    Trace->ClientState = PmicLookup.Step;
}

MALI_RESULT MtkSpmRtcReadPmicEvents(MTK_RTC_PMIC_EVENTS *Events)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicRtcRead, .Data.Rtc = {.Events = Events}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmRtcServicePmicAlarm(uint32_t Token, MTK_RTC_PMIC_EVENTS *Events)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicRtcService, .Data.Rtc = {.Token = Token, .Events = Events}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmRtcClearPmicAlarm(uint32_t Generation, MTK_RTC_PMIC_EVENTS *Events)
{
    MTK_PMIC_REQUEST Request = {
        .Operation = MtkPmicRtcClear, .Data.Rtc = {.Generation = Generation, .Events = Events}
    };
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmRtcMarkAlarmWake(uint32_t Generation)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicRtcMarkWake, .Data.Rtc = {.Generation = Generation}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmRtcAcquireEventRoute(MTK_RTC_PMIC_EVENTS *Events)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicRtcAcquire, .Data.Rtc = {.Events = Events}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmRtcReleaseEventRoute(uint32_t Token, MTK_RTC_PMIC_EVENTS *Events)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicRtcRelease, .Data.Rtc = {.Token = Token, .Events = Events}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmBatteryTripProgram(uint32_t *Token, uint32_t LowMahTenth, uint32_t HighMahTenth)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicTripProgram,
        .Data.Rtc = {.TokenOutput = Token, .LowMahTenth = LowMahTenth, .HighMahTenth = HighMahTenth}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmBatteryTripRelease(uint32_t Token)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicTripRelease, .Data.Rtc = {.Token = Token}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmBatteryTripRead(MTK_PMIC_BATTERY_TRIP *Trip)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicTripRead, .Data.Rtc = {.Trip = Trip}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmBatteryTripService(MTK_PMIC_BATTERY_TRIP *Trip)
{
    MTK_PMIC_REQUEST Request = {.Operation = MtkPmicTripService, .Data.Rtc = {.Trip = Trip}};
    return MtkPmicCall(&Request);
}
MALI_RESULT MtkSpmBatteryTripAcknowledge(uint32_t Token, uint32_t Generation)
{
    MTK_PMIC_REQUEST Request = {
        .Operation = MtkPmicTripAcknowledge, .Data.Rtc = {.Token = Token, .Generation = Generation}
    };
    return MtkPmicCall(&Request);
}
