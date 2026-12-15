/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include <wdf.h>
#include <initguid.h>

static void *ContextFor(WDFOBJECT);
#undef WDF_DECLARE_CONTEXT_TYPE_WITH_NAME
#define WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(Type,Name) \
 static Type *Name(WDFOBJECT Object){return (Type *)ContextFor(Object);}
#undef WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE
#define WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(A,Type) \
 do {WDF_OBJECT_ATTRIBUTES_INIT(A);(A)->ContextSizeOverride=sizeof(Type);} while (0)
#undef KeGetCurrentIrql
#define KeGetCurrentIrql TestIrql
#define KeInitializeMutex TestInitMutex
#define KeReleaseMutex TestReleaseMutex
#define KeInitializeEvent TestInitEvent
#define KeWaitForSingleObject TestWait
#define KeSetEvent TestSetEvent
#define KeClearEvent TestClearEvent
#undef KeInitializeSpinLock
#define KeInitializeSpinLock TestInitSpin
#undef KeAcquireSpinLock
#define KeAcquireSpinLock TestAcquireSpin
#undef KeReleaseSpinLock
#define KeReleaseSpinLock TestReleaseSpin
#define IoRegisterPlugPlayNotification TestRegisterPnp
#define IoUnregisterPlugPlayNotificationEx TestUnregisterPnp
#define IoGetDeviceInterfaces TestInterfaces
#define WdfDeviceWdmGetDeviceObject TestWdmDevice
#define WdfIoTargetCreate TestCreateTarget
#define WdfIoTargetOpen TestOpenTarget
#define WdfIoTargetQueryForInterface TestQuery
#define WdfIoTargetCloseForQueryRemove TestCloseForRemoval
#define WdfIoTargetClose TestCloseTarget
#define WdfObjectDelete TestDeleteTarget
#define ExAllocatePool2 TestAllocate
#undef ExFreePool
#define ExFreePool TestFree
#define ExFreePoolWithTag TestFreeTagged
#undef RtlEqualMemory
#define RtlEqualMemory TestEqualMemory
#undef RtlCopyMemory
#define RtlCopyMemory TestCopy
#undef RtlZeroMemory
#define RtlZeroMemory TestZero
#define RtlInitUnicodeString TestInitUnicode
#define RtlEqualUnicodeString TestEqualUnicode

static PDEVICE_OBJECT TestWdmDevice(WDFDEVICE);
static BOOLEAN TestEqualMemory(const void *,const void *,SIZE_T);
static void TestCopy(void *,const void *,SIZE_T);
static void TestZero(void *,SIZE_T);
static void TestInitUnicode(PUNICODE_STRING,PCWSTR);
static BOOLEAN TestEqualUnicode(PCUNICODE_STRING,PCUNICODE_STRING,BOOLEAN);
static KIRQL TestIrql(void);
static void TestInitMutex(PKMUTEX,ULONG);
static LONG TestReleaseMutex(PKMUTEX,BOOLEAN);
static void TestInitEvent(PKEVENT,EVENT_TYPE,BOOLEAN);
static NTSTATUS TestWait(PVOID,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER);
static LONG TestSetEvent(PKEVENT,KPRIORITY,BOOLEAN);
static void TestClearEvent(PKEVENT);
static void TestInitSpin(PKSPIN_LOCK);
static void TestAcquireSpin(PKSPIN_LOCK,PKIRQL);
static void TestReleaseSpin(PKSPIN_LOCK,KIRQL);
static NTSTATUS TestRegisterPnp(IO_NOTIFICATION_EVENT_CATEGORY,ULONG,PVOID,PDRIVER_OBJECT,
                              PDRIVER_NOTIFICATION_CALLBACK_ROUTINE,PVOID,PVOID *);
static NTSTATUS TestUnregisterPnp(PVOID);
static NTSTATUS TestInterfaces(const GUID *,PDEVICE_OBJECT,ULONG,PWSTR *);
static NTSTATUS TestCreateTarget(WDFDEVICE,PWDF_OBJECT_ATTRIBUTES,WDFIOTARGET *);
static NTSTATUS TestOpenTarget(WDFIOTARGET,PWDF_IO_TARGET_OPEN_PARAMS);
static NTSTATUS TestQuery(WDFIOTARGET,const GUID *,PINTERFACE,USHORT,USHORT,PVOID);
static void TestCloseForRemoval(WDFIOTARGET);
static void TestCloseTarget(WDFIOTARGET);
static void TestDeleteTarget(WDFOBJECT);
static void *TestAllocate(POOL_FLAGS,SIZE_T,ULONG);
static void TestFree(PVOID);
static void TestFreeTagged(PVOID,ULONG);
#include "HeadsetPresence.c"

static ULONG Failure,Signals,Queries,Subscribes,Unsubscribes,Refs,Opens,Reopens,Closes,Deletes;
#define CHECK(E) do {if(!(E)&&!Failure) Failure=__LINE__;} while(0)

static DEVICE_OBJECT Device;
static DRIVER_OBJECT Driver;
static PDRIVER_NOTIFICATION_CALLBACK_ROUTINE Pnp;
static PVOID PnpContext;

static WCHAR Links[]={L'A',0,0,0,0};
static ULONG ActiveInterfaces;
static BOOLEAN TargetOpen,QueryClosed,HaveTarget,RejectUnsubscribe;
static WDF_IO_TARGET_OPEN_PARAMS SavedOpen;
static MTK_JACK_WATCH_TARGET TargetContext;
static PFN_WDF_OBJECT_CONTEXT_DESTROY Destroy;
static MTK_HEADSET_ROUTE_CHANGED Changed;
static PVOID ChangedContext;
static ULONGLONG ActiveToken;
static MTK_HEADSET_ROUTE_STATE Initial={sizeof(Initial),1,0,0};
static UCHAR SyncObjects;

DECLSPEC_ALIGN(16) static UCHAR Memory[4][544];
static ULONG Dummy;
static BOOLEAN Allocated[4];
static void *ContextFor(WDFOBJECT O) {CHECK(O==(WDFOBJECT)&TargetContext);return &TargetContext;}
static KIRQL TestIrql(void) {return PASSIVE_LEVEL;}
static PDEVICE_OBJECT TestWdmDevice(WDFDEVICE D) {CHECK(D==(WDFDEVICE)&Device);return &Device;}
static BOOLEAN TestEqualMemory(const void *X,const void *Y,SIZE_T Count) {
  const UCHAR *A=X,*B=Y;
  for(SIZE_T N=0;N<Count;++N)if(A[N]!=B[N])return FALSE;
  return TRUE;
}
static void TestCopy(void *X,const void *Y,SIZE_T Count) {
  volatile UCHAR *A=X;const UCHAR *B=Y;
  for(SIZE_T N=0;N<Count;++N)A[N]=B[N];
}
static void TestZero(void *X,SIZE_T Count) {
  volatile UCHAR *A=X;
  for(SIZE_T N=0;N<Count;++N)A[N]=0;
}
static void TestInitUnicode(PUNICODE_STRING S,PCWSTR Buffer) {
  USHORT Length=0;
  while(Buffer[Length])++Length;
  S->Buffer=(PWSTR)Buffer;S->Length=(USHORT)(Length*sizeof(WCHAR));
  S->MaximumLength=(USHORT)(S->Length+sizeof(WCHAR));
}
static BOOLEAN TestEqualUnicode(PCUNICODE_STRING A,PCUNICODE_STRING B,BOOLEAN IgnoreCase) {
  CHECK(IgnoreCase);
  return A->Length==B->Length && TestEqualMemory(A->Buffer,B->Buffer,A->Length);
}
static void TestInitMutex(PKMUTEX M,ULONG Level) {UNREFERENCED_PARAMETER(Level);RtlZeroMemory(M,sizeof(*M));M->Header.Type=2;}
static LONG TestReleaseMutex(PKMUTEX M,BOOLEAN Wait) {CHECK(M->Header.Type==2&&M->Header.SignalState==-1&&!Wait);M->Header.SignalState=0;return 0;}
static void TestInitEvent(PKEVENT E,EVENT_TYPE Type,BOOLEAN Set) {CHECK(Type==NotificationEvent);E->Header.Type=0;E->Header.SignalState=Set;}
static NTSTATUS TestWait(PVOID O,KWAIT_REASON Why,KPROCESSOR_MODE Mode,BOOLEAN Alert,PLARGE_INTEGER Timeout) {
  PDISPATCHER_HEADER H=O;
  CHECK(Why==Executive&&Mode==KernelMode&&!Alert&&!Timeout);
  if(H->Type==2) {CHECK(!H->SignalState);H->SignalState=-1;}
  else CHECK(H->SignalState==1);
  return STATUS_SUCCESS;
}
static LONG TestSetEvent(PKEVENT E,KPRIORITY Increment,BOOLEAN Wait) {
  CHECK(!Increment&&!Wait);E->Header.SignalState=1;return 0;
}
static void TestClearEvent(PKEVENT E) {E->Header.SignalState=0;}
static void TestInitSpin(PKSPIN_LOCK L) {*L=0;}
static void TestAcquireSpin(PKSPIN_LOCK L,PKIRQL Old) {CHECK(!*L);*L=1;*Old=0;}
static void TestReleaseSpin(PKSPIN_LOCK L,KIRQL Old) {CHECK(*L==1&&!Old);*L=0;}

static void *TestAllocate(POOL_FLAGS Flags,SIZE_T Bytes,ULONG Tag) {
  CHECK(Flags==POOL_FLAG_NON_PAGED&&Bytes<=sizeof(Memory[0])&&Tag==JACK_WATCH_TAG);
  for(ULONG I=0;I<RTL_NUMBER_OF(Memory);I++) if(!Allocated[I]) {
    Allocated[I]=TRUE;RtlZeroMemory(Memory[I],sizeof(Memory[I]));return Memory[I];
  }
  CHECK(FALSE);return NULL;
}
static void TestFree(PVOID P) {
  if(P==Links)return;
  for(ULONG I=0;I<RTL_NUMBER_OF(Memory);I++) if(P==Memory[I]) {
    CHECK(Allocated[I]);Allocated[I]=FALSE;return;
  }
  CHECK(FALSE);
}
static void TestFreeTagged(PVOID P,ULONG Tag){CHECK(Tag==JACK_WATCH_TAG);TestFree(P);}
void *MtkAudioAmplifiersFrameworkDevice(MTK_AUDIO_AMPLIFIERS *A) {
  CHECK(A==(MTK_AUDIO_AMPLIFIERS *)&Dummy);return &Device;
}
static NTSTATUS TestRegisterPnp(IO_NOTIFICATION_EVENT_CATEGORY Category,ULONG Flags,PVOID Class,
    PDRIVER_OBJECT D,PDRIVER_NOTIFICATION_CALLBACK_ROUTINE Callback,PVOID Context,PVOID *Cookie) {
  CHECK(Category==EventCategoryDeviceInterfaceChange&&
        Flags==PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES&&
        RtlEqualMemory(Class,&RouteDevice,sizeof(GUID))&&D==&Driver&&!Pnp);
  Pnp=Callback;PnpContext=Context;*Cookie=&SyncObjects;return STATUS_SUCCESS;
}
static NTSTATUS TestUnregisterPnp(PVOID Cookie) {
  CHECK(Cookie==&SyncObjects&&Pnp);Pnp=NULL;return STATUS_SUCCESS;
}
static NTSTATUS TestInterfaces(const GUID *Class,PDEVICE_OBJECT D,ULONG Flags,PWSTR *Out) {
  CHECK(RtlEqualMemory(Class,&RouteDevice,sizeof(GUID))&&!D&&!Flags);
  Links[0]=ActiveInterfaces?L'A':0;Links[2]=ActiveInterfaces>1?L'B':0;
  *Out=Links;return STATUS_SUCCESS;
}
static void Notice(const GUID *Event) {
  DEVICE_INTERFACE_CHANGE_NOTIFICATION N={0};
  UNICODE_STRING Path;
  RtlInitUnicodeString(&Path,L"A");
  N.Event=*Event;N.InterfaceClassGuid=RouteDevice;N.SymbolicLinkName=&Path;
  CHECK(Pnp);if(Pnp)CHECK(Pnp(&N,PnpContext)==STATUS_SUCCESS);
}
static NTSTATUS TestCreateTarget(WDFDEVICE Parent,PWDF_OBJECT_ATTRIBUTES A,WDFIOTARGET *Out) {
  CHECK(Parent==(WDFDEVICE)&Device&&A->ContextSizeOverride==sizeof(TargetContext)&&
        A->EvtDestroyCallback&&!HaveTarget);
  RtlZeroMemory(&TargetContext,sizeof(TargetContext));
  Destroy=A->EvtDestroyCallback;HaveTarget=TRUE;*Out=(WDFIOTARGET)&TargetContext;return STATUS_SUCCESS;
}
static NTSTATUS TestOpenTarget(WDFIOTARGET T,PWDF_IO_TARGET_OPEN_PARAMS P) {
  CHECK(T==(WDFIOTARGET)&TargetContext&&HaveTarget&&!TargetOpen);
  if(P->Type==WdfIoTargetOpenReopen){CHECK(QueryClosed);QueryClosed=FALSE;Reopens++;}
  else {
    CHECK(P->Type==WdfIoTargetOpenByName&&P->TargetDeviceName.Length==sizeof(WCHAR)&&
          P->TargetDeviceName.Buffer[0]==L'A'&&P->EvtIoTargetQueryRemove&&
          P->EvtIoTargetRemoveComplete&&P->EvtIoTargetRemoveCanceled);
    SavedOpen=*P;Opens++;
  }
  TargetOpen=TRUE;return STATUS_SUCCESS;
}
static NTSTATUS NTAPI Subscribe(PVOID Context,MTK_HEADSET_ROUTE_CHANGED C,PVOID User,
                                PULONGLONG Token,MTK_HEADSET_ROUTE_STATE *State) {
  CHECK(Context==&Dummy&&C&&User==&TargetContext&&!Changed&&Refs==1&&
        State->Size==sizeof(*State)&&!State->Reserved&&TargetOpen);
  Changed=C;ChangedContext=User;*Token=ActiveToken=++Subscribes;*State=Initial;
  return STATUS_SUCCESS;
}
static NTSTATUS NTAPI Unsubscribe(PVOID Context,ULONGLONG Token) {
  CHECK(Context==&Dummy&&Token==ActiveToken&&Changed&&Refs==1);
  if(RejectUnsubscribe)return STATUS_DEVICE_BUSY;
  ++Unsubscribes;Changed=NULL;ChangedContext=NULL;ActiveToken=0;return STATUS_SUCCESS;
}
static void NTAPI Dereference(PVOID Context){CHECK(Context==&Dummy&&Refs==1&&!Changed);--Refs;}
static NTSTATUS TestQuery(WDFIOTARGET T,const GUID *Id,PINTERFACE I,USHORT Size,USHORT Version,PVOID Extra) {
  CHECK(T==(WDFIOTARGET)&TargetContext&&TargetOpen&&RtlEqualMemory(Id,&RouteNotifyQuery,sizeof(GUID))&&
        Size==sizeof(MTK_HEADSET_ROUTE_NOTIFY_INTERFACE)&&Version==MTK_HEADSET_ROUTE_NOTIFY_VERSION&&!Extra&&!Refs);
  MTK_HEADSET_ROUTE_NOTIFY_INTERFACE Notify={0};
  Notify.Header.Size=sizeof(Notify);Notify.Header.Version=Version;Notify.Header.Context=&Dummy;
  Notify.Header.InterfaceDereference=Dereference;Notify.Subscribe=Subscribe;Notify.Unsubscribe=Unsubscribe;
  TestCopy(I,&Notify,sizeof(Notify));++Refs;++Queries;return STATUS_SUCCESS;
}
static void TestCloseForRemoval(WDFIOTARGET T) {
  CHECK(T==(WDFIOTARGET)&TargetContext&&TargetOpen&&!Refs&&!Changed);
  TargetOpen=FALSE;QueryClosed=TRUE;
}
static void TestCloseTarget(WDFIOTARGET T) {
  CHECK(T==(WDFIOTARGET)&TargetContext&&!Refs&&!Changed);
  TargetOpen=QueryClosed=FALSE;++Closes;
}
static void TestDeleteTarget(WDFOBJECT O) {
  CHECK(O==(WDFOBJECT)&TargetContext&&HaveTarget&&!TargetOpen&&!QueryClosed&&!Refs&&!Changed);
  HaveTarget=FALSE;++Deletes;
  Destroy(O);
}
static void Signal(void *Context){CHECK(Context==&Dummy);++Signals;}
static void Deliver(ULONG Sequence,ULONG Flags) {
  MTK_HEADSET_ROUTE_STATE State={sizeof(State),Sequence,Flags,0};
  CHECK(Changed);if(Changed)Changed(ChangedContext,&State);
}

int TestMain(void)
{
  MTK_AUDIO_JACK_MONITOR *Monitor;
  MTK_AUDIO_JACK_STATE State;
  Device.DriverObject=&Driver;
  CHECK(MtkAudioJackMonitorOpen((MTK_AUDIO_AMPLIFIERS *)&Dummy,&Device,Signal,&Dummy,&Monitor)==STATUS_SUCCESS);
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(!State.Flags&&!HaveTarget);
  ActiveInterfaces=1;
  Notice(&GUID_DEVICE_INTERFACE_ARRIVAL);
  CHECK(!HaveTarget&&Signals==1); // PnP callback only woke the system thread
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(Queries==1&&Subscribes==1&&!State.Flags);
  Deliver(2,MTK_HEADSET_ROUTE_OUTPUT);
  Deliver(3,MTK_HEADSET_ROUTE_OUTPUT|MTK_HEADSET_ROUTE_MIC);
  Deliver(2,0); // stale publication
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(State.Flags==3&&State.Sequence==3&&Queries==1);
  CHECK(SavedOpen.EvtIoTargetQueryRemove((WDFIOTARGET)&TargetContext)==STATUS_SUCCESS);
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(!State.Flags&&QueryClosed&&Unsubscribes==1);
  Initial.Sequence=4;Initial.Flags=1;
  SavedOpen.EvtIoTargetRemoveCanceled((WDFIOTARGET)&TargetContext);
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(State.Flags==1&&Queries==2&&Reopens==1);
  ActiveInterfaces=2;
  Notice(&GUID_DEVICE_INTERFACE_ARRIVAL);
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(!State.Flags&&!HaveTarget&&Deletes==1&&Unsubscribes==2);
  ActiveInterfaces=1;
  Notice(&GUID_DEVICE_INTERFACE_REMOVAL);
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(State.Flags==1&&Queries==3&&Opens==2);
  ActiveInterfaces=0;
  SavedOpen.EvtIoTargetRemoveComplete((WDFIOTARGET)&TargetContext);
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(!State.Flags&&!HaveTarget&&Deletes==2);
  ActiveInterfaces=1;
  Notice(&GUID_DEVICE_INTERFACE_ARRIVAL);
  MtkAudioJackMonitorRead(Monitor,&State);CHECK(State.Flags==1&&Refs==1);
  RejectUnsubscribe=TRUE;
  CHECK(MtkAudioJackMonitorClose(Monitor)==STATUS_DEVICE_BUSY&&!Pnp&&Refs==1&&HaveTarget);
  ULONG OldSignals=Signals;Deliver(5,0);CHECK(Signals==OldSignals);
  RejectUnsubscribe=FALSE;
  CHECK(MtkAudioJackMonitorClose(Monitor)==STATUS_SUCCESS&&!HaveTarget&&!Refs&&!Changed&&Deletes==3);
  for(ULONG I=0;I<RTL_NUMBER_OF(Memory);I++)CHECK(!Allocated[I]);
  return (int)Failure;
}
