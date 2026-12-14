/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2016 MediaTek Inc. CCCI ring format. */
#ifndef MTK_CCCI_RING_H
#define MTK_CCCI_RING_H
#include <stddef.h>
#include <stdint.h>

#define MTK_CCCI_RBF_HEADER 0xEE0000EEU
#define MTK_CCCI_RBF_FOOTER 0xFF0000FFU
#define MTK_CCIF_PACKET_HEADER 0xAABBAABBU
#define MTK_CCIF_PACKET_FOOTER 0xCCDDEEFFU
#define MTK_CCIF_PACKET_HEADER_BYTES 8U
#define MTK_CCIF_PACKET_FOOTER_BYTES 8U
#define MTK_CCCI_MESSAGE_HEADER_BYTES 16U
#define MTK_CCCI_RING_PREFIX_BYTES 8U
#define MTK_CCCI_RING_SUFFIX_BYTES 8U
#define MTK_CCCI_PACKET_MIN_BYTES (MTK_CCIF_PACKET_HEADER_BYTES + MTK_CCCI_MESSAGE_HEADER_BYTES + MTK_CCIF_PACKET_FOOTER_BYTES)

typedef enum {
  MtkCcciSuccess=0,
  MtkCcciInvalidParameter,
  MtkCcciCorruptState,
  MtkCcciNotEnoughSpace,
  MtkCcciEmpty,
  MtkCcciIncomplete,
  MtkCcciBadHeader,
  MtkCcciBadFooter,
  MtkCcciPacketTooLarge,
  MtkCcciBufferTooSmall,
  MtkCcciSequenceGap
} MTK_CCCI_STATUS;

typedef enum { MtkCcciReceive=0, MtkCcciTransmit=1 } MTK_CCCI_DIRECTION;

typedef struct {
  volatile uint32_t Read;
  volatile uint32_t Write;
  volatile uint32_t Length;
} MTK_CCCI_RING_CONTROL;

typedef struct {
  MTK_CCCI_RING_CONTROL Receive;
  MTK_CCCI_RING_CONTROL Transmit;
  uint8_t Buffer[];
} MTK_CCCI_SHARED_RING;

typedef struct {
  uint8_t *Base;
  size_t Capacity;
  MTK_CCCI_SHARED_RING *Shared;
} MTK_CCCI_RING_VIEW;

typedef struct {
  uint32_t Data0;
  uint32_t Data1; /* Do not treat this as a receive length. */
  uint16_t Channel;
  uint16_t SequenceAndAssert;
  uint32_t Reserved;
} MTK_CCCI_MESSAGE_HEADER;
#define MTK_CCCI_SEQUENCE_MASK 0x7FFFU
#define MTK_CCCI_ASSERT_MASK 0x8000U

MTK_CCCI_STATUS MtkCcciParseMessageHeader(const void *Message,size_t MessageBytes,
                                           MTK_CCCI_MESSAGE_HEADER *Header);
/* Mirrors the stock 15-bit per-channel receive-sequence check. A gap leaves
   NextSequence untouched; the caller owns recovery/assert policy. */
MTK_CCCI_STATUS MtkCcciAdvanceRxSequence(uint16_t Previous,uint16_t Current,
                                          uint8_t AssertBit,uint16_t *NextSequence);

/* Shared control indices and frame bytes are sampled once through volatile
   accesses. Serialize host operations per direction; cache maintenance and DMA
   ownership remain the caller's responsibility. */
MTK_CCCI_STATUS MtkCcciInitialize(void *Memory,size_t Capacity,
                                   uint32_t ReceiveBytes,uint32_t TransmitBytes,
                                   MTK_CCCI_RING_VIEW *View);
MTK_CCCI_STATUS MtkCcciTransmitFreeBytes(const MTK_CCCI_RING_VIEW *View,
                                          uint32_t *FreeBytes);
MTK_CCCI_STATUS MtkCcciWrite(const MTK_CCCI_RING_VIEW *View,
                              const void *Message,uint32_t MessageBytes);
MTK_CCCI_STATUS MtkCcciPeekReceive(const MTK_CCCI_RING_VIEW *View,
                                    uint32_t *MessageBytes);
MTK_CCCI_STATUS MtkCcciReadReceive(const MTK_CCCI_RING_VIEW *View,
                                    void *Message,size_t Capacity,
                                    uint32_t *MessageBytes);
MTK_CCCI_STATUS MtkCcciConsumeReceive(const MTK_CCCI_RING_VIEW *View,
                                       uint32_t MessageBytes);
MTK_CCCI_STATUS MtkCcciReset(const MTK_CCCI_RING_VIEW *View,
                               MTK_CCCI_DIRECTION Direction);
#endif
