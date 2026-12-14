// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioRenderDiag.h"
/* AUDIO_TOP_CON0-3, AFE_DAC_CON0, AFE_CONN0/1, AFE_I2S_CON3, AFE_CONN_24BIT,
 * AFE_DL1_CON0, DL1 BASE_MSB/BASE/CUR_MSB/CUR/END_MSB/END, AFE_I2S_MON,
 * AFE_IRQ_MCU_CON1, AFE_DAC_MON, AFE_IRQ_MCU_CNT0, AFE_IRQ0_MCU_CNT_MON,
 * AFE_IRQ_MCU_CON0/STATUS/EN/DSP_EN/SCP_EN, AFE_APLL2_TUNER_CFG,
 * AFE_MEMIF_CON0, AFE_CONN0_1/CONN1_1, AFE_HD_ENGEN_ENABLE, AFE_AGENT_ON
 * (kernel-reference mt6789-reg.h). */
const uint16_t MtkRenderDiagAfeOffsets[MTK_RENDER_DIAG_AFE_REGISTERS]={
  0x000,0x004,0x008,0x00c,0x010,0x020,0x024,0x040,0x048,0x04c,0x050,0x054,0x058,0x05c,0x060,0x064,
  0x27c,0x2e4,0x2ec,0x300,0x310,0x3a0,0x3a4,0x3b4,0x3d0,0x3d4,0x3f4,0x8cc,0x900,0x904,0xdd0,0x1b00};
/* FM receive path: AUDIO_TOP_CON0/1 (ASRC clock gate bit 12), AFE_DAC_CON0,
 * AFE_VUL2_CON0, VUL2 BASE_MSB/BASE/CUR_MSB/CUR/END_MSB/END,
 * AFE_IRQ_MCU_CON2 (IRQ14 mode), AFE_IRQ_MCU_CON0/STATUS/EN/SCP_EN,
 * AFE_IRQ_MCU_CNT14, AFE_CONN32_1/CONN33_1 (CONNSYS I2S -> UL3),
 * AFE_CONNSYS_I2S_CON/MON, AFE_ASRC_2CH_CON0-10, AFE_AGENT_ON. */
const uint16_t MtkRenderDiagFmOffsets[MTK_RENDER_DIAG_AFE_REGISTERS]={
  0x000,0x004,0x010,0x20c,0x210,0x214,0x218,0x21c,0x220,0x224,0x2e8,0x3a0,0x3a4,0x3b4,0x3d4,0x60c,
  0x980,0x984,0xc78,0xc7c,0xc80,0xc84,0xc88,0xc8c,0xc90,0xc94,0xc98,0xc9c,0xca0,0xca4,0xca8,0x1b00};
/* ID, SYSST, SYSINT (read clears), SYSINTM, SYSCTRL, SYSCTRL2 (volume),
 * I2SCTRL1-3, I2SCFG1, DBGCTRL, DACST, VBAT, TEMP, I2SINT, ANASTA1
 * (mainline aw88261.h). */
const uint16_t MtkRenderDiagAmpRegisters[MTK_RENDER_DIAG_AMP_REGISTERS]={
  0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x13,0x14,0x20,0x21,0x22,0x26,0x28};
static void ReadList(const uint16_t *Offsets,void *Context,int32_t (*Read)(void *,uint32_t,uint32_t *),
                     MTK_RENDER_DIAG_AFE *Out){
  if(!Out)return;
  Out->Status=0xc000000du;Out->Valid=0;Out->LaterCur=0;Out->LaterUs=0;Out->Reserved=0;
  for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++)Out->Value[I]=0;
  if(!Read)return;
  Out->Status=0;
  for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++){
    uint32_t V=0;int32_t S=Read(Context,Offsets[I],&V);
    if(S){Out->Status=(uint32_t)S;return;}
    Out->Value[I]=V;Out->Valid|=1u<<I;
  }
}
void MtkRenderDiagReadAfe(void *Context,int32_t (*Read)(void *,uint32_t,uint32_t *),MTK_RENDER_DIAG_AFE *Out){
  ReadList(MtkRenderDiagAfeOffsets,Context,Read,Out);
}
void MtkRenderDiagReadFm(void *Context,int32_t (*Read)(void *,uint32_t,uint32_t *),MTK_RENDER_DIAG_AFE *Out){
  ReadList(MtkRenderDiagFmOffsets,Context,Read,Out);
}
void MtkRenderDiagReadAmp(void *Context,int32_t (*Read)(void *,uint16_t,uint16_t *),MTK_RENDER_DIAG_AMP *Out){
  if(!Out)return;
  Out->Status=0xc000000du;Out->Valid=0;Out->Reset=0;
  for(unsigned I=0;I<MTK_RENDER_DIAG_AMP_REGISTERS;I++)Out->Value[I]=0;
  if(!Read)return;
  Out->Status=0;
  for(unsigned I=0;I<MTK_RENDER_DIAG_AMP_REGISTERS;I++){
    uint16_t V=0;int32_t S=Read(Context,MtkRenderDiagAmpRegisters[I],&V);
    if(S){Out->Status=(uint32_t)S;return;}
    Out->Value[I]=V;Out->Valid|=1u<<I;
  }
}
uint32_t MtkRenderDiagNextDue(uint32_t Ms){
  if(Ms<20000u)return (Ms/2000u+1u)*2000u;
  uint32_t K=(Ms-20000u)/30000u+1u;
  if(K>(0xfffffffeu-20000u)/30000u)return 0xfffffffeu;
  return 20000u+K*30000u;
}
void MtkRenderDiagScan(void (*Copy)(void *,const volatile void *,uint32_t),const volatile void *Ring,
                       uint32_t Bytes,MTK_RENDER_DIAG_BUFFER *Out){
  if(!Out)return;
  Out->Peak=Out->NonZero=Out->Bytes=0;
  if(!Copy||!Ring)return;
  Bytes&=~1u;
  for(uint32_t At=0;At<Bytes;){
    unsigned char Piece[64];uint32_t N=Bytes-At>sizeof Piece?(uint32_t)sizeof Piece:Bytes-At;
    Copy(Piece,(const volatile unsigned char *)Ring+At,N);
    for(uint32_t I=0;I+1<N;I+=2){
      int32_t S=(int16_t)(uint16_t)(Piece[I]|(Piece[I+1]<<8));uint32_t A=(uint32_t)(S<0?-S:S);
      if(A>Out->Peak){Out->Peak=A;}
      if(S){Out->NonZero++;}
    }
    At+=N;
  }
  Out->Bytes=Bytes;
}
