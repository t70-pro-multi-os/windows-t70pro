// SPDX-License-Identifier: BSD-2-Clause-Patent
/* FmRecord.c (records and attempt marker) against a fake registry. */
#include <ntddk.h>
#include "FmRecord.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
static unsigned char Irql;
unsigned char KeGetCurrentIrql(void){return Irql;}
ULONG DbgPrintEx(ULONG A,ULONG B,const char *F,...){(void)A;(void)B;(void)F;return 0;}
static struct _DEVICE_OBJECT Pdo;
static unsigned Opens,Closes,KeyFail,Flushes,Deletes;static ULONG Values[4];static unsigned Sets;
static int Present,BadType,QueryError;static ULONG Marker;static ULONG LastAccess;
static int NameIs(const UNICODE_STRING *N,const char *S){
  size_t L=strlen(S);if(N->Length!=L*2)return 0;for(size_t I=0;I<L;I++)if(N->Buffer[I]!=(WCHAR)S[I])return 0;return 1;
}
void RtlInitUnicodeString(UNICODE_STRING *U,PCWSTR S){size_t L=0;while(S[L])L++;U->Buffer=(WCHAR *)S;U->Length=(USHORT)(L*2);U->MaximumLength=(USHORT)(L*2+2);}
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT D,ULONG T,ULONG A,HANDLE *K){
  C(D==&Pdo&&T==PLUGPLAY_REGKEY_DEVICE&&(A==KEY_SET_VALUE||A==KEY_QUERY_VALUE)&&Irql==0);
  if(KeyFail)return STATUS_UNSUCCESSFUL;LastAccess=A;Opens++;*K=(HANDLE)(uintptr_t)0xe1;return 0;
}
NTSTATUS ZwClose(HANDLE H){C(H==(HANDLE)(uintptr_t)0xe1);Closes++;return 0;}
NTSTATUS ZwSetValueKey(HANDLE K,UNICODE_STRING *N,ULONG Title,ULONG Type,void *Data,ULONG Size){
  static const char *Names[4]={"MtkFmCaptureStage","MtkFmCaptureStatus","MtkFmCaptureLocation","MtkFmCaptureValue"};
  C(K==(HANDLE)(uintptr_t)0xe1&&!Title&&Type==REG_DWORD&&Size==4&&LastAccess==KEY_SET_VALUE);
  if(NameIs(N,"MtkFmCaptureAttempt")){memcpy(&Marker,Data,4);Present=1;return 0;}
  C(NameIs(N,Names[Sets%4]));memcpy(&Values[Sets%4],Data,4);Sets++;return 0;
}
NTSTATUS ZwQueryValueKey(HANDLE K,UNICODE_STRING *N,KEY_VALUE_INFORMATION_CLASS Class,void *Out,ULONG Length,ULONG *Result){
  C(K==(HANDLE)(uintptr_t)0xe1&&NameIs(N,"MtkFmCaptureAttempt")&&Class==KeyValuePartialInformation&&Out&&Result&&
    Length>=sizeof(KEY_VALUE_PARTIAL_INFORMATION)+sizeof(ULONG)-1&&LastAccess==KEY_QUERY_VALUE);
  if(QueryError)return STATUS_IO_DEVICE_ERROR;
  if(!Present)return STATUS_OBJECT_NAME_NOT_FOUND;
  KEY_VALUE_PARTIAL_INFORMATION *I=(KEY_VALUE_PARTIAL_INFORMATION *)Out;
  I->TitleIndex=0;I->Type=BadType?1u:REG_DWORD;I->DataLength=4;memcpy(I->Data,&Marker,4);
  *Result=(ULONG)(offsetof(KEY_VALUE_PARTIAL_INFORMATION,Data)+4);return 0;
}
NTSTATUS ZwDeleteValueKey(HANDLE K,UNICODE_STRING *N){
  C(K==(HANDLE)(uintptr_t)0xe1&&NameIs(N,"MtkFmCaptureAttempt")&&LastAccess==KEY_SET_VALUE);
  if(!Present)return STATUS_OBJECT_NAME_NOT_FOUND;Present=0;Deletes++;return 0;
}
NTSTATUS ZwFlushKey(HANDLE K){C(K==(HANDLE)(uintptr_t)0xe1);Flushes++;return 0;}
int main(void){
  /* Records: four values in order, keys closed, PASSIVE only. */
  MtkFmCaptureRecord(&Pdo,MtkFmCaptureStageConnsys,STATUS_IO_DEVICE_ERROR,0xc78,0xc);
  C(Sets==4&&Values[0]==0x34&&Values[1]==(ULONG)STATUS_IO_DEVICE_ERROR&&Values[2]==0xc78&&Values[3]==0xc&&Opens==Closes);
  Irql=DISPATCH_LEVEL;MtkFmCaptureRecord(&Pdo,0x30,0,0,0);Irql=0;C(Sets==4);
  MtkFmCaptureRecord(NULL,0x30,0,0,0);C(Sets==4);
  KeyFail=1;MtkFmCaptureRecord(&Pdo,0x30,0,0,0);KeyFail=0;C(Sets==4&&Opens==Closes);
  /* Marker: absent -> begin succeeds; stage writes and flushes; end deletes. */
  ULONG Previous=7;
  C(MtkFmCaptureAttemptBegin(&Pdo,&Previous)==STATUS_SUCCESS&&!Previous);
  unsigned F=Flushes;MtkFmCaptureAttemptStage(&Pdo,MtkFmCaptureStageRun);
  C(Present&&Marker==0x139&&Flushes==F+1);
  /* Left behind (bugcheck during an FM open or first RUN): refused. */
  C(MtkFmCaptureAttemptBegin(&Pdo,&Previous)==STATUS_DEVICE_NOT_READY&&Previous==0x139);
  BadType=1;C(MtkFmCaptureAttemptBegin(&Pdo,&Previous)==STATUS_DEVICE_NOT_READY&&Previous==MAXULONG);BadType=0;
  MtkFmCaptureAttemptEnd(&Pdo);C(!Present&&Deletes==1&&Flushes==F+2);
  MtkFmCaptureAttemptEnd(&Pdo);C(Deletes==1&&Flushes==F+2&&Opens==Closes);
  /* A registry that cannot be read keeps the FM endpoint off. */
  QueryError=1;C(MtkFmCaptureAttemptBegin(&Pdo,&Previous)==STATUS_DEVICE_NOT_READY&&Previous==MAXULONG);QueryError=0;
  /* No key at all (no Device Parameters): not a left-over attempt. */
  KeyFail=1;C(MtkFmCaptureAttemptBegin(&Pdo,&Previous)==STATUS_SUCCESS&&!Previous);
  MtkFmCaptureAttemptStage(&Pdo,0x31);C(!Present);KeyFail=0;
  C(MtkFmCaptureAttemptBegin(&Pdo,NULL)==STATUS_INVALID_PARAMETER);
  Irql=DISPATCH_LEVEL;C(MtkFmCaptureAttemptBegin(&Pdo,&Previous)==STATUS_SUCCESS);
  MtkFmCaptureAttemptStage(&Pdo,0x31);C(!Present);Irql=0;
  C(Opens==Closes);
  printf("FmRecordTest passed (%u checks)\n",Checks);
  return 0;
}
