/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_CONN_MODEL_H
#define MTK_WLAN_CONN_MODEL_H

/*
 * Host model of the CONN WLAN function behind MTK_WLAN_PLATFORM: register
 * file with driver-own semantics, WFDMA rings that consume TX descriptors and
 * fill RX descriptors in the shared DMA region, and a firmware emulator for
 * the ROM download agent and the RAM firmware (init commands, scatter
 * download, WIFI_START, NIC capability, scan, join, auth/assoc, keys, data).
 */
#include "WlanCore.h"

#define MODEL_REGS (0x100000U / 4U)
#define MODEL_MAX_FRAMES 64U
#define MODEL_FRAME_BYTES 4096U
#define MODEL_LOG 256U

typedef struct {
    uint32_t Ring;          /* RX ring 0 or 1 */
    uint32_t Bytes;
    uint8_t Data[MODEL_FRAME_BYTES];
    uint32_t Control;       /* override for descriptor word 1 (0: normal) */
    uint64_t DueUs;
} MODEL_RX;

typedef struct {
    uint32_t Address, Length, Mode, Received, ImageOffset;
    uint8_t Features;
    bool Done;
} MODEL_REGION;

typedef struct {
    /* Hardware */
    uint32_t Regs[MODEL_REGS];
    bool FwOwn;
    uint32_t OwnDelayReads;         /* LPCTL reads before driver own shows */
    bool OwnStuck;
    uint32_t OwnViolations;         /* WFDMA access while firmware own */
    uint32_t RangeViolations;       /* access outside the WLAN bus2chip ranges */
    uint32_t TxDidx[16], RxDidx[2];
    bool StaleRx;                   /* advance DIDX without DMA done */
    uint32_t InterruptPending;
    /* MCU2HOST_SW_INT_STA (0x41f0, write-1-to-clear). While it has a bit
     * MCU2HOST_SW_INT_ENA allows, WPDMA_INT_STA bit 29 reads set. */
    uint32_t SoftwareStatus;
    bool InterruptEnabled;
    uint32_t SetInterruptCalls;
    uint32_t IsrClaims;             /* GSIV 441 entries the CONN owner claimed */
    uint32_t FwdlFailureDiagCalls;
    MTK_WLAN_FWDL_DIAG FwdlFailureDiag;
    bool DisabledArmed;             /* SetInterrupt(false) with WPDMA_INT_MSK set */
    bool RevokeSetInterrupt;        /* SetInterrupt and EmiWrite fail */
    uint64_t NowUs;
    uint64_t StalledUs;
    uint32_t Barriers;

    /* Shared memory */
    volatile uint8_t *DmaVa;
    uint64_t DmaBus;
    uint32_t DmaBytes;

    /* EMI */
    uint8_t *Emi;
    uint32_t EmiOffset, EmiBytes;
    uint32_t EmiWrites;
    bool EmiOutOfRange;

    /* Stock image the firmware model expects */
    const uint8_t *Image;
    size_t ImageBytes;

    /* ROM / firmware state */
    enum { ModelRom, ModelRam, ModelOff } Fw;
    MODEL_REGION Regions[8];
    uint32_t RegionCount, CurrentRegion;
    bool InRegion;
    uint32_t ScatterPackets, ScatterBytes, DownloadErrors;
    uint32_t StartAddress, StartOverride, ExpectEntry, Boots;
    uint32_t IgnoredInit, IgnoredCommands;
    uint8_t LastInitSeq;
    bool NeverReady, BadInitEvent, BadInitSeq, DropInitEvent, InitStatusError;
    bool SleepProtectStuck;
    unsigned HifResetWrites;
    bool ReadyAfterPowerOff;

    /* RAM firmware */
    uint8_t Mac[6];
    uint32_t Commands, CommandLog[MODEL_LOG];
    uint8_t LastSeq;
    bool DropCommands;              /* never answer */
    bool WrongSeq;                  /* answer with another sequence number */
    bool CapabilityNoMac;
    uint32_t DropCid;               /* drop only this CID (0: none) */
    uint8_t LastScanSeq;
    bool ScanHold;                  /* do not finish the scan */
    uint32_t ScanRequests, ScanCancels;
    uint32_t BssActive, StaRecState, StaRecWlanIdx, StaRecRemoves;
    bool ChannelHold;
    uint32_t ChannelRequests, ChannelAborts;
    uint32_t Keys[8], KeyCommands, KeyRemoves;
    uint32_t PowerMode, PowerCommands, RadioCommands, NicPowerOff;
    uint32_t CountryCommands;
    char Country[3];

    /* Air side */
    uint8_t ApBssid[6];
    uint8_t ApChannel;
    bool ApRsn;
    uint16_t AuthStatus, AssocStatus;
    bool ApSilent;
    uint32_t AuthFrames, AssocFrames, DeauthFrames, DataFrames, EapolFrames, MgmtFrames;
    uint16_t LastDeauthReason;
    uint8_t LastAuth[512];
    uint32_t LastAuthBytes;
    uint8_t LastData[2048];
    uint32_t LastDataBytes;
    bool LastDataProtected;
    bool HoldTxReports;             /* do not return MSDU tokens */
    uint32_t HeldTokens[64], HeldCount;

    /* Pending RX */
    MODEL_RX Rx[MODEL_MAX_FRAMES];
    uint32_t RxCount;
} CONN_MODEL;

void ModelInit(CONN_MODEL *Model, volatile uint8_t *DmaVa, uint64_t DmaBus, uint32_t DmaBytes,
               uint8_t *Emi, uint32_t EmiOffset, uint32_t EmiBytes);
void ModelPlatform(CONN_MODEL *Model, MTK_WLAN_PLATFORM *Platform);
/* Moves queued RX into rings. While GSIV 441 is connected and asserted
 * (WPDMA_INT_STA & WPDMA_INT_MSK), runs the CONN owner's ISR: clears
 * WPDMA_INT_MSK, acknowledges WPDMA_INT_STA and returns the status it hands
 * to MtkWlanCoreService. Returns 0 when the line is low or not connected. */
uint32_t ModelTakeInterrupt(CONN_MODEL *Model);
/* GSIV 441 level: connected and WPDMA_INT_STA & WPDMA_INT_MSK. */
bool ModelLineAsserted(CONN_MODEL *Model);
void ModelAdvance(CONN_MODEL *Model, uint64_t Microseconds);

/* Firmware-generated traffic. */
void ModelQueueEvent(CONN_MODEL *Model, uint8_t Eid, uint8_t Seq, const void *Body, uint32_t Bytes);
void ModelQueueFrame(CONN_MODEL *Model, const uint8_t *Frame, uint32_t Bytes, uint8_t Channel,
                     int8_t Rssi);
void ModelQueueRaw(CONN_MODEL *Model, uint32_t Ring, const uint8_t *Data, uint32_t Bytes,
                   uint32_t Control);
void ModelQueueBeacon(CONN_MODEL *Model, const uint8_t Bssid[6], const char *Ssid, uint8_t Channel,
                      bool Rsn, bool Probe);
void ModelReleaseTokens(CONN_MODEL *Model);
void ModelBeaconLoss(CONN_MODEL *Model);
void ModelPeerDeauth(CONN_MODEL *Model, uint16_t Reason);
void ModelQueueEapol(CONN_MODEL *Model, const uint8_t *Payload, uint32_t Bytes);

#endif
