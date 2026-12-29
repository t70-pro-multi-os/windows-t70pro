/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#define NDIS630 1
#include <ndis.h>
#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>
#include <TlvGeneratorParser.hpp>

#include "Station.h"
#include "DataFrame.h"

#define SCAN_FLUSH_US UINT64_C(500000)
#define SCAN_FLUSH_ENTRIES 3U
#define CONNECT_US UINT64_C(10000000)               /* execution time of the connect and roam tasks */
#define SAE_RESPONSE_US (UINT64_C(512) * 1024)      /* DOT11_AUTHENTICATION_RESPONSE_TIMEOUT_TU */
#define SAE_SENDS 2U                                /* TX_AUTH_ASSOCI_RETRY_LIMIT */
#define LISTEN_INTERVAL 10U
#define ASSOC_REJECTED_TEMPORARILY 30U              /* status code */

/* Our WDI_TLV_BSS_ENTRY_DEVICE_CONTEXT is a version, band, channel and
 * BSSID followed by the observed beacon or probe-response body. */
#define BSS_CONTEXT_VERSION 1U
#define BSS_CONTEXT_PREFIX_BYTES (3U + MTK_WLAN_ETH_ALEN)

static TLV_CONTEXT TlvContext;
static const uint8_t Broadcast[6] = {255, 255, 255, 255, 255, 255};

static uint64_t NowUs(const STATION *Station)
{
    return Station->Os->NowUs(Station->Os->Context);
}

static uint16_t WdiGet16(const uint8_t *P)
{
    return (uint16_t)(P[0] | (P[1] << 8));
}

static uint32_t WdiGet32(const uint8_t *P)
{
    return (uint32_t)WdiGet16(P) | ((uint32_t)WdiGet16(P + 2) << 16);
}

static void WdiPut16(uint8_t *P, uint16_t Value)
{
    P[0] = (uint8_t)Value;
    P[1] = (uint8_t)(Value >> 8);
}

static void WdiPut32(uint8_t *P, uint32_t Value)
{
    WdiPut16(P, (uint16_t)Value);
    WdiPut16(P + 2, (uint16_t)(Value >> 16));
}

static void MacCopy(void *Out, const uint8_t *In)
{
    memcpy(Out, In, MTK_WLAN_ETH_ALEN);
}

static bool MacMatches(const void *A, const void *B)
{
    return !memcmp(A, B, MTK_WLAN_ETH_ALEN);
}

static bool BssidValid(const uint8_t Address[MTK_WLAN_ETH_ALEN])
{
    static const uint8_t Zero[MTK_WLAN_ETH_ALEN];
    return !(Address[0] & 1U) && !MacMatches(Address, Zero);
}

static bool StationIesValid(const uint8_t *Ies, uint16_t Bytes)
{
    while (Bytes) {
        if (!Ies || Bytes < 2 || Ies[1] > Bytes - 2U)
            return false;
        const uint16_t Item = (uint16_t)(2U + Ies[1]);
        Ies += Item;
        Bytes = (uint16_t)(Bytes - Item);
    }
    return true;
}

/* Windows may send a BSS entry without either optional frame. Keep the
 * bounded beacon/probe information collected during earlier WiFiCx scans. */
static bool BssSsidMatches(const uint8_t *Ies, uint16_t IeBytes, const MTK_WLAN_SSID *Ssid)
{
    for (uint16_t Offset = 0; Offset < IeBytes; Offset = (uint16_t)(Offset + 2U + Ies[Offset + 1])) {
        if (Ies[Offset] == 0) {
            const uint8_t Length = Ies[Offset + 1];
            return Length == 0 || (Length == Ssid->Length &&
                                   !memcmp(Ies + Offset + 2, Ssid->Bytes, Length));
        }
    }
    return false;
}

static void CacheBss(STATION *Station, const MTK_WLAN_BSS_REPORT *Report)
{
    if (!Report->Frame || Report->FrameBytes < 36 ||
        Report->FrameBytes > STATION_MAX_BSS_FRAME || !BssidValid(Report->Bssid) ||
        (Report->Channel.Band != MtkWlanBand2G && Report->Channel.Band != MtkWlanBand5G) ||
        !Report->Channel.Number || Report->IeBytes > MTK_WLAN_MAX_IES ||
        (Report->IeBytes && !Report->Ies) || !StationIesValid(Report->Ies, Report->IeBytes))
        return;
    const uint16_t IeBytes = Report->IeBytes;
    const uint8_t *Ies = Report->Ies;

    STATION_BSS_CACHE *Cache = NULL;
    for (unsigned Index = 0; Index < STATION_BSS_CACHE_ENTRIES; ++Index) {
        STATION_BSS_CACHE *Candidate = &Station->BssCache[Index];
        if (Candidate->Valid && Candidate->Channel.Band == Report->Channel.Band &&
            Candidate->Channel.Number == Report->Channel.Number &&
            MacMatches(Candidate->Bssid, Report->Bssid)) {
            Cache = Candidate;
            break;
        }
    }
    if (!Cache) {
        for (unsigned Index = 0; Index < STATION_BSS_CACHE_ENTRIES; ++Index) {
            if (!Station->BssCache[Index].Valid) {
                Cache = &Station->BssCache[Index];
                break;
            }
        }
    }
    if (!Cache) {
        Cache = &Station->BssCache[Station->BssCacheNext++ % STATION_BSS_CACHE_ENTRIES];
    }

    Cache->Valid = true;
    MacCopy(Cache->Bssid, Report->Bssid);
    Cache->Channel = Report->Channel;
    Cache->RssiDbm = Report->RssiDbm;
    Cache->BeaconInterval = Report->BeaconInterval;
    Cache->Capability = Report->Capability;
    Cache->IeBytes = IeBytes;
    if (IeBytes)
        memcpy(Cache->Ies, Ies, IeBytes);
}

static bool CandidateFromFrame(STATION_CANDIDATE *Candidate, const WDI_BYTE_BLOB *Frame)
{
    if (!Frame->pElements || Frame->ElementCount < 12 ||
        Frame->ElementCount - 12U > sizeof(Candidate->Ies))
        return false;
    const uint16_t IeBytes = (uint16_t)(Frame->ElementCount - 12U);
    const uint8_t *Ies = Frame->pElements + 12;
    if (!StationIesValid(Ies, IeBytes))
        return false;
    Candidate->BeaconInterval = WdiGet16(Frame->pElements + 8);
    Candidate->Capability = WdiGet16(Frame->pElements + 10);
    Candidate->IeBytes = IeBytes;
    if (IeBytes)
        memcpy(Candidate->Ies, Ies, IeBytes);
    return true;
}

static bool CandidateFromCache(STATION *Station, STATION_CANDIDATE *Candidate,
                               const uint8_t Bssid[MTK_WLAN_ETH_ALEN], MTK_WLAN_CHANNEL Channel,
                               const MTK_WLAN_SSID *Ssid)
{
    for (unsigned Index = 0; Index < STATION_BSS_CACHE_ENTRIES; ++Index) {
        const STATION_BSS_CACHE *Cache = &Station->BssCache[Index];
        if (Cache->Valid && Cache->Channel.Band == Channel.Band &&
            Cache->Channel.Number == Channel.Number && MacMatches(Cache->Bssid, Bssid) &&
            BssSsidMatches(Cache->Ies, Cache->IeBytes, Ssid)) {
            Candidate->BeaconInterval = Cache->BeaconInterval;
            Candidate->Capability = Cache->Capability;
            Candidate->IeBytes = Cache->IeBytes;
            if (Cache->IeBytes)
                memcpy(Candidate->Ies, Cache->Ies, Cache->IeBytes);
            return true;
        }
    }
    return false;
}

static bool CandidateFromContext(STATION_CANDIDATE *Candidate, const WDI_BYTE_BLOB *Context,
                                 const MTK_WLAN_SSID *Ssid)
{
    const uint8_t *Bytes = Context->pElements;
    if (!Bytes || Context->ElementCount < BSS_CONTEXT_PREFIX_BYTES ||
        Bytes[0] != BSS_CONTEXT_VERSION || Bytes[1] != Candidate->Channel.Band ||
        Bytes[2] != Candidate->Channel.Number || !MacMatches(Bytes + 3, Candidate->Bssid))
        return false;

    const WDI_BYTE_BLOB Body = {
        .ElementCount = Context->ElementCount - BSS_CONTEXT_PREFIX_BYTES,
        .pElements = Context->pElements + BSS_CONTEXT_PREFIX_BYTES
    };
    return CandidateFromFrame(Candidate, &Body) &&
           BssSsidMatches(Candidate->Ies, Candidate->IeBytes, Ssid);
}

/* WDI takes frames without the 802.11 header. */
static WDI_BYTE_BLOB FrameBody(const uint8_t *Frame, uint32_t Bytes)
{
    return (WDI_BYTE_BLOB){.ElementCount = Bytes - 24U, .pElements = (uint8_t *)(uintptr_t)(Frame + 24)};
}

static int32_t StatusOf(MTK_WLAN_STATUS Status)
{
    switch (Status) {
    case MtkWlanOk:
    case MtkWlanPending: return STATUS_SUCCESS;
    case MtkWlanInvalid: return STATUS_INVALID_PARAMETER;
    case MtkWlanBusy: return STATUS_DEVICE_BUSY;
    case MtkWlanNoResources: return STATUS_INSUFFICIENT_RESOURCES;
    case MtkWlanTimeout: return STATUS_IO_TIMEOUT;
    case MtkWlanNotReady: return STATUS_DEVICE_NOT_READY;
    case MtkWlanUnsupported: return STATUS_NOT_SUPPORTED;
    case MtkWlanRemoved: return STATUS_REQUEST_ABORTED;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}

static STATION_TASK TaskFromMessage(uint16_t Id, const uint8_t *Message)
{
    STATION_TASK Task = {0};
    Task.PortId = WdiGet16(Message);
    Task.TransactionId = WdiGet32(Message + 8);
    Task.IhvSpecificId = WdiGet32(Message + 12);
    Task.MessageId = Id;
    Task.Active = true;
    return Task;
}

static void Header(uint8_t *Message, const STATION_TASK *Task, uint32_t Status)
{
    WdiPut16(Message, Task->PortId);
    WdiPut16(Message + 2, 0);
    WdiPut32(Message + 4, Status);
    WdiPut32(Message + 8, Task->TransactionId);
    WdiPut32(Message + 12, Task->IhvSpecificId);
}

static void Send(STATION *Station, const STATION_TASK *Task, uint16_t Id, uint32_t Status,
                  uint8_t *Message, uint32_t Bytes)
{
    if (Bytes >= STATION_HEADER_BYTES && Bytes <= STATION_MAX_INDICATION) {
        Header(Message, Task, Status);
        Station->Os->Indicate(Station->Os->Context, Id, Message, Bytes);
    }
}

/* Unsolicited indications have transaction 0 (dot11wificxintf.h). */
static void Announce(STATION *Station, uint16_t Id, uint8_t *Message, uint32_t Bytes)
{
    const STATION_TASK Port = {.PortId = Station->PortId};
    Send(Station, &Port, Id, STATUS_SUCCESS, Message, Bytes);
}

static void CompleteTask(STATION *Station, STATION_TASK *Task, uint32_t Status)
{
    if (!Task->Active)
        return;
    Task->Active = false;
    switch (Task->MessageId) {
    case WDI_TASK_SCAN:
    case WDI_TASK_CONNECT:
    case WDI_TASK_ROAM:
    case WDI_TASK_DISCONNECT:
    case WDI_TASK_DOT11_RESET:
    case WDI_TASK_SET_RADIO_STATE:
    case WDI_TASK_OPEN:
    case WDI_TASK_CLOSE:
    case WDI_TASK_SET_READY_TO_RECEIVE_INDICATIONS:
        break;
    default:
        return;
    }

    /* WifiDeviceReceiveIndication expects the original M1 message ID for M4. */
    uint8_t HeaderBytes[STATION_HEADER_BYTES];
    Send(Station, Task, Task->MessageId, Status, HeaderBytes, sizeof(HeaderBytes));
}

static WDI_BAND_ID BandId(MTK_WLAN_CHANNEL Channel)
{
    return Channel.Band == MtkWlanBand5G ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400;
}

static bool ChannelFromWdi(WDI_BAND_ID Band, uint32_t Number, MTK_WLAN_CHANNEL *Out)
{
    if ((Band != WDI_BAND_ID_2400 && Band != WDI_BAND_ID_5000) || !Number || Number > UINT8_MAX)
        return false;
    *Out = (MTK_WLAN_CHANNEL){Band == WDI_BAND_ID_5000 ? MtkWlanBand5G : MtkWlanBand2G, (uint8_t)Number};
    return true;
}

static uint8_t Quality(int8_t Rssi)
{
    int Quality = 2 * (Rssi + 100);
    return (uint8_t)(Quality < 0 ? 0 : Quality > 100 ? 100 : Quality);
}

static void FlushBss(STATION *Station)
{
    if (Station->BssBatchBytes) {
        memcpy(Station->Message + STATION_HEADER_BYTES, Station->BssBatch, Station->BssBatchBytes);
        Announce(Station, WDI_INDICATION_BSS_ENTRY_LIST, Station->Message,
                 STATION_HEADER_BYTES + Station->BssBatchBytes);
    }
    Station->BssBatchBytes = Station->BssBatchCount = 0;
    Station->ScanFlushUs = 0;
}

static bool BssSecurityMatches(const STATION *Station, const STATION_CANDIDATE *Candidate);

static void BssReport(void *Context, const MTK_WLAN_BSS_REPORT *Report)
{
    STATION *Station = Context;
    if ((!Station->Scan.Active && !Station->ConnectScanActive) || !Report->Frame ||
        Report->FrameBytes < 36 || Report->FrameBytes > STATION_MAX_BSS_FRAME)
        return;
    const WDI_BYTE_BLOB Body = FrameBody(Report->Frame, Report->FrameBytes);
    if (Station->ConnectScanActive) {
        STATION_CANDIDATE *Bss = &Station->Candidates[Station->CandidateIndex];
        if (MacMatches(Bss->Bssid, Report->Bssid) && Bss->Channel.Band == Report->Channel.Band &&
            Bss->Channel.Number == Report->Channel.Number) {
            Bss->HaveBssData = CandidateFromFrame(Bss, &Body) &&
                               BssSsidMatches(Bss->Ies, Bss->IeBytes, &Station->Ssid) &&
                               BssSecurityMatches(Station, Bss);
            if (Bss->HaveBssData)
                Bss->RssiDbm = Report->RssiDbm;
        }
        return;
    }
    CacheBss(Station, Report);
    WDI_BSS_ENTRY_CONTAINER Entry = {0};
    MacCopy(&Entry.BSSID, Report->Bssid);
    Entry.ChannelInfo.ChannelNumber = Report->Channel.Number;
    Entry.ChannelInfo.BandId = BandId(Report->Channel);
    Entry.SignalInfo.RSSI = Report->RssiDbm;
    Entry.SignalInfo.LinkQuality = Quality(Report->RssiDbm);
    if (Report->ProbeResponse) {
        Entry.Optional.ProbeResponseFrame_IsPresent = 1;
        Entry.ProbeResponseFrame = Body;
    } else {
        Entry.Optional.BeaconFrame_IsPresent = 1;
        Entry.BeaconFrame = Body;
    }

    /* WiFiCx attaches the context to its BSS cache entry and returns it at
     * connect. The TLV generator copies it before Message is used to indicate
     * a batch, so it does not depend on our local scan cache retaining the AP. */
    uint8_t *ContextBytes = Station->Message;
    ContextBytes[0] = BSS_CONTEXT_VERSION;
    ContextBytes[1] = Report->Channel.Band;
    ContextBytes[2] = Report->Channel.Number;
    MacCopy(ContextBytes + 3, Report->Bssid);
    memcpy(ContextBytes + BSS_CONTEXT_PREFIX_BYTES, Body.pElements, Body.ElementCount);
    Entry.Optional.DeviceSpecificContext_IsPresent = 1;
    Entry.DeviceSpecificContext.pElements = ContextBytes;
    Entry.DeviceSpecificContext.ElementCount = BSS_CONTEXT_PREFIX_BYTES + Body.ElementCount;

    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS Message = {0};
    Message.Optional.DeviceDescriptor_IsPresent = 1;
    Message.DeviceDescriptor.ElementCount = 1;
    Message.DeviceDescriptor.pElements = &Entry;
    ULONG Length = 0;
    UINT8 *Blob = NULL;
    NDIS_STATUS Status = GenerateWdiIndicationBssEntryListFromIhv(&Message, 0, &TlvContext, &Length, &Blob);
    if (Status == NDIS_STATUS_SUCCESS && Length <= sizeof(Station->BssBatch)) {
        if (Length > sizeof(Station->BssBatch) - Station->BssBatchBytes)
            FlushBss(Station);
        memcpy(Station->BssBatch + Station->BssBatchBytes, Blob, Length);
        Station->BssBatchBytes += Length;
        if (++Station->BssBatchCount >= SCAN_FLUSH_ENTRIES)
            FlushBss(Station);
        else if (!Station->ScanFlushUs)
            Station->ScanFlushUs = NowUs(Station) + SCAN_FLUSH_US;
    }
    FreeGenerated(Blob);
}

static void ScanDone(void *Context, MTK_WLAN_STATUS Status)
{
    STATION *Station = Context;
    if (Station->ConnectScanActive) {
        Station->ConnectScanActive = false;
        if (Status != MtkWlanOk)
            Station->Candidates[Station->CandidateIndex].HaveBssData = false;
        Station->TryNextCandidate = true;
        return;
    }
    FlushBss(Station);
    if (!Station->Scan.Active)
        return;
    if (Status == MtkWlanOk && (Station->ScanRepeats == 0 || Station->ScanRepeats > 1)) {
        if (Station->ScanRepeats)
            --Station->ScanRepeats;
        Station->ScanDue = true;
        return;
    }
    if (Status != MtkWlanOk && Status != MtkWlanRemoved)
        ++Station->Diag->ScanFailures;
    CompleteTask(Station, &Station->Scan, (uint32_t)StatusOf(Status));
}

static bool ConvertScan(STATION *Station, const WDI_SCAN_PARAMETERS *Input, MTK_WLAN_SCAN_REQUEST *Out)
{
    *Out = (MTK_WLAN_SCAN_REQUEST){0};
    if (Input->SSIDList.ElementCount > MTK_WLAN_MAX_SCAN_SSIDS ||
        Input->VendorIEs.ElementCount > sizeof(Station->ScanIes))
        return false;
    MacCopy(Out->Bssid, (const uint8_t *)&Input->BSSID);
    Out->Passive = Input->ScanModeParameters.AllowedScanType == WDI_SCAN_TYPE_PASSIVE_ONLY;
    Out->SsidCount = (uint8_t)Input->SSIDList.ElementCount;
    for (uint8_t Index = 0; Index < Out->SsidCount; ++Index) {
        const WDI_SSID *Ssid = &Input->SSIDList.pElements[Index];
        if (Ssid->ElementCount > MTK_WLAN_MAX_SSID)
            return false;
        Out->Ssids[Index].Length = (uint8_t)Ssid->ElementCount;
        if (Ssid->ElementCount)
            memcpy(Out->Ssids[Index].Bytes, Ssid->pElements, Ssid->ElementCount);
    }
    for (uint32_t Group = 0; Group < Input->BandChannelList.ElementCount; ++Group) {
        const WDI_SCAN_BAND_CHANNEL_LIST_CONTAINER *Band = &Input->BandChannelList.pElements[Group];
        for (uint32_t Index = 0; Index < Band->ChannelList.ElementCount; ++Index) {
            MTK_WLAN_CHANNEL Channel;
            if (!ChannelFromWdi(Band->BandID, Band->ChannelList.pElements[Index], &Channel))
                continue;
            if (Out->ChannelCount == MTK_WLAN_MAX_CHANNELS)
                return false;
            Out->Channels[Out->ChannelCount++] = Channel;
        }
    }
    if (!Out->ChannelCount && (Input->BandChannelList.ElementCount || Input->SixGHzBandChannelList.ElementCount))
        return false;
    if (Input->VendorIEs.ElementCount) {
        Out->ExtraIeBytes = (uint16_t)Input->VendorIEs.ElementCount;
        Out->ExtraIes = Station->ScanIes;
        memcpy(Station->ScanIes, Input->VendorIEs.pElements, Out->ExtraIeBytes);
    }
    return true;
}

static uint32_t StationCipher(WDI_CIPHER_ALGORITHM Selection)
{
    switch (Selection) {
    case WDI_CIPHER_ALGO_CCMP: return MTK_WLAN_CIPHER_CCMP;
    case WDI_CIPHER_ALGO_GCMP: return MTK_WLAN_CIPHER_GCMP;
    case WDI_CIPHER_ALGO_BIP: return MTK_WLAN_CIPHER_BIP_CMAC;
    default: return 0;
    }
}

static bool SelectAuthentication(STATION *Station, const WDI_CONNECT_PARAMETERS_CONTAINER *Input)
{
    const WDI_CONNECTION_SETTINGS *Settings = &Input->ConnectionSettings;
    if (Settings->HostFIPSModeEnabled || Settings->IsFIPSConnection ||
        (Input->AuthenticationAlgorithms.ElementCount && !Input->AuthenticationAlgorithms.pElements) ||
        (Input->UnicastCipherAlgorithms.ElementCount && !Input->UnicastCipherAlgorithms.pElements) ||
        (Input->MulticastCipherAlgorithms.ElementCount && !Input->MulticastCipherAlgorithms.pElements))
        return false;
    WDI_AUTH_ALGORITHM Auth = WDI_AUTH_ALGO_UNKNOWN;
    for (uint32_t Index = 0; Index < Input->AuthenticationAlgorithms.ElementCount; ++Index) {
        WDI_AUTH_ALGORITHM Candidate = Input->AuthenticationAlgorithms.pElements[Index];
        if (Candidate == WDI_AUTH_ALGO_RSNA_PSK ||
            (Candidate == WDI_AUTH_ALGO_WPA3_SAE && Station->Caps.Sae && Settings->MFPEnabled) ||
            Candidate == WDI_AUTH_ALGO_80211_OPEN) {
            Auth = Candidate;
            break;
        }
    }
    if (Auth == WDI_AUTH_ALGO_UNKNOWN)
        return false;

    Station->WdiAuth = Auth;
    Station->Secured = Auth != WDI_AUTH_ALGO_80211_OPEN;
    Station->Mfp = Station->Secured && Settings->MFPEnabled && Station->Caps.ManagementFrameProtection;
    Station->AuthAlgorithm = Auth == WDI_AUTH_ALGO_WPA3_SAE ? MTK_WLAN_AUTH_SAE : MTK_WLAN_AUTH_OPEN;
    Station->Akm = Auth == WDI_AUTH_ALGO_WPA3_SAE ? MTK_WLAN_AKM_SAE :
                   Station->Secured ? MTK_WLAN_AKM_PSK : 0;
    Station->WdiUnicastCipher = Station->WdiMulticastCipher = WDI_CIPHER_ALGO_NONE;
    if (Station->Secured) {
        for (uint32_t Index = 0; Index < Input->UnicastCipherAlgorithms.ElementCount; ++Index) {
            WDI_CIPHER_ALGORITHM Cipher = Input->UnicastCipherAlgorithms.pElements[Index];
            if (Cipher == WDI_CIPHER_ALGO_CCMP || (Cipher == WDI_CIPHER_ALGO_GCMP && Station->Caps.Gcmp)) {
                Station->WdiUnicastCipher = Cipher;
                break;
            }
        }
        for (uint32_t Index = 0; Index < Input->MulticastCipherAlgorithms.ElementCount; ++Index) {
            WDI_CIPHER_ALGORITHM Cipher = Input->MulticastCipherAlgorithms.pElements[Index];
            if (Cipher == WDI_CIPHER_ALGO_CCMP || (Cipher == WDI_CIPHER_ALGO_GCMP && Station->Caps.Gcmp)) {
                Station->WdiMulticastCipher = Cipher;
                break;
            }
        }
    }
    Station->PairwiseCipher = StationCipher(Station->WdiUnicastCipher);
    Station->GroupCipher = StationCipher(Station->WdiMulticastCipher);
    Station->GroupManagementCipher = Station->Mfp ? MTK_WLAN_CIPHER_BIP_CMAC : 0;
    return !Station->Secured || (Station->PairwiseCipher && Station->GroupCipher);
}

static bool MacInList(const WDI_ADDRESS_LIST_CONTAINER *List, const void *Address)
{
    for (uint32_t Index = 0; Index < List->ElementCount; ++Index)
        if (MacMatches(&List->pElements[Index], Address))
            return true;
    return false;
}

static void ConnectRecord(STATION *Station, uint32_t Stage, int32_t Status, uint32_t Candidates)
{
    Station->ConnectRecordValid = TRUE;
    Station->ConnectRecordStage = Stage;
    Station->ConnectRecordStatus = (uint32_t)Status;
    Station->ConnectRecordCandidates = Candidates;
    if (Stage == StationConnectStageRequest) {
        Station->ConnectRecordHostBss = 0;
        Station->ConnectRecordMissingBssData = 0;
    }
}

static uint16_t IeGet16(const uint8_t *Bytes)
{
    return (uint16_t)(Bytes[0] | (Bytes[1] << 8));
}

static uint32_t IeSuite(const uint8_t *Bytes)
{
    return ((uint32_t)Bytes[0] << 24) | ((uint32_t)Bytes[1] << 16) |
           ((uint32_t)Bytes[2] << 8) | Bytes[3];
}

/* The selected host security mode must match this BSS's advertised privacy,
 * RSN group/pairwise/AKM suites, and required/negotiated MFP. */
static bool BssSecurityMatches(const STATION *Station, const STATION_CANDIDATE *Candidate)
{
    const bool Privacy = (Candidate->Capability & 0x0010U) != 0;
    if (!Station->Secured)
        return !Privacy;
    if (!Privacy)
        return false;

    for (uint16_t Offset = 0; Offset < Candidate->IeBytes; Offset += (uint16_t)(2U + Candidate->Ies[Offset + 1])) {
        const uint8_t *Ie = Candidate->Ies + Offset;
        const uint16_t Length = Ie[1];
        if (Ie[0] != 48)
            continue;
        const uint8_t *Payload = Ie + 2;
        if (Length < 8 || IeGet16(Payload) != 1 || IeSuite(Payload + 2) != Station->GroupCipher)
            return false;
        uint16_t Position = 6;
        const uint16_t PairwiseCount = IeGet16(Payload + Position);
        Position += 2;
        if (!PairwiseCount || PairwiseCount > (Length - Position) / 4U)
            return false;
        bool PairwiseMatch = false;
        for (uint16_t Index = 0; Index < PairwiseCount; ++Index, Position += 4)
            PairwiseMatch |= IeSuite(Payload + Position) == Station->PairwiseCipher;
        if (Length - Position < 2)
            return false;
        const uint16_t AkmCount = IeGet16(Payload + Position);
        Position += 2;
        if (!AkmCount || AkmCount > (Length - Position) / 4U)
            return false;
        bool AkmMatch = false;
        for (uint16_t Index = 0; Index < AkmCount; ++Index, Position += 4)
            AkmMatch |= IeSuite(Payload + Position) == Station->Akm;
        if (!PairwiseMatch || !AkmMatch)
            return false;

        uint16_t Capabilities = 0;
        if (Length - Position >= 2) {
            Capabilities = IeGet16(Payload + Position);
            Position += 2;
        }
        if (((Capabilities & 0x0040U) && !Station->Mfp) ||
            (Station->Mfp && !(Capabilities & 0x0080U)))
            return false;
        if (Length > Position) {
            if (Length - Position < 2)
                return false;
            const uint16_t PmkidCount = IeGet16(Payload + Position);
            Position += 2;
            if (PmkidCount > (Length - Position) / 16U)
                return false;
            Position += (uint16_t)(PmkidCount * 16U);
        }
        const uint16_t Remaining = (uint16_t)(Length - Position);
        if (Remaining != 0 && Remaining != 4)
            return false;
        if (Station->Mfp && Remaining == 4 &&
            IeSuite(Payload + Position) != Station->GroupManagementCipher)
            return false;
        return true;
    }
    return false;
}

static uint8_t AllowedPhys(const WDI_PHY_TYPE_LIST_CONTAINER *List)
{
    uint8_t Phys = 0;
    for (uint32_t Index = 0; Index < List->ElementCount; ++Index) {
        switch (List->pElements[Index]) {
        case WDI_PHY_TYPE_HRDSSS: Phys |= MtkWlanPhyDsss; break;
        case WDI_PHY_TYPE_ERP: Phys |= MtkWlanPhyErp; break;
        case WDI_PHY_TYPE_OFDM: Phys |= MtkWlanPhyOfdm; break;
        case WDI_PHY_TYPE_HT: Phys |= MtkWlanPhyHt; break;
        case WDI_PHY_TYPE_VHT: Phys |= MtkWlanPhyVht; break;
        default: break;
        }
    }
    return Phys;
}

static bool CandidateList(STATION *Station, const WDI_TASK_CONNECT_PARAMETERS *Input)
{
    const WDI_CONNECT_PARAMETERS_CONTAINER *Join = &Input->ConnectParameters;
    Station->CandidateCount = Station->CandidateIndex = 0;
    Station->ConnectRecordHostBss = Input->PreferredBSSEntryList.ElementCount;
    const uint32_t CommonIeBytes = Join->Optional.AssociationRequestVendorIE_IsPresent ?
                                   Join->AssociationRequestVendorIE.ElementCount : 0;
    if (!Join->SSIDList.ElementCount || !Join->SSIDList.pElements || !SelectAuthentication(Station, Join) ||
        Join->SSIDList.pElements[0].ElementCount > MTK_WLAN_MAX_SSID ||
        !Join->SSIDList.pElements[0].ElementCount ||
        CommonIeBytes > sizeof(Station->AssocIes) - STATION_BSS_ASSOC_IES ||
        (CommonIeBytes && !Join->AssociationRequestVendorIE.pElements) ||
        (Join->Optional.AllowedBSSIDs_IsPresent && Join->AllowedBSSIDs.ElementCount &&
         !Join->AllowedBSSIDs.pElements) ||
        (Join->Optional.DisallowedBSSIDs_IsPresent && Join->DisallowedBSSIDs.ElementCount &&
         !Join->DisallowedBSSIDs.pElements) ||
        (Input->PreferredBSSEntryList.ElementCount && !Input->PreferredBSSEntryList.pElements)) {
        ConnectRecord(Station, StationConnectStageRequestRejected, NDIS_STATUS_INVALID_DATA, 0);
        return false;
    }
    Station->AllowedPhys = 0;
    if (Join->Optional.ActivePhyTypeList_IsPresent && Join->ActivePhyTypeList.ElementCount) {
        if (Join->ActivePhyTypeList.pElements)
            Station->AllowedPhys = AllowedPhys(&Join->ActivePhyTypeList);
        if (!Station->AllowedPhys) {
            ConnectRecord(Station, StationConnectStageRequestRejected, NDIS_STATUS_NOT_SUPPORTED, 0);
            return false;
        }
    }
    const WDI_SSID *Ssid = &Join->SSIDList.pElements[0];
    Station->Ssid.Length = (uint8_t)Ssid->ElementCount;
    memcpy(Station->Ssid.Bytes, Ssid->pElements, Ssid->ElementCount);
    Station->AssocIeBytes = (uint16_t)CommonIeBytes;
    if (Station->AssocIeBytes)
        memcpy(Station->AssocIes, Join->AssociationRequestVendorIE.pElements, Station->AssocIeBytes);
    /* WDI_TLV_CONNECT_PARAMETERS uses a broadcast allowance for any BSSID
     * in the host's candidate list. The disallowed list still applies. */
    const bool RestrictBssids = Join->Optional.AllowedBSSIDs_IsPresent &&
                               Join->AllowedBSSIDs.ElementCount &&
                               !MacInList(&Join->AllowedBSSIDs, Broadcast);
    for (uint32_t Index = 0; Index < Input->PreferredBSSEntryList.ElementCount &&
                           Station->CandidateCount < STATION_MAX_CANDIDATES; ++Index) {
        const WDI_CONNECT_BSS_ENTRY_CONTAINER *Entry = &Input->PreferredBSSEntryList.pElements[Index];
        if ((RestrictBssids && !MacInList(&Join->AllowedBSSIDs, &Entry->BSSID)) ||
            (Join->Optional.DisallowedBSSIDs_IsPresent && MacInList(&Join->DisallowedBSSIDs, &Entry->BSSID)))
            continue;
        STATION_CANDIDATE *Candidate = &Station->Candidates[Station->CandidateCount];
        memset(Candidate, 0, sizeof(*Candidate));
        if (!ChannelFromWdi(Entry->ChannelInfo.BandId, Entry->ChannelInfo.ChannelNumber, &Candidate->Channel))
            continue;
        MacCopy(Candidate->Bssid, (const uint8_t *)&Entry->BSSID);
        if (!BssidValid(Candidate->Bssid))
            continue;
        Candidate->RssiDbm = (int8_t)Entry->SignalInfo.RSSI;
        const bool ProbePresent = Entry->Optional.ProbeResponseFrame_IsPresent &&
                                  Entry->ProbeResponseFrame.ElementCount != 0;
        const bool BeaconPresent = Entry->Optional.BeaconFrame_IsPresent &&
                                   Entry->BeaconFrame.ElementCount != 0;
        bool HaveFrame = ProbePresent && CandidateFromFrame(Candidate, &Entry->ProbeResponseFrame);
        if (!HaveFrame && BeaconPresent)
            HaveFrame = CandidateFromFrame(Candidate, &Entry->BeaconFrame);
        bool UsedScan = false;
        if (!HaveFrame && Entry->Optional.DeviceSpecificContext_IsPresent) {
            HaveFrame = CandidateFromContext(Candidate, &Entry->DeviceSpecificContext, &Station->Ssid);
            UsedScan = HaveFrame;
        }
        /* An unusable optional frame leaves the same information gap as
         * a missing one. Check the local observation of this BSS. */
        if (!HaveFrame) {
            HaveFrame = CandidateFromCache(Station, Candidate, Candidate->Bssid, Candidate->Channel, &Station->Ssid);
            UsedScan = HaveFrame;
        }
        if (UsedScan && !BssSecurityMatches(Station, Candidate))
            continue;
        if (!HaveFrame)
            ++Station->ConnectRecordMissingBssData;
        Candidate->HaveBssData = HaveFrame;
        const uint32_t AssocIeBytes = Entry->Optional.AssociationRequestVendorIE_IsPresent ?
                                      Entry->AssociationRequestVendorIE.ElementCount : 0;
        if (AssocIeBytes > sizeof(Candidate->AssocIes) ||
            (AssocIeBytes && !Entry->AssociationRequestVendorIE.pElements))
            continue;
        Candidate->AssocIeBytes = (uint16_t)AssocIeBytes;
        if (AssocIeBytes)
            memcpy(Candidate->AssocIes, Entry->AssociationRequestVendorIE.pElements, AssocIeBytes);
        Candidate->HavePmkid = Entry->Optional.PMKID_IsPresent &&
                               Entry->PMKID.ElementCount == sizeof(Candidate->Pmkid) &&
                               Entry->PMKID.pElements != NULL;
        if (Candidate->HavePmkid)
            memcpy(Candidate->Pmkid, Entry->PMKID.pElements, sizeof(Candidate->Pmkid));
        ++Station->CandidateCount;
    }
    ConnectRecord(Station, Station->CandidateCount ? StationConnectStageCandidateList :
                  StationConnectStageNoCandidate,
                  Station->CandidateCount ? STATUS_SUCCESS : NDIS_STATUS_NOT_SUPPORTED,
                  Station->CandidateCount);
    return Station->CandidateCount != 0;
}

static void SaeReport(STATION *Station, WDI_SAE_INDICATION_TYPE Type, const uint8_t *Frame, uint16_t Bytes)
{
    WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS Report = {0};
    MacCopy(&Report.BssId, Station->Bssid);
    Report.SAEIndicationType = Type;
    if (Type == WDI_SAE_INDICATION_TYPE_ERROR) {
        Report.Optional.SAEStatus_IsPresent = 1;
        Report.SAEStatus = WDI_SAE_STATUS_FAILURE;
    }
    if (Type == WDI_SAE_INDICATION_TYPE_COMMIT_FRAME) {
        Report.Optional.SAECommitFrame_IsPresent = 1;
        Report.SAECommitFrame = FrameBody(Frame, Bytes);
    } else if (Type == WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME) {
        Report.Optional.SAEConfirmFrame_IsPresent = 1;
        Report.SAEConfirmFrame = FrameBody(Frame, Bytes);
    }
    ULONG Length = 0;
    UINT8 *Message = NULL;
    if (GenerateWdiIndicationSaeAuthParamsNeededFromIhv(&Report, STATION_HEADER_BYTES, &TlvContext,
                                                      &Length, &Message) == NDIS_STATUS_SUCCESS)
        Announce(Station, WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED, Message, Length);
    FreeGenerated(Message);
}

static void LinkStatus(STATION *Station, bool Up)
{
    if (Station->Os->Link)
        Station->Os->Link(Station->Os->Context, Up, Station->TxRateKbps);
}

static WDI_ASSOC_STATUS AssociationStatus(const STATION *Station, const MTK_WLAN_ASSOC_RESULT *Result)
{
    const bool Authentication = Result->FailedPhase == MtkWlanPhaseAuthentication;
    if (Result->Status == MtkWlanOk)
        return WDI_ASSOC_STATUS_SUCCESS;
    if (Station->CancelConnect)
        return WDI_ASSOC_STATUS_ABORTED;
    if (Result->Status == MtkWlanRemoved)           /* the OS ended the SAE exchange */
        return WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE;
    if (!Authentication && Result->FailedPhase != MtkWlanPhaseAssociation)
        return WDI_ASSOC_STATUS_UNREACHABLE;
    if (Result->Status == MtkWlanTimeout && !Result->ResponseBytes)
        return Authentication ? WDI_ASSOC_STATUS_NO_AUTH_RESPONSE : WDI_ASSOC_STATUS_NO_ASSOC_RESPONSE;
    if (Result->StatusCode)
        return Authentication ? WDI_ASSOC_STATUS_AUTH_FAILED_BY_PEER : WDI_ASSOC_STATUS_ASSOC_FAILED_BY_PEER;
    return Authentication ? WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE : WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE;
}

/* The timeout interval element with an association comeback time. */
static uint32_t ComebackTime(const uint8_t *Frame, uint32_t Bytes)
{
    for (uint32_t Offset = 30; Offset + 2 <= Bytes && Frame[Offset + 1] <= Bytes - Offset - 2; Offset += 2U + Frame[Offset + 1])
        if (Frame[Offset] == 56 && Frame[Offset + 1] == 5 && Frame[Offset + 2] == 3)
            return WdiGet32(Frame + Offset + 3);
    return 0;
}

static void AssociationReport(STATION *Station, const MTK_WLAN_ASSOC_RESULT *Result)
{
    WDI_ASSOCIATION_RESULT_CONTAINER Entry = {0};
    WDI_PHY_TYPE Phy = Station->Channel.Band == MtkWlanBand5G ? WDI_PHY_TYPE_OFDM : WDI_PHY_TYPE_ERP;
    switch (Result->Phy) {
    case MtkWlanPhyDsss: Phy = WDI_PHY_TYPE_HRDSSS; break;
    case MtkWlanPhyHt: Phy = WDI_PHY_TYPE_HT; break;
    case MtkWlanPhyVht: Phy = WDI_PHY_TYPE_VHT; break;
    default: break;
    }
    Entry.AssociationResultParameters.WMMQoSEnabled = Result->Qos;
    Entry.ActivePhyTypeList.ElementCount = 1;
    Entry.ActivePhyTypeList.pElements = &Phy;
    MacCopy(&Entry.BSSID, Result->Bssid);
    const bool Success = Result->Status == MtkWlanOk;
    Entry.AssociationResultParameters.AssociationStatus = AssociationStatus(Station, Result);
    Entry.AssociationResultParameters.StatusCode = Result->StatusCode;
    Entry.AssociationResultParameters.ReAssociation = Result->RequestBytes && (Result->RequestFrame[0] & 0xf0) == 0x20;
    Entry.AssociationResultParameters.AuthAlgorithm = (WDI_AUTH_ALGORITHM)Station->WdiAuth;
    Entry.AssociationResultParameters.UnicastCipherAlgorithm = (WDI_CIPHER_ALGORITHM)Station->WdiUnicastCipher;
    Entry.AssociationResultParameters.MulticastDataCipherAlgorithm = (WDI_CIPHER_ALGORITHM)Station->WdiMulticastCipher;
    Entry.AssociationResultParameters.MulticastMgmtCipherAlgorithm = Station->Mfp ? WDI_CIPHER_ALGO_BIP : WDI_CIPHER_ALGO_NONE;
    Entry.AssociationResultParameters.BandID = BandId(Station->Channel);
    Entry.AssociationResultParameters.PortAuthorized = Success && !Station->Secured;
    Entry.AssociationResultParameters.DSInfo = WDI_DS_UNKNOWN;
    if (Result->RequestBytes) {
        Entry.Optional.AssociationRequestFrame_IsPresent = 1;
        Entry.AssociationRequestFrame = FrameBody(Result->RequestFrame, Result->RequestBytes);
    }
    if (Result->ResponseBytes && Result->FailedPhase == MtkWlanPhaseAuthentication) {
        Entry.Optional.AuthenticationResponseFrame_IsPresent = 1;
        Entry.AuthenticationResponseFrame = FrameBody(Result->ResponseFrame, Result->ResponseBytes);
    } else if (Result->ResponseBytes) {
        Entry.Optional.AssociationResponseFrame_IsPresent = 1;
        Entry.AssociationResponseFrame = FrameBody(Result->ResponseFrame, Result->ResponseBytes);
        if (Result->StatusCode == ASSOC_REJECTED_TEMPORARILY)
            Entry.AssociationResultParameters.AssociationComebackTime =
                ComebackTime(Result->ResponseFrame, Result->ResponseBytes);
    }
    WDI_INDICATION_ASSOCIATION_RESULT_LIST Indication = {0};
    Indication.AssociationResults.ElementCount = 1;
    Indication.AssociationResults.pElements = &Entry;
    UINT8 *Message = NULL;
    ULONG Length = 0;
    if (GenerateWdiIndicationAssociationResultFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                     &Length, &Message) == NDIS_STATUS_SUCCESS)
        Announce(Station, WDI_INDICATION_ASSOCIATION_RESULT, Message, Length);
    FreeGenerated(Message);
    ConnectRecord(Station, StationConnectStageAssociation, (int32_t)StatusOf(Result->Status),
                  Station->CandidateCount);
    Station->Diag->LastConnectStatus = (uint32_t)Result->Status;
    Station->Diag->LastStatusCode = Result->StatusCode;
    if (!Success) {
        ++Station->Diag->ConnectFailures;
        Station->Diag->LastFailedPhase = (uint32_t)Result->FailedPhase;
    }
}

static void Association(void *Context, const MTK_WLAN_ASSOC_RESULT *Result)
{
    STATION *Station = Context;
    if (!Station->Connect.Active)
        return;
    if (Station->Sae && Result->Status == MtkWlanTimeout && Result->FailedPhase == MtkWlanPhaseAuthentication)
        SaeReport(Station, WDI_SAE_INDICATION_TYPE_ERROR, NULL, 0);
    AssociationReport(Station, Result);
    Station->Sae = Station->SaePending = false;
    Station->SaeDueUs = 0;
    if (Result->Status == MtkWlanOk) {
        Station->Link = StationLinkConnected;
        Station->Diag->Connected = 1;
        Station->PortOpen = !Station->Secured;
        Station->PairwiseKey = false;
        Station->TxRateKbps = 0;            /* the first link quality is a change */
        LinkStatus(Station, true);
        CompleteTask(Station, &Station->Connect, STATUS_SUCCESS);
    } else {
        Station->Link = StationLinkIdle;
        if (Station->CancelConnect) {
            /* EndLink completes the task. */
        } else if (Station->PmkidAttempt && Station->CandidateIndex) {
            /* A rejected cached PMKID falls back to a full authentication with
             * this BSS before moving to another candidate. */
            Station->Candidates[--Station->CandidateIndex].HavePmkid = false;
            Station->TryNextCandidate = true;
        } else if (Station->CandidateIndex < Station->CandidateCount) {
            Station->TryNextCandidate = true;
        } else {
            CompleteTask(Station, &Station->Connect, (uint32_t)StatusOf(Result->Status));
        }
    }
    Station->PmkidAttempt = false;
    Station->Os->Record(Station->Os->Context);
}

static MTK_WLAN_STATUS TryCandidates(STATION *Station)
{
    while (Station->CandidateIndex < Station->CandidateCount) {
        STATION_CANDIDATE *Bss = &Station->Candidates[Station->CandidateIndex];
        MTK_WLAN_STATUS Status = MtkWlanTimeout;
        if (!Bss->HaveBssData && !Bss->ScanTried) {
            /* Beacon and probe response TLVs are optional in WiFiCx.
             * Listen on the channel of this host-selected AP for its beacon. */
            MTK_WLAN_SCAN_REQUEST *Scan = &Station->ScanRequest;
            *Scan = (MTK_WLAN_SCAN_REQUEST){.Passive = true, .ChannelCount = 1};
            Scan->Channels[0] = Bss->Channel;
            MacCopy(Scan->Bssid, Bss->Bssid);
            Status = MtkWlanScan(Station->Core, Scan);
            if (Status == MtkWlanPending) {
                Bss->ScanTried = true;
                Station->ConnectScanActive = true;
                ConnectRecord(Station, StationConnectStageDiscovery, STATUS_PENDING, Station->CandidateCount);
                return Status;
            }
            if (Status == MtkWlanBusy || Status == MtkWlanNotReady)
                return Status;
        }
        ++Station->CandidateIndex;
        ConnectRecord(Station, StationConnectStageJoining, STATUS_PENDING, Station->CandidateCount);
        const bool Sae = Station->AuthAlgorithm == MTK_WLAN_AUTH_SAE && !Bss->HavePmkid;
        memcpy(Station->AssocIes + Station->AssocIeBytes, Bss->AssocIes, Bss->AssocIeBytes);
        MTK_WLAN_CONNECT_REQUEST Request = {
            .Channel = Bss->Channel, .Ssid = Station->Ssid, .RssiDbm = Bss->RssiDbm,
            .AllowedPhys = Station->AllowedPhys,
            .BeaconInterval = Bss->BeaconInterval, .Capability = Bss->Capability,
            .BssIes = Bss->Ies, .BssIeBytes = Bss->IeBytes,
            .AuthAlgorithm = Sae ? MTK_WLAN_AUTH_SAE : MTK_WLAN_AUTH_OPEN,
            .PairwiseCipher = Station->PairwiseCipher,
            .GroupCipher = Station->GroupCipher, .GroupManagementCipher = Station->GroupManagementCipher,
            .Akm = Station->Akm, .ManagementFrameProtection = Station->Mfp,
            .AssocIes = Station->AssocIes, .AssocIeBytes = (uint16_t)(Station->AssocIeBytes + Bss->AssocIeBytes),
            .ListenInterval = LISTEN_INTERVAL,
            .HavePmkid = Bss->HavePmkid,
        };
        if (Bss->HavePmkid)
            memcpy(Request.Pmkid, Bss->Pmkid, sizeof(Request.Pmkid));
        if (Station->HavePreviousBssid)
            MacCopy(Request.CurrentAp, Station->PreviousBssid);
        MacCopy(Request.Bssid, Bss->Bssid);
        MacCopy(Station->Bssid, Bss->Bssid);
        Station->Channel = Bss->Channel;
        Station->BeaconInterval = Bss->BeaconInterval;
        if (Bss->HaveBssData)
            Status = MtkWlanConnect(Station->Core, &Request);
        if (Status == MtkWlanBusy || Status == MtkWlanNotReady) {
            --Station->CandidateIndex;
            return Status;
        }
        ++Station->Diag->Connects;
        if (Status == MtkWlanPending) {
            Station->Link = StationLinkJoining;
            Station->PmkidAttempt = Bss->HavePmkid;
            Station->Sae = Sae;
            if (Sae)
                SaeReport(Station, WDI_SAE_INDICATION_TYPE_COMMIT_REQUEST_PARAMS_NEEDED, NULL, 0);
            return Status;
        }
        MTK_WLAN_ASSOC_RESULT Result = {.Status = Status, .FailedPhase = MtkWlanPhaseJoin};
        MacCopy(Result.Bssid, Bss->Bssid);
        AssociationReport(Station, &Result);
    }
    return MtkWlanDeviceError;
}

static void AuthRx(void *Context, const uint8_t *Frame, uint16_t Bytes)
{
    STATION *Station = Context;
    if (Station->Connect.Active && Bytes >= 30) {
        ++Station->Diag->SaeReceived;
        if (WdiGet16(Frame + 26) == Station->SaeTransaction) {
            Station->SaeDueUs = 0;
            Station->SaePending = false;
        }
        WDI_SAE_INDICATION_TYPE Type = WdiGet16(Frame + 26) == 1 ?
            WDI_SAE_INDICATION_TYPE_COMMIT_FRAME : WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME;
        SaeReport(Station, Type, Frame, Bytes);
    }
}

static void LinkEnded(STATION *Station, WDI_ASSOC_STATUS Status, uint16_t Reason, const uint8_t *Frame, uint16_t Bytes)
{
    if (Station->Link != StationLinkConnected)
        return;
    Station->Link = StationLinkIdle;
    Station->PortOpen = Station->PairwiseKey = false;
    LinkStatus(Station, false);
    WDI_INDICATION_DISASSOCIATION_PARAMETERS Indication = {0};
    MacCopy(&Indication.DisconnectIndicationParameters.MacAddress, Station->Bssid);
    Indication.DisconnectIndicationParameters.DisassociationWABIReason = Status;
    if (Status == WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED) {
        Indication.Optional.DeauthFrame_IsPresent = 1;
        Indication.DeauthFrame = FrameBody(Frame, Bytes);
    } else if (Status == WDI_ASSOC_STATUS_PEER_DISASSOCIATED) {
        Indication.Optional.DisassociationFrame_IsPresent = 1;
        Indication.DisassociationFrame = FrameBody(Frame, Bytes);
    }
    UINT8 *Message = NULL;
    ULONG Length = 0;
    if (GenerateWdiIndicationDisassociationFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                  &Length, &Message) == NDIS_STATUS_SUCCESS)
        Announce(Station, WDI_INDICATION_DISASSOCIATION, Message, Length);
    FreeGenerated(Message);
    Station->Diag->LastReasonCode = Reason;
    ++Station->Diag->Disconnects;
    Station->Diag->Connected = 0;
    Station->Os->Record(Station->Os->Context);
}

static void Disconnected(void *Context, uint16_t Reason, bool Local, const uint8_t *Frame, uint16_t Bytes)
{
    LinkEnded(Context, Local ? WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST :
                       !Frame ? WDI_ASSOC_STATUS_DISASSOCIATE_NOT_VISIBLE :
                       (Frame[0] & 0xf0) == 0xc0 ? WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED :
                                                  WDI_ASSOC_STATUS_PEER_DISASSOCIATED, Reason, Frame, Bytes);
}

static void TransmitDone(void *Context, uint32_t Cookie, MTK_WLAN_STATUS Status)
{
    STATION *Station = Context;
    (void)Cookie;
    if (Status != MtkWlanOk)
        ++Station->Diag->TxErrors;
}

/* MSDN NDIS_STATUS_WDI_INDICATION_LINK_STATE_CHANGE: on a new link speed and
 * when the quality moved by more than 5, in low latency mode by more than 1. */
static void LinkQuality(void *Context, int8_t Rssi, uint32_t Speed)
{
    STATION *Station = Context;
    const uint8_t Current = Quality(Rssi), Previous = Station->LinkQuality;
    const bool NewSpeed = Speed != Station->TxRateKbps;
    if (Station->Link != StationLinkConnected ||
        (!NewSpeed && (Current > Previous ? Current - Previous : Previous - Current) <=
                      (Station->ConnectionQuality == WDI_CONNECTION_QUALITY_LOW_LATENCY ? 1 : 5)))
        return;
    Station->LinkQuality = Current;
    Station->TxRateKbps = Speed;
    if (NewSpeed)
        LinkStatus(Station, true);
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS Indication = {0};
    MacCopy(&Indication.LinkStateChangeParameters.PeerMACAddress, Station->Bssid);
    Indication.LinkStateChangeParameters.LinkQuality = Current;
    Indication.LinkStateChangeParameters.TxLinkSpeed = Speed;
    Indication.LinkStateChangeParameters.RxLinkSpeed = Speed;
    ULONG Length = 0;
    UINT8 *Message = NULL;
    if (GenerateWdiIndicationLinkStateChangeFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                   &Length, &Message) == NDIS_STATUS_SUCCESS)
        Announce(Station, WDI_INDICATION_LINK_STATE_CHANGE, Message, Length);
    FreeGenerated(Message);
}

static void Receive(void *Context, const uint8_t *Frame, uint32_t Bytes, uint32_t Flags)
{
    STATION *Station = Context;
    if (Station->Link != StationLinkConnected ||
        (!(Flags & MTK_WLAN_RX_EAPOL) &&
         (!Station->PortOpen || (Station->Secured && (Flags & MTK_WLAN_RX_UNPROTECTED))))) {
        ++Station->Diag->RxDrops;
        return;
    }
    const uint8_t Tid = (Flags & MTK_WLAN_RX_QOS) ?
        (uint8_t)((Flags & MTK_WLAN_TID_MASK) >> MTK_WLAN_TID_SHIFT) : DATA_FRAME_NO_TID;
    uint32_t Capacity = 0;
    uint8_t *Slot = Station->Os->ReserveReceive(Station->Os->Context, &Capacity);
    uint32_t Size = Slot ? DataFrameTo80211(Frame, Bytes, Station->Bssid, Tid, Slot, Capacity) : 0;
    if (!Size) {
        ++Station->Diag->RxDrops;
        return;
    }
    Station->Os->CommitReceive(Station->Os->Context, Size);
    ++Station->Diag->RxPackets;
    Station->GroupReceived += Frame[0] & 1U;
}

static bool ReceiveFull(void *Context)
{
    const STATION_OS *Os = ((STATION *)Context)->Os;
    return Os->ReceiveFull(Os->Context);
}

static void Fault(void *Context, MTK_WLAN_STATUS Status, uint32_t Stage, uint32_t Detail)
{
    STATION *Station = Context;
    Station->Faulted = true;
    Station->Diag->CoreStage = Stage;
    Station->Diag->FaultStage = Stage;
    Station->Diag->FaultStatus = (uint32_t)Status;
    Station->Diag->FaultDetail = Detail;
    ++Station->Diag->Faults;
    Station->Os->Fault(Station->Os->Context);
}

void StationSetWdiVersion(uint32_t Version)
{
    TlvContext.PeerVersion = Version;
}

void StationInit(STATION *Station, const STATION_OS *Os, MTK_WLAN_DIAG *Diag)
{
    memset(Station, 0, sizeof(*Station));
    Station->Os = Os;
    Station->Diag = Diag;
    Station->RadioOn = true;
    Station->ConnectionQuality = WDI_CONNECTION_QUALITY_AUTO_POWER_SAVE;
    Station->Filter = MTK_WLAN_FILTER_ALL_MULTICAST | MTK_WLAN_FILTER_BROADCAST;
    Station->Events = (MTK_WLAN_EVENTS){
        .Context = Station, .BssReport = BssReport, .ScanComplete = ScanDone,
        .AuthenticationReceived = AuthRx, .AssociationComplete = Association, .Disconnected = Disconnected,
        .Receive = Receive, .ReceiveFull = ReceiveFull, .TransmitComplete = TransmitDone,
        .LinkQuality = LinkQuality, .Fault = Fault,
    };
}

const MTK_WLAN_EVENTS *StationEvents(STATION *Station)
{
    return &Station->Events;
}

/* Gen4M's MAX_PSP is its lowest connected idle profile. Every other
 * WiFiCx quality hint explicitly asks for a latency/throughput or no-PS mode. */
static MTK_WLAN_POWER_MODE PowerMode(const STATION *Station)
{
    return Station->ConnectionQuality == WDI_CONNECTION_QUALITY_AUTO_POWER_SAVE ? MtkWlanPowerSaveMax :
                                                                                  MtkWlanPowerActive;
}

/* A list the firmware cannot hold becomes all multicast. */
static MTK_WLAN_STATUS ApplyFilter(STATION *Station)
{
    const bool Full = Station->MulticastCount > MTK_WLAN_MAX_MULTICAST;
    uint32_t Filter = Station->Filter;
    if (Full && (Filter & MTK_WLAN_FILTER_MULTICAST))
        Filter |= MTK_WLAN_FILTER_ALL_MULTICAST;
    MTK_WLAN_STATUS Status = MtkWlanSetReceiveFilter(Station->Core, Filter);
    if (Status == MtkWlanOk)
        Status = MtkWlanSetMulticastList(Station->Core, Station->Multicast[0], Full ? 0 : Station->MulticastCount);
    return Status;
}

void StationStarted(STATION *Station, MTK_WLAN_CORE *Core, const MTK_WLAN_CAPABILITIES *Caps,
                    const uint8_t *Address)
{
    Station->Core = Core;
    Station->Caps = *Caps;
    Station->Running = true;
    Station->Faulted = false;
    Station->Link = StationLinkIdle;
    Station->StartUs = NowUs(Station);
    memset(Station->BssCache, 0, sizeof(Station->BssCache));
    Station->BssCacheNext = 0;
    Station->Diag->RadioOn = Station->RadioOn;
    if (Station->AddressSet)
        (void)MtkWlanSetAddress(Core, Station->Address);
    else
        MacCopy(Station->Address, Address);
    (void)MtkWlanSetRadio(Core, Station->RadioOn);
    (void)MtkWlanSetPowerMode(Core, PowerMode(Station));
    (void)ApplyFilter(Station);
}

void StationStopped(STATION *Station)
{
    if (!Station->Running)
        return;
    Station->Running = false;
    FlushBss(Station);
    CompleteTask(Station, &Station->Scan, STATUS_REQUEST_ABORTED);
    CompleteTask(Station, &Station->Connect, STATUS_REQUEST_ABORTED);
    LinkEnded(Station, WDI_ASSOC_STATUS_DISASSOCIATE_BY_DEVICE_RESET, 3, NULL, 0);
    CompleteTask(Station, &Station->Leave, STATUS_REQUEST_ABORTED);
    Station->Core = NULL;
    Station->Link = StationLinkIdle;
    Station->ConnectScanActive = false;
    Station->TryNextCandidate = Station->ScanDue = Station->CancelConnect = false;
    Station->Sae = Station->SaePending = Station->PmkidAttempt = Station->HavePreviousBssid = false;
    Station->SaeDueUs = 0;
    Station->PortOpen = Station->PairwiseKey = false;
    if (Station->TxBlocked) {           /* the queue drops what it still holds */
        Station->TxBlocked = false;
        Station->Os->TransmitReady(Station->Os->Context);
    }
}

bool StationFaulted(const STATION *Station)
{
    return Station->Faulted;
}

void StationSetPort(STATION *Station, uint16_t PortId)
{
    Station->PortId = PortId;
}

MTK_WLAN_STATUS StationTransmit(STATION *Station, const uint8_t *Frame, uint32_t Bytes,
                                uint8_t ExemptionAction, uint8_t WmmInfo, uint32_t Cookie)
{
    if (!Station->Running || Station->Link != StationLinkConnected)
        return MtkWlanOk;
    uint16_t EtherType = 0;
    uint32_t Converted = DataFrameTo8023(Frame, Bytes, Station->Frame, sizeof(Station->Frame), &EtherType);
    const bool Exempt = EtherType == DATA_FRAME_ETHERTYPE_EAPOL || ExemptionAction == DOT11_EXEMPT_ALWAYS ||
                        (ExemptionAction == DOT11_EXEMPT_ON_KEY_MAPPING_KEY_UNAVAILABLE && !Station->PairwiseKey);
    if (!Converted || (!Station->PortOpen && !Exempt)) {
        ++Station->Diag->TxDrops;
        return MtkWlanOk;
    }
    const uint8_t Tid = EtherType == DATA_FRAME_ETHERTYPE_EAPOL || WmmInfo > 7 ? 0 : WmmInfo;
    MTK_WLAN_STATUS Status = MtkWlanTransmit(Station->Core, Station->Frame, Converted,
                                             (Exempt ? MTK_WLAN_TX_EXEMPT : 0) |
                                             ((uint32_t)Tid << MTK_WLAN_TID_SHIFT), Cookie);
    if (Status == MtkWlanBusy) {
        Station->TxBlocked = true;
        return Status;
    }
    if (Status == MtkWlanOk) {
        ++Station->Diag->TxPackets;
        Station->GroupSent += Station->Frame[0] & 1U;
    } else {
        ++Station->Diag->TxDrops;
    }
    return MtkWlanOk;
}

static void RadioStatus(STATION *Station)
{
    WDI_INDICATION_RADIO_STATUS_PARAMETERS Indication = {0};
    Indication.RadioState.HardwareState = 1;
    Indication.RadioState.SoftwareState = Station->RadioOn;
    UINT8 *Message = NULL;
    ULONG Length = 0;
    if (GenerateWdiIndicationRadioStatusFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                &Length, &Message) == NDIS_STATUS_SUCCESS)
        Announce(Station, WDI_INDICATION_RADIO_STATUS, Message, Length);
    FreeGenerated(Message);
}

/* The core ends the scan before it returns. */
static void EndScan(STATION *Station)
{
    (void)MtkWlanScanAbort(Station->Core);
    Station->ScanDue = false;
    CompleteTask(Station, &Station->Scan, STATUS_REQUEST_ABORTED);
}

/* Ends the connect task with its join. A link ends later, with Disconnected. */
static void EndLink(STATION *Station, uint16_t Reason, uint32_t Status)
{
    Station->CancelConnect = true;
    Station->TryNextCandidate = false;
    if (Station->ConnectScanActive) {
        Station->ConnectScanActive = false;
        (void)MtkWlanScanAbort(Station->Core);
    }
    (void)MtkWlanDisconnect(Station->Core, Reason);
    Station->Sae = Station->SaePending = false;
    Station->SaeDueUs = 0;
    CompleteTask(Station, &Station->Connect, Status);
}

static int32_t ScanCommand(STATION *Station, STATION_TASK Task, const uint8_t *Input, uint32_t Bytes)
{
    if (Station->Scan.Active || Station->Connect.Active)
        return STATUS_DEVICE_BUSY;
    if (!Station->RadioOn)
        return STATUS_DEVICE_NOT_READY;
    WDI_SCAN_PARAMETERS Scan = {0};
    NDIS_STATUS Status = ParseWdiTaskScanToIhv(Bytes, Input, &TlvContext, &Scan);
    if (Status == NDIS_STATUS_SUCCESS && !ConvertScan(Station, &Scan, &Station->ScanRequest))
        Status = NDIS_STATUS_INVALID_DATA;
    if (Status == NDIS_STATUS_SUCCESS) {
        Station->Scan = Task;
        Station->ScanRepeats = Scan.ScanModeParameters.ScanRepeatCount;
        Station->ScanDue = true;
        ++Station->Diag->Scans;
    }
    CleanupParsedWdiTaskScanToIhv(&Scan);
    return Status;
}

static int32_t ConnectCommand(STATION *Station, STATION_TASK Task, const uint8_t *Input, uint32_t Bytes)
{
    ConnectRecord(Station, StationConnectStageRequest, STATUS_PENDING, 0);
    if (Station->Connect.Active) {
        ConnectRecord(Station, StationConnectStageRequestRejected, STATUS_DEVICE_BUSY, 0);
        return STATUS_DEVICE_BUSY;
    }
    if (!Station->RadioOn) {
        ConnectRecord(Station, StationConnectStageRequestRejected, STATUS_DEVICE_NOT_READY, 0);
        return STATUS_DEVICE_NOT_READY;
    }
    WDI_TASK_CONNECT_PARAMETERS Parameters = {0};
    NDIS_STATUS Status;
    if (Task.MessageId == WDI_TASK_ROAM) {
        WDI_TASK_ROAM_PARAMETERS Roam = {0};
        Status = ParseWdiTaskRoamToIhv(Bytes, Input, &TlvContext, &Roam);
        if (Status == NDIS_STATUS_SUCCESS) {
            Parameters.ConnectParameters = Roam.ConnectParameters;
            Parameters.PreferredBSSEntryList = Roam.PreferredBSSEntryList;
            if (!CandidateList(Station, &Parameters))
                Status = NDIS_STATUS_NOT_SUPPORTED;
        }
        CleanupParsedWdiTaskRoamToIhv(&Roam);
    } else {
        Status = ParseWdiTaskConnectToIhv(Bytes, Input, &TlvContext, &Parameters);
        if (Status == NDIS_STATUS_SUCCESS && !CandidateList(Station, &Parameters))
            Status = NDIS_STATUS_NOT_SUPPORTED;
        CleanupParsedWdiTaskConnectToIhv(&Parameters);
    }
    if (Status != NDIS_STATUS_SUCCESS) {
        if (Station->ConnectRecordStage == StationConnectStageRequest)
            ConnectRecord(Station, StationConnectStageRequestRejected, Status, Station->CandidateCount);
        else {
            Station->ConnectRecordStatus = (uint32_t)Status;
            Station->ConnectRecordCandidates = Station->CandidateCount;
        }
        return Status;
    }
    Station->HavePreviousBssid = Station->Link == StationLinkConnected;
    if (Station->HavePreviousBssid) {
        MacCopy(Station->PreviousBssid, Station->Bssid);
        (void)MtkWlanDisconnect(Station->Core, 3);
    }
    EndScan(Station);
    Station->Connect = Task;
    ConnectRecord(Station, StationConnectStageCandidateList, STATUS_SUCCESS, Station->CandidateCount);
    Station->CancelConnect = false;
    Station->TryNextCandidate = true;
    Station->ConnectDeadlineUs = NowUs(Station) + CONNECT_US;
    return STATUS_SUCCESS;
}

static int32_t AbortCommand(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_TASK_ABORT_PARAMETERS Abort = {0};
    NDIS_STATUS Status = ParseWdiAbortTaskToIhv(Bytes, Input, &TlvContext, &Abort);
    if (Status == NDIS_STATUS_SUCCESS) {
        const WDI_CANCEL_PARAMETERS_STRUCT *Cancel = &Abort.CancelParameters;
        if (Station->Scan.Active && Cancel->OriginalPortId == Station->Scan.PortId &&
            Cancel->OriginalTransactionId == Station->Scan.TransactionId)
            EndScan(Station);
        else if (Station->Connect.Active && Cancel->OriginalPortId == Station->Connect.PortId &&
                 Cancel->OriginalTransactionId == Station->Connect.TransactionId)
            EndLink(Station, 3, STATUS_REQUEST_ABORTED);
    }
    CleanupParsedWdiAbortTaskToIhv(&Abort);
    return Status;
}

static bool KeyType(WDI_CIPHER_KEY_TYPE Type, MTK_WLAN_KEY_TYPE *Out)
{
    switch (Type) {
    case WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY: *Out = MtkWlanKeyPairwise; return true;
    case WDI_CIPHER_KEY_TYPE_GROUP_KEY: *Out = MtkWlanKeyGroup; return true;
    case WDI_CIPHER_KEY_TYPE_IGTK: *Out = MtkWlanKeyIgtk; return true;
    default: return false;
    }
}

static int32_t AddKeys(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS Keys = {0};
    NDIS_STATUS Status = ParseWdiSetAddCipherKeysToIhv(Bytes, Input, &TlvContext, &Keys);
    for (uint32_t Index = 0; Status == NDIS_STATUS_SUCCESS && Index < Keys.SetCipherKey.ElementCount; ++Index) {
        const WDI_SET_ADD_CIPHER_KEYS_CONTAINER *Entry = &Keys.SetCipherKey.pElements[Index];
        MTK_WLAN_KEY Key = {0};
        Key.Cipher = StationCipher(Entry->CipherKeyTypeInfo.CipherAlgorithm);
        if (!KeyType(Entry->CipherKeyTypeInfo.KeyType, &Key.Type) ||
            Entry->CipherKeyID.CipherKeyID > UINT8_MAX || !Key.Cipher) {
            Status = NDIS_STATUS_NOT_SUPPORTED;
            break;
        }
        Key.Index = (uint8_t)Entry->CipherKeyID.CipherKeyID;
        MacCopy(Key.Peer, Entry->Optional.PeerMacAddress_IsPresent ?
                 (const uint8_t *)&Entry->PeerMacAddress : Station->Bssid);
        const WDI_PRIVATE_BYTE_BLOB *Material = Key.Cipher == MTK_WLAN_CIPHER_CCMP ? &Entry->CCMPKey :
                                                 Key.Cipher == MTK_WLAN_CIPHER_GCMP ? &Entry->GCMPKey : &Entry->BIPKey;
        if (Material->ElementCount != 16) {
            Status = NDIS_STATUS_INVALID_LENGTH;
            break;
        }
        Key.KeyBytes = (uint8_t)Material->ElementCount;
        memcpy(Key.Key, Material->pElements, Key.KeyBytes);
        Status = (NDIS_STATUS)StatusOf(MtkWlanSetKey(Station->Core, &Key));
        RtlSecureZeroMemory(Key.Key, sizeof(Key.Key));
        RtlSecureZeroMemory(Material->pElements, Material->ElementCount);
        if (Status == NDIS_STATUS_SUCCESS) {
            if (Key.Type == MtkWlanKeyPairwise)
                Station->PairwiseKey = true;
            ++Station->Diag->KeysSet;
        } else {
            ++Station->Diag->KeyFailures;
        }
    }
    CleanupParsedWdiSetAddCipherKeysToIhv(&Keys);
    if (Status == NDIS_STATUS_SUCCESS && Station->PairwiseKey && !Station->PortOpen) {
        Status = (NDIS_STATUS)StatusOf(MtkWlanSetPortOpen(Station->Core, true));
        if (Status == NDIS_STATUS_SUCCESS)
            Station->PortOpen = true;
    }
    return Status;
}

static int32_t DeleteKeys(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS Keys = {0};
    NDIS_STATUS Status = ParseWdiSetDeleteCipherKeysToIhv(Bytes, Input, &TlvContext, &Keys);
    for (uint32_t Index = 0; Status == NDIS_STATUS_SUCCESS && Index < Keys.CipherKeyInfo.ElementCount; ++Index) {
        const WDI_SET_DELETE_CIPHER_KEYS_CONTAINER *Entry = &Keys.CipherKeyInfo.pElements[Index];
        MTK_WLAN_KEY_TYPE Type;
        if (!KeyType(Entry->CipherKeyTypeInfo.KeyType, &Type) || Entry->CipherKeyID.CipherKeyID > UINT8_MAX) {
            Status = NDIS_STATUS_NOT_SUPPORTED;
            break;
        }
        const uint8_t *Peer = Entry->Optional.PeerMacAddress_IsPresent ?
                               (const uint8_t *)&Entry->PeerMacAddress : Station->Bssid;
        Status = (NDIS_STATUS)StatusOf(MtkWlanDeleteKey(Station->Core, Type,
                                   (uint8_t)Entry->CipherKeyID.CipherKeyID, Peer));
        if (Status == NDIS_STATUS_SUCCESS && Type == MtkWlanKeyPairwise)
            Station->PairwiseKey = Station->PortOpen = false;
    }
    CleanupParsedWdiSetDeleteCipherKeysToIhv(&Keys);
    return Status;
}

static bool SaeAppend(STATION *Station, const WDI_BYTE_BLOB *Element)
{
    if (Element->ElementCount > sizeof(Station->SaeBody) - Station->SaeBytes)
        return false;
    if (Element->ElementCount)
        memcpy(Station->SaeBody + Station->SaeBytes, Element->pElements, Element->ElementCount);
    Station->SaeBytes = (uint16_t)(Station->SaeBytes + Element->ElementCount);
    return true;
}

static int32_t SaeCommand(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    if (!Station->Sae)
        return STATUS_DEVICE_NOT_READY;
    WDI_SET_SAE_AUTH_PARAMS_COMMAND Params = {0};
    NDIS_STATUS Status = ParseWdiSetSaeAuthParamsToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == NDIS_STATUS_SUCCESS && !MacMatches(&Params.BssId, Station->Bssid))
        Status = NDIS_STATUS_INVALID_DATA;
    if (Status == NDIS_STATUS_SUCCESS) {
        switch (Params.SAERequestType) {
        case WDI_SAE_REQUEST_TYPE_FAILURE:
            /* Only this BSS failed: Association moves on to the next one. */
            (void)MtkWlanDisconnect(Station->Core, 3);
            break;
        case WDI_SAE_REQUEST_TYPE_SUCCESS:
            Status = (NDIS_STATUS)StatusOf(MtkWlanAssociate(Station->Core));
            break;
        case WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS:
        case WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS:
            if (!Params.Optional.SAECommitParams_IsPresent || Station->SaePending) {
                Status = NDIS_STATUS_INVALID_DATA;
                break;
            }
            Station->SaeBytes = 2;
            WdiPut16(Station->SaeBody, Params.SAECommitParams.FiniteCyclicGroup);
            Station->SaeTransaction = 1;
            Station->SaeSends = 0;
            Station->SaeStatusCode = Params.SAECommitParams.StatusCode;
            if (Params.SAERequestType == WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS &&
                !SaeAppend(Station, &Params.SAECommitParams.AntiCloggingToken)) {
                Status = NDIS_STATUS_INVALID_LENGTH;
                break;
            }
            Station->SaePending = SaeAppend(Station, &Params.SAECommitParams.Scalar) &&
                                 SaeAppend(Station, &Params.SAECommitParams.Element) &&
                                 SaeAppend(Station, &Params.SAECommitParams.RejectedGroups);
            if (Station->SaePending && Params.SAERequestType == WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS)
                Station->SaePending = SaeAppend(Station, &Params.SAECommitParams.AntiCloggingToken);
            if (!Station->SaePending)
                Status = NDIS_STATUS_INVALID_LENGTH;
            break;
        case WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS:
            if (!Params.Optional.SAEConfirmParams_IsPresent || Station->SaePending) {
                Status = NDIS_STATUS_INVALID_DATA;
                break;
            }
            Station->SaeBytes = 2;
            WdiPut16(Station->SaeBody, Params.SAEConfirmParams.SendConfirm);
            Station->SaeTransaction = 2;
            Station->SaeStatusCode = 0;
            Station->SaePending = SaeAppend(Station, &Params.SAEConfirmParams.Confirm);
            if (!Station->SaePending)
                Status = NDIS_STATUS_INVALID_LENGTH;
            break;
        default:
            Status = NDIS_STATUS_NOT_SUPPORTED;
            break;
        }
    }
    CleanupParsedWdiSetSaeAuthParamsToIhv(&Params);
    return Status;
}

static void CompleteCommand(STATION *Station, void *Request, const STATION_TASK *Task,
                             uint8_t *Out, uint32_t Capacity, int32_t Status, uint32_t Bytes)
{
    const bool Fits = Bytes <= Capacity;
    const uint32_t Written = Fits ? Bytes : Capacity < STATION_HEADER_BYTES ? 0 : STATION_HEADER_BYTES;
    if (!Fits)
        Status = NDIS_STATUS_BUFFER_OVERFLOW;
    if (Written)
        Header(Out, Task, (uint32_t)Status);
    Station->Os->Complete(Station->Os->Context, Request, Status, Written, Fits ? 0 : Bytes);
}

static int32_t SetAddress(STATION *Station, const void *Address)
{
    const MTK_WLAN_STATUS Status = MtkWlanSetAddress(Station->Core, Address);
    if (Status == MtkWlanOk) {
        MacCopy(Station->Address, Address);
        Station->AddressSet = true;
    }
    return StatusOf(Status);
}

static int32_t DisconnectCommand(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_TASK_DISCONNECT_PARAMETERS Params = {0};
    const int32_t Status = ParseWdiTaskDisconnectToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == STATUS_SUCCESS)
        EndLink(Station, Params.DisconnectParameters.Disassociation80211Reason, STATUS_REQUEST_ABORTED);
    CleanupParsedWdiTaskDisconnectToIhv(&Params);
    return Status;
}

static int32_t RadioCommand(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_SET_RADIO_STATE_PARAMETERS Params = {0};
    const int32_t Status = ParseWdiTaskSetRadioStateToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == STATUS_SUCCESS) {
        Station->RadioOn = Station->Diag->RadioOn = Params.SoftwareRadioState != 0;
        if (!Station->RadioOn) {
            EndScan(Station);
            EndLink(Station, 3, STATUS_REQUEST_ABORTED);
        }
    }
    CleanupParsedWdiTaskSetRadioStateToIhv(&Params);
    return Status;
}

/* MSDN OID_WDI_TASK_DOT11_RESET: initial MAC state, default MIB (an empty
 * group address list) if asked for, and the given MAC address. */
static int32_t ResetCommand(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_TASK_DOT11_RESET_PARAMETERS Params = {0};
    int32_t Status = ParseWdiTaskDot11ResetToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == STATUS_SUCCESS && Params.Optional.ResetMACAddress_IsPresent &&
        (((const uint8_t *)&Params.ResetMACAddress)[0] & 1))
        Status = NDIS_STATUS_INVALID_DATA;
    if (Status == STATUS_SUCCESS) {
        EndScan(Station);
        EndLink(Station, 3, STATUS_REQUEST_ABORTED);
        if (Params.Dot11ResetParameters.SetDefaultMIB)
            Station->MulticastCount = 0;
        if (Params.Optional.ResetMACAddress_IsPresent) {
            MacCopy(Station->Address, (const uint8_t *)&Params.ResetMACAddress);
            Station->AddressSet = true;
        }
    }
    CleanupParsedWdiTaskDot11ResetToIhv(&Params);
    return Status;
}

/* MSDN: these tasks complete after the disconnect. */
static void FinishLeave(STATION *Station)
{
    const uint16_t Id = Station->Leave.MessageId;
    MTK_WLAN_STATUS Status = Id == WDI_TASK_SET_RADIO_STATE ? MtkWlanSetRadio(Station->Core, Station->RadioOn) :
                                                              MtkWlanDisconnect(Station->Core, 3);
    if (Status == MtkWlanPending)
        return;
    if (Id == WDI_TASK_SET_RADIO_STATE)
        RadioStatus(Station);
    if (Id == WDI_TASK_DOT11_RESET && Status == MtkWlanOk)
        Status = MtkWlanSetAddress(Station->Core, Station->Address);
    if (Id == WDI_TASK_DOT11_RESET && Status == MtkWlanOk)
        Status = ApplyFilter(Station);
    CompleteTask(Station, &Station->Leave, (uint32_t)StatusOf(Status));
}

static int32_t SetFilter(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_SET_RECEIVE_PACKET_FILTER_PARAMETERS Params = {0};
    int32_t Status = ParseWdiSetReceivePacketFilterToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == STATUS_SUCCESS) {
        Station->Filter = Params.PacketFilterType & MTK_WLAN_FILTER_SUPPORTED;     /* WDI_PACKET_FILTER_* bits */
        Status = StatusOf(ApplyFilter(Station));
    }
    CleanupParsedWdiSetReceivePacketFilterToIhv(&Params);
    return Status;
}

static int32_t SetMulticast(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_SET_MULTICAST_LIST_PARAMETERS Params = {0};
    int32_t Status = ParseWdiSetMulticastListToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == STATUS_SUCCESS) {
        Station->MulticastCount = Params.Optional.MulticastList_IsPresent ? Params.MulticastList.ElementCount : 0;
        if (Station->MulticastCount && Station->MulticastCount <= MTK_WLAN_MAX_MULTICAST)
            memcpy(Station->Multicast, Params.MulticastList.pElements, Station->MulticastCount * MTK_WLAN_ETH_ALEN);
        Status = StatusOf(ApplyFilter(Station));
    }
    CleanupParsedWdiSetMulticastListToIhv(&Params);
    return Status;
}

static int32_t SetConnectionQuality(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_SET_CONNECTION_QUALITY_PARAMETERS Params = {0};
    int32_t Status = ParseWdiSetConnectionQualityToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == STATUS_SUCCESS) {
        Station->ConnectionQuality = (uint32_t)Params.Quality;
        Status = StatusOf(MtkWlanSetPowerMode(Station->Core, PowerMode(Station)));
    }
    CleanupParsedWdiSetConnectionQualityToIhv(&Params);
    return Status;
}

static void Answer(STATION *Station, void *Request, const STATION_TASK *Task, uint8_t *Buffer, uint32_t Capacity,
                   int32_t Status, UINT8 *Reply, uint32_t Length)
{
    if (Status != STATUS_SUCCESS)
        Length = STATION_HEADER_BYTES;
    else if (Length <= Capacity)
        memcpy(Buffer, Reply, Length);
    CompleteCommand(Station, Request, Task, Buffer, Capacity, Status, Length);
    FreeGenerated(Reply);
}

static void GetStatistics(STATION *Station, void *Request, const STATION_TASK *Task, uint8_t *Buffer, uint32_t Capacity)
{
    WDI_MAC_STATISTICS_CONTAINER Mac = {0};
    WDI_PHY_STATISTICS_CONTAINER Phy = {0};
    WDI_GET_STATISTICS_PARAMETERS Statistics = {0};
    MacCopy(&Mac.MACAddress, Station->Link == StationLinkConnected ? Station->Bssid : Broadcast);
    Mac.TransmittedFrameCount = Station->Diag->TxPackets;
    Mac.ReceivedFrameCount = Station->Diag->RxPackets;
    Statistics.PeerMACStatistics.ElementCount = 1;
    Statistics.PeerMACStatistics.pElements = &Mac;
    Statistics.PhyStatistics.ElementCount = 1;
    Statistics.PhyStatistics.pElements = &Phy;
    UINT8 *Reply = NULL;
    ULONG Length = 0;
    const int32_t Status = GenerateWdiGetStatisticsFromIhv(&Statistics, STATION_HEADER_BYTES, &TlvContext, &Length, &Reply);
    Answer(Station, Request, Task, Buffer, Capacity, Status, Reply, Length);
}

static void GetAutoPowerSave(STATION *Station, void *Request, const STATION_TASK *Task, uint8_t *Buffer, uint32_t Capacity)
{
    WDI_GET_AUTO_POWER_SAVE_RESULTS Results = {0};
    WDI_GET_AUTO_POWER_SAVE_CONTAINER *Save = &Results.AutoPowerSaveParameters;
    Save->EnableAutoPSM = PowerMode(Station) != MtkWlanPowerActive;
    switch (MtkWlanCurrentPowerMode(Station->Core)) {
    case MtkWlanPowerSaveFast:
        Save->PowerMode = WDI_POWER_SAVE_LEVEL_FAST_PSP;
        break;
    case MtkWlanPowerSaveMax:
        Save->PowerMode = WDI_POWER_SAVE_LEVEL_MAX_PSP;
        break;
    default:
        Save->PowerMode = WDI_POWER_SAVE_LEVEL_NO_POWER_SAVE;
        break;
    }
    Save->BeaconInterval = (uint16_t)(Station->BeaconInterval * 1024U / 1000U);
    Save->ListenInterval = LISTEN_INTERVAL;
    Save->ListenIntervalInDx = 255;                 /* no last low power state */
    Save->Reason = WDI_POWER_MODE_REASON_CODE_NO_CHANGE;
    Save->MillisecondsSinceStart = (NowUs(Station) - Station->StartUs) / 1000U;
    Save->ReceivedMulticastPackets = Station->GroupReceived;
    Save->SentMulticastPackets = Station->GroupSent;
    Save->ReceivedUnicastPackets = Station->Diag->RxPackets - Station->GroupReceived;
    Save->SentUnicastPacket = Station->Diag->TxPackets - Station->GroupSent;
    UINT8 *Reply = NULL;
    ULONG Length = 0;
    const int32_t Status = GenerateWdiGetAutoPowerSaveFromIhv(&Results, STATION_HEADER_BYTES, &TlvContext, &Length, &Reply);
    Answer(Station, Request, Task, Buffer, Capacity, Status, Reply, Length);
}

void StationAdvance(STATION *Station)
{
    if (!Station->Running || Station->Faulted)
        return;
    if (Station->Leave.Active)
        FinishLeave(Station);
    if (Station->ScanDue) {
        const MTK_WLAN_STATUS Status = MtkWlanScan(Station->Core, &Station->ScanRequest);
        Station->ScanDue = Status == MtkWlanBusy;
        if (Status != MtkWlanBusy && Status != MtkWlanPending)
            ScanDone(Station, Status);
    }
    if (Station->TryNextCandidate && Station->Link == StationLinkIdle) {
        const MTK_WLAN_STATUS Status = TryCandidates(Station);
        if (Status != MtkWlanBusy && Status != MtkWlanNotReady) {
            Station->TryNextCandidate = false;
            if (Status != MtkWlanPending)
                CompleteTask(Station, &Station->Connect, (uint32_t)StatusOf(Status));
        }
    }
    if (Station->SaePending) {
        const MTK_WLAN_STATUS Status = MtkWlanSendAuthentication(Station->Core, MTK_WLAN_AUTH_SAE,
            Station->SaeTransaction, Station->SaeStatusCode, Station->SaeBody, Station->SaeBytes);
        if (Status == MtkWlanOk) {
            Station->SaePending = false;
            Station->SaeDueUs = NowUs(Station) + SAE_RESPONSE_US;
            ++Station->SaeSends;
            ++Station->Diag->SaeSent;
        } else if (Status != MtkWlanNotReady && Status != MtkWlanBusy) {
            EndLink(Station, 3, (uint32_t)StatusOf(Status));
        }
    }
    if (Station->TxBlocked && (Station->Link != StationLinkConnected || MtkWlanTransmitSlots(Station->Core))) {
        Station->TxBlocked = false;
        Station->Os->TransmitReady(Station->Os->Context);
    }
}

void StationCommand(STATION *Station, void *Request, uint16_t MessageId, uint8_t *Buffer,
                    uint32_t InBytes, uint32_t OutBytes)
{
    const bool ConnectRequest = MessageId == WDI_TASK_CONNECT || MessageId == WDI_TASK_ROAM;
    if (ConnectRequest)
        ConnectRecord(Station, StationConnectStageRequest, STATUS_PENDING, 0);
    if (!Buffer || InBytes < STATION_HEADER_BYTES) {
        if (ConnectRequest) {
            ConnectRecord(Station, StationConnectStageRequestRejected, STATUS_INVALID_PARAMETER, 0);
            Station->Os->Record(Station->Os->Context);
        }
        Station->Os->Complete(Station->Os->Context, Request, STATUS_INVALID_PARAMETER, 0, 0);
        return;
    }
    STATION_TASK Task = TaskFromMessage(MessageId, Buffer);
    const uint8_t *Input = Buffer + STATION_HEADER_BYTES;
    uint32_t Bytes = InBytes - STATION_HEADER_BYTES;
    int32_t Status = STATUS_SUCCESS;
    bool ImmediateTask = false;
    if (OutBytes < STATION_HEADER_BYTES) {
        if (ConnectRequest) {
            ConnectRecord(Station, StationConnectStageRequestRejected, STATUS_BUFFER_TOO_SMALL, 0);
            Station->Os->Record(Station->Os->Context);
        }
        CompleteCommand(Station, Request, &Task, Buffer, OutBytes, STATUS_BUFFER_TOO_SMALL, STATION_HEADER_BYTES);
        return;
    }
    if (!Station->Running || Station->Faulted) {
        if (ConnectRequest) {
            ConnectRecord(Station, StationConnectStageRequestRejected, STATUS_DEVICE_NOT_READY, 0);
            Station->Os->Record(Station->Os->Context);
        }
        CompleteCommand(Station, Request, &Task, Buffer, OutBytes, STATUS_DEVICE_NOT_READY, STATION_HEADER_BYTES);
        return;
    }

    switch (MessageId) {
    case WDI_TASK_OPEN:
    case WDI_TASK_CLOSE:
    case WDI_TASK_SET_READY_TO_RECEIVE_INDICATIONS:
        ImmediateTask = true;
        break;
    case WDI_TASK_SCAN:
        Status = ScanCommand(Station, Task, Input, Bytes);
        break;
    case WDI_TASK_CONNECT:
    case WDI_TASK_ROAM:
        Status = ConnectCommand(Station, Task, Input, Bytes);
        break;
    case WDI_TASK_DISCONNECT:
    case WDI_TASK_DOT11_RESET:
    case WDI_TASK_SET_RADIO_STATE:
        Status = Station->Leave.Active ? STATUS_DEVICE_BUSY :
                 MessageId == WDI_TASK_DISCONNECT ? DisconnectCommand(Station, Input, Bytes) :
                 MessageId == WDI_TASK_DOT11_RESET ? ResetCommand(Station, Input, Bytes) :
                                                     RadioCommand(Station, Input, Bytes);
        if (Status == STATUS_SUCCESS)
            Station->Leave = Task;
        break;
    case WDI_ABORT_TASK:
        Status = AbortCommand(Station, Input, Bytes);
        break;
    case WDI_SET_ADD_CIPHER_KEYS:
        Status = AddKeys(Station, Input, Bytes);
        break;
    case WDI_SET_DELETE_CIPHER_KEYS:
        Status = DeleteKeys(Station, Input, Bytes);
        break;
    case WDI_SET_DEFAULT_KEY_ID:
        // Traffic from a station is protected with the pairwise key; the
        // default multicast key ID is chosen by the AP.
        break;
    case WDI_SET_SAE_AUTH_PARAMS:
        Status = SaeCommand(Station, Input, Bytes);
        break;
    case WDI_SET_RECEIVE_PACKET_FILTER:
        Status = SetFilter(Station, Input, Bytes);
        break;
    case WDI_SET_MULTICAST_LIST:
        Status = SetMulticast(Station, Input, Bytes);
        break;
    case WDI_SET_CONNECTION_QUALITY:
        Status = SetConnectionQuality(Station, Input, Bytes);
        break;
    case WDI_SET_FLUSH_BSS_ENTRY:
        memset(Station->BssCache, 0, sizeof(Station->BssCache));
        Station->BssCacheNext = 0;
        break;
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
        // Receive admits EAPOL and nothing else unprotected on a secured link.
    case WDI_SET_OPERATION_MODE:
        // The port is a station only.
        break;
    case WDI_GET_STATISTICS:
        GetStatistics(Station, Request, &Task, Buffer, OutBytes);
        return;
    case WDI_GET_AUTO_POWER_SAVE:
        GetAutoPowerSave(Station, Request, &Task, Buffer, OutBytes);
        return;
    case WDI_SET_ADAPTER_CONFIGURATION: {
        WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS Params = {0};
        Status = ParseWdiSetAdapterConfigurationToIhv(Bytes, Input, &TlvContext, &Params);
        if (Status == STATUS_SUCCESS && Params.Optional.MacAddress_IsPresent)
            Status = SetAddress(Station, &Params.MacAddress);
        CleanupParsedWdiSetAdapterConfigurationToIhv(&Params);
        break;
    }
    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    CompleteCommand(Station, Request, &Task, Buffer, OutBytes, Status, STATION_HEADER_BYTES);
    if (ImmediateTask)
        CompleteTask(Station, &Task, STATUS_SUCCESS);
    StationAdvance(Station);
    if (ConnectRequest)
        Station->Os->Record(Station->Os->Context);
}

uint64_t StationNextTickDueUs(const STATION *Station)
{
    if (!Station || !Station->Running || Station->Faulted)
        return 0;
    const uint64_t Now = NowUs(Station);
    uint64_t Next = 0;
    if (Station->BssBatchBytes && Station->ScanFlushUs &&
        (!Next || Station->ScanFlushUs < Next))
        Next = Station->ScanFlushUs;
    if (Station->Connect.Active && Station->ConnectDeadlineUs &&
        (!Next || Station->ConnectDeadlineUs < Next))
        Next = Station->ConnectDeadlineUs;
    if (Station->SaeDueUs && (!Next || Station->SaeDueUs < Next))
        Next = Station->SaeDueUs;
    /* These requests can be waiting for a command or TX slot that has not
     * generated a completion yet. Retain the stock retry cadence only while
     * that active work is pending. */
    if (Station->ScanDue || Station->TryNextCandidate || Station->CancelConnect || Station->SaePending) {
        const uint64_t Retry = Now + UINT64_C(100000);
        if (!Next || Retry < Next)
            Next = Retry;
    }
    return Next;
}

void StationTick(STATION *Station)
{
    if (!Station->Running || Station->Faulted)
        return;
    const uint64_t Now = NowUs(Station);
    if (Station->BssBatchBytes && Now >= Station->ScanFlushUs)
        FlushBss(Station);
    if (Station->Connect.Active && Now >= Station->ConnectDeadlineUs)
        EndLink(Station, 3, STATUS_IO_TIMEOUT);
    if (Station->SaeDueUs && Now >= Station->SaeDueUs) {
        /* Resends are the driver's (WPA3-SAE authentication): the same commit
         * again, or a confirm the OS makes anew. */
        Station->SaeDueUs = 0;
        if (Station->SaeTransaction == 1)
            Station->SaePending = Station->SaeSends < SAE_SENDS;
        else
            SaeReport(Station, WDI_SAE_INDICATION_TYPE_CONFIRM_REQUEST_RESEND_REQUEST, NULL, 0);
    }
    StationAdvance(Station);
}
