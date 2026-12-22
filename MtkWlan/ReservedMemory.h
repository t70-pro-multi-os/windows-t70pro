/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_RESERVED_MEMORY_H
#define MTK_WLAN_RESERVED_MEMORY_H

/*
 * The Wi-Fi DMA memory. LK's consys_init_wifi allocates it by the emi-size,
 * emi-alignment and emi-max-addr of /soc/wifi and opens it for CONN in the
 * EMI MPU; mblock_fdt_reserved_append adds it below /reserved-memory (reg,
 * phandle) and points the node's memory-region at it. Stock gen4m takes every
 * WFDMA ring and buffer from there (os/linux/hif/axi/axi.c:201-230, 463-468,
 * os/linux/hif/common/hif_mem.c:226, 246-283). UEFI keeps every
 * /reserved-memory child out of the OS memory map.
 */
#include <stdbool.h>
#include <stdint.h>

/* How the search ended, also the detail of a failed DMA start stage. */
typedef enum {
    WlanReservedOk = 0,
    WlanReservedHandoff,        /* no boot handoff page or device tree pointer */
    WlanReservedTree,           /* malformed device tree */
    WlanReservedNoReference,    /* no mediatek,wifi node with a memory-region */
    WlanReservedNoRegion,       /* the phandle is no /reserved-memory child with a reg */
    WlanReservedRange,          /* region misplaced or too small */
    WlanReservedOsMemory,       /* the OS memory map contains it */
    WlanReservedMapping
} WLAN_RESERVED_RESULT;

/* Finds the region in the flattened device tree Tree. */
WLAN_RESERVED_RESULT WlanReservedFind(const uint8_t *Tree, uint32_t Bytes, uint32_t Need,
                                      uint64_t *Base, uint64_t *Size);

#endif
