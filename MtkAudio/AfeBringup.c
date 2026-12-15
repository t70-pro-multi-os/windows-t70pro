// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeBringup.h"
#define MTK_NOT_READY ((int32_t)0xc00000a3)
#define MTK_BAD_PARAMETER ((int32_t)0xc000000d)
enum {Rmw,Set,Check};
typedef struct {uint8_t Kind;uint16_t Offset;uint32_t Mask,Value;} MTK_AFE_OP;
static int Valid(const MTK_AFE_FORMAT_IO *Io){return Io&&Io->Read32&&Io->Write32;}
static int Run(const MTK_AFE_FORMAT_IO *Io,const MTK_AFE_OP *Ops,unsigned Count,MTK_AFE_BRINGUP_RESULT *R){
  for(unsigned I=0;I<Count;I++){
    const MTK_AFE_OP *Op=&Ops[I];uint32_t Old=0,New;
    R->Step=I;R->Offset=Op->Offset;
    if(Op->Kind!=Set){
      R->Reads++;R->Status=Io->Read32(Io->Context,Op->Offset,&Old);if(R->Status)return 0;
      R->Value=Old;
      if(Op->Kind==Check){if((Old&Op->Mask)!=Op->Value){R->Status=MTK_NOT_READY;return 0;}continue;}
      New=(Old&~Op->Mask)|(Op->Value&Op->Mask);if(New==Old)continue;
    }else New=Op->Value;
    R->Writes++;R->Value=New;R->Status=Io->Write32(Io->Context,Op->Offset,New);if(R->Status)return 0;
  }
  R->Step=Count;R->Completed=1;return 1;
}
MTK_AFE_BRINGUP_RESULT MtkAfePowerOn(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_AFE_OP Ops[]={
    {Rmw,0x000,1u<<2,0},              /* CLK_AFE (afe_afe) ungate */
    {Rmw,0x000,1u<<29,1u<<29},        /* AUDIO_TOP_CON0 bit 29 */
    {Rmw,0x8cc,1u<<1,0},              /* AFE_MEMIF_CON0 CPU_HD_ALIGN = 0 */
    {Set,0x048,0,0xffffffffu},        /* AFE_CONN_24BIT */
    {Set,0x994,0,0xffffffffu},        /* AFE_CONN_24BIT_1 */
    {Rmw,0x010,1u,1u},                /* AFE_DAC_CON0 AFE_ON */
    {Check,0x010,1u,1u},
    {Rmw,0x3d4,1u,0},                 /* AFE_IRQ_MCU_SCP_EN IRQ0 off */
    {Rmw,0x3b4,1u,1u},                /* AFE_IRQ_MCU_EN IRQ0 to AP */
    {Check,0x3b4,1u,1u},
  };
  MTK_AFE_BRINGUP_RESULT R={0};R.Status=MTK_BAD_PARAMETER;
  if(!Valid(Io))return R;R.Status=0;
  (void)Run(Io,Ops,sizeof Ops/sizeof Ops[0],&R);return R;
}
MTK_AFE_BRINGUP_RESULT MtkAfePowerOff(const MTK_AFE_FORMAT_IO *Io,void (*Stall)(void *,uint32_t),void *Context){
  static const MTK_AFE_OP Stop[]={{Rmw,0x010,1u,0}};
  static const MTK_AFE_OP Rest[]={
    {Set,0x3a8,0,0xffffffffu},{Set,0x3a8,0,0xffffffffu}, /* AFE_IRQ_MCU_CLR twice */
    {Set,0x1f0,0,0},                                      /* AFE_SINEGEN_CON0 */
    {Rmw,0x1dc,0x3fu,0x3fu},                              /* INNER_LOOP_BACK_MODE */
    {Rmw,0x000,1u<<2,1u<<2},                              /* CLK_AFE gate */
  };
  MTK_AFE_BRINGUP_RESULT R={0};R.Status=MTK_BAD_PARAMETER;
  if(!Valid(Io)||!Stall)return R;R.Status=0;
  if(!Run(Io,Stop,1,&R))return R;R.Completed=0;
  unsigned Poll=0;
  for(;;){
    uint32_t Mon=0;R.Reads++;R.Offset=0x2ec;
    R.Status=Io->Read32(Io->Context,0x2ec,&Mon);if(R.Status)return R;  /* AFE_DAC_MON */
    R.Value=Mon;if(!(Mon&1u))break;
    if(++Poll>=1000){R.TimedOut=1;break;}
    Stall(Context,20);
  }
  MTK_AFE_BRINGUP_RESULT Tail=R;Tail.Completed=0;
  (void)Run(Io,Rest,sizeof Rest/sizeof Rest[0],&Tail);
  Tail.Step+=1;return Tail;
}
MTK_AFE_BRINGUP_RESULT MtkAfeHeadphoneEnable(const MTK_AFE_FORMAT_IO *Io,uint32_t Rate){
  static const MTK_AFE_OP Ops[]={
    {Check,0x010,1u,1u},                         /* AFE_ON from the shared owner */
    {Check,0x124,1u,1u},                         /* shared ADDA_AFE_ON prerequisite */
    {Rmw,0x000,(1u<<25)|(1u<<26),0},             /* ungate DAC and pre-dist clocks */
    {Check,0x000,(1u<<25)|(1u<<26),0},
    {Rmw,0x108,(1u<<12)|(1u<<11),0},             /* mute before disturbing a live path */
    {Check,0x108,(1u<<12)|(1u<<11),0},
    {Rmw,0x108,1u,0},                            /* stop an earlier SRC2 session */
    {Check,0x108,1u,0},
    {Rmw,0x02c,1u<<5,0},                         /* disconnect stale DL1 left */
    {Rmw,0x030,1u<<6,0},                         /* disconnect stale DL1 right */
    {Rmw,0x108,~1u,0x83000002u},                 /* 48K, x8 output, gain on; remain muted */
    {Set,0x10c,0,0xf74f0000u},                   /* stock normal gain = -0.3 dB */
    {Set,0x260,0,0},                             /* clear downlink predistortion */
    {Set,0x264,0,0},
    {Rmw,0xc50,(1u<<28)|0x3fu,0x1du},            /* 2nd SDM, stock attenuation 0x1d */
    {Rmw,0xc70,1u<<20,1u<<20},                   /* stock 64-tap SDM dither */
    {Set,0xc74,0,0x00190000u},                   /* stock SDM auto-reset threshold */
    {Rmw,0xc74,1u<<31,1u<<31},                   /* SDM auto-reset enable */
    {Rmw,0xe00,(1u<<5)|(1u<<4)|(1u<<2),0},       /* MTKAIF TX protocol 1, SRC, 8to5 */
    {Check,0xe00,(1u<<5)|(1u<<4)|(1u<<2),0},
    {Rmw,0x02c,1u<<5,1u<<5},                     /* ADDA_DL_CH1 <- DL1_CH1 */
    {Rmw,0x030,1u<<6,1u<<6},                     /* ADDA_DL_CH2 <- DL1_CH2 */
    {Check,0x02c,1u<<5,1u<<5},
    {Check,0x030,1u<<6,1u<<6},
    {Rmw,0x108,1u,1u},                           /* start SRC2; leave both channels muted */
    {Check,0x108,1u,1u},
  };
  MTK_AFE_BRINGUP_RESULT R={0};R.Status=MTK_BAD_PARAMETER;
  if(!Valid(Io)||Rate!=48000)return R;R.Status=0;
  (void)Run(Io,Ops,sizeof Ops/sizeof Ops[0],&R);return R;
}
MTK_AFE_BRINGUP_RESULT MtkAfeHeadphoneSetMute(const MTK_AFE_FORMAT_IO *Io,int Muted){
  uint32_t MuteOff=(1u<<12)|(1u<<11);
  uint32_t DacClockMask=(1u<<25)|(1u<<26);
  uint32_t TxProtocolMask=(1u<<5)|(1u<<4)|(1u<<2);
  MTK_AFE_OP Ops[]={
    {Check,0x010,1u,1u},                         /* AFE_ON */
    {Check,0x124,1u,1u},                         /* shared ADDA_AFE_ON */
    {Check,0x000,DacClockMask,0},                /* DAC and pre-dist clocks ungated */
    {Check,0xe00,TxProtocolMask,0},             /* MTKAIF TX protocol 1 */
    {Check,0x108,1u,1u},                         /* ADDA Playback Enable */
    {Check,0x02c,1u<<5,1u<<5},                   /* DL1 left route */
    {Check,0x030,1u<<6,1u<<6},                   /* DL1 right route */
    {Rmw,0x108,MuteOff,0},
    {Check,0x108,MuteOff,0},
  };
  MTK_AFE_BRINGUP_RESULT R={0};R.Status=MTK_BAD_PARAMETER;
  if(!Valid(Io)||(Muted!=0&&Muted!=1))return R;
  if(!Muted){Ops[7].Value=MuteOff;Ops[8].Value=MuteOff;}
  R.Status=0;(void)Run(Io,Ops,sizeof Ops/sizeof Ops[0],&R);return R;
}
MTK_AFE_BRINGUP_RESULT MtkAfeHeadphoneDisable(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_AFE_OP Ops[]={
    {Rmw,0x000,(1u<<25)|(1u<<26),0},             /* open only DAC/pre-dist clocks to stop */
    {Check,0x000,(1u<<25)|(1u<<26),0},
    {Rmw,0x108,(1u<<12)|(1u<<11),0},             /* mute before SRC stop */
    {Check,0x108,(1u<<12)|(1u<<11),0},
    {Rmw,0x108,1u,0},                            /* ADDA Playback Enable off */
    {Check,0x108,1u,0},
    {Rmw,0x02c,1u<<5,0},                         /* DL1 to ADDA left off */
    {Rmw,0x030,1u<<6,0},                         /* DL1 to ADDA right off */
    {Rmw,0x000,(1u<<25)|(1u<<26),(1u<<25)|(1u<<26)}, /* gate only DAC/pre-dist clocks */
    {Check,0x000,(1u<<25)|(1u<<26),(1u<<25)|(1u<<26)},
  };
  MTK_AFE_BRINGUP_RESULT R={0};uint32_t Shared=0,Clocks=0,Afe=0;
  R.Status=MTK_BAD_PARAMETER;if(!Valid(Io))return R;
  R.Status=0;R.Reads++;R.Offset=0x124;
  R.Status=Io->Read32(Io->Context,0x124,&Shared);if(R.Status)return R;
  R.Value=Shared;
  if(!(Shared&1u)){R.Completed=1;return R;} /* shared ADDA was not acquired */
  R.Reads++;R.Offset=0x000;
  R.Status=Io->Read32(Io->Context,0x000,&Clocks);if(R.Status)return R;
  R.Value=Clocks;
  if((Clocks&((1u<<25)|(1u<<26)))==((1u<<25)|(1u<<26))){
    R.Completed=1;return R;                    /* both downlink clocks are already gated */
  }
  R.Reads++;R.Offset=0x010;
  R.Status=Io->Read32(Io->Context,0x010,&Afe);if(R.Status)return R;
  R.Value=Afe;
  if(!(Afe&1u)){R.Completed=1;return R;}
  R.Status=0;(void)Run(Io,Ops,sizeof Ops/sizeof Ops[0],&R);return R;
}
MTK_AFE_BRINGUP_RESULT MtkAfeSpeakerEnable(const MTK_AFE_FORMAT_IO *Io,uint32_t Rate){
  static const MTK_AFE_OP Ops[]={
    {Rmw,0x020,1u<<5,1u<<5},                     /* I2S3_CH1 <- DL1_CH1 */
    {Rmw,0x024,1u<<6,1u<<6},                     /* I2S3_CH2 <- DL1_CH2 */
    {Rmw,0x040,0xffffeffeu,(10u<<8)|(1u<<3)|(1u<<1)}, /* 48K, I2S fmt, 32-bit */
    {Rmw,0x000,1u<<9,0},                         /* CLK_APLL24M (afe_24m) */
    {Rmw,0x000,1u<<18,0},                        /* CLK_APLL2_TUNER */
    {Rmw,0x3f4,0x0000fff7u,0x00000434u},         /* AFE_APLL2_TUNER_CFG */
    {Rmw,0x3f4,1u,1u},
    {Rmw,0xdd0,1u<<1,1u<<1},                     /* AFE_HD_ENGEN_ENABLE 24M_ON */
    {Rmw,0x040,1u<<12,1u<<12},                   /* I2S3_HD_EN */
    {Rmw,0x040,1u,1u},                           /* I2S3_EN */
  };
  MTK_AFE_BRINGUP_RESULT R={0};R.Status=MTK_BAD_PARAMETER;
  if(!Valid(Io)||Rate!=48000)return R;R.Status=0;
  (void)Run(Io,Ops,sizeof Ops/sizeof Ops[0],&R);return R;
}
MTK_AFE_BRINGUP_RESULT MtkAfeSpeakerDisable(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_AFE_OP Ops[]={
    {Rmw,0x040,1u,0},                            /* I2S3_EN */
    {Rmw,0x040,1u<<12,0},                        /* I2S3_HD_EN */
    {Rmw,0xdd0,1u<<1,0},                         /* mt6789_apll2_disable */
    {Rmw,0x3f4,1u,0},
    {Rmw,0x000,1u<<18,1u<<18},
    {Rmw,0x000,1u<<9,1u<<9},
    {Rmw,0x020,1u<<5,0},                         /* PLAYBACK1_TO_I2S3 turnoff */
    {Rmw,0x024,1u<<6,0},
  };
  MTK_AFE_BRINGUP_RESULT R={0};R.Status=MTK_BAD_PARAMETER;
  if(!Valid(Io))return R;R.Status=0;
  (void)Run(Io,Ops,sizeof Ops/sizeof Ops[0],&R);return R;
}
MTK_AFE_BRINGUP_RESULT MtkAfeSpeakerReset(const MTK_AFE_FORMAT_IO *Io){
  static const uint16_t Offsets[3]={0x040,0x020,0x024};
  static const uint32_t Bits[3]={(1u<<12)|1u,1u<<5,1u<<6};
  MTK_AFE_BRINGUP_RESULT R={0};R.Status=MTK_BAD_PARAMETER;
  if(!Valid(Io))return R;R.Status=0;
  uint32_t Found=0,Con3=0;
  for(unsigned I=0;I<3;I++){
    uint32_t V=0;R.Step=I;R.Offset=Offsets[I];R.Reads++;
    R.Status=Io->Read32(Io->Context,Offsets[I],&V);if(R.Status)return R;
    R.Value=V;if(!I)Con3=V;Found|=V&Bits[I];
  }
  if(!Found){R.Step=3;R.Value=Con3;R.Completed=1;return R;}
  MTK_AFE_BRINGUP_RESULT D=MtkAfeSpeakerDisable(Io);
  D.Reads+=R.Reads;if(D.Completed)D.Value=Con3;return D;
}
