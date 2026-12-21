// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_BTIF_DMA_H
#define MTK_BTIF_DMA_H

#include <ntddk.h>
#include <Library/MtkBtifCore.h>

/*
 * BTIF DMA mode with the two APDMA virtual-FIFO (VFF) channels, as selected by
 * ENABLE_BTIF_TX_DMA/ENABLE_BTIF_RX_DMA in the tablet stock mtk_btif.h and driven
 * by btif_dma_plat.c. hal_dma_set_default_setting() maps the TX channel to DT
 * reg/IRQ index 1 (0x10217b00, SPI184 = GSIV216) and the RX channel to index 2
 * (0x10217b80, SPI185 = GSIV217). Region numbers below are those DT indices.
 *
 * Every call runs under the owner lock with the WCN0 lease held (the lease keeps
 * the BTIF clock open; WCN0 verified the AP_DMA clock before granting it). Waits
 * are stalls bounded by the stock limits: 1 ms per channel reset, 10 ms per
 * channel stop, plus a 1 ms TX flush completion and a 5 ms TX drain at a clean
 * stop. No call allocates memory or calls back into WDF.
 */
#define MTK_BTIF_DMA_VFF_BYTES 8192U /* TX_DMA_VFF_SIZE and RX_DMA_VFF_SIZE */

#define MTK_BTIF_LINE_NONE 0U   /* polling or a request path, no line acknowledged */
#define MTK_BTIF_LINE_BTIF 1U   /* GSIV222, BTIF controller */
#define MTK_BTIF_LINE_TX_DMA 2U /* GSIV216, APDMA BTIF TX */
#define MTK_BTIF_LINE_RX_DMA 3U /* GSIV217, APDMA BTIF RX */

typedef struct {
    void *Context;
    /* 32-bit register access to DT reg region 0 (BTIF), 1 (TX) or 2 (RX). */
    int (*Read)(void *Context, unsigned Region, unsigned Offset, unsigned *Value);
    int (*Write)(void *Context, unsigned Region, unsigned Offset, unsigned Value);
    /* DSB SY: the stock mb() after each register write and around VFF memory. */
    void (*Barrier)(void *Context);
    void (*Stall)(void *Context, unsigned Microseconds);
} MTK_BTIF_DMA_IO;

typedef struct {
    MTK_BTIF_DMA_IO Io;
    volatile UCHAR *Vff[2];      /* 0 = TX, 1 = RX; non-cached common buffers */
    ULONGLONG Logical[2];        /* device addresses written to VFF_ADDR(_H) */
    BOOLEAN Attached;
    BOOLEAN Live;      /* channel registers written since the last verified stop */
    BOOLEAN Running;   /* both channels and BTIF DMA mode enabled */
    BOOLEAN Masked;    /* RX backpressure or quiet path masked both channel IERs */
    BOOLEAN Faulted;
    BOOLEAN TxIerSaved;
    /*
     * While DMA owns the data path the BTIF controller interrupt stays masked
     * in hardware, as stock leaves the BTIF IRQ disabled after
     * _btif_controller_setup. Shadow holds MtkBtifCore's view of IER bits 0/1.
     */
    BOOLEAN Shadow;
    unsigned CoreIer;
    /* Line acknowledgements without progress, capped at the stock
     * MAX_CONTINUOUS_TIMES (512) of hal_tx_dma_irq_handler. */
    unsigned TxRepeats, RxEmpty;
} MTK_BTIF_DMA;

typedef struct {
    ULONG Received;
    BOOLEAN More;     /* unread RX VFF bytes remain */
    BOOLEAN Claimed;  /* the acknowledged line had an enabled, pending source */
} MTK_BTIF_DMA_SERVICE;

/* Failure-only snapshot of registers already used by the stock APDMA/BTIF
 * path. These reads do not acknowledge or modify an interrupt or DMA state. */
#define MTK_BTIF_WMT_DIAG_VERSION 1U
enum {
    MtkBtifWmtDiagBtifIer = 1U << 0,
    MtkBtifWmtDiagBtifDmaEnable = 1U << 1,
    MtkBtifWmtDiagTxDmaEnable = 1U << 2,
    MtkBtifWmtDiagTxInterruptEnable = 1U << 3,
    MtkBtifWmtDiagTxWpt = 1U << 4,
    MtkBtifWmtDiagTxRpt = 1U << 5,
    MtkBtifWmtDiagTxValid = 1U << 6,
    MtkBtifWmtDiagTxLeft = 1U << 7,
    MtkBtifWmtDiagRxDmaEnable = 1U << 8,
    MtkBtifWmtDiagRxInterruptEnable = 1U << 9,
    MtkBtifWmtDiagRxWpt = 1U << 10,
    MtkBtifWmtDiagRxRpt = 1U << 11,
    MtkBtifWmtDiagRxValid = 1U << 12,
    MtkBtifWmtDiagRxLeft = 1U << 13,
    MtkBtifWmtDiagAllReads = (1U << 14) - 1U
};

typedef struct {
    ULONG Version;
    ULONG Size;
    ULONG CaptureStatus;
    ULONG ModeStatus;
    ULONG ModeStage;
    ULONG ModeFailure;
    ULONG ModeReplyBytes;
    ULONG ReadMask;
    ULONGLONG Uptime100ns;
    ULONGLONG WcnSession;
    ULONG BtifIer;
    ULONG BtifDmaEnable;
    ULONG TxDmaEnable;
    ULONG TxInterruptEnable;
    ULONG TxWpt;
    ULONG TxRpt;
    ULONG TxValid;
    ULONG TxLeft;
    ULONG RxDmaEnable;
    ULONG RxInterruptEnable;
    ULONG RxWpt;
    ULONG RxRpt;
    ULONG RxValid;
    ULONG RxLeft;
} MTK_BTIF_WMT_DIAG;
C_ASSERT(sizeof(MTK_BTIF_WMT_DIAG) == 104);

/* Software only. Rejects buffers that the stock 32-bit VFF_ADDR (GFP_DMA32
 * allocation, TX/RX_DMA_ADDR_MASK 0xfffffff8) cannot address, and zeroes them. */
NTSTATUS MtkBtifDmaAttach(MTK_BTIF_DMA *Dma, const MTK_BTIF_DMA_IO *Io,
                          PVOID TxVff, ULONGLONG TxLogical,
                          PVOID RxVff, ULONGLONG RxLogical);
/* Software only; refuses while a channel may still be live. */
BOOLEAN MtkBtifDmaDetach(MTK_BTIF_DMA *Dma);

/* After MtkBtifStart: _btif_tx_dma_setup then _btif_rx_dma_setup. */
NTSTATUS MtkBtifDmaStart(MTK_BTIF_DMA *Dma);

/* One bounded pass. First acknowledges Line as the stock IRQ handler does
 * (hal_tx_dma_irq_handler / the head of hal_rx_dma_irq_handler); every pass
 * then copies at most Capacity RX VFF bytes and advances RPT. */
NTSTATUS MtkBtifDmaService(MTK_BTIF_DMA *Dma, ULONG Line, BOOLEAN First,
                           UCHAR *Rx, ULONG Capacity, MTK_BTIF_DMA_SERVICE *Result);
/* Failure-only read of the VFF pointers/counts and enable registers. */
NTSTATUS MtkBtifDmaSnapshot(const MTK_BTIF_DMA *Dma, ULONG ModeStatus,
                            ULONG ModeStage, ULONG ModeFailure, ULONG ModeReplyBytes,
                            MTK_BTIF_WMT_DIAG *Snapshot);
/* Tail of hal_rx_dma_irq_handler: re-enable the RX IER after the pass. */
NTSTATUS MtkBtifDmaRearmRx(MTK_BTIF_DMA *Dma);

/* hal_dma_send_data from the MtkBtifCore TX queue: moves what fits into the
 * TX VFF, advances WPT and consumes those bytes from Core. */
NTSTATUS MtkBtifDmaSend(MTK_BTIF_DMA *Dma, MTK_BTIF_CORE *Core, PULONG Transmitted);

/* RX backpressure: mask both channel IERs, then restore them. */
NTSTATUS MtkBtifDmaMask(MTK_BTIF_DMA *Dma);
NTSTATUS MtkBtifDmaUnmask(MTK_BTIF_DMA *Dma);
/* Read only: whether Line has an enabled source pending (BTIF: IER bits 0/1;
 * APDMA: INT_FLAG & INT_EN). MTK_BTIF_LINE_NONE reports FALSE. */
NTSTATUS MtkBtifDmaAsserted(MTK_BTIF_DMA *Dma, ULONG Line, BOOLEAN *Asserted);

/* Fault/removal: mask both channel IERs and acknowledge their flags. A
 * channel is reported live when its IER or a flag was set; it is reported
 * even if a later register access failed. */
NTSTATUS MtkBtifDmaQuiet(MTK_BTIF_DMA *Dma, BOOLEAN *TxLive, BOOLEAN *RxLive);

/* Clean stop: requires btif_is_tx_complete/btif_is_rx_complete, then
 * btif_tx_dma_ctrl/btif_rx_dma_ctrl(DMA_CTRL_DISABLE) and BTIF PIO mode. */
NTSTATUS MtkBtifDmaStop(MTK_BTIF_DMA *Dma, const MTK_BTIF_CORE *Core);
/* Teardown after a fault or removal: the same disable steps without the idle
 * requirement, continuing after a failed step so BTIF stops feeding the RX
 * channel even if a channel stop times out. */
NTSTATUS MtkBtifDmaHalt(MTK_BTIF_DMA *Dma);

#endif
