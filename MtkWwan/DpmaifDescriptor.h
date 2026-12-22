/* SPDX-License-Identifier: GPL-2.0-only */
/* DPMAIF descriptor views from the tablet kernel reference. */
#ifndef MTK_DPMAIF_DESCRIPTOR_H
#define MTK_DPMAIF_DESCRIPTOR_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    MtkDpmaifSuccess = 0,
    MtkDpmaifInvalidParameter,
    MtkDpmaifBufferSize,
    MtkDpmaifWrongType,
    MtkDpmaifNoData
} MTK_DPMAIF_STATUS;

#define MTK_DPMAIF_DATA_PIT_BYTES 16U
#define MTK_DPMAIF_BAT_BYTES 8U
#define MTK_DPMAIF_TX_DATA_BYTES 8U
#define MTK_DPMAIF_TX_MESSAGE_BYTES 8U
#define MTK_DPMAIF_DMA_ADDRESS_LIMIT (UINT64_C(1) << 40)

typedef struct {
    uint8_t PacketType, Continuation, BufferType;
    uint16_t BufferId, CombinedBufferId, DataLength;
    uint64_t DataAddress;
} MTK_DPMAIF_DATA_PIT;

typedef struct {
    uint64_t BufferAddress;
    uint32_t Reserved;
} MTK_DPMAIF_BAT;

typedef struct {
    uint8_t Type, Continuation, Reserved, AddressExtension;
    uint16_t DataLength;
    uint32_t AddressLow;
    uint64_t DataAddress;
} MTK_DPMAIF_TX_DATA;

typedef struct {
    uint8_t Type, Continuation;
    uint16_t Reserved0, PacketLength;
    uint16_t CountLow;
    uint8_t ChannelId, NetworkType, Reserved1, Ipv4Checksum, L4Checksum, Reserved2;
} MTK_DPMAIF_TX_MESSAGE;

typedef enum {
    MtkDpmaifRxMessage = 1,
    MtkDpmaifRxData = 2
} MTK_DPMAIF_RX_KIND;

typedef struct {
    MTK_DPMAIF_RX_KIND Kind;
    uint8_t Continuation;
    union {
        /* BufferId and CombinedBufferId carry the same BAT index. */
        MTK_DPMAIF_DATA_PIT Data;
        struct {
            uint8_t Checksum, Error, ChannelId, NetworkType, Flow, Command;
            uint16_t CountLow;
        } Message;
    } Entry;
} MTK_DPMAIF_V1_PIT;

/* v1 dpmaifq_normal_pit / dpmaifq_msg_pit use a 12-byte stride. */
MTK_DPMAIF_STATUS MtkDpmaifV1DecodePit(
    const uint8_t *Entry, size_t Bytes, MTK_DPMAIF_V1_PIT *Pit);

/* Snapshot the next entry without moving a cursor or returning DMA credit.
 * Order the producer register read before reading the coherent table. */
MTK_DPMAIF_STATUS MtkDpmaifV1PeekPit(
    const volatile uint32_t *Table, size_t TableBytes, uint32_t Consumer,
    uint32_t Producer, MTK_DPMAIF_V1_PIT *Pit);

/* Little-endian BAT and DRB fields. Reserved fields are preserved by decode.
 * Descriptor encode validates required zero fields and commits output only on
 * success. */
MTK_DPMAIF_STATUS MtkDpmaifDecodeBat(const uint8_t *Entry, size_t Bytes,
                                     MTK_DPMAIF_BAT *Bat);
MTK_DPMAIF_STATUS MtkDpmaifEncodeBat(const MTK_DPMAIF_BAT *Bat,
                                     uint8_t *Entry, size_t Bytes);
MTK_DPMAIF_STATUS MtkDpmaifDecodeTxData(const uint8_t *Entry, size_t Bytes,
                                        MTK_DPMAIF_TX_DATA *Descriptor);
MTK_DPMAIF_STATUS MtkDpmaifDecodeTxMessage(const uint8_t *Entry, size_t Bytes,
                                           MTK_DPMAIF_TX_MESSAGE *Descriptor);
MTK_DPMAIF_STATUS MtkDpmaifEncodeTxData(const MTK_DPMAIF_TX_DATA *Descriptor,
                                        uint8_t *Entry, size_t Bytes);
MTK_DPMAIF_STATUS MtkDpmaifEncodeTxMessage(const MTK_DPMAIF_TX_MESSAGE *Descriptor,
                                           uint8_t *Entry, size_t Bytes);

#endif
