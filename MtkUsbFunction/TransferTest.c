/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARM64 offline test. No driver binding, connector, or register access. */
#include "UsbFunction.h"

/* Unmodeled WDF functions must never execute in this probe. */
static WDFFUNC Unmodeled[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = Unmodeled;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;

static FN_DEVICE Device;
static FN_ENDPOINT_CONTEXT Queue;
static MTK_MUSB_FUNCTION_EVENTS Event;
static ULONG Ready, Completed, Disconnected, Setups, Resets, Writes;
static ULONG InLength, Undo, Stop;
static ULONG InterruptWrites, InterruptLength, InterruptDisables, Kicks;
static USHORT InterruptPacket;
static BOOLEAN RetiredBeforeDisable;
static MTK_MUSB_FUNCTION_RESULT InterruptStatus;
static UCHAR LastAddress;
static BOOLEAN LastIn;
static NTSTATUS CompletedStatus, Unmark;
static SIZE_T CompletedBytes;
static MTK_MUSB_FUNCTION_RESULT ReadStatus, AbortStatus;
static ULONG Aborts;
static UCHAR AbortedAddress;
static ULONGLONG AbortedToken;
static BOOLEAN AbortedUnderLock;
static UCHAR Buffer[512];

typedef enum {
  ConfirmUnchanged, ConfirmDuplicate, ConfirmRevoke, ConfirmChangeToken,
  ConfirmCloseD0, ConfirmShutdown
} CONFIRM_ACTION;
static CONFIRM_ACTION ConfirmAction;
static ULONG LockDepth, Confirms, Connects, HostEvents, Detaches;
static BOOLEAN InvalidHostCall;
static NTSTATUS ConfirmStatus, HostStatus;
static MTK_MUSB_FUNCTION_RESULT ConnectResult;

static VOID ProbeAcquire(WDFSPINLOCK Lock) { UNREFERENCED_PARAMETER(Lock); ++LockDepth; }
static VOID ProbeRelease(WDFSPINLOCK Lock) { UNREFERENCED_PARAMETER(Lock); --LockDepth; }
static VOID ProbeKick(WDFWORKITEM Item) { UNREFERENCED_PARAMETER(Item); ++Kicks; }
static NTSTATUS ProbeUnmark(WDFREQUEST R) { UNREFERENCED_PARAMETER(R); return Unmark; }
static WDFQUEUE ProbeQueue(WDFREQUEST R) { UNREFERENCED_PARAMETER(R); return (WDFQUEUE)1; }
static FN_ENDPOINT_CONTEXT *ProbeContext(WDFOBJECT Object) { UNREFERENCED_PARAMETER(Object); return &Queue; }
static VOID ProbeRef(WDFOBJECT Object) { UNREFERENCED_PARAMETER(Object); }
static VOID ProbeCompleteInfo(WDFREQUEST R, NTSTATUS Status, ULONG_PTR Bytes)
{
  UNREFERENCED_PARAMETER(R);
  ++Completed; CompletedStatus = Status; CompletedBytes = Bytes;
}
static VOID ProbeComplete(WDFREQUEST R, NTSTATUS Status) { ProbeCompleteInfo(R, Status, 0); }
static ULONG NTAPI ProbeReady(PVOID C, ULONGLONG Token)
{
  UNREFERENCED_PARAMETER(C);
  return Token == 7 || Token == 8 ? Ready : 0;
}
static VOID NTAPI ProbeRearm(PVOID C, ULONGLONG Token)
{
  UNREFERENCED_PARAMETER(C);
  UNREFERENCED_PARAMETER(Token);
}
static VOID ProbeBus(UFXDEVICE U) { UNREFERENCED_PARAMETER(U); }
static VOID ProbeDetach(UFXDEVICE U) { UNREFERENCED_PARAMETER(U); ++Detaches; }
static WDFOBJECT ProbeWorkParent(WDFWORKITEM Item) { UNREFERENCED_PARAMETER(Item); return Device.Device; }
static FN_DEVICE *ProbeDeviceContext(WDFOBJECT Object) { UNREFERENCED_PARAMETER(Object); return &Device; }
static VOID ProbeEventComplete(UFXDEVICE U, NTSTATUS Status)
{
  if (LockDepth || U != Device.Ufx) InvalidHostCall = TRUE;
  ++HostEvents;
  HostStatus = Status;
}
static NTSTATUS NTAPI ProbeConfirm(PVOID Context, ULONGLONG Token)
{
  if (LockDepth || !Device.Working || Context != &Device || Token != 7) InvalidHostCall = TRUE;
  ++Confirms;
  switch (ConfirmAction) {
  case ConfirmDuplicate:
    FnQueueHostConnect(&Device);
    break;
  case ConfirmRevoke:
    Ready &= ~MtkUsbFnExternalVbus;
    FnKick(&Device);
    break;
  case ConfirmChangeToken:
    ProbeAcquire(Device.Lock);
    Device.Lease.Token = 8;
    ProbeRelease(Device.Lock);
    break;
  case ConfirmCloseD0:
  case ConfirmShutdown: {
    BOOLEAN Complete = FALSE;
    ProbeAcquire(Device.Lock);
    Device.Online = FALSE;
    if (ConfirmAction == ConfirmShutdown) Complete = FnTakeHostConnectLocked(&Device);
    ProbeRelease(Device.Lock);
    if (Complete) ProbeEventComplete(Device.Ufx, STATUS_DEVICE_NOT_READY);
    break;
  }
  default:
    break;
  }
  return ConfirmStatus;
}
static MTK_MUSB_FUNCTION_RESULT ProbeConnect(MTK_MUSB_FUNCTION *Core, uint32_t Prerequisites)
{
  if (LockDepth != 1 || !Confirms || Core != &Device.Core ||
      Prerequisites != MtkMusbFunctionConnectReady) InvalidHostCall = TRUE;
  ++Connects;
  return ConnectResult;
}
static VOID ProbeReset(UFXDEVICE U, USB_DEVICE_SPEED Speed)
{
  UNREFERENCED_PARAMETER(U);
  InterruptPacket = 0;
  if (Speed == UsbHighSpeed) ++Resets;
}
static VOID ProbeSetup(UFXENDPOINT Ep, PUSB_DEFAULT_PIPE_SETUP_PACKET Setup)
{
  UNREFERENCED_PARAMETER(Ep);
  UNREFERENCED_PARAMETER(Setup);
  ++Setups;
}
static MTK_MUSB_FUNCTION_RESULT ProbeService(MTK_MUSB_FUNCTION *Core, bool Cable,
                                             MTK_MUSB_FUNCTION_EVENTS *E)
{
  UNREFERENCED_PARAMETER(Core);
  UNREFERENCED_PARAMETER(Cable);
  *E = Event;
  RtlZeroMemory(&Event, sizeof(Event));
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeDisconnect(MTK_MUSB_FUNCTION *Core)
{
  UNREFERENCED_PARAMETER(Core);
  ++Disconnected;
  return Stop ? MtkMusbFunctionIoError : MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeAbort(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address)
{
  ++Aborts;
  AbortedAddress = Address;
  AbortedToken = Token;
  AbortedUnderLock = Core == &Device.Core && LockDepth == 1;
  return AbortStatus;
}
static MTK_MUSB_FUNCTION_RESULT ProbeStall(MTK_MUSB_FUNCTION *Core, uint64_t Token)
{
  UNREFERENCED_PARAMETER(Core);
  UNREFERENCED_PARAMETER(Token);
  ++Undo;
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeArmOut(MTK_MUSB_FUNCTION *Core, uint64_t Token)
{
  UNREFERENCED_PARAMETER(Core);
  UNREFERENCED_PARAMETER(Token);
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeArmStatus(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address)
{
  UNREFERENCED_PARAMETER(Core);
  UNREFERENCED_PARAMETER(Token);
  LastAddress = Address;
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeControlIn(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                                                const uint8_t *Data, uint16_t Bytes, bool Last)
{
  UNREFERENCED_PARAMETER(Core);
  UNREFERENCED_PARAMETER(Token);
  UNREFERENCED_PARAMETER(Data);
  InLength = Bytes; LastIn = Last; ++Writes;
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeBulkIn(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                                             const uint8_t *Data, uint16_t Bytes)
{
  return ProbeControlIn(Core, Token, Data, Bytes, false);
}
static MTK_MUSB_FUNCTION_RESULT ProbeBulkConfig(MTK_MUSB_FUNCTION *Core, uint64_t Token, bool Enable)
{
  UNREFERENCED_PARAMETER(Core);
  UNREFERENCED_PARAMETER(Token);
  UNREFERENCED_PARAMETER(Enable);
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeInterruptConfig(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint16_t Packet)
{
  UNREFERENCED_PARAMETER(Core);
  if (Token != Device.BusToken) return MtkMusbFunctionStale;
  if (Packet && InterruptPacket) return MtkMusbFunctionBusy;
  if (!Packet) {
    ++InterruptDisables;
    RetiredBeforeDisable = !Device.Pipe[FnInterruptIn].Transfer.Request;
  }
  InterruptPacket = Packet;
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeInterruptIn(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                                                   const uint8_t *Data, uint16_t Bytes)
{
  UNREFERENCED_PARAMETER(Core);
  if (Token != Device.BusToken) return MtkMusbFunctionStale;
  if (InterruptStatus != MtkMusbFunctionOk) return InterruptStatus;
  if (!InterruptPacket || Bytes > InterruptPacket || (Bytes && !Data)) return MtkMusbFunctionInvalid;
  ++InterruptWrites;
  InterruptLength = Bytes;
  return MtkMusbFunctionOk;
}
static MTK_MUSB_FUNCTION_RESULT ProbeOut(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                                          uint8_t *Data, uint16_t Capacity, uint16_t *Bytes)
{
  UNREFERENCED_PARAMETER(Core);
  UNREFERENCED_PARAMETER(Token);
  if (ReadStatus != MtkMusbFunctionOk) return ReadStatus;
  if (Capacity < 17) return MtkMusbFunctionBufferTooSmall;
  RtlFillMemory(Data, 17, 0x51);
  *Bytes = 17;
  return MtkMusbFunctionOk;
}

#undef WdfObjectReference
#undef WdfObjectDereference
#define WdfObjectReference ProbeRef
#define WdfObjectDereference ProbeRef
#define WdfSpinLockAcquire ProbeAcquire
#define WdfSpinLockRelease ProbeRelease
#define WdfWorkItemEnqueue ProbeKick
#define WdfWorkItemGetParentObject ProbeWorkParent
#define FnDeviceContext ProbeDeviceContext
#define WdfRequestUnmarkCancelable ProbeUnmark
#define WdfRequestGetIoQueue ProbeQueue
#define FnEndpointContext ProbeContext
#define WdfRequestComplete ProbeComplete
#define WdfRequestCompleteWithInformation ProbeCompleteInfo
#define UfxDeviceNotifyReset ProbeReset
#define UfxDeviceNotifyDetach ProbeDetach
#define UfxDeviceEventComplete ProbeEventComplete
#define UfxDeviceNotifySuspend ProbeBus
#define UfxDeviceNotifyResume ProbeBus
#define UfxEndpointNotifySetup ProbeSetup
#define MtkMusbFunctionService ProbeService
#define MtkMusbFunctionDisconnect ProbeDisconnect
#define MtkMusbFunctionAbortEndpoint ProbeAbort
#define MtkMusbFunctionConnect ProbeConnect
#define MtkMusbFunctionStallControl ProbeStall
#define MtkMusbFunctionAcceptControlOut ProbeArmOut
#define MtkMusbFunctionArmStatusIn ProbeArmStatus
#define MtkMusbFunctionWriteControlIn ProbeControlIn
#define MtkMusbFunctionWriteBulkIn ProbeBulkIn
#define MtkMusbFunctionConfigureBulk ProbeBulkConfig
#define MtkMusbFunctionConfigureInterruptIn ProbeInterruptConfig
#define MtkMusbFunctionWriteInterruptIn ProbeInterruptIn
#define MtkMusbFunctionReadControlOut ProbeOut
#define MtkMusbFunctionReadBulkOut ProbeOut
VOID FnMaskInterruptLocked(FN_DEVICE *D, BOOLEAN Close)
{
  UNREFERENCED_PARAMETER(D);
  UNREFERENCED_PARAMETER(Close);
}
BOOLEAN FnInterruptUsable(FN_DEVICE *D)
{
  return D->IrqLive && !D->IrqFault;
}
BOOLEAN FnArmInterruptLocked(FN_DEVICE *D, LONG Epoch)
{
  UNREFERENCED_PARAMETER(D);
  UNREFERENCED_PARAMETER(Epoch);
  return TRUE;
}
#include "Transfer.c"

#define CHECK(X) do { if (!(X)) return __LINE__; } while (0)

static VOID Inject(ULONG Flags, ULONGLONG Setup, ULONGLONG Control)
{
  Event.Flags = Flags; Event.BusToken = 1; Event.SetupToken = Setup; Event.ControlToken = Control;
  Event.Speed = MtkMusbFunctionHighSpeed;
  FnPump(&Device);
}
static VOID Submit(ULONG Index, ULONG Code, SIZE_T Bytes, BOOLEAN Zlp)
{
  FN_TRANSFER *X = &Device.Pipe[Index].Transfer;
  X->Request = (WDFREQUEST)1; X->Data = Buffer; X->Code = Code;
  X->Length = Bytes; X->Zlp = Zlp;
  X->Token = Index == FnControl ? Device.SetupToken : Device.BusToken;
}

static ULONG TestInterruptIn(void)
{
  FN_COMPLETIONS Done = {0};
  const ULONG Before = Completed, Disconnects = Disconnected;
  RtlZeroMemory(&Device, sizeof(Device));
  Device.Peer.Ready = ProbeReady;
  Device.Peer.Rearm = ProbeRearm;
  Device.Lease.Token = 7;
  Device.Online = Device.Attached = Device.Connected = Device.Clean = TRUE;
  Device.BusToken = 1;
  Device.Speed = MtkMusbFunctionHighSpeed;
  Device.Pipe[FnInterruptIn].Endpoint = (UFXENDPOINT)2;
  Device.Pipe[FnInterruptIn].Packet = 8;
  Device.Pipe[FnInterruptIn].Interval = 6;
  Ready = MtkUsbFnReady;
  Unmark = STATUS_SUCCESS;
  Stop = 0;
  Queue.Device = &Device;
  Queue.Index = FnInterruptIn;

  CHECK(FnInterruptDescriptorValid(MtkMusbFunctionFullSpeed, 1, 255));
  CHECK(FnInterruptDescriptorValid(MtkMusbFunctionHighSpeed, 64, 16));
  CHECK(!FnInterruptDescriptorValid(MtkMusbFunctionHighSpeed, 64, 17));
  CHECK(!FnInterruptDescriptorValid(MtkMusbFunctionFullSpeed, 8, 0));
  CHECK(!FnInterruptDescriptorValid(MtkMusbFunctionFullSpeed, 0, 1));
  CHECK(!FnInterruptDescriptorValid(MtkMusbFunctionHighSpeed, 65, 1));
  CHECK(!FnInterruptDescriptorValid(MtkMusbFunctionHighSpeed, 0x840, 1));
  CHECK(FnConfigureDataLocked(&Device, TRUE, &Done) == STATUS_SUCCESS);
  CHECK(Device.Configured && Device.InterruptPacket == 8 && InterruptPacket == 8);
  CHECK(FnCheckRequest(&Device, FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 8) == STATUS_SUCCESS);
  CHECK(FnCheckRequest(&Device, FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 9) == STATUS_INVALID_BUFFER_SIZE);
  CHECK(FnCheckRequest(&Device, FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_OUT, 8) == STATUS_INVALID_DEVICE_REQUEST);
  CHECK(FnCheckRequest(&Device, FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN_APPEND_ZERO_PKT, 8) ==
        STATUS_NOT_SUPPORTED);

  Submit(FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 8, FALSE);
  InterruptStatus = MtkMusbFunctionHalted;
  FnPump(&Device);
  CHECK(!InterruptWrites && Completed == Before);
  InterruptStatus = MtkMusbFunctionOk;
  FnPump(&Device);
  CHECK(InterruptWrites == 1 && InterruptLength == 8 && Completed == Before);
  Inject(MtkMusbFunctionEventBulkIn, 0, 0);
  CHECK(Completed == Before && Device.Pipe[FnInterruptIn].Transfer.Waiting);
  Event.Flags = MtkMusbFunctionEventInterruptIn;
  Event.BusToken = 2;
  FnPump(&Device);
  CHECK(Completed == Before);
  Inject(MtkMusbFunctionEventInterruptIn, 0, 0);
  CHECK(Completed == Before+1 && CompletedStatus == STATUS_SUCCESS && CompletedBytes == 8);

  CHECK(FnConfigureInterruptLocked(&Device, 28) == STATUS_SUCCESS);
  CHECK(InterruptDisables == 1 && Device.InterruptPacket == 28 && InterruptPacket == 28);
  Device.Pipe[FnInterruptIn].Packet = 28;
  Submit(FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 8, FALSE);
  FnCancel((WDFREQUEST)1);
  CHECK(Completed == Before+2 && CompletedStatus == STATUS_CANCELLED && Device.Connected);
  CHECK(Disconnected == Disconnects && InterruptWrites == 1 && !Aborts);
  Submit(FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 0, TRUE);
  FnPump(&Device);
  CHECK(InterruptWrites == 2 && !InterruptLength && Completed == Before+2);
  Inject(MtkMusbFunctionEventInterruptIn, 0, 0);
  CHECK(Completed == Before+3 && !CompletedBytes && CompletedStatus == STATUS_SUCCESS);

  Submit(FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 10, FALSE);
  FnPump(&Device);
  CHECK(FnConfigureDataLocked(&Device, FALSE, &Done) == STATUS_SUCCESS);
  CHECK(InterruptDisables == 2 && RetiredBeforeDisable && !InterruptPacket && !Device.InterruptPacket);
  CHECK(!Device.Configured && Done.Count == 1 && Completed == Before+3);
  FnComplete(&Done);
  CHECK(Completed == Before+4 && CompletedStatus == STATUS_CANCELLED && Device.Connected);

  RtlZeroMemory(&Done, sizeof(Done));
  CHECK(FnConfigureDataLocked(&Device, TRUE, &Done) == STATUS_SUCCESS);
  Submit(FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 10, FALSE);
  FnPump(&Device);
  Event.Flags = MtkMusbFunctionEventReset;
  Event.BusToken = 2;
  Event.Speed = MtkMusbFunctionHighSpeed;
  FnPump(&Device);
  CHECK(Device.BusToken == 2 && !Device.InterruptPacket && !Device.Configured);
  CHECK(Completed == Before+5 && CompletedStatus == STATUS_CANCELLED);

  CHECK(FnConfigureDataLocked(&Device, TRUE, &Done) == STATUS_SUCCESS);
  Submit(FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 10, FALSE);
  FnPump(&Device);
  CHECK(Device.Pipe[FnInterruptIn].Transfer.Waiting);
  FnCancel((WDFREQUEST)1);
  CHECK(Completed == Before+6 && CompletedStatus == STATUS_CANCELLED && !CompletedBytes &&
        Device.Connected && !Device.Blocked && Disconnected == Disconnects && Kicks == 1);
  CHECK(Aborts == 1 && AbortedAddress == MTK_MUSB_FUNCTION_INTERRUPT_IN &&
        AbortedToken == 2 && AbortedUnderLock);
  return 0;
}

static ULONG TestBulkCancellation(void)
{
  const ULONG Before = Completed, Disconnects = Disconnected, AbortsBefore = Aborts;
  RtlZeroMemory(&Device, sizeof(Device));
  Device.Peer.Ready = ProbeReady;
  Device.Lease.Token = 7;
  Device.BusToken = 1;
  Device.Online = Device.Attached = Device.Connected = Device.Clean = Device.Configured = TRUE;
  Device.Speed = MtkMusbFunctionHighSpeed;
  Device.SetupToken = 13;
  Device.SetupVisible = TRUE;
  Device.Pipe[FnBulkIn].Packet = Device.Pipe[FnBulkOut].Packet = 512;
  Device.Pipe[FnInterruptIn].Packet = Device.InterruptPacket = InterruptPacket = 28;
  Queue.Device = &Device;
  Queue.Index = FnBulkOut;
  ReadStatus = MtkMusbFunctionBusy;
  Submit(FnBulkOut, IOCTL_INTERNAL_USBFN_TRANSFER_OUT, 512, FALSE);
  Submit(FnBulkIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 32, FALSE);
  Submit(FnInterruptIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 8, FALSE);
  FnPump(&Device);
  CHECK(Device.Pipe[FnBulkIn].Transfer.Waiting && Device.Pipe[FnInterruptIn].Transfer.Waiting);
  FnCancel((WDFREQUEST)1);
  CHECK(Completed == Before+1 && CompletedStatus == STATUS_CANCELLED && !CompletedBytes &&
        !Device.Pipe[FnBulkOut].Transfer.Request && !Device.Blocked && Device.Connected && Device.Configured);
  CHECK(Aborts == AbortsBefore+1 && AbortedAddress == MTK_MUSB_FUNCTION_BULK_OUT &&
        AbortedToken == 1 && AbortedUnderLock && Device.SetupVisible && Device.SetupToken == 13);
  CHECK(Device.Pipe[FnBulkIn].Transfer.Waiting && Device.Pipe[FnInterruptIn].Transfer.Waiting);

  Queue.Index = FnBulkIn;
  FnCancel((WDFREQUEST)1);
  CHECK(Completed == Before+2 && CompletedStatus == STATUS_CANCELLED && !Device.Pipe[FnBulkIn].Transfer.Request);
  CHECK(Aborts == AbortsBefore+2 && AbortedAddress == MTK_MUSB_FUNCTION_BULK_IN &&
        AbortedToken == 1 && AbortedUnderLock && Device.SetupVisible && Device.Connected);
  CHECK(Device.Pipe[FnInterruptIn].Transfer.Waiting && Disconnected == Disconnects);
  Submit(FnBulkIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 64, FALSE);
  Inject(MtkMusbFunctionEventBulkIn | MtkMusbFunctionEventInterruptIn, 0, 0);
  CHECK(Completed == Before+3 && CompletedStatus == STATUS_SUCCESS && CompletedBytes == 8);
  CHECK(Device.Pipe[FnBulkIn].Transfer.Waiting && !Device.Pipe[FnInterruptIn].Transfer.Request);
  Inject(MtkMusbFunctionEventBulkIn, 0, 0);
  CHECK(Completed == Before+4 && CompletedStatus == STATUS_SUCCESS && CompletedBytes == 64);

  Queue.Index = FnBulkOut;
  ReadStatus = MtkMusbFunctionOk;
  Submit(FnBulkOut, IOCTL_INTERNAL_USBFN_TRANSFER_OUT, 512, FALSE);
  FnPump(&Device);
  CHECK(Completed == Before+5 && CompletedStatus == STATUS_SUCCESS && CompletedBytes == 17);

  /* A bus reset is serviced by the worker; an actual MMIO failure uses
   * the existing fail-closed disconnect. */
  AbortStatus = MtkMusbFunctionBusy;
  Submit(FnBulkOut, IOCTL_INTERNAL_USBFN_TRANSFER_OUT, 512, FALSE);
  FnCancel((WDFREQUEST)1);
  CHECK(Completed == Before+6 && Device.Connected && !Device.Blocked && Disconnected == Disconnects);
  AbortStatus = MtkMusbFunctionIoError;
  Submit(FnBulkOut, IOCTL_INTERNAL_USBFN_TRANSFER_OUT, 512, FALSE);
  FnCancel((WDFREQUEST)1);
  CHECK(Completed == Before+7 && CompletedStatus == STATUS_CANCELLED && !Device.Connected &&
        Device.Blocked && Disconnected == Disconnects+1);
  AbortStatus = MtkMusbFunctionOk;
  return 0;
}

static VOID StartHostConnectTest(CONFIRM_ACTION Action, NTSTATUS Status)
{
  RtlZeroMemory(&Device, sizeof(Device));
  Device.Ufx = (UFXDEVICE)1;
  Device.Work = (WDFWORKITEM)2;
  Device.Peer.Header.Context = &Device;
  Device.Peer.Ready = ProbeReady;
  Device.Peer.ConfirmAttach = ProbeConfirm;
  Device.Lease.Token = 7;
  Device.Online = Device.Attached = Device.Clean = TRUE;
  Device.Pipe[FnControl].Endpoint = (UFXENDPOINT)1;
  Device.IrqLive = 1;
  Ready = MtkUsbFnReady;
  Confirms = Connects = HostEvents = Detaches = Kicks = 0;
  ConfirmAction = Action;
  ConfirmStatus = Status;
  ConnectResult = MtkMusbFunctionOk;
  InvalidHostCall = FALSE;
}

static ULONG TestHostConnect(void)
{
  StartHostConnectTest(ConfirmDuplicate, STATUS_SUCCESS);
  Device.PublishingAttach = TRUE;
  FnQueueHostConnect(&Device);
  FnQueueHostConnect(&Device);
  CHECK(Device.HostConnectPending && Kicks == 1 && !Confirms && !Connects && !HostEvents);
  FnWork(Device.Work);
  CHECK(Device.HostConnectPending && !Confirms && !Connects && !HostEvents);
  Device.PublishingAttach = FALSE;
  FnKick(&Device);
  FnWork(Device.Work);
  CHECK(Device.Connected && !Device.HostConnectPending && !Device.HostConnectToken &&
        Confirms == 1 && Connects == 1 && HostEvents == 1 && HostStatus == STATUS_SUCCESS);
  FnWork(Device.Work);
  CHECK(HostEvents == 1 && !InvalidHostCall && !LockDepth);

  /* A later event for an already-connected bus needs no new pull-up. */
  FnQueueHostConnect(&Device);
  FnWork(Device.Work);
  CHECK(Confirms == 1 && Connects == 1 && HostEvents == 2 && HostStatus == STATUS_SUCCESS);

  StartHostConnectTest(ConfirmUnchanged, STATUS_ACCESS_DENIED);
  FnQueueHostConnect(&Device);
  FnWork(Device.Work);
  CHECK(!Device.Connected && !Device.HostConnectPending && Confirms == 1 && !Connects &&
        HostEvents == 1 && HostStatus == STATUS_ACCESS_DENIED && !InvalidHostCall);
  ConfirmStatus = STATUS_SUCCESS;
  FnQueueHostConnect(&Device);
  FnWork(Device.Work);
  CHECK(Device.Connected && Confirms == 2 && Connects == 1 && HostEvents == 2);

  StartHostConnectTest(ConfirmUnchanged, STATUS_PENDING);
  FnQueueHostConnect(&Device);
  FnWork(Device.Work);
  CHECK(Confirms == 1 && !Connects && HostEvents == 1 && HostStatus == STATUS_DEVICE_NOT_READY);

  StartHostConnectTest(ConfirmRevoke, STATUS_SUCCESS);
  FnQueueHostConnect(&Device);
  FnWork(Device.Work);
  CHECK(!Device.Connected && !Device.Attached && Device.Blocked && !Device.HostConnectPending &&
        Confirms == 1 && !Connects && HostEvents == 1 && Detaches == 1 &&
        HostStatus == STATUS_DEVICE_NOT_READY && !InvalidHostCall);
  FnWork(Device.Work);
  CHECK(HostEvents == 1 && Detaches == 1);

  StartHostConnectTest(ConfirmChangeToken, STATUS_SUCCESS);
  FnQueueHostConnect(&Device);
  FnWork(Device.Work);
  CHECK(Confirms == 1 && !Connects && HostEvents == 1 && HostStatus == STATUS_DEVICE_NOT_READY);

  StartHostConnectTest(ConfirmUnchanged, STATUS_SUCCESS);
  ConnectResult = MtkMusbFunctionIoError;
  FnQueueHostConnect(&Device);
  FnWork(Device.Work);
  CHECK(!Device.Connected && Device.Blocked && Confirms == 1 && Connects == 1 &&
        HostEvents == 1 && Detaches == 1 && HostStatus == STATUS_IO_DEVICE_ERROR);

  for (CONFIRM_ACTION Action = ConfirmCloseD0; Action <= ConfirmShutdown; ++Action) {
    StartHostConnectTest(Action, STATUS_SUCCESS);
    FnQueueHostConnect(&Device);
    FnWork(Device.Work);
    CHECK(!Device.Online && !Device.Connected && !Device.HostConnectPending && Confirms == 1 &&
          !Connects && HostEvents == 1 && HostStatus == STATUS_DEVICE_NOT_READY && !InvalidHostCall);
    FnWork(Device.Work);
    CHECK(HostEvents == 1 && !FnTakeHostConnectLocked(&Device));
    FnQueueHostConnect(&Device);
    CHECK(HostEvents == 2 && HostStatus == STATUS_DEVICE_NOT_READY && Confirms == 1 && Kicks == 1);
  }
  CHECK(!InvalidHostCall && !LockDepth);
  return 0;
}

ULONG TestMain(void)
{
  Ready = MtkUsbFnReady;
  Unmark = STATUS_SUCCESS;
  Device.Peer.Ready = ProbeReady;
  Device.Peer.Rearm = ProbeRearm;
  Device.Lease.Token = 7;
  Device.Online = Device.Attached = Device.Connected = Device.Clean = TRUE;
  Device.Pipe[FnControl].Endpoint = (UFXENDPOINT)1;
  Device.Pipe[FnControl].Packet = 64;
  Device.Pipe[FnBulkIn].Packet = Device.Pipe[FnBulkOut].Packet = 512;

  CHECK(FnPeerReadyLocked(&Device));
  for (ULONG Bit = 1; Bit <= MtkUsbFnSourceOff; Bit <<= 1) {
    Ready = MtkUsbFnReady & ~Bit;
    CHECK(!FnPeerReadyLocked(&Device));
  }
  Ready = MtkUsbFnReady;

  Submit(FnBulkIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 512, FALSE);
  Inject(MtkMusbFunctionEventReset, 0, 0);
  CHECK(Resets == 1 && Completed == 1 && CompletedStatus == STATUS_CANCELLED && !Device.Configured);

  Event.Setup[0] = 0x80; Event.Setup[6] = 192;
  Inject(MtkMusbFunctionEventSetup, 9, 0);
  CHECK(Setups == 1 && Device.SetupVisible && Device.SetupToken == 9);
  Submit(FnControl, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 128, TRUE);
  FnPump(&Device);
  CHECK(Writes == 1 && InLength == 64 && !LastIn && Completed == 1);
  Inject(MtkMusbFunctionEventControlIn, 0, 8);
  CHECK(Writes == 1 && Completed == 1);
  Inject(MtkMusbFunctionEventControlIn, 0, 9);
  CHECK(Writes == 2 && InLength == 64 && !LastIn && Completed == 1);
  Inject(MtkMusbFunctionEventControlIn, 0, 9);
  CHECK(Writes == 3 && InLength == 0 && LastIn && Completed == 1);
  Inject(MtkMusbFunctionEventControlIn, 0, 9);
  CHECK(Completed == 2 && CompletedBytes == 128 && Device.DataDone);
  Submit(FnControl, IOCTL_INTERNAL_USBFN_CONTROL_STATUS_HANDSHAKE_OUT, 0, FALSE);
  FnPump(&Device);
  CHECK(Completed == 2);
  Inject(MtkMusbFunctionEventControlStatus, 0, 9);
  CHECK(Completed == 3 && CompletedBytes == 0 && Device.StatusConsumed);

  Event.Setup[1] = USB_REQUEST_SET_ADDRESS; Event.Setup[2] = 45;
  Inject(MtkMusbFunctionEventSetup, 10, 0);
  Submit(FnControl, IOCTL_INTERNAL_USBFN_CONTROL_STATUS_HANDSHAKE_IN, 0, FALSE);
  FnPump(&Device);
  CHECK(LastAddress == 45 && !Device.AddressApplied && Completed == 3);
  Event.Setup[0] = 0x80; Event.Setup[6] = 1;
  Inject(MtkMusbFunctionEventControlStatus | MtkMusbFunctionEventSetup, 11, 10);
  CHECK(Completed == 4 && Device.AddressApplied && Device.AppliedAddress == 45 && Device.SetupToken == 11);

  Device.Configured = TRUE;
  Submit(FnBulkIn, IOCTL_INTERNAL_USBFN_TRANSFER_IN_APPEND_ZERO_PKT, 512, TRUE);
  FnPump(&Device);
  CHECK(Writes == 4 && InLength == 512 && Completed == 4);
  Inject(MtkMusbFunctionEventBulkIn, 0, 0);
  CHECK(Writes == 5 && InLength == 0 && Completed == 4);
  Inject(MtkMusbFunctionEventBulkIn, 0, 0);
  CHECK(Completed == 5 && CompletedBytes == 512);

  ReadStatus = MtkMusbFunctionHalted;
  Submit(FnBulkOut, IOCTL_INTERNAL_USBFN_TRANSFER_OUT, 512, FALSE);
  FnPump(&Device);
  CHECK(Completed == 5 && Device.Pipe[FnBulkOut].Transfer.Request);
  ReadStatus = MtkMusbFunctionOk;
  FnPump(&Device);
  CHECK(Completed == 6 && CompletedBytes == 17 && Buffer[16] == 0x51 && Buffer[17] == 0);

  Submit(FnControl, IOCTL_INTERNAL_USBFN_TRANSFER_IN, 1, FALSE);
  Queue.Device = &Device; Queue.Index = FnControl;
  Unmark = STATUS_CANCELLED;
  FN_COMPLETIONS Done = {0};
  FnRetireLocked(&Device, FnControl, STATUS_SUCCESS, &Done);
  CHECK(Done.Count == 0 && Completed == 6 && Device.Pipe[FnControl].Transfer.Retiring);
  FnCancel((WDFREQUEST)1);
  CHECK(Completed == 7 && CompletedStatus == STATUS_CANCELLED && !Undo &&
        !Device.Pipe[FnControl].Transfer.Request);

  Ready &= ~MtkUsbFnDataLinesReleased;
  Stop = 1;
  FnPump(&Device);
  CHECK(Device.Blocked && !Device.Connected && !Device.Attached && !Device.Clean && Disconnected == 1);
  ULONG Result = TestInterruptIn();
  if (Result) return Result;
  Result = TestBulkCancellation();
  return Result ? Result : TestHostConnect();
}
