/* SPDX-License-Identifier: GPL-2.0-only */
/* Modem start routine after ccci_fsm.c fsm_routine_start: HIF start
 * (BOOT_WAITING_FOR_HS1 broadcast), md_cd_start, then a 20 ms event poll
 * that sends the runtime data on handshake 1 and finishes on handshake 2.
 * BOOT_TIMEOUT (30 s) counts polls across both handshakes and restarts
 * whenever the modem file server is busy. An early-exception command ends
 * the wait without a timeout exception. Runs at PASSIVE_LEVEL in the
 * driver's worker; events come from the CCIF interrupt path. */
#ifndef MTK_MD_BOOT_H
#define MTK_MD_BOOT_H
#include <stdint.h>

#define MTK_MD_BOOT_POLL_MS 20U
#define MTK_MD_BOOT_TIMEOUT_MS 30000U

/* Stage values are stored in the diagnostic record. */
typedef enum {
  MtkMdBootGated = 0,
  MtkMdBootStarting = 1,
  MtkMdBootHifStart = 2,
  MtkMdBootPowerStart = 3,
  MtkMdBootWaitHs1 = 4,
  MtkMdBootWaitHs2 = 5,
  MtkMdBootReady = 6,
  MtkMdBootException = 7,
  MtkMdBootStopping = 8
} MTK_MD_BOOT_STATE;

typedef enum {
  MtkMdBootOk = 0,
  MtkMdBootInvalid,
  MtkMdBootWrongState,
  MtkMdBootHifFailed,
  MtkMdBootStartFailed,   /* stock reports this as an HS1 timeout */
  MtkMdBootHs1Timeout,
  MtkMdBootHs2Timeout,
  MtkMdBootEarlyException,
  MtkMdBootWatchdog,
  MtkMdBootStopped,
  MtkMdBootRuntimeFailed
} MTK_MD_BOOT_RESULT;

typedef enum {
  MtkMdEventNone = 0,
  MtkMdEventHs1,          /* SRAM handshake 1 (header + md_query_ap_feature) */
  MtkMdEventHs2,          /* control MD_NORMAL_BOOT without MD_INIT_CHK_ID */
  MtkMdEventException,    /* D2H_EXCEPTION_INIT or an MD_EX control message */
  MtkMdEventWatchdog,     /* MD WDT interrupt */
  MtkMdEventStop          /* forced stop requested by the driver */
} MTK_MD_EVENT_ID;

typedef struct {
  MTK_MD_EVENT_ID Id;
  uint32_t Bytes;         /* HS1 message length */
  const uint8_t *Data;    /* HS1 message, valid until the next NextEvent */
} MTK_MD_EVENT;

typedef struct {
  void *Context;
  /* ccif_start + dpmaif_start (ccci_hif_state_notification). */
  int (*HifStart)(void *Context);
  /* md_cd_start; FirstBoot selects the BROM check and SMEM clear. */
  int (*PowerStart)(void *Context, int FirstBoot);
  /* Pops one queued event; returns 0 when the queue is empty. */
  int (*NextEvent)(void *Context, MTK_MD_EVENT *Event);
  /* Drops every queued event (before start). */
  void (*DropEvents)(void *Context);
  int (*FsActive)(void *Context);
  /* ccci_md_prepare_runtime_data (when the HS1 length matches) followed by
   * ccci_md_send_runtime_data. QueryValid is 0 for an old or malformed HS1.
   * Return zero only when the runtime response was accepted for transmission. */
  int (*SendRuntime)(void *Context, const uint8_t *Hs1, uint32_t Bytes, int QueryValid);
  void (*SleepMs)(void *Context, uint32_t Milliseconds);
  /* Flushed stage marker for the diagnostic record. */
  void (*Stage)(void *Context, MTK_MD_BOOT_STATE State, uint32_t Detail);
} MTK_MD_BOOT_OPS;

typedef struct {
  MTK_MD_BOOT_STATE State;
  uint32_t BootCount;
  uint32_t QueryBytes;      /* sizeof(struct md_query_ap_feature) */
  uint32_t Polls;           /* polls of the last start */
  uint32_t FsResets;
  uint32_t Hs1Bytes;
  int32_t HifStatus, PowerStatus, RuntimeStatus;
  uint8_t Hs1Got, Hs2Got;
  uint8_t IgnoredHs2;       /* HS2 seen before HS1 */
} MTK_MD_BOOT;

void MtkMdBootInitialize(MTK_MD_BOOT *Boot, uint32_t QueryBytes);
MTK_MD_BOOT_RESULT MtkMdBootStart(MTK_MD_BOOT *Boot, const MTK_MD_BOOT_OPS *Ops);
/* ccci_fsm_recv_control_packet: data[1] MD_INIT_START_BOOT/MD_NORMAL_BOOT
 * (0) is HS1 with reserved == MD_INIT_CHK_ID, else HS2; MD_EX (4),
 * CCCI_DRV_VER_ERROR (5), MD_EX_REC_OK (6) and MD_EX_PASS (8) go to the
 * exception handler. Anything else is not a boot event. */
MTK_MD_EVENT_ID MtkMdBootClassifyControl(uint32_t Data1, uint32_t Reserved);
/* Exception, stop and restart transitions (fsm_routine_exception/stop). */
void MtkMdBootSetException(MTK_MD_BOOT *Boot);
void MtkMdBootSetStopped(MTK_MD_BOOT *Boot);
#endif
