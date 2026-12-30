/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* MtkCamera.sys device side: one AVStream device per camera slot
 * (CAM0 rear, CAM1 front, CAM2 auxiliary rear). The filter factory is created
 * only once the camera hub has answered for the slot, because the formats
 * come from its streaming mode. The hub is found by its device interface,
 * opened through IRP_MN_QUERY_INTERFACE, and watched with target device
 * notifications so a hub removal stops the stream and releases the hub
 * before it goes. Frames are pulled on a system thread that the hub's
 * frame-ready callback wakes. */
#include "Capture.h"
#define T70_TRACE_DRIVER "MtkCameraCapture"
#include "../../Tools/T70DriverTrace.h"

DRIVER_INITIALIZE DriverEntry;

/* ntifs.h */
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout);

#define WORK_ATTACH 0x1u   /* look for the hub and connect */
#define WORK_DROP 0x2u     /* disconnect and forget the target registration */
#define WORK_DISABLE 0x4u  /* hide the filter while the hub is gone */

/* wdmguid.h */
static const GUID CaptureInterfaceArrival =
    {0xcb3a4004, 0x46f0, 0x11d0, {0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f}};
static const GUID CaptureInterfaceRemoval =
    {0xcb3a4005, 0x46f0, 0x11d0, {0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f}};
static const GUID CaptureQueryRemove =
    {0xcb3a4006, 0x46f0, 0x11d0, {0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f}};
static const GUID CaptureRemoveCancelled =
    {0xcb3a4007, 0x46f0, 0x11d0, {0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f}};
static const GUID CaptureRemoveComplete =
    {0xcb3a4008, 0x46f0, 0x11d0, {0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f}};

static WCHAR CaptureReference[] = L"GLOBAL";
static const WCHAR RawLumaDiagnosticEnableName[] = L"MtkCameraRawLumaDiagEnable";
static const WCHAR RawLumaDiagnosticDataName[] = L"MtkCameraRawLumaDiagData";

/* ---- Shared helpers --------------------------------------------------------- */

CAPTURE_DEVICE *CaptureDevice(PKSDEVICE Device)
{
    return (CAPTURE_DEVICE *)Device->Context;
}

void CaptureLock(CAPTURE_DEVICE *Dev)
{
    (void)KeWaitForSingleObject(&Dev->Lock, Executive, KernelMode, FALSE, NULL);
}

void CaptureUnlock(CAPTURE_DEVICE *Dev)
{
    (void)KeReleaseMutex(&Dev->Lock, FALSE);
}

NTSTATUS CaptureNtStatus(MTK_CAPTURE_STATUS Status)
{
    switch (Status) {
    case MtkCaptureOk: return STATUS_SUCCESS;
    case MtkCaptureEmpty: return STATUS_NO_MORE_ENTRIES;
    case MtkCaptureBusy: return STATUS_DEVICE_BUSY;
    case MtkCaptureNotReady: return STATUS_DEVICE_NOT_READY;
    case MtkCaptureNoDevice: return STATUS_DEVICE_NOT_CONNECTED;
    case MtkCaptureInvalid: return STATUS_INVALID_PARAMETER;
    case MtkCaptureUnsupported: return STATUS_NOT_SUPPORTED;
    case MtkCaptureWrongState: return STATUS_INVALID_DEVICE_STATE;
    default: return STATUS_UNSUCCESSFUL;
    }
}

static MTK_CAPTURE_STATUS CaptureFromNt(NTSTATUS Status)
{
    if (NT_SUCCESS(Status)) return MtkCaptureOk;
    switch (Status) {
    case STATUS_NO_MORE_ENTRIES: return MtkCaptureEmpty;
    case STATUS_DEVICE_BUSY: return MtkCaptureBusy;
    case STATUS_DEVICE_NOT_READY: return MtkCaptureNotReady;
    case STATUS_NO_SUCH_DEVICE:
    case STATUS_DEVICE_NOT_CONNECTED:
    case STATUS_DELETE_PENDING:
    case STATUS_DEVICE_REMOVED: return MtkCaptureNoDevice;
    case STATUS_NOT_SUPPORTED: return MtkCaptureUnsupported;
    case STATUS_INVALID_PARAMETER: return MtkCaptureInvalid;
    default: return MtkCaptureFailed;
    }
}

LONGLONG CaptureNow(const CAPTURE_DEVICE *Dev)
{
    return MtkCaptureQpcTo100ns(KeQueryPerformanceCounter(NULL).QuadPart, Dev->QpcFrequency);
}

/* Use the device parameters key in the same way as the camera hub. */
static void CaptureOpenRawLumaDiagnosticKey(CAPTURE_DEVICE *Dev)
{
    HANDLE Key = NULL;
    if (!Dev || Dev->Slot != MTK_CAMERA_SLOT_FRONT || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Dev->KsDevice || !Dev->KsDevice->PhysicalDeviceObject)
        return;
    NTSTATUS Status = IoOpenDeviceRegistryKey(Dev->KsDevice->PhysicalDeviceObject,
        PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE | KEY_SET_VALUE, &Key);
    if (NT_SUCCESS(Status)) Dev->RawLumaDiagnosticKey = Key;
}

/* Called only after Hub.Start succeeds. The arm is a one-shot REG_DWORD 1;
 * consume it before enabling measurements so ordinary later starts stay off. */
static void CaptureArmRawLumaDiagnostic(CAPTURE_DEVICE *Dev)
{
    ULONG ResultLength = 0, Enabled = 0;
    BOOLEAN Arm = FALSE;
    ULONG Buffer[(sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG) + 3u) / sizeof(ULONG)] = {0};
    PKEY_VALUE_PARTIAL_INFORMATION Value = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING Name;
    if (Dev && Dev->RawLumaDiagnosticKey && Dev->Slot == MTK_CAMERA_SLOT_FRONT &&
        KeGetCurrentIrql() == PASSIVE_LEVEL) {
        RtlInitUnicodeString(&Name, RawLumaDiagnosticEnableName);
        NTSTATUS Status = ZwQueryValueKey(Dev->RawLumaDiagnosticKey, &Name,
            KeyValuePartialInformation, Value, sizeof(Buffer), &ResultLength);
        if (NT_SUCCESS(Status) && Value->Type == REG_DWORD && Value->DataLength == sizeof(ULONG)) {
            RtlCopyMemory(&Enabled, Value->Data, sizeof(Enabled));
            if (Enabled == 1u) {
                ULONG Zero = 0;
                Status = ZwSetValueKey(Dev->RawLumaDiagnosticKey, &Name, 0, REG_DWORD,
                                       &Zero, sizeof(Zero));
                Arm = NT_SUCCESS(Status);
            }
        }
    }
    if (Dev) {
        Dev->RawLumaDiagnosticEnabled = Arm;
        if (Dev->EngineReady)
            MtkCaptureEnableRawLumaDiagnostic(Dev->Engine, Arm ? 1u : 0u);
    }
}

static void CaptureStoreRawLumaDiagnostic(void *Context,
    const MTK_CAPTURE_RAW_LUMA_DIAG_REPORT *Report)
{
    CAPTURE_DEVICE *Dev = Context;
    UNICODE_STRING Name;
    if (!Dev || !Report || !Dev->RawLumaDiagnosticEnabled || !Dev->RawLumaDiagnosticKey ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    RtlInitUnicodeString(&Name, RawLumaDiagnosticDataName);
    (void)ZwSetValueKey(Dev->RawLumaDiagnosticKey, &Name, 0, REG_BINARY,
                        (PVOID)Report, sizeof(*Report));
    if (Report->Count >= MTK_CAPTURE_RAW_LUMA_DIAG_MAX_RECORDS)
        Dev->RawLumaDiagnosticEnabled = FALSE;
}

/* ---- Hub side of the engine ops (called with Lock held) ------------------- */

static VOID CaptureFrameReady(PVOID Context)
{
    CAPTURE_DEVICE *Dev = Context;
    KeSetEvent(&Dev->FrameEvent, IO_NO_INCREMENT, FALSE);
}

static MTK_CAPTURE_STATUS OpsOpen(void *Context)
{
    CAPTURE_DEVICE *Dev = Context;
    PMTK_CAMERA_CLIENT Client = NULL;
    NTSTATUS Status;
    if (!Dev->HubValid) return MtkCaptureNoDevice;
    Status = Dev->Hub.Open(Dev->Hub.Header.Context, Dev->Slot, CaptureFrameReady, Dev, &Client);
    if (NT_SUCCESS(Status)) {
        if (!Client) return MtkCaptureFailed;
        Dev->Client = Client;
    }
    return CaptureFromNt(Status);
}

static MTK_CAPTURE_STATUS OpsStart(void *Context)
{
    CAPTURE_DEVICE *Dev = Context;
    if (!Dev->HubValid || !Dev->Client) return MtkCaptureNoDevice;
    NTSTATUS Status = Dev->Hub.Start(Dev->Client);
    if (NT_SUCCESS(Status)) CaptureArmRawLumaDiagnostic(Dev);
    return CaptureFromNt(Status);
}

static MTK_CAPTURE_STATUS OpsAcquire(void *Context, MTK_CAPTURE_FRAME *Frame)
{
    CAPTURE_DEVICE *Dev = Context;
    MTK_CAMERA_FRAME F;
    NTSTATUS Status;
    if (!Dev->HubValid || !Dev->Client) return MtkCaptureNoDevice;
    RtlZeroMemory(&F, sizeof(F));
    Status = Dev->Hub.AcquireFrame(Dev->Client, &F);
    if (!NT_SUCCESS(Status)) return CaptureFromNt(Status);
    Frame->Data = F.Data;
    Frame->Bytes = F.Bytes;
    Frame->Index = F.Index;
    Frame->Sequence = F.Sequence;
    Frame->Time = MtkCaptureQpcTo100ns(F.Qpc, Dev->QpcFrequency);
    Frame->Lines = F.Lines;
    Frame->Gain = F.Gain;
    Frame->Dropped = F.Dropped;
    return MtkCaptureOk;
}

static void OpsRelease(void *Context, uint32_t Index)
{
    CAPTURE_DEVICE *Dev = Context;
    if (Dev->HubValid && Dev->Client) Dev->Hub.ReleaseFrame(Dev->Client, Index);
}

static MTK_CAPTURE_STATUS OpsSetExposure(void *Context, uint32_t Lines, uint32_t Gain)
{
    CAPTURE_DEVICE *Dev = Context;
    if (!Dev->HubValid || !Dev->Client) return MtkCaptureNoDevice;
    return CaptureFromNt(Dev->Hub.SetExposure(Dev->Client, Lines, Gain));
}

static MTK_CAPTURE_STATUS OpsSetFlash(void *Context, uint8_t On, uint32_t TimeoutMs)
{
    CAPTURE_DEVICE *Dev = Context;
    if (!Dev->HubValid || !Dev->Client) return MtkCaptureNoDevice;
    return CaptureFromNt(Dev->Hub.SetFlash(Dev->Client, On ? TRUE : FALSE, TimeoutMs));
}

static void OpsStop(void *Context)
{
    CAPTURE_DEVICE *Dev = Context;
    if (Dev->HubValid && Dev->Client) (void)Dev->Hub.Stop(Dev->Client);
}

static void OpsClose(void *Context)
{
    CAPTURE_DEVICE *Dev = Context;
    if (Dev->HubValid && Dev->Client) Dev->Hub.Close(Dev->Client);
    Dev->Client = NULL;
}

static MTK_CAPTURE_STATUS OpsGetBuffer(void *Context, uint32_t Pin, MTK_CAPTURE_BUFFER *Buffer)
{
    return CapturePinTake(Context, Pin, Buffer);
}

static void OpsComplete(void *Context, uint32_t Pin, MTK_CAPTURE_BUFFER *Buffer, const MTK_CAPTURE_SAMPLE *Sample)
{
    CapturePinComplete(Context, Pin, Buffer, Sample);
}

static const MTK_CAPTURE_OPS CaptureOps = {
    OpsOpen, OpsStart, OpsAcquire, OpsRelease, OpsSetExposure, OpsSetFlash, OpsStop, OpsClose,
    OpsGetBuffer, OpsComplete, CaptureStoreRawLumaDiagnostic
};

/* ---- Frame worker ------------------------------------------------------- */

static KSTART_ROUTINE CaptureWorker;

static VOID CaptureWorker(PVOID Context)
{
    CAPTURE_DEVICE *Dev = Context;
    PVOID Objects[2];
    Objects[0] = &Dev->ExitEvent;
    Objects[1] = &Dev->FrameEvent;
    while (KeWaitForMultipleObjects(2, Objects, WaitAny, Executive, KernelMode, FALSE, NULL, NULL) == STATUS_WAIT_1) {
        CaptureLock(Dev);
        if (Dev->EngineReady) MtkCaptureProcess(Dev->Engine);
        CaptureUnlock(Dev);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS CaptureStartWorker(CAPTURE_DEVICE *Dev)
{
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Handle;
    NTSTATUS Status;
    if (Dev->Thread) return STATUS_SUCCESS;
    KeClearEvent(&Dev->ExitEvent);
    InitializeObjectAttributes(&Attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = PsCreateSystemThread(&Handle, THREAD_ALL_ACCESS, &Attributes, NULL, NULL, CaptureWorker, Dev);
    if (!NT_SUCCESS(Status)) return Status;
    Status = ObReferenceObjectByHandle(Handle, SYNCHRONIZE, *PsThreadType, KernelMode, (PVOID *)&Dev->Thread, NULL);
    if (!NT_SUCCESS(Status)) {
        /* The thread runs until told to exit; without a reference, wait on the handle. */
        KeSetEvent(&Dev->ExitEvent, IO_NO_INCREMENT, FALSE);
        (void)ZwWaitForSingleObject(Handle, FALSE, NULL);
        Dev->Thread = NULL;
    }
    (void)ZwClose(Handle);
    return Status;
}

static void CaptureStopWorker(CAPTURE_DEVICE *Dev)
{
    if (!Dev->Thread) return;
    KeSetEvent(&Dev->ExitEvent, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(Dev->Thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(Dev->Thread);
    Dev->Thread = NULL;
}

/* ---- Hub connection ----------------------------------------------------- */

static void CaptureSensorFromHub(const MTK_CAMERA_SENSOR_INFO *Info, MTK_CAPTURE_SENSOR *Sensor)
{
    RtlZeroMemory(Sensor, sizeof(*Sensor));
    Sensor->SensorId = Info->SensorId;
    Sensor->Width = Info->Width;
    Sensor->Height = Info->Height;
    Sensor->Stride = Info->Stride;
    Sensor->Bytes = Info->Bytes;
    Sensor->Layout = Info->Layout;
    Sensor->Order = Info->Order;
    Sensor->BlackLevel = Info->BlackLevel;
    Sensor->WhiteLevel = Info->WhiteLevel;
    Sensor->FrameInterval = Info->FrameInterval100ns;
    Sensor->Ae = Info->Ae;
    Sensor->InitialLines = Info->InitialLines;
    Sensor->InitialGain = Info->InitialGain;
    for (ULONG I = 0; I < 9; ++I) Sensor->Ccm[I] = Info->Ccm[I];
    Sensor->AwbGainR = Info->AwbGainR;
    Sensor->AwbGainB = Info->AwbGainB;
    Sensor->HasFlash = Info->HasFlash ? 1u : 0u;
    Sensor->FlashMaxMs = Info->HasFlash ? Info->FlashMaxMs : 0u;
}

static BOOLEAN CaptureHubUsable(const MTK_CAMERA_HUB_INTERFACE *Hub)
{
    return Hub->Header.Size >= sizeof(*Hub) && Hub->Header.Version == MTK_CAMERA_HUB_INTERFACE_VERSION &&
           Hub->Header.InterfaceReference && Hub->Header.InterfaceDereference && Hub->Query && Hub->Open &&
           Hub->Start && Hub->AcquireFrame && Hub->ReleaseFrame && Hub->SetExposure && Hub->SetFlash &&
           Hub->Stop && Hub->Close;
}

static NTSTATUS CaptureQueryHub(PDEVICE_OBJECT Target, MTK_CAMERA_HUB_INTERFACE *Hub)
{
    KEVENT Event;
    IO_STATUS_BLOCK Io;
    PIO_STACK_LOCATION Stack;
    PIRP Irp;
    NTSTATUS Status;
    RtlZeroMemory(Hub, sizeof(*Hub));
    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    Irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, Target, NULL, 0, NULL, &Event, &Io);
    if (!Irp) return STATUS_INSUFFICIENT_RESOURCES;
    Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    Stack = IoGetNextIrpStackLocation(Irp);
    Stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    Stack->Parameters.QueryInterface.InterfaceType = &GUID_MTK_CAMERA_HUB_INTERFACE_V1;
    Stack->Parameters.QueryInterface.Size = sizeof(*Hub);
    Stack->Parameters.QueryInterface.Version = MTK_CAMERA_HUB_INTERFACE_VERSION;
    Stack->Parameters.QueryInterface.Interface = (PINTERFACE)Hub;
    Stack->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    Status = IoCallDriver(Target, Irp);
    if (Status == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = Io.Status;
    }
    if (!NT_SUCCESS(Status)) return Status;
    if (!CaptureHubUsable(Hub)) {
        if (Hub->Header.InterfaceDereference) Hub->Header.InterfaceDereference(Hub->Header.Context);
        RtlZeroMemory(Hub, sizeof(*Hub));
        return STATUS_REVISION_MISMATCH;
    }
    return STATUS_SUCCESS;
}

static void CaptureDetachHub(CAPTURE_DEVICE *Dev)
{
    PFILE_OBJECT File = NULL;
    PWSTR Link = NULL;
    CaptureLock(Dev);
    if (Dev->HubValid) {
        if (Dev->EngineReady) MtkCaptureDetach(Dev->Engine);
        Dev->Client = NULL;
        Dev->Hub.Header.InterfaceDereference(Dev->Hub.Header.Context);
        RtlZeroMemory(&Dev->Hub, sizeof(Dev->Hub));
        File = Dev->HubFile;
        Dev->HubFile = NULL;
        Dev->HubValid = FALSE;
        Link = Dev->HubLink.Buffer;
        RtlZeroMemory(&Dev->HubLink, sizeof(Dev->HubLink));
    }
    CaptureUnlock(Dev);
    if (File) ObDereferenceObject(File);
    if (Link) ExFreePoolWithTag(Link, CAPTURE_TAG);
}

static void CaptureQueueWork(CAPTURE_DEVICE *Dev, ULONG Flags);

static DRIVER_NOTIFICATION_CALLBACK_ROUTINE CaptureTargetChange;

static NTSTATUS CaptureTargetChange(PVOID Notification, PVOID Context)
{
    const TARGET_DEVICE_REMOVAL_NOTIFICATION *N = Notification;
    CAPTURE_DEVICE *Dev = Context;
    if (IsEqualGUID(&N->Event, &CaptureQueryRemove)) {
        /* Refuse while a client streams; otherwise let go of the hub now,
         * keeping the registration to hear whether the removal goes on. */
        BOOLEAN Active;
        CaptureLock(Dev);
        Active = Dev->EngineReady && MtkCaptureActive(Dev->Engine);
        CaptureUnlock(Dev);
        if (Active) return STATUS_UNSUCCESSFUL;
        CaptureDetachHub(Dev);
        CaptureQueueWork(Dev, WORK_DISABLE);
    } else if (IsEqualGUID(&N->Event, &CaptureRemoveCancelled)) {
        CaptureQueueWork(Dev, WORK_DROP | WORK_ATTACH);
    } else if (IsEqualGUID(&N->Event, &CaptureRemoveComplete)) {
        CaptureDetachHub(Dev);
        CaptureQueueWork(Dev, WORK_DROP | WORK_DISABLE);
    }
    return STATUS_SUCCESS;
}

static DRIVER_NOTIFICATION_CALLBACK_ROUTINE CaptureInterfaceChange;

static NTSTATUS CaptureInterfaceChange(PVOID Notification, PVOID Context)
{
    const DEVICE_INTERFACE_CHANGE_NOTIFICATION *N = Notification;
    CAPTURE_DEVICE *Dev = Context;
    if (IsEqualGUID(&N->Event, &CaptureInterfaceArrival)) {
        /* Opening the hub here could deadlock PnP; the work item does it. */
        CaptureQueueWork(Dev, WORK_ATTACH);
    } else if (IsEqualGUID(&N->Event, &CaptureInterfaceRemoval)) {
        BOOLEAN Ours;
        CaptureLock(Dev);
        Ours = Dev->HubValid && N->SymbolicLinkName &&
               RtlEqualUnicodeString(&Dev->HubLink, N->SymbolicLinkName, TRUE);
        CaptureUnlock(Dev);
        if (Ours) CaptureQueueWork(Dev, WORK_DROP | WORK_DISABLE);
    }
    return STATUS_SUCCESS;
}

static void CaptureSetFactory(CAPTURE_DEVICE *Dev, BOOLEAN Enable)
{
    KsAcquireDevice(Dev->KsDevice);
    if (Dev->Factory && Dev->FactoryEnabled != Enable &&
        NT_SUCCESS(KsFilterFactorySetDeviceClassesState(Dev->Factory, Enable)))
        Dev->FactoryEnabled = Enable;
    KsReleaseDevice(Dev->KsDevice);
}

/* Connect to the hub's first enabled interface: open it, take the camera
 * hub interface, read the slot's mode, watch the hub for removal, then
 * bring up (or re-enable) the filter factory. */
static void CaptureAttachHub(CAPTURE_DEVICE *Dev)
{
    PZZWSTR List = NULL;
    UNICODE_STRING Link;
    PFILE_OBJECT File = NULL;
    PDEVICE_OBJECT Device, Top;
    MTK_CAMERA_HUB_INTERFACE Hub;
    MTK_CAMERA_SENSOR_INFO Info;
    MTK_CAPTURE_SENSOR Sensor;
    PVOID Target = NULL, Old = NULL;
    PWSTR Copy = NULL;
    BOOLEAN HaveHub = FALSE, Attached = FALSE;
    NTSTATUS Status;

    CaptureLock(Dev);
    Attached = Dev->HubValid;
    CaptureUnlock(Dev);
    if (Attached || Dev->ShuttingDown) return;

    Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_CAMERA_HUB, NULL, 0, &List);
    if (!NT_SUCCESS(Status)) return;
    RtlInitUnicodeString(&Link, List);
    if (!Link.Length) goto Done;
    Status = IoGetDeviceObjectPointer(&Link, FILE_READ_DATA, &File, &Device);
    if (!NT_SUCCESS(Status)) goto Done;
    Top = IoGetAttachedDeviceReference(Device);
    Status = CaptureQueryHub(Top, &Hub);
    ObDereferenceObject(Top);
    if (!NT_SUCCESS(Status)) goto Done;
    HaveHub = TRUE;

    RtlZeroMemory(&Info, sizeof(Info));
    Status = Hub.Query(Hub.Header.Context, Dev->Slot, &Info);
    if (!NT_SUCCESS(Status)) goto Done;
    CaptureSensorFromHub(&Info, &Sensor);
    Sensor.Rotation = Dev->Slot == MTK_CAMERA_SLOT_REAR ? MtkIspRotationClockwise90 :
        Dev->Slot == MTK_CAMERA_SLOT_FRONT ? MtkIspRotationCounterClockwise90 : MtkIspRotationNone;
    if (MtkCaptureSensorCheck(&Sensor) != MtkCaptureOk) {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Done;
    }
    Copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)Link.Length + sizeof(WCHAR), CAPTURE_TAG);
    if (!Copy) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }
    RtlCopyMemory(Copy, Link.Buffer, Link.Length);
    Status = IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange, 0, File,
        Dev->KsDevice->FunctionalDeviceObject->DriverObject, CaptureTargetChange, Dev, &Target);
    if (!NT_SUCCESS(Status)) goto Done;

    KsAcquireDevice(Dev->KsDevice);
    CaptureLock(Dev);
    if (Dev->HubValid || Dev->ShuttingDown) {
        Status = STATUS_DEVICE_BUSY;
    } else if (!Dev->EngineReady) {
        Status = CaptureNtStatus(MtkCaptureInitialize(Dev->Engine, &Sensor, &CaptureOps, Dev));
        if (NT_SUCCESS(Status)) {
            Dev->Sensor = Sensor;
            Dev->EngineReady = TRUE;
            CaptureBuildDescriptors(Dev);
        }
    } else if (RtlCompareMemory(&Dev->Sensor, &Sensor, sizeof(Sensor)) != sizeof(Sensor)) {
        /* The formats already published came from the old mode. */
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (NT_SUCCESS(Status)) {
        Dev->Hub = Hub;
        Dev->HubFile = File;
        Dev->HubValid = TRUE;
        Dev->HubLink.Buffer = Copy;
        Dev->HubLink.Length = Link.Length;
        Dev->HubLink.MaximumLength = (USHORT)(Link.Length + sizeof(WCHAR));
        /* A registration left from before a cancelled removal goes below. */
        Old = Dev->TargetNotification;
        Dev->TargetNotification = Target;
        HaveHub = FALSE;
        File = NULL;
        Copy = NULL;
        Target = NULL;
        MtkCaptureAttach(Dev->Engine);
    }
    CaptureUnlock(Dev);
    if (NT_SUCCESS(Status) && !Dev->Factory) {
        Status = KsCreateFilterFactory(Dev->KsDevice->FunctionalDeviceObject, &Dev->FilterDescriptor,
            CaptureReference, NULL, 0, NULL, NULL, &Dev->Factory);
        if (!NT_SUCCESS(Status)) Dev->Factory = NULL;
    }
    if (NT_SUCCESS(Status) && !Dev->FactoryEnabled) {
        Status = KsFilterFactorySetDeviceClassesState(Dev->Factory, TRUE);
        if (NT_SUCCESS(Status)) Dev->FactoryEnabled = TRUE;
    }
    KsReleaseDevice(Dev->KsDevice);
    if (Old) (void)IoUnregisterPlugPlayNotificationEx(Old);

Done:
    if (!NT_SUCCESS(Status))
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "MtkCamera: slot %lu hub attach 0x%08lx\n",
            Dev->Slot, (ULONG)Status);
    if (Target) (void)IoUnregisterPlugPlayNotificationEx(Target);
    if (HaveHub) Hub.Header.InterfaceDereference(Hub.Header.Context);
    if (File) ObDereferenceObject(File);
    if (Copy) ExFreePoolWithTag(Copy, CAPTURE_TAG);
    ExFreePool(List);
}

static IO_WORKITEM_ROUTINE CaptureWork;

static VOID CaptureWork(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    CAPTURE_DEVICE *Dev = Context;
    UNREFERENCED_PARAMETER(DeviceObject);
    for (;;) {
        KIRQL Irql;
        ULONG Flags;
        KeAcquireSpinLock(&Dev->WorkLock, &Irql);
        Flags = Dev->WorkFlags;
        Dev->WorkFlags = 0;
        if (!Flags) {
            Dev->WorkQueued = FALSE;
            KeSetEvent(&Dev->WorkIdle, IO_NO_INCREMENT, FALSE);
            KeReleaseSpinLock(&Dev->WorkLock, Irql);
            return;
        }
        KeReleaseSpinLock(&Dev->WorkLock, Irql);
        if (Flags & WORK_DROP) {
            CaptureDetachHub(Dev);
            if (Dev->TargetNotification) {
                (void)IoUnregisterPlugPlayNotificationEx(Dev->TargetNotification);
                Dev->TargetNotification = NULL;
            }
        }
        if (Flags & WORK_DISABLE) CaptureSetFactory(Dev, FALSE);
        if (Flags & WORK_ATTACH) CaptureAttachHub(Dev);
    }
}

static void CaptureQueueWork(CAPTURE_DEVICE *Dev, ULONG Flags)
{
    BOOLEAN Queue = FALSE;
    KIRQL Irql;
    KeAcquireSpinLock(&Dev->WorkLock, &Irql);
    if (!Dev->ShuttingDown) {
        Dev->WorkFlags |= Flags;
        if (!Dev->WorkQueued) {
            Dev->WorkQueued = TRUE;
            KeClearEvent(&Dev->WorkIdle);
            Queue = TRUE;
        }
    }
    KeReleaseSpinLock(&Dev->WorkLock, Irql);
    if (Queue) IoQueueWorkItem(Dev->WorkItem, CaptureWork, DelayedWorkQueue, Dev);
}

/* ---- Device dispatch ---------------------------------------------------- */

static NTSTATUS CaptureSlot(PDEVICE_OBJECT Pdo, ULONG *Slot)
{
    static const struct {
        PCWSTR HardwareId;
        ULONG Slot;
    } Cameras[] = {
        {L"ACPI\\HANA67A9", MTK_CAMERA_SLOT_REAR},
        {L"ACPI\\HANA67AA", MTK_CAMERA_SLOT_FRONT},
        {L"ACPI\\HANA67B1", MTK_CAMERA_SLOT_AUX_REAR},
    };
    WCHAR Ids[256];
    ULONG Length = 0;
    NTSTATUS Status = IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, sizeof(Ids), Ids, &Length);
    if (!NT_SUCCESS(Status)) return Status;
    if (Length < 2 * sizeof(WCHAR) || Length > sizeof(Ids) || Length % sizeof(WCHAR))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    ULONG Chars = Length / sizeof(WCHAR);
    if (Ids[Chars - 2] || Ids[Chars - 1]) return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (ULONG I = 0; I < Chars && Ids[I];) {
        UNICODE_STRING Id;
        RtlInitUnicodeString(&Id, &Ids[I]);
        for (ULONG J = 0; J < RTL_NUMBER_OF(Cameras); ++J) {
            UNICODE_STRING Expected;
            RtlInitUnicodeString(&Expected, Cameras[J].HardwareId);
            if (RtlEqualUnicodeString(&Id, &Expected, TRUE)) {
                *Slot = Cameras[J].Slot;
                return STATUS_SUCCESS;
            }
        }
        I += Id.Length / sizeof(WCHAR) + 1;
    }
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

static NTSTATUS CaptureAdd(PKSDEVICE KsDevice)
{
    T70_TRACE_ENTRY();
    CAPTURE_DEVICE *Dev;
    LARGE_INTEGER Frequency;
    NTSTATUS Status;
    Dev = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Dev), CAPTURE_TAG);
    if (!Dev) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
    Status = KsAddItemToObjectBag(KsDevice->Bag, Dev, NULL);
    if (!NT_SUCCESS(Status)) {
        ExFreePoolWithTag(Dev, CAPTURE_TAG);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    Dev->Engine = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Dev->Engine), CAPTURE_TAG);
    if (!Dev->Engine) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
    Status = KsAddItemToObjectBag(KsDevice->Bag, Dev->Engine, NULL);
    if (!NT_SUCCESS(Status)) {
        ExFreePoolWithTag(Dev->Engine, CAPTURE_TAG);
        return (NTSTATUS)T70_TRACE_RESULT(Status);
    }
    Dev->KsDevice = KsDevice;
    Dev->RawLumaDiagnosticKey = NULL;
    Dev->RawLumaDiagnosticEnabled = FALSE;
    Status = CaptureSlot(KsDevice->PhysicalDeviceObject, &Dev->Slot);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    (void)KeQueryPerformanceCounter(&Frequency);
    Dev->QpcFrequency = Frequency.QuadPart;
    KeInitializeMutex(&Dev->Lock, 0);
    KeInitializeSpinLock(&Dev->WorkLock);
    KeInitializeEvent(&Dev->WorkIdle, NotificationEvent, TRUE);
    KeInitializeEvent(&Dev->FrameEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Dev->ExitEvent, NotificationEvent, FALSE);
    for (ULONG I = 0; I < MTK_CAPTURE_PINS; ++I) KeInitializeSpinLock(&Dev->Pins[I].QueueLock);
    Dev->WorkItem = IoAllocateWorkItem(KsDevice->FunctionalDeviceObject);
    if (!Dev->WorkItem) return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
    KsDevice->Context = Dev;
    CaptureOpenRawLumaDiagnosticKey(Dev);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS CapturePostStart(PKSDEVICE KsDevice)
{
    T70_TRACE_ENTRY();
    CAPTURE_DEVICE *Dev = CaptureDevice(KsDevice);
    KIRQL Irql;
    NTSTATUS Status;
    KeAcquireSpinLock(&Dev->WorkLock, &Irql);
    Dev->ShuttingDown = FALSE;
    KeReleaseSpinLock(&Dev->WorkLock, Irql);
    Status = CaptureStartWorker(Dev);
    if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
    if (!Dev->InterfaceNotification) {
        /* Existing interfaces are reported at once, so an already started
         * hub is found here as well as one that arrives later. */
        Status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
            PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES, (PVOID)&GUID_DEVINTERFACE_MTK_CAMERA_HUB,
            KsDevice->FunctionalDeviceObject->DriverObject, CaptureInterfaceChange, Dev,
            &Dev->InterfaceNotification);
        if (!NT_SUCCESS(Status)) {
            Dev->InterfaceNotification = NULL;
            CaptureStopWorker(Dev);
            return (NTSTATUS)T70_TRACE_RESULT(Status);
        }
    }
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* Stop listening, finish queued work, release the hub, stop the worker. */
static void CaptureTeardown(CAPTURE_DEVICE *Dev)
{
    KIRQL Irql;
    KeAcquireSpinLock(&Dev->WorkLock, &Irql);
    Dev->ShuttingDown = TRUE;
    KeReleaseSpinLock(&Dev->WorkLock, Irql);
    if (Dev->InterfaceNotification) {
        (void)IoUnregisterPlugPlayNotificationEx(Dev->InterfaceNotification);
        Dev->InterfaceNotification = NULL;
    }
    (void)KeWaitForSingleObject(&Dev->WorkIdle, Executive, KernelMode, FALSE, NULL);
    CaptureDetachHub(Dev);
    if (Dev->TargetNotification) {
        (void)IoUnregisterPlugPlayNotificationEx(Dev->TargetNotification);
        Dev->TargetNotification = NULL;
    }
    CaptureStopWorker(Dev);
}

static void CaptureStop(PKSDEVICE KsDevice, PIRP Irp)
{
    T70_TRACE_ENTRY();
    UNREFERENCED_PARAMETER(Irp);
    if (KsDevice->Context) CaptureTeardown(CaptureDevice(KsDevice));
    T70_TRACE_DONE();
}

static void CaptureSurpriseRemoval(PKSDEVICE KsDevice, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Irp);
    if (KsDevice->Context) CaptureTeardown(CaptureDevice(KsDevice));
}

static void CaptureRemove(PKSDEVICE KsDevice, PIRP Irp)
{
    CAPTURE_DEVICE *Dev = KsDevice->Context;
    UNREFERENCED_PARAMETER(Irp);
    if (!Dev) return;
    CaptureTeardown(Dev);
    if (Dev->EngineReady) {
        CaptureLock(Dev);
        MtkCaptureRelease(Dev->Engine);
        CaptureUnlock(Dev);
    }
    if (Dev->WorkItem) {
        IoFreeWorkItem(Dev->WorkItem);
        Dev->WorkItem = NULL;
    }
    if (Dev->RawLumaDiagnosticKey) {
        ZwClose(Dev->RawLumaDiagnosticKey);
        Dev->RawLumaDiagnosticKey = NULL;
    }
}

static void CaptureSetPower(PKSDEVICE KsDevice, PIRP Irp, DEVICE_POWER_STATE To, DEVICE_POWER_STATE From)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsDevice);
    UNREFERENCED_PARAMETER(Irp);
    if (!Dev) return;
    CaptureLock(Dev);
    if (Dev->EngineReady) {
        if (To > PowerDeviceD0 && From == PowerDeviceD0) MtkCaptureSuspend(Dev->Engine);
        else if (To == PowerDeviceD0 && From > PowerDeviceD0) MtkCaptureResume(Dev->Engine);
    }
    CaptureUnlock(Dev);
}

static const KSDEVICE_DISPATCH CaptureDeviceDispatch = {
    CaptureAdd,             /* Add */
    NULL,                   /* Start: no hardware resources of its own */
    CapturePostStart,       /* PostStart */
    NULL,                   /* QueryStop */
    NULL,                   /* CancelStop */
    CaptureStop,            /* Stop */
    NULL,                   /* QueryRemove */
    NULL,                   /* CancelRemove */
    CaptureRemove,          /* Remove */
    NULL,                   /* QueryCapabilities */
    CaptureSurpriseRemoval, /* SurpriseRemoval */
    NULL,                   /* QueryPower */
    CaptureSetPower,        /* SetPower */
    NULL                    /* QueryInterface */
};

static const KSDEVICE_DESCRIPTOR CaptureDeviceDescriptor = {
    &CaptureDeviceDispatch, 0, NULL, KSDEVICE_DESCRIPTOR_VERSION, 0
};

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    T70_TRACE_ENTRY();
    return (NTSTATUS)T70_TRACE_RESULT(KsInitializeDriver(DriverObject, RegistryPath, &CaptureDeviceDescriptor));
}

#undef T70_TRACE_DRIVER
