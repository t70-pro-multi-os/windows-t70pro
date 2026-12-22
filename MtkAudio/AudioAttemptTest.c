// SPDX-License-Identifier: BSD-2-Clause-Patent
/* AudioAttempt.c (the attempt markers of the speaker, the microphone and the
 * FM capture) against a model of the Device Parameters key. */
#include <ntddk.h>
#include "AudioHardware.h"
#include "CaptureKernel.h"
#include "FmRecord.h"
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
static const struct {
  void (*Begin)(PDEVICE_OBJECT,MTK_AUDIO_ATTEMPT *);void (*Stage)(PDEVICE_OBJECT,ULONG);void (*End)(PDEVICE_OBJECT);
  const char *Marker,*Retry,*Build;ULONG First,Later;
} Owners[MtkAudioAttemptOwners]={
  {MtkAudioAttemptBegin,MtkAudioAttemptStage,MtkAudioAttemptEnd,
   "MtkStartAttempt","MtkStartRetry","MtkStartBuild",MtkAudioStageAmpIdentify,MtkAudioStageSpeaker},
  {MtkCaptureAttemptBegin,MtkCaptureAttemptStage,MtkCaptureAttemptEnd,
   "MtkCaptureAttempt","MtkCaptureRetry","MtkCaptureBuild",MtkCaptureStageCodec,MtkCaptureStageRun},
  {MtkFmCaptureAttemptBegin,MtkFmCaptureAttemptStage,MtkFmCaptureAttemptEnd,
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
int main(void){
  const ULONG Build=MTK_AUDIO_DRIVER_BUILD;
  C(Build&&Build!=OLD_BUILD);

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
    const ULONG First=0x100u|Owners[O].First,Later=0x100u|Owners[O].Later;
#define BEGIN() Owners[O].Begin(&Pdo,&A)
#define STAGE(X) Owners[O].Stage(&Pdo,X)
#define END() Owners[O].End(&Pdo)

    /* ---- a marker left by a driver that wrote no build value: recorded, and
     * the new build owns the values from here on ---- */
    PutOthers(O);Put(Marker,REG_DWORD,4,First);
    unsigned F=Flushes;BEGIN();
    C(A.Result==MtkAudioAttemptOtherBuild&&A.Previous==First&&!A.Retry);
    C(Has(Owned,Build)&&Has(Marker,First)&&Absent(Retry)&&Flushes==F+1&&Opens==Closes);
    STAGE(Later);C(Has(Marker,Later)&&Flushes==F+2);
    END();C(Absent(Marker)&&Flushes==F+3);
    END();C(Flushes==F+3); /* nothing deleted, nothing flushed */
    { unsigned W=Writes;BEGIN();C(A.Result==MtkAudioAttemptClean&&!A.Previous&&Writes==W&&Flushes==F+3); }

    /* ---- an attempt that never returns on any boot: every boot tries again
     * and counts; the first clean one deletes the count ---- */
    for(ULONG Boot=1;Boot<=300;Boot++){
      STAGE(First);BEGIN();
      C(A.Result==MtkAudioAttemptRetried&&A.Previous==First&&A.Retry==(Boot<0xff?Boot:0xff)&&Has(Retry,A.Retry)&&Has(Marker,First));
    }
    STAGE(Later);END();BEGIN();
    C(A.Result==MtkAudioAttemptClean&&Absent(Retry)&&Has(Owned,Build));
    STAGE(Later);BEGIN();C(A.Result==MtkAudioAttemptRetried&&A.Retry==1);END();
    C(OthersKept(O));

    /* ---- another build mid-count: counted from 0 ---- */
    PutOthers(O);Put(Marker,REG_DWORD,4,Later);Put(Retry,REG_DWORD,4,1);Put(Owned,REG_DWORD,4,OLD_BUILD);
    BEGIN();C(A.Result==MtkAudioAttemptOtherBuild&&A.Previous==Later&&Has(Owned,Build)&&Absent(Retry));

    /* ---- values that cannot be read: a marker counts as found (MAXULONG), a
     * count as 0 (and is replaced), a build as none ---- */
    PutOthers(O);Put(Owned,REG_DWORD,4,Build);Put(Marker,REG_SZ_TYPE,4,First);
    BEGIN();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG);
    Put(Marker,REG_DWORD,2,First);Put(Retry,REG_SZ_TYPE,4,1);
    BEGIN();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG&&Has(Retry,1));
    Put(Marker,REG_BINARY,8,First); /* larger than a DWORD: STATUS_BUFFER_OVERFLOW */
    BEGIN();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG&&A.Retry==2);
    Put(Marker,REG_DWORD,4,First);QueryFail=Marker;
    BEGIN();C(A.Result==MtkAudioAttemptRetried&&A.Previous==MAXULONG&&A.Retry==3);QueryFail=NULL;
    PutOthers(O);Put(Retry,REG_SZ_TYPE,4,1);Put(Owned,REG_DWORD,4,Build);
    BEGIN();C(A.Result==MtkAudioAttemptClean&&Absent(Retry));
    PutOthers(O);Put(Marker,REG_DWORD,4,First);Put(Retry,REG_DWORD,4,1);Put(Owned,REG_SZ_TYPE,4,Build);
    BEGIN();C(A.Result==MtkAudioAttemptOtherBuild&&Has(Owned,Build)&&Absent(Retry));
    Put(Marker,REG_DWORD,4,First);QueryFail=Owned;
    BEGIN();C(A.Result==MtkAudioAttemptOtherBuild);QueryFail=NULL;

    /* ---- writes refused: nothing written, no flush ---- */
    PutOthers(O);SetFail=Owned;F=Flushes;
    BEGIN();C(A.Result==MtkAudioAttemptClean&&Absent(Owned)&&Flushes==F);
    SetFail=Marker;STAGE(First);C(Absent(Marker)&&Flushes==F);
    PutOthers(O);STAGE(First);DeleteFail=Marker;F=Flushes;END();C(Has(Marker,First)&&Flushes==F);DeleteFail=NULL;
    C(OthersKept(O));

    /* ---- no Device Parameters key: no marker read or written ---- */
    Wipe();KeyFail=1;
    { unsigned N=Opens;
      BEGIN();C(A.Result==MtkAudioAttemptClean&&!A.Previous);
      STAGE(First);END();C(Opens==N&&Absent(Marker)); }
    KeyFail=0;

    /* ---- parameters and IRQL: nothing opened ---- */
    { unsigned N=Opens;
      A.Result=A.Previous=A.Retry=7;Owners[O].Begin(NULL,&A);C(!A.Result&&!A.Previous&&!A.Retry);
      Owners[O].Begin(&Pdo,NULL);Owners[O].Stage(NULL,1);Owners[O].End(NULL);
      Irql=DISPATCH_LEVEL;BEGIN();STAGE(1);END();Irql=0;
      C(Opens==N); }
    STAGE(0x1ff);C(Has(Marker,0x1ff));END();C(Opens==Closes);
  }
  { unsigned N=Opens;
    A.Result=7;MtkAudioAttemptOpen(&Pdo,MtkAudioAttemptOwners,&A);C(!A.Result);
    MtkAudioAttemptMark(&Pdo,MtkAudioAttemptOwners,1);MtkAudioAttemptClear(&Pdo,MtkAudioAttemptOwners);
    C(Opens==N); }
  printf("AudioAttemptTest passed (%u checks)\n",Checks);
  return 0;
}
