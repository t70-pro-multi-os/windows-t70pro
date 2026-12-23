/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_INTERNAL_H
#define MTK_WLAN_INTERNAL_H

#include "WlanHal.h"
#include <string.h>

/* ---- Firmware image plan ------------------------------------------------- */

#define WLAN_FW_MAX_REGIONS     8U
#define WLAN_INIT_HEADER_BYTES  64U    /* two 32-byte init TX headers */
#define WLAN_RXD_BYTES          20U    /* RX descriptor in front of events */

typedef struct {
    uint32_t Address;       /* target address, or EMI offset when Emi */
    uint32_t Length;
    uint32_t ImageOffset;
    uint32_t DataMode;      /* DOWNLOAD_CONFIG u4DataMode */
    uint8_t Features;
    bool Emi;
} WLAN_FW_REGION;

typedef struct {
    WLAN_FW_REGION Regions[WLAN_FW_MAX_REGIONS];
    uint8_t Count;
    uint32_t Entry;         /* WIFI_START address */
    uint32_t CommandBytes;  /* bytes sent through the download ring */
    char Build[16];
} WLAN_FW_PLAN;

/* ---- MCU commands -------------------------------------------------------- */

#define WLAN_PENDING            8U
#define WLAN_CMD_TIMEOUT_US     3000000U   /* CFG_DEFAULT_RX_RESPONSE_TIMEOUT */
#define WLAN_OID_TIMEOUT_US     2000000U   /* WLAN_OID_TIMEOUT_THRESHOLD */
#define WLAN_NO_ACK_LIMIT       3U         /* WLAN_OID_NO_ACK_THRESHOLD */
#define WLAN_STAGE_BYTES        2176U

/* Stock gen4m ENUM_CMD_ID / ENUM_EVENT_ID and the station scan size. */
#define WLAN_CMD_BASIC_CONFIG           0x02U
#define WLAN_CMD_NIC_POWER_CTRL         0x04U
#define WLAN_CMD_POWER_SAVE_MODE        0x05U
#define WLAN_CMD_SET_RX_FILTER          0x0aU
#define WLAN_CMD_SET_DOMAIN_INFO        0x0fU
#define WLAN_CMD_SET_NVRAM_SETTINGS     0x48U
#define WLAN_CMD_SET_DBDC_PARMS         0x28U
#define WLAN_CMD_GET_LINK_QUALITY       0x81U
#define WLAN_CMD_GET_NIC_CAPABILITY_V2  0x8aU
#define WLAN_CMD_MAC_MCAST_ADDR         0xc1U
#define WLAN_EVENT_LINK_QUALITY         0x02U
#define WLAN_EVENT_NIC_CAPABILITY_V2    0xecU
#define WLAN_EVENT_INIT_CMD_RESULT      0xfdU
#define WLAN_EVENT_UNKNOWN_CMD          0xfeU
#define WLAN_SCAN_IE_BYTES              600U
#define WLAN_BSS_INDEX                  0U
#define WLAN_RX_BA_TIDS                  8U
#define WLAN_RX_BA_WINDOW_MAX            64U
#define WLAN_RX_BA_MISS_TIMEOUT_US       (200U * UINT64_C(1000))

typedef enum {
    WlanWaitNone = 0,
    WlanWaitConfig,         /* Start-time command; result consumed by the poller */
    WlanWaitJoin,
    WlanWaitLinkQuality,
} WLAN_WAIT;

typedef struct {
    bool Busy;
    uint8_t Seq;
    uint8_t Cid;
    uint8_t Wait;           /* WLAN_WAIT */
    uint64_t DeadlineUs;
} WLAN_PENDING_CMD;

/* ---- MLME ----------------------------------------------------------------- */

typedef enum {
    WlanLinkIdle = 0,
    WlanLinkJoining,        /* BSS/STA records sent, waiting for the channel */
    WlanLinkAuthenticating, /* open: our auth frame out; SAE: front end drives */
    WlanLinkAssociating,
    WlanLinkConnected,
    WlanLinkDisconnecting,  /* deauthentication out, waiting for its TX status */
} WLAN_LINK;

#define WLAN_SA_QUERIES 6U  /* SA_QUERY_RETRY_TIMEOUT / SA_QUERY_TIMEOUT, rounded up */

typedef struct {
    bool Busy;
    uint32_t Cookie;
} WLAN_TOKEN;

typedef struct {
    uint32_t RxDropped;
    uint32_t RxUnknownSeq;
    uint32_t RxEvents;
    uint32_t RxFrames;
    uint32_t TxFrames;
    uint32_t TxReports;
    uint32_t CmdTimeouts;
} WLAN_STATS;

typedef struct {
    MTK_WLAN_PHY Type;
    uint8_t Width, Secondary, Center;      /* MHz, channel offset, center channel */
    bool Qos;
    uint8_t Edca[4][4];                    /* WMM AC parameters indexed by ACI */
    uint8_t HtMcs, HtAmpdu, HtOp1;
    uint16_t HtCap, HtOp2, HtOp3;
    uint32_t VhtCap;
    uint16_t VhtRxMcs, VhtTxMcs;
} WLAN_ASSOC_PHY;

/* Eight independent TID agreements, each bounded to the legacy 64-frame
 * block-ack window. The slot holds one complete validated 802.3 MSDU. */
typedef struct {
    bool Valid;
    uint16_t Sequence, Bytes;
    uint32_t Flags;
    int8_t RssiDbm;
    bool EapolProtected;
    uint8_t Frame[MTK_WLAN_MAX_ETH_FRAME];
} WLAN_RX_BA_SLOT;

typedef struct {
    bool Active, Closing;
    uint8_t Count;
    uint16_t Start, Window;
    uint64_t GapDeadlineUs;
    WLAN_RX_BA_SLOT Slots[WLAN_RX_BA_WINDOW_MAX];
} WLAN_RX_BA;

struct MTK_WLAN_CORE {
    MTK_WLAN_PLATFORM Platform;
    MTK_WLAN_EVENTS Events;
    MTK_WLAN_DMA_REGION Dma;
    MTK_WLAN_FWDL_DIAG FwdlDiag;
    WLAN_RING Rings[WlanRingCount];
    uint32_t TokenOffset;

    bool Initialized;
    bool Started;           /* Start completed */
    bool Touched;           /* hardware was touched since the last Stop */
    bool DriverOwn;
    bool DmaRunning;
    bool InterruptOn;
    bool FirmwareRunning;   /* RAM code reported ready */
    bool Faulted;
    bool ResetRequested;
    bool InStart;
    uint8_t Seq;

    WLAN_PENDING_CMD Pending[WLAN_PENDING];
    /* Result of the last Start-time command (polled). */
    bool PollDone;
    uint8_t PollSeq;
    uint8_t PollStatus;
    uint8_t Unanswered;     /* commands in a row without any event since */

    MTK_WLAN_CAPABILITIES Caps;
    uint8_t Address[MTK_WLAN_ETH_ALEN];
    bool RadioOn;
    MTK_WLAN_POWER_MODE PowerMode;  /* wanted by the front end */
    MTK_WLAN_POWER_MODE AppliedPowerMode; /* most recent profile sent to firmware */

    /* Scan */
    bool Scanning, ScanDonePending;
    uint8_t ScanSeq;        /* firmware scan sequence (ucSeqNum of SCAN_REQ_V2) */
    uint64_t ScanDeadlineUs;

    /* Link */
    WLAN_LINK Link;
    bool BssActive;
    uint8_t OwnMacIdx;
    uint16_t BasicRate;
    int8_t LastRssi;
    bool ExternalAuth;
    bool PortOpen;
    bool PairwiseKey;
    bool TxKeyReady;        /* EVENT_ID_ADD_PKEY_DONE */
    bool KeyWait;           /* the frame refused last waits for it */
    bool Absent;            /* EVENT_ID_BSS_ABSENCE_PRESENCE: off the channel */
    uint8_t FreeQuota;      /* frames the firmware takes until it is back */
    uint8_t Igtk;           /* ID of the installed IGTK, 0: none */
    int8_t BeaconRssi;
    uint64_t LastRxUs;      /* last data frame, 0: none */
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];
    MTK_WLAN_CHANNEL Channel;
    uint16_t Aid;
    uint8_t WlanIdx;        /* STA record index the firmware assigned */
    uint8_t TokenId;        /* channel privilege token */
    uint64_t LinkDeadlineUs;
    uint64_t JoinDeadlineUs;    /* end of the granted channel time */
    uint64_t QualityDueUs;
    uint8_t Sends;              /* of the pending authentication/association frame */
    bool PowerSyncPending;      /* first-beacon power setup still pending */
    bool PowerBssNotified;      /* NIC_PM_CONNECTED sent with the DTIM period */
    uint8_t Dtim;               /* 0: the BSS sends no TIM */
    uint8_t Erp;                /* WLAN_ERP bits the firmware works with */
    uint16_t LeaveReason;
    bool LeaveHeld;             /* the deauthentication waits for the channel */
    uint8_t SaQueries;          /* requests sent in the running SA Query */
    uint16_t SaQueryIds[WLAN_SA_QUERIES], SaQueryReason;
    uint64_t SaQueryDueUs;
    MTK_WLAN_CONNECT_REQUEST Connect;
    WLAN_ASSOC_PHY Phy;
    uint8_t ConnectBssIes[MTK_WLAN_MAX_IES];
    uint8_t ConnectAssocIes[MTK_WLAN_MAX_ASSOC_IES];
    uint8_t AssocRequest[1536];
    uint16_t AssocRequestBytes, AssocResponseBytes;
    bool StaInstalled, ChannelRequested, WaitingSta;
    uint16_t OperationalRates, BasicRates;
    uint8_t GroupWtbl[MTK_WLAN_GROUP_KEYS]; /* WTBL entry per key ID, 0: none */
    uint8_t ManagementFrame[1200];
    uint8_t AssocResponse[2304];
    uint16_t TxSeq;         /* 802.11 sequence for host-built management frames */
    uint16_t RxSequence[9]; /* QoS TIDs 0-7 and the non-QoS sequence space */
    WLAN_RX_BA RxBa[WLAN_RX_BA_TIDS];
    bool EapolProtected;    /* the AP sent its last EAPOL frame encrypted */
    uint64_t GroupPn[MTK_WLAN_GROUP_KEYS];  /* lowest acceptable packet number */
    uint32_t FragmentBytes; /* held in Fragment, 0: none */
    uint16_t FragmentSequence;
    uint8_t FragmentSecurity, FragmentTid;
    uint64_t FragmentPn, FragmentDeadlineUs;
    uint8_t Fragment[MTK_WLAN_MAX_ETH_FRAME];

    /* Data path */
    WLAN_TOKEN Tokens[WLAN_TOKENS];
    uint8_t TokenStack[WLAN_TOKENS]; /* free indices; TokensBusy is the top/busy count */
    uint32_t TokensBusy;

    /* Polled RX slot taken by WlanRxTake */
    uint32_t RxSlot;
    bool RxHeld;            /* data frames wait in the ring for room */
    bool RxSegmented[2];

    uint8_t TxStage[WLAN_STAGE_BYTES];
    uint8_t RxStage[WLAN_RX_BYTES];
    WLAN_STATS Stats;
};

/* ---- Little-endian helpers (no unaligned access) -------------------------- */

static inline void WlanPut16(uint8_t *Bytes, uint16_t Value)
{
    Bytes[0] = (uint8_t)Value;
    Bytes[1] = (uint8_t)(Value >> 8);
}

static inline void WlanPut32(uint8_t *Bytes, uint32_t Value)
{
    Bytes[0] = (uint8_t)Value;
    Bytes[1] = (uint8_t)(Value >> 8);
    Bytes[2] = (uint8_t)(Value >> 16);
    Bytes[3] = (uint8_t)(Value >> 24);
}

static inline uint16_t WlanGet16(const uint8_t *Bytes)
{
    return (uint16_t)(Bytes[0] | (Bytes[1] << 8));
}

static inline uint32_t WlanGet32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) |
           ((uint32_t)Bytes[2] << 16) | ((uint32_t)Bytes[3] << 24);
}

static inline uint8_t WlanNextSeq(MTK_WLAN_CORE *Core)
{
    /* nicIncreaseCmdSeqNum: 0 belongs to unsolicited events. */
    if (++Core->Seq == 0)
        Core->Seq = 1;
    return Core->Seq;
}

/* WlanHal.c */
uint32_t WlanRead(MTK_WLAN_CORE *Core, uint32_t Offset);
void WlanWrite(MTK_WLAN_CORE *Core, uint32_t Offset, uint32_t Value);
void WlanBarrier(MTK_WLAN_CORE *Core);
uint64_t WlanNow(MTK_WLAN_CORE *Core);
void WlanStall(MTK_WLAN_CORE *Core, uint32_t Microseconds);
uint32_t WlanDmaGet32(MTK_WLAN_CORE *Core, uint32_t Offset);
void WlanDmaPut32(MTK_WLAN_CORE *Core, uint32_t Offset, uint32_t Value);
void WlanDmaWrite(MTK_WLAN_CORE *Core, uint32_t Offset, const uint8_t *Source, uint32_t Bytes);
void WlanDmaRead(MTK_WLAN_CORE *Core, uint32_t Offset, uint8_t *Target, uint32_t Bytes);
uint32_t WlanLayout(MTK_WLAN_CORE *Core);
uint64_t WlanBus(MTK_WLAN_CORE *Core, uint32_t Offset);
bool WlanIsDriverOwn(MTK_WLAN_CORE *Core);
MTK_WLAN_STATUS WlanDriverOwn(MTK_WLAN_CORE *Core);
void WlanFirmwareOwn(MTK_WLAN_CORE *Core);
MTK_WLAN_STATUS WlanDmaInit(MTK_WLAN_CORE *Core);
bool WlanDmaDisable(MTK_WLAN_CORE *Core);
void WlanArmInterrupt(MTK_WLAN_CORE *Core, bool Armed);
void WlanFirmwareDownloadMode(MTK_WLAN_CORE *Core, bool Enable);
uint32_t WlanTxFree(const WLAN_RING *Ring);
MTK_WLAN_STATUS WlanTxReclaim(MTK_WLAN_CORE *Core, WLAN_RING *Ring);
MTK_WLAN_STATUS WlanTxPostBus(MTK_WLAN_CORE *Core, WLAN_RING *Ring, uint64_t Bus, uint32_t Bytes);
MTK_WLAN_STATUS WlanTxPostCopy(MTK_WLAN_CORE *Core, WLAN_RING *Ring, const uint8_t *Frame, uint32_t Bytes);
MTK_WLAN_STATUS WlanRxTake(MTK_WLAN_CORE *Core, WLAN_RING *Ring, uint32_t *Buffer, uint32_t *Bytes);
void WlanRxRelease(MTK_WLAN_CORE *Core, WLAN_RING *Ring);

/* WlanFwdl.c */
MTK_WLAN_STATUS WlanFirmwarePlan(const uint8_t *Image, size_t Bytes, uint32_t EmiOffset,
                                 uint32_t EmiBytes, WLAN_FW_PLAN *Plan);
MTK_WLAN_STATUS WlanFirmwareDownload(MTK_WLAN_CORE *Core, const uint8_t *Image,
                                     const WLAN_FW_PLAN *Plan, uint32_t *Stage, uint32_t *Detail);
MTK_WLAN_STATUS WlanWaitReady(MTK_WLAN_CORE *Core, bool On, uint32_t *Detail);
bool WlanFirmwareReady(MTK_WLAN_CORE *Core);

/* WlanConfig.c */
bool WlanSelectAssociationPhy(MTK_WLAN_CORE *Core, const uint8_t *Ies, uint16_t Bytes, bool Response);
unsigned WlanWriteAssociationPhy(const MTK_WLAN_CORE *Core, uint8_t *Out);
bool WlanOwnsAssociationIe(const uint8_t *Ie);
MTK_WLAN_STATUS WlanUpdateEdca(MTK_WLAN_CORE *Core);

MTK_WLAN_STATUS WlanQueryCapability(MTK_WLAN_CORE *Core);
MTK_WLAN_STATUS WlanDefaultConfiguration(MTK_WLAN_CORE *Core);
MTK_WLAN_STATUS WlanConfigResponse(MTK_WLAN_CORE *Core, uint8_t Cid, uint8_t Eid,
                                   const uint8_t *Body, uint32_t Bytes);
MTK_WLAN_STATUS WlanSendPowerMode(MTK_WLAN_CORE *Core);

/* WlanMcu.c */
uint8_t *WlanCommandPayload(MTK_WLAN_CORE *Core, uint32_t Bytes);
MTK_WLAN_STATUS WlanCommandSend(MTK_WLAN_CORE *Core, uint8_t Cid, bool Set, uint32_t Bytes,
                                WLAN_WAIT Wait, uint8_t *SeqOut);
MTK_WLAN_STATUS WlanCommandWait(MTK_WLAN_CORE *Core, uint8_t Cid, bool Set, uint32_t Bytes,
                                uint32_t *Detail);
MTK_WLAN_STATUS WlanCommandPost(MTK_WLAN_CORE *Core, uint8_t Cid, bool Set, uint32_t Bytes,
                                uint32_t *Detail);
MTK_WLAN_STATUS WlanPowerOffFirmware(MTK_WLAN_CORE *Core, uint32_t *Detail);
void WlanEventPacket(MTK_WLAN_CORE *Core, const uint8_t *Packet, uint32_t Bytes);
void WlanCommandFlush(MTK_WLAN_CORE *Core);
void WlanCommandTick(MTK_WLAN_CORE *Core, uint64_t Now);

/* WlanCore.c and WlanData.c */
void WlanFault(MTK_WLAN_CORE *Core, MTK_WLAN_STATUS Status, uint32_t Stage, uint32_t Detail);
MTK_WLAN_STATUS WlanServiceRings(MTK_WLAN_CORE *Core);
void WlanDataStop(MTK_WLAN_CORE *Core);
void WlanRxBaReset(MTK_WLAN_CORE *Core);
void WlanRxBaAdd(MTK_WLAN_CORE *Core, uint8_t Tid, uint16_t StartSequence, uint16_t WindowSize);
void WlanRxBaDelete(MTK_WLAN_CORE *Core, uint8_t Tid);
bool WlanRxBaQueue(MTK_WLAN_CORE *Core, uint8_t Tid, uint16_t Sequence,
                   const uint8_t *Frame, uint16_t Bytes, uint32_t Flags,
                   bool EapolProtected, int8_t RssiDbm, uint64_t NowUs);
void WlanRxBaDrain(MTK_WLAN_CORE *Core, uint64_t NowUs);
uint16_t WlanLowestRate(const uint8_t *Ies, uint16_t Bytes, uint8_t Band);
#define WLAN_TX_PROTECT 1U
#define WLAN_TX_RTS     2U  /* nicTxSetForceRts */
#define WLAN_TX_FORCE   4U  /* MSDU_CONTROL_FLAG_FORCE_TX: also while the BSS is absent */
#define WLAN_TX_STATUS  8U  /* EVENT_ID_TX_DONE with WLAN_PACKET_ID follows */
#define WLAN_PACKET_ID  1U
MTK_WLAN_STATUS WlanTxManagement(MTK_WLAN_CORE *Core, uint8_t *Frame, uint32_t Bytes, unsigned Options);

/* WlanScan.c */
bool WlanChannelSupported(const MTK_WLAN_CORE *Core, MTK_WLAN_CHANNEL Channel);
bool WlanScanEvent(MTK_WLAN_CORE *Core, uint8_t Eid, const uint8_t *Body, uint32_t Bytes);
void WlanScanDrain(MTK_WLAN_CORE *Core);
void WlanScanTick(MTK_WLAN_CORE *Core, uint64_t Now);
void WlanScanStop(MTK_WLAN_CORE *Core);
void WlanScanReport(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                    const MTK_WLAN_CHANNEL *Channel, int8_t Rssi);

/* Station management uses the MCU command and management frame paths. */
MTK_WLAN_STATUS WlanActivateBss(MTK_WLAN_CORE *Core, bool Active);
MTK_WLAN_STATUS WlanIdle(MTK_WLAN_CORE *Core);
void WlanMlmeStop(MTK_WLAN_CORE *Core);
void WlanMlmeTick(MTK_WLAN_CORE *Core, uint64_t Now);
bool WlanMlmeEvent(MTK_WLAN_CORE *Core, uint8_t Eid, const uint8_t *Body, uint32_t Bytes);
void WlanMlmeCommandDone(MTK_WLAN_CORE *Core, const WLAN_PENDING_CMD *Done,
                         MTK_WLAN_STATUS Status, uint8_t Eid, const uint8_t *Body, uint32_t Bytes);
void WlanMlmeRxManagement(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                           const MTK_WLAN_CHANNEL *Channel, int8_t Rssi, bool Mismatch);

#endif
