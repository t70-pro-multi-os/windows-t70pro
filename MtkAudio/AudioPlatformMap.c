// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "AudioHardware.h"
/* The five pages belong to other devices; they are mapped read-only (the MMU
 * rejects writes) with the same uncached attribute their owners use, read,
 * and unmapped before returning. No register outside MtkAudioPlatformCheck. */
typedef struct {volatile UCHAR *Page[MtkAudioRegions];} MTK_AUDIO_PLATFORM_MAP;
static int32_t PlatformRead(void *Context,MTK_AUDIO_REGION Region,uint32_t Offset,uint32_t *Value){
  MTK_AUDIO_PLATFORM_MAP *M=(MTK_AUDIO_PLATFORM_MAP *)Context;
  if((unsigned)Region>=MtkAudioRegions||!M->Page[Region]||(Offset&3u)||Offset>MTK_AUDIO_REGION_BYTES-4u||!Value)
    return STATUS_INVALID_PARAMETER;
  *Value=READ_REGISTER_ULONG((volatile ULONG *)(M->Page[Region]+Offset));return 0;
}
NTSTATUS MtkAudioPlatformVerify(MTK_AUDIO_PLATFORM_RESULT *Result){
  MTK_AUDIO_PLATFORM_MAP Map;NTSTATUS S=STATUS_SUCCESS;
  if(!Result||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(&Map,sizeof Map);RtlZeroMemory(Result,sizeof *Result);
  Result->Code=MtkAudioPlatformInvalid;
  for(unsigned R=0;R<MtkAudioRegions;R++){
    PHYSICAL_ADDRESS P;P.QuadPart=(LONGLONG)MTK_AUDIO_REGION_BASE(R);
    Map.Page[R]=(volatile UCHAR *)MmMapIoSpaceEx(P,MTK_AUDIO_REGION_BYTES,PAGE_READONLY|PAGE_NOCACHE);
    if(!Map.Page[R]){S=STATUS_INSUFFICIENT_RESOURCES;Result->Region=R;break;}
  }
  if(S==STATUS_SUCCESS){
    MTK_AUDIO_PLATFORM_IO Io={&Map,PlatformRead};
    *Result=MtkAudioPlatformCheck(&Io);
    S=Result->Code==MtkAudioPlatformReady?STATUS_SUCCESS:
      (Result->Code==MtkAudioPlatformReadFailed&&!NT_SUCCESS(Result->Status))?Result->Status:STATUS_DEVICE_NOT_READY;
  }
  for(unsigned R=0;R<MtkAudioRegions;R++)
    if(Map.Page[R])MmUnmapIoSpace((void *)Map.Page[R],MTK_AUDIO_REGION_BYTES);
  return S;
}
