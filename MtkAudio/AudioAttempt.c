// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "AudioHardware.h"
#include "CaptureKernel.h"
#include "FmRecord.h"
#ifndef MTK_AUDIO_DRIVER_BUILD
#error "MTK_AUDIO_DRIVER_BUILD: build.py passes the DriverVer of MtkAudio.inf"
#endif
static const struct {PCWSTR Marker,Retry,Build;} Names[MtkAudioAttemptOwners]={
  {L"MtkStartAttempt",L"MtkStartRetry",L"MtkStartBuild"},
  {L"MtkCaptureAttempt",L"MtkCaptureRetry",L"MtkCaptureBuild"},
  {L"MtkFmCaptureAttempt",L"MtkFmCaptureRetry",L"MtkFmCaptureBuild"}};
void MtkAudioAttemptDecide(ULONG Marker,ULONG Retry,ULONG MarkerBuild,ULONG Build,MTK_AUDIO_ATTEMPT *Out){
  Out->Previous=Marker;Out->Retry=0;
  if(!Marker){Out->Result=MtkAudioAttemptClean;return;}
  if(MarkerBuild!=Build){Out->Result=MtkAudioAttemptOtherBuild;return;}
  Out->Retry=Retry<0xffu?Retry+1:0xffu;Out->Result=MtkAudioAttemptRetried;
}
/* 1 = REG_DWORD read, 0 = absent, -1 = present but unreadable. */
static int ReadDword(HANDLE Key,PCWSTR Name,ULONG *Value){
  union {KEY_VALUE_PARTIAL_INFORMATION Info;UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION)+sizeof(ULONG)];} V;
  UNICODE_STRING N;ULONG Length=0;
  RtlInitUnicodeString(&N,Name);
  NTSTATUS S=ZwQueryValueKey(Key,&N,KeyValuePartialInformation,&V,sizeof V,&Length);
  if(S==STATUS_OBJECT_NAME_NOT_FOUND)return 0;
  if(!NT_SUCCESS(S)||V.Info.Type!=REG_DWORD||V.Info.DataLength!=sizeof(ULONG))return -1;
  *Value=*(const ULONG *)V.Info.Data;return 1;
}
static NTSTATUS SetDword(HANDLE Key,PCWSTR Name,ULONG Value){
  UNICODE_STRING N;RtlInitUnicodeString(&N,Name);
  return ZwSetValueKey(Key,&N,0,REG_DWORD,&Value,sizeof Value);
}
static NTSTATUS DeleteValue(HANDLE Key,PCWSTR Name){
  UNICODE_STRING N;RtlInitUnicodeString(&N,Name);
  return ZwDeleteValueKey(Key,&N);
}
/* Seconds since 1970 by the system clock, the time base of the event logs. */
static ULONG RecordTime(void){
  LARGE_INTEGER Now;KeQuerySystemTimePrecise(&Now);
  const LONGLONG Epoch=116444736000000000LL; /* 1970-01-01 in 100 ns units since 1601 */
  return Now.QuadPart>Epoch?(ULONG)((Now.QuadPart-Epoch)/10000000LL):0;
}
/* Notes (AudioAttempt.h). NotesLock guards every field below except Key and
 * RenderOut, which belong to the writer thread, and NotesNow: the notes that
 * a later start of the same device joins. Pdo is compared, never used. */
#define NOTES_TAG 0x4e413754u /* T7AN */
enum {NoteRecord=1u,NoteMarker=2u,NoteRetry=4u,NoteBuild=8u}; /* per owner */
#define NOTE(Owner,What) ((ULONG)(What)<<(4u*(Owner)))
#define NOTE_CLEANUP 0x1000u
#define NOTE_RENDER 0x2000u
typedef struct {
  ULONG Marker,Retry,Build;BOOLEAN RetryKept;     /* the values as noted */
  ULONG Stage,Location,Value,Time;NTSTATUS Status; /* the latest record */
} NOTE_OWNER;
struct MTK_AUDIO_NOTES {
  PDEVICE_OBJECT Pdo;HANDLE Key;KEVENT Wake;
  ULONG Users,Pending;
  BOOLEAN BootDiagnostics;
  NOTE_OWNER Owner[MtkAudioAttemptOwners];
  NTSTATUS Original,Cleanup;
  MTK_RENDER_DIAG_RECORD Render,RenderOut;
};
static KSPIN_LOCK NotesLock;static MTK_AUDIO_NOTES *NotesNow;
static void (*const RecordKey[MtkAudioAttemptOwners])(void *,ULONG,NTSTATUS,ULONG,ULONG,ULONG)={
  MtkAudioRecordStartKey,MtkCaptureRecordKey,MtkFmCaptureRecordKey};
void MtkAudioNotesInitialize(void){KeInitializeSpinLock(&NotesLock);}
/* The writer thread writes notes without holding the audio locks. */
static void WriteNoted(MTK_AUDIO_NOTES *N){
  KIRQL Q;NOTE_OWNER Now[MtkAudioAttemptOwners];
  KeAcquireSpinLock(&NotesLock,&Q);
  const ULONG Pending=N->Pending;const NTSTATUS Original=N->Original,Cleanup=N->Cleanup;
  N->Pending=0;RtlCopyMemory(Now,N->Owner,sizeof Now);
  if(Pending&NOTE_RENDER)RtlCopyMemory(&N->RenderOut,&N->Render,sizeof N->RenderOut);
  KeReleaseSpinLock(&NotesLock,Q);
  if(!Pending)return;
  BOOLEAN Flush=(Pending&NOTE_CLEANUP)!=0;
  for(ULONG Owner=0;Owner<MtkAudioAttemptOwners;Owner++){
    const ULONG P=Pending>>(4u*Owner);const NOTE_OWNER *O=&Now[Owner];
    if(P&(NoteMarker|NoteRetry|NoteBuild))Flush=TRUE;
    if((P&NoteRecord)&&!NT_SUCCESS(O->Status))Flush=TRUE;
    if(P&NoteBuild)(void)SetDword(N->Key,Names[Owner].Build,O->Build);
    if(P&NoteRetry)(void)(O->RetryKept?SetDword(N->Key,Names[Owner].Retry,O->Retry):DeleteValue(N->Key,Names[Owner].Retry));
    if(P&NoteMarker)(void)(O->Marker?SetDword(N->Key,Names[Owner].Marker,O->Marker):DeleteValue(N->Key,Names[Owner].Marker));
    if(P&NoteRecord)RecordKey[Owner](N->Key,O->Stage,O->Status,O->Location,O->Value,O->Time);
  }
  if(Pending&NOTE_CLEANUP)MtkAudioRecordStartCleanupKey(N->Key,Original,Cleanup);
  if(Pending&NOTE_RENDER)MtkAudioRecordRenderKey(N->Key,&N->RenderOut,sizeof N->RenderOut);
  /* Successful records and render snapshots use the lazy writer. */
  if(Flush&&N->BootDiagnostics){
    const NTSTATUS S=ZwFlushKey(N->Key);
    if(!NT_SUCCESS(S))DbgPrintEx(DPFLTR_IHVAUDIO_ID,DPFLTR_ERROR_LEVEL,"MtkAudio: notes flush 0x%08lx\n",(ULONG)S);
  }
}
static void NotesThread(void *Context){
  MTK_AUDIO_NOTES *N=(MTK_AUDIO_NOTES *)Context;KIRQL Q;BOOLEAN Last;
  do{
    (void)KeWaitForSingleObject(&N->Wake,Executive,KernelMode,FALSE,NULL);
    WriteNoted(N);
    KeAcquireSpinLock(&NotesLock,&Q);
    Last=!N->Users&&!N->Pending;
    if(Last&&NotesNow==N)NotesNow=NULL;
    KeReleaseSpinLock(&NotesLock,Q);
  }while(!Last);
  ZwClose(N->Key);ExFreePoolWithTag(N,NOTES_TAG);
}
MTK_AUDIO_NOTES *MtkAudioNotesAcquire(PDEVICE_OBJECT Fdo,PDEVICE_OBJECT Pdo){
  KIRQL Q;MTK_AUDIO_NOTES *N;HANDLE Thread=NULL;OBJECT_ATTRIBUTES A;
  if(!Fdo||!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return NULL;
  KeAcquireSpinLock(&NotesLock,&Q);
  N=NotesNow&&NotesNow->Pdo==Pdo?NotesNow:NULL;
  if(N)N->Users++;
  KeReleaseSpinLock(&NotesLock,Q);
  if(N)return N;
  N=(MTK_AUDIO_NOTES *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof *N,NOTES_TAG);
  if(!N)return NULL;
  N->Pdo=Pdo;N->Users=1;KeInitializeEvent(&N->Wake,SynchronizationEvent,FALSE);
  if(!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_QUERY_VALUE|KEY_SET_VALUE,&N->Key))){
    ExFreePoolWithTag(N,NOTES_TAG);return NULL;
  }
  ULONG BootDiagnostics=0;
  N->BootDiagnostics=ReadDword(N->Key,L"MtkAudioBootDiagnostics",&BootDiagnostics)==1&&BootDiagnostics==1;
  for(ULONG Owner=0;Owner<MtkAudioAttemptOwners;Owner++){
    NOTE_OWNER *O=&N->Owner[Owner];
    if(ReadDword(N->Key,Names[Owner].Marker,&O->Marker)<0)O->Marker=MAXULONG;
    const int Retry=ReadDword(N->Key,Names[Owner].Retry,&O->Retry);
    if(Retry<0)O->Retry=0;
    O->RetryKept=Retry!=0;
    if(ReadDword(N->Key,Names[Owner].Build,&O->Build)<0)O->Build=0;
  }
  /* The driver object, not the FDO: the thread can outlive the device. */
  InitializeObjectAttributes(&A,NULL,OBJ_KERNEL_HANDLE,NULL,NULL);
  if(!NT_SUCCESS(IoCreateSystemThread(Fdo->DriverObject,&Thread,THREAD_ALL_ACCESS,&A,NULL,NULL,NotesThread,N))){
    ZwClose(N->Key);ExFreePoolWithTag(N,NOTES_TAG);return NULL;
  }
  ZwClose(Thread);
  KeAcquireSpinLock(&NotesLock,&Q);NotesNow=N;KeReleaseSpinLock(&NotesLock,Q);
  return N;
}
BOOLEAN MtkAudioBootDiagnostics(const MTK_AUDIO_NOTES *N){return N&&N->BootDiagnostics;}
/* The event is set under the lock: the thread cannot free it meanwhile. */
void MtkAudioNotesRelease(MTK_AUDIO_NOTES *N){
  KIRQL Q;
  if(!N)return;
  KeAcquireSpinLock(&NotesLock,&Q);
  if(!--N->Users)(void)KeSetEvent(&N->Wake,IO_NO_INCREMENT,FALSE);
  KeReleaseSpinLock(&NotesLock,Q);
}
/* NotesLock held. */
static void Noted(MTK_AUDIO_NOTES *N,ULONG Bits){N->Pending|=Bits;(void)KeSetEvent(&N->Wake,IO_NO_INCREMENT,FALSE);}
void MtkAudioAttemptOpen(MTK_AUDIO_NOTES *N,ULONG Owner,MTK_AUDIO_ATTEMPT *Out){
  KIRQL Q;
  if(!Out)return;
  Out->Result=MtkAudioAttemptClean;Out->Previous=0;Out->Retry=0;
  if(!N||Owner>=MtkAudioAttemptOwners)return;
  KeAcquireSpinLock(&NotesLock,&Q);
  NOTE_OWNER *O=&N->Owner[Owner];
  MtkAudioAttemptDecide(O->Marker,O->Retry,O->Build,MTK_AUDIO_DRIVER_BUILD,Out);
  /* The build owns every marker written from here on. */
  if(O->Build!=MTK_AUDIO_DRIVER_BUILD){O->Build=MTK_AUDIO_DRIVER_BUILD;Noted(N,NOTE(Owner,NoteBuild));}
  if(Out->Result==MtkAudioAttemptRetried){O->Retry=Out->Retry;O->RetryKept=TRUE;Noted(N,NOTE(Owner,NoteRetry));}
  else if(O->RetryKept){O->Retry=0;O->RetryKept=FALSE;Noted(N,NOTE(Owner,NoteRetry));}
  KeReleaseSpinLock(&NotesLock,Q);
}
static void Mark(MTK_AUDIO_NOTES *N,ULONG Owner,ULONG Marker){
  KIRQL Q;
  if(!N||Owner>=MtkAudioAttemptOwners)return;
  KeAcquireSpinLock(&NotesLock,&Q);
  /* A marker that is already absent stays unwritten. */
  if(N->Owner[Owner].Marker!=Marker){N->Owner[Owner].Marker=Marker;Noted(N,NOTE(Owner,NoteMarker));}
  KeReleaseSpinLock(&NotesLock,Q);
}
void MtkAudioAttemptMark(MTK_AUDIO_NOTES *N,ULONG Owner,ULONG Stage){Mark(N,Owner,0x100u|(Stage&0xffu));}
void MtkAudioAttemptClear(MTK_AUDIO_NOTES *N,ULONG Owner){Mark(N,Owner,0);}
static void Record(MTK_AUDIO_NOTES *N,ULONG Owner,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
  KIRQL Q;
  if(!N)return;
  const ULONG Time=RecordTime();
  KeAcquireSpinLock(&NotesLock,&Q);
  NOTE_OWNER *O=&N->Owner[Owner];
  O->Stage=Stage;O->Status=Status;O->Location=Location;O->Value=Value;O->Time=Time;
  Noted(N,NOTE(Owner,NoteRecord));
  KeReleaseSpinLock(&NotesLock,Q);
}
/* The three owners' records and markers (AudioHardware.h, CaptureKernel.h,
 * FmRecord.h). */
void MtkAudioRecordStart(MTK_AUDIO_NOTES *N,ULONG Stage,NTSTATUS S,ULONG L,ULONG V){Record(N,MtkAudioAttemptSpeaker,Stage,S,L,V);}
void MtkCaptureRecord(MTK_AUDIO_NOTES *N,ULONG Stage,NTSTATUS S,ULONG L,ULONG V){Record(N,MtkAudioAttemptMicrophone,Stage,S,L,V);}
void MtkFmCaptureRecord(MTK_AUDIO_NOTES *N,ULONG Stage,NTSTATUS S,ULONG L,ULONG V){Record(N,MtkAudioAttemptFm,Stage,S,L,V);}
void MtkAudioRecordStartCleanup(MTK_AUDIO_NOTES *N,NTSTATUS Original,NTSTATUS Cleanup){
  KIRQL Q;
  if(!N)return;
  KeAcquireSpinLock(&NotesLock,&Q);N->Original=Original;N->Cleanup=Cleanup;Noted(N,NOTE_CLEANUP);KeReleaseSpinLock(&NotesLock,Q);
}
void MtkAudioRecordRender(MTK_AUDIO_NOTES *N,const void *Record,ULONG Bytes){
  KIRQL Q;
  if(!N||!Record||Bytes!=sizeof N->Render)return;
  KeAcquireSpinLock(&NotesLock,&Q);RtlCopyMemory(&N->Render,Record,sizeof N->Render);Noted(N,NOTE_RENDER);KeReleaseSpinLock(&NotesLock,Q);
}
void MtkAudioAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *Attempt){MtkAudioAttemptOpen(N,MtkAudioAttemptSpeaker,Attempt);}
void MtkAudioAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){MtkAudioAttemptMark(N,MtkAudioAttemptSpeaker,Stage);}
void MtkAudioAttemptEnd(MTK_AUDIO_NOTES *N){MtkAudioAttemptClear(N,MtkAudioAttemptSpeaker);}
void MtkCaptureAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *Attempt){MtkAudioAttemptOpen(N,MtkAudioAttemptMicrophone,Attempt);}
void MtkCaptureAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){MtkAudioAttemptMark(N,MtkAudioAttemptMicrophone,Stage);}
void MtkCaptureAttemptEnd(MTK_AUDIO_NOTES *N){MtkAudioAttemptClear(N,MtkAudioAttemptMicrophone);}
void MtkFmCaptureAttemptBegin(MTK_AUDIO_NOTES *N,MTK_AUDIO_ATTEMPT *Attempt){MtkAudioAttemptOpen(N,MtkAudioAttemptFm,Attempt);}
void MtkFmCaptureAttemptStage(MTK_AUDIO_NOTES *N,ULONG Stage){MtkAudioAttemptMark(N,MtkAudioAttemptFm,Stage);}
void MtkFmCaptureAttemptEnd(MTK_AUDIO_NOTES *N){MtkAudioAttemptClear(N,MtkAudioAttemptFm);}
