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

uint8_t *MdmFsReserve(const MDM_FS_RESULT *Result, uint32_t Count)
{
    const uint32_t Room = Result->Capacity - Result->Bytes;
    if (Result->Count == MTK_FS_MAX_ARGS || Count > MTK_FS_ARGS_LIMIT || ((Count + 3U) & ~3U) + 4U > Room)
        return NULL;
    return Result->Data + Result->Bytes + 4;
}

void MdmFsCommit(MDM_FS_RESULT *Result, uint32_t Count)
{
    uint8_t *Out = Result->Data + Result->Bytes;
    MdmFsPut32(Out, Count);
    for (Result->Bytes += 4U + Count; Result->Bytes & 3U; ++Result->Bytes)
        Result->Data[Result->Bytes] = 0;
    ++Result->Count;
}

bool MdmFsAppend(MDM_FS_RESULT *Result, const void *Bytes, uint32_t Count)
{
    uint8_t *Out = MdmFsReserve(Result, Count);
    if (!Out || (Count && !Bytes))
        return false;
    if (Count)
        memcpy(Out, Bytes, Count);
    MdmFsCommit(Result, Count);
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
        Args[Index] = (MDM_FS_ARG){Slot->Request + Offset, Bytes};
        const uint32_t Padded = (Bytes + 3U) & ~3U;
        Offset += Padded > Slot->RequestBytes - Offset ? Slot->RequestBytes - Offset : Padded;
    }
    return true;
}

static void Complete(MDM_FS_TRANSPORT *Fs, MDM_FS_SLOT *Slot, uint32_t Flags, bool Valid)
{
    MDM_FS_ARG Args[MTK_FS_MAX_ARGS];
    uint32_t Count = 0;
    MDM_FS_RESULT Result = {Slot->Reply, 4, MTK_FS_ARGS_LIMIT, 0};
    if (Valid && DecodeArgs(Slot, Args, &Count)) {
        ++Fs->Requests;
        Fs->Dispatch(Fs->Context, Slot->RequestOp, Args, Count, &Result);
    } else {
        ++Fs->Rejected;
        (void)MdmFsAppendWord(&Result, (uint32_t)MtkFsErrParam);
    }
    MdmFsPut32(Slot->Reply, Result.Count);
    Slot->ReplyFlags = Flags & ~(MTK_FS_MORE | MTK_FS_WAKEUP);
    Slot->ReplyOffset = 0;
    Slot->ReplyBytes = Result.Bytes;
    Slot->ReplyOp = MTK_FS_REPLY_OP(Slot->RequestOp);
    Slot->RequestOp = Slot->RequestBytes = 0;
}

bool MdmFsIngest(MDM_FS_TRANSPORT *Fs, const uint8_t *Packet, uint32_t Bytes)
{
    if (Bytes < MTK_FS_HEADER_BYTES || Bytes > sizeof(Fs->Packet) ||
        MdmFsGet32(Packet + 12) >= MTK_FS_SLOTS) {
        ++Fs->Rejected;
        return false;
    }
    MDM_FS_SLOT *Slot = &Fs->Slots[MdmFsGet32(Packet + 12)];
    if (Slot->ReplyBytes) {
        ++Fs->Rejected;
        return true;
    }
    const uint32_t Flags = MdmFsGet32(Packet), Payload = Bytes - MTK_FS_HEADER_BYTES;
    /* Continuation packets repeat the operation; stock drops it. */
    if (!Slot->RequestBytes)
        Slot->RequestOp = MdmFsGet32(Packet + 16);
    if (Payload > MTK_FS_ARGS_LIMIT - Slot->RequestBytes) {
        Complete(Fs, Slot, Flags, false);
        return true;
    }
    memcpy(Slot->Request + Slot->RequestBytes, Packet + MTK_FS_HEADER_BYTES, Payload);
    Slot->RequestBytes += Payload;
    if (!(Flags & MTK_FS_MORE))
        Complete(Fs, Slot, Flags, true);
    return true;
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
