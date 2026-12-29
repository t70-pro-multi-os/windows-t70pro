/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_CORE_H
#define MTK_WLAN_CORE_H

/*
 * Portable MT6789 (gen4m SOC2_1X1, CONNAC) station core: WFDMA rings,
 * firmware download, MCU commands and events, and the station MLME (scan,
 * open/external authentication, association, keys, data). No OS types; the
 * Windows front end (WiFiCx/NetAdapterCx) supplies the platform and
 * receives the events. Host tests drive the same code with a CONN model.
 *
 * Concurrency: the caller serializes every call on one core with one lock.
 * MtkWlanCoreStart and MtkWlanCoreStop run at PASSIVE_LEVEL with the data
 * path and interrupt delivery stopped; they may stall (bounded) and call
 * EmiWrite. Every other call is non-blocking and may run at DISPATCH_LEVEL;
 * firmware commands complete later from MtkWlanCoreService or time out in
 * MtkWlanCoreTick. Events are delivered synchronously from inside the call
 * that caused them, with the caller's lock held: an event handler must not
 * call back into the core. Pointers passed to an event are valid only
 * during that event.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    MtkWlanOk = 0,
    MtkWlanPending,
    MtkWlanInvalid,
    MtkWlanBusy,
    MtkWlanNoResources,
    MtkWlanTimeout,
    MtkWlanDeviceError,
    MtkWlanFirmwareError,
    MtkWlanUnsupported,
    MtkWlanNotReady,
    MtkWlanRemoved
} MTK_WLAN_STATUS;

#define MTK_WLAN_FWDL_DIAG_MAGIC 0x4c445746UL /* "FWDL" */
#define MTK_WLAN_FWDL_DIAG_VERSION 1U

/* Read-only snapshot captured before FWDL failure cleanup stops WFDMA. */
typedef struct {
    uint32_t Magic;
    uint16_t Version;
    uint16_t Bytes;
    uint32_t Valid;
    uint32_t Stage;
    uint32_t Status;
    uint32_t Detail;
    uint32_t GloCfg;
    uint32_t IntSta;
    uint32_t IntMsk;
    uint32_t TxBase;
    uint32_t TxCount;
    uint32_t TxCidx;
    uint32_t TxDidx;
    uint32_t TxCpu;
    uint32_t TxRetire;
    uint32_t TxDescValid;
    uint32_t TxDescIndex;
    uint32_t TxDescControl;
    uint32_t RxBase;
    uint32_t RxCount;
    uint32_t RxCidx;
    uint32_t RxDidx;
    uint32_t RxCpu;
    uint32_t RxNext;
    uint32_t RxDescValid;
    uint32_t RxDescIndex;
    uint32_t RxDescControl;
    uint32_t DmaRunning;
    uint32_t DriverOwn;
    uint32_t InterruptOn;
    uint32_t Attempt;
    uint64_t CapturedUs;
} MTK_WLAN_FWDL_DIAG;

typedef void (*MTK_WLAN_FWDL_FAILURE_DIAG)(void *Context, const MTK_WLAN_FWDL_DIAG *Diag);

/* ---- Lower edge ---------------------------------------------------------- */

typedef struct {
    void *Context;
    /* Byte offsets in the 1 MiB CONN aperture (stock "bus" addresses). */
    uint32_t (*Read32)(void *Context, uint32_t Offset);
    void (*Write32)(void *Context, uint32_t Offset, uint32_t Value);
    /* Orders earlier stores to DMA memory before the next register write,
     * and an earlier register read before later DMA memory reads. */
    void (*Barrier)(void *Context);
    /* 50 us and more only in Start and Stop. */
    void (*StallUs)(void *Context, uint32_t Microseconds);
    uint64_t (*NowUs)(void *Context);
    /* Start only: Wi-Fi RAM regions routed to the consys EMI. */
    MTK_WLAN_STATUS (*EmiWrite)(void *Context, uint32_t Offset, const void *Data, uint32_t Bytes);
    /* Ask the CONN owner to deliver (or stop delivering) WFDMA interrupts. */
    MTK_WLAN_STATUS (*SetInterrupt)(void *Context, bool Enable);
    /* Optional failure-only snapshot, called before Start cleanup stops DMA.
     * Callback must only copy the record; it must not wait or touch hardware. */
    MTK_WLAN_FWDL_FAILURE_DIAG FwdlFailureDiag;
    /* The lease's EMI window [EmiOffset, EmiOffset + EmiBytes) (consys EMI
     * offsets as in the firmware's region addresses). Start checks every
     * EMI-routed region against it before the first EmiWrite; an empty
     * window rejects any image that routes a region to EMI. */
    uint32_t EmiOffset;
    uint32_t EmiBytes;
    /* Optional validated per-device WIFI_CFG_PARAM_STRUCT from the stock
     * NVRAM record. Keep it immutable and valid for the core lifetime. */
    const uint8_t *Nvram;
} MTK_WLAN_PLATFORM;

/* One device-visible region of MtkWlanCoreDmaBytes() bytes, below 4 GiB,
 * mapped non-cached (the CONN masters are not cache coherent). */
typedef struct {
    volatile uint8_t *Va;
    uint64_t Bus;
    uint32_t Bytes;
} MTK_WLAN_DMA_REGION;

/* ---- Upper edge ---------------------------------------------------------- */

#define MTK_WLAN_ETH_ALEN 6U
#define MTK_WLAN_MAX_SSID 32U
#define MTK_WLAN_MAX_SCAN_SSIDS 4U
#define MTK_WLAN_MAX_CHANNELS 64U
#define MTK_WLAN_MAX_KEY_BYTES 32U
#define MTK_WLAN_GROUP_KEYS 4U
/* IEs of a 2304-byte management frame behind header and fixed fields. */
#define MTK_WLAN_MAX_IES 2268U
#define MTK_WLAN_MAX_ASSOC_IES 1024U
#define MTK_WLAN_MAX_MULTICAST 32U          /* MAX_NUM_GROUP_ADDR */
#define MTK_WLAN_NVRAM_BYTES 2048U           /* WIFI_CFG_PARAM_STRUCT */
/* Receive filter: PARAM_PACKET_FILTER_*, the values of NDIS_PACKET_TYPE_*. */
#define MTK_WLAN_FILTER_DIRECTED 0x1U
#define MTK_WLAN_FILTER_MULTICAST 0x2U
#define MTK_WLAN_FILTER_ALL_MULTICAST 0x4U
#define MTK_WLAN_FILTER_BROADCAST 0x8U
#define MTK_WLAN_FILTER_SUPPORTED 0xfU
/* Largest 802.3 frame (DA, SA, type, payload) the core transmits. */
#define MTK_WLAN_MAX_ETH_FRAME 1514U

typedef enum { MtkWlanBand2G = 0, MtkWlanBand5G = 1 } MTK_WLAN_BAND;

typedef struct {
    uint8_t Band;       /* MTK_WLAN_BAND */
    uint8_t Number;     /* IEEE channel number */
} MTK_WLAN_CHANNEL;

typedef struct {
    uint8_t PermanentAddress[MTK_WLAN_ETH_ALEN]; /* firmware-reported, may be zero */
    uint32_t FirmwareVersion;
    char FirmwareBuild[16];
    uint8_t Bands;              /* bit (1 << MTK_WLAN_BAND) */
    uint8_t SpatialStreams;
    bool Sae, ManagementFrameProtection, Gcmp;
    bool Ht, Vht;
    uint8_t MaxChannelWidth;       /* MHz from CAP_PHY_CAP, capped at 80 */
    uint8_t MaxScanSsids;
    uint16_t MaxScanIeBytes;
    uint16_t ChannelCount;
    MTK_WLAN_CHANNEL Channels[MTK_WLAN_MAX_CHANNELS];
} MTK_WLAN_CAPABILITIES;

typedef struct {
    uint8_t Length;
    uint8_t Bytes[MTK_WLAN_MAX_SSID];
} MTK_WLAN_SSID;

typedef struct {
    uint8_t SsidCount;                      /* 0: wildcard probe only */
    MTK_WLAN_SSID Ssids[MTK_WLAN_MAX_SCAN_SSIDS];
    uint16_t ChannelCount;                  /* 0: every supported channel */
    MTK_WLAN_CHANNEL Channels[MTK_WLAN_MAX_CHANNELS];
    bool Passive;
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];       /* ff:ff:ff:ff:ff:ff for any */
    const uint8_t *ExtraIes;                /* appended to probe requests */
    uint16_t ExtraIeBytes;
} MTK_WLAN_SCAN_REQUEST;

typedef struct {
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];
    MTK_WLAN_CHANNEL Channel;
    int8_t RssiDbm;
    bool ProbeResponse;                     /* false: beacon */
    uint64_t Timestamp;
    uint16_t BeaconInterval, Capability;
    const uint8_t *Ies;                     /* information elements only */
    uint16_t IeBytes;
    const uint8_t *Frame;                   /* whole 802.11 management frame */
    uint16_t FrameBytes;
} MTK_WLAN_BSS_REPORT;

/* IEEE 802.11 authentication algorithm numbers. */
#define MTK_WLAN_AUTH_OPEN 0U
#define MTK_WLAN_AUTH_SAE 3U
/* IEEE 802.11 cipher/AKM suite selectors (OUI 00-0F-AC). */
#define MTK_WLAN_SUITE(Type) (0x000fac00UL | (uint32_t)(Type))
#define MTK_WLAN_CIPHER_NONE 0UL
#define MTK_WLAN_CIPHER_TKIP MTK_WLAN_SUITE(2)
#define MTK_WLAN_CIPHER_CCMP MTK_WLAN_SUITE(4)
#define MTK_WLAN_CIPHER_BIP_CMAC MTK_WLAN_SUITE(6)
#define MTK_WLAN_CIPHER_GCMP MTK_WLAN_SUITE(8)
#define MTK_WLAN_AKM_PSK MTK_WLAN_SUITE(2)
#define MTK_WLAN_AKM_SAE MTK_WLAN_SUITE(8)

typedef enum {
    MtkWlanPhyDsss = 1U << 0,
    MtkWlanPhyErp  = 1U << 1,
    MtkWlanPhyOfdm = 1U << 2,
    MtkWlanPhyHt   = 1U << 3,
    MtkWlanPhyVht  = 1U << 4
} MTK_WLAN_PHY;

typedef struct {
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];
    MTK_WLAN_CHANNEL Channel;
    MTK_WLAN_SSID Ssid;
    uint8_t AllowedPhys;                  /* MTK_WLAN_PHY bits, zero for any */
    int8_t RssiDbm;
    uint16_t BeaconInterval, Capability;
    const uint8_t *BssIes;                  /* IEs of the selected beacon/probe response */
    uint16_t BssIeBytes;
    uint16_t AuthAlgorithm;                 /* OPEN: core authenticates; SAE: external */
    uint32_t PairwiseCipher, GroupCipher, GroupManagementCipher, Akm;
    bool ManagementFrameProtection;
    const uint8_t *AssocIes;                /* RSN/RSNXE/extended capabilities/vendor IEs */
    uint16_t AssocIeBytes;
    uint16_t ListenInterval;
    bool HavePmkid;
    uint8_t Pmkid[16];
    uint8_t CurrentAp[MTK_WLAN_ETH_ALEN]; /* previous AP for reassociation */
} MTK_WLAN_CONNECT_REQUEST;

typedef enum {
    MtkWlanPhaseNone = 0,
    MtkWlanPhaseJoin,           /* BSS/STA records, channel grant */
    MtkWlanPhaseAuthentication,
    MtkWlanPhaseAssociation
} MTK_WLAN_PHASE;

typedef struct {
    MTK_WLAN_STATUS Status;
    MTK_WLAN_PHASE FailedPhase;
    uint16_t StatusCode;                    /* 802.11 status from the peer, if any */
    uint16_t AssociationId;
    MTK_WLAN_PHY Phy;
    uint8_t ChannelWidth;                  /* MHz */
    bool Qos;
    uint8_t Bssid[MTK_WLAN_ETH_ALEN];
    const uint8_t *RequestFrame;            /* association request as sent */
    uint16_t RequestBytes;
    const uint8_t *ResponseFrame;           /* refused authentication or association response as received */
    uint16_t ResponseBytes;
} MTK_WLAN_ASSOC_RESULT;

typedef enum { MtkWlanKeyPairwise = 0, MtkWlanKeyGroup, MtkWlanKeyIgtk } MTK_WLAN_KEY_TYPE;

typedef struct {
    MTK_WLAN_KEY_TYPE Type;
    uint8_t Index;                          /* 0-3 group, 4-5 IGTK, 0 pairwise */
    uint32_t Cipher;
    uint8_t Peer[MTK_WLAN_ETH_ALEN];
    uint8_t KeyBytes;
    uint8_t Key[MTK_WLAN_MAX_KEY_BYTES];
} MTK_WLAN_KEY;

typedef enum {
    MtkWlanPowerActive = 0,     /* CAM */
    MtkWlanPowerSaveFast,       /* fast PSP */
    MtkWlanPowerSaveMax         /* max PSP */
} MTK_WLAN_POWER_MODE;

/* Receive flags. */
#define MTK_WLAN_RX_EAPOL 0x1U          /* ethertype 0x888e */
#define MTK_WLAN_RX_UNPROTECTED 0x2U    /* arrived without encryption */
#define MTK_WLAN_RX_QOS 0x4U            /* received QoS data */
/* TID bits in TX and RX flags. */
#define MTK_WLAN_TID_SHIFT 4U
#define MTK_WLAN_TID_MASK (7U << MTK_WLAN_TID_SHIFT)
/* Transmit flags. */
#define MTK_WLAN_TX_EXEMPT 0x1U         /* send before keys (EAPOL), unencrypted */

typedef struct {
    void *Context;
    void (*BssReport)(void *Context, const MTK_WLAN_BSS_REPORT *Report);
    void (*ScanComplete)(void *Context, MTK_WLAN_STATUS Status);
    /* Authentication frames while external (SAE) authentication runs. */
    void (*AuthenticationReceived)(void *Context, const uint8_t *Frame, uint16_t Bytes);
    void (*AssociationComplete)(void *Context, const MTK_WLAN_ASSOC_RESULT *Result);
    /* Local: MtkWlanDisconnect or the stop asked for it. Frame: the AP's
     * deauthentication or disassociation, NULL when the AP went silent. */
    void (*Disconnected)(void *Context, uint16_t ReasonCode, bool Local, const uint8_t *Frame, uint16_t Bytes);
    /* 802.3 frame: destination, source, ethertype, payload. */
    void (*Receive)(void *Context, const uint8_t *Frame, uint32_t Bytes, uint32_t Flags);
    /* No room for another one: received frames stay in the ring until the
     * next service (halRxReceiveRFBs without a free RFB). */
    bool (*ReceiveFull)(void *Context);
    void (*TransmitComplete)(void *Context, uint32_t Cookie, MTK_WLAN_STATUS Status);
    void (*LinkQuality)(void *Context, int8_t RssiDbm, uint32_t TxRateKbps);
    /* Firmware or bus failure; the front end stops and may restart the core.
     * Stage is an MTK_WLAN_STAGE value for the diagnostic record. */
    void (*Fault)(void *Context, MTK_WLAN_STATUS Status, uint32_t Stage, uint32_t Detail);
} MTK_WLAN_EVENTS;

/* Start stages, also used by the diagnostic record and Fault. */
typedef enum {
    MtkWlanStageNone = 0,
    MtkWlanStageDriverOwn,
    MtkWlanStageDmaInit,
    MtkWlanStageFirmwarePlan,
    MtkWlanStageFirmwareDownload,
    MtkWlanStageFirmwareStart,
    MtkWlanStageFirmwareReady,
    MtkWlanStageCapability,
    MtkWlanStageConfiguration,
    MtkWlanStageRunning,
    MtkWlanStageStop,
    MtkWlanStageCount
} MTK_WLAN_STAGE;

typedef struct MTK_WLAN_CORE MTK_WLAN_CORE;

/* Caller allocates MtkWlanCoreBytes() zeroed, 8-byte aligned bytes. */
size_t MtkWlanCoreBytes(void);
uint32_t MtkWlanCoreDmaBytes(void);

MTK_WLAN_STATUS MtkWlanCoreInit(MTK_WLAN_CORE *Core, const MTK_WLAN_PLATFORM *Platform,
                                const MTK_WLAN_EVENTS *Events, const MTK_WLAN_DMA_REGION *Dma);
/* Driver own, WFDMA, firmware download (Adie selects the image the caller
 * passes: 0x6631 -> WIFI_RAM_CODE_soc2_2_1d_1.bin, 0x6635 -> ..._1e_1.bin),
 * firmware ready, NIC capability and the default configuration. On failure
 * the core is stopped; *Stage names the failed step and *Detail carries the
 * core's source-defined detail for that step. */
MTK_WLAN_STATUS MtkWlanCoreStart(MTK_WLAN_CORE *Core, uint32_t Adie,
                                 const uint8_t *RamImage, size_t RamBytes,
                                 MTK_WLAN_CAPABILITIES *Capabilities, uint32_t *Stage,
                                 uint32_t *Detail);
/* Stops WFDMA, masks interrupts and returns firmware own. Idempotent;
 * safe after a failed Start and from the CONN revoke callback. */
MTK_WLAN_STATUS MtkWlanCoreStop(MTK_WLAN_CORE *Core);
/* Explicit owner-control primitives. Acquire may poll for up to the LPCTL
 * timeout and must run at PASSIVE_LEVEL with all core activity serialized;
 * never call it under a spin lock or from a DPC. Release returns Pending while
 * either RX ring has unserviced descriptors. The KMDF front end keeps driver
 * ownership throughout D0. */
MTK_WLAN_STATUS MtkWlanCoreAcquire(MTK_WLAN_CORE *Core);
MTK_WLAN_STATUS MtkWlanCoreRelease(MTK_WLAN_CORE *Core);
/* Caller serializes these queries with start and stop. */
bool MtkWlanCoreDmaQuiesced(const MTK_WLAN_CORE *Core);
/* Something since the last start made stock reset the chip
 * (GL_DEFAULT_RESET_TRIGGER). Stays valid after MtkWlanCoreStop. */
bool MtkWlanCoreResetRequested(const MTK_WLAN_CORE *Core);
/* Interrupt status bits already acknowledged by the CONN owner, whose ISR
 * also cleared WPDMA_INT_MSK. Clears MCU2HOST_SW_INT_STA, services the rings
 * and, while started and not faulted, re-arms WPDMA_INT_MSK. */
MTK_WLAN_STATUS MtkWlanCoreService(MTK_WLAN_CORE *Core, uint32_t InterruptStatus);
/* Call when the next time-based core action is due. */
void MtkWlanCoreTick(MTK_WLAN_CORE *Core);
/* Absolute microsecond deadline for the next required core tick; zero means
 * interrupts or OS requests are the only work currently pending. */
uint64_t MtkWlanCoreNextTickDueUs(MTK_WLAN_CORE *Core);

/* Needs an idle link and no scan. */
MTK_WLAN_STATUS MtkWlanSetAddress(MTK_WLAN_CORE *Core, const uint8_t Address[MTK_WLAN_ETH_ALEN]);
/* Off ends the scan and the link: MtkWlanPending while that takes a
 * Disconnected event, after which the call is repeated. */
MTK_WLAN_STATUS MtkWlanSetRadio(MTK_WLAN_CORE *Core, bool On);
/* For this and later connections. */
MTK_WLAN_STATUS MtkWlanSetPowerMode(MTK_WLAN_CORE *Core, MTK_WLAN_POWER_MODE Mode);
MTK_WLAN_POWER_MODE MtkWlanCurrentPowerMode(const MTK_WLAN_CORE *Core);
MTK_WLAN_STATUS MtkWlanSetReceiveFilter(MTK_WLAN_CORE *Core, uint32_t Filter);
MTK_WLAN_STATUS MtkWlanSetMulticastList(MTK_WLAN_CORE *Core, const uint8_t *Addresses, uint32_t Count);

MTK_WLAN_STATUS MtkWlanScan(MTK_WLAN_CORE *Core, const MTK_WLAN_SCAN_REQUEST *Request);
MTK_WLAN_STATUS MtkWlanScanAbort(MTK_WLAN_CORE *Core);

/* OPEN: completes with AssociationComplete. SAE: after the join phase the
 * core waits; the front end sends SAE frames with MtkWlanSendAuthentication
 * and, once SAE succeeded, calls MtkWlanAssociate. */
MTK_WLAN_STATUS MtkWlanConnect(MTK_WLAN_CORE *Core, const MTK_WLAN_CONNECT_REQUEST *Request);
MTK_WLAN_STATUS MtkWlanSendAuthentication(MTK_WLAN_CORE *Core, uint16_t Algorithm,
                                          uint16_t Transaction, uint16_t StatusCode,
                                          const uint8_t *Body, uint16_t BodyBytes);
MTK_WLAN_STATUS MtkWlanAssociate(MTK_WLAN_CORE *Core);
/* Ends a join at once. A connection needs MtkWlanPending: Disconnected
 * follows when the deauthentication left the station. */
MTK_WLAN_STATUS MtkWlanDisconnect(MTK_WLAN_CORE *Core, uint16_t ReasonCode);

MTK_WLAN_STATUS MtkWlanSetKey(MTK_WLAN_CORE *Core, const MTK_WLAN_KEY *Key);
MTK_WLAN_STATUS MtkWlanDeleteKey(MTK_WLAN_CORE *Core, MTK_WLAN_KEY_TYPE Type, uint8_t Index,
                                 const uint8_t Peer[MTK_WLAN_ETH_ALEN]);
/* Data frames other than exempt ones flow only while the port is open. */
MTK_WLAN_STATUS MtkWlanSetPortOpen(MTK_WLAN_CORE *Core, bool Open);

/* Copies the frame into a TX buffer. MtkWlanBusy when no buffer is free, the
 * pairwise key is not ready yet or the radio is off the channel: try again
 * once MtkWlanTransmitSlots is not 0. */
MTK_WLAN_STATUS MtkWlanTransmit(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes,
                                uint32_t Flags, uint32_t Cookie);
/* Room for the frame that was refused last and those behind it. */
uint32_t MtkWlanTransmitSlots(const MTK_WLAN_CORE *Core);

#endif
