/* SPDX-License-Identifier: GPL-2.0-only */
/* Modem exception flow for gen 6295: fsm_md_normal_ee_handler and
 * fsm_ee_message_handler (ccci_fsm_ee.c), then the exception record of
 * mdee_dumper_v3.h. Stock turns the record into an AEE database; here it goes
 * to the driver's registry values. Runs at PASSIVE_LEVEL. */
#ifndef MTK_MD_EXCEPTION_H
#define MTK_MD_EXCEPTION_H
#include <stdint.h>

/* mtk_ccci_common.h control messages. */
#define MTK_MD_EX 4U
#define MTK_MD_DRV_VER_ERROR 5U
#define MTK_MD_EX_REC_OK 6U
#define MTK_MD_EX_PASS 8U
#define MTK_MD_EX_CHK_ID 0x45584350U
#define MTK_MD_EX_REC_OK_CHK_ID 0x45524543U

#define MTK_MD_EE_HANDSHAKE_MS 5000U  /* polling_ready: 500 x 10 ms */
#define MTK_MD_EE_MESSAGE_MS 10000U   /* MD_EX_REC_OK_TIMEOUT, MD_EX_PASS_TIMEOUT */
#define MTK_MD_EE_SRAM_WORDS 18U      /* CCCI_EE_SIZE_CCIF_SRAM */
#define MTK_MD_EE_RECORD_BYTES 2048U  /* MD_HS1_FAIL_DUMP_SIZE */
#define MTK_MD_EE_OVERVIEW_BYTES 388U /* ex_overview_t up to mips_vpe_num */

/* enum CCCI_EE_REASON. */
typedef enum {
  MtkMdEeNone = 0,
  MtkMdEeHs1Timeout = 1,
  MtkMdEeHs2Timeout = 2,
  MtkMdEeWatchdog = 3,
  MtkMdEeException = 4
} MTK_MD_EE_REASON;

/* ee_info_flag bits; the last one is ours. */
#define MTK_MD_EE_FLOW_START (1U << 0)
#define MTK_MD_EE_MSG_GET (1U << 1)
#define MTK_MD_EE_OK_MSG_GET (1U << 2)
#define MTK_MD_EE_PASS_MSG_GET (1U << 3)
#define MTK_MD_EE_WDT_GET (1U << 5)
#define MTK_MD_EE_DUMP_IN_GPD (1U << 6)
#define MTK_MD_EE_SWINT_GET (1U << 7)
#define MTK_MD_EE_VERSION_ERROR (1U << 31)

/* enum exception_class. */
#define MTK_MD_EE_CLASS_ASSERT 0U
#define MTK_MD_EE_CLASS_FATAL 1U
#define MTK_MD_EE_CLASS_CUSTOM 2U
#define MTK_MD_EE_CLASS_INVALID 3U

typedef struct {
  uint32_t Reason, Flags;
  uint32_t Channels;    /* D2H exception bits seen after EXCEPTION_INIT */
  uint32_t Sram[MTK_MD_EE_SRAM_WORDS];
  uint32_t RecordBytes; /* MD_EX_REC_OK payload, else shared memory */
  uint8_t FromMessage;
  uint8_t Record[MTK_MD_EE_RECORD_BYTES];
} MTK_MD_EXCEPTION;

typedef struct {
  uint32_t Class, Type;
  uint32_t Line, Para[3];        /* assert */
  uint32_t Code[3], Status, Sp, Pc, Address, Cause; /* fatal, custom */
  uint32_t Lr;
  char Core[12];
  char File[256];  /* asserting or offending file */
  char Task[9];    /* fatal offender */
} MTK_MD_EE_INFO;

typedef struct {
  void *Context;
  /* D2H channel bits since the last call. Delivers the modem's packets,
   * control messages 4..8 to MtkMdExceptionMessage. */
  uint32_t (*Service)(void *Context);
  /* md_ccif_send_data: channel 17 also selects the exception rings. */
  void (*Send)(void *Context, uint32_t Channel);
  void (*ClearViolation)(void *Context);
  /* The start of SMEM_USER_RAW_MDSS_DBG; the last bytes of the AP CCIF SRAM
   * (ccif_debug_dump_data), where the modem keeps its boot trace. */
  uint32_t (*ReadShared)(void *Context, uint8_t *Record, uint32_t Bytes);
  void (*ReadSram)(void *Context, uint32_t Words[MTK_MD_EE_SRAM_WORDS]);
  int (*Stopping)(void *Context);
  uint64_t (*NowMs)(void *Context);
  void (*Wait)(void *Context, uint32_t Milliseconds);
} MTK_MD_EXCEPTION_OPS;

/* Channels: the D2H bits that came with EXCEPTION_INIT. WaitingForHs1: the
 * modem failed before handshake 1 and sends its record in MD_EX_REC_OK. */
void MtkMdExceptionRun(MTK_MD_EXCEPTION *E, const MTK_MD_EXCEPTION_OPS *Ops, MTK_MD_EE_REASON Reason,
                       uint32_t Channels, int WaitingForHs1);
/* A control packet with data[1] 4, 5, 6 or 8. Nonzero: answer with MD_EX. */
int MtkMdExceptionMessage(MTK_MD_EXCEPTION *E, const uint8_t *Packet, uint32_t Bytes);
/* mdee_info_prepare_v3. Class is INVALID for a record it would reject. */
void MtkMdExceptionParse(const uint8_t *Record, uint32_t Bytes, MTK_MD_EE_INFO *Info);
#endif
