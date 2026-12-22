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
void MtkAudioAttemptOpen(PDEVICE_OBJECT Pdo,ULONG Owner,MTK_AUDIO_ATTEMPT *Out){
  HANDLE Key=NULL;ULONG Marker=0,Retry=0,Build=0;BOOLEAN Dirty=FALSE;
  if(!Out)return;
  Out->Result=MtkAudioAttemptClean;Out->Previous=0;Out->Retry=0;
  if(!Pdo||Owner>=MtkAudioAttemptOwners||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  /* No device key: no marker can be read or written. */
  if(!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_QUERY_VALUE|KEY_SET_VALUE,&Key)))return;
  if(ReadDword(Key,Names[Owner].Marker,&Marker)<0)Marker=MAXULONG;
  const int RetryFound=ReadDword(Key,Names[Owner].Retry,&Retry);
  if(RetryFound<0)Retry=0;
  if(ReadDword(Key,Names[Owner].Build,&Build)<0)Build=0;
  MtkAudioAttemptDecide(Marker,Retry,Build,MTK_AUDIO_DRIVER_BUILD,Out);
  /* The build owns every marker written from here on. */
  if(Build!=MTK_AUDIO_DRIVER_BUILD&&NT_SUCCESS(SetDword(Key,Names[Owner].Build,MTK_AUDIO_DRIVER_BUILD)))Dirty=TRUE;
  if(Out->Result==MtkAudioAttemptRetried){if(NT_SUCCESS(SetDword(Key,Names[Owner].Retry,Out->Retry)))Dirty=TRUE;}
  else if(RetryFound&&NT_SUCCESS(DeleteValue(Key,Names[Owner].Retry)))Dirty=TRUE;
  NTSTATUS Flush=Dirty?ZwFlushKey(Key):STATUS_SUCCESS;
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,NT_SUCCESS(Flush)?DPFLTR_INFO_LEVEL:DPFLTR_ERROR_LEVEL,
    "MtkAudio: marker owner %lu previous 0x%08lx result %lu retries %lu flush 0x%08lx\n",
    Owner,Out->Previous,Out->Result,Out->Retry,(ULONG)Flush);
  ZwClose(Key);
}
static NTSTATUS MarkerKey(PDEVICE_OBJECT Pdo,ULONG Owner,HANDLE *Key){
  *Key=NULL;
  if(!Pdo||Owner>=MtkAudioAttemptOwners||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  return IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,Key);
}
void MtkAudioAttemptMark(PDEVICE_OBJECT Pdo,ULONG Owner,ULONG Stage){
  HANDLE Key;NTSTATUS Open=MarkerKey(Pdo,Owner,&Key);
  NTSTATUS Write=Open,Flush=STATUS_SUCCESS;
  if(NT_SUCCESS(Open)){
    Write=SetDword(Key,Names[Owner].Marker,0x100u|(Stage&0xffu));
    if(NT_SUCCESS(Write))Flush=ZwFlushKey(Key);
    ZwClose(Key);
  }
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,NT_SUCCESS(Write)&&NT_SUCCESS(Flush)?DPFLTR_INFO_LEVEL:DPFLTR_ERROR_LEVEL,
    "MtkAudio: marker set owner %lu stage %lu write 0x%08lx flush 0x%08lx\n",Owner,Stage,(ULONG)Write,(ULONG)Flush);
}
void MtkAudioAttemptClear(PDEVICE_OBJECT Pdo,ULONG Owner){
  HANDLE Key;NTSTATUS Open=MarkerKey(Pdo,Owner,&Key);
  NTSTATUS Delete=Open,Flush=STATUS_SUCCESS;
  if(NT_SUCCESS(Open)){
    Delete=DeleteValue(Key,Names[Owner].Marker);
    if(NT_SUCCESS(Delete))Flush=ZwFlushKey(Key);
    ZwClose(Key);
  }
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,(NT_SUCCESS(Delete)||Delete==STATUS_OBJECT_NAME_NOT_FOUND)&&NT_SUCCESS(Flush)?
    DPFLTR_INFO_LEVEL:DPFLTR_ERROR_LEVEL,
    "MtkAudio: marker clear owner %lu delete 0x%08lx flush 0x%08lx\n",Owner,(ULONG)Delete,(ULONG)Flush);
}
/* The three owners' markers (AudioHardware.h, CaptureKernel.h, FmRecord.h). */
void MtkAudioAttemptBegin(PDEVICE_OBJECT Pdo,MTK_AUDIO_ATTEMPT *Attempt){MtkAudioAttemptOpen(Pdo,MtkAudioAttemptSpeaker,Attempt);}
void MtkAudioAttemptStage(PDEVICE_OBJECT Pdo,ULONG Stage){MtkAudioAttemptMark(Pdo,MtkAudioAttemptSpeaker,Stage);}
void MtkAudioAttemptEnd(PDEVICE_OBJECT Pdo){MtkAudioAttemptClear(Pdo,MtkAudioAttemptSpeaker);}
void MtkCaptureAttemptBegin(PDEVICE_OBJECT Pdo,MTK_AUDIO_ATTEMPT *Attempt){MtkAudioAttemptOpen(Pdo,MtkAudioAttemptMicrophone,Attempt);}
void MtkCaptureAttemptStage(PDEVICE_OBJECT Pdo,ULONG Stage){MtkAudioAttemptMark(Pdo,MtkAudioAttemptMicrophone,Stage);}
void MtkCaptureAttemptEnd(PDEVICE_OBJECT Pdo){MtkAudioAttemptClear(Pdo,MtkAudioAttemptMicrophone);}
void MtkFmCaptureAttemptBegin(PDEVICE_OBJECT Pdo,MTK_AUDIO_ATTEMPT *Attempt){MtkAudioAttemptOpen(Pdo,MtkAudioAttemptFm,Attempt);}
void MtkFmCaptureAttemptStage(PDEVICE_OBJECT Pdo,ULONG Stage){MtkAudioAttemptMark(Pdo,MtkAudioAttemptFm,Stage);}
void MtkFmCaptureAttemptEnd(PDEVICE_OBJECT Pdo){MtkAudioAttemptClear(Pdo,MtkAudioAttemptFm);}
