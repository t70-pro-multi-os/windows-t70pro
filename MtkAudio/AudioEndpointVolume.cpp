// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioEndpoint.h"
#include "MtkTopologyVolume.h"
static NTSTATUS CreateBound(PUNKNOWN P,const void *B,MtkTopologyMiniport **M){
 return MtkTopologyMiniport::CreateWithVolume(P,static_cast<const MTK_TOPOLOGY_VOLUME_BINDING *>(B),M);
}
NTSTATUS MtkAudioEndpointOpenWithVolume(MTK_AUDIO_ENDPOINT *O,PDEVICE_OBJECT D,PIRP I,PUNKNOWN P,
 PRESOURCELIST R,MTK_WAVECYCLIC_PORT_OWNER *W,const MTK_TOPOLOGY_VOLUME_BINDING *B){
 if(!B)return STATUS_INVALID_PARAMETER;
 return MtkAudioEndpointOpenUsing(O,D,I,P,R,W,CreateBound,B);
}
