/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Saves the firmware TPM's NV image to the SD card's EFI system partition.
 *
 * The emulated TPM (Mu-Silicium Platforms/Teclast/t70proPkg/EmuTpmPkg) keeps
 * its NV image in two slots of reserved RAM, which outlive only a warm
 * restart. This driver owns ACPI\HANA67C0, whose one memory resource is
 * those slots, and copies the newest valid slot to \EFI\EmuTpm\nv-a.bin or
 * nv-b.bin on the system partition, where the firmware reads it at the next
 * boot (NvStoreCore.c, same two-copy rules as the firmware). It maps the
 * slots read-only and never writes them.
 *
 * A save is attempted on the device's Notify 0x80 (raised after each
 * commit), on entering D0, on leaving D0 while the system stays running
 * (disable, removal), and on the shutdown IRP, which arrives before file
 * systems shut down. Leaving D0 for a system sleep only finishes a save that
 * is already queued: the disk may be powering down. A commit after that waits
 * for the next D0 entry. File work runs only at PASSIVE_LEVEL: in the work
 * item, the D0 callbacks or the shutdown IRP. The notify callback only queues
 * the work item. Each outcome that differs from the last one is recorded under
 * the device's hardware key (Device Parameters).
 *
 * The files hold the TPM's secrets in the clear, as the RAM slots do: the
 * emulated TPM is not isolated from the OS and is not a security boundary.
 */
#include <ntifs.h>
#define T70_TRACE_DRIVER "EmuTpmNv"
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <ntdddisk.h>
#include <initguid.h>
#include <wdmguid.h>
#include <diskguid.h>

#include <EmuTpm/Layout.h>
#include "NvStoreCore.h"

#define POOL_TAG  'vNmE'

typedef char SlotSizeCheck[EMU_TPM_SLOT_SIZE == EMU_TPM_NV_IMAGE_SIZE ? 1 : -1];

typedef struct {
  volatile ULONG            *Slots;      /* mapped _CRS, read only */
  WDFWAITLOCK               Lock;
  WDFWORKITEM               Work;
  ACPI_INTERFACE_STANDARD2  Acpi;
  BOOLEAN                   AcpiInterface;
  BOOLEAN                   AcpiNotify;
  BOOLEAN                   Shutdown;
  volatile LONG             InD0;        /* the work item saves only then */
  UINT8                     *Buffer;     /* EMU_TPM_NV_SYNC_WORK_SIZE, nonpaged */
  EMU_TPM_NV_KNOWN          Known;
  EMU_TPM_NV_SYNC_RESULT    Recorded;
  NTSTATUS                  RecordedStatus;
  ULONG                     Saves;
  ULONG                     Refusals;
  ULONG                     Errors;
} DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME (DEVICE_CONTEXT, GetContext)

typedef struct {
  HANDLE    File[2];
  NTSTATUS  Failure;
} FILES;

DRIVER_INITIALIZE                    DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD            EvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP       EvtDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE      EvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE      EvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY              EvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT               EvtD0Exit;
EVT_WDF_WORKITEM                     EvtWork;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS     EvtShutdown;

/* ---- Slot I/O ------------------------------------------------------------ */

/* The slots are device memory: aligned 32-bit reads only. */
static int RamRead (void *Context, unsigned Slot, uint32_t Offset, void *Buffer, uint32_t Size)
{
  DEVICE_CONTEXT  *Device = Context;
  SIZE_T          Start   = (SIZE_T)Slot * EMU_TPM_SLOT_SIZE + Offset;

  if ((Slot > 1) || (((Offset | Size) & 3) != 0) || (Start + Size > EMU_TPM_STORE_CRS_SIZE) ||
      (Device->Slots == NULL))
  {
    return -1;
  }

  READ_REGISTER_BUFFER_ULONG ((volatile ULONG *)((volatile UCHAR *)Device->Slots + Start), (PULONG)Buffer, Size / 4);
  return 0;
}

static int RamWrite (void *Context, unsigned Slot, uint32_t Offset, const void *Buffer, uint32_t Size)
{
  UNREFERENCED_PARAMETER (Context);
  UNREFERENCED_PARAMETER (Slot);
  UNREFERENCED_PARAMETER (Offset);
  UNREFERENCED_PARAMETER (Buffer);
  UNREFERENCED_PARAMETER (Size);
  return -1;
}

static int RamFlush (void *Context, unsigned Slot)
{
  UNREFERENCED_PARAMETER (Context);
  UNREFERENCED_PARAMETER (Slot);
  return -1;
}

static int FileRead (void *Context, unsigned Slot, uint32_t Offset, void *Buffer, uint32_t Size)
{
  FILES            *Files = Context;
  IO_STATUS_BLOCK  Io;
  LARGE_INTEGER    At;
  NTSTATUS         Status;

  At.QuadPart = Offset;
  Status      = ZwReadFile (Files->File[Slot], NULL, NULL, NULL, &Io, Buffer, Size, &At, NULL);
  // A fresh slot is empty. A device error may hide the newest good image.
  if (!NT_SUCCESS (Status) && (Status != STATUS_END_OF_FILE)) {
    Files->Failure = Status;
  }
  return (NT_SUCCESS (Status) && (Io.Information == Size)) ? 0 : -1;
}

static int FileWrite (void *Context, unsigned Slot, uint32_t Offset, const void *Buffer, uint32_t Size)
{
  FILES            *Files = Context;
  IO_STATUS_BLOCK  Io;
  LARGE_INTEGER    At;
  NTSTATUS         Status;

  At.QuadPart = Offset;
  if (!NT_SUCCESS (Files->Failure)) {
    return -1;
  }
  Status      = ZwWriteFile (Files->File[Slot], NULL, NULL, NULL, &Io, (PVOID)Buffer, Size, &At, NULL);
  if (!NT_SUCCESS (Status) || (Io.Information != Size)) {
    Files->Failure = NT_SUCCESS (Status) ? STATUS_DEVICE_DATA_ERROR : Status;
    return -1;
  }
  return 0;
}

static int FileFlush (void *Context, unsigned Slot)
{
  FILES            *Files = Context;
  IO_STATUS_BLOCK  Io;

  Files->Failure = ZwFlushBuffersFile (Files->File[Slot], &Io);
  return NT_SUCCESS (Files->Failure) ? 0 : -1;
}

/* ---- Files on the system partition --------------------------------------- */

/* \Device\HarddiskVolumeN of the EFI system partition, from Setup's record. */
static NTSTATUS SystemPartition (PUNICODE_STRING Path)
{
  UNICODE_STRING                  KeyName;
  UNICODE_STRING                  Name;
  OBJECT_ATTRIBUTES               Attributes;
  HANDLE                          Key;
  UCHAR                           Data[sizeof (KEY_VALUE_PARTIAL_INFORMATION) + 128 * sizeof (WCHAR)];
  PKEY_VALUE_PARTIAL_INFORMATION  Value = (PKEY_VALUE_PARTIAL_INFORMATION)Data;
  ULONG                           Length;
  NTSTATUS                        Status;

  RtlInitUnicodeString (&KeyName, L"\\Registry\\Machine\\SYSTEM\\Setup");
  RtlInitUnicodeString (&Name, L"SystemPartition");
  InitializeObjectAttributes (&Attributes, &KeyName, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
  Status = ZwOpenKey (&Key, KEY_QUERY_VALUE, &Attributes);
  if (!NT_SUCCESS (Status)) {
    return Status;
  }

  Status = ZwQueryValueKey (Key, &Name, KeyValuePartialInformation, Value, sizeof (Data) - sizeof (WCHAR), &Length);
  ZwClose (Key);
  if (!NT_SUCCESS (Status)) {
    return Status;
  }

  if ((Value->Type != REG_SZ) || (Value->DataLength < 2 * sizeof (WCHAR)) ||
      (Value->DataLength % sizeof (WCHAR) != 0)) {
    return STATUS_OBJECT_TYPE_MISMATCH;
  }

  Length = Value->DataLength;
  while ((Length >= sizeof (WCHAR)) && (((PWCHAR)Value->Data)[Length / sizeof (WCHAR) - 1] == L'\0')) {
    Length -= sizeof (WCHAR);
  }

  if (Length > Path->MaximumLength) {
    return STATUS_BUFFER_OVERFLOW;
  }

  RtlCopyMemory (Path->Buffer, Value->Data, Length);
  Path->Length = (USHORT)Length;
  DECLARE_CONST_UNICODE_STRING (Prefix, L"\\Device\\HarddiskVolume");
  if (!RtlPrefixUnicodeString (&Prefix, Path, TRUE) || (Length == Prefix.Length)) {
    return STATUS_OBJECT_PATH_INVALID;
  }
  for (ULONG Index = Prefix.Length / sizeof (WCHAR); Index < Length / sizeof (WCHAR); Index++) {
    if ((Path->Buffer[Index] < L'0') || (Path->Buffer[Index] > L'9')) {
      return STATUS_OBJECT_PATH_INVALID;
    }
  }
  return STATUS_SUCCESS;
}

/* SystemPartition is a hint. Validate the volume before creating a directory
 * or either file. Use the actual bus and partition type, never a disk number. */
static NTSTATUS CheckSdEsp (PUNICODE_STRING Path)
{
  HANDLE                   Volume;
  OBJECT_ATTRIBUTES        Attributes;
  IO_STATUS_BLOCK          Io;
  STORAGE_PROPERTY_QUERY   Query = {0};
  PARTITION_INFORMATION_EX Partition = {0};
  union {
    STORAGE_DEVICE_DESCRIPTOR Device;
    UCHAR                     Bytes[1024];
  } Storage = {0};
  NTSTATUS Status;

  InitializeObjectAttributes (&Attributes, Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
  Status = ZwOpenFile (&Volume, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &Attributes, &Io,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
  if (!NT_SUCCESS (Status)) {
    return Status;
  }

  Query.PropertyId = StorageDeviceProperty;
  Query.QueryType  = PropertyStandardQuery;
  Status = ZwDeviceIoControlFile (Volume, NULL, NULL, NULL, &Io, IOCTL_STORAGE_QUERY_PROPERTY,
                                  &Query, sizeof (Query), &Storage, sizeof (Storage));
  if (NT_SUCCESS (Status) &&
      ((Io.Information < RTL_SIZEOF_THROUGH_FIELD (STORAGE_DEVICE_DESCRIPTOR, BusType)) ||
       (Storage.Device.BusType != BusTypeSd))) {
    Status = STATUS_WRONG_VOLUME;
  }
  if (NT_SUCCESS (Status)) {
    Status = ZwDeviceIoControlFile (Volume, NULL, NULL, NULL, &Io, IOCTL_DISK_GET_PARTITION_INFO_EX,
                                    NULL, 0, &Partition, sizeof (Partition));
    if (NT_SUCCESS (Status) &&
        ((Io.Information < sizeof (Partition)) || (Partition.PartitionStyle != PARTITION_STYLE_GPT) ||
         !IsEqualGUID (&Partition.Gpt.PartitionType, &PARTITION_SYSTEM_GUID))) {
      Status = STATUS_WRONG_VOLUME;
    }
  }
  ZwClose (Volume);
  return Status;
}

static NTSTATUS Open (PUNICODE_STRING Path, BOOLEAN Directory, PHANDLE Handle)
{
  OBJECT_ATTRIBUTES  Attributes;
  IO_STATUS_BLOCK    Io;

  InitializeObjectAttributes (&Attributes, Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
  return ZwCreateFile (
           Handle,
           Directory ? (FILE_LIST_DIRECTORY | SYNCHRONIZE) : (GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE),
           &Attributes,
           &Io,
           NULL,
           FILE_ATTRIBUTE_NORMAL,
           FILE_SHARE_READ,
           FILE_OPEN_IF,
           FILE_SYNCHRONOUS_IO_NONALERT | (Directory ? FILE_DIRECTORY_FILE : (FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH)),
           NULL,
           0
           );
}

static NTSTATUS OpenFiles (FILES *Files)
{
  static const PCWSTR  Names[2] = { L"\\nv-a.bin", L"\\nv-b.bin" };
  WCHAR                Buffer[160];
  UNICODE_STRING       Path;
  USHORT               Base;
  HANDLE               Directory;
  NTSTATUS             Status;
  unsigned             Index;

  RtlInitEmptyUnicodeString (&Path, Buffer, sizeof (Buffer) - 32 * sizeof (WCHAR));
  Status = SystemPartition (&Path);
  if (NT_SUCCESS (Status)) {
    Status = CheckSdEsp (&Path);
  }
  if (!NT_SUCCESS (Status)) {
    return Status;
  }

  Path.MaximumLength = sizeof (Buffer);
  Status             = RtlAppendUnicodeToString (&Path, L"\\EFI\\EmuTpm");
  if (NT_SUCCESS (Status)) {
    Status = Open (&Path, TRUE, &Directory);
  }

  if (!NT_SUCCESS (Status)) {
    return Status;
  }

  ZwClose (Directory);
  Base = Path.Length;
  for (Index = 0; Index < 2; Index++) {
    Path.Length = Base;
    Status      = RtlAppendUnicodeToString (&Path, Names[Index]);
    if (NT_SUCCESS (Status)) {
      Status = Open (&Path, FALSE, &Files->File[Index]);
    }

    if (!NT_SUCCESS (Status)) {
      return Status;
    }
  }

  return STATUS_SUCCESS;
}

static VOID CloseFiles (FILES *Files)
{
  unsigned  Index;

  for (Index = 0; Index < 2; Index++) {
    if (Files->File[Index] != NULL) {
      ZwClose (Files->File[Index]);
      Files->File[Index] = NULL;
    }
  }
}

/* ---- Record --------------------------------------------------------------- */

static VOID PutValue (WDFKEY Key, PCWSTR Name, ULONG Type, ULONG Size, PVOID Data)
{
  UNICODE_STRING  String;

  RtlInitUnicodeString (&String, Name);
  (VOID)WdfRegistryAssignValue (Key, &String, Type, Size, Data);
}

static VOID Record (WDFDEVICE Device, DEVICE_CONTEXT *Context, const EMU_TPM_NV_SYNC *Sync, NTSTATUS Status)
{
  WDFKEY         Key;
  LARGE_INTEGER  Now;
  ULONG          Value;
  ULONG64        Wide;

  switch (Sync->Result) {
    case EmuTpmNvSyncSaved:   Context->Saves++;    break;
    case EmuTpmNvSyncRefused: Context->Refusals++; break;
    case EmuTpmNvSyncIoError: Context->Errors++;   break;
    default:                                       break;
  }

  if ((Sync->Result != EmuTpmNvSyncSaved) && (Sync->Result == Context->Recorded) &&
      (Status == Context->RecordedStatus))
  {
    return;
  }

  Context->Recorded       = Sync->Result;
  Context->RecordedStatus = Status;
  if (!NT_SUCCESS (WdfDeviceOpenRegistryKey (Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
    return;
  }

  KeQuerySystemTimePrecise (&Now);
  Wide = (ULONG64)Now.QuadPart;
  PutValue (Key, L"Time", REG_QWORD, sizeof (Wide), &Wide);
  Value = (ULONG)Sync->Result;
  PutValue (Key, L"Result", REG_DWORD, sizeof (Value), &Value);
  Value = (ULONG)Status;
  PutValue (Key, L"Status", REG_DWORD, sizeof (Value), &Value);
  Wide = Sync->RamSequence;
  PutValue (Key, L"RamSequence", REG_QWORD, sizeof (Wide), &Wide);
  Wide = Sync->FileSequence;
  PutValue (Key, L"FileSequence", REG_QWORD, sizeof (Wide), &Wide);
  Value = (ULONG)Sync->Written;
  PutValue (Key, L"WrittenFile", REG_DWORD, sizeof (Value), &Value);
  PutValue (Key, L"Saves", REG_DWORD, sizeof (ULONG), &Context->Saves);
  PutValue (Key, L"Refusals", REG_DWORD, sizeof (ULONG), &Context->Refusals);
  PutValue (Key, L"Errors", REG_DWORD, sizeof (ULONG), &Context->Errors);
  WdfRegistryClose (Key);
}

/* ---- Saving --------------------------------------------------------------- */

_IRQL_requires_ (PASSIVE_LEVEL)
static VOID SaveNow (WDFDEVICE Device)
{
  DEVICE_CONTEXT    *Context = GetContext (Device);
  EMU_TPM_NV_SLOTS  Ram      = { Context, RamRead, RamWrite, RamFlush };
  FILES             Files    = {0};
  EMU_TPM_NV_SLOTS  Disk     = { &Files, FileRead, FileWrite, FileFlush };
  EMU_TPM_NV_SYNC   Sync;
  NTSTATUS          Status = STATUS_SUCCESS;

  WdfWaitLockAcquire (Context->Lock, NULL);
  if (EmuTpmNvSyncLoad (&Ram, Context->Buffer, &Context->Known, &Sync)) {
    Status = OpenFiles (&Files);
    if (NT_SUCCESS (Status)) {
      EmuTpmNvSyncSave (&Disk, Context->Buffer, &Context->Known, &Sync);
      if (!NT_SUCCESS (Files.Failure)) {
        Status = Files.Failure;
        Sync.Result = EmuTpmNvSyncIoError;
        Context->Known.Valid = 0;
      }
    } else {
      Sync.Result = EmuTpmNvSyncIoError;
    }

    CloseFiles (&Files);
  }

  RtlSecureZeroMemory (Context->Buffer, EMU_TPM_NV_SYNC_WORK_SIZE);
  Record (Device, Context, &Sync, Status);
  WdfWaitLockRelease (Context->Lock);
}

VOID EvtWork (WDFWORKITEM WorkItem)
{
  WDFDEVICE  Device = (WDFDEVICE)WdfWorkItemGetParentObject (WorkItem);

  if (InterlockedCompareExchange (&GetContext (Device)->InD0, 0, 0) != 0) {
    SaveNow (Device);
  }
}

static VOID Notified (PVOID NotificationContext, ULONG NotifyCode)
{
  WDFDEVICE  Device = (WDFDEVICE)NotificationContext;

  if (NotifyCode == 0x80) {
    WdfWorkItemEnqueue (GetContext (Device)->Work);
  }
}

NTSTATUS EvtShutdown (WDFDEVICE Device, PIRP Irp)
{
    T70_TRACE_ENTRY();
  SaveNow (Device);
  Irp->IoStatus.Status      = STATUS_SUCCESS;
  Irp->IoStatus.Information = 0;
  IoCompleteRequest (Irp, IO_NO_INCREMENT);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* ---- Power and resources ---------------------------------------------- */

NTSTATUS EvtD0Entry (WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    T70_TRACE_POWER(PreviousState);
  UNREFERENCED_PARAMETER (PreviousState);
  InterlockedExchange (&GetContext (Device)->InD0, 1);
  WdfWorkItemEnqueue (GetContext (Device)->Work);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS EvtD0Exit (WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    T70_TRACE_POWER(TargetState);
  UNREFERENCED_PARAMETER (TargetState);
  WdfWorkItemFlush (GetContext (Device)->Work);
  InterlockedExchange (&GetContext (Device)->InD0, 0);
  WdfWorkItemFlush (GetContext (Device)->Work);
  if (WdfDeviceGetSystemPowerAction (Device) == PowerActionNone) {
    SaveNow (Device);
  }

  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS EvtPrepareHardware (WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
  DEVICE_CONTEXT                   *Context = GetContext (Device);
  PCM_PARTIAL_RESOURCE_DESCRIPTOR  Memory   = NULL;
  ULONG                            Index;
  NTSTATUS                         Status;

  UNREFERENCED_PARAMETER (Raw);
  for (Index = 0; Index < WdfCmResourceListGetCount (Translated); Index++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR  Descriptor = WdfCmResourceListGetDescriptor (Translated, Index);
    if ((Descriptor != NULL) && (Descriptor->Type == CmResourceTypeMemory)) {
      if (Memory != NULL) {
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
      }

      Memory = Descriptor;
    }
  }

  /* Exactly the two slots of EmuTpm/Layout.h, nothing else. */
  if ((Memory == NULL) ||
      ((ULONG64)Memory->u.Memory.Start.QuadPart != EMU_TPM_REGION_BASE + EMU_TPM_STORE_CRS_OFFSET) ||
      (Memory->u.Memory.Length != EMU_TPM_STORE_CRS_SIZE))
  {
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
  }

  Context->Slots = MmMapIoSpaceEx (Memory->u.Memory.Start, EMU_TPM_STORE_CRS_SIZE, PAGE_READONLY | PAGE_NOCACHE);
  if (Context->Slots == NULL) {
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
  }

  Status = WdfFdoQueryForInterface (
             Device,
             &GUID_ACPI_INTERFACE_STANDARD2,
             (PINTERFACE)&Context->Acpi,
             sizeof (Context->Acpi),
             1,
             NULL
             );
  if (NT_SUCCESS (Status)) {
    Context->AcpiInterface = TRUE;
    Status                 = Context->Acpi.RegisterForDeviceNotifications (Context->Acpi.Context, Notified, Device);
    Context->AcpiNotify    = NT_SUCCESS (Status);
  }

  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS EvtReleaseHardware (WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
  DEVICE_CONTEXT  *Context = GetContext (Device);

  UNREFERENCED_PARAMETER (Translated);
  if (Context->AcpiNotify) {
    Context->Acpi.UnregisterForDeviceNotifications (Context->Acpi.Context);
    Context->AcpiNotify = FALSE;
  }

  WdfWorkItemFlush (Context->Work);
  if (Context->AcpiInterface) {
    Context->Acpi.InterfaceDereference (Context->Acpi.Context);
    Context->AcpiInterface = FALSE;
  }

  WdfWaitLockAcquire (Context->Lock, NULL);
  if (Context->Slots != NULL) {
    MmUnmapIoSpace ((PVOID)Context->Slots, EMU_TPM_STORE_CRS_SIZE);
    Context->Slots = NULL;
  }

  WdfWaitLockRelease (Context->Lock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

VOID EvtDeviceCleanup (WDFOBJECT Object)
{
  DEVICE_CONTEXT  *Context = GetContext ((WDFDEVICE)Object);

  if (Context->Shutdown) {
    IoUnregisterShutdownNotification (WdfDeviceWdmGetDeviceObject ((WDFDEVICE)Object));
  }

  if (Context->Buffer != NULL) {
    ExFreePoolWithTag (Context->Buffer, POOL_TAG);
  }
}

NTSTATUS EvtDeviceAdd (WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    T70_TRACE_ENTRY();
  WDF_PNPPOWER_EVENT_CALLBACKS  Pnp;
  WDF_OBJECT_ATTRIBUTES         Attributes;
  WDF_WORKITEM_CONFIG           WorkConfig;
  DEVICE_CONTEXT                *Context;
  WDFDEVICE                     Device;
  NTSTATUS                      Status;

  UNREFERENCED_PARAMETER (Driver);
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT (&Pnp);
  Pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
  Pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
  Pnp.EvtDeviceD0Entry         = EvtD0Entry;
  Pnp.EvtDeviceD0Exit          = EvtD0Exit;
  WdfDeviceInitSetPnpPowerEventCallbacks (DeviceInit, &Pnp);
  Status = WdfDeviceInitAssignWdmIrpPreprocessCallback (DeviceInit, EvtShutdown, IRP_MJ_SHUTDOWN, NULL, 0);
  if (!NT_SUCCESS (Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE (&Attributes, DEVICE_CONTEXT);
  Attributes.EvtCleanupCallback = EvtDeviceCleanup;
  Status                        = WdfDeviceCreate (&DeviceInit, &Attributes, &Device);
  if (!NT_SUCCESS (Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  Context         = GetContext (Device);
  Context->Buffer = ExAllocatePool2 (POOL_FLAG_NON_PAGED, EMU_TPM_NV_SYNC_WORK_SIZE, POOL_TAG);
  if (Context->Buffer == NULL) {
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_INSUFFICIENT_RESOURCES);
  }

  Status = WdfWaitLockCreate (WDF_NO_OBJECT_ATTRIBUTES, &Context->Lock);
  if (!NT_SUCCESS (Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  WDF_WORKITEM_CONFIG_INIT (&WorkConfig, EvtWork);
  WDF_OBJECT_ATTRIBUTES_INIT (&Attributes);
  Attributes.ParentObject = Device;
  Status                  = WdfWorkItemCreate (&WorkConfig, &Attributes, &Context->Work);
  if (!NT_SUCCESS (Status)) {
    return (NTSTATUS)T70_TRACE_RESULT(Status);
  }

  Status = IoRegisterShutdownNotification (WdfDeviceWdmGetDeviceObject (Device));
  Context->Shutdown = NT_SUCCESS (Status);
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

NTSTATUS DriverEntry (PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG  Config;

  WDF_DRIVER_CONFIG_INIT (&Config, EvtDeviceAdd);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate (DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
