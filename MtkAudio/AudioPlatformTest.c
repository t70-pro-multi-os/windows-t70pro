// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioPlatform.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
static uint32_t Regs[MtkAudioRegions][0x400];
static unsigned Reads,FailAt;static int32_t FailStatus;
static uint32_t Trace[64][2];
static int32_t Read(void *Context,MTK_AUDIO_REGION Region,uint32_t Offset,uint32_t *Value){
  C(Context==(void *)Regs&&(unsigned)Region<MtkAudioRegions&&Offset<0x1000&&!(Offset&3)&&Value);
  if(Reads<64){Trace[Reads][0]=Region;Trace[Reads][1]=Offset;}
  if(++Reads==FailAt)return FailStatus;
  *Value=Regs[Region][Offset/4];return 0;
}
static uint32_t GoodPcw(void){return (uint32_t)((UINT64_C(3145728000)<<24)/UINT64_C(26000000));}
static void Good(void){
  memset(Regs,0,sizeof Regs);
  Regs[MtkAudioSpm][0x16c/4]=0x00400000u|0x12u;     /* other domains on too */
  Regs[MtkAudioSpm][0x170/4]=0x00400000u|0x12u;
  Regs[MtkAudioSpm][0x358/4]=0x0000000du|0x00f00000u; /* unrelated high bits */
  Regs[MtkAudioInfra][0x710/4]=~(1u<<4);
  Regs[MtkAudioInfra][0x094/4]=~(1u<<25);
  Regs[MtkAudioInfra][0x0ac/4]=~(1u<<4);
  Regs[MtkAudioTopck][0x080/4]=0x00000101u;
  Regs[MtkAudioTopck][0x090/4]=0x00000000u;
  Regs[MtkAudioApmixed][0x32c/4]=0x00000001u;
  Regs[MtkAudioApmixed][0x33c/4]=0x00000001u;
  Regs[MtkAudioApmixed][0x330/4]=4u<<24;
  Regs[MtkAudioApmixed][0x334/4]=GoodPcw();
  Regs[MtkAudioTopck][0x0e0/4]=0x00000100u;
  Regs[MtkAudioTopck][0x0d0/4]=0x00000300u;
  Regs[MtkAudioGpio][0x360/4]=0x10022200u;
}
static MTK_AUDIO_PLATFORM_RESULT Run(void){
  MTK_AUDIO_PLATFORM_IO Io={Regs,Read};Reads=0;return MtkAudioPlatformCheck(&Io);
}
typedef struct {uint32_t Region,Offset,Mask,Expected;MTK_AUDIO_PLATFORM_CODE Code;} Rule;
static const Rule Rules[]={
  {MtkAudioSpm,0x16c,1u<<22,1u<<22,MtkAudioPlatformDomainOff},
  {MtkAudioSpm,0x170,1u<<22,1u<<22,MtkAudioPlatformDomainOff},
  {MtkAudioSpm,0x358,0x111fu,0xdu,MtkAudioPlatformDomainControl},
  {MtkAudioInfra,0x710,1u<<4,0,MtkAudioPlatformBusProtected},
  {MtkAudioInfra,0x094,1u<<25,0,MtkAudioPlatformInfraAudioGate},
  {MtkAudioInfra,0x0ac,1u<<4,0,MtkAudioPlatformInfra26mGate},
  {MtkAudioTopck,0x080,0x83000000u,0,MtkAudioPlatformAudioMux},
  {MtkAudioTopck,0x090,0x82u,0,MtkAudioPlatformIntbusMux},
  {MtkAudioApmixed,0x32c,1u,1u,MtkAudioPlatformApll2Off},
  {MtkAudioApmixed,0x33c,3u,1u,MtkAudioPlatformApll2Off},
  {MtkAudioTopck,0x0e0,0x8100u,0x100u,MtkAudioPlatformAud2Mux},
  {MtkAudioTopck,0x0d0,0x8300u,0x300u,MtkAudioPlatformEngen2Mux},
  {MtkAudioGpio,0x360,0x77700u,0x22200u,MtkAudioPlatformPinmux},
};
int main(void){
  /* Exact ordered read set for the ready state. */
  Good();MTK_AUDIO_PLATFORM_RESULT R=Run();
  C(R.Code==MtkAudioPlatformReady&&R.Status==0&&R.Reads==15&&Reads==15);
  static const uint32_t Order[15][2]={{0,0x16c},{0,0x170},{0,0x358},{1,0x710},{1,0x094},{1,0x0ac},
    {2,0x080},{2,0x090},{3,0x32c},{3,0x33c},{3,0x330},{3,0x334},{2,0x0e0},{2,0x0d0},{4,0x360}};
  for(unsigned I=0;I<15;I++)C(Trace[I][0]==Order[I][0]&&Trace[I][1]==Order[I][1]);
  /* Every single-bit flip of every checked register. */
  for(unsigned K=0;K<sizeof Rules/sizeof Rules[0];K++)for(unsigned Bit=0;Bit<32;Bit++){
    Good();Regs[Rules[K].Region][Rules[K].Offset/4]^=1u<<Bit;
    uint32_t V=Regs[Rules[K].Region][Rules[K].Offset/4];
    R=Run();
    if((V&Rules[K].Mask)!=Rules[K].Expected){
      C(R.Code==Rules[K].Code&&R.Region==Rules[K].Region&&R.Offset==Rules[K].Offset&&R.Value==V);
      C(R.Reads==Reads&&Reads<=15);
    }else C(R.Code==MtkAudioPlatformReady);
  }
  /* Intbus parents: 26M and mainpll_d4_d4 accepted, others rejected. */
  for(uint32_t P=0;P<4;P++){Good();Regs[MtkAudioTopck][0x90/4]=P;R=Run();
    C(R.Code==(P<2?MtkAudioPlatformReady:MtkAudioPlatformIntbusMux));}
  /* audio_sel parent must be 26M (stock enable_clock). */
  for(uint32_t P=1;P<4;P++){Good();Regs[MtkAudioTopck][0x80/4]|=P<<24;C(Run().Code==MtkAudioPlatformAudioMux);}
  /* APLL2 rate: stock recalc, within 100 ppm of 196.608 MHz. */
  C(MtkAudioApllRate(4u<<24,GoodPcw())>=196608000u-19660u&&MtkAudioApllRate(4u<<24,GoodPcw())<=196608000u+19660u);
  C(MtkAudioApllRate(0,0)==0&&MtkAudioApllRate(0,1u<<24)==26000000u&&MtkAudioApllRate(1u<<24,3u<<24)==39000000u);
  C(MtkAudioApllRate(0,(1u<<24)+1)==26000002u);  /* stock rounds a fractional VCO up */
  for(int Delta=-400000;Delta<=400000;Delta+=2500){
    Good();Regs[MtkAudioApmixed][0x334/4]=GoodPcw()+(uint32_t)Delta;
    uint64_t Rate=MtkAudioApllRate(4u<<24,GoodPcw()+(uint32_t)Delta);
    int InRange=Rate+19660u>=196608000u&&Rate<=196608000u+19660u;
    R=Run();C(R.Code==(InRange?MtkAudioPlatformReady:MtkAudioPlatformApll2Rate));
    if(!InRange)C(R.Region==MtkAudioApmixed&&R.Offset==0x334&&R.Reads==12);
  }
  for(uint32_t Pd=0;Pd<8;Pd++){Good();Regs[MtkAudioApmixed][0x330/4]=Pd<<24;
    C(Run().Code==(Pd==4?MtkAudioPlatformReady:MtkAudioPlatformApll2Rate));}
  /* A read failure at any position stops immediately and keeps the status. */
  for(unsigned At=1;At<=15;At++){
    Good();FailAt=At;FailStatus=(int32_t)(0xc0000000u|At);R=Run();
    C(R.Code==MtkAudioPlatformReadFailed&&R.Status==FailStatus&&Reads==At&&R.Reads==At);
    C(R.Region==Order[At-1][0]&&R.Offset==Order[At-1][1]&&R.Value==0);
  }
  FailAt=0;
  C(MtkAudioPlatformCheck(NULL).Code==MtkAudioPlatformInvalid);
  {MTK_AUDIO_PLATFORM_IO Io={Regs,NULL};C(MtkAudioPlatformCheck(&Io).Code==MtkAudioPlatformInvalid);}
  /* Stock region bases. */
  C(MTK_AUDIO_REGION_BASE(MtkAudioSpm)==0x10006000u&&MTK_AUDIO_REGION_BASE(MtkAudioInfra)==0x10001000u&&
    MTK_AUDIO_REGION_BASE(MtkAudioTopck)==0x10000000u&&MTK_AUDIO_REGION_BASE(MtkAudioApmixed)==0x1000c000u&&
    MTK_AUDIO_REGION_BASE(MtkAudioGpio)==0x10005000u);
  printf("Audio platform read-only prerequisites: %u checks\n",Checks);
  return 0;
}
