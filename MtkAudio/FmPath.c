// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FmPath.h"
#include "AfeGeometry.h"
#define CHECK_FAILED ((int32_t)0xc00000a3) /* STATUS_DEVICE_NOT_READY */
/* Register offsets from the AFE base (mt6789-reg.h). */
#define AUDIO_TOP_CON1 0x004u
#define VUL2_CON0 0x20cu
#define VUL2_BASE_MSB 0x210u
#define VUL2_BASE 0x214u
#define VUL2_CUR_MSB 0x218u
#define VUL2_CUR 0x21cu
#define VUL2_END_MSB 0x220u
#define VUL2_END 0x224u
#define IRQ_MCU_CON2 0x2e8u
#define IRQ_MCU_CON0 0x3a0u
#define IRQ_MCU_CLR 0x3a8u
#define IRQ_MCU_EN 0x3b4u
#define IRQ_MCU_SCP_EN 0x3d4u
#define IRQ_MCU_CNT14 0x60cu
#define CONN32_1 0x980u
#define CONN33_1 0x984u
#define CONNSYS_I2S_CON 0xc78u
#define ASRC_2CH_CON0 0xc80u
#define ASRC_2CH_CON2 0xc88u
#define ASRC_2CH_CON3 0xc8cu
#define ASRC_2CH_CON4 0xc90u
#define ASRC_2CH_CON5 0xc94u
#define ASRC_2CH_CON6 0xc98u
#define ASRC_2CH_CON9 0xca4u
#define ASRC_2CH_CON10 0xca8u
#define AGENT_ON 0x1b00u
#define AGENT_ON_SET 0x1b04u
#define AGENT_ON_CLR 0x1b08u
/* AFE_VUL2_CON0 fields */
#define VUL2_MODE (UINT32_C(0xf) << 24)
#define VUL2_CLEAR_FULL (UINT32_C(1) << 15)
#define VUL2_MONO (UINT32_C(1) << 8)
#define VUL2_HALIGN (UINT32_C(1) << 4)
#define VUL2_HD UINT32_C(3)
#define VUL2_FORMAT (VUL2_MODE | VUL2_MONO | VUL2_HALIGN | VUL2_HD)
#define RATE_48K UINT32_C(10)
/* AFE_CONNSYS_I2S_CON fields */
#define I2S_EN UINT32_C(1)
#define I2S_BYPSRC (UINT32_C(1) << 6)
#define I2S_MODE (UINT32_C(0xf) << 8)
#define I2S_PAD_SEL (UINT32_C(1) << 28)
#define I2S_SLAVE_FMT UINT32_C(0x0000000C) /* I2S_FMT 1 (bit 3), I2S_SRC 1 = slave (bit 2), 16-bit */
/* AFE_ASRC_2CH fields */
#define ASM_ON UINT32_C(1)
#define CHSET_STR_CLR (UINT32_C(1) << 4)
#define CHSET_IS_MONO (UINT32_C(1) << 16)
#define CALI_EN UINT32_C(1)
#define FRAME_BYTES 4u

enum {Update,Write,Expect};
typedef struct {uint8_t Kind;uint16_t Offset;uint32_t Mask,Value;} MTK_FM_OP;
static int Valid(const MTK_AFE_FORMAT_IO *Io){return Io&&Io->Read32&&Io->Write32;}
static MTK_FM_PATH_RESULT Fail(uint32_t Offset,uint32_t Value,int32_t Status){
  MTK_FM_PATH_RESULT R={0,Offset,Value,Status};return R;
}
static MTK_FM_PATH_RESULT Run(const MTK_AFE_FORMAT_IO *Io,const MTK_FM_OP *Ops,unsigned Count){
  MTK_FM_PATH_RESULT R={0,0,0,CHECK_FAILED};
  if(!Valid(Io))return R;
  for(unsigned I=0;I<Count;I++){
    const MTK_FM_OP *Op=&Ops[I];uint32_t V=0;
    R.Offset=Op->Offset;
    if(Op->Kind!=Write){
      R.Value=0;R.Status=Io->Read32(Io->Context,Op->Offset,&V);if(R.Status)return R;
      R.Value=V;
      if(Op->Kind==Expect){if((V&Op->Mask)!=Op->Value){R.Status=CHECK_FAILED;return R;}continue;}
      uint32_t Next=(V&~Op->Mask)|(Op->Value&Op->Mask);
      if(Next==V)continue;
      V=Next;
    }else V=Op->Value;
    R.Value=V;R.Status=Io->Write32(Io->Context,Op->Offset,V);if(R.Status)return R;
  }
  R.Offset=0;R.Value=0;R.Status=0;R.Completed=1;return R;
}
#define RUN(Io,Ops) Run(Io,Ops,sizeof Ops/sizeof Ops[0])

MTK_FM_PATH_RESULT MtkFmPathClockOn(const MTK_AFE_FORMAT_IO *Io,uint32_t *Cleared){
  if(!Valid(Io)||!Cleared)return Fail(0,0,CHECK_FAILED);
  *Cleared=0;uint32_t V=0;
  int32_t S=Io->Read32(Io->Context,AUDIO_TOP_CON1,&V);if(S)return Fail(AUDIO_TOP_CON1,0,S);
  if(V&MTK_FM_ASRC_GATE){
    *Cleared=1;V&=~MTK_FM_ASRC_GATE;
    S=Io->Write32(Io->Context,AUDIO_TOP_CON1,V);if(S)return Fail(AUDIO_TOP_CON1,V,S);
  }
  static const MTK_FM_OP Check[]={{Expect,AUDIO_TOP_CON1,MTK_FM_ASRC_GATE,0}};
  return RUN(Io,Check);
}
MTK_FM_PATH_RESULT MtkFmPathClockOff(const MTK_AFE_FORMAT_IO *Io,uint32_t Cleared){
  static const MTK_FM_OP Ops[]={
    {Update,AUDIO_TOP_CON1,MTK_FM_ASRC_GATE,MTK_FM_ASRC_GATE},
    {Expect,AUDIO_TOP_CON1,MTK_FM_ASRC_GATE,MTK_FM_ASRC_GATE},
  };
  if(!Valid(Io))return Fail(0,0,CHECK_FAILED);
  if(!Cleared){MTK_FM_PATH_RESULT R={1,0,0,0};return R;}
  return RUN(Io,Ops);
}

static int Geometry(const MTK_AFE_CAPTURE_BUFFER *Buffer,MTK_AFE_GEOMETRY *G){
  return Buffer&&Buffer->DmaBase&&!(Buffer->DmaBase&15u)&&!(Buffer->PeriodBytes&15u)&&
    MtkAfeBufferGeometry(Buffer->DmaBase,Buffer->BufferBytes,Buffer->PeriodBytes,FRAME_BYTES,G);
}
MTK_FM_PATH_RESULT MtkFmPathConfigure(const MTK_AFE_CAPTURE_BUFFER *Buffer,const MTK_AFE_FORMAT_IO *Io){
  MTK_AFE_GEOMETRY G;
  if(!Valid(Io)||!Geometry(Buffer,&G))return Fail(0,0,CHECK_FAILED);
  static const MTK_FM_OP Stopped[]={{Expect,AGENT_ON,MTK_FM_VUL2_ON,0}};
  MTK_FM_PATH_RESULT R=RUN(Io,Stopped);if(!R.Completed)return R;
  uint32_t Control=0;
  int32_t S=Io->Read32(Io->Context,VUL2_CON0,&Control);if(S)return Fail(VUL2_CON0,0,S);
  /* The full-buffer clear bit is a command: never echoed in a format write. */
  Control=(Control&~(VUL2_FORMAT|VUL2_CLEAR_FULL))|(RATE_48K<<24);
  const MTK_FM_OP Ops[]={
    {Write,VUL2_BASE,0,G.BaseLow},{Write,VUL2_END,0,G.EndLow},
    {Write,VUL2_BASE_MSB,0,G.BaseHigh},{Write,VUL2_END_MSB,0,G.EndHigh},
    {Write,VUL2_CON0,0,Control},
    {Expect,VUL2_BASE,UINT32_MAX,G.BaseLow},{Expect,VUL2_END,UINT32_MAX,G.EndLow},
    {Expect,VUL2_BASE_MSB,UINT32_MAX,G.BaseHigh},{Expect,VUL2_END_MSB,UINT32_MAX,G.EndHigh},
    {Expect,VUL2_CON0,VUL2_FORMAT,RATE_48K<<24},
    {Expect,AGENT_ON,MTK_FM_VUL2_ON,0},
  };
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathConnsys(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_FM_OP Ops[]={
    {Write,CONNSYS_I2S_CON,0,I2S_SLAVE_FMT},                 /* I2S_EN 0, pad connsys */
    {Update,CONNSYS_I2S_CON,I2S_BYPSRC|I2S_MODE,RATE_48K<<8}, /* ASRC used, 48 kHz */
    {Expect,CONNSYS_I2S_CON,I2S_PAD_SEL|0xfffu,I2S_SLAVE_FMT|(RATE_48K<<8)},
    {Write,ASRC_2CH_CON3,0,0x001E0000u},                     /* output 48 kHz */
    {Write,ASRC_2CH_CON4,0,0x00140000u},                     /* input 32 kHz */
    {Write,ASRC_2CH_CON9,0,0x00036000u},
    {Write,ASRC_2CH_CON10,0,0x0002FC00u},
    {Write,ASRC_2CH_CON6,0,0x00007EF4u},
    {Write,ASRC_2CH_CON5,0,0x00FF5986u},                     /* CALI_EN still 0 */
    {Update,ASRC_2CH_CON2,CHSET_IS_MONO,0},                  /* stereo */
  };
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathRoute(const MTK_AFE_FORMAT_IO *Io,uint32_t On){
  const uint32_t A=UINT32_C(1)<<2,B=UINT32_C(1)<<3;
  const MTK_FM_OP Ops[]={
    {Update,CONN32_1,A,On?A:0},{Update,CONN33_1,B,On?B:0},
    {Expect,CONN32_1,A,On?A:0},{Expect,CONN33_1,B,On?B:0},
  };
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathMemifEnable(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_FM_OP Ops[]={
    {Update,IRQ_MCU_SCP_EN,MTK_FM_IRQ14,0},
    {Update,IRQ_MCU_EN,MTK_FM_IRQ14,MTK_FM_IRQ14},
    {Expect,IRQ_MCU_EN,MTK_FM_IRQ14,MTK_FM_IRQ14},
    {Write,AGENT_ON_SET,0,MTK_FM_VUL2_ON},
    {Expect,AGENT_ON,MTK_FM_VUL2_ON,MTK_FM_VUL2_ON},
  };
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathStartIrq(const MTK_AFE_FORMAT_IO *Io,uint32_t PeriodFrames){
  const MTK_FM_OP Ops[]={
    {Update,IRQ_MCU_CNT14,0x3ffffu,PeriodFrames},
    {Update,IRQ_MCU_CON2,UINT32_C(0xf)<<24,RATE_48K<<24},  /* IRQ14_MCU_MODE */
    {Update,IRQ_MCU_CON0,MTK_FM_IRQ14,MTK_FM_IRQ14},       /* IRQ14_MCU_ON */
  };
  if(!PeriodFrames||PeriodFrames>0x3ffffu)return Fail(0,PeriodFrames,CHECK_FAILED);
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathTrigger(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_FM_OP Ops[]={
    {Update,CONNSYS_I2S_CON,I2S_EN,I2S_EN},
    {Update,ASRC_2CH_CON5,CALI_EN,CALI_EN},
    {Update,ASRC_2CH_CON0,CHSET_STR_CLR,CHSET_STR_CLR},
    {Update,ASRC_2CH_CON0,ASM_ON,ASM_ON},
  };
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathMemifStop(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_FM_OP Ops[]={
    {Write,AGENT_ON_CLR,0,MTK_FM_VUL2_ON},
    {Update,IRQ_MCU_CON0,MTK_FM_IRQ14,0},
    {Update,IRQ_MCU_EN,MTK_FM_IRQ14,0},
    {Write,IRQ_MCU_CLR,0,MTK_FM_IRQ14},
    {Expect,AGENT_ON,MTK_FM_VUL2_ON,0},
  };
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathConnsysStop(const MTK_AFE_FORMAT_IO *Io){
  /* CHSET_STR_CLR stays set, as stock leaves it. */
  static const MTK_FM_OP Ops[]={
    {Update,ASRC_2CH_CON0,ASM_ON,0},
    {Update,ASRC_2CH_CON5,CALI_EN,0},
    {Update,CONNSYS_I2S_CON,I2S_EN,0},
    {Update,CONNSYS_I2S_CON,I2S_BYPSRC,I2S_BYPSRC},
  };
  return RUN(Io,Ops);
}
MTK_FM_PATH_RESULT MtkFmPathPosition(const MTK_AFE_CAPTURE_BUFFER *Buffer,const MTK_AFE_FORMAT_IO *Io,
  uint32_t *ByteOffset){
  MTK_AFE_GEOMETRY G;
  if(!ByteOffset||!Io||!Io->Read32||!Geometry(Buffer,&G))return Fail(0,0,CHECK_FAILED);
  uint32_t Agent=0;
  int32_t S=Io->Read32(Io->Context,AGENT_ON,&Agent);if(S)return Fail(AGENT_ON,0,S);
  if(Agent==UINT32_MAX||!(Agent&MTK_FM_VUL2_ON))return Fail(AGENT_ON,Agent,CHECK_FAILED);
  for(unsigned Attempt=0;Attempt<3;Attempt++){
    uint32_t Upper=0,Lower=0,Check=0;
    S=Io->Read32(Io->Context,VUL2_CUR_MSB,&Upper);if(S)return Fail(VUL2_CUR_MSB,0,S);
    S=Io->Read32(Io->Context,VUL2_CUR,&Lower);if(S)return Fail(VUL2_CUR,0,S);
    S=Io->Read32(Io->Context,VUL2_CUR_MSB,&Check);if(S)return Fail(VUL2_CUR_MSB,0,S);
    if(Upper!=Check)continue;
    const uint64_t Address=((uint64_t)Upper<<32)|Lower;
    if(Address<Buffer->DmaBase||Address>G.EndInclusive)return Fail(VUL2_CUR,Lower,CHECK_FAILED);
    *ByteOffset=(uint32_t)(Address-Buffer->DmaBase)&~15u;
    MTK_FM_PATH_RESULT R={1,0,0,0};return R;
  }
  return Fail(VUL2_CUR_MSB,0,CHECK_FAILED);
}
