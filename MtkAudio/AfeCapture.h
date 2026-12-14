// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AFE_CAPTURE_H
#define MTK_AFE_CAPTURE_H

#include "AfeFormatUpdate.h"
#include "AfePosition.h"

typedef struct {
    uint64_t DmaBase;
    uint32_t BufferBytes;
    uint32_t PeriodBytes;
} MTK_AFE_CAPTURE_BUFFER;

typedef enum {
    MtkAfeCaptureOk,
    MtkAfeCaptureInvalid,
    MtkAfeCaptureWrongState,
    MtkAfeCaptureTransportError,
    MtkAfeCaptureReadbackFailed,
    MtkAfeCaptureCursorUnstable
} MTK_AFE_CAPTURE_STATUS;

typedef struct {
    MTK_AFE_CAPTURE_STATUS Code;
    uint32_t Register;
    int32_t TransportStatus;
} MTK_AFE_CAPTURE_RESULT;

/* Configure the stopped VUL12 capture DMA for 48 kHz stereo S16.
 * Use the same AFE mapping owner and serialized I/O as playback. The owner
 * retains the DMA allocation through partial programming failures. */
MTK_AFE_CAPTURE_RESULT MtkAfeVul12Configure(
    const MTK_AFE_CAPTURE_BUFFER *Buffer, const MTK_AFE_FORMAT_IO *Io);

/* Read the active capture position relative to this cyclic buffer. The
 * owner serializes a running stream against stop, power loss and teardown. */
MTK_AFE_CAPTURE_RESULT MtkAfeVul12Position(
    const MTK_AFE_CAPTURE_BUFFER *Buffer, const MTK_AFE_FORMAT_IO *Io,
    MTK_AFE_POSITION *Position);

#endif
