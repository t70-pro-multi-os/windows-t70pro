// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeBringup.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
static uint32_t Regs[0x800];
static unsigned Ops,FailAt,Ignore,DacMonPolls,Stalls;static int32_t FailStatus;
static uint32_t Writes[64][2];static unsigned WriteCount;
static int32_t Rd(void *Ctx,uint32_t A,uint32_t *V){
  C(Ctx==(void *)Regs&&A<0x2000&&!(A&3));
  if(++Ops==FailAt)return FailStatus;
  if(A==0x2ec){*V=DacMonPolls?1u:0u;if(DacMonPolls&&DacMonPolls!=~0u)DacMonPolls--;return 0;}
  *V=Regs[A/4];return 0;
}
static int32_t Wr(void *Ctx,uint32_t A,uint32_t V){
  C(Ctx==(void *)Regs&&A<0x2000&&!(A&3));
  if(++Ops==FailAt)return FailStatus;
  if(WriteCount<64){Writes[WriteCount][0]=A;Writes[WriteCount][1]=V;}WriteCount++;
  if(A==Ignore)return 0;           /* models a write the block does not accept */
  Regs[A/4]=V;return 0;
}
static void Stall(void *Ctx,uint32_t Us){C(Ctx==(void *)&Stalls&&Us==20);Stalls++;}
static const MTK_AFE_FORMAT_IO Io={Regs,Rd,Wr};
static void Reset(void){memset(Regs,0,sizeof Regs);Ops=FailAt=WriteCount=Stalls=DacMonPolls=0;Ignore=~0u;}
#define R32(A) Regs[(A)/4]
int main(void){
  /* PowerOn from a gated, never-enabled block. */
  Reset();R32(0x000)=0x0004u|0x00040200u;R32(0x8cc)=0x2u|0x8u;R32(0x3d4)=0x3u;R32(0x3b4)=0x2u;
  MTK_AFE_BRINGUP_RESULT R=MtkAfePowerOn(&Io);
  C(R.Completed&&R.Status==0&&R.Step==10&&R.Writes==8&&WriteCount==8);
  C(R32(0x000)==(0x00040200u|(1u<<29))&&R32(0x8cc)==0x8u&&R32(0x048)==~0u&&R32(0x994)==~0u);
  C(R32(0x010)==1u&&R32(0x3d4)==0x2u&&R32(0x3b4)==0x3u);
  static const uint32_t OnOrder[8]={0x000,0x000,0x8cc,0x048,0x994,0x010,0x3d4,0x3b4};
  for(unsigned I=0;I<8;I++)C(Writes[I][0]==OnOrder[I]);
  C(Writes[0][1]==0x00040200u&&Writes[1][1]==(0x00040200u|(1u<<29)));
  /* Already on: only the two unconditional CONN_24BIT writes repeat. */
  WriteCount=0;Ops=0;R=MtkAfePowerOn(&Io);C(R.Completed&&R.Writes==2&&WriteCount==2);
  /* AFE_ON not accepted (unclocked/secure block): fail before IRQ routing. */
  Reset();Ignore=0x010;R=MtkAfePowerOn(&Io);
  C(!R.Completed&&R.Status==(int32_t)0xc00000a3&&R.Offset==0x010&&R.Step==6&&R32(0x3b4)==0);
  /* IRQ0 AP enable not accepted: fail at the last readback. */
  Reset();Ignore=0x3b4;R=MtkAfePowerOn(&Io);
  C(!R.Completed&&R.Status==(int32_t)0xc00000a3&&R.Offset==0x3b4&&R.Step==9);
  /* Any transport failure stops at that operation with its exact status. */
  for(unsigned At=1;At<=14;At++){
    Reset();R32(0x000)=4u;FailAt=At;FailStatus=(int32_t)(0xc0001000u+At);
    R=MtkAfePowerOn(&Io);C(!R.Completed&&R.Status==FailStatus&&Ops==At);
  }
  /* PowerOff: AFE_ON off, bounded DAC_MON poll, IRQ clear x2, sine reset, gate. */
  Reset();R32(0x010)=0x11u;R32(0x1dc)=0x40u;R32(0x1f0)=0x1234u;DacMonPolls=3;
  R=MtkAfePowerOff(&Io,Stall,&Stalls);
  C(R.Completed&&!R.TimedOut&&Stalls==3&&R32(0x010)==0x10u&&R32(0x1f0)==0&&R32(0x1dc)==0x7fu&&R32(0x000)==4u);
  C(WriteCount==6&&Writes[0][0]==0x010&&Writes[1][0]==0x3a8&&Writes[1][1]==~0u&&Writes[2][0]==0x3a8&&
    Writes[3][0]==0x1f0&&Writes[4][0]==0x1dc&&Writes[5][0]==0x000);
  /* Stuck DAC_MON: bounded (1000 reads, 999 stalls of 20 us), then proceed. */
  Reset();R32(0x010)=1u;DacMonPolls=~0u;R=MtkAfePowerOff(&Io,Stall,&Stalls);
  C(R.Completed&&R.TimedOut&&Stalls==999&&R32(0x000)==4u);
  for(unsigned At=1;At<=10;At++){
    Reset();R32(0x010)=1u;FailAt=At;FailStatus=(int32_t)(0xc0002000u+At);
    R=MtkAfePowerOff(&Io,Stall,&Stalls);C(!R.Completed&&R.Status==FailStatus&&Ops==At);
  }
  C(MtkAfePowerOff(&Io,NULL,NULL).Status==(int32_t)0xc000000d);
  /* Speaker path at 48 kHz: route, I2S3 config, APLL2 AFE side, HD_EN, EN. */
  Reset();R32(0x040)=0x80002004u|0x1000u;R32(0x020)=0x1u;R32(0x024)=0x2u;R32(0x000)=0x00040204u;
  R32(0x3f4)=0xffff0008u;R32(0xdd0)=0x1u;
  R=MtkAfeSpeakerEnable(&Io,48000);
  C(R.Completed&&R.Step==10&&R32(0x020)==0x21u&&R32(0x024)==0x42u);
  C(R32(0x040)==(0x1000u|0xa0au|1u)&&R32(0x000)==0x4u&&R32(0x3f4)==(0xffff0000u|0x8u|0x434u|1u)&&R32(0xdd0)==0x3u);
  static const uint32_t EnOrder[]={0x020,0x024,0x040,0x000,0x000,0x3f4,0x3f4,0xdd0,0x040};
  C(WriteCount==9);for(unsigned I=0;I<9;I++)C(Writes[I][0]==EnOrder[I]);
  C(Writes[2][1]==(0x1000u|0xa0au));      /* EN/HD preserved by mask 0xffffeffe */
  for(uint32_t Rate=0;Rate<200000;Rate+=1000)if(Rate!=48000){
    Ops=0;R=MtkAfeSpeakerEnable(&Io,Rate);C(!R.Completed&&R.Status==(int32_t)0xc000000d&&!Ops);
  }
  C(MtkAfeSpeakerEnable(&Io,44100).Status==(int32_t)0xc000000d);
  /* Disable in reverse DAPM order; unrelated bits stay. */
  WriteCount=0;Ops=0;R=MtkAfeSpeakerDisable(&Io);
  C(R.Completed&&R32(0x040)==0xa0au&&R32(0xdd0)==1u&&(R32(0x3f4)&1u)==0&&R32(0x000)==(0x4u|0x40200u));
  C(R32(0x020)==1u&&R32(0x024)==2u);
  static const uint32_t OffOrder[]={0x040,0x040,0xdd0,0x3f4,0x000,0x000,0x020,0x024};
  C(WriteCount==8);for(unsigned I=0;I<8;I++)C(Writes[I][0]==OffOrder[I]);
  for(unsigned At=1;At<=18;At++){
    Reset();FailAt=At;FailStatus=(int32_t)(0xc0003000u+At);R=MtkAfeSpeakerEnable(&Io,48000);
    C(!R.Completed&&R.Status==FailStatus&&Ops==At);
  }
  MTK_AFE_FORMAT_IO Bad={Regs,NULL,Wr};
  C(MtkAfePowerOn(NULL).Status==(int32_t)0xc000000d&&MtkAfePowerOn(&Bad).Status==(int32_t)0xc000000d);
  C(MtkAfeSpeakerDisable(&Bad).Status==(int32_t)0xc000000d);
  /* Start-time path reset: three reads and nothing else when the path is off. */
  Reset();R32(0x040)=0xa0au;R32(0x020)=0x1u;R32(0x024)=0x2u;R32(0x000)=0x40200u;
  R=MtkAfeSpeakerReset(&Io);
  C(R.Completed&&!R.Writes&&!WriteCount&&R.Reads==3&&Ops==3&&R.Value==0xa0au&&R.Status==0);
  /* Any of I2S3_EN, I2S3_HD_EN or a PLAYBACK1_TO_I2S3 bit left set: the
   * SpeakerDisable sequence runs, leaving the same state as a clean start. */
  static const uint32_t Left[4][3]={{0xa0bu,0x1u,0x2u},{0x1a0au,0x1u,0x2u},{0xa0au,0x21u,0x2u},{0xa0au,0x1u,0x42u}};
  for(unsigned I=0;I<4;I++){
    Reset();R32(0x040)=Left[I][0];R32(0x020)=Left[I][1];R32(0x024)=Left[I][2];
    R32(0x000)=0x4u;R32(0xdd0)=0x3u;R32(0x3f4)=0x435u;
    R=MtkAfeSpeakerReset(&Io);
    C(R.Completed&&R.Writes&&R.Value==Left[I][0]&&R.Reads>=3);
    C(R32(0x040)==0xa0au&&R32(0x020)==0x1u&&R32(0x024)==0x2u&&R32(0xdd0)==0x1u&&!(R32(0x3f4)&1u));
    C(R32(0x000)==(0x4u|0x40200u));
    WriteCount=0;R=MtkAfeSpeakerReset(&Io);C(R.Completed&&!WriteCount);   /* now clean */
  }
  /* Read failure: stops at that read with its status, nothing written. */
  for(unsigned At=1;At<=3;At++){
    Reset();R32(0x040)=0x1u;FailAt=At;FailStatus=(int32_t)(0xc0004000u+At);R=MtkAfeSpeakerReset(&Io);
    C(!R.Completed&&R.Status==FailStatus&&!WriteCount&&R.Step==At-1);
  }
  C(MtkAfeSpeakerReset(&Bad).Status==(int32_t)0xc000000d&&MtkAfeSpeakerReset(NULL).Status==(int32_t)0xc000000d);
  printf("AFE bring-up sequences: %u checks\n",Checks);
  return 0;
}
