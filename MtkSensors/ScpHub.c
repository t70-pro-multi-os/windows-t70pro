/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ScpHub.h"

static uint32_t Get32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) |
           ((uint32_t)Bytes[2] << 16) | ((uint32_t)Bytes[3] << 24);
}

static uint64_t Get64(const uint8_t *Bytes)
{
    return (uint64_t)Get32(Bytes) | ((uint64_t)Get32(Bytes + 4) << 32);
}

static void Put32(uint8_t *Bytes, uint32_t Value)
{
    for (unsigned Index = 0; Index < 4; ++Index) Bytes[Index] = (uint8_t)(Value >> (Index * 8));
}

static void Put64(uint8_t *Bytes, uint64_t Value)
{
    Put32(Bytes, (uint32_t)Value);
    Put32(Bytes + 4, (uint32_t)(Value >> 32));
}

static int32_t Signed32(uint32_t Bits)
{
    return Bits > INT32_MAX ? (int32_t)((int64_t)Bits - ((int64_t)1 << 32)) : (int32_t)Bits;
}

static void Zero(void *Buffer, size_t Bytes)
{
    volatile uint8_t *Byte = Buffer;
    while (Bytes--) *Byte++ = 0;
}

int MtkHubFirmwareReady(const uint8_t *Table, size_t Bytes)
{
    static const char Oem[] = "T70PROT70SCP01";
    if (!Table || Bytes != MTK_HUB_FIRMWARE_STATUS_BYTES || Get32(Table) != 0x43533754U ||
        Get32(Table + 4) != Bytes || Table[8] != 1 || Get32(Table + 36) != 12 ||
        Get32(Table + 40) != 0 || (Get32(Table + 44) & 0x10FFU) != 0x10FFU)
        return 0;
    for (size_t Index = 0; Index < sizeof(Oem) - 1; ++Index)
        if (Table[10 + Index] != (uint8_t)Oem[Index]) return 0;
    unsigned Sum = 0;
    for (size_t Index = 0; Index < Bytes; ++Index) Sum += Table[Index];
    return (Sum & 0xFFU) == 0;
}

/* Maxim/Dallas CRC-8 (reflected 0x8C, init 0): equals the stock table. */
uint8_t MtkHubCrc8(const uint8_t *Bytes, size_t Count)
{
    uint8_t Crc = 0;
    for (size_t Index = 0; Index < Count; ++Index) {
        Crc ^= Bytes[Index];
        for (unsigned Bit = 0; Bit < 8; ++Bit)
            Crc = (uint8_t)((Crc >> 1) ^ ((Crc & 1U) ? 0x8cU : 0U));
    }
    return Crc;
}

uint32_t MtkHubPayloadItemBytes(MTK_HUB_PAYLOAD Payload)
{
    static const uint32_t Items[MtkHubPayloadCount] = { 36U, 76U, 40U, 4040U, 64U, 64U };
    return (unsigned)Payload < MtkHubPayloadCount ? Items[Payload] : 0U;
}

static void Header(uint8_t *Frame, uint8_t Sequence, uint8_t Type, uint8_t Command, uint8_t Length)
{
    Frame[0] = Sequence;
    Frame[1] = Type;
    Frame[2] = Command;
    Frame[3] = Length;
    Frame[4] = MtkHubCrc8(Frame, 4);
}

size_t MtkHubBuildControl(MTK_HUB_LINK *Link, uint8_t Type, uint8_t Command,
                          const void *Payload, uint8_t PayloadBytes,
                          uint8_t Frame[MTK_HUB_CONTROL_MAX])
{
    if (!Link || !Frame || (PayloadBytes && !Payload) ||
        PayloadBytes > MTK_HUB_CONTROL_MAX - MTK_HUB_CONTROL_HEADER || Type >= MTK_HUB_TYPE_LIMIT)
        return 0;
    Zero(Frame, MTK_HUB_CONTROL_MAX);
    const uint8_t Sequence = ++Link->Sequence;
    Header(Frame, Sequence, Type, Command, PayloadBytes);
    for (unsigned Index = 0; Index < PayloadBytes; ++Index)
        Frame[MTK_HUB_CONTROL_HEADER + Index] = ((const uint8_t *)Payload)[Index];
    Link->Pending = 1;
    Link->PendingSequence = Sequence;
    Link->PendingType = Type;
    Link->PendingCommand = Command;
    return (MTK_HUB_CONTROL_HEADER + PayloadBytes + 3U) & ~(size_t)3U;
}

size_t MtkHubBuildNotify(MTK_HUB_LINK *Link, uint8_t Type, uint8_t Command,
                         const int32_t *Values, uint8_t Frame[MTK_HUB_NOTIFY_BYTES])
{
    if (!Link || !Frame || Type >= MTK_HUB_TYPE_LIMIT || Command > MtkHubNotifyLast) return 0;
    Zero(Frame, MTK_HUB_NOTIFY_BYTES);
    /* RV55_A checks both host pins against the same previous byte. READY
     * can establish a new baseline, matching the zero sent by ScpBootDxe.
     * Numbering LIST separately makes the SCP discard the first request. */
    if (Command == MtkHubNotifyReady) Link->Sequence = 0;
    else ++Link->Sequence;
    Header(Frame, Link->Sequence, Type, Command, Values ? 20U : 0U);
    if (Values)
        for (unsigned Index = 0; Index < 5; ++Index) Put32(Frame + 8 + Index * 4, (uint32_t)Values[Index]);
    return MTK_HUB_NOTIFY_BYTES;
}

MTK_HUB_STATUS MtkHubAcceptAck(MTK_HUB_LINK *Link, const uint8_t Ack[MTK_HUB_ACK_BYTES],
                               int *FirmwareStatus)
{
    if (!Link || !Ack || !FirmwareStatus) return MtkHubInvalid;
    /* Stock order: CRC, sequence, type and command, then the result. */
    if (MtkHubCrc8(Ack, 4) != Ack[4]) return MtkHubCorrupt;
    if (!Link->Pending) return MtkHubIdle;
    if (Ack[0] != Link->PendingSequence) return MtkHubStale;
    if (Ack[1] != Link->PendingType || Ack[2] != Link->PendingCommand) return MtkHubMismatch;
    Link->Pending = 0;
    *FirmwareStatus = (Ack[3] & 0x80U) ? (int)Ack[3] - 256 : (int)Ack[3];
    return *FirmwareStatus < 0 ? MtkHubRefused : MtkHubOk;
}

void MtkHubCancelPending(MTK_HUB_LINK *Link)
{
    if (Link) Link->Pending = 0;
}

MTK_HUB_STATUS MtkHubParseNotify(const uint8_t Frame[MTK_HUB_NOTIFY_BYTES], MTK_HUB_NOTIFY *Notify)
{
    if (!Frame || !Notify) return MtkHubInvalid;
    if (MtkHubCrc8(Frame, 4) != Frame[4]) return MtkHubCorrupt;
    if (Frame[2] > MtkHubNotifyLast) return MtkHubSkip;
    Notify->Sequence = Frame[0];
    Notify->Type = Frame[1];
    Notify->Command = Frame[2];
    for (unsigned Index = 0; Index < 5; ++Index) Notify->Value[Index] = Signed32(Get32(Frame + 8 + Index * 4));
    return MtkHubOk;
}

uint32_t MtkHubNotifyWritePosition(const MTK_HUB_NOTIFY *Notify)
{
    return Notify ? (uint32_t)Notify->Value[0] : 0U;
}

int64_t MtkHubNotifyScpTime(const MTK_HUB_NOTIFY *Notify)
{
    if (!Notify) return 0;
    return (int64_t)((uint64_t)(uint32_t)Notify->Value[1] | ((uint64_t)(uint32_t)Notify->Value[2] << 32));
}

uint64_t MtkHubNotifyCounter(const MTK_HUB_NOTIFY *Notify)
{
    if (!Notify) return 0;
    return (uint64_t)(uint32_t)Notify->Value[3] | ((uint64_t)(uint32_t)Notify->Value[4] << 32);
}

uint8_t MtkHubEnablePayload(uint8_t Payload[16], uint64_t PeriodNs, uint64_t LatencyNs)
{
    if (!Payload || !PeriodNs || PeriodNs > INT64_MAX || LatencyNs > INT64_MAX) return 0;
    Put64(Payload, PeriodNs);
    Put64(Payload + 8, LatencyNs);
    return 16U;
}

uint8_t MtkHubTimeSyncPayload(uint8_t Payload[MTK_HUB_TIME_SYNC_BYTES], const MTK_HUB_TIME_SYNC *Time)
{
    if (!Payload || !Time) return 0;
    Put64(Payload, Time->BootNs);
    Put64(Payload + 8, Time->Counter);
    Put64(Payload + 16, Time->SchedulerNs);
    Put32(Payload + 24, Time->Microsecond);
    Put32(Payload + 28, Time->Second);
    Put32(Payload + 32, Time->Minute);
    Put32(Payload + 36, Time->Hour);
    Put32(Payload + 40, Time->Day);
    Put32(Payload + 44, Time->Month);
    return MTK_HUB_TIME_SYNC_BYTES;
}

uint8_t MtkHubSharePayload(uint8_t Payload[36], const MTK_HUB_SHARE_ENTRY *Entries, unsigned Count)
{
    if (!Payload || !Entries || Count == 0 || Count > 4) return 0;
    Zero(Payload, 36);
    Payload[0] = (uint8_t)Count;
    for (unsigned Index = 0; Index < Count; ++Index) {
        if (Entries[Index].PayloadType >= MtkHubPayloadCount || Entries[Index].Base == 0U) return 0;
        Payload[1 + Index * 8] = Entries[Index].PayloadType;
        Put32(Payload + 5 + Index * 8, Entries[Index].Base);
    }
    return 36U;
}

int MtkHubConfigLayout(uint8_t Type, MTK_HUB_CONFIG_LAYOUT *Layout)
{
    MTK_HUB_CONFIG_LAYOUT Result = { 0, 0, 0 };
    if (!Layout) return 0;
    switch (Type) {
    case MtkHubAccelerometer: Result.BiasBytes = 12; Result.CaliBytes = 12; break;
    case MtkHubMagnetometer: Result.BiasBytes = 12; Result.CaliBytes = 24; break;
    case MtkHubGyroscope: Result.BiasBytes = 12; Result.CaliBytes = 12; Result.TempBytes = 24; break;
    case MtkHubProximity: Result.CaliBytes = 8; break; /* {int32 high, int32 low} */
    default: return 0;
    }
    *Layout = Result;
    return 1;
}

int MtkHubConfigUpdate(uint8_t Type, const MTK_HUB_ITEM *Item, uint8_t *Blob, size_t BlobBytes)
{
    MTK_HUB_CONFIG_LAYOUT Layout;
    uint8_t Words[24];
    size_t Offset, Bytes;
    int Changed = 0;
    if (!Item || !Blob || !MtkHubConfigLayout(Type, &Layout) ||
        BlobBytes < (size_t)Layout.BiasBytes + Layout.CaliBytes + Layout.TempBytes)
        return 0;
    switch (Item->Action) {
    case MtkHubActionBias: Offset = 0; Bytes = Layout.BiasBytes; break;
    case MtkHubActionCali: Offset = Layout.BiasBytes; Bytes = Layout.CaliBytes; break;
    case MtkHubActionTemp: Offset = (size_t)Layout.BiasBytes + Layout.CaliBytes; Bytes = Layout.TempBytes; break;
    default: return 0;
    }
    if (!Bytes || Bytes > sizeof(Words)) return 0;
    for (unsigned Index = 0; Index < 6; ++Index) Put32(Words + Index * 4, (uint32_t)Item->Value[Index]);
    for (size_t Index = 0; Index < Bytes; ++Index) {
        if (Blob[Offset + Index] != Words[Index]) Changed = 1;
        Blob[Offset + Index] = Words[Index];
    }
    return Changed;
}

int MtkHubRingInit(MTK_HUB_RING *Ring, uint32_t RegionBytes, uint32_t ItemBytes,
                   uint8_t Header[MTK_HUB_RING_HEADER])
{
    if (!Ring || !Header || !ItemBytes || ItemBytes % 4U || RegionBytes <= MTK_HUB_RING_HEADER) return 0;
    const uint32_t Buffer = ((RegionBytes - MTK_HUB_RING_HEADER) / ItemBytes) * ItemBytes;
    if (Buffer < 2U * ItemBytes) return 0;
    Ring->BufferBytes = Buffer;
    Ring->ItemBytes = ItemBytes;
    Ring->Read = 0;
    Put32(Header, 0);
    Put32(Header + 4, 0);
    Put32(Header + 8, Buffer);
    Put32(Header + 12, ItemBytes);
    return 1;
}

int MtkHubRingHeaderMatches(const MTK_HUB_RING *Ring, const uint8_t Header[MTK_HUB_RING_HEADER])
{
    return Ring && Header && Get32(Header + 8) == Ring->BufferBytes && Get32(Header + 12) == Ring->ItemBytes;
}

MTK_HUB_STATUS MtkHubRingSpan(const MTK_HUB_RING *Ring, uint32_t Write, uint32_t *Offset, uint32_t *Bytes)
{
    if (!Ring || !Offset || !Bytes || !Ring->ItemBytes || !Ring->BufferBytes) return MtkHubInvalid;
    if (Write >= Ring->BufferBytes || Write % Ring->ItemBytes || Ring->Read >= Ring->BufferBytes ||
        Ring->Read % Ring->ItemBytes)
        return MtkHubCorrupt;
    if (Write == Ring->Read) return MtkHubEmpty;
    *Offset = Ring->Read;
    *Bytes = Write > Ring->Read ? Write - Ring->Read : Ring->BufferBytes - Ring->Read;
    return MtkHubOk;
}

void MtkHubRingAdvance(MTK_HUB_RING *Ring, uint32_t Bytes)
{
    if (!Ring || !Ring->BufferBytes) return;
    Ring->Read = (uint32_t)(((uint64_t)Ring->Read + Bytes) % Ring->BufferBytes);
}

MTK_HUB_STATUS MtkHubDecodeItem(const uint8_t Bytes[MTK_HUB_ITEM_BYTES], MTK_HUB_ITEM *Item)
{
    if (!Bytes || !Item) return MtkHubInvalid;
    if (Bytes[0] == 0 || Bytes[0] >= MTK_HUB_TYPE_LIMIT || Bytes[1] >= MtkHubActionLimit) return MtkHubSkip;
    Item->Type = Bytes[0];
    Item->Action = Bytes[1];
    Item->Accuracy = Bytes[2];
    Item->Timestamp = (int64_t)Get64(Bytes + 4);
    for (unsigned Index = 0; Index < 6; ++Index) Item->Value[Index] = Signed32(Get32(Bytes + 12 + Index * 4));
    return MtkHubOk;
}

void MtkHubListReset(MTK_HUB_LIST *List)
{
    if (List) Zero(List, sizeof(*List));
}

MTK_HUB_STATUS MtkHubListParse(MTK_HUB_LIST *List, const uint8_t *Bytes, size_t ByteCount)
{
    if (!List || (!Bytes && ByteCount)) return MtkHubInvalid;
    for (size_t Offset = 0; Offset + MTK_HUB_LIST_ENTRY_BYTES <= ByteCount; Offset += MTK_HUB_LIST_ENTRY_BYTES) {
        const uint8_t *Entry = Bytes + Offset;
        const uint8_t Type = Entry[0];
        const uint32_t Gain = Get32(Entry + 4);
        if (Type && Type < MTK_HUB_TYPE_LIMIT && !Gain)
            List->ZeroGainMask[Type / 32U] |= 1U << (Type % 32U);
        if (Type == 0 || Type >= MTK_HUB_TYPE_LIMIT || Gain == 0 || List->Gain[Type]) {
            List->Skipped++;
            continue;
        }
        List->Gain[Type] = Gain;
        for (unsigned Index = 0; Index < 15; ++Index) {
            List->Name[Type][Index] = (char)Entry[8 + Index];
            List->Vendor[Type][Index] = (char)Entry[24 + Index];
        }
        List->Name[Type][15] = 0;
        List->Vendor[Type][15] = 0;
        List->Count++;
    }
    return List->Count ? MtkHubOk : MtkHubEmpty;
}

int MtkHubListHas(const MTK_HUB_LIST *List, uint8_t Type)
{
    return List && Type && Type < MTK_HUB_TYPE_LIMIT && List->Gain[Type] != 0U;
}

int MtkHubScale(const MTK_HUB_LIST *List, const MTK_HUB_ITEM *Item, float *Out, unsigned Count)
{
    if (!List || !Item || !Out || Count > 6 || !MtkHubListHas(List, Item->Type)) return 0;
    const float Gain = (float)List->Gain[Item->Type];
    for (unsigned Index = 0; Index < Count; ++Index) Out[Index] = (float)Item->Value[Index] / Gain;
    return 1;
}
