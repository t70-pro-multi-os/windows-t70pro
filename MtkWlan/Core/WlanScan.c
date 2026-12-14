/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WlanInternal.h"

#define SCAN_REQ_V2 0x03U
#define SCAN_CANCEL 0x1bU
#define SCAN_DONE 0x0dU
#define SCAN_BYTES 1240U
#define SCAN_BASE_CHANNELS 32U
#define SCAN_SPECIFIED 4U
#define SCAN_WILDCARD 1U
#define SCAN_SPECIFIED_ONLY 8U
#define SCAN_DBDC_DISABLED 2U
#define SCAN_TIMEOUT_MS 6000U
#define SCAN_CANCEL_TIMEOUT_US 500000U

static bool ScanFrameIesValid(const uint8_t *Bytes, uint32_t Length)
{
    while (Length) {
        if (Length < 2 || Bytes[1] > Length - 2)
            return false;
        unsigned Size = 2U + Bytes[1];
        Bytes += Size;
        Length -= Size;
    }
    return true;
}

bool WlanChannelSupported(const MTK_WLAN_CORE *Core, MTK_WLAN_CHANNEL Channel)
{
    for (uint16_t Index = 0; Index < Core->Caps.ChannelCount; ++Index) {
        const MTK_WLAN_CHANNEL Allowed = Core->Caps.Channels[Index];
        if (Allowed.Band == Channel.Band && Allowed.Number == Channel.Number)
            return true;
    }
    return false;
}

static bool ScanNeedsPassive(MTK_WLAN_CHANNEL Channel)
{
    // Leave active probing to the firmware on channels where it permits IR.
    return (Channel.Band == MtkWlanBand5G && Channel.Number >= 52 && Channel.Number <= 144) ||
           (Channel.Band == MtkWlanBand2G && Channel.Number >= 12);
}

static void ScanComplete(MTK_WLAN_CORE *Core, MTK_WLAN_STATUS Status)
{
    if (!Core->Scanning)
        return;
    Core->Scanning = false;
    Core->ScanAborting = false;
    Core->ScanTimedOut = false;
    Core->ScanDonePending = false;
    Core->ScanDeadlineUs = 0;
    Core->Events.ScanComplete(Core->Events.Context, Status);
}

MTK_WLAN_STATUS MtkWlanScan(MTK_WLAN_CORE *Core, const MTK_WLAN_SCAN_REQUEST *Request)
{
    if (!Core || !Request || Request->SsidCount > MTK_WLAN_MAX_SCAN_SSIDS ||
        Request->ChannelCount > MTK_WLAN_MAX_CHANNELS || Request->ExtraIeBytes > WLAN_SCAN_IE_BYTES ||
        (Request->ExtraIeBytes && (!Request->ExtraIes ||
         !ScanFrameIesValid(Request->ExtraIes, Request->ExtraIeBytes))))
        return MtkWlanInvalid;
    if (!Core->Started || !Core->RadioOn)
        return MtkWlanNotReady;
    if (Core->Faulted)
        return MtkWlanDeviceError;
    if (Core->Scanning || (Core->Link != WlanLinkIdle && Core->Link != WlanLinkConnected))
        return MtkWlanBusy;
    for (uint8_t Index = 0; Index < Request->SsidCount; ++Index)
        if (Request->Ssids[Index].Length > MTK_WLAN_MAX_SSID)
            return MtkWlanInvalid;

    const uint16_t Count = Request->ChannelCount ? Request->ChannelCount : Core->Caps.ChannelCount;
    const MTK_WLAN_CHANNEL *Channels = Request->ChannelCount ? Request->Channels : Core->Caps.Channels;
    bool Passive = Request->Passive;
    for (uint16_t Index = 0; Index < Count; ++Index) {
        if (!WlanChannelSupported(Core, Channels[Index]))
            return MtkWlanInvalid;
        Passive |= ScanNeedsPassive(Channels[Index]);
    }
    if (!Count)
        return MtkWlanNotReady;
    MTK_WLAN_STATUS Status = WlanActivateBss(Core, true);
    if (Status != MtkWlanOk)
        return Status;

    /* scnSendScanReqV2 on the tablet sends a 1240-byte structure. The
     * common channel and IE offsets match CMD_SCAN_REQ_V2; the late
     * fields have the extra stock 6 GHz slots. */
    uint8_t *Payload = WlanCommandPayload(Core, SCAN_BYTES);
    const uint8_t Sequence = (uint8_t)(Core->ScanSeq + 1);
    Payload[0] = Sequence;
    Payload[1] = WLAN_BSS_INDEX;
    Payload[2] = Passive ? 0 : 1;
    Payload[3] = Request->SsidCount ? SCAN_SPECIFIED_ONLY : SCAN_WILDCARD;
    Payload[4] = Request->SsidCount;
    Payload[5] = Passive ? 0 : 2;
    Payload[6] = SCAN_DBDC_DISABLED;
    Payload[7] = 1;
    for (uint8_t Index = 0; Index < Request->SsidCount; ++Index) {
        uint8_t *Ssid = Payload + 8 + 36U * Index;
        WlanPut32(Ssid, Request->Ssids[Index].Length);
        memcpy(Ssid + 4, Request->Ssids[Index].Bytes, Request->Ssids[Index].Length);
        if (!Request->Ssids[Index].Length)
            Payload[3] = SCAN_WILDCARD | SCAN_SPECIFIED_ONLY;
    }
    const uint16_t Dwell = Request->DwellMs && Request->DwellMs <= 100 ?
                           Request->DwellMs : (Passive ? 60U : 35U);
    WlanPut16(Payload + 0x9a, Dwell);
    WlanPut16(Payload + 0x9c, SCAN_TIMEOUT_MS);
    WlanPut16(Payload + 0x33c, Dwell);
    Payload[0x9e] = SCAN_SPECIFIED;
    Payload[0x9f] = (uint8_t)(Count > SCAN_BASE_CHANNELS ? SCAN_BASE_CHANNELS : Count);
    Payload[0x33a] = (uint8_t)(Count - Payload[0x9f]);
    for (uint16_t Index = 0; Index < Count; ++Index) {
        uint8_t *Channel = Index < SCAN_BASE_CHANNELS ? Payload + 0xa0 + Index * 2U :
                           Payload + 0x340 + (Index - SCAN_BASE_CHANNELS) * 2U;
        Channel[0] = (uint8_t)(1U + Channels[Index].Band);
        Channel[1] = Channels[Index].Number;
    }
    if (Request->ExtraIeBytes) {
        WlanPut16(Payload + 0xe0, Request->ExtraIeBytes);
        memcpy(Payload + 0xe2, Request->ExtraIes, Request->ExtraIeBytes);
    }
    memcpy(Payload + 0x458, Request->Bssid, MTK_WLAN_ETH_ALEN);
    Status = WlanCommandSend(Core, SCAN_REQ_V2, true, SCAN_BYTES, WlanWaitNone, 0, NULL);
    if (Status == MtkWlanOk) {
        Core->ScanSeq = Sequence;
        Core->Scanning = true;
        Core->ScanAborting = false;
        Core->ScanTimedOut = false;
        Core->ScanDeadlineUs = WlanNow(Core) + SCAN_TIMEOUT_MS * UINT64_C(1000);
        return MtkWlanPending;
    }
    return Status;
}

MTK_WLAN_STATUS MtkWlanScanAbort(MTK_WLAN_CORE *Core)
{
    if (!Core)
        return MtkWlanInvalid;
    if (!Core->Scanning)
        return MtkWlanOk;
    if (Core->ScanAborting)
        return MtkWlanPending;
    uint8_t *Payload = WlanCommandPayload(Core, 4);
    Payload[0] = Core->ScanSeq;
    MTK_WLAN_STATUS Status = WlanCommandSend(Core, SCAN_CANCEL, true, 4, WlanWaitNone, 0, NULL);
    if (Status == MtkWlanOk) {
        Core->ScanAborting = true;
        Core->ScanDeadlineUs = WlanNow(Core) + SCAN_CANCEL_TIMEOUT_US;
        return MtkWlanPending;
    }
    return Status;
}

bool WlanScanEvent(MTK_WLAN_CORE *Core, uint8_t Eid, const uint8_t *Body, uint32_t Bytes)
{
    if (Eid != SCAN_DONE)
        return false;
    if (Core->Scanning && Bytes && Body[0] == Core->ScanSeq)
        Core->ScanDonePending = true;
    return true;
}

void WlanScanDrain(MTK_WLAN_CORE *Core)
{
    // Beacons on the data ring can precede the completion on the event ring.
    if (Core->ScanDonePending)
        ScanComplete(Core, Core->ScanTimedOut ? MtkWlanTimeout :
                            Core->ScanAborting ? MtkWlanRemoved : MtkWlanOk);
}

void WlanScanTick(MTK_WLAN_CORE *Core, uint64_t Now)
{
    if (Core->Scanning && Now >= Core->ScanDeadlineUs) {
        if (!Core->ScanAborting && MtkWlanScanAbort(Core) == MtkWlanPending) {
            Core->ScanTimedOut = true;
            return;
        }
        ScanComplete(Core, Core->ScanAborting && !Core->ScanTimedOut ? MtkWlanRemoved : MtkWlanTimeout);
    }
}

void WlanScanStop(MTK_WLAN_CORE *Core)
{
    ScanComplete(Core, MtkWlanRemoved);
}

void WlanScanReport(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                    const MTK_WLAN_CHANNEL *Channel, int8_t Rssi)
{
    const uint32_t FixedBytes = 36U;
    if (!Core->Scanning || Core->ScanAborting || Bytes < FixedBytes || Bytes > UINT16_MAX ||
        !WlanChannelSupported(Core, *Channel) || !ScanFrameIesValid(Frame + FixedBytes, Bytes - FixedBytes) ||
        (Frame[16] & 1))
        return;
    MTK_WLAN_BSS_REPORT Report = {
        .Channel = *Channel, .RssiDbm = Rssi, .ProbeResponse = (Frame[0] & 0xf0U) == 0x50U,
        .Timestamp = WlanGet32(Frame + 24) | (uint64_t)WlanGet32(Frame + 28) << 32,
        .BeaconInterval = WlanGet16(Frame + 32), .Capability = WlanGet16(Frame + 34),
        .Ies = Frame + FixedBytes, .IeBytes = (uint16_t)(Bytes - FixedBytes),
        .Frame = Frame, .FrameBytes = (uint16_t)Bytes,
    };
    memcpy(Report.Bssid, Frame + 16, MTK_WLAN_ETH_ALEN);
    Core->Events.BssReport(Core->Events.Context, &Report);
}
