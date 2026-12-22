// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "FmRecord.h"
/* Readable without a debugger, next to the microphone's MtkCapture* values:
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67AD\0\Device Parameters"
 * MtkFmCaptureStage is MTK_FM_CAPTURE_STAGE; 0x30 with status 0 means the
 * FM endpoint was published. */
void MtkFmCaptureRecord(PDEVICE_OBJECT Pdo,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
  static const PCWSTR Names[4]={L"MtkFmCaptureStage",L"MtkFmCaptureStatus",L"MtkFmCaptureLocation",L"MtkFmCaptureValue"};
  ULONG Values[4];HANDLE Key=NULL;
  if(!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,Status?DPFLTR_ERROR_LEVEL:DPFLTR_INFO_LEVEL,
    "MtkAudio: FM capture stage 0x%02lx status 0x%08lx location 0x%08lx value 0x%08lx\n",
    Stage,(ULONG)Status,Location,Value);
  if(!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,&Key)))return;
  Values[0]=Stage;Values[1]=(ULONG)Status;Values[2]=Location;Values[3]=Value;
  for(unsigned I=0;I<4;I++){
    UNICODE_STRING Name;RtlInitUnicodeString(&Name,Names[I]);
    (void)ZwSetValueKey(Key,&Name,0,REG_DWORD,&Values[I],sizeof Values[I]);
  }
  ZwClose(Key);
}
