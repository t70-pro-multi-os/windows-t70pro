/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Transport.h"

#include <cfgmgr32.h>
#include <winioctl.h>
#include <GenericUsbFnIoctl.h>

enum { BulkIn, BulkOut, InterruptIn, EndpointCount };
enum { UsbfsPacket = 64, UsbhsPacket = 512, InterruptMaxPacket = 64 };

typedef struct {
  USBFNPIPEID Id;
  USHORT Packet;
} MTP_PIPE;

typedef struct {
  BYTE InterfaceNumber;
  MTP_PIPE Pipe[EndpointCount];
} MTP_INTERFACE;

struct MTK_USBFN_PORT {
  HANDLE Device;
  HANDLE Stop;
  MTP_INTERFACE FullSpeed;
  MTP_INTERFACE HighSpeed;
  USBFN_BUS_SPEED Speed;
  volatile LONG ConfiguredSpeed;
  BOOL Activated;
  BOOL SetupPending;
  BOOL ControlDataDone;
  USB_DEFAULT_PIPE_SETUP_PACKET Setup;
};

static DWORD CheckStop(HANDLE Stop)
{
  DWORD Wait = WaitForSingleObject(Stop, 0);
  if (Wait == WAIT_TIMEOUT) return ERROR_SUCCESS;
  if (Wait == WAIT_OBJECT_0) return ERROR_OPERATION_ABORTED;
  return Wait == WAIT_FAILED ? GetLastError() : ERROR_INVALID_HANDLE;
}

/* One completion event per IOCTL permits a notification waiter, EP0 and
 * data workers on the same file. Cancellation must drain the overlapped
 * request before the caller's stack or transfer buffer goes away. */
static DWORD UsbfnIo(MTK_USBFN_PORT *Transport, DWORD Code, void *Input, DWORD InputLength,
                     void *Output, DWORD OutputLength, HANDLE Cancel, DWORD *Transferred)
{
  HANDLE Events[3] = {Transport->Stop, Cancel, NULL};
  DWORD CancelCount = Cancel && Cancel != Transport->Stop ? 2u : 1u;
  DWORD Wait = WaitForMultipleObjects(CancelCount, Events, FALSE, 0);
  if (Wait != WAIT_TIMEOUT)
    return Wait == WAIT_FAILED ? GetLastError() : ERROR_OPERATION_ABORTED;

  OVERLAPPED Overlapped = {0};
  Overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!Overlapped.hEvent) return GetLastError();
  Events[CancelCount] = Overlapped.hEvent;
  DWORD Bytes = 0;
  DWORD Status = ERROR_SUCCESS;
  if (!DeviceIoControl(Transport->Device, Code, Input, InputLength, Output, OutputLength,
                       &Bytes, &Overlapped)) {
    Status = GetLastError();
    if (Status == ERROR_IO_PENDING) {
      Wait = WaitForMultipleObjects(CancelCount + 1, Events, FALSE, INFINITE);
      if (Wait == WAIT_OBJECT_0 + CancelCount) {
        Status = GetOverlappedResult(Transport->Device, &Overlapped, &Bytes, FALSE) ?
                 ERROR_SUCCESS : GetLastError();
      } else {
        Status = Wait == WAIT_FAILED ? GetLastError() : ERROR_OPERATION_ABORTED;
        (void)CancelIoEx(Transport->Device, &Overlapped);
        (void)GetOverlappedResult(Transport->Device, &Overlapped, &Bytes, TRUE);
      }
    }
  }
  CloseHandle(Overlapped.hEvent);
  if (Status == ERROR_SUCCESS && Transferred) *Transferred = Bytes;
  return Status;
}

static DWORD OpenInterface(const GUID *InterfaceGuid, HANDLE Stop, HANDLE *Device)
{
  const ULONG Flags = CM_GET_DEVICE_INTERFACE_LIST_PRESENT;
  GUID Guid = *InterfaceGuid;
  for (unsigned Attempt = 0; Attempt < 8; ++Attempt) {
    DWORD Status = CheckStop(Stop);
    if (Status != ERROR_SUCCESS) return Status;
    ULONG Count;
    CONFIGRET Result = CM_Get_Device_Interface_List_SizeW(&Count, &Guid, NULL, Flags);
    if (Result != CR_SUCCESS) return CM_MapCrToWin32Err(Result, ERROR_GEN_FAILURE);
    if (!Count) return ERROR_NOT_FOUND;
    PWSTR List = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)Count * sizeof(WCHAR));
    if (!List) return ERROR_NOT_ENOUGH_MEMORY;
    Result = CM_Get_Device_Interface_ListW(&Guid, NULL, List, Count, Flags);
    if (Result == CR_BUFFER_SMALL) {
      HeapFree(GetProcessHeap(), 0, List);
      continue;
    }
    if (Result != CR_SUCCESS) {
      Status = CM_MapCrToWin32Err(Result, ERROR_GEN_FAILURE);
    } else if (!List[0]) {
      Status = ERROR_NOT_FOUND;
    } else {
      ULONG End = 0;
      while (End < Count && List[End]) ++End;
      if (End >= Count - 1) {
        Status = ERROR_INVALID_DATA;
      } else if (List[End + 1]) {
        Status = ERROR_DUP_NAME;
      } else {
        Status = CheckStop(Stop);
        if (Status == ERROR_SUCCESS) {
          *Device = CreateFileW(List, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                                FILE_FLAG_OVERLAPPED, NULL);
          if (*Device == INVALID_HANDLE_VALUE) Status = GetLastError();
        }
      }
    }
    HeapFree(GetProcessHeap(), 0, List);
    return Status;
  }
  return ERROR_RETRY;
}

static BOOL MapInterface(const USBFN_CLASS_INTERFACE *Class, BOOL HighSpeed, MTP_INTERFACE *Interface)
{
  const USHORT BulkPacket = HighSpeed ? UsbhsPacket : UsbfsPacket;
  if (Class->PipeCount < EndpointCount || Class->PipeCount > EndpointCount + 1) return FALSE;
  BOOL ControlSeen = FALSE;
  for (BYTE Index = 0; Index < Class->PipeCount; ++Index) {
    const USBFN_PIPE_INFORMATION *Pipe = &Class->PipeArr[Index];
    const USB_ENDPOINT_DESCRIPTOR *Endpoint = &Pipe->EpDesc;
    if (Endpoint->bLength != sizeof(*Endpoint) || Endpoint->bDescriptorType != USB_ENDPOINT_DESCRIPTOR_TYPE)
      return FALSE;
    BYTE Slot;
    switch (Endpoint->bEndpointAddress) {
    case 0x00:
      if (ControlSeen || Pipe->PipeId || Endpoint->bmAttributes != USB_ENDPOINT_TYPE_CONTROL ||
          Endpoint->wMaxPacketSize != UsbfsPacket) return FALSE;
      ControlSeen = TRUE;
      continue;
    case 0x81:
      Slot = BulkIn;
      break;
    case 0x01:
      Slot = BulkOut;
      break;
    case 0x82:
      Slot = InterruptIn;
      break;
    default:
      return FALSE;
    }
    if (!Pipe->PipeId || Interface->Pipe[Slot].Id) return FALSE;
    if (Slot == InterruptIn) {
      if (Endpoint->bmAttributes != USB_ENDPOINT_TYPE_INTERRUPT || !Endpoint->wMaxPacketSize ||
          Endpoint->wMaxPacketSize > InterruptMaxPacket || !Endpoint->bInterval ||
          (HighSpeed && Endpoint->bInterval > 16)) return FALSE;
    } else if (Endpoint->bmAttributes != USB_ENDPOINT_TYPE_BULK || Endpoint->wMaxPacketSize != BulkPacket) {
      return FALSE;
    }
    Interface->Pipe[Slot].Id = Pipe->PipeId;
    Interface->Pipe[Slot].Packet = Endpoint->wMaxPacketSize;
  }
  USBFNPIPEID In = Interface->Pipe[BulkIn].Id;
  USBFNPIPEID Out = Interface->Pipe[BulkOut].Id;
  USBFNPIPEID Interrupt = Interface->Pipe[InterruptIn].Id;
  if (!In || !Out || !Interrupt || In == Out || In == Interrupt || Out == Interrupt) return FALSE;
  Interface->InterfaceNumber = Class->InterfaceNumber;
  return TRUE;
}

DWORD MtkMtpTransportOpen(const GUID *InterfaceGuid, HANDLE StopEvent, MTK_USBFN_PORT **Transport)
{
  if (!Transport) return ERROR_INVALID_PARAMETER;
  *Transport = NULL;
  if (!InterfaceGuid || !StopEvent || StopEvent == INVALID_HANDLE_VALUE) return ERROR_INVALID_PARAMETER;
  HANDLE Device = INVALID_HANDLE_VALUE;
  DWORD Status = OpenInterface(InterfaceGuid, StopEvent, &Device);
  if (Status != ERROR_SUCCESS) return Status;
  MTK_USBFN_PORT *Opened = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*Opened));
  if (!Opened) {
    CloseHandle(Device);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  Opened->Device = Device;
  Opened->Stop = StopEvent;
  Opened->Speed = UsbfnBusSpeedMaximum;

  USBFN_CLASS_INFORMATION_PACKET Class = {0};
  DWORD Bytes;
  Status = UsbfnIo(Opened, IOCTL_GENERICUSBFN_GET_CLASS_INFO, NULL, 0, &Class, sizeof(Class), NULL, &Bytes);
  if (Status == ERROR_SUCCESS &&
      (Bytes < (DWORD)FIELD_OFFSET(USBFN_CLASS_INFORMATION_PACKET, InterfaceName) || Bytes > sizeof(Class) ||
       !MapInterface(&Class.FullSpeedClassInterface, FALSE, &Opened->FullSpeed) ||
       !MapInterface(&Class.HighSpeedClassInterface, TRUE, &Opened->HighSpeed)))
    Status = ERROR_INVALID_DATA;
  if (Status != ERROR_SUCCESS) {
    MtkMtpTransportClose(Opened);
    return Status;
  }
  *Transport = Opened;
  return ERROR_SUCCESS;
}

DWORD MtkMtpTransportActivate(MTK_USBFN_PORT *Transport)
{
  if (!Transport) return ERROR_INVALID_PARAMETER;
  DWORD Status = CheckStop(Transport->Stop);
  if (Status != ERROR_SUCCESS || Transport->Activated) return Status;
  Status = UsbfnIo(Transport, IOCTL_GENERICUSBFN_ACTIVATE_USB_BUS, NULL, 0, NULL, 0, NULL, NULL);
  if (Status == ERROR_SUCCESS) Transport->Activated = TRUE;
  return Status;
}

void MtkMtpTransportClose(MTK_USBFN_PORT *Transport)
{
  if (!Transport) return;
  CloseHandle(Transport->Device);
  HeapFree(GetProcessHeap(), 0, Transport);
}

static const MTP_INTERFACE *InterfaceAtSpeed(const MTK_USBFN_PORT *Transport, LONG Speed)
{
  if (Speed == UsbfnBusSpeedHigh) return &Transport->HighSpeed;
  if (Speed == UsbfnBusSpeedFull) return &Transport->FullSpeed;
  return NULL;
}

static BOOL ClassSetup(const MTP_INTERFACE *Interface, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup)
{
  /* The class extension uses wIndex.LowByte to route interface requests. */
  return Interface && (Setup->bmRequestType.B & 0x7fu) == 0x21u &&
         Setup->wIndex.LowByte == Interface->InterfaceNumber;
}

DWORD MtkMtpTransportWaitEvent(MTK_USBFN_PORT *Transport, USBFN_NOTIFICATION *Notification)
{
  if (!Transport || !Notification) return ERROR_INVALID_PARAMETER;
  if (!Transport->Activated) return ERROR_INVALID_STATE;
  USBFN_NOTIFICATION Event = {0};
  DWORD Bytes;
  DWORD Status = UsbfnIo(Transport, IOCTL_GENERICUSBFN_BUS_EVENT_NOTIFICATION,
                         NULL, 0, &Event, sizeof(Event), NULL, &Bytes);
  if (Status != ERROR_SUCCESS) return Status;
  if (Bytes != sizeof(Event) || Event.Event <= UsbfnEventMinimum || Event.Event >= UsbfnEventMaximum)
    return ERROR_INVALID_DATA;

  const MTP_INTERFACE *Interface = InterfaceAtSpeed(Transport, Transport->Speed);
  Transport->SetupPending = FALSE;
  switch (Event.Event) {
  case UsbfnEventAttach:
  case UsbfnEventDetach:
  case UsbfnEventBusTearDown:
    Transport->Speed = UsbfnBusSpeedMaximum;
    InterlockedExchange(&Transport->ConfiguredSpeed, 0);
    break;
  case UsbfnEventReset:
    InterlockedExchange(&Transport->ConfiguredSpeed, 0);
    Transport->Speed = Event.u.BusSpeed;
    if (!InterfaceAtSpeed(Transport, Transport->Speed)) return ERROR_NOT_SUPPORTED;
    break;
  case UsbfnEventUnConfigured:
    InterlockedExchange(&Transport->ConfiguredSpeed, 0);
    break;
  case UsbfnEventConfigured:
    if (!Interface || !Event.u.ConfigurationValue) {
      InterlockedExchange(&Transport->ConfiguredSpeed, 0);
      return ERROR_INVALID_DATA;
    }
    InterlockedExchange(&Transport->ConfiguredSpeed, Transport->Speed);
    break;
  case UsbfnEventSetInterface:
    if (!Interface || Event.u.AlternateInterface.InterfaceNumber != Interface->InterfaceNumber ||
        Event.u.AlternateInterface.AlternateInterfaceNumber) {
      InterlockedExchange(&Transport->ConfiguredSpeed, 0);
      return ERROR_NOT_SUPPORTED;
    }
    /* The fixed MTP interface has only alternate zero. */
    break;
  case UsbfnEventSetupPacket:
    if (!ClassSetup(Interface, &Event.u.SetupPacket)) return ERROR_INVALID_DATA;
    Transport->Setup = Event.u.SetupPacket;
    Transport->SetupPending = TRUE;
    Transport->ControlDataDone = !Transport->Setup.wLength;
    break;
  default:
    break;
  }
  *Notification = Event;
  return ERROR_SUCCESS;
}

static const MTP_PIPE *CurrentPipe(MTK_USBFN_PORT *Transport, unsigned Slot)
{
  const MTP_INTERFACE *Interface = InterfaceAtSpeed(Transport,
      InterlockedCompareExchange(&Transport->ConfiguredSpeed, 0, 0));
  return Interface ? &Interface->Pipe[Slot] : NULL;
}

static DWORD Transfer(MTK_USBFN_PORT *Transport, USBFNPIPEID Pipe, DWORD Code,
                      void *Buffer, DWORD Length, DWORD *Actual, HANDLE Cancel)
{
  DWORD Bytes;
  DWORD Status = UsbfnIo(Transport, Code, &Pipe, sizeof(Pipe), Buffer, Length, Cancel, &Bytes);
  if (Status != ERROR_SUCCESS) return Status;
  if (Bytes > Length) return ERROR_INVALID_DATA;
  if (Actual) *Actual = Bytes;
  else if (Bytes != Length) return ERROR_WRITE_FAULT;
  return ERROR_SUCCESS;
}

DWORD MtkMtpTransportReadBulk(MTK_USBFN_PORT *Transport, void *Buffer,
                              DWORD Capacity, DWORD *Actual, HANDLE CancelEvent)
{
  if (!Actual) return ERROR_INVALID_PARAMETER;
  *Actual = 0;
  if (!Transport || !Buffer || !Capacity) return ERROR_INVALID_PARAMETER;
  const MTP_PIPE *Pipe = CurrentPipe(Transport, BulkOut);
  if (!Pipe) return ERROR_NOT_READY;
  return Transfer(Transport, Pipe->Id, IOCTL_GENERICUSBFN_TRANSFER_OUT,
                  Buffer, Capacity, Actual, CancelEvent);
}

DWORD MtkMtpTransportWriteBulk(MTK_USBFN_PORT *Transport, const void *Buffer,
                               DWORD Length, BOOL AppendZlp, HANDLE CancelEvent)
{
  if (!Transport || (Length && !Buffer)) return ERROR_INVALID_PARAMETER;
  const MTP_PIPE *Pipe = CurrentPipe(Transport, BulkIn);
  if (!Pipe) return ERROR_NOT_READY;
  DWORD Code = AppendZlp && Length && !(Length % Pipe->Packet) ?
               IOCTL_GENERICUSBFN_TRANSFER_IN_APPEND_ZERO_PKT : IOCTL_GENERICUSBFN_TRANSFER_IN;
  return Transfer(Transport, Pipe->Id, Code, (void *)Buffer, Length, NULL, CancelEvent);
}

DWORD MtkMtpTransportWriteInterrupt(MTK_USBFN_PORT *Transport, const void *Buffer,
                                    DWORD Length, HANDLE CancelEvent)
{
  if (!Transport || (Length && !Buffer)) return ERROR_INVALID_PARAMETER;
  const MTP_PIPE *Pipe = CurrentPipe(Transport, InterruptIn);
  if (!Pipe) return ERROR_NOT_READY;
  if (Length > Pipe->Packet) return ERROR_INVALID_PARAMETER;
  return Transfer(Transport, Pipe->Id, IOCTL_GENERICUSBFN_TRANSFER_IN,
                  (void *)Buffer, Length, NULL, CancelEvent);
}

static BOOL SameSetup(const MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup)
{
  return Transport->SetupPending && Transport->Setup.bmRequestType.B == Setup->bmRequestType.B &&
         Transport->Setup.bRequest == Setup->bRequest && Transport->Setup.wValue.W == Setup->wValue.W &&
         Transport->Setup.wIndex.W == Setup->wIndex.W && Transport->Setup.wLength == Setup->wLength;
}

DWORD MtkMtpTransportControlIn(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup,
                               const void *Buffer, USHORT Length)
{
  if (!Transport || !Setup || (Length && !Buffer)) return ERROR_INVALID_PARAMETER;
  if (!SameSetup(Transport, Setup) || Transport->ControlDataDone || !(Setup->bmRequestType.B & 0x80u))
    return ERROR_INVALID_STATE;
  if (Length > Setup->wLength) return ERROR_INVALID_PARAMETER;
  DWORD Status = Transfer(Transport, 0, IOCTL_GENERICUSBFN_TRANSFER_IN, (void *)Buffer, Length, NULL, NULL);
  if (Status == ERROR_SUCCESS) Transport->ControlDataDone = TRUE;
  return Status;
}

DWORD MtkMtpTransportControlOut(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup,
                                void *Buffer, USHORT Capacity, USHORT *Actual)
{
  if (!Actual) return ERROR_INVALID_PARAMETER;
  *Actual = 0;
  if (!Transport || !Setup || !Buffer) return ERROR_INVALID_PARAMETER;
  if (!SameSetup(Transport, Setup) || Transport->ControlDataDone || (Setup->bmRequestType.B & 0x80u))
    return ERROR_INVALID_STATE;
  if (Capacity < Setup->wLength) return ERROR_INSUFFICIENT_BUFFER;
  DWORD Bytes;
  DWORD Status = Transfer(Transport, 0, IOCTL_GENERICUSBFN_TRANSFER_OUT, Buffer, Setup->wLength, &Bytes, NULL);
  if (Status == ERROR_SUCCESS) {
    *Actual = (USHORT)Bytes;
    Transport->ControlDataDone = TRUE;
  }
  return Status;
}

DWORD MtkMtpTransportControlStatus(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup)
{
  if (!Transport || !Setup) return ERROR_INVALID_PARAMETER;
  if (!SameSetup(Transport, Setup) || !Transport->ControlDataDone) return ERROR_INVALID_STATE;
  DWORD Code = Setup->wLength && (Setup->bmRequestType.B & 0x80u) ?
               IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_OUT : IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_IN;
  USBFNPIPEID Pipe = 0;
  Transport->SetupPending = FALSE;
  return UsbfnIo(Transport, Code, &Pipe, sizeof(Pipe), NULL, 0, NULL, NULL);
}

DWORD MtkMtpTransportControlStall(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup)
{
  if (!Transport || !Setup) return ERROR_INVALID_PARAMETER;
  if (!SameSetup(Transport, Setup)) return ERROR_INVALID_STATE;
  USBFNPIPEID Pipe = 0;
  BOOLEAN Stall = TRUE;
  Transport->SetupPending = FALSE;
  return UsbfnIo(Transport, IOCTL_GENERICUSBFN_SET_PIPE_STATE, &Pipe, sizeof(Pipe),
                 &Stall, sizeof(Stall), NULL, NULL);
}
