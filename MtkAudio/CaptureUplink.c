// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CaptureUplink.h"
/* Register names from snd_soc_mt6789_afe/mt6789-reg.h and
 * snd_soc_mt6366/mt6358.h; ordering rules in CaptureUplink.h. */
enum {OpAfe,OpPmic,OpSleep,OpRc,OpBuiltInPmic,OpHeadsetPmic,OpPgaMux,OpVul12};
typedef struct {uint8_t Kind;uint32_t Address,Mask,Value,Verify,Alternate;} MTK_CAPTURE_OP;
#define AFE(O,M,V) {OpAfe,O,M,V,M,0}
#define VUL12(O,M,V) {OpVul12,O,M,V,M,0}
#define AFE_CHECK(O,M,V,C) {OpAfe,O,M,V,C,0}
#define PMIC(A,M,V) {OpPmic,A,M,V,0,0}
#define BUILTIN_PMIC(A,M,V) {OpBuiltInPmic,A,M,V,0,0}
#define HEADSET_PMIC(A,M,V) {OpHeadsetPmic,A,M,V,0,0}
#define PGA_MUX(A,B,H) {OpPgaMux,A,0x00C0u,B,0,H}
#define SLEEP(U) {OpSleep,0,0,U,0,0}
#define GAIN (MTK_CAPTURE_UPLINK_PGA_GAIN<<8)
static const MTK_CAPTURE_OP Up[]={
  /* mtk_dai_adda_hw_params, capture: AFE_ADDA_IIR_COEF_02_01..10_09 */
  AFE(0x290,0xFFFFFFFFu,0x00000000u),AFE(0x294,0xFFFFFFFFu,0x00003FB8u),
  AFE(0x298,0xFFFFFFFFu,0x3FB80000u),AFE(0x29c,0xFFFFFFFFu,0x3FB80000u),
  AFE(0x2a0,0xFFFFFFFFu,0x0000C048u),
  /* AFE_ADDA_UL_SRC_CON0 except UL_SRC_ON/UL_AP_DMIC_ON: voice mode 3 at
   * [19:17], UL_IIR_ON_TMP at 10, UL_IIRMODE 0. Verify the set fields. */
  AFE_CHECK(0x114,0xFFFEFFFEu,0x00060400u,0x000E0780u),
  AFE(0x120,1u,0),                  /* AFE_ADDA_TOP_CON0: internal ADC */
  AFE(0xe20,1u,0),                  /* AFE_ADDA_MTKAIF_RX_CFG0: not DMIC */
  /* mt6358_codec_init_reg: audio pad schmitt (mt6358_set_gpio_smt) */
  PMIC(0x0030,0x0FF0u,0x0FF0u),
  /* regulator and clock supplies: vaud28, aud_adc_clk (AUDIO_TOP_CON0) */
  PMIC(0x1AC4,0x0001u,0x0001u),AFE(0x000,1u<<24,0),
  /* subsequence 0: ADDA Enable (AFE_ADDA_UL_DL_CON0), CLK_BUF (DCXO_CW14) */
  AFE(0x124,1u,1u),PMIC(0x07AC,0x2000u,0x2000u),
  /* 1: AUDGLB (AUDDEC_ANA_CON13 bit 4 is a power-down bit) */
  PMIC(0x2422,0x0010u,0),
  /* 2: AUD_PAD_TOP PRE for MTKAIF protocol 1, then RG_RX_FIFO_ON; CLKSQ PRE
   * (RG_CLKSQ_IN_SEL_TEST: internal DCXO), then RG_CLKSQ_EN */
  AFE_CHECK(0xe40,0xFFFFFFFFu,0x30u,0xFFu),AFE(0xe40,1u,1u),
  PMIC(0x2394,0x0002u,0),PMIC(0x2394,0x0001u,0x0001u),
  /* 3: ADDA_MTKAIF_CFG PRE (protocol 1); ADC supply PRE: ADC CLKGEN,
   * 13 MHz ADC clock, LCLDO_ENC 1P8V, then remote sense and reference */
  AFE(0xe00,0xFFFFFFFFu,0),
  PMIC(0x2422,0x0020u,0x0020u),PMIC(0x238E,0xFFFFu,0),
  PMIC(0x2424,0x2500u,0x0100u),PMIC(0x2424,0x2500u,0x2500u),
  /* 6: ADDA Capture Enable (UL_SRC_ON_TMP_CTL) */
  AFE(0x114,1u,1u),
  /* 7..11: AUDIF_CK, AUD_CK + 250 us, AUDIO_TOP (ADC_CTL, I2S_DL, PWR_CLK,
   * reserved), AUDIO_TOP_AFE_CTL + 250 us, AFE_UL_DL_CON0 AFE_ON */
  PMIC(0x220C,0x0004u,0),PMIC(0x220C,0x0002u,0),SLEEP(250),
  PMIC(0x2292,0x002Du,0),PMIC(0x2292,0x0080u,0),SLEEP(250),
  PMIC(0x2288,0x0001u,0x0001u),
  /* AIF1TX PRE: capture_gpio_set, MISO pads in function 1 (GPIO_MODE3) */
  PMIC(0x00DE,0xFFFFu,0x0249u),
  /* Mic Type Mux PRE, mt6358_amic_enable: route-specific bias, PGA gain,
   * reset, L then R: AIN0 for built-in or AIN1 for headset, preamp on,
   * ADC input preamp, 1 ms, ADC power up; RC check; MTKAIF TX; UL on. */
  /* Built-in AIN0 retains its exact two MICBIAS0 operations. Stock
   * headset_mic_input selects AIN1 and enables MICBIAS1. ACCDET owns the
   * VREF/low-power fields in CON10 (0x239C), so only bit 0 is changed here. */
  BUILTIN_PMIC(0x239A,0xFF00u,0),BUILTIN_PMIC(0x239A,0x00FFu,0x0021u),
  HEADSET_PMIC(0x239C,0x0001u,0x0001u),
  PMIC(0x2388,0x0700u,GAIN),PMIC(0x238A,0x0700u,GAIN),
  PMIC(0x2388,0xF8FDu,0),PMIC(0x238A,0xF8FDu,0),
  PGA_MUX(0x2388,0x0040u,0x0080u),PMIC(0x2388,0x0001u,0x0001u),PMIC(0x2388,0x6000u,0x4000u),
  SLEEP(1000),PMIC(0x2388,0x1000u,0x1000u),
  PGA_MUX(0x238A,0x0040u,0x0080u),PMIC(0x238A,0x0001u,0x0001u),PMIC(0x238A,0x6000u,0x4000u),
  SLEEP(1000),PMIC(0x238A,0x1000u,0x1000u),
  {OpRc,0x23A0,0,0,0,0},
  PMIC(0x22B4,0xFFFFu,0),PMIC(0x22CC,0xFF00u,0x3100u),  /* mt6358_mtkaif_tx_enable */
  PMIC(0x228C,0xFFFFu,0),PMIC(0x228E,0xFFFFu,0x0001u),  /* UL dmic off, UL on */
  /* Mic Type Mux POST_PMU (mt_mic_type_event): restore the PGA gain */
  PMIC(0x2388,0x0700u,GAIN),PMIC(0x238A,0x0700u,GAIN),
  /* UL1 (VUL12) mixer: AFE_CONN21 I_ADDA_UL_CH1, AFE_CONN22 I_ADDA_UL_CH2 */
  VUL12(0x470,1u<<3,1u<<3),VUL12(0x474,1u<<4,1u<<4),
};
static const MTK_CAPTURE_OP Down[]={
  VUL12(0x470,1u<<3,0),VUL12(0x474,1u<<4,0),
  /* Mic Type Mux POST_PMD: mt6358_amic_disable */
  PMIC(0x228E,0x0001u,0),PMIC(0x22CC,0xFF00u,0x3000u),
  PMIC(0x2388,0xF000u,0),PMIC(0x2388,0x0FF9u,0),PMIC(0x2388,0x0004u,0),
  PMIC(0x238A,0xF000u,0),PMIC(0x238A,0x0FF9u,0),PMIC(0x238A,0x0004u,0),
  BUILTIN_PMIC(0x239A,0xFFFFu,0),PMIC(0x239C,0x0001u,0),
  /* AIF1TX POST_PMD: capture_gpio_reset (GPIO_MODE3, GPIO_DIR0 [15:12]) */
  PMIC(0x00DE,0xFFFFu,0),PMIC(0x0088,0xF000u,0),
  /* supplies in descending subsequence, PRE_PMD delays before the clear */
  PMIC(0x2288,0x0001u,0),
  SLEEP(250),PMIC(0x2292,0x0080u,0x0080u),PMIC(0x2292,0x002Du,0x002Du),
  SLEEP(250),PMIC(0x220C,0x0002u,0x0002u),PMIC(0x220C,0x0004u,0x0004u),
  AFE(0x114,1u,0),SLEEP(125),       /* ADDA Capture Enable POST_PMD */
  /* ADC supply POST_PMD */
  PMIC(0x2424,0x2500u,0x0100u),PMIC(0x2424,0x2500u,0),
  PMIC(0x238E,0xFFFFu,0),PMIC(0x2422,0x0020u,0),
  AFE(0xe40,1u,0),PMIC(0x2394,0x0001u,0),
  PMIC(0x2422,0x0010u,0x0010u),
  AFE(0x124,1u,0),PMIC(0x07AC,0x2000u,0),
  AFE(0x000,1u<<24,1u<<24),         /* aud_adc_clk gate; vaud28 stays on */
};
static int Valid(const MTK_CAPTURE_UPLINK_IO *Io){
  return Io&&Io->AfeUpdate&&Io->PmicUpdate&&Io->PmicRead&&Io->Sleep;
}
static int ValidInput(MTK_CAPTURE_INPUT Input){
  return Input==MtkCaptureInputBuiltIn||Input==MtkCaptureInputHeadset;
}
static int32_t Pmic(const MTK_CAPTURE_UPLINK_IO *Io,uint32_t Address,uint32_t Mask,uint32_t Value,
                    uint32_t *Location,uint32_t *Requested){
  *Location=MTK_CAPTURE_UPLINK_PMIC|Address;*Requested=Value;
  return Io->PmicUpdate(Io->Context,Address,Mask,Value);
}
/* AUDENC_ANA_CON12 RC calibration of mt6358_amic_enable: a code at either
 * end of the range power-cycles both ADCs once. */
static int32_t Rc(const MTK_CAPTURE_UPLINK_IO *Io,MTK_CAPTURE_UPLINK_RESULT *R,
                  uint32_t *Location,uint32_t *Requested){
  uint32_t V=0;int32_t S;
  Io->Sleep(Io->Context,500);
  *Location=MTK_CAPTURE_UPLINK_PMIC|0x23A0u;*Requested=0;
  if((S=Io->PmicRead(Io->Context,0x23A0u,&V))!=0)return S;
  uint32_t Rc1=V&0x1fu,Rc2=(V>>8)&0x1fu;
  if(!Rc1||!Rc2||Rc1==0x1fu||Rc2==0x1fu){
    static const uint32_t Toggle[][2]={{0x2388u,0},{0x238Au,0},{0x2388u,0x1000u},{0x238Au,0x1000u}};
    R->Retoggled=1;
    for(unsigned I=0;I<4;I++)
      if((S=Pmic(Io,Toggle[I][0],0x1000u,Toggle[I][1],Location,Requested))!=0)return S;
  }
  Io->Sleep(Io->Context,500);
  *Location=MTK_CAPTURE_UPLINK_PMIC|0x23A0u;*Requested=0;
  if((S=Io->PmicRead(Io->Context,0x23A0u,&V))!=0)return S;
  R->Rc=V;return 0;
}
static MTK_CAPTURE_UPLINK_RESULT Run(const MTK_CAPTURE_UPLINK_IO *Io,MTK_CAPTURE_INPUT Input,
                                     const MTK_CAPTURE_OP *Ops,unsigned Count,int Continue,int Hostless){
  MTK_CAPTURE_UPLINK_RESULT R={0};
  if(!Valid(Io)||!ValidInput(Input)){R.Code=MtkCaptureUplinkInvalid;return R;}
  uint32_t Step=0;
  for(unsigned I=0;I<Count;I++){
    const MTK_CAPTURE_OP *Op=&Ops[I];int32_t S=0;uint32_t Location=0,Requested=Op->Value;
    if(Hostless&&Op->Kind==OpVul12)continue;
    if((Op->Kind==OpBuiltInPmic&&Input!=MtkCaptureInputBuiltIn)||
       (Op->Kind==OpHeadsetPmic&&Input!=MtkCaptureInputHeadset))continue;
    uint32_t CurrentStep=Step++;
    switch(Op->Kind){
    case OpVul12:case OpAfe:
      Location=MTK_CAPTURE_UPLINK_AFE|Op->Address;
      S=Io->AfeUpdate(Io->Context,Op->Address,Op->Mask,Op->Value,Op->Verify);break;
    case OpPmic:case OpBuiltInPmic:case OpHeadsetPmic:
      S=Pmic(Io,Op->Address,Op->Mask,Op->Value,&Location,&Requested);break;
    case OpPgaMux:
      Requested=Input==MtkCaptureInputBuiltIn?Op->Value:Op->Alternate;
      S=Pmic(Io,Op->Address,Op->Mask,Requested,&Location,&Requested);break;
    case OpSleep:Io->Sleep(Io->Context,Op->Value);break;
    default:S=Rc(Io,&R,&Location,&Requested);break;
    }
    if(S&&R.Code==MtkCaptureUplinkOk){
      R.Code=(Location&MTK_CAPTURE_UPLINK_AFE)?MtkCaptureUplinkAfeFailed:MtkCaptureUplinkPmicFailed;
      R.Status=S;R.Step=CurrentStep;R.Location=Location;R.Value=Requested;
      if(!Continue)return R;
    }
  }
  if(R.Code==MtkCaptureUplinkOk)R.Step=Step;
  return R;
}
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerUpForInput(const MTK_CAPTURE_UPLINK_IO *Io,
                                                           MTK_CAPTURE_INPUT Input){
  return Run(Io,Input,Up,sizeof Up/sizeof Up[0],0,0);
}
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerDownForInput(const MTK_CAPTURE_UPLINK_IO *Io,
                                                             MTK_CAPTURE_INPUT Input){
  return Run(Io,Input,Down,sizeof Down/sizeof Down[0],1,0);
}
MTK_CAPTURE_UPLINK_RESULT MtkSpeechUplinkPower(const MTK_CAPTURE_UPLINK_IO *Io,
                                                  MTK_CAPTURE_INPUT Input,int Enable){
  return Enable?Run(Io,Input,Up,sizeof Up/sizeof Up[0],0,1):
                Run(Io,Input,Down,sizeof Down/sizeof Down[0],1,1);
}
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerUp(const MTK_CAPTURE_UPLINK_IO *Io){
  return MtkCaptureUplinkPowerUpForInput(Io,MtkCaptureInputBuiltIn);
}
MTK_CAPTURE_UPLINK_RESULT MtkCaptureUplinkPowerDown(const MTK_CAPTURE_UPLINK_IO *Io){
  return MtkCaptureUplinkPowerDownForInput(Io,MtkCaptureInputBuiltIn);
}
