// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FmPath.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define C(X) do{Checks++;if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);exit(1);}}while(0)
/* AFE register model: AFE_AGENT_ON SET/CLR aliases, AFE_IRQ_MCU_CLR, a
 * VUL2 cursor, an access trace and one injectable failing access. */
static unsigned Checks;
static uint32_t Reg[0x2000/4];
typedef struct {uint32_t Offset,Value;int Write;} ACCESS;
static ACCESS Trace[256];static unsigned Count,FailAt,StuckAgent,StuckClock,StuckPad,Unstable;
static int Ctx;
static int32_t Read32(void *X,uint32_t O,uint32_t *V){
  C(X==&Ctx&&O<0x2000&&!(O&3)&&Count<256);
  Trace[Count]=(ACCESS){O,0,0};
  if(++Count==FailAt)return -5;
  if(O==0x218&&Unstable){Unstable--;Reg[0x218/4]^=1;}
  *V=Reg[O/4];Trace[Count-1].Value=*V;return 0;
}
static int32_t Write32(void *X,uint32_t O,uint32_t V){
  C(X==&Ctx&&O<0x2000&&!(O&3)&&Count<256);
  Trace[Count]=(ACCESS){O,V,1};
  if(++Count==FailAt)return -7;
  if(O==0x1b04){if(!StuckAgent)Reg[0x1b00/4]|=V;}
  else if(O==0x1b08){if(!StuckAgent)Reg[0x1b00/4]&=~V;}
  else if(O==0x3a8)Reg[0x3a4/4]&=~V;
  else if(O==0x004&&StuckClock){}
  else if(O==0xc78&&StuckPad)Reg[O/4]=V|0x10000000u;
  else Reg[O/4]=V;
  return 0;
}
static const MTK_AFE_FORMAT_IO Io={&Ctx,Read32,Write32};
static void Reset(void){memset(Reg,0,sizeof Reg);memset(Trace,0,sizeof Trace);Count=FailAt=StuckAgent=StuckClock=StuckPad=Unstable=0;}
static unsigned Writes(uint32_t O){unsigned N=0;for(unsigned I=0;I<Count;I++)N+=Trace[I].Write&&Trace[I].Offset==O;return N;}
static int Before(uint32_t A,uint32_t B){ /* first write to A precedes the first write to B */
  int Ia=-1,Ib=-1;
  for(unsigned I=0;I<Count;I++)if(Trace[I].Write){if(Ia<0&&Trace[I].Offset==A)Ia=(int)I;if(Ib<0&&Trace[I].Offset==B)Ib=(int)I;}
  return Ia>=0&&Ib>=0&&Ia<Ib;
}
static const MTK_AFE_CAPTURE_BUFFER Ring={0x40000000u,192000,1920};
typedef MTK_FM_PATH_RESULT (*STEP)(void);
static uint32_t Cleared;
static MTK_FM_PATH_RESULT ClockOn(void){return MtkFmPathClockOn(&Io,&Cleared);}
static MTK_FM_PATH_RESULT Configure(void){return MtkFmPathConfigure(&Ring,&Io);}
static MTK_FM_PATH_RESULT Connsys(void){return MtkFmPathConnsys(&Io);}
static MTK_FM_PATH_RESULT RouteOn(void){return MtkFmPathRoute(&Io,1);}
static MTK_FM_PATH_RESULT Enable(void){return MtkFmPathMemifEnable(&Io);}
static MTK_FM_PATH_RESULT Irq(void){return MtkFmPathStartIrq(&Io,480);}
static MTK_FM_PATH_RESULT Trigger(void){return MtkFmPathTrigger(&Io);}
static MTK_FM_PATH_RESULT MemifStop(void){return MtkFmPathMemifStop(&Io);}
static MTK_FM_PATH_RESULT ConnsysStop(void){return MtkFmPathConnsysStop(&Io);}
static MTK_FM_PATH_RESULT RouteOff(void){return MtkFmPathRoute(&Io,0);}
static MTK_FM_PATH_RESULT ClockOff(void){return MtkFmPathClockOff(&Io,Cleared);}
static const STEP Start[]={ClockOn,Configure,Connsys,RouteOn,Enable,Irq,Trigger};
static const STEP Stop[]={MemifStop,ConnsysStop,RouteOff,ClockOff};
static void Boot(void){
  Reset();
  Reg[0x004/4]=0x00001000u|0x00000004u;  /* ASRC clock gated, other gates kept */
  Reg[0x20c/4]=0x0000811fu;              /* stale format, buffer-full command bit */
  Reg[0xc78/4]=0x10000041u;              /* stale pad select, BYPSRC, enable */
  Reg[0xc88/4]=0x00010000u;              /* mono */
  Reg[0x2e8/4]=0x30f00000u;              /* other IRQ modes kept */
  Reg[0x3a0/4]=0x00002001u;Reg[0x3b4/4]=0x00002001u;Reg[0x3d4/4]=0x00004000u;
  Reg[0x1b00/4]=0x80000010u;             /* DL1 and VUL12 running */
}
int main(void){
  /* Full start on a running speaker and microphone. */
  Boot();
  for(unsigned I=0;I<sizeof Start/sizeof Start[0];I++){
    MTK_FM_PATH_RESULT R=Start[I]();C(R.Completed&&!R.Status&&!R.Offset);
  }
  C(Cleared==1&&Reg[0x004/4]==0x4);
  C(Reg[0x214/4]==0x40000000u&&Reg[0x224/4]==0x40000000u+192000-1&&!Reg[0x210/4]&&!Reg[0x220/4]);
  C(Reg[0x20c/4]==0x0a00000cu&&Writes(0x20c)==1); /* bits 2..3 are not format fields: kept */
  for(unsigned I=0;I<Count;I++)if(Trace[I].Write&&Trace[I].Offset==0x20c)C(!(Trace[I].Value&0x8000u));
  C(Reg[0xc78/4]==0x00000A0Du);
  C(Reg[0xc8c/4]==0x001E0000u&&Reg[0xc90/4]==0x00140000u&&Reg[0xca4/4]==0x00036000u&&
    Reg[0xca8/4]==0x0002FC00u&&Reg[0xc98/4]==0x00007EF4u&&Reg[0xc94/4]==0x00FF5987u&&Reg[0xc88/4]==0);
  C(Reg[0xc80/4]==0x11u&&Reg[0x980/4]==4u&&Reg[0x984/4]==8u);
  C(Reg[0x3d4/4]==0&&Reg[0x3b4/4]==0x6001u&&Reg[0x3a0/4]==0x6001u);
  C(Reg[0x60c/4]==480&&Reg[0x2e8/4]==0x3af00000u);
  C(Reg[0x1b00/4]==0x80080010u);
  /* Only bit 19 ever reaches the agent aliases; no DL1/VUL12 bit is replayed. */
  for(unsigned I=0;I<Count;I++)if(Trace[I].Write&&(Trace[I].Offset==0x1b04||Trace[I].Offset==0x1b08))C(Trace[I].Value==0x80000u);
  /* Stock order: clock, memif window, back-end configuration, interconnect,
   * IRQ14 routing, memif on, IRQ14, then the back-end trigger. */
  C(Before(0x004,0x214)&&Before(0x20c,0xc78)&&Before(0xc94,0x980)&&Before(0x984,0x3b4)&&
    Before(0x1b04,0x60c)&&Before(0x3a0,0xc80));
  /* Position inside the ring. */
  uint32_t At=0;Reg[0x21c/4]=0x40000000u+3841;
  C(MtkFmPathPosition(&Ring,&Io,&At).Completed&&At==3840);
  Reg[0x21c/4]=0x40000000u+192000;
  MTK_FM_PATH_RESULT P=MtkFmPathPosition(&Ring,&Io,&At);C(!P.Completed&&P.Offset==0x21c&&P.Status);
  Reg[0x21c/4]=0x3fffffffu;C(!MtkFmPathPosition(&Ring,&Io,&At).Completed);
  Reg[0x21c/4]=0x40000010u;Unstable=2;C(MtkFmPathPosition(&Ring,&Io,&At).Completed&&At==16&&!Reg[0x218/4]);
  Unstable=6;Count=0;P=MtkFmPathPosition(&Ring,&Io,&At);C(!P.Completed&&P.Offset==0x218);Reg[0x218/4]=0;
  /* Full stop. */
  Count=0;
  for(unsigned I=0;I<sizeof Stop/sizeof Stop[0];I++){MTK_FM_PATH_RESULT R=Stop[I]();C(R.Completed);}
  C(Reg[0x1b00/4]==0x80000010u&&Reg[0x3a0/4]==0x2001u&&Reg[0x3b4/4]==0x2001u);
  C(Reg[0xc80/4]==0x10u&&Reg[0xc94/4]==0x00FF5986u&&Reg[0xc78/4]==0x00000A4Cu);
  C(!Reg[0x980/4]&&!Reg[0x984/4]&&Reg[0x004/4]==0x1004u);
  C(Before(0x1b08,0x3a0)&&Before(0x3a0,0x3b4)&&Before(0x3b4,0x3a8)&&Before(0x3a8,0xc80)&&Before(0xc78,0x980)&&Before(0x984,0x004));
  for(unsigned I=0;I<Count;I++)if(Trace[I].Write&&Trace[I].Offset==0x3a8)C(Trace[I].Value==0x4000u);
  /* Position needs the running memif. */
  P=MtkFmPathPosition(&Ring,&Io,&At);C(!P.Completed&&P.Offset==0x1b00);
  /* Stop again is harmless. */
  Count=0;for(unsigned I=0;I<sizeof Stop/sizeof Stop[0];I++)C(Stop[I]().Completed);
  C(Reg[0x004/4]==0x1004u&&Reg[0x1b00/4]==0x80000010u);

  /* Clock already ungated: never written, never gated again. */
  Boot();Reg[0x004/4]=0x4;
  C(ClockOn().Completed&&!Cleared&&!Writes(0x004));
  Count=0;C(ClockOff().Completed&&!Count);
  /* A gate that does not clear is refused, and still restored. */
  Boot();StuckClock=1;Reg[0x004/4]=0x1000u;
  P=ClockOn();C(!P.Completed&&P.Offset==0x004&&Cleared==1);
  StuckClock=0;C(ClockOff().Completed&&Reg[0x004/4]==0x1000u);

  /* Every access of every start and stop step can fail: the step stops at
   * that access and reports it; the full stop still runs afterwards. */
  for(unsigned S=0;S<sizeof Start/sizeof Start[0];S++){
    Boot();Count=0;
    for(unsigned I=0;I<S;I++)C(Start[I]().Completed);
    unsigned Base=Count,Max=0;
    { /* count the accesses of step S */
      uint32_t Saved[0x2000/4];memcpy(Saved,Reg,sizeof Reg);uint32_t K=Cleared;
      C(Start[S]().Completed);Max=Count-Base;memcpy(Reg,Saved,sizeof Reg);Cleared=K;Count=Base;
    }
    C(Max>0);
    for(unsigned F=1;F<=Max;F++){
      uint32_t Saved[0x2000/4];memcpy(Saved,Reg,sizeof Reg);uint32_t K=Cleared;
      Count=Base;FailAt=Base+F;
      MTK_FM_PATH_RESULT R=Start[S]();
      C(!R.Completed&&(R.Status==-5||R.Status==-7)&&Count==Base+F&&R.Offset==Trace[Base+F-1].Offset);
      FailAt=0;Count=0;
      for(unsigned I=0;I<sizeof Stop/sizeof Stop[0];I++)C(Stop[I]().Completed);
      C(!(Reg[0x1b00/4]&0x80000u)&&!(Reg[0x3a0/4]&0x4000u)&&!(Reg[0x3b4/4]&0x4000u)&&!(Reg[0xc78/4]&1u)&&
        !(Reg[0xc80/4]&1u)&&!Reg[0x980/4]&&!Reg[0x984/4]&&(Reg[0x1b00/4]&0x80000010u)==0x80000010u);
      C(Reg[0x004/4]==0x1004u);
      memcpy(Reg,Saved,sizeof Reg);Cleared=K;
    }
  }
  for(unsigned S=0;S<sizeof Stop/sizeof Stop[0];S++){
    Boot();for(unsigned I=0;I<sizeof Start/sizeof Start[0];I++)C(Start[I]().Completed);
    for(unsigned I=0;I<S;I++)C(Stop[I]().Completed);
    unsigned Base=Count;uint32_t Saved[0x2000/4];memcpy(Saved,Reg,sizeof Reg);
    C(Stop[S]().Completed);unsigned Max=Count-Base;C(Max>0);
    for(unsigned F=1;F<=Max;F++){
      memcpy(Reg,Saved,sizeof Reg);Count=Base;FailAt=Base+F;
      MTK_FM_PATH_RESULT R=Stop[S]();C(!R.Completed&&R.Status&&R.Offset==Trace[Base+F-1].Offset);FailAt=0;
    }
  }
  /* Readback mismatches. */
  Boot();C(ClockOn().Completed);Reg[0x1b00/4]|=0x80000u;
  P=Configure();C(!P.Completed&&P.Offset==0x1b00&&!Writes(0x214));
  Boot();StuckAgent=1;C(ClockOn().Completed&&Configure().Completed&&Connsys().Completed&&RouteOn().Completed);
  P=Enable();C(!P.Completed&&P.Offset==0x1b00);
  Reg[0x1b00/4]|=0x80000u;P=MemifStop();C(!P.Completed&&P.Offset==0x1b00);
  /* A pad select that will not return to the connsys pad is refused before
   * any ASRC write. */
  Boot();StuckPad=1;P=Connsys();C(!P.Completed&&P.Offset==0xc78&&!Writes(0xc8c));
  /* Invalid arguments: no access. */
  Boot();
  MTK_AFE_CAPTURE_BUFFER Bad=Ring;Bad.DmaBase=0;C(!MtkFmPathConfigure(&Bad,&Io).Completed&&!Count);
  Bad=Ring;Bad.DmaBase|=8;C(!MtkFmPathConfigure(&Bad,&Io).Completed&&!Count);
  Bad=Ring;Bad.PeriodBytes=1928;C(!MtkFmPathConfigure(&Bad,&Io).Completed&&!Count);
  C(!MtkFmPathConfigure(NULL,&Io).Completed&&!MtkFmPathConfigure(&Ring,NULL).Completed&&!Count);
  C(!MtkFmPathStartIrq(&Io,0).Completed&&!MtkFmPathStartIrq(&Io,0x40000).Completed&&!Count);
  C(!MtkFmPathClockOn(&Io,NULL).Completed&&!MtkFmPathPosition(&Ring,&Io,NULL).Completed&&!Count);
  MTK_AFE_FORMAT_IO NoWrite={&Ctx,Read32,NULL};
  C(!MtkFmPathMemifStop(&NoWrite).Completed&&!MtkFmPathTrigger(NULL).Completed&&!Count);
  printf("FmPath: %u checks; CONNSYS I2S, ASRC, interconnect, VUL2 and IRQ14 start/stop, clock gate, position, every failing access\n",Checks);
  return 0;
}
