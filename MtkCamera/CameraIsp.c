/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraIsp.h"

#include <stddef.h>

/* sRGB transfer, 12-bit linear knot -> 8-bit. Knots chosen offline so that
 * linear interpolation stays within one level of round(255 * srgb(x / 4095))
 * (checked by CameraIspTest). */
static const uint16_t GammaKnotX[] = {
    0, 21, 40, 76, 113, 158, 225, 291, 357, 442, 526, 619, 734, 846, 936,
    1081, 1238, 1428, 1612, 1833, 2045, 2272, 2458, 2624, 2854, 3128, 3417,
    3686, 3931, 4095};
static const uint8_t GammaKnotY[] = {
    0, 16, 25, 37, 46, 55, 66, 75, 83, 92, 100, 108, 117, 125, 131,
    140, 149, 159, 168, 178, 187, 196, 203, 209, 217, 226, 235,
    243, 250, 255};

typedef struct {
    int32_t Y[3], Cb[3], Cr[3];
} YUV_COEFFICIENTS;

/* Limited-range Q8 coefficients (Y 16..235, CbCr 16..240). */
static const YUV_COEFFICIENTS Bt601 = {{66, 129, 25}, {-38, -74, 112}, {112, -94, -18}};
static const YUV_COEFFICIENTS Bt709 = {{47, 157, 16}, {-26, -86, 112}, {112, -102, -10}};

static uint32_t Clamp32(int64_t Value, uint32_t Maximum)
{
    if (Value < 0) return 0;
    if (Value > (int64_t)Maximum) return Maximum;
    return (uint32_t)Value;
}

static uint8_t ClampByte(int32_t Value)
{
    return (uint8_t)(Value < 0 ? 0 : Value > 255 ? 255 : Value);
}

uint32_t MtkIspRawRowBytes(MTK_ISP_RAW_LAYOUT Layout, uint32_t Width)
{
    if (!Width || Width > MTK_ISP_MAX_SOURCE_WIDTH) return 0;
    switch (Layout) {
    case MtkIspRawMipi10: return ((Width + 3u) / 4u) * 5u;
    case MtkIspRawPacked10: return (Width * 10u + 7u) / 8u;
    case MtkIspRaw16: return Width * 2u;
    default: return 0;
    }
}

MTK_ISP_STATUS MtkIspOutputBytes(MTK_ISP_PIXEL_FORMAT Format, uint32_t Width, uint32_t Height,
    uint32_t *Plane0Bytes, uint32_t *Plane1Bytes)
{
    if (!Plane0Bytes || !Plane1Bytes || !Width || !Height || (Width & 1u) || (Height & 1u) ||
        Width > MTK_ISP_MAX_OUTPUT_WIDTH || Height > MTK_ISP_MAX_OUTPUT_HEIGHT)
        return MtkIspInvalid;
    if (Format == MtkIspNv12) {
        *Plane0Bytes = Width * Height;
        *Plane1Bytes = Width * Height / 2u;
    } else if (Format == MtkIspYuy2) {
        *Plane0Bytes = Width * Height * 2u;
        *Plane1Bytes = 0;
    } else {
        return MtkIspInvalid;
    }
    return MtkIspOk;
}

static int RawFrameValid(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw)
{
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    uint32_t RowBytes = MtkIspRawRowBytes(Raw->Layout, Raw->Width);
    if (!Raw->Data || !RowBytes || Raw->Stride < RowBytes || !Raw->Height ||
        Raw->Height > MTK_ISP_MAX_SOURCE_HEIGHT || (Raw->Order & ~3u))
        return 0;
    if (G->CropX + G->CropWidth > Raw->Width || G->CropY + G->CropHeight > Raw->Height)
        return 0;
    /* Every row up to the last one is fully addressable. */
    if ((uint64_t)Raw->Stride * (Raw->Height - 1u) + RowBytes > Raw->Bytes) return 0;
    return 1;
}

static uint32_t ReadSample(const MTK_ISP_RAW_FRAME *Raw, uint32_t X, uint32_t Y)
{
    const uint8_t *Row = Raw->Data + (size_t)Raw->Stride * Y;
    uint32_t Value;
    switch (Raw->Layout) {
    case MtkIspRawMipi10: {
        const uint8_t *Group = Row + (X >> 2) * 5u;
        uint32_t Lane = X & 3u;
        Value = ((uint32_t)Group[Lane] << 2) | ((Group[4] >> (Lane * 2u)) & 3u);
        break;
    }
    case MtkIspRawPacked10: {
        uint32_t Bit = X * 10u;
        const uint8_t *Byte = Row + (Bit >> 3);
        Value = (((uint32_t)Byte[0] | ((uint32_t)Byte[1] << 8)) >> (Bit & 7u)) & 0x3ffu;
        break;
    }
    default:
        Value = ((uint32_t)Row[X * 2u] | ((uint32_t)Row[X * 2u + 1u] << 8)) & 0x3ffu;
        break;
    }
    return Value;
}

/* The front module showed a 20-row component on two different CPU
 * captures. Estimate its additive component on dark, low-contrast spans.
 * Split into four quadrants so detail on one object cannot train the
 * correction for the entire frame. Fit each of the four Bayer phases
 * independently; never treat alternating green samples as equal. */
#define ROW_SAMPLES (MTK_ISP_ROW_PERIOD / 2u)
_Static_assert(ROW_SAMPLES == 10u, "update the slope coefficients for a different period");

static int32_t RoundRatio(int32_t Numerator, int32_t Denominator)
{
    return Numerator < 0 ? -((-Numerator + Denominator / 2) / Denominator) :
                           (Numerator + Denominator / 2) / Denominator;
}

int MtkIspMeasureRowBias(const MTK_ISP_RAW_FRAME *Raw, uint32_t BlackLevel, MTK_ISP_ROW_BIAS *Bias)
{
    int32_t Sum[4][MTK_ISP_ROW_PERIOD][2] = {0};
    int32_t Groups[4][2][2] = {0};
    if (!Bias) return 0;
    *Bias = (MTK_ISP_ROW_BIAS){0};
    if (!Raw || !Raw->Data || (Raw->Width != 1536u && Raw->Width != 1632u) || Raw->Height != 1224u ||
        (Raw->Layout != MtkIspRawPacked10 && Raw->Layout != MtkIspRawMipi10) ||
        Raw->Stride < MtkIspRawRowBytes(Raw->Layout, Raw->Width) ||
        (uint64_t)Raw->Stride * Raw->Height > Raw->Bytes || BlackLevel > 256u) return 0;
    Bias->Black = (uint16_t)BlackLevel;
    const uint32_t ColumnStep = (Raw->Width / 32u) & ~1u;
    for (uint32_t Y = 0; Y + MTK_ISP_ROW_PERIOD <= Raw->Height; Y += MTK_ISP_ROW_PERIOD) {
        for (uint32_t K = 0; K < 32u; ++K) {
            /* Vary the columns sampled between blocks, keeping each
             * vertical span on one colour site. */
            uint32_t X = 16u + ColumnStep * K + ((Y / MTK_ISP_ROW_PERIOD * 14u) & 30u);
            uint32_t Zone = (X >= Raw->Width / 2u) + 2u * (Y >= Raw->Height / 2u);
            for (uint32_t P = 0; P < 2u; ++P) {
                for (uint32_t C = 0; C < 2u; ++C) {
                    int32_t Sample[ROW_SAMPLES], Total = 0, Trend = 0, Lo = 1023, Hi = 0;
                    for (int32_t I = 0; I < (int32_t)ROW_SAMPLES; ++I) {
                        int32_t V = (int32_t)ReadSample(Raw, X + C, Y + P + 2u * (uint32_t)I);
                        Sample[I] = V;
                        Total += V;
                        Trend += (2 * I - 9) * V;
                        if (V < Lo) Lo = V;
                        if (V > Hi) Hi = V;
                    }
                    if (Hi - Lo > 44 || Hi > (int32_t)BlackLevel + 128) continue;
                    /* Matching phases of a 10-row ripple are five
                     * samples apart on each Bayer site. Their common
                     * difference measures the ramp without fitting away
                     * the repeating signal. Varying differences use the
                     * 20-row fit below. */
                    int32_t DeltaMin = 1023, DeltaMax = -1023, DeltaSum = 0;
                    for (uint32_t I = 0; I < ROW_SAMPLES / 2u; ++I) {
                        int32_t Delta = Sample[I + ROW_SAMPLES / 2u] - Sample[I];
                        if (Delta < DeltaMin) DeltaMin = Delta;
                        if (Delta > DeltaMax) DeltaMax = Delta;
                        DeltaSum += Delta;
                    }
                    if (DeltaMax - DeltaMin <= 2)
                        Trend = RoundRatio(33 * DeltaSum, ROW_SAMPLES / 2u);
                    ++Groups[Zone][P][C];
                    /* Remove both the mean and a linear brightness
                     * gradient. Sum of (2*i - 9)^2 over ten sites = 330. */
                    for (int32_t I = 0; I < (int32_t)ROW_SAMPLES; ++I)
                        Sum[Zone][P + 2u * (uint32_t)I][C] +=
                            330 * Sample[I] - 33 * Total - (2 * I - 9) * Trend;
                }
            }
        }
    }
    int Active = 0;
    for (uint32_t Y = 0; Y < MTK_ISP_ROW_PERIOD; ++Y) {
        for (uint32_t C = 0; C < 2u; ++C) {
            int32_t Min = 1024, Max = -1024, Mean = 0, Good = 0;
            for (uint32_t Zone = 0; Zone < 4u; ++Zone) {
                int32_t N = Groups[Zone][Y & 1u][C];
                if (N < 48) continue;
                int32_t V = RoundRatio(Sum[Zone][Y][C], 330 * N);
                if (V < Min) Min = V;
                if (V > Max) Max = V;
                Mean += V;
                Good++;
            }
            if (Good < 3 || Max - Min > 3 || (Min <= 0 && Max >= 0)) continue;
            int32_t V = RoundRatio(Mean, Good);
            if (V < -16) V = -16;
            if (V > 16) V = 16;
            Bias->Offset[Y][C] = (int8_t)V;
            Active |= (V != 0);
        }
    }
    return Active;
}

static uint16_t CorrectRow(uint32_t V, int32_t Offset, uint32_t BlackLevel)
{
    /* Preserve highlights. Fade shadow correction out over 128 codes. */
    if (!Offset || V >= BlackLevel + 256u) return (uint16_t)V;
    if (V > BlackLevel + 128u) Offset = Offset * (int32_t)(BlackLevel + 256u - V) / 128;
    int32_t Corrected = (int32_t)V - Offset;
    return (uint16_t)(Corrected < 0 ? 0 : Corrected);
}

static uint32_t ReadCorrectedSample(const MTK_ISP_RAW_FRAME *Raw, uint32_t X, uint32_t Y)
{
    uint32_t V = ReadSample(Raw, X, Y);
    if (!Raw->Bias) return V;
    return CorrectRow(V, Raw->Bias->Offset[Y % MTK_ISP_ROW_PERIOD][X & 1u], Raw->Bias->Black);
}

/* Unpack Count samples of row Y starting at column X0 into Line. */
static void UnpackRow(const MTK_ISP_RAW_FRAME *Raw, uint32_t X0, uint32_t Y, uint32_t Count,
    uint16_t *Line)
{
    const uint8_t *Row = Raw->Data + (size_t)Raw->Stride * Y;
    uint32_t I = 0;
    if (Raw->Layout == MtkIspRawMipi10) {
        /* Head up to a group boundary, then whole groups, then the tail. */
        while (I < Count && ((X0 + I) & 3u)) { Line[I] = (uint16_t)ReadSample(Raw, X0 + I, Y); ++I; }
        while (I + 4u <= Count) {
            const uint8_t *G = Row + ((X0 + I) >> 2) * 5u;
            uint32_t Low = G[4];
            Line[I] = (uint16_t)(((uint32_t)G[0] << 2) | (Low & 3u));
            Line[I + 1u] = (uint16_t)(((uint32_t)G[1] << 2) | ((Low >> 2) & 3u));
            Line[I + 2u] = (uint16_t)(((uint32_t)G[2] << 2) | ((Low >> 4) & 3u));
            Line[I + 3u] = (uint16_t)(((uint32_t)G[3] << 2) | (Low >> 6));
            I += 4u;
        }
    } else if (Raw->Layout == MtkIspRawPacked10) {
        while (I < Count && ((X0 + I) & 3u)) { Line[I] = (uint16_t)ReadSample(Raw, X0 + I, Y); ++I; }
        while (I + 4u <= Count) {
            const uint8_t *G = Row + ((X0 + I) >> 2) * 5u;
            Line[I] = (uint16_t)(G[0] | ((G[1] & 3u) << 8));
            Line[I + 1u] = (uint16_t)((G[1] >> 2) | ((G[2] & 15u) << 6));
            Line[I + 2u] = (uint16_t)((G[2] >> 4) | ((G[3] & 63u) << 4));
            Line[I + 3u] = (uint16_t)((G[3] >> 6) | ((uint32_t)G[4] << 2));
            I += 4u;
        }
    } else if (Raw->Layout == MtkIspRaw16) {
        for (; I < Count; ++I) {
            const uint8_t *P = Row + (size_t)(X0 + I) * 2u;
            Line[I] = (uint16_t)(((uint32_t)P[0] | ((uint32_t)P[1] << 8)) & 0x3ffu);
        }
    }
    for (; I < Count; ++I) Line[I] = (uint16_t)ReadSample(Raw, X0 + I, Y);
    if (Raw->Bias) {
        const int8_t *Offset = Raw->Bias->Offset[Y % MTK_ISP_ROW_PERIOD];
        if (Offset[0] || Offset[1])
            for (I = 0; I < Count; ++I)
                Line[I] = CorrectRow(Line[I], Offset[(X0 + I) & 1u], Raw->Bias->Black);
    }
}

/* Bayer channel of a pixel: 0 R, 1 G on an R row, 2 G on a B row, 3 B. */
static uint32_t Channel(MTK_ISP_BAYER Order, uint32_t X, uint32_t Y)
{
    static const uint8_t Map[4][4] = {
        /* (x&1) | (y&1)<<1 -> channel */
        {0, 1, 2, 3}, /* RGGB */
        {1, 0, 3, 2}, /* GRBG */
        {2, 3, 0, 1}, /* GBRG */
        {3, 2, 1, 0}, /* BGGR */
    };
    return Map[Order][(X & 1u) | ((Y & 1u) << 1)];
}

static const int16_t PeriodCosQ10[MTK_ISP_ROW_PERIOD] = {
    1024, 975, 831, 602, 316, 0, -316, -602, -831, -975,
    -1024, -975, -831, -602, -316, 0, 316, 602, 831, 975
};
static const int16_t PeriodSinQ10[MTK_ISP_ROW_PERIOD] = {
    0, 316, 602, 831, 975, 1024, 975, 831, 602, 316,
    0, -316, -602, -831, -975, -1024, -975, -831, -602, -316
};

static int64_t RoundRatio64(int64_t Numerator, int64_t Denominator)
{
    return Numerator < 0 ? -((-Numerator + Denominator / 2) / Denominator) :
                           (Numerator + Denominator / 2) / Denominator;
}

/* Estimate one common sample-to-sample ramp from complete-period sums. A
 * repeating component has the same sum in every block, so it contributes to
 * the intercept and cannot rotate or attenuate the periodic coefficient. */
static int32_t EstimatePeriodicRampQ12(const int64_t BlockSum[MTK_ISP_MAX_OUTPUT_WIDTH / MTK_ISP_ROW_PERIOD],
    uint32_t Blocks)
{
    int64_t SumJ = 0, SumJ2 = 0, SumV = 0, SumJV = 0;
    for (uint32_t J = 0; J < Blocks; ++J) {
        SumJ += J;
        SumJ2 += (int64_t)J * J;
        SumV += BlockSum[J];
        SumJV += (int64_t)J * BlockSum[J];
    }
    int64_t Denominator = (int64_t)Blocks * SumJ2 - SumJ * SumJ;
    int64_t Numerator = (int64_t)Blocks * SumJV - SumJ * SumV;
    return (int32_t)RoundRatio64(Numerator * 4096, Denominator *
        (int64_t)MTK_ISP_ROW_PERIOD * MTK_ISP_ROW_PERIOD);
}

static int FinishPeriodic(const int64_t TotalQ12[MTK_ISP_ROW_PERIOD],
    const uint32_t Count[MTK_ISP_ROW_PERIOD], MTK_ISP_PERIODIC_COMPONENT *Component)
{
    int64_t Cos = 0, Sin = 0, Cos10 = 0, Sin10 = 0;
    uint32_t Samples = 0;
    for (uint32_t I = 0; I < MTK_ISP_ROW_PERIOD; ++I) {
        if (!Count[I]) return 0;
        int64_t MeanQ12 = RoundRatio64(TotalQ12[I], Count[I]);
        Cos += MeanQ12 * PeriodCosQ10[I];
        Sin += MeanQ12 * PeriodSinQ10[I];
        const uint32_t Phase10 = (2u * I) % MTK_ISP_ROW_PERIOD;
        Cos10 += MeanQ12 * PeriodCosQ10[Phase10];
        Sin10 += MeanQ12 * PeriodSinQ10[Phase10];
        Samples += Count[I];
    }
    /* (2 / period) * Q10 basis * Q12 values converted to Q8. */
    Component->CosQ8 = (int32_t)RoundRatio64(Cos, 163840);
    Component->SinQ8 = (int32_t)RoundRatio64(Sin, 163840);
    Component->Period10CosQ8 = (int32_t)RoundRatio64(Cos10, 163840);
    Component->Period10SinQ8 = (int32_t)RoundRatio64(Sin10, 163840);
    Component->Samples = Samples;
    return 1;
}

int MtkIspMeasureRawRowPeriodic(const MTK_ISP_RAW_FRAME *Raw, const MTK_ISP_GEOMETRY *Geometry,
    uint32_t BlackLevel, MTK_ISP_PERIODIC_COMPONENT *Component)
{
    int64_t BlockSum[MTK_ISP_MAX_OUTPUT_WIDTH / MTK_ISP_ROW_PERIOD] = {0};
    int64_t TotalQ12[MTK_ISP_ROW_PERIOD] = {0};
    uint32_t Count[MTK_ISP_ROW_PERIOD] = {0};
    uint32_t Blocks;
    if (!Component) return 0;
    *Component = (MTK_ISP_PERIODIC_COMPONENT){0};
    if (!Raw || !Geometry || !Raw->Data || Raw->Order > MtkIspBayerBggr || BlackLevel > 1023u ||
        (Raw->Layout != MtkIspRawMipi10 && Raw->Layout != MtkIspRawPacked10 && Raw->Layout != MtkIspRaw16) ||
        !Raw->Width || Raw->Width > MTK_ISP_MAX_SOURCE_WIDTH || !Raw->Height ||
        Raw->Height > MTK_ISP_MAX_SOURCE_HEIGHT || Raw->Stride < MtkIspRawRowBytes(Raw->Layout, Raw->Width) ||
        (uint64_t)Raw->Stride * Raw->Height > Raw->Bytes ||
        (uint32_t)Geometry->Rotation > MtkIspRotation180 ||
        (MtkIspRotationSwapsAxes(Geometry->Rotation) ? Geometry->OutputWidth : Geometry->OutputHeight) != Geometry->CropHeight ||
        Geometry->CropWidth < 32u ||
        Geometry->CropHeight < 3u * MTK_ISP_ROW_PERIOD || Geometry->CropHeight > MTK_ISP_MAX_SOURCE_HEIGHT ||
        Geometry->OutputWidth > MTK_ISP_MAX_OUTPUT_WIDTH || Geometry->OutputHeight > MTK_ISP_MAX_OUTPUT_HEIGHT ||
        Geometry->CropX > Raw->Width ||
        Geometry->CropWidth > Raw->Width - Geometry->CropX || Geometry->CropY > Raw->Height ||
        Geometry->CropHeight > Raw->Height - Geometry->CropY)
        return 0;

    /* Green photosites give one same-colour profile per source row.
     * The output measurement uses that row order through rotation. */
    const uint32_t EndX = Geometry->CropX + Geometry->CropWidth;
    Blocks = Geometry->CropHeight / MTK_ISP_ROW_PERIOD;
    for (uint32_t J = 0; J < Blocks; ++J) {
        int64_t BlockTotal = 0;
        for (uint32_t I = 0; I < MTK_ISP_ROW_PERIOD; ++I) {
            uint32_t Y = Geometry->CropY + J * MTK_ISP_ROW_PERIOD + I, X = Geometry->CropX;
            while (X < EndX && Channel(Raw->Order, X, Y) != 1u && Channel(Raw->Order, X, Y) != 2u)
                ++X;
            uint32_t SampleSum = 0, N = 0;
            for (; X < EndX; X += 16u) {
                uint32_t C = Channel(Raw->Order, X, Y);
                if (C == 1u || C == 2u) {
                    SampleSum += ReadSample(Raw, X, Y);
                    ++N;
                }
            }
            if (!N) return 0;
            BlockTotal += (int32_t)((SampleSum + N / 2u) / N) - (int32_t)BlackLevel;
        }
        BlockSum[J] = BlockTotal;
    }
    int32_t RampQ12 = EstimatePeriodicRampQ12(BlockSum, Blocks);
    for (uint32_t J = 0; J < Blocks; ++J) {
        for (uint32_t I = 0; I < MTK_ISP_ROW_PERIOD; ++I) {
            uint32_t Y = Geometry->CropY + J * MTK_ISP_ROW_PERIOD + I, X = Geometry->CropX;
            while (X < EndX && Channel(Raw->Order, X, Y) != 1u && Channel(Raw->Order, X, Y) != 2u)
                ++X;
            uint32_t Sum = 0, N = 0;
            for (; X < EndX; X += 16u) {
                uint32_t C = Channel(Raw->Order, X, Y);
                if (C == 1u || C == 2u) {
                    Sum += ReadSample(Raw, X, Y);
                    ++N;
                }
            }
            if (!N) return 0;
            int32_t Value = (int32_t)((Sum + N / 2u) / N) - (int32_t)BlackLevel;
            int64_t Position = (int64_t)J * MTK_ISP_ROW_PERIOD + I;
            TotalQ12[I] += (int64_t)Value * 4096 - (int64_t)RampQ12 * Position;
            Count[I]++;
        }
    }
    return FinishPeriodic(TotalQ12, Count, Component);
}

static uint32_t MeanOutputLuma(const uint8_t *Pixels, size_t Step, uint32_t Length)
{
    uint32_t Sum = 0, Count = 0;
    for (uint32_t I = 0; I < Length; I += 4u) {
        Sum += Pixels[(size_t)I * Step];
        ++Count;
    }
    return (Sum + Count / 2u) / Count;
}

int MtkIspMeasureOutputLumaPeriodic(const MTK_ISP_OUTPUT *Output, uint32_t Width, uint32_t Height,
    MTK_ISP_ROTATION Rotation, MTK_ISP_PIXEL_FORMAT Format, MTK_ISP_PERIODIC_COMPONENT *Component)
{
    int64_t BlockSum[MTK_ISP_MAX_OUTPUT_WIDTH / MTK_ISP_ROW_PERIOD] = {0};
    int64_t TotalQ12[MTK_ISP_ROW_PERIOD] = {0};
    uint32_t Count[MTK_ISP_ROW_PERIOD] = {0};
    if (!Component) return 0;
    *Component = (MTK_ISP_PERIODIC_COMPONENT){0};
    if (!Output || !Output->Plane0 || !Width || !Height ||
        Width > MTK_ISP_MAX_OUTPUT_WIDTH || Height > MTK_ISP_MAX_OUTPUT_HEIGHT ||
        (uint32_t)Rotation > MtkIspRotation180 || (Format != MtkIspNv12 && Format != MtkIspYuy2))
        return 0;
    uint32_t PixelBytes = Format == MtkIspNv12 ? 1u : 2u;
    uint64_t RowBytes = (uint64_t)Width * PixelBytes;
    if (Output->Stride0 < RowBytes ||
        (uint64_t)Output->Stride0 * (Height - 1u) + RowBytes > Output->Bytes0)
        return 0;

    const int Columns = MtkIspRotationSwapsAxes(Rotation);
    const int Reverse = Rotation == MtkIspRotationClockwise90 || Rotation == MtkIspRotation180;
    const uint32_t Positions = Columns ? Width : Height;
    const uint32_t Across = Columns ? Height : Width;
    const size_t Step = Columns ? PixelBytes : Output->Stride0;
    const size_t AcrossStep = Columns ? Output->Stride0 : PixelBytes;
    const uint32_t Blocks = Positions / MTK_ISP_ROW_PERIOD;
    if (Blocks < 3u) return 0;

    /* Follow increasing sensor rows in either output axis. NV12 and
     * YUY2 both contribute only luma samples. */
    for (uint32_t J = 0; J < Blocks; ++J) {
        for (uint32_t I = 0; I < MTK_ISP_ROW_PERIOD; ++I) {
            uint32_t Position = J * MTK_ISP_ROW_PERIOD + I;
            uint32_t Index = Reverse ? Positions - 1u - Position : Position;
            BlockSum[J] += MeanOutputLuma(Output->Plane0 + (size_t)Index * Step, AcrossStep, Across);
        }
    }
    int32_t RampQ12 = EstimatePeriodicRampQ12(BlockSum, Blocks);
    for (uint32_t J = 0; J < Blocks; ++J) {
        for (uint32_t I = 0; I < MTK_ISP_ROW_PERIOD; ++I) {
            uint32_t Position = J * MTK_ISP_ROW_PERIOD + I;
            uint32_t Index = Reverse ? Positions - 1u - Position : Position;
            uint32_t Value = MeanOutputLuma(Output->Plane0 + (size_t)Index * Step, AcrossStep, Across);
            TotalQ12[I] += (int64_t)Value * 4096 - (int64_t)RampQ12 * Position;
            Count[I]++;
        }
    }
    return FinishPeriodic(TotalQ12, Count, Component);
}

static uint32_t RenderWidth(const MTK_ISP_GEOMETRY *G)
{
    return MtkIspRotationSwapsAxes(G->Rotation) ? G->OutputHeight : G->OutputWidth;
}

static uint32_t RenderHeight(const MTK_ISP_GEOMETRY *G)
{
    return MtkIspRotationSwapsAxes(G->Rotation) ? G->OutputWidth : G->OutputHeight;
}

static void BuildGamma(uint8_t *Gamma)
{
    uint32_t Knot = 0;
    for (uint32_t X = 0; X <= MTK_ISP_LINEAR_MAX; ++X) {
        while (X > GammaKnotX[Knot + 1u]) ++Knot;
        uint32_t X0 = GammaKnotX[Knot], X1 = GammaKnotX[Knot + 1u];
        uint32_t Y0 = GammaKnotY[Knot], Y1 = GammaKnotY[Knot + 1u];
        Gamma[X] = (uint8_t)(Y0 + ((Y1 - Y0) * (X - X0) + (X1 - X0) / 2u) / (X1 - X0));
    }
}

static MTK_ISP_STATUS BuildMatrix(MTK_ISP_PLAN *Plan, const MTK_ISP_COLOUR *Colour)
{
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    uint32_t Range = (uint32_t)G->WhiteLevel - G->BlackLevel;
    if (!Colour->GainR || !Colour->GainG || !Colour->GainB || !Colour->DigitalGain ||
        Colour->GainR > 4096u || Colour->GainG > 4096u || Colour->GainB > 4096u ||
        Colour->DigitalGain > 4096u)
        return MtkIspInvalid;
    /* Validate the entire replacement before updating a live plan. */
    for (uint32_t I = 0; I < 9u; ++I)
        if (Colour->Ccm[I] < -4096 || Colour->Ccm[I] > 4096) return MtkIspInvalid;
    Plan->Balance[0] = Colour->GainR;
    Plan->Balance[1] = Colour->GainG;
    Plan->Balance[2] = Colour->GainB;
    Plan->WhiteQ8 = Range << 8;
    for (uint32_t I = 0; I < 9u; ++I) {
        /* Keep the white-balance products in Q8 until after the matrix.
         * Folding them into the CCM loses the channel saturation point. */
        int64_t Numerator = (int64_t)Colour->Ccm[I] * Colour->DigitalGain *
            (int64_t)MTK_ISP_LINEAR_MAX * 4096;
        int64_t Denominator = (int64_t)1024 * 256 * Range;
        int64_t Value = Numerator >= 0 ? (Numerator + Denominator / 2) / Denominator
                                       : -((-Numerator + Denominator / 2) / Denominator);
        Plan->Matrix[I] = (int32_t)Value;
    }
    return MtkIspOk;
}

MTK_ISP_STATUS MtkIspSetColour(MTK_ISP_PLAN *Plan, const MTK_ISP_COLOUR *Colour)
{
    if (!Plan || !Colour || !Plan->SourceColumns) return MtkIspInvalid;
    return BuildMatrix(Plan, Colour);
}

MTK_ISP_STATUS MtkIspPlan(MTK_ISP_PLAN *Plan, const MTK_ISP_GEOMETRY *Geometry,
    const MTK_ISP_COLOUR *Colour, uint32_t RawWidth, uint32_t RawHeight)
{
    if (!Plan || !Geometry || !Colour) return MtkIspInvalid;
    const MTK_ISP_GEOMETRY *G = Geometry;
    if (!RawWidth || !RawHeight || RawWidth > MTK_ISP_MAX_SOURCE_WIDTH ||
        RawHeight > MTK_ISP_MAX_SOURCE_HEIGHT ||
        ((G->CropX | G->CropY | G->CropWidth | G->CropHeight) & 1u) ||
        G->CropWidth < 4u || G->CropHeight < 4u ||
        G->CropX > RawWidth || G->CropWidth > RawWidth - G->CropX ||
        G->CropY > RawHeight || G->CropHeight > RawHeight - G->CropY ||
        !G->OutputWidth || !G->OutputHeight || ((G->OutputWidth | G->OutputHeight) & 1u) ||
        G->OutputWidth > MTK_ISP_MAX_OUTPUT_WIDTH || G->OutputHeight > MTK_ISP_MAX_OUTPUT_HEIGHT ||
        (uint32_t)G->Rotation > (uint32_t)MtkIspRotation180 ||
        (G->Format != MtkIspNv12 && G->Format != MtkIspYuy2) || G->Bt709 > 1u ||
        G->WhiteLevel > 1023u || G->BlackLevel >= G->WhiteLevel ||
        (uint32_t)G->WhiteLevel - G->BlackLevel < 64u)
        return MtkIspInvalid;

    Plan->SourceColumns = 0;
    Plan->Geometry = *G;
    uint32_t Quads = G->CropWidth / 2u, QuadRows = G->CropHeight / 2u;
    uint32_t OutputWidth = RenderWidth(G), OutputHeight = RenderHeight(G);
    Plan->Binned = Quads >= OutputWidth && QuadRows >= OutputHeight;
    Plan->SourceColumns = Plan->Binned ? Quads : G->CropWidth;
    Plan->SourceRows = Plan->Binned ? QuadRows : G->CropHeight;
    if (BuildMatrix(Plan, Colour) != MtkIspOk) {
        Plan->SourceColumns = 0;
        return MtkIspInvalid;
    }
    BuildGamma(Plan->Gamma);
    for (uint32_t X = 0; X < OutputWidth; ++X) {
        if (Plan->Binned) {
            uint32_t Start = (uint32_t)((uint64_t)X * Quads / OutputWidth);
            uint32_t End = (uint32_t)((uint64_t)(X + 1u) * Quads / OutputWidth);
            Plan->ColumnStart[X] = (uint16_t)Start;
            Plan->ColumnCount[X] = (uint16_t)(End - Start);
        } else {
            /* Centre of the output pixel in source pixels. */
            Plan->ColumnStart[X] = (uint16_t)(((uint64_t)(2u * X + 1u) * G->CropWidth) /
                                              (2u * OutputWidth));
            Plan->ColumnCount[X] = 1;
        }
    }
    return MtkIspOk;
}

static void Transform(const MTK_ISP_PLAN *Plan, uint32_t R, uint32_t G, uint32_t B, uint8_t *Rgb)
{
    const int32_t *M = Plan->Matrix;
    const uint32_t White = Plan->WhiteQ8;
    const uint32_t Range = White >> 8;
    if (R > Range) R = Range;
    if (G > Range) G = Range;
    if (B > Range) B = Range;

    /* A clipped emitter no longer carries colour ratios. Above-white
     * R/B products would subtract from green in the OV08D10 CCM. Limit
     * them first, and let an attenuated channel approach neutral as all
     * three raw channels run out of headroom. At gains >= 1 the floor
     * is inert. A single saturated colour never raises the other two. */
    uint32_t Low = R < G ? R : G;
    if (B < Low) Low = B;
    uint32_t Floor = 2u * Low > Range ? (2u * Low - Range) << 8 : 0;
    R *= Plan->Balance[0];
    G *= Plan->Balance[1];
    B *= Plan->Balance[2];
    R = R < Floor ? Floor : R > White ? White : R;
    G = G < Floor ? Floor : G > White ? White : G;
    B = B < Floor ? Floor : B > White ? White : B;

    const int64_t Half = 1ll << 19;
    int64_t Rl = ((int64_t)M[0] * R + (int64_t)M[1] * G + (int64_t)M[2] * B + Half) >> 20;
    int64_t Gl = ((int64_t)M[3] * R + (int64_t)M[4] * G + (int64_t)M[5] * B + Half) >> 20;
    int64_t Bl = ((int64_t)M[6] * R + (int64_t)M[7] * G + (int64_t)M[8] * B + Half) >> 20;
    Rgb[0] = Plan->Gamma[Clamp32(Rl, MTK_ISP_LINEAR_MAX)];
    Rgb[1] = Plan->Gamma[Clamp32(Gl, MTK_ISP_LINEAR_MAX)];
    Rgb[2] = Plan->Gamma[Clamp32(Bl, MTK_ISP_LINEAR_MAX)];
}

static uint32_t Black(uint32_t Value, uint32_t Level)
{
    return Value > Level ? Value - Level : 0;
}

/* One output row of 8-bit RGB from the quad box mean. */
static void BinnedRow(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw, uint32_t OutputRow,
    MTK_ISP_SCRATCH *S, uint8_t *Rgb)
{
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    uint32_t Quads = Plan->SourceColumns;
    uint32_t OutputWidth = RenderWidth(G), OutputHeight = RenderHeight(G);
    uint32_t Y0 = (uint32_t)((uint64_t)OutputRow * Plan->SourceRows / OutputHeight);
    uint32_t Y1 = (uint32_t)((uint64_t)(OutputRow + 1u) * Plan->SourceRows / OutputHeight);
    uint32_t Level = G->BlackLevel;
    /* Top-left colour of the crop; X/Y offsets are even so the phase holds. */
    MTK_ISP_BAYER Order = Raw->Order;
    for (uint32_t Q = 0; Q < Quads; ++Q) S->Sum[0][Q] = S->Sum[1][Q] = S->Sum[2][Q] = 0;
    for (uint32_t Qy = Y0; Qy < Y1; ++Qy) {
        uint32_t Y = G->CropY + 2u * Qy;
        UnpackRow(Raw, G->CropX, Y, G->CropWidth, S->Line[0]);
        UnpackRow(Raw, G->CropX, Y + 1u, G->CropWidth, S->Line[1]);
        for (uint32_t Q = 0; Q < Quads; ++Q) {
            uint32_t Px[4] = {
                Black(S->Line[0][2u * Q], Level), Black(S->Line[0][2u * Q + 1u], Level),
                Black(S->Line[1][2u * Q], Level), Black(S->Line[1][2u * Q + 1u], Level)};
            uint32_t R = 0, Gs = 0, B = 0;
            for (uint32_t K = 0; K < 4u; ++K) {
                uint32_t C = Channel(Order, K & 1u, K >> 1);
                if (C == 0) R = Px[K];
                else if (C == 3) B = Px[K];
                else Gs += Px[K];
            }
            S->Sum[0][Q] += R;
            S->Sum[1][Q] += Gs;
            S->Sum[2][Q] += B;
        }
    }
    uint32_t Rows = Y1 - Y0;
    for (uint32_t X = 0; X < OutputWidth; ++X) {
        uint32_t Start = Plan->ColumnStart[X], Count = Plan->ColumnCount[X];
        uint32_t R = 0, Gs = 0, B = 0;
        for (uint32_t Q = Start; Q < Start + Count; ++Q) {
            R += S->Sum[0][Q];
            Gs += S->Sum[1][Q];
            B += S->Sum[2][Q];
        }
        uint32_t N = Count * Rows;
        Transform(Plan, (R + N / 2u) / N, (Gs + N) / (2u * N), (B + N / 2u) / N, Rgb + 3u * X);
    }
}

/* A step in brightness can cross the four CFA sites in different
 * places. Averaging across that step invents colour. Near a strong
 * same-channel edge, check whether the neighbouring red, green and
 * blue samples support the measured side of the edge after balancing.
 * Keep the ordinary estimate wherever a channel has no such support. */
static uint32_t Gap(uint32_t A, uint32_t B)
{
    return A < B ? B - A : A - B;
}

static void EdgeColour(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw,
    const uint16_t *const Lines[5], uint32_t X, uint32_t Y, uint32_t Width,
    uint32_t Rgb[3])
{
    const uint16_t *C = Lines[2];
    const uint32_t Centre = C[X];
    const uint32_t L = X < 2u ? 2u - X : X - 2u;
    const uint32_t Rt = X + 2u >= Width ? 2u * (Width - 1u) - (X + 2u) : X + 2u;
    const uint32_t Threshold = 12u + (Centre >> 3);
    if (Gap(Centre, C[L]) <= Threshold && Gap(Centre, C[Rt]) <= Threshold &&
        Gap(Centre, Lines[0][X]) <= Threshold && Gap(Centre, Lines[4][X]) <= Threshold &&
        Gap(Centre, Lines[0][L]) <= Threshold && Gap(Centre, Lines[0][Rt]) <= Threshold &&
        Gap(Centre, Lines[4][L]) <= Threshold && Gap(Centre, Lines[4][Rt]) <= Threshold)
        return;

    const uint32_t Ch = Channel(Raw->Order, X, Y);
    const uint32_t Own = Ch == 0 ? 0 : Ch == 3 ? 2 : 1;
    const uint32_t Target = Centre * Plan->Balance[Own];
    const uint32_t Tolerance = 4u * 256u + (Target >> 5);
    uint32_t Counts[3] = {0}, Total[3] = {0};
    for (uint32_t J = 0; J < 5u; ++J) {
        for (int32_t Pos = (int32_t)X - 2; Pos <= (int32_t)X + 2; ++Pos) {
            uint32_t I = (uint32_t)(Pos < 0 ? -Pos : Pos);
            if (I >= Width) I = 2u * (Width - 1u) - I;
            const uint32_t Site = Channel(Raw->Order, I, Y + J);
            const uint32_t K = Site == 0 ? 0 : Site == 3 ? 2 : 1;
            const uint32_t V = Lines[J][I];
            if (K != Own && Gap(V * Plan->Balance[K], Target) <= Tolerance) {
                Counts[K]++;
                Total[K] += V;
            }
        }
    }
    /* A two-pixel reflected border lacks independent donors on one
     * side. Search the next two rings inside the crop for missing
     * channels only. Never introduce a value unsupported by samples. */
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    if (X < 2u || X + 2u >= Width || Y < 2u || Y + 2u >= G->CropHeight) {
        for (int32_t Radius = 3; Radius <= 4; ++Radius) {
            unsigned Missing = 0;
            for (uint32_t K = 0; K < 3; ++K)
                if (K != Own && !Counts[K]) Missing |= 1u << K;
            if (!Missing) break;
            for (int32_t Dy = -Radius; Dy <= Radius; ++Dy) {
                uint32_t V = (uint32_t)((int32_t)Y + Dy);
                if (V >= G->CropHeight) continue;
                for (int32_t Dx = -Radius; Dx <= Radius; ++Dx) {
                    if (Dx != Radius && Dx != -Radius && Dy != Radius && Dy != -Radius) continue;
                    uint32_t U = (uint32_t)((int32_t)X + Dx);
                    if (U >= Width) continue;
                    uint32_t Site = Channel(Raw->Order, U, V);
                    uint32_t K = Site == 0 ? 0 : Site == 3 ? 2 : 1;
                    if (!(Missing & (1u << K))) continue;
                    uint32_t Value = ReadCorrectedSample(Raw, G->CropX + U, G->CropY + V);
                    Value = Black(Value, G->BlackLevel);
                    if (Gap(Value * Plan->Balance[K], Target) <= Tolerance) {
                        Counts[K]++;
                        Total[K] += Value;
                    }
                }
            }
        }
    }
    for (uint32_t K = 0; K < 3u; ++K)
        if (K != Own && !Counts[K]) return;
    for (uint32_t K = 0; K < 3u; ++K)
        if (K != Own) Rgb[K] = (Total[K] + Counts[K] / 2u) / Counts[K];
}

/* Keep exactly the five rows used by the interpolation stencil.
 * A tag is the crop-relative index plus one, cleared on every call.
 * Both increasing and decreasing (clockwise) row order can reuse it. */
static const uint16_t *LoadRow(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw,
    MTK_ISP_SCRATCH *S, int32_t Index)
{
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    uint32_t Y = (uint32_t)(Index < 0 ? -Index : Index);
    if (Y >= G->CropHeight) Y = 2u * (G->CropHeight - 1u) - Y;
    const uint32_t Slot = Y % 5u;
    uint16_t *Line = S->Line[Slot];
    if (S->LineId[Slot] != Y + 1u) {
        UnpackRow(Raw, G->CropX, G->CropY + Y, G->CropWidth, Line);
        for (uint32_t X = 0; X < G->CropWidth; ++X) Line[X] = (uint16_t)Black(Line[X], G->BlackLevel);
        S->LineId[Slot] = (uint16_t)(Y + 1u);
    }
    return Line;
}

static void DemosaicRow(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw, uint32_t OutputRow,
    MTK_ISP_SCRATCH *S, uint8_t *Rgb)
{
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    const uint32_t W = G->CropWidth, Height = RenderHeight(G);
    const uint32_t Sy = (uint32_t)(((uint64_t)(2u * OutputRow + 1u) * G->CropHeight) / (2u * Height));
    const uint16_t *Lines[5];
    for (uint32_t I = 0; I < 5; ++I)
        Lines[I] = LoadRow(Plan, Raw, S, (int32_t)Sy + (int32_t)I - 2);
    const uint16_t *A = Lines[1], *C = Lines[2], *D = Lines[3];
    for (uint32_t X = 0; X < RenderWidth(G); ++X) {
        const uint32_t Sx = Plan->ColumnStart[X];
        const uint32_t L = Sx ? Sx - 1u : Sx + 1u, Rt = Sx + 1u < W ? Sx + 1u : Sx - 1u;
        const uint32_t Centre = C[Sx];
        const uint32_t Hsum = C[L] + C[Rt], Vsum = A[Sx] + D[Sx];
        const uint32_t Cross = (Hsum + Vsum + 2u) / 4u;
        const uint32_t Diagonal = (A[L] + A[Rt] + D[L] + D[Rt] + 2u) / 4u;
        uint32_t P[3];
        switch (Channel(Raw->Order, Sx, Sy)) {
        case 0: P[0] = Centre; P[1] = Cross; P[2] = Diagonal; break;
        case 3: P[2] = Centre; P[1] = Cross; P[0] = Diagonal; break;
        case 1: P[1] = Centre; P[0] = (Hsum + 1u) / 2u; P[2] = (Vsum + 1u) / 2u; break;
        default: P[1] = Centre; P[2] = (Hsum + 1u) / 2u; P[0] = (Vsum + 1u) / 2u; break;
        }
        EdgeColour(Plan, Raw, Lines, Sx, Sy, W, P);
        Transform(Plan, P[0], P[1], P[2], Rgb + 3u * X);
    }
}

static void OutputRow(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw, uint32_t Row,
    MTK_ISP_SCRATCH *S, uint8_t *Rgb)
{
    if (Plan->Binned) BinnedRow(Plan, Raw, Row, S, Rgb);
    else DemosaicRow(Plan, Raw, Row, S, Rgb);
}

static uint8_t Luma(const YUV_COEFFICIENTS *K, const uint8_t *P)
{
    return ClampByte(16 + ((K->Y[0] * P[0] + K->Y[1] * P[1] + K->Y[2] * P[2] + 128) >> 8));
}

static void Chroma(const YUV_COEFFICIENTS *K, int32_t R, int32_t G, int32_t B, uint8_t *Cb, uint8_t *Cr)
{
    /* R, G, B are sums of four samples (Q2). */
    *Cb = ClampByte(128 + ((K->Cb[0] * R + K->Cb[1] * G + K->Cb[2] * B + 512) >> 10));
    *Cr = ClampByte(128 + ((K->Cr[0] * R + K->Cr[1] * G + K->Cr[2] * B + 512) >> 10));
}

/* Rotate the rendered RGB scanlines directly into the final YUV layout.
 * One destination column pair uses two rendered source rows. Each RGB row
 * is built once, then its pixels are written across the requested row band. */
static void ConvertRotated(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw,
    const MTK_ISP_OUTPUT *Output, uint32_t FirstRow, uint32_t Rows, MTK_ISP_SCRATCH *Scratch,
    const YUV_COEFFICIENTS *K)
{
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    uint32_t W = G->OutputWidth, H = G->OutputHeight;
    uint32_t RenderWidth = H, RenderHeight = W;
    if (!Rows) return;
    for (uint32_t X = 0; X < W; X += 2u) {
        uint32_t SourceRow0, SourceRow1;
        if (G->Rotation == MtkIspRotationClockwise90) {
            SourceRow0 = RenderHeight - 1u - X;
            SourceRow1 = SourceRow0 - 1u;
        } else {
            SourceRow0 = X;
            SourceRow1 = X + 1u;
        }
        uint8_t *First = Scratch->Rgb[0], *Second = Scratch->Rgb[1];
        OutputRow(Plan, Raw, SourceRow0, Scratch, First);
        OutputRow(Plan, Raw, SourceRow1, Scratch, Second);
        for (uint32_t Y = FirstRow; Y < FirstRow + Rows; Y += 2u) {
            uint8_t *L0 = Output->Plane0 + (size_t)Output->Stride0 * Y;
            uint8_t *L1 = L0 + Output->Stride0;
            if (G->Format == MtkIspNv12) {
                uint8_t *Uv = Output->Plane1 + (size_t)Output->Stride1 * (Y / 2u);
                uint32_t Column0 = G->Rotation == MtkIspRotationClockwise90
                    ? Y : RenderWidth - 1u - Y;
                uint32_t Column1 = G->Rotation == MtkIspRotationClockwise90
                    ? Y + 1u : RenderWidth - 2u - Y;
                const uint8_t *A = First + 3u * Column0;
                const uint8_t *B = Second + 3u * Column0;
                const uint8_t *C = First + 3u * Column1;
                const uint8_t *D = Second + 3u * Column1;
                L0[X] = Luma(K, A);
                L0[X + 1u] = Luma(K, B);
                L1[X] = Luma(K, C);
                L1[X + 1u] = Luma(K, D);
                Chroma(K, A[0] + B[0] + C[0] + D[0], A[1] + B[1] + C[1] + D[1],
                       A[2] + B[2] + C[2] + D[2], &Uv[X], &Uv[X + 1u]);
            } else {
                for (uint32_t Half = 0; Half < 2u; ++Half) {
                    uint32_t Column = G->Rotation == MtkIspRotationClockwise90
                        ? Y + Half : RenderWidth - 1u - (Y + Half);
                    const uint8_t *A = First + 3u * Column;
                    const uint8_t *B = Second + 3u * Column;
                    uint8_t *Line = Half ? L1 : L0;
                    Line[2u * X] = Luma(K, A);
                    Line[2u * X + 2u] = Luma(K, B);
                    Chroma(K, 2 * (A[0] + B[0]), 2 * (A[1] + B[1]), 2 * (A[2] + B[2]),
                           &Line[2u * X + 1u], &Line[2u * X + 3u]);
                }
            }
        }
    }
}

MTK_ISP_STATUS MtkIspConvert(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw,
    const MTK_ISP_OUTPUT *Output, uint32_t FirstRow, uint32_t Rows, MTK_ISP_SCRATCH *Scratch)
{
    if (!Plan || !Raw || !Output || !Scratch || !Plan->SourceColumns) return MtkIspInvalid;
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    if ((FirstRow | Rows) & 1u || FirstRow > G->OutputHeight || Rows > G->OutputHeight - FirstRow ||
        !RawFrameValid(Plan, Raw) || !Output->Plane0)
        return MtkIspInvalid;
    uint32_t W = G->OutputWidth, H = G->OutputHeight;
    if (G->Format == MtkIspNv12) {
        if (!Output->Plane1 || Output->Stride0 < W || Output->Stride1 < W ||
            (uint64_t)Output->Stride0 * (H - 1u) + W > Output->Bytes0 ||
            (uint64_t)Output->Stride1 * (H / 2u - 1u) + W > Output->Bytes1)
            return MtkIspInvalid;
    } else if (Output->Stride0 < 2u * W || (uint64_t)Output->Stride0 * (H - 1u) + 2u * W > Output->Bytes0) {
        return MtkIspInvalid;
    }
    const YUV_COEFFICIENTS *K = G->Bt709 ? &Bt709 : &Bt601;
    for (uint32_t I = 0; I < 5; ++I) Scratch->LineId[I] = 0;
    if (MtkIspRotationSwapsAxes(G->Rotation)) {
        ConvertRotated(Plan, Raw, Output, FirstRow, Rows, Scratch, K);
        return MtkIspOk;
    }
    const int Flip = G->Rotation == MtkIspRotation180;
    const uint32_t FirstPixel = Flip ? 3u : 0u, SecondPixel = Flip ? 0u : 3u;
    for (uint32_t Y = FirstRow; Y < FirstRow + Rows; Y += 2u) {
        uint8_t *Top = Scratch->Rgb[0], *Bottom = Scratch->Rgb[1];
        OutputRow(Plan, Raw, Flip ? H - 1u - Y : Y, Scratch, Top);
        OutputRow(Plan, Raw, Flip ? H - 2u - Y : Y + 1u, Scratch, Bottom);
        if (G->Format == MtkIspNv12) {
            uint8_t *L0 = Output->Plane0 + (size_t)Output->Stride0 * Y;
            uint8_t *L1 = L0 + Output->Stride0;
            uint8_t *Uv = Output->Plane1 + (size_t)Output->Stride1 * (Y / 2u);
            for (uint32_t X = 0; X < W; X += 2u) {
                uint32_t Src = Flip ? W - 2u - X : X;
                const uint8_t *P = Top + 3u * Src, *Q = Bottom + 3u * Src;
                L0[X] = Luma(K, P + FirstPixel);
                L0[X + 1u] = Luma(K, P + SecondPixel);
                L1[X] = Luma(K, Q + FirstPixel);
                L1[X + 1u] = Luma(K, Q + SecondPixel);
                Chroma(K, P[0] + P[3] + Q[0] + Q[3], P[1] + P[4] + Q[1] + Q[4],
                       P[2] + P[5] + Q[2] + Q[5], &Uv[X], &Uv[X + 1u]);
            }
        } else {
            for (uint32_t Half = 0; Half < 2u; ++Half) {
                const uint8_t *Rgb = Half ? Bottom : Top;
                uint8_t *Line = Output->Plane0 + (size_t)Output->Stride0 * (Y + Half);
                for (uint32_t X = 0; X < W; X += 2u) {
                    const uint8_t *P = Rgb + 3u * (Flip ? W - 2u - X : X);
                    Line[2u * X] = Luma(K, P + FirstPixel);
                    Line[2u * X + 2u] = Luma(K, P + SecondPixel);
                    Chroma(K, 2 * (P[0] + P[3]), 2 * (P[1] + P[4]), 2 * (P[2] + P[5]),
                           &Line[2u * X + 1u], &Line[2u * X + 3u]);
                }
            }
        }
    }
    return MtkIspOk;
}

static uint32_t IntegerRoot(uint32_t Value)
{
    uint32_t Root = 0, Bit = 1u << 30;
    while (Bit > Value) Bit >>= 2;
    while (Bit) {
        if (Value >= Root + Bit) { Value -= Root + Bit; Root = (Root >> 1) + Bit; }
        else Root >>= 1;
        Bit >>= 2;
    }
    return Root;
}

MTK_ISP_STATUS MtkIspStatistics(const MTK_ISP_PLAN *Plan, const MTK_ISP_RAW_FRAME *Raw,
    uint32_t Budget, MTK_ISP_STATS *Stats)
{
    if (!Plan || !Raw || !Stats || !Plan->SourceColumns || !Budget || !RawFrameValid(Plan, Raw))
        return MtkIspInvalid;
    const MTK_ISP_GEOMETRY *G = &Plan->Geometry;
    MTK_ISP_STATS Out = {0};
    uint32_t Quads = G->CropWidth / 2u, QuadRows = G->CropHeight / 2u;
    uint32_t Step = IntegerRoot(Quads * QuadRows / Budget);
    if (!Step) Step = 1;
    uint32_t Range = (uint32_t)G->WhiteLevel - G->BlackLevel;
    for (uint32_t Qy = Step / 2u; Qy < QuadRows; Qy += Step) {
        uint32_t Y = G->CropY + 2u * Qy;
        int CentreY = Qy >= QuadRows / 4u && Qy < QuadRows - QuadRows / 4u;
        for (uint32_t Qx = Step / 2u; Qx < Quads; Qx += Step) {
            uint32_t X = G->CropX + 2u * Qx;
            uint32_t R = 0, Gs = 0, B = 0, Clip = 0;
            for (uint32_t K = 0; K < 4u; ++K) {
                uint32_t Value = ReadCorrectedSample(Raw, X + (K & 1u), Y + (K >> 1));
                if (Value >= G->WhiteLevel) Clip = 1;
                Value = Black(Value, G->BlackLevel);
                if (Value > Range) Value = Range;
                uint32_t C = Channel(Raw->Order, K & 1u, K >> 1);
                if (C == 0) R = Value;
                else if (C == 3) B = Value;
                else Gs += Value;
            }
            uint32_t Y4 = (R + Gs + B) / 4u;
            uint32_t Weight = CentreY && Qx >= Quads / 4u && Qx < Quads - Quads / 4u ? 2u : 1u;
            Out.Sampled++;
            Out.WeightedLuma += (uint64_t)Y4 * Weight;
            Out.Weight += Weight;
            Out.Histogram[(uint64_t)Y4 * MTK_ISP_HISTOGRAM_BINS / (Range + 1u)]++;
            if (Clip) {
                Out.Clipped++;
                continue;
            }
            Out.SumR += R;
            Out.SumG += Gs;
            Out.SumB += B;
            Out.Counted++;
        }
    }
    *Stats = Out;
    return MtkIspOk;
}

void MtkIspAwbInitialize(MTK_ISP_AWB *Awb, uint16_t GainR, uint16_t GainB)
{
    if (!Awb) return;
    Awb->MinGain = 192;   /* 0.75 */
    Awb->MaxGain = 1024;  /* 4.0 */
    Awb->GainR = GainR < Awb->MinGain ? Awb->MinGain : GainR > Awb->MaxGain ? Awb->MaxGain : GainR;
    Awb->GainB = GainB < Awb->MinGain ? Awb->MinGain : GainB > Awb->MaxGain ? Awb->MaxGain : GainB;
    Awb->Converged = 0;
}

static uint16_t AwbStep(MTK_ISP_AWB *Awb, uint16_t Current, uint64_t Green, uint64_t Colour, int *Settled)
{
    uint64_t Target = Colour ? (Green * 256u + Colour / 2u) / Colour : Awb->MaxGain;
    if (Target < Awb->MinGain) Target = Awb->MinGain;
    if (Target > Awb->MaxGain) Target = Awb->MaxGain;
    int32_t Delta = (int32_t)Target - (int32_t)Current;
    if (Delta > 3 || Delta < -3) *Settled = 0;
    return (uint16_t)((int32_t)Current + Delta / 4);
}

void MtkIspAwbUpdate(MTK_ISP_AWB *Awb, const MTK_ISP_STATS *Stats)
{
    if (!Awb || !Stats || !Stats->Sampled) return;
    /* Too little unclipped content or too dark to judge colour. */
    if (Stats->Counted < Stats->Sampled / 8u || Stats->Counted < 64u) return;
    uint64_t Green = Stats->SumG / 2u;
    if (Green / Stats->Counted < 16u) return;
    int Settled = 1;
    Awb->GainR = AwbStep(Awb, Awb->GainR, Green, Stats->SumR, &Settled);
    Awb->GainB = AwbStep(Awb, Awb->GainB, Green, Stats->SumB, &Settled);
    Awb->Converged = (uint8_t)Settled;
}

MTK_ISP_STATUS MtkIspAeInitialize(MTK_ISP_AE *Ae, const MTK_ISP_AE_LIMITS *Limits,
    uint32_t Range, uint32_t Lines, uint32_t Gain)
{
    if (!Ae || !Limits || !Limits->MinLines || Limits->MaxLines < Limits->MinLines ||
        Limits->MaxLinesSlow < Limits->MaxLines || Limits->MinGain < 1024u ||
        Limits->MaxGain < Limits->MinGain || Limits->MaxGain > 64u * 1024u ||
        Limits->MaxLinesSlow > 0x00ffffffu || Range < 64u || Range > 1023u || Limits->SettleFrames > 8u)
        return MtkIspInvalid;
    Ae->Limits = *Limits;
    Ae->Range = Range;
    Ae->Target = Range * 18u / 100u;
    Ae->Lines = Lines < Limits->MinLines ? Limits->MinLines : Lines > Limits->MaxLines ? Limits->MaxLines : Lines;
    Ae->Gain = Gain < Limits->MinGain ? Limits->MinGain : Gain > Limits->MaxGain ? Limits->MaxGain : Gain;
    Ae->Wait = Limits->SettleFrames;
    Ae->Converged = 0;
    return MtkIspOk;
}

void MtkIspAeUpdate(MTK_ISP_AE *Ae, const MTK_ISP_STATS *Stats, MTK_ISP_AE_RESULT *Result)
{
    if (!Result) return;
    Result->Changed = 0;
    if (!Ae || !Stats || !Ae->Range) return;
    Result->Lines = Ae->Lines;
    Result->Gain = Ae->Gain;
    if (Ae->Wait) {
        Ae->Wait--;
        return;
    }
    if (!Stats->Weight) return;
    const MTK_ISP_AE_LIMITS *L = &Ae->Limits;
    uint64_t Mean = Stats->WeightedLuma / Stats->Weight;
    uint64_t Target = Ae->Target;
    /* Protect highlights when a large part of the frame clips. */
    if (Stats->Clipped * 5u > Stats->Sampled) Target /= 2u;
    else if (Stats->Clipped * 20u > Stats->Sampled) Target = Target * 3u / 4u;
    /* Ratio Q8, limited to x1/4..x4 per step. */
    uint64_t Ratio = Mean ? (Target * 256u + Mean / 2u) / Mean : 1024u;
    if (Ratio > 1024u) Ratio = 1024u;
    if (Ratio < 64u) Ratio = 64u;
    if (Ratio >= 236u && Ratio <= 276u) {
        Ae->Converged = 1;
        return;
    }
    Ae->Converged = 0;
    uint64_t Exposure = (uint64_t)Ae->Lines * Ae->Gain;   /* lines x Q10 gain */
    uint64_t Wanted = (Exposure * Ratio + 128u) >> 8;
    uint64_t Minimum = (uint64_t)L->MinLines * L->MinGain;
    uint64_t Maximum = (uint64_t)L->MaxLinesSlow * L->MaxGain;
    if (Wanted < Minimum) Wanted = Minimum;
    if (Wanted > Maximum) Wanted = Maximum;
    /* Exposure time first, then analog gain, then a longer frame. */
    uint64_t Lines = Wanted / L->MinGain;
    if (Lines > L->MaxLines) Lines = L->MaxLines;
    if (Lines < L->MinLines) Lines = L->MinLines;
    uint64_t Gain = (Wanted + Lines / 2u) / Lines;
    if (Gain > L->MaxGain) {
        Gain = L->MaxGain;
        Lines = (Wanted + Gain / 2u) / Gain;
        if (Lines > L->MaxLinesSlow) Lines = L->MaxLinesSlow;
        if (Lines < L->MaxLines) Lines = L->MaxLines;
    }
    if (Gain < L->MinGain) Gain = L->MinGain;
    if ((uint32_t)Lines == Ae->Lines && (uint32_t)Gain == Ae->Gain) {
        Ae->Converged = 1;
        return;
    }
    Ae->Lines = (uint32_t)Lines;
    Ae->Gain = (uint32_t)Gain;
    Ae->Wait = L->SettleFrames;
    Result->Lines = Ae->Lines;
    Result->Gain = Ae->Gain;
    Result->Changed = 1;
}
