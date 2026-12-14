// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SD_COMMAND_H
#define MTK_SD_COMMAND_H

#include "SdDma.h"

#define MTK_SD_COMMAND_IRQ_READY (1U << 8)
#define MTK_SD_COMMAND_IRQ_TIMEOUT (1U << 9)
#define MTK_SD_COMMAND_IRQ_CRC (1U << 10)
#define MTK_SD_COMMAND_IRQ_MASK \
    (MTK_SD_COMMAND_IRQ_READY | MTK_SD_COMMAND_IRQ_TIMEOUT | MTK_SD_COMMAND_IRQ_CRC)

typedef enum {
    MtkSdResponseNone = 0,
    MtkSdResponseShort,
    MtkSdResponseLong,
    MtkSdResponseR3,
    MtkSdResponseR4,
    MtkSdResponseBusy
} MTK_SD_COMMAND_RESPONSE;

typedef struct {
    uint32_t Argument;
    uint16_t BlockBytes;
    uint16_t Blocks;
    uint8_t Index;
    MTK_SD_COMMAND_RESPONSE Response;
    bool AutoStop;
    bool Write;
} MTK_SD_COMMAND_REQUEST;

typedef enum {
    MtkSdCommandIdle = 0,
    MtkSdCommandResponse,
    MtkSdCommandCardBusy
} MTK_SD_COMMAND_PHASE;

typedef enum {
    MtkSdCommandReady,
    MtkSdCommandPending,
    MtkSdCommandComplete,
    MtkSdCommandTimeout,
    MtkSdCommandCrcError,
    MtkSdCommandCanceled,
    MtkSdCommandRemoved,
    MtkSdCommandUnavailable,
    MtkSdCommandInvalid,
    MtkSdCommandBusBusy
} MTK_SD_COMMAND_RESULT;

typedef struct {
    const MTK_SD_DMA_IO *Io;
    MTK_SD_COMMAND_PHASE Phase;
    MTK_SD_COMMAND_RESPONSE Response;
    uint32_t ResponseWords[4];
    bool NeedsReset;
} MTK_SD_COMMAND;

/* Check the controller before preparing a transfer. A busy bus has not
 * accepted the command. An unreadable register marks the engine for reset. */
MTK_SD_COMMAND_RESULT
MtkSdCheckCommandBus(MTK_SD_COMMAND *Command, const MTK_SD_DMA_IO *Io,
                     const MTK_SD_COMMAND_REQUEST *Request);

/*
 * Zero-initialize Command and serialize calls with controller interrupt
 * handling. The caller retains Io and clocks and prepares the data path
 * before issuing a data command. Stop is the same lifecycle signal as for DMA.
 * The caller owns INTEN and must retire captured events before reuse.
 * When NeedsReset is set, reset the controller and drain its interrupts
 * before zeroing Command and issuing another request.
 */
MTK_SD_COMMAND_RESULT
MtkSdIssueCommand(MTK_SD_COMMAND *Command, const MTK_SD_DMA_IO *Io,
                 const MTK_SD_COMMAND_REQUEST *Request);

/*
 * Delivers each terminal result once. For R1b/R5b, call again while DAT0 is
 * low, even without another interrupt. On success ResponseWords contains
 * the little-endian SDHCI response payload expected by SDPORT, with the
 * CRC/end byte removed from a long response. Read it before issuing again.
 */
MTK_SD_COMMAND_RESULT
MtkSdUpdateCommand(MTK_SD_COMMAND *Command, uint32_t CapturedEvents,
                  MTK_SD_DMA_STOP Stop);

#endif
