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
#define STATION_MAX_IES 768U
#define STATION_MAX_BSS_FRAME 2304U
#define STATION_MAX_SAE_BODY 1024U
#define STATION_BSS_BATCH_BYTES 12288U
#define STATION_MAX_EXEMPTIONS 8U
#define STATION_MAX_INDICATION (STATION_HEADER_BYTES + STATION_BSS_BATCH_BYTES + 3072U)

/* DOT11_EXEMPT_* (windot11.h), the NetAdapter Wi-Fi exemption action. */
#define STATION_EXEMPT_NONE 0U
#define STATION_EXEMPT_ALWAYS 1U
#define STATION_EXEMPT_NO_PAIRWISE_KEY 2U

typedef struct {
    void *Context;
    /* M3 for Request. Bytes is what was written to the request buffer;
     * BytesNeeded is nonzero only with NDIS_STATUS_BUFFER_OVERFLOW. */
    void (*Complete)(void *Context, void *Request, int32_t Status, uint32_t Bytes, uint32_t BytesNeeded);
    /* M4 or unsolicited indication; Message starts with WDI_MESSAGE_HEADER. */
    void (*Indicate)(void *Context, uint16_t MessageId, const uint8_t *Message, uint32_t Bytes);
    /* 802.11 data frame for the RX ring; false when the glue had no room. */
    bool (*Receive)(void *Context, const uint8_t *Frame, uint32_t Bytes);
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
    StationLinkSaeCommit,       /* SAE: waiting for the OS commit, or the AP's commit */
    StationLinkSaeConfirm,      /* SAE: waiting for the OS confirm, or the AP's confirm */
    StationLinkAssociating,     /* SAE done, MtkWlanAssociate issued */
    StationLinkConnected,
    StationLinkDisconnecting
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
    uint16_t BeaconInterval, Capability;
    uint16_t IeBytes;
    uint8_t Ies[STATION_MAX_IES];
    bool HavePmkid;
    uint8_t Pmkid[16];
} STATION_CANDIDATE;

typedef struct {
    uint16_t Ethertype;
    uint16_t Direction;         /* WDI exemption packet type: 1 receive, 2 send, 3 both */
    uint16_t Action;            /* DOT11_EXEMPT_* */
} STATION_EXEMPTION;

typedef struct {
    const STATION_OS *Os;
    MTK_WLAN_DIAG *Diag;
    MTK_WLAN_CORE *Core;            /* set while the core runs */
    uint16_t PortId;                /* WiFiCx port of the station adapter */
    MTK_WLAN_EVENTS Events;
    MTK_WLAN_CAPABILITIES Caps;
    uint8_t Address[MTK_WLAN_ETH_ALEN];
    bool Running;
    bool Faulted;

    /* Settings that outlive a core start. */
    bool RadioOn;                   /* software radio state wanted by the OS */
    MTK_WLAN_POWER_MODE PowerMode;
    bool AutoPowerSave;
    char Country[2];
    bool CountrySet;

    /* Tasks. */
    STATION_TASK Scan, Connect, Disconnect, Reset, Radio;
    uint64_t NowUs;
    uint64_t ScanFlushUs;           /* BSS batch flush time */
    uint64_t ConnectDeadlineUs;
    MTK_WLAN_SCAN_REQUEST ScanRequest;
    uint8_t ScanIes[600];
    uint8_t ScanRepeats;
    bool ScanAgain;
    bool CancelConnect;
    bool TryNextCandidate;
    bool RequestSae;
    bool PmkidAttempt;
    bool HavePreviousBssid;
    uint32_t BssBatchCount;
    uint32_t BssBatchBytes;
    uint8_t BssBatch[STATION_BSS_BATCH_BYTES];

    /* Connect/roam. */
    STATION_LINK Link;
    STATION_CANDIDATE Candidates[STATION_MAX_CANDIDATES];
    uint32_t CandidateCount, CandidateIndex;
    MTK_WLAN_SSID Ssid;
    uint16_t AuthAlgorithm;         /* MTK_WLAN_AUTH_* */
    uint32_t WdiAuth, WdiUnicastCipher, WdiMulticastCipher;
    uint32_t PairwiseCipher, GroupCipher, GroupManagementCipher, Akm;
    bool Mfp;
    uint16_t AssocIeBytes;
    uint8_t AssocIes[STATION_MAX_IES];
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];       /* attempt or association */
    uint8_t PreviousBssid[MTK_WLAN_ETH_ALEN];
    MTK_WLAN_CHANNEL Channel;
    bool Secured;                   /* cipher in use: unprotected data is dropped */
    bool PortOpen;
    bool PairwiseKey;
    int8_t RssiDbm;
    uint32_t TxRateKbps;

    /* SAE frames waiting for the join to finish. */
    bool SaePending;
    uint16_t SaeTransaction, SaeStatusCode, SaeBytes;
    uint8_t SaeBody[STATION_MAX_SAE_BODY];

    STATION_EXEMPTION Exemptions[STATION_MAX_EXEMPTIONS];
    uint32_t ExemptionCount;

    bool TxBlocked;
    uint8_t Frame[2400];            /* data frame conversion */
    uint8_t Message[STATION_MAX_INDICATION];
} STATION;

void StationInit(STATION *Station, const STATION_OS *Os, MTK_WLAN_DIAG *Diag);
const MTK_WLAN_EVENTS *StationEvents(STATION *Station);
/* The core started; applies radio, power and country, link down. */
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
void StationTick(STATION *Station, uint64_t NowUs);

/* 802.11 data frame from the TX ring. MtkWlanOk: consumed (sent or
 * dropped); MtkWlanBusy: retry after TransmitReady. */
MTK_WLAN_STATUS StationTransmit(STATION *Station, const uint8_t *Frame, uint32_t Bytes,
                                uint8_t ExemptionAction, uint32_t Cookie);

#endif
