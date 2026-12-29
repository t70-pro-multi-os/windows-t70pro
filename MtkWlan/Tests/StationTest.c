/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* WDI commands in, core calls and WDI indications out. The WDI structures are
 * the WDK's; the TLV library and the core are replaced by a call log. */
#include <ntddk.h>
#include <ndis.h>
#include <dot11wificxintf.h>
#include <dot11wificxtypes.hpp>
#include <TlvGeneratorParser.hpp>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "Station.h"

#define CHECK(Condition) do { if (!(Condition)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Condition); exit(1); } } while (0)
#define PORT 7

struct MTK_WLAN_CORE { int Unused; };

static char Log[4096];
static struct MTK_WLAN_CORE Core;
static STATION Station;
static MTK_WLAN_DIAG Diag;
static uint64_t Now;
static uint32_t Transaction;
static const void *Input;           /* what the next parse returns */
static MTK_WLAN_STATUS ConnectStatus, SendStatus, TransmitStatus;
static enum { Idle, Joining, Up, Leaving } Link;
static bool Scanning, Full;
static MTK_WLAN_SCAN_REQUEST LastScan;
static uint8_t WmmPriority, LastWmmPriority;
static uint8_t CoreAddress[6];
static uint16_t LeaveReason;
static uint32_t Completed;          /* bytes of the last M3 */
static MTK_WLAN_CONNECT_REQUEST Join;
static uint8_t JoinIes[MTK_WLAN_MAX_ASSOC_IES], Sent[64];
static MTK_WLAN_KEY SetKey;

static void Say(const char *Format, ...)
{
    const size_t Used = strlen(Log);
    va_list List;
    va_start(List, Format);
    vsnprintf(Log + Used, sizeof(Log) - Used, Format, List);
    va_end(List);
}

static void Expect(int Line, const char *Text)
{
    if (strcmp(Log, Text)) {
        fprintf(stderr, "%s:%d: expected \"%s\"\n         got \"%s\"\n", __FILE__, Line, Text, Log);
        exit(1);
    }
    Log[0] = 0;
}
#define EXPECT(Text) Expect(__LINE__, Text)

/* ---- TLV library --------------------------------------------------------- */

#define PARSE(Name, Type) \
    NDIS_STATUS ParseWdi##Name(ULONG Bytes, UINT8 const *Data, PCTLV_CONTEXT Context, Type *Out) \
    { \
        (void)Bytes, (void)Data; \
        CHECK(Context->PeerVersion == 0x1234 && Input); \
        *Out = *(const Type *)Input; \
        return NDIS_STATUS_SUCCESS; \
    } \
    void CleanupParsedWdi##Name(Type *Out) { (void)Out; }

PARSE(TaskScanToIhv, WDI_SCAN_PARAMETERS)
PARSE(TaskConnectToIhv, WDI_TASK_CONNECT_PARAMETERS)
PARSE(TaskRoamToIhv, WDI_TASK_ROAM_PARAMETERS)
PARSE(TaskDisconnectToIhv, WDI_TASK_DISCONNECT_PARAMETERS)
PARSE(TaskDot11ResetToIhv, WDI_TASK_DOT11_RESET_PARAMETERS)
PARSE(TaskSetRadioStateToIhv, WDI_SET_RADIO_STATE_PARAMETERS)
PARSE(AbortTaskToIhv, WDI_TASK_ABORT_PARAMETERS)
PARSE(SetAddCipherKeysToIhv, WDI_SET_ADD_CIPHER_KEYS_PARAMETERS)
PARSE(SetDeleteCipherKeysToIhv, WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS)
PARSE(SetSaeAuthParamsToIhv, WDI_SET_SAE_AUTH_PARAMS_COMMAND)
PARSE(SetReceivePacketFilterToIhv, WDI_SET_RECEIVE_PACKET_FILTER_PARAMETERS)
PARSE(SetMulticastListToIhv, WDI_SET_MULTICAST_LIST_PARAMETERS)
PARSE(SetConnectionQualityToIhv, WDI_SET_CONNECTION_QUALITY_PARAMETERS)
PARSE(SetAdapterConfigurationToIhv, WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS)

#define GENERATE(Name, Type, ...) \
    NDIS_STATUS GenerateWdi##Name(Type const *In, ULONG Header, PCTLV_CONTEXT Context, ULONG *Bytes, UINT8 **Out) \
    { \
        CHECK(Context->PeerVersion == 0x1234); \
        Say(__VA_ARGS__); \
        *Bytes = Header + 8; \
        *Out = calloc(1, *Bytes); \
        CHECK(*Out); \
        return NDIS_STATUS_SUCCESS; \
    }
void FreeGenerated(UINT8 *Buffer) { free(Buffer); }

static uint8_t ScanContext[STATION_MAX_BSS_FRAME];
static uint32_t ScanContextBytes;
static bool CaptureScanContext;

NDIS_STATUS GenerateWdiIndicationBssEntryListFromIhv(
    const WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS *In, ULONG Header, PCTLV_CONTEXT Context,
    ULONG *Bytes, UINT8 **Out)
{
    CHECK(Context->PeerVersion == 0x1234);
    const WDI_BSS_ENTRY_CONTAINER *Entry = In->DeviceDescriptor.pElements;
    if (CaptureScanContext && Entry->BSSID.Address[5] == 0xa0 && Entry->Optional.DeviceSpecificContext_IsPresent) {
        ScanContextBytes = Entry->DeviceSpecificContext.ElementCount;
        CHECK(ScanContextBytes && ScanContextBytes <= sizeof(ScanContext));
        memcpy(ScanContext, Entry->DeviceSpecificContext.pElements, ScanContextBytes);
    }
    Say("bss:%d ", Entry->SignalInfo.RSSI);
    *Bytes = Header + 8;
    *Out = calloc(1, *Bytes);
    CHECK(*Out);
    return NDIS_STATUS_SUCCESS;
}
/* BSS, status, then what the peer sent. */
static const char *Result(const WDI_ASSOCIATION_RESULT_CONTAINER *Entry)
{
    static char Text[80];
    const WDI_ASSOCIATION_RESULT_PARAMETERS *Values = &Entry->AssociationResultParameters;
    int Used = snprintf(Text, sizeof(Text), "%x:%d%s%s", Entry->BSSID.Address[5], Values->AssociationStatus,
                        Values->PortAuthorized ? ":open" : "", Values->ReAssociation ? ":again" : "");
    CHECK(Values->DSInfo == WDI_DS_UNKNOWN);
    if (Entry->Optional.AuthenticationResponseFrame_IsPresent)
        Used += snprintf(Text + Used, sizeof(Text) - Used, ":auth%u", Entry->AuthenticationResponseFrame.ElementCount);
    if (Entry->Optional.AssociationResponseFrame_IsPresent)
        Used += snprintf(Text + Used, sizeof(Text) - Used, ":assoc%u", Entry->AssociationResponseFrame.ElementCount);
    if (Values->AssociationComebackTime)
        snprintf(Text + Used, sizeof(Text) - Used, ":comeback%u", Values->AssociationComebackTime);
    return Text;
}
GENERATE(IndicationAssociationResultFromIhv, WDI_INDICATION_ASSOCIATION_RESULT_LIST, "result:%s ",
         Result(In->AssociationResults.pElements))
GENERATE(IndicationDisassociationFromIhv, WDI_INDICATION_DISASSOCIATION_PARAMETERS, "disassociated:%x:%d%s%s ",
         In->DisconnectIndicationParameters.MacAddress.Address[5],
         In->DisconnectIndicationParameters.DisassociationWABIReason,
         In->Optional.DeauthFrame_IsPresent && In->DeauthFrame.ElementCount == 2 ? ":deauth" : "",
         In->Optional.DisassociationFrame_IsPresent && In->DisassociationFrame.ElementCount == 2 ? ":disassoc" : "")
GENERATE(IndicationLinkStateChangeFromIhv, WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS, "quality:%d:%d ",
         In->LinkStateChangeParameters.LinkQuality, In->LinkStateChangeParameters.TxLinkSpeed)
GENERATE(IndicationRadioStatusFromIhv, WDI_INDICATION_RADIO_STATUS_PARAMETERS, "radio:%d ",
         In->RadioState.SoftwareState)
GENERATE(IndicationSaeAuthParamsNeededFromIhv, WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS, "sae:%x:%d%s ",
         In->BssId.Address[5], In->SAEIndicationType, In->Optional.SAEStatus_IsPresent ? ":status" : "")
GENERATE(GetStatisticsFromIhv, WDI_GET_STATISTICS_PARAMETERS, "statistics:%d ", (int)In->PeerMACStatistics.ElementCount)
GENERATE(GetAutoPowerSaveFromIhv, WDI_GET_AUTO_POWER_SAVE_RESULTS, "save:%d:%d:%ums:%u+%u:%u+%u ",
         In->AutoPowerSaveParameters.EnableAutoPSM, In->AutoPowerSaveParameters.PowerMode,
         In->AutoPowerSaveParameters.BeaconInterval,
         (unsigned)In->AutoPowerSaveParameters.SentUnicastPacket, (unsigned)In->AutoPowerSaveParameters.SentMulticastPackets,
         (unsigned)In->AutoPowerSaveParameters.ReceivedUnicastPackets, (unsigned)In->AutoPowerSaveParameters.ReceivedMulticastPackets)

/* ---- Core ---------------------------------------------------------------- */

MTK_WLAN_STATUS MtkWlanSetRadio(MTK_WLAN_CORE *This, bool On)
{
    if (!On && MtkWlanDisconnect(This, 3) == MtkWlanPending)
        return MtkWlanPending;
    Say("core-radio:%d ", On);
    return MtkWlanOk;
}
static MTK_WLAN_POWER_MODE AppliedPowerMode;
MTK_WLAN_STATUS MtkWlanSetPowerMode(MTK_WLAN_CORE *This, MTK_WLAN_POWER_MODE Mode)
{
    (void)This;
    AppliedPowerMode = Mode;
    Say("power:%d ", Mode);
    return MtkWlanOk;
}
MTK_WLAN_POWER_MODE MtkWlanCurrentPowerMode(const MTK_WLAN_CORE *This)
{
    (void)This;
    return AppliedPowerMode;
}
MTK_WLAN_STATUS MtkWlanSetAddress(MTK_WLAN_CORE *This, const uint8_t *Address)
{
    (void)This;
    if (!memcmp(CoreAddress, Address, 6))
        return MtkWlanOk;
    if (Link != Idle || Scanning)
        return MtkWlanBusy;
    memcpy(CoreAddress, Address, 6);
    Say("address:%x ", Address[5]);
    return MtkWlanOk;
}
MTK_WLAN_STATUS MtkWlanSetReceiveFilter(MTK_WLAN_CORE *This, uint32_t Filter) { (void)This; Say("filter:%x ", Filter); return MtkWlanOk; }
MTK_WLAN_STATUS MtkWlanSetMulticastList(MTK_WLAN_CORE *This, const uint8_t *Addresses, uint32_t Count)
{
    (void)This;
    CHECK(Count <= MTK_WLAN_MAX_MULTICAST);
    Say("list:%u:%x ", Count, Count ? Addresses[6 * Count - 1] : 0);
    return MtkWlanOk;
}
static void ScanEnds(MTK_WLAN_STATUS Status) { Scanning = false; Station.Events.ScanComplete(&Station, Status); }
MTK_WLAN_STATUS MtkWlanScan(MTK_WLAN_CORE *This, const MTK_WLAN_SCAN_REQUEST *Request)
{
    (void)This;
    CHECK(!Scanning);
    if (Link == Joining || Link == Leaving)
        return MtkWlanBusy;
    Scanning = true;
    LastScan = *Request;
    Say("scan:%u:%u%s ", Request->SsidCount, Request->ChannelCount, Request->Passive ? ":passive" : "");
    return MtkWlanPending;
}
MTK_WLAN_STATUS MtkWlanScanAbort(MTK_WLAN_CORE *This)
{
    (void)This;
    if (Scanning)
        ScanEnds(MtkWlanRemoved);
    return MtkWlanOk;
}
/* The core sends a reassociation request with a PMKID. */
static void JoinAnswer(MTK_WLAN_STATUS Status, MTK_WLAN_PHASE Phase, uint16_t Code, const uint8_t *Frame, uint16_t Bytes)
{
    const uint8_t Request[28] = {Join.HavePmkid ? 0x20 : 0};
    const bool Requested = Status == MtkWlanOk || Phase == MtkWlanPhaseAssociation;
    MTK_WLAN_ASSOC_RESULT Result = {.Status = Status, .FailedPhase = Phase, .StatusCode = Code,
                                    .RequestFrame = Request, .RequestBytes = Requested ? sizeof(Request) : 0,
                                    .ResponseFrame = Frame, .ResponseBytes = Bytes};
    memcpy(Result.Bssid, Join.Bssid, 6);
    Link = Status == MtkWlanOk ? Up : Idle;
    Station.Events.AssociationComplete(&Station, &Result);
}
static void JoinEnds(MTK_WLAN_STATUS Status, MTK_WLAN_PHASE Phase)
{
    const uint8_t Response[30] = {0x10};
    JoinAnswer(Status, Phase, 0, Response, Status == MtkWlanOk ? sizeof(Response) : 0);
}
MTK_WLAN_STATUS MtkWlanConnect(MTK_WLAN_CORE *This, const MTK_WLAN_CONNECT_REQUEST *Request)
{
    (void)This;
    CHECK(Link == Idle && !Scanning);
    Join = *Request;
    memcpy(JoinIes, Request->AssocIes, Request->AssocIeBytes);
    Say("connect:%x%s%s ", Request->Bssid[5], Request->AuthAlgorithm == MTK_WLAN_AUTH_SAE ? ":sae" : "",
        Request->HavePmkid ? ":pmkid" : "");
    const MTK_WLAN_STATUS Status = ConnectStatus;
    ConnectStatus = MtkWlanPending;
    Link = Status == MtkWlanPending ? Joining : Idle;
    return Status;
}
/* A join ends at once, a link once the deauthentication left. */
MTK_WLAN_STATUS MtkWlanDisconnect(MTK_WLAN_CORE *This, uint16_t Reason)
{
    (void)This;
    if (Link == Joining)
        JoinEnds(MtkWlanRemoved, MtkWlanPhaseNone);
    if (Link == Idle)
        return MtkWlanOk;
    if (Link == Up) {
        Say("deauth:%u ", Reason);
        LeaveReason = Reason;
        Link = Leaving;
    }
    return MtkWlanPending;
}
static void Left(void)
{
    CHECK(Link == Leaving);
    Link = Idle;
    Station.Events.Disconnected(&Station, LeaveReason, true, NULL, 0);
    StationAdvance(&Station);
}
MTK_WLAN_STATUS MtkWlanSendAuthentication(MTK_WLAN_CORE *This, uint16_t Algorithm, uint16_t Number,
                                          uint16_t StatusCode, const uint8_t *Body, uint16_t Bytes)
{
    (void)This, (void)StatusCode;
    CHECK(Algorithm == MTK_WLAN_AUTH_SAE && Bytes <= sizeof(Sent));
    if (SendStatus == MtkWlanOk) {
        Say("auth:%u:%u ", Number, Bytes);
        memcpy(Sent, Body, Bytes);
    }
    return SendStatus;
}
MTK_WLAN_STATUS MtkWlanAssociate(MTK_WLAN_CORE *This) { (void)This; Say("associate "); return MtkWlanOk; }
MTK_WLAN_STATUS MtkWlanSetKey(MTK_WLAN_CORE *This, const MTK_WLAN_KEY *Key)
{
    (void)This;
    SetKey = *Key;
    Say("key:%d:%u ", Key->Type, Key->Index);
    return MtkWlanOk;
}
MTK_WLAN_STATUS MtkWlanDeleteKey(MTK_WLAN_CORE *This, MTK_WLAN_KEY_TYPE Type, uint8_t Index, const uint8_t *Peer)
{
    (void)This, (void)Peer;
    Say("delete:%d:%u ", Type, Index);
    return MtkWlanOk;
}
MTK_WLAN_STATUS MtkWlanSetPortOpen(MTK_WLAN_CORE *This, bool Open) { (void)This; Say("port:%d ", Open); return MtkWlanOk; }
MTK_WLAN_STATUS MtkWlanTransmit(MTK_WLAN_CORE *This, const uint8_t *Frame, uint32_t Bytes,
                                uint32_t Flags, uint32_t Cookie)
{
    (void)This, (void)Frame, (void)Bytes, (void)Cookie;
    LastWmmPriority = (uint8_t)((Flags & MTK_WLAN_TID_MASK) >> MTK_WLAN_TID_SHIFT);
    Say("tx%s ", Flags & MTK_WLAN_TX_EXEMPT ? ":exempt" : "");
    return TransmitStatus;
}
uint32_t MtkWlanTransmitSlots(const MTK_WLAN_CORE *This) { (void)This; return TransmitStatus == MtkWlanOk; }

/* ---- WiFiCx -------------------------------------------------------------- */

static void Complete(void *Context, void *Request, int32_t Status, uint32_t Bytes, uint32_t Needed)
{
    (void)Context;
    CHECK(Request == &Transaction && (!Needed || (Status == NDIS_STATUS_BUFFER_OVERFLOW && Needed > Bytes)));
    Completed = Bytes;
    Say(Status ? "m3:%x " : "m3 ", (uint32_t)Status);
}

static void Indicate(void *Context, uint16_t Id, const uint8_t *Message, uint32_t Bytes)
{
    (void)Context;
    WDI_MESSAGE_HEADER Header;
    CHECK(Bytes >= sizeof(Header));
    memcpy(&Header, Message, sizeof(Header));
    CHECK(Header.PortId == PORT);
    const char *Name;
    switch (Id) {
    case WDI_TASK_SCAN: Name = "scan-complete"; break;
    case WDI_TASK_CONNECT: Name = "connect-complete"; break;
    case WDI_TASK_ROAM: Name = "roam-complete"; break;
    case WDI_TASK_DISCONNECT: Name = "disconnect-complete"; break;
    case WDI_TASK_DOT11_RESET: Name = "reset-complete"; break;
    case WDI_TASK_SET_RADIO_STATE: Name = "radio-complete"; break;
    /* Unsolicited, transaction 0 (dot11wificxintf.h); logged when generated. */
    case WDI_INDICATION_BSS_ENTRY_LIST: Say("list+%u ", Bytes); CHECK(!Header.TransactionId); return;
    default: CHECK(!Header.TransactionId); return;
    }
    CHECK(Header.TransactionId);
    Say(Header.Status ? "%s:%x " : "%s ", Name, (uint32_t)Header.Status);
}
static uint8_t RxSlot[1600];
static bool NoSlot;
static uint8_t *ReserveReceive(void *Context, uint32_t *Capacity)
{
    (void)Context;
    *Capacity = sizeof(RxSlot);
    return NoSlot ? NULL : RxSlot;
}
static void CommitReceive(void *Context, uint32_t Bytes)
{
    (void)Context;
    CHECK(Bytes <= sizeof(RxSlot) && RxSlot[0] == 8);
    Say("rx:%u ", Bytes);
}
static bool ReceiveFull(void *Context) { (void)Context; return Full; }
static void TransmitReady(void *Context) { (void)Context; Say("tx-ready "); }
static void LinkState(void *Context, bool IsUp, uint32_t Kbps) { (void)Context; Say("link:%d:%u ", IsUp, Kbps); }
static void Nothing(void *Context) { (void)Context; }
static uint64_t Clock(void *Context) { (void)Context; return Now; }

static const STATION_OS Os = {
    .NowUs = Clock,
    .Complete = Complete, .Indicate = Indicate, .ReserveReceive = ReserveReceive, .CommitReceive = CommitReceive, .ReceiveFull = ReceiveFull, .TransmitReady = TransmitReady,
    .Link = LinkState, .Record = Nothing, .Fault = Nothing,
};
static const MTK_WLAN_CAPABILITIES Caps = {.Sae = true, .ManagementFrameProtection = true};
static const uint8_t Own[6] = {2, 0, 0, 0, 0, 0x11};

static void Command(uint16_t Id, const void *Parameters)
{
    _Alignas(8) uint8_t Buffer[64] = {0};
    WDI_MESSAGE_HEADER *Header = (void *)Buffer;
    Header->PortId = PORT;
    Header->TransactionId = ++Transaction;
    Input = Parameters;
    StationCommand(&Station, &Transaction, Id, Buffer, sizeof(Buffer), sizeof(Buffer));
    CHECK(Header->PortId == PORT && Header->TransactionId == Transaction);
    Input = NULL;
}

static void Tick(uint64_t Ms) { Now += Ms * 1000; StationTick(&Station); }

static void Start(void)
{
    Link = Idle, Scanning = false;
    ConnectStatus = MtkWlanPending;
    SendStatus = TransmitStatus = MtkWlanOk;
    memcpy(CoreAddress, Own, sizeof(Own));
    StationStarted(&Station, &Core, &Caps, Own);
    Tick(0);
}

static void Fresh(void)
{
    memset(&Diag, 0, sizeof(Diag));
    StationSetWdiVersion(0x1234);
    StationInit(&Station, &Os, &Diag);
    StationSetPort(&Station, PORT);
    Start();
    EXPECT("core-radio:1 power:2 filter:c list:0:0 ");
}

/* ---- Connect parameters -------------------------------------------------- */

static uint8_t BeaconOpen[] = {
    [8] = 100, [10] = 1,
    [12] = 0, [13] = 2, 'A', 'P', [16] = 1, [17] = 1, 0x82, [19] = 3, [20] = 1, 6
};
static uint8_t BeaconWpa2[] = {
    [8] = 100, [10] = 0x11,
    [12] = 0, [13] = 2, 'A', 'P', [16] = 1, [17] = 1, 0x82, [19] = 3, [20] = 1, 6,
    [22] = 48, [23] = 20, [24] = 1, [25] = 0,
    [26] = 0, [27] = 0x0f, [28] = 0xac, [29] = 4,
    [30] = 1, [31] = 0, [32] = 0, [33] = 0x0f, [34] = 0xac, [35] = 4,
    [36] = 1, [37] = 0, [38] = 0, [39] = 0x0f, [40] = 0xac, [41] = 2,
    [42] = 0, [43] = 0
};
static uint8_t BeaconWpa3[] = {
    [8] = 100, [10] = 0x11,
    [12] = 0, [13] = 2, 'A', 'P', [16] = 1, [17] = 1, 0x82, [19] = 3, [20] = 1, 6,
    [22] = 48, [23] = 20, [24] = 1, [25] = 0,
    [26] = 0, [27] = 0x0f, [28] = 0xac, [29] = 4,
    [30] = 1, [31] = 0, [32] = 0, [33] = 0x0f, [34] = 0xac, [35] = 4,
    [36] = 1, [37] = 0, [38] = 0, [39] = 0x0f, [40] = 0xac, [41] = 8,
    [42] = 0xc0, [43] = 0
};
static uint8_t Pmkid[16] = {9}, CommonIe[4] = {0xdd, 2, 1, 1}, BssIe[4] = {0xdd, 2, 2, 2}, Ssid[2] = {'A', 'P'};
static WDI_SSID SsidList = {2, Ssid, FALSE};
static WDI_CONNECT_BSS_ENTRY_CONTAINER Bss[2];
static WDI_AUTH_ALGORITHM Auth;
static WDI_CIPHER_ALGORITHM Cipher;
static WDI_TASK_CONNECT_PARAMETERS Connect;

static void Network(WDI_AUTH_ALGORITHM Algorithm, unsigned Count)
{
    memset(&Connect, 0, sizeof(Connect));
    memset(Bss, 0, sizeof(Bss));
    Auth = Algorithm;
    Cipher = Algorithm == WDI_AUTH_ALGO_80211_OPEN ? WDI_CIPHER_ALGO_NONE : WDI_CIPHER_ALGO_CCMP;
    Connect.ConnectParameters.ConnectionSettings.MFPEnabled = Algorithm == WDI_AUTH_ALGO_WPA3_SAE;
    Connect.ConnectParameters.SSIDList.ElementCount = 1;
    Connect.ConnectParameters.SSIDList.pElements = &SsidList;
    Connect.ConnectParameters.AuthenticationAlgorithms.ElementCount = 1;
    Connect.ConnectParameters.AuthenticationAlgorithms.pElements = &Auth;
    Connect.ConnectParameters.UnicastCipherAlgorithms.ElementCount = 1;
    Connect.ConnectParameters.UnicastCipherAlgorithms.pElements = &Cipher;
    Connect.ConnectParameters.MulticastCipherAlgorithms.ElementCount = 1;
    Connect.ConnectParameters.MulticastCipherAlgorithms.pElements = &Cipher;
    Connect.ConnectParameters.Optional.AssociationRequestVendorIE_IsPresent = 1;
    Connect.ConnectParameters.AssociationRequestVendorIE.ElementCount = sizeof(CommonIe);
    Connect.ConnectParameters.AssociationRequestVendorIE.pElements = CommonIe;
    Connect.PreferredBSSEntryList.ElementCount = Count;
    Connect.PreferredBSSEntryList.pElements = Bss;
    for (unsigned Index = 0; Index < Count; ++Index) {
        Bss[Index].BSSID.Address[5] = (UINT8)(0xa0 + Index);
        Bss[Index].Optional.BeaconFrame_IsPresent = 1; /* the WDK TLV parser sets Optional with ElementCount */
        uint8_t *Beacon = Algorithm == WDI_AUTH_ALGO_80211_OPEN ? BeaconOpen :
                          Algorithm == WDI_AUTH_ALGO_WPA3_SAE ? BeaconWpa3 : BeaconWpa2;
        Bss[Index].BeaconFrame.ElementCount = Algorithm == WDI_AUTH_ALGO_80211_OPEN ?
                                               sizeof(BeaconOpen) :
                                               Algorithm == WDI_AUTH_ALGO_WPA3_SAE ?
                                               sizeof(BeaconWpa3) : sizeof(BeaconWpa2);
        Bss[Index].BeaconFrame.pElements = Beacon;
        Bss[Index].ChannelInfo.BandId = WDI_BAND_ID_2400;
        Bss[Index].ChannelInfo.ChannelNumber = 6;
        Bss[Index].SignalInfo.RSSI = -50;
    }
}

static void Data(uint16_t EtherType, uint8_t Exemption, const char *Text)
{
    uint8_t Frame[60] = {0x08, 0x01, [24] = 0xaa, 0xaa, 3, 0, 0, 0, (uint8_t)(EtherType >> 8), (uint8_t)EtherType};
    CHECK(StationTransmit(&Station, Frame, sizeof(Frame), Exemption, WmmPriority, 1) == TransmitStatus);
    EXPECT(Text);
}

static void Received(uint16_t EtherType, uint32_t Flags, const char *Text)
{
    uint8_t Frame[60] = {[12] = (uint8_t)(EtherType >> 8), (uint8_t)EtherType};
    Station.Events.Receive(&Station, Frame, sizeof(Frame), Flags);
    EXPECT(Text);
}

/* ---- Tests ---------------------------------------------------------------- */

static void Report(int Rssi)
{
    uint8_t Frame[60] = {0};
    const MTK_WLAN_BSS_REPORT Bssid = {.Channel = {MtkWlanBand2G, 1}, .RssiDbm = (int8_t)Rssi, .Frame = Frame, .FrameBytes = sizeof(Frame)};
    Station.Events.BssReport(&Station, &Bssid);
}

static void Scans(void)
{
    WDI_SCAN_PARAMETERS Scan = {0};
    Scan.ScanModeParameters.ScanRepeatCount = 2;
    Fresh();
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3 scan:0:0 ");
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3:80000011 ");
    Report(-40), Report(-41);
    EXPECT("bss:-40 bss:-41 ");
    Report(-42);                                    /* three entries go out at once */
    EXPECT("bss:-42 list+40 ");
    Report(-43);
    Tick(100);
    EXPECT("bss:-43 ");
    Tick(500);
    EXPECT("list+24 ");
    ScanEnds(MtkWlanOk);
    Tick(100);
    EXPECT("scan:0:0 ");
    ScanEnds(MtkWlanOk);
    EXPECT("scan-complete ");
    /* An abort ends exactly the scan it names. WiFiCx names the task with its message id. */
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3 scan:0:0 ");
    WDI_TASK_ABORT_PARAMETERS Abort = {{WDI_TASK_SCAN, Transaction + 9, PORT}};
    Command(WDI_ABORT_TASK, &Abort);
    EXPECT("m3 ");
    Abort.CancelParameters.OriginalTransactionId = Transaction - 1;
    Command(WDI_ABORT_TASK, &Abort);
    EXPECT("scan-complete:c0000240 m3 ");
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3 scan:0:0 ");
    ScanEnds(MtkWlanTimeout);
    EXPECT("scan-complete:c00000b5 ");
    CHECK(Diag.ScanFailures == 1);

    /* An aborted roam still ends the old link: the next scan waits for it. */
    Network(WDI_AUTH_ALGO_80211_OPEN, 1);
    Command(WDI_TASK_CONNECT, &Connect);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    Log[0] = 0;
    WDI_TASK_ROAM_PARAMETERS Roam = {.ConnectParameters = Connect.ConnectParameters,
                                     .PreferredBSSEntryList = Connect.PreferredBSSEntryList};
    Command(WDI_TASK_ROAM, &Roam);
    Abort.CancelParameters = (WDI_CANCEL_PARAMETERS_STRUCT){OID_WDI_TASK_ROAM, Transaction, PORT};
    Command(WDI_ABORT_TASK, &Abort);
    EXPECT("deauth:3 m3 roam-complete:c0000240 m3 ");
    Command(WDI_TASK_SCAN, &Scan);
    Tick(100);
    EXPECT("m3 ");
    Left();
    EXPECT("link:0:0 disassociated:a0:7 scan:0:0 ");
}

static void ReportConnectBss(WDI_AUTH_ALGORITHM Algorithm, uint8_t BssidTail)
{
    const uint8_t *Body = Algorithm == WDI_AUTH_ALGO_80211_OPEN ? BeaconOpen :
                          Algorithm == WDI_AUTH_ALGO_WPA3_SAE ? BeaconWpa3 : BeaconWpa2;
    const uint16_t BodyBytes = Algorithm == WDI_AUTH_ALGO_80211_OPEN ?
                               sizeof(BeaconOpen) : Algorithm == WDI_AUTH_ALGO_WPA3_SAE ?
                               sizeof(BeaconWpa3) : sizeof(BeaconWpa2);
    uint8_t Frame[24 + sizeof(BeaconWpa2)] = {0};
    Frame[0] = 0x80;
    Frame[15] = Frame[21] = BssidTail;
    memcpy(Frame + 24, Body, BodyBytes);
    MTK_WLAN_BSS_REPORT Report = {
        .Channel = {MtkWlanBand2G, 6}, .RssiDbm = -48, .BeaconInterval = 100,
        .Capability = Algorithm == WDI_AUTH_ALGO_80211_OPEN ? 1 : 0x11,
        .Ies = Body + 12, .IeBytes = (uint16_t)(BodyBytes - 12U),
        .Frame = Frame, .FrameBytes = (uint16_t)(24U + BodyBytes)
    };
    Report.Bssid[5] = BssidTail;
    Station.Events.BssReport(&Station, &Report);
}

static void OptionalConnectBssFrames(WDI_AUTH_ALGORITHM Algorithm, bool Truncated)
{
    WDI_SCAN_PARAMETERS Scan = {0};
    Scan.ScanModeParameters.ScanRepeatCount = 1;
    Fresh();
    Network(Algorithm, 1);
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3 scan:0:0 ");
    ReportConnectBss(Algorithm, 0xa0);
    ScanEnds(MtkWlanOk);
    Log[0] = 0;

    Network(Algorithm, 1);
    Bss[0].Optional.BeaconFrame_IsPresent = 0;
    if (Truncated) {
        /* WiFiCx returned a beacon TLV whose body cannot be decoded. */
        Bss[0].Optional.BeaconFrame_IsPresent = 1;
        Bss[0].BeaconFrame.ElementCount = 11;
    } else {
        Bss[0].BeaconFrame = (WDI_BYTE_BLOB){0};
    }
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT(Algorithm == WDI_AUTH_ALGO_WPA3_SAE ? "m3 connect:a0:sae sae:a0:0 " : "m3 connect:a0 ");
    CHECK(Join.Channel.Band == MtkWlanBand2G && Join.Channel.Number == 6 &&
          Join.BeaconInterval == 100 && Join.Capability == 0x11 &&
          Join.BssIeBytes == sizeof(BeaconWpa2) - 12U &&
          !memcmp(Join.BssIes, Algorithm == WDI_AUTH_ALGO_WPA3_SAE ? BeaconWpa3 + 12 : BeaconWpa2 + 12,
                  Join.BssIeBytes));
    CHECK(Join.PairwiseCipher == MTK_WLAN_CIPHER_CCMP && Join.GroupCipher == MTK_WLAN_CIPHER_CCMP &&
          Join.Akm == (Algorithm == WDI_AUTH_ALGO_WPA3_SAE ? MTK_WLAN_AKM_SAE : MTK_WLAN_AKM_PSK) &&
          Join.ManagementFrameProtection == (Algorithm == WDI_AUTH_ALGO_WPA3_SAE));
    CHECK(Station.ConnectRecordValid && Station.ConnectRecordStage == StationConnectStageJoining &&
          Station.ConnectRecordStatus == STATUS_PENDING && Station.ConnectRecordCandidates == 1);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT("result:a0:0:assoc6 link:1:0 connect-complete ");
    CHECK(Station.ConnectRecordStage == StationConnectStageAssociation &&
          Station.ConnectRecordStatus == STATUS_SUCCESS);
}

static void CachedBssRestrictions(void)
{
    WDI_SCAN_PARAMETERS Scan = {0};
    Scan.ScanModeParameters.ScanRepeatCount = 1;
    Fresh();
    Network(WDI_AUTH_ALGO_RSNA_PSK, 1);
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3 scan:0:0 ");
    ReportConnectBss(WDI_AUTH_ALGO_RSNA_PSK, 0xa0);
    ScanEnds(MtkWlanOk);
    Log[0] = 0;

    Network(WDI_AUTH_ALGO_RSNA_PSK, 1);
    Bss[0].Optional.BeaconFrame_IsPresent = 0;
    Bss[0].BeaconFrame = (WDI_BYTE_BLOB){0};
    Bss[0].BSSID.Address[5] = 0xa1;
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 scan:0:1:passive ");
    ReportConnectBss(WDI_AUTH_ALGO_RSNA_PSK, 0xa0);
    ScanEnds(MtkWlanOk);
    StationAdvance(&Station);
    EXPECT("result:a1:2 connect-complete:c0000185 ");
    CHECK(Station.ConnectRecordStage == StationConnectStageAssociation &&
          Station.ConnectRecordStatus == (uint32_t)STATUS_IO_TIMEOUT);

    Network(WDI_AUTH_ALGO_RSNA_PSK, 1);
    Bss[0].Optional.BeaconFrame_IsPresent = 0;
    Bss[0].BeaconFrame = (WDI_BYTE_BLOB){0};
    Ssid[0] = 'N';
    Ssid[1] = 'O';
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 scan:0:1:passive ");
    ReportConnectBss(WDI_AUTH_ALGO_RSNA_PSK, 0xa0);
    ScanEnds(MtkWlanOk);
    StationAdvance(&Station);
    EXPECT("result:a0:2 connect-complete:c0000185 ");
    CHECK(Station.ConnectRecordStage == StationConnectStageAssociation &&
          Station.ConnectRecordStatus == (uint32_t)STATUS_IO_TIMEOUT);
    Ssid[0] = 'A';
    Ssid[1] = 'P';
}

static void ConnectAfterScanCacheEviction(WDI_AUTH_ALGORITHM Algorithm)
{
    WDI_SCAN_PARAMETERS Scan = {0};
    Scan.ScanModeParameters.ScanRepeatCount = 1;
    Fresh();
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3 scan:0:0 ");
    ScanContextBytes = 0;
    CaptureScanContext = true;
    ReportConnectBss(Algorithm, 0xa0);
    for (uint8_t Index = 1; Index <= STATION_BSS_CACHE_ENTRIES; ++Index)
        ReportConnectBss(Algorithm, Index);
    CaptureScanContext = false;
    ScanEnds(MtkWlanOk);
    Log[0] = 0;

    Network(Algorithm, 1);
    Bss[0].Optional.BeaconFrame_IsPresent = 0;
    Bss[0].BeaconFrame = (WDI_BYTE_BLOB){0};
    Bss[0].Optional.DeviceSpecificContext_IsPresent = ScanContextBytes != 0;
    Bss[0].DeviceSpecificContext = (WDI_BYTE_BLOB){.ElementCount = ScanContextBytes, .pElements = ScanContext};

    // A context supplied for a different channel must not stand in for the observation.
    Bss[0].ChannelInfo.ChannelNumber = 1;
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 scan:0:1:passive ");
    CHECK(Station.ConnectRecordStage == StationConnectStageDiscovery && Diag.Connects == 0);
    CHECK(Station.ConnectRecordHostBss == 1 && Station.ConnectRecordMissingBssData == 1);
    CHECK(LastScan.Channels[0].Number == 1);
    ReportConnectBss(Algorithm, 0xa0);
    ScanEnds(MtkWlanOk);
    StationAdvance(&Station);
    EXPECT("result:a0:2 connect-complete:c0000185 ");

    Bss[0].ChannelInfo.ChannelNumber = 6;
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 connect:a0 ");
    CHECK(Join.Channel.Number == 6 && Join.BeaconInterval == 100 &&
          Join.Capability == (Algorithm == WDI_AUTH_ALGO_80211_OPEN ? 1 : 0x11));
    CHECK(Station.ConnectRecordHostBss == 1 && Station.ConnectRecordMissingBssData == 0);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT(Algorithm == WDI_AUTH_ALGO_80211_OPEN ?
           "result:a0:0:open:assoc6 link:1:0 connect-complete " :
           "result:a0:0:assoc6 link:1:0 connect-complete ");
}

static void ConnectBssidPolicy(WDI_AUTH_ALGORITHM Algorithm)
{
    Fresh();
    Network(Algorithm, 2);
    WDI_MAC_ADDRESS Allowed = {0}, Disallowed = {0};
    memcpy(Allowed.Address, Bss[0].BSSID.Address, sizeof(Allowed.Address));
    memcpy(Disallowed.Address, Bss[0].BSSID.Address, sizeof(Disallowed.Address));
    WDI_CONNECT_PARAMETERS_CONTAINER *JoinParameters = &Connect.ConnectParameters;
    JoinParameters->Optional.AllowedBSSIDs_IsPresent = 1;
    JoinParameters->AllowedBSSIDs.ElementCount = 1;
    JoinParameters->AllowedBSSIDs.pElements = &Allowed;
    JoinParameters->Optional.DisallowedBSSIDs_IsPresent = 1;
    JoinParameters->DisallowedBSSIDs.ElementCount = 1;
    JoinParameters->DisallowedBSSIDs.pElements = &Disallowed;

    // The only specifically allowed BSSID is also disallowed.
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3:c00000bb ");
    CHECK(!Diag.Connects && Station.ConnectRecordCandidates == 0);

    // A broadcast allowance preserves host candidate selection and the deny list.
    memset(Allowed.Address, 0xff, sizeof(Allowed.Address));
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 connect:a1 ");
    CHECK(Diag.Connects == 1 && Station.ConnectRecordCandidates == 1);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT(Algorithm == WDI_AUTH_ALGO_80211_OPEN ?
           "result:a1:0:open:assoc6 link:1:0 connect-complete " :
           "result:a1:0:assoc6 link:1:0 connect-complete ");
}

static void MissingConnectBssFrame(WDI_AUTH_ALGORITHM Algorithm)
{
    Fresh();
    Network(Algorithm, 1);
    Bss[0].Optional.BeaconFrame_IsPresent = 0;
    Bss[0].BeaconFrame = (WDI_BYTE_BLOB){0};
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 scan:0:1:passive ");
    CHECK(Scanning && Station.Connect.Active && !Diag.Connects &&
          !memcmp(LastScan.Bssid, Bss[0].BSSID.Address, sizeof(LastScan.Bssid)) &&
          LastScan.Channels[0].Band == MtkWlanBand2G && LastScan.Channels[0].Number == 6);

    ReportConnectBss(Algorithm, 0xa1);
    EXPECT("");
    ReportConnectBss(Algorithm, 0xa0);
    ScanEnds(MtkWlanOk);
    StationAdvance(&Station);
    EXPECT("connect:a0 ");
    CHECK(Join.BeaconInterval == 100 && Join.Capability == (Algorithm == WDI_AUTH_ALGO_80211_OPEN ? 1 : 0x11));
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT(Algorithm == WDI_AUTH_ALGO_80211_OPEN ?
           "result:a0:0:open:assoc6 link:1:0 connect-complete " :
           "result:a0:0:assoc6 link:1:0 connect-complete ");
}

static void AbortConnectDiscovery(void)
{
    Fresh();
    Network(WDI_AUTH_ALGO_80211_OPEN, 1);
    Bss[0].Optional.BeaconFrame_IsPresent = 0;
    Bss[0].BeaconFrame = (WDI_BYTE_BLOB){0};
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 scan:0:1:passive ");
    WDI_TASK_ABORT_PARAMETERS Abort = {{WDI_TASK_CONNECT, Transaction, PORT}};
    Command(WDI_ABORT_TASK, &Abort);
    EXPECT("connect-complete:c0000240 m3 ");
    CHECK(!Scanning && !Station.ConnectScanActive && !Station.Connect.Active);
    ReportConnectBss(WDI_AUTH_ALGO_80211_OPEN, 0xa0);
    StationAdvance(&Station);
    EXPECT("");
    CHECK(!Diag.Connects && Link == Idle);
}

static void OpenNetwork(void)
{
    Fresh();
    Network(WDI_AUTH_ALGO_80211_OPEN, 2);
    Bss[1].Optional.AssociationRequestVendorIE_IsPresent = 1;
    Bss[1].AssociationRequestVendorIE.ElementCount = sizeof(BssIe);
    Bss[1].AssociationRequestVendorIE.pElements = BssIe;
    ConnectStatus = MtkWlanUnsupported;             /* the first BSS is refused at once */
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 connect:a0 result:a0:2 connect:a1 ");
    CHECK(Join.RssiDbm == -50 && Join.AssocIeBytes == 8 && !memcmp(JoinIes, CommonIe, 4) && !memcmp(JoinIes + 4, BssIe, 4));
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT("result:a1:0:open:assoc6 link:1:0 connect-complete ");
    WmmPriority = 6;
    Data(0x800, 0, "tx ");
    CHECK(LastWmmPriority == 6);
    WmmPriority = 0;
    Received(0x800, MTK_WLAN_RX_UNPROTECTED, "rx:78 ");
    CHECK(!Station.Events.ReceiveFull(&Station) && (Full = true, Station.Events.ReceiveFull(&Station)));
    Full = false;
    CHECK(Diag.Connects == 2 && Diag.ConnectFailures == 1 && Diag.Connected == 1);

    Station.Events.LinkQuality(&Station, -50, 54000);
    EXPECT("link:1:54000 quality:100:54000 ");
    Station.Events.LinkQuality(&Station, -52, 54000);
    EXPECT("");
    Station.Events.LinkQuality(&Station, -53, 54000);
    EXPECT("quality:94:54000 ");
    Command(WDI_GET_AUTO_POWER_SAVE, NULL);
    EXPECT("save:1:16:102ms:1+0:1+0 m3 ");
    WDI_SET_CONNECTION_QUALITY_PARAMETERS Hint = {.Quality = WDI_CONNECTION_QUALITY_LOW_LATENCY};
    Command(WDI_SET_CONNECTION_QUALITY, &Hint);
    Station.Events.LinkQuality(&Station, -54, 54000);
    EXPECT("power:0 m3 quality:92:54000 ");
    Command(WDI_GET_AUTO_POWER_SAVE, NULL);
    EXPECT("save:0:0:102ms:1+0:1+0 m3 ");
    Hint.Quality = WDI_CONNECTION_QUALITY_HIGH_THROUGHPUT;
    Command(WDI_SET_CONNECTION_QUALITY, &Hint);
    EXPECT("power:0 m3 ");
    Hint.Quality = WDI_CONNECTION_QUALITY_AUTO_POWER_SAVE;
    Command(WDI_SET_CONNECTION_QUALITY, &Hint);
    EXPECT("power:2 m3 ");
    Command(WDI_GET_AUTO_POWER_SAVE, NULL);
    EXPECT("save:1:16:102ms:1+0:1+0 m3 ");
    Hint.Quality = WDI_CONNECTION_QUALITY_NO_POWER_SAVE;
    Command(WDI_SET_CONNECTION_QUALITY, &Hint);
    EXPECT("power:0 m3 ");

    /* The queue waits until the core takes frames again, for whatever reason. */
    TransmitStatus = MtkWlanBusy;
    Data(0x800, 0, "tx ");
    Station.Events.TransmitComplete(&Station, 1, MtkWlanOk);
    StationAdvance(&Station);
    EXPECT("");
    TransmitStatus = MtkWlanOk;
    StationAdvance(&Station);
    EXPECT("tx-ready ");
    StationAdvance(&Station);
    EXPECT("");

    /* Roaming reports the old AP first. */
    WDI_TASK_ROAM_PARAMETERS Roam = {.ConnectParameters = Connect.ConnectParameters,
                                     .PreferredBSSEntryList = Connect.PreferredBSSEntryList};
    Command(WDI_TASK_ROAM, &Roam);
    EXPECT("deauth:3 m3 ");
    Tick(100);
    EXPECT("");
    Left();
    EXPECT("link:0:54000 disassociated:a1:7 connect:a0 ");
    CHECK(Join.CurrentAp[5] == 0xa1);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT("result:a0:0:open:assoc6 link:1:0 roam-complete ");

    WDI_TASK_DISCONNECT_PARAMETERS Leave = {.DisconnectParameters = {.Disassociation80211Reason = 8}};
    Command(WDI_TASK_DISCONNECT, &Leave);
    EXPECT("deauth:8 m3 ");
    Command(WDI_TASK_DISCONNECT, &Leave);
    Tick(100);
    EXPECT("m3:80000011 ");
    Left();
    EXPECT("link:0:0 disassociated:a0:7 disconnect-complete ");
    CHECK(Diag.LastReasonCode == 8);
    Data(0x800, 0, "");
    Command(WDI_TASK_DISCONNECT, &Leave);
    EXPECT("m3 disconnect-complete ");
}

static void Wpa2(void)
{
    uint8_t Material[16] = {5};
    Fresh();
    Network(WDI_AUTH_ALGO_RSNA_PSK, 1);
    Command(WDI_TASK_CONNECT, &Connect);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT("m3 connect:a0 result:a0:0:assoc6 link:1:0 connect-complete ");
    Data(0x800, 0, "");                             /* the port is closed */
    WmmPriority = 6;
    Data(0x888e, DOT11_EXEMPT_ON_KEY_MAPPING_KEY_UNAVAILABLE, "tx:exempt ");
    CHECK(LastWmmPriority == 0);
    WmmPriority = 0;
    Received(0x888e, MTK_WLAN_RX_EAPOL | MTK_WLAN_RX_UNPROTECTED, "rx:78 ");
    Received(0x800, 0, "");
    WDI_SET_ADD_CIPHER_KEYS_CONTAINER Entry = {.CipherKeyTypeInfo = {.CipherAlgorithm = WDI_CIPHER_ALGO_CCMP,
        .KeyType = WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY}, .CCMPKey = {16, Material, FALSE}};
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS Keys = {.SetCipherKey = {1, &Entry, FALSE}};
    Command(WDI_SET_ADD_CIPHER_KEYS, &Keys);
    EXPECT("key:0:0 port:1 m3 ");
    CHECK(SetKey.Key[0] == 5 && !Material[0] && SetKey.Peer[5] == 0xa0);
    Data(0x800, 0, "tx ");
    Data(0x800, DOT11_EXEMPT_ON_KEY_MAPPING_KEY_UNAVAILABLE, "tx ");
    Data(0x88b4, DOT11_EXEMPT_ALWAYS, "tx:exempt ");
    NoSlot = true;
    Received(0x800, 0, "");
    NoSlot = false;
    Received(0x800, 0, "rx:78 ");
    Received(0x800, MTK_WLAN_RX_UNPROTECTED, "");
    /* The AP leaves or goes silent: one report, and the keys are gone. */
    const uint8_t Frames[][26] = {{0xc0, [24] = 7}, {0xa0, [24] = 8}};
    const char *const Reports[] = {"link:0:0 disassociated:a0:13:deauth ", "link:0:0 disassociated:a0:14:disassoc ",
                                   "link:0:0 disassociated:a0:62 "};
    for (unsigned Index = 0; Index < 3; ++Index) {
        if (Index) {
            Command(WDI_TASK_CONNECT, &Connect);
            JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
            Log[0] = 0;
        }
        Link = Idle;
        Station.Events.Disconnected(&Station, (uint16_t)(7 + Index), false, Index < 2 ? Frames[Index] : NULL, Index < 2 ? 26 : 0);
        EXPECT(Reports[Index]);
        CHECK(!Station.PairwiseKey && Diag.LastReasonCode == 7 + Index);
    }

    /* What the AP answered goes along. */
    const uint8_t Refused[30] = {0xb0}, Later[37] = {0x10, [26] = 30, [30] = 56, 5, 3, 0x10, 0x27};
    Command(WDI_TASK_CONNECT, &Connect);
    JoinAnswer(MtkWlanDeviceError, MtkWlanPhaseAuthentication, 13, Refused, sizeof(Refused));
    EXPECT("m3 connect:a0 result:a0:44:auth6 connect-complete:c0000185 ");
    Command(WDI_TASK_CONNECT, &Connect);
    JoinAnswer(MtkWlanDeviceError, MtkWlanPhaseAssociation, 30, Later, sizeof(Later));
    EXPECT("m3 connect:a0 result:a0:54:assoc13:comeback10000 connect-complete:c0000185 ");
    Command(WDI_TASK_CONNECT, &Connect);
    JoinAnswer(MtkWlanDeviceError, MtkWlanPhaseAssociation, 30, Later, 33);     /* cut off */
    EXPECT("m3 connect:a0 result:a0:54:assoc9 connect-complete:c0000185 ");
}

static void Sae(WDI_SAE_REQUEST_TYPE Type, uint8_t Bssid, const char *Text)
{
    uint8_t Scalar[8] = {1}, Element[8] = {2};
    WDI_SET_SAE_AUTH_PARAMS_COMMAND Params = {.SAERequestType = Type};
    Params.BssId.Address[5] = Bssid;
    Params.Optional.SAECommitParams_IsPresent = Type == WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS;
    Params.SAECommitParams.FiniteCyclicGroup = 19;
    Params.SAECommitParams.Scalar = (WDI_BYTE_BLOB){sizeof(Scalar), Scalar, FALSE};
    Params.SAECommitParams.Element = (WDI_BYTE_BLOB){sizeof(Element), Element, FALSE};
    Params.Optional.SAEConfirmParams_IsPresent = Type == WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS;
    Params.SAEConfirmParams.SendConfirm = 1;
    Params.SAEConfirmParams.Confirm = (WDI_BYTE_BLOB){sizeof(Scalar), Scalar, FALSE};
    Command(WDI_SET_SAE_AUTH_PARAMS, &Params);
    EXPECT(Text);
}

static void Answer(uint16_t Number, const char *Text)
{
    uint8_t Frame[60] = {[24] = 3, [26] = (uint8_t)Number};
    Station.Events.AuthenticationReceived(&Station, Frame, sizeof(Frame));
    EXPECT(Text);
}

static void Wpa3(bool MissingBeacon)
{
    Fresh();
    Network(WDI_AUTH_ALGO_WPA3_SAE, 1);
    if (MissingBeacon) {
        Bss[0].Optional.BeaconFrame_IsPresent = 0;
        Bss[0].BeaconFrame = (WDI_BYTE_BLOB){0};
    }
    Command(WDI_TASK_CONNECT, &Connect);
    if (MissingBeacon) {
        EXPECT("m3 scan:0:1:passive ");
        ReportConnectBss(WDI_AUTH_ALGO_WPA3_SAE, 0xa0);
        ScanEnds(MtkWlanOk);
        StationAdvance(&Station);
        EXPECT("connect:a0:sae sae:a0:0 ");
    } else {
        EXPECT("m3 connect:a0:sae sae:a0:0 ");
    }
    CHECK(Join.ManagementFrameProtection && Join.Akm == MTK_WLAN_AKM_SAE);
    SendStatus = MtkWlanNotReady;                   /* no channel yet */
    Sae(WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS, 0xa0, "m3 ");
    SendStatus = MtkWlanOk;
    Tick(100);
    EXPECT("auth:1:18 ");
    CHECK(Sent[0] == 19 && Sent[2] == 1 && Sent[10] == 2);
    Tick(500);
    EXPECT("");
    Tick(100);                                      /* 512 TU without an answer: once more */
    EXPECT("auth:1:18 ");
    Tick(600), Tick(600);
    EXPECT("");
    Answer(1, "sae:a0:1 ");
    Sae(WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS, 0xa1, "m3:c0010015 ");
    Sae(WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS, 0xa0, "m3 auth:2:10 ");
    Tick(600);                                      /* the OS makes a new confirm */
    EXPECT("sae:a0:4 ");
    Sae(WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS, 0xa0, "m3 auth:2:10 ");
    Answer(2, "sae:a0:2 ");
    Tick(600);
    EXPECT("");
    Sae(WDI_SAE_REQUEST_TYPE_SUCCESS, 0xa0, "associate m3 ");
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    EXPECT("result:a0:0:assoc6 link:1:0 connect-complete ");
    Sae(WDI_SAE_REQUEST_TYPE_SUCCESS, 0xa0, "m3:c00000a3 ");
}

static void Wpa3Failures(void)
{
    /* The OS rejects one BSS, the other does not answer. */
    Fresh();
    Network(WDI_AUTH_ALGO_WPA3_SAE, 2);
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 connect:a0:sae sae:a0:0 ");
    Sae(WDI_SAE_REQUEST_TYPE_FAILURE, 0xa0, "result:a0:45 m3 connect:a1:sae sae:a1:0 ");
    JoinEnds(MtkWlanTimeout, MtkWlanPhaseAuthentication);
    EXPECT("sae:a1:3:status result:a1:41 connect-complete:c00000b5 ");

    /* A cached PMKID goes without SAE, and with SAE once the AP refused it. */
    Fresh();
    Network(WDI_AUTH_ALGO_WPA3_SAE, 1);
    Bss[0].Optional.PMKID_IsPresent = 1;
    Bss[0].PMKID = (WDI_BYTE_BLOB){sizeof(Pmkid), Pmkid, FALSE};
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 connect:a0:pmkid ");
    Sae(WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS, 0xa0, "m3:c00000a3 ");
    const uint8_t Refused[30] = {0x30, [26] = 53};
    JoinAnswer(MtkWlanDeviceError, MtkWlanPhaseAssociation, 53, Refused, sizeof(Refused));
    Tick(100);
    EXPECT("result:a0:54:again:assoc6 connect:a0:sae sae:a0:0 ");
    Tick(10000);                                    /* the connect task's time is up */
    EXPECT("result:a0:5 connect-complete:c00000b5 ");
}

static void Settings(void)
{
    WDI_SCAN_PARAMETERS Scan = {.ScanModeParameters = {.ScanRepeatCount = 1}};
    WDI_SET_RADIO_STATE_PARAMETERS Radio = {0};
    Fresh();
    Network(WDI_AUTH_ALGO_80211_OPEN, 1);
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 connect:a0 ");
    Command(WDI_TASK_SET_RADIO_STATE, &Radio);
    EXPECT("result:a0:5 connect-complete:c0000240 m3 core-radio:0 radio:0 radio-complete ");
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3:c00000a3 ");
    CHECK(!Diag.RadioOn);
    Radio.SoftwareRadioState = 1;
    Command(WDI_TASK_SET_RADIO_STATE, &Radio);
    EXPECT("m3 core-radio:1 radio:1 radio-complete ");
    /* A link ends before the radio does. */
    Command(WDI_TASK_CONNECT, &Connect);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    Log[0] = 0;
    Radio.SoftwareRadioState = 0;
    Command(WDI_TASK_SET_RADIO_STATE, &Radio);
    EXPECT("deauth:3 m3 ");
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3:c00000a3 ");
    Left();
    EXPECT("link:0:0 disassociated:a0:7 core-radio:0 radio:0 radio-complete ");
    Radio.SoftwareRadioState = 1;
    Command(WDI_TASK_SET_RADIO_STATE, &Radio);
    EXPECT("m3 core-radio:1 radio:1 radio-complete ");

    WDI_MAC_ADDRESS Group[MTK_WLAN_MAX_MULTICAST + 1] = {0};
    Group[2].Address[5] = 0x33;
    WDI_SET_MULTICAST_LIST_PARAMETERS List = {.Optional = {1}, .MulticastList = {3, Group, FALSE}};
    WDI_SET_RECEIVE_PACKET_FILTER_PARAMETERS Filter = {WDI_PACKET_FILTER_DIRECTED | WDI_PACKET_FILTER_MULTICAST |
                                                       WDI_PACKET_FILTER_BROADCAST | WDI_PACKET_FILTER_PROMISCUOUS};
    Command(WDI_SET_RECEIVE_PACKET_FILTER, &Filter);
    EXPECT("filter:b list:0:0 m3 ");
    Command(WDI_SET_MULTICAST_LIST, &List);
    EXPECT("filter:b list:3:33 m3 ");
    List.MulticastList.ElementCount = MTK_WLAN_MAX_MULTICAST + 1;
    Command(WDI_SET_MULTICAST_LIST, &List);
    EXPECT("filter:f list:0:0 m3 ");

    /* A dot11 reset ends scan and link, and empties the list only with the MIB. */
    WDI_TASK_DOT11_RESET_PARAMETERS Reset = {.Optional = {.ResetMACAddress_IsPresent = 1}};
    Reset.ResetMACAddress.Address[5] = 0x55;
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3 scan:0:0 ");
    Command(WDI_TASK_DOT11_RESET, &Reset);
    EXPECT("scan-complete:c0000240 m3 address:55 filter:f list:0:0 reset-complete ");
    Command(WDI_TASK_CONNECT, &Connect);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    Log[0] = 0;
    Reset.ResetMACAddress.Address[5] = 0x66;
    Reset.Dot11ResetParameters.SetDefaultMIB = 1;
    Command(WDI_TASK_DOT11_RESET, &Reset);
    EXPECT("deauth:3 m3 ");
    Left();
    EXPECT("link:0:0 disassociated:a0:7 address:66 filter:b list:0:0 reset-complete ");
    Reset.ResetMACAddress.Address[0] = 1;
    Command(WDI_TASK_DOT11_RESET, &Reset);
    EXPECT("m3:c0010015 ");
    WDI_SET_CONNECTION_QUALITY_PARAMETERS Hint = {.Quality = WDI_CONNECTION_QUALITY_NO_POWER_SAVE};
    Command(WDI_SET_CONNECTION_QUALITY, &Hint);
    EXPECT("power:0 m3 ");

    /* D0 exit and entry keep them. */
    StationStopped(&Station);
    EXPECT("");
    Command(WDI_TASK_SCAN, &Scan);
    EXPECT("m3:c00000a3 ");
    Start();
    EXPECT("address:66 core-radio:1 power:0 filter:b list:0:0 ");
}

static void Stops(void)
{
    Fresh();
    Network(WDI_AUTH_ALGO_80211_OPEN, 1);
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3 connect:a0 ");
    StationStopped(&Station);
    EXPECT("connect-complete:c0000240 ");
    JoinEnds(MtkWlanRemoved, MtkWlanPhaseNone);     /* the core reports it in its own stop */
    EXPECT("");

    Start();
    Command(WDI_TASK_CONNECT, &Connect);
    JoinEnds(MtkWlanOk, MtkWlanPhaseNone);
    TransmitStatus = MtkWlanBusy;
    Log[0] = 0;
    Data(0x800, 0, "tx ");
    WDI_TASK_DISCONNECT_PARAMETERS Leave = {.DisconnectParameters = {.Disassociation80211Reason = 3}};
    Command(WDI_TASK_DISCONNECT, &Leave);
    EXPECT("deauth:3 m3 ");
    StationStopped(&Station);
    EXPECT("link:0:0 disassociated:a0:60 disconnect-complete:c0000240 tx-ready ");
    Station.Events.Disconnected(&Station, 3, true, NULL, 0);
    EXPECT("");
    TransmitStatus = MtkWlanOk;
    Data(0x800, 0, "");

    Start();
    Log[0] = 0;
    Station.Events.Fault(&Station, MtkWlanFirmwareError, MtkWlanStageRunning, 4);
    CHECK(StationFaulted(&Station) && Diag.FaultStatus == MtkWlanFirmwareError);
    Command(WDI_TASK_CONNECT, &Connect);
    EXPECT("m3:c00000a3 ");
    Tick(100);                                      /* a faulted core gets no more work */
    EXPECT("");
    uint8_t Small[16] = {PORT};
    StationCommand(&Station, &Transaction, WDI_TASK_OPEN, Small, sizeof(Small), 8);
    EXPECT("m3:80000005 ");
    CHECK(!Completed);
    /* A reply that does not fit leaves the header: WiFiCx ignores less. */
    Start();
    Log[0] = 0;
    StationCommand(&Station, &Transaction, WDI_GET_STATISTICS, Small, sizeof(Small), sizeof(Small));
    EXPECT("statistics:1 m3:80000005 ");
    CHECK(Completed == sizeof(Small) && Small[0] == PORT && Small[4] == 5 && Small[7] == 0x80);
}

static void TickSchedule(void)
{
    Fresh();
    CHECK(StationNextTickDueUs(&Station) == 0U);
    Station.BssBatchBytes = 1U;
    Station.ScanFlushUs = Now + UINT64_C(500000);
    CHECK(StationNextTickDueUs(&Station) == Now + UINT64_C(500000));
    Station.Connect.Active = true;
    Station.ConnectDeadlineUs = Now + UINT64_C(10000000);
    Station.SaeDueUs = Now + UINT64_C(512345);
    CHECK(StationNextTickDueUs(&Station) == Now + UINT64_C(500000));
    Station.BssBatchBytes = 0;
    Station.ScanFlushUs = 0;
    CHECK(StationNextTickDueUs(&Station) == Now + UINT64_C(512345));
    Station.ScanDue = true;
    CHECK(StationNextTickDueUs(&Station) == Now + UINT64_C(100000));
    Station.ScanDue = false;
    Station.SaeDueUs = 0;
    CHECK(StationNextTickDueUs(&Station) == Now + UINT64_C(10000000));
    Station.BssBatchBytes = 0;
    Station.ScanFlushUs = 0;
    Station.Connect.Active = false;
    Station.ConnectDeadlineUs = 0;
    CHECK(StationNextTickDueUs(&Station) == 0U);
    StationStopped(&Station);
}

int main(void)
{
    TickSchedule();
    Scans();
    OptionalConnectBssFrames(WDI_AUTH_ALGO_RSNA_PSK, false);
    OptionalConnectBssFrames(WDI_AUTH_ALGO_WPA3_SAE, false);
    OptionalConnectBssFrames(WDI_AUTH_ALGO_RSNA_PSK, true);
    CachedBssRestrictions();
    ConnectAfterScanCacheEviction(WDI_AUTH_ALGO_80211_OPEN);
    ConnectAfterScanCacheEviction(WDI_AUTH_ALGO_RSNA_PSK);
    ConnectBssidPolicy(WDI_AUTH_ALGO_80211_OPEN);
    ConnectBssidPolicy(WDI_AUTH_ALGO_RSNA_PSK);
    MissingConnectBssFrame(WDI_AUTH_ALGO_80211_OPEN);
    MissingConnectBssFrame(WDI_AUTH_ALGO_RSNA_PSK);
    AbortConnectDiscovery();
    OpenNetwork();
    Wpa2();
    Wpa3(false);
    Wpa3(true);
    Wpa3Failures();
    Settings();
    Stops();
    puts("Station commands, scan, connect, SAE, keys, settings and stop passed");
    return 0;
}
