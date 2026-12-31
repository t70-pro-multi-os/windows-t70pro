/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_ISP_H
#define MTK_CAMERA_ISP_H

#include <stdint.h>

/* Software image pipeline for raw Bayer frames written by the camera DMA.
 * Integer only (the kernel build uses general registers only) and free of
 * allocation: the caller owns every buffer, including the plan scratch.
 *
 * Raw input -> black level -> bounded white balance -> colour matrix
 * and digital gain -> gamma LUT -> 8-bit RGB -> BT.601/BT.709 limited
 * range NV12 or YUY2. When the source has at least as many 2x2 Bayer quads
 * as output pixels in both directions, every output pixel is the mean of
 * the quads it covers (no demosaic interpolation, no aliasing at the bin
 * factor). Otherwise each output pixel takes the edge-aware demosaic of its
 * nearest source pixel. Output rows can be converted in bands, in any order
 * and on different threads, from one shared read-only plan. */

#define MTK_ISP_MAX_SOURCE_WIDTH 4224u
#define MTK_ISP_MAX_SOURCE_HEIGHT 3168u
#define MTK_ISP_MAX_OUTPUT_WIDTH 4224u
#define MTK_ISP_MAX_OUTPUT_HEIGHT 3168u
#define MTK_ISP_LINEAR_MAX 4095u
#define MTK_ISP_HISTOGRAM_BINS 64u

typedef enum {
    MtkIspOk = 0,
    MtkIspInvalid,
    MtkIspUnsupported
} MTK_ISP_STATUS;

typedef enum {
    MtkIspRawMipi10 = 0,   /* CSI-2 RAW10: four high bytes, then a byte of 2-bit lows */
    MtkIspRawPacked10 = 1, /* LSB-first 10-bit bitstream */
    MtkIspRaw16 = 2        /* little-endian 16-bit words, sample in bits 0..9 */
} MTK_ISP_RAW_LAYOUT;

/* Colour of the top-left sample of the source frame (after any crop). */
typedef enum {
    MtkIspBayerRggb = 0,
    MtkIspBayerGrbg = 1,
    MtkIspBayerGbrg = 2,
    MtkIspBayerBggr = 3
} MTK_ISP_BAYER;

typedef enum {
    MtkIspNv12 = 0,
    MtkIspYuy2 = 1
} MTK_ISP_PIXEL_FORMAT;

typedef enum {
    MtkIspRotationNone = 0,
    MtkIspRotationClockwise90 = 1,
    MtkIspRotationCounterClockwise90 = 2,
    MtkIspRotation180 = 3
} MTK_ISP_ROTATION;

static inline int MtkIspRotationSwapsAxes(MTK_ISP_ROTATION Rotation)
{
    return Rotation == MtkIspRotationClockwise90 || Rotation == MtkIspRotationCounterClockwise90;
}

/* One signed shadow bias per two-pixel Bayer pair for the measured
 * periodic component. Stored only for the lifetime of the input frame. */
#define MTK_ISP_ROW_PERIOD 20u
typedef struct {
    uint16_t Black;
    int8_t Offset[MTK_ISP_ROW_PERIOD][2];
} MTK_ISP_ROW_BIAS;

/* Complex coefficients for 20- and 10-position brightness components.
 * Each pair encodes amplitude and phase in Q8 sample codes. Both use the
 * same complete 20-position blocks, including the same linear detrending. */
typedef struct {
    int32_t CosQ8, SinQ8, Period10CosQ8, Period10SinQ8;
    uint32_t Samples;
} MTK_ISP_PERIODIC_COMPONENT;

typedef struct {
    const uint8_t *Data;
    uint32_t Bytes;          /* mapped length of Data */
    uint32_t Width, Height;  /* full frame written by the DMA */
    uint32_t Stride;         /* bytes per row */
    MTK_ISP_RAW_LAYOUT Layout;
    MTK_ISP_BAYER Order;     /* of pixel (0,0) of the full frame */
    const MTK_ISP_ROW_BIAS *Bias; /* optional, same correction for still and preview */
} MTK_ISP_RAW_FRAME;

int MtkIspMeasureRowBias(const MTK_ISP_RAW_FRAME *Raw, uint32_t BlackLevel, MTK_ISP_ROW_BIAS *Bias);

typedef struct {
    uint8_t *Plane0;         /* NV12 luma or YUY2 */
    uint32_t Stride0;
    uint8_t *Plane1;         /* NV12 interleaved CbCr; NULL for YUY2 */
    uint32_t Stride1;
    uint32_t Bytes0, Bytes1; /* writable length of each plane */
} MTK_ISP_OUTPUT;

typedef struct {
    /* Source crop inside the raw frame, in pixels; X/Y/Width/Height even. */
    uint32_t CropX, CropY, CropWidth, CropHeight;
    uint32_t OutputWidth, OutputHeight;  /* both even */
    MTK_ISP_ROTATION Rotation;           /* applied during conversion without a frame-sized temporary */
    MTK_ISP_PIXEL_FORMAT Format;
    uint8_t Bt709;           /* else BT.601; both limited (16..235) range */
    uint16_t BlackLevel;     /* 10-bit pedestal */
    uint16_t WhiteLevel;     /* 10-bit clip, > BlackLevel */
} MTK_ISP_GEOMETRY;

int MtkIspMeasureRawRowPeriodic(const MTK_ISP_RAW_FRAME *Raw, const MTK_ISP_GEOMETRY *Geometry,
    uint32_t BlackLevel, MTK_ISP_PERIODIC_COMPONENT *Component);
int MtkIspMeasureOutputLumaPeriodic(const MTK_ISP_OUTPUT *Output, uint32_t Width, uint32_t Height,
    MTK_ISP_ROTATION Rotation, MTK_ISP_PIXEL_FORMAT Format, MTK_ISP_PERIODIC_COMPONENT *Component);

/* Colour transform. Gains are Q8 (256 = 1.0); Ccm is Q10 row-major
 * (rows produce R, G, B; each row normally sums to 1024); DigitalGain Q8. */
typedef struct {
    uint16_t GainR, GainG, GainB;
    int16_t Ccm[9];
    uint16_t DigitalGain;
} MTK_ISP_COLOUR;

/* Read-only after MtkIspPlan; shared by every band. */
typedef struct {
    MTK_ISP_GEOMETRY Geometry;
    uint32_t Binned;             /* 1: quad box mean, 0: edge-aware demosaic */
    uint32_t SourceColumns;      /* quads (binned) or pixels across the crop */
    uint32_t SourceRows;
    uint16_t Balance[3];         /* per-channel Q8 white balance before the CCM */
    uint32_t WhiteQ8;            /* black-subtracted sensor white, in Q8 */
    int32_t Matrix[9];           /* Q12 CCM and digital gain, applied to Q8 samples */
    uint8_t Gamma[MTK_ISP_LINEAR_MAX + 1];
    uint16_t ColumnStart[MTK_ISP_MAX_OUTPUT_WIDTH];
    uint16_t ColumnCount[MTK_ISP_MAX_OUTPUT_WIDTH];
} MTK_ISP_PLAN;

/* Per-band working storage; never shared between concurrent bands. */
typedef struct {
    uint16_t Line[5][MTK_ISP_MAX_SOURCE_WIDTH];
    uint16_t LineId[5];
    uint32_t Sum[3][MTK_ISP_MAX_SOURCE_WIDTH / 2u];
    uint8_t Rgb[2][MTK_ISP_MAX_OUTPUT_WIDTH * 3u];
} MTK_ISP_SCRATCH;

/* Statistics of the black-subtracted, not yet balanced, linear quads. */
typedef struct {
    uint64_t SumR, SumG, SumB;   /* over quads with no clipped sample */
    uint32_t Counted;            /* quads in the sums */
    uint32_t Sampled;            /* quads examined */
    uint32_t Clipped;            /* quads with any sample at the white level */
    uint64_t WeightedLuma;       /* centre-weighted (r + 2g + b) / 4, clipped quads included */
    uint32_t Weight;
    uint32_t Histogram[MTK_ISP_HISTOGRAM_BINS]; /* luma over 0..White-Black */
} MTK_ISP_STATS;

MTK_ISP_STATUS MtkIspPlan(MTK_ISP_PLAN *Plan, const MTK_ISP_GEOMETRY *Geometry,
    const MTK_ISP_COLOUR *Colour, uint32_t RawWidth, uint32_t RawHeight);
/* Replace the colour transform of an existing plan between frames. */
MTK_ISP_STATUS MtkIspSetColour(MTK_ISP_PLAN *Plan, const MTK_ISP_COLOUR *Colour);
/* Convert output rows [FirstRow, FirstRow + Rows); both even. */
MTK_ISP_STATUS MtkIspConvert(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw,
    const MTK_ISP_OUTPUT *Output, uint32_t FirstRow, uint32_t Rows, MTK_ISP_SCRATCH *Scratch);
/* Sample about Budget quads of the crop on a regular grid. */
MTK_ISP_STATUS MtkIspStatistics(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw,
    uint32_t Budget, MTK_ISP_STATS *Stats);
/* Bytes of a raw row of Width pixels in Layout (no alignment). */
uint32_t MtkIspRawRowBytes(MTK_ISP_RAW_LAYOUT Layout, uint32_t Width);
/* Bytes needed for one output frame (both planes for NV12). */
MTK_ISP_STATUS MtkIspOutputBytes(MTK_ISP_PIXEL_FORMAT Format, uint32_t Width, uint32_t Height,
    uint32_t *Plane0Bytes, uint32_t *Plane1Bytes);

/* Gray-world white balance with clamped, smoothed gains (Q8). */
typedef struct {
    uint16_t GainR, GainB;       /* G stays 256 */
    uint16_t MinGain, MaxGain;
    uint8_t Converged;
} MTK_ISP_AWB;
void MtkIspAwbInitialize(MTK_ISP_AWB *Awb, uint16_t GainR, uint16_t GainB);
void MtkIspAwbUpdate(MTK_ISP_AWB *Awb, const MTK_ISP_STATS *Stats);

/* Auto exposure over the sensor's exposure (lines) and analog gain (Q10,
 * 1024 = 1x), expressed against the sensor limits of the current mode. */
typedef struct {
    uint32_t MinLines, MaxLines;     /* at the nominal frame length */
    uint32_t MaxLinesSlow;           /* longest exposure allowed in low light (frame stretch) */
    uint32_t MinGain, MaxGain;       /* Q10 */
    uint32_t SettleFrames;           /* frames before a new setting shows in statistics */
} MTK_ISP_AE_LIMITS;
typedef struct {
    MTK_ISP_AE_LIMITS Limits;
    uint32_t Lines, Gain;            /* current request */
    uint32_t Wait;                   /* frames until statistics reflect the request */
    uint32_t Target;                 /* mean luma target over 0..(White-Black) Q0 */
    uint32_t Range;                  /* White - Black */
    uint8_t Converged;
} MTK_ISP_AE;
typedef struct {
    uint32_t Lines, Gain;            /* new request */
    uint8_t Changed;
} MTK_ISP_AE_RESULT;
MTK_ISP_STATUS MtkIspAeInitialize(MTK_ISP_AE *Ae, const MTK_ISP_AE_LIMITS *Limits,
    uint32_t Range, uint32_t Lines, uint32_t Gain);
void MtkIspAeUpdate(MTK_ISP_AE *Ae, const MTK_ISP_STATS *Stats, MTK_ISP_AE_RESULT *Result);

#endif
