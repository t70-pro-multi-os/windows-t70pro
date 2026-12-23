/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "DataFrame.h"

#define FC0_TYPE_MASK 0x0cU
#define FC0_TYPE_DATA 0x08U
#define FC0_SUBTYPE_QOS 0x80U
#define FC0_SUBTYPE_NULL 0x40U       /* Null and QoS Null: no body */
#define FC1_TO_DS 0x01U
#define FC1_FROM_DS 0x02U
#define FC1_PROTECTED 0x40U
#define FC1_ORDER 0x80U

static const uint8_t Rfc1042[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
static const uint8_t BridgeTunnel[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0xf8};

static void Copy(uint8_t *Out, const uint8_t *In, uint32_t Bytes)
{
    for (uint32_t Index = 0; Index < Bytes; ++Index) {
        Out[Index] = In[Index];
    }
}

static bool Same(const uint8_t *A, const uint8_t *B, uint32_t Bytes)
{
    for (uint32_t Index = 0; Index < Bytes; ++Index) {
        if (A[Index] != B[Index]) {
            return false;
        }
    }
    return true;
}

uint16_t DataFrameEthertype(const uint8_t *Frame, uint32_t Bytes)
{
    return Frame && Bytes >= DATA_FRAME_ETH_HEADER ? (uint16_t)(Frame[12] << 8 | Frame[13]) : 0;
}

uint32_t DataFrameTo8023(const uint8_t *Frame, uint32_t Bytes, uint8_t *Out, uint32_t Capacity,
                         uint16_t *Ethertype)
{
    if (Ethertype) {
        *Ethertype = 0;
    }
    if (!Frame || !Out || Bytes < DATA_FRAME_80211_HEADER) {
        return 0;
    }
    uint8_t Fc0 = Frame[0], Fc1 = Frame[1];
    if ((Fc0 & 0x03U) || (Fc0 & FC0_TYPE_MASK) != FC0_TYPE_DATA || (Fc0 & FC0_SUBTYPE_NULL) ||
        (Fc1 & FC1_PROTECTED)) {
        return 0;
    }
    bool ToDs = (Fc1 & FC1_TO_DS) != 0, FromDs = (Fc1 & FC1_FROM_DS) != 0;
    const uint32_t BaseHeader = DATA_FRAME_80211_HEADER + (ToDs && FromDs ? DATA_FRAME_ALEN : 0U);
    uint32_t Header = BaseHeader;
    if (Fc0 & FC0_SUBTYPE_QOS) {
        Header += 2U;
        if (Fc1 & FC1_ORDER) {
            Header += 4U;
        }
    }
    if (Bytes <= Header) {
        return 0;
    }
    /* WiFiCx passes individual MSDUs; hardware A-MSDU remains disabled. */
    if ((Fc0 & FC0_SUBTYPE_QOS) && (Frame[BaseHeader] & 0x88U))
        return 0;
    const uint8_t *A1 = Frame + 4, *A2 = Frame + 10, *A3 = Frame + 16, *A4 = Frame + 24;
    const uint8_t *Da = ToDs ? A3 : A1;
    const uint8_t *Sa = FromDs ? (ToDs ? A4 : A3) : A2;
    const uint8_t *Body = Frame + Header;
    uint32_t BodyBytes = Bytes - Header;
    uint16_t Type;
    const uint8_t *Payload;
    uint32_t PayloadBytes;
    if (BodyBytes >= DATA_FRAME_SNAP_BYTES &&
        (Same(Body, Rfc1042, sizeof(Rfc1042)) || Same(Body, BridgeTunnel, sizeof(BridgeTunnel)))) {
        Type = (uint16_t)(Body[6] << 8 | Body[7]);
        Payload = Body + DATA_FRAME_SNAP_BYTES;
        PayloadBytes = BodyBytes - DATA_FRAME_SNAP_BYTES;
        if (Type < 0x0600U) {
            /* A SNAP header never carries a length. */
            return 0;
        }
    } else {
        /* Plain LLC: an 802.3 frame with a length field. */
        if (BodyBytes > 1500U) {
            return 0;
        }
        Type = (uint16_t)BodyBytes;
        Payload = Body;
        PayloadBytes = BodyBytes;
    }
    if (PayloadBytes > 1500U || Capacity < DATA_FRAME_ETH_HEADER ||
        PayloadBytes > Capacity - DATA_FRAME_ETH_HEADER) {
        return 0;
    }
    Copy(Out, Da, DATA_FRAME_ALEN);
    Copy(Out + 6, Sa, DATA_FRAME_ALEN);
    Out[12] = (uint8_t)(Type >> 8);
    Out[13] = (uint8_t)Type;
    Copy(Out + DATA_FRAME_ETH_HEADER, Payload, PayloadBytes);
    if (Ethertype) {
        *Ethertype = Type;
    }
    return DATA_FRAME_ETH_HEADER + PayloadBytes;
}

uint32_t DataFrameTo80211(const uint8_t *Frame, uint32_t Bytes, const uint8_t Bssid[DATA_FRAME_ALEN],
                          uint8_t Tid, uint8_t *Out, uint32_t Capacity)
{
    if (!Frame || !Bssid || !Out || Bytes < DATA_FRAME_ETH_HEADER || Bytes > DATA_FRAME_MAX_ETH) {
        return 0;
    }
    uint16_t Type = DataFrameEthertype(Frame, Bytes);
    uint32_t PayloadBytes = Bytes - DATA_FRAME_ETH_HEADER;
    bool Llc = Type < 0x0600U;
    if (Llc) {
        if (Type > PayloadBytes) {
            return 0;
        }
        /* Trailing pad after an 802.3 length is not part of the MSDU. */
        PayloadBytes = Type;
    }
    const bool Qos = Tid <= 7U;
    const uint32_t Header = DATA_FRAME_80211_HEADER + (Qos ? 2U : 0U);
    uint32_t Total = Header + (Llc ? 0U : DATA_FRAME_SNAP_BYTES) + PayloadBytes;
    if (Total > Capacity) {
        return 0;
    }
    Out[0] = FC0_TYPE_DATA | (Qos ? FC0_SUBTYPE_QOS : 0U);
    Out[1] = FC1_FROM_DS;
    Out[2] = Out[3] = 0;
    Copy(Out + 4, Frame, DATA_FRAME_ALEN);
    Copy(Out + 10, Bssid, DATA_FRAME_ALEN);
    Copy(Out + 16, Frame + 6, DATA_FRAME_ALEN);
    Out[22] = Out[23] = 0;
    if (Qos) {
        Out[24] = Tid;
        Out[25] = 0;
    }
    uint32_t At = Header;
    if (!Llc) {
        Copy(Out + At, Type == 0x8137U || Type == 0x80f3U ? BridgeTunnel : Rfc1042, 6);
        Out[At + 6] = (uint8_t)(Type >> 8);
        Out[At + 7] = (uint8_t)Type;
        At += DATA_FRAME_SNAP_BYTES;
    }
    Copy(Out + At, Frame + DATA_FRAME_ETH_HEADER, PayloadBytes);
    return Total;
}
