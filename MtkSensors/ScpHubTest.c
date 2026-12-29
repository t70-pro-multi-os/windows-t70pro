/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ScpHub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Checks;
#define CHECK(X) do { ++Checks; if (!(X)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #X); exit(1); } } while (0)

static void Put32(uint8_t *B, uint32_t V) { for (int I = 0; I < 4; ++I) B[I] = (uint8_t)(V >> (8 * I)); }
static uint32_t Get32(const uint8_t *B) { return B[0] | (B[1] << 8) | (B[2] << 16) | ((uint32_t)B[3] << 24); }

static void Crc(void)
{
    /* Maxim/Dallas CRC-8 check value; the stock 256-entry table is this CRC. */
    CHECK(MtkHubCrc8((const uint8_t *)"123456789", 9) == 0xA1);
    const uint8_t One[1] = { 1 };
    CHECK(MtkHubCrc8(One, 1) == 0x5E); /* stock table entry 1 */
    CHECK(MtkHubCrc8(One, 0) == 0);
}

static void Control(void)
{
    MTK_HUB_LINK Link = { 0 };
    uint8_t Frame[MTK_HUB_CONTROL_MAX], Payload[16];
    CHECK(MtkHubEnablePayload(Payload, 20000000ULL, 0) == 16);
    size_t Bytes = MtkHubBuildControl(&Link, MtkHubAccelerometer, MtkHubEnable, Payload, 16, Frame);
    CHECK(Bytes == 24 && Frame[0] == 1 && Frame[1] == 1 && Frame[2] == 1 && Frame[3] == 16);
    CHECK(Frame[4] == MtkHubCrc8(Frame, 4) && !Frame[5] && !Frame[6] && !Frame[7]);
    CHECK(Get32(Frame + 8) == 20000000U && Get32(Frame + 12) == 0 && Get32(Frame + 16) == 0);
    CHECK(Link.Sequence == 1 && Link.Pending && Link.PendingSequence == 1);
    /* Disable: header only. Every attempt gets a new sequence. */
    Bytes = MtkHubBuildControl(&Link, MtkHubAccelerometer, MtkHubDisable, NULL, 0, Frame);
    CHECK(Bytes == 8 && Frame[0] == 2 && Frame[3] == 0 && Link.PendingSequence == 2);
    /* Odd payloads round up to whole words; oversize and bad type refused. */
    uint8_t Odd[5] = { 1, 2, 3, 4, 5 };
    CHECK(MtkHubBuildControl(&Link, MtkHubProximity, MtkHubConfig, Odd, 5, Frame) == 16);
    uint8_t Big[57] = { 0 };
    CHECK(MtkHubBuildControl(&Link, 1, MtkHubConfig, Big, 57, Frame) == 0);
    CHECK(MtkHubBuildControl(&Link, 1, MtkHubConfig, Big, 56, Frame) == 64);
    CHECK(MtkHubBuildControl(&Link, 69, MtkHubEnable, NULL, 0, Frame) == 0);
    CHECK(MtkHubBuildControl(&Link, 1, MtkHubConfig, NULL, 4, Frame) == 0);
    CHECK(!MtkHubEnablePayload(Payload, 0, 0));
    CHECK(MtkHubEnablePayload(Payload, 5000000ULL, 5000000000ULL) == 16 &&
          Get32(Payload) == 5000000U && Get32(Payload + 4) == 0 &&
          Get32(Payload + 8) == (uint32_t)5000000000ULL && Get32(Payload + 12) == 1);
    /* Sequence wraps through 255. */
    Link.Sequence = 254;
    CHECK(MtkHubBuildControl(&Link, 1, MtkHubFlush, NULL, 0, Frame) && Frame[0] == 255 && Link.Sequence == 255);
    CHECK(MtkHubBuildControl(&Link, 1, MtkHubFlush, NULL, 0, Frame) && Frame[0] == 0 && Link.Sequence == 0);
}

static void Ack(void)
{
    MTK_HUB_LINK Link = { 0 };
    uint8_t Frame[MTK_HUB_CONTROL_MAX], Ack[8] = { 0 };
    int Status = 99;
    Ack[4] = MtkHubCrc8(Ack, 4);
    CHECK(MtkHubAcceptAck(&Link, Ack, &Status) == MtkHubIdle);
    Link.Sequence = 7;
    MtkHubBuildControl(&Link, MtkHubGyroscope, MtkHubEnable, NULL, 0, Frame);
    uint8_t Good[8] = { 8, 4, 1, 0 };
    Good[4] = MtkHubCrc8(Good, 4);
    uint8_t Bad[8];
    memcpy(Bad, Good, 8); Bad[4] ^= 1;
    CHECK(MtkHubAcceptAck(&Link, Bad, &Status) == MtkHubCorrupt && Link.Pending);
    memcpy(Bad, Good, 8); Bad[0] = 7; Bad[4] = MtkHubCrc8(Bad, 4);
    CHECK(MtkHubAcceptAck(&Link, Bad, &Status) == MtkHubStale && Link.Pending);
    memcpy(Bad, Good, 8); Bad[2] = 0; Bad[4] = MtkHubCrc8(Bad, 4);
    CHECK(MtkHubAcceptAck(&Link, Bad, &Status) == MtkHubMismatch && Link.Pending);
    CHECK(MtkHubAcceptAck(&Link, Good, &Status) == MtkHubOk && Status == 0 && !Link.Pending);
    CHECK(MtkHubAcceptAck(&Link, Good, &Status) == MtkHubIdle);
    MtkHubBuildControl(&Link, MtkHubGyroscope, MtkHubEnable, NULL, 0, Frame);
    uint8_t Refused[8] = { 9, 4, 1, 0xEA }; /* -22 */
    Refused[4] = MtkHubCrc8(Refused, 4);
    CHECK(MtkHubAcceptAck(&Link, Refused, &Status) == MtkHubRefused && Status == -22 && !Link.Pending);
    MtkHubBuildControl(&Link, 1, MtkHubEnable, NULL, 0, Frame);
    MtkHubCancelPending(&Link);
    CHECK(!Link.Pending);
}

static void Notify(void)
{
    MTK_HUB_LINK Link = {.Sequence = 3};
    uint8_t Frame[MTK_HUB_NOTIFY_BYTES];
    CHECK(MtkHubBuildNotify(&Link, 0, MtkHubNotifyReady, NULL, Frame) == 28);
    CHECK(Frame[0] == 0 && Frame[1] == 0 && Frame[2] == 4 && Frame[3] == 0 && Frame[4] == MtkHubCrc8(Frame, 4));
    CHECK(Link.Sequence == 0 && !Link.Pending);
    uint8_t Ctrl[MTK_HUB_CONTROL_MAX];
    const uint8_t Startup[] = { MtkHubShareMemory, MtkHubShareMemory, MtkHubTimeSync };
    for (unsigned I = 0; I < sizeof(Startup); ++I) {
        CHECK(MtkHubBuildControl(&Link, 0, Startup[I], NULL, 0, Ctrl) == 8 && Ctrl[0] == I + 1);
        MtkHubCancelPending(&Link);
    }
    CHECK(MtkHubBuildNotify(&Link, 0, MtkHubNotifyList, NULL, Frame) == 28 && Frame[0] == 4);
    CHECK(MtkHubBuildControl(&Link, 1, MtkHubDisable, NULL, 0, Ctrl) == 8 && Ctrl[0] == 5);
    MtkHubCancelPending(&Link);
    Link.Sequence = 254;
    CHECK(MtkHubBuildNotify(&Link, 0, MtkHubNotifyList, NULL, Frame) == 28 && Frame[0] == 255);
    CHECK(MtkHubBuildControl(&Link, 1, MtkHubDisable, NULL, 0, Ctrl) == 8 && Ctrl[0] == 0);
    MtkHubCancelPending(&Link);
    CHECK(MtkHubBuildNotify(&Link, 0, MtkHubNotifyList, NULL, Frame) == 28 && Frame[0] == 1);
    CHECK(MtkHubBuildNotify(&Link, 0, 10, NULL, Frame) == 0 && Link.Sequence == 1);
    /* Incoming DATA notify: write position, SCP time and counter. */
    uint8_t In[28] = { 9, 0, MtkHubNotifyData, 77 }; /* length byte not checked */
    Put32(In + 8, 36 * 5);
    Put32(In + 12, 0x89abcdefU); Put32(In + 16, 0x01234567U);
    Put32(In + 20, 0x11111111U); Put32(In + 24, 0x2U);
    In[4] = MtkHubCrc8(In, 4);
    MTK_HUB_NOTIFY N;
    CHECK(MtkHubParseNotify(In, &N) == MtkHubOk && N.Command == 0 && N.Sequence == 9);
    CHECK(MtkHubNotifyWritePosition(&N) == 180U);
    CHECK(MtkHubNotifyScpTime(&N) == 0x0123456789abcdefLL);
    CHECK(MtkHubNotifyCounter(&N) == 0x211111111ULL);
    In[2] = 10; In[4] = MtkHubCrc8(In, 4);
    CHECK(MtkHubParseNotify(In, &N) == MtkHubSkip);
    In[2] = 4; In[4] ^= 0xff;
    CHECK(MtkHubParseNotify(In, &N) == MtkHubCorrupt);
}

static void FirmwareReady(void)
{
    uint8_t Table[MTK_HUB_FIRMWARE_STATUS_BYTES] = { 'T','7','S','C',56,0,0,0,1 };
    memcpy(Table + 10, "T70PROT70SCP01", 14);
    Put32(Table + 36, 12);
    Put32(Table + 44, 0x10FF);
    uint8_t Sum = 0;
    for (size_t Index = 0; Index < sizeof(Table); ++Index) Sum += Table[Index];
    Table[9] = (uint8_t)(0U - Sum);
    CHECK(MtkHubFirmwareReady(Table, sizeof(Table)));
    CHECK(!MtkHubFirmwareReady(Table, sizeof(Table) - 1));
    ++Table[9];
    CHECK(!MtkHubFirmwareReady(Table, sizeof(Table)));
    Table[9] += 15; /* compensate for dropping the optional sensor READY bit */
    Table[45] = 0;
    CHECK(!MtkHubFirmwareReady(Table, sizeof(Table)));
}

static void Share(void)
{
    MTK_HUB_LINK Link = { 0 };
    uint8_t Payload[36], Frame[MTK_HUB_CONTROL_MAX];
    const MTK_HUB_SHARE_ENTRY First[4] = {
        { MtkHubPayloadData, 0x7f2ca700U }, { MtkHubPayloadSuper, 0x7f76d800U },
        { MtkHubPayloadList, 0x7f77d800U }, { MtkHubPayloadDebug, 0x7f77e800U } };
    CHECK(MtkHubSharePayload(Payload, First, 4) == 36);
    CHECK(MtkHubBuildControl(&Link, 0, MtkHubShareMemory, Payload, 36, Frame) == 44);
    /* Stock share_mem_config: [8] count, type at 9 + 8k, base at 13 + 8k. */
    CHECK(Frame[3] == 36 && Frame[8] == 4);
    for (int K = 0; K < 4; ++K)
        CHECK(Frame[9 + 8 * K] == First[K].PayloadType && Get32(Frame + 13 + 8 * K) == First[K].Base &&
              !Frame[10 + 8 * K] && !Frame[11 + 8 * K] && !Frame[12 + 8 * K]);
    const MTK_HUB_SHARE_ENTRY Bad[1] = { { 6, 1 } }, Null[1] = { { 0, 0 } };
    CHECK(!MtkHubSharePayload(Payload, Bad, 1) && !MtkHubSharePayload(Payload, Null, 1));
    CHECK(!MtkHubSharePayload(Payload, First, 5) && !MtkHubSharePayload(Payload, First, 0));
    CHECK(MtkHubPayloadItemBytes(MtkHubPayloadData) == 36 && MtkHubPayloadItemBytes(MtkHubPayloadDebug) == 4040);
    CHECK(MtkHubPayloadItemBytes(MtkHubPayloadCount) == 0);
    uint8_t Sync[MTK_HUB_TIME_SYNC_BYTES];
    const MTK_HUB_TIME_SYNC Time = {5000000000ULL, 65000000ULL, 4000000000ULL, 123456U, 5, 6, 7, 8, 9};
    CHECK(MtkHubTimeSyncPayload(Sync, &Time) == 48);
    CHECK(MtkHubBuildControl(&Link, 0, MtkHubTimeSync, Sync, sizeof(Sync), Frame) == 56 && Frame[3] == 48);
    CHECK(Get32(Sync) == 0x2a05f200U && Get32(Sync + 4) == 1 &&
          Get32(Sync + 8) == 65000000U && Get32(Sync + 12) == 0 &&
          Get32(Sync + 16) == 4000000000U && Get32(Sync + 20) == 0);
    CHECK(Get32(Sync + 24) == 123456U && Get32(Sync + 28) == 5 &&
          Get32(Sync + 32) == 6 && Get32(Sync + 36) == 7 &&
          Get32(Sync + 40) == 8 && Get32(Sync + 44) == 9);
    CHECK(!MtkHubTimeSyncPayload(Sync, NULL));
}

static void Rings(void)
{
    MTK_HUB_RING Ring;
    uint8_t Header[16];
    CHECK(MtkHubRingInit(&Ring, 0x100000, 36, Header));
    CHECK(Ring.BufferBytes == 0xFFFD8 && Get32(Header) == 0 && Get32(Header + 4) == 0 &&
          Get32(Header + 8) == 0xFFFD8 && Get32(Header + 12) == 36);
    CHECK(MtkHubRingHeaderMatches(&Ring, Header));
    Put32(Header + 12, 40);
    CHECK(!MtkHubRingHeaderMatches(&Ring, Header));
    CHECK(MtkHubRingInit(&Ring, 0x1000, 40, Header) && Ring.BufferBytes == 4080);
    CHECK(MtkHubRingInit(&Ring, 0x2000, 4040, Header) && Ring.BufferBytes == 8080); /* two items fit */
    CHECK(!MtkHubRingInit(&Ring, 0x1000, 4040, Header));
    CHECK(!MtkHubRingInit(&Ring, 87, 36, Header)); /* one item only */
    CHECK(!MtkHubRingInit(&Ring, 0x1000, 37, Header));
    CHECK(MtkHubRingInit(&Ring, 16 + 36 * 4, 36, Header) && Ring.BufferBytes == 144);
    uint32_t Offset, Bytes;
    CHECK(MtkHubRingSpan(&Ring, 0, &Offset, &Bytes) == MtkHubEmpty);
    CHECK(MtkHubRingSpan(&Ring, 72, &Offset, &Bytes) == MtkHubOk && Offset == 0 && Bytes == 72);
    MtkHubRingAdvance(&Ring, Bytes);
    CHECK(Ring.Read == 72);
    /* Wrapped writer: first the tail, then from zero. */
    CHECK(MtkHubRingSpan(&Ring, 36, &Offset, &Bytes) == MtkHubOk && Offset == 72 && Bytes == 72);
    MtkHubRingAdvance(&Ring, Bytes);
    CHECK(Ring.Read == 0);
    CHECK(MtkHubRingSpan(&Ring, 36, &Offset, &Bytes) == MtkHubOk && Offset == 0 && Bytes == 36);
    CHECK(MtkHubRingSpan(&Ring, 144, &Offset, &Bytes) == MtkHubCorrupt);
    CHECK(MtkHubRingSpan(&Ring, 35, &Offset, &Bytes) == MtkHubCorrupt);
}

static void Items(void)
{
    uint8_t Raw[36] = { MtkHubAccelerometer, MtkHubActionData, 3, 0 };
    Put32(Raw + 4, 0x55667788U); Put32(Raw + 8, 0x1U);
    Put32(Raw + 12, 9807U); Put32(Raw + 16, (uint32_t)-1000); Put32(Raw + 20, 0);
    MTK_HUB_ITEM Item;
    CHECK(MtkHubDecodeItem(Raw, &Item) == MtkHubOk && Item.Accuracy == 3 &&
          Item.Timestamp == 0x155667788LL && Item.Value[0] == 9807 && Item.Value[1] == -1000);
    Raw[0] = 69; CHECK(MtkHubDecodeItem(Raw, &Item) == MtkHubSkip);
    Raw[0] = 0; CHECK(MtkHubDecodeItem(Raw, &Item) == MtkHubSkip);
    Raw[0] = 1; Raw[1] = 7; CHECK(MtkHubDecodeItem(Raw, &Item) == MtkHubSkip);
    /* A zero timestamp is still a sample (stock accepts any timestamp). */
    Raw[1] = 0; memset(Raw + 4, 0, 8);
    CHECK(MtkHubDecodeItem(Raw, &Item) == MtkHubOk && Item.Timestamp == 0);
}

static void List(void)
{
    uint8_t Bytes[40 * 6] = { 0 };
    const struct { uint8_t Type; uint32_t Gain; const char *Name; const char *Vendor; } Rows[6] = {
        { 1, 1000, "icm4n607_acc", "iven_sense" }, { 0, 1, "zero", "x" },
        { 4, 1000000, "icm4n607_gyro", "iven_sense" }, { 69, 1, "big", "x" },
        { 5, 0, "nogain", "x" }, { 1, 5, "duplicate_and_a_long_name", "x" } };
    for (int I = 0; I < 6; ++I) {
        Bytes[I * 40] = Rows[I].Type;
        Put32(Bytes + I * 40 + 4, Rows[I].Gain);
        strncpy((char *)Bytes + I * 40 + 8, Rows[I].Name, 16);
        strncpy((char *)Bytes + I * 40 + 24, Rows[I].Vendor, 16);
    }
    MTK_HUB_LIST L;
    MtkHubListReset(&L);
    CHECK(MtkHubListParse(&L, Bytes, sizeof(Bytes)) == MtkHubOk && L.Count == 2 && L.Skipped == 4);
    CHECK(L.ZeroGainMask[0] == (1U << MtkHubLight) && !L.ZeroGainMask[1] && !L.ZeroGainMask[2]);
    CHECK(L.Gain[1] == 1000 && L.Gain[4] == 1000000 && !strcmp(L.Name[1], "icm4n607_acc") &&
          !strcmp(L.Vendor[4], "iven_sense"));
    CHECK(MtkHubListHas(&L, 4) && !MtkHubListHas(&L, 5) && !MtkHubListHas(&L, 0) && !MtkHubListHas(&L, 200));
    MTK_HUB_ITEM Item = { 1, 0, 3, 1, { 9807, -1000, 0, 0, 0, 0 } };
    float V[3];
    CHECK(MtkHubScale(&L, &Item, V, 3) && V[0] > 9.8069f && V[0] < 9.8071f && V[1] == -1.0f);
    Item.Type = 5;
    CHECK(!MtkHubScale(&L, &Item, V, 1));
    MtkHubListReset(&L);
    CHECK(MtkHubListParse(&L, Bytes + 40, 40) == MtkHubEmpty);
    /* A trailing partial entry is ignored. */
    MtkHubListReset(&L);
    CHECK(MtkHubListParse(&L, Bytes, 79) == MtkHubOk && L.Count == 1);
}

static void Config(void)
{
    MTK_HUB_CONFIG_LAYOUT Layout;
    CHECK(MtkHubConfigLayout(MtkHubGyroscope, &Layout) && Layout.BiasBytes == 12 && Layout.CaliBytes == 12 &&
          Layout.TempBytes == 24);
    CHECK(MtkHubConfigLayout(MtkHubMagnetometer, &Layout) && Layout.CaliBytes == 24);
    CHECK(MtkHubConfigLayout(MtkHubProximity, &Layout) && Layout.CaliBytes == 8 && !Layout.BiasBytes);
    CHECK(!MtkHubConfigLayout(MtkHubLight, &Layout));
    uint8_t Blob[48] = { 0 };
    MTK_HUB_ITEM Bias = { MtkHubGyroscope, MtkHubActionBias, 0, 0, { 1, 2, 3, 4, 5, 6 } };
    CHECK(MtkHubConfigUpdate(MtkHubGyroscope, &Bias, Blob, sizeof(Blob)) == 1);
    CHECK(Get32(Blob) == 1 && Get32(Blob + 8) == 3 && Get32(Blob + 12) == 0);
    CHECK(MtkHubConfigUpdate(MtkHubGyroscope, &Bias, Blob, sizeof(Blob)) == 0);
    MTK_HUB_ITEM Temp = { MtkHubGyroscope, MtkHubActionTemp, 0, 0, { 7, 8, 9, 10, 11, 12 } };
    CHECK(MtkHubConfigUpdate(MtkHubGyroscope, &Temp, Blob, sizeof(Blob)) == 1);
    CHECK(Get32(Blob + 24) == 7 && Get32(Blob + 44) == 12);
    MTK_HUB_ITEM Cali = { MtkHubProximity, MtkHubActionCali, 0, 0, { 6200, 5800 } };
    uint8_t Prox[8] = { 0 };
    CHECK(MtkHubConfigUpdate(MtkHubProximity, &Cali, Prox, sizeof(Prox)) == 1 && Get32(Prox + 4) == 5800);
    CHECK(MtkHubConfigUpdate(MtkHubGyroscope, &Bias, Blob, 47) == 0);
    MTK_HUB_ITEM Data = { MtkHubGyroscope, MtkHubActionData, 0, 0, { 0 } };
    CHECK(MtkHubConfigUpdate(MtkHubGyroscope, &Data, Blob, sizeof(Blob)) == 0);
}

int main(void)
{
    Crc();
    Control();
    Ack();
    Notify();
    FirmwareReady();
    Share();
    Rings();
    Items();
    List();
    Config();
    printf("ScpHub: %u checks passed\n", Checks);
    return 0;
}
