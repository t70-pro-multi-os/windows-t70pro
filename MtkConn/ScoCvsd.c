// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ScoCvsd.h"
#include <string.h>

#define CVSD_CLOCK_RATIO 8U
#define CVSD_FRACTION INT32_C(65536)
#define CVSD_MIN_STEP (UINT32_C(10) * CVSD_FRACTION)
#define CVSD_MAX_STEP (UINT32_C(1280) * CVSD_FRACTION)
#define CVSD_FILTER_SCALE INT32_C(32768)

/* A 191-tap Hamming-windowed sinc, cutoff 3650 Hz at 64000 Hz.
 * Generate sinc(2 * 3650 / 64000 * (i - 95)) times the Hamming window,
 * normalize the sum to one and round to Q15. The center tap corrects the
 * rounding residual. The encoder evaluates eight interpolation phases.
 * The decoder low-passes before taking each eighth sample. */
static const int16_t Filter[MTK_HFP_CVSD_RX_HISTORY] = {
        4,     7,     9,     9,     9,     7,     5,     1,    -3,    -7,
      -11,   -13,   -14,   -14,   -11,    -7,    -1,     6,    14,    20,
       24,    26,    24,    19,    10,    -2,   -14,   -27,   -37,   -43,
      -45,   -40,   -29,   -12,     8,    29,    49,    64,    73,    72,
       61,    41,    13,   -20,   -54,   -84,  -106,  -115,  -110,   -89,
      -54,    -8,    43,    94,   138,   167,   176,   162,   125,    67,
       -5,   -85,  -160,  -222,  -260,  -267,  -238,  -174,   -79,    36,
      160,   275,   366,   418,   419,   364,   251,    89,  -108,  -319,
     -517,  -675,  -767,  -767,  -659,  -434,   -95,   348,   870,  1440,
     2020,  2569,  3047,  3418,  3652,  3734,  3652,  3418,  3047,  2569,
     2020,  1440,   870,   348,   -95,  -434,  -659,  -767,  -767,  -675,
     -517,  -319,  -108,    89,   251,   364,   419,   418,   366,   275,
      160,    36,   -79,  -174,  -238,  -267,  -260,  -222,  -160,   -85,
       -5,    67,   125,   162,   176,   167,   138,    94,    43,    -8,
      -54,   -89,  -110,  -115,  -106,   -84,   -54,   -20,    13,    41,
       61,    72,    73,    64,    49,    29,     8,   -12,   -29,   -40,
      -45,   -43,   -37,   -27,   -14,    -2,    10,    19,    24,    26,
       24,    20,    14,     6,    -1,    -7,   -11,   -14,   -14,   -13,
      -11,    -7,    -3,     1,     5,     7,     9,     9,     9,     7,
        4,
};
static const unsigned PhaseSum[CVSD_CLOCK_RATIO] = {4094, 4096, 4099, 4098, 4099, 4096, 4094, 4092};

static int16_t ClipSample(int64_t Sample)
{
    if (Sample > INT16_MAX) return INT16_MAX;
    if (Sample < INT16_MIN) return INT16_MIN;
    return (int16_t)Sample;
}

static int16_t RoundedSample(int64_t Sum, unsigned Scale)
{
    if (Sum >= 0) return ClipSample((Sum + Scale / 2) / Scale);
    return ClipSample(-((-Sum + Scale / 2) / Scale));
}

/* Bluetooth Core 6.0, BR/EDR Baseband 9.2. State is Q16 so the 31/32
 * and 1023/1024 decays retain their fractions across bit decisions. */
static int32_t Predict(const MTK_HFP_CVSD_STATE *State)
{
    return (int32_t)((int64_t)State->Accumulator * 31 / 32);
}

static void Advance(MTK_HFP_CVSD_STATE *State, unsigned Bit)
{
    if (!State->RunLength || Bit != State->LastBit) {
        State->RunLength = 1;
        State->LastBit = (uint8_t)Bit;
    } else if (State->RunLength < 4) {
        State->RunLength++;
    }

    if (State->RunLength == 4) {
        State->Step += CVSD_MIN_STEP;
        if (State->Step > CVSD_MAX_STEP) State->Step = CVSD_MAX_STEP;
    } else {
        State->Step = (uint32_t)((uint64_t)State->Step * 1023 / 1024);
        if (State->Step < CVSD_MIN_STEP) State->Step = CVSD_MIN_STEP;
    }

    // On the air, a one is a negative decision.
    int64_t Accumulator = Predict(State);
    Accumulator += Bit ? -(int64_t)State->Step : State->Step;
    const int64_t Minimum = (int64_t)INT16_MIN * CVSD_FRACTION;
    const int64_t Maximum = (int64_t)INT16_MAX * CVSD_FRACTION;
    if (Accumulator < Minimum) Accumulator = Minimum;
    if (Accumulator > Maximum) Accumulator = Maximum;
    State->Accumulator = (int32_t)Accumulator;
}

void MtkHfpCvsdResetEncoder(MTK_HFP_CVSD_ENCODER *Encoder)
{
    memset(Encoder, 0, sizeof(*Encoder));
    Encoder->State.Step = CVSD_MIN_STEP;
}

void MtkHfpCvsdResetDecoder(MTK_HFP_CVSD_DECODER *Decoder)
{
    memset(Decoder, 0, sizeof(*Decoder));
    Decoder->State.Step = CVSD_MIN_STEP;
}

void MtkHfpCvsdEncode(MTK_HFP_CVSD_ENCODER *Encoder, const int16_t *Samples,
                      uint8_t *Bytes, size_t Frames)
{
    for (size_t Frame = 0; Frame < Frames; ++Frame) {
        for (unsigned Tap = MTK_HFP_CVSD_TX_HISTORY - 1U; Tap > 0; --Tap)
            Encoder->History[Tap] = Encoder->History[Tap - 1U];
        Encoder->History[0] = Samples[Frame];

        uint8_t Octet = 0;
        for (unsigned Phase = 0; Phase < CVSD_CLOCK_RATIO; ++Phase) {
            int64_t Sum = 0;
            unsigned Tap = 0;
            for (unsigned Index = Phase; Index < MTK_HFP_CVSD_RX_HISTORY; Index += CVSD_CLOCK_RATIO)
                Sum += (int64_t)Filter[Index] * Encoder->History[Tap++];
            int32_t Input = (int32_t)RoundedSample(Sum, PhaseSum[Phase]) * CVSD_FRACTION;
            unsigned Bit = Input < Predict(&Encoder->State);
            Advance(&Encoder->State, Bit);
            Octet |= (uint8_t)(Bit << Phase);
        }
        Bytes[Frame] = Octet;
    }
}

static int16_t DecodeOctet(MTK_HFP_CVSD_DECODER *Decoder, uint8_t Octet)
{
    for (unsigned Bit = 0; Bit < CVSD_CLOCK_RATIO; ++Bit) {
        Advance(&Decoder->State, (Octet >> Bit) & 1U);
        Decoder->History[Decoder->Next] = RoundedSample(Predict(&Decoder->State), CVSD_FRACTION);
        if (++Decoder->Next == MTK_HFP_CVSD_RX_HISTORY) Decoder->Next = 0;
    }

    int64_t Sum = 0;
    unsigned Index = Decoder->Next;
    for (unsigned Tap = 0; Tap < MTK_HFP_CVSD_RX_HISTORY; ++Tap) {
        if (!Index) Index = MTK_HFP_CVSD_RX_HISTORY;
        Sum += (int64_t)Filter[Tap] * Decoder->History[--Index];
    }
    return RoundedSample(Sum, CVSD_FILTER_SCALE);
}

void MtkHfpCvsdDecode(MTK_HFP_CVSD_DECODER *Decoder, const uint8_t *Bytes,
                      int16_t *Samples, size_t Frames)
{
    for (size_t Frame = 0; Frame < Frames; ++Frame)
        Samples[Frame] = DecodeOctet(Decoder, Bytes[Frame]);
}

void MtkHfpCvsdConceal(MTK_HFP_CVSD_DECODER *Decoder, int16_t *Samples, size_t Frames)
{
    // Start opposite to the last decision so a concealment block cannot
    // extend a same-bit run. Alternating decisions decay the predictor and step.
    const uint8_t Silence = Decoder->State.RunLength && !Decoder->State.LastBit ? 0x55 : 0xaa;
    for (size_t Frame = 0; Frame < Frames; ++Frame)
        Samples[Frame] = DecodeOctet(Decoder, Silence);
}
