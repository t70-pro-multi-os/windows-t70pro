/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_CCCI_CCIF_CORE_H
#define MTK_CCCI_CCIF_CORE_H

#include <stddef.h>
#include <stdint.h>

#define MTK_CCCI_CCIF_CHANNEL_COUNT 24U
#define MTK_CCCI_CCIF_MAX_SEND_OPS 2U

typedef enum {
  MtkCcciCcifSuccess = 0,
  MtkCcciCcifInvalid,
  MtkCcciCcifBusy,
  MtkCcciCcifNoSpace,
  MtkCcciCcifEmpty,
  MtkCcciCcifIoError
} MTK_CCCI_CCIF_STATUS;

typedef enum {
  MtkCcciCcifDataInterrupt = 0,
  MtkCcciCcifExceptionInterrupt = 1
} MTK_CCCI_CCIF_INTERRUPT_KIND;

typedef struct {
  uint32_t Offset;
  uint32_t Value;
} MTK_CCCI_CCIF_WRITE;

typedef struct {
  uint32_t ReceivedChannels;
  uint32_t AckMask;
} MTK_CCCI_CCIF_RX;

typedef int (*MTK_CCCI_CCIF_READ32)(void *Context,uint32_t Offset,uint32_t *Value);
typedef int (*MTK_CCCI_CCIF_WRITE32)(void *Context,uint32_t Offset,uint32_t Value);
typedef struct {
  void *Context;
  MTK_CCCI_CCIF_READ32 Read32;
  MTK_CCCI_CCIF_WRITE32 Write32;
} MTK_CCCI_CCIF_IO;

MTK_CCCI_CCIF_STATUS MtkCcciCcifBuildSendPlan(
  uint32_t Channel,
  uint32_t BusyRegister,
  MTK_CCCI_CCIF_WRITE *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

MTK_CCCI_CCIF_STATUS MtkCcciCcifDecodeInterrupt(
  uint32_t ReceivedChannels,
  MTK_CCCI_CCIF_INTERRUPT_KIND Kind,
  MTK_CCCI_CCIF_RX *Result
  );

MTK_CCCI_CCIF_STATUS MtkCcciCcifSend(
  const MTK_CCCI_CCIF_IO *Io,
  uint32_t Channel
  );

MTK_CCCI_CCIF_STATUS MtkCcciCcifReadAndAcknowledge(
  const MTK_CCCI_CCIF_IO *Io,
  MTK_CCCI_CCIF_INTERRUPT_KIND Kind,
  MTK_CCCI_CCIF_RX *Result
  );

/* Stock DT ccifdriver@10209000: interrupts[0] (SPI 226, GSIV 258) is
 * md_ccif_isr and interrupts[1] (SPI 227, GSIV 259) is md_cd_ccif_isr. Both
 * read the AP block's RCHNUM; irq0 acks bits 0..15, irq1 bits 15..30. */
#define MTK_CCCI_CCIF_EMPTY_IRQ_LIMIT 32U
/* INFRACFG_AO MODULE_SW_CG_1_STA (0x094), setclr gates (set = gated):
 * bit 23 CLK_IFRAO_CCIF_AP, bit 26 CLK_IFRAO_CCIF_MD. */
#define MTK_CCCI_CCIF_INFRA_CG1_STA 0x094U
#define MTK_CCCI_CCIF_INFRA_AP_CG (1U << 23)
#define MTK_CCCI_CCIF_INFRA_MD_CG (1U << 26)

typedef struct {
  uint32_t EmptyRun;
  uint32_t SavedMask; /* IRQn_MASK before the empty guard cleared it */
  uint8_t Faulted;
} MTK_CCCI_CCIF_LINE_STATE;

typedef struct {
  uint32_t ReceivedChannels;
  uint32_t AckMask;
  uint8_t Claimed;
  uint8_t Fallback;  /* only the other line's channels were pending */
  uint8_t Masked;    /* empty guard cleared this line's IRQn_MASK */
} MTK_CCCI_CCIF_LINE_RESULT;

/* One interrupt line: stock read/ack, then a posted-write flush read. If the
 * line fired with only the other line's channels pending, those are acked so
 * the level line drops; RCHNUM bits 24..30 (acked by stock md_cd_ccif_isr but
 * outside the 24 decoded channels) are acked the same way with
 * ReceivedChannels zero. With State, a run of empty interrupts clears this
 * line's APCCIF_IRQn_MASK (bit set = routed) instead of storming. */
MTK_CCCI_CCIF_STATUS MtkCcciCcifServiceLine(
  const MTK_CCCI_CCIF_IO *Io,
  MTK_CCCI_CCIF_INTERRUPT_KIND Kind,
  MTK_CCCI_CCIF_LINE_STATE *State,
  MTK_CCCI_CCIF_LINE_RESULT *Result
  );
/* Before the lines are serviced again: write back the mask of a line that the
 * empty guard masked, and restart both guards. The INFRA CCIF reset does not
 * do it: it clears busy, channel and interrupt state (ccci_reset_ccif_hw), and
 * no other stock code sets these masks either. */
MTK_CCCI_CCIF_STATUS MtkCcciCcifRestoreLines(
  const MTK_CCCI_CCIF_IO *Io,
  MTK_CCCI_CCIF_LINE_STATE State[2]
  );
int MtkCcciCcifClocksReady(uint32_t InfraCg1Status);

#endif
