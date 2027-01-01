// SPDX-License-Identifier: BSD-2-Clause-Patent
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winioctl.h>
#include <wdf.h>
#include "Lower.h"
#include "../Tools/T70UserDelay.h"

EVT_WDF_REQUEST_COMPLETION_ROUTINE GnLowerEventDone;

static int GnLowerIndex(uint32_t Function) {
  return Function==MTK_RADIO_FUNCTION_GPS?(int)GN_LOWER_L1:Function==MTK_RADIO_FUNCTION_GPS_L5?(int)GN_LOWER_L5:-1;
}
static ULONG GnLowerMin(ULONG A,ULONG B) { return A<B?A:B; }
static BOOLEAN GnLowerResetStatus(NTSTATUS S) { return S==STATUS_CONNECTION_RESET || S==STATUS_INVALID_HANDLE || S==STATUS_DATA_OVERRUN; }

/* One bounded synchronous request on the local target. Never called with
 * the spin lock held. */
static NTSTATUS GnLowerSend(GN_LOWER *L,ULONG Code,PVOID In,ULONG InBytes,PVOID Out,ULONG OutBytes,ULONG TimeoutMs,ULONG_PTR *Bytes) {
  WDF_MEMORY_DESCRIPTOR I,O; WDF_REQUEST_SEND_OPTIONS Options; NTSTATUS S; BOOLEAN Open;
  *Bytes=0;
  WdfSpinLockAcquire(L->Lock);
  Open=L->TargetOpen && !L->Closing;
  WdfSpinLockRelease(L->Lock);
  if (!Open) return STATUS_DEVICE_NOT_READY;
  if (InBytes) WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&I,In,InBytes);
  if (OutBytes) WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&O,Out,OutBytes);
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_MS(TimeoutMs));
  S=WdfIoTargetSendIoctlSynchronously(L->Target,NULL,Code,InBytes?&I:NULL,OutBytes?&O:NULL,&Options,Bytes);
  if (!NT_SUCCESS(S)) {
    WdfSpinLockAcquire(L->Lock);
    /* A read slice that ends without data is normal polling, not a failure. */
    if (Code!=IOCTL_MTK_RADIO_READ || (S!=STATUS_IO_TIMEOUT && S!=STATUS_CANCELLED)) { L->Stats.LastStatus=S; L->Stats.LastIoctl=Code; }
    /* A CLOSE of a session the supplier already forgot is not a new reset. */
    if (S==STATUS_CONNECTION_RESET) { L->Stats.ConnectionResets++; if (Code!=IOCTL_MTK_RADIO_CLOSE) L->ResetObserved=TRUE; }
    if (S==STATUS_INVALID_HANDLE) { L->Stats.InvalidHandles++; if (Code!=IOCTL_MTK_RADIO_CLOSE) L->ResetObserved=TRUE; }
    if (S==STATUS_DATA_OVERRUN) { L->Stats.Overruns++; if (Code!=IOCTL_MTK_RADIO_CLOSE) L->ResetObserved=TRUE; }
    WdfSpinLockRelease(L->Lock);
  }
  return S;
}
/* Marks the session broken when the supplier rejected it. */
static VOID GnLowerBreak(GN_LOWER *L,int Index,ULONG Session) {
  WdfSpinLockAcquire(L->Lock);
  if (L->Fn[Index].Open && L->Fn[Index].Handle.Session==Session) L->Fn[Index].Broken=TRUE;
  WdfSpinLockRelease(L->Lock);
}
static BOOLEAN GnLowerHandle(GN_LOWER *L,int Index,MTK_RADIO_HANDLE *Handle,ULONG *MaxWrite,ULONG *MaxRead,int *Error) {
  BOOLEAN Ok=FALSE;
  WdfSpinLockAcquire(L->Lock);
  if (!L->TargetOpen || L->Closing) *Error=MNL_E_LOWER;
  else if (!L->Fn[Index].Open) *Error=MNL_E_INVALID;
  else if (L->Fn[Index].Broken) *Error=MNL_E_RESET;
  else {
    *Handle=L->Fn[Index].Handle;
    if (MaxWrite) *MaxWrite=L->Fn[Index].MaxWrite;
    if (MaxRead) *MaxRead=L->Fn[Index].MaxRead;
    Ok=TRUE;
  }
  WdfSpinLockRelease(L->Lock);
  return Ok;
}

static VOID GnLowerApplyEvent(GN_LOWER *L,const MTK_RADIO_EVENT *E) {
  ULONG I;
  L->Stats.Events++;
  if (L->EventSequence && E->Sequence!=L->EventSequence+1U) L->Stats.EventGaps++;
  if (E->Sequence>L->EventSequence) L->EventSequence=E->Sequence;
  L->LastEvent=E->Type;
  switch (E->Type) {
    case MTK_RADIO_EVENT_RESET_START:
      L->State=MTK_RADIO_STATE_RESETTING; L->ResetPhase=GN_RESET_STARTED; L->ResetObserved=TRUE;
      for (I=0;I<2;I++) if (L->Fn[I].Open) L->Fn[I].Broken=TRUE;
      break;
    case MTK_RADIO_EVENT_RESET_END:
      if (E->Generation>L->Generation) L->Generation=E->Generation;
      L->State=MTK_RADIO_STATE_READY; L->ResetPhase=GN_RESET_NONE;
      break;
    case MTK_RADIO_EVENT_RESET_FAIL:
      L->State=MTK_RADIO_STATE_FAILED; L->ResetPhase=GN_RESET_FAILED; L->ResetObserved=TRUE;
      for (I=0;I<2;I++) if (L->Fn[I].Open) L->Fn[I].Broken=TRUE;
      break;
    case MTK_RADIO_EVENT_STOPPING:
      /* The supplier turns the functions off itself. Handles stay broken
       * until their CLOSE, so engine I/O reports a reset, not misuse. */
      L->State=0; L->ResetPhase=GN_RESET_STOPPING; L->ResetObserved=TRUE;
      for (I=0;I<2;I++) if (L->Fn[I].Open) L->Fn[I].Broken=TRUE;
      break;
    default:
      L->Stats.Other++;
      break;
  }
}
static VOID GnLowerArm(GN_LOWER *L) {
  WDF_REQUEST_REUSE_PARAMS P; NTSTATUS S;
  WdfSpinLockAcquire(L->Lock);
  if (!L->TargetOpen || L->Closing || L->EventArmed || L->WatcherDead) { WdfSpinLockRelease(L->Lock); return; }
  L->EventArmed=TRUE; L->EventInSize=sizeof(MTK_RADIO_EVENT);
  RtlZeroMemory(&L->EventBuffer,sizeof(L->EventBuffer));
  WdfSpinLockRelease(L->Lock);
  WDF_REQUEST_REUSE_PARAMS_INIT(&P,WDF_REQUEST_REUSE_NO_FLAGS,STATUS_SUCCESS);
  S=WdfRequestReuse(L->EventRequest,&P);
  if (NT_SUCCESS(S)) S=WdfIoTargetFormatRequestForIoctl(L->Target,L->EventRequest,IOCTL_MTK_RADIO_WAIT_EVENT,L->EventIn,NULL,L->EventOut,NULL);
  if (NT_SUCCESS(S)) {
    WdfRequestSetCompletionRoutine(L->EventRequest,GnLowerEventDone,L);
    if (WdfRequestSend(L->EventRequest,L->Target,WDF_NO_SEND_OPTIONS)) return;
    S=WdfRequestGetStatus(L->EventRequest);
  }
  WdfSpinLockAcquire(L->Lock);
  L->EventArmed=FALSE; L->Stats.EventFailures++; L->Stats.LastStatus=S; L->Stats.LastIoctl=IOCTL_MTK_RADIO_WAIT_EVENT;
  if (++L->EventFailuresInRow>=GN_LOWER_EVENT_FAILURES_MAX) L->WatcherDead=TRUE;
  WdfSpinLockRelease(L->Lock);
}
VOID GnLowerEventDone(WDFREQUEST Request,WDFIOTARGET Target,PWDF_REQUEST_COMPLETION_PARAMS Params,WDFCONTEXT Context) {
  GN_LOWER *L=Context; NTSTATUS S=Params->IoStatus.Status; BOOLEAN Rearm,Changed=FALSE;
  UNREFERENCED_PARAMETER(Request); UNREFERENCED_PARAMETER(Target);
  WdfSpinLockAcquire(L->Lock);
  L->EventArmed=FALSE;
  if (NT_SUCCESS(S) && Params->IoStatus.Information==sizeof(MTK_RADIO_EVENT) &&
      L->EventBuffer.Size==sizeof(MTK_RADIO_EVENT) && L->EventBuffer.Sequence) {
    GnLowerApplyEvent(L,&L->EventBuffer); L->EventFailuresInRow=0; Changed=TRUE;
  } else if (!L->Closing && S!=STATUS_CANCELLED) {
    L->Stats.EventFailures++; L->Stats.LastStatus=NT_SUCCESS(S)?STATUS_DATA_ERROR:S; L->Stats.LastIoctl=IOCTL_MTK_RADIO_WAIT_EVENT;
    if (++L->EventFailuresInRow>=GN_LOWER_EVENT_FAILURES_MAX) L->WatcherDead=TRUE;
  }
  Rearm=L->TargetOpen && !L->Closing && !L->WatcherDead && S!=STATUS_CANCELLED;
  WdfSpinLockRelease(L->Lock);
  if (Changed && L->Notify) L->Notify(L->NotifyContext);
  if (Rearm) GnLowerArm(L);
}

NTSTATUS GnLowerCreate(GN_LOWER *L,WDFDEVICE Device,GN_LOWER_NOTIFY *Notify,PVOID Context) {
  WDF_OBJECT_ATTRIBUTES A; NTSTATUS S;
  RtlZeroMemory(L,sizeof(*L));
  L->Device=Device; L->Notify=Notify; L->NotifyContext=Context;
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  S=WdfSpinLockCreate(&A,&L->Lock); if (!NT_SUCCESS(S)) return S;
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  S=WdfIoTargetCreate(Device,&A,&L->Target); if (!NT_SUCCESS(S)) return S;
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  S=WdfRequestCreate(&A,L->Target,&L->EventRequest); if (!NT_SUCCESS(S)) return S;
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  S=WdfMemoryCreatePreallocated(&A,&L->EventInSize,sizeof(L->EventInSize),&L->EventIn); if (!NT_SUCCESS(S)) return S;
  WDF_OBJECT_ATTRIBUTES_INIT(&A); A.ParentObject=Device;
  return WdfMemoryCreatePreallocated(&A,&L->EventBuffer,sizeof(L->EventBuffer),&L->EventOut);
}
NTSTATUS GnLowerOpenTarget(GN_LOWER *L) {
  WDF_IO_TARGET_OPEN_PARAMS P; NTSTATUS S;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_FILE(&P,NULL);
  S=WdfIoTargetOpen(L->Target,&P);
  WdfSpinLockAcquire(L->Lock);
  if (NT_SUCCESS(S)) {
    L->TargetOpen=TRUE; L->Closing=FALSE; L->WatcherDead=FALSE; L->EventFailuresInRow=0; L->AbortReads=FALSE;
    RtlZeroMemory(L->Fn,sizeof(L->Fn));
  } else { L->Stats.LastStatus=S; L->Stats.LastIoctl=0; }
  WdfSpinLockRelease(L->Lock);
  if (NT_SUCCESS(S)) GnLowerArm(L);
  return S;
}
VOID GnLowerCloseTarget(GN_LOWER *L) {
  BOOLEAN Open;
  WdfSpinLockAcquire(L->Lock);
  Open=L->TargetOpen; L->Closing=TRUE; L->AbortReads=TRUE;
  WdfSpinLockRelease(L->Lock);
  /* Cancels the pending WAIT_EVENT and any read slice and waits for them.
   * The supplier's file cleanup turns off every function still held. */
  if (Open) WdfIoTargetClose(L->Target);
  WdfSpinLockAcquire(L->Lock);
  L->TargetOpen=FALSE; L->Closing=FALSE; L->EventArmed=FALSE;
  RtlZeroMemory(L->Fn,sizeof(L->Fn));
  WdfSpinLockRelease(L->Lock);
}
NTSTATUS GnLowerQuery(GN_LOWER *L,MTK_RADIO_INFO *Info) {
  MTK_RADIO_INFO I; ULONG_PTR Bytes; NTSTATUS S;
  RtlZeroMemory(&I,sizeof(I));
  S=GnLowerSend(L,IOCTL_MTK_RADIO_QUERY_INFO,NULL,0,&I,sizeof(I),GN_LOWER_QUERY_TIMEOUT_MS,&Bytes);
  /* Functions is only meaningful in READY; the supplier reports 0 while
   * CONN is not online. The provider decides what a missing GPS bit means. */
  if (NT_SUCCESS(S) && (Bytes!=sizeof(I) || I.Size!=sizeof(I) || I.Version!=MTK_RADIO_IO_VERSION ||
      (I.State==MTK_RADIO_STATE_READY && !I.Generation) ||
      !I.MaxWrite || I.MaxWrite>MTK_RADIO_MAX_WRITE || !I.MaxRead || I.MaxRead>MTK_RADIO_MAX_READ ||
      I.State<MTK_RADIO_STATE_READY || I.State>MTK_RADIO_STATE_FAILED)) S=STATUS_DEVICE_CONFIGURATION_ERROR;
  WdfSpinLockAcquire(L->Lock);
  L->Stats.Queries++;
  if (!NT_SUCCESS(S)) { L->Stats.QueryFailures++; L->Stats.LastStatus=S; L->Stats.LastIoctl=IOCTL_MTK_RADIO_QUERY_INFO; }
  else {
    L->Info=I; L->State=I.State; L->Functions=I.State==MTK_RADIO_STATE_READY?I.Functions:0;
    L->MaxWrite=I.MaxWrite; L->MaxRead=I.MaxRead;
    /* QUERY is authoritative: READY ends any reset or stop the events
     * announced (first online need not raise the generation). Sessions the
     * events broke stay broken until their CLOSE. */
    if (I.State==MTK_RADIO_STATE_READY) L->ResetPhase=GN_RESET_NONE;
    else if (I.State==MTK_RADIO_STATE_FAILED) L->ResetPhase=GN_RESET_FAILED;
    else if (L->ResetPhase==GN_RESET_NONE) L->ResetPhase=GN_RESET_STARTED;
    if (I.Generation>L->Generation) L->Generation=I.Generation;
    if (Info) *Info=I;
  }
  WdfSpinLockRelease(L->Lock);
  return S;
}
BOOLEAN GnLowerUsable(GN_LOWER *L) {
  BOOLEAN Ok;
  WdfSpinLockAcquire(L->Lock);
  Ok=L->TargetOpen && !L->Closing && L->State==MTK_RADIO_STATE_READY && L->ResetPhase==GN_RESET_NONE;
  WdfSpinLockRelease(L->Lock);
  return Ok;
}
/* A WAIT_EVENT that could not be sent, or a watcher stopped after
 * GN_LOWER_EVENT_FAILURES_MAX failures in a row, is not retried from the
 * completion path; the provider calls this from its work item instead. */
VOID GnLowerRevive(GN_LOWER *L) {
  BOOLEAN Idle;
  WdfSpinLockAcquire(L->Lock);
  Idle=L->TargetOpen && !L->Closing && !L->EventArmed;
  if (Idle) { L->WatcherDead=FALSE; L->EventFailuresInRow=0; }
  WdfSpinLockRelease(L->Lock);
  if (Idle) GnLowerArm(L);
}
BOOLEAN GnLowerWatching(GN_LOWER *L) {
  BOOLEAN Ok;
  WdfSpinLockAcquire(L->Lock);
  Ok=L->EventArmed;
  WdfSpinLockRelease(L->Lock);
  return Ok;
}
BOOLEAN GnLowerTakeReset(GN_LOWER *L) {
  BOOLEAN R;
  WdfSpinLockAcquire(L->Lock);
  R=L->ResetObserved; L->ResetObserved=FALSE;
  WdfSpinLockRelease(L->Lock);
  return R;
}
VOID GnLowerClearL5Failure(GN_LOWER *L) {
  WdfSpinLockAcquire(L->Lock);
  L->L5OpenFailed=FALSE;
  WdfSpinLockRelease(L->Lock);
}
VOID GnLowerAbortReads(GN_LOWER *L,BOOLEAN Abort) {
  WdfSpinLockAcquire(L->Lock);
  L->AbortReads=Abort;
  WdfSpinLockRelease(L->Lock);
}
VOID GnLowerView(GN_LOWER *L,GN_LOWER_VIEW *V) {
  RtlZeroMemory(V,sizeof(*V));
  WdfSpinLockAcquire(L->Lock);
  V->State=L->State; V->Functions=L->Functions; V->ResetPhase=L->ResetPhase; V->MaxWrite=L->MaxWrite; V->MaxRead=L->MaxRead;
  V->Generation=L->Generation; V->EventSequence=L->EventSequence; V->LastEvent=L->LastEvent;
  V->Session[0]=L->Fn[0].Open?L->Fn[0].Handle.Session:0; V->Session[1]=L->Fn[1].Open?L->Fn[1].Handle.Session:0;
  V->Flags=(L->TargetOpen?GN_LOWER_TARGET_OPEN:0)|(L->Fn[0].Open?GN_LOWER_L1_OPEN:0)|(L->Fn[1].Open?GN_LOWER_L5_OPEN:0)|
    (L->ResetObserved?GN_LOWER_RESET_OBSERVED:0)|(L->EventArmed?GN_LOWER_EVENT_ARMED:0)|(L->WatcherDead?GN_LOWER_WATCHER_DEAD:0)|
    ((L->Functions&(1U<<MTK_RADIO_FUNCTION_GPS_L5))?GN_LOWER_L5_OFFERED:0)|(L->L5OpenFailed?GN_LOWER_L5_OPEN_FAILED:0)|
    (L->AbortReads?GN_LOWER_ABORT_READS:0);
  WdfSpinLockRelease(L->Lock);
}

/* ---- MNL_HOST_LOWER ---- */
static int GnLowerMnlQuery(void *Context,void *Info,uint32_t Size) {
  MTK_RADIO_INFO I;
  if (!Info || Size!=sizeof(I)) return MNL_E_INVALID;
  if (!NT_SUCCESS(GnLowerQuery(Context,&I))) return MNL_E_LOWER;
  RtlCopyMemory(Info,&I,sizeof(I));
  return MNL_OK;
}
static int GnLowerCloseIndex(GN_LOWER *L,int Index) {
  MTK_RADIO_HANDLE H; ULONG_PTR Bytes; NTSTATUS S; BOOLEAN Held, Acknowledged, Gone;
  WdfSpinLockAcquire(L->Lock);
  Held=L->Fn[Index].Open; H=L->Fn[Index].Handle;
  /* A CLOSE can fail without being posted. Keep the handle for cleanup,
   * but don't let the engine use it for data again once closing starts. */
  if (Held) L->Fn[Index].Broken=TRUE;
  WdfSpinLockRelease(L->Lock);
  if (!Held) return MNL_OK;
  S=GnLowerSend(L,IOCTL_MTK_RADIO_CLOSE,&H,sizeof(H),NULL,0,MTK_RADIO_CLOSE_TIMEOUT_MS+GN_LOWER_MARGIN_MS,&Bytes);
  Acknowledged=S==STATUS_SUCCESS || S==STATUS_INVALID_HANDLE;
  Gone=S==STATUS_CONNECTION_RESET || S==STATUS_FILE_CLOSED ||
       S==STATUS_DEVICE_REMOVED || S==STATUS_DELETE_PENDING || S==STATUS_NO_SUCH_DEVICE;
  WdfSpinLockAcquire(L->Lock);
  L->Stats.Closes++;
  if (S==STATUS_INVALID_HANDLE) L->Stats.CloseStale++;
  else if (S!=STATUS_SUCCESS) {
    L->Stats.CloseFailures++;
    L->Stats.LastStatus=S;
    L->Stats.LastIoctl=IOCTL_MTK_RADIO_CLOSE;
  }
  /* On BUSY, timeout or ambiguous failure, the supplier can still own
   * this session. A successful retry or target file cleanup resolves it. */
  if ((Acknowledged || Gone) && L->Fn[Index].Open && L->Fn[Index].Handle.Session==H.Session &&
      L->Fn[Index].Handle.Generation==H.Generation)
    RtlZeroMemory(&L->Fn[Index],sizeof(L->Fn[Index]));
  WdfSpinLockRelease(L->Lock);
  if (Acknowledged) return MNL_OK;
  if (S==STATUS_CONNECTION_RESET) return MNL_E_RESET;
  return (S==STATUS_IO_TIMEOUT || S==STATUS_TIMEOUT)?MNL_E_TIMEOUT:MNL_E_LOWER;
}
static int GnLowerMnlOpen(void *Context,uint32_t Function) {
  GN_LOWER *L=Context; int Index=GnLowerIndex(Function); MTK_RADIO_OPEN_PARAM P; MTK_RADIO_SESSION R;
  ULONG_PTR Bytes; NTSTATUS S; BOOLEAN Offered,Ready,Held;
  if (Index<0) return MNL_E_INVALID;
  WdfSpinLockAcquire(L->Lock);
  Offered=(L->Functions&(1U<<Function))!=0;
  Ready=L->TargetOpen && !L->Closing && L->State==MTK_RADIO_STATE_READY && L->ResetPhase==GN_RESET_NONE;
  Held=L->Fn[Index].Open;
  /* Functions is 0 outside READY: a channel that is not ready is a reset,
   * not a missing function. */
  if (Ready && !Offered && Index==(int)GN_LOWER_L5) L->L5OpenFailed=TRUE;
  WdfSpinLockRelease(L->Lock);
  if (!Ready) return MNL_E_RESET;
  if (!Offered) return MNL_E_INVALID;
  if (Held) {
    int Result=GnLowerCloseIndex(L,Index);
    if (Result!=MNL_OK) return Result;
  }
  RtlZeroMemory(&P,sizeof(P)); RtlZeroMemory(&R,sizeof(R));
  P.Size=sizeof(P); P.Version=MTK_RADIO_IO_VERSION; P.Function=Function;
  S=GnLowerSend(L,IOCTL_MTK_RADIO_OPEN,&P,sizeof(P),&R,sizeof(R),MTK_RADIO_OPEN_TIMEOUT_MS+GN_LOWER_MARGIN_MS,&Bytes);
  if (NT_SUCCESS(S) && (Bytes!=sizeof(R) || R.Handle.Function!=Function || !R.Handle.Session || !R.Handle.Generation ||
      !R.MaxWrite || R.MaxWrite>MTK_RADIO_MAX_WRITE || !R.MaxRead || R.MaxRead>MTK_RADIO_MAX_READ)) {
    /* A malformed reply may still name an allocated supplier session.
     * Track a recognizable handle as cleanup-only if its CLOSE fails. */
    if (Bytes>=sizeof(R.Handle) && R.Handle.Function==Function && R.Handle.Session) {
      WdfSpinLockAcquire(L->Lock);
      if (!L->Fn[Index].Open) {
        L->Fn[Index].Handle=R.Handle;
        L->Fn[Index].Open=L->Fn[Index].Broken=TRUE;
      }
      WdfSpinLockRelease(L->Lock);
      (void)GnLowerCloseIndex(L,Index);
    }
    S=STATUS_DEVICE_PROTOCOL_ERROR;
  }
  WdfSpinLockAcquire(L->Lock);
  L->Stats.Opens++;
  if (!NT_SUCCESS(S)) {
    L->Stats.OpenFailures++; L->Stats.LastStatus=S; L->Stats.LastIoctl=IOCTL_MTK_RADIO_OPEN;
    if (Index==(int)GN_LOWER_L5) L->L5OpenFailed=TRUE;
  } else {
    L->Fn[Index].Handle=R.Handle; L->Fn[Index].Open=TRUE; L->Fn[Index].Broken=FALSE;
    L->Fn[Index].MaxWrite=GnLowerMin(R.MaxWrite,L->MaxWrite?L->MaxWrite:R.MaxWrite);
    L->Fn[Index].MaxRead=R.MaxRead;
    if (R.Handle.Generation>L->Generation) L->Generation=R.Handle.Generation;
  }
  WdfSpinLockRelease(L->Lock);
  if (NT_SUCCESS(S)) return MNL_OK;
  if (S==STATUS_IO_TIMEOUT) return MNL_E_TIMEOUT;
  if (S==STATUS_DEVICE_NOT_READY || GnLowerResetStatus(S)) return MNL_E_RESET;
  return MNL_E_LOWER;
}
static int GnLowerMnlClose(void *Context,uint32_t Function) {
  int Index=GnLowerIndex(Function);
  return Index<0?MNL_E_INVALID:GnLowerCloseIndex(Context,Index);
}
VOID GnLowerCloseAll(GN_LOWER *L) {
  (void)GnLowerCloseIndex(L,GN_LOWER_L5);
  (void)GnLowerCloseIndex(L,GN_LOWER_L1);
}
static long GnLowerMnlWrite(void *Context,uint32_t Function,const void *Data,uint32_t Length,uint32_t TimeoutMs) {
  GN_LOWER *L=Context; int Index=GnLowerIndex(Function),Error=MNL_E_INVALID; MTK_RADIO_HANDLE H; ULONG MaxWrite,Sent=0,Backoff;
  ULONGLONG Start=GetTickCount64(),Wait=GnLowerMin(TimeoutMs,GN_LOWER_WRITE_MAX_WAIT_MS);
  struct { MTK_RADIO_WRITE_HEADER Header; UCHAR Data[MTK_RADIO_MAX_WRITE]; } B;
  if (Index<0 || (!Data && Length)) return MNL_E_INVALID;
  if (!Length) return 0;
  if (!GnLowerHandle(L,Index,&H,&MaxWrite,NULL,&Error)) return Error;
  if (!MaxWrite || MaxWrite>MTK_RADIO_MAX_WRITE) return MNL_E_LOWER;
  while (Sent<Length) {
    ULONG Chunk=GnLowerMin(Length-Sent,MaxWrite),Accepted=0; ULONG_PTR Bytes; NTSTATUS S;
    RtlZeroMemory(&B.Header,sizeof(B.Header));
    B.Header.Handle=H; B.Header.Length=Chunk;
    RtlCopyMemory(B.Data,(const UCHAR *)Data+Sent,Chunk);
    /* No STP window: the stock GPS_write returns -ENOSPC and asks the caller
       to wait before it writes again (gps_stp/stp_chrdev_gps.c:283-289). */
    for (Backoff=1;;) {
      ULONGLONG Now;
      S=GnLowerSend(L,IOCTL_MTK_RADIO_WRITE,&B,(ULONG)sizeof(B.Header)+Chunk,&Accepted,sizeof(Accepted),MTK_RADIO_WRITE_TIMEOUT_MS+GN_LOWER_MARGIN_MS,&Bytes);
      if (S!=STATUS_DEVICE_BUSY) break;
      WdfSpinLockAcquire(L->Lock); L->Stats.WriteBusy++; WdfSpinLockRelease(L->Lock);
      Now=GetTickCount64();
      if (Now<Start || Now-Start>=Wait) { S=STATUS_IO_TIMEOUT; break; }
      T70UserDelayMs((DWORD)GnLowerMin(Backoff,(ULONG)(Wait-(Now-Start))));
      Backoff=GnLowerMin(Backoff*2U,GN_LOWER_BACKOFF_MAX_MS);
    }
    WdfSpinLockAcquire(L->Lock);
    L->Stats.WriteChunks++;
    if (NT_SUCCESS(S) && (Bytes!=sizeof(Accepted) || !Accepted || Accepted>Chunk)) S=STATUS_DEVICE_PROTOCOL_ERROR;
    if (NT_SUCCESS(S)) L->Stats.BytesWritten[Index]+=Accepted;
    else if (S==STATUS_IO_TIMEOUT) L->Stats.WriteTimeouts++;
    else L->Stats.WriteFailures++;
    if (!NT_SUCCESS(S)) { L->Stats.LastStatus=S; L->Stats.LastIoctl=IOCTL_MTK_RADIO_WRITE; }
    WdfSpinLockRelease(L->Lock);
    if (!NT_SUCCESS(S)) {
      if (GnLowerResetStatus(S)) { GnLowerBreak(L,Index,H.Session); return MNL_E_RESET; }
      if (Sent) break;
      return S==STATUS_IO_TIMEOUT?MNL_E_TIMEOUT:MNL_E_LOWER;
    }
    Sent+=Accepted;
  }
  WdfSpinLockAcquire(L->Lock); L->Stats.Writes++; WdfSpinLockRelease(L->Lock);
  return (long)Sent;
}
static long GnLowerMnlRead(void *Context,uint32_t Function,void *Data,uint32_t Length,uint32_t TimeoutMs) {
  GN_LOWER *L=Context; int Index=GnLowerIndex(Function),Error=MNL_E_INVALID; MTK_RADIO_HANDLE H; ULONG MaxRead,Want;
  ULONGLONG Start=GetTickCount64(),Total=GnLowerMin(TimeoutMs,GN_LOWER_READ_MAX_MS);
  if (Index<0 || (!Data && Length)) return MNL_E_INVALID;
  if (!Length) return 0;
  if (!GnLowerHandle(L,Index,&H,NULL,&MaxRead,&Error)) return Error;
  Want=GnLowerMin(GnLowerMin(Length,MaxRead),MTK_RADIO_MAX_READ);
  WdfSpinLockAcquire(L->Lock); L->Stats.Reads++; WdfSpinLockRelease(L->Lock);
  for (;;) {
    ULONGLONG Now=GetTickCount64(),Spent=Now>=Start?Now-Start:Total; ULONG Slice; ULONG_PTR Bytes; NTSTATUS S; BOOLEAN Abort;
    Slice=(ULONG)(Spent<Total?Total-Spent:0);
    if (Slice>GN_LOWER_READ_SLICE_MS) Slice=GN_LOWER_READ_SLICE_MS;
    if (Slice<GN_LOWER_READ_MIN_MS) Slice=GN_LOWER_READ_MIN_MS;
    S=GnLowerSend(L,IOCTL_MTK_RADIO_READ,&H,sizeof(H),Data,Want,Slice,&Bytes);
    WdfSpinLockAcquire(L->Lock);
    L->Stats.ReadSlices++; Abort=L->AbortReads || L->Closing || !L->TargetOpen;
    if (NT_SUCCESS(S) && Bytes>Want) S=STATUS_DEVICE_PROTOCOL_ERROR;
    if (NT_SUCCESS(S)) L->Stats.BytesRead[Index]+=Bytes;
    else if (S==STATUS_IO_TIMEOUT || S==STATUS_CANCELLED) L->Stats.ReadTimeouts++;
    else { L->Stats.ReadFailures++; L->Stats.LastStatus=S; L->Stats.LastIoctl=IOCTL_MTK_RADIO_READ; }
    WdfSpinLockRelease(L->Lock);
    if (NT_SUCCESS(S) && Bytes) return (long)Bytes;
    if (GnLowerResetStatus(S)) { GnLowerBreak(L,Index,H.Session); return MNL_E_RESET; }
    if (!NT_SUCCESS(S) && S!=STATUS_IO_TIMEOUT && S!=STATUS_CANCELLED) return MNL_E_LOWER;
    if (Abort) return MNL_E_LOWER;
    Now=GetTickCount64();
    if (Now<Start || Now-Start>=Total) return 0;
  }
}
static int GnLowerMnlMcu(void *Context,uint32_t Function,const void *Tx,uint32_t TxLength,void *Rx,uint32_t RxMax,uint32_t *RxLength) {
  GN_LOWER *L=Context; int Index=GnLowerIndex(Function),Error=MNL_E_INVALID; MTK_RADIO_MCU_REQUEST Q; MTK_RADIO_MCU_REPLY R;
  ULONG_PTR Bytes; NTSTATUS S;
  if (Index<0 || !Tx || !TxLength || TxLength>MTK_RADIO_MCU_MAX || RxMax>MTK_RADIO_MCU_MAX || (RxMax && !Rx) || !RxLength) return MNL_E_INVALID;
  *RxLength=0;
  RtlZeroMemory(&Q,sizeof(Q)); RtlZeroMemory(&R,sizeof(R));
  if (!GnLowerHandle(L,Index,&Q.Handle,NULL,NULL,&Error)) return Error;
  Q.TxLength=TxLength; Q.RxMax=RxMax; RtlCopyMemory(Q.Tx,Tx,TxLength);
  S=GnLowerSend(L,IOCTL_MTK_RADIO_MCU_COMMAND,&Q,sizeof(Q),&R,sizeof(R),MTK_RADIO_MCU_TIMEOUT_MS+GN_LOWER_MARGIN_MS,&Bytes);
  if (NT_SUCCESS(S) && (Bytes!=sizeof(R) || R.RxLength>RxMax)) S=STATUS_DEVICE_PROTOCOL_ERROR;
  WdfSpinLockAcquire(L->Lock);
  L->Stats.McuCommands++;
  if (NT_SUCCESS(S)) L->Stats.LastWmtStatus=R.WmtStatus;
  if (!NT_SUCCESS(S) || R.WmtStatus) L->Stats.McuFailures++;
  WdfSpinLockRelease(L->Lock);
  if (GnLowerResetStatus(S)) { GnLowerBreak(L,Index,Q.Handle.Session); return MNL_E_RESET; }
  if (!NT_SUCCESS(S)) return S==STATUS_IO_TIMEOUT?MNL_E_TIMEOUT:MNL_E_LOWER;
  if (R.RxLength) RtlCopyMemory(Rx,R.Rx,R.RxLength);
  *RxLength=R.RxLength;
  /* The WMT status has no MNL_E_* mapping; nonzero is a lower failure. */
  return R.WmtStatus?MNL_E_LOWER:MNL_OK;
}
/* SET_SUSPEND and SET_LNA share one layout. */
typedef struct { MTK_RADIO_HANDLE Handle; ULONG Value,Reserved; } GN_LOWER_SIMPLE;
C_ASSERT(sizeof(GN_LOWER_SIMPLE)==sizeof(MTK_RADIO_SUSPEND_PARAM) && sizeof(GN_LOWER_SIMPLE)==sizeof(MTK_RADIO_LNA_PARAM));
static int GnLowerSimple(GN_LOWER *L,int Index,ULONG Code,ULONG Value) {
  GN_LOWER_SIMPLE P; int Error=MNL_E_INVALID; ULONG_PTR Bytes; NTSTATUS S;
  RtlZeroMemory(&P,sizeof(P));
  if (!GnLowerHandle(L,Index,&P.Handle,NULL,NULL,&Error)) return Error;
  P.Value=Value;
  S=GnLowerSend(L,Code,&P,sizeof(P),NULL,0,MTK_RADIO_MCU_TIMEOUT_MS+GN_LOWER_MARGIN_MS,&Bytes);
  if (GnLowerResetStatus(S)) { GnLowerBreak(L,Index,P.Handle.Session); return MNL_E_RESET; }
  if (!NT_SUCCESS(S)) return S==STATUS_IO_TIMEOUT?MNL_E_TIMEOUT:MNL_E_LOWER;
  return MNL_OK;
}
static int GnLowerMnlSuspend(void *Context,uint32_t Function,int Suspend) {
  int Index=GnLowerIndex(Function);
  if (Index<0 || (Suspend!=0 && Suspend!=1)) return MNL_E_INVALID;
  return GnLowerSimple(Context,Index,IOCTL_MTK_RADIO_SET_SUSPEND,(ULONG)Suspend);
}
static int GnLowerMnlLna(void *Context,uint32_t Function,int On) {
  if (Function!=MTK_RADIO_FUNCTION_GPS_L5 || (On!=0 && On!=1)) return MNL_E_INVALID;
  return GnLowerSimple(Context,GN_LOWER_L5,IOCTL_MTK_RADIO_SET_LNA,(ULONG)On);
}
static int GnLowerMnlEmi(void *Context,uint32_t *Address) {
  GN_LOWER *L=Context; MTK_RADIO_EMI_INFO E; ULONG_PTR Bytes; NTSTATUS S;
  if (!Address) return MNL_E_INVALID;
  RtlZeroMemory(&E,sizeof(E));
  S=GnLowerSend(L,IOCTL_MTK_RADIO_EMI_INIT,NULL,0,&E,sizeof(E),MTK_RADIO_MCU_TIMEOUT_MS+GN_LOWER_MARGIN_MS,&Bytes);
  if (NT_SUCCESS(S) && (Bytes!=sizeof(E) || E.Size!=sizeof(E) || E.Status!=1 || !E.WindowBytes)) S=STATUS_DEVICE_PROTOCOL_ERROR;
  if (!NT_SUCCESS(S)) return GnLowerResetStatus(S)?MNL_E_RESET:S==STATUS_IO_TIMEOUT?MNL_E_TIMEOUT:MNL_E_LOWER;
  *Address=E.AdcCaptureAddress;
  return MNL_OK;
}
/* Stock COMBO_IOC_TRIGGER_WMT_ASSERT, named by an open GNSS session (L1
 * first). The supplier resets CONN; the reset then arrives as events. */
NTSTATUS GnLowerTriggerAssert(GN_LOWER *L) {
  MTK_RADIO_HANDLE H; int Index,Error=MNL_E_INVALID; ULONG_PTR Bytes; NTSTATUS S;
  RtlZeroMemory(&H,sizeof(H));
  for (Index=0;Index<2;Index++) if (GnLowerHandle(L,Index,&H,NULL,NULL,&Error)) break;
  if (Index==2) return STATUS_INVALID_DEVICE_STATE;
  S=GnLowerSend(L,IOCTL_MTK_RADIO_TRIGGER_ASSERT,&H,sizeof(H),NULL,0,MTK_RADIO_MCU_TIMEOUT_MS+GN_LOWER_MARGIN_MS,&Bytes);
  if (GnLowerResetStatus(S)) GnLowerBreak(L,Index,H.Session);
  return S;
}
VOID GnLowerFill(GN_LOWER *L,MNL_HOST_LOWER *O) {
  RtlZeroMemory(O,sizeof(*O));
  O->Context=L; O->Query=GnLowerMnlQuery; O->Open=GnLowerMnlOpen; O->Close=GnLowerMnlClose;
  O->Write=GnLowerMnlWrite; O->Read=GnLowerMnlRead; O->McuCommand=GnLowerMnlMcu;
  O->SetSuspend=GnLowerMnlSuspend; O->SetLna=GnLowerMnlLna; O->EmiInit=GnLowerMnlEmi;
}
