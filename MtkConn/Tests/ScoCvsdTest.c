// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../ScoCvsd.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static unsigned Checks;
#define CHECK(Condition) do { ++Checks; assert(Condition); } while (0)

typedef struct {
    double Accumulator, Step;
    unsigned History, Decisions;
} REFERENCE;

// Independent floating-point recurrence. Track a four-bit window instead
// of the production run counter to check update order and bit polarity.
static void ReferenceDecode(REFERENCE *State, uint8_t Byte)
{
    for (unsigned Bit = 0; Bit < 8; ++Bit) {
        const unsigned Decision = (Byte >> Bit) & 1U;
        State->History = ((State->History << 1) | Decision) & 15U;
        ++State->Decisions;
        if (State->Decisions >= 4 && (!State->History || State->History == 15U))
            State->Step = fmin(State->Step + 10.0, 1280.0);
        else
            State->Step = fmax(State->Step * 1023.0 / 1024.0, 10.0);
        State->Accumulator = fmax(-32768.0, fmin(32767.0, State->Accumulator * 31.0 / 32.0 +
                                                 (Decision ? -State->Step : State->Step)));
    }
}

static void TestDecoderReference(void)
{
    MTK_HFP_CVSD_DECODER Decoder;
    REFERENCE Ref = {0, 10, 0, 0};
    uint32_t Random = 0x674bc219U;
    MtkHfpCvsdResetDecoder(&Decoder);
    for (unsigned Octet = 0; Octet < 4096; ++Octet) {
        Random = Random * 1664525U + 1013904223U;
        uint8_t Byte = (uint8_t)(Random >> 24);
        // Include sustained extrema as well as asymmetric decision windows.
        if (Octet >= 1024 && Octet < 1152) Byte = 0x00;
        if (Octet >= 2048 && Octet < 2176) Byte = 0xff;
        int16_t Sample;
        ReferenceDecode(&Ref, Byte);
        MtkHfpCvsdDecode(&Decoder, &Byte, &Sample, 1);
        CHECK(fabs(Decoder.State.Accumulator / 65536.0 - Ref.Accumulator) < 0.08);
        CHECK(fabs(Decoder.State.Step / 65536.0 - Ref.Step) < 0.02);
    }
}

static void TestSilenceAndPolarity(void)
{
    MTK_HFP_CVSD_ENCODER Encoder;
    MTK_HFP_CVSD_DECODER Decoder;
    int16_t Input[512] = {0}, Output[512];
    uint8_t Bytes[512];
    MtkHfpCvsdResetEncoder(&Encoder);
    MtkHfpCvsdEncode(&Encoder, Input, Bytes, 512);
    for (unsigned Index = 0; Index < 512; ++Index) CHECK(Bytes[Index] == 0xaa);

    for (unsigned Pattern = 0; Pattern < 2; ++Pattern) {
        memset(Bytes, Pattern ? 0xff : 0x00, sizeof(Bytes));
        MtkHfpCvsdResetDecoder(&Decoder);
        MtkHfpCvsdDecode(&Decoder, Bytes, Output, 512);
        if (Pattern) {
            CHECK(Decoder.State.Accumulator == INT32_MIN);
            CHECK(Output[511] < -31000);
        } else {
            CHECK(Decoder.State.Accumulator == 2147418112);
            CHECK(Output[511] > 31000);
        }
    }
}

static void TestSplitAndConceal(void)
{
    MTK_HFP_CVSD_ENCODER Encoder, ChunkEncoder;
    MTK_HFP_CVSD_DECODER Decoder, ChunkDecoder;
    int16_t Input[257], Output[257], ChunkOutput[257];
    uint8_t Bytes[257], ChunkBytes[257];
    for (unsigned Frame = 0; Frame < 257; ++Frame)
        Input[Frame] = (int16_t)(((int)(Frame % 37) - 18) * 800);
    MtkHfpCvsdResetEncoder(&Encoder);
    MtkHfpCvsdResetEncoder(&ChunkEncoder);
    MtkHfpCvsdEncode(&Encoder, Input, Bytes, 257);
    MtkHfpCvsdEncode(&ChunkEncoder, Input, ChunkBytes, 17);
    MtkHfpCvsdEncode(&ChunkEncoder, Input + 17, ChunkBytes + 17, 1);
    MtkHfpCvsdEncode(&ChunkEncoder, Input + 18, ChunkBytes + 18, 239);
    CHECK(!memcmp(Bytes, ChunkBytes, sizeof(Bytes)));

    MtkHfpCvsdResetDecoder(&Decoder);
    MtkHfpCvsdResetDecoder(&ChunkDecoder);
    MtkHfpCvsdDecode(&Decoder, Bytes, Output, 257);
    MtkHfpCvsdDecode(&ChunkDecoder, Bytes, ChunkOutput, 30);
    MtkHfpCvsdDecode(&ChunkDecoder, Bytes + 30, ChunkOutput + 30, 60);
    MtkHfpCvsdDecode(&ChunkDecoder, Bytes + 90, ChunkOutput + 90, 167);
    CHECK(!memcmp(Output, ChunkOutput, sizeof(Output)));

    memset(Bytes, Decoder.State.LastBit ? 0xaa : 0x55, sizeof(Bytes));
    MtkHfpCvsdDecode(&Decoder, Bytes, Output, 257);
    MtkHfpCvsdConceal(&ChunkDecoder, ChunkOutput, 30);
    MtkHfpCvsdConceal(&ChunkDecoder, ChunkOutput + 30, 227);
    CHECK(!memcmp(Output, ChunkOutput, sizeof(Output)));
    for (unsigned Index = 249; Index < 257; ++Index)
        CHECK(ChunkOutput[Index] >= -12 && ChunkOutput[Index] <= 12);

    MtkHfpCvsdEncode(&Encoder, NULL, NULL, 0);
    MtkHfpCvsdDecode(&Decoder, NULL, NULL, 0);
    MtkHfpCvsdConceal(&Decoder, NULL, 0);
}

int main(void)
{
    TestDecoderReference();
    TestSilenceAndPolarity();
    TestSplitAndConceal();
    printf("CVSD codec: %u checks passed (Core recurrence, bit order, saturation, framing and loss)\n", Checks);
    return 0;
}
