// SPDX-License-Identifier: BSD-2-Clause-Patent
/* CaptureRecord.c (records, MTKAIF pin mapping, sleep) against fake
 * registry, clock, MMIO and timer edges. The attempt marker has its own
 * suite (AudioAttemptTest.c). */
#include <ntddk.h>
#include "CaptureKernel.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
static unsigned char Irql;
unsigned char KeGetCurrentIrql(void){return Irql;}
ULONG DbgPrintEx(ULONG A,ULONG B,const char *F,...){(void)A;(void)B;(void)F;return 0;}
static struct _DEVICE_OBJECT Pdo;
/* ---- GPIO page ---- */
static uint32_t Gpio[0x400];static unsigned Maps,Unmaps,FailMap,Reads;
void *MmMapIoSpaceEx(PHYSICAL_ADDRESS P,size_t N,ULONG F){
  C(P.QuadPart==0x10005000&&N==0x1000&&F==(PAGE_READONLY|PAGE_NOCACHE)&&Irql==0);
  if(FailMap)return NULL;Maps++;return Gpio;
}
void MmUnmapIoSpace(void *V,size_t N){C(V==(void *)Gpio&&N==0x1000);Unmaps++;}
ULONG READ_REGISTER_ULONG(volatile ULONG *P){C((uint32_t *)P>=Gpio&&(uint32_t *)P<Gpio+0x400);Reads++;return *P;}
static void Field(unsigned Pin,unsigned Mode){
  uint32_t *R=&Gpio[(0x300+(Pin/8)*0x10)/4];unsigned S=(Pin%8)*4;*R=(*R&~(7u<<S))|(Mode<<S);
}
static void StockPins(void){
  memset(Gpio,0,sizeof Gpio);
  static const unsigned Pins[4]={169,173,175,176};
  for(unsigned I=0;I<4;I++)Field(Pins[I],1);
  Gpio[0x050/4]=~((1u<<9)|(1u<<13)|(1u<<15)|(1u<<16)); /* other pins outputs */
}
/* ---- registry ---- */
static unsigned Opens,Closes,KeyFail,SetFail,Flushes;static ULONG Values[5];static unsigned Sets;static ULONG LastAccess;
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
  static const char *Names[5]={"MtkCaptureStage","MtkCaptureStatus","MtkCaptureLocation","MtkCaptureValue",
                               "MtkCaptureTime"};
  C(K==(HANDLE)(uintptr_t)0xe1&&!Title&&Type==REG_DWORD&&Size==4&&LastAccess==KEY_SET_VALUE);
  if(SetFail)return STATUS_IO_DEVICE_ERROR;
  C(NameIs(N,Names[Sets%5]));memcpy(&Values[Sets%5],Data,4);Sets++;return 0;
}
NTSTATUS ZwFlushKey(HANDLE K){C(K==(HANDLE)(uintptr_t)0xe1);Flushes++;return 0;}
/* ---- clock: 100 ns units since 1601 ---- */
static int64_t Now;
void KeQuerySystemTimePrecise(LARGE_INTEGER *T){C(T);T->QuadPart=Now;}
/* ---- timer ---- */
static int64_t Waited;static unsigned Delays;
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE M,BOOLEAN A,LARGE_INTEGER *T){
  C(M==KernelMode&&!A&&T&&T->QuadPart<0&&Irql==0);Delays++;Waited+=-T->QuadPart;return 0;
}
int main(void){
  /* Records: five values in order (the time in whole seconds since 1970),
   * keys closed, PASSIVE only. */
  Now=116444736000000000LL+INT64_C(1700000000)*10000000+9999999;
  MtkCaptureRecord(&Pdo,MtkCaptureStageUplink,STATUS_IO_DEVICE_ERROR,0x20000u|0x2388u,0x5441);
  C(Sets==5&&Values[0]==0x24&&Values[1]==(ULONG)STATUS_IO_DEVICE_ERROR&&Values[2]==0x22388u&&Values[3]==0x5441&&
    Values[4]==1700000000u&&Opens==Closes&&Flushes==1);
  Now=1;MtkCaptureRecord(&Pdo,0x20,0,0,0);C(Sets==10&&!Values[4]&&Flushes==2); /* clock before 1970 */
  SetFail=1;MtkCaptureRecord(&Pdo,0x20,0,0,0);SetFail=0;C(Sets==10&&Flushes==2&&Opens==Closes); /* nothing written */
  Irql=DISPATCH_LEVEL;MtkCaptureRecord(&Pdo,0x20,0,0,0);Irql=0;C(Sets==10);
  MtkCaptureRecord(NULL,0x20,0,0,0);C(Sets==10);
  KeyFail=1;MtkCaptureRecord(&Pdo,0x20,0,0,0);KeyFail=0;C(Sets==10&&Opens==Closes);

  /* Pins: stock state passes; every mapping is released. */
  StockPins();MTK_CAPTURE_PINS_RESULT R;
  C(MtkCapturePinsVerify(&R)==STATUS_SUCCESS&&R.Code==MtkCapturePinsReady&&Maps==1&&Unmaps==1&&Reads>0);
  Field(175,0);
  C(MtkCapturePinsVerify(&R)==STATUS_DEVICE_NOT_READY&&R.Code==MtkCapturePinsMode&&R.Pin==175&&Unmaps==2);
  StockPins();Gpio[0x050/4]|=1u<<16;
  C(MtkCapturePinsVerify(&R)==STATUS_DEVICE_NOT_READY&&R.Code==MtkCapturePinsDirection&&R.Pin==176&&Unmaps==3);
  FailMap=1;C(MtkCapturePinsVerify(&R)==STATUS_INSUFFICIENT_RESOURCES&&Maps==Unmaps);FailMap=0;
  Irql=DISPATCH_LEVEL;C(MtkCapturePinsVerify(&R)==STATUS_INVALID_PARAMETER);Irql=0;
  C(MtkCapturePinsVerify(NULL)==STATUS_INVALID_PARAMETER&&Maps==Unmaps);

  /* Sleep: relative, non-alertable, never at DISPATCH. */
  MtkCaptureSleep(NULL,500);C(Delays==1&&Waited==5000);
  MtkCaptureSleep(NULL,0);Irql=DISPATCH_LEVEL;MtkCaptureSleep(NULL,100);Irql=0;C(Delays==1);
  printf("CaptureRecordTest passed (%u checks)\n",Checks);
  return 0;
}
