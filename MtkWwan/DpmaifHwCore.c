/* SPDX-License-Identifier: GPL-2.0-only */
/* DPMAIF v1 register plans: the MT6789 stock DT has mediatek,dpmaif_ver = <1>. */
#include "DpmaifHwCore.h"
#include "DpmaifDma.h"
#include <string.h>

static int
Append (
  MTK_DPMAIF_HW_OP *Plan,
  size_t *Count,
  uint8_t Region,
  uint8_t Kind,
  uint32_t Offset,
  uint32_t Mask,
  uint32_t Value,
  uint32_t PollLimit
  )
{
  MTK_DPMAIF_HW_OP *Op;
  if (*Count >= MTK_DPMAIF_HW_MAX_PLAN_OPS) {
    return 0;
  }
  Op = &Plan[(*Count)++];
  Op->Region = Region;
  Op->Kind = Kind;
  Op->Reserved = 0U;
  Op->Offset = Offset;
  Op->Mask = Mask;
  Op->Value = Value;
  Op->PollLimit = PollLimit;
  return 1;
}

#define PUSH_WRITE(R,O,V)   do { if (!Append(Plan,&Count,(R),MtkDpmaifHwWrite,(O),UINT32_MAX,(V),0U))     return MtkDpmaifRingNoSpace; } while (0)
#define PUSH_UPDATE(R,O,M,V)   do { if (!Append(Plan,&Count,(R),MtkDpmaifHwUpdate,(O),(M),(V),0U))     return MtkDpmaifRingNoSpace; } while (0)
#define PUSH_POLL_CLEAR(R,O,M)   do { if (!Append(Plan,&Count,(R),MtkDpmaifHwPollClear,(O),(M),0U,        MTK_DPMAIF_HW_POLL_LIMIT)) return MtkDpmaifRingNoSpace; } while (0)

static int
ValidOperation (
  const MTK_DPMAIF_HW_OP *Op,
  int *HasPoll
  )
{
  if (Op == NULL || Op->Reserved != 0U ||
      Op->Region > MtkDpmaifHwRegionPdSram ||
      Op->Offset > 0xffcU || (Op->Offset & 3U) != 0U) {
    return 0;
  }

  switch (Op->Kind) {
  case MtkDpmaifHwWrite:
    return Op->Mask == UINT32_MAX && Op->PollLimit == 0U;
  case MtkDpmaifHwUpdate:
    return Op->Mask != 0U && (Op->Value & ~Op->Mask) == 0U &&
        Op->PollLimit == 0U;
  case MtkDpmaifHwPollClear:
    if (Op->Mask == 0U || Op->Value != 0U || Op->PollLimit == 0U ||
        Op->PollLimit > MTK_DPMAIF_HW_POLL_LIMIT) {
      return 0;
    }
    *HasPoll = 1;
    return 1;
  case MtkDpmaifHwPollMaskedNotEqual:
  case MtkDpmaifHwPollMaskedEqual:
    if (Op->Mask == 0U || (Op->Value & ~Op->Mask) != 0U ||
        Op->PollLimit == 0U ||
        Op->PollLimit > MTK_DPMAIF_HW_POLL_LIMIT) {
      return 0;
    }
    *HasPoll = 1;
    return 1;
  default:
    return 0;
  }
}

MTK_DPMAIF_HW_EXEC_STATUS
MtkDpmaifApplyQueueInitPlanDiag (
  const MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCount,
  const MTK_DPMAIF_HW_IO *Io,
  MTK_DPMAIF_HW_EXEC_DIAG *Diag
  )
{
  size_t Index;
  int HasPoll = 0;
  if (Diag != NULL) memset(Diag, 0, sizeof(*Diag));

  if (Operations == NULL || OperationCount == 0U ||
      OperationCount > MTK_DPMAIF_HW_MAX_PLAN_OPS ||
      Io == NULL || Io->Read32 == NULL || Io->Write32 == NULL) {
    return MtkDpmaifHwExecInvalid;
  }
  for (Index = 0U; Index < OperationCount; ++Index) {
    if (!ValidOperation(&Operations[Index], &HasPoll)) {
      if (Diag != NULL) Diag->Index = (uint32_t)Index + 1U;
      return MtkDpmaifHwExecInvalid;
    }
  }
  if (HasPoll && Io->PollStep == NULL) {
    return MtkDpmaifHwExecInvalid;
  }

  for (Index = 0U; Index < OperationCount; ++Index) {
    const MTK_DPMAIF_HW_OP *Op = &Operations[Index];
    uint32_t Value;
    if (Diag != NULL) {
      *Diag = (MTK_DPMAIF_HW_EXEC_DIAG){.Index = (uint32_t)Index + 1U};
    }

    if (Op->Kind == MtkDpmaifHwWrite) {
      if (!Io->Write32(Io->Context, Op->Region, Op->Offset, Op->Value)) {
        return MtkDpmaifHwExecIoError;
      }
    } else if (Op->Kind == MtkDpmaifHwUpdate) {
      if (!Io->Read32(Io->Context, Op->Region, Op->Offset, &Value))
        return MtkDpmaifHwExecIoError;
      if (Diag != NULL) {
        Diag->LastValue = Value;
        Diag->LastValueValid = 1;
      }
      if (!Io->Write32(Io->Context, Op->Region, Op->Offset,
                       (Value & ~Op->Mask) | (Op->Value & Op->Mask))) {
        return MtkDpmaifHwExecIoError;
      }
    } else {
      uint32_t Attempt;
      for (Attempt = 0U; Attempt < Op->PollLimit; ++Attempt) {
        int Satisfied;
        if (!Io->Read32(Io->Context, Op->Region, Op->Offset, &Value)) {
          return MtkDpmaifHwExecIoError;
        }
        if (Diag != NULL) {
          Diag->LastValue = Value;
          Diag->LastValueValid = 1;
        }
        if (Op->Kind == MtkDpmaifHwPollClear) {
          Satisfied = ((Value & Op->Mask) == 0U);
        } else if (Op->Kind == MtkDpmaifHwPollMaskedEqual) {
          Satisfied = ((Value & Op->Mask) == (Op->Value & Op->Mask));
        } else {
          Satisfied = ((Value & Op->Mask) != (Op->Value & Op->Mask));
        }
        if (Satisfied) {
          break;
        }
        if (Attempt + 1U == Op->PollLimit) {
          return MtkDpmaifHwExecTimeout;
        }
        if (!Io->PollStep(Io->Context)) {
          return MtkDpmaifHwExecCancelled;
        }
      }
    }
  }
  return MtkDpmaifHwExecSuccess;
}

MTK_DPMAIF_HW_EXEC_STATUS
MtkDpmaifApplyQueueInitPlan (
  const MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCount,
  const MTK_DPMAIF_HW_IO *Io
  )
{
  return MtkDpmaifApplyQueueInitPlanDiag(Operations, OperationCount, Io, NULL);
}

/*
 * DPMAIF v1, from ccci_hif_dpmaif_v1.c (dpmaif_start, dpmaif_rx_hw_init,
 * dpmaif_tx_hw_init, dpmaif_stop_hw, dpmaif_irq_cb) and dpmaif_drv_v1.c
 * (drv1_* helpers) with dpmaif_reg_v1.h offsets. The tablet build defines
 * HW_FRG_FEATURE_ENABLE and HW_CHECK_SUM_ENABLE (ccci_common_config.h) and
 * BAT_CNT_BURST_UPDATE (no _E1_SB_SW_WORKAROUND_); MT6297 is undefined.
 */
#define V1_DMA_ALIGN 64U
#define V1_AO_DL 0x400U          /* ao_dl = reg[1] 0x10014400, page 0 */
#define V1_PD_DL 0x100U          /* pd_dl = reg[3] 0x1022d100, page 1 */
#define V1_PD_MISC 0x400U        /* pd_misc = reg[4] 0x1022d400, page 1 */
#define V1_AO_DL_PKTINFO_CON0 (V1_AO_DL + 0x000U)
#define V1_AO_DL_PKTINFO_CON1 (V1_AO_DL + 0x004U)
#define V1_AO_DL_PKTINFO_CON2 (V1_AO_DL + 0x008U)
#define V1_AO_DL_RDY_CHK_THRES (V1_AO_DL + 0x00cU)
#define V1_AO_DL_RDY_CHK_FRG_THRES (V1_AO_DL + 0x030U)
#define V1_PD_UL_CHNL_ARB0 0x010U
#define V1_PD_UL_CHNL0_CON0 0x020U
#define V1_PD_UL_CHNL0_CON1 0x024U
#define V1_PD_UL_DBG_STA2 0x088U
#define V1_PD_DL_BAT_INIT (V1_PD_DL + 0x000U)
#define V1_PD_DL_BAT_ADD (V1_PD_DL + 0x004U)
#define V1_PD_DL_BAT_INIT_CON0 (V1_PD_DL + 0x008U)
#define V1_PD_DL_BAT_INIT_CON1 (V1_PD_DL + 0x00cU)
#define V1_PD_DL_PIT_INIT (V1_PD_DL + 0x020U)
#define V1_PD_DL_PIT_INIT_CON0 (V1_PD_DL + 0x028U)
#define V1_PD_DL_PIT_INIT_CON1 (V1_PD_DL + 0x02cU)
#define V1_PD_DL_PIT_INIT_CON3 (V1_PD_DL + 0x034U)
#define V1_PD_DL_DBG_STA1 (V1_PD_DL + 0x0b4U)
#define V1_UL_L2TISAR0 (V1_PD_MISC + 0x000U)
#define V1_UL_L2TIMR0 (V1_PD_MISC + 0x004U)
#define V1_UL_L2TICR0 (V1_PD_MISC + 0x008U)
#define V1_UL_L2TISR0 (V1_PD_MISC + 0x00cU)
#define V1_DL_L2TISAR0 (V1_PD_MISC + 0x050U)
#define V1_DL_L2TIMR0 (V1_PD_MISC + 0x054U)
#define V1_DL_L2TIMCR0 (V1_PD_MISC + 0x058U)
#define V1_DL_L2TIMSR0 (V1_PD_MISC + 0x05cU)
#define V1_AP_IP_BUSY (V1_PD_MISC + 0x060U)
#define V1_AP_DLUL_IP_BUSY_MASK (V1_PD_MISC + 0x064U)

#define R_AO ((uint8_t)MtkDpmaifHwRegionAoUl)
#define R_PD ((uint8_t)MtkDpmaifHwRegionPdUl)

#define V1_NOT_READY 0x80000000U         /* *_INIT/ADD_NOT_READY */
#define V1_INIT_ALLSET 0x80000001U       /* INIT_EN | INIT_ALLSET */
#define V1_FRG_INIT_ALLSET 0x80010001U   /* + DPMAIF_DL_BAT_FRG_INIT */
#define V1_INIT_ENABLE_ONLY 0x80000000U  /* INIT_EN | ONLY_ENABLE_BIT */
#define V1_FRG_INIT_ENABLE_ONLY 0x80010000U
#define V1_ADD_UPDATE 0x80000000U
#define V1_BAT_FRG_ADD 0x00010000U
#define V1_BAT_EN 0x00010000U
#define V1_SIZE_MASK 0x0000ffffU         /* PIT/BAT/DRB size masks */
#define V1_ADDRH_MASK 0xff000000U
#define V1_DL_ISR_MASK 0x0000007fU       /* DPMAIF_AO_DL_ISR_MSK */
#define V1_UL_IDLE_MASK (0x3fU << 26)    /* DPMAIF_PD_UL_DBG_STA2 [31:26] */
#define V1_UL_IDLE_VALUE (0x01U << 26)
#define V1_DL_IDLE (1U << 25)            /* DPMAIF_DL_IDLE_STS */
#define V1_HW_BAT_REMAIN 64U
#define V1_HW_MTU (3U * 1024U + 8U)
#define V1_HW_CHK_PIT 6U
#define V1_HW_CHK_BAT 3U
#define V1_HW_CHK_FRG 3U

#define PUSH_POLL_EQUAL(R,O,M,V) do { if (!Append(Plan,&Count,(R),MtkDpmaifHwPollMaskedEqual,(O),(M),(V),MTK_DPMAIF_HW_POLL_LIMIT)) return MtkDpmaifRingNoSpace; } while (0)
#define PUSH_POLL_NOT_EQUAL(R,O,M,V) do { if (!Append(Plan,&Count,(R),MtkDpmaifHwPollMaskedNotEqual,(O),(M),(V),MTK_DPMAIF_HW_POLL_LIMIT)) return MtkDpmaifRingNoSpace; } while (0)

static int
ValidV1Table (
  uint64_t Address,
  uint32_t Entries,
  uint32_t EntryBytes,
  uint32_t MaxEntries
  )
{
  if (Entries < 2U || Entries > MaxEntries ||
      (Address & (V1_DMA_ALIGN - 1U)) != 0U) {
    return 0;
  }
  return MtkDpmaifDmaRangeValid(Address, (uint64_t)Entries * EntryBytes);
}

static int
ValidV1Config (
  const MTK_DPMAIF_QUEUE_CONFIG *Config
  )
{
  size_t Index;

  /* The stock v1 build always enables the fragment BAT. */
  if (Config == NULL || Config->FragmentEnabled != 1U ||
      !ValidV1Table(Config->PitAddress, Config->PitEntries,
          MTK_DPMAIF_V1_PIT_ENTRY_BYTES, V1_SIZE_MASK) ||
      !ValidV1Table(Config->RequestBatAddress, Config->RequestBatEntries,
          MTK_DPMAIF_V1_BAT_ENTRY_BYTES, V1_SIZE_MASK) ||
      !ValidV1Table(Config->FragmentBatAddress, Config->FragmentBatEntries,
          MTK_DPMAIF_V1_BAT_ENTRY_BYTES, V1_SIZE_MASK)) {
    return 0;
  }
  for (Index = 0U; Index < MTK_DPMAIF_HW_TX_QUEUES; ++Index) {
    /* drv1_dpmaif_ul_update_drb_size programs bytes / 4 in 16 bits. */
    if (!ValidV1Table(Config->TxDrbAddress[Index], Config->TxDrbEntries[Index],
            MTK_DPMAIF_V1_DRB_ENTRY_BYTES, V1_SIZE_MASK / 2U)) {
      return 0;
    }
  }
  return 1;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifV1BuildInterruptInitPlan (
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  const uint32_t Ul = MTK_DPMAIF_V1_UL_INTR_ENABLE;
  const uint32_t Dl = MTK_DPMAIF_V1_DL_INTR_ENABLE;

  if (Operations == NULL || OperationCount == NULL) {
    return MtkDpmaifRingInvalid;
  }
  /* UL: clear dummy status, unmask the enable set, mask the rest, then
   * wait until the mask register no longer shows every enable bit set. */
  PUSH_WRITE(R_PD, V1_UL_L2TISAR0, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_UL_L2TICR0, Ul);
  PUSH_WRITE(R_PD, V1_UL_L2TISR0, ~Ul);
  PUSH_POLL_NOT_EQUAL(R_PD, V1_UL_L2TIMR0, Ul, Ul);
  /* DL: same, plus the AO copy of the DL mask (set_dl_interrupt_mask). */
  PUSH_WRITE(R_PD, V1_DL_L2TISAR0, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_DL_L2TIMCR0, Dl);
  PUSH_WRITE(R_PD, V1_DL_L2TIMSR0, ~Dl);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, V1_DL_ISR_MASK,
      ~Dl & V1_DL_ISR_MASK);
  PUSH_POLL_NOT_EQUAL(R_PD, V1_DL_L2TIMR0, Dl, Dl);
  /* AP IP busy: clear dummy status, unmask. */
  PUSH_WRITE(R_PD, V1_AP_IP_BUSY, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_AP_DLUL_IP_BUSY_MASK, 0U);

  if (Count > OperationCapacity) {
    return MtkDpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifV1BuildRxInitPlan (
  const MTK_DPMAIF_QUEUE_CONFIG *Config,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;

  if (Operations == NULL || OperationCount == NULL || !ValidV1Config(Config)) {
    return MtkDpmaifRingInvalid;
  }
  /* Match dpmaif_rxq_hw_init: common RX settings, then PIT init. */
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON0, 0x0000ff00U,
      ((V1_HW_BAT_REMAIN / 16U) << 8) & 0x0000ff00U);
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON0, 0xffff0000U, 1U << 16);
  /* DPMAIF_HW_PKT_ALIGN 64: enable bit 23, mode 0 in bit 22. */
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, 0x00c00000U, 0x00800000U);
  PUSH_WRITE(R_AO, V1_AO_DL_PKTINFO_CON1, V1_HW_MTU);
  /* ccci_drv1_dl_set_pit_chknum, then ccci_drv_dl_pit_init_done. */
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON2, 0xff000000U, V1_HW_CHK_PIT << 24);
  PUSH_WRITE(R_PD, V1_PD_DL_PIT_INIT_CON0, (uint32_t)Config->PitAddress);
  PUSH_UPDATE(R_PD, V1_PD_DL_PIT_INIT_CON1, V1_ADDRH_MASK,
      (uint32_t)((Config->PitAddress >> 8) & V1_ADDRH_MASK));
  PUSH_UPDATE(R_PD, V1_PD_DL_PIT_INIT_CON1, V1_SIZE_MASK,
      Config->PitEntries & V1_SIZE_MASK);
  PUSH_UPDATE(R_PD, V1_PD_DL_PIT_INIT_CON3, 1U, 1U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_PIT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_PIT_INIT, V1_INIT_ALLSET);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_PIT_INIT, V1_NOT_READY);

  /* Match dpmaif_bat_hw_init: request BAT follows PIT initialization. */
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON2, 0x0001ff00U,
      ((MTK_DPMAIF_V1_PKT_BUFFER_BYTES / 128U) << 8) & 0x0001ff00U);
  PUSH_UPDATE(R_AO, V1_AO_DL_PKTINFO_CON2, 0x000000ffU, 0U);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, 0x003f0000U, V1_HW_CHK_BAT << 16);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT_CON0, (uint32_t)Config->RequestBatAddress);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_ADDRH_MASK,
      (uint32_t)((Config->RequestBatAddress >> 8) & V1_ADDRH_MASK));
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_SIZE_MASK,
      Config->RequestBatEntries & V1_SIZE_MASK);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_INIT_ALLSET);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);

  /* HW_FRG_FEATURE_ENABLE: fragment BAT. */
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_FRG_THRES, 1U << 28, 1U << 28);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_FRG_THRES, 0x0000ff00U,
      ((MTK_DPMAIF_V1_FRG_BUFFER_BYTES / 128U) << 8) & 0x0000ff00U);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_FRG_THRES, 0x000000ffU, V1_HW_CHK_FRG);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT_CON0,
      (uint32_t)Config->FragmentBatAddress);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_ADDRH_MASK,
      (uint32_t)((Config->FragmentBatAddress >> 8) & V1_ADDRH_MASK));
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_SIZE_MASK,
      Config->FragmentBatEntries & V1_SIZE_MASK);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_FRG_INIT_ALLSET);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  /* HW_CHECK_SUM_ENABLE. */
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, 0x80000000U, 0x80000000U);

  if (Count > OperationCapacity) {
    return MtkDpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifV1BuildBatStartPlan (
  const MTK_DPMAIF_QUEUE_CONFIG *Config,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;

  if (Operations == NULL || OperationCount == NULL || !ValidV1Config(Config) ||
      Config->RequestBatPostedEntries != Config->RequestBatEntries - 1U ||
      Config->FragmentBatPostedEntries != Config->FragmentBatEntries - 1U) {
    return MtkDpmaifRingInvalid;
  }
  /* drv1_dpmaif_dl_add_frg_bat_cnt(bat_frag.bat_size_cnt - 1). */
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_ADD, V1_ADD_UPDATE | V1_BAT_FRG_ADD |
      (Config->FragmentBatPostedEntries & V1_SIZE_MASK));
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  /* drv1_dpmaif_dl_add_bat_cnt(bat_req.bat_size_cnt - 1). */
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_ADD, V1_ADD_UPDATE |
      (Config->RequestBatPostedEntries & V1_SIZE_MASK));
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_ADD, V1_NOT_READY);
  /* drv1_dpmaif_dl_all_frg_queue_en(true). */
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, V1_BAT_EN);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_FRG_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  /* drv1_dpmaif_dl_all_queue_en(true). */
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, V1_BAT_EN);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);

  if (Count > OperationCapacity) {
    return MtkDpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifV1BuildTxInitPlan (
  const MTK_DPMAIF_QUEUE_CONFIG *Config,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t Index;

  if (Operations == NULL || OperationCount == NULL || !ValidV1Config(Config)) {
    return MtkDpmaifRingInvalid;
  }
  for (Index = 0U; Index < MTK_DPMAIF_HW_TX_QUEUES; ++Index) {
    uint32_t Stride = (uint32_t)Index * 0x10U;
    uint64_t Base = Config->TxDrbAddress[Index];
    uint32_t Words = Config->TxDrbEntries[Index] *
        MTK_DPMAIF_V1_DRB_ENTRY_BYTES / 4U;
    /* drv1_dpmaif_ul_update_drb_size, update_drb_base_addr, rdy_en, arb_en. */
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL0_CON1 + Stride, V1_SIZE_MASK,
        Words & V1_SIZE_MASK);
    PUSH_WRITE(R_PD, V1_PD_UL_CHNL0_CON0 + Stride, (uint32_t)Base);
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL0_CON1 + Stride, V1_ADDRH_MASK,
        (uint32_t)(((Base >> 32) << 24) & V1_ADDRH_MASK));
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL_ARB0, 1U << Index, 1U << Index);
    PUSH_UPDATE(R_PD, V1_PD_UL_CHNL_ARB0, 1U << (Index + 8U),
        1U << (Index + 8U));
  }
  if (Count > OperationCapacity) {
    return MtkDpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifV1BuildStartupPlan (
  const MTK_DPMAIF_QUEUE_CONFIG *Config,
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;
  size_t StageCount = 0U;
  MTK_DPMAIF_RING_STATUS Status;

  if (Config == NULL || Operations == NULL || OperationCount == NULL) {
    return MtkDpmaifRingInvalid;
  }
  Status = MtkDpmaifV1BuildInterruptInitPlan(Plan + Count,
      MTK_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != MtkDpmaifRingSuccess) return Status;
  Count += StageCount;
  Status = MtkDpmaifV1BuildRxInitPlan(Config, Plan + Count,
      MTK_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != MtkDpmaifRingSuccess) return Status;
  Count += StageCount;
  Status = MtkDpmaifV1BuildBatStartPlan(Config, Plan + Count,
      MTK_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != MtkDpmaifRingSuccess) return Status;
  Count += StageCount;
  Status = MtkDpmaifV1BuildTxInitPlan(Config, Plan + Count,
      MTK_DPMAIF_HW_MAX_PLAN_OPS - Count, &StageCount);
  if (Status != MtkDpmaifRingSuccess) return Status;
  Count += StageCount;
  if (Count > OperationCapacity) {
    return MtkDpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return MtkDpmaifRingSuccess;
}

MTK_DPMAIF_RING_STATUS
MtkDpmaifV1BuildStopPlan (
  MTK_DPMAIF_HW_OP *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  )
{
  MTK_DPMAIF_HW_OP Plan[MTK_DPMAIF_HW_MAX_PLAN_OPS];
  size_t Count = 0U;

  if (Operations == NULL || OperationCount == NULL) {
    return MtkDpmaifRingInvalid;
  }
  /* Quiet every source first (drv1 mask registers), IP busy included. */
  PUSH_WRITE(R_PD, V1_UL_L2TISR0, UINT32_MAX);
  PUSH_WRITE(R_PD, V1_DL_L2TIMSR0, UINT32_MAX);
  PUSH_UPDATE(R_AO, V1_AO_DL_RDY_CHK_THRES, V1_DL_ISR_MASK, V1_DL_ISR_MASK);
  PUSH_WRITE(R_PD, V1_AP_DLUL_IP_BUSY_MASK, UINT32_MAX);
  /* dpmaif_stop_hw: drv1_dpmaif_ul_all_queue_en(false) until UL idle. */
  PUSH_UPDATE(R_PD, V1_PD_UL_CHNL_ARB0, 0x00000f00U, 0U);
  PUSH_POLL_EQUAL(R_PD, V1_PD_UL_DBG_STA2, V1_UL_IDLE_MASK, V1_UL_IDLE_VALUE);
  /* drv1_dpmaif_dl_all_queue_en(false), frag queue too, until DL idle. */
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_UPDATE(R_PD, V1_PD_DL_BAT_INIT_CON1, V1_BAT_EN, 0U);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_WRITE(R_PD, V1_PD_DL_BAT_INIT, V1_FRG_INIT_ENABLE_ONLY);
  PUSH_POLL_CLEAR(R_PD, V1_PD_DL_BAT_INIT, V1_NOT_READY);
  PUSH_POLL_EQUAL(R_PD, V1_PD_DL_DBG_STA1, V1_DL_IDLE, V1_DL_IDLE);

  if (Count > OperationCapacity) {
    return MtkDpmaifRingNoSpace;
  }
  memcpy(Operations, Plan, Count * sizeof(Plan[0]));
  *OperationCount = Count;
  return MtkDpmaifRingSuccess;
}

#define IO_READ(R,O,V) do { if (!Io->Read32(Io->Context,(R),(O),(V))) return MtkDpmaifHwExecIoError; } while (0)
#define IO_WRITE(R,O,V) do { if (!Io->Write32(Io->Context,(R),(O),(V))) return MtkDpmaifHwExecIoError; } while (0)

MTK_DPMAIF_HW_EXEC_STATUS
MtkDpmaifV1AckRxDone(const MTK_DPMAIF_HW_IO *Io)
{
  uint32_t Pending;
  if (!Io || !Io->Read32 || !Io->Write32) return MtkDpmaifHwExecInvalid;
  IO_READ(R_PD, V1_DL_L2TISAR0, &Pending);
  if (Pending & MTK_DPMAIF_V1_DL_QDONE_MASK)
    IO_WRITE(R_PD, V1_DL_L2TISAR0, MTK_DPMAIF_V1_DL_QDONE_MASK);
  return MtkDpmaifHwExecSuccess;
}

static MTK_DPMAIF_HW_EXEC_STATUS
ClearIpBusy(const MTK_DPMAIF_HW_IO *Io, uint32_t *Busy)
{
  uint32_t Value;
  IO_READ(R_PD, V1_AP_IP_BUSY, Busy);
  if (*Busy) {
    IO_READ(R_PD, V1_AP_IP_BUSY, &Value);
    IO_WRITE(R_PD, V1_AP_IP_BUSY, Value);
  }
  return MtkDpmaifHwExecSuccess;
}

static MTK_DPMAIF_HW_EXEC_STATUS
UpdateAoDlMask (
  const MTK_DPMAIF_HW_IO *Io,
  uint32_t Bits,
  int Mask
  )
{
  uint32_t Value;

  /* drv1_dpmaif_set_dl_interrupt_mask on the AO copy of the DL mask. */
  IO_READ(R_AO, V1_AO_DL_RDY_CHK_THRES, &Value);
  Value = Mask ? (Value | (Bits & V1_DL_ISR_MASK)) :
      (Value & ~(Bits & V1_DL_ISR_MASK));
  IO_WRITE(R_AO, V1_AO_DL_RDY_CHK_THRES, Value);
  return MtkDpmaifHwExecSuccess;
}

MTK_DPMAIF_HW_EXEC_STATUS
MtkDpmaifV1SetInterruptMask (
  const MTK_DPMAIF_HW_IO *Io,
  uint32_t UlBits,
  uint32_t DlBits,
  int Mask
  )
{
  if (Io == NULL || Io->Read32 == NULL || Io->Write32 == NULL) {
    return MtkDpmaifHwExecInvalid;
  }
  if (!Mask) {
    UlBits &= MTK_DPMAIF_V1_UL_INTR_ENABLE;
    DlBits &= MTK_DPMAIF_V1_DL_INTR_ENABLE;
  }
  if (UlBits != 0U) {
    IO_WRITE(R_PD, Mask ? V1_UL_L2TISR0 : V1_UL_L2TICR0, UlBits);
  }
  if (DlBits != 0U) {
    if (!Mask && (DlBits & MTK_DPMAIF_V1_DL_QDONE_MASK)) {
      /* dpmaif_rxq_tasklet clears this latch again after collecting
         packets and before re-enabling the queue. */
      uint32_t Busy;
      if (ClearIpBusy(Io, &Busy) != MtkDpmaifHwExecSuccess)
        return MtkDpmaifHwExecIoError;
    }
    IO_WRITE(R_PD, Mask ? V1_DL_L2TIMSR0 : V1_DL_L2TIMCR0, DlBits);
    if ((DlBits & V1_DL_ISR_MASK) != 0U) {
      return UpdateAoDlMask(Io, DlBits, Mask);
    }
  }
  return MtkDpmaifHwExecSuccess;
}

MTK_DPMAIF_HW_EXEC_STATUS
MtkDpmaifV1MaskAll (
  const MTK_DPMAIF_HW_IO *Io
  )
{
  MTK_DPMAIF_HW_EXEC_STATUS Status;

  Status = MtkDpmaifV1SetInterruptMask(Io, UINT32_MAX, UINT32_MAX, 1);
  if (Status != MtkDpmaifHwExecSuccess) {
    return Status;
  }
  IO_WRITE(R_PD, V1_AP_DLUL_IP_BUSY_MASK, UINT32_MAX);
  return MtkDpmaifHwExecSuccess;
}

MTK_DPMAIF_HW_EXEC_STATUS
MtkDpmaifV1ServiceInterrupt (
  const MTK_DPMAIF_HW_IO *Io,
  MTK_DPMAIF_V1_IRQ_STATE *State,
  MTK_DPMAIF_V1_ISR_RESULT *Result
  )
{
  MTK_DPMAIF_V1_ISR_RESULT R;
  uint32_t DlStatus, DlMask, UlStatus, UlMask, Busy, Value, Queue;
  MTK_DPMAIF_HW_EXEC_STATUS Status;

  if (Io == NULL || Io->Read32 == NULL || Io->Write32 == NULL ||
      Result == NULL) {
    return MtkDpmaifHwExecInvalid;
  }
  memset(&R, 0, sizeof(R));
  /* dpmaif_irq_cb: DL status and mask, UL status and mask. */
  IO_READ(R_PD, V1_DL_L2TISAR0, &DlStatus);
  IO_READ(R_PD, V1_DL_L2TIMR0, &DlMask);
  IO_READ(R_PD, V1_UL_L2TISAR0, &UlStatus);
  IO_READ(R_PD, V1_UL_L2TIMR0, &UlMask);
  /* drv1_dpmaif_clear_ip_busy: write the current value back. */
  Status = ClearIpBusy(Io, &Busy);
  if (Status != MtkDpmaifHwExecSuccess) return Status;
  R.IpBusy = Busy;
  if (UlStatus != 0U) {
    UlStatus &= ~UlMask;
    IO_WRITE(R_PD, V1_UL_L2TISAR0, UlStatus);
    R.UlStatus = UlStatus;
    /* dpmaif_irq_tx_done: drv1_dpmaif_mask_ul_que_interrupt per queue. */
    for (Queue = 0U; Queue < MTK_DPMAIF_HW_TX_QUEUES; ++Queue) {
      if ((UlStatus & (1U << Queue)) != 0U) {
        IO_WRITE(R_PD, V1_UL_L2TISR0, 1U << Queue);
        R.TxDoneQueues |= (uint8_t)(1U << Queue);
      }
    }
  }
  if (DlStatus != 0U) {
    DlStatus &= ~DlMask;
    /* dpmaif_irq_rx_lenerr_handler only logs on this build. */
    IO_WRITE(R_PD, V1_DL_L2TISAR0, DlStatus);
    R.DlStatus = DlStatus;
    if ((DlStatus & MTK_DPMAIF_V1_DL_QDONE_MASK) != 0U) {
      /* dpmaif_irq_rx_done: drv1_dpmaif_mask_dl_interrupt. */
      IO_WRITE(R_PD, V1_DL_L2TIMSR0, MTK_DPMAIF_V1_DL_QDONE_MASK);
      Status = UpdateAoDlMask(Io, MTK_DPMAIF_V1_DL_QDONE_MASK, 1);
      if (Status != MtkDpmaifHwExecSuccess) {
        return Status;
      }
      R.RxDone = 1U;
    }
  }
  R.Claimed = (uint8_t)((R.UlStatus | R.DlStatus | R.IpBusy) != 0U);
  if (R.Claimed) {
    /* Read back so the posted acknowledgements reach the block before the
     * interrupt controller sees the end of the interrupt. */
    IO_READ(R_PD, V1_UL_L2TISAR0, &Value);
  }
  if (State != NULL) {
    if (R.Claimed) {
      State->EmptyRun = 0U;
    } else if (State->Faulted == 0U &&
        ++State->EmptyRun >= MTK_DPMAIF_V1_EMPTY_IRQ_LIMIT) {
      Status = MtkDpmaifV1MaskAll(Io);
      if (Status != MtkDpmaifHwExecSuccess) {
        return Status;
      }
      State->Faulted = 1U;
      R.Masked = 1U;
    }
  }
  *Result = R;
  return MtkDpmaifHwExecSuccess;
}

int
MtkDpmaifV1ClockReady (
  uint32_t InfraCg3Status,
  uint32_t TopClkCfg13
  )
{
  return (InfraCg3Status & MTK_DPMAIF_V1_INFRA_DPMAIF_CG) == 0U &&
      (TopClkCfg13 & MTK_DPMAIF_V1_TOP_DPMAIF_PDN) == 0U;
}

int
MtkDpmaifV1WakeupRoutingIsStock (
  uint32_t InfraDpmaifCtrl
  )
{
  return (InfraDpmaifCtrl & (3U << 12)) == (1U << 12);
}
