// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "AudioHardware.h"
/* Readable after a Code 10 without a debugger:
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA6793\0\Device Parameters"
 * Stage is T70_AUDIO_STAGE (0 with status 0 = started). Location/Value:
 *  Started (0): location 0, value T70_AUDIO_AMP_PROFILE_APPLIED (0) or
 *                T70_AUDIO_AMP_PROFILE_ABSENT (1: no aw882xx_acf.bin, both
 *                amplifiers held powered down, playback silent);
 *  Platform (2): (T70_AUDIO_PLATFORM_CODE << 24) | (region << 16) | offset,
 *                raw register value (regions: 0 SPM, 1 INFRACFG_AO,
 *                2 TOPCKGEN, 3 APMIXEDSYS, 4 GPIO);
 *  AFE power (7): AFE offset, value read/written there;
 *  amplifier stages (3-6, 9): DT sound channel (2 = both), detail
 *                ((AW start code << 24) | (register << 16) | value);
 *  Started value bit 0x100 (T70_AUDIO_START_NO_POWER_RESTORE): PortCls
 *                refused the adapter power interface, location = status;
 *  resume (12 platform, 13 AFE power): a D0 after Fast Startup/hibernate
 *                failed its check; same encoding as stages 2 and 7, written
 *                by the next stream attempt. */
void T70AudioRecordStart(PDEVICE_OBJECT Pdo,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
  static const PCWSTR Names[4]={L"T70StartStage",L"T70StartStatus",L"T70StartLocation",L"T70StartValue"};
  ULONG Values[4];HANDLE Key=NULL;
  if(!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,Status?DPFLTR_ERROR_LEVEL:DPFLTR_INFO_LEVEL,
    "MtkAudio: start stage %lu status 0x%08lx location 0x%08lx value 0x%08lx\n",
    Stage,(ULONG)Status,Location,Value);
  if(!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,&Key)))return;
  Values[0]=Stage;Values[1]=(ULONG)Status;Values[2]=Location;Values[3]=Value;
  for(unsigned I=0;I<4;I++){
    UNICODE_STRING Name;RtlInitUnicodeString(&Name,Names[I]);
    (void)ZwSetValueKey(Key,&Name,0,REG_DWORD,&Values[I],sizeof Values[I]);
  }
  ZwClose(Key);
}
