/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MD_RPC_H
#define MTK_MD_RPC_H
#include <stdbool.h>
#include <stdint.h>

#define MDM_RPC_REPLY_BYTES 128U

/* Return zero for a packet without a usable CCCI header. */
uint32_t MdmRpcReply(const uint8_t *Request, uint32_t Bytes,
    uint8_t Reply[MDM_RPC_REPLY_BYTES], bool (*Random)(uint32_t *Value));
#endif
