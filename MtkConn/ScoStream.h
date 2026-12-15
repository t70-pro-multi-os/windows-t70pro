// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_SCO_STREAM_H
#define MTK_CONN_SCO_STREAM_H

#include <stdbool.h>
#include <stdint.h>

#define MTK_SCO_RX 1U
#define MTK_SCO_TX 2U
#define MTK_SCO_CVSD 1U
#define MTK_SCO_MSBC 2U
#define MTK_SCO_TX_BYTES 60U
#define MTK_SCO_RX_BYTES 30U
#define MTK_SCO_TX_QUEUE 18U
#define MTK_SCO_RX_QUEUE 64U

typedef struct {
    uint8_t Data[MTK_SCO_RX_BYTES];
    uint16_t Valid;
} MTK_SCO_RX_BLOCK;

typedef struct {
    unsigned Directions, Codec;
    unsigned TxHead, TxCount, RxHead, RxCount;
    uint64_t TxBytesCopied;
    uint32_t RxEpoch, RxBlockEpoch[MTK_SCO_RX_QUEUE];
    bool FirstRx;
    uint8_t Tx[MTK_SCO_TX_QUEUE][MTK_SCO_TX_BYTES];
    MTK_SCO_RX_BLOCK Rx[MTK_SCO_RX_QUEUE];
} MTK_SCO_STREAM;

typedef struct {
    void *Context;
    bool (*Read)(void *Context, uint32_t Offset, unsigned Width, uint32_t *Value);
    bool (*Write)(void *Context, uint32_t Offset, unsigned Width, uint32_t Value);
} MTK_SCO_STREAM_IO;

typedef enum {
    MtkScoInterruptNone,
    MtkScoInterruptReleased,
    MtkScoInterruptFault
} MTK_SCO_INTERRUPT_RESULT;

/* Serialize all calls. Start takes a zeroed or stopped stream. The owner
 * opens the interrupt gate after start and closes it before stopping. */
bool MtkScoStreamStart(MTK_SCO_STREAM *Stream, unsigned Directions, unsigned Codec);
void MtkScoStreamStop(MTK_SCO_STREAM *Stream);
/* Discard a validated subset of the leased queues and restart RX continuity. */
void MtkScoStreamResetDirections(MTK_SCO_STREAM *Stream, unsigned Directions);
bool MtkScoStreamQueueTx(MTK_SCO_STREAM *Stream, const uint8_t *Blocks, unsigned Count);
/* Optional Epochs distinguish continuity after a dropped hardware batch. */
unsigned MtkScoStreamReadRx(MTK_SCO_STREAM *Stream, MTK_SCO_RX_BLOCK *Blocks,
                            uint32_t *Epochs, unsigned Capacity);

/* Use ordered volatile accesses in the I/O callbacks. The owner closes the
 * gate and retires the stream on MtkScoInterruptFault. */
MTK_SCO_INTERRUPT_RESULT MtkScoStreamInterrupt(MTK_SCO_STREAM *Stream, const MTK_SCO_STREAM_IO *Io);

#endif
