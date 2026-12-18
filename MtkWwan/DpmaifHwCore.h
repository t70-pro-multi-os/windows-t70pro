/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_DPMAIF_HW_CORE_H
#define MTK_DPMAIF_HW_CORE_H

#include <stddef.h>
#include <stdint.h>
#include "DpmaifRing.h"

#define MTK_DPMAIF_HW_TX_QUEUES 4U
#define MTK_DPMAIF_HW_MAX_PLAN_OPS 96U
#define MTK_DPMAIF_HW_POLL_LIMIT 1600000U

typedef enum {
  MtkDpmaifHwRegionAoUl = 0,
  MtkDpmaifHwRegionPdUl = 1,
  MtkDpmaifHwRegionPdMdMisc = 2,
  MtkDpmaifHwRegionPdSram = 3
} MTK_DPMAIF_HW_REGION;

typedef enum {
  MtkDpmaifHwWrite = 1,
  MtkDpmaifHwUpdate = 2,
  MtkDpmaifHwPollClear = 3,
  MtkDpmaifHwPollMaskedNotEqual = 4,
  /* Wait until (register & Mask) == Value (v1 UL/DL idle checks). */
  MtkDpmaifHwPollMaskedEqual = 5
} MTK_DPMAIF_HW_OP_KIND;

typedef struct {
  uint8_t Region;
  uint8_t Kind;
  uint16_t Reserved;
  uint32_t Offset;
  uint32_t Mask;
  uint32_t Value;
  uint32_t PollLimit;
} MTK_DPMAIF_HW_OP;

typedef enum {
  MtkDpmaifHwExecSuccess = 0,
  MtkDpmaifHwExecInvalid,
  MtkDpmaifHwExecIoError,
  MtkDpmaifHwExecTimeout,
  MtkDpmaifHwExecCancelled
} MTK_DPMAIF_HW_EXEC_STATUS;

/* Index is one-based; zero means no individual operation was identified.
 * LastValueValid means the reported value came from an existing MMIO read. */
typedef struct {
  uint32_t Index, LastValue, LastValueValid;
} MTK_DPMAIF_HW_EXEC_DIAG;

/* Read32 and Write32 are predicates: nonzero means success; zero means I/O failure. */
typedef int (*MTK_DPMAIF_HW_READ32)(
  void *Context, uint8_t Region, uint32_t Offset, uint32_t *Value);
typedef int (*MTK_DPMAIF_HW_WRITE32)(
  void *Context, uint8_t Region, uint32_t Offset, uint32_t Value);
typedef int (*MTK_DPMAIF_HW_POLL_STEP)(void *Context);

typedef struct {
  void *Context;
  MTK_DPMAIF_HW_READ32 Read32;
  MTK_DPMAIF_HW_WRITE32 Write32;
  /* Called between unsuccessful reads; return zero to abort the plan. */
  MTK_DPMAIF_HW_POLL_STEP PollStep;
} MTK_DPMAIF_HW_IO;

typedef struct {
  uint64_t ModemMemoryBase;
  uint64_t ModemMemoryBytes;
} MTK_DPMAIF_MODEM_MEMORY;

typedef struct {
  uint64_t PitAddress;
  uint32_t PitEntries;
  uint64_t RequestBatAddress;
  uint32_t RequestBatEntries;
  uint32_t RequestBatPostedEntries;
  uint64_t FragmentBatAddress;
  uint32_t FragmentBatEntries;
  uint32_t FragmentBatPostedEntries;
  uint64_t TxDrbAddress[MTK_DPMAIF_HW_TX_QUEUES];
  uint32_t TxDrbEntries[MTK_DPMAIF_HW_TX_QUEUES];
  uint8_t FragmentEnabled;
} MTK_DPMAIF_QUEUE_CONFIG;

/* Build only the source-defined RX PIT/BAT and TX DRB queue programming.
 * Clock/power, INFRA protection, SRAM clear/remap, interrupt setup, BAT buffer
 * posting and final HW-init notification are separate prerequisite stages. */
MTK_DPMAIF_RING_STATUS MtkDpmaifBuildQueueInitPlan(
  const MTK_DPMAIF_QUEUE_CONFIG *Config,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

/* Apply a validated plan through caller-owned MMIO callbacks. The caller must
 * provide a bounded PollStep appropriate for its execution level. */
MTK_DPMAIF_HW_EXEC_STATUS MtkDpmaifApplyQueueInitPlan(
  const MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCount,
  const MTK_DPMAIF_HW_IO *Io
  );

MTK_DPMAIF_HW_EXEC_STATUS MtkDpmaifApplyQueueInitPlanDiag(
  const MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCount,
  const MTK_DPMAIF_HW_IO *Io,
  MTK_DPMAIF_HW_EXEC_DIAG *Diag
  );

/* Source-locked pre-queue stage. The eight remap registers cover up to
 * 768 MiB in 32 MiB banks; only banks inside the reserved MD_SYS1 range enable. */
MTK_DPMAIF_RING_STATUS MtkDpmaifBuildCommonInitPlan(
  const MTK_DPMAIF_MODEM_MEMORY *Memory,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

MTK_DPMAIF_RING_STATUS MtkDpmaifBuildInterruptInitPlan(
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

MTK_DPMAIF_RING_STATUS MtkDpmaifBuildBatStartPlan(
  const MTK_DPMAIF_QUEUE_CONFIG *Config,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

MTK_DPMAIF_RING_STATUS MtkDpmaifBuildInitDonePlan(
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

/* Concatenate common, interrupt, queue, posted-BAT credit/enable, and final
 * init-done stages in the stock order; output stays unchanged on failure. */
MTK_DPMAIF_RING_STATUS MtkDpmaifBuildStartupPlan(
  const MTK_DPMAIF_MODEM_MEMORY *Memory,
  const MTK_DPMAIF_QUEUE_CONFIG *QueueConfig,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

/*
 * DPMAIF v1. The tablet stock DT (mt6789-modem.dtsi) sets
 * mediatek,dpmaif_ver = <1>, so ccci_hif_dpmaif_comm.c binds
 * ccci_hif_dpmaif_v1.c, dpmaif_drv_v1.c and dpmaif_reg_v1.h (MT6297 is
 * undefined there). The v3 plans above do not describe this hardware.
 * v1 operations address the four HANA6797 pages: region 0 is ao_ul
 * (0x10014000; ao_dl is +0x400), region 1 is pd_ul (0x1022d000; pd_dl is
 * +0x100, pd_misc is +0x400), region 2 is pd_md_misc and region 3 pd_sram.
 */
#define MTK_DPMAIF_V1_PIT_ENTRY_BYTES 12U
#define MTK_DPMAIF_V1_BAT_ENTRY_BYTES 8U
#define MTK_DPMAIF_V1_DRB_ENTRY_BYTES 8U
#define MTK_DPMAIF_V1_PIT_ENTRIES 2048U   /* DPMAIF_DL_PIT_ENTRY_SIZE */
#define MTK_DPMAIF_V1_BAT_ENTRIES 1024U   /* DPMAIF_DL_BAT_ENTRY_SIZE */
#define MTK_DPMAIF_V1_DRB_ENTRIES 2048U   /* DPMAIF_UL_DRB_ENTRY_SIZE */
/* ccci_common_config.h with HW_FRG_FEATURE_ENABLE: 128*13 and 128*15. */
#define MTK_DPMAIF_V1_PKT_BUFFER_BYTES 1664U
#define MTK_DPMAIF_V1_FRG_BUFFER_BYTES 1920U
#define MTK_DPMAIF_V1_UL_INTR_ENABLE 0x000fff0fU /* AP_UL_L2INTR_En_Msk */
#define MTK_DPMAIF_V1_DL_INTR_ENABLE 0x00000043U /* AP_DL_L2INTR_En_Msk */
#define MTK_DPMAIF_V1_UL_QDONE_MASK 0x0000000fU
#define MTK_DPMAIF_V1_DL_QDONE_MASK 0x00000001U
/* An exclusive level line with nothing pending this many times in a row is
 * masked at the device instead of being allowed to storm. */
#define MTK_DPMAIF_V1_EMPTY_IRQ_LIMIT 32U

/* Clock evidence, read only: INFRACFG_AO (0x10001000) MODULE_SW_CG_3_STA
 * bit 26 is CLK_IFRAO_DPMAIF_MAIN (setclr gate, set = gated) and
 * TOPCKGEN (0x10000000) CLK_CFG_13 bit 31 is the dpmaif_main_sel PDN bit. */
#define MTK_DPMAIF_V1_INFRA_CG3_STA 0x0c8U
#define MTK_DPMAIF_V1_INFRA_DPMAIF_CG (1U << 26)
#define MTK_DPMAIF_V1_TOP_CLK_CFG_13 0x0e0U
#define MTK_DPMAIF_V1_TOP_DPMAIF_PDN (1U << 31)
/* dpmaif_late_init wakeup routing: INFRA_DPMAIF_CTRL_REG, IP busy bit 12
 * set and MD-to-AP wakeup bit 13 clear. */
#define MTK_DPMAIF_V1_INFRA_DPMAIF_CTRL 0xc00U

typedef struct {
  uint32_t UlStatus;     /* unmasked UL L2 status written back (acked) */
  uint32_t DlStatus;     /* unmasked DL L2 status written back (acked) */
  uint32_t IpBusy;       /* AP IP-busy value written back */
  uint8_t TxDoneQueues;  /* UL queue-done sources masked by the stock ISR */
  uint8_t RxDone;        /* DL queue-done source masked by the stock ISR */
  uint8_t Claimed;       /* some unmasked source or IP busy was pending */
  uint8_t Masked;        /* empty-interrupt guard masked every source */
} MTK_DPMAIF_V1_ISR_RESULT;

typedef struct {
  uint32_t EmptyRun;
  uint8_t Faulted;
} MTK_DPMAIF_V1_IRQ_STATE;

/* drv1_dpmaif_intr_hw_init (non-MT6297). */
MTK_DPMAIF_RING_STATUS MtkDpmaifV1BuildInterruptInitPlan(
  MTK_DPMAIF_HW_OP *Operations, size_t OperationCapacity,
  size_t *OperationCount);
/* dpmaif_rx_hw_init for rxq 0 with HW_FRG_FEATURE_ENABLE and
 * HW_CHECK_SUM_ENABLE; BAT queues stay disabled. */
MTK_DPMAIF_RING_STATUS MtkDpmaifV1BuildRxInitPlan(
  const MTK_DPMAIF_QUEUE_CONFIG *Config, MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity, size_t *OperationCount);
/* dpmaif_start BAT_CNT_BURST_UPDATE path: add frag then request BAT
 * counts, then enable the frag and request BAT queues. */
MTK_DPMAIF_RING_STATUS MtkDpmaifV1BuildBatStartPlan(
  const MTK_DPMAIF_QUEUE_CONFIG *Config, MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity, size_t *OperationCount);
/* dpmaif_tx_hw_init for the four DPMAIF_TXQ_NUM queues. */
MTK_DPMAIF_RING_STATUS MtkDpmaifV1BuildTxInitPlan(
  const MTK_DPMAIF_QUEUE_CONFIG *Config, MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity, size_t *OperationCount);
/* dpmaif_start order: interrupt init, RX init, BAT start, TX init. The
 * caller posts the BAT tables first and enables the IRQ line afterwards. */
MTK_DPMAIF_RING_STATUS MtkDpmaifV1BuildStartupPlan(
  const MTK_DPMAIF_QUEUE_CONFIG *Config, MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity, size_t *OperationCount);
/* Mask every L2 source and IP busy, then dpmaif_stop_hw: UL arbitration
 * off and UL idle, DL request/frag BAT off and DL idle. The stock INFRA
 * reset that follows is not part of this plan (INFRACFG_AO is not ours). */
MTK_DPMAIF_RING_STATUS MtkDpmaifV1BuildStopPlan(
  MTK_DPMAIF_HW_OP *Operations, size_t OperationCapacity,
  size_t *OperationCount);

/* dpmaif_isr -> dpmaif_irq_cb register sequence (no polling, DIRQL safe).
 * With State, an unclaimed interrupt counts toward the empty guard. */
MTK_DPMAIF_HW_EXEC_STATUS MtkDpmaifV1ServiceInterrupt(
  const MTK_DPMAIF_HW_IO *Io, MTK_DPMAIF_V1_IRQ_STATE *State,
  MTK_DPMAIF_V1_ISR_RESULT *Result);
/* Mask==nonzero: drv1 mask writes (UL_L2TISR0, DL_L2TIMSR0, AO DL mask).
 * Mask==0: drv1 unmask writes (UL_L2TICR0, DL_L2TIMCR0, AO DL mask). */
MTK_DPMAIF_HW_EXEC_STATUS MtkDpmaifV1SetInterruptMask(
  const MTK_DPMAIF_HW_IO *Io, uint32_t UlBits, uint32_t DlBits, int Mask);
MTK_DPMAIF_HW_EXEC_STATUS MtkDpmaifV1MaskAll(const MTK_DPMAIF_HW_IO *Io);
int MtkDpmaifV1ClockReady(uint32_t InfraCg3Status, uint32_t TopClkCfg13);
int MtkDpmaifV1WakeupRoutingIsStock(uint32_t InfraDpmaifCtrl);

#endif
