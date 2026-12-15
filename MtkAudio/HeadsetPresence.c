/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include <wdf.h>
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
