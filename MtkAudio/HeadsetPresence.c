/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include <wdf.h>
#include <wdmguid.h>
#include "HeadsetPresence.h"
#include "../MtkButtons/HeadsetRouteInterface.h"

C_ASSERT(MTK_AUDIO_JACK_OUTPUT==MTK_HEADSET_ROUTE_OUTPUT &&
         MTK_AUDIO_JACK_MIC==MTK_HEADSET_ROUTE_MIC);
static const GUID RouteDevice=MTK_HEADSET_ROUTE_DEVICE_GUID;
static const GUID RouteQuery=MTK_HEADSET_ROUTE_QUERY_GUID;

typedef struct {
  KMUTEX Lock;
  BOOLEAN Removing;
} MTK_JACK_TARGET;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MTK_JACK_TARGET,JackTarget)

static void MarkRemoving(WDFIOTARGET Target)
{
  MTK_JACK_TARGET *Context=JackTarget(Target);
  (void)KeWaitForSingleObject(&Context->Lock,Executive,KernelMode,FALSE,NULL);
  Context->Removing=TRUE;
  (void)KeReleaseMutex(&Context->Lock,FALSE);
}
static NTSTATUS JackQueryRemove(WDFIOTARGET Target)
{
  MarkRemoving(Target);
  WdfIoTargetCloseForQueryRemove(Target);
  return STATUS_SUCCESS;
}
static VOID JackRemoved(WDFIOTARGET Target)
{
  MarkRemoving(Target);
  WdfIoTargetClose(Target);
}
/* Each poll opens a fresh target. The next poll rediscovers it when a
 * removal is cancelled, without carrying an interface across the query. */
static VOID JackRemoveCancelled(WDFIOTARGET Target)
{
  JackRemoved(Target);
}

static NTSTATUS QueryOnSystemThread(WDFDEVICE Parent,MTK_AUDIO_JACK_STATE *State)
{
  MTK_HEADSET_ROUTE_STATE Reply={sizeof(Reply),0,0,0};
  PWSTR Paths=NULL;
  NTSTATUS S=IoGetDeviceInterfaces((LPGUID)&RouteDevice,NULL,0,&Paths);
  if (S!=STATUS_SUCCESS) return S;
  if (!Paths) return STATUS_DEVICE_DATA_ERROR;
  UNICODE_STRING Path;
  RtlInitUnicodeString(&Path,Paths);
  if (!Path.Length || Paths[Path.Length/sizeof(WCHAR)+1]) {
    ExFreePool(Paths);
    return Path.Length?STATUS_DEVICE_CONFIGURATION_ERROR:STATUS_SUCCESS;
  }

  WDF_OBJECT_ATTRIBUTES Attributes;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes,MTK_JACK_TARGET);
  WDFIOTARGET Target=NULL;
  S=WdfIoTargetCreate(Parent,&Attributes,&Target);
  if (S==STATUS_SUCCESS) {
    MTK_JACK_TARGET *Context=JackTarget(Target);
    KeInitializeMutex(&Context->Lock,0);
    WDF_IO_TARGET_OPEN_PARAMS Open;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&Path,FILE_READ_ATTRIBUTES);
    Open.ShareAccess=FILE_SHARE_READ|FILE_SHARE_WRITE;
    Open.EvtIoTargetQueryRemove=JackQueryRemove;
    Open.EvtIoTargetRemoveComplete=JackRemoved;
    Open.EvtIoTargetRemoveCanceled=JackRemoveCancelled;
    S=WdfIoTargetOpen(Target,&Open);
    if (S==STATUS_SUCCESS) {
      MTK_HEADSET_ROUTE_INTERFACE Route={0};
      S=WdfIoTargetQueryForInterface(Target,&RouteQuery,&Route.Header,sizeof(Route),
                                     MTK_HEADSET_ROUTE_VERSION,NULL);
      if (S==STATUS_SUCCESS) {
        (void)KeWaitForSingleObject(&Context->Lock,Executive,KernelMode,FALSE,NULL);
        if (Context->Removing) S=STATUS_DEVICE_NOT_READY;
        else if (Route.Header.Size==sizeof(Route) && Route.Header.Version==MTK_HEADSET_ROUTE_VERSION &&
                 Route.Header.Context && Route.Header.InterfaceDereference && Route.Query)
          S=Route.Query(Route.Header.Context,&Reply);
        else S=STATUS_DEVICE_DATA_ERROR;
        if (Route.Header.InterfaceDereference) Route.Header.InterfaceDereference(Route.Header.Context);
        (void)KeReleaseMutex(&Context->Lock,FALSE);
      }
    }
    WdfObjectDelete(Target);
  }
  ExFreePool(Paths);

  if (S==STATUS_SUCCESS) {
    if (Reply.Size!=sizeof(Reply) || Reply.Reserved ||
        (Reply.Flags&~(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC)) ||
        (Reply.Flags && (!(Reply.Flags&MTK_HEADSET_ROUTE_OUTPUT) || !Reply.Sequence)))
      return STATUS_DEVICE_DATA_ERROR;
    State->Sequence=Reply.Sequence;
    State->Flags=Reply.Flags;
  }
  return S;
}

typedef struct {
  WDFDEVICE Parent;
  MTK_AUDIO_JACK_STATE State;
  NTSTATUS Result;
  KEVENT Complete;
} MTK_JACK_REQUEST;

static VOID JackQueryWork(PDEVICE_OBJECT Device,PVOID Context)
{
  MTK_JACK_REQUEST *Request=Context;
  UNREFERENCED_PARAMETER(Device);
  Request->Result=QueryOnSystemThread(Request->Parent,&Request->State);
  KeSetEvent(&Request->Complete,IO_NO_INCREMENT,FALSE);
}

NTSTATUS MtkAudioHeadsetQuery(MTK_AUDIO_AMPLIFIERS *Amplifiers,MTK_AUDIO_JACK_STATE *State)
{
  if (!State || KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  State->Flags=State->Sequence=0;
  WDFDEVICE Parent=(WDFDEVICE)MtkAudioAmplifiersFrameworkDevice(Amplifiers);
  if (!Parent) return STATUS_DEVICE_NOT_READY;
  if (PsIsSystemThread(PsGetCurrentThread())) return QueryOnSystemThread(Parent,State);

  /* IoGetDeviceInterfaces needs a system-thread context. Render state
     changes can be dispatched on the client's thread. */
  PIO_WORKITEM Work=IoAllocateWorkItem(WdfDeviceWdmGetDeviceObject(Parent));
  if (!Work) return STATUS_INSUFFICIENT_RESOURCES;
  MTK_JACK_REQUEST Request={0};
  Request.Parent=Parent;
  KeInitializeEvent(&Request.Complete,NotificationEvent,FALSE);
  IoQueueWorkItem(Work,JackQueryWork,DelayedWorkQueue,&Request);
  (void)KeWaitForSingleObject(&Request.Complete,Executive,KernelMode,FALSE,NULL);
  IoFreeWorkItem(Work);
  *State=Request.State;
  return Request.Result;
}

#define JACK_WATCH_TAG 0x574a544du

static const GUID RouteNotifyQuery=MTK_HEADSET_ROUTE_NOTIFY_QUERY_GUID;

struct _MTK_AUDIO_JACK_MONITOR {
  WDFDEVICE Parent;
  void (*Signal)(void *);
  void *SignalContext;
  PVOID Notification;
  WDFIOTARGET Target;
  KSPIN_LOCK TargetsLock;
  KEVENT TargetsDrained;
  ULONG TargetCount;
  volatile LONG Closing,Rescan;
};

typedef struct {
  MTK_AUDIO_JACK_MONITOR *Monitor;
  UNICODE_STRING Path;
  KMUTEX Lock; // protects subscription and its provider reference
  MTK_HEADSET_ROUTE_NOTIFY_INTERFACE Interface;
  ULONGLONG Token;
  BOOLEAN Subscribed,Counted;
  volatile LONG Blocked,Gone;
  DECLSPEC_ALIGN(8) volatile LONG64 Snapshot;
} MTK_JACK_WATCH_TARGET;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MTK_JACK_WATCH_TARGET,JackWatchTarget)

static VOID JackRescan(MTK_AUDIO_JACK_MONITOR *M)
{
  if (!InterlockedCompareExchange(&M->Closing,0,0)) {
    InterlockedExchange(&M->Rescan,1);
    M->Signal(M->SignalContext);
  }
}

/* Called from the provider under its wait lock. Only atomics and a worker
 * signal are needed. A stale provider has no access to a new target's state. */
static VOID NTAPI JackChanged(PVOID Context,const MTK_HEADSET_ROUTE_STATE *State)
{
  MTK_JACK_WATCH_TARGET *T=Context;
  MTK_AUDIO_JACK_MONITOR *M=T->Monitor;
  if (State && State->Size==sizeof(*State) && !State->Reserved &&
      !(State->Flags&~(MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC)) &&
      (!State->Flags || (State->Sequence && (State->Flags&MTK_HEADSET_ROUTE_OUTPUT))) &&
      !InterlockedCompareExchange(&T->Blocked,0,0) &&
      !InterlockedCompareExchange(&M->Closing,0,0)) {
    LONG64 Old=InterlockedCompareExchange64(&T->Snapshot,0,0);
    const LONG64 New=(LONG64)(((ULONGLONG)State->Sequence<<32)|State->Flags);
    for (;;) {
      ULONG Previous=(ULONG)((ULONGLONG)Old>>32);
      if (Old==New || (Previous && (!State->Sequence ||
          (LONG)(State->Sequence-Previous)<=0))) return;
      LONG64 Seen=InterlockedCompareExchange64(&T->Snapshot,New,Old);
      if (Seen==Old) break;
      Old=Seen;
    }
    M->Signal(M->SignalContext);
  }
}

static NTSTATUS NTAPI JackInterfaceChanged(PVOID Data,PVOID Context)
{
  PDEVICE_INTERFACE_CHANGE_NOTIFICATION N=Data;
  if (N && RtlEqualMemory(&N->InterfaceClassGuid,&RouteDevice,sizeof(GUID)) &&
      (RtlEqualMemory(&N->Event,&GUID_DEVICE_INTERFACE_ARRIVAL,sizeof(GUID)) ||
       RtlEqualMemory(&N->Event,&GUID_DEVICE_INTERFACE_REMOVAL,sizeof(GUID))))
    JackRescan(Context);
  return STATUS_SUCCESS;
}

/* The target lock serializes both provider operations. Subscription callbacks
 * use no target lock, and WDF open, query, close and delete run outside it. */
static NTSTATUS JackSubscribe(WDFIOTARGET Target)
{
  MTK_JACK_WATCH_TARGET *T=JackWatchTarget(Target);
  MTK_HEADSET_ROUTE_NOTIFY_INTERFACE I={0};
  MTK_HEADSET_ROUTE_STATE State={sizeof(State),0,0,0};
  ULONGLONG Token=0;

  NTSTATUS S=WdfIoTargetQueryForInterface(Target,&RouteNotifyQuery,&I.Header,
                      sizeof(I),MTK_HEADSET_ROUTE_NOTIFY_VERSION,NULL);
  if (!NT_SUCCESS(S)) return S;
  (void)KeWaitForSingleObject(&T->Lock,Executive,KernelMode,FALSE,NULL);
  if (T->Subscribed || T->Blocked || T->Monitor->Closing) {
    S=STATUS_DEVICE_NOT_READY;
  } else if (I.Header.Size!=sizeof(I) ||
      I.Header.Version!=MTK_HEADSET_ROUTE_NOTIFY_VERSION || !I.Header.Context ||
      !I.Header.InterfaceDereference || !I.Subscribe || !I.Unsubscribe) {
    S=STATUS_DEVICE_DATA_ERROR;
  } else {
    S=I.Subscribe(I.Header.Context,JackChanged,T,&Token,&State);
    if (NT_SUCCESS(S)) {
      T->Interface=I;T->Token=Token;T->Subscribed=TRUE;
      JackChanged(T,&State);
      I.Header.InterfaceDereference=NULL;
    }
  }
  if (I.Header.InterfaceDereference) I.Header.InterfaceDereference(I.Header.Context);
  (void)KeReleaseMutex(&T->Lock,FALSE);
  return S;
}

static NTSTATUS JackUnsubscribe(MTK_JACK_WATCH_TARGET *T)
{
  NTSTATUS S=STATUS_SUCCESS;
  (void)KeWaitForSingleObject(&T->Lock,Executive,KernelMode,FALSE,NULL);
  const LONG Previous=InterlockedExchange(&T->Blocked,1);
  if (T->Subscribed) {
    MTK_HEADSET_ROUTE_NOTIFY_INTERFACE *I=&T->Interface;
    S=I->Unsubscribe(I->Header.Context,T->Token);
    if (S==STATUS_SUCCESS) {
      I->Header.InterfaceDereference(I->Header.Context);
      T->Subscribed=FALSE;
      T->Token=0;
    } else {
      InterlockedExchange(&T->Blocked,Previous);
    }
  }
  if (S==STATUS_SUCCESS) InterlockedExchange64(&T->Snapshot,0);
  (void)KeReleaseMutex(&T->Lock,FALSE);
  return S;
}

static NTSTATUS JackWatchQueryRemove(WDFIOTARGET Target)
{
  MTK_JACK_WATCH_TARGET *T=JackWatchTarget(Target);
  NTSTATUS S=JackUnsubscribe(T);
  if (S!=STATUS_SUCCESS) return S;
  WdfIoTargetCloseForQueryRemove(Target);
  JackRescan(T->Monitor);
  return STATUS_SUCCESS;
}

static VOID JackWatchRemoved(WDFIOTARGET Target)
{
  MTK_JACK_WATCH_TARGET *T=JackWatchTarget(Target);
  if (JackUnsubscribe(T)==STATUS_SUCCESS) {
    WdfIoTargetClose(Target);
    InterlockedExchange(&T->Gone,1);
    JackRescan(T->Monitor);
  }
}

static VOID JackWatchRemoveCancelled(WDFIOTARGET Target)
{
  MTK_JACK_WATCH_TARGET *T=JackWatchTarget(Target);
  if (!InterlockedCompareExchange(&T->Monitor->Closing,0,0)) {
    WDF_IO_TARGET_OPEN_PARAMS Open;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_REOPEN(&Open);
    NTSTATUS S=WdfIoTargetOpen(Target,&Open);
    if (S==STATUS_SUCCESS) {
      InterlockedExchange(&T->Blocked,0);
      S=JackSubscribe(Target);
    }
    if (S!=STATUS_SUCCESS) JackWatchRemoved(Target);
    JackRescan(T->Monitor);
  }
}

static VOID JackWatchTargetDestroyed(WDFOBJECT Object)
{
  MTK_JACK_WATCH_TARGET *T=JackWatchTarget((WDFIOTARGET)Object);
  if (T->Path.Buffer) ExFreePoolWithTag(T->Path.Buffer,JACK_WATCH_TAG);
  if (T->Counted) {
    MTK_AUDIO_JACK_MONITOR *M=T->Monitor;
    KIRQL Irql;
    KeAcquireSpinLock(&M->TargetsLock,&Irql);
    if (!--M->TargetCount) KeSetEvent(&M->TargetsDrained,IO_NO_INCREMENT,FALSE);
    KeReleaseSpinLock(&M->TargetsLock,Irql);
  }
}

static NTSTATUS JackForgetTarget(MTK_AUDIO_JACK_MONITOR *M)
{
  WDFIOTARGET Target=M->Target;
  if (!Target) return STATUS_SUCCESS;
  NTSTATUS S=JackUnsubscribe(JackWatchTarget(Target));
  if (S!=STATUS_SUCCESS) return S;
  M->Target=NULL;
  WdfIoTargetClose(Target);
  WdfObjectDelete(Target);
  return STATUS_SUCCESS;
}

static VOID JackConnect(MTK_AUDIO_JACK_MONITOR *M,const UNICODE_STRING *Path)
{
  WDF_OBJECT_ATTRIBUTES Attr;
  WDFIOTARGET Target=NULL;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr,MTK_JACK_WATCH_TARGET);
  Attr.EvtDestroyCallback=JackWatchTargetDestroyed;
  NTSTATUS S=WdfIoTargetCreate(M->Parent,&Attr,&Target);
  if (S!=STATUS_SUCCESS) return;

  MTK_JACK_WATCH_TARGET *T=JackWatchTarget(Target);
  T->Monitor=M;
  KeInitializeMutex(&T->Lock,0);
  KIRQL Irql;
  KeAcquireSpinLock(&M->TargetsLock,&Irql);
  if (++M->TargetCount==1) KeClearEvent(&M->TargetsDrained);
  T->Counted=TRUE;
  KeReleaseSpinLock(&M->TargetsLock,Irql);

  T->Path.Buffer=ExAllocatePool2(POOL_FLAG_NON_PAGED,
                    Path->Length+sizeof(WCHAR),JACK_WATCH_TAG);
  if (!T->Path.Buffer) {WdfObjectDelete(Target);return;}
  T->Path.Length=Path->Length;
  T->Path.MaximumLength=(USHORT)(Path->Length+sizeof(WCHAR));
  RtlCopyMemory(T->Path.Buffer,Path->Buffer,Path->Length);
  T->Path.Buffer[Path->Length/sizeof(WCHAR)]=L'\0';
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&T->Path,FILE_READ_ATTRIBUTES);
  Open.ShareAccess=FILE_SHARE_READ|FILE_SHARE_WRITE;
  Open.EvtIoTargetQueryRemove=JackWatchQueryRemove;
  Open.EvtIoTargetRemoveComplete=JackWatchRemoved;
  Open.EvtIoTargetRemoveCanceled=JackWatchRemoveCancelled;
  M->Target=Target;
  S=WdfIoTargetOpen(Target,&Open);
  if (S==STATUS_SUCCESS) S=JackSubscribe(Target);
  if (S!=STATUS_SUCCESS &&
      (!InterlockedCompareExchange(&T->Blocked,0,0) ||
        InterlockedCompareExchange(&T->Gone,0,0)))
    (void)JackForgetTarget(M);
}

static VOID JackDiscover(MTK_AUDIO_JACK_MONITOR *M)
{
  PWSTR Paths=NULL;
  if (IoGetDeviceInterfaces((LPGUID)&RouteDevice,NULL,0,&Paths)!=STATUS_SUCCESS ||
      !Paths) return;
  UNICODE_STRING Path;
  RtlInitUnicodeString(&Path,Paths);
  BOOLEAN Unique=Path.Length && Path.Length<=MAXUSHORT-sizeof(WCHAR) &&
                  !Paths[Path.Length/sizeof(WCHAR)+1];
  if (M->Target) {
    MTK_JACK_WATCH_TARGET *T=JackWatchTarget(M->Target);
    if (T->Gone || !Unique || !RtlEqualUnicodeString(&T->Path,&Path,TRUE))
      (void)JackForgetTarget(M);
  }
  if (!M->Target && Unique) JackConnect(M,&Path);
  ExFreePool(Paths);
}

NTSTATUS MtkAudioJackMonitorOpen(MTK_AUDIO_AMPLIFIERS *Amplifiers,
  PDEVICE_OBJECT DeviceObject,void (*Signal)(void *),void *SignalContext,
  MTK_AUDIO_JACK_MONITOR **Out)
{
  if (!Out || !DeviceObject || !Signal || KeGetCurrentIrql()!=PASSIVE_LEVEL)
    return STATUS_INVALID_PARAMETER;
  *Out=NULL;
  WDFDEVICE Parent=(WDFDEVICE)MtkAudioAmplifiersFrameworkDevice(Amplifiers);
  if (!Parent) return STATUS_DEVICE_NOT_READY;
  MTK_AUDIO_JACK_MONITOR *M=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*M),JACK_WATCH_TAG);
  if (!M) return STATUS_INSUFFICIENT_RESOURCES;
  M->Parent=Parent;M->Signal=Signal;M->SignalContext=SignalContext;M->Rescan=1;
  KeInitializeSpinLock(&M->TargetsLock);
  KeInitializeEvent(&M->TargetsDrained,NotificationEvent,TRUE);
  NTSTATUS S=IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
    PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,(PVOID)&RouteDevice,
    DeviceObject->DriverObject,JackInterfaceChanged,M,&M->Notification);
  if (S!=STATUS_SUCCESS) {ExFreePoolWithTag(M,JACK_WATCH_TAG);return S;}
  *Out=M;
  return STATUS_SUCCESS;
}

void MtkAudioJackMonitorRead(MTK_AUDIO_JACK_MONITOR *M,MTK_AUDIO_JACK_STATE *State)
{
  if (!State) return;
  State->Flags=State->Sequence=0;
  if (!M || InterlockedCompareExchange(&M->Closing,0,0)) return;
  if (InterlockedExchange(&M->Rescan,0)) JackDiscover(M);
  if (M->Target) {
    MTK_JACK_WATCH_TARGET *T=JackWatchTarget(M->Target);
    LONG64 Bits=InterlockedCompareExchange64(&T->Snapshot,0,0);
    if (!InterlockedCompareExchange(&T->Blocked,0,0)) {
      State->Flags=(ULONG)Bits;
      State->Sequence=(ULONG)((ULONGLONG)Bits>>32);
    }
  }
}

NTSTATUS MtkAudioJackMonitorClose(MTK_AUDIO_JACK_MONITOR *M)
{
  if (!M) return STATUS_SUCCESS;
  InterlockedExchange(&M->Closing,1);
  if (M->Notification) {
    NTSTATUS S=IoUnregisterPlugPlayNotificationEx(M->Notification);
    if (S!=STATUS_SUCCESS) return S;
    M->Notification=NULL;
  }
  NTSTATUS S=JackForgetTarget(M);
  if (S!=STATUS_SUCCESS) return S;
  (void)KeWaitForSingleObject(&M->TargetsDrained,Executive,KernelMode,FALSE,NULL);
  KIRQL Irql;
  KeAcquireSpinLock(&M->TargetsLock,&Irql);
  KeReleaseSpinLock(&M->TargetsLock,Irql);
  ExFreePoolWithTag(M,JACK_WATCH_TAG);
  return STATUS_SUCCESS;
}
