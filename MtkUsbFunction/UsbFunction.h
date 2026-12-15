/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <ufxclient.h>
#include <usbfnioctl.h>
#include "Peer.h"

enum { FnControl, FnBulkIn, FnBulkOut, FnInterruptIn, FnPipeCount };

typedef struct _FN_DEVICE FN_DEVICE;

typedef struct {
  WDFREQUEST Request;
  PUCHAR Data;
  SIZE_T Length, Done;
  ULONGLONG Token;
  ULONG Code;
  USHORT InFlight;
  BOOLEAN Waiting, FinalPacket, Zlp, Retiring;
} FN_TRANSFER;

typedef struct {
  UFXENDPOINT Endpoint;
  USHORT Packet;
  UCHAR Interval;
  BOOLEAN Creating;
  FN_TRANSFER Transfer;
} FN_PIPE;

typedef struct {
  FN_DEVICE *Device;
  ULONG Index;
  UFXENDPOINT Endpoint;
} FN_ENDPOINT_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FN_ENDPOINT_CONTEXT, FnEndpointContext)

typedef struct {
  FN_DEVICE *Device;
} FN_UFX_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FN_UFX_CONTEXT, FnUfxContext)

typedef struct {
  WDFREQUEST Requests[FnPipeCount];
  NTSTATUS Status[FnPipeCount];
  SIZE_T Bytes[FnPipeCount];
  ULONG Count;
} FN_COMPLETIONS;

struct _FN_DEVICE {
  WDFDEVICE Device;
  UFXDEVICE Ufx;
  WDFWORKITEM Work;
  WDFINTERRUPT Irq;
  WDFDPC IrqDpc;
  WDFSPINLOCK Lock;
  MTK_USB_FN_PEER Peer;
  MTK_USB_FN_LEASE Lease;
  MTK_MUSB_FUNCTION Core;
  FN_PIPE Pipe[FnPipeCount];
  volatile LONG Kicked, Working;
  volatile LONG IrqLive, IrqEnabled, IrqFault, IrqEpoch;
  ULONGLONG BusToken, SetupToken, HostConnectToken;
  UCHAR Setup[8], AppliedAddress;
  USHORT ControlLength, InterruptPacket;
  MTK_MUSB_FUNCTION_SPEED Speed;
  BOOLEAN Online, HardwareReady, FinalExit, Attached, Connected, Configured, Blocked;
  BOOLEAN Clean, ReportDetach, PublishingAttach, SetupVisible, ControlIn, DataDone;
  BOOLEAN OutArmed, StatusReady, StatusConsumed, AddressApplied, Stalled, HostConnectPending;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FN_DEVICE, FnDeviceContext)

VOID NTAPI FnKick(PVOID Context);
VOID FnQueueHostConnect(FN_DEVICE *D);
BOOLEAN FnTakeHostConnectLocked(FN_DEVICE *D);
EVT_WDF_WORKITEM FnWork;
EVT_WDF_DPC FnInterruptDpc;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL FnQueueTransfer;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL FnQueueCommand;
EVT_WDF_OBJECT_CONTEXT_CLEANUP FnEndpointCleanup;

NTSTATUS FnMakeEndpoint(FN_DEVICE *D, PUFXENDPOINT_INIT Init, ULONG Index, USHORT MaxPacket, UCHAR Interval);
VOID FnComplete(const FN_COMPLETIONS *Done);
VOID FnRetireLocked(FN_DEVICE *D, ULONG Index, NTSTATUS Status, FN_COMPLETIONS *Done);
VOID FnRetireAllLocked(FN_DEVICE *D, NTSTATUS Status, FN_COMPLETIONS *Done);
NTSTATUS FnPullDownLocked(FN_DEVICE *D);
VOID FnFailLocked(FN_DEVICE *D);
VOID FnClearControlLocked(FN_DEVICE *D);
BOOLEAN FnPeerReadyLocked(const FN_DEVICE *D);
NTSTATUS FnCoreStatus(MTK_MUSB_FUNCTION_RESULT Result);
BOOLEAN FnPacketValid(ULONG Index, USHORT MaxPacket);
NTSTATUS FnPrepareInterrupt(FN_DEVICE *D, WDFCMRESLIST Raw, WDFCMRESLIST Translated);
BOOLEAN FnInterruptUsable(FN_DEVICE *D);
BOOLEAN FnArmInterruptLocked(FN_DEVICE *D, LONG Epoch);
VOID FnMaskInterruptLocked(FN_DEVICE *D, BOOLEAN Close);
BOOLEAN FnInterruptDescriptorValid(MTK_MUSB_FUNCTION_SPEED Speed, USHORT Packet, UCHAR Interval);
NTSTATUS FnConfigureInterruptLocked(FN_DEVICE *D, USHORT Packet);
NTSTATUS FnConfigureDataLocked(FN_DEVICE *D, BOOLEAN Enable, FN_COMPLETIONS *Done);
