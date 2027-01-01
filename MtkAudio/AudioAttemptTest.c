// SPDX-License-Identifier: BSD-2-Clause-Patent
/* AudioAttempt.c (the notes of the speaker, the microphone and the FM
 * capture: attempt markers, records, MtkRenderDiag) against a model of the
 * Device Parameters key. The contract checked here: a noting caller makes no
 * registry call, at any IRQL up to DISPATCH_LEVEL; every write and the one
 * flush after them are made by the notes thread at PASSIVE_LEVEL with no lock
 * held; and what was noted is what a later start reads, written or not. */
#include <ntddk.h>
#include "AudioHardware.h"
#include "CaptureKernel.h"
#include "FmRecord.h"
#include <assert.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
static unsigned char Irql;
unsigned char KeGetCurrentIrql(void){return Irql;}
static struct _DRIVER_OBJECT Driver;
static struct _DEVICE_OBJECT Fdo={NULL,&Driver},Pdo,Pdo2;
ULONG DbgPrintEx(ULONG A,ULONG B,const char *F,...){(void)A;(void)B;(void)F;return 0;}
#define REG_SZ_TYPE 1u
#define OLD_BUILD 0x00030005u /* 0.3.0.5 */
#define KEY ((HANDLE)(uintptr_t)0xe1)
#define THREAD ((HANDLE)(uintptr_t)0xd1)
/* ---- kernel edges: one spin lock, the pool, the writer threads ---- */
static unsigned Locked,LockInits,Live,AllocFail;
void KeInitializeSpinLock(KSPIN_LOCK *L){*L=0;LockInits++;}
void KeAcquireSpinLock(KSPIN_LOCK *L,KIRQL *Q){C(!*L&&Irql<=DISPATCH_LEVEL);*L=1;*Q=Irql;Irql=DISPATCH_LEVEL;Locked++;}
void KeReleaseSpinLock(KSPIN_LOCK *L,KIRQL Q){C(*L==1&&Irql==DISPATCH_LEVEL);*L=0;Irql=Q;Locked--;}
void *ExAllocatePool2(uint64_t F,size_t N,ULONG T){
  C(F==POOL_FLAG_NON_PAGED&&N&&T&&Irql==PASSIVE_LEVEL);if(AllocFail)return NULL;Live++;return calloc(1,N);
}
void ExFreePoolWithTag(void *P,ULONG T){C(P&&T&&Live);Live--;free(P);}
/* A thread runs until it waits with nothing signalled; Run() then leaves it
 * there and enters it again later, which is the same as resuming the wait:
 * the routine keeps nothing across a wait but the notes themselves. */
static struct {void (*Routine)(void *);void *Context;int Alive;} Threads[4];
static unsigned Created,Ended,ThreadFail;static int OnWriter;static jmp_buf Idle;
void KeInitializeEvent(KEVENT *E,EVENT_TYPE T,BOOLEAN S){C(T==SynchronizationEvent&&!S);E->Signaled=0;}
/* Set under the lock, so the thread cannot free the notes meanwhile. */
LONG KeSetEvent(KEVENT *E,LONG I,BOOLEAN W){C(Locked==1&&!I&&!W);E->Signaled=1;return 0;}
NTSTATUS KeWaitForSingleObject(void *O,KWAIT_REASON R,KPROCESSOR_MODE M,BOOLEAN A,LARGE_INTEGER *T){
  KEVENT *E=(KEVENT *)O;
  C(OnWriter&&R==Executive&&M==KernelMode&&!A&&!T&&Irql==PASSIVE_LEVEL&&!Locked);
  if(!E->Signaled)longjmp(Idle,1);
  E->Signaled=0;return 0;
}
NTSTATUS IoCreateSystemThread(void *Io,HANDLE *H,ULONG Access,OBJECT_ATTRIBUTES *A,HANDLE Process,void *Client,
                              void (*Routine)(void *),void *Context){
  /* The driver object: the thread may outlive the device. */
  C(Io==&Driver&&H&&Access==THREAD_ALL_ACCESS&&A&&A->Attributes==OBJ_KERNEL_HANDLE&&!Process&&!Client&&Routine&&Context&&
    Irql==PASSIVE_LEVEL&&!Locked);
  if(ThreadFail)return STATUS_INSUFFICIENT_RESOURCES;
  for(unsigned I=0;I<4;I++)if(!Threads[I].Alive){
    Threads[I].Routine=Routine;Threads[I].Context=Context;Threads[I].Alive=1;Created++;*H=THREAD;return 0;
  }
  C(0);return STATUS_UNSUCCESSFUL;
}
static void Run(void){
  for(volatile unsigned I=0;I<4;I++)if(Threads[I].Alive){
    OnWriter=1;
    if(!setjmp(Idle)){Threads[I].Routine(Threads[I].Context);Threads[I].Alive=0;Ended++;}
    OnWriter=0;C(Irql==PASSIVE_LEVEL&&!Locked);
  }
}
/* ---- Device Parameters: named values ---- */
typedef struct {char Name[24];ULONG Type,Length,Data;int Present;unsigned At;} VALUE;
static VALUE Values[12];
static unsigned Opens,KeyCloses,ThreadCloses,Flushes,Writes,KeyFail,Reads;
static unsigned Unflushed; /* writes and records since the last flush */
static const char *QueryFail,*SetFail,*DeleteFail; /* the value whose operation fails */
static int NameIs(const UNICODE_STRING *N,const char *S){
  size_t L=strlen(S);if(N->Length!=L*2)return 0;for(size_t I=0;I<L;I++)if(N->Buffer[I]!=(WCHAR)S[I])return 0;return 1;
}
static VALUE *Find(const UNICODE_STRING *N,const char *S){
  for(unsigned I=0;I<sizeof Values/sizeof Values[0];I++)
    if(Values[I].Present&&(N?NameIs(N,Values[I].Name):!strcmp(Values[I].Name,S)))return &Values[I];
  return NULL;
}
static VALUE *Slot(void){
  for(unsigned I=0;I<sizeof Values/sizeof Values[0];I++)if(!Values[I].Present)return &Values[I];
  C(0);return NULL;
}
static void Put(const char *S,ULONG Type,ULONG Length,ULONG Data){
  VALUE *V=Find(NULL,S);if(!V){V=Slot();strcpy(V->Name,S);}
  V->Type=Type;V->Length=Length;V->Data=Data;V->Present=1;V->At=Writes;
}
static void Wipe(void){
  memset(Values,0,sizeof Values);QueryFail=SetFail=DeleteFail=NULL;
  Put("MtkAudioBootDiagnostics",REG_DWORD,4,1);
}
static int Has(const char *S,ULONG Data){VALUE *V=Find(NULL,S);return V&&V->Type==REG_DWORD&&V->Length==4&&V->Data==Data;}
static int Absent(const char *S){return !Find(NULL,S);}
void RtlInitUnicodeString(UNICODE_STRING *U,PCWSTR S){size_t L=0;while(S[L])L++;U->Buffer=(WCHAR *)S;U->Length=(USHORT)(L*2);U->MaximumLength=(USHORT)(L*2+2);}
/* Opened once per notes, by the start (a system thread), for both uses. */
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT D,ULONG T,ULONG A,HANDLE *K){
  C((D==&Pdo||D==&Pdo2)&&T==PLUGPLAY_REGKEY_DEVICE&&K&&Irql==PASSIVE_LEVEL&&!Locked&&!OnWriter&&A==(KEY_QUERY_VALUE|KEY_SET_VALUE));
  if(KeyFail)return STATUS_UNSUCCESSFUL;Opens++;*K=KEY;return 0;
}
NTSTATUS ZwClose(HANDLE H){
  C(Irql==PASSIVE_LEVEL&&!Locked&&(H==KEY||H==THREAD));
  if(H==KEY)KeyCloses++;else ThreadCloses++;return 0;
}
/* Reads: the start alone, when it makes the notes. */
NTSTATUS ZwQueryValueKey(HANDLE K,UNICODE_STRING *N,KEY_VALUE_INFORMATION_CLASS Class,void *Out,ULONG Length,ULONG *Result){
  C(K==KEY&&N&&Class==KeyValuePartialInformation&&Out&&Result&&Irql==PASSIVE_LEVEL&&!Locked&&!OnWriter);Reads++;
  if(QueryFail&&NameIs(N,QueryFail))return STATUS_IO_DEVICE_ERROR;
  VALUE *V=Find(N,NULL);if(!V)return STATUS_OBJECT_NAME_NOT_FOUND;
  ULONG Need=(ULONG)offsetof(KEY_VALUE_PARTIAL_INFORMATION,Data)+V->Length;*Result=Need;
  if(Length<Need)return STATUS_BUFFER_OVERFLOW;
  KEY_VALUE_PARTIAL_INFORMATION *I=(KEY_VALUE_PARTIAL_INFORMATION *)Out;
  I->TitleIndex=0;I->Type=V->Type;I->DataLength=V->Length;memcpy(I->Data,&V->Data,V->Length<4?V->Length:4);return 0;
}
/* Writes and the flush: the notes thread alone, PASSIVE_LEVEL, no lock. */
#define WRITER() C(OnWriter&&Irql==PASSIVE_LEVEL&&!Locked)
NTSTATUS ZwSetValueKey(HANDLE K,UNICODE_STRING *N,ULONG Title,ULONG Type,void *Data,ULONG Size){
  WRITER();C(K==KEY&&N&&!Title&&Type==REG_DWORD&&Data&&Size==4);
  if(SetFail&&NameIs(N,SetFail))return STATUS_IO_DEVICE_ERROR;
  char S[24];size_t L=N->Length/2;C(L<sizeof S);for(size_t I=0;I<L;I++)S[I]=(char)N->Buffer[I];S[L]=0;
  ULONG V;memcpy(&V,Data,4);Writes++;Unflushed++;Put(S,REG_DWORD,4,V);return 0;
}
NTSTATUS ZwDeleteValueKey(HANDLE K,UNICODE_STRING *N){
  WRITER();C(K==KEY&&N);
  if(DeleteFail&&NameIs(N,DeleteFail))return STATUS_IO_DEVICE_ERROR;
  VALUE *V=Find(N,NULL);if(!V)return STATUS_OBJECT_NAME_NOT_FOUND;V->Present=0;Writes++;Unflushed++;return 0;
}
NTSTATUS ZwFlushKey(HANDLE K){WRITER();C(K==KEY);Flushes++;Unflushed=0;return 0;}
/* ---- the owners' value writers (AudioDiagnostic.c, CaptureRecord.c,
 * FmRecord.c, each with its own test): what the thread hands them ---- */
static struct {ULONG Stage,Location,Value,Time;NTSTATUS Status;unsigned Count;} Rec[MtkAudioAttemptOwners];
static void Recorded(unsigned O,void *Key,ULONG Stage,NTSTATUS S,ULONG L,ULONG V,ULONG T){
  WRITER();C(Key==KEY);Rec[O].Stage=Stage;Rec[O].Status=S;Rec[O].Location=L;Rec[O].Value=V;Rec[O].Time=T;Rec[O].Count++;Unflushed++;
}
void MtkAudioRecordStartKey(void *K,ULONG Stage,NTSTATUS S,ULONG L,ULONG V,ULONG T){Recorded(0,K,Stage,S,L,V,T);}
void MtkCaptureRecordKey(void *K,ULONG Stage,NTSTATUS S,ULONG L,ULONG V,ULONG T){Recorded(1,K,Stage,S,L,V,T);}
void MtkFmCaptureRecordKey(void *K,ULONG Stage,NTSTATUS S,ULONG L,ULONG V,ULONG T){Recorded(2,K,Stage,S,L,V,T);}
static unsigned Cleanups,Renders;static NTSTATUS CleanupOriginal,CleanupResult;static MTK_RENDER_DIAG_RECORD Rendered;
void MtkAudioRecordStartCleanupKey(void *K,NTSTATUS Original,NTSTATUS Cleanup){
  WRITER();C(K==KEY);Cleanups++;CleanupOriginal=Original;CleanupResult=Cleanup;Unflushed++;
}
void MtkAudioRecordRenderKey(void *K,const void *R,ULONG Bytes){
  WRITER();C(K==KEY&&R&&Bytes==sizeof Rendered);memcpy(&Rendered,R,Bytes);Renders++;Unflushed++;
}
/* System clock, 100 ns units since 1601; read by the noting caller. */
static int64_t Now;
void KeQuerySystemTimePrecise(LARGE_INTEGER *T){C(T&&!OnWriter);T->QuadPart=Now;}

static MTK_AUDIO_ATTEMPT A;
static const struct {
  void (*Begin)(MTK_AUDIO_NOTES *,MTK_AUDIO_ATTEMPT *);void (*Stage)(MTK_AUDIO_NOTES *,ULONG);void (*End)(MTK_AUDIO_NOTES *);
  void (*Record)(MTK_AUDIO_NOTES *,ULONG,NTSTATUS,ULONG,ULONG);
  const char *Marker,*Retry,*Build;ULONG First,Later;
} Owners[MtkAudioAttemptOwners]={
  {MtkAudioAttemptBegin,MtkAudioAttemptStage,MtkAudioAttemptEnd,MtkAudioRecordStart,
   "MtkStartAttempt","MtkStartRetry","MtkStartBuild",MtkAudioStageAmpIdentify,MtkAudioStageSpeaker},
  {MtkCaptureAttemptBegin,MtkCaptureAttemptStage,MtkCaptureAttemptEnd,MtkCaptureRecord,
   "MtkCaptureAttempt","MtkCaptureRetry","MtkCaptureBuild",MtkCaptureStageCodec,MtkCaptureStageRun},
  {MtkFmCaptureAttemptBegin,MtkFmCaptureAttemptStage,MtkFmCaptureAttemptEnd,MtkFmCaptureRecord,
   "MtkFmCaptureAttempt","MtkFmCaptureRetry","MtkFmCaptureBuild",MtkFmCaptureStagePorts,MtkFmCaptureStageRun}};
/* Every other owner's values, as they were put there. */
static void PutOthers(unsigned Me){
  Wipe();
  for(unsigned I=0;I<MtkAudioAttemptOwners;I++)if(I!=Me){
    Put(Owners[I].Marker,REG_DWORD,4,0x150u+I);Put(Owners[I].Retry,REG_DWORD,4,3+I);Put(Owners[I].Build,REG_DWORD,4,OLD_BUILD);
  }
}
static int OthersKept(unsigned Me){
  for(unsigned I=0;I<MtkAudioAttemptOwners;I++)
    if(I!=Me&&!(Has(Owners[I].Marker,0x150u+I)&&Has(Owners[I].Retry,3+I)&&Has(Owners[I].Build,OLD_BUILD)))return 0;
  return 1;
}
/* The notes of one start. Close is the last release of a device, and also
 * what a reset leaves once the thread has run: the thread writes what is
 * left, flushes, closes the key, frees the notes and returns. Nothing waits
 * for it. */
static MTK_AUDIO_NOTES *N;
static void Open(void){
  const unsigned T=Created,K=Opens,W=Writes,F=Flushes;
  N=MtkAudioNotesAcquire(&Fdo,&Pdo);
  C(N&&Created==T+1&&Opens==K+1&&ThreadCloses==Created&&Writes==W&&Flushes==F&&Live);
}
static void Close(void){
  const unsigned E=Ended,K=KeyCloses,L=Live;
  MtkAudioNotesRelease(N);N=NULL;C(Ended==E&&KeyCloses==K&&Live==L); /* the caller frees and closes nothing */
  Run();C(Ended==E+1&&KeyCloses==K+1&&Live==L-1&&!Unflushed);
}
int main(void){
  const ULONG Build=MTK_AUDIO_DRIVER_BUILD;
  C(Build&&Build!=OLD_BUILD);
  MtkAudioNotesInitialize();C(LockInits==1);

  /* Default: markers and failure records are written without a forced hive flush. */
  Open();
  C(!MtkAudioBootDiagnostics(N));
  const unsigned DefaultFlushes=Flushes;
  MtkAudioAttemptBegin(N,&A);
  MtkAudioAttemptStage(N,MtkAudioStageAmpIdentify);
  MtkAudioRecordStart(N,MtkAudioStageAmpIdentify,STATUS_IO_TIMEOUT,0,0);
  Run();
  C(Has("MtkStartAttempt",0x100u|MtkAudioStageAmpIdentify)&&Flushes==DefaultFlushes&&Unflushed);
  MtkAudioAttemptEnd(N);
  MtkAudioNotesRelease(N);N=NULL;Run();
  C(Absent("MtkStartAttempt")&&Flushes==DefaultFlushes);
  Unflushed=0; /* Windows' lazy writer persists these records. */
  memset(Rec,0,sizeof Rec);

  /* ---- what a marker means ---- */
  MtkAudioAttemptDecide(0,0,0,Build,&A);C(A.Result==MtkAudioAttemptClean&&!A.Previous&&!A.Retry);
  MtkAudioAttemptDecide(0,7,OLD_BUILD,Build,&A);C(A.Result==MtkAudioAttemptClean&&!A.Retry);
  /* No build value: left by a driver that wrote none. */
  MtkAudioAttemptDecide(0x108,0,0,Build,&A);C(A.Result==MtkAudioAttemptOtherBuild&&A.Previous==0x108&&!A.Retry);
  MtkAudioAttemptDecide(0x108,1,OLD_BUILD,Build,&A);C(A.Result==MtkAudioAttemptOtherBuild&&!A.Retry);
  MtkAudioAttemptDecide(0x104,0,Build,Build,&A);C(A.Result==MtkAudioAttemptRetried&&A.Retry==1);
  MtkAudioAttemptDecide(0x104,0xfe,Build,Build,&A);C(A.Result==MtkAudioAttemptRetried&&A.Retry==0xff);
  MtkAudioAttemptDecide(0x104,MAXULONG,Build,Build,&A);C(A.Result==MtkAudioAttemptRetried&&A.Retry==0xff);
  MtkAudioAttemptDecide(MAXULONG,0,Build,Build,&A);C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG);
  A.Retry=2;A.Previous=0x10a;
  C(MTK_AUDIO_ATTEMPT_LOCATION(A)==0x102u&&MTK_AUDIO_ATTEMPT_FOUND(A)==0x010a0000u);
  A.Previous=MAXULONG;C(MTK_AUDIO_ATTEMPT_FOUND(A)==0xffff0000u);

  for(unsigned O=0;O<MtkAudioAttemptOwners;O++){
    const char *Marker=Owners[O].Marker,*Retry=Owners[O].Retry,*Owned=Owners[O].Build;
    const ULONG StageFirst=Owners[O].First,StageLater=Owners[O].Later,First=0x100u|StageFirst,Later=0x100u|StageLater;
#define BEGIN() Owners[O].Begin(N,&A)
#define STAGE(X) Owners[O].Stage(N,X)
#define END() Owners[O].End(N)
#define RECORD(Stage,S,L,V) Owners[O].Record(N,Stage,S,L,V)

    /* ---- a marker left by a driver that wrote no build value: recorded, and
     * the new build owns the values from here on. The start reads the key
     * once; nothing is written until the thread runs, and then the build is
     * written before the marker and one flush follows ---- */
    PutOthers(O);Put(Marker,REG_DWORD,4,First);
    unsigned F=Flushes,W=Writes,R=Reads;Open();C(Reads==R+10);
    Irql=DISPATCH_LEVEL;BEGIN();Irql=PASSIVE_LEVEL;
    C(A.Result==MtkAudioAttemptOtherBuild&&A.Previous==First&&!A.Retry);
    C(Absent(Owned)&&Writes==W&&Flushes==F&&Reads==R+10);
    Irql=DISPATCH_LEVEL;STAGE(StageLater);Irql=PASSIVE_LEVEL;C(Has(Marker,First)&&Writes==W);
    Run();
    C(Has(Owned,Build)&&Has(Marker,Later)&&Absent(Retry)&&Writes==W+2&&Flushes==F+1&&Find(NULL,Owned)->At<Find(NULL,Marker)->At);
    Run();C(Flushes==F+1); /* nothing noted: nothing written, no flush */
    /* Several notes before the thread runs: the last state, one flush. */
    STAGE(StageFirst);STAGE(StageLater);END();C(Has(Marker,Later));
    Run();C(Absent(Marker)&&Writes==W+3&&Flushes==F+2);
    END();Run();C(Writes==W+3&&Flushes==F+2); /* nothing to delete */
    STAGE(StageFirst);STAGE(StageFirst);Run();C(Has(Marker,First)&&Writes==W+4&&Flushes==F+3);
    STAGE(StageFirst);Run();C(Writes==W+4&&Flushes==F+3); /* the same marker again */
    END();Run();
    BEGIN();Run();C(A.Result==MtkAudioAttemptClean&&!A.Previous&&Writes==W+5&&Flushes==F+4&&Reads==R+10);

    /* ---- a start of the same device joins the notes a thread still holds,
     * and reads what was noted, written or not ---- */
    STAGE(StageLater);
    { const unsigned T=Created,K=Opens;MTK_AUDIO_NOTES *Second=MtkAudioNotesAcquire(&Fdo,&Pdo);
      C(Second==N&&Created==T&&Opens==K&&Reads==R+10&&Absent(Marker));
      Owners[O].Begin(Second,&A);C(A.Result==MtkAudioAttemptRetried&&A.Previous==Later&&A.Retry==1);
      /* The first start's reference goes; the thread stays for the second. */
      const unsigned E=Ended;MtkAudioNotesRelease(N);Run();C(Ended==E&&Has(Marker,Later)&&Has(Retry,1));
      N=Second; }
    END();BEGIN();C(A.Result==MtkAudioAttemptClean);Close();C(Absent(Marker)&&Absent(Retry));

    /* ---- an attempt that never returns on any boot: every boot tries again
     * and counts; the first clean one deletes the count ---- */
    for(ULONG Boot=1;Boot<=300;Boot++){
      Open();BEGIN();
      if(Boot==1)C(A.Result==MtkAudioAttemptClean);
      else C(A.Result==MtkAudioAttemptRetried&&A.Previous==First&&A.Retry==(Boot-1<0xff?Boot-1:0xff));
      STAGE(StageFirst);Run();C(Has(Marker,First)&&(Boot==1||Has(Retry,A.Retry)));
      Close(); /* the reset: nothing more was noted */
    }
    Open();BEGIN();C(A.Result==MtkAudioAttemptRetried&&A.Retry==0xff);
    STAGE(StageLater);END();BEGIN();Run();
    C(A.Result==MtkAudioAttemptClean&&Absent(Retry)&&Absent(Marker)&&Has(Owned,Build));
    STAGE(StageLater);BEGIN();C(A.Result==MtkAudioAttemptRetried&&A.Retry==1);END();Close();
    C(OthersKept(O));

    /* ---- another build mid-count: counted from 0 ---- */
    PutOthers(O);Put(Marker,REG_DWORD,4,Later);Put(Retry,REG_DWORD,4,1);Put(Owned,REG_DWORD,4,OLD_BUILD);
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptOtherBuild&&A.Previous==Later&&Has(Owned,Build)&&Absent(Retry));

    /* ---- values that cannot be read: a marker counts as found (MAXULONG), a
     * count as 0 (and is replaced), a build as none ---- */
    PutOthers(O);Put(Owned,REG_DWORD,4,Build);Put(Marker,REG_SZ_TYPE,4,First);
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG);
    Put(Marker,REG_DWORD,2,First);Put(Retry,REG_SZ_TYPE,4,1);
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG&&Has(Retry,1));
    Put(Marker,REG_BINARY,8,First); /* larger than a DWORD: STATUS_BUFFER_OVERFLOW */
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG&&A.Retry==2);
    Put(Marker,REG_DWORD,4,First);QueryFail=Marker;
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG&&A.Retry==3);QueryFail=NULL;
    PutOthers(O);Put(Retry,REG_SZ_TYPE,4,1);Put(Owned,REG_DWORD,4,Build);
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptClean&&Absent(Retry));
    PutOthers(O);Put(Marker,REG_DWORD,4,First);Put(Retry,REG_DWORD,4,1);Put(Owned,REG_SZ_TYPE,4,Build);
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptOtherBuild&&Has(Owned,Build)&&Absent(Retry));
    Put(Marker,REG_DWORD,4,First);QueryFail=Owned;
    Open();BEGIN();Close();C(A.Result==MtkAudioAttemptOtherBuild);QueryFail=NULL;

    /* ---- writes refused: the value stays as it was, nobody is told ---- */
    PutOthers(O);SetFail=Owned;Open();BEGIN();Run();C(A.Result==MtkAudioAttemptClean&&Absent(Owned));
    SetFail=Marker;STAGE(StageFirst);Run();C(Absent(Marker));SetFail=NULL;
    STAGE(StageLater);Run();C(Has(Marker,Later));
    DeleteFail=Marker;END();Run();C(Has(Marker,Later));DeleteFail=NULL;Close();
    C(OthersKept(O));

    /* ---- records: noted at any IRQL with the clock of that moment; the
     * thread hands the latest one to the owner's writer ---- */
    Wipe();Open();
    { const unsigned Count=Rec[O].Count;
      Now=116444736000000000LL+INT64_C(1700000000)*10000000+9999999;
      Irql=DISPATCH_LEVEL;RECORD(StageFirst,STATUS_IO_DEVICE_ERROR,0x22388u,0x5441);Irql=PASSIVE_LEVEL;
      C(Rec[O].Count==Count);
      Run();
      C(Rec[O].Count==Count+1&&Rec[O].Stage==StageFirst&&Rec[O].Status==STATUS_IO_DEVICE_ERROR&&
        Rec[O].Location==0x22388u&&Rec[O].Value==0x5441&&Rec[O].Time==1700000000u&&!Unflushed);
      const unsigned BeforeSuccess=Flushes;
      RECORD(1,STATUS_IO_TIMEOUT,2,3);Now=1;RECORD(StageLater,0,7,8);Now=0;
      Run();C(Rec[O].Count==Count+2&&Rec[O].Stage==StageLater&&!Rec[O].Status&&Rec[O].Value==8&&!Rec[O].Time&&
        Flushes==BeforeSuccess&&Unflushed==1); /* successful note uses lazy write */
      for(unsigned I=O+1;I<MtkAudioAttemptOwners;I++)C(!Rec[I].Count); /* each owner's own writer */
      /* Still written when the last release follows at once. */
      const unsigned BeforeFailure=Flushes;
      RECORD(3,STATUS_DEVICE_NOT_READY,4,5);Close();
      C(Rec[O].Count==Count+3&&Rec[O].Stage==3&&Flushes==BeforeFailure+1&&!Unflushed); }

    /* ---- no notes (no key, no memory, no thread, not PASSIVE_LEVEL): the
     * start goes on without them, nothing is kept or leaked ---- */
    Wipe();
    { const unsigned T=Created,K=Opens,L=Live,Count=Rec[O].Count;
      KeyFail=1;C(!MtkAudioNotesAcquire(&Fdo,&Pdo)&&Live==L&&Created==T);KeyFail=0;
      AllocFail=1;C(!MtkAudioNotesAcquire(&Fdo,&Pdo)&&Opens==K);AllocFail=0;
      ThreadFail=1;C(!MtkAudioNotesAcquire(&Fdo,&Pdo)&&Opens==K+1&&KeyCloses==Opens&&Live==L);ThreadFail=0;
      Irql=DISPATCH_LEVEL;C(!MtkAudioNotesAcquire(&Fdo,&Pdo));Irql=PASSIVE_LEVEL;
      C(!MtkAudioNotesAcquire(NULL,&Pdo)&&!MtkAudioNotesAcquire(&Fdo,NULL)&&Opens==K+1&&Created==T);
      A.Result=A.Previous=A.Retry=7;Owners[O].Begin(NULL,&A);C(!A.Result&&!A.Previous&&!A.Retry);
      Owners[O].Stage(NULL,1);Owners[O].End(NULL);Owners[O].Record(NULL,1,2,3,4);MtkAudioNotesRelease(NULL);
      Run();C(Absent(Marker)&&Rec[O].Count==Count&&Created==T); }
    Open();Owners[O].Begin(N,NULL);STAGE(0x1ff);Run();C(Has(Marker,0x1ff));END();Close();C(Absent(Marker));
  }
  /* ---- owners outside the table: nothing noted ---- */
  Open();
  { const unsigned W=Writes,F=Flushes;
    A.Result=7;MtkAudioAttemptOpen(N,MtkAudioAttemptOwners,&A);C(!A.Result);
    MtkAudioAttemptMark(N,MtkAudioAttemptOwners,1);MtkAudioAttemptClear(N,MtkAudioAttemptOwners);
    Run();C(Writes==W&&Flushes==F); }

  /* ---- failed-start cleanup and MtkRenderDiag: the latest whole record,
   * as it was when noted ---- */
  { MTK_RENDER_DIAG_RECORD D;memset(&D,0,sizeof D);D.Magic=MTK_RENDER_DIAG_MAGIC;D.Size=sizeof D;D.Sequence=9;
    const unsigned F=Flushes;
    Irql=DISPATCH_LEVEL;MtkAudioRecordRender(N,&D,sizeof D);Irql=PASSIVE_LEVEL;
    D.Sequence=10;MtkAudioRecordRender(N,&D,sizeof D);D.Sequence=11;
    MtkAudioRecordRender(N,&D,sizeof D-1);MtkAudioRecordRender(N,NULL,sizeof D);MtkAudioRecordRender(NULL,&D,sizeof D);
    MtkAudioRecordStartCleanup(N,STATUS_IO_TIMEOUT,STATUS_DEVICE_NOT_READY);MtkAudioRecordStartCleanup(NULL,1,2);
    C(!Renders&&!Cleanups);
    Run();
    C(Renders==1&&Rendered.Sequence==10&&Rendered.Magic==MTK_RENDER_DIAG_MAGIC&&Cleanups==1&&
      CleanupOriginal==STATUS_IO_TIMEOUT&&CleanupResult==STATUS_DEVICE_NOT_READY&&Flushes==F+1);
    Run();C(Renders==1&&Cleanups==1&&Flushes==F+1);
    D.Sequence=12;MtkAudioRecordRender(N,&D,sizeof D);Run();
    C(Renders==2&&Rendered.Sequence==12&&Flushes==F+1);
    D.Sequence=13;MtkAudioRecordRender(N,&D,sizeof D);Run();
    C(Renders==3&&Rendered.Sequence==13&&Flushes==F+1); }

  /* ---- another device's notes are its own: each thread ends by itself
   * after the last release of its notes ---- */
  { const unsigned T=Created,E=Ended,L=Live;
    MTK_AUDIO_NOTES *Other=MtkAudioNotesAcquire(&Fdo,&Pdo2);C(Other&&Other!=N&&Created==T+1&&Live==L+1);
    MtkAudioAttemptStage(N,MtkAudioStageBoard);MtkAudioAttemptStage(Other,MtkAudioStagePlatform);
    Irql=DISPATCH_LEVEL;MtkAudioNotesRelease(N);Irql=PASSIVE_LEVEL;N=NULL;
    Run();C(Ended==E+1&&Live==L&&Has("MtkStartAttempt",0x100u|MtkAudioStagePlatform));
    /* The device whose notes ended starts again: new notes, read from the key. */
    Open();C(N!=Other);MtkAudioAttemptBegin(N,&A);C(A.Result==MtkAudioAttemptOtherBuild&&A.Previous==(0x100u|MtkAudioStagePlatform));
    MtkAudioNotesRelease(Other);Run();C(Ended==E+2);Close();C(Ended==E+3&&!Live); }
  C(Opens==KeyCloses&&Created==ThreadCloses&&!Locked&&!Unflushed);
  printf("AudioAttemptTest passed (%u checks)\n",Checks);
  return 0;
}
