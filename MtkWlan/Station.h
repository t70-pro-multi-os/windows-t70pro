/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_STATION_H
#define MTK_WLAN_STATION_H

/*
 * WiFiCx station control and data path: decodes the WDI
 * messages WiFiCx sends (M1), answers them (M3), drives the station core and
 * turns core events into WDI indications (M4 and unsolicited ones), and
 * converts data frames between the NetAdapter rings (802.11) and the core
 * (802.3).
 *
 * Every entry point runs with the glue's core lock held (any IRQL up to
 * DISPATCH). STATION_OS callbacks run under that lock too: the glue queues
 * completions and indications and delivers them, in order, after it drops
 * the lock, so a WiFiCx call never re-enters the station.
 */
#include "WlanCore.h"
#include "Diag.h"

/* WDI_MESSAGE_HEADER: PortId, Reserved, Status, TransactionId, IhvSpecificId. */
#define STATION_HEADER_BYTES 16U
#define STATION_MAX_CANDIDATES 8U
#define STATION_BSS_ASSOC_IES 256U
#define STATION_MAX_BSS_FRAME 2304U
#define STATION_MAX_SAE_BODY 1024U
#define STATION_BSS_BATCH_BYTES 12288U
#define STATION_BSS_CACHE_ENTRIES 16U
#define STATION_MAX_INDICATION (STATION_HEADER_BYTES + STATION_BSS_BATCH_BYTES + 3072U)

typedef struct {
    void *Context;
    uint64_t (*NowUs)(void *Context);
    /* M3 for Request. Bytes is what was written to the request buffer;
     * BytesNeeded is nonzero only with NDIS_STATUS_BUFFER_OVERFLOW. */
    void (*Complete)(void *Context, void *Request, int32_t Status, uint32_t Bytes, uint32_t BytesNeeded);
    /* M4 or unsolicited indication; Message starts with WDI_MESSAGE_HEADER. */
    void (*Indicate)(void *Context, uint16_t MessageId, const uint8_t *Message, uint32_t Bytes);
    /* 802.11 data frame for the RX ring; false when the glue had no room. */
    /* Core lock protects the reserved tail until commit. A failed
     * conversion leaves the tail unpublished for reuse. */
    uint8_t *(*ReserveReceive)(void *Context, uint32_t *Capacity);
    void (*CommitReceive)(void *Context, uint32_t Bytes);
    /* It has none for the next frame: service the core again when it has. */
    bool (*ReceiveFull)(void *Context);
    /* TX slots were freed after a refused transmit. */
    void (*TransmitReady)(void *Context);
    void (*Link)(void *Context, bool Up, uint32_t TxRateKbps);
    /* Write the diagnostic record from PASSIVE soon. */
    void (*Record)(void *Context);
    /* The core faulted: stop it from PASSIVE. */
    void (*Fault)(void *Context);
} STATION_OS;

typedef enum {
    StationLinkIdle = 0,
    StationLinkJoining,         /* MtkWlanConnect issued, waiting for the core */
    StationLinkConnected
} STATION_LINK;

typedef struct {
    uint16_t PortId;
    uint16_t Reserved;
    uint32_t TransactionId;
    uint32_t IhvSpecificId;
    uint16_t MessageId;         /* the task's M1 */
    bool Active;
} STATION_TASK;

typedef struct {
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];
    MTK_WLAN_CHANNEL Channel;
    int8_t RssiDbm;
    uint16_t BeaconInterval, Capability;
    uint16_t IeBytes, AssocIeBytes;
    uint8_t Ies[MTK_WLAN_MAX_IES];
    uint8_t AssocIes[STATION_BSS_ASSOC_IES];    /* association request IEs for this BSS only */
    bool HaveBssData;
    bool ScanTried;
    bool HavePmkid;
    uint8_t Pmkid[16];
} STATION_CANDIDATE;

typedef struct {
    bool Valid;
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];
    MTK_WLAN_CHANNEL Channel;
    int8_t RssiDbm;
    uint16_t BeaconInterval, Capability, IeBytes;
    uint8_t Ies[MTK_WLAN_MAX_IES];
} STATION_BSS_CACHE;

typedef enum {
    StationConnectStageNone = 0,
    StationConnectStageRequest = 1,
    StationConnectStageRequestRejected = 2,
    StationConnectStageCandidateList = 3,
    StationConnectStageNoCandidate = 4,
    StationConnectStageJoining = 5,
    StationConnectStageAssociation = 6,
    StationConnectStageDiscovery = 7
} STATION_CONNECT_STAGE;

typedef struct {
    const STATION_OS *Os;
    MTK_WLAN_DIAG *Diag;
    MTK_WLAN_CORE *Core;            /* set while the core runs */
    uint16_t PortId;                /* WiFiCx port of the station adapter */
    MTK_WLAN_EVENTS Events;
    MTK_WLAN_CAPABILITIES Caps;
    bool Running;
    bool Faulted;

    /* Settings that outlive a core start. */
    bool RadioOn;                   /* software radio state wanted by the OS */
    bool AddressSet;                /* the OS chose Address */
    uint32_t ConnectionQuality;     /* WDI_CONNECTION_QUALITY_HINT */
    uint8_t Address[MTK_WLAN_ETH_ALEN];
    uint32_t Filter;                /* MTK_WLAN_FILTER_* */
    uint32_t MulticastCount;        /* may exceed the list below */
    uint8_t Multicast[MTK_WLAN_MAX_MULTICAST][MTK_WLAN_ETH_ALEN];

    /* Tasks. Leave is a disconnect, dot11 reset or radio state change, which
     * completes after the link ended. */
    STATION_TASK Scan, Connect, Leave;
    uint64_t ScanFlushUs;           /* BSS batch flush time */
    uint64_t ConnectDeadlineUs;
    MTK_WLAN_SCAN_REQUEST ScanRequest;
    uint8_t ScanIes[600];
    uint8_t ScanRepeats;
    bool ScanDue;
    bool ConnectScanActive;
    bool CancelConnect;
    bool TryNextCandidate;
    bool PmkidAttempt;
    bool HavePreviousBssid;
    uint32_t BssBatchCount;
    uint32_t BssBatchBytes;
    uint8_t BssBatch[STATION_BSS_BATCH_BYTES];
    STATION_BSS_CACHE BssCache[STATION_BSS_CACHE_ENTRIES];
    uint32_t BssCacheNext;

    /* Connect/roam. */
    bool ConnectRecordValid;
    uint32_t ConnectRecordStage;
    uint32_t ConnectRecordStatus;
    uint32_t ConnectRecordCandidates;
    uint32_t ConnectRecordHostBss;
    uint32_t ConnectRecordMissingBssData;
    STATION_LINK Link;
    STATION_CANDIDATE Candidates[STATION_MAX_CANDIDATES];
    uint32_t CandidateCount, CandidateIndex;
    MTK_WLAN_SSID Ssid;
    uint16_t AuthAlgorithm;         /* MTK_WLAN_AUTH_* */
    uint8_t AllowedPhys;
    uint32_t WdiAuth, WdiUnicastCipher, WdiMulticastCipher;
    uint32_t PairwiseCipher, GroupCipher, GroupManagementCipher, Akm;
    bool Mfp;
    uint16_t AssocIeBytes;
    uint8_t AssocIes[MTK_WLAN_MAX_ASSOC_IES];
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];       /* attempt or association */
    uint8_t PreviousBssid[MTK_WLAN_ETH_ALEN];
    MTK_WLAN_CHANNEL Channel;
    uint16_t BeaconInterval;
    bool Secured;                   /* cipher in use: unprotected data is dropped */
    bool PortOpen;
    bool PairwiseKey;
    uint8_t LinkQuality;            /* last indicated */
    uint32_t TxRateKbps;

    /* SAE: the OS makes the frames, the station sends and resends them. */
    bool Sae;                       /* this join runs the exchange */
    bool SaePending;                /* waits for the channel or a TX slot */
    uint8_t SaeSends;
    uint64_t SaeDueUs;              /* resend time, 0 when no answer is due */
    uint16_t SaeTransaction, SaeStatusCode, SaeBytes;
    uint8_t SaeBody[STATION_MAX_SAE_BODY];

    bool TxBlocked;
    uint64_t StartUs, GroupSent, GroupReceived;
    uint8_t Frame[2400];            /* data frame conversion */
    uint8_t Message[STATION_MAX_INDICATION];
} STATION;

/* The TLV version of the OS (WifiDeviceGetOsWdiVersion). */
void StationSetWdiVersion(uint32_t Version);
void StationInit(STATION *Station, const STATION_OS *Os, MTK_WLAN_DIAG *Diag);
const MTK_WLAN_EVENTS *StationEvents(STATION *Station);
/* The core started, link down; applies the settings that outlive a start. */
void StationStarted(STATION *Station, MTK_WLAN_CORE *Core, const MTK_WLAN_CAPABILITIES *Caps,
                    const uint8_t Address[MTK_WLAN_ETH_ALEN]);
/* The core is about to stop (D0 exit, revoke, fault): fail every task with
 * its completion indication, report a lost association, refuse new work. */
void StationStopped(STATION *Station);
bool StationFaulted(const STATION *Station);
/* The station adapter exists with this WiFiCx port id. */
void StationSetPort(STATION *Station, uint16_t PortId);

/* One WiFiCx command. Buffer holds InBytes of M1 and has room for OutBytes
 * of reply. Completes it through STATION_OS.Complete exactly once. */
void StationCommand(STATION *Station, void *Request, uint16_t MessageId, uint8_t *Buffer,
                    uint32_t InBytes, uint32_t OutBytes);
/* After each core service: starts what waited for the core. */
void StationAdvance(STATION *Station);
/* After each core tick. */
void StationTick(STATION *Station);
/* Absolute microsecond deadline for the next station timeout/retry; zero means idle. */
uint64_t StationNextTickDueUs(const STATION *Station);

/* 802.11 data frame from the TX ring. MtkWlanOk: consumed (sent or
 * dropped); MtkWlanBusy: retry after TransmitReady. */
MTK_WLAN_STATUS StationTransmit(STATION *Station, const uint8_t *Frame, uint32_t Bytes,
                                uint8_t ExemptionAction, uint8_t WmmInfo, uint32_t Cookie);

#endif
