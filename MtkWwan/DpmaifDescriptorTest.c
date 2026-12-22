/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "DpmaifDescriptor.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static void PutLe32(uint8_t *Bytes, uint32_t Value)
{
    Bytes[0] = (uint8_t)Value;
    Bytes[1] = (uint8_t)(Value >> 8);
    Bytes[2] = (uint8_t)(Value >> 16);
    Bytes[3] = (uint8_t)(Value >> 24);
}

static void TestBatAndTx(void)
{
    uint8_t BatBytes[8], TxDataBytes[8], TxMessageBytes[8];
    MTK_DPMAIF_BAT Bat;
    MTK_DPMAIF_TX_DATA TxData;
    MTK_DPMAIF_TX_MESSAGE TxMessage;
    PutLe32(BatBytes, 0x12345678U); PutLe32(BatBytes + 4, 0x000000abU);
    CHECK(MtkDpmaifDecodeBat(BatBytes, sizeof(BatBytes), &Bat) == MtkDpmaifSuccess);
    CHECK(Bat.BufferAddress == UINT64_C(0xab12345678) && Bat.Reserved == 0U);
    PutLe32(BatBytes + 4, 0x123456abU);
    CHECK(MtkDpmaifDecodeBat(BatBytes, sizeof(BatBytes), &Bat) == MtkDpmaifSuccess);
    CHECK(Bat.BufferAddress == UINT64_C(0xab12345678) && Bat.Reserved == 0x123456U);
    CHECK(MtkDpmaifDecodeBat(BatBytes, 7U, &Bat) == MtkDpmaifBufferSize);
    {
        uint8_t EncodedBat[8], BeforeBat[8];
        MTK_DPMAIF_BAT ToEncode = {UINT64_C(0xab12345678), 0};
        CHECK(MtkDpmaifEncodeBat(&ToEncode, EncodedBat, sizeof(EncodedBat)) ==
              MtkDpmaifSuccess);
        CHECK(MtkDpmaifDecodeBat(EncodedBat, sizeof(EncodedBat), &Bat) ==
              MtkDpmaifSuccess);
        CHECK(Bat.BufferAddress == ToEncode.BufferAddress && Bat.Reserved == 0U);
        memcpy(BeforeBat, EncodedBat, sizeof(BeforeBat));
        ToEncode.BufferAddress = UINT64_C(1) << 40;
        CHECK(MtkDpmaifEncodeBat(&ToEncode, EncodedBat, sizeof(EncodedBat)) ==
              MtkDpmaifInvalidParameter);
        CHECK(memcmp(BeforeBat, EncodedBat, sizeof(BeforeBat)) == 0);
        ToEncode.BufferAddress = UINT64_C(0x1234);
        ToEncode.Reserved = 1U;
        CHECK(MtkDpmaifEncodeBat(&ToEncode, EncodedBat, sizeof(EncodedBat)) ==
              MtkDpmaifInvalidParameter);
        CHECK(memcmp(BeforeBat, EncodedBat, sizeof(BeforeBat)) == 0);
    }

    PutLe32(TxDataBytes, (1U << 2) | (0x15U << 3) | (0xcdU << 8) | (0x4321U << 16));
    PutLe32(TxDataBytes + 4, 0x89abcdefU);
    CHECK(MtkDpmaifDecodeTxData(TxDataBytes, sizeof(TxDataBytes), &TxData) == MtkDpmaifSuccess);
    CHECK(TxData.Type == 0U && TxData.Continuation == 1U && TxData.Reserved == 0x15U);
    CHECK(TxData.AddressExtension == 0xcdU && TxData.DataLength == 0x4321U &&
          TxData.AddressLow == 0x89abcdefU && TxData.DataAddress == UINT64_C(0xcd89abcdef));
    MTK_DPMAIF_TX_DATA Before = TxData;
    PutLe32(TxDataBytes, 1U);
    CHECK(MtkDpmaifDecodeTxData(TxDataBytes, sizeof(TxDataBytes), &TxData) == MtkDpmaifWrongType);
    CHECK(memcmp(&TxData, &Before, sizeof(TxData)) == 0);

    PutLe32(TxMessageBytes, 1U | (1U << 2) | (0x123U << 3) | (0x7654U << 16));
    PutLe32(TxMessageBytes + 4, 0x3210U | (0x77U << 16) | (6U << 24) |
            (1U << 27) | (1U << 28) | (2U << 30));
    CHECK(MtkDpmaifDecodeTxMessage(TxMessageBytes, sizeof(TxMessageBytes), &TxMessage) == MtkDpmaifSuccess);
    CHECK(TxMessage.Type == 1U && TxMessage.Continuation == 1U &&
          TxMessage.Reserved0 == 0x123U && TxMessage.PacketLength == 0x7654U);
    CHECK(TxMessage.CountLow == 0x3210U && TxMessage.ChannelId == 0x77U &&
          TxMessage.NetworkType == 6U && TxMessage.Reserved1 == 1U &&
          TxMessage.Ipv4Checksum == 1U && TxMessage.L4Checksum == 0U &&
          TxMessage.Reserved2 == 2U);

    {
        uint8_t Encoded[8], Before[8];
        MTK_DPMAIF_TX_DATA Data = {
            .Type = 0, .Continuation = 1, .AddressExtension = 0xcd,
            .DataLength = 0x4321, .AddressLow = 0x89abcdefU,
            .DataAddress = UINT64_C(0xcd89abcdef)
        };
        MTK_DPMAIF_TX_DATA DecodedData;
        MTK_DPMAIF_TX_MESSAGE Message = {
            .Type = 1, .Continuation = 1, .PacketLength = 0x7654,
            .CountLow = 0x3210, .ChannelId = 0x77, .NetworkType = 0,
            .Ipv4Checksum = 1, .L4Checksum = 1
        };
        MTK_DPMAIF_TX_MESSAGE DecodedMessage;

        memset(Encoded, 0xa5, sizeof(Encoded));
        CHECK(MtkDpmaifEncodeTxData(&Data, Encoded, sizeof(Encoded)) ==
              MtkDpmaifSuccess);
        CHECK(MtkDpmaifDecodeTxData(Encoded, sizeof(Encoded), &DecodedData) ==
              MtkDpmaifSuccess);
        CHECK(DecodedData.Type == Data.Type &&
              DecodedData.Continuation == Data.Continuation &&
              DecodedData.AddressExtension == Data.AddressExtension &&
              DecodedData.DataLength == Data.DataLength &&
              DecodedData.DataAddress == Data.DataAddress);
        memcpy(Before, Encoded, sizeof(Before));
        Data.DataAddress++;
        CHECK(MtkDpmaifEncodeTxData(&Data, Encoded, sizeof(Encoded)) ==
              MtkDpmaifInvalidParameter);
        CHECK(memcmp(Before, Encoded, sizeof(Before)) == 0);
        Data.DataAddress--;
        CHECK(MtkDpmaifEncodeTxData(&Data, Encoded, 7U) ==
              MtkDpmaifBufferSize);
        CHECK(memcmp(Before, Encoded, sizeof(Before)) == 0);

        memset(Encoded, 0xa5, sizeof(Encoded));
        CHECK(MtkDpmaifEncodeTxMessage(&Message, Encoded, sizeof(Encoded)) ==
              MtkDpmaifSuccess);
        CHECK(MtkDpmaifDecodeTxMessage(Encoded, sizeof(Encoded),
              &DecodedMessage) == MtkDpmaifSuccess);
        CHECK(DecodedMessage.Type == Message.Type &&
              DecodedMessage.Continuation == Message.Continuation &&
              DecodedMessage.PacketLength == Message.PacketLength &&
              DecodedMessage.CountLow == Message.CountLow &&
              DecodedMessage.ChannelId == Message.ChannelId &&
              DecodedMessage.NetworkType == Message.NetworkType &&
              DecodedMessage.Ipv4Checksum == Message.Ipv4Checksum &&
              DecodedMessage.L4Checksum == Message.L4Checksum);
        memcpy(Before, Encoded, sizeof(Before));
        Message.Reserved1 = 1U;
        CHECK(MtkDpmaifEncodeTxMessage(&Message, Encoded, sizeof(Encoded)) ==
              MtkDpmaifInvalidParameter);
        CHECK(memcmp(Before, Encoded, sizeof(Before)) == 0);
        Message.Reserved1 = 0;
        Message.Type = 0;
        CHECK(MtkDpmaifEncodeTxMessage(&Message, Encoded, sizeof(Encoded)) ==
              MtkDpmaifWrongType);
    }
}

static void TestV1Pit(void)
{
    uint8_t Bytes[16] = {0};
    MTK_DPMAIF_V1_PIT Pit;
    PutLe32(Bytes, 1U | (1U << 1) | (2U << 2) | (1U << 4) |
                   (0x2aU << 16) | (5U << 24) | (0x1fU << 27));
    PutLe32(Bytes + 4, 0x7654U | (0x0eU << 16) | (6U << 20) | (1U << 31));
    PutLe32(Bytes + 8, 0xffffffffU);
    CHECK(MtkDpmaifV1DecodePit(Bytes, 12U, &Pit) == MtkDpmaifSuccess);
    CHECK(Pit.Kind == MtkDpmaifRxMessage && Pit.Continuation == 1U);
    CHECK(Pit.Entry.Message.ChannelId == 0x2aU && Pit.Entry.Message.Checksum == 2U &&
          Pit.Entry.Message.Error == 1U && Pit.Entry.Message.NetworkType == 5U);
    CHECK(Pit.Entry.Message.CountLow == 0x7654U && Pit.Entry.Message.Flow == 0x0eU &&
          Pit.Entry.Message.Command == 6U);

    PutLe32(Bytes, 1U << 2 | (0x3ffU << 3) | (198U << 16));
    PutLe32(Bytes + 4, 0x12345678U);
    PutLe32(Bytes + 8, 0xfedcba0aU);
    PutLe32(Bytes + 12, 0xffffffffU);
    CHECK(MtkDpmaifV1DecodePit(Bytes, 12U, &Pit) == MtkDpmaifSuccess);
    CHECK(Pit.Kind == MtkDpmaifRxData && Pit.Continuation == 0U && Pit.Entry.Data.BufferType == 1U);
    CHECK(Pit.Entry.Data.BufferId == 0x3ffU && Pit.Entry.Data.CombinedBufferId == 0x3ffU &&
          Pit.Entry.Data.DataLength == 198U && Pit.Entry.Data.DataAddress == UINT64_C(0xa12345678));
    CHECK(MtkDpmaifV1DecodePit(Bytes, 11U, &Pit) == MtkDpmaifBufferSize);
    CHECK(MtkDpmaifV1DecodePit(Bytes, sizeof(Bytes), &Pit) == MtkDpmaifBufferSize);
    CHECK(MtkDpmaifV1DecodePit(NULL, 12U, &Pit) == MtkDpmaifInvalidParameter);
    CHECK(Pit.Kind == MtkDpmaifRxData && Pit.Entry.Data.DataLength == 198U);

    uint32_t Ring[9] = {0};
    memcpy(Ring + 6, Bytes, 12U);
    CHECK(MtkDpmaifV1PeekPit(Ring, sizeof(Ring), 2, 0, &Pit) == MtkDpmaifSuccess);
    CHECK(Pit.Kind == MtkDpmaifRxData && Pit.Entry.Data.DataLength == 198U);
    CHECK(MtkDpmaifV1PeekPit(Ring, sizeof(Ring), 2, 2, &Pit) == MtkDpmaifNoData);
    CHECK(MtkDpmaifV1PeekPit(Ring, sizeof(Ring), 2, 3, &Pit) == MtkDpmaifInvalidParameter);
    CHECK(MtkDpmaifV1PeekPit(Ring, sizeof(Ring) - 1, 2, 0, &Pit) == MtkDpmaifInvalidParameter);
    CHECK(Pit.Kind == MtkDpmaifRxData && Pit.Entry.Data.DataLength == 198U);
}

int main(void)
{
    TestBatAndTx();
    TestV1Pit();
    if (Failure) {
        printf("DpmaifDescriptorTest failed at line %u after %u checks\n", Failure, Checks);
        return 1;
    }
    printf("DPMAIF v1 descriptors: %u field and failure checks passed\n", Checks);
    return 0;
}
