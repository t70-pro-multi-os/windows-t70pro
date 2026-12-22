// SPDX-License-Identifier: BSD-2-Clause-Patent
/* FmRecord.c against a fake registry; the marker has its own suite
 * (AudioAttemptTest.c). */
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
static unsigned Opens,Closes,KeyFail;static ULONG Values[4];static unsigned Sets;
static int NameIs(const UNICODE_STRING *N,const char *S){
  size_t L=strlen(S);if(N->Length!=L*2)return 0;for(size_t I=0;I<L;I++)if(N->Buffer[I]!=(WCHAR)S[I])return 0;return 1;
}
void RtlInitUnicodeString(UNICODE_STRING *U,PCWSTR S){size_t L=0;while(S[L])L++;U->Buffer=(WCHAR *)S;U->Length=(USHORT)(L*2);U->MaximumLength=(USHORT)(L*2+2);}
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT D,ULONG T,ULONG A,HANDLE *K){
  C(D==&Pdo&&T==PLUGPLAY_REGKEY_DEVICE&&A==KEY_SET_VALUE&&Irql==0);
  if(KeyFail)return STATUS_UNSUCCESSFUL;Opens++;*K=(HANDLE)(uintptr_t)0xe1;return 0;
}
NTSTATUS ZwClose(HANDLE H){C(H==(HANDLE)(uintptr_t)0xe1);Closes++;return 0;}
NTSTATUS ZwSetValueKey(HANDLE K,UNICODE_STRING *N,ULONG Title,ULONG Type,void *Data,ULONG Size){
  static const char *Names[4]={"MtkFmCaptureStage","MtkFmCaptureStatus","MtkFmCaptureLocation","MtkFmCaptureValue"};
  C(K==(HANDLE)(uintptr_t)0xe1&&!Title&&Type==REG_DWORD&&Size==4);
  C(NameIs(N,Names[Sets%4]));memcpy(&Values[Sets%4],Data,4);Sets++;return 0;
}
int main(void){
  /* Records: four values in order, keys closed, PASSIVE only. */
  MtkFmCaptureRecord(&Pdo,MtkFmCaptureStageConnsys,STATUS_IO_DEVICE_ERROR,0xc78,0xc);
  C(Sets==4&&Values[0]==0x34&&Values[1]==(ULONG)STATUS_IO_DEVICE_ERROR&&Values[2]==0xc78&&Values[3]==0xc&&Opens==Closes);
  Irql=DISPATCH_LEVEL;MtkFmCaptureRecord(&Pdo,0x30,0,0,0);Irql=0;C(Sets==4);
  MtkFmCaptureRecord(NULL,0x30,0,0,0);C(Sets==4);
  KeyFail=1;MtkFmCaptureRecord(&Pdo,0x30,0,0,0);KeyFail=0;C(Sets==4&&Opens==Closes);
  printf("FmRecordTest passed (%u checks)\n",Checks);
  return 0;
}
