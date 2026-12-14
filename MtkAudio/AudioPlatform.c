// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioPlatform.h"
uint64_t MtkAudioApllRate(uint32_t Con1,uint32_t Con2) {
  uint64_t Vco=UINT64_C(26000000)*Con2,Postdiv=UINT64_C(1)<<((Con1>>24)&7u);
  int Carry=(Vco&0xffffffu)!=0;
  Vco>>=24;if(Carry)Vco++;
  return (Vco+Postdiv-1)/Postdiv;
}
typedef struct {
  uint8_t Region;uint16_t Offset;uint32_t Mask,Expected;MTK_AUDIO_PLATFORM_CODE Code;
} MTK_AUDIO_RULE;
/* Expected value under Mask; see the header for each stock source. */
static const MTK_AUDIO_RULE Rules[]={
  {MtkAudioSpm,0x16c,1u<<22,1u<<22,MtkAudioPlatformDomainOff},
  {MtkAudioSpm,0x170,1u<<22,1u<<22,MtkAudioPlatformDomainOff},
  /* RST_B=1 ISO=0 PWR_ON=1 PWR_ON_2ND=1 CLK_DIS=0 SRAM_PDN=0 SRAM_PDN_ACK=0 */
  {MtkAudioSpm,0x358,0x111fu,0x000du,MtkAudioPlatformDomainControl},
  {MtkAudioInfra,0x710,1u<<4,0,MtkAudioPlatformBusProtected},
  {MtkAudioInfra,0x094,1u<<25,0,MtkAudioPlatformInfraAudioGate},
  {MtkAudioInfra,0x0ac,1u<<4,0,MtkAudioPlatformInfra26mGate},
  /* audio_sel ungated, parent index 0 (tck_26m_mx9). */
  {MtkAudioTopck,0x080,(1u<<31)|(3u<<24),0,MtkAudioPlatformAudioMux},
  /* aud_intbus_sel ungated, parent 0 (26M) or 1 (mainpll_d4_d4): bit 1 clear. */
  {MtkAudioTopck,0x090,(1u<<7)|2u,0,MtkAudioPlatformIntbusMux},
  {MtkAudioApmixed,0x32c,1u,1u,MtkAudioPlatformApll2Off},        /* pll_en_bit 0 */
  {MtkAudioApmixed,0x33c,3u,1u,MtkAudioPlatformApll2Off},        /* PWR_ON=1 ISO_EN=0 */
  {MtkAudioTopck,0x0e0,(1u<<15)|(1u<<8),1u<<8,MtkAudioPlatformAud2Mux},
  {MtkAudioTopck,0x0d0,(1u<<15)|(3u<<8),3u<<8,MtkAudioPlatformEngen2Mux},
  /* GPIO MODE 0x300+(pin/8)*16, 3-bit field at (pin%8)*4: pins 50,51,52. */
  {MtkAudioGpio,0x360,0x77700u,0x22200u,MtkAudioPlatformPinmux},
};
static int Read(const MTK_AUDIO_PLATFORM_IO *Io,MTK_AUDIO_PLATFORM_RESULT *R,
                uint32_t Region,uint32_t Offset,uint32_t *Value) {
  R->Region=Region;R->Offset=Offset;R->Value=0;R->Reads++;
  R->Status=Io->Read32(Io->Context,(MTK_AUDIO_REGION)Region,Offset,Value);
  if(R->Status){R->Code=MtkAudioPlatformReadFailed;return 0;}
  R->Value=*Value;return 1;
}
MTK_AUDIO_PLATFORM_RESULT MtkAudioPlatformCheck(const MTK_AUDIO_PLATFORM_IO *Io) {
  MTK_AUDIO_PLATFORM_RESULT R={MtkAudioPlatformInvalid,0,0,0,0,0};
  uint32_t V,Con1,Con2;
  if(!Io||!Io->Read32)return R;
  for(unsigned I=0;I<sizeof Rules/sizeof Rules[0];I++){
    const MTK_AUDIO_RULE *Rule=&Rules[I];
    if(!Read(Io,&R,Rule->Region,Rule->Offset,&V))return R;
    if((V&Rule->Mask)!=Rule->Expected){R.Code=Rule->Code;return R;}
    if(Rule->Region==MtkAudioApmixed&&Rule->Offset==0x33c){
      /* Stock init sets 196608000 Hz; accept pcw rounding within 100 ppm. */
      uint64_t Rate,Target=UINT64_C(196608000),Slack=Target/10000u;
      if(!Read(Io,&R,MtkAudioApmixed,0x330,&Con1)||!Read(Io,&R,MtkAudioApmixed,0x334,&Con2))return R;
      Rate=MtkAudioApllRate(Con1,Con2);
      if(Rate+Slack<Target||Rate>Target+Slack){R.Code=MtkAudioPlatformApll2Rate;return R;}
    }
  }
  R.Code=MtkAudioPlatformReady;return R;
}
