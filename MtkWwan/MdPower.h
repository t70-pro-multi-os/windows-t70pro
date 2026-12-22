/* SPDX-License-Identifier: GPL-2.0-only */
/* MD1 power, boot-ROM check and boot-slave release for the gen 6295
 * sub-version 1 modem, following md_sys1_platform.c (md_start_platform,
 * md_cd_power_on, md_cd_power_off, md_cd_let_md_go,
 * md_cd_lock_modem_clock_src) and mtk-scpsys-common.c (scpsys_md_power_on,
 * scpsys_md_power_off) with the MT6789 MD domain data of
 * mtk-scpsys-mt6789.c. Stock DT mddriver: power-flow-config 0x22, that is
 * SRCLKEN_O1_BIT (bit 1) and TOP_CLK_GEN_ON (bit 5) of the md_sys1_platform.h
 * enum, so stock runs srclken_o1_on and bypasses md_cd_topclkgen_on/off:
 * TOPCKGEN+0 is never written for the MT6789 modem. srclken-o1 0x200000,
 * md-generation 0x1897.
 *
 * Register access goes through the SoC power owner's MD1 lease (region and
 * offset numbering of MdPowerInterface.h). The boot-ROM result, the boot
 * status and the boot slave enable are plain registers for this generation;
 * stock 6.12 uses secure monitor calls for them only above gen 6295, and for
 * the flight mode on every one. Everything runs at PASSIVE level in the
 * caller's thread; nothing here allocates or sleeps except via the supplied
 * delay. */
#ifndef MTK_MD_POWER_H
#define MTK_MD_POWER_H
#include <stddef.h>
#include <stdint.h>

#define MTK_MD_SIP_CCCI_CONTROL 0xC2000505ULL
/* enum CCCI_SECURE_REQ_ID (modem_secure_base.h). */
#define MTK_MD_SMC_FLIGHT_MODE_SET 7U
/* md_start_platform: security_ao words that all read 1 after a good boot-ROM
 * check. md_sys1_platform.c:138: md_boot_status0 and md_boot_status1, which
 * selects the status word on gen 6295. md_cd_let_md_go: boot slave enable. */
#define MTK_MD_BROM_RESULT 0x1001A824ULL
#define MTK_MD_BROM_RESULT_WORDS 4U
#define MTK_MD_BOOT_STATUS 0x1020E300ULL
#define MTK_MD_BOOT_STATUS_SELECT 0x1020E700ULL
#define MTK_MD_BOOT_SLAVE_ENABLE 0x20000024ULL
/* ccif_set_clk_off for gen 6295: infra_ao + 0xC10, which the lease leaves out,
 * and the acknowledge registers of md_ccif4@1024d000 and md_ccif5@1025d000. */
#define MTK_MD_INFRA_CCIF45 0x10001C10ULL
#define MTK_MD_CCIF4_MD_ACK 0x1024D014ULL
#define MTK_MD_CCIF5_MD_ACK 0x1025D014ULL
/* get_expected_boot_status_val(): gen 6295 with a sub-version. */
#define MTK_MD_EXPECTED_BOOT_STATUS 0x5443000CU

/* Region numbers equal MTK_MD_POWER_REGION. */
#define MTK_MD_REGION_SPM 0U
#define MTK_MD_REGION_INFRA 1U
#define MTK_MD_REGION_TOPCKGEN 2U

/* SPM (0x10006000). */
#define MTK_MD_SPM_POWERON_CONFIG_EN 0x000U
#define MTK_MD_SPM_POWERON_KEY 0x0B160000U
#define MTK_MD_SPM_POWER_ON_VAL1 0x008U
#define MTK_MD_SPM_SRCLKEN_O1 0x00200000U
#define MTK_MD_SPM_MD1_PWR_CON 0x300U
#define MTK_MD_PWR_RST_B (1U << 0)
#define MTK_MD_PWR_ON (1U << 2)
#define MTK_MD_SPM_PWR_STATUS 0x16CU
#define MTK_MD_PWR_STATUS_MD 0x1U
#define MTK_MD_SPM_EXT_BUCK_ISO 0x398U
#define MTK_MD_EXT_BUCK_ISO_BITS 0x3U
/* INFRACFG_AO (0x10001000) bus protection, MD rows of the MT6789 table. */
#define MTK_MD_INFRA_PROT0_SET 0x2A0U
#define MTK_MD_INFRA_PROT0_CLR 0x2A4U
#define MTK_MD_INFRA_PROT0_STA 0x228U
#define MTK_MD_INFRA_PROT0_MASK 0x80U
#define MTK_MD_INFRA_PROT1_SET 0xB84U
#define MTK_MD_INFRA_PROT1_CLR 0xB88U
#define MTK_MD_INFRA_PROT1_STA 0xB90U
#define MTK_MD_INFRA_PROT1_MASK 0x8401U
/* INFRACFG_AO clock gates (set = gated), stock DT clock order:
 * ccifdriver infra-ccif-ap, -md, ccif1-ap, ccif1-md, ccif4-md, ccif5-md;
 * dpmaif infra-dpmaif-clk. */
#define MTK_MD_INFRA_CG1_SET 0x088U
#define MTK_MD_INFRA_CG1_CLR 0x08CU
#define MTK_MD_INFRA_CG1_STA 0x094U
#define MTK_MD_INFRA_CG3_SET 0x0C0U
#define MTK_MD_INFRA_CG3_CLR 0x0C4U
#define MTK_MD_INFRA_CG3_STA 0x0C8U
#define MTK_MD_CG1_CCIF_AP (1U << 23)
#define MTK_MD_CG1_CCIF_MD (1U << 26)
#define MTK_MD_CG1_CCIF1_AP (1U << 12)
#define MTK_MD_CG1_CCIF1_MD (1U << 13)
#define MTK_MD_CG3_CCIF4_MD (1U << 29)
#define MTK_MD_CG3_CCIF5_MD (1U << 10)
#define MTK_MD_CG3_DPMAIF (1U << 26)
#define MTK_MD_INFRA_RST0 0x150U
#define MTK_MD_INFRA_RST1 0x154U
#define MTK_MD_INFRA_RST_AO_SET 0x140U
#define MTK_MD_INFRA_RST_AO_CLR 0x144U
#define MTK_MD_DPMAIF_RST_AO (1U << 6)
#define MTK_MD_DPMAIF_RST_PD (1U << 2)
#define MTK_MD_DPMAIF_PROTECT (1U << 5)
#define MTK_MD_INFRA_CCIF0_RESET (1U << 8)
#define MTK_MD_INFRA_DPMAIF_CTRL 0xC00U
#define MTK_MD_DPMAIF_IP_BUSY 0x3000U
#define MTK_MD_DPMAIF_WAKEUP_STOCK 0x1000U
/* TOPCKGEN (0x10000000). */
#define MTK_MD_TOP_CLK_CFG_13 0x0E0U
#define MTK_MD_TOP_CLK_CFG_13_SET 0x0E4U
#define MTK_MD_TOP_CLK_CFG_13_CLR 0x0E8U
#define MTK_MD_TOP_DPMAIF_PDN (1U << 31)

/* MTK_POLL_DELAY_US / MTK_POLL_TIMEOUT of mtk-scpsys-common.c. */
#define MTK_MD_POLL_DELAY_US 10U
#define MTK_MD_POLL_TIMEOUT_US 1000000U
/* md_start_platform: 100 polls 20 ms apart. */
#define MTK_MD_BROM_POLLS 100U
#define MTK_MD_BROM_POLL_US 20000U

typedef enum {
  MtkMdPowerOk = 0,
  MtkMdPowerInvalid,
  MtkMdPowerIoError,      /* lease access refused or bus error */
  MtkMdPowerTimeout,      /* a status poll did not settle */
  MtkMdPowerBromFailed,   /* the boot-ROM result words never all read 1 */
  MtkMdPowerClockNotReady /* a gate stayed closed after its clear write */
} MTK_MD_POWER_STATUS;

/* Numbered for the diagnostic record; never renumber. */
typedef enum {
  MtkMdStepNone = 0,
  MtkMdStepBromCheckDone = 1,
  MtkMdStepBromCheckFlag = 2, /* MtkMdm <= 0.1.5.24 only: a gen > 6295 call */
  MtkMdStepBootStatus = 3,
  MtkMdStepProtectSet0 = 4,
  MtkMdStepProtectSet1 = 5,
  MtkMdStepPowerOnClear = 6,
  MtkMdStepAckOff = 7,
  MtkMdStepIsoUp = 8,
  MtkMdStepResetAssert = 9,
  MtkMdStepFlightModeOn = 10,
  MtkMdStepTopClockOff = 11, /* MtkMdm <= 0.1.5.15 only: stock bypasses it */
  MtkMdStepTopClockOn = 12,  /* MtkMdm <= 0.1.5.15 only: stock bypasses it */
  MtkMdStepSpmKey = 13,
  MtkMdStepSrclkenO1 = 14,
  MtkMdStepFlightModeOff = 15,
  MtkMdStepIsoDown = 16,
  MtkMdStepResetRelease = 17,
  MtkMdStepPowerOnSet = 18,
  MtkMdStepAckOn = 19,
  MtkMdStepProtectClear1 = 20,
  MtkMdStepProtectClear0 = 21,
  MtkMdStepLetGo = 22,
  MtkMdStepCcifClocks = 23,
  MtkMdStepDpmaifClocks = 24,
  MtkMdStepDpmaifWakeup = 25,
  MtkMdStepCcifReset = 26,
  MtkMdStepClockSource = 27, /* MtkMdm <= 0.1.5.24 only: never ran */
  MtkMdStepDpmaifReset = 28,
  MtkMdStepCcifClocksOff = 29,
  MtkMdStepDpmaifClocksOff = 30
} MTK_MD_POWER_STEP;

typedef struct {
  void *Context;
  /* MD1 lease access; nonzero return = failure (no retry is attempted). */
  int (*Read32)(void *Context, uint32_t Region, uint32_t Offset, uint32_t *Value);
  int (*Write32)(void *Context, uint32_t Region, uint32_t Offset, uint32_t Value);
  /* SMC64 fast call: In[0] is the function id, In[1..3] the arguments;
   * Out receives x0..x3. Nonzero return = the call could not be issued. */
  int (*Smc)(void *Context, const uint64_t In[4], uint64_t Out[4]);
  /* Fixed registers outside the lease; nonzero return = not mapped. */
  int (*ReadPhysical)(void *Context, uint64_t Address, uint32_t *Value);
  int (*WritePhysical)(void *Context, uint64_t Address, uint32_t Value);
  void (*DelayUs)(void *Context, uint32_t Microseconds);
} MTK_MD_POWER_OPS;

typedef struct {
  uint32_t Step;        /* MTK_MD_POWER_STEP last started */
  uint32_t FailedStep;  /* 0 when the last sequence succeeded */
  uint32_t LastValue;   /* last register value read */
  uint32_t BromPolls;     /* passes over the boot-ROM result words */
  uint32_t BromResult;    /* 0 or 0xFFFF, as md_start_platform returns it */
  uint32_t ColdStatus[2]; /* md_boot_status0/1 before the first power-off */
  uint32_t ColdOffStep;   /* where that power-off stopped; stock ignores it */
  uint32_t ReleaseStatus[2]; /* md_boot_status0/1 right after the release */
  uint32_t SlaveEnable;   /* read back after the release */
  uint32_t PollUs;      /* time spent in the last poll */
} MTK_MD_POWER_TRACE;

/* First boot only (md_start_platform): poll the boot-ROM result words, read
 * the boot status, then power the modem off. A failed boot-ROM check still
 * powers off and returns MtkMdPowerBromFailed. */
MTK_MD_POWER_STATUS MtkMdPowerStartPlatform(const MTK_MD_POWER_OPS *Ops,
                                            MTK_MD_POWER_TRACE *Trace);
/* md_cd_get_md_bootup_status for gen 6295. */
MTK_MD_POWER_STATUS MtkMdPowerBootStatus(const MTK_MD_POWER_OPS *Ops, uint32_t Status[2]);
/* md_cd_power_on for gen 6295: after the PMIC owner applies the stock
 * md-vmodem and md-vsram voltages, enable srclken_o1, leave flight mode
 * and run the MD MTCMOS sequence (scpsys_md_power_on). */
MTK_MD_POWER_STATUS MtkMdPowerOn(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
/* md_cd_power_off for gen 6295: MD MTCMOS off, flight mode on. Both skip
 * topclkgen, as stock does with power-flow-config TOP_CLK_GEN_ON. The result is
 * that of the MTCMOS: flight_mode_set_by_atf only logs its answer, and here a
 * call that failed only shows in FailedStep. */
MTK_MD_POWER_STATUS MtkMdPowerOff(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
/* md_cd_let_md_go: write the boot slave enable. Stock only logs the readback
 * and the boot status; both are kept in the trace. */
MTK_MD_POWER_STATUS MtkMdPowerLetGo(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
/* ccif_set_clk_on: ungate the six CCIF clocks in DT order and verify. */
MTK_MD_POWER_STATUS MtkMdPowerCcifClocksOn(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
/* ccif_set_clk_off, after the CCIF reset of ccif_stop. The clocks must be on. */
MTK_MD_POWER_STATUS MtkMdPowerCcifClocksOff(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
/* ccci_reset_ccif_hw (ccif_hw_reset_ver 0): pulse the CCIF0 INFRA reset. */
MTK_MD_POWER_STATUS MtkMdPowerCcifReset(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
/* dpmaif_start: the wakeup routing of dpmaif_late_init, then dpmaif_set_clk(1),
 * the dpmaif_main_sel mux and the infra gate. */
MTK_MD_POWER_STATUS MtkMdPowerDpmaifWakeup(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
MTK_MD_POWER_STATUS MtkMdPowerDpmaifClocksOn(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
/* dpmaif_stop: MT6789 closes the clocks first and then resets the engine
 * (ccci_dpmaif_com.c:2917). Confirm bus isolation before touching AO/PD reset. */
MTK_MD_POWER_STATUS MtkMdPowerDpmaifClocksOff(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
MTK_MD_POWER_STATUS MtkMdPowerDpmaifReset(const MTK_MD_POWER_OPS *Ops, MTK_MD_POWER_TRACE *Trace);
#endif
