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
/* Bounded TX flush completion (replaces stock's refiring IRQ, see below). */
#define FLUSH_POLLS 100U
#define FLUSH_POLL_US 10U
/* hal_tx_dma_irq_handler MAX_CONTINUOUS_TIMES: acknowledgements without
 * progress before the line is given up as stuck. */
#define REPEAT_LIMIT 512U
/* Bounded btif_is_tx_complete wait at a clean stop. */
#define DRAIN_POLLS 50U
#define DRAIN_POLL_US 100U

static NTSTATUS Fail(MTK_BTIF_DMA *Dma, NTSTATUS Status)
{
    Dma->Faulted = TRUE;
    return Status;
}

/* BTIF_READ32. A read of all ones is an absent or clock-gated target. */
static BOOLEAN Rd(MTK_BTIF_DMA *Dma, unsigned Region, unsigned Offset, unsigned *Value)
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

/* hal_btif_dma_hw_init for one direction, then hal_btif_dma_ctrl(ENABLE) and
 * hal_btif_{tx,rx}_mode_ctrl(BTIF_MODE_DMA), as _btif_{tx,rx}_dma_setup. */
static NTSTATUS SetupChannel(MTK_BTIF_DMA *Dma, unsigned Region)
{
    const BOOLEAN Tx = Region == REGION_TX;
    const ULONGLONG Logical = Dma->Logical[Channel(Region)];
    unsigned Value, Count = 0;
    NTSTATUS Status = Modify(Dma, Region, DMA_RST, 0, DMA_WARM_RST);
    if (Status != STATUS_SUCCESS) return Status;
    do {
        if (!Rd(Dma, Region, DMA_EN, &Value)) return STATUS_IO_DEVICE_ERROR;
        if (!(Value & DMA_EN_BIT)) break;
        Dma->Io.Stall(Dma->Io.Context, RESET_POLL_US);
        Count++;
    } while (Count < RESET_POLLS);
    if (Count >= RESET_POLLS) {
        /* "If soft reset is failed, do hard reset." */
        if ((Status = Modify(Dma, Region, DMA_RST, 0, DMA_HARD_RST)) != STATUS_SUCCESS ||
            (Status = Modify(Dma, Region, DMA_RST, DMA_HARD_RST, 0)) != STATUS_SUCCESS)
            return Status;
        /* Stock continues blindly; never program a VFF under a running channel. */
        if (!Rd(Dma, Region, DMA_EN, &Value)) return STATUS_IO_DEVICE_ERROR;
        if (Value & DMA_EN_BIT) return STATUS_IO_TIMEOUT;
    }
    if ((Status = Wr(Dma, Region, DMA_VFF_ADDR, (unsigned)Logical)) != STATUS_SUCCESS ||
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
    unsigned Ier;
    NTSTATUS Status;
    if (!Dma || !Dma->Attached || Dma->Live || Dma->Faulted) return STATUS_INVALID_DEVICE_STATE;
    Dma->Masked = Dma->TxIerSaved = FALSE;
    Dma->TxRepeats = Dma->RxEmpty = 0;
    /* _btif_controller_setup registers the BTIF IRQ and disables it before
     * the DMA channels start; with one Windows line per source the same
     * effect is a masked BTIF IER. MtkBtifCore keeps its view in CoreIer. */
    if (!Rd(Dma, REGION_BTIF, BTIF_IER, &Ier)) return Fail(Dma, STATUS_IO_DEVICE_ERROR);
    if ((Status = Wr(Dma, REGION_BTIF, BTIF_IER, Ier & ~3U)) != STATUS_SUCCESS ||
        (Status = Expect(Dma, REGION_BTIF, BTIF_IER, MAXULONG, Ier & ~3U)) != STATUS_SUCCESS)
        return Fail(Dma, Status);
    Dma->CoreIer = Ier & 3U;
    Dma->Shadow = TRUE;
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

/* hal_tx_dma_irq_handler. */
static NTSTATUS TxInterrupt(MTK_BTIF_DMA *Dma, BOOLEAN *Claimed)
{
    unsigned Flag, Enable, Length, Valid, Left;
    NTSTATUS Status;
    if (!Rd(Dma, REGION_TX, DMA_INT_FLAG, &Flag) || !Rd(Dma, REGION_TX, DMA_INT_EN, &Enable))
        return STATUS_IO_DEVICE_ERROR;
    *Claimed = (Flag & Enable & TX_DMA_INT_FLAG_MASK) != 0;
    if (!Rd(Dma, REGION_TX, DMA_VFF_LEN, &Length) ||
        !Rd(Dma, REGION_TX, DMA_VFF_VALID_SIZE, &Valid) ||
        !Rd(Dma, REGION_TX, DMA_VFF_LEFT_SIZE, &Left))
        return STATUS_IO_DEVICE_ERROR;
    if (Length != MTK_BTIF_DMA_VFF_BYTES || Left > Length || Valid > Length)
        return STATUS_DEVICE_DATA_ERROR;
    if (Valid > 0 && Valid < 8) {
        /*
         * Stock flushes and leaves the flag set, so the line refires until the
         * tail drains or 512 refires mask it. Instead wait a bounded 1 ms for
         * the flush (7 bytes need microseconds), then complete as stock does;
         * a tail that does not drain is masked and fails the device.
         */
        if ((Status = TxFlush(Dma)) != STATUS_SUCCESS) return Status;
        for (unsigned Poll = 0; Valid && Poll < FLUSH_POLLS; ++Poll) {
            Dma->Io.Stall(Dma->Io.Context, FLUSH_POLL_US);
            if (!Rd(Dma, REGION_TX, DMA_VFF_VALID_SIZE, &Valid)) return STATUS_IO_DEVICE_ERROR;
        }
        if (!Rd(Dma, REGION_TX, DMA_VFF_LEFT_SIZE, &Left)) return STATUS_IO_DEVICE_ERROR;
        if (Valid) {
            (void)Modify(Dma, REGION_TX, DMA_INT_FLAG, TX_DMA_INT_FLAG_MASK, 0);
            (void)Modify(Dma, REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT, 0);
            return STATUS_IO_TIMEOUT;
        }
    }
    if (!Valid) {
        /* An empty VFF must report all of it left, else the flag would refire. */
        if (Length != Left) return STATUS_DEVICE_DATA_ERROR;
        Dma->TxRepeats = 0;
        /* "vFIFO data has been read by DMA controller, just disable tx dma's irq" */
        if ((Status = Modify(Dma, REGION_TX, DMA_INT_FLAG, TX_DMA_INT_FLAG_MASK, 0)) != STATUS_SUCCESS)
            return Status;
        return Modify(Dma, REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT, 0);
    }
    /* Stock logs a spurious IRQ and leaves a set flag asserting the line. A
     * flag left from before the last WPT update is acknowledged instead; the
     * threshold sets it again once the VFF drains, with the IER still on.
     * A flag that keeps returning without the VFF draining is a stuck line. */
    if (!*Claimed) return STATUS_SUCCESS;
    if (++Dma->TxRepeats >= REPEAT_LIMIT) return STATUS_IO_TIMEOUT;
    return Modify(Dma, REGION_TX, DMA_INT_FLAG, TX_DMA_INT_FLAG_MASK, 0);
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

/* The controller interrupt is masked in DMA mode; if it was found enabled,
 * mask it again and claim it. */
static NTSTATUS ControllerInterrupt(MTK_BTIF_DMA *Dma, BOOLEAN *Claimed)
{
    unsigned Ier;
    if (!Rd(Dma, REGION_BTIF, BTIF_IER, &Ier)) return STATUS_IO_DEVICE_ERROR;
    *Claimed = (Ier & 3U) != 0;
    return *Claimed ? Wr(Dma, REGION_BTIF, BTIF_IER, Ier & ~3U) : STATUS_SUCCESS;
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
        if (Line == MTK_BTIF_LINE_BTIF) Status = ControllerInterrupt(Dma, &Result->Claimed);
        else if (Line == MTK_BTIF_LINE_TX_DMA) Status = TxInterrupt(Dma, &Result->Claimed);
        else if (Line == MTK_BTIF_LINE_RX_DMA) Status = RxAcknowledge(Dma, &Result->Claimed);
        if (Status != STATUS_SUCCESS) return Fail(Dma, Status);
    }
    Status = RxDrain(Dma, Rx, Capacity, Result);
    if (Status != STATUS_SUCCESS) return Fail(Dma, Status);
    if (First && Line == MTK_BTIF_LINE_RX_DMA && Result->Claimed) {
        /* An RX flag that keeps returning with no data would refire forever;
         * the RX IER stays disabled from the acknowledgement. */
        if (Result->Received) Dma->RxEmpty = 0;
        else if (++Dma->RxEmpty >= REPEAT_LIMIT) return Fail(Dma, STATUS_DEVICE_DATA_ERROR);
    }
    return STATUS_SUCCESS;
}

static VOID SnapshotRead(const MTK_BTIF_DMA *Dma, ULONG Region, ULONG Offset,
                         PULONG Value, ULONG Bit, PULONG ReadMask)
{
    ULONG Read = MAXULONG;
    *Value = MAXULONG;
    if (Dma->Io.Read(Dma->Io.Context, Region, Offset, &Read) == 0 && Read != MAXULONG) {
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
    if (!Dma->Attached || !Dma->Live || !Dma->Io.Read) return STATUS_INVALID_DEVICE_STATE;

    /* These are reads of controls and VFF positions/counts. Do not read the
       W1C interrupt flags in a failure diagnostic. */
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
            if ((Status = Modify(Dma, REGION_TX, DMA_EN, 0, DMA_EN_BIT)) != STATUS_SUCCESS ||
                (Status = Wr(Dma, REGION_TX, DMA_VFF_WPT, Write | Wrap)) != STATUS_SUCCESS)
                return Status;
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

NTSTATUS MtkBtifDmaMask(MTK_BTIF_DMA *Dma)
{
    unsigned Enable;
    NTSTATUS Status;
    if (!Dma || !Dma->Running || Dma->Faulted) return STATUS_DEVICE_NOT_READY;
    if (!Dma->Masked) {
        if (!Rd(Dma, REGION_TX, DMA_INT_EN, &Enable)) return Fail(Dma, STATUS_IO_DEVICE_ERROR);
        Dma->TxIerSaved = (Enable & TX_DMA_INTEN_BIT) != 0;
    }
    Dma->Masked = TRUE;
    if ((Status = Modify(Dma, REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT, 0)) != STATUS_SUCCESS ||
        (Status = Modify(Dma, REGION_RX, DMA_INT_EN, RX_DMA_INT_BITS, 0)) != STATUS_SUCCESS ||
        (Status = Expect(Dma, REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT, 0)) != STATUS_SUCCESS ||
        (Status = Expect(Dma, REGION_RX, DMA_INT_EN, RX_DMA_INT_BITS, 0)) != STATUS_SUCCESS)
        return Fail(Dma, Status);
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtifDmaUnmask(MTK_BTIF_DMA *Dma)
{
    NTSTATUS Status = STATUS_SUCCESS;
    if (!Dma || !Dma->Running || Dma->Faulted) return STATUS_DEVICE_NOT_READY;
    if (!Dma->Masked) return STATUS_SUCCESS;
    if (Dma->TxIerSaved) Status = Modify(Dma, REGION_TX, DMA_INT_EN, 0, TX_DMA_INTEN_BIT);
    /* The RX IER is enabled by default (hal_btif_dma_hw_init). */
    if (Status == STATUS_SUCCESS) Status = Modify(Dma, REGION_RX, DMA_INT_EN, 0, RX_DMA_INT_BITS);
    if (Status == STATUS_SUCCESS)
        Status = Expect(Dma, REGION_RX, DMA_INT_EN, RX_DMA_INT_BITS, RX_DMA_INT_BITS);
    if (Status != STATUS_SUCCESS) return Fail(Dma, Status);
    Dma->Masked = Dma->TxIerSaved = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS MtkBtifDmaAsserted(MTK_BTIF_DMA *Dma, ULONG Line, BOOLEAN *Asserted)
{
    unsigned Flag, Enable;
    if (!Asserted) return STATUS_INVALID_PARAMETER;
    *Asserted = FALSE;
    if (!Dma || Line > MTK_BTIF_LINE_RX_DMA) return STATUS_INVALID_PARAMETER;
    if (Line == MTK_BTIF_LINE_NONE) return STATUS_SUCCESS;
    if (Line == MTK_BTIF_LINE_BTIF) {
        if (!Rd(Dma, REGION_BTIF, BTIF_IER, &Enable)) return STATUS_IO_DEVICE_ERROR;
        *Asserted = (Enable & 3U) != 0;
        return STATUS_SUCCESS;
    }
    const unsigned Region = Line == MTK_BTIF_LINE_TX_DMA ? REGION_TX : REGION_RX;
    const unsigned Bits = Line == MTK_BTIF_LINE_TX_DMA ? TX_DMA_INT_FLAG_MASK : RX_DMA_INT_BITS;
    if (!Rd(Dma, Region, DMA_INT_FLAG, &Flag) || !Rd(Dma, Region, DMA_INT_EN, &Enable))
        return STATUS_IO_DEVICE_ERROR;
    *Asserted = (Flag & Enable & Bits) != 0;
    return STATUS_SUCCESS;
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
 * for at most BTIF_STOP_DMA_TIME. Stock reports success after a timeout;
 * here a timeout is a failure. */
static NTSTATUS StopChannel(MTK_BTIF_DMA *Dma, unsigned Region)
{
    unsigned Stop;
    for (unsigned Poll = 0; Poll < STOP_POLLS; ++Poll) {
        NTSTATUS Status = Modify(Dma, Region, DMA_STOP, 0, DMA_STOP_BIT);
        if (Status != STATUS_SUCCESS) return Status;
        if (!Rd(Dma, Region, DMA_STOP, &Stop)) return STATUS_IO_DEVICE_ERROR;
        if (!(Stop & DMA_STOP_BIT)) return STATUS_SUCCESS;
        Dma->Io.Stall(Dma->Io.Context, STOP_POLL_US);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Disable(MTK_BTIF_DMA *Dma, BOOLEAN Force)
{
    static const struct { unsigned Region, Offset, Clear; } Steps[] = {
        {REGION_TX, DMA_INT_EN, TX_DMA_INTEN_BIT},
        {REGION_RX, DMA_INT_EN, RX_DMA_INT_BITS},
        {REGION_TX, DMA_STOP, 0},
        {REGION_RX, DMA_STOP, 0},
        /* hal_btif_{tx,rx}_mode_ctrl(BTIF_MODE_PIO): MtkBtifCore's idle check
         * and its control restore require BTIF DMA_EN bits 0/1 clear. */
        {REGION_BTIF, BTIF_DMA_EN, BTIF_DMA_EN_TX},
        {REGION_BTIF, BTIF_DMA_EN, BTIF_DMA_EN_RX},
    };
    NTSTATUS First = STATUS_SUCCESS;
    Dma->Masked = TRUE;
    Dma->Running = FALSE;
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Steps); ++Index) {
        NTSTATUS Status = Steps[Index].Offset == DMA_STOP ?
            StopChannel(Dma, Steps[Index].Region) :
            Modify(Dma, Steps[Index].Region, Steps[Index].Offset, Steps[Index].Clear, 0);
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
