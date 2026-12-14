// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "FmRecord.h"
/* Readable without a debugger, next to the microphone's MtkCapture* values:
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA6793\0\Device Parameters"
 * MtkFmCaptureStage is MTK_FM_CAPTURE_STAGE; 0x30 with status 0 means the
 * FM endpoint was published. */
static NTSTATUS DeviceKey(PDEVICE_OBJECT Pdo,ULONG Access,HANDLE *Key){
  *Key=NULL;
  if(!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  return IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,Access,Key);
}
void MtkFmCaptureRecord(PDEVICE_OBJECT Pdo,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
  static const PCWSTR Names[4]={L"MtkFmCaptureStage",L"MtkFmCaptureStatus",L"MtkFmCaptureLocation",L"MtkFmCaptureValue"};
  ULONG Values[4];HANDLE Key;
  if(!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,Status?DPFLTR_ERROR_LEVEL:DPFLTR_INFO_LEVEL,
    "MtkAudio: FM capture stage 0x%02lx status 0x%08lx location 0x%08lx value 0x%08lx\n",
    Stage,(ULONG)Status,Location,Value);
  if(!NT_SUCCESS(DeviceKey(Pdo,KEY_SET_VALUE,&Key)))return;
  Values[0]=Stage;Values[1]=(ULONG)Status;Values[2]=Location;Values[3]=Value;
  for(unsigned I=0;I<4;I++){
    UNICODE_STRING Name;RtlInitUnicodeString(&Name,Names[I]);
    (void)ZwSetValueKey(Key,&Name,0,REG_DWORD,&Values[I],sizeof Values[I]);
  }
  ZwClose(Key);
}
static const WCHAR AttemptName[]=L"MtkFmCaptureAttempt";
NTSTATUS MtkFmCaptureAttemptBegin(PDEVICE_OBJECT Pdo,ULONG *Previous){
  union {KEY_VALUE_PARTIAL_INFORMATION Info;UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION)+sizeof(ULONG)];} V;
  UNICODE_STRING Name;HANDLE Key;ULONG Length=0;
  if(!Previous)return STATUS_INVALID_PARAMETER;
  *Previous=0;
  if(!NT_SUCCESS(DeviceKey(Pdo,KEY_QUERY_VALUE,&Key)))return STATUS_SUCCESS;
  RtlInitUnicodeString(&Name,AttemptName);
  NTSTATUS S=ZwQueryValueKey(Key,&Name,KeyValuePartialInformation,&V,sizeof V,&Length);
  ZwClose(Key);
  if(S==STATUS_OBJECT_NAME_NOT_FOUND)return STATUS_SUCCESS;
  /* Any other answer, including a malformed value, keeps the FM endpoint off. */
  *Previous=NT_SUCCESS(S)&&V.Info.Type==REG_DWORD&&V.Info.DataLength==sizeof(ULONG)?
    *(const ULONG *)V.Info.Data:MAXULONG;
  return *Previous?STATUS_DEVICE_NOT_READY:STATUS_SUCCESS;
}
void MtkFmCaptureAttemptStage(PDEVICE_OBJECT Pdo,ULONG Stage){
  UNICODE_STRING Name;HANDLE Key;ULONG Value=0x100u|Stage;
  if(!NT_SUCCESS(DeviceKey(Pdo,KEY_SET_VALUE,&Key)))return;
  RtlInitUnicodeString(&Name,AttemptName);
  if(NT_SUCCESS(ZwSetValueKey(Key,&Name,0,REG_DWORD,&Value,sizeof Value)))(void)ZwFlushKey(Key);
  ZwClose(Key);
}
void MtkFmCaptureAttemptEnd(PDEVICE_OBJECT Pdo){
  UNICODE_STRING Name;HANDLE Key;
  if(!NT_SUCCESS(DeviceKey(Pdo,KEY_SET_VALUE,&Key)))return;
  RtlInitUnicodeString(&Name,AttemptName);
  if(NT_SUCCESS(ZwDeleteValueKey(Key,&Name)))(void)ZwFlushKey(Key);
  ZwClose(Key);
}
