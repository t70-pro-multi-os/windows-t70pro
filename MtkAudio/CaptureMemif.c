// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CaptureMemif.h"
#define CHECK_FAILED ((int32_t)0xc00000a3) /* STATUS_DEVICE_NOT_READY */
enum {Update,Write,Expect};
typedef struct {uint8_t Kind;uint16_t Offset;uint32_t Mask,Value;} MTK_MEMIF_OP;
static int Valid(const MTK_AFE_FORMAT_IO *Io){return Io&&Io->Read32&&Io->Write32;}
static MTK_CAPTURE_MEMIF_RESULT Run(const MTK_AFE_FORMAT_IO *Io,const MTK_MEMIF_OP *Ops,unsigned Count){
  MTK_CAPTURE_MEMIF_RESULT R={0,0,0,CHECK_FAILED};
  if(!Valid(Io))return R;
  for(unsigned I=0;I<Count;I++){
    const MTK_MEMIF_OP *Op=&Ops[I];uint32_t V=0;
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
  R.Offset=0;R.Value=0;R.Completed=1;return R;
}
MTK_CAPTURE_MEMIF_RESULT MtkCaptureMemifEnable(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_MEMIF_OP Ops[]={
    {Update,0x3d4,MTK_CAPTURE_IRQ13,0},                  /* AFE_IRQ_MCU_SCP_EN */
    {Update,0x3b4,MTK_CAPTURE_IRQ13,MTK_CAPTURE_IRQ13},  /* AFE_IRQ_MCU_EN */
    {Expect,0x3b4,MTK_CAPTURE_IRQ13,MTK_CAPTURE_IRQ13},
    {Write,0x1b04,0,MTK_CAPTURE_VUL12_ON},               /* VUL12_ON via SET alias */
    {Expect,0x1b00,MTK_CAPTURE_VUL12_ON,MTK_CAPTURE_VUL12_ON},
  };
  return Run(Io,Ops,sizeof Ops/sizeof Ops[0]);
}
MTK_CAPTURE_MEMIF_RESULT MtkCaptureMemifStartIrq(const MTK_AFE_FORMAT_IO *Io,uint32_t PeriodFrames){
  MTK_MEMIF_OP Ops[]={
    {Update,0x608,0x3ffffu,PeriodFrames},                /* AFE_IRQ_MCU_CNT13 */
    {Update,0x2e8,UINT32_C(0xf)<<20,UINT32_C(10)<<20},   /* IRQ13_MCU_MODE 48 kHz */
    {Update,0x3a0,MTK_CAPTURE_IRQ13,MTK_CAPTURE_IRQ13},  /* IRQ13_MCU_ON */
  };
  if(!PeriodFrames||PeriodFrames>0x3ffffu){MTK_CAPTURE_MEMIF_RESULT R={0,0,PeriodFrames,CHECK_FAILED};return R;}
  return Run(Io,Ops,sizeof Ops/sizeof Ops[0]);
}
MTK_CAPTURE_MEMIF_RESULT MtkCaptureMemifStop(const MTK_AFE_FORMAT_IO *Io){
  static const MTK_MEMIF_OP Ops[]={
    {Write,0x1b08,0,MTK_CAPTURE_VUL12_ON},               /* VUL12_ON via CLR alias */
    {Update,0x3a0,MTK_CAPTURE_IRQ13,0},
    {Write,0x3a8,0,MTK_CAPTURE_IRQ13},                   /* AFE_IRQ_MCU_CLR */
    {Expect,0x1b00,MTK_CAPTURE_VUL12_ON,0},
  };
  return Run(Io,Ops,sizeof Ops/sizeof Ops[0]);
}
