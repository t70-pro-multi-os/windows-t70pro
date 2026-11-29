/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef T70_CCCI_CCIF_CORE_H
#define T70_CCCI_CCIF_CORE_H

#include <stddef.h>
#include <stdint.h>

#define T70_CCCI_CCIF_CHANNEL_COUNT 24U
#define T70_CCCI_CCIF_MAX_SEND_OPS 2U

typedef enum {
  T70CcciCcifSuccess = 0,
  T70CcciCcifInvalid,
  T70CcciCcifBusy,
  T70CcciCcifNoSpace,
  T70CcciCcifEmpty,
  T70CcciCcifIoError
} T70_CCCI_CCIF_STATUS;

typedef enum {
  T70CcciCcifDataInterrupt = 0,
  T70CcciCcifExceptionInterrupt = 1
} T70_CCCI_CCIF_INTERRUPT_KIND;

typedef struct {
  uint32_t Offset;
  uint32_t Value;
} T70_CCCI_CCIF_WRITE;

typedef struct {
  uint32_t ReceivedChannels;
  uint32_t AckMask;
} T70_CCCI_CCIF_RX;

typedef int (*T70_CCCI_CCIF_READ32)(void *Context,uint32_t Offset,uint32_t *Value);
typedef int (*T70_CCCI_CCIF_WRITE32)(void *Context,uint32_t Offset,uint32_t Value);
typedef struct {
  void *Context;
  T70_CCCI_CCIF_READ32 Read32;
  T70_CCCI_CCIF_WRITE32 Write32;
} T70_CCCI_CCIF_IO;

T70_CCCI_CCIF_STATUS T70CcciCcifBuildSendPlan(
  uint32_t Channel,
  uint32_t BusyRegister,
  T70_CCCI_CCIF_WRITE *Operations,
  size_t OperationCapacity,
  size_t *OperationCount
  );

T70_CCCI_CCIF_STATUS T70CcciCcifDecodeInterrupt(
  uint32_t ReceivedChannels,
  T70_CCCI_CCIF_INTERRUPT_KIND Kind,
  T70_CCCI_CCIF_RX *Result
  );

T70_CCCI_CCIF_STATUS T70CcciCcifSend(
  const T70_CCCI_CCIF_IO *Io,
  uint32_t Channel
  );

T70_CCCI_CCIF_STATUS T70CcciCcifReadAndAcknowledge(
  const T70_CCCI_CCIF_IO *Io,
  T70_CCCI_CCIF_INTERRUPT_KIND Kind,
  T70_CCCI_CCIF_RX *Result
  );

/* Stock DT ccifdriver@10209000: interrupts[0] (SPI 226, GSIV 258) is
 * md_ccif_isr and interrupts[1] (SPI 227, GSIV 259) is md_cd_ccif_isr. Both
 * read the AP block's RCHNUM; irq0 acks bits 0..15, irq1 bits 15..30. */
#define T70_CCCI_CCIF_EMPTY_IRQ_LIMIT 32U
/* INFRACFG_AO MODULE_SW_CG_1_STA (0x094), setclr gates (set = gated):
 * bit 23 CLK_IFRAO_CCIF_AP, bit 26 CLK_IFRAO_CCIF_MD. */
#define T70_CCCI_CCIF_INFRA_CG1_STA 0x094U
#define T70_CCCI_CCIF_INFRA_AP_CG (1U << 23)
#define T70_CCCI_CCIF_INFRA_MD_CG (1U << 26)

typedef struct {
  uint32_t EmptyRun;
  uint8_t Faulted;
} T70_CCCI_CCIF_LINE_STATE;

typedef struct {
  uint32_t ReceivedChannels;
  uint32_t AckMask;
  uint8_t Claimed;
  uint8_t Fallback;  /* only the other line's channels were pending */
  uint8_t Masked;    /* empty guard cleared this line's IRQn_MASK */
} T70_CCCI_CCIF_LINE_RESULT;

/* One interrupt line: stock read/ack, then a posted-write flush read. If the
 * line fired with only the other line's channels pending, those are acked so
 * the level line drops; RCHNUM bits 24..30 (acked by stock md_cd_ccif_isr but
 * outside the 24 decoded channels) are acked the same way with
 * ReceivedChannels zero. With State, a run of empty interrupts clears this
 * line's APCCIF_IRQn_MASK (bit set = routed) instead of storming. */
T70_CCCI_CCIF_STATUS T70CcciCcifServiceLine(
  const T70_CCCI_CCIF_IO *Io,
  T70_CCCI_CCIF_INTERRUPT_KIND Kind,
  T70_CCCI_CCIF_LINE_STATE *State,
  T70_CCCI_CCIF_LINE_RESULT *Result
  );
int T70CcciCcifClocksReady(uint32_t InfraCg1Status);

#endif
