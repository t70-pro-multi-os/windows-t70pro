/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_FS_TRANSPORT_H
#define MTK_FS_TRANSPORT_H
#include <stdbool.h>
#include <stdint.h>
#include "FsProtocol.h"

typedef struct {
    const uint8_t *Data;
    uint32_t Bytes;
} MDM_FS_ARG;

typedef struct {
    uint8_t *Data;
    uint32_t Bytes, Capacity, Count;
} MDM_FS_RESULT;

typedef struct {
    uint32_t RequestOp, RequestBytes, ReplyOp, ReplyFlags, ReplyOffset, ReplyBytes;
    uint8_t Request[MTK_FS_SLOT_BYTES], Reply[MTK_FS_SLOT_BYTES];
} MDM_FS_SLOT;

typedef struct {
    MDM_FS_SLOT Slots[MTK_FS_SLOTS];
    uint8_t Packet[MTK_FS_HEADER_BYTES + MTK_FS_PACKET_PAYLOAD];
    uint32_t Requests, Rejected;
    void *Context;
    int32_t (*Dispatch)(void *Context, uint32_t Op, const MDM_FS_ARG *Args,
                        uint32_t Count, MDM_FS_RESULT *Result);
    bool (*Send)(void *Context, uint8_t *Packet, uint32_t Bytes);
} MDM_FS_TRANSPORT;

uint32_t MdmFsGet32(const uint8_t *Bytes);
void MdmFsPut32(uint8_t *Bytes, uint32_t Value);
bool MdmFsAppend(MDM_FS_RESULT *Result, const void *Bytes, uint32_t Count);
bool MdmFsAppendWord(MDM_FS_RESULT *Result, uint32_t Value);
void MdmFsIngest(MDM_FS_TRANSPORT *Fs, const uint8_t *Packet, uint32_t Bytes);
void MdmFsPump(MDM_FS_TRANSPORT *Fs);
void MdmFsReset(MDM_FS_TRANSPORT *Fs);
#endif
