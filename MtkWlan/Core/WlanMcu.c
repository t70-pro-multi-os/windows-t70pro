/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MCU command framing, the pending-command table and event dispatch.
 *
 * Commands (asicFillCmdTxdInfo, wlanSendSetQueryCmd): 64-byte WIFI_CMD
 * header then the payload, on the command ring (HW TX ring 15).
 * Events (nicRxProcessEventPacket): [RXD 20][WIFI_EVENT 12][payload] on
 * either RX ring. Events in the stock static table are dispatched by EID;
 * every other event completes the pending command with the same sequence
 * number. 0xfd (EVENT_ID_INIT_EVENT_CMD_RESULT) and 0xfe on that path mean
 * that the firmware does not know the command.
 */
#include "WlanInternal.h"

#define CMD_HEADER_BYTES        64U
_Static_assert(CMD_HEADER_BYTES + MTK_WLAN_NVRAM_BYTES == WLAN_CMD_RING_BYTES, "NVRAM command ring size");
_Static_assert((WLAN_CMD_RING_BYTES & 63U) == 0, "NVRAM command DMA alignment");
_Static_assert(WLAN_CMD_RING_BYTES <= WLAN_STAGE_BYTES, "NVRAM command staging capacity");
#define CMD_PQ_ID               0x8000U
#define CMD_PACKET_TYPE         0xa0U
#define CMD_PKT_FT              0x2U
#define CMD_S2D_H2N_H2C         0x3U
#define EVENT_OFFSET            WLAN_RXD_BYTES
#define EVENT_HEADER_BYTES      12U
#define CMD_POST_WAIT_US        1000000U
#define POLL_US                 1000U

uint8_t *WlanCommandPayload(MTK_WLAN_CORE *Core, uint32_t Bytes)
{
    uint8_t *Payload = Core->TxStage + CMD_HEADER_BYTES;
    if (CMD_HEADER_BYTES + Bytes <= WLAN_STAGE_BYTES)
        memset(Payload, 0, Bytes);
    return Payload;
}

static WLAN_PENDING_CMD *FindPending(MTK_WLAN_CORE *Core, uint8_t Seq)
{
    for (unsigned Index = 0; Index < WLAN_PENDING; ++Index)
        if (Core->Pending[Index].Busy && Core->Pending[Index].Seq == Seq)
            return &Core->Pending[Index];
    return NULL;
}

/* Sends the payload already placed with WlanCommandPayload. Wait selects
 * the completion the response event feeds (WlanWaitNone: no response is
 * expected, stock fgNeedResp FALSE). */
MTK_WLAN_STATUS WlanCommandSend(MTK_WLAN_CORE *Core, uint8_t Cid, bool Set, uint32_t Bytes,
                                WLAN_WAIT Wait, uint8_t *SeqOut)
{
    uint8_t *Frame = Core->TxStage;
    const uint32_t Total = CMD_HEADER_BYTES + Bytes;
    WLAN_PENDING_CMD *Slot = NULL;
    if (Total > WLAN_CMD_RING_BYTES)
        return MtkWlanInvalid;
    if (!Core->DmaRunning || !Core->FirmwareRunning)
        return MtkWlanNotReady;
    if (Wait != WlanWaitNone) {
        for (unsigned Index = 0; Index < WLAN_PENDING && !Slot; ++Index)
            if (!Core->Pending[Index].Busy)
                Slot = &Core->Pending[Index];
        if (!Slot)
            return MtkWlanBusy;
    }
    const uint8_t Seq = WlanNextSeq(Core);
    memset(Frame, 0, CMD_HEADER_BYTES);
    WlanPut16(Frame, (uint16_t)Total);
    WlanPut16(Frame + 2, CMD_PQ_ID);
    Frame[5] = CMD_PACKET_TYPE;
    Frame[7] = CMD_PKT_FT;
    WlanPut16(Frame + 32, (uint16_t)(Total - 32));
    Frame[36] = Cid;
    Frame[37] = CMD_PACKET_TYPE;
    Frame[38] = Set ? 1 : 0;
    Frame[39] = Seq;
    Frame[42] = CMD_S2D_H2N_H2C;
    MTK_WLAN_STATUS Status;
    const uint64_t Deadline = WlanNow(Core) + CMD_POST_WAIT_US;
    for (;;) {
        Status = WlanTxPostCopy(Core, &Core->Rings[WlanRingTxCmd], Frame, Total);
        /* Start and Stop may wait for ring space; nobody else may. */
        if (Status != MtkWlanBusy || !Core->InStart || WlanNow(Core) >= Deadline)
            break;
        WlanStall(Core, POLL_US);
    }
    if (Status != MtkWlanOk) {
        if (Status == MtkWlanDeviceError)
            WlanFault(Core, Status, Core->Started ? MtkWlanStageRunning : MtkWlanStageConfiguration,
                      Cid);
        return Status;
    }
    if (Slot) {
        Slot->Busy = true;
        Slot->Seq = Seq;
        Slot->Cid = Cid;
        Slot->Wait = (uint8_t)Wait;
        Slot->DeadlineUs = WlanNow(Core) + WLAN_OID_TIMEOUT_US;
    }
    if (SeqOut)
        *SeqOut = Seq;
    return MtkWlanOk;
}

static void Complete(MTK_WLAN_CORE *Core, WLAN_PENDING_CMD *Slot, MTK_WLAN_STATUS Status,
                     uint8_t Eid, const uint8_t *Body, uint32_t Bytes)
{
    const WLAN_PENDING_CMD Done = *Slot;
    Slot->Busy = false;
    switch ((WLAN_WAIT)Done.Wait) {
    case WlanWaitConfig:
        if (Status == MtkWlanOk)
            Status = WlanConfigResponse(Core, Done.Cid, Eid, Body, Bytes);
        Core->PollDone = true;
        Core->PollSeq = Done.Seq;
        Core->PollStatus = Status;
        break;
    default:
        WlanMlmeCommandDone(Core, &Done, Status, Eid, Body, Bytes);
        break;
    }
}

void WlanEventPacket(MTK_WLAN_CORE *Core, const uint8_t *Packet, uint32_t Bytes)
{
    if (Bytes < EVENT_OFFSET + EVENT_HEADER_BYTES || Bytes > WLAN_RX_BYTES) {
        ++Core->Stats.RxDropped;
        return;
    }
    const uint8_t Eid = Packet[EVENT_OFFSET + 4];
    const uint8_t Seq = Packet[EVENT_OFFSET + 5];
    const uint8_t *Body = Packet + EVENT_OFFSET + EVENT_HEADER_BYTES;
    const uint32_t BodyBytes = Bytes - EVENT_OFFSET - EVENT_HEADER_BYTES;
    ++Core->Stats.RxEvents;
    Core->Unanswered = 0;
    if (WlanMlmeEvent(Core, Eid, Body, BodyBytes))
        return;
    WLAN_PENDING_CMD *Slot = FindPending(Core, Seq);
    if (!Slot) {
        ++Core->Stats.RxUnknownSeq;
        return;
    }
    const bool Unknown = Eid == WLAN_EVENT_INIT_CMD_RESULT || Eid == WLAN_EVENT_UNKNOWN_CMD;
    Complete(Core, Slot, Unknown ? MtkWlanUnsupported : MtkWlanOk, Eid, Body, BodyBytes);
}

/* Drops every pending command without completing it (Stop). */
void WlanCommandFlush(MTK_WLAN_CORE *Core)
{
    for (unsigned Index = 0; Index < WLAN_PENDING; ++Index)
        Core->Pending[Index].Busy = false;
    Core->PollDone = false;
    Core->Unanswered = 0;
}

/* wlanReleasePendingOid: only the late command fails. The chip is dead when
 * WLAN_OID_NO_ACK_THRESHOLD of them pass without any event in between. */
void WlanCommandTick(MTK_WLAN_CORE *Core, uint64_t Now)
{
    for (unsigned Index = 0; Index < WLAN_PENDING && !Core->Faulted; ++Index) {
        WLAN_PENDING_CMD *Slot = &Core->Pending[Index];
        if (!Slot->Busy || Now < Slot->DeadlineUs)
            continue;
        const uint8_t Cid = Slot->Cid;
        ++Core->Stats.CmdTimeouts;
        ++Core->Unanswered;
        Complete(Core, Slot, MtkWlanTimeout, 0, NULL, 0);
        if (Core->Unanswered >= WLAN_NO_ACK_LIMIT)
            WlanFault(Core, MtkWlanTimeout, MtkWlanStageRunning, Cid);
    }
}

/* Start-time request/response: sends, then polls both RX rings until the
 * response with this sequence number arrived or the stock 3 s response
 * timeout elapsed. */
MTK_WLAN_STATUS WlanCommandWait(MTK_WLAN_CORE *Core, uint8_t Cid, bool Set, uint32_t Bytes,
                                uint32_t *Detail)
{
    uint8_t Seq = 0;
    Core->PollDone = false;
    MTK_WLAN_STATUS Status = WlanCommandSend(Core, Cid, Set, Bytes, WlanWaitConfig, &Seq);
    if (Status != MtkWlanOk) {
        *Detail = Cid;
        return Status;
    }
    const uint64_t Deadline = WlanNow(Core) + WLAN_CMD_TIMEOUT_US;
    for (;;) {
        Status = WlanServiceRings(Core);
        if (Status != MtkWlanOk) {
            *Detail = Cid;
            return Status;
        }
        if (Core->PollDone && Core->PollSeq == Seq) {
            Core->PollDone = false;
            *Detail = Cid;
            return (MTK_WLAN_STATUS)Core->PollStatus;
        }
        if (WlanNow(Core) >= Deadline) {
            WLAN_PENDING_CMD *Slot = FindPending(Core, Seq);
            if (Slot)
                Slot->Busy = false;
            *Detail = Cid;
            return MtkWlanTimeout;
        }
        WlanStall(Core, POLL_US);
    }
}

/* Start-time fire-and-forget command: waits only for the DMA engine to
 * take it, so a later command cannot overtake a lost one. */
MTK_WLAN_STATUS WlanCommandPost(MTK_WLAN_CORE *Core, uint8_t Cid, bool Set, uint32_t Bytes,
                                uint32_t *Detail)
{
    *Detail = Cid;
    MTK_WLAN_STATUS Status = WlanCommandSend(Core, Cid, Set, Bytes, WlanWaitNone, NULL);
    WLAN_RING *Ring = &Core->Rings[WlanRingTxCmd];
    const uint64_t Deadline = WlanNow(Core) + CMD_POST_WAIT_US;
    while (Status == MtkWlanOk) {
        Status = WlanTxReclaim(Core, Ring);
        if (Status != MtkWlanOk || Ring->Retire == Ring->Cpu)
            break;
        if (WlanNow(Core) >= Deadline)
            return MtkWlanTimeout;
        WlanStall(Core, POLL_US);
    }
    return Status;
}

/* Stock halHifPowerOffWifi: CMD_ID_NIC_POWER_CTRL (power off, no
 * response), interrupts masked, wait for the ready bits to clear. */
MTK_WLAN_STATUS WlanPowerOffFirmware(MTK_WLAN_CORE *Core, uint32_t *Detail)
{
    const bool InStart = Core->InStart;
    Core->InStart = true;   /* allow waiting for ring space */
    uint8_t *Payload = WlanCommandPayload(Core, 4);
    Payload[0] = 1;         /* ucPowerMode: off */
    MTK_WLAN_STATUS Status = WlanCommandPost(Core, WLAN_CMD_NIC_POWER_CTRL, true, 4, Detail);
    Core->InStart = InStart;
    /* Drain what the firmware still reports, then mask. */
    if (Status == MtkWlanOk)
        (void)WlanServiceRings(Core);
    WlanWrite(Core, WLAN_REG_INT_MSK, 0);
    if (Status == MtkWlanOk)
        Status = WlanWaitReady(Core, false, Detail);
    Core->FirmwareRunning = Status != MtkWlanOk && WlanFirmwareReady(Core);
    return Status;
}
