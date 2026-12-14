// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwProfile.h"
#include "AwBoard.h"
int AwProfileView(const void *Acf,size_t Bytes,uint64_t ControllerBase,
                     uint16_t Address,uint16_t SoundChannel,uint16_t Profile,
                     MTK_AW_PROFILE_VIEW *View) {
  MTK_AW_REGISTER First;
  MTK_AW_PROFILE_VIEW V={0};
  if(!View || !AwBoardRegister(Acf,Bytes,ControllerBase,Address,SoundChannel,
                                 Profile,0,&First) ||
     !AwAcfFind(Acf,Bytes,SoundChannel,Profile,4,&V.Section) ||
     !AwRegisterBinValidate(V.Section.Data,V.Section.Length,&V.RecordCount) ||
     !AwPreflightCount(V.Section.Data,V.Section.Length,&V.SpecialCount))return 0;
  *View=V;return 1;
}
