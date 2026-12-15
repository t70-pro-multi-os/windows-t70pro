// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CapturePins.h"
static MTK_CAPTURE_PINS_RESULT CheckPins(const MTK_AUDIO_PLATFORM_IO *Io,const uint32_t *Pins,unsigned Count){
  MTK_CAPTURE_PINS_RESULT R={MtkCapturePinsInvalid,0,0,0,0};
  if(!Io||!Io->Read32)return R;
  for(unsigned I=0;I<Count;I++){
    uint32_t Pin=Pins[I],Offset=0x300u+(Pin/8u)*0x10u,Shift=(Pin%8u)*4u,V=0;
    R.Pin=Pin;R.Offset=Offset;
    if((R.Status=Io->Read32(Io->Context,MtkAudioGpio,Offset,&V))!=0){R.Code=MtkCapturePinsReadFailed;R.Value=0;return R;}
    R.Value=V;
    if(((V>>Shift)&7u)!=1u){R.Code=MtkCapturePinsMode;return R;}
  }
  uint32_t Dir=0;R.Pin=0;R.Offset=0x050u;
  if((R.Status=Io->Read32(Io->Context,MtkAudioGpio,0x050u,&Dir))!=0){R.Code=MtkCapturePinsReadFailed;R.Value=0;return R;}
  R.Value=Dir;
  for(unsigned I=0;I<Count;I++)
    if(Dir&(1u<<(Pins[I]-160u))){R.Code=MtkCapturePinsDirection;R.Pin=Pins[I];return R;}
  R.Code=MtkCapturePinsReady;R.Pin=0;R.Offset=0;R.Value=0;return R;
}

MTK_CAPTURE_PINS_RESULT MtkCapturePinsCheck(const MTK_AUDIO_PLATFORM_IO *Io){
  static const uint32_t Pins[]={169,173,175,176};
  return CheckPins(Io,Pins,sizeof Pins/sizeof Pins[0]);
}

MTK_CAPTURE_PINS_RESULT MtkPlaybackPinsCheck(const MTK_AUDIO_PLATFORM_IO *Io){
  /* aud_clk_mosi_on and aud_dat_mosi_on in the effective T70 DT. */
  static const uint32_t Pins[]={169,171,172};
  return CheckPins(Io,Pins,sizeof Pins/sizeof Pins[0]);
}
