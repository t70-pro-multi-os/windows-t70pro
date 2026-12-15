// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CapturePins.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(X) do{if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);exit(1);}}while(0)
static uint32_t Gpio[0x1000/4];
static unsigned Reads,FailAt;
static int Ctx;
static int32_t Read32(void *C,MTK_AUDIO_REGION Region,uint32_t O,uint32_t *V){
  CHECK(C==&Ctx&&Region==MtkAudioGpio&&O<0x1000&&!(O&3));
  if(++Reads==FailAt)return -7;
  *V=Gpio[O/4];return 0;
}
static const MTK_AUDIO_PLATFORM_IO Io={&Ctx,Read32};
/* AudioPowerDxe end state: GPIO_MODE21 (0x450) pins 169/173/175 and
 * GPIO_MODE22 (0x460) pin 176 in function 1, GPIO_DIR5 (0x050) input. */
static void Reset(void){
  memset(Gpio,0,sizeof Gpio);Reads=FailAt=0;
  Gpio[0x450/4]=0x10101010u|(1u<<4)|(1u<<20)|(1u<<28);
  Gpio[0x460/4]=0x22222221u;
  Gpio[0x050/4]=~((1u<<9)|(1u<<13)|(1u<<15)|(1u<<16));
}
int main(void){
  Reset();
  /* Neighbours in other functions or outputs do not matter. */
  Gpio[0x450/4]=0x12121212u;Gpio[0x460/4]=0x77777771u;
  MTK_CAPTURE_PINS_RESULT R=MtkCapturePinsCheck(&Io);
  CHECK(R.Code==MtkCapturePinsReady&&Reads==5);
  static const struct {uint32_t Pin,Offset,Shift;} Pins[]={{169,0x450,4},{173,0x450,20},{175,0x450,28},{176,0x460,0}};
  for(unsigned I=0;I<4;I++)
    for(uint32_t Mode=0;Mode<8;Mode++){
      if(Mode==1)continue;
      Reset();Gpio[Pins[I].Offset/4]=(Gpio[Pins[I].Offset/4]&~(7u<<Pins[I].Shift))|(Mode<<Pins[I].Shift);
      R=MtkCapturePinsCheck(&Io);
      CHECK(R.Code==MtkCapturePinsMode&&R.Pin==Pins[I].Pin&&R.Offset==Pins[I].Offset);
      CHECK(R.Value==Gpio[Pins[I].Offset/4]);
    }
  /* Bit 3 of the nibble is not part of the 3-bit mode field. */
  Reset();Gpio[0x460/4]|=8u;CHECK(MtkCapturePinsCheck(&Io).Code==MtkCapturePinsReady);
  for(unsigned I=0;I<4;I++){
    Reset();Gpio[0x050/4]|=1u<<(Pins[I].Pin-160);
    R=MtkCapturePinsCheck(&Io);
    CHECK(R.Code==MtkCapturePinsDirection&&R.Pin==Pins[I].Pin&&R.Offset==0x050);
  }
  for(unsigned F=1;F<=5;F++){
    Reset();FailAt=F;R=MtkCapturePinsCheck(&Io);
    CHECK(R.Code==MtkCapturePinsReadFailed&&R.Status==-7&&Reads==F&&!R.Value);
  }
  MTK_AUDIO_PLATFORM_IO Bad={&Ctx,NULL};Reset();
  CHECK(MtkCapturePinsCheck(&Bad).Code==MtkCapturePinsInvalid&&MtkCapturePinsCheck(NULL).Code==MtkCapturePinsInvalid&&!Reads);
  /* Stock aud_dat_mosi_on is GPIO171/172 in function 1. The shared
   * clock at GPIO169 and both data pins still use the GPIO input direction. */
  Reset();Gpio[0x450/4]=0x11111211u;
  Gpio[0x050/4]=~((1u<<9)|(1u<<11)|(1u<<12));
  R=MtkPlaybackPinsCheck(&Io);
  CHECK(R.Code==MtkCapturePinsReady&&Reads==4);
  Gpio[0x450/4]&=~(7u<<16);
  R=MtkPlaybackPinsCheck(&Io);
  CHECK(R.Code==MtkCapturePinsMode&&R.Pin==172&&R.Offset==0x450);
  Gpio[0x450/4]|=1u<<16;Gpio[0x050/4]|=1u<<11;
  R=MtkPlaybackPinsCheck(&Io);
  CHECK(R.Code==MtkCapturePinsDirection&&R.Pin==171&&R.Offset==0x050);
  puts("CapturePinsTest passed");
  return 0;
}
