// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "AudioHardware.h"
/* The five pages belong to other devices; they are mapped read-only (the MMU
 * rejects writes) with the same uncached attribute their owners use, read,
 * and unmapped before returning. No register outside T70AudioPlatformCheck. */
typedef struct {volatile UCHAR *Page[T70AudioRegions];} T70_AUDIO_PLATFORM_MAP;
static int32_t PlatformRead(void *Context,T70_AUDIO_REGION Region,uint32_t Offset,uint32_t *Value){
  T70_AUDIO_PLATFORM_MAP *M=(T70_AUDIO_PLATFORM_MAP *)Context;
  if((unsigned)Region>=T70AudioRegions||!M->Page[Region]||(Offset&3u)||Offset>T70_AUDIO_REGION_BYTES-4u||!Value)
    return STATUS_INVALID_PARAMETER;
  *Value=READ_REGISTER_ULONG((volatile ULONG *)(M->Page[Region]+Offset));return 0;
}
NTSTATUS T70AudioPlatformVerify(T70_AUDIO_PLATFORM_RESULT *Result){
  T70_AUDIO_PLATFORM_MAP Map;NTSTATUS S=STATUS_SUCCESS;
  if(!Result||KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(&Map,sizeof Map);RtlZeroMemory(Result,sizeof *Result);
  Result->Code=T70AudioPlatformInvalid;
  for(unsigned R=0;R<T70AudioRegions;R++){
    PHYSICAL_ADDRESS P;P.QuadPart=(LONGLONG)T70_AUDIO_REGION_BASE(R);
    Map.Page[R]=(volatile UCHAR *)MmMapIoSpaceEx(P,T70_AUDIO_REGION_BYTES,PAGE_READONLY|PAGE_NOCACHE);
    if(!Map.Page[R]){S=STATUS_INSUFFICIENT_RESOURCES;Result->Region=R;break;}
  }
  if(S==STATUS_SUCCESS){
    T70_AUDIO_PLATFORM_IO Io={&Map,PlatformRead};
    *Result=T70AudioPlatformCheck(&Io);
    S=Result->Code==T70AudioPlatformReady?STATUS_SUCCESS:
      (Result->Code==T70AudioPlatformReadFailed&&!NT_SUCCESS(Result->Status))?Result->Status:STATUS_DEVICE_NOT_READY;
  }
  for(unsigned R=0;R<T70AudioRegions;R++)
    if(Map.Page[R])MmUnmapIoSpace((void *)Map.Page[R],T70_AUDIO_REGION_BYTES);
  return S;
}
