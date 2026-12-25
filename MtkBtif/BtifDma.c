// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "BtifDma.h"

/* APDMA channel registers, btif_dma_priv.h. */
#define DMA_INT_FLAG 0x00U
#define DMA_INT_EN 0x04U
#define DMA_EN 0x08U
#define DMA_RST 0x0cU
#define DMA_STOP 0x10U
#define DMA_FLUSH 0x14U
#define DMA_VFF_ADDR 0x1cU
#define DMA_VFF_LEN 0x24U
#define DMA_VFF_THRE 0x28U
#define DMA_VFF_WPT 0x2cU
#define DMA_VFF_RPT 0x30U
#define DMA_INT_BUF_SIZE 0x38U
#define DMA_VFF_VALID_SIZE 0x3cU
#define DMA_VFF_LEFT_SIZE 0x40U
#define DMA_VFF_ADDR_H 0x54U

#define DMA_EN_BIT 1U
#define DMA_STOP_BIT 1U
#define DMA_FLUSH_BIT 1U
#define DMA_WARM_RST 1U
#define DMA_HARD_RST 2U
#define DMA_PTR_MASK 0xffffU
#define DMA_PTR_WRAP 0x10000U
#define DMA_ADDR_MASK 0xfffffff8U /* TX_DMA_ADDR_MASK, RX_DMA_ADDR_MASK */
#define DMA_LEN_MASK 0x0000fff8U  /* TX_DMA_LEN_MASK, RX_DMA_LEN_MASK */
#define DMA_THRE_MASK 0x0000ffffU

#define TX_DMA_INT_FLAG_MASK 1U
#define TX_DMA_INTEN_BIT 1U
#define RX_DMA_INT_BITS 3U /* RX_DMA_INT_THRE | RX_DMA_INT_DONE, and their enables */

#define TX_THRE (MTK_BTIF_DMA_VFF_BYTES - 7U) /* DMA_TX_THRE(n) */
#define RX_THRE 1U                            /* DMA_RX_THRE(n) */

/* BTIF controller registers, btif_priv.h. */
#define BTIF_IER 0x04U
#define BTIF_DMA_EN 0x4cU
#define BTIF_DMA_EN_RX 1U
#define BTIF_DMA_EN_TX 2U

#define REGION_BTIF 0U
#define REGION_TX 1U /* hal_dma_set_default_setting: of_iomap(node, 1) */
#define REGION_RX 2U /* hal_dma_set_default_setting: of_iomap(node, 2) */

/* hal_btif_dma_hw_init: 10 polls, udelay(100) after each busy poll. */
#define RESET_POLLS 10U
#define RESET_POLL_US 100U
/* BTIF_STOP_DMA_TIME = HZ/100 (10 ms), sampled every 10 us. */
#define STOP_POLLS 1000U
#define STOP_POLL_US 10U
/* hal_dma_is_tx_allow: one retry after usleep_range(wait_us, 2 * wait_us),
 * wait_us = 8 / MIN_TX_MB = 4. */
#define TX_ALLOW_US 8U
#define MAX_CONTINUOUS_TIMES 512U /* hal_tx_dma_irq_handler */
/* Bounded btif_is_tx_complete wait at a clean stop. */
#define DRAIN_POLLS 50U
#define DRAIN_POLL_US 100U

static NTSTATUS Fail(MTK_BTIF_DMA *Dma, NTSTATUS Status)
{
    Dma->Faulted = TRUE;
    return Status;
}

/* BTIF_READ32. A read of all ones is an absent or clock-gated target. */
static BOOLEAN Rd(const MTK_BTIF_DMA *Dma, unsigned Region, unsigned Offset, unsigned *Value)
{
    return !Dma->Io.Read(Dma->Io.Context, Region, Offset, Value) && *Value != MAXULONG;
}

/* btif_reg_sync_writel: writel followed by mb(). */
static NTSTATUS Wr(MTK_BTIF_DMA *Dma, unsigned Region, unsigned Offset, unsigned Value)
{
    int Failed = Dma->Io.Write(Dma->Io.Context, Region, Offset, Value);
    Dma->Io.Barrier(Dma->Io.Context);
    return Failed ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

/* BTIF_SET_BIT and BTIF_CLR_BIT: readl, writel, mb(). */
static NTSTATUS Modify(MTK_BTIF_DMA *Dma, unsigned Region, unsigned Offset,
                       unsigned Clear, unsigned Set)
{
    unsigned Value;
    if (!Rd(Dma, Region, Offset, &Value)) return STATUS_IO_DEVICE_ERROR;
    return Wr(Dma, Region, Offset, (Value & ~Clear) | Set);
}

static NTSTATUS Expect(MTK_BTIF_DMA *Dma, unsigned Region, unsigned Offset,
                       unsigned Mask, unsigned Value)
{
    unsigned Actual;
    if (!Rd(Dma, Region, Offset, &Actual)) return STATUS_IO_DEVICE_ERROR;
    return (Actual & Mask) == Value ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static unsigned Channel(unsigned Region)
{
    return Region == REGION_TX ? 0U : 1U;
}

NTSTATUS MtkBtifDmaAttach(MTK_BTIF_DMA *Dma, const MTK_BTIF_DMA_IO *Io,
                          PVOID TxVff, ULONGLONG TxLogical,
                          PVOID RxVff, ULONGLONG RxLogical)
{
    const ULONGLONG Limit = 0x100000000ULL - MTK_BTIF_DMA_VFF_BYTES;
    if (!Dma || !Io || !Io->Read || !Io->Write || !Io->Barrier || !Io->Stall ||
        !TxVff || !RxVff)
        return STATUS_INVALID_PARAMETER;
    if (Dma->Live) return STATUS_INVALID_DEVICE_STATE;
    /* _btif_vfifo_init allocates with GFP_DMA | GFP_DMA32: VFF_ADDR_H is
     * always written as zero by stock, so require the same 32-bit window. */
    if ((TxLogical & ~(ULONGLONG)DMA_ADDR_MASK & 7U) || TxLogical > Limit ||
        (RxLogical & ~(ULONGLONG)DMA_ADDR_MASK & 7U) || RxLogical > Limit ||
        (TxLogical < RxLogical ? RxLogical - TxLogical : TxLogical - RxLogical) <
            MTK_BTIF_DMA_VFF_BYTES)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    RtlZeroMemory(Dma, sizeof(*Dma));
    Dma->Io = *Io;
    Dma->Vff[0] = TxVff;
    Dma->Vff[1] = RxVff;
    Dma->Logical[0] = TxLogical;
    Dma->Logical[1] = RxLogical;
    for (unsigned Index = 0; Index < MTK_BTIF_DMA_VFF_BYTES; ++Index) {
        Dma->Vff[0][Index] = 0; /* __GFP_ZERO */
        Dma->Vff[1][Index] = 0;
    }
    Dma->Attached = TRUE;
    return STATUS_SUCCESS;
}

BOOLEAN MtkBtifDmaDetach(MTK_BTIF_DMA *Dma)
{
    if (!Dma || Dma->Live) return FALSE;
    RtlZeroMemory(Dma, sizeof(*Dma));
    return TRUE;
}

/* The reset of hal_btif_dma_hw_init (btif_dma_plat.c). */
static NTSTATUS ResetChannel(MTK_BTIF_DMA *Dma, unsigned Region)
{
    unsigned Enable;
    NTSTATUS Status = Modify(Dma, Region, DMA_RST, 0, DMA_WARM_RST);
    if (Status != STATUS_SUCCESS) return Status;
    for (unsigned Poll = 0; Poll < RESET_POLLS; ++Poll) {
        if (!Rd(Dma, Region, DMA_EN, &Enable)) return STATUS_IO_DEVICE_ERROR;
        if (!(Enable & DMA_EN_BIT)) return STATUS_SUCCESS;
        Dma->Io.Stall(Dma->Io.Context, RESET_POLL_US);
    }
    /* "If soft reset is failed, do hard reset." */
    if ((Status = Modify(Dma, Region, DMA_RST, 0, DMA_HARD_RST)) != STATUS_SUCCESS ||
        (Status = Modify(Dma, Region, DMA_RST, DMA_HARD_RST, 0)) != STATUS_SUCCESS)
        return Status;
    /* Stock continues blindly; never move a VFF under a running channel. */
    if (!Rd(Dma, Region, DMA_EN, &Enable)) return STATUS_IO_DEVICE_ERROR;
    return Enable & DMA_EN_BIT ? STATUS_IO_TIMEOUT : STATUS_SUCCESS;
}

/* hal_btif_dma_hw_init for one direction, then hal_btif_dma_ctrl(ENABLE) and
 * hal_btif_{tx,rx}_mode_ctrl(BTIF_MODE_DMA), as _btif_{tx,rx}_dma_setup. */
static NTSTATUS SetupChannel(MTK_BTIF_DMA *Dma, unsigned Region)
{
    const BOOLEAN Tx = Region == REGION_TX;
    const ULONGLONG Logical = Dma->Logical[Channel(Region)];
    NTSTATUS Status = ResetChannel(Dma, Region);
    if (Status != STATUS_SUCCESS ||
        (Status = Wr(Dma, Region, DMA_VFF_ADDR, (unsigned)Logical)) != STATUS_SUCCESS ||
        (Status = Wr(Dma, Region, DMA_VFF_ADDR_H, (unsigned)(Logical >> 32))) != STATUS_SUCCESS ||
        (Status = Wr(Dma, Region, DMA_VFF_LEN, MTK_BTIF_DMA_VFF_BYTES)) != STATUS_SUCCESS ||
        (Status = Wr(Dma, Region, DMA_VFF_WPT, 0)) != STATUS_SUCCESS ||
        (Status = Wr(Dma, Region, DMA_VFF_RPT, 0)) != STATUS_SUCCESS ||
        (Status = Wr(Dma, Region, DMA_VFF_THRE, Tx ? TX_THRE : RX_THRE)) != STATUS_SUCCESS)
        return Status;
    if (Tx) {
        Status = Modify(Dma, Region, DMA_INT_FLAG, TX_DMA_INT_FLAG_MASK, 0);
        if (Status == STATUS_SUCCESS) Status = Modify(Dma, Region, DMA_INT_EN, TX_DMA_INTEN_BIT, 0);
    } else {
        /* Write-one-to-clear the RX flags, then "enable Rx IER by default". */
        Status = Modify(Dma, Region, DMA_INT_FLAG, 0, RX_DMA_INT_BITS);
        if (Status == STATUS_SUCCESS) Status = Modify(Dma, Region, DMA_INT_EN, 0, RX_DMA_INT_BITS);
    }
    if (Status != STATUS_SUCCESS) return Status;
    /* Read back the address window before the channel can move memory. */
    if ((Status = Expect(Dma, Region, DMA_VFF_ADDR, DMA_ADDR_MASK,
                         (unsigned)Logical & DMA_ADDR_MASK)) != STATUS_SUCCESS ||
        (Status = Expect(Dma, Region, DMA_VFF_LEN, DMA_LEN_MASK,
                         MTK_BTIF_DMA_VFF_BYTES)) != STATUS_SUCCESS ||
        (Status = Expect(Dma, Region, DMA_VFF_THRE, DMA_THRE_MASK,
                         Tx ? TX_THRE : RX_THRE)) != STATUS_SUCCESS)
        return Status;
    if ((Status = Modify(Dma, Region, DMA_EN, 0, DMA_EN_BIT)) != STATUS_SUCCESS) return Status;
    return Modify(Dma, REGION_BTIF, BTIF_DMA_EN, 0, Tx ? BTIF_DMA_EN_TX : BTIF_DMA_EN_RX);
}

NTSTATUS MtkBtifDmaStart(MTK_BTIF_DMA *Dma)
{
    NTSTATUS Status;
    if (!Dma || !Dma->Attached) return STATUS_INVALID_DEVICE_STATE;
    /* SetupChannel resets each channel, also one a failed stop left running. */
    Dma->Masked = Dma->Running = Dma->Faulted = FALSE;
    Dma->TxRepeats = 0;
    Dma->TxReadPointer = 0;
    /* Ownership precedes the first channel write, even an ambiguous one. */
    Dma->Live = TRUE;
    /* _btif_init: _btif_controller_tx_setup before _btif_controller_rx_setup. */
    if ((Status = SetupChannel(Dma, REGION_TX)) != STATUS_SUCCESS ||
        (Status = SetupChannel(Dma, REGION_RX)) != STATUS_SUCCESS)
        return Fail(Dma, Status);
    Dma->Running = TRUE;
    return STATUS_SUCCESS;
}

/* _tx_dma_flush. Stock tests (stop && DMA_STOP_BIT), so any nonzero STOP
 * register omits the flush. */
static NTSTATUS TxFlush(MTK_BTIF_DMA *Dma)
{
    unsigned Stop;
    if (!Rd(Dma, REGION_TX, DMA_STOP, &Stop)) return STATUS_IO_DEVICE_ERROR;
    return Stop ? STATUS_SUCCESS : Modify(Dma, REGION_TX, DMA_FLUSH, 0, DMA_FLUSH_BIT);
}

/* The TX flag alone drives the line: the channel clears INT_EN by itself when it
 * raises the flag ("HW auto set to 0 when left size >= threshold",
 * mtk-uart-apdma.c:173). INT_EN first, so that the flag is not raised again, then
 * the flag, as in mtk_uart_apdma_terminate_all. */
static NTSTATUS TxMask(MTK_BTIF_DMA *Dma)
{
    NTSTATUS Status = Modify(Dma, REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT, 0);
    return Status == STATUS_SUCCESS ? Modify(Dma, REGION_TX, DMA_INT_FLAG, TX_DMA_INT_FLAG_MASK, 0) : Status;
}

/* hal_dma_send_data and hal_tx_dma_irq_handler flush a partial burst.
 * A poll can finish that burst with the TX interrupt masked. Leave the
 * interrupt flag, enable and repeat counter to the IRQ path. */
static NTSTATUS TxPoll(MTK_BTIF_DMA *Dma)
{
    unsigned Valid, Flush;
    if (!Rd(Dma, REGION_TX, DMA_VFF_VALID_SIZE, &Valid)) return STATUS_IO_DEVICE_ERROR;
    if (!Valid || Valid >= 8) return STATUS_SUCCESS;
    if (!Rd(Dma, REGION_TX, DMA_FLUSH, &Flush)) return STATUS_IO_DEVICE_ERROR;
    return Flush & DMA_FLUSH_BIT ? STATUS_SUCCESS : TxFlush(Dma);
}

/* hal_tx_dma_irq_handler (btif_dma_plat.c:756), which never looks at INT_EN: it
 * reads zero for every interrupt of this channel (see TxMask). */
static NTSTATUS TxInterrupt(MTK_BTIF_DMA *Dma, BOOLEAN *Claimed)
{
    unsigned Flag, Length, Valid, Left, Read;
    NTSTATUS Status;
    if (!Rd(Dma, REGION_TX, DMA_INT_FLAG, &Flag)) return STATUS_IO_DEVICE_ERROR;
    *Claimed = (Flag & TX_DMA_INT_FLAG_MASK) != 0;
    if (!*Claimed) return STATUS_SUCCESS;
    if (!Rd(Dma, REGION_TX, DMA_VFF_LEN, &Length) ||
        !Rd(Dma, REGION_TX, DMA_VFF_VALID_SIZE, &Valid) ||
        !Rd(Dma, REGION_TX, DMA_VFF_LEFT_SIZE, &Left) ||
        !Rd(Dma, REGION_TX, DMA_VFF_RPT, &Read))
        return STATUS_IO_DEVICE_ERROR;
    /* Back-to-back frames can drain without an interrupt observing an empty
     * FIFO. RPT, including its wrap bit, shows that the DMA made progress. */
    if (Read != Dma->TxReadPointer) {
        Dma->TxReadPointer = Read;
        Dma->TxRepeats = 0;
    }
    if (Valid > 0 && Valid < 8) {
        if ((Status = TxFlush(Dma)) != STATUS_SUCCESS) return Status;
    } else if (Length == Left) {
        Dma->TxRepeats = 0;
        return TxMask(Dma);
    } else {
        /* Stock logs a spurious IRQ and leaves the flag asserting the line until
         * the VFF drains. A flag left from before the last WPT update is
         * acknowledged instead, and INT_EN lets the threshold set it again. */
        if ((Status = Modify(Dma, REGION_TX, DMA_INT_FLAG, TX_DMA_INT_FLAG_MASK, 0)) != STATUS_SUCCESS)
            return Status;
        if (Dma->Masked) return STATUS_SUCCESS;
        if ((Status = Modify(Dma, REGION_TX, DMA_INT_EN, 0, TX_DMA_INTEN_BIT)) != STATUS_SUCCESS) return Status;
    }
    /* BTIF accepts nothing for now: quiet the line until the next send. The
     * bytes stay in the VFF and the STP or WMT timeout decides. */
    if (Dma->TxRepeats < MAX_CONTINUOUS_TIMES) ++Dma->TxRepeats;
    return Dma->TxRepeats == MAX_CONTINUOUS_TIMES ? TxMask(Dma) : STATUS_SUCCESS;
}

/* Head of hal_rx_dma_irq_handler: disable the RX IER, clear both flags. */
static NTSTATUS RxAcknowledge(MTK_BTIF_DMA *Dma, BOOLEAN *Claimed)
{
    unsigned Flag, Enable;
    NTSTATUS Status;
    if (!Rd(Dma, REGION_RX, DMA_INT_FLAG, &Flag) || !Rd(Dma, REGION_RX, DMA_INT_EN, &Enable))
        return STATUS_IO_DEVICE_ERROR;
    *Claimed = (Flag & Enable & RX_DMA_INT_BITS) != 0;
    if ((Status = Modify(Dma, REGION_RX, DMA_INT_EN, RX_DMA_INT_BITS, 0)) != STATUS_SUCCESS)
        return Status;
    return Modify(Dma, REGION_RX, DMA_INT_FLAG, 0, RX_DMA_INT_BITS);
}

static BOOLEAN ValidPointer(unsigned Pointer)
{
    return !(Pointer & ~(DMA_PTR_MASK | DMA_PTR_WRAP)) &&
           (Pointer & DMA_PTR_MASK) < MTK_BTIF_DMA_VFF_BYTES;
}

/* Loop body of hal_rx_dma_irq_handler, bounded to Capacity bytes per pass.
 * Stock compares the WPT wrap with the last recorded one because it always
 * drains to WPT; a bounded pass compares it with the RPT wrap instead. */
static NTSTATUS RxDrain(MTK_BTIF_DMA *Dma, UCHAR *Out, ULONG Capacity,
                        MTK_BTIF_DMA_SERVICE *Result)
{
    unsigned Rpt, Wpt, Read, Write, Available, Count, Wrap;
    if (!Rd(Dma, REGION_RX, DMA_VFF_RPT, &Rpt) || !Rd(Dma, REGION_RX, DMA_VFF_WPT, &Wpt))
        return STATUS_IO_DEVICE_ERROR;
    if (!ValidPointer(Rpt) || !ValidPointer(Wpt)) return STATUS_DEVICE_DATA_ERROR;
    Read = Rpt & DMA_PTR_MASK;
    Write = Wpt & DMA_PTR_MASK;
    if ((Rpt ^ Wpt) & DMA_PTR_WRAP) {
        if (Write > Read) return STATUS_DEVICE_DATA_ERROR;
        Available = Write + MTK_BTIF_DMA_VFF_BYTES - Read;
    } else {
        if (Write < Read) return STATUS_DEVICE_DATA_ERROR;
        Available = Write - Read;
    }
    Count = Available < Capacity ? Available : (unsigned)Capacity;
    Result->More = Available > Count;
    if (!Count) return STATUS_SUCCESS;
    /* The device wrote the bytes before WPT; order the buffer reads after it. */
    Dma->Io.Barrier(Dma->Io.Context);
    for (unsigned Index = 0; Index < Count; ++Index)
        Out[Index] = Dma->Vff[1][(Read + Index) % MTK_BTIF_DMA_VFF_BYTES];
    /* "mb(); for dma irq" before RPT releases the space. */
    Dma->Io.Barrier(Dma->Io.Context);
    Wrap = Rpt & DMA_PTR_WRAP;
    Read += Count;
    if (Read >= MTK_BTIF_DMA_VFF_BYTES) {
        Read -= MTK_BTIF_DMA_VFF_BYTES;
        Wrap ^= DMA_PTR_WRAP;
    }
    Result->Received = Count;
    return Wr(Dma, REGION_RX, DMA_VFF_RPT, Read | Wrap);
}

NTSTATUS MtkBtifDmaService(MTK_BTIF_DMA *Dma, ULONG Line, BOOLEAN First,
                           UCHAR *Rx, ULONG Capacity, MTK_BTIF_DMA_SERVICE *Result)
{
    NTSTATUS Status = STATUS_SUCCESS;
    if (!Result) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Result, sizeof(*Result));
    if (!Dma || !Rx || !Capacity || Capacity > MTK_BTIF_RX_BUDGET || Line > MTK_BTIF_LINE_RX_DMA)
        return STATUS_INVALID_PARAMETER;
    if (!Dma->Running || Dma->Faulted) return STATUS_DEVICE_NOT_READY;
    if (First) {
        if (Line == MTK_BTIF_LINE_TX_DMA) Status = TxInterrupt(Dma, &Result->Claimed);
        else if (Line == MTK_BTIF_LINE_RX_DMA) Status = RxAcknowledge(Dma, &Result->Claimed);
        else Status = TxPoll(Dma);
        if (Status != STATUS_SUCCESS) return Fail(Dma, Status);
    }
    Status = RxDrain(Dma, Rx, Capacity, Result);
    return Status == STATUS_SUCCESS ? Status : Fail(Dma, Status);
}

static VOID SnapshotRead(const MTK_BTIF_DMA *Dma, ULONG Region, ULONG Offset,
                         PULONG Value, ULONG Bit, PULONG ReadMask)
{
    unsigned Read;
    *Value = MAXULONG;
    if (Rd(Dma, Region, Offset, &Read)) {
        *Value = Read;
        *ReadMask |= Bit;
    }
}

NTSTATUS MtkBtifDmaSnapshot(const MTK_BTIF_DMA *Dma, ULONG ModeStatus,
                            ULONG ModeStage, ULONG ModeFailure, ULONG ModeReplyBytes,
                            MTK_BTIF_WMT_DIAG *Snapshot)
{
    if (!Dma || !Snapshot) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Snapshot, sizeof(*Snapshot));
    Snapshot->Version = MTK_BTIF_WMT_DIAG_VERSION;
    Snapshot->Size = sizeof(*Snapshot);
    Snapshot->ModeStatus = ModeStatus;
    Snapshot->ModeStage = ModeStage;
    Snapshot->ModeFailure = ModeFailure;
    Snapshot->ModeReplyBytes = ModeReplyBytes;
    Snapshot->BtifIer = Snapshot->BtifDmaEnable = MAXULONG;
    Snapshot->TxDmaEnable = Snapshot->TxInterruptEnable = MAXULONG;
    Snapshot->TxWpt = Snapshot->TxRpt = Snapshot->TxValid = Snapshot->TxLeft = MAXULONG;
    Snapshot->RxDmaEnable = Snapshot->RxInterruptEnable = MAXULONG;
    Snapshot->RxWpt = Snapshot->RxRpt = Snapshot->RxValid = Snapshot->RxLeft = MAXULONG;
    if (!Dma->Attached) return STATUS_INVALID_DEVICE_STATE;

    SnapshotRead(Dma, REGION_BTIF, BTIF_IER, &Snapshot->BtifIer,
                 MtkBtifWmtDiagBtifIer, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_BTIF, BTIF_DMA_EN, &Snapshot->BtifDmaEnable,
                 MtkBtifWmtDiagBtifDmaEnable, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_TX, DMA_EN, &Snapshot->TxDmaEnable,
                 MtkBtifWmtDiagTxDmaEnable, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_TX, DMA_INT_EN, &Snapshot->TxInterruptEnable,
                 MtkBtifWmtDiagTxInterruptEnable, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_TX, DMA_VFF_WPT, &Snapshot->TxWpt,
                 MtkBtifWmtDiagTxWpt, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_TX, DMA_VFF_RPT, &Snapshot->TxRpt,
                 MtkBtifWmtDiagTxRpt, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_TX, DMA_VFF_VALID_SIZE, &Snapshot->TxValid,
                 MtkBtifWmtDiagTxValid, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_TX, DMA_VFF_LEFT_SIZE, &Snapshot->TxLeft,
                 MtkBtifWmtDiagTxLeft, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_RX, DMA_EN, &Snapshot->RxDmaEnable,
                 MtkBtifWmtDiagRxDmaEnable, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_RX, DMA_INT_EN, &Snapshot->RxInterruptEnable,
                 MtkBtifWmtDiagRxInterruptEnable, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_RX, DMA_VFF_WPT, &Snapshot->RxWpt,
                 MtkBtifWmtDiagRxWpt, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_RX, DMA_VFF_RPT, &Snapshot->RxRpt,
                 MtkBtifWmtDiagRxRpt, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_RX, DMA_VFF_VALID_SIZE, &Snapshot->RxValid,
                 MtkBtifWmtDiagRxValid, &Snapshot->ReadMask);
    SnapshotRead(Dma, REGION_RX, DMA_VFF_LEFT_SIZE, &Snapshot->RxLeft,
                 MtkBtifWmtDiagRxLeft, &Snapshot->ReadMask);
    return Snapshot->ReadMask == MtkBtifWmtDiagAllReads ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

NTSTATUS MtkBtifDmaRearmRx(MTK_BTIF_DMA *Dma)
{
    NTSTATUS Status;
    if (!Dma || !Dma->Running || Dma->Faulted) return STATUS_DEVICE_NOT_READY;
    if (Dma->Masked) return STATUS_SUCCESS;
    Status = Modify(Dma, REGION_RX, DMA_INT_EN, 0, RX_DMA_INT_BITS);
    return Status == STATUS_SUCCESS ? Status : Fail(Dma, Status);
}

static BOOLEAN ValidCore(const MTK_BTIF_CORE *Core)
{
    return Core && Core->Count <= MTK_BTIF_TX_BYTES && Core->Head < MTK_BTIF_TX_BYTES &&
           Core->Tail < MTK_BTIF_TX_BYTES &&
           ((Core->Head + Core->Count) & (MTK_BTIF_TX_BYTES - 1U)) == Core->Tail;
}

/* hal_dma_send_data with _btif_dma_write's room check folded in. */
static NTSTATUS Send(MTK_BTIF_DMA *Dma, MTK_BTIF_CORE *Core, PULONG Transmitted)
{
    unsigned Room, Pointer, Write, Wrap, Count, Flush, Valid;
    NTSTATUS Status;
    /* "disable Tx IER, in case Tx irq happens, flush bit may be set in irq handler" */
    if ((Status = Modify(Dma, REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT, 0)) != STATUS_SUCCESS)
        return Status;
    if (!Rd(Dma, REGION_TX, DMA_VFF_LEFT_SIZE, &Room) || !Rd(Dma, REGION_TX, DMA_VFF_WPT, &Pointer))
        return STATUS_IO_DEVICE_ERROR;
    if (Room > MTK_BTIF_DMA_VFF_BYTES || !ValidPointer(Pointer)) return STATUS_DEVICE_DATA_ERROR;
    Count = Core->Count < Room ? Core->Count : Room;
    if (Count) {
        Write = Pointer & DMA_PTR_MASK;
        Wrap = Pointer & DMA_PTR_WRAP;
        for (unsigned Index = 0; Index < Count; ++Index)
            Dma->Vff[0][(Write + Index) % MTK_BTIF_DMA_VFF_BYTES] =
                Core->Tx[(Core->Head + Index) & (MTK_BTIF_TX_BYTES - 1U)];
        /* "make sure all data write to memory area tx vfifo locates" */
        Dma->Io.Barrier(Dma->Io.Context);
        Write += Count;
        if (Write >= MTK_BTIF_DMA_VFF_BYTES) {
            Write -= MTK_BTIF_DMA_VFF_BYTES;
            Wrap ^= DMA_PTR_WRAP;
        }
        /* hal_dma_is_tx_allow: wait out a flush once before moving WPT. */
        if (!Rd(Dma, REGION_TX, DMA_FLUSH, &Flush)) return STATUS_IO_DEVICE_ERROR;
        if (Flush & DMA_FLUSH_BIT) {
            Dma->Io.Stall(Dma->Io.Context, TX_ALLOW_US);
            if (!Rd(Dma, REGION_TX, DMA_FLUSH, &Flush)) return STATUS_IO_DEVICE_ERROR;
        }
        if (Flush & DMA_FLUSH_BIT) {
            /* Stock returns 0 without moving WPT; the bytes stay queued and
             * the flush completion interrupt retries the send. */
            Count = 0;
        } else {
            /* "make sure tx dma enabled", then publish WPT. */
            if ((Status = Modify(Dma, REGION_TX, DMA_EN, 0, DMA_EN_BIT)) != STATUS_SUCCESS)
                return Status;
            if ((Status = Wr(Dma, REGION_TX, DMA_VFF_WPT, Write | Wrap)) != STATUS_SUCCESS)
                return Status;
            // A newly published WPT can make progress after a prior partial
            // tail exhausted the stock 512-IRQ flush guard. Start another
            // bounded window only once hardware accepted this publication.
            if (Dma->TxRepeats == MAX_CONTINUOUS_TIMES) Dma->TxRepeats = 0;
            if (!Rd(Dma, REGION_TX, DMA_VFF_VALID_SIZE, &Valid)) return STATUS_IO_DEVICE_ERROR;
            if (Valid > 0 && Valid < 8 && (Status = TxFlush(Dma)) != STATUS_SUCCESS) return Status;
            for (unsigned Index = 0; Index < Count; ++Index) {
                ((volatile UCHAR *)Core->Tx)[Core->Head] = 0; /* as MtkBtifService */
                Core->Head = (Core->Head + 1U) & (MTK_BTIF_TX_BYTES - 1U);
            }
            Core->Count -= Count;
        }
    }
    *Transmitted = Count;
    /* "Enable Tx IER" */
    return Modify(Dma, REGION_TX, DMA_INT_EN, 0, TX_DMA_INTEN_BIT);
}

NTSTATUS MtkBtifDmaSend(MTK_BTIF_DMA *Dma, MTK_BTIF_CORE *Core, PULONG Transmitted)
{
    NTSTATUS Status;
    if (!Transmitted) return STATUS_INVALID_PARAMETER;
    *Transmitted = 0;
    if (!Dma || !Core) return STATUS_INVALID_PARAMETER;
    if (!Dma->Running || Dma->Faulted) return STATUS_DEVICE_NOT_READY;
    if (!ValidCore(Core)) return Fail(Dma, STATUS_DEVICE_DATA_ERROR);
    /* While masked, a send would re-enable the TX IER behind the mask. */
    if (Dma->Masked || !Core->Count) return STATUS_SUCCESS;
    Status = Send(Dma, Core, Transmitted);
    return Status == STATUS_SUCCESS ? Status : Fail(Dma, Status);
}

/* Stock disables the IER and clears the flag on both channels' completion
 * paths (hal_tx_dma_irq_handler, head of hal_rx_dma_irq_handler). Every step
 * is attempted even after a failed one, so a line is never left both raised
 * and unreported. */
NTSTATUS MtkBtifDmaQuiet(MTK_BTIF_DMA *Dma, BOOLEAN *TxLive, BOOLEAN *RxLive)
{
    unsigned Enable, Flag;
    NTSTATUS Status = STATUS_SUCCESS, Step;
    if (!Dma || !TxLive || !RxLive) return STATUS_INVALID_PARAMETER;
    *TxLive = *RxLive = FALSE;
    if (!Dma->Live) return STATUS_SUCCESS;
    Dma->Masked = TRUE;
    if (!Rd(Dma, REGION_TX, DMA_INT_EN, &Enable)) {
        Status = STATUS_IO_DEVICE_ERROR;
    } else if (Enable & TX_DMA_INTEN_BIT) {
        *TxLive = TRUE;
        Status = Wr(Dma, REGION_TX, DMA_INT_EN, Enable & ~TX_DMA_INTEN_BIT);
    }
    if (!Rd(Dma, REGION_TX, DMA_INT_FLAG, &Flag)) {
        Step = STATUS_IO_DEVICE_ERROR;
    } else if (Flag & TX_DMA_INT_FLAG_MASK) {
        *TxLive = TRUE;
        Step = Wr(Dma, REGION_TX, DMA_INT_FLAG, Flag & ~TX_DMA_INT_FLAG_MASK);
    } else {
        Step = STATUS_SUCCESS;
    }
    if (Status == STATUS_SUCCESS) Status = Step;
    if (!Rd(Dma, REGION_RX, DMA_INT_EN, &Enable)) {
        Step = STATUS_IO_DEVICE_ERROR;
    } else if (Enable & RX_DMA_INT_BITS) {
        *RxLive = TRUE;
        Step = Wr(Dma, REGION_RX, DMA_INT_EN, Enable & ~RX_DMA_INT_BITS);
    } else {
        Step = STATUS_SUCCESS;
    }
    if (Status == STATUS_SUCCESS) Status = Step;
    /* RX flags are write-one-to-clear. */
    if (!Rd(Dma, REGION_RX, DMA_INT_FLAG, &Flag)) {
        Step = STATUS_IO_DEVICE_ERROR;
    } else if (Flag & RX_DMA_INT_BITS) {
        *RxLive = TRUE;
        Step = Wr(Dma, REGION_RX, DMA_INT_FLAG, Flag | RX_DMA_INT_BITS);
    } else {
        Step = STATUS_SUCCESS;
    }
    if (Status == STATUS_SUCCESS) Status = Step;
    return Status;
}

/* btif_{tx,rx}_dma_ctrl(DMA_CTRL_DISABLE): set STOP until it reads clear,
 * for at most BTIF_STOP_DMA_TIME. EN clears once the channel has stopped
 * (mtk_uart_apdma_terminate_all of the mainline driver for the same DMA).
 * Stock frees the VFF whatever happened; here the reset that begins the next
 * stock start ends a channel that is still enabled. */
static NTSTATUS StopChannel(MTK_BTIF_DMA *Dma, unsigned Region)
{
    unsigned Stop = DMA_STOP_BIT, Enable;
    for (unsigned Poll = 0; Poll < STOP_POLLS && (Stop & DMA_STOP_BIT); ++Poll) {
        NTSTATUS Status = Modify(Dma, Region, DMA_STOP, 0, DMA_STOP_BIT);
        if (Status != STATUS_SUCCESS) return Status;
        if (!Rd(Dma, Region, DMA_STOP, &Stop)) return STATUS_IO_DEVICE_ERROR;
        if (Stop & DMA_STOP_BIT) Dma->Io.Stall(Dma->Io.Context, STOP_POLL_US);
    }
    if (!Rd(Dma, Region, DMA_EN, &Enable)) return STATUS_IO_DEVICE_ERROR;
    return Enable & DMA_EN_BIT ? ResetChannel(Dma, Region) : STATUS_SUCCESS;
}

static NTSTATUS Disable(MTK_BTIF_DMA *Dma, BOOLEAN Force)
{
    static const struct { unsigned Region, Offset, Clear, Set; } Steps[] = {
        {REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT, 0},
        {REGION_RX, DMA_INT_EN, RX_DMA_INT_BITS, 0},
        {REGION_TX, DMA_STOP, 0, 0},
        {REGION_RX, DMA_STOP, 0, 0},
        /* mtk_uart_apdma_terminate_all: a flag left set would hold its line after
         * the lease is gone, when nobody can reach the channel any more. */
        {REGION_TX, DMA_INT_FLAG, TX_DMA_INT_FLAG_MASK, 0},
        {REGION_RX, DMA_INT_FLAG, 0, RX_DMA_INT_BITS},
        /* hal_btif_{tx,rx}_mode_ctrl(BTIF_MODE_PIO). */
        {REGION_BTIF, BTIF_DMA_EN, BTIF_DMA_EN_TX, 0},
        {REGION_BTIF, BTIF_DMA_EN, BTIF_DMA_EN_RX, 0},
    };
    NTSTATUS First = STATUS_SUCCESS;
    Dma->Masked = TRUE;
    Dma->Running = FALSE;
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Steps); ++Index) {
        NTSTATUS Status = Steps[Index].Offset == DMA_STOP ?
            StopChannel(Dma, Steps[Index].Region) :
            Modify(Dma, Steps[Index].Region, Steps[Index].Offset, Steps[Index].Clear, Steps[Index].Set);
        if (Status != STATUS_SUCCESS) {
            if (First == STATUS_SUCCESS) First = Status;
            if (!Force) return Fail(Dma, First);
        }
    }
    /* A stopped channel clears EN (as after the warm reset); BTIF must no
     * longer request DMA before the VFF memory can be released. */
    NTSTATUS Check = Expect(Dma, REGION_BTIF, BTIF_DMA_EN, BTIF_DMA_EN_TX | BTIF_DMA_EN_RX, 0);
    if (Check == STATUS_SUCCESS) Check = Expect(Dma, REGION_TX, DMA_EN, DMA_EN_BIT, 0);
    if (Check == STATUS_SUCCESS) Check = Expect(Dma, REGION_RX, DMA_EN, DMA_EN_BIT, 0);
    if (Check != STATUS_SUCCESS && First == STATUS_SUCCESS) First = STATUS_IO_TIMEOUT;
    if (First != STATUS_SUCCESS) return Fail(Dma, First);
    Dma->Live = FALSE;
    return STATUS_SUCCESS;
}

/* btif_is_tx_complete (hal_dma_is_tx_complete; tx_done is 1 with
 * MTK_BTIF_ENABLE_CLK_REF_COUNTER) and btif_is_rx_complete
 * (hal_dma_rx_has_pending). */
static NTSTATUS Idle(MTK_BTIF_DMA *Dma, const MTK_BTIF_CORE *Core)
{
    unsigned Valid, Buffered, Enable, Stop, Wpt, Rpt;
    if (!ValidCore(Core)) return STATUS_INVALID_PARAMETER;
    if (Core->Count) return STATUS_DEVICE_BUSY;
    for (unsigned Poll = 0;; ++Poll) {
        if (!Rd(Dma, REGION_TX, DMA_VFF_VALID_SIZE, &Valid) ||
            !Rd(Dma, REGION_TX, DMA_INT_BUF_SIZE, &Buffered))
            return STATUS_IO_DEVICE_ERROR;
        if (!Valid && !Buffered) break;
        if (Poll >= DRAIN_POLLS) return STATUS_DEVICE_BUSY;
        /* The TX interrupt that repeats the tail flush may be disconnected. */
        if (Valid > 0 && Valid < 8) {
            NTSTATUS Status = TxFlush(Dma);
            if (Status != STATUS_SUCCESS) return Status;
        }
        Dma->Io.Stall(Dma->Io.Context, DRAIN_POLL_US);
    }
    if (!Rd(Dma, REGION_RX, DMA_EN, &Enable) || !Rd(Dma, REGION_RX, DMA_STOP, &Stop) ||
        !Rd(Dma, REGION_RX, DMA_VFF_WPT, &Wpt) || !Rd(Dma, REGION_RX, DMA_VFF_RPT, &Rpt) ||
        !Rd(Dma, REGION_RX, DMA_INT_BUF_SIZE, &Buffered))
        return STATUS_IO_DEVICE_ERROR;
    /* A disabled or stopping RX channel is reported as pending by stock. */
    if (!(Enable & DMA_EN_BIT) || (Stop & DMA_STOP_BIT) || Wpt != Rpt || Buffered)
        return STATUS_DEVICE_BUSY;
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtifDmaStop(MTK_BTIF_DMA *Dma, const MTK_BTIF_CORE *Core)
{
    if (!Dma) return STATUS_INVALID_PARAMETER;
    if (!Dma->Live) return STATUS_SUCCESS;
    if (Dma->Running && !Dma->Faulted) {
        NTSTATUS Status = Idle(Dma, Core);
        if (Status != STATUS_SUCCESS) return Status;
    }
    return Disable(Dma, FALSE);
}

NTSTATUS MtkBtifDmaHalt(MTK_BTIF_DMA *Dma)
{
    if (!Dma) return STATUS_INVALID_PARAMETER;
    return Dma->Live ? Disable(Dma, TRUE) : STATUS_SUCCESS;
}
