/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../FsTransport.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static MDM_FS_TRANSPORT Fs;
static uint8_t Large[7501];
static unsigned Calls, Reports, Accepted;
static bool Blocked;
static uint32_t Writes[8];

static void Dispatch(void *Context, uint32_t Op, const MDM_FS_ARG *Args,
                     uint32_t Count, MDM_FS_RESULT *Out)
{
    assert(Context == &Fs);
    ++Calls;
    assert(Op == MtkFsOpRead && Count == 2 && Args[0].Bytes == 4 && Args[1].Bytes == 4);
    assert(MdmFsGet32(Args[0].Data) == 37 && MdmFsGet32(Args[1].Data) == sizeof(Large));
    assert(MdmFsAppendWord(Out, 0) && MdmFsAppendWord(Out, sizeof(Large)));
    assert(!MdmFsReserve(Out, MTK_FS_ARGS_LIMIT - Out->Bytes));
    assert(MdmFsAppend(Out, Large, sizeof(Large)));
}

static bool Send(void *Context, uint8_t *Packet, uint32_t Bytes)
{
    assert(Context == &Fs);
    ++Reports;
    if (Blocked)
        return false;
    assert(Accepted < 8);
    assert((MdmFsGet32(Packet + 8) & 0xffff) == MTK_FS_CHANNEL_TX && MdmFsGet32(Packet + 12) == 3);
    assert(MdmFsGet32(Packet + 4) == Bytes);
    assert(MdmFsGet32(Packet + 16) == MTK_FS_REPLY_OP(MtkFsOpRead));
    if (Accepted == 0) {
        assert(MdmFsGet32(Packet + 20) == 3 && MdmFsGet32(Packet + 28) == 0);
        assert(MdmFsGet32(Packet + 36) == sizeof(Large));
        assert(MdmFsGet32(Packet + 40) == sizeof(Large));
        assert(Packet[44] == Large[0]);
    } else if (Accepted == 2) {
        unsigned Offset = (MTK_FS_PACKET_PAYLOAD * 2) - (44 - MTK_FS_HEADER_BYTES);
        assert(!memcmp(Packet + MTK_FS_HEADER_BYTES, Large + Offset, sizeof(Large) - Offset));
    }
    Writes[Accepted++] = Bytes | (MdmFsGet32(Packet) & MTK_FS_MORE);
    return true;
}

static void Packet(uint32_t Flags, uint32_t Op, const uint8_t *Payload, uint32_t Bytes)
{
    uint8_t In[96] = {0};
    MdmFsPut32(In, Flags);
    MdmFsPut32(In + 4, Bytes + MTK_FS_HEADER_BYTES);
    MdmFsPut32(In + 8, MTK_FS_CHANNEL_RX);
    MdmFsPut32(In + 12, 3);
    MdmFsPut32(In + 16, Op);
    assert(Bytes + MTK_FS_HEADER_BYTES <= sizeof(In));
    if (Bytes)
        memcpy(In + MTK_FS_HEADER_BYTES, Payload, Bytes);
    assert(MdmFsIngest(&Fs, In, Bytes + MTK_FS_HEADER_BYTES));
}

int main(void)
{
    Fs.Send = Send;
    Fs.Dispatch = Dispatch;
    Fs.Context = &Fs;
    for (unsigned I = 0; I < sizeof(Large); ++I)
        Large[I] = (uint8_t)(I * 3 + 91);
    uint8_t Request[24] = {0};
    MdmFsPut32(Request, 2);
    MdmFsPut32(Request + 4, 4);
    MdmFsPut32(Request + 8, 37);
    MdmFsPut32(Request + 12, 4);
    MdmFsPut32(Request + 16, sizeof(Large));
#define REQUEST 20U
    Packet(MTK_FS_MORE | MTK_FS_WAKEUP, MtkFsOpRead, Request, 6);
    assert(!Calls && Fs.Slots[3].RequestBytes == 6);
    MdmFsPump(&Fs);
    assert(!Reports);
    Packet(0, MtkFsOpRead, Request + 6, REQUEST - 6);
    assert(Calls == 1 && Fs.Requests == 1 && Fs.Slots[3].RequestBytes == 0);
    Blocked = true;
    MdmFsPump(&Fs);
    assert(Reports == 1 && !Accepted && Fs.Slots[3].ReplyOffset == 0);
    Packet(0, MtkFsOpRead, Request, REQUEST);
    assert(Calls == 1 && Fs.Rejected == 1 && Fs.Slots[3].ReplyOffset == 0);
    Blocked = false;
    MdmFsPump(&Fs);
    assert(Reports == 4 && Accepted == 3 && !Fs.Slots[3].ReplyBytes);
    assert(Writes[0] == (MTK_FS_MORE | (MTK_FS_HEADER_BYTES + MTK_FS_PACKET_PAYLOAD)));
    assert(Writes[1] == Writes[0] && !(Writes[2] & MTK_FS_MORE));

    /* A continuation packet's operation word is not looked at, and bytes
     * after the last argument are not an error. */
    Packet(MTK_FS_MORE, MtkFsOpRead, Request, 8);
    Packet(0, MtkFsOpWrite, Request + 8, REQUEST - 8 + 4);
    assert(Calls == 2 && Fs.Rejected == 1 && Fs.Slots[3].ReplyOp == MTK_FS_REPLY_OP(MtkFsOpRead));
    MdmFsReset(&Fs);
    MdmFsPut32(Request + 12, UINT32_MAX);
    Packet(0, MtkFsOpRead, Request, REQUEST);
    assert(Calls == 2 && Fs.Rejected == 2);
    assert(MdmFsGet32(Fs.Slots[3].Reply + 8) == (uint32_t)MtkFsErrParam);
    MdmFsReset(&Fs);
    Packet(0, MtkFsOpRead, Request, 2);
    assert(Calls == 2 && Fs.Rejected == 3);
    assert(MdmFsGet32(Fs.Slots[3].Reply + 8) == (uint32_t)MtkFsErrParam);
    MdmFsReset(&Fs);
    MdmFsPump(&Fs);
    assert(Reports == 4 && !Fs.Slots[3].ReplyBytes);
    /* Stock force-asserts the modem over a header without a slot. */
    uint8_t Bad[MTK_FS_HEADER_BYTES] = {0};
    MdmFsPut32(Bad + 12, MTK_FS_SLOTS);
    assert(!MdmFsIngest(&Fs, Bad, sizeof(Bad)) && Fs.Rejected == 4);
    puts("Modem FS: fragmented requests, queued replies, CCIF backpressure and malformed input passed");
    return 0;
}
