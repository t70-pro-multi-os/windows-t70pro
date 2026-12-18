/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UsbFunction.h"
#define T70_TRACE_DRIVER "MtkUsbFunction"
#include "../Tools/T70DriverTrace.h"

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD FnAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE FnPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE FnRelease;
static EVT_WDF_DEVICE_D0_ENTRY FnD0Entry;
static EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED FnD0PostInterrupts;
static EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED FnD0PreInterrupts;
static EVT_WDF_DEVICE_D0_EXIT FnD0Exit;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL FnUfxIo;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL FnUfxInternalIo;
static EVT_UFX_DEVICE_HOST_CONNECT FnHostConnect;
static EVT_UFX_DEVICE_HOST_DISCONNECT FnHostDisconnect;
static EVT_UFX_DEVICE_ADDRESSED FnAddressed;
static EVT_UFX_DEVICE_USB_STATE_CHANGE FnUsbState;
static EVT_UFX_DEVICE_PORT_CHANGE FnPortChange;
static EVT_UFX_DEVICE_PORT_DETECT FnPortDetect;
static EVT_UFX_DEVICE_DEFAULT_ENDPOINT_ADD FnEp0Add;
static EVT_UFX_DEVICE_ENDPOINT_ADD FnEpAdd;
static VOID FnShutdown(FN_DEVICE *D);

static FN_DEVICE *FnFromUfx(UFXDEVICE Device)
{
  return FnUfxContext(Device)->Device;
}

BOOLEAN FnPacketValid(ULONG Index, USHORT MaxPacket)
{
  return Index == FnControl ? MaxPacket == MTK_MUSB_FUNCTION_EP0_PACKET :
         MaxPacket == 64 || MaxPacket == 512;
}

static const UCHAR FnEndpointAddress[FnPipeCount] = {
  0, MTK_MUSB_FUNCTION_BULK_IN, MTK_MUSB_FUNCTION_BULK_OUT, MTK_MUSB_FUNCTION_INTERRUPT_IN
};

static BOOLEAN FnDescriptorValid(ULONG Index, MTK_MUSB_FUNCTION_SPEED Speed,
                                 const USB_ENDPOINT_DESCRIPTOR *Descriptor)
{
  if (!Descriptor || Descriptor->bLength != sizeof(*Descriptor) ||
      Descriptor->bDescriptorType != USB_ENDPOINT_DESCRIPTOR_TYPE ||
      Descriptor->bEndpointAddress != FnEndpointAddress[Index]) return FALSE;
  UCHAR Type = Descriptor->bmAttributes & USB_ENDPOINT_TYPE_MASK;
  if (Index == FnInterruptIn)
    return Type == USB_ENDPOINT_TYPE_INTERRUPT &&
           FnInterruptDescriptorValid(Speed, Descriptor->wMaxPacketSize, Descriptor->bInterval);
  return Type == (Index == FnControl ? USB_ENDPOINT_TYPE_CONTROL : USB_ENDPOINT_TYPE_BULK) &&
         FnPacketValid(Index, Descriptor->wMaxPacketSize);
}

VOID FnEndpointCleanup(WDFOBJECT Object)
{
  FN_ENDPOINT_CONTEXT *E = FnEndpointContext(Object);
  FN_DEVICE *D = E->Device;
  FN_COMPLETIONS Done = {0};
  BOOLEAN Kick = FALSE;
  if (!D) return;

  WdfSpinLockAcquire(D->Lock);
  FN_PIPE *P = &D->Pipe[E->Index];
  if (P->Endpoint == (UFXENDPOINT)Object) {
    P->Endpoint = NULL;
    if (E->Index != FnInterruptIn && P->Transfer.Request && D->Online && D->Connected) {
      FnFailLocked(D);
      Kick = TRUE;
    }
    FnRetireLocked(D, E->Index, STATUS_DEVICE_REMOVED, &Done);
    if (E->Index == FnInterruptIn && !NT_SUCCESS(FnConfigureInterruptLocked(D, 0))) {
      FnFailLocked(D);
      Kick = TRUE;
    }
  }
  WdfSpinLockRelease(D->Lock);
  FnComplete(&Done);
  if (Kick) FnKick(D);
}

VOID FnQueueCommand(WDFQUEUE Queue, WDFREQUEST Request, size_t Out, size_t In, ULONG Code)
{
  FN_ENDPOINT_CONTEXT *Q = FnEndpointContext(Queue);
  FN_DEVICE *D = Q->Device;
  PVOID Buffer;
  SIZE_T Need, Info = 0;
  NTSTATUS Status;
  FN_COMPLETIONS Done = {0};
  BOOLEAN Kick = FALSE;
  UNREFERENCED_PARAMETER(In);

  if (Code == IOCTL_INTERNAL_USBFN_DESCRIPTOR_UPDATE) Need = sizeof(USB_ENDPOINT_DESCRIPTOR);
  else if (Code == IOCTL_INTERNAL_USBFN_GET_PIPE_STATE || Code == IOCTL_INTERNAL_USBFN_SET_PIPE_STATE)
    Need = sizeof(BOOLEAN);
  else {
    WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
    return;
  }
  Status = Out < Need ? STATUS_BUFFER_TOO_SMALL : WdfRequestRetrieveOutputBuffer(Request, Need, &Buffer, NULL);
  if (!NT_SUCCESS(Status)) {
    WdfRequestComplete(Request, Status);
    return;
  }

  WdfSpinLockAcquire(D->Lock);
  FN_PIPE *P = &D->Pipe[Q->Index];
  if (P->Endpoint != Q->Endpoint) {
    Status = STATUS_DEVICE_REMOVED;
  } else if (Code == IOCTL_INTERNAL_USBFN_DESCRIPTOR_UPDATE) {
    const USB_ENDPOINT_DESCRIPTOR *Descriptor = Buffer;
    if (!FnDescriptorValid(Q->Index, D->Speed, Descriptor)) Status = STATUS_NOT_SUPPORTED;
    else if (P->Transfer.Request) Status = STATUS_DEVICE_BUSY;
    else {
      if (Q->Index == FnInterruptIn && D->Configured)
        Status = FnConfigureInterruptLocked(D, Descriptor->wMaxPacketSize);
      if (NT_SUCCESS(Status)) {
        P->Packet = Descriptor->wMaxPacketSize;
        P->Interval = Descriptor->bInterval;
      } else if (Status == STATUS_IO_DEVICE_ERROR) {
        FnFailLocked(D);
        Kick = TRUE;
      }
    }
  } else if (!D->Online || !D->Connected || !FnPeerReadyLocked(D)) {
    Status = STATUS_DEVICE_NOT_READY;
  } else if (Q->Index != FnControl) {
    UCHAR Address = FnEndpointAddress[Q->Index];
    bool Halted;
    MTK_MUSB_FUNCTION_RESULT Result;
    if (Code == IOCTL_INTERNAL_USBFN_GET_PIPE_STATE) {
      Result = MtkMusbFunctionGetHalt(&D->Core, D->BusToken, Address, &Halted);
      if (Result == MtkMusbFunctionOk) {
        *(PBOOLEAN)Buffer = Halted;
        Info = sizeof(BOOLEAN);
      }
    } else {
      Halted = *(const BOOLEAN *)Buffer != FALSE;
      Result = MtkMusbFunctionSetHalt(&D->Core, D->BusToken, Address, Halted);
      Kick = Result == MtkMusbFunctionOk && !Halted;
    }
    Status = FnCoreStatus(Result);
    if (Result == MtkMusbFunctionIoError) {
      FnFailLocked(D);
      Kick = TRUE;
    }
  } else if (Code == IOCTL_INTERNAL_USBFN_GET_PIPE_STATE) {
    *(PBOOLEAN)Buffer = D->Stalled;
    Info = sizeof(BOOLEAN);
  } else if (*(const BOOLEAN *)Buffer) {
    MTK_MUSB_FUNCTION_RESULT Result = MtkMusbFunctionStallControl(&D->Core, D->SetupToken);
    Status = FnCoreStatus(Result);
    if (NT_SUCCESS(Status)) {
      FnRetireLocked(D, FnControl, STATUS_CANCELLED, &Done);
      FnClearControlLocked(D);
      D->Stalled = TRUE;
    } else if (Result == MtkMusbFunctionIoError) {
      FnFailLocked(D);
      Kick = TRUE;
    }
  } else if (D->Stalled) {
    /* The next SETUP clears an EP0 stall. */
    Status = STATUS_NOT_SUPPORTED;
  }
  WdfSpinLockRelease(D->Lock);
  FnComplete(&Done);
  WdfRequestCompleteWithInformation(Request, Status, Info);
  if (Kick) FnKick(D);
}

NTSTATUS FnMakeEndpoint(FN_DEVICE *D, PUFXENDPOINT_INIT Init, ULONG Index, USHORT MaxPacket, UCHAR Interval)
{
  WDF_OBJECT_ATTRIBUTES Attributes, TransferAttributes, CommandAttributes;
  WDF_IO_QUEUE_CONFIG Transfer, Command;
  UFX_ENDPOINT_CALLBACKS Callbacks;
  UFXENDPOINT Endpoint = NULL;
  FN_ENDPOINT_CONTEXT *E;
  NTSTATUS Status;
  BOOLEAN Kick = FALSE;

  WdfSpinLockAcquire(D->Lock);
  FN_PIPE *P = &D->Pipe[Index];
  if (P->Creating || P->Endpoint || P->Transfer.Request) {
    WdfSpinLockRelease(D->Lock);
    return STATUS_DEVICE_BUSY;
  }
  if (Index == FnInterruptIn && !FnInterruptDescriptorValid(D->Speed, MaxPacket, Interval)) {
    WdfSpinLockRelease(D->Lock);
    return STATUS_NOT_SUPPORTED;
  }
  P->Creating = TRUE;
  WdfSpinLockRelease(D->Lock);

  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, FN_ENDPOINT_CONTEXT);
  Attributes.EvtCleanupCallback = FnEndpointCleanup;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&TransferAttributes, FN_ENDPOINT_CONTEXT);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&CommandAttributes, FN_ENDPOINT_CONTEXT);
  WDF_IO_QUEUE_CONFIG_INIT(&Transfer, WdfIoQueueDispatchSequential);
  Transfer.PowerManaged = WdfFalse;
  Transfer.AllowZeroLengthRequests = TRUE;
  Transfer.EvtIoInternalDeviceControl = FnQueueTransfer;
  WDF_IO_QUEUE_CONFIG_INIT(&Command, WdfIoQueueDispatchSequential);
  Command.PowerManaged = WdfFalse;
  Command.EvtIoInternalDeviceControl = FnQueueCommand;
  UFX_ENDPOINT_CALLBACKS_INIT(&Callbacks);
  UfxEndpointInitSetEventCallbacks(Init, &Callbacks);
  Status = UfxEndpointCreate(D->Ufx, Init, &Attributes, &Transfer, &TransferAttributes,
                             &Command, &CommandAttributes, &Endpoint);
  if (NT_SUCCESS(Status)) {
    FN_ENDPOINT_CONTEXT Context = {D, Index, Endpoint};
    E = FnEndpointContext(Endpoint);
    *E = Context;
    *FnEndpointContext(UfxEndpointGetTransferQueue(Endpoint)) = Context;
    *FnEndpointContext(UfxEndpointGetCommandQueue(Endpoint)) = Context;
  }

  WdfSpinLockAcquire(D->Lock);
  P->Creating = FALSE;
  if (NT_SUCCESS(Status) && Index == FnInterruptIn) {
    if (!FnInterruptDescriptorValid(D->Speed, MaxPacket, Interval)) Status = STATUS_NOT_SUPPORTED;
    else if (D->Configured) Status = FnConfigureInterruptLocked(D, MaxPacket);
    if (Status == STATUS_IO_DEVICE_ERROR) {
      FnFailLocked(D);
      Kick = TRUE;
    }
  }
  if (NT_SUCCESS(Status)) {
    P->Packet = MaxPacket;
    P->Interval = Interval;
    P->Endpoint = Endpoint;
  }
  WdfSpinLockRelease(D->Lock);
  if (Kick) FnKick(D);
  return Status;
}

static VOID FnEp0Add(UFXDEVICE Device, USHORT Packet, PUFXENDPOINT_INIT Init)
{
  NTSTATUS Status = FnPacketValid(FnControl, Packet) ?
                    FnMakeEndpoint(FnFromUfx(Device), Init, FnControl, Packet, 0) : STATUS_NOT_SUPPORTED;
  UfxDeviceEventComplete(Device, Status);
}

static NTSTATUS FnEpAdd(UFXDEVICE Device, const PUSB_ENDPOINT_DESCRIPTOR Descriptor, PUFXENDPOINT_INIT Init)
{
  if (!Descriptor) return STATUS_INVALID_PARAMETER;
  ULONG Index = FnBulkIn;
  while (Index < FnPipeCount && Descriptor->bEndpointAddress != FnEndpointAddress[Index]) ++Index;
  if (Index == FnPipeCount || !FnDescriptorValid(Index, MtkMusbFunctionSpeedUnknown, Descriptor))
    return STATUS_NOT_SUPPORTED;
  return FnMakeEndpoint(FnFromUfx(Device), Init, Index, Descriptor->wMaxPacketSize, Descriptor->bInterval);
}

static VOID FnHostConnect(UFXDEVICE Device)
{
  FnQueueHostConnect(FnFromUfx(Device));
}

static VOID FnHostDisconnect(UFXDEVICE Device)
{
  FN_DEVICE *D = FnFromUfx(Device);
  FN_COMPLETIONS Done = {0};
  WdfSpinLockAcquire(D->Lock);
  NTSTATUS Status = FnPullDownLocked(D);
  if (!NT_SUCCESS(Status)) FnFailLocked(D);
  FnRetireAllLocked(D, STATUS_DEVICE_NOT_CONNECTED, &Done);
  WdfSpinLockRelease(D->Lock);
  FnComplete(&Done);
  UfxDeviceEventComplete(Device, Status);
  FnKick(D);
}

static VOID FnAddressed(UFXDEVICE Device, USHORT Address)
{
  FN_DEVICE *D = FnFromUfx(Device);
  NTSTATUS Status = STATUS_INVALID_DEVICE_STATE;
  WdfSpinLockAcquire(D->Lock);
  if (D->Online && D->Connected && FnPeerReadyLocked(D) && Address <= 127) {
    /* UFX can notify before queuing status IN. Accept only the matching
     * SET_ADDRESS. The core writes FADDR on the actual status receipt. */
    if ((D->AddressApplied && Address == D->AppliedAddress) ||
        (D->SetupVisible && D->Setup[0] == 0 && D->Setup[1] == USB_REQUEST_SET_ADDRESS &&
         D->Setup[2] == Address && !D->Setup[3] && !D->Setup[4] && !D->Setup[5] && !D->ControlLength))
      Status = STATUS_SUCCESS;
  }
  WdfSpinLockRelease(D->Lock);
  UfxDeviceEventComplete(Device, Status);
}

static VOID FnUsbState(UFXDEVICE Device, USBFN_DEVICE_STATE State)
{
  FN_DEVICE *D = FnFromUfx(Device);
  NTSTATUS Status = STATUS_SUCCESS;
  FN_COMPLETIONS Done = {0};

  WdfSpinLockAcquire(D->Lock);
  if (State != UsbfnDeviceStateSuspended) {
    BOOLEAN Configure = State == UsbfnDeviceStateConfigured;
    if (Configure != D->Configured) Status = FnConfigureDataLocked(D, Configure, &Done);
  }
  WdfSpinLockRelease(D->Lock);
  FnComplete(&Done);
  UfxDeviceEventComplete(Device, Status);
  FnKick(D);
}

static VOID FnPortDetect(UFXDEVICE Device)
{
  /* Type-C/BC/PD policy belongs to the port owner. UFX can infer a data
   * downstream port from traffic. The request does not alter the lease. */
  UfxDevicePortDetectCompleteEx(Device, UsbfnUnknownPort, UsbfnActionNoCad);
}

static VOID FnPortChange(UFXDEVICE Device, USBFN_PORT_TYPE Port)
{
  UNREFERENCED_PARAMETER(Port);
  UfxDeviceEventComplete(Device, STATUS_SUCCESS);
}

static VOID FnUfxIo(WDFQUEUE Queue, WDFREQUEST Request, size_t Out, size_t In, ULONG Code)
{
  FN_DEVICE *D = FnDeviceContext(WdfIoQueueGetDevice(Queue));
  if (!UfxDeviceIoControl(D->Ufx, Request, Out, In, Code))
    WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
}

static VOID FnUfxInternalIo(WDFQUEUE Queue, WDFREQUEST Request, size_t Out, size_t In, ULONG Code)
{
  FN_DEVICE *D = FnDeviceContext(WdfIoQueueGetDevice(Queue));
  if (!UfxDeviceIoInternalControl(D->Ufx, Request, Out, In, Code))
    WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
}

static NTSTATUS FnPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
  FN_DEVICE *D = FnDeviceContext(Device);
  NTSTATUS Status;
  RtlZeroMemory(&D->Peer, sizeof(D->Peer));
  Status = WdfFdoQueryForInterface(Device, &GUID_MTK_USB_FUNCTION_PEER_V1, &D->Peer.Header,
                                  sizeof(D->Peer), MTK_USB_FUNCTION_PEER_VERSION, NULL);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  if (D->Peer.Header.Size < sizeof(D->Peer) || D->Peer.Header.Version != MTK_USB_FUNCTION_PEER_VERSION ||
      !D->Peer.Header.InterfaceReference || !D->Peer.Header.InterfaceDereference ||
      !D->Peer.Acquire || !D->Peer.Ready || !D->Peer.Release || !D->Peer.ReadL1 || !D->Peer.WriteL1 ||
      !D->Peer.ConfirmAttach) {
    if (D->Peer.Header.InterfaceDereference) D->Peer.Header.InterfaceDereference(D->Peer.Header.Context);
    RtlZeroMemory(&D->Peer, sizeof(D->Peer));
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_NOINTERFACE);
  }
  Status = FnPrepareInterrupt(D, Raw, Translated);
  if (!NT_SUCCESS(Status)) {
    D->Peer.Header.InterfaceDereference(D->Peer.Header.Context);
    RtlZeroMemory(&D->Peer, sizeof(D->Peer));
  }
  return (NTSTATUS)T70_TRACE_RESULT(Status);
}

static NTSTATUS FnD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
  FN_DEVICE *D = FnDeviceContext(Device);
  MTK_USB_FN_LEASE Lease = {0};
  NTSTATUS Status;
  UNREFERENCED_PARAMETER(Previous);

  if (D->FinalExit) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_REMOVED);
  Status = D->Peer.Acquire(D->Peer.Header.Context, FnKick, D, &Lease);
  if (!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  if (!Lease.Token ||
      (D->Peer.Ready(D->Peer.Header.Context, Lease.Token) & MtkUsbFnReady) != MtkUsbFnReady ||
      MtkMusbFunctionInitialize(&D->Core, &Lease.Io) != MtkMusbFunctionOk) {
    D->Peer.Release(D->Peer.Header.Context, Lease.Token, TRUE);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  }

  WdfSpinLockAcquire(D->Lock);
  D->Lease = Lease;
  D->Online = TRUE;
  D->PublishingAttach = TRUE;
  D->Clean = TRUE;
  D->Blocked = FALSE;
  WdfSpinLockRelease(D->Lock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS FnD0PostInterrupts(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
  FN_DEVICE *D = FnDeviceContext(Device);
  UNREFERENCED_PARAMETER(Previous);
  if (!D->HardwareReady && FnInterruptUsable(D)) {
    D->HardwareReady = TRUE;
    UfxDeviceNotifyHardwareReady(D->Ufx);
  }
  WdfSpinLockAcquire(D->Lock);
  BOOLEAN Attached = D->Online && FnPeerReadyLocked(D) && FnInterruptUsable(D);
  D->Attached = Attached;
  WdfSpinLockRelease(D->Lock);
  if (Attached) UfxDeviceNotifyAttach(D->Ufx);
  WdfSpinLockAcquire(D->Lock);
  D->PublishingAttach = FALSE;
  WdfSpinLockRelease(D->Lock);
  if (!Attached) {
    FnShutdown(D);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_NOT_READY);
  }
  FnKick(D);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS FnD0PreInterrupts(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
  FN_DEVICE *D = FnDeviceContext(Device);
  UNREFERENCED_PARAMETER(Target);
  WdfSpinLockAcquire(D->Lock);
  D->Online = FALSE;
  FnMaskInterruptLocked(D, TRUE);
  WdfSpinLockRelease(D->Lock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static VOID FnShutdown(FN_DEVICE *D)
{
  FN_COMPLETIONS Done = {0};
  ULONGLONG Token;
  BOOLEAN Clean, Detach, Disable, CompleteConnect;
  WdfSpinLockAcquire(D->Lock);
  D->Online = FALSE;
  D->PublishingAttach = FALSE;
  CompleteConnect = FnTakeHostConnectLocked(D);
  FnMaskInterruptLocked(D, TRUE);
  Disable = InterlockedCompareExchange(&D->IrqEnabled, 0, 0) != 0;
  WdfSpinLockRelease(D->Lock);

  /* Normal D0Exit follows EvtInterruptDisable. Post-interrupt D0 entry
   * failure can reach shutdown while the framework interrupt is enabled. */
  if (Disable) (VOID)WdfInterruptDisable(D->Irq);
  (VOID)WdfDpcCancel(D->IrqDpc, TRUE);

  if (CompleteConnect) UfxDeviceEventComplete(D->Ufx, STATUS_DEVICE_NOT_READY);
  /* ConfirmAttach can still be returning on the worker. Keep the provider
   * and its token valid until the call (and any worker completion) drains. */
  WdfWorkItemFlush(D->Work);

  WdfSpinLockAcquire(D->Lock);
  Token = D->Lease.Token;
  (VOID)FnPullDownLocked(D);
  Clean = D->Clean && !InterlockedCompareExchange(&D->IrqFault, 0, 0);
  RtlZeroMemory(&D->Lease, sizeof(D->Lease));
  Detach = D->Attached || D->ReportDetach;
  D->Attached = FALSE;
  D->ReportDetach = FALSE;
  FnRetireAllLocked(D, STATUS_DEVICE_NOT_CONNECTED, &Done);
  WdfSpinLockRelease(D->Lock);

  FnComplete(&Done);
  if (Token) D->Peer.Release(D->Peer.Header.Context, Token, Clean);
  WdfWorkItemFlush(D->Work);
  if (Detach) UfxDeviceNotifyDetach(D->Ufx);
}

static NTSTATUS FnD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
  FN_DEVICE *D = FnDeviceContext(Device);
  FnShutdown(D);
  if (Target == WdfPowerDeviceD3Final && D->HardwareReady && !D->FinalExit) {
    D->FinalExit = TRUE;
    UfxDeviceNotifyFinalExit(D->Ufx);
  }
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS FnRelease(WDFDEVICE Device, WDFCMRESLIST Translated)
{
  FN_DEVICE *D = FnDeviceContext(Device);
  UNREFERENCED_PARAMETER(Translated);
  FnShutdown(D);
  if (D->Irq) {
    WdfObjectDelete(D->Irq);
    D->Irq = NULL;
  }
  if (D->Peer.Header.InterfaceDereference) D->Peer.Header.InterfaceDereference(D->Peer.Header.Context);
  RtlZeroMemory(&D->Peer, sizeof(D->Peer));
  return STATUS_SUCCESS;
}

static NTSTATUS FnAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
  WDFDEVICE Device;
  FN_DEVICE *D;
  WDF_OBJECT_ATTRIBUTES Attributes, Child;
  WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
  WDF_IO_QUEUE_CONFIG Queue;
  WDF_WORKITEM_CONFIG Work;
  WDF_DPC_CONFIG Dpc;
  UFX_DEVICE_CALLBACKS Callbacks;
  UFX_DEVICE_CAPABILITIES Caps;
  NTSTATUS Status;

  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
  Pnp.EvtDevicePrepareHardware = FnPrepare;
  Pnp.EvtDeviceReleaseHardware = FnRelease;
  Pnp.EvtDeviceD0Entry = FnD0Entry;
  Pnp.EvtDeviceD0EntryPostInterruptsEnabled = FnD0PostInterrupts;
  Pnp.EvtDeviceD0ExitPreInterruptsDisabled = FnD0PreInterrupts;
  Pnp.EvtDeviceD0Exit = FnD0Exit;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, FN_DEVICE);
  Status = UfxFdoInit(Driver, Init, &Attributes);
  if (!NT_SUCCESS(Status)) return Status;
  Status = WdfDeviceCreate(&Init, &Attributes, &Device);
  if (!NT_SUCCESS(Status)) return Status;
  D = FnDeviceContext(Device);
  D->Device = Device;

  WDF_OBJECT_ATTRIBUTES_INIT(&Child);
  Child.ParentObject = Device;
  Status = WdfSpinLockCreate(&Child, &D->Lock);
  if (!NT_SUCCESS(Status)) return Status;
  WDF_WORKITEM_CONFIG_INIT(&Work, FnWork);
  Work.AutomaticSerialization = FALSE;
  Status = WdfWorkItemCreate(&Work, &Child, &D->Work);
  if (!NT_SUCCESS(Status)) return Status;
  WDF_DPC_CONFIG_INIT(&Dpc, FnInterruptDpc);
  Dpc.AutomaticSerialization = FALSE;
  Status = WdfDpcCreate(&Dpc, &Child, &D->IrqDpc);
  if (!NT_SUCCESS(Status)) return Status;

  UFX_DEVICE_CALLBACKS_INIT(&Callbacks);
  Callbacks.EvtDeviceHostConnect = FnHostConnect;
  Callbacks.EvtDeviceHostDisconnect = FnHostDisconnect;
  Callbacks.EvtDeviceAddressed = FnAddressed;
  Callbacks.EvtDeviceDefaultEndpointAdd = FnEp0Add;
  Callbacks.EvtDeviceEndpointAdd = FnEpAdd;
  Callbacks.EvtDeviceUsbStateChange = FnUsbState;
  Callbacks.EvtDevicePortDetect = FnPortDetect;
  Callbacks.EvtDevicePortChange = FnPortChange;
  UFX_DEVICE_CAPABILITIES_INIT(&Caps);
  Caps.MaxSpeed = UsbHighSpeed;
  Caps.InEndpointBitmap = 0x0007;
  Caps.OutEndpointBitmap = 0x0003;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, FN_UFX_CONTEXT);
  Status = UfxDeviceCreate(Device, &Callbacks, &Caps, &Attributes, &D->Ufx);
  if (!NT_SUCCESS(Status)) return Status;
  FnUfxContext(D->Ufx)->Device = D;

  WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchParallel);
  Queue.EvtIoDeviceControl = FnUfxIo;
  Queue.EvtIoInternalDeviceControl = FnUfxInternalIo;
  return WdfIoQueueCreate(Device, &Queue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG Config;
  WDF_DRIVER_CONFIG_INIT(&Config, FnAdd);
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

#undef T70_TRACE_DRIVER
