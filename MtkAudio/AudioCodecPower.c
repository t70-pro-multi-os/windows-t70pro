/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "AudioCodecPower.h"
#include "../MtkSpm/PmicLease.h"
#include "../Tools/T70Delay.h"

#define MTK_CODEC_POOL_TAG 0x77633754U

/* Only bits used by both paths are managed here. DAC/NCP/ZCD and ADC
 * supplies, pin muxes, bias selectors and the ACCDET clock are per path.
 * VAUD28 is always on. Save the inherited values of all other shared bits. */
typedef struct {
  USHORT Address,Mask,On,SettleUs;
} MTK_CODEC_FIELD;
static const MTK_CODEC_FIELD SharedFields[]={
  {0x07AC,0x2000,0x2000,0},    /* DCXO_CW14, audio clock buffer */
  {0x2422,0x0010,0,0},         /* AUDDEC_ANA_CON13, active-low AUDGLB */
  {0x2394,0x0003,0x0001,0},    /* AUDENC_ANA_CON6, internal DCXO and CLKSQ */
  {0x220C,0x0004,0,0},         /* AUD_TOP_CKPDN_CON0, AUDIF_CK */
  {0x220C,0x0002,0,250},       /* AUD_CK and DAPM settle time */
  {0x2292,0x0004,0,0},         /* AUDIO_TOP_CON0, PWR_CLK_DIS */
  {0x2292,0x0080,0,250},       /* AFE_CTL and DAPM settle time */
  {0x2288,0x0001,0x0001,0}     /* AFE_UL_DL_CON0, codec AFE_ON */
};

struct _MTK_AUDIO_CODEC_POWER {
  KMUTEX Lock;
  MTK_PMIC_LEASE Pmic;
  MTK_CODEC_ADDA_IO Adda;
  void *AddaContext;
  ULONG Roles,Restore;
  USHORT Baseline[RTL_NUMBER_OF(SharedFields)];
  BOOLEAN Shared,Ready,AfeChanged,AfeBaseline,AfeSealed;
};
C_ASSERT(RTL_NUMBER_OF(SharedFields) < 32);

static void Lock(MTK_AUDIO_CODEC_POWER *Owner)
{
  (void)KeWaitForSingleObject(&Owner->Lock,Executive,KernelMode,FALSE,NULL);
}
static void Unlock(MTK_AUDIO_CODEC_POWER *Owner)
{
  (void)KeReleaseMutex(&Owner->Lock,FALSE);
}
static NTSTATUS CodecSettle(USHORT Us)
{
  if (!Us) return STATUS_SUCCESS;
  LARGE_INTEGER Interval;
  Interval.QuadPart=-((LONGLONG)Us*10);
  return T70DelayThread(KernelMode,FALSE,&Interval);
}

static NTSTATUS PowerShared(MTK_AUDIO_CODEC_POWER *Owner)
{
  NTSTATUS S=Owner->Adda(Owner->AddaContext,MtkCodecAddaRead,&Owner->AfeBaseline);
  if (S!=STATUS_SUCCESS) return S;
  if (!Owner->AfeBaseline) {
    Owner->AfeChanged=TRUE;
    S=Owner->Adda(Owner->AddaContext,MtkCodecAddaOn,NULL);
    if (S!=STATUS_SUCCESS) return S;
  }
  S=MtkPmicLeaseWrite(&Owner->Pmic,0x1AC4,1,1);
  for (ULONG I=0;S==STATUS_SUCCESS && I<RTL_NUMBER_OF(SharedFields);++I) {
    const MTK_CODEC_FIELD *F=&SharedFields[I];
    ULONG Before=0;
    S=MtkPmicLeaseRead(&Owner->Pmic,F->Address,&Before);
    if (S!=STATUS_SUCCESS) break;
    Owner->Baseline[I]=(USHORT)(Before&F->Mask);
    if (Owner->Baseline[I]!=F->On) {
      /* A failed write or readback can still have changed the register. */
      Owner->Restore|=1UL<<I;
      S=MtkPmicLeaseWrite(&Owner->Pmic,F->Address,F->Mask,F->On);
    }
    if (S==STATUS_SUCCESS) S=CodecSettle(F->SettleUs);
  }
  return S;
}

static NTSTATUS RestoreShared(MTK_AUDIO_CODEC_POWER *Owner)
{
  for (ULONG I=RTL_NUMBER_OF(SharedFields);I!=0;) {
    --I;
    if (!(Owner->Restore&(1UL<<I))) continue;
    const MTK_CODEC_FIELD *F=&SharedFields[I];
    NTSTATUS S=CodecSettle(F->SettleUs);
    if (S!=STATUS_SUCCESS) return S;
    S=MtkPmicLeaseWrite(&Owner->Pmic,F->Address,F->Mask,Owner->Baseline[I]);
    if (S!=STATUS_SUCCESS) return S;
    Owner->Restore&=~(1UL<<I);
  }
  if (Owner->AfeChanged && !Owner->AfeSealed) {
    NTSTATUS S=Owner->Adda(Owner->AddaContext,MtkCodecAddaOff,NULL);
    if (S!=STATUS_SUCCESS) return S;
  }
  Owner->AfeChanged=FALSE;
  return STATUS_SUCCESS;
}

static NTSTATUS ReleaseLast(MTK_AUDIO_CODEC_POWER *Owner)
{
  Owner->Ready=FALSE;
  NTSTATUS S=Owner->Shared?RestoreShared(Owner):STATUS_SUCCESS;
  if (S==STATUS_SUCCESS) S=MtkPmicLeaseRelease(&Owner->Pmic);
  if (S==STATUS_SUCCESS) {
    Owner->Roles=0;
    Owner->Shared=FALSE;
  }
  return S;
}

NTSTATUS MtkAudioCodecPowerCreate(MTK_AUDIO_CODEC_POWER **Out,MTK_CODEC_ADDA_IO Adda,void *Context)
{
  if (!Out || !Adda || KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  *Out=NULL;
  MTK_AUDIO_CODEC_POWER *Owner=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*Owner),MTK_CODEC_POOL_TAG);
  if (!Owner) return STATUS_INSUFFICIENT_RESOURCES;
  Owner->Adda=Adda;
  Owner->AddaContext=Context;
  KeInitializeMutex(&Owner->Lock,0);
  *Out=Owner;
  return STATUS_SUCCESS;
}

NTSTATUS MtkAudioCodecPowerDestroy(MTK_AUDIO_CODEC_POWER *Owner)
{
  if (!Owner) return STATUS_SUCCESS;
  if (Owner->Roles || Owner->Restore || Owner->AfeChanged ||
      Owner->Pmic.ModuleLocked || Owner->Pmic.Lease || Owner->Pmic.Uncertain)
    return STATUS_DEVICE_BUSY;
  ExFreePoolWithTag(Owner,MTK_CODEC_POOL_TAG);
  return STATUS_SUCCESS;
}

NTSTATUS MtkAudioCodecAcquire(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role,
                              BOOLEAN *Retained,BOOLEAN *Shared)
{
  if (!Owner || (unsigned)Role>MtkCodecHeadphone || !Retained || !Shared ||
      KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  *Retained=*Shared=FALSE;
  const ULONG Bit=1UL<<Role;
  NTSTATUS S=STATUS_DEVICE_BUSY;
  Lock(Owner);
  if (Owner->AfeSealed) S=STATUS_DEVICE_NOT_READY;
  else if (Owner->Roles) {
    /* Ready: every shared field was set and verified. A job left uncertain
     * is a per-path one, and the next lease call settles it first. */
    if (Owner->Shared && Owner->Ready && !(Owner->Roles&Bit)) {
      Owner->Roles|=Bit;
      *Retained=*Shared=TRUE;
      S=STATUS_SUCCESS;
    }
  } else {
    S=MtkPmicLeaseAcquire(&Owner->Pmic,MtkPmicLeaseAudioDuplex,MTK_PMIC_LEASE_DEFER_BEFORE_LOCK);
    if (S==STATUS_SUCCESS) Owner->Shared=TRUE;
    else if (S==STATUS_NOT_SUPPORTED && !Owner->Pmic.ModuleLocked && !Owner->Pmic.Uncertain) {
      /* Earlier firmware may still run one full legacy direction. */
      S=MtkPmicLeaseAcquire(&Owner->Pmic,Role==MtkCodecCapture?MtkPmicLeaseAudioCapture:MtkPmicLeaseAudioHeadphone,
                            MTK_PMIC_LEASE_DEFER_BEFORE_LOCK);
    }
    if (Owner->Pmic.Lease || Owner->Pmic.ModuleLocked || Owner->Pmic.Uncertain) Owner->Roles=Bit;
    if (S==STATUS_SUCCESS && Owner->Shared) S=PowerShared(Owner);
    if (S!=STATUS_SUCCESS && Owner->Roles) (void)ReleaseLast(Owner);
    else if (S==STATUS_SUCCESS) Owner->Ready=TRUE;
    *Retained=(Owner->Roles&Bit)!=0;
    *Shared=Owner->Shared;
  }
  Unlock(Owner);
  return S;
}

NTSTATUS MtkAudioCodecRelease(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role)
{
  if (!Owner || (unsigned)Role>MtkCodecHeadphone ||
      KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  ULONG Bit=1UL<<Role;
  Lock(Owner);
  NTSTATUS S=STATUS_INVALID_DEVICE_STATE;
  if (Owner->Roles&Bit) {
    if (Owner->Roles==Bit) S=ReleaseLast(Owner);
    else {
      Owner->Roles&=~Bit;
      S=STATUS_SUCCESS;
    }
  }
  Unlock(Owner);
  return S;
}

NTSTATUS MtkAudioCodecUpdate(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role,
                             ULONG Address,ULONG Mask,ULONG Value)
{
  if (!Owner || (unsigned)Role>MtkCodecHeadphone || !Mask || Mask>MAXUSHORT ||
      (Value&~Mask) || KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  Lock(Owner);
  NTSTATUS S=STATUS_DEVICE_NOT_READY;
  if (Owner->Ready && (Owner->Roles&(1UL<<Role))) {
    if (Owner->Shared) {
      for (ULONG I=0;I<RTL_NUMBER_OF(SharedFields);++I) {
        if (SharedFields[I].Address==Address) Mask&=~(ULONG)SharedFields[I].Mask;
      }
    }
    S=Mask?MtkPmicLeaseWrite(&Owner->Pmic,Address,Mask,Value&Mask):STATUS_SUCCESS;
  }
  Unlock(Owner);
  return S;
}

NTSTATUS MtkAudioCodecRead(MTK_AUDIO_CODEC_POWER *Owner,MTK_CODEC_ROLE Role,
                           ULONG Address,ULONG *Value)
{
  if (!Owner || (unsigned)Role>MtkCodecHeadphone || !Value ||
      KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  Lock(Owner);
  NTSTATUS S=(Owner->Ready && (Owner->Roles&(1UL<<Role)))?
    MtkPmicLeaseRead(&Owner->Pmic,Address,Value):STATUS_DEVICE_NOT_READY;
  Unlock(Owner);
  return S;
}

void MtkAudioCodecSealAfe(MTK_AUDIO_CODEC_POWER *Owner)
{
  if (!Owner || KeGetCurrentIrql()!=PASSIVE_LEVEL) return;
  Lock(Owner);
  Owner->AfeSealed=TRUE;
  Unlock(Owner);
}
