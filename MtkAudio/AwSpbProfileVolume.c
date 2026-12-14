// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwSpbProfileVolume.h"
static uint16_t U16(const uint8_t *P){return (uint16_t)(P[0]|((uint16_t)P[1]<<8));}
static int32_t Read(void *C,uint16_t A,uint16_t *V){USHORT X;NTSTATUS S=AwSpbReadRegister(C,A,&X);if(!S)*V=X;return S;}
static int32_t Write(void *C,uint16_t A,uint16_t V){return AwSpbWriteRegister(C,A,V);}
MTK_AW_PROFILE_VOLUME_RESULT AwSpbApplyProfileVolume(const void *Acf,size_t Bytes,
 uint64_t Base,uint16_t Address,uint16_t Channel,uint16_t Profile,
 WDFIOTARGET Target,uint32_t Attenuation,uint16_t *Applied){
 MTK_AW_PROFILE_VOLUME_RESULT R={AwProfileVolumeInvalid,0,0};MTK_AW_PROFILE_VIEW V;
 uintptr_t A=(uintptr_t)Acf,O=(uintptr_t)Applied;
 if(!Acf||!Target||!Applied||KeGetCurrentIrql()!=PASSIVE_LEVEL||Attenuation>720||
    Bytes>UINTPTR_MAX-A||O%_Alignof(uint16_t)||sizeof(*Applied)>UINTPTR_MAX-O||
    (A<O+sizeof(*Applied)&&O<A+Bytes))return R;
 R.Code=AwProfileVolumeBadProfile;
 if(!AwProfileView(Acf,Bytes,Base,Address,Channel,Profile,&V))return R;
 uint16_t Raw=0;unsigned Found=0;
 for(uint32_t I=0;I<V.RecordCount;I++){
  const uint8_t *P=V.Section.Data+64+(size_t)I*4;
  if(U16(P)==MTK_AW88261_VOLUME_REGISTER){Raw=U16(P+2);if(++Found>1)return R;}
 }
 if(Found!=1)return R;
 USHORT Id=0;R.TransportStatus=AwSpbReadRegister(Target,0,&Id);
 if(R.TransportStatus){R.Code=AwProfileVolumeIdReadFailed;return R;}
 if(Id!=0x2113){R.Code=AwProfileVolumeWrongId;return R;}
 MTK_AW_VOLUME_IO Io={Target,Read,Write};uint16_t Updated;
 MTK_AW_VOLUME_UPDATE_RESULT U=Aw88261UpdateVolume(&Io,Aw88261DecodeInitialVolume(Raw),Attenuation,&Updated);
 R.TransportStatus=U.TransportStatus;
 if(U.Code==AwVolumeReadFailed){R.Code=AwProfileVolumeReadFailed;return R;}
 R.WriteAttempted=1;
 if(U.Code!=AwVolumeUpdated){R.Code=AwProfileVolumeWriteFailed;return R;}
 *Applied=Updated;R.Code=AwProfileVolumeApplied;return R;
}
