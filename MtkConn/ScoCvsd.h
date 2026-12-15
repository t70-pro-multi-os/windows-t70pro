// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_SCO_CVSD_H
#define MTK_CONN_SCO_CVSD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MTK_HFP_CVSD_TX_HISTORY 24U
#define MTK_HFP_CVSD_RX_HISTORY 191U

typedef struct {
    int32_t Accumulator;
    uint32_t Step;
    uint8_t LastBit, RunLength;
} MTK_HFP_CVSD_STATE;

typedef struct {
    MTK_HFP_CVSD_STATE State;
    int16_t History[MTK_HFP_CVSD_TX_HISTORY];
} MTK_HFP_CVSD_ENCODER;

typedef struct {
    MTK_HFP_CVSD_STATE State;
    int16_t History[MTK_HFP_CVSD_RX_HISTORY];
    unsigned Next;
} MTK_HFP_CVSD_DECODER;

/* One independent state per direction. Each signed 8 kHz PCM frame maps
 * to one 64 kbit/s CVSD octet, with the first decision in bit zero. */
void MtkHfpCvsdResetEncoder(MTK_HFP_CVSD_ENCODER *Encoder);
void MtkHfpCvsdResetDecoder(MTK_HFP_CVSD_DECODER *Decoder);
void MtkHfpCvsdEncode(MTK_HFP_CVSD_ENCODER *Encoder, const int16_t *Samples,
                      uint8_t *Bytes, size_t Frames);
void MtkHfpCvsdDecode(MTK_HFP_CVSD_DECODER *Decoder, const uint8_t *Bytes,
                      int16_t *Samples, size_t Frames);
void MtkHfpCvsdConceal(MTK_HFP_CVSD_DECODER *Decoder, int16_t *Samples, size_t Frames);

#ifdef __cplusplus
}
#endif
#endif
