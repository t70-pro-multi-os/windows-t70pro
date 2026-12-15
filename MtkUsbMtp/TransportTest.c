// SPDX-License-Identifier: BSD-2-Clause-Patent
/* SDK-level ARM64 fake of the Win32/GenericUSBFn calls. */
#include "Transport.h"
#include <cfgmgr32.h>
#include <winioctl.h>
#include <GenericUsbFnIoctl.h>
#include <stdint.h>

static DWORD LastError, ExpectedCode, ExpectedLength, ExpectedId, ResultBytes, ResultError;
static DWORD Submitted, Actives, Closes, SizeCalls, ListCalls, Creates, Cancels, Drains, Failures;
static BOOL ResultPending, StopSet, CancelSet, CompleteSet, Resize, Pending, SawCancel;
static DWORD Phase;
static USBFN_NOTIFICATION Notification;
static USBFN_CLASS_INFORMATION_PACKET Class;
static OVERLAPPED *Current;
static const GUID Guid = {0x87a91b73,3,4,{5,6,7,8,9,10,11,12}};
static WCHAR ListText[16] = L"MTP1\0";
static const HANDLE Stop = (HANDLE)1, Cancel = (HANDLE)2, Event = (HANDLE)3, Device = (HANDLE)4;
static union { UINT64 Align; BYTE Data[2048]; } Allocations[4];
static BOOL Allocated[4];

#define EXPECT(X) do { if (!(X) && !Failures) Failures = __LINE__; } while (0)
#define CHECK(X) do { if (Failures) return Failures; if (!(X)) return __LINE__; } while (0)

static DWORD WINAPI MockGetLastError(void) { return LastError; }
static HANDLE WINAPI MockGetProcessHeap(void) { return (HANDLE)7; }
static void *WINAPI MockHeapAlloc(HANDLE Heap, DWORD Flags, SIZE_T Size)
{
  EXPECT(Heap == (HANDLE)7 && Flags == HEAP_ZERO_MEMORY && Size <= sizeof(Allocations[0].Data));
  for (unsigned Index = 0; Index < ARRAYSIZE(Allocations); ++Index) {
    if (Allocated[Index]) continue;
    Allocated[Index] = TRUE;
    for (SIZE_T Byte = 0; Byte < Size; ++Byte) Allocations[Index].Data[Byte] = 0;
    return Allocations[Index].Data;
  }
  return NULL;
}
static BOOL WINAPI MockHeapFree(HANDLE Heap, DWORD Flags, void *Memory)
{
  EXPECT(Heap == (HANDLE)7 && !Flags);
  for (unsigned Index = 0; Index < ARRAYSIZE(Allocations); ++Index) {
    if (Memory != Allocations[Index].Data) continue;
    EXPECT(Allocated[Index]);
    Allocated[Index] = FALSE;
    return TRUE;
  }
  EXPECT(FALSE);
  return FALSE;
}
static CONFIGRET WINAPI MockSize(PULONG Count, LPGUID Interface, DEVINSTID_W Id, ULONG Flags)
{
  EXPECT(Interface->Data1 == Guid.Data1 && !Id && Flags == CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
  ++SizeCalls;
  *Count = ARRAYSIZE(ListText);
  return CR_SUCCESS;
}
static CONFIGRET WINAPI MockList(LPGUID Interface, DEVINSTID_W Id, PWSTR List, ULONG Count, ULONG Flags)
{
  EXPECT(Interface->Data1 == Guid.Data1 && !Id && Flags == CM_GET_DEVICE_INTERFACE_LIST_PRESENT &&
         Count == ARRAYSIZE(ListText));
  ++ListCalls;
  if (Resize) {
    Resize = FALSE;
    return CR_BUFFER_SMALL;
  }
  for (ULONG Index = 0; Index < Count; ++Index) List[Index] = ListText[Index];
  return CR_SUCCESS;
}
static DWORD WINAPI MockMapError(CONFIGRET Error, DWORD Fallback)
{
  UNREFERENCED_PARAMETER(Error);
  return Fallback;
}
static DWORD WINAPI MockWaitOne(HANDLE Handle, DWORD Time)
{
  EXPECT(Handle == Stop && !Time);
  return StopSet ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}
static DWORD WINAPI MockWait(DWORD Count, const HANDLE *Handles, BOOL All, DWORD Time)
{
  EXPECT(Count && Count <= 3 && Handles[0] == Stop && !All);
  if (Time == 0) {
    if (Count == 2) EXPECT(Handles[1] == Cancel);
    if (StopSet) return WAIT_OBJECT_0;
    if (CancelSet && Count == 2) return WAIT_OBJECT_0 + 1;
    return WAIT_TIMEOUT;
  }
  EXPECT(Time == INFINITE && Pending && Count >= 2 && Handles[Count - 1] == Event);
  if (!CompleteSet) {
    if (Count == 2) StopSet = TRUE;
    else CancelSet = TRUE;
    return WAIT_OBJECT_0 + (Count == 2 ? 0u : 1u);
  }
  return WAIT_OBJECT_0 + Count - 1;
}
static HANDLE WINAPI MockCreateFile(LPCWSTR Path, DWORD Access, DWORD Share, LPSECURITY_ATTRIBUTES Security,
                                    DWORD Open, DWORD Flags, HANDLE Template)
{
  EXPECT(Path[0] == L'M' && Path[3] == L'1' && !Path[4] &&
         Access == (GENERIC_READ | GENERIC_WRITE) && !Share && !Security &&
         Open == OPEN_EXISTING && Flags == FILE_FLAG_OVERLAPPED && !Template);
  ++Creates;
  return Device;
}
static HANDLE WINAPI MockCreateEvent(LPSECURITY_ATTRIBUTES Security, BOOL Manual, BOOL Signaled, LPCWSTR Name)
{
  EXPECT(!Security && Manual && !Signaled && !Name && !Pending);
  return Event;
}
static BOOL WINAPI MockClose(HANDLE Handle)
{
  EXPECT(!Pending);
  if (Handle == Device) ++Closes;
  else EXPECT(Handle == Event);
  return TRUE;
}
static BOOL WINAPI MockIo(HANDLE Handle, DWORD Code, void *Input, DWORD InputLength,
                          void *Output, DWORD OutputLength, DWORD *Bytes, OVERLAPPED *Overlapped)
{
  EXPECT(Handle == Device && Overlapped && Overlapped->hEvent == Event && !Pending);
  ++Submitted;
  if (Code == IOCTL_GENERICUSBFN_GET_CLASS_INFO) {
    EXPECT(!Phase && !Input && !InputLength && OutputLength == sizeof(Class));
    *(USBFN_CLASS_INFORMATION_PACKET *)Output = Class;
    *Bytes = sizeof(Class);
    return TRUE;
  }
  if (Code == IOCTL_GENERICUSBFN_ACTIVATE_USB_BUS) {
    EXPECT(!Phase && !Input && !InputLength && !Output && !OutputLength);
    ++Actives;
    Phase = 1;
    return TRUE;
  }
  EXPECT(Phase && Code == ExpectedCode && OutputLength == ExpectedLength);
  if (Code == IOCTL_GENERICUSBFN_BUS_EVENT_NOTIFICATION) {
    EXPECT(!Input && !InputLength && OutputLength == sizeof(Notification));
    *(USBFN_NOTIFICATION *)Output = Notification;
  } else {
    EXPECT(Input && InputLength == sizeof(USBFNPIPEID) && *(USBFNPIPEID *)Input == ExpectedId);
    if (Code == IOCTL_GENERICUSBFN_SET_PIPE_STATE) EXPECT(*(BOOLEAN *)Output == TRUE);
  }
  if (ResultPending) {
    Pending = TRUE;
    Current = Overlapped;
    LastError = ERROR_IO_PENDING;
    return FALSE;
  }
  if (ResultError) {
    LastError = ResultError;
    return FALSE;
  }
  *Bytes = ResultBytes;
  return TRUE;
}
static BOOL WINAPI MockCancel(HANDLE Handle, OVERLAPPED *Overlapped)
{
  EXPECT(Handle == Device && Pending && Overlapped == Current);
  ++Cancels;
  SawCancel = TRUE;
  /* Completion can win against CancelIoEx. The request still needs draining. */
  LastError = ERROR_NOT_FOUND;
  return FALSE;
}
static BOOL WINAPI MockResult(HANDLE Handle, OVERLAPPED *Overlapped, DWORD *Bytes, BOOL Wait)
{
  EXPECT(Handle == Device && Pending && Overlapped == Current &&
         (Wait ? SawCancel && !CompleteSet : CompleteSet));
  if (Wait) ++Drains;
  Pending = FALSE;
  SawCancel = FALSE;
  *Bytes = ResultBytes;
  return TRUE;
}

#define GetLastError MockGetLastError
#define GetProcessHeap MockGetProcessHeap
#define HeapAlloc MockHeapAlloc
#define HeapFree MockHeapFree
#define CM_Get_Device_Interface_List_SizeW MockSize
#define CM_Get_Device_Interface_ListW MockList
#define CM_MapCrToWin32Err MockMapError
#define WaitForSingleObject MockWaitOne
#define WaitForMultipleObjects MockWait
#define CreateFileW MockCreateFile
#define CreateEventW MockCreateEvent
#define CloseHandle MockClose
#define DeviceIoControl MockIo
#define CancelIoEx MockCancel
#define GetOverlappedResult MockResult
#include "Transport.c"

static void FillPipe(USBFN_PIPE_INFORMATION *Pipe, BYTE Address, BYTE Type, USHORT Packet, BYTE Interval,
                     USBFNPIPEID Id)
{
  Pipe->EpDesc.bLength = sizeof(Pipe->EpDesc);
  Pipe->EpDesc.bDescriptorType = USB_ENDPOINT_DESCRIPTOR_TYPE;
  Pipe->EpDesc.bEndpointAddress = Address;
  Pipe->EpDesc.bmAttributes = Type;
  Pipe->EpDesc.wMaxPacketSize = Packet;
  Pipe->EpDesc.bInterval = Interval;
  Pipe->PipeId = Id;
}
static void SetIo(DWORD Code, DWORD Id, DWORD Length, DWORD Bytes)
{
  ExpectedCode = Code;
  ExpectedId = Id;
  ExpectedLength = Length;
  ResultBytes = Bytes;
  ResultError = 0;
  ResultPending = FALSE;
  CompleteSet = FALSE;
}
static DWORD Bus(MTK_USBFN_PORT *T, USBFN_EVENT Type, USBFN_NOTIFICATION *Message)
{
  Notification.Event = Type;
  SetIo(IOCTL_GENERICUSBFN_BUS_EVENT_NOTIFICATION, 0, sizeof(Notification), sizeof(Notification));
  return MtkMtpTransportWaitEvent(T, Message);
}

ULONG TestMain(void)
{
  MTK_USBFN_PORT *T = NULL;
  USBFN_NOTIFICATION Message;
  USB_DEFAULT_PIPE_SETUP_PACKET Setup = {0};
  BYTE Buffer[512] = {0};
  DWORD Bytes = 1;
  USHORT ControlBytes;
  USBFN_CLASS_INTERFACE *Full = &Class.FullSpeedClassInterface;
  USBFN_CLASS_INTERFACE *High = &Class.HighSpeedClassInterface;
  Full->InterfaceNumber = 3;
  Full->PipeCount = 4;
  FillPipe(&Full->PipeArr[0], 0x82, USB_ENDPOINT_TYPE_INTERRUPT, 32, 10, 9);
  FillPipe(&Full->PipeArr[1], 0x00, USB_ENDPOINT_TYPE_CONTROL, 64, 0, 0);
  FillPipe(&Full->PipeArr[2], 0x01, USB_ENDPOINT_TYPE_BULK, 64, 0, 4);
  FillPipe(&Full->PipeArr[3], 0x81, USB_ENDPOINT_TYPE_BULK, 64, 0, 13);
  High->InterfaceNumber = 7;
  High->PipeCount = 3;
  FillPipe(&High->PipeArr[0], 0x01, USB_ENDPOINT_TYPE_BULK, 512, 0, 11);
  FillPipe(&High->PipeArr[1], 0x81, USB_ENDPOINT_TYPE_BULK, 512, 0, 2);
  FillPipe(&High->PipeArr[2], 0x82, USB_ENDPOINT_TYPE_INTERRUPT, 64, 8, 5);
  CHECK(MtkMtpTransportOpen(&Guid, NULL, &T) == ERROR_INVALID_PARAMETER && !T);
  StopSet = TRUE;
  CHECK(MtkMtpTransportOpen(&Guid, Stop, &T) == ERROR_OPERATION_ABORTED && !SizeCalls);
  StopSet = FALSE;
  ListText[0] = 0;
  CHECK(MtkMtpTransportOpen(&Guid, Stop, &T) == ERROR_NOT_FOUND && !Creates);
  ListText[0] = L'M';
  ListText[5] = L'X';
  CHECK(MtkMtpTransportOpen(&Guid, Stop, &T) == ERROR_DUP_NAME && !Creates);
  ListText[5] = 0;
  High->PipeArr[2].PipeId = 2;
  CHECK(MtkMtpTransportOpen(&Guid, Stop, &T) == ERROR_INVALID_DATA && !T && Creates == 1 && Closes == 1);
  High->PipeArr[2].PipeId = 5;
  High->PipeArr[2].EpDesc.bEndpointAddress = 0x83;
  CHECK(MtkMtpTransportOpen(&Guid, Stop, &T) == ERROR_INVALID_DATA && !T && Closes == 2);
  High->PipeArr[2].EpDesc.bEndpointAddress = 0x82;
  High->PipeArr[2].EpDesc.bInterval = 17;
  CHECK(MtkMtpTransportOpen(&Guid, Stop, &T) == ERROR_INVALID_DATA && !T && Closes == 3);
  High->PipeArr[2].EpDesc.bInterval = 8;
  Resize = TRUE;
  DWORD Before = SizeCalls;
  CHECK(MtkMtpTransportOpen(&Guid, Stop, &T) == ERROR_SUCCESS && T &&
        SizeCalls == Before + 2 && SizeCalls == ListCalls && !Actives);
  CHECK(MtkMtpTransportWaitEvent(T, &Message) == ERROR_INVALID_STATE);
  CHECK(MtkMtpTransportActivate(T) == ERROR_SUCCESS && Actives == 1);
  CHECK(MtkMtpTransportActivate(T) == ERROR_SUCCESS && Actives == 1);
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, NULL) == ERROR_NOT_READY && !Bytes);
  Notification.u.BusSpeed = UsbfnBusSpeedHigh;
  CHECK(Bus(T, UsbfnEventReset, &Message) == ERROR_SUCCESS && Message.u.BusSpeed == UsbfnBusSpeedHigh);
  Notification.u.ConfigurationValue = 1;
  CHECK(Bus(T, UsbfnEventConfigured, &Message) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN_APPEND_ZERO_PKT, 2, 512, 512);
  CHECK(MtkMtpTransportWriteBulk(T, Buffer, sizeof(Buffer), TRUE, NULL) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN, 2, 64, 64);
  CHECK(MtkMtpTransportWriteBulk(T, Buffer, 64, TRUE, NULL) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN, 2, 511, 511);
  CHECK(MtkMtpTransportWriteBulk(T, Buffer, 511, TRUE, NULL) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN, 2, 0, 0);
  CHECK(MtkMtpTransportWriteBulk(T, NULL, 0, TRUE, NULL) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN, 2, 512, 511);
  CHECK(MtkMtpTransportWriteBulk(T, Buffer, sizeof(Buffer), FALSE, NULL) == ERROR_WRITE_FAULT);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_OUT, 11, 512, 12);
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, NULL) == ERROR_SUCCESS && Bytes == 12);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_OUT, 11, 512, 0);
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, NULL) == ERROR_SUCCESS && !Bytes);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_OUT, 11, 512, 513);
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, NULL) == ERROR_INVALID_DATA && !Bytes);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN, 5, 12, 12);
  CHECK(MtkMtpTransportWriteInterrupt(T, Buffer, 12, NULL) == ERROR_SUCCESS);
  CHECK(MtkMtpTransportWriteInterrupt(T, Buffer, 65, NULL) == ERROR_INVALID_PARAMETER);
  CHECK(Bus(T, UsbfnEventUnConfigured, &Message) == ERROR_SUCCESS);
  CHECK(MtkMtpTransportWriteInterrupt(T, Buffer, 12, NULL) == ERROR_NOT_READY);
  Notification.u.BusSpeed = UsbfnBusSpeedFull;
  CHECK(Bus(T, UsbfnEventReset, &Message) == ERROR_SUCCESS);
  Notification.u.ConfigurationValue = 1;
  CHECK(Bus(T, UsbfnEventConfigured, &Message) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN_APPEND_ZERO_PKT, 13, 64, 64);
  CHECK(MtkMtpTransportWriteBulk(T, Buffer, 64, TRUE, NULL) == ERROR_SUCCESS);

  Setup.bmRequestType.B = 0xa1;
  Setup.bRequest = 0x67;
  Setup.wIndex.W = 3;
  Setup.wLength = 4;
  Notification.u.SetupPacket = Setup;
  CHECK(Bus(T, UsbfnEventSetupPacket, &Message) == ERROR_SUCCESS);
  CHECK(MtkMtpTransportControlStatus(T, &Setup) == ERROR_INVALID_STATE);
  CHECK(MtkMtpTransportControlIn(T, &Setup, Buffer, 5) == ERROR_INVALID_PARAMETER);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_IN, 0, 4, 4);
  CHECK(MtkMtpTransportControlIn(T, &Setup, Buffer, 4) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_OUT, 0, 0, 0);
  CHECK(MtkMtpTransportControlStatus(T, &Setup) == ERROR_SUCCESS);
  CHECK(MtkMtpTransportControlStatus(T, &Setup) == ERROR_INVALID_STATE);

  Setup.bmRequestType.B = 0x21;
  Setup.bRequest = 0x64;
  Setup.wLength = 6;
  Notification.u.SetupPacket = Setup;
  CHECK(Bus(T, UsbfnEventSetupPacket, &Message) == ERROR_SUCCESS);
  CHECK(MtkMtpTransportControlOut(T, &Setup, Buffer, 5, &ControlBytes) == ERROR_INSUFFICIENT_BUFFER);
  SetIo(IOCTL_GENERICUSBFN_TRANSFER_OUT, 0, 6, 6);
  CHECK(MtkMtpTransportControlOut(T, &Setup, Buffer, sizeof(Buffer), &ControlBytes) == ERROR_SUCCESS &&
        ControlBytes == 6);
  SetIo(IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_IN, 0, 0, 0);
  CHECK(MtkMtpTransportControlStatus(T, &Setup) == ERROR_SUCCESS);

  Setup.bRequest = 0x66;
  Setup.wLength = 0;
  Notification.u.SetupPacket = Setup;
  CHECK(Bus(T, UsbfnEventSetupPacket, &Message) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_CONTROL_STATUS_HANDSHAKE_IN, 0, 0, 0);
  CHECK(MtkMtpTransportControlStatus(T, &Setup) == ERROR_SUCCESS);
  CHECK(Bus(T, UsbfnEventSetupPacket, &Message) == ERROR_SUCCESS);
  SetIo(IOCTL_GENERICUSBFN_SET_PIPE_STATE, 0, sizeof(BOOLEAN), 0);
  CHECK(MtkMtpTransportControlStall(T, &Setup) == ERROR_SUCCESS);
  CHECK(MtkMtpTransportControlStatus(T, &Setup) == ERROR_INVALID_STATE);

  SetIo(IOCTL_GENERICUSBFN_TRANSFER_OUT, 4, 512, 64);
  ResultPending = CompleteSet = TRUE;
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, Cancel) == ERROR_SUCCESS && Bytes == 64);
  CompleteSet = FALSE;
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, Cancel) == ERROR_OPERATION_ABORTED &&
        !Bytes && Cancels == 1 && Drains == 1 && !Pending);
  Before = Submitted;
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, Cancel) == ERROR_OPERATION_ABORTED &&
        Submitted == Before);
  CancelSet = FALSE;

  Notification.Event = UsbfnEventSuspend;
  SetIo(IOCTL_GENERICUSBFN_BUS_EVENT_NOTIFICATION, 0, sizeof(Notification), sizeof(Notification));
  ResultPending = TRUE;
  CHECK(MtkMtpTransportWaitEvent(T, &Message) == ERROR_OPERATION_ABORTED && Cancels == 2 &&
        Drains == 2 && !Pending);
  StopSet = FALSE;
  CHECK(Bus(T, UsbfnEventBusTearDown, &Message) == ERROR_SUCCESS && Message.Event == UsbfnEventBusTearDown);
  CHECK(MtkMtpTransportReadBulk(T, Buffer, sizeof(Buffer), &Bytes, NULL) == ERROR_NOT_READY);
  SetIo(IOCTL_GENERICUSBFN_BUS_EVENT_NOTIFICATION, 0, sizeof(Notification), 0);
  ResultError = ERROR_DEVICE_NOT_CONNECTED;
  CHECK(MtkMtpTransportWaitEvent(T, &Message) == ERROR_DEVICE_NOT_CONNECTED);
  MtkMtpTransportClose(T);
  CHECK(Closes == 4 && !Allocated[0] && !Allocated[1] && !Allocated[2] && !Allocated[3]);
  return 0;
}
