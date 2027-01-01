/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "HeadphoneCodec.h"
#include "../MtkSpm/PmicLease.h"
#include "../Tools/T70Delay.h"

#define HP_POOL_TAG 0x70683754U
struct _MTK_HEADPHONE_CODEC {
  MTK_PMIC_LEASE Pmic;
  MTK_AUDIO_CODEC_POWER *Power;
  BOOLEAN Touched,Enabled,Shared;
};

typedef struct {
  USHORT Address,Mask,Value;
} MTK_HP_STEP;
#define HP_WAIT(Us) {0,0,Us}

#define HP_OUT         0x2408U /* AUDDEC_ANA_CON0 */
#define HP_STAGE       0x240AU /* AUDDEC_ANA_CON1 */
#define HP_PULL        0x2410U /* AUDDEC_ANA_CON4 */
#define HP_CMFB        0x241AU /* AUDDEC_ANA_CON9 */
#define HP_GAIN        0x248CU /* ZCD_CON2 */

static NTSTATUS Delay(USHORT Us)
{
  LARGE_INTEGER Interval;
  Interval.QuadPart=-((LONGLONG)Us*10);
  return T70DelayThread(KernelMode,FALSE,&Interval);
}
static NTSTATUS Set(MTK_HEADPHONE_CODEC *Codec,USHORT Address,USHORT Mask,USHORT Value)
{
  return Codec->Power?MtkAudioCodecUpdate(Codec->Power,MtkCodecHeadphone,Address,Mask,Value):
                      MtkPmicLeaseWrite(&Codec->Pmic,Address,Mask,Value);
}
static NTSTATUS Run(MTK_HEADPHONE_CODEC *Codec,const MTK_HP_STEP *Steps,
                    ULONG Count,BOOLEAN Continue)
{
  NTSTATUS First=STATUS_SUCCESS;
  for (ULONG Index=0;Index<Count;++Index) {
    const MTK_HP_STEP *S=&Steps[Index];
    NTSTATUS R=S->Address?Set(Codec,S->Address,S->Mask,S->Value):Delay(S->Value);
    if (First==STATUS_SUCCESS && R!=STATUS_SUCCESS) First=R;
    /* A write whose reply was lost is settled by the next lease call, so a
     * hard disable goes on through every later step. */
    if (R!=STATUS_SUCCESS && !Continue) break;
  }
  return First;
}
static NTSTATUS Ramp(MTK_HEADPHONE_CODEC *Codec,USHORT Address,USHORT Mask,
                     USHORT DelayUs,USHORT First,USHORT Last,BOOLEAN Up)
{
  for (USHORT Index=0;Index<=Last-First;++Index) {
    USHORT Level=Up?First+Index:Last-Index;
    USHORT Value=Address==HP_STAGE?(USHORT)((Level<<8)|(Level<<11)):
                 Address==HP_CMFB?(USHORT)(Level<<12):Level;
    NTSTATUS S=Set(Codec,Address,Mask,Value);
    if (S!=STATUS_SUCCESS) return S;
    S=Delay(DelayUs);
    if (S!=STATUS_SUCCESS) return S;
  }
  return STATUS_SUCCESS;
}

/* mt6358.c DL supplies, AIF_RX PRE_PMU and mtk_hp_enable. Keep the
 * inherited DAC trim, reserve bits and the short-circuit protection.
 * Start at the vendor's low analog gain (-10 dB). */
static const MTK_HP_STEP Supply[]={
  {0x0030,0x0FF0,0x0FF0},
  {0x1AC4,0x0001,0x0001},
  {0x07AC,0x2000,0x2000},
  {0x2422,0x0010,0x0000},
  {0x2394,0x0003,0x0001},
  {0x220C,0x0064,0x0000},
  {0x220C,0x0002,0x0000}, HP_WAIT(250),
  {0x2292,0x0044,0x0000},
  {0x2292,0x0080,0x0000}, HP_WAIT(250),
  {0x2288,0x0001,0x0001},
  {0x00D8,0x0FFF,0x0249},
  {0x2290,0x0001,0x0000},
  {0x22B4,0x81E3,0x0000},
  {0x229A,0x000F,0x0006},
  {0x2296,0xFFFF,0xCBA1},
  {0x229A,0x000F,0x0003},
  {0x229A,0x000F,0x000B},
  {0x228A,0x0001,0x0001}
};
static const MTK_HP_STEP Power[]={
  {HP_PULL,0x0040,0x0040},
  {HP_OUT,0x0FFF,0x0000},
  {0x240C,0xC033,0xC000},
  {HP_GAIN,0x0F9F,0x0912},
  {0x223C,0x0001,0x0001},
  {0x223E,0x01FF,0x002C},
  {0x223A,0x0001,0x0001},
  {0x2242,0x0003,0x0002},
  {0x2240,0x0001,0x0000}, HP_WAIT(250),
  {0x2424,0x1055,0x1055},
  {0x2426,0x0001,0x0001}, HP_WAIT(100),
  {0x241E,0x0007,0x0001},
  {0x2488,0x07FF,0x010B},
  {0x2420,0x01FF,0x0055},
  {0x241E,0xFF80,0x4900},
  {0x240C,0x0033,0x0033},
  {HP_STAGE,0x3FFF,0x000C},
  {HP_STAGE,0x3FFF,0x003C},
  {HP_CMFB,0xFE01,0x0C00},
  {HP_OUT,0x00C0,0x00C0},
  {HP_OUT,0x0030,0x0030},
  {HP_STAGE,0x00FF,0x00FC},
  {HP_CMFB,0xFE01,0x0E00},
  {HP_CMFB,0xFE01,0x0200},
  {HP_STAGE,0x3FFF,0x00FF}
};
static const MTK_HP_STEP Connect[]={
  {HP_STAGE,0x3FFF,0x3FCF},
  {HP_STAGE,0x3FFF,0x3FC3},
  {HP_STAGE,0x3FFF,0x3F03}, HP_WAIT(100),
  {0x2422,0x0001,0x0001},
  {HP_OUT,0x000F,0x000F},
  {HP_CMFB,0x0001,0x0001}, HP_WAIT(100),
  {HP_OUT,0x0F00,0x0200},
  {HP_OUT,0x0F00,0x0A00},
  {0x2296,0x0400,0x0000}
};
static const MTK_HP_STEP Disconnect[]={
  {HP_OUT,0x0F00,0x0000},
  {HP_CMFB,0x0001,0x0000},
  {HP_OUT,0x000F,0x0000},
  {0x2422,0x0001,0x0000},
  {HP_STAGE,0x3FFF,0x3FC3},
  {HP_STAGE,0x3FFF,0x3FCF},
  {HP_STAGE,0x3FFF,0x3FFF}
};
static const MTK_HP_STEP FinishRamp[]={
  {HP_STAGE,0x0003,0x0000},
  {HP_CMFB,0xFE01,0x0E00},
  {HP_CMFB,0xFE01,0x0C00},
  {HP_STAGE,0x00C0,0x0000},
  {HP_OUT,0x0030,0x0000},
  {HP_OUT,0x00C0,0x0000},
  {HP_CMFB,0xFE01,0x0000},
  {HP_STAGE,0x0030,0x0000},
  {HP_STAGE,0x000C,0x0000}
};
/* After a partial power-up, use only these disabling operations. The
 * reverse analog ramp would switch auxiliary output stages back on. */
static const MTK_HP_STEP Disable[]={
  {HP_OUT,0x0F0F,0x0000},
  {HP_STAGE,0x0003,0x0000},
  {HP_CMFB,0x0E01,0x0000},
  {HP_OUT,0x00F0,0x0000},
  {HP_STAGE,0x3FFC,0x0000},
  {0x2420,0x0100,0x0100},
  {0x241E,0x0007,0x0004},
  {0x2488,0x07FF,0x0000},
  {0x2426,0x0001,0x0000},
  {0x2424,0x1055,0x0000},
  {0x2240,0x0001,0x0001},
  {0x223C,0x0001,0x0000},
  {HP_GAIN,0x0F9F,0x0F9F},
  {0x240C,0x4033,0x0000},
  {HP_PULL,0x0040,0x0000},
  {0x2422,0x0001,0x0000},
  {0x228A,0x0001,0x0000},
  {0x229A,0x000F,0x0000},
  {0x2296,0xFFFF,0xCBA0},
  {0x00D8,0x01F8,0x0000},
  {0x0088,0x0F00,0x0000},
  {0x2288,0x0001,0x0000},
  HP_WAIT(250), {0x2292,0x00C4,0x00C4},
  HP_WAIT(250), {0x220C,0x0066,0x0066},
  {0x2394,0x0001,0x0000},
  {0x2422,0x0010,0x0010},
  {0x07AC,0x2000,0x0000}
};
#define RUN(Table,Continue) Run(Codec,Table,RTL_NUMBER_OF(Table),Continue)

NTSTATUS MtkHeadphoneCodecOpen(MTK_AUDIO_CODEC_POWER *Power,MTK_HEADPHONE_CODEC **Out)
{
  if (!Out || KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  *Out=NULL;
  MTK_HEADPHONE_CODEC *Codec=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*Codec),HP_POOL_TAG);
  if (!Codec) return STATUS_INSUFFICIENT_RESOURCES;
  Codec->Power=Power;
  BOOLEAN Retained=FALSE;
  NTSTATUS S=Power?MtkAudioCodecAcquire(Power,MtkCodecHeadphone,&Retained,&Codec->Shared):
                   MtkPmicLeaseAcquire(&Codec->Pmic,MtkPmicLeaseAudioHeadphone,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK);
  if (S==STATUS_SUCCESS || Retained || Codec->Pmic.ModuleLocked || Codec->Pmic.Lease || Codec->Pmic.Uncertain)
    *Out=Codec;
  else ExFreePoolWithTag(Codec,HP_POOL_TAG);
  return S;
}
BOOLEAN MtkHeadphoneCodecShared(const MTK_HEADPHONE_CODEC *Codec)
{
  return Codec && Codec->Shared;
}

NTSTATUS MtkHeadphoneCodecStart(MTK_HEADPHONE_CODEC *Codec)
{
  ULONG Original;
  if (!Codec || Codec->Touched || Codec->Enabled) return STATUS_INVALID_DEVICE_STATE;
  NTSTATUS S=Codec->Power?MtkAudioCodecRead(Codec->Power,MtkCodecHeadphone,HP_OUT,&Original):
                          MtkPmicLeaseRead(&Codec->Pmic,HP_OUT,&Original);
  if (S!=STATUS_SUCCESS) return S;
  if (Original&0x0FFFU) return STATUS_DEVICE_BUSY;
  Codec->Touched=TRUE;
  S=RUN(Supply,FALSE);
  if (S==STATUS_SUCCESS) S=Ramp(Codec,HP_PULL,7,600,0,6,TRUE);
  if (S==STATUS_SUCCESS) S=RUN(Power,FALSE);
  if (S==STATUS_SUCCESS) S=Ramp(Codec,HP_STAGE,0x3F00,100,0,7,TRUE);
  if (S==STATUS_SUCCESS) S=Ramp(Codec,HP_CMFB,0xF000,100,0,15,TRUE);
  if (S==STATUS_SUCCESS) S=RUN(Connect,FALSE);
  if (S==STATUS_SUCCESS) S=Ramp(Codec,HP_PULL,7,600,1,6,FALSE);
  if (S==STATUS_SUCCESS) Codec->Enabled=TRUE;
  return S;
}

NTSTATUS MtkHeadphoneCodecStop(MTK_HEADPHONE_CODEC *Codec)
{
  if (!Codec || !Codec->Touched) return STATUS_SUCCESS;
  NTSTATUS First=STATUS_SUCCESS;
  if (Codec->Enabled) {
    Codec->Enabled=FALSE;
    /* Keep the failure for diagnostics, then attempt hard disable. */
    First=Ramp(Codec,HP_PULL,7,600,0,6,TRUE);
    if (First==STATUS_SUCCESS) First=RUN(Disconnect,FALSE);
    if (First==STATUS_SUCCESS) First=Ramp(Codec,HP_CMFB,0xF000,100,0,15,FALSE);
    if (First==STATUS_SUCCESS) First=Ramp(Codec,HP_STAGE,0x3F00,100,0,7,FALSE);
    if (First==STATUS_SUCCESS) First=RUN(FinishRamp,FALSE);
  }
  NTSTATUS S=RUN(Disable,TRUE);
  if (S==STATUS_SUCCESS) S=Ramp(Codec,HP_PULL,7,600,1,6,FALSE);
  if (S==STATUS_SUCCESS) Codec->Touched=FALSE;
  return First==STATUS_SUCCESS?S:First;
}
BOOLEAN MtkHeadphoneCodecEnabled(const MTK_HEADPHONE_CODEC *Codec)
{
  return Codec && Codec->Enabled;
}
BOOLEAN MtkHeadphoneCodecQuiet(const MTK_HEADPHONE_CODEC *Codec)
{
  return !Codec || !Codec->Touched;
}
NTSTATUS MtkHeadphoneCodecClose(MTK_HEADPHONE_CODEC *Codec)
{
  if (!Codec) return STATUS_SUCCESS;
  if (!MtkHeadphoneCodecQuiet(Codec)) return STATUS_INVALID_DEVICE_STATE;
  NTSTATUS S=Codec->Power?MtkAudioCodecRelease(Codec->Power,MtkCodecHeadphone):
                          MtkPmicLeaseRelease(&Codec->Pmic);
  if (S==STATUS_SUCCESS) ExFreePoolWithTag(Codec,HP_POOL_TAG);
  return S;
}
