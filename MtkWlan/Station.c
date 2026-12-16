/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Device.h"
#define NDIS630 1
#include <ndis.h>
#include <dot11wificxtypes.hpp>
#include <TlvGeneratorParser.hpp>

#include "Station.h"
#include "DataFrame.h"
#include "WdiTlv.h"

static const TLV_CONTEXT TlvContext = {0, WDI_VERSION_LATEST};
static const uint8_t Broadcast[6] = {255, 255, 255, 255, 255, 255};

static void MacCopy(void *Out, const uint8_t *In)
{
    memcpy(Out, In, MTK_WLAN_ETH_ALEN);
}

static bool MacMatches(const void *A, const void *B)
{
    return !memcmp(A, B, MTK_WLAN_ETH_ALEN);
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

static uint16_t CompleteId(uint16_t Command)
{
    switch (Command) {
    case WDI_TASK_SCAN: return WDI_INDICATION_SCAN_COMPLETE;
    case WDI_TASK_CONNECT: return WDI_INDICATION_CONNECT_COMPLETE;
    case WDI_TASK_ROAM: return WDI_INDICATION_ROAM_COMPLETE;
    case WDI_TASK_DISCONNECT: return WDI_INDICATION_DISCONNECT_COMPLETE;
    case WDI_TASK_DOT11_RESET: return WDI_INDICATION_DOT11_RESET_COMPLETE;
    case WDI_TASK_SET_RADIO_STATE: return WDI_INDICATION_SET_RADIO_STATE_COMPLETE;
    case WDI_TASK_OPEN: return WDI_INDICATION_OPEN_COMPLETE;
    case WDI_TASK_CLOSE: return WDI_INDICATION_CLOSE_COMPLETE;
    case WDI_TASK_SET_READY_TO_RECEIVE_INDICATIONS: return WDI_INDICATION_SET_READY_TO_RECEIVE_INDICATIONS_COMPLETE;
    default: return 0;
    }
}

static void CompleteTask(STATION *Station, STATION_TASK *Task, uint32_t Status)
{
    if (!Task->Active)
        return;
    const uint16_t Id = CompleteId(Task->MessageId);
    uint8_t HeaderBytes[STATION_HEADER_BYTES];
    Task->Active = false;
    if (Id)
        Send(Station, Task, Id, Status, HeaderBytes, sizeof(HeaderBytes));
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
        const STATION_TASK Port = {.PortId = Station->PortId};
        memcpy(Station->Message + STATION_HEADER_BYTES, Station->BssBatch, Station->BssBatchBytes);
        Send(Station, &Port, WDI_INDICATION_BSS_ENTRY_LIST, STATUS_SUCCESS, Station->Message,
             STATION_HEADER_BYTES + Station->BssBatchBytes);
    }
    Station->BssBatchBytes = Station->BssBatchCount = 0;
    Station->ScanFlushUs = 0;
}

static void BssReport(void *Context, const MTK_WLAN_BSS_REPORT *Report)
{
    STATION *Station = Context;
    if (!Station->Scan.Active || Report->FrameBytes < 36 || Report->FrameBytes > STATION_MAX_BSS_FRAME)
        return;
    WDI_BSS_ENTRY_CONTAINER Entry = {0};
    MacCopy(&Entry.BSSID, Report->Bssid);
    Entry.ChannelInfo.ChannelNumber = Report->Channel.Number;
    Entry.ChannelInfo.BandId = BandId(Report->Channel);
    Entry.SignalInfo.RSSI = Report->RssiDbm;
    Entry.SignalInfo.LinkQuality = Quality(Report->RssiDbm);
    WDI_BYTE_BLOB *Frame;
    if (Report->ProbeResponse) {
        Entry.Optional.ProbeResponseFrame_IsPresent = 1;
        Frame = &Entry.ProbeResponseFrame;
    } else {
        Entry.Optional.BeaconFrame_IsPresent = 1;
        Frame = &Entry.BeaconFrame;
    }
    Frame->ElementCount = Report->FrameBytes - 24U;
    Frame->pElements = (uint8_t *)(uintptr_t)(Report->Frame + 24);
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS Message = {0};
    Message.Optional.DeviceDescriptor_IsPresent = 1;
    Message.DeviceDescriptor.ElementCount = 1;
    Message.DeviceDescriptor.pElements = &Entry;
    ULONG Length = 0;
    UINT8 *Blob = NULL;
    NDIS_STATUS Status = GenerateWdiIndicationBssEntryListFromIhv(&Message, 0, &TlvContext, &Length, &Blob);
    if (Status == NDIS_STATUS_SUCCESS && Length <= sizeof(Station->BssBatch)) {
        if (Length > sizeof(Station->BssBatch) - Station->BssBatchBytes || Station->BssBatchCount == 12)
            FlushBss(Station);
        memcpy(Station->BssBatch + Station->BssBatchBytes, Blob, Length);
        Station->BssBatchBytes += Length;
        ++Station->BssBatchCount;
        if (!Station->ScanFlushUs)
            Station->ScanFlushUs = Station->NowUs + UINT64_C(100000);
    }
    FreeGenerated(Blob);
}

static void ScanDone(void *Context, MTK_WLAN_STATUS Status)
{
    STATION *Station = Context;
    FlushBss(Station);
    if (!Station->Scan.Active)
        return;
    if (!Station->Radio.Active && Status == MtkWlanOk &&
        (Station->ScanRepeats == 0 || Station->ScanRepeats > 1)) {
        if (Station->ScanRepeats)
            --Station->ScanRepeats;
        Station->ScanAgain = true;
        return;
    }
    CompleteTask(Station, &Station->Scan, (uint32_t)StatusOf(Status));
}

static bool ConvertScan(STATION *Station, const WDI_SCAN_PARAMETERS *Input, MTK_WLAN_SCAN_REQUEST *Out)
{
    if (Input->SSIDList.ElementCount > MTK_WLAN_MAX_SCAN_SSIDS ||
        Input->VendorIEs.ElementCount > sizeof(Station->ScanIes))
        return false;
    MacCopy(Out->Bssid, (const uint8_t *)&Input->BSSID);
    Out->Passive = Input->ScanModeParameters.AllowedScanType == WDI_SCAN_TYPE_PASSIVE_ONLY;
    const uint32_t Dwell = Out->Passive ? Input->DwellTime.PassiveChannelDwellTime :
                           Input->DwellTime.ActiveChannelDwellTime;
    Out->DwellMs = Dwell > 100U ? 100U : (uint16_t)Dwell;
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
    if (Settings->HostFIPSModeEnabled || Settings->IsFIPSConnection)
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

static bool CandidateList(STATION *Station, const WDI_TASK_CONNECT_PARAMETERS *Input)
{
    const WDI_CONNECT_PARAMETERS_CONTAINER *Join = &Input->ConnectParameters;
    if (!Join->SSIDList.ElementCount || !SelectAuthentication(Station, Join) ||
        Join->SSIDList.pElements[0].ElementCount > MTK_WLAN_MAX_SSID ||
        !Join->SSIDList.pElements[0].ElementCount ||
        Join->AssociationRequestVendorIE.ElementCount > STATION_MAX_IES)
        return false;
    const WDI_SSID *Ssid = &Join->SSIDList.pElements[0];
    Station->Ssid.Length = (uint8_t)Ssid->ElementCount;
    memcpy(Station->Ssid.Bytes, Ssid->pElements, Ssid->ElementCount);
    Station->AssocIeBytes = (uint16_t)Join->AssociationRequestVendorIE.ElementCount;
    if (Station->AssocIeBytes)
        memcpy(Station->AssocIes, Join->AssociationRequestVendorIE.pElements, Station->AssocIeBytes);
    Station->CandidateCount = Station->CandidateIndex = 0;
    for (uint32_t Index = 0; Index < Input->PreferredBSSEntryList.ElementCount &&
                           Station->CandidateCount < STATION_MAX_CANDIDATES; ++Index) {
        const WDI_CONNECT_BSS_ENTRY_CONTAINER *Entry = &Input->PreferredBSSEntryList.pElements[Index];
        if ((Join->AllowedBSSIDs.ElementCount && !MacInList(&Join->AllowedBSSIDs, &Entry->BSSID)) ||
            MacInList(&Join->DisallowedBSSIDs, &Entry->BSSID))
            continue;
        const WDI_BYTE_BLOB *Frame = Entry->ProbeResponseFrame.ElementCount ?
                                     &Entry->ProbeResponseFrame : &Entry->BeaconFrame;
        if (Frame->ElementCount < 12 || Frame->ElementCount - 12 > STATION_MAX_IES)
            continue;
        STATION_CANDIDATE *Candidate = &Station->Candidates[Station->CandidateCount];
        if (!ChannelFromWdi(Entry->ChannelInfo.BandId, Entry->ChannelInfo.ChannelNumber, &Candidate->Channel))
            continue;
        MacCopy(Candidate->Bssid, (const uint8_t *)&Entry->BSSID);
        Candidate->BeaconInterval = WdiGet16(Frame->pElements + 8);
        Candidate->Capability = WdiGet16(Frame->pElements + 10);
        Candidate->IeBytes = (uint16_t)(Frame->ElementCount - 12);
        memcpy(Candidate->Ies, Frame->pElements + 12, Candidate->IeBytes);
        Candidate->HavePmkid = Entry->Optional.PMKID_IsPresent &&
                               Entry->PMKID.ElementCount == sizeof(Candidate->Pmkid) &&
                               Entry->PMKID.pElements != NULL;
        if (Candidate->HavePmkid)
            memcpy(Candidate->Pmkid, Entry->PMKID.pElements, sizeof(Candidate->Pmkid));
        ++Station->CandidateCount;
    }
    return Station->CandidateCount != 0;
}

static void SaeReport(STATION *Station, WDI_SAE_INDICATION_TYPE Type, const uint8_t *Frame, uint16_t Bytes)
{
    WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS Report = {0};
    MacCopy(&Report.BssId, Station->Bssid);
    Report.SAEIndicationType = Type;
    if (Frame && Bytes > 24) {
        WDI_BYTE_BLOB *Body;
        if (Type == WDI_SAE_INDICATION_TYPE_COMMIT_FRAME) {
            Report.Optional.SAECommitFrame_IsPresent = 1;
            Body = &Report.SAECommitFrame;
        } else {
            Report.Optional.SAEConfirmFrame_IsPresent = 1;
            Body = &Report.SAEConfirmFrame;
        }
        Body->ElementCount = Bytes - 24;
        Body->pElements = (uint8_t *)(uintptr_t)(Frame + 24);
    }
    ULONG Length = 0;
    UINT8 *Message = NULL;
    if (GenerateWdiIndicationSaeAuthParamsNeededFromIhv(&Report, STATION_HEADER_BYTES, &TlvContext,
                                                      &Length, &Message) == NDIS_STATUS_SUCCESS)
        Send(Station, &Station->Connect, WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED, STATUS_SUCCESS, Message, Length);
    FreeGenerated(Message);
}

static MTK_WLAN_STATUS TryCandidates(STATION *Station)
{
    while (Station->CandidateIndex < Station->CandidateCount) {
        const STATION_CANDIDATE *Bss = &Station->Candidates[Station->CandidateIndex++];
        MTK_WLAN_CONNECT_REQUEST Request = {
            .Channel = Bss->Channel, .Ssid = Station->Ssid, .BeaconInterval = Bss->BeaconInterval,
            .Capability = Bss->Capability, .BssIes = Bss->Ies, .BssIeBytes = Bss->IeBytes,
            .AuthAlgorithm = Station->AuthAlgorithm == MTK_WLAN_AUTH_SAE && Bss->HavePmkid ?
                             MTK_WLAN_AUTH_OPEN : Station->AuthAlgorithm,
            .PairwiseCipher = Station->PairwiseCipher,
            .GroupCipher = Station->GroupCipher, .GroupManagementCipher = Station->GroupManagementCipher,
            .Akm = Station->Akm, .ManagementFrameProtection = Station->Mfp,
            .AssocIes = Station->AssocIes, .AssocIeBytes = Station->AssocIeBytes,
            .ListenInterval = 10,
            .HavePmkid = Bss->HavePmkid,
        };
        if (Bss->HavePmkid)
            memcpy(Request.Pmkid, Bss->Pmkid, sizeof(Request.Pmkid));
        if (Station->HavePreviousBssid)
            MacCopy(Request.CurrentAp, Station->PreviousBssid);
        MacCopy(Request.Bssid, Bss->Bssid);
        MTK_WLAN_STATUS Status = MtkWlanConnect(Station->Core, &Request);
        if (Status == MtkWlanPending) {
            Station->Link = Request.AuthAlgorithm == MTK_WLAN_AUTH_SAE ? StationLinkSaeCommit : StationLinkJoining;
            Station->PmkidAttempt = Bss->HavePmkid;
            MacCopy(Station->Bssid, Bss->Bssid);
            Station->Channel = Bss->Channel;
            if (Request.AuthAlgorithm == MTK_WLAN_AUTH_SAE)
                Station->RequestSae = true;
            return Status;
        }
        if (Status == MtkWlanBusy || Status == MtkWlanNotReady) {
            --Station->CandidateIndex;
            return Status;
        }
    }
    return MtkWlanDeviceError;
}

static void LinkStatus(STATION *Station, bool Up)
{
    if (Station->Os->Link)
        Station->Os->Link(Station->Os->Context, Up, Station->TxRateKbps);
}

static void Association(void *Context, const MTK_WLAN_ASSOC_RESULT *Result)
{
    STATION *Station = Context;
    if (!Station->Connect.Active)
        return;
    WDI_ASSOCIATION_RESULT_CONTAINER Entry = {0};
    WDI_PHY_TYPE Phy = Station->Channel.Band == MtkWlanBand5G ? WDI_PHY_TYPE_OFDM : WDI_PHY_TYPE_ERP;
    Entry.ActivePhyTypeList.ElementCount = 1;
    Entry.ActivePhyTypeList.pElements = &Phy;
    MacCopy(&Entry.BSSID, Result->Bssid);
    const bool Success = Result->Status == MtkWlanOk;
    Entry.AssociationResultParameters.AssociationStatus = Success ? WDI_ASSOC_STATUS_SUCCESS :
        Result->Status == MtkWlanRemoved ? WDI_ASSOC_STATUS_ABORTED :
        Result->FailedPhase == MtkWlanPhaseAuthentication ? WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE :
        Result->FailedPhase == MtkWlanPhaseAssociation ? WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE :
        WDI_ASSOC_STATUS_UNREACHABLE;
    Entry.AssociationResultParameters.StatusCode = Result->StatusCode;
    Entry.AssociationResultParameters.AuthAlgorithm = (WDI_AUTH_ALGORITHM)Station->WdiAuth;
    Entry.AssociationResultParameters.UnicastCipherAlgorithm = (WDI_CIPHER_ALGORITHM)Station->WdiUnicastCipher;
    Entry.AssociationResultParameters.MulticastDataCipherAlgorithm = (WDI_CIPHER_ALGORITHM)Station->WdiMulticastCipher;
    Entry.AssociationResultParameters.MulticastMgmtCipherAlgorithm = Station->Mfp ? WDI_CIPHER_ALGO_BIP : WDI_CIPHER_ALGO_NONE;
    Entry.AssociationResultParameters.BandID = BandId(Station->Channel);
    Entry.AssociationResultParameters.PortAuthorized = Success && !Station->Secured;
    if (Result->RequestBytes > 24) {
        Entry.Optional.AssociationRequestFrame_IsPresent = 1;
        Entry.AssociationRequestFrame.ElementCount = Result->RequestBytes - 24;
        Entry.AssociationRequestFrame.pElements = (uint8_t *)(uintptr_t)(Result->RequestFrame + 24);
    }
    if (Result->ResponseBytes > 24) {
        Entry.Optional.AssociationResponseFrame_IsPresent = 1;
        Entry.AssociationResponseFrame.ElementCount = Result->ResponseBytes - 24;
        Entry.AssociationResponseFrame.pElements = (uint8_t *)(uintptr_t)(Result->ResponseFrame + 24);
    }
    WDI_INDICATION_ASSOCIATION_RESULT_LIST Indication = {0};
    Indication.AssociationResults.ElementCount = 1;
    Indication.AssociationResults.pElements = &Entry;
    UINT8 *Message = NULL;
    ULONG Length = 0;
    if (GenerateWdiIndicationAssociationResultFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                     &Length, &Message) == NDIS_STATUS_SUCCESS)
        Send(Station, &Station->Connect, WDI_INDICATION_ASSOCIATION_RESULT, STATUS_SUCCESS, Message, Length);
    FreeGenerated(Message);
    Station->Diag->LastConnectStatus = (uint32_t)StatusOf(Result->Status);
    Station->Diag->LastStatusCode = Result->StatusCode;
    Station->SaePending = Station->RequestSae = false;
    if (Success) {
        Station->Link = StationLinkConnected;
        Station->Diag->Connected = 1;
        Station->PortOpen = !Station->Secured;
        Station->PairwiseKey = false;
        LinkStatus(Station, true);
        CompleteTask(Station, &Station->Connect, STATUS_SUCCESS);
    } else if (!Station->CancelConnect && Station->PmkidAttempt && Station->CandidateIndex) {
        /* A rejected cached PMKID falls back to a full authentication with
         * this BSS before moving to another candidate. */
        Station->Candidates[--Station->CandidateIndex].HavePmkid = false;
        Station->Link = StationLinkIdle;
        Station->TryNextCandidate = true;
    } else if (!Station->CancelConnect && Station->CandidateIndex < Station->CandidateCount) {
        Station->Link = StationLinkIdle;
        Station->TryNextCandidate = true;
    } else {
        Station->Link = StationLinkIdle;
        CompleteTask(Station, &Station->Connect, (uint32_t)StatusOf(Result->Status));
    }
    Station->PmkidAttempt = false;
    Station->Os->Record(Station->Os->Context);
}

static void AuthRx(void *Context, const uint8_t *Frame, uint16_t Bytes)
{
    STATION *Station = Context;
    if (Station->Connect.Active && Bytes >= 30) {
        WDI_SAE_INDICATION_TYPE Type = WdiGet16(Frame + 26) == 1 ?
            WDI_SAE_INDICATION_TYPE_COMMIT_FRAME : WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME;
        SaeReport(Station, Type, Frame, Bytes);
    }
}

static void Disconnected(void *Context, uint16_t Reason, bool Local)
{
    STATION *Station = Context;
    Station->Link = StationLinkIdle;
    Station->PortOpen = Station->PairwiseKey = false;
    LinkStatus(Station, false);
    if (!Station->Disconnect.Active) {
        const STATION_TASK Port = {.PortId = Station->PortId};
        WDI_INDICATION_DISASSOCIATION_PARAMETERS Indication = {0};
        MacCopy(&Indication.DisconnectIndicationParameters.MacAddress, Station->Bssid);
        Indication.DisconnectIndicationParameters.DisassociationWABIReason =
            Local ? WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST : WDI_ASSOC_STATUS_PEER_DISASSOCIATED;
        UINT8 *Message = NULL;
        ULONG Length = 0;
        if (GenerateWdiIndicationDisassociationFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                      &Length, &Message) == NDIS_STATUS_SUCCESS)
            Send(Station, &Port, WDI_INDICATION_DISASSOCIATION, STATUS_SUCCESS, Message, Length);
        FreeGenerated(Message);
    }
    Station->Diag->LastReasonCode = Reason;
    ++Station->Diag->Disconnects;
    Station->Diag->Connected = 0;
    Station->Os->Record(Station->Os->Context);
}

static void TransmitDone(void *Context, uint32_t Cookie, MTK_WLAN_STATUS Status)
{
    STATION *Station = Context;
    (void)Cookie;
    if (Status != MtkWlanOk)
        ++Station->Diag->TxErrors;
    if (Station->TxBlocked) {
        Station->TxBlocked = false;
        Station->Os->TransmitReady(Station->Os->Context);
    }
}

static void LinkQuality(void *Context, int8_t Rssi, uint32_t Speed)
{
    STATION *Station = Context;
    uint8_t Previous = Quality(Station->RssiDbm);
    Station->RssiDbm = Rssi;
    Station->TxRateKbps = Speed;
    uint8_t Current = Quality(Rssi);
    if (Station->Link == StationLinkConnected && (Previous > Current ? Previous - Current : Current - Previous) >= 10) {
        const STATION_TASK Port = {.PortId = Station->PortId};
        WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS Indication = {0};
        MacCopy(&Indication.LinkStateChangeParameters.PeerMACAddress, Station->Bssid);
        Indication.LinkStateChangeParameters.LinkQuality = Current;
        Indication.LinkStateChangeParameters.TxLinkSpeed = Speed;
        Indication.LinkStateChangeParameters.RxLinkSpeed = Speed;
        ULONG Length = 0;
        UINT8 *Message = NULL;
        if (GenerateWdiIndicationLinkStateChangeFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                       &Length, &Message) == NDIS_STATUS_SUCCESS)
            Send(Station, &Port, WDI_INDICATION_LINK_STATE_CHANGE, STATUS_SUCCESS, Message, Length);
        FreeGenerated(Message);
    }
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
    uint32_t Size = DataFrameTo80211(Frame, Bytes, Station->Bssid, Station->Frame, sizeof(Station->Frame));
    if (!Size || !Station->Os->Receive(Station->Os->Context, Station->Frame, Size))
        ++Station->Diag->RxDrops;
    else
        ++Station->Diag->RxPackets;
}

static void Fault(void *Context, MTK_WLAN_STATUS Status, uint32_t Stage, uint32_t Detail)
{
    STATION *Station = Context;
    Station->Faulted = true;
    Station->Diag->CoreStage = Stage;
    Station->Diag->FaultStage = Stage;
    Station->Diag->FaultStatus = (uint32_t)StatusOf(Status);
    Station->Diag->FaultDetail = Detail;
    ++Station->Diag->Faults;
    Station->Os->Fault(Station->Os->Context);
}

void StationInit(STATION *Station, const STATION_OS *Os, MTK_WLAN_DIAG *Diag)
{
    memset(Station, 0, sizeof(*Station));
    Station->Os = Os;
    Station->Diag = Diag;
    Station->RadioOn = true;
    Station->RssiDbm = -100;
    Station->Events = (MTK_WLAN_EVENTS){
        .Context = Station, .BssReport = BssReport, .ScanComplete = ScanDone,
        .AuthenticationReceived = AuthRx, .AssociationComplete = Association, .Disconnected = Disconnected,
        .Receive = Receive, .TransmitComplete = TransmitDone, .LinkQuality = LinkQuality, .Fault = Fault,
    };
}

const MTK_WLAN_EVENTS *StationEvents(STATION *Station)
{
    return &Station->Events;
}

void StationStarted(STATION *Station, MTK_WLAN_CORE *Core, const MTK_WLAN_CAPABILITIES *Caps,
                    const uint8_t *Address)
{
    Station->Core = Core;
    Station->Caps = *Caps;
    MacCopy(Station->Address, Address);
    Station->Running = true;
    Station->Faulted = false;
    Station->Link = StationLinkIdle;
    (void)MtkWlanSetRadio(Core, Station->RadioOn);
    (void)MtkWlanSetPowerMode(Core, Station->PowerMode);
    if (Station->CountrySet)
        (void)MtkWlanSetCountry(Core, Station->Country);
}

void StationStopped(STATION *Station)
{
    if (!Station->Running)
        return;
    Station->Running = false;
    FlushBss(Station);
    CompleteTask(Station, &Station->Scan, STATUS_REQUEST_ABORTED);
    CompleteTask(Station, &Station->Connect, STATUS_REQUEST_ABORTED);
    CompleteTask(Station, &Station->Disconnect, STATUS_REQUEST_ABORTED);
    CompleteTask(Station, &Station->Radio, STATUS_REQUEST_ABORTED);
    if (Station->Link == StationLinkConnected)
        Disconnected(Station, 3, true);
    Station->Core = NULL;
    Station->Link = StationLinkIdle;
    Station->TryNextCandidate = Station->ScanAgain = Station->CancelConnect = false;
    Station->SaePending = Station->RequestSae = Station->PmkidAttempt =
        Station->HavePreviousBssid = false;
    Station->PortOpen = Station->PairwiseKey = false;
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
                                uint8_t ExemptionAction, uint32_t Cookie)
{
    if (!Station->Running || Station->Link != StationLinkConnected)
        return MtkWlanOk;
    uint16_t EtherType = 0;
    uint32_t Converted = DataFrameTo8023(Frame, Bytes, Station->Frame, sizeof(Station->Frame), &EtherType);
    bool Exempt = EtherType == DATA_FRAME_ETHERTYPE_EAPOL;
    if (!Converted || (!Station->PortOpen && !Exempt)) {
        ++Station->Diag->TxDrops;
        return MtkWlanOk;
    }
    (void)ExemptionAction;
    MTK_WLAN_STATUS Status = MtkWlanTransmit(Station->Core, Station->Frame, Converted,
                                             Exempt ? MTK_WLAN_TX_EXEMPT : 0, Cookie);
    if (Status == MtkWlanBusy) {
        Station->TxBlocked = true;
        return Status;
    }
    if (Status == MtkWlanOk)
        ++Station->Diag->TxPackets;
    else
        ++Station->Diag->TxDrops;
    return MtkWlanOk;
}

static void RadioStatus(STATION *Station)
{
    WDI_INDICATION_RADIO_STATUS_PARAMETERS Indication = {0};
    Indication.RadioState.HardwareState = 1;
    Indication.RadioState.SoftwareState = Station->RadioOn;
    UINT8 *Message = NULL;
    ULONG Length = 0;
    const STATION_TASK Port = {.PortId = Station->PortId};
    if (GenerateWdiIndicationRadioStatusFromIhv(&Indication, STATION_HEADER_BYTES, &TlvContext,
                                                &Length, &Message) == NDIS_STATUS_SUCCESS)
        Send(Station, &Port, WDI_INDICATION_RADIO_STATUS, STATUS_SUCCESS, Message, Length);
    FreeGenerated(Message);
}

static int32_t ScanCommand(STATION *Station, STATION_TASK Task, const uint8_t *Input, uint32_t Bytes)
{
    if (Station->Scan.Active || Station->Connect.Active || Station->Radio.Active)
        return STATUS_DEVICE_BUSY;
    if (!Station->RadioOn)
        return STATUS_DEVICE_NOT_READY;
    WDI_SCAN_PARAMETERS Scan = {0};
    NDIS_STATUS Status = ParseWdiTaskScanToIhv(Bytes, Input, &TlvContext, &Scan);
    if (Status == NDIS_STATUS_SUCCESS) {
        MTK_WLAN_SCAN_REQUEST Request = {0};
        if (!ConvertScan(Station, &Scan, &Request)) {
            Status = NDIS_STATUS_INVALID_DATA;
        } else {
            MTK_WLAN_STATUS Result = MtkWlanScan(Station->Core, &Request);
            Status = (NDIS_STATUS)StatusOf(Result);
            if (Result == MtkWlanPending) {
                ++Station->Diag->Scans;
                Station->Scan = Task;
                Station->ScanRequest = Request;
                Station->ScanRepeats = Scan.ScanModeParameters.ScanRepeatCount;
            }
        }
    }
    CleanupParsedWdiTaskScanToIhv(&Scan);
    return Status;
}

static int32_t ConnectCommand(STATION *Station, STATION_TASK Task, const uint8_t *Input, uint32_t Bytes)
{
    if (Station->Connect.Active || Station->Radio.Active)
        return STATUS_DEVICE_BUSY;
    if (!Station->RadioOn)
        return STATUS_DEVICE_NOT_READY;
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
    if (Status != NDIS_STATUS_SUCCESS)
        return Status;
    Station->HavePreviousBssid = Station->Link == StationLinkConnected;
    if (Station->HavePreviousBssid) {
        MacCopy(Station->PreviousBssid, Station->Bssid);
        (void)MtkWlanDisconnect(Station->Core, 3);
    }
    if (Station->Scan.Active)
        (void)MtkWlanScanAbort(Station->Core);
    ++Station->Diag->Connects;
    Station->Connect = Task;
    Station->CancelConnect = false;
    Station->TryNextCandidate = true;
    Station->ConnectDeadlineUs = Station->NowUs + UINT64_C(10000000);
    return STATUS_SUCCESS;
}

static int32_t AbortCommand(STATION *Station, const uint8_t *Input, uint32_t Bytes)
{
    WDI_TASK_ABORT_PARAMETERS Abort = {0};
    NDIS_STATUS Status = ParseWdiAbortTaskToIhv(Bytes, Input, &TlvContext, &Abort);
    if (Status == NDIS_STATUS_SUCCESS) {
        const WDI_CANCEL_PARAMETERS_STRUCT *Cancel = &Abort.CancelParameters;
        if (Station->Scan.Active && Cancel->OriginalPortId == Station->Scan.PortId &&
            Cancel->OriginalTransactionId == Station->Scan.TransactionId &&
            Cancel->OriginalTaskOID == OID_WDI_TASK_SCAN) {
            if (Station->ScanAgain) {
                Station->ScanAgain = false;
                CompleteTask(Station, &Station->Scan, STATUS_REQUEST_ABORTED);
            } else {
                Status = (NDIS_STATUS)StatusOf(MtkWlanScanAbort(Station->Core));
            }
        } else if (Station->Connect.Active && Cancel->OriginalPortId == Station->Connect.PortId &&
                   Cancel->OriginalTransactionId == Station->Connect.TransactionId &&
                   (Cancel->OriginalTaskOID == OID_WDI_TASK_CONNECT || Cancel->OriginalTaskOID == OID_WDI_TASK_ROAM)) {
            Station->CancelConnect = true;
            Station->TryNextCandidate = false;
            (void)MtkWlanDisconnect(Station->Core, 3);
            CompleteTask(Station, &Station->Connect, STATUS_REQUEST_ABORTED);
        }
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
        if (Entry->Optional.ReceiveSequenceCount_IsPresent) {
            for (unsigned Byte = 0; Byte < 6; ++Byte)
                Key.ReceiveSequence |= (uint64_t)Entry->ReceiveSequenceCount.ReceiveSequenceCount[Byte] << (8U * Byte);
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
    if (!Station->Connect.Active || Station->AuthAlgorithm != MTK_WLAN_AUTH_SAE)
        return STATUS_DEVICE_NOT_READY;
    WDI_SET_SAE_AUTH_PARAMS_COMMAND Params = {0};
    NDIS_STATUS Status = ParseWdiSetSaeAuthParamsToIhv(Bytes, Input, &TlvContext, &Params);
    if (Status == NDIS_STATUS_SUCCESS && !MacMatches(&Params.BssId, Station->Bssid))
        Status = NDIS_STATUS_INVALID_DATA;
    if (Status == NDIS_STATUS_SUCCESS) {
        switch (Params.SAERequestType) {
        case WDI_SAE_REQUEST_TYPE_FAILURE:
            Station->CancelConnect = true;
            (void)MtkWlanDisconnect(Station->Core, 3);
            break;
        case WDI_SAE_REQUEST_TYPE_SUCCESS:
            Status = (NDIS_STATUS)StatusOf(MtkWlanAssociate(Station->Core));
            if (Status == NDIS_STATUS_SUCCESS)
                Station->Link = StationLinkAssociating;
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
    if (Capacity < Bytes) {
        Station->Os->Complete(Station->Os->Context, Request, NDIS_STATUS_BUFFER_OVERFLOW, 0, Bytes);
        return;
    }
    Header(Out, Task, (uint32_t)Status);
    Station->Os->Complete(Station->Os->Context, Request, Status, Bytes, 0);
}

static void SetRadioState(STATION *Station, bool On)
{
    Station->RadioOn = On;
    Station->Diag->RadioOn = On;
    if (!On) {
        Station->TryNextCandidate = false;
        Station->RequestSae = Station->SaePending = false;
        CompleteTask(Station, &Station->Connect, STATUS_REQUEST_ABORTED);
    }
}

static int32_t SetRadio(STATION *Station, const STATION_TASK *Task, const uint8_t *Input, uint32_t Bytes)
{
    if (Station->Radio.Active)
        return STATUS_DEVICE_BUSY;
    WDI_SET_RADIO_STATE_PARAMETERS Parameters = {0};
    NDIS_STATUS Status = ParseWdiTaskSetRadioStateToIhv(Bytes, Input, &TlvContext, &Parameters);
    if (Status == NDIS_STATUS_SUCCESS) {
        bool On = Parameters.SoftwareRadioState != 0;
        if (!On)
            Station->CancelConnect = true;
        MTK_WLAN_STATUS Radio = MtkWlanSetRadio(Station->Core, On);
        if (!On && (Radio == MtkWlanOk || Radio == MtkWlanPending) && Station->ScanAgain) {
            Station->ScanAgain = false;
            CompleteTask(Station, &Station->Scan, STATUS_REQUEST_ABORTED);
        }
        if (Radio == MtkWlanPending)
            Station->Radio = *Task;
        else if (Radio == MtkWlanOk)
            SetRadioState(Station, On);
        Status = (NDIS_STATUS)StatusOf(Radio);
    }
    CleanupParsedWdiTaskSetRadioStateToIhv(&Parameters);
    return (int32_t)Status;
}

static void GetStatistics(STATION *Station, void *Request, STATION_TASK *Task,
                           uint8_t *Buffer, uint32_t Capacity)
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
    int32_t Status = GenerateWdiGetStatisticsFromIhv(&Statistics, STATION_HEADER_BYTES, &TlvContext,
                                                     &Length, &Reply);
    if (Status == STATUS_SUCCESS && Length <= Capacity)
        memcpy(Buffer, Reply, Length);
    if (Status != STATUS_SUCCESS)
        Length = STATION_HEADER_BYTES;
    CompleteCommand(Station, Request, Task, Buffer, Capacity, Status, Length);
    FreeGenerated(Reply);
}

void StationCommand(STATION *Station, void *Request, uint16_t MessageId, uint8_t *Buffer,
                    uint32_t InBytes, uint32_t OutBytes)
{
    if (!Buffer || InBytes < STATION_HEADER_BYTES) {
        Station->Os->Complete(Station->Os->Context, Request, STATUS_INVALID_PARAMETER, 0, 0);
        return;
    }
    STATION_TASK Task = TaskFromMessage(MessageId, Buffer);
    const uint8_t *Input = Buffer + STATION_HEADER_BYTES;
    uint32_t Bytes = InBytes - STATION_HEADER_BYTES;
    int32_t Status = STATUS_SUCCESS;
    bool ImmediateTask = false, RadioChanged = false;
    if (OutBytes < STATION_HEADER_BYTES) {
        CompleteCommand(Station, Request, &Task, Buffer, OutBytes, STATUS_BUFFER_TOO_SMALL, STATION_HEADER_BYTES);
        return;
    }
    if (!Station->Running || Station->Faulted) {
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
    case WDI_TASK_DISCONNECT: {
        WDI_TASK_DISCONNECT_PARAMETERS Params = {0};
        Status = ParseWdiTaskDisconnectToIhv(Bytes, Input, &TlvContext, &Params);
        if (Status == STATUS_SUCCESS) {
            Station->Disconnect = Task;
            Station->CancelConnect = true;
            Status = StatusOf(MtkWlanDisconnect(Station->Core, Params.DisconnectParameters.Disassociation80211Reason));
            Station->Disconnect.Active = false;
            ++Station->Diag->Disconnects;
            ImmediateTask = true;
        }
        CleanupParsedWdiTaskDisconnectToIhv(&Params);
        break;
    }
    case WDI_TASK_DOT11_RESET:
        Station->CancelConnect = true;
        (void)MtkWlanScanAbort(Station->Core);
        (void)MtkWlanDisconnect(Station->Core, 3);
        CompleteTask(Station, &Station->Connect, STATUS_REQUEST_ABORTED);
        ImmediateTask = true;
        break;
    case WDI_TASK_SET_RADIO_STATE:
        Status = SetRadio(Station, &Task, Input, Bytes);
        ImmediateTask = RadioChanged = Status == STATUS_SUCCESS && !Station->Radio.Active;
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
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
    case WDI_SET_RECEIVE_PACKET_FILTER:
    case WDI_SET_MULTICAST_LIST:
    case WDI_SET_FLUSH_BSS_ENTRY:
    case WDI_SET_OPERATION_MODE:
    case WDI_SET_CONNECTION_QUALITY:
        // WiFiCx performs the upper filtering. The station data path
        // admits only the associated BSSID and the controlled port.
        break;
    case WDI_GET_STATISTICS:
        GetStatistics(Station, Request, &Task, Buffer, OutBytes);
        return;
    case WDI_SET_ADAPTER_CONFIGURATION: {
        WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS Params = {0};
        Status = ParseWdiSetAdapterConfigurationToIhv(Bytes, Input, &TlvContext, &Params);
        if (Status == STATUS_SUCCESS && Params.Optional.MacAddress_IsPresent &&
            !MacMatches(&Params.MacAddress, Station->Address))
            Status = STATUS_NOT_SUPPORTED;
        CleanupParsedWdiSetAdapterConfigurationToIhv(&Params);
        break;
    }
    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    CompleteCommand(Station, Request, &Task, Buffer, OutBytes, Status, STATION_HEADER_BYTES);
    if (RadioChanged)
        RadioStatus(Station);
    if (ImmediateTask && Status == STATUS_SUCCESS)
        CompleteTask(Station, &Task, STATUS_SUCCESS);
}

void StationTick(STATION *Station, uint64_t NowUs)
{
    Station->NowUs = NowUs;
    if (!Station->Running)
        return;
    if (Station->BssBatchBytes && NowUs >= Station->ScanFlushUs)
        FlushBss(Station);
    if (Station->Radio.Active) {
        MTK_WLAN_STATUS Status = MtkWlanSetRadio(Station->Core, false);
        if (Status == MtkWlanPending)
            return;
        if (Status == MtkWlanOk) {
            SetRadioState(Station, false);
            RadioStatus(Station);
        }
        CompleteTask(Station, &Station->Radio, (uint32_t)StatusOf(Status));
    }
    if (Station->Scan.Active && Station->ScanAgain) {
        MTK_WLAN_STATUS Status = MtkWlanScan(Station->Core, &Station->ScanRequest);
        if (Status == MtkWlanPending)
            Station->ScanAgain = false;
        else if (Status != MtkWlanBusy)
            CompleteTask(Station, &Station->Scan, (uint32_t)StatusOf(Status));
    }
    if (!Station->Connect.Active)
        return;
    if (NowUs >= Station->ConnectDeadlineUs) {
        Station->CancelConnect = true;
        (void)MtkWlanDisconnect(Station->Core, 3);
        CompleteTask(Station, &Station->Connect, STATUS_IO_TIMEOUT);
        return;
    }
    if (Station->TryNextCandidate) {
        MTK_WLAN_STATUS Status = TryCandidates(Station);
        if (Status == MtkWlanPending)
            Station->TryNextCandidate = false;
        else if (Status != MtkWlanBusy && Status != MtkWlanNotReady) {
            Station->TryNextCandidate = false;
            CompleteTask(Station, &Station->Connect, (uint32_t)StatusOf(Status));
        }
    }
    if (Station->RequestSae) {
        Station->RequestSae = false;
        SaeReport(Station, WDI_SAE_INDICATION_TYPE_COMMIT_REQUEST_PARAMS_NEEDED, NULL, 0);
    }
    if (Station->SaePending) {
        MTK_WLAN_STATUS Status = MtkWlanSendAuthentication(Station->Core, MTK_WLAN_AUTH_SAE,
            Station->SaeTransaction, Station->SaeStatusCode, Station->SaeBody, Station->SaeBytes);
        if (Status != MtkWlanNotReady && Status != MtkWlanBusy) {
            Station->SaePending = false;
            if (Status == MtkWlanOk)
                ++Station->Diag->SaeSent;
            else {
                Station->CancelConnect = true;
                (void)MtkWlanDisconnect(Station->Core, 3);
                CompleteTask(Station, &Station->Connect, (uint32_t)StatusOf(Status));
            }
        }
    }
}
