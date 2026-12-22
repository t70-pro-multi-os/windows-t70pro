// SPDX-License-Identifier: BSD-2-Clause-Patent
// The HFP client of WCN0's PCM interface on a model of the provider. MtkConn's
// interface reference keeps its WDFDEVICE handle, not its image (MtkConn/
// Driver.c, BtifInterfaceReference), so no provider code may run without an
// open file: "Windows 2000 and later ... fail the query if there are open
// handles" (Handling an IRP_MN_QUERY_REMOVE_DEVICE Request), and the final
// remove follows once "all open handles to the device are closed" (Handling an
// IRP_MN_SURPRISE_REMOVAL Request).
#include <ntddk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define NTAPI
#define PAGED_CODE()
#define IRP_MJ_PNP 27
#define IRP_MN_QUERY_INTERFACE 8
#define FILE_READ_DATA 1U
#define IO_NO_INCREMENT 0
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xc0000016)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xc000009d)
typedef void *PVOID;typedef char16_t WCHAR,*PWSTR;typedef uint64_t *PULONGLONG;typedef uint64_t ULONGLONG;
typedef struct {uint32_t Data1;uint16_t Data2,Data3;uint8_t Data4[8];} GUID;
typedef struct {USHORT Size,Version;PVOID Context;void (*InterfaceReference)(PVOID);void (*InterfaceDereference)(PVOID);} INTERFACE;
struct UNICODE_STRING {USHORT Length,MaximumLength;PWSTR Buffer;};
struct KEVENT {bool Set;};using PKEVENT=KEVENT *;
struct _DEVICE_OBJECT {char StackSize;};
typedef struct _FILE_OBJECT {int Open;} *PFILE_OBJECT;
struct IO_STACK_LOCATION {UCHAR MajorFunction,MinorFunction;struct {struct {const GUID *InterfaceType;USHORT Size,Version;INTERFACE *Interface;PVOID InterfaceSpecificData;} QueryInterface;} Parameters;};
typedef struct _IRP {IO_STACK_LOCATION Next;struct {NTSTATUS Status;} IoStatus;NTSTATUS (*Complete)(PDEVICE_OBJECT,_IRP *,PVOID);PVOID Context;} *PIRP;
enum {NotificationEvent,Executive,KernelMode};
static unsigned long Checks;
#define C(X) do{++Checks;if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);exit(1);}}while(0)

static _DEVICE_OBJECT Device={4};
static _FILE_OBJECT Files[2];
static PWSTR Paths;
static int References,Pools,Irps;
static NTSTATUS OpenStatus[2],QueryStatus;
static bool FailIrp,ShortReply,NoReset;
static int Opened(){return Files[0].Open+Files[1].Open;}
static bool RemoveAllowed(){return !Opened();}
// Every provider entry point: its image is only guaranteed under an open file.
static void Provider(PVOID X){C(X==&Device&&Opened()==1);}
static void Ref(PVOID X){Provider(X);++References;}
static void Deref(PVOID X){Provider(X);C(References>0);--References;}
static NTSTATUS Acquire(PVOID X,ULONG,PULONGLONG Token){Provider(X);*Token=7;return STATUS_SUCCESS;}
static NTSTATUS QueueTx(PVOID X,ULONGLONG,const int16_t *,ULONG){Provider(X);return STATUS_SUCCESS;}
static NTSTATUS ReadRx(PVOID X,ULONGLONG,int16_t *,ULONG,PULONG Count){Provider(X);*Count=0;return STATUS_SUCCESS;}
static NTSTATUS Release(PVOID X,ULONGLONG Token){Provider(X);C(Token==7);return STATUS_SUCCESS;}
static NTSTATUS Progress(PVOID X,ULONGLONG,PULONGLONG,PULONG){Provider(X);return STATUS_SUCCESS;}
static NTSTATUS Reset(PVOID X,ULONGLONG,ULONG){Provider(X);return STATUS_SUCCESS;}

static void KeInitializeEvent(PKEVENT E,int Type,BOOLEAN Set){C(Type==NotificationEvent);E->Set=Set;}
static LONG KeSetEvent(PKEVENT E,LONG,BOOLEAN){E->Set=true;return 0;}
static NTSTATUS KeWaitForSingleObject(PKEVENT E,int,int,BOOLEAN,void *Timeout){C(E->Set&&!Timeout);return STATUS_SUCCESS;}
static PIRP IoAllocateIrp(char Stack,BOOLEAN){C(Stack==Device.StackSize);if(FailIrp)return nullptr;++Irps;return (PIRP)calloc(1,sizeof(_IRP));}
static void IoFreeIrp(PIRP I){--Irps;free(I);}
static IO_STACK_LOCATION *IoGetNextIrpStackLocation(PIRP I){return &I->Next;}
static void IoSetCompletionRoutine(PIRP I,NTSTATUS (*R)(PDEVICE_OBJECT,PIRP,PVOID),PVOID X,int S,int E,int N){C(S&&E&&N);I->Complete=R;I->Context=X;}
static void RtlInitUnicodeString(UNICODE_STRING *U,PWSTR S){size_t N=0;while(S[N])++N;*U={(USHORT)(2*N),(USHORT)(2*N+2),S};}
static void ExFreePool(PVOID P){--Pools;free(P);}
static NTSTATUS IoGetDeviceInterfaces(const GUID *,PDEVICE_OBJECT,ULONG Flags,PWSTR *Out){
 C(!Flags);size_t N=0;while(Paths[N]||Paths[N+1])++N;
 ++Pools;*Out=(PWSTR)malloc((N+2)*sizeof(WCHAR));memcpy(*Out,Paths,(N+2)*sizeof(WCHAR));return STATUS_SUCCESS;
}
static NTSTATUS IoGetDeviceObjectPointer(UNICODE_STRING *Link,ULONG Access,PFILE_OBJECT *File,PDEVICE_OBJECT *D){
 const unsigned I=Link->Buffer[0]-u'a';C(I<2&&Access==FILE_READ_DATA);
 if(OpenStatus[I])return OpenStatus[I];
 ++Files[I].Open;*File=&Files[I];*D=&Device;return STATUS_SUCCESS;
}
void ObDereferenceObject(void *P){auto F=(PFILE_OBJECT)P;C(F->Open>0);--F->Open;}
static NTSTATUS IoCallDriver(PDEVICE_OBJECT,PIRP);
#include "HfpWcn.cpp"
static NTSTATUS IoCallDriver(PDEVICE_OBJECT D,PIRP I){
 auto &Q=I->Next.Parameters.QueryInterface;
 C(D==&Device&&I->Next.MajorFunction==IRP_MJ_PNP&&I->Next.MinorFunction==IRP_MN_QUERY_INTERFACE);
 C(I->IoStatus.Status==STATUS_NOT_SUPPORTED&&Q.Size==sizeof(MTK_CONN_SCO_PCM_INTERFACE_V2)&&Q.Version==2);
 if(QueryStatus!=STATUS_NOT_SUPPORTED){
  MTK_CONN_SCO_PCM_INTERFACE_V2 P={{{(USHORT)(ShortReply?sizeof(P.V1):sizeof(P)),2,D,Ref,Deref},Acquire,QueueTx,ReadRx,Release},Progress,NoReset?nullptr:Reset};
  if(!QueryStatus){memcpy((void *)Q.Interface,&P,sizeof P);Ref(D);}
 }
 I->IoStatus.Status=QueryStatus;
 C(I->Complete(nullptr,I,I->Context)==STATUS_MORE_PROCESSING_REQUIRED);return QueryStatus;
}
static bool Empty(const MTK_HFP_PCM &P){static const MTK_HFP_PCM Zero{};return !memcmp(&P,&Zero,sizeof P);}
static void Refused(NTSTATUS Expected){
 MTK_HFP_PCM P;memset(&P,0xa5,sizeof P);
 C(MtkHfpWcnOpen(&P)==Expected&&Empty(P)&&!Opened()&&!References&&!Pools&&!Irps&&RemoveAllowed());
}
static void Session(int File){
 MTK_HFP_PCM P{};ULONGLONG Token=0,Frames=0;ULONG Count=0;int16_t Pcm[60]={};
 C(MtkHfpWcnOpen(&P)==STATUS_SUCCESS&&P.File==&Files[File]&&Opened()==1&&References==1&&!Pools&&!Irps);
 C(!RemoveAllowed());
 C(P.V1.Acquire(P.V1.Header.Context,3,&Token)==0&&P.V1.QueueTx(P.V1.Header.Context,Token,Pcm,1)==0&&
   P.V1.ReadRx(P.V1.Header.Context,Token,Pcm,1,&Count)==0&&P.GetTxProgress(P.V1.Header.Context,Token,&Frames,&Count)==0&&
   P.ResetDirections(P.V1.Header.Context,Token,3)==0&&P.V1.Release(P.V1.Header.Context,Token)==0);
 MtkHfpWcnClose(&P);C(Empty(P)&&!Opened()&&!References&&RemoveAllowed());
 MtkHfpWcnClose(&P);C(Empty(P)&&!Opened()&&!References); // Closing twice releases nothing.
}
int main(){
 char16_t None[]=u"\0",One[]=u"a\0",Two[]=u"a\0b\0";
 C(MtkHfpWcnOpen(nullptr)==STATUS_INVALID_PARAMETER);
 Paths=None;Refused(STATUS_DEVICE_NOT_CONNECTED);
 Paths=One;Session(0);Session(0);
 OpenStatus[0]=STATUS_NO_SUCH_DEVICE;Refused(STATUS_NO_SUCH_DEVICE);
 Paths=Two;Session(1);OpenStatus[0]=STATUS_SUCCESS;Session(0);
 // A provider without V2, a pending-like success and a missing IRP.
 QueryStatus=STATUS_NOT_SUPPORTED;Refused(STATUS_NOT_SUPPORTED);
 QueryStatus=STATUS_TIMEOUT;Refused(STATUS_DEVICE_NOT_READY);QueryStatus=STATUS_SUCCESS;
 FailIrp=true;Refused(STATUS_INSUFFICIENT_RESOURCES);FailIrp=false;
 // An incomplete reply gives its reference back before the file is closed.
 ShortReply=true;Refused(STATUS_DEVICE_DATA_ERROR);ShortReply=false;
 NoReset=true;Refused(STATUS_DEVICE_DATA_ERROR);NoReset=false;Session(0);
 printf("HfpWcnTest ok (%lu checks)\n",Checks);
}
