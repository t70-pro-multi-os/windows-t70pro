/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Wi-Fi RAM code download for the CONNAC v2 image format.
 *
 * Stock flow (chips/common/fw_dl.c): wlanConnacFormatDownload ->
 * wlanGetConnacTailerInfo -> wlanImageSectionDownloadStage (per region:
 * EMI regions copied to the consys EMI by wlanDownloadEMISection, the others
 * by wlanImageSectionConfig (INIT_CMD_ID_DOWNLOAD_CONFIG, acknowledged) and
 * wlanImageSectionDownload (2 KiB PDA scatter packets)) -> wlanDetectRamEntry
 * -> wlanConfigWifiFunc (INIT_CMD_ID_WIFI_START, acknowledged); then
 * wlanCheckWifiFunc polls the ready bits. Init commands and scatter packets
 * both use TX ring 3 (u2TxInitCmdPort = u2TxFwDlPort); init events arrive on
 * RX ring 1 (HIF_IMG_DL_STATUS_PORT_IDX).
 */
#include "WlanInternal.h"

#define COMMON_TAILER_BYTES     36U     /* TAILER_COMMON_FORMAT_T */
#define REGION_TAILER_BYTES     40U     /* TAILER_REGION_FORMAT_T */
#define FEATURE_ENCRYPTED       0x01U   /* FW_FEATURE_SET_ENCRY */
#define FEATURE_KEY_MASK        0x06U   /* FW_FEATURE_SET_KEY_MASK */
#define FEATURE_COMPRESSED      0x08U   /* FW_FEATURE_COMPRESS_IMG */
#define FEATURE_ENCRYPT_MODE    0x10U   /* FW_FEATURE_ENCRY_MODE */
#define FEATURE_RAM_ENTRY       0x20U   /* FW_FEATURE_OVERRIDE_RAM_ADDR */
#define FEATURE_NO_DOWNLOAD     0x40U   /* FW_FEATURE_NOT_DOWNLOAD */
#define FEATURE_EMI             0x80U   /* FW_FEATURE_DL_TO_EMI */
#define EMI_PREFIX              0xf0000000U
#define EMI_OFFSET_MASK         0x00ffffffU   /* WIFI_EMI_ADDR_MASK */
/* DOWNLOAD_CONFIG data mode (fw_dl.h). */
#define MODE_ENCRYPTION         0x00000001U
#define MODE_RESET              0x00000008U
#define MODE_SCRAMBLE           0x00000040U
#define MODE_ACK                0x80000000U   /* CFG_ENABLE_FW_DOWNLOAD_ACK */

#define INIT_CMD_DOWNLOAD_CONFIG 1U
#define INIT_CMD_WIFI_START      2U
#define INIT_EVENT_CMD_RESULT    1U
#define INIT_PQ_ID               0x8000U  /* INIT_CMD_PQ_ID */
#define INIT_PDA_PQ_ID           0xf800U  /* INIT_CMD_PDA_PQ_ID */
#define INIT_PACKET_TYPE         0xa0U    /* INIT_CMD_PACKET_TYPE_ID */
#define INIT_PKT_FT_CMD          0x2U
#define INIT_PKT_FT_PDA          0x3U
#define START_OVERRIDE_ADDRESS   0x1U
#define SCATTER_BYTES            2048U    /* CMD_PKT_SIZE_FOR_IMAGE */
#define INIT_RESPONSE_US         3000000U /* CFG_DEFAULT_RX_RESPONSE_TIMEOUT */
#define READY_TIMEOUT_US         2500000U /* 500 x 5 ms, CFG_MTK_ANDROID_WMT */
#define POLL_US                  1000U
#define TX_WAIT_US               1000000U

static uint32_t Get32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) |
           ((uint32_t)Bytes[2] << 16) | ((uint32_t)Bytes[3] << 24);
}

static bool Overlaps(uint64_t A, uint64_t ALength, uint64_t B, uint64_t BLength)
{
    return A < B + BLength && B < A + ALength;
}

MTK_WLAN_STATUS WlanFirmwarePlan(const uint8_t *Image, size_t Bytes, uint32_t EmiOffset,
                                 uint32_t EmiBytes, WLAN_FW_PLAN *Plan)
{
    WLAN_FW_PLAN Result;
    memset(&Result, 0, sizeof(Result));
    if (!Image || !Plan || Bytes < COMMON_TAILER_BYTES || Bytes > (64U << 20))
        return MtkWlanInvalid;
    const size_t CommonOffset = Bytes - COMMON_TAILER_BYTES;
    const uint8_t *Common = Image + CommonOffset;
    const unsigned Count = Common[2];
    /* ucFormatVer 2 is the CONNAC region tailer this loader understands. */
    if (Common[3] != 2)
        return MtkWlanUnsupported;
    if (Count == 0 || Count > WLAN_FW_MAX_REGIONS || (size_t)Count * REGION_TAILER_BYTES > CommonOffset)
        return MtkWlanInvalid;
    const size_t TailerOffset = CommonOffset - (size_t)Count * REGION_TAILER_BYTES;
    size_t Payload = 0;
    for (unsigned Index = 0; Index < Count; ++Index) {
        const uint8_t *Tailer = Image + TailerOffset + (size_t)Index * REGION_TAILER_BYTES;
        WLAN_FW_REGION *Region = &Result.Regions[Index];
        Region->Address = Get32(Tailer + 16);
        Region->Length = Get32(Tailer + 20);
        Region->Features = Tailer[24];
        Region->ImageOffset = (uint32_t)Payload;
        if (Region->Features & FEATURE_COMPRESSED)
            return MtkWlanUnsupported;
        if (Region->Length == 0 || Region->Length > TailerOffset - Payload)
            return MtkWlanInvalid;
        Payload += Region->Length;
        if (Region->Features & FEATURE_NO_DOWNLOAD)
            continue;
        if (Region->Features & FEATURE_EMI) {
            const uint32_t Offset = Region->Address & EMI_OFFSET_MASK;
            if ((Region->Address & ~EMI_OFFSET_MASK) != EMI_PREFIX ||
                (Region->Features & FEATURE_RAM_ENTRY) ||
                Offset < EmiOffset || Region->Length > EmiBytes ||
                Offset - EmiOffset > EmiBytes - Region->Length)
                return MtkWlanInvalid;
            Region->Emi = true;
            Region->Address = Offset;
        } else {
            if ((uint64_t)Region->Address + Region->Length > (UINT64_C(1) << 32))
                return MtkWlanInvalid;
            if (Region->Features & FEATURE_ENCRYPTED) {
                Region->DataMode = MODE_RESET | (Region->Features & FEATURE_KEY_MASK) | MODE_ENCRYPTION;
                if (Region->Features & FEATURE_ENCRYPT_MODE)
                    Region->DataMode |= MODE_SCRAMBLE;
            }
            Region->DataMode |= MODE_ACK;
            if (Region->Features & FEATURE_RAM_ENTRY) {
                if (Region->Address == 0 || Result.Entry != 0)
                    return MtkWlanInvalid;
                Result.Entry = Region->Address;
            }
            Result.CommandBytes += Region->Length;
        }
        for (unsigned Earlier = 0; Earlier < Index; ++Earlier) {
            const WLAN_FW_REGION *Other = &Result.Regions[Earlier];
            if ((Other->Features & FEATURE_NO_DOWNLOAD) == 0 && Other->Emi == Region->Emi &&
                Overlaps(Other->Address, Other->Length, Region->Address, Region->Length))
                return MtkWlanInvalid;
        }
    }
    if (Result.Entry == 0 || Result.CommandBytes == 0)
        return MtkWlanInvalid;
    Result.Count = (uint8_t)Count;
    /* aucRamBuiltDate, used as the build string. */
    for (unsigned Index = 0; Index < sizeof(Result.Build) - 1 && Index < 15; ++Index) {
        const uint8_t Char = Common[17 + Index];
        if (Char < 0x20 || Char > 0x7e)
            break;
        Result.Build[Index] = (char)Char;
    }
    *Plan = Result;
    return MtkWlanOk;
}

/* Puts the 32-byte INIT_HIF_TX_HEADER_PENDING_FOR_HW_32BYTES and the
 * INIT_HIF_TX_HEADER of asicFillInitCmdTxdInfo in front of a payload. */
static void InitHeader(uint8_t *Frame, uint32_t Total, uint8_t Cid, uint8_t Seq)
{
    memset(Frame, 0, WLAN_INIT_HEADER_BYTES);
    WlanPut16(Frame, (uint16_t)Total);
    WlanPut16(Frame + 2, Cid ? INIT_PQ_ID : INIT_PDA_PQ_ID);
    Frame[5] = INIT_PACKET_TYPE;
    Frame[7] = Cid ? INIT_PKT_FT_CMD : INIT_PKT_FT_PDA;
    WlanPut16(Frame + 32, (uint16_t)(Total - 32));
    Frame[36] = Cid;
    Frame[37] = INIT_PACKET_TYPE;
    Frame[39] = Seq;
}

/* Blocking post on the download ring for Start: waits for a free slot. */
static MTK_WLAN_STATUS PostInit(MTK_WLAN_CORE *Core, const uint8_t *Frame, uint32_t Bytes)
{
    WLAN_RING *Ring = &Core->Rings[WlanRingTxFwdl];
    const uint64_t Deadline = WlanNow(Core) + TX_WAIT_US;
    for (;;) {
        const MTK_WLAN_STATUS Status = WlanTxPostCopy(Core, Ring, Frame, Bytes);
        if (Status != MtkWlanBusy)
            return Status;
        if (WlanNow(Core) >= Deadline)
            return MtkWlanTimeout;
        WlanStall(Core, POLL_US);
    }
}

/* Waits for INIT_EVENT_ID_CMD_RESULT with the given sequence number
 * (wlanConfigWifiFuncStatus). Any other event is a firmware error. */
static MTK_WLAN_STATUS WaitInitResult(MTK_WLAN_CORE *Core, uint8_t Seq, uint32_t *Detail)
{
    WLAN_RING *Ring = &Core->Rings[WlanRingRxEvent];
    const uint64_t Deadline = WlanNow(Core) + INIT_RESPONSE_US;
    for (;;) {
        uint32_t Buffer = 0, Bytes = 0;
        MTK_WLAN_STATUS Status = WlanRxTake(Core, Ring, &Buffer, &Bytes);
        if (Status == MtkWlanDeviceError)
            return Status;
        if (Status == MtkWlanOk) {
            uint8_t Event[WLAN_RXD_BYTES + 8 + 4];
            const uint32_t Need = sizeof(Event);
            if (Bytes >= Need)
                WlanDmaRead(Core, Buffer, Event, Need);
            WlanRxRelease(Core, Ring);
            // Reclaim and account for truncated or segmented descriptors. They
            // cannot satisfy the wait or extend its deadline.
            if (!Bytes) {
                if (WlanNow(Core) >= Deadline) {
                    *Detail = Seq;
                    return MtkWlanTimeout;
                }
                WlanStall(Core, POLL_US);
                continue;
            }
            *Detail = Bytes < Need ? 0xffff0000U | Bytes :
                      ((uint32_t)Event[WLAN_RXD_BYTES + 4] << 24) |
                      ((uint32_t)Event[WLAN_RXD_BYTES + 5] << 16) |
                      ((uint32_t)Event[WLAN_RXD_BYTES + 8] << 8) | Event[WLAN_RXD_BYTES + 9];
            if (Bytes < Need || Event[WLAN_RXD_BYTES + 4] != INIT_EVENT_CMD_RESULT ||
                Event[WLAN_RXD_BYTES + 5] != Seq || Event[WLAN_RXD_BYTES + 8] != 0)
                return MtkWlanFirmwareError;
            return MtkWlanOk;
        }
        if (WlanNow(Core) >= Deadline) {
            *Detail = Seq;
            return MtkWlanTimeout;
        }
        WlanStall(Core, POLL_US);
    }
}

static MTK_WLAN_STATUS InitCommand(MTK_WLAN_CORE *Core, uint8_t Cid, uint32_t A, uint32_t B,
                                   uint32_t C, uint32_t PayloadBytes, uint32_t *Detail)
{
    uint8_t Frame[WLAN_INIT_HEADER_BYTES + 12];
    const uint32_t Total = WLAN_INIT_HEADER_BYTES + PayloadBytes;
    const uint8_t Seq = WlanNextSeq(Core);
    InitHeader(Frame, Total, Cid, Seq);
    WlanPut32(Frame + WLAN_INIT_HEADER_BYTES, A);
    WlanPut32(Frame + WLAN_INIT_HEADER_BYTES + 4, B);
    WlanPut32(Frame + WLAN_INIT_HEADER_BYTES + 8, C);
    MTK_WLAN_STATUS Status = PostInit(Core, Frame, Total);
    if (Status != MtkWlanOk) {
        *Detail = Cid;
        return Status == MtkWlanTimeout ? MtkWlanTimeout : MtkWlanDeviceError;
    }
    return WaitInitResult(Core, Seq, Detail);
}

static MTK_WLAN_STATUS Scatter(MTK_WLAN_CORE *Core, const uint8_t *Data, uint32_t Bytes, uint32_t *Detail)
{
    for (uint32_t Offset = 0; Offset < Bytes; Offset += SCATTER_BYTES) {
        const uint32_t Chunk = Bytes - Offset < SCATTER_BYTES ? Bytes - Offset : SCATTER_BYTES;
        uint8_t *Frame = Core->TxStage;
        /* The scatter header carries a sequence number like every init
         * command (asicFillInitCmdTxdInfo); nothing acknowledges it. */
        InitHeader(Frame, WLAN_INIT_HEADER_BYTES + Chunk, 0, WlanNextSeq(Core));
        memcpy(Frame + WLAN_INIT_HEADER_BYTES, Data + Offset, Chunk);
        const MTK_WLAN_STATUS Status = PostInit(Core, Frame, WLAN_INIT_HEADER_BYTES + Chunk);
        if (Status != MtkWlanOk) {
            *Detail = Offset;
            return Status == MtkWlanTimeout ? MtkWlanTimeout : MtkWlanDeviceError;
        }
    }
    return MtkWlanOk;
}

MTK_WLAN_STATUS WlanFirmwareDownload(MTK_WLAN_CORE *Core, const uint8_t *Image,
                                     const WLAN_FW_PLAN *Plan, uint32_t *Stage, uint32_t *Detail)
{
    MTK_WLAN_STATUS Status = MtkWlanOk;
    *Stage = MtkWlanStageFirmwareDownload;
    WlanFirmwareDownloadMode(Core, true);
    for (unsigned Index = 0; Index < Plan->Count && Status == MtkWlanOk; ++Index) {
        const WLAN_FW_REGION *Region = &Plan->Regions[Index];
        const uint8_t *Data = Image + Region->ImageOffset;
        *Detail = Index;
        if (Region->Features & FEATURE_NO_DOWNLOAD)
            continue;
        if (Region->Emi) {
            Status = Core->Platform.EmiWrite(Core->Platform.Context, Region->Address, Data,
                                             Region->Length);
            if (Status != MtkWlanOk)
                Status = Status == MtkWlanRemoved ? MtkWlanRemoved : MtkWlanDeviceError;
            continue;
        }
        Status = InitCommand(Core, INIT_CMD_DOWNLOAD_CONFIG, Region->Address, Region->Length,
                             Region->DataMode, 12, Detail);
        if (Status == MtkWlanOk)
            Status = Scatter(Core, Data, Region->Length, Detail);
    }
    if (Status == MtkWlanOk) {
        *Stage = MtkWlanStageFirmwareStart;
        Status = InitCommand(Core, INIT_CMD_WIFI_START, START_OVERRIDE_ADDRESS, Plan->Entry, 0, 8,
                             Detail);
    }
    WlanFirmwareDownloadMode(Core, false);
    if (Status != MtkWlanOk)
        return Status;
    *Stage = MtkWlanStageFirmwareReady;
    return WlanWaitReady(Core, true, Detail);
}

/* wlanCheckWifiFunc: SW_SYNC0 ready bits set (On) or cleared (!On). */
MTK_WLAN_STATUS WlanWaitReady(MTK_WLAN_CORE *Core, bool On, uint32_t *Detail)
{
    const uint64_t Deadline = WlanNow(Core) + READY_TIMEOUT_US;
    for (;;) {
        const uint32_t Value = WlanRead(Core, WLAN_REG_SW_SYNC0);
        *Detail = Value;
        if (Value == UINT32_MAX)
            return MtkWlanDeviceError;
        if (On ? (Value & WLAN_SW_SYNC0_READY) == WLAN_SW_SYNC0_READY :
                 (Value & WLAN_SW_SYNC0_READY) != WLAN_SW_SYNC0_READY)
            return MtkWlanOk;
        if (WlanNow(Core) >= Deadline)
            return MtkWlanTimeout;
        WlanStall(Core, POLL_US * 5);
    }
}

bool WlanFirmwareReady(MTK_WLAN_CORE *Core)
{
    return (WlanRead(Core, WLAN_REG_SW_SYNC0) & WLAN_SW_SYNC0_READY) == WLAN_SW_SYNC0_READY;
}
