// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CaptureUplink.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(X) do{if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);exit(1);}}while(0)
/* One trace entry: 'A' AFE update, 'P' PMIC update, 'R' PMIC read, 'S' sleep. */
typedef struct {char Kind;uint32_t Address,Mask,Value,Verify;} OP;
static OP Trace[256];
static unsigned Count,Calls,FailAt,ReadIndex;
static uint32_t Reads[2];
static uint16_t Pmic[0x2500];
static uint32_t Afe[0x1000/4];
static uint32_t Slept;
static void Add(char K,uint32_t A,uint32_t M,uint32_t V,uint32_t C){
  CHECK(Count<sizeof Trace/sizeof Trace[0]);Trace[Count++]=(OP){K,A,M,V,C};
}
static int Ctx;
static int32_t Fallible(void){return ++Calls==FailAt?(int32_t)0xc0000185:0;}
static int32_t AfeUpdate(void *C,uint32_t O,uint32_t M,uint32_t V,uint32_t Verify){
  CHECK(C==&Ctx&&O<0x1000&&!(O&3)&&M&&!(V&~M)&&!(Verify&~M));
  Add('A',O,M,V,Verify);
  int32_t S=Fallible();if(S)return S;
  Afe[O/4]=(Afe[O/4]&~M)|V;return 0;
}
static int32_t PmicUpdate(void *C,uint32_t A,uint32_t M,uint32_t V){
  CHECK(C==&Ctx&&A<0x2500&&M&&M<=0xFFFF&&!(V&~M));
  Add('P',A,M,V,0);
  int32_t S=Fallible();if(S)return S;
  Pmic[A]=(uint16_t)((Pmic[A]&~M)|V);return 0;
}
static int32_t PmicRead(void *C,uint32_t A,uint32_t *V){
  CHECK(C==&Ctx&&A==0x23A0);
  Add('R',A,0,0,0);
  int32_t S=Fallible();if(S)return S;
  *V=Reads[ReadIndex++&1];return 0;
}
static void Sleep(void *C,uint32_t Us){CHECK(C==&Ctx&&Us);Add('S',0,0,Us,0);Slept+=Us;}
static const MTK_CAPTURE_UPLINK_IO Io={&Ctx,AfeUpdate,PmicUpdate,PmicRead,Sleep};
/* Codec and AFE uplink fields as mt6358_codec_init_reg and the AFE reset
 * leave them: everything powered down, clocks gated, TX pad off. */
static void Reset(void){
  memset(Pmic,0,sizeof Pmic);memset(Afe,0,sizeof Afe);
  Pmic[0x2422]=0x0010;Pmic[0x220C]=0x0006;Pmic[0x2292]=0x00AD;Pmic[0x22CC]=0x3000;
  Pmic[0x1AC4]=0x0001;Pmic[0x0030]=0x0FF0;
  Afe[0]=1u<<24;
  Count=Calls=FailAt=ReadIndex=0;Slept=0;Reads[0]=Reads[1]=0x0A0A;
}
#define A(O,M,V) {'A',O,M,V,M}
#define AV(O,M,V,C) {'A',O,M,V,C}
#define P(Addr,M,V) {'P',Addr,M,V,0}
#define S(U) {'S',0,0,U,0}
#define R {'R',0x23A0,0,0,0}
/* Stock order, snd_soc_mt6789_afe mt6789-dai-adda.c mtk_dai_adda_hw_params
 * and DAPM power-up (supplies by subsequence, then widgets), snd_soc_mt6366
 * mt6358.c mt6358_amic_enable/mt_mic_type_event with AIN0 to both PGAs,
 * MICBIAS0 1.9 V, ACC mode and ul_gain 24 dB (PGA code 4). */
static const OP Up[]={
  A(0x290,0xFFFFFFFF,0),A(0x294,0xFFFFFFFF,0x3FB8),A(0x298,0xFFFFFFFF,0x3FB80000),
  A(0x29c,0xFFFFFFFF,0x3FB80000),A(0x2a0,0xFFFFFFFF,0xC048),
  AV(0x114,0xFFFEFFFE,0x00060400,0x000E0780),A(0x120,1,0),A(0xe20,1,0),
  P(0x0030,0x0FF0,0x0FF0),P(0x1AC4,1,1),A(0x000,1u<<24,0),
  A(0x124,1,1),P(0x07AC,0x2000,0x2000),
  P(0x2422,0x10,0),
  AV(0xe40,0xFFFFFFFF,0x30,0xFF),A(0xe40,1,1),P(0x2394,2,0),P(0x2394,1,1),
  A(0xe00,0xFFFFFFFF,0),P(0x2422,0x20,0x20),P(0x238E,0xFFFF,0),
  P(0x2424,0x2500,0x0100),P(0x2424,0x2500,0x2500),
  A(0x114,1,1),
  P(0x220C,4,0),P(0x220C,2,0),S(250),P(0x2292,0x2D,0),P(0x2292,0x80,0),S(250),
  P(0x2288,1,1),
  P(0x00DE,0xFFFF,0x0249),
  P(0x239A,0xFF00,0),P(0x239A,0x00FF,0x21),
  P(0x2388,0x0700,0x0400),P(0x238A,0x0700,0x0400),P(0x2388,0xF8FD,0),P(0x238A,0xF8FD,0),
  P(0x2388,0xC0,0x40),P(0x2388,1,1),P(0x2388,0x6000,0x4000),S(1000),P(0x2388,0x1000,0x1000),
  P(0x238A,0xC0,0x40),P(0x238A,1,1),P(0x238A,0x6000,0x4000),S(1000),P(0x238A,0x1000,0x1000),
  S(500),R,S(500),R,
  P(0x22B4,0xFFFF,0),P(0x22CC,0xFF00,0x3100),P(0x228C,0xFFFF,0),P(0x228E,0xFFFF,1),
  P(0x2388,0x0700,0x0400),P(0x238A,0x0700,0x0400),
  A(0x470,8,8),A(0x474,16,16),
};
static const OP Down[]={
  A(0x470,8,0),A(0x474,16,0),
  P(0x228E,1,0),P(0x22CC,0xFF00,0x3000),
  P(0x2388,0xF000,0),P(0x2388,0x0FF9,0),P(0x2388,4,0),
  P(0x238A,0xF000,0),P(0x238A,0x0FF9,0),P(0x238A,4,0),
  P(0x239A,0xFFFF,0),P(0x239C,1,0),
  P(0x00DE,0xFFFF,0),P(0x0088,0xF000,0),
  P(0x2288,1,0),S(250),P(0x2292,0x80,0x80),P(0x2292,0x2D,0x2D),S(250),P(0x220C,2,2),P(0x220C,4,4),
  A(0x114,1,0),S(125),
  P(0x2424,0x2500,0x0100),P(0x2424,0x2500,0),P(0x238E,0xFFFF,0),P(0x2422,0x20,0),
  A(0xe40,1,0),P(0x2394,1,0),P(0x2422,0x10,0x10),
  A(0x124,1,0),P(0x07AC,0x2000,0),A(0x000,1u<<24,1u<<24),
};
#define N(X) (sizeof(X)/sizeof((X)[0]))
static void Same(const OP *E,unsigned Expected){
  CHECK(Count==Expected);
  for(unsigned I=0;I<Expected;I++)
    CHECK(Trace[I].Kind==E[I].Kind&&Trace[I].Address==E[I].Address&&Trace[I].Mask==E[I].Mask&&
          Trace[I].Value==E[I].Value&&Trace[I].Verify==E[I].Verify);
}
static void SameAt(unsigned I,OP E){
  CHECK(Trace[I].Kind==E.Kind&&Trace[I].Address==E.Address&&Trace[I].Mask==E.Mask&&
        Trace[I].Value==E.Value&&Trace[I].Verify==E.Verify);
}
static void SameHeadsetUp(void){
  unsigned Out=0;int BiasInserted=0;
  for(unsigned I=0;I<N(Up);I++){
    OP E=Up[I];
    if(E.Kind=='P'&&E.Address==0x239A){
      if(!BiasInserted){SameAt(Out++,(OP)P(0x239C,1,1));BiasInserted=1;}
      continue;
    }
    if(E.Kind=='P'&&(E.Address==0x2388||E.Address==0x238A)&&E.Mask==0x00C0)
      E.Value=0x0080;
    SameAt(Out++,E);
  }
  CHECK(BiasInserted&&Count==Out);
}
static void SameHeadsetDown(void){
  unsigned Out=0;
  for(unsigned I=0;I<N(Down);I++){
    OP E=Down[I];
    if(E.Kind=='P'&&E.Address==0x239A)continue;
    SameAt(Out++,E);
  }
  CHECK(Count==Out);
}
static unsigned Fallibles(const OP *E,unsigned Total){
  unsigned F=0;for(unsigned I=0;I<Total;I++)F+=E[I].Kind!='S';return F;
}
int main(void){
  /* Stock sequences, values and final state. */
  Reset();
  MTK_CAPTURE_UPLINK_RESULT Result=MtkCaptureUplinkPowerUp(&Io);
  CHECK(Result.Code==MtkCaptureUplinkOk&&!Result.Status&&!Result.Retoggled&&Result.Rc==0x0A0A);
  Same(Up,N(Up));CHECK(Slept==3500);
  CHECK(Pmic[0x239A]==0x0021);                  /* MICBIAS0 on, 1.9 V */
  CHECK(Pmic[0x2388]==0x5441&&Pmic[0x238A]==0x5441); /* AIN0, PGA 24 dB, ADC on */
  CHECK(Pmic[0x22CC]==0x3100&&Pmic[0x228E]==1&&Pmic[0x2288]==1&&Pmic[0x00DE]==0x0249);
  CHECK(Pmic[0x2292]==0&&Pmic[0x220C]==0&&Pmic[0x2422]==0x20&&Pmic[0x2424]==0x2500&&Pmic[0x2394]==1);
  CHECK(Afe[0]==0&&Afe[0x124/4]==1&&Afe[0x114/4]==0x60401&&Afe[0xe40/4]==0x31);
  CHECK(Afe[0x470/4]==8&&Afe[0x474/4]==16&&Afe[0x294/4]==0x3FB8&&Afe[0x2a0/4]==0xC048);
  Count=Calls=0;Slept=0;
  Result=MtkCaptureUplinkPowerDown(&Io);
  CHECK(Result.Code==MtkCaptureUplinkOk&&Result.Step==N(Down));
  Same(Down,N(Down));CHECK(Slept==625);
  /* Back to the powered-down codec; VAUD28 and the pad schmitt stay on. */
  CHECK(Pmic[0x2422]==0x0010&&Pmic[0x220C]==0x0006&&Pmic[0x2292]==0x00AD&&Pmic[0x22CC]==0x3000);
  CHECK(Pmic[0x2388]==0&&Pmic[0x238A]==0&&Pmic[0x239A]==0&&Pmic[0x00DE]==0&&Pmic[0x2288]==0);
  CHECK(Pmic[0x228E]==0&&Pmic[0x2424]==0&&Pmic[0x2394]==0&&Pmic[0x07AC]==0&&Pmic[0x1AC4]==1);
  CHECK((Afe[0]&(1u<<24))&&!(Afe[0x124/4]&1)&&!(Afe[0x114/4]&1)&&!(Afe[0xe40/4]&1));
  CHECK(!Afe[0x470/4]&&!Afe[0x474/4]);

  /* The stock headset route uses both AIN1 PGAs and MICBIAS1. ACCDET's
   * VREF/low-power configuration on 0x239C survives the bit-0 lease. */
  Reset();
  const uint16_t AccdetBias1=0x0064u;
  Pmic[0x239C]=AccdetBias1;
  Result=MtkCaptureUplinkPowerUpForInput(&Io,MtkCaptureInputHeadset);
  CHECK(Result.Code==MtkCaptureUplinkOk&&!Result.Status&&!Result.Retoggled&&Result.Rc==0x0A0A);
  SameHeadsetUp();
  CHECK(Result.Step+3==Count&&Slept==3500); /* RC check logs four trace events for one step. */
  CHECK(Pmic[0x239C]==(uint16_t)(AccdetBias1|1u));
  CHECK(Pmic[0x239A]==0);
  CHECK(Pmic[0x2388]==0x5481&&Pmic[0x238A]==0x5481); /* AIN1, PGA 24 dB, ADC on */
  unsigned BiasCall=0,SeenCalls=0;
  for(unsigned I=0;I<Count;I++){
    if(Trace[I].Kind!='S')SeenCalls++;
    if(Trace[I].Kind=='P'&&Trace[I].Address==0x239C){BiasCall=SeenCalls;break;}
  }
  CHECK(BiasCall);
  Reset();Pmic[0x239C]=AccdetBias1;FailAt=BiasCall;
  Result=MtkCaptureUplinkPowerUpForInput(&Io,MtkCaptureInputHeadset);
  CHECK(Result.Code==MtkCaptureUplinkPmicFailed&&Result.Status==(int32_t)0xc0000185);
  CHECK(Calls==BiasCall&&Result.Location==(MTK_CAPTURE_UPLINK_PMIC|0x239Cu)&&Result.Value==1);
  CHECK(Pmic[0x239C]==AccdetBias1&&Pmic[0x2388]==0&&Pmic[0x238A]==0);

  Reset();Pmic[0x239C]=AccdetBias1;
  Result=MtkCaptureUplinkPowerUpForInput(&Io,MtkCaptureInputHeadset);
  CHECK(Result.Code==MtkCaptureUplinkOk);
  Count=Calls=0;Slept=0;
  Result=MtkCaptureUplinkPowerDownForInput(&Io,MtkCaptureInputHeadset);
  CHECK(Result.Code==MtkCaptureUplinkOk&&Result.Step==Count);
  SameHeadsetDown();CHECK(Slept==625);
  CHECK(Pmic[0x239C]==AccdetBias1&&Pmic[0x239A]==0);
  CHECK(Pmic[0x2388]==0&&Pmic[0x238A]==0);

  /* RC calibration: a code at 0 or 0x1f on either channel power-cycles both
   * ADCs once (L off, R off, L on, R on); the second read is reported. */
  static const uint32_t Codes[][2]={{0x0A0A,0},{0x001F,1},{0x0A00,1},{0x000A,1},{0x1F0A,1},{0x1E01,0}};
  for(unsigned C=0;C<N(Codes);C++){
    Reset();Reads[0]=Codes[C][0];Reads[1]=0x0B0B;
    Result=MtkCaptureUplinkPowerUp(&Io);
    CHECK(Result.Code==MtkCaptureUplinkOk&&Result.Retoggled==Codes[C][1]);
    CHECK(Result.Rc==0x0B0B);
    unsigned Read=0;while(Trace[Read].Kind!='R')Read++;
    CHECK(Trace[Read-1].Kind=='S'&&Trace[Read-1].Value==500);
    if(Codes[C][1]){
      static const OP Toggle[]={P(0x2388,0x1000,0),P(0x238A,0x1000,0),P(0x2388,0x1000,0x1000),P(0x238A,0x1000,0x1000)};
      for(unsigned I=0;I<4;I++)
        CHECK(Trace[Read+1+I].Kind=='P'&&Trace[Read+1+I].Address==Toggle[I].Address&&
              Trace[Read+1+I].Mask==Toggle[I].Mask&&Trace[Read+1+I].Value==Toggle[I].Value);
      CHECK(Trace[Read+5].Kind=='S'&&Trace[Read+5].Value==500&&Trace[Read+6].Kind=='R');
      CHECK(Count==N(Up)+4);
    }else CHECK(Count==N(Up));
    CHECK(Pmic[0x2388]==0x5441&&Pmic[0x238A]==0x5441);
  }

  /* Power-up stops at the first failure and names it. */
  unsigned UpCalls=Fallibles(Up,N(Up));
  for(unsigned F=1;F<=UpCalls;F++){
    Reset();FailAt=F;
    Result=MtkCaptureUplinkPowerUp(&Io);
    CHECK(Result.Code!=MtkCaptureUplinkOk&&Result.Status==(int32_t)0xc0000185&&Calls==F);
    const OP *Last=&Trace[Count-1];
    CHECK(Last->Kind!='S');
    CHECK(Result.Location==((Last->Kind=='A'?MTK_CAPTURE_UPLINK_AFE:MTK_CAPTURE_UPLINK_PMIC)|Last->Address));
    CHECK(Result.Code==(Last->Kind=='A'?MtkCaptureUplinkAfeFailed:MtkCaptureUplinkPmicFailed));
    CHECK(Result.Value==Last->Value);
  }
  /* Power-down keeps going after a failure and reports the first one. */
  unsigned DownCalls=Fallibles(Down,N(Down));
  for(unsigned F=1;F<=DownCalls;F++){
    Reset();FailAt=F;
    Result=MtkCaptureUplinkPowerDown(&Io);
    CHECK(Result.Code!=MtkCaptureUplinkOk&&Calls==DownCalls&&Count==N(Down));
    unsigned Seen=0,Step=0;
    for(;Step<N(Down);Step++)if(Down[Step].Kind!='S'&&++Seen==F)break;
    CHECK(Result.Step==Step&&Result.Location==((Down[Step].Kind=='A'?MTK_CAPTURE_UPLINK_AFE:MTK_CAPTURE_UPLINK_PMIC)|Down[Step].Address));
  }
  /* A failed RC read stops power-up after the ADCs are on. */
  Reset();FailAt=0;
  {
    unsigned Index=0,F=0;
    for(;Index<N(Up);Index++){if(Up[Index].Kind!='S')F++;if(Up[Index].Kind=='R')break;}
    FailAt=F;
    Result=MtkCaptureUplinkPowerUp(&Io);
    CHECK(Result.Code==MtkCaptureUplinkPmicFailed&&Result.Location==(MTK_CAPTURE_UPLINK_PMIC|0x23A0u));
    CHECK(Pmic[0x2388]&0x1000);
  }
  /* Invalid input values are rejected before any I/O. */
  Reset();
  CHECK(MtkCaptureUplinkPowerUpForInput(&Io,(MTK_CAPTURE_INPUT)99).Code==MtkCaptureUplinkInvalid&&!Count);
  CHECK(MtkCaptureUplinkPowerDownForInput(&Io,(MTK_CAPTURE_INPUT)99).Code==MtkCaptureUplinkInvalid&&!Count);
  /* Incomplete callbacks: no I/O at all. */
  MTK_CAPTURE_UPLINK_IO Bad=Io;Bad.Sleep=NULL;Reset();
  CHECK(MtkCaptureUplinkPowerUp(&Bad).Code==MtkCaptureUplinkInvalid&&!Count);
  CHECK(MtkCaptureUplinkPowerDown(NULL).Code==MtkCaptureUplinkInvalid&&!Count);
  Bad=Io;Bad.PmicRead=NULL;
  CHECK(MtkCaptureUplinkPowerDown(&Bad).Code==MtkCaptureUplinkInvalid&&!Count);
  puts("CaptureUplinkTest passed");
  return 0;
}
