/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Modem RPC server: the kernel operations of stock port_rpc.c with the
 * tablet's device-tree data, and the operations it leaves to ccci_rpcd. */
#ifndef MTK_MD_RPC_H
#define MTK_MD_RPC_H
#include <stdbool.h>
#include <stdint.h>

#define MDM_RPC_BYTES 2048U       /* RPC_MAX_BUF_SIZE */
#define MDM_RPC_DRDI_PAIRS 15U

/* port_rpc.h: ccci_rpc_queue_mapping uses a CCMNI index (not a Windows
 * session ID) and the AP uplink IDs after LHIF_HWQ_SW_DL and SW_UL. */
#define MDM_CCMNI_INTERFACES 21U /* ccmni.h, without MTK_TC10_FEATURE_CCMNI_PORT */
#define MDM_LHIF_AP_UL_Q0 2U
#define MDM_LHIF_AP_UL_Q1 3U

typedef struct {
    void *Context;
    bool (*Random)(uint32_t *Value);
    uint32_t (*GpioInput)(void *Context, uint32_t Pin);
    void *QueueContext;
    void (*RemapQueue)(void *Context, uint32_t Interface, uint32_t Queue);
    /* md1drdi of the modem image in use and SMEM_USER_MD_DRDI. */
    const uint8_t *Drdi;
    uint8_t *DrdiShared;
    uint32_t DrdiBytes, DrdiSharedBytes;
    uint32_t DrdiPairs, DrdiStatus; /* 1 = copied, ~0 = refused */
    /* Operations seen (bit = op - 0x4001), the last one, and the last one
     * answered with an error. */
    uint32_t Operations, LastOp, RefusedOp;
    uint8_t Reply[MDM_RPC_BYTES];
} MDM_RPC;

/* Bytes of Rpc->Reply to send on CCCI_RPC_TX; zero where stock drops the
 * packet. */
uint32_t MdmRpcReply(MDM_RPC *Rpc, const uint8_t *Request, uint32_t Bytes);
#endif
