// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SD_DMA_H
#define MTK_SD_DMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MTK_SD_DMA_MAX_DESCRIPTORS 1024U
#define MTK_SD_DMA_GPD_BYTES 28U
#define MTK_SD_DMA_BD_BYTES 16U
#define MTK_SD_DMA_TABLE_BYTES (2U * MTK_SD_DMA_GPD_BYTES + MTK_SD_DMA_MAX_DESCRIPTORS * MTK_SD_DMA_BD_BYTES)
#define MTK_SD_DMA_MAX_ADDRESS ((UINT64_C(1) << 36) - UINT64_C(1))

typedef struct {
    uint64_t Address;
    uint32_t Length;
} MTK_SD_DMA_SEGMENT;

/*
 * Build the MTK MSDC descriptor chain for a card-to-memory transfer. The
 * caller owns the stopped DMA engine, coherent table and mapped segments.
 * Rejected inputs leave the table untouched. Publish memory before DMA start.
 */
bool
MtkSdBuildDmaChain(
    uint8_t *Table,
    size_t TableBytes,
    uint64_t TableAddress,
    const MTK_SD_DMA_SEGMENT *Segments,
    size_t SegmentCount,
    uint32_t TransferBytes
    );

#define MTK_SD_DMA_IRQ_COMPLETE (1U << 12)
#define MTK_SD_DMA_IRQ_TIMEOUT (1U << 14)
#define MTK_SD_DMA_IRQ_CRC (1U << 15)
#define MTK_SD_DMA_IRQ_BD_CHECKSUM (1U << 17)
#define MTK_SD_DMA_IRQ_GPD_CHECKSUM (1U << 18)
#define MTK_SD_DMA_IRQ_PROTECT (1U << 19)
#define MTK_SD_DMA_IRQ_MASK (MTK_SD_DMA_IRQ_COMPLETE | MTK_SD_DMA_IRQ_TIMEOUT | \
                             MTK_SD_DMA_IRQ_CRC | MTK_SD_DMA_IRQ_BD_CHECKSUM | \
                             MTK_SD_DMA_IRQ_GPD_CHECKSUM | MTK_SD_DMA_IRQ_PROTECT)

typedef enum {
    MtkSdDmaIdle = 0,
    MtkSdDmaArmed,
    MtkSdDmaRunning,
    MtkSdDmaDraining
} MTK_SD_DMA_PHASE;

typedef enum {
    MtkSdDmaReady,
    MtkSdDmaPending,
    MtkSdDmaComplete,
    MtkSdDmaTimeout,
    MtkSdDmaCrcError,
    MtkSdDmaHardwareError,
    MtkSdDmaCanceled,
    MtkSdDmaRemoved,
    MtkSdDmaUnavailable,
    MtkSdDmaInvalid
} MTK_SD_DMA_RESULT;

typedef enum {
    MtkSdDmaKeepRunning = 0,
    MtkSdDmaCancel,
    MtkSdDmaMediaRemoved,
    MtkSdDmaDeadline
} MTK_SD_DMA_STOP;

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *Context, uint32_t Offset);
    void (*Write32)(void *Context, uint32_t Offset, uint32_t Value);
    void (*Fence)(void *Context);
} MTK_SD_DMA_IO;

typedef struct {
    MTK_SD_DMA_IO Io;
    MTK_SD_DMA_PHASE Phase;
    MTK_SD_DMA_RESULT Result;
} MTK_SD_DMA;

/*
 * Initialize Transfer to zero and serialize all calls with the slot's
 * command and interrupt handling. Retain clocks, DMA table and mappings
 * while Phase is non-idle. The caller handles command response and card
 * lifecycle, interrupt delivery, and any DMA mapping/cache maintenance.
 * Captured events belong to the current request and must be retired before
 * arming a successor. If STOP stalls, retain the buffers until platform
 * recovery has quiesced the engine and Update reports the terminal result.
 */
MTK_SD_DMA_RESULT
MtkSdArmDma(
    MTK_SD_DMA *Transfer,
    const MTK_SD_DMA_IO *Io,
    uint8_t *Table,
    size_t TableBytes,
    uint64_t TableAddress,
    const MTK_SD_DMA_SEGMENT *Segments,
    size_t SegmentCount,
    uint32_t TransferBytes
    );

/* Start after a successful data command response. */
MTK_SD_DMA_RESULT MtkSdStartDma(MTK_SD_DMA *Transfer);

/* A terminal result is returned once, after the engine has stopped. */
MTK_SD_DMA_RESULT MtkSdUpdateDma(MTK_SD_DMA *Transfer, uint32_t CapturedEvents,
                                   MTK_SD_DMA_STOP Stop);

/*
 * Crash dump and hibernation transfers: at most MTK_SD_DUMP_BYTES, so a
 * chain of at most MTK_SD_DUMP_DESCRIPTORS (one per page, plus one split
 * of a run longer than a descriptor) in MTK_SD_DUMP_TABLE_BYTES.
 */
#define MTK_SD_DUMP_BYTES 0x10000U
#define MTK_SD_DUMP_DESCRIPTORS (MTK_SD_DUMP_BYTES / 0x1000U + 2U)
#define MTK_SD_DUMP_TABLE_BYTES (2U * MTK_SD_DMA_GPD_BYTES + MTK_SD_DUMP_DESCRIPTORS * MTK_SD_DMA_BD_BYTES)

/*
 * PIO data through the MSDC FIFO with MSDC_CFG bit 3 set, in whole words as
 * the firmware moves all of its data. MSDC_FIFOCS bits 7:0 count the bytes
 * RXDATA holds and bits 23:16 the bytes TXDATA holds, of MTK_SD_FIFO_BYTES.
 * With the asynchronous FIFO the transfer-complete bit can come before the
 * last words, so the phase ends when both are in, within
 * MTK_SD_FIFO_DRAIN_POLLS calls after the bit.
 */
#define MTK_SD_FIFO_BYTES 128U
#define MTK_SD_FIFO_DRAIN_POLLS 1000U
#define MTK_SD_FIFO_STATUS 0x014U
#define MTK_SD_FIFO_TX 0x018U
#define MTK_SD_FIFO_RX 0x01cU
#define MTK_SD_FIFO_CLEAR (1U << 31)

typedef struct {
    uint8_t *Buffer;     /* Bytes long; written for a read, read for a write */
    uint32_t Bytes;      /* a nonzero multiple of 4 */
    uint32_t Offset;
    uint32_t DrainPolls;
    bool Write;
    bool Complete;
} MTK_SD_FIFO;

/* One pass: Pending, Complete, or Timeout, CrcError, HardwareError and
 * Unavailable, after which the caller clears the FIFO. */
MTK_SD_DMA_RESULT MtkSdServiceFifo(MTK_SD_FIFO *Fifo, const MTK_SD_DMA_IO *Io);

#endif
