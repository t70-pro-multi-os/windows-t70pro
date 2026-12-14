/* SPDX-License-Identifier: GPL-2.0-only */
/* Sequences from md_sys1_platform.c and mtk-scpsys-common.c; see MdPower.h. */
#include "MdPower.h"

static int OpsValid(const MTK_MD_POWER_OPS *Ops) {
  return Ops && Ops->Read32 && Ops->Write32 && Ops->Smc && Ops->DelayUs;
}
static void Begin(MTK_MD_POWER_TRACE *Trace, MTK_MD_POWER_STEP Step) {
  Trace->Step = (uint32_t)Step;
}
static MTK_MD_POWER_STATUS Fail(MTK_MD_POWER_TRACE *Trace, MTK_MD_POWER_STATUS Status) {
  Trace->FailedStep = Trace->Step;
  return Status;
}
static MTK_MD_POWER_STATUS Read(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace,
                                uint32_t Region, uint32_t Offset, uint32_t *Value) {
  if (Ops->Read32(Ops->Context, Region, Offset, Value)) return Fail(Trace, MtkMdPowerIoError);
  Trace->LastValue = *Value;
  return MtkMdPowerOk;
}
static MTK_MD_POWER_STATUS Write(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace,
                                 uint32_t Region, uint32_t Offset, uint32_t Value) {
  return Ops->Write32(Ops->Context, Region, Offset, Value) ? Fail(Trace, MtkMdPowerIoError)
                                                           : MtkMdPowerOk;
}
/* Masked field update: the lease reads back only the field and performs the
 * read-modify-write of the foreign bits itself, so the client writes just
 * the new field value. The read keeps the previous value in the trace. */
static MTK_MD_POWER_STATUS Update(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace,
                                  uint32_t Region, uint32_t Offset, uint32_t Mask, uint32_t Bits) {
  uint32_t Value;
  MTK_MD_POWER_STATUS Status = Read(Ops, Trace, Region, Offset, &Value);
  if (Status != MtkMdPowerOk) return Status;
  if ((Value & Mask) == Bits) return MtkMdPowerOk;
  return Write(Ops, Trace, Region, Offset, Bits & Mask);
}
/* readx_poll_timeout_atomic(..., MTK_POLL_DELAY_US, MTK_POLL_TIMEOUT). */
static MTK_MD_POWER_STATUS Poll(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace,
                                uint32_t Region, uint32_t Offset, uint32_t Mask, uint32_t Want) {
  uint32_t Elapsed = 0, Value;
  for (;;) {
    MTK_MD_POWER_STATUS Status = Read(Ops, Trace, Region, Offset, &Value);
    if (Status != MtkMdPowerOk) return Status;
    if ((Value & Mask) == Want) {
      Trace->PollUs = Elapsed;
      return MtkMdPowerOk;
    }
    if (Elapsed >= MTK_MD_POLL_TIMEOUT_US) {
      Trace->PollUs = Elapsed;
      return Fail(Trace, MtkMdPowerTimeout);
    }
    Ops->DelayUs(Ops->Context, MTK_MD_POLL_DELAY_US);
    Elapsed += MTK_MD_POLL_DELAY_US;
  }
}
static MTK_MD_POWER_STATUS Smc(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace,
                               uint64_t Request, uint64_t A1, uint64_t A2, uint64_t Out[4]) {
  const uint64_t In[4] = {MTK_MD_SIP_CCCI_CONTROL, Request, A1, A2};
  Out[0] = Out[1] = Out[2] = Out[3] = 0;
  return Ops->Smc(Ops->Context, In, Out) ? Fail(Trace, MtkMdPowerIoError) : MtkMdPowerOk;
}

/* scpsys_md_power_off: bus protection on (step 0 then 1, each polled),
 * PWR_ON clear, ack poll, ext buck iso up, RST_B clear. */
static MTK_MD_POWER_STATUS MtcmosOff(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  MTK_MD_POWER_STATUS Status;
  uint32_t Control;
  Begin(Trace, MtkMdStepProtectSet0);
  Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_SET, MTK_MD_INFRA_PROT0_MASK);
  if (Status == MtkMdPowerOk)
    Status = Poll(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_STA,
                  MTK_MD_INFRA_PROT0_MASK, MTK_MD_INFRA_PROT0_MASK);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepProtectSet1);
  Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_SET, MTK_MD_INFRA_PROT1_MASK);
  if (Status == MtkMdPowerOk)
    Status = Poll(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_STA,
                  MTK_MD_INFRA_PROT1_MASK, MTK_MD_INFRA_PROT1_MASK);
  if (Status != MtkMdPowerOk) {
    /* scpsys_bus_protect_enable failure: scpsys_bus_protect_disable(i). */
    (void)Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_CLR, MTK_MD_INFRA_PROT0_MASK);
    Trace->FailedStep = MtkMdStepProtectSet1;
    return Status;
  }
  Begin(Trace, MtkMdStepPowerOnClear);
  Status = Read(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, &Control);
  if (Status != MtkMdPowerOk) return Status;
  Control &= MTK_MD_PWR_RST_B | MTK_MD_PWR_ON;
  Status = Write(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, Control & ~MTK_MD_PWR_ON);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepAckOff);
  Status = Poll(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_PWR_STATUS, MTK_MD_PWR_STATUS_MD, 0);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepIsoUp);
  Status = Update(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_EXT_BUCK_ISO,
                  MTK_MD_EXT_BUCK_ISO_BITS, MTK_MD_EXT_BUCK_ISO_BITS);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepResetAssert);
  return Write(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON,
               Control & ~(MTK_MD_PWR_ON | MTK_MD_PWR_RST_B));
}

/* scpsys_md_power_on: ext buck iso down, RST_B, PWR_ON, ack poll, then bus
 * protection off from the last step down (BUS_PROT_IGN: clear acks are not
 * polled). */
static MTK_MD_POWER_STATUS MtcmosOn(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  MTK_MD_POWER_STATUS Status;
  uint32_t Control;
  Begin(Trace, MtkMdStepIsoDown);
  Status = Update(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_EXT_BUCK_ISO, MTK_MD_EXT_BUCK_ISO_BITS, 0);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepResetRelease);
  Status = Read(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, &Control);
  if (Status != MtkMdPowerOk) return Status;
  Control = (Control & (MTK_MD_PWR_RST_B | MTK_MD_PWR_ON)) | MTK_MD_PWR_RST_B;
  Status = Write(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, Control);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepPowerOnSet);
  Status = Write(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, Control | MTK_MD_PWR_ON);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepAckOn);
  Status = Poll(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_PWR_STATUS,
                MTK_MD_PWR_STATUS_MD, MTK_MD_PWR_STATUS_MD);
  if (Status != MtkMdPowerOk) {
    /* err_pwr_ack: extb iso back up. */
    (void)Update(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_EXT_BUCK_ISO,
                 MTK_MD_EXT_BUCK_ISO_BITS, MTK_MD_EXT_BUCK_ISO_BITS);
    Trace->FailedStep = MtkMdStepAckOn;
    return Status;
  }
  Begin(Trace, MtkMdStepProtectClear1);
  Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_CLR, MTK_MD_INFRA_PROT1_MASK);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepProtectClear0);
  return Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_CLR, MTK_MD_INFRA_PROT0_MASK);
}

MTK_MD_POWER_STATUS MtkMdPowerOff(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  uint64_t Out[4];
  MTK_MD_POWER_STATUS Status;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  /* md_cd_power_off ignores the pm_runtime_put_sync result and continues. */
  Status = MtcmosOff(Ops, Trace);
  Begin(Trace, MtkMdStepFlightModeOn);
  if (Smc(Ops, Trace, MTK_MD_SMC_FLIGHT_MODE_SET, 1, 0, Out) != MtkMdPowerOk)
    return MtkMdPowerIoError;
  Begin(Trace, MtkMdStepTopClockOff);
  if (Update(Ops, Trace, MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_MODE, MTK_MD_TOP_MD_CLK_BITS,
             MTK_MD_TOP_MD_CLK_BITS) != MtkMdPowerOk)
    return MtkMdPowerIoError;
  return Status;
}

MTK_MD_POWER_STATUS MtkMdPowerOn(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  uint64_t Out[4];
  uint32_t Value;
  MTK_MD_POWER_STATUS Status;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepTopClockOn);
  Status = Update(Ops, Trace, MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_MODE, MTK_MD_TOP_MD_CLK_BITS, 0);
  if (Status != MtkMdPowerOk) return Status;
  /* mtk_ccci_cfg_srclken_o1_on: stock writes 0x0B160001 to SPM+0; the lease
   * accepts the key with the live low half preserved, which equals the stock
   * value whenever the other enable bits are clear. */
  Begin(Trace, MtkMdStepSpmKey);
  Status = Read(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_POWERON_CONFIG_EN, &Value);
  if (Status != MtkMdPowerOk) return Status;
  Status = Write(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_POWERON_CONFIG_EN,
                 MTK_MD_SPM_POWERON_KEY | (Value & 0xFFFFU) | 1U);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepSrclkenO1);
  Status = Update(Ops, Trace, MTK_MD_REGION_SPM, MTK_MD_SPM_POWER_ON_VAL1, MTK_MD_SPM_SRCLKEN_O1,
                  MTK_MD_SPM_SRCLKEN_O1);
  if (Status != MtkMdPowerOk) return Status;
  Begin(Trace, MtkMdStepFlightModeOff);
  Status = Smc(Ops, Trace, MTK_MD_SMC_FLIGHT_MODE_SET, 0, 0, Out);
  if (Status != MtkMdPowerOk) return Status;
  /* md_pll_setting: MD_PLL_SETTING bit clear in power-flow-config. */
  return MtcmosOn(Ops, Trace);
}

MTK_MD_POWER_STATUS MtkMdPowerStartPlatform(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  uint64_t Out[4];
  uint32_t Poll;
  MTK_MD_POWER_STATUS Status, Off;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Trace->BromPolls = 0;
  Begin(Trace, MtkMdStepBromCheckDone);
  Out[0] = 1;
  for (Poll = 0; Poll < MTK_MD_BROM_POLLS; Poll++) {
    Status = Smc(Ops, Trace, MTK_MD_SMC_POWER_CONFIG, MTK_MD_CHECK_DONE, 0, Out);
    if (Status != MtkMdPowerOk) return Status;
    Trace->BromPolls++;
    Trace->BromResult = Out[0];
    if (!Out[0]) break;
    Ops->DelayUs(Ops->Context, MTK_MD_BROM_POLL_US);
  }
  Begin(Trace, MtkMdStepBromCheckFlag);
  Status = Smc(Ops, Trace, MTK_MD_SMC_POWER_CONFIG, MTK_MD_CHECK_FLAG, 0, Out);
  if (Status != MtkMdPowerOk) return Status;
  Trace->CheckFlag[0] = Out[0]; Trace->CheckFlag[1] = Out[1];
  Trace->CheckFlag[2] = Out[2]; Trace->CheckFlag[3] = Out[3];
  Begin(Trace, MtkMdStepBootStatus);
  Status = Smc(Ops, Trace, MTK_MD_SMC_POWER_CONFIG, MTK_MD_BOOT_STATUS, 0, Out);
  if (Status != MtkMdPowerOk) return Status;
  Trace->BootReturn = Out[0];
  Trace->BootStatus0 = (uint32_t)Out[1];
  Trace->BootStatus1 = (uint32_t)Out[2];
  Off = MtkMdPowerOff(Ops, Trace);
  if (Trace->BromResult) {
    Trace->FailedStep = MtkMdStepBromCheckDone;
    return MtkMdPowerBromFailed;
  }
  return Off;
}

MTK_MD_POWER_STATUS MtkMdPowerLetGo(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  uint64_t Out[4];
  MTK_MD_POWER_STATUS Status;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepLetGo);
  Status = Smc(Ops, Trace, MTK_MD_SMC_POWER_CONFIG, MTK_MD_KERNEL_BOOT_UP, 0, Out);
  if (Status != MtkMdPowerOk) return Status;
  Trace->LetGo[0] = Out[0]; Trace->LetGo[1] = Out[1];
  Trace->LetGo[2] = Out[2]; Trace->LetGo[3] = Out[3];
  return MtkMdPowerOk;
}

static MTK_MD_POWER_STATUS Ungate(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace,
                                  uint32_t Clear, uint32_t StatusOffset, uint32_t Bit) {
  uint32_t Value;
  MTK_MD_POWER_STATUS Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, Clear, Bit);
  if (Status == MtkMdPowerOk) Status = Read(Ops, Trace, MTK_MD_REGION_INFRA, StatusOffset, &Value);
  if (Status != MtkMdPowerOk) return Status;
  return (Value & Bit) ? Fail(Trace, MtkMdPowerClockNotReady) : MtkMdPowerOk;
}

MTK_MD_POWER_STATUS MtkMdPowerCcifClocksOn(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  static const struct { uint32_t Clear, Status, Bit; } Gates[] = {
    {MTK_MD_INFRA_CG1_CLR, MTK_MD_INFRA_CG1_STA, MTK_MD_CG1_CCIF_AP},
    {MTK_MD_INFRA_CG1_CLR, MTK_MD_INFRA_CG1_STA, MTK_MD_CG1_CCIF_MD},
    {MTK_MD_INFRA_CG1_CLR, MTK_MD_INFRA_CG1_STA, MTK_MD_CG1_CCIF1_AP},
    {MTK_MD_INFRA_CG1_CLR, MTK_MD_INFRA_CG1_STA, MTK_MD_CG1_CCIF1_MD},
    {MTK_MD_INFRA_CG3_CLR, MTK_MD_INFRA_CG3_STA, MTK_MD_CG3_CCIF4_MD},
    {MTK_MD_INFRA_CG3_CLR, MTK_MD_INFRA_CG3_STA, MTK_MD_CG3_CCIF5_MD},
  };
  size_t Index;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepCcifClocks);
  for (Index = 0; Index < sizeof(Gates) / sizeof(Gates[0]); Index++) {
    MTK_MD_POWER_STATUS Status = Ungate(Ops, Trace, Gates[Index].Clear, Gates[Index].Status,
                                        Gates[Index].Bit);
    if (Status != MtkMdPowerOk) return Status;
  }
  return MtkMdPowerOk;
}

MTK_MD_POWER_STATUS MtkMdPowerCcifReset(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  MTK_MD_POWER_STATUS Status;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepCcifReset);
  Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST0, MTK_MD_INFRA_CCIF0_RESET);
  if (Status != MtkMdPowerOk) return Status;
  return Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST1, MTK_MD_INFRA_CCIF0_RESET);
}

MTK_MD_POWER_STATUS MtkMdPowerDpmaifClocksOn(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  uint32_t Value;
  MTK_MD_POWER_STATUS Status;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepDpmaifClocks);
  /* clk_prepare_enable(ifrao_dpmaif_main) enables its parent mux first:
   * mtk_clk_mux_enable_setclr writes the pdn clear, then the update bit. */
  Status = Write(Ops, Trace, MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_13_CLR, MTK_MD_TOP_DPMAIF_PDN);
  if (Status == MtkMdPowerOk)
    Status = Write(Ops, Trace, MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_UPDATE1,
                   MTK_MD_TOP_DPMAIF_UPDATE);
  if (Status == MtkMdPowerOk)
    Status = Read(Ops, Trace, MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_13, &Value);
  if (Status != MtkMdPowerOk) return Status;
  if (Value & MTK_MD_TOP_DPMAIF_PDN) return Fail(Trace, MtkMdPowerClockNotReady);
  return Ungate(Ops, Trace, MTK_MD_INFRA_CG3_CLR, MTK_MD_INFRA_CG3_STA, MTK_MD_CG3_DPMAIF);
}

MTK_MD_POWER_STATUS MtkMdPowerDpmaifReset(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  static const struct { uint32_t Set, Clear, Mask; } Domains[] = {
    {MTK_MD_INFRA_RST_AO_SET, MTK_MD_INFRA_RST_AO_CLR, MTK_MD_DPMAIF_RST_AO},
    {MTK_MD_INFRA_RST0, MTK_MD_INFRA_RST1, MTK_MD_DPMAIF_RST_PD},
  };
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepDpmaifReset);
  Ops->DelayUs(Ops->Context, 500);
  MTK_MD_POWER_STATUS Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_SET,
                                     MTK_MD_DPMAIF_PROTECT);
  if (Status != MtkMdPowerOk) return Status;
  uint32_t Value = 0, Waited = 0;
  for (; Waited < 1000; ++Waited) {
    Status = Read(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_STA, &Value);
    if (Status != MtkMdPowerOk || (Value & MTK_MD_DPMAIF_PROTECT)) break;
    Ops->DelayUs(Ops->Context, 1);
  }
  Trace->PollUs = Waited;
  if (Status == MtkMdPowerOk && !(Value & MTK_MD_DPMAIF_PROTECT))
    Status = Fail(Trace, MtkMdPowerTimeout);
  for (size_t I = 0; Status == MtkMdPowerOk && I < sizeof(Domains) / sizeof(Domains[0]); ++I) {
    Ops->DelayUs(Ops->Context, 500);
    Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, Domains[I].Set, Domains[I].Mask);
    if (Status != MtkMdPowerOk) return Status; /* Keep isolation if reset state is ambiguous. */
    Ops->DelayUs(Ops->Context, 500);
    Status = Write(Ops, Trace, MTK_MD_REGION_INFRA, Domains[I].Clear, Domains[I].Mask);
    if (Status != MtkMdPowerOk) return Status;
  }
  Ops->DelayUs(Ops->Context, 500);
  MTK_MD_POWER_STATUS Release = Write(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_CLR,
                                      MTK_MD_DPMAIF_PROTECT);
  return Status == MtkMdPowerOk ? Release : Status;
}

MTK_MD_POWER_STATUS MtkMdPowerDpmaifWakeup(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace) {
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepDpmaifWakeup);
  /* reg |= DPMAIF_IP_BUSY_MASK; reg &= ~(1 << 13). */
  return Update(Ops, Trace, MTK_MD_REGION_INFRA, MTK_MD_INFRA_DPMAIF_CTRL, MTK_MD_DPMAIF_IP_BUSY,
                MTK_MD_DPMAIF_WAKEUP_STOCK);
}

MTK_MD_POWER_STATUS MtkMdPowerLockClockSource(const MTK_MD_POWER_OPS *Ops, int Locked,
                                              MTK_MD_POWER_TRACE *Trace) {
  uint64_t Out[4];
  uint32_t Settle;
  MTK_MD_POWER_STATUS Status;
  if (!OpsValid(Ops) || !Trace) return MtkMdPowerInvalid;
  Trace->FailedStep = 0;
  Begin(Trace, MtkMdStepClockSource);
  Status = Smc(Ops, Trace, MTK_MD_SMC_CLOCK_REQUEST, MTK_MD_CLOCK_SRC_REQ, Locked ? 1 : 0, Out);
  if (Status != MtkMdPowerOk || !Locked) return Status;
  Status = Smc(Ops, Trace, MTK_MD_SMC_CLOCK_REQUEST, MTK_MD_CLOCK_SRC_SETTLE, 0, Out);
  if (Status != MtkMdPowerOk) return Status;
  if (Out[1] == 0 && Out[0] > 0 && Out[0] < 10) Settle = (uint32_t)Out[0];
  else if (Out[0] == 0 && Out[1] > 0 && Out[1] < 10) Settle = (uint32_t)Out[1];
  else Settle = 3;
  Trace->SettleMs = Settle;
  Ops->DelayUs(Ops->Context, Settle * 1000U);
  return Smc(Ops, Trace, MTK_MD_SMC_CLOCK_REQUEST, MTK_MD_CLOCK_SRC_ACK, 0, Out);
}
