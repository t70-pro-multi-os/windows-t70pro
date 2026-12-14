/* SPDX-License-Identifier: GPL-2.0-only */
/* MT6789 CCCI network channel mapping derived from the stock MediaTek port. */
#ifndef MTK_CCCI_NET_H
#define MTK_CCCI_NET_H
#include <stdint.h>

#define MTK_CCCI_NET_INVALID_CHANNEL UINT32_C(0xFFFFFFFF)
#define MTK_CCCI_NET_NO_ACK_CHANNEL UINT32_C(0xFF)
#define MTK_CCCI_NET_CHANNEL_COUNT 22U

typedef enum {
  MtkCcciNetSuccess=0,
  MtkCcciNetInvalidParameter,
  MtkCcciNetNoChannel
} MTK_CCCI_NET_STATUS;

typedef struct {
  uint32_t Rx;
  uint32_t RxAck;
  uint32_t Tx;
  uint32_t TxAck;
  uint32_t DlAck;
  uint8_t MultiQueue;
} MTK_CCCI_NET_CHANNELS;

/* Index 8 is the stock LAN replica placeholder and succeeds with invalid IDs.
   IsSystem1 controls the stock multi-queue flag used for modem MD_SYS1. */
MTK_CCCI_NET_STATUS MtkCcciGetCcmniChannels(uint32_t Index,
                                             uint8_t IsSystem1,
                                             MTK_CCCI_NET_CHANNELS *Channels);
MTK_CCCI_NET_STATUS MtkCcciFindCcmniIndexByRxChannel(uint16_t Channel,
                                                       uint32_t *Index);
MTK_CCCI_NET_STATUS MtkCcciFindCcmniIndexByTxChannel(uint16_t Channel,
                                                       uint32_t *Index);

#endif
