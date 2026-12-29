/* SPDX-License-Identifier: GPL-2.0-only */
/* CCIF host interface for the gen 6295 modem: the sixteen normal and sixteen
 * exception ring buffers in SMEM_USER_CCISM_MCU / SMEM_USER_CCISM_MCU_EXP,
 * per-channel sequence numbers, the CCIF SRAM handshake area and the
 * channel-notify bits, after ccci_hif_ccif.c (md_ccif_ring_buf_init,
 * md_ccif_exp_ring_buf_init, ccif_start, md_ccif_reset_queue,
 * ccci_reset_ccif_hw, md_ccif_op_send_skb, ccif_rx_collect,
 * md_ccif_sram_rx_work, ccif_hif_fill_rt_header) and ccci_hif_internal.h
 * (ccci_md_inc_tx_seq_num, ccci_md_check_rx_seq_num).
 *
 * The rings live in uncached shared memory the caller maps; the CCIF AP and
 * MD register blocks are reached through MTK_CCCI_CCIF_IO. Callers serialize
 * per direction; nothing here blocks or allocates. */
#ifndef MTK_CCIF_HIF_H
#define MTK_CCIF_HIF_H
#include <stddef.h>
#include <stdint.h>
#include "CcciRing.h"
#include "CcciCcifCore.h"

#define MTK_CCIF_QUEUES 16U
/* CCCI_RINGBUF_CTL_LEN: header pair, two control triplets, footer pair. */
#define MTK_CCIF_RING_CONTROL_BYTES 40U
#define MTK_CCIF_CHANNELS 512U
/* APCCIF_CHDATA and the 512-byte SRAM (mediatek,sram-size 0x200). */
#define MTK_CCIF_SRAM_OFFSET 0x100U
#define MTK_CCIF_SRAM_BYTES 512U
/* The last 72 SRAM bytes (CCCI_EE_SIZE_CCIF_SRAM) carry 60 bytes of the
 * modem's bootup trace, the trace magic, the MDSS debug region's MD address
 * and its size (ccci_reset_ccif_hw). */
#define MTK_CCIF_SRAM_TRACE_MAGIC 0x7274626EU
#define MTK_CCIF_SRAM_TRACE_BYTES 12U
#define MTK_CCIF_SRAM_DUMP_WORDS 18U
/* Channel bits (ccif_hif_reg.h). */
#define MTK_CCIF_CH_SRAM 15U
#define MTK_CCIF_CH_CCB_WAKEUP 7U
#define MTK_CCIF_CH_EXCEPTION_FIRST 16U
#define MTK_CCIF_CH_D2H_EXCEPTION_INIT 16U
#define MTK_CCIF_CH_D2H_EXCEPTION_INIT_DONE 17U
#define MTK_CCIF_CH_D2H_EXCEPTION_CLEARQ_DONE 18U
#define MTK_CCIF_CH_D2H_EXCEPTION_ALLQ_RESET 19U
#define MTK_CCIF_CH_PEER_WAKEUP 20U
#define MTK_CCIF_CH_SEQ_ERROR 21U
#define MTK_CCIF_CH_H2D_EXCEPTION_ACK 16U
#define MTK_CCIF_CH_H2D_EXCEPTION_CLEARQ_ACK 17U
/* Control-channel ids used by the handshake. */
#define MTK_CCCI_CONTROL_RX 0U
#define MTK_CCCI_CONTROL_TX 1U
#define MTK_CCCI_AT_TX 12U
#define MTK_CCCI_FS_TX 15U
#define MTK_CCCI_RPC_TX 33U
#define MTK_MD_INIT_CHK_ID 0x5555FFFFU

typedef enum {
  MtkCcifHifOk = 0,
  MtkCcifHifInvalid,
  MtkCcifHifTooSmall,   /* shared memory or SRAM cannot hold the layout */
  MtkCcifHifEmpty,
  MtkCcifHifFull,
  MtkCcifHifCorrupt,    /* ring control or frame damaged */
  MtkCcifHifIoError,
  MtkCcifHifSequenceGap, /* packet delivered; stock force-asserts the modem */
  MtkCcifHifBusy,        /* the modem had not taken the previous SRAM doorbell */
  MtkCcifHifPosted       /* TX ring owns the frame; notification failed */
} MTK_CCIF_HIF_STATUS;

typedef struct {
  MTK_CCCI_RING_VIEW View[MTK_CCIF_QUEUES];
  uint8_t *Control[MTK_CCIF_QUEUES]; /* ring control block of each queue */
  uint32_t RxBytes[MTK_CCIF_QUEUES], TxBytes[MTK_CCIF_QUEUES];
  size_t UsedBytes;
} MTK_CCIF_RING_SET;

typedef struct {
  MTK_CCIF_RING_SET Normal, Exception;
  uint8_t UseException;
  uint8_t Ready;
  uint16_t TxSequence[MTK_CCIF_CHANNELS];
  uint16_t RxSequence[MTK_CCIF_CHANNELS]; /* 0xFFFF = none received */
  uint32_t SequenceGaps;
  uint32_t LastGapChannel;
  uint16_t LastGapPrevious, LastGapSequence;
  uint32_t TxPackets, RxPackets, BusySkips;
  uint32_t NotifyPending, NotifyDeferred, NotifyKicks;
} MTK_CCIF_HIF;

/* Received packet: the CCCI header fields and where the payload starts. */
typedef struct {
  uint32_t Data0, Data1;
  uint16_t Channel;
  uint16_t Sequence;
  uint8_t Assert;
  uint32_t Reserved;
  uint32_t Bytes;   /* whole message including the 16-byte header */
} MTK_CCIF_PACKET;

/* md_ccif_ring_buf_init + md_ccif_exp_ring_buf_init for gen 6295: zero both
 * regions and create every ring (queues with no buffer keep their control
 * block, as ccci_create_ringbuf does). Fails if either region is short. */
MTK_CCIF_HIF_STATUS MtkCcifHifInitialize(MTK_CCIF_HIF *Hif, void *Ccism, size_t CcismBytes,
                                         void *CcismException, size_t CcismExceptionBytes);
/* ccif_start's queue part: exception set reset, normal set reset, normal
 * set active, sequence numbers cleared (ccci_reset_seq_num). */
MTK_CCIF_HIF_STATUS MtkCcifHifResetQueues(MTK_CCIF_HIF *Hif);
/* ccci_reset_ccif_hw after the INFRA reset pulse: zero the AP and MD SRAM
 * and write the trace magic with the MDSS debug region's MD address/size. */
MTK_CCIF_HIF_STATUS MtkCcifHifResetSram(const MTK_CCCI_CCIF_IO *Ap, const MTK_CCCI_CCIF_IO *Md,
                                        uint32_t MdssDebugMdAddress, uint32_t MdssDebugBytes);
/* ccif_debug_dump_data as mdee_dumper_v3.c calls it: the last 72 bytes. */
MTK_CCIF_HIF_STATUS MtkCcifHifDumpSram(const MTK_CCCI_CCIF_IO *Ap, uint32_t Words[MTK_CCIF_SRAM_DUMP_WORDS]);
/* md_ccif_send_data(H2D_EXCEPTION_CLEARQ_ACK) before its doorbell:
 * md_ccif_switch_ringbuf(RB_EXP), then md_ccif_reset_queue. */
MTK_CCIF_HIF_STATUS MtkCcifHifEnterException(MTK_CCIF_HIF *Hif);
/* md_ccif_op_send_skb: Message starts with a CCCI header whose channel is
 * set; the sequence number and assert bit are assigned here (RPC/FS clear
 * the assert bit unless WaitingForHs2). A busy CCIF channel is not an
 * error: the packet is already in the ring. Remember missed notifications
 * for handshake replies and the shared SIM command queue. */
MTK_CCIF_HIF_STATUS MtkCcifHifSend(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap, uint32_t Queue,
                                   void *Message, uint32_t Bytes, int WaitingForHs2);
/* Kick only nonempty TX rings, without posting another packet. */
void MtkCcifHifRetryNotify(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap);
/* Thermal requests are serialized with the other queue-0 producers.
 * SentState tracks publication to the ring, not firmware acknowledgement. */
typedef struct {
  uint8_t SentState;
  uint8_t NotifyPending;
} MTK_MD_COOLING;

MTK_CCIF_HIF_STATUS MtkCcifThermalUpdate(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap,
                                         MTK_MD_COOLING *Cooling, unsigned Reduction);

uint32_t MtkCcifHifWriteRoom(const MTK_CCIF_HIF *Hif, uint32_t Queue);
/* One packet from a queue's receive ring; consumes it. A SequenceGap packet
 * is valid: ccif_rx_collect delivers it before ccci_md_check_rx_seq_num
 * force-asserts the modem. */
MTK_CCIF_HIF_STATUS MtkCcifHifReceive(MTK_CCIF_HIF *Hif, uint32_t Queue, void *Buffer,
                                      size_t Capacity, MTK_CCIF_PACKET *Packet);
/* md_ccif_sram_rx_work: dl_header plus QueryBytes of md_query_ap_feature
 * read with 32-bit accesses into Buffer (header first). */
MTK_CCIF_HIF_STATUS MtkCcifHifReadHandshake1(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap,
                                             uint32_t QueryBytes, void *Buffer, size_t Capacity,
                                             MTK_CCIF_PACKET *Packet);
/* ccif_hif_fill_rt_header + payload + ccci_hif_send_data(H2D_SRAM): the
 * up_header follows md_rt_data (QueryBytes) in the SRAM layout. As in
 * md_ccif_send, a busy channel leaves the written payload without a new
 * doorbell. */
MTK_CCIF_HIF_STATUS MtkCcifHifWriteHandshake2(MTK_CCIF_HIF *Hif, const MTK_CCCI_CCIF_IO *Ap,
                                              uint32_t QueryBytes, const void *Payload,
                                              uint32_t PayloadBytes, uint32_t TxChannel);
#endif
