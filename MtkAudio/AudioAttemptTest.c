// SPDX-License-Identifier: BSD-2-Clause-Patent
/* AudioAttempt.c (the speaker's and the microphone's attempt markers and
 * their bounded retry budget) against a model of the Device Parameters key. */
#include <ntddk.h>
#include "AudioHardware.h"
#include "CaptureKernel.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
static unsigned char Irql;
unsigned char KeGetCurrentIrql(void){return Irql;}
static struct _DEVICE_OBJECT Pdo;
ULONG DbgPrintEx(ULONG A,ULONG B,const char *F,...){(void)A;(void)B;(void)F;return 0;}
#define REG_SZ_TYPE 1u
#define OLD_BUILD 0x00030005u /* 0.3.0.5 */
/* ---- Device Parameters: named values ---- */
typedef struct {char Name[24];ULONG Type,Length,Data;int Present;} VALUE;
static VALUE Values[12];
static unsigned Opens,Closes,Flushes,Writes,KeyFail;static ULONG LastAccess;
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
  V->Type=Type;V->Length=Length;V->Data=Data;V->Present=1;
}
static void Wipe(void){memset(Values,0,sizeof Values);QueryFail=SetFail=DeleteFail=NULL;}
static int Has(const char *S,ULONG Data){VALUE *V=Find(NULL,S);return V&&V->Type==REG_DWORD&&V->Length==4&&V->Data==Data;}
static int Absent(const char *S){return !Find(NULL,S);}
void RtlInitUnicodeString(UNICODE_STRING *U,PCWSTR S){size_t L=0;while(S[L])L++;U->Buffer=(WCHAR *)S;U->Length=(USHORT)(L*2);U->MaximumLength=(USHORT)(L*2+2);}
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT D,ULONG T,ULONG A,HANDLE *K){
  C(D==&Pdo&&T==PLUGPLAY_REGKEY_DEVICE&&K&&Irql==PASSIVE_LEVEL&&(A==KEY_SET_VALUE||A==(KEY_QUERY_VALUE|KEY_SET_VALUE)));
  if(KeyFail)return STATUS_UNSUCCESSFUL;LastAccess=A;Opens++;*K=(HANDLE)(uintptr_t)0xe1;return 0;
}
NTSTATUS ZwClose(HANDLE H){C(H==(HANDLE)(uintptr_t)0xe1);Closes++;return 0;}
NTSTATUS ZwQueryValueKey(HANDLE K,UNICODE_STRING *N,KEY_VALUE_INFORMATION_CLASS Class,void *Out,ULONG Length,ULONG *Result){
  C(K==(HANDLE)(uintptr_t)0xe1&&N&&Class==KeyValuePartialInformation&&Out&&Result&&(LastAccess&KEY_QUERY_VALUE));
  if(QueryFail&&NameIs(N,QueryFail))return STATUS_IO_DEVICE_ERROR;
  VALUE *V=Find(N,NULL);if(!V)return STATUS_OBJECT_NAME_NOT_FOUND;
  ULONG Need=(ULONG)offsetof(KEY_VALUE_PARTIAL_INFORMATION,Data)+V->Length;*Result=Need;
  if(Length<Need)return STATUS_BUFFER_OVERFLOW;
  KEY_VALUE_PARTIAL_INFORMATION *I=(KEY_VALUE_PARTIAL_INFORMATION *)Out;
  I->TitleIndex=0;I->Type=V->Type;I->DataLength=V->Length;memcpy(I->Data,&V->Data,V->Length<4?V->Length:4);return 0;
}
NTSTATUS ZwSetValueKey(HANDLE K,UNICODE_STRING *N,ULONG Title,ULONG Type,void *Data,ULONG Size){
  C(K==(HANDLE)(uintptr_t)0xe1&&N&&!Title&&Type==REG_DWORD&&Data&&Size==4&&(LastAccess&KEY_SET_VALUE));
  if(SetFail&&NameIs(N,SetFail))return STATUS_IO_DEVICE_ERROR;
  char S[24];size_t L=N->Length/2;C(L<sizeof S);for(size_t I=0;I<L;I++)S[I]=(char)N->Buffer[I];S[L]=0;
  ULONG V;memcpy(&V,Data,4);Put(S,REG_DWORD,4,V);Writes++;return 0;
}
NTSTATUS ZwDeleteValueKey(HANDLE K,UNICODE_STRING *N){
  C(K==(HANDLE)(uintptr_t)0xe1&&N&&(LastAccess&KEY_SET_VALUE));
  if(DeleteFail&&NameIs(N,DeleteFail))return STATUS_IO_DEVICE_ERROR;
  VALUE *V=Find(N,NULL);if(!V)return STATUS_OBJECT_NAME_NOT_FOUND;V->Present=0;Writes++;return 0;
}
NTSTATUS ZwFlushKey(HANDLE K){C(K==(HANDLE)(uintptr_t)0xe1);Flushes++;return 0;}

static MTK_AUDIO_ATTEMPT A;
static NTSTATUS Speaker(void){return MtkAudioAttemptBegin(&Pdo,&A);}
static NTSTATUS Microphone(void){return MtkCaptureAttemptBegin(&Pdo,&A);}
int main(void){
  const ULONG Build=MTK_AUDIO_DRIVER_BUILD;
  C(Build&&Build!=OLD_BUILD);

  /* ---- the policy alone ---- */
  MtkAudioAttemptDecide(0,0,0,Build,&A);C(A.Result==MtkAudioAttemptClean&&!A.Previous&&!A.Retry);
  MtkAudioAttemptDecide(0,7,OLD_BUILD,Build,&A);C(A.Result==MtkAudioAttemptClean&&!A.Retry);
  /* No build value: left by a driver that wrote none. */
  MtkAudioAttemptDecide(0x108,0,0,Build,&A);C(A.Result==MtkAudioAttemptOtherBuild&&A.Previous==0x108&&!A.Retry);
  MtkAudioAttemptDecide(0x108,1,OLD_BUILD,Build,&A);C(A.Result==MtkAudioAttemptOtherBuild&&!A.Retry);
  MtkAudioAttemptDecide(0x104,0,Build,Build,&A);C(A.Result==MtkAudioAttemptRetried&&A.Retry==1);
  MtkAudioAttemptDecide(0x104,MTK_AUDIO_ATTEMPT_RETRIES,Build,Build,&A);
  C(A.Result==MtkAudioAttemptDeferred&&A.Retry==MTK_AUDIO_ATTEMPT_RETRIES+1);
  MtkAudioAttemptDecide(0x104,0xfe,Build,Build,&A);C(A.Result==MtkAudioAttemptDeferred&&A.Retry==0xff);
  MtkAudioAttemptDecide(0x104,MAXULONG,Build,Build,&A);C(A.Result==MtkAudioAttemptDeferred&&A.Retry==0xff);
  MtkAudioAttemptDecide(MAXULONG,0,Build,Build,&A);C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG);
  A.Result=MtkAudioAttemptDeferred;A.Retry=2;A.Previous=0x10a;
  C(MTK_AUDIO_ATTEMPT_LOCATION(A)==0x302u&&MTK_AUDIO_ATTEMPT_FOUND(A)==0x010a0000u);
  A.Previous=MAXULONG;C(MTK_AUDIO_ATTEMPT_FOUND(A)==0xffff0000u);

  /* ---- a marker left by an earlier driver that wrote no build value: the
   * new build starts at once and owns the values from here on ---- */
  Wipe();Put("MtkStartAttempt",REG_DWORD,4,0x108);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptOtherBuild&&A.Previous==0x108&&!A.Retry);
  C(Has("MtkStartBuild",Build)&&Has("MtkStartAttempt",0x108)&&Absent("MtkStartRetry")&&Flushes==1&&Opens==Closes);
  MtkAudioAttemptStage(&Pdo,MtkAudioStageBoard);C(Has("MtkStartAttempt",0x10a)&&Flushes==2);
  MtkAudioAttemptEnd(&Pdo);C(Absent("MtkStartAttempt")&&Flushes==3);
  MtkAudioAttemptEnd(&Pdo);C(Flushes==3); /* nothing deleted, nothing flushed */
  { unsigned W=Writes;C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean&&!A.Previous&&Writes==W&&Flushes==3); }

  /* ---- this build interrupted twice in a row: retried once, then one start
   * deferred with the marker cleared, then a fresh budget ---- */
  MtkAudioAttemptStage(&Pdo,MtkAudioStageAmpIdentify);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried&&A.Previous==0x104&&A.Retry==1&&Has("MtkStartRetry",1));
  MtkAudioAttemptStage(&Pdo,MtkAudioStageAmpIdentify);
  { unsigned F=Flushes;
    C(Speaker()==STATUS_DEVICE_NOT_READY&&A.Result==MtkAudioAttemptDeferred&&A.Previous==0x104&&A.Retry==2);
    C(Absent("MtkStartAttempt")&&Absent("MtkStartRetry")&&Has("MtkStartBuild",Build)&&Flushes==F+1); }
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean);
  /* A retried attempt that returned: the count goes at the next start. */
  MtkAudioAttemptStage(&Pdo,MtkAudioStageSpeaker);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried&&Has("MtkStartRetry",1));
  MtkAudioAttemptEnd(&Pdo);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean&&Absent("MtkStartRetry"));
  MtkAudioAttemptStage(&Pdo,MtkAudioStageSpeaker);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried&&A.Retry==1);
  MtkAudioAttemptEnd(&Pdo);

  /* ---- an attempt that never returns on any boot: never two deferred
   * starts in a row, never more than RETRIES + 1 started in a row ---- */
  Wipe();
  { unsigned Started=0,Deferred=0,Run=0,Longest=0;int WasDeferred=0;
    for(unsigned Boot=0;Boot<30;Boot++){
      NTSTATUS S=Speaker();
      if(S==STATUS_DEVICE_NOT_READY){C(!WasDeferred);WasDeferred=1;Deferred++;Run=0;continue;}
      C(S==STATUS_SUCCESS);WasDeferred=0;Started++;if(++Run>Longest)Longest=Run;
      MtkAudioAttemptStage(&Pdo,MtkAudioStageAfePower);
    }
    C(Started==20&&Deferred==10&&Longest==MTK_AUDIO_ATTEMPT_RETRIES+1); }

  /* ---- another build mid-count: a fresh budget ---- */
  Wipe();Put("MtkStartAttempt",REG_DWORD,4,0x107);Put("MtkStartRetry",REG_DWORD,4,1);Put("MtkStartBuild",REG_DWORD,4,OLD_BUILD);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptOtherBuild&&Has("MtkStartBuild",Build)&&Absent("MtkStartRetry"));

  /* ---- values that cannot be read: a marker counts as found (MAXULONG), a
   * count as 0 (and is replaced), a build as none ---- */
  Wipe();Put("MtkStartBuild",REG_DWORD,4,Build);Put("MtkStartAttempt",REG_SZ_TYPE,4,0x108);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG);
  Put("MtkStartAttempt",REG_DWORD,2,0x108);Put("MtkStartRetry",REG_SZ_TYPE,4,1);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG&&Has("MtkStartRetry",1));
  Put("MtkStartAttempt",REG_BINARY,8,0x108); /* larger than a DWORD: STATUS_BUFFER_OVERFLOW */
  C(Speaker()==STATUS_DEVICE_NOT_READY&&A.Previous==MAXULONG&&Absent("MtkStartAttempt"));
  Put("MtkStartAttempt",REG_DWORD,4,0x105);QueryFail="MtkStartAttempt";
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG);QueryFail=NULL;
  Wipe();Put("MtkStartRetry",REG_SZ_TYPE,4,1);Put("MtkStartBuild",REG_DWORD,4,Build);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean&&Absent("MtkStartRetry"));
  Wipe();Put("MtkStartAttempt",REG_DWORD,4,0x104);Put("MtkStartRetry",REG_DWORD,4,1);Put("MtkStartBuild",REG_SZ_TYPE,4,Build);
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptOtherBuild&&Has("MtkStartBuild",Build)&&Absent("MtkStartRetry"));
  Put("MtkStartAttempt",REG_DWORD,4,0x104);QueryFail="MtkStartBuild";
  C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptOtherBuild);QueryFail=NULL;

  /* ---- writes refused: the decision stands; nothing written, no flush ---- */
  Wipe();SetFail="MtkStartBuild";
  { unsigned F=Flushes;C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean&&Absent("MtkStartBuild")&&Flushes==F); }
  SetFail="MtkStartAttempt";
  { unsigned F=Flushes;MtkAudioAttemptStage(&Pdo,1);C(Absent("MtkStartAttempt")&&Flushes==F); }
  Wipe();Put("MtkStartAttempt",REG_DWORD,4,0x104);Put("MtkStartRetry",REG_DWORD,4,1);Put("MtkStartBuild",REG_DWORD,4,Build);
  DeleteFail="MtkStartAttempt";
  C(Speaker()==STATUS_DEVICE_NOT_READY&&A.Result==MtkAudioAttemptDeferred&&Absent("MtkStartRetry"));
  /* The marker stayed; with its count gone the next start retries it. */
  DeleteFail=NULL;C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried);

  /* ---- no Device Parameters key: no marker read or written ---- */
  Wipe();KeyFail=1;
  { unsigned O=Opens;
    C(Speaker()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean&&!A.Previous);
    MtkAudioAttemptStage(&Pdo,1);MtkAudioAttemptEnd(&Pdo);C(Opens==O&&Absent("MtkStartAttempt")); }
  KeyFail=0;

  /* ---- parameters and IRQL: nothing opened ---- */
  { unsigned O=Opens;
    A.Result=A.Previous=A.Retry=7;C(MtkAudioAttemptBegin(NULL,&A)==STATUS_INVALID_PARAMETER&&!A.Result&&!A.Previous&&!A.Retry);
    C(MtkAudioAttemptOpen(&Pdo,MtkAudioAttemptOwners,&A)==STATUS_INVALID_PARAMETER);
    C(MtkAudioAttemptBegin(&Pdo,NULL)==STATUS_INVALID_PARAMETER);
    Irql=DISPATCH_LEVEL;C(Speaker()==STATUS_INVALID_PARAMETER);
    MtkAudioAttemptStage(&Pdo,1);MtkAudioAttemptEnd(&Pdo);Irql=0;
    MtkAudioAttemptMark(NULL,MtkAudioAttemptSpeaker,1);MtkAudioAttemptMark(&Pdo,MtkAudioAttemptOwners,1);
    MtkAudioAttemptClear(&Pdo,MtkAudioAttemptOwners);
    C(Opens==O); }
  MtkAudioAttemptStage(&Pdo,0x1ff);C(Has("MtkStartAttempt",0x1ff));MtkAudioAttemptEnd(&Pdo);

  /* ---- the microphone: its own marker, count and build ---- */
  Wipe();Put("MtkStartAttempt",REG_DWORD,4,0x104);Put("MtkStartRetry",REG_DWORD,4,1);Put("MtkStartBuild",REG_DWORD,4,Build);
  C(Microphone()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean&&Has("MtkCaptureBuild",Build));
  C(Has("MtkStartAttempt",0x104)&&Has("MtkStartRetry",1));
  MtkCaptureAttemptStage(&Pdo,MtkCaptureStageCodec);C(Has("MtkCaptureAttempt",0x122)&&Has("MtkStartAttempt",0x104));
  C(Microphone()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptRetried&&A.Previous==0x122&&Has("MtkCaptureRetry",1));
  MtkCaptureAttemptStage(&Pdo,MtkCaptureStageRun);
  C(Microphone()==STATUS_DEVICE_NOT_READY&&A.Previous==0x127&&Absent("MtkCaptureAttempt")&&Absent("MtkCaptureRetry"));
  C(Has("MtkStartAttempt",0x104)&&Has("MtkStartRetry",1));
  C(Speaker()==STATUS_DEVICE_NOT_READY&&A.Previous==0x104&&Absent("MtkStartAttempt"));
  MtkCaptureAttemptEnd(&Pdo);C(Absent("MtkCaptureAttempt"));
  C(Microphone()==STATUS_SUCCESS&&A.Result==MtkAudioAttemptClean);
  C(Opens==Closes);
  printf("AudioAttemptTest passed (%u checks)\n",Checks);
  return 0;
}
