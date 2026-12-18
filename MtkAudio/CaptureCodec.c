// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CapturePmic.h"
#include "CaptureKernel.h"
#define CAPTURE_CODEC_TAG 0x43433754u /* T7CC */
struct _MTK_CAPTURE_CODEC {
  MTK_CAPTURE_PMIC Pmic;
  MTK_AUDIO_CODEC_POWER *Power;
  BOOLEAN Shared;
};
NTSTATUS MtkCaptureCodecOpen(MTK_AUDIO_CODEC_POWER *Power,MTK_CAPTURE_CODEC **Codec){
  if(!Codec||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  *Codec=NULL;
  MTK_CAPTURE_CODEC *C=(MTK_CAPTURE_CODEC *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof *C,CAPTURE_CODEC_TAG);
  if(!C)return STATUS_INSUFFICIENT_RESOURCES;
  C->Power=Power;
  BOOLEAN Retained=FALSE;
  NTSTATUS S=Power?MtkAudioCodecAcquire(Power,MtkCodecCapture,&Retained,&C->Shared):
                   MtkCapturePmicAcquire(&C->Pmic);
  if(S!=STATUS_SUCCESS){
    /* A refused unlock or lost reply can still own a pin/lease. */
    if(Retained||C->Pmic.ModuleLocked||C->Pmic.Lease||C->Pmic.Uncertain){*Codec=C;return S;}
    ExFreePoolWithTag(C,CAPTURE_CODEC_TAG);return NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
  }
  *Codec=C;return STATUS_SUCCESS;
}
NTSTATUS MtkCaptureCodecClose(MTK_CAPTURE_CODEC *Codec){
  if(!Codec)return STATUS_SUCCESS;
  NTSTATUS S=Codec->Power?MtkAudioCodecRelease(Codec->Power,MtkCodecCapture):
                          MtkCapturePmicRelease(&Codec->Pmic);
  if(S!=STATUS_SUCCESS)return NT_SUCCESS(S)?STATUS_DEVICE_NOT_READY:S;
  ExFreePoolWithTag(Codec,CAPTURE_CODEC_TAG);return STATUS_SUCCESS;
}
BOOLEAN MtkCaptureCodecShared(const MTK_CAPTURE_CODEC *Codec){return Codec&&Codec->Shared;}
int32_t MtkCaptureCodecUpdate(void *Codec,uint32_t Address,uint32_t Mask,uint32_t Value){
  if(!Codec)return STATUS_INVALID_PARAMETER;
  MTK_CAPTURE_CODEC *C=Codec;
  return C->Power?MtkAudioCodecUpdate(C->Power,MtkCodecCapture,Address,Mask,Value):
                  MtkCapturePmicUpdate(&C->Pmic,Address,Mask,Value);
}
int32_t MtkCaptureCodecRead(void *Codec,uint32_t Address,uint32_t *Value){
  ULONG V=0;
  if(!Codec||!Value)return STATUS_INVALID_PARAMETER;
  MTK_CAPTURE_CODEC *C=Codec;
  NTSTATUS S=C->Power?MtkAudioCodecRead(C->Power,MtkCodecCapture,Address,&V):
                      MtkCapturePmicRead(&C->Pmic,Address,&V);
  if(S==STATUS_SUCCESS)*Value=V;
  return S;
}
