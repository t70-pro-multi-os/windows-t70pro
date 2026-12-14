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
    MtkDpmaifSequenceError,
    MtkDpmaifNoData
} MTK_DPMAIF_STATUS;

#define MTK_DPMAIF_DATA_PIT_BYTES 16U
#define MTK_DPMAIF_MESSAGE_PIT_BYTES 16U
#define MTK_DPMAIF_BAT_BYTES 8U
#define MTK_DPMAIF_TX_DATA_BYTES 8U
#define MTK_DPMAIF_TX_MESSAGE_BYTES 8U
#define MTK_DPMAIF_DMA_ADDRESS_LIMIT (UINT64_C(1) << 40)

typedef struct {
    uint8_t PacketType, Continuation, BufferType;
    uint16_t BufferId, CombinedBufferId, DataLength;
    uint64_t DataAddress;
    uint8_t PitSequence, HighBufferId, Reserved2, Ignore, BufferInfo;
    uint8_t HeaderOffset, UlqDone, DlqDone;
} MTK_DPMAIF_DATA_PIT;

typedef struct {
    uint8_t PacketType, Continuation, Checksum, Error, SourceQueue;
    uint8_t HardwareChecksumIndex, Reserved0, ChannelId, NetworkType;
    uint8_t Reserved1, DataPath;
    uint16_t CountLow;
    uint8_t Flow, Reserved2, Command, HighPriorityIndex, Reserved3;
    uint16_t VirtualBufferId;
    uint8_t Protocol, Reserved4, Hash, PitSequence, HighBufferId, Reserved5;
    uint8_t Ignore, Reserved6, MulticastRoute, Reserved7, IpChecksum;
    uint8_t UlqDone, DlqDone;
} MTK_DPMAIF_MESSAGE_PIT;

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
        /* Fields unique to v3 are zero. BufferId and CombinedBufferId
         * carry the same v1 BAT index for the common BAT lookup. */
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

typedef struct {
    uint8_t HaveMessage, ChannelId, Checksum, DataPath;
    uint32_t PacketSegments, PacketBytes;
} MTK_DPMAIF_RX_STATE;

typedef struct {
    uint8_t Kind, HaveMessage, ChannelId, Checksum, DataPath, PacketComplete;
    uint32_t PacketSegments, PacketBytes;
    MTK_DPMAIF_DATA_PIT Data;
    MTK_DPMAIF_MESSAGE_PIT Message;
} MTK_DPMAIF_RX_EVENT;

/* Decode and encode the exact little-endian PIT/BAT/DRB fields from
 * ccci_hif_dpmaif_v3.h. Reserved fields are preserved by decode. Descriptor
 * encode validates required zero fields and commits output only on success. */
MTK_DPMAIF_STATUS MtkDpmaifDecodeDataPit(const uint8_t *Entry, size_t Bytes,
                                         MTK_DPMAIF_DATA_PIT *Pit);
MTK_DPMAIF_STATUS MtkDpmaifDecodeMessagePit(const uint8_t *Entry, size_t Bytes,
                                            MTK_DPMAIF_MESSAGE_PIT *Pit);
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
MTK_DPMAIF_STATUS MtkDpmaifRxWalkInit(MTK_DPMAIF_RX_STATE *State);
MTK_DPMAIF_STATUS MtkDpmaifRxWalkStep(MTK_DPMAIF_RX_STATE *State,
                                      const uint8_t *Entry, size_t Bytes,
                                      MTK_DPMAIF_RX_EVENT *Event);

#endif
