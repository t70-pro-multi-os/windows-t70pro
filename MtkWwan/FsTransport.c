/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "FsTransport.h"
#include <string.h>

uint32_t MdmFsGet32(const uint8_t *B)
{
    return (uint32_t)B[0] | (uint32_t)B[1] << 8 | (uint32_t)B[2] << 16 | (uint32_t)B[3] << 24;
}

void MdmFsPut32(uint8_t *B, uint32_t Value)
{
    B[0] = (uint8_t)Value;
    B[1] = (uint8_t)(Value >> 8);
    B[2] = (uint8_t)(Value >> 16);
    B[3] = (uint8_t)(Value >> 24);
}

bool MdmFsAppend(MDM_FS_RESULT *Result, const void *Bytes, uint32_t Count)
{
    if (Result->Count == MTK_FS_MAX_ARGS || Count > Result->Capacity - Result->Bytes ||
        Count > MTK_FS_ARGS_LIMIT)
        return false;
    const uint32_t Padded = (Count + 3U) & ~3U;
    if (Padded + 4U > Result->Capacity - Result->Bytes || (Count && !Bytes))
        return false;
    uint8_t *Out = Result->Data + Result->Bytes;
    MdmFsPut32(Out, Count);
    if (Count)
        memcpy(Out + 4, Bytes, Count);
    if (Padded != Count)
        memset(Out + 4 + Count, 0, Padded - Count);
    Result->Bytes += 4U + Padded;
    ++Result->Count;
    return true;
}

bool MdmFsAppendWord(MDM_FS_RESULT *Result, uint32_t Value)
{
    uint8_t Bytes[4];
    MdmFsPut32(Bytes, Value);
    return MdmFsAppend(Result, Bytes, sizeof(Bytes));
}

static bool DecodeArgs(const MDM_FS_SLOT *Slot, MDM_FS_ARG Args[], uint32_t *Count)
{
    if (Slot->RequestBytes < 4)
        return false;
    *Count = MdmFsGet32(Slot->Request);
    if (*Count > MTK_FS_MAX_ARGS)
        return false;
    uint32_t Offset = 4;
    for (uint32_t Index = 0; Index < *Count; ++Index) {
        if (Slot->RequestBytes - Offset < 4)
            return false;
        const uint32_t Bytes = MdmFsGet32(Slot->Request + Offset);
        Offset += 4;
        if (!Bytes || Bytes > Slot->RequestBytes - Offset)
            return false;
        const uint32_t Padded = (Bytes + 3U) & ~3U;
        if (Padded > Slot->RequestBytes - Offset)
            return false;
        Args[Index] = (MDM_FS_ARG){Slot->Request + Offset, Bytes};
        Offset += Padded;
    }
    return Offset == Slot->RequestBytes;
}

static void Complete(MDM_FS_TRANSPORT *Fs, MDM_FS_SLOT *Slot, uint32_t Flags, bool Valid)
{
    MDM_FS_ARG Args[MTK_FS_MAX_ARGS];
    uint32_t Count = 0;
    MDM_FS_RESULT Result = {Slot->Reply, 4, MTK_FS_ARGS_LIMIT, 0};
    int32_t Code = MtkFsErrParam;
    if (Valid && DecodeArgs(Slot, Args, &Count)) {
        ++Fs->Requests;
        if (Slot->RequestOp != MtkFsOpShutdown)
            (void)MdmFsAppendWord(&Result, 0);
        Code = Fs->Dispatch(Fs->Context, Slot->RequestOp, Args, Count, &Result);
    } else {
        ++Fs->Rejected;
    }
    if (Code < 0 || (Slot->RequestOp != MtkFsOpShutdown && !Result.Count)) {
        Result.Count = 0;
        Result.Bytes = 4;
        (void)MdmFsAppendWord(&Result, (uint32_t)Code);
    } else if (Result.Count) {
        MdmFsPut32(Slot->Reply + 8, (uint32_t)Code);
    }
    MdmFsPut32(Slot->Reply, Result.Count);
    Slot->ReplyFlags = Flags & ~(MTK_FS_MORE | MTK_FS_WAKEUP);
    Slot->ReplyOffset = 0;
    Slot->ReplyBytes = Result.Bytes;
    Slot->ReplyOp = MTK_FS_REPLY_OP(Slot->RequestOp);
    Slot->RequestOp = Slot->RequestBytes = 0;
}

void MdmFsIngest(MDM_FS_TRANSPORT *Fs, const uint8_t *Packet, uint32_t Bytes)
{
    if (Bytes < MTK_FS_HEADER_BYTES || Bytes > sizeof(Fs->Packet) || MdmFsGet32(Packet + 4) != Bytes ||
        (MdmFsGet32(Packet + 8) & 0xffffU) != MTK_FS_CHANNEL_RX ||
        MdmFsGet32(Packet + 12) >= MTK_FS_SLOTS) {
        ++Fs->Rejected;
        return;
    }
    MDM_FS_SLOT *Slot = &Fs->Slots[MdmFsGet32(Packet + 12)];
    if (Slot->ReplyBytes) {
        ++Fs->Rejected;
        return;
    }
    const uint32_t Flags = MdmFsGet32(Packet), Op = MdmFsGet32(Packet + 16);
    const uint32_t Payload = Bytes - MTK_FS_HEADER_BYTES;
    if (!Slot->RequestOp)
        Slot->RequestOp = Op;
    if (!Slot->RequestOp || Slot->RequestOp != Op || Payload > MTK_FS_ARGS_LIMIT - Slot->RequestBytes ||
        ((Flags & MTK_FS_MORE) && !Payload)) {
        Complete(Fs, Slot, Flags, false);
        return;
    }
    memcpy(Slot->Request + Slot->RequestBytes, Packet + MTK_FS_HEADER_BYTES, Payload);
    Slot->RequestBytes += Payload;
    if (!(Flags & MTK_FS_MORE))
        Complete(Fs, Slot, Flags, true);
}

void MdmFsPump(MDM_FS_TRANSPORT *Fs)
{
    for (uint32_t SlotNo = 0; SlotNo < MTK_FS_SLOTS; ++SlotNo) {
        MDM_FS_SLOT *Slot = &Fs->Slots[SlotNo];
        while (Slot->ReplyOffset < Slot->ReplyBytes) {
            uint32_t Remaining = Slot->ReplyBytes - Slot->ReplyOffset;
            uint32_t Part = Remaining > MTK_FS_PACKET_PAYLOAD ? MTK_FS_PACKET_PAYLOAD : Remaining;
            uint32_t Bytes = Part + MTK_FS_HEADER_BYTES;
            MdmFsPut32(Fs->Packet, Slot->ReplyFlags | (Part < Remaining ? MTK_FS_MORE : 0));
            MdmFsPut32(Fs->Packet + 4, Bytes);
            MdmFsPut32(Fs->Packet + 8, MTK_FS_CHANNEL_TX);
            MdmFsPut32(Fs->Packet + 12, SlotNo);
            MdmFsPut32(Fs->Packet + 16, Slot->ReplyOp);
            memcpy(Fs->Packet + MTK_FS_HEADER_BYTES, Slot->Reply + Slot->ReplyOffset, Part);
            if (!Fs->Send(Fs->Context, Fs->Packet, Bytes))
                break;
            Slot->ReplyOffset += Part;
        }
        if (Slot->ReplyOffset == Slot->ReplyBytes)
            Slot->ReplyBytes = Slot->ReplyOffset = 0;
    }
}

void MdmFsReset(MDM_FS_TRANSPORT *Fs)
{
    memset(Fs->Slots, 0, sizeof(Fs->Slots));
    memset(Fs->Packet, 0, sizeof(Fs->Packet));
}
