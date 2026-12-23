/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_DATA_FRAME_H
#define MTK_WLAN_DATA_FRAME_H

/*
 * WiFiCx adapters are NdisMediumNative802_11: the NetAdapter TX and RX rings
 * carry 802.11 data frames (MAC header, no FCS, unencrypted body starting
 * with the LLC/SNAP header). The station core moves 802.3 frames
 * (destination, source, ethertype, payload). These helpers convert between
 * the two; they never read or write outside the given buffers.
 */
#include <stdbool.h>
#include <stdint.h>

#define DATA_FRAME_ALEN 6U
#define DATA_FRAME_ETH_HEADER 14U
#define DATA_FRAME_80211_HEADER 24U
#define DATA_FRAME_SNAP_BYTES 8U
#define DATA_FRAME_MAX_ETH 1514U
/* Data or QoS data header, LLC/SNAP and a 1500-byte payload. */
#define DATA_FRAME_MAX_RX_80211 (DATA_FRAME_80211_HEADER + 2U + DATA_FRAME_SNAP_BYTES + 1500U)
#define DATA_FRAME_NO_TID 0xffU
/* Largest data MPDU the OS may hand down: four addresses, QoS and HT control. */
#define DATA_FRAME_MAX_TX_80211 (36U + DATA_FRAME_SNAP_BYTES + 2304U)
#define DATA_FRAME_ETHERTYPE_EAPOL 0x888eU

/*
 * 802.11 data frame from the OS to an 802.3 frame. Returns the 802.3 length,
 * or 0 when the frame is not a data frame with a payload, carries the
 * Protected bit (the OS hands down cleartext), is truncated, or does not fit
 * Capacity. *Ethertype receives the ethertype (or 802.3 length field).
 */
uint32_t DataFrameTo8023(const uint8_t *Frame, uint32_t Bytes, uint8_t *Out, uint32_t Capacity,
                         uint16_t *Ethertype);

/*
 * 802.3 frame from the core to an 802.11 data frame from the AP
 * (FromDS: A1 = destination, A2 = BSSID, A3 = source), Data subtype, with an
 * RFC 1042 SNAP header (bridge-tunnel for IPX and AppleTalk ARP). A frame
 * whose type field is an 802.3 length keeps its LLC payload as is. Returns
 * the 802.11 length or 0 when the input is truncated or does not fit.
 */
uint32_t DataFrameTo80211(const uint8_t *Frame, uint32_t Bytes, const uint8_t Bssid[DATA_FRAME_ALEN],
                          uint8_t Tid, uint8_t *Out, uint32_t Capacity);

/* Ethertype of an 802.3 frame, 0 when shorter than the header. */
uint16_t DataFrameEthertype(const uint8_t *Frame, uint32_t Bytes);

#endif
