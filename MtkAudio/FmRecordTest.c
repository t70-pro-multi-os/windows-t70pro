// SPDX-License-Identifier: BSD-2-Clause-Patent
/* FmRecord.c against a fake registry; the notes and the marker have their
 * own suite (AudioAttemptTest.c). */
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
#define KEY ((void *)(uintptr_t)0xe1)
static ULONG Values[4];static unsigned Sets,SetFail;
static int NameIs(const UNICODE_STRING *N,const char *S){
  size_t L=strlen(S);if(N->Length!=L*2)return 0;for(size_t I=0;I<L;I++)if(N->Buffer[I]!=(WCHAR)S[I])return 0;return 1;
}
void RtlInitUnicodeString(UNICODE_STRING *U,PCWSTR S){size_t L=0;while(S[L])L++;U->Buffer=(WCHAR *)S;U->Length=(USHORT)(L*2);U->MaximumLength=(USHORT)(L*2+2);}
/* The only registry call of the writer: no open, close or flush is linked. */
NTSTATUS ZwSetValueKey(HANDLE K,UNICODE_STRING *N,ULONG Title,ULONG Type,void *Data,ULONG Size){
  static const char *Names[4]={"MtkFmCaptureStage","MtkFmCaptureStatus","MtkFmCaptureLocation","MtkFmCaptureValue"};
  C(K==KEY&&!Title&&Type==REG_DWORD&&Size==4&&Irql==0);
  if(SetFail)return STATUS_IO_DEVICE_ERROR;
  C(NameIs(N,Names[Sets%4]));memcpy(&Values[Sets%4],Data,4);Sets++;return 0;
}
int main(void){
  /* The notes thread's writer: four values in order through its key; a
   * refused write is not an error of the caller. */
  MtkFmCaptureRecordKey(KEY,MtkFmCaptureStageConnsys,STATUS_IO_DEVICE_ERROR,0xc78,0xc,1700000000u);
  C(Sets==4&&Values[0]==0x34&&Values[1]==(ULONG)STATUS_IO_DEVICE_ERROR&&Values[2]==0xc78&&Values[3]==0xc);
  SetFail=1;MtkFmCaptureRecordKey(KEY,0x30,0,0,0,0);SetFail=0;C(Sets==4);
  printf("FmRecordTest passed (%u checks)\n",Checks);
  return 0;
}
