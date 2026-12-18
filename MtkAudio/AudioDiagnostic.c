// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "AudioHardware.h"
/* Readable after a Code 10 without a debugger:
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67AD\0\Device Parameters"
 * Stage is MTK_AUDIO_STAGE (0 with status 0 = started); MtkStartTime says
 * when the record was written, MtkStartBuild which driver started last
 * (AudioAttempt.h). Location/Value:
 *  Started (0): location 0, value MTK_AUDIO_AMP_PROFILE_APPLIED (0) or
 *                MTK_AUDIO_AMP_PROFILE_ABSENT (1: no aw882xx_acf.bin, both
 *                amplifiers held powered down, playback silent); upper half
 *                MTK_AUDIO_ATTEMPT_FOUND: the marker this start recovered from;
 *  Resources (1): the two I2C connections (STATUS_DEVICE_NOT_READY: not
 *                two; STATUS_DEVICE_DATA_ERROR: location = the channel), or
 *                a StartDevice refusal at MTK_AUDIO_RESOURCE_*;
 *  Board (10): 0 board open failed, MTK_AUDIO_BOARD_* before it;
 *  Speaker (8): 0 I2S3 enable, 1 DL1 restore, 2 I2S3 stop;
 *  Interrupted (14): MTK_AUDIO_ATTEMPT_LOCATION, value = marker found;
 *  Platform (2): (MTK_AUDIO_PLATFORM_CODE << 24) | (region << 16) | offset,
 *                raw register value (zero when the read failed; regions: 0 SPM, 1 INFRACFG_AO,
 *                2 TOPCKGEN, 3 APMIXEDSYS, 4 GPIO);
 *  AFE power (7): AFE offset, value read/written there;
 *  amplifier stages (3-6, 9): DT sound channel (2 = both), detail
 *                ((AW start code << 24) | (register << 16) | value);
 *  Started value bit 0x200: capture only. No I2C amplifier resources,
 *                no speaker endpoint published. Bit 0 also set.
 *  Started value bit 0x100 (MTK_AUDIO_START_NO_POWER_RESTORE): PortCls
 *                refused the adapter power interface, location = status;
 *  resume (12 platform, 13 AFE power): a D0 after Fast Startup/hibernate
 *                failed its check; same encoding as stages 2 and 7, written
 *                by the next stream attempt. */
/* Seconds since 1970 by the system clock, the time base of the event logs. */
static ULONG RecordTime(void){
  LARGE_INTEGER Now;KeQuerySystemTimePrecise(&Now);
  const LONGLONG Epoch=116444736000000000LL; /* 1970-01-01 in 100 ns units since 1601 */
  return Now.QuadPart>Epoch?(ULONG)((Now.QuadPart-Epoch)/10000000LL):0;
}
void MtkAudioRecordStart(PDEVICE_OBJECT Pdo,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
  static const PCWSTR Names[5]={L"MtkStartStage",L"MtkStartStatus",L"MtkStartLocation",L"MtkStartValue",
                                L"MtkStartTime"};
  ULONG Values[5];HANDLE Key=NULL;
  if(!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,Status?DPFLTR_ERROR_LEVEL:DPFLTR_INFO_LEVEL,
    "MtkAudio: start stage %lu status 0x%08lx location 0x%08lx value 0x%08lx\n",
    Stage,(ULONG)Status,Location,Value);
  if(!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,&Key)))return;
  Values[0]=Stage;Values[1]=(ULONG)Status;Values[2]=Location;Values[3]=Value;Values[4]=RecordTime();
  BOOLEAN Written=FALSE;
  for(unsigned I=0;I<5;I++){
    UNICODE_STRING Name;RtlInitUnicodeString(&Name,Names[I]);
    if(NT_SUCCESS(ZwSetValueKey(Key,&Name,0,REG_DWORD,&Values[I],sizeof Values[I])))Written=TRUE;
  }
  /* On disk before a hang or reset that may follow the failure. */
  if(Written)(void)ZwFlushKey(Key);
  ZwClose(Key);
}
/* Keep both results when cleanup overrides the original startup error. */
void MtkAudioRecordStartCleanup(PDEVICE_OBJECT Pdo,NTSTATUS Original,NTSTATUS Cleanup){
  static const PCWSTR Names[]={L"MtkAudioStartOriginalStatus",L"MtkAudioStartCleanupStatus"};
  ULONG Values[]={(ULONG)Original,(ULONG)Cleanup};
  HANDLE Key=NULL;NTSTATUS Save=STATUS_SUCCESS;BOOLEAN Written=FALSE;
  if(!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,Cleanup?DPFLTR_ERROR_LEVEL:DPFLTR_INFO_LEVEL,
    "MtkAudio: failed start original 0x%08lx cleanup 0x%08lx\n",(ULONG)Original,(ULONG)Cleanup);
  NTSTATUS Open=IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,&Key);
  if(!NT_SUCCESS(Open)){
    DbgPrintEx(DPFLTR_IHVAUDIO_ID,DPFLTR_ERROR_LEVEL,"MtkAudio: start cleanup log open 0x%08lx\n",(ULONG)Open);
    return;
  }
  for(unsigned I=0;I<2;I++){
    UNICODE_STRING Name;RtlInitUnicodeString(&Name,Names[I]);
    NTSTATUS S=ZwSetValueKey(Key,&Name,0,REG_DWORD,&Values[I],sizeof Values[I]);
    if(NT_SUCCESS(S))Written=TRUE;
    else if(Save==STATUS_SUCCESS)Save=S;
  }
  NTSTATUS Flush=Written?ZwFlushKey(Key):STATUS_SUCCESS;
  if(!NT_SUCCESS(Save)||!NT_SUCCESS(Flush))
    DbgPrintEx(DPFLTR_IHVAUDIO_ID,DPFLTR_ERROR_LEVEL,
      "MtkAudio: start cleanup log write 0x%08lx flush 0x%08lx\n",(ULONG)Save,(ULONG)Flush);
  ZwClose(Key);
}
void MtkAudioTracePower(ULONG Previous,ULONG Next,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,Status?DPFLTR_ERROR_LEVEL:DPFLTR_INFO_LEVEL,
    "MtkAudio: power %lu -> %lu stage %lu status 0x%08lx location 0x%08lx value 0x%08lx\n",
    Previous,Next,Stage,(ULONG)Status,Location,Value);
}
/* MtkRenderDiag (AudioRenderDiag.h): one REG_BINARY, replaced whole and
 * flushed, so a later hang or reset still leaves the last record on disk. */
void MtkAudioRecordRender(PDEVICE_OBJECT Pdo,const void *Record,ULONG Bytes){
  HANDLE Key=NULL;UNICODE_STRING Name;
  if(!Pdo||!Record||!Bytes||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  if(!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,&Key)))return;
  RtlInitUnicodeString(&Name,L"MtkRenderDiag");
  if(NT_SUCCESS(ZwSetValueKey(Key,&Name,0,REG_BINARY,(void *)Record,Bytes)))(void)ZwFlushKey(Key);
  ZwClose(Key);
}
