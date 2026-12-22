/* SPDX-License-Identifier: GPL-2.0-only */
/* MD1 power sequences against a model of the SPM0 MD1 lease, the fixed boot
 * registers and the CCCI secure monitor calls. */
#include "../MdPower.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK(x) do { ++Checks; if (!(x)) { ++Failures; \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

#define PHYSICAL 3U /* Region of a logged register outside the lease */
typedef struct { uint32_t Region, Offset, Value; } WRITE;
static struct {
  uint32_t Regs[3][1024];
  WRITE Log[256];
  unsigned Writes, Reads;
  uint64_t SmcLog[256][4];
  unsigned Smcs;
  uint64_t DelayUs;
  unsigned BromPending;   /* passes that find the last result word unset */
  uint32_t Select, SelectWrites, SlaveEnable, SlaveWrites, StatusReads;
  int StuckAck, StuckProt1, StuckGate, FailRead, FailSmc, FailPhysical, Unclocked;
} M;

static uint32_t *R(uint32_t Region, uint32_t Offset) { return &M.Regs[Region][Offset / 4]; }

static int ModelRead(void *Context, uint32_t Region, uint32_t Offset, uint32_t *Value) {
  (void)Context;
  if (M.FailRead || Region > 2 || Offset > 0xFFC || (Offset & 3)) return 1;
  ++M.Reads;
  *Value = *R(Region, Offset);
  return 0;
}
static int ModelWrite(void *Context, uint32_t Region, uint32_t Offset, uint32_t Value) {
  (void)Context;
  if (Region > 2 || Offset > 0xFFC || (Offset & 3) || M.Writes >= 256) return 1;
  M.Log[M.Writes++] = (WRITE){Region, Offset, Value};
  if (Region == MTK_MD_REGION_SPM) {
    switch (Offset) {
    case MTK_MD_SPM_MD1_PWR_CON:
      *R(Region, Offset) = Value;
      if ((Value & MTK_MD_PWR_ON) && !M.StuckAck) *R(Region, MTK_MD_SPM_PWR_STATUS) |= 1;
      if (!(Value & MTK_MD_PWR_ON)) *R(Region, MTK_MD_SPM_PWR_STATUS) &= ~1U;
      return 0;
    case MTK_MD_SPM_POWERON_CONFIG_EN:
      *R(Region, Offset) = Value & 0xFFFF;
      return 0;
    default:
      *R(Region, Offset) = Value;
      return 0;
    }
  }
  if (Region == MTK_MD_REGION_INFRA) {
    switch (Offset) {
    case MTK_MD_INFRA_PROT0_SET: *R(Region, MTK_MD_INFRA_PROT0_STA) |= Value; return 0;
    case MTK_MD_INFRA_PROT0_CLR: *R(Region, MTK_MD_INFRA_PROT0_STA) &= ~Value; return 0;
    case MTK_MD_INFRA_PROT1_SET:
      if (!M.StuckProt1) *R(Region, MTK_MD_INFRA_PROT1_STA) |= Value;
      return 0;
    case MTK_MD_INFRA_PROT1_CLR: *R(Region, MTK_MD_INFRA_PROT1_STA) &= ~Value; return 0;
    case MTK_MD_INFRA_CG1_SET: *R(Region, MTK_MD_INFRA_CG1_STA) |= Value; return 0;
    case MTK_MD_INFRA_CG3_SET: *R(Region, MTK_MD_INFRA_CG3_STA) |= Value; return 0;
    case MTK_MD_INFRA_CG1_CLR:
      if (!(M.StuckGate & Value)) *R(Region, MTK_MD_INFRA_CG1_STA) &= ~Value;
      return 0;
    case MTK_MD_INFRA_CG3_CLR:
      if (!(M.StuckGate & Value)) *R(Region, MTK_MD_INFRA_CG3_STA) &= ~Value;
      return 0;
    case MTK_MD_INFRA_RST0: case MTK_MD_INFRA_RST1: return 0;
    default: *R(Region, Offset) = Value; return 0;
    }
  }
  if (Offset == MTK_MD_TOP_CLK_CFG_13_SET) { *R(Region, MTK_MD_TOP_CLK_CFG_13) |= Value; return 0; }
  if (Offset == MTK_MD_TOP_CLK_CFG_13_CLR) { *R(Region, MTK_MD_TOP_CLK_CFG_13) &= ~Value; return 0; }
  *R(Region, Offset) = Value;
  return 0;
}
static int ModelSmc(void *Context, const uint64_t In[4], uint64_t Out[4]) {
  (void)Context;
  if (M.FailSmc || M.Smcs >= 256) return 1;
  memcpy(M.SmcLog[M.Smcs++], In, sizeof(uint64_t) * 4);
  Out[0] = Out[1] = Out[2] = Out[3] = 0;
  if (In[0] != MTK_MD_SIP_CCCI_CONTROL) Out[0] = (uint64_t)-1;
  return 0;
}
static int ModelReadPhysical(void *Context, uint64_t Address, uint32_t *Value) {
  (void)Context;
  if (M.FailPhysical) return 1;
  if (Address >= MTK_MD_BROM_RESULT && Address < MTK_MD_BROM_RESULT + 16) {
    *Value = 1;
    if (Address == MTK_MD_BROM_RESULT + 12 && M.BromPending) { --M.BromPending; *Value = 0; }
    return 0;
  }
  if (Address == MTK_MD_BOOT_STATUS) {
    /* The selector takes effect on the third read. */
    *Value = ++M.StatusReads < 3 ? 0xDEADDEADU : M.Select ? 0x12345678U : MTK_MD_EXPECTED_BOOT_STATUS;
    return 0;
  }
  if (Address == MTK_MD_BOOT_SLAVE_ENABLE) { *Value = M.SlaveEnable; return 0; }
  return 1;
}
static int ModelWritePhysical(void *Context, uint64_t Address, uint32_t Value) {
  (void)Context;
  if (M.FailPhysical) return 1;
  if (Address == MTK_MD_BOOT_STATUS_SELECT) {
    M.Select = Value; ++M.SelectWrites; M.StatusReads = 0;
    return 0;
  }
  if (Address == MTK_MD_BOOT_SLAVE_ENABLE) { M.SlaveEnable = Value; ++M.SlaveWrites; return 0; }
  if (Address == MTK_MD_INFRA_CCIF45 || Address == MTK_MD_CCIF4_MD_ACK || Address == MTK_MD_CCIF5_MD_ACK) {
    /* The modem side of a gated CCIF does not answer the bus. */
    const uint32_t Gate = Address == MTK_MD_CCIF4_MD_ACK ? MTK_MD_CG3_CCIF4_MD :
                          Address == MTK_MD_CCIF5_MD_ACK ? MTK_MD_CG3_CCIF5_MD : 0;
    if (*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_STA) & Gate) M.Unclocked = 1;
    M.Log[M.Writes++] = (WRITE){PHYSICAL, (uint32_t)Address, Value};
    return 0;
  }
  return 1;
}
static void ModelDelay(void *Context, uint32_t Us) { (void)Context; M.DelayUs += Us; }

static const MTK_MD_POWER_OPS Ops = {0, ModelRead, ModelWrite, ModelSmc, ModelReadPhysical, ModelWritePhysical,
                                     ModelDelay};

static void Reset(void) {
  memset(&M, 0, sizeof(M));
  /* LK left the modem running after the boot ROM handshake. */
  *R(MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON) = MTK_MD_PWR_RST_B | MTK_MD_PWR_ON;
  *R(MTK_MD_REGION_SPM, MTK_MD_SPM_PWR_STATUS) = 1;
  *R(MTK_MD_REGION_SPM, MTK_MD_SPM_POWERON_CONFIG_EN) = 0x0001;
  *R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_STA) = 0x04803000;
  *R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_STA) = 0x24000400;
  *R(MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_13) = 0x81000000;
  *R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_DPMAIF_CTRL) = 0x2000;
}
static int Wrote(unsigned Index, uint32_t Region, uint32_t Offset, uint32_t Value) {
  return Index < M.Writes && M.Log[Index].Region == Region && M.Log[Index].Offset == Offset &&
         M.Log[Index].Value == Value;
}
/* Stock power-flow-config 0x22 has TOP_CLK_GEN_ON: TOPCKGEN+0 is never written. */
static int TouchedTopClkMode(void) {
  for (unsigned I = 0; I < M.Writes; I++)
    if (M.Log[I].Region == MTK_MD_REGION_TOPCKGEN && M.Log[I].Offset == 0) return 1;
  return 0;
}
static int SmcWas(unsigned Index, uint64_t Request, uint64_t Arg) {
  return Index < M.Smcs && M.SmcLog[Index][0] == MTK_MD_SIP_CCCI_CONTROL &&
         M.SmcLog[Index][1] == Request && M.SmcLog[Index][2] == Arg;
}

static void StartPlatform(void) {
  MTK_MD_POWER_TRACE T;
  Reset(); memset(&T, 0, sizeof(T)); M.BromPending = 3;
  CHECK(MtkMdPowerStartPlatform(&Ops, &T) == MtkMdPowerOk);
  CHECK(T.BromPolls == 4 && !T.BromResult && M.DelayUs == 3 * MTK_MD_BROM_POLL_US);
  CHECK(T.ColdStatus[0] == MTK_MD_EXPECTED_BOOT_STATUS && T.ColdStatus[1] == 0x12345678 && M.SelectWrites == 2);
  /* md_start_platform makes no secure call for gen 6295; only the power-off
   * enters flight mode. */
  CHECK(M.Smcs == 1 && SmcWas(0, MTK_MD_SMC_FLIGHT_MODE_SET, 1) && !M.SlaveWrites);
  /* scpsys_md_power_off order. */
  CHECK(Wrote(0, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_SET, MTK_MD_INFRA_PROT0_MASK));
  CHECK(Wrote(1, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_SET, MTK_MD_INFRA_PROT1_MASK));
  CHECK(Wrote(2, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, MTK_MD_PWR_RST_B));
  CHECK(Wrote(3, MTK_MD_REGION_SPM, MTK_MD_SPM_EXT_BUCK_ISO, MTK_MD_EXT_BUCK_ISO_BITS));
  CHECK(Wrote(4, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, 0));
  CHECK(M.Writes == 5 && !T.FailedStep && !TouchedTopClkMode());
  CHECK(!*R(MTK_MD_REGION_SPM, MTK_MD_SPM_PWR_STATUS));

  Reset(); memset(&T, 0, sizeof(T)); M.BromPending = 1000;
  CHECK(MtkMdPowerStartPlatform(&Ops, &T) == MtkMdPowerBromFailed);
  CHECK(T.BromPolls == MTK_MD_BROM_POLLS && T.BromResult == 0xFFFF && T.FailedStep == MtkMdStepBromCheckDone);
  CHECK(M.DelayUs == (uint64_t)MTK_MD_BROM_POLLS * MTK_MD_BROM_POLL_US);
  /* md_start_platform powers off even when the boot ROM check failed. */
  CHECK(!*R(MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON));
  CHECK(SmcWas(M.Smcs - 1, MTK_MD_SMC_FLIGHT_MODE_SET, 1));

  /* Its power-off result is ignored, but recorded. */
  Reset(); memset(&T, 0, sizeof(T)); M.StuckProt1 = 1;
  CHECK(MtkMdPowerStartPlatform(&Ops, &T) == MtkMdPowerOk && !T.FailedStep &&
        T.ColdOffStep == MtkMdStepProtectSet1);
  Reset(); memset(&T, 0, sizeof(T)); M.FailPhysical = 1;
  CHECK(MtkMdPowerStartPlatform(&Ops, &T) == MtkMdPowerIoError && T.FailedStep == MtkMdStepBromCheckDone);
}

static void PowerOn(void) {
  MTK_MD_POWER_TRACE T;
  Reset(); memset(&T, 0, sizeof(T));
  CHECK(MtkMdPowerOff(&Ops, &T) == MtkMdPowerOk);
  M.Writes = 0; M.Smcs = 0;
  *R(MTK_MD_REGION_SPM, MTK_MD_SPM_POWER_ON_VAL1) = 0x5;
  CHECK(MtkMdPowerOn(&Ops, &T) == MtkMdPowerOk && !T.FailedStep);
  CHECK(Wrote(0, MTK_MD_REGION_SPM, MTK_MD_SPM_POWERON_CONFIG_EN, 0x0B160001));
  CHECK(Wrote(1, MTK_MD_REGION_SPM, MTK_MD_SPM_POWER_ON_VAL1, MTK_MD_SPM_SRCLKEN_O1));
  CHECK(SmcWas(0, MTK_MD_SMC_FLIGHT_MODE_SET, 0) && M.Smcs == 1);
  CHECK(Wrote(2, MTK_MD_REGION_SPM, MTK_MD_SPM_EXT_BUCK_ISO, 0));
  CHECK(Wrote(3, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, MTK_MD_PWR_RST_B));
  CHECK(Wrote(4, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, MTK_MD_PWR_RST_B | MTK_MD_PWR_ON));
  CHECK(Wrote(5, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_CLR, MTK_MD_INFRA_PROT1_MASK));
  CHECK(Wrote(6, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_CLR, MTK_MD_INFRA_PROT0_MASK));
  CHECK(M.Writes == 7 && !TouchedTopClkMode());
  CHECK(*R(MTK_MD_REGION_SPM, MTK_MD_SPM_PWR_STATUS) == 1);
  CHECK(!*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_STA) && !*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_STA));

  /* An already-set field is not rewritten. */
  M.Writes = 0;
  CHECK(MtkMdPowerOn(&Ops, &T) == MtkMdPowerOk);
  CHECK(Wrote(0, MTK_MD_REGION_SPM, MTK_MD_SPM_POWERON_CONFIG_EN, 0x0B160001));
  CHECK(Wrote(1, MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON, MTK_MD_PWR_RST_B | MTK_MD_PWR_ON));

  /* PWR_ACK never rises: timeout after the stock one second, iso back up. */
  Reset(); memset(&T, 0, sizeof(T));
  CHECK(MtkMdPowerOff(&Ops, &T) == MtkMdPowerOk);
  M.StuckAck = 1; M.DelayUs = 0;
  CHECK(MtkMdPowerOn(&Ops, &T) == MtkMdPowerTimeout && T.FailedStep == MtkMdStepAckOn);
  CHECK(M.DelayUs == MTK_MD_POLL_TIMEOUT_US && T.PollUs == MTK_MD_POLL_TIMEOUT_US);
  CHECK(*R(MTK_MD_REGION_SPM, MTK_MD_SPM_EXT_BUCK_ISO) == MTK_MD_EXT_BUCK_ISO_BITS);
  CHECK(*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_STA) == MTK_MD_INFRA_PROT0_MASK);

  /* Lease refusal. */
  Reset(); memset(&T, 0, sizeof(T)); M.FailRead = 1;
  CHECK(MtkMdPowerOn(&Ops, &T) == MtkMdPowerIoError && T.FailedStep == MtkMdStepSpmKey && !M.Writes);
}

static void PowerOffFailures(void) {
  MTK_MD_POWER_TRACE T;
  Reset(); memset(&T, 0, sizeof(T)); M.StuckProt1 = 1;
  CHECK(MtkMdPowerOff(&Ops, &T) == MtkMdPowerTimeout && T.FailedStep == MtkMdStepProtectSet1);
  /* scpsys_bus_protect_enable unwinds the first step; the MTCMOS stays on,
   * but flight mode still follows as in md_cd_power_off (topclkgen is bypassed). */
  CHECK(!*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT0_STA));
  CHECK(*R(MTK_MD_REGION_SPM, MTK_MD_SPM_MD1_PWR_CON) == (MTK_MD_PWR_RST_B | MTK_MD_PWR_ON));
  CHECK(SmcWas(0, MTK_MD_SMC_FLIGHT_MODE_SET, 1));
  CHECK(!TouchedTopClkMode());
  /* A failed secure call is recorded; the modem is off all the same. */
  Reset(); memset(&T, 0, sizeof(T)); M.FailSmc = 1;
  CHECK(MtkMdPowerOff(&Ops, &T) == MtkMdPowerOk && T.FailedStep == MtkMdStepFlightModeOn);
  CHECK(!*R(MTK_MD_REGION_SPM, MTK_MD_SPM_PWR_STATUS));
  Reset(); memset(&T, 0, sizeof(T)); M.FailSmc = M.StuckProt1 = 1;
  CHECK(MtkMdPowerOff(&Ops, &T) == MtkMdPowerTimeout && T.FailedStep == MtkMdStepProtectSet1);
}

static void LetGoAndClocks(void) {
  MTK_MD_POWER_TRACE T;
  Reset(); memset(&T, 0, sizeof(T));
  CHECK(MtkMdPowerLetGo(&Ops, &T) == MtkMdPowerOk);
  /* md_cd_let_md_go for gen 6295: one register write, no secure call. */
  CHECK(M.SlaveWrites == 1 && M.SlaveEnable == 1 && T.SlaveEnable == 1 && !M.Smcs && !M.Writes);
  CHECK(T.ReleaseStatus[0] == MTK_MD_EXPECTED_BOOT_STATUS && T.ReleaseStatus[1] == 0x12345678);
  M.FailPhysical = 1;
  CHECK(MtkMdPowerLetGo(&Ops, &T) == MtkMdPowerIoError && T.FailedStep == MtkMdStepLetGo);

  Reset(); memset(&T, 0, sizeof(T));
  CHECK(MtkMdPowerCcifClocksOn(&Ops, &T) == MtkMdPowerOk);
  CHECK(Wrote(0, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_CLR, MTK_MD_CG1_CCIF_AP));
  CHECK(Wrote(1, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_CLR, MTK_MD_CG1_CCIF_MD));
  CHECK(Wrote(2, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_CLR, MTK_MD_CG1_CCIF1_AP));
  CHECK(Wrote(3, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_CLR, MTK_MD_CG1_CCIF1_MD));
  CHECK(Wrote(4, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_CLR, MTK_MD_CG3_CCIF4_MD));
  CHECK(Wrote(5, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_CLR, MTK_MD_CG3_CCIF5_MD));
  CHECK(!*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_STA));
  CHECK(*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_STA) == MTK_MD_CG3_DPMAIF);

  /* ccif_set_clk_off: the same order, and the extra steps of gen 6295. */
  M.Writes = 0; M.DelayUs = 0;
  CHECK(MtkMdPowerCcifClocksOff(&Ops, &T) == MtkMdPowerOk && !T.FailedStep && !M.Unclocked);
  CHECK(Wrote(0, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_SET, MTK_MD_CG1_CCIF_AP));
  CHECK(Wrote(1, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_SET, MTK_MD_CG1_CCIF_MD));
  CHECK(Wrote(2, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_SET, MTK_MD_CG1_CCIF1_AP));
  CHECK(Wrote(3, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_SET, MTK_MD_CG1_CCIF1_MD));
  CHECK(Wrote(4, PHYSICAL, 0x10001C10, 0) && Wrote(5, PHYSICAL, 0x1024D014, 0xFF));
  CHECK(Wrote(6, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_SET, MTK_MD_CG3_CCIF4_MD));
  CHECK(Wrote(7, PHYSICAL, 0x10001C10, 0) && Wrote(8, PHYSICAL, 0x1025D014, 0xFF));
  CHECK(Wrote(9, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_SET, MTK_MD_CG3_CCIF5_MD));
  CHECK(M.Writes == 10 && M.DelayUs == 2000);
  CHECK(*R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG1_STA) == 0x04803000 &&
        *R(MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_STA) == 0x24000400);
  M.Writes = 0; M.FailPhysical = 1;
  CHECK(MtkMdPowerCcifClocksOff(&Ops, &T) == MtkMdPowerIoError && T.FailedStep == MtkMdStepCcifClocksOff &&
        M.Writes == 4);

  Reset(); memset(&T, 0, sizeof(T)); M.StuckGate = MTK_MD_CG1_CCIF1_AP;
  CHECK(MtkMdPowerCcifClocksOn(&Ops, &T) == MtkMdPowerClockNotReady &&
        T.FailedStep == MtkMdStepCcifClocks && M.Writes == 3);

  Reset(); memset(&T, 0, sizeof(T));
  CHECK(MtkMdPowerCcifReset(&Ops, &T) == MtkMdPowerOk);
  CHECK(Wrote(0, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST0, MTK_MD_INFRA_CCIF0_RESET));
  CHECK(Wrote(1, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST1, MTK_MD_INFRA_CCIF0_RESET));

  Reset(); memset(&T, 0, sizeof(T));
  CHECK(MtkMdPowerDpmaifClocksOn(&Ops, &T) == MtkMdPowerOk);
  CHECK(Wrote(0, MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_13_CLR, MTK_MD_TOP_DPMAIF_PDN));
  CHECK(Wrote(1, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_CLR, MTK_MD_CG3_DPMAIF) && M.Writes == 2);
  CHECK(*R(MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_13) == 0x01000000);
  CHECK(MtkMdPowerDpmaifWakeup(&Ops, &T) == MtkMdPowerOk);
  CHECK(Wrote(2, MTK_MD_REGION_INFRA, MTK_MD_INFRA_DPMAIF_CTRL, MTK_MD_DPMAIF_WAKEUP_STOCK));
  /* clk_disable_unprepare(infra-dpmaif-clk): the gate, then dpmaif_main_sel. */
  M.Writes = 0;
  CHECK(MtkMdPowerDpmaifClocksOff(&Ops, &T) == MtkMdPowerOk && !T.FailedStep);
  CHECK(Wrote(0, MTK_MD_REGION_INFRA, MTK_MD_INFRA_CG3_SET, MTK_MD_CG3_DPMAIF));
  CHECK(Wrote(1, MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_13_SET, MTK_MD_TOP_DPMAIF_PDN) && M.Writes == 2);
  CHECK(*R(MTK_MD_REGION_TOPCKGEN, MTK_MD_TOP_CLK_CFG_13) == 0x81000000);
  Reset(); memset(&T, 0, sizeof(T));
  CHECK(MtkMdPowerDpmaifReset(&Ops, &T) == MtkMdPowerOk);
  CHECK(Wrote(0, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_SET, MTK_MD_DPMAIF_PROTECT));
  CHECK(Wrote(1, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST_AO_SET, MTK_MD_DPMAIF_RST_AO));
  CHECK(Wrote(2, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST_AO_CLR, MTK_MD_DPMAIF_RST_AO));
  CHECK(Wrote(3, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST0, MTK_MD_DPMAIF_RST_PD));
  CHECK(Wrote(4, MTK_MD_REGION_INFRA, MTK_MD_INFRA_RST1, MTK_MD_DPMAIF_RST_PD));
  CHECK(Wrote(5, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_CLR, MTK_MD_DPMAIF_PROTECT));
  CHECK(M.Writes == 6 && M.DelayUs == 3000);
  Reset(); memset(&T, 0, sizeof(T)); M.StuckProt1 = 1;
  CHECK(MtkMdPowerDpmaifReset(&Ops, &T) == MtkMdPowerTimeout && T.FailedStep == MtkMdStepDpmaifReset);
  CHECK(Wrote(0, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_SET, MTK_MD_DPMAIF_PROTECT));
  CHECK(Wrote(1, MTK_MD_REGION_INFRA, MTK_MD_INFRA_PROT1_CLR, MTK_MD_DPMAIF_PROTECT));
  CHECK(M.Writes == 2);

  Reset(); memset(&T, 0, sizeof(T)); M.StuckGate = MTK_MD_CG3_DPMAIF;
  CHECK(MtkMdPowerDpmaifClocksOn(&Ops, &T) == MtkMdPowerClockNotReady);
}

static void Invalid(void) {
  MTK_MD_POWER_TRACE T;
  MTK_MD_POWER_OPS Bad = Ops;
  Bad.Smc = 0;
  CHECK(MtkMdPowerOn(0, &T) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerOn(&Ops, 0) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerOff(&Bad, &T) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerStartPlatform(&Bad, &T) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerLetGo(&Bad, &T) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerCcifClocksOn(&Bad, &T) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerCcifClocksOff(&Bad, &T) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerDpmaifClocksOn(&Bad, 0) == MtkMdPowerInvalid);
  CHECK(MtkMdPowerDpmaifClocksOff(&Bad, 0) == MtkMdPowerInvalid);
}

int main(void) {
  StartPlatform();
  PowerOn();
  PowerOffFailures();
  LetGoAndClocks();
  Invalid();
  printf("MdPowerTest: %u checks, %u failures\n", Checks, Failures);
  return Failures ? 1 : 0;
}
