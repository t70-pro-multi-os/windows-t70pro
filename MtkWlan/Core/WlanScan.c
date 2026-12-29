/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host scans: struct CMD_SCAN_REQ_V2 (include/wsys_cmd_handler_fw.h) filled
 * like scnSendScanReqV2 (mgmt/scan_fsm.c) from an aisSendScanReq request
 * (mgmt/ais_fsm.c). Dwell times, probe count and timeout stay 0: the
 * firmware's defaults, as in stock. It also keeps to the domain tables and
 * does not probe on the channels of the passive one.
 */
#include "WlanInternal.h"

#define SCAN_REQ_V2 0x03U
#define SCAN_CANCEL 0x1bU
#define SCAN_DONE 0x0dU
#define SCAN_BYTES 1240U
#define SCAN_BASE_CHANNELS 32U
#define SCAN_CHANNEL_SPECIFIED 4U
#define SCAN_REQ_SSID_WILDCARD 1U
#define SCAN_REQ_SSID_SPECIFIED 4U          /* probes for the wildcard, too */
#define SCAN_DBDC_DISABLED 2U
#define SCAN_NORMAL 1U
#define SCAN_DONE_TIMEOUT_US UINT64_C(15000000) /* AIS_SCN_DONE_TIMEOUT_SEC */
/* Offsets in the command. */
#define SCAN_SSIDS 8U
#define SCAN_CHANNEL_TYPE 158U
#define SCAN_CHANNEL_COUNT 159U
#define SCAN_CHANNELS 160U
#define SCAN_IE_BYTES 224U
#define SCAN_IES 226U
#define SCAN_EXT_CHANNEL_COUNT 826U
#define SCAN_EXT_CHANNELS 830U
#define SCAN_BSSID 1112U
#define SCAN_SOURCE_MASK 1212U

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

static void ScanComplete(MTK_WLAN_CORE *Core, MTK_WLAN_STATUS Status)
{
    if (!Core->Scanning)
        return;
    Core->Scanning = false;
    Core->ScanDonePending = false;
    Core->ScanDeadlineUs = 0;
    /* Stop may run without firmware ownership after a failed LPCTL acquire. */
    if (Core->DriverOwn)
        (void)WlanIdle(Core);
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
    /* aisFsmRunEventScanRequest: not while a join holds the channel. */
    if (Core->Scanning || Core->ChannelRequested ||
        (Core->Link != WlanLinkIdle && Core->Link != WlanLinkConnected))
        return MtkWlanBusy;
    for (uint8_t Index = 0; Index < Request->SsidCount; ++Index)
        if (Request->Ssids[Index].Length > MTK_WLAN_MAX_SSID)
            return MtkWlanInvalid;

    /* The firmware refuses to activate an active BSS. */
    MTK_WLAN_STATUS Status = Core->BssActive ? MtkWlanOk : WlanActivateBss(Core, true);
    if (Status != MtkWlanOk)
        return Status;

    const uint16_t Count = Request->ChannelCount ? Request->ChannelCount : Core->Caps.ChannelCount;
    const MTK_WLAN_CHANNEL *Channels = Request->ChannelCount ? Request->Channels : Core->Caps.Channels;
    uint8_t *Payload = WlanCommandPayload(Core, SCAN_BYTES);
    uint8_t Listed = 0, Named = 0;
    for (uint16_t Index = 0; Index < Count; ++Index) {
        /* The host's list is a recommendation. */
        if (!WlanChannelSupported(Core, Channels[Index]))
            continue;
        uint8_t *Channel = Payload + (Listed < SCAN_BASE_CHANNELS ? SCAN_CHANNELS + Listed * 2U :
                                      SCAN_EXT_CHANNELS + (Listed - SCAN_BASE_CHANNELS) * 2U);
        Channel[0] = (uint8_t)(1U + Channels[Index].Band);
        Channel[1] = Channels[Index].Number;
        ++Listed;
    }
    if (!Listed) {
        (void)WlanIdle(Core);
        return MtkWlanInvalid;
    }
    for (uint8_t Index = 0; Index < Request->SsidCount; ++Index) {
        if (!Request->Ssids[Index].Length)
            continue;
        uint8_t *Ssid = Payload + SCAN_SSIDS + 36U * Named++;
        WlanPut32(Ssid, Request->Ssids[Index].Length);
        memcpy(Ssid + 4, Request->Ssids[Index].Bytes, Request->Ssids[Index].Length);
    }
    const bool Passive = Request->Passive && !Named;
    const uint8_t Sequence = (uint8_t)(Core->ScanSeq + 1);
    Payload[0] = Sequence;
    Payload[1] = WLAN_BSS_INDEX;
    Payload[2] = Passive ? 0 : 1;
    Payload[3] = Named ? SCAN_REQ_SSID_SPECIFIED : Passive ? 0 : SCAN_REQ_SSID_WILDCARD;
    Payload[4] = Named;
    Payload[6] = SCAN_DBDC_DISABLED;
    Payload[7] = 1;                         /* command version */
    Payload[SCAN_CHANNEL_TYPE] = SCAN_CHANNEL_SPECIFIED;
    Payload[SCAN_CHANNEL_COUNT] = Listed > SCAN_BASE_CHANNELS ? SCAN_BASE_CHANNELS : Listed;
    Payload[SCAN_EXT_CHANNEL_COUNT] = (uint8_t)(Listed - Payload[SCAN_CHANNEL_COUNT]);
    if (Request->ExtraIeBytes) {
        WlanPut16(Payload + SCAN_IE_BYTES, Request->ExtraIeBytes);
        memcpy(Payload + SCAN_IES, Request->ExtraIes, Request->ExtraIeBytes);
    }
    if (!(Request->Bssid[0] & 1U))          /* for any BSSID the field stays zero */
        memcpy(Payload + SCAN_BSSID, Request->Bssid, MTK_WLAN_ETH_ALEN);
    Payload[SCAN_SOURCE_MASK] = SCAN_NORMAL;
    Status = WlanCommandSend(Core, SCAN_REQ_V2, true, SCAN_BYTES, WlanWaitNone, NULL);
    if (Status != MtkWlanOk) {
        (void)WlanIdle(Core);
        return Status;
    }
    Core->ScanSeq = Sequence;
    Core->Scanning = true;
    Core->ScanDeadlineUs = WlanNow(Core) + SCAN_DONE_TIMEOUT_US;
    return MtkWlanPending;
}

/* scnFsmMsgAbort: tell the firmware and finish the request at once; a late
 * SCAN_DONE carries an old sequence number. */
static void CancelScan(MTK_WLAN_CORE *Core, MTK_WLAN_STATUS Result)
{
    uint8_t *Payload = WlanCommandPayload(Core, 4);
    Payload[0] = Core->ScanSeq;
    (void)WlanCommandSend(Core, SCAN_CANCEL, true, 4, WlanWaitNone, NULL);
    ScanComplete(Core, Result);
}

MTK_WLAN_STATUS MtkWlanScanAbort(MTK_WLAN_CORE *Core)
{
    if (!Core)
        return MtkWlanInvalid;
    if (Core->Scanning)
        CancelScan(Core, MtkWlanRemoved);
    return MtkWlanOk;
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
    if (Core->ScanDonePending && !Core->Rings[WlanRingRxData].LateUs && !Core->RxHeld)
        ScanComplete(Core, MtkWlanOk);
}

void WlanScanTick(MTK_WLAN_CORE *Core, uint64_t Now)
{
    if (Core->Scanning && Now >= Core->ScanDeadlineUs)
        CancelScan(Core, MtkWlanTimeout);
}

void WlanScanStop(MTK_WLAN_CORE *Core)
{
    ScanComplete(Core, MtkWlanRemoved);
}

void WlanScanReport(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                    const MTK_WLAN_CHANNEL *Channel, int8_t Rssi)
{
    const uint32_t FixedBytes = 36U;
    if (!Core->Scanning || Bytes < FixedBytes || Bytes > UINT16_MAX ||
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
