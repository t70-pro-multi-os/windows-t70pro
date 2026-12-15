/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UsbFunction.h"

C_ASSERT(sizeof(USB_DEFAULT_PIPE_SETUP_PACKET) == 8);

static EVT_WDF_REQUEST_CANCEL FnCancel;

NTSTATUS FnCoreStatus(MTK_MUSB_FUNCTION_RESULT Result)
{
  switch (Result) {
  case MtkMusbFunctionOk: return STATUS_SUCCESS;
  case MtkMusbFunctionInvalid: return STATUS_INVALID_PARAMETER;
  case MtkMusbFunctionNotReady: return STATUS_DEVICE_NOT_READY;
  case MtkMusbFunctionBusy:
  case MtkMusbFunctionHalted: return STATUS_DEVICE_BUSY;
  case MtkMusbFunctionStale: return STATUS_CANCELLED;
  case MtkMusbFunctionBufferTooSmall: return STATUS_BUFFER_TOO_SMALL;
  case MtkMusbFunctionUnsupported: return STATUS_NOT_SUPPORTED;
  case MtkMusbFunctionProtocolError: return STATUS_DEVICE_PROTOCOL_ERROR;
  default: return STATUS_IO_DEVICE_ERROR;
  }
}

BOOLEAN FnPeerReadyLocked(const FN_DEVICE *D)
{
  return D->Lease.Token &&
         (D->Peer.Ready(D->Peer.Header.Context, D->Lease.Token) & MtkUsbFnReady) == MtkUsbFnReady;
}

BOOLEAN FnInterruptDescriptorValid(MTK_MUSB_FUNCTION_SPEED Speed, USHORT Packet, UCHAR Interval)
{
  /* The host schedules interrupt IN. For HS, bInterval is a USB 2.0
   * microframe exponent; FS uses a nonzero frame interval. */
  return Packet && Packet <= MTK_MUSB_FUNCTION_INTERRUPT_MAX_PACKET && Interval &&
         (Speed != MtkMusbFunctionHighSpeed || Interval <= 16);
}

NTSTATUS FnConfigureInterruptLocked(FN_DEVICE *D, USHORT Packet)
{
  MTK_MUSB_FUNCTION_RESULT R;
  if (D->InterruptPacket == Packet) return STATUS_SUCCESS;
  if (!D->Online || !D->Connected || !D->BusToken || !FnPeerReadyLocked(D))
    return STATUS_DEVICE_NOT_READY;

  if (D->InterruptPacket && Packet) {
    R = MtkMusbFunctionConfigureInterruptIn(&D->Core, D->BusToken, 0);
    if (R != MtkMusbFunctionOk) return FnCoreStatus(R);
    D->InterruptPacket = 0;
  }

  R = MtkMusbFunctionConfigureInterruptIn(&D->Core, D->BusToken, Packet);
  if (R == MtkMusbFunctionOk) D->InterruptPacket = Packet;
  return FnCoreStatus(R);
}

VOID FnClearControlLocked(FN_DEVICE *D)
{
  D->SetupVisible = FALSE;
  D->SetupToken = 0;
  D->ControlLength = 0;
  D->ControlIn = FALSE;
  D->OutArmed = FALSE;
  D->DataDone = FALSE;
  D->StatusReady = FALSE;
  D->StatusConsumed = FALSE;
  D->Stalled = FALSE;
}

NTSTATUS FnPullDownLocked(FN_DEVICE *D)
{
  NTSTATUS Status = STATUS_SUCCESS;
  D->HostConnectToken = 0; /* Invalidate a connect confirmation in flight. */
  FnMaskInterruptLocked(D, FALSE);
  if (D->Lease.Token)
    Status = FnCoreStatus(MtkMusbFunctionDisconnect(&D->Core));
  if (D->IrqFault && NT_SUCCESS(Status)) Status = STATUS_IO_DEVICE_ERROR;
  if (!NT_SUCCESS(Status)) D->Clean = FALSE;
  D->Connected = FALSE;
  D->Configured = FALSE;
  D->InterruptPacket = 0;
  D->BusToken = 0;
  D->Speed = MtkMusbFunctionSpeedUnknown;
  D->AddressApplied = FALSE;
  FnClearControlLocked(D);
  return Status;
}

VOID FnFailLocked(FN_DEVICE *D)
{
  (VOID)FnPullDownLocked(D);
  D->Blocked = TRUE;
  if (D->Attached) D->ReportDetach = TRUE;
  D->Attached = FALSE;
}

VOID FnComplete(const FN_COMPLETIONS *Done)
{
  for (ULONG I = 0; I < Done->Count; ++I)
    WdfRequestCompleteWithInformation(Done->Requests[I], Done->Status[I], Done->Bytes[I]);
}

VOID FnRetireLocked(FN_DEVICE *D, ULONG Index, NTSTATUS Status, FN_COMPLETIONS *Done)
{
  FN_TRANSFER *X = &D->Pipe[Index].Transfer;
  if (!X->Request || X->Retiring) return;
  if (WdfRequestUnmarkCancelable(X->Request) == STATUS_CANCELLED) {
    X->Retiring = TRUE;
    return;
  }
  ULONG I = Done->Count++;
  NT_ASSERT(I < FnPipeCount);
  Done->Requests[I] = X->Request;
  Done->Status[I] = Status;
  Done->Bytes[I] = NT_SUCCESS(Status) ? X->Done : 0;
  RtlZeroMemory(X, sizeof(*X));
}

VOID FnRetireAllLocked(FN_DEVICE *D, NTSTATUS Status, FN_COMPLETIONS *Done)
{
  for (ULONG I = 0; I < FnPipeCount; ++I) FnRetireLocked(D, I, Status, Done);
}

NTSTATUS FnConfigureDataLocked(FN_DEVICE *D, BOOLEAN Enable, FN_COMPLETIONS *Done)
{
  const FN_PIPE *Interrupt = &D->Pipe[FnInterruptIn];
  USHORT Packet = Enable && Interrupt->Endpoint ? Interrupt->Packet : 0;
  USHORT Previous = D->InterruptPacket;
  NTSTATUS Status;

  if (!D->Online || !D->Connected || !D->BusToken || !FnPeerReadyLocked(D))
    return STATUS_DEVICE_NOT_READY;
  if (Enable && Interrupt->Endpoint && !FnInterruptDescriptorValid(D->Speed, Packet, Interrupt->Interval))
    return STATUS_NOT_SUPPORTED;

  if (!Enable) {
    FnRetireLocked(D, FnInterruptIn, STATUS_CANCELLED, Done);
    Status = FnConfigureInterruptLocked(D, 0);
    if (!NT_SUCCESS(Status)) {
      FnFailLocked(D);
      return Status;
    }
  }

  MTK_MUSB_FUNCTION_RESULT R = MtkMusbFunctionConfigureBulk(&D->Core, D->BusToken, Enable != FALSE);
  if (R != MtkMusbFunctionOk) {
    if (R == MtkMusbFunctionIoError || (!Enable && Previous)) FnFailLocked(D);
    return FnCoreStatus(R);
  }
  if (Packet) {
    Status = FnConfigureInterruptLocked(D, Packet);
    if (!NT_SUCCESS(Status)) {
      FnFailLocked(D);
      return Status;
    }
  }
  D->Configured = Enable;
  if (!Enable) {
    FnRetireLocked(D, FnBulkIn, STATUS_CANCELLED, Done);
    FnRetireLocked(D, FnBulkOut, STATUS_CANCELLED, Done);
  }
  return STATUS_SUCCESS;
}

VOID NTAPI FnKick(PVOID Context)
{
  FN_DEVICE *D = Context;
  InterlockedExchange(&D->Kicked, 1);
  WdfWorkItemEnqueue(D->Work);
}

static VOID FnCancel(WDFREQUEST Request)
{
  FN_ENDPOINT_CONTEXT *Q = FnEndpointContext(WdfRequestGetIoQueue(Request));
  FN_DEVICE *D = Q->Device;
  BOOLEAN Kick = FALSE;
  WdfSpinLockAcquire(D->Lock);
  FN_TRANSFER *X = &D->Pipe[Q->Index].Transfer;
  NT_ASSERT(X->Request == Request);
  if (X->Request == Request) {
    if (!X->Retiring && D->Online && D->Connected) {
      if (Q->Index == FnControl) {
        if (D->SetupVisible && MtkMusbFunctionStallControl(&D->Core, X->Token) == MtkMusbFunctionOk) {
          FnClearControlLocked(D);
          D->Stalled = TRUE;
        } else {
          FnFailLocked(D);
          Kick = TRUE;
        }
      } else if (Q->Index == FnBulkOut || X->Waiting) {
        /* OUT can have a buffered packet before the worker has moved data.
         * An IN request only owns its FIFO after it has armed a packet. */
        const UCHAR Addresses[FnPipeCount] = {
          0, MTK_MUSB_FUNCTION_BULK_IN, MTK_MUSB_FUNCTION_BULK_OUT, MTK_MUSB_FUNCTION_INTERRUPT_IN
        };
        MTK_MUSB_FUNCTION_RESULT R = MtkMusbFunctionAbortEndpoint(&D->Core, X->Token, Addresses[Q->Index]);
        if (R == MtkMusbFunctionIoError || R == MtkMusbFunctionProtocolError) FnFailLocked(D);
        Kick = TRUE;
      }
    }
    RtlZeroMemory(X, sizeof(*X));
  }
  WdfSpinLockRelease(D->Lock);
  if (Kick) FnKick(D);
  WdfRequestComplete(Request, STATUS_CANCELLED);
}

static BOOLEAN FnDirectionIn(ULONG Code)
{
  return Code == IOCTL_INTERNAL_USBFN_TRANSFER_IN ||
         Code == IOCTL_INTERNAL_USBFN_TRANSFER_IN_APPEND_ZERO_PKT;
}

static BOOLEAN FnStatusIn(ULONG Code)
{
  return Code == IOCTL_INTERNAL_USBFN_CONTROL_STATUS_HANDSHAKE_IN;
}

static BOOLEAN FnStatusOut(ULONG Code)
{
  return Code == IOCTL_INTERNAL_USBFN_CONTROL_STATUS_HANDSHAKE_OUT;
}

static NTSTATUS FnMapTransfer(WDFREQUEST Request, SIZE_T Bytes, PUCHAR *Data)
{
  PMDL Mdl;
  NTSTATUS Status;
  *Data = NULL;
  if (!Bytes) return STATUS_SUCCESS;
  Status = WdfRequestRetrieveOutputWdmMdl(Request, &Mdl);
  if (!NT_SUCCESS(Status)) return Status;
  if (!Mdl || Mdl->Next || Bytes > MmGetMdlByteCount(Mdl)) return STATUS_INVALID_BUFFER_SIZE;
  *Data = MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority | MdlMappingNoExecute);
  return *Data ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS FnCheckRequest(FN_DEVICE *D, ULONG Index, ULONG Code, SIZE_T Bytes)
{
  if (!D->Online || !D->Connected || !FnPeerReadyLocked(D)) return STATUS_DEVICE_NOT_READY;
  if (Index != FnControl) {
    if (!D->Configured) return STATUS_DEVICE_NOT_READY;
    if (Index == FnInterruptIn) {
      USHORT Packet = D->Pipe[Index].Packet;
      if (!Packet || D->InterruptPacket != Packet) return STATUS_DEVICE_NOT_READY;
      if (!FnDirectionIn(Code)) return STATUS_INVALID_DEVICE_REQUEST;
      if (Bytes > Packet) return STATUS_INVALID_BUFFER_SIZE;
      if (Code == IOCTL_INTERNAL_USBFN_TRANSFER_IN_APPEND_ZERO_PKT && Bytes == Packet)
        return STATUS_NOT_SUPPORTED;
      return STATUS_SUCCESS;
    }
    if (D->Pipe[Index].Packet != (D->Speed == MtkMusbFunctionHighSpeed ? 512u : 64u))
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Index == FnBulkIn ? !FnDirectionIn(Code) : Code != IOCTL_INTERNAL_USBFN_TRANSFER_OUT)
      return STATUS_INVALID_DEVICE_REQUEST;
    return STATUS_SUCCESS;
  }
  if (!D->SetupVisible || D->Stalled || D->StatusConsumed) return STATUS_INVALID_DEVICE_STATE;
  if (FnStatusIn(Code) || FnStatusOut(Code)) {
    if (Bytes || !D->DataDone || FnStatusOut(Code) != D->ControlIn)
      return STATUS_INVALID_DEVICE_REQUEST;
  } else if (D->DataDone || FnDirectionIn(Code) != D->ControlIn ||
             (D->ControlIn ? Bytes > D->ControlLength : Bytes < D->ControlLength)) {
    return STATUS_INVALID_BUFFER_SIZE;
  }
  return STATUS_SUCCESS;
}

VOID FnQueueTransfer(WDFQUEUE Queue, WDFREQUEST Request, size_t Bytes, size_t Input, ULONG Code)
{
  FN_ENDPOINT_CONTEXT *Q = FnEndpointContext(Queue);
  FN_DEVICE *D = Q->Device;
  PUCHAR Data;
  NTSTATUS Status;
  UNREFERENCED_PARAMETER(Input);

  if (!FnDirectionIn(Code) && !FnStatusIn(Code) && !FnStatusOut(Code) &&
      Code != IOCTL_INTERNAL_USBFN_TRANSFER_OUT) {
    WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
    return;
  }
  Status = FnMapTransfer(Request, (FnStatusIn(Code) || FnStatusOut(Code)) ? 0 : Bytes, &Data);
  if (!NT_SUCCESS(Status)) {
    WdfRequestComplete(Request, Status);
    return;
  }

  WdfSpinLockAcquire(D->Lock);
  FN_PIPE *P = &D->Pipe[Q->Index];
  FN_TRANSFER *X = &P->Transfer;
  Status = Q->Endpoint == P->Endpoint ? FnCheckRequest(D, Q->Index, Code, Bytes) : STATUS_DEVICE_REMOVED;
  if (NT_SUCCESS(Status) && X->Request) Status = STATUS_DEVICE_BUSY;
  if (NT_SUCCESS(Status)) {
    X->Request = Request;
    X->Data = Data;
    X->Code = Code;
    X->Length = Q->Index == FnControl && Code == IOCTL_INTERNAL_USBFN_TRANSFER_OUT ? D->ControlLength : Bytes;
    X->Token = Q->Index == FnControl ? D->SetupToken : D->BusToken;
    if (FnDirectionIn(Code)) {
      X->Zlp = !Bytes ||
        (Q->Index == FnControl ? Bytes < D->ControlLength && !(Bytes % MTK_MUSB_FUNCTION_EP0_PACKET)
         : Code == IOCTL_INTERNAL_USBFN_TRANSFER_IN_APPEND_ZERO_PKT && !(Bytes % P->Packet));
    }
    Status = WdfRequestMarkCancelableEx(Request, FnCancel);
    if (!NT_SUCCESS(Status)) RtlZeroMemory(X, sizeof(*X));
  }
  WdfSpinLockRelease(D->Lock);
  if (NT_SUCCESS(Status)) FnKick(D);
  else WdfRequestComplete(Request, Status);
}

static UCHAR FnSetupAddress(const FN_DEVICE *D)
{
  return D->Setup[0] == 0 && D->Setup[1] == USB_REQUEST_SET_ADDRESS &&
         D->Setup[2] < 128 && !D->Setup[3] && !D->Setup[4] && !D->Setup[5] && !D->ControlLength
         ? D->Setup[2] : MTK_MUSB_FUNCTION_NO_ADDRESS;
}

static VOID FnAckInLocked(FN_DEVICE *D, ULONG Index, ULONGLONG Token, FN_COMPLETIONS *Done)
{
  FN_TRANSFER *X = &D->Pipe[Index].Transfer;
  if (!X->Request || X->Retiring || !FnDirectionIn(X->Code) || !X->Waiting || X->Token != Token) return;
  X->Done += X->InFlight;
  X->Waiting = FALSE;
  if (!X->FinalPacket) return;
  if (Index == FnControl) D->DataDone = TRUE;
  FnRetireLocked(D, Index, STATUS_SUCCESS, Done);
}

static VOID FnAckStatusLocked(FN_DEVICE *D, FN_COMPLETIONS *Done)
{
  FN_TRANSFER *X = &D->Pipe[FnControl].Transfer;
  if (!D->StatusReady || !X->Request || X->Retiring || X->Token != D->SetupToken) return;
  if (!FnStatusOut(X->Code) && !(FnStatusIn(X->Code) && X->Waiting)) return;
  D->StatusConsumed = TRUE;
  FnRetireLocked(D, FnControl, STATUS_SUCCESS, Done);
}

static VOID FnDrivePipeLocked(FN_DEVICE *D, ULONG Index, FN_COMPLETIONS *Done)
{
  FN_PIPE *P = &D->Pipe[Index];
  FN_TRANSFER *X = &P->Transfer;
  MTK_MUSB_FUNCTION_RESULT R;
  USHORT Count;

  if (!X->Request || X->Waiting || X->Retiring || D->Blocked) return;
  if (FnStatusOut(X->Code)) {
    FnAckStatusLocked(D, Done);
    return;
  }
  if (FnStatusIn(X->Code)) {
    R = MtkMusbFunctionArmStatusIn(&D->Core, X->Token, FnSetupAddress(D));
    if (R == MtkMusbFunctionOk) X->Waiting = TRUE;
  } else {
    SIZE_T Left = X->Length - X->Done;
    USHORT Chunk = (USHORT)(Left < P->Packet ? Left : P->Packet);
    PUCHAR Data = Chunk ? X->Data + X->Done : NULL;
    if (FnDirectionIn(X->Code)) {
      BOOLEAN Last = Left <= P->Packet && (!X->Zlp || !Chunk);
      R = Index == FnControl
          ? MtkMusbFunctionWriteControlIn(&D->Core, X->Token, Data, Chunk, Last != FALSE)
          : Index == FnInterruptIn ? MtkMusbFunctionWriteInterruptIn(&D->Core, X->Token, Data, Chunk)
                                   : MtkMusbFunctionWriteBulkIn(&D->Core, X->Token, Data, Chunk);
      if (R == MtkMusbFunctionOk) {
        X->InFlight = Chunk;
        X->Waiting = TRUE;
        X->FinalPacket = Last;
        if (!Chunk) X->Zlp = FALSE;
      }
    } else {
      if (Index == FnControl && !D->OutArmed) {
        R = MtkMusbFunctionAcceptControlOut(&D->Core, X->Token);
        if (R != MtkMusbFunctionOk) goto Result;
        D->OutArmed = TRUE;
      }
      R = Index == FnControl
          ? MtkMusbFunctionReadControlOut(&D->Core, X->Token, Data, Chunk, &Count)
          : MtkMusbFunctionReadBulkOut(&D->Core, X->Token, Data, Chunk, &Count);
      if (R == MtkMusbFunctionOk) {
        if (Count > Chunk) {
          FnFailLocked(D);
          return;
        }
        X->Done += Count;
        if (Count < P->Packet || X->Done == X->Length) {
          if (Index == FnControl) D->DataDone = TRUE;
          FnRetireLocked(D, Index, STATUS_SUCCESS, Done);
        }
      }
    }
  }

Result:
  if (R == MtkMusbFunctionOk || R == MtkMusbFunctionBusy ||
      R == MtkMusbFunctionNotReady || R == MtkMusbFunctionHalted) return;
  FnRetireLocked(D, Index, FnCoreStatus(R), Done);
  if (R == MtkMusbFunctionIoError || R == MtkMusbFunctionProtocolError ||
      R == MtkMusbFunctionBufferTooSmall) FnFailLocked(D);
}

static VOID FnResultsLocked(FN_DEVICE *D, const MTK_MUSB_FUNCTION_EVENTS *E, FN_COMPLETIONS *Done)
{
  if (E->Flags & MtkMusbFunctionEventReset) {
    FnRetireAllLocked(D, STATUS_CANCELLED, Done);
    FnClearControlLocked(D);
    D->BusToken = E->BusToken;
    D->Speed = E->Speed;
    D->Configured = FALSE;
    D->InterruptPacket = 0;
    D->AddressApplied = FALSE;
    return;
  }
  if (E->ControlToken == D->SetupToken) {
    if (E->Flags & MtkMusbFunctionEventControlAborted) {
      FnRetireLocked(D, FnControl, STATUS_CANCELLED, Done);
      FnClearControlLocked(D);
    } else {
      if (E->Flags & MtkMusbFunctionEventControlIn) FnAckInLocked(D, FnControl, E->ControlToken, Done);
      if (E->Flags & MtkMusbFunctionEventControlStatus) {
        UCHAR Address = FnSetupAddress(D);
        if (Address != MTK_MUSB_FUNCTION_NO_ADDRESS) {
          D->AddressApplied = TRUE;
          D->AppliedAddress = Address;
        }
        D->StatusReady = TRUE;
        FnAckStatusLocked(D, Done);
      }
    }
  }
  if (E->Flags & MtkMusbFunctionEventBulkIn) FnAckInLocked(D, FnBulkIn, E->BusToken, Done);
  if (E->Flags & MtkMusbFunctionEventInterruptIn) FnAckInLocked(D, FnInterruptIn, E->BusToken, Done);
}

static VOID FnReportSetup(FN_DEVICE *D, const MTK_MUSB_FUNCTION_EVENTS *E)
{
  USB_DEFAULT_PIPE_SETUP_PACKET Packet;
  UFXENDPOINT Endpoint = NULL;
  FN_COMPLETIONS Done = {0};
  WdfSpinLockAcquire(D->Lock);
  if (D->Online && D->Connected && !D->Blocked && E->BusToken == D->BusToken) {
    /* Completing the preceding IN data request can have queued its OUT
     * handshake. Give that request its recorded receipt before replacing it. */
    FnAckStatusLocked(D, &Done);
    FnRetireLocked(D, FnControl, STATUS_CANCELLED, &Done);
    FnClearControlLocked(D);
    D->SetupToken = E->SetupToken;
    RtlCopyMemory(D->Setup, E->Setup, sizeof(D->Setup));
    D->ControlLength = (USHORT)(E->Setup[6] | ((USHORT)E->Setup[7] << 8));
    D->ControlIn = D->ControlLength != 0 && (E->Setup[0] & 0x80);
    D->DataDone = D->ControlLength == 0;
    Endpoint = D->Pipe[FnControl].Endpoint;
    if (Endpoint) WdfObjectReference(Endpoint);
    else {
      FnFailLocked(D);
      InterlockedExchange(&D->Kicked, 1);
    }
  }
  WdfSpinLockRelease(D->Lock);
  FnComplete(&Done);

  if (Endpoint) {
    BOOLEAN Report;
    WdfSpinLockAcquire(D->Lock);
    Report = D->Online && D->Connected && !D->Blocked && D->SetupToken == E->SetupToken &&
             D->Pipe[FnControl].Endpoint == Endpoint;
    D->SetupVisible = Report;
    WdfSpinLockRelease(D->Lock);
    if (Report) {
      RtlCopyMemory(&Packet, E->Setup, sizeof(Packet));
      UfxEndpointNotifySetup(Endpoint, &Packet);
    }
    WdfObjectDereference(Endpoint);
  }
}

VOID FnQueueHostConnect(FN_DEVICE *D)
{
  WdfSpinLockAcquire(D->Lock);
  if (D->HostConnectPending) {
    WdfSpinLockRelease(D->Lock);
    return;
  }
  if (D->Online) {
    D->HostConnectPending = TRUE;
    D->HostConnectToken = D->Lease.Token;
    FnKick(D);
    WdfSpinLockRelease(D->Lock);
    return;
  }
  WdfSpinLockRelease(D->Lock);
  UfxDeviceEventComplete(D->Ufx, STATUS_DEVICE_NOT_READY);
}

BOOLEAN FnTakeHostConnectLocked(FN_DEVICE *D)
{
  BOOLEAN Pending = D->HostConnectPending;
  D->HostConnectPending = FALSE;
  D->HostConnectToken = 0;
  return Pending;
}

static BOOLEAN FnCanHostConnectLocked(FN_DEVICE *D, ULONGLONG Token)
{
  return Token && Token == D->HostConnectToken && Token == D->Lease.Token &&
         D->Online && D->Attached && !D->Blocked && D->Pipe[FnControl].Endpoint &&
         FnInterruptUsable(D) && FnPeerReadyLocked(D);
}

/* Called by the passive worker with the transfer lock held and returns with
 * it held. Shutdown closes the gate and waits for the provider call to drain. */
static NTSTATUS FnConnectLocked(FN_DEVICE *D)
{
  ULONGLONG Token = D->HostConnectToken;
  if (!FnCanHostConnectLocked(D, Token)) return STATUS_DEVICE_NOT_READY;
  if (D->Connected) return STATUS_SUCCESS;

  WdfSpinLockRelease(D->Lock);
  NTSTATUS Status = D->Peer.ConfirmAttach(D->Peer.Header.Context, Token);
  WdfSpinLockAcquire(D->Lock);

  if (!FnCanHostConnectLocked(D, Token)) return STATUS_DEVICE_NOT_READY;
  if (Status != STATUS_SUCCESS) return NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status;

  MTK_MUSB_FUNCTION_RESULT Result = MtkMusbFunctionConnect(&D->Core, MtkMusbFunctionConnectReady);
  if (Result == MtkMusbFunctionOk) {
    D->Connected = TRUE;
    if (!FnArmInterruptLocked(D, InterlockedCompareExchange(&D->IrqEpoch, 0, 0))) {
      FnFailLocked(D);
      return STATUS_IO_DEVICE_ERROR;
    }
  } else if (Result == MtkMusbFunctionIoError) FnFailLocked(D);
  return FnCoreStatus(Result);
}

static VOID FnPump(FN_DEVICE *D)
{
  FN_COMPLETIONS Done = {0};
  MTK_MUSB_FUNCTION_EVENTS E = {0};
  BOOLEAN Detach;
  WdfSpinLockAcquire(D->Lock);
  if (D->PublishingAttach) {
    WdfSpinLockRelease(D->Lock);
    return;
  }
  if (D->HostConnectPending) {
    NTSTATUS Status = FnConnectLocked(D);
    if (FnTakeHostConnectLocked(D)) {
      WdfSpinLockRelease(D->Lock);
      UfxDeviceEventComplete(D->Ufx, Status);
      WdfSpinLockAcquire(D->Lock);
    }
  }
  LONG Epoch = InterlockedCompareExchange(&D->IrqEpoch, 0, 0);
  if (D->Online && !D->Blocked && (D->IrqFault || (D->Attached && !FnPeerReadyLocked(D))))
    FnFailLocked(D);
  if (D->Online && D->Connected && !D->Blocked) {
    MTK_MUSB_FUNCTION_RESULT R = MtkMusbFunctionService(&D->Core, true, &E);
    if (R != MtkMusbFunctionOk || (E.Flags & MtkMusbFunctionEventDetach)) {
      FnFailLocked(D);
    } else {
      FnResultsLocked(D, &E, &Done);
      if (!(E.Flags & (MtkMusbFunctionEventReset | MtkMusbFunctionEventSetup))) {
        FnDrivePipeLocked(D, FnControl, &Done);
        if (D->Configured) {
          FnDrivePipeLocked(D, FnBulkIn, &Done);
          FnDrivePipeLocked(D, FnBulkOut, &Done);
          if (D->InterruptPacket) FnDrivePipeLocked(D, FnInterruptIn, &Done);
        }
      }
      if (!D->Blocked && (!FnPeerReadyLocked(D) || !FnArmInterruptLocked(D, Epoch)))
        FnFailLocked(D);
    }
  }
  if (D->Blocked) FnRetireAllLocked(D, STATUS_DEVICE_NOT_CONNECTED, &Done);
  Detach = D->ReportDetach;
  D->ReportDetach = FALSE;
  WdfSpinLockRelease(D->Lock);

  FnComplete(&Done);
  if (Detach) UfxDeviceNotifyDetach(D->Ufx);
  else if (E.Flags & MtkMusbFunctionEventReset) {
    UfxDeviceNotifyReset(D->Ufx, E.Speed == MtkMusbFunctionHighSpeed ? UsbHighSpeed : UsbFullSpeed);
    InterlockedExchange(&D->Kicked, 1); /* SETUP may already be buffered. */
  } else {
    if (E.Flags & MtkMusbFunctionEventResume) UfxDeviceNotifyResume(D->Ufx);
    if (E.Flags & MtkMusbFunctionEventSuspend) UfxDeviceNotifySuspend(D->Ufx);
    if (E.Flags & MtkMusbFunctionEventSetup) FnReportSetup(D, &E);
  }
}

VOID FnWork(WDFWORKITEM Item)
{
  FN_DEVICE *D = FnDeviceContext(WdfWorkItemGetParentObject(Item));
  if (InterlockedCompareExchange(&D->Working, 1, 0)) return;
  for (ULONG I = 0; I < 4 && InterlockedExchange(&D->Kicked, 0); ++I) FnPump(D);
  InterlockedExchange(&D->Working, 0);
  if (InterlockedCompareExchange(&D->Kicked, 0, 0)) WdfWorkItemEnqueue(Item);
}
