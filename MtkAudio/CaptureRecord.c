// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "CaptureKernel.h"
/* Readable without a debugger, next to the speaker's MtkStart* values:
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67AD\0\Device Parameters"
 * MtkCaptureStage is MTK_CAPTURE_STAGE; 0x20 with status 0 means the
 * microphone endpoint was published. MtkCaptureTime says when the record was
 * written, MtkCaptureBuild which driver opened the microphone last. */
static ULONG RecordTime(void){
  LARGE_INTEGER Now;KeQuerySystemTimePrecise(&Now);
  const LONGLONG Epoch=116444736000000000LL; /* 1970-01-01 in 100 ns units since 1601 */
  return Now.QuadPart>Epoch?(ULONG)((Now.QuadPart-Epoch)/10000000LL):0;
}
void MtkCaptureRecord(PDEVICE_OBJECT Pdo,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value){
  static const PCWSTR Names[5]={L"MtkCaptureStage",L"MtkCaptureStatus",L"MtkCaptureLocation",L"MtkCaptureValue",
                                L"MtkCaptureTime"};
  ULONG Values[5];HANDLE Key=NULL;
  if(!Pdo||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  DbgPrintEx(DPFLTR_IHVAUDIO_ID,Status?DPFLTR_ERROR_LEVEL:DPFLTR_INFO_LEVEL,
    "MtkAudio: capture stage 0x%02lx status 0x%08lx location 0x%08lx value 0x%08lx\n",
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
/* The GPIO page belongs to MtkGpio: read-only mapping, as AudioPlatformMap. */
static int32_t GpioRead(void *Context,MTK_AUDIO_REGION Region,uint32_t Offset,uint32_t *Value){
  volatile UCHAR *Page=(volatile UCHAR *)Context;
  if(Region!=MtkAudioGpio||!Page||(Offset&3u)||Offset>MTK_AUDIO_REGION_BYTES-4u||!Value)
    return STATUS_INVALID_PARAMETER;
  *Value=READ_REGISTER_ULONG((volatile ULONG *)(Page+Offset));return 0;
}
static NTSTATUS VerifyPins(MTK_CAPTURE_PINS_RESULT *Result,
                            MTK_CAPTURE_PINS_RESULT (*Check)(const MTK_AUDIO_PLATFORM_IO *)){
  if(!Result||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(Result,sizeof *Result);Result->Code=MtkCapturePinsInvalid;
  PHYSICAL_ADDRESS P;P.QuadPart=(LONGLONG)MTK_AUDIO_REGION_BASE(MtkAudioGpio);
  volatile UCHAR *Page=(volatile UCHAR *)MmMapIoSpaceEx(P,MTK_AUDIO_REGION_BYTES,PAGE_READONLY|PAGE_NOCACHE);
  if(!Page)return STATUS_INSUFFICIENT_RESOURCES;
  MTK_AUDIO_PLATFORM_IO Io={(void *)Page,GpioRead};
  *Result=Check(&Io);
  MmUnmapIoSpace((void *)Page,MTK_AUDIO_REGION_BYTES);
  if(Result->Code==MtkCapturePinsReady)return STATUS_SUCCESS;
  return Result->Code==MtkCapturePinsReadFailed&&!NT_SUCCESS(Result->Status)?Result->Status:STATUS_DEVICE_NOT_READY;
}
NTSTATUS MtkCapturePinsVerify(MTK_CAPTURE_PINS_RESULT *Result){
  return VerifyPins(Result,MtkCapturePinsCheck);
}
NTSTATUS MtkPlaybackPinsVerify(MTK_CAPTURE_PINS_RESULT *Result){
  return VerifyPins(Result,MtkPlaybackPinsCheck);
}
void MtkCaptureSleep(void *Context,uint32_t Microseconds){
  LARGE_INTEGER Delay;(void)Context;
  if(!Microseconds||KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
  Delay.QuadPart=-(LONGLONG)Microseconds*10;
  (void)KeDelayExecutionThread(KernelMode,FALSE,&Delay);
}
