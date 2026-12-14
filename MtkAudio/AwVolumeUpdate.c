// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwVolumeUpdate.h"
MTK_AW_VOLUME_UPDATE_RESULT Aw88261UpdateVolume(const MTK_AW_VOLUME_IO *Io,
  uint16_t Initial,uint32_t Requested,uint16_t *AppliedRegister) {
  MTK_AW_VOLUME_UPDATE_RESULT Result={AwVolumeInvalid,0};
  uint16_t Existing,Updated;
  if(!Io || !Io->Read || !Io->Write || !AppliedRegister || Initial>783 ||
     Requested>MTK_AW88261_ATTENUATION_LIMIT)return Result;
  Result.TransportStatus=Io->Read(Io->Context,MTK_AW88261_VOLUME_REGISTER,&Existing);
  if(Result.TransportStatus!=0){Result.Code=AwVolumeReadFailed;return Result;}
  Updated=Aw88261ComposeVolume(Existing,Initial,Requested);
  Result.TransportStatus=Io->Write(Io->Context,MTK_AW88261_VOLUME_REGISTER,Updated);
  if(Result.TransportStatus!=0){Result.Code=AwVolumeWriteFailed;return Result;}
  *AppliedRegister=Updated;Result.Code=AwVolumeUpdated;return Result;
}
