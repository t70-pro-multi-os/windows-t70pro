/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_COMMAND_H
#define MTK_WLAN_COMMAND_H

#include <stdint.h>

/* SOC2_1X1 AXI WPDMA, as mapped in the existing CONN window. */
typedef enum {
    MtkWlanFirmwareDownloadRing = 3,
    MtkWlanCommandRing = 15
} MTK_WLAN_COMMAND_RING_ID;

typedef struct {
    uint32_t Base, Count, Producer, Consumer, BaseExtension;
} MTK_WLAN_COMMAND_REGISTERS;

typedef struct {
    uint32_t AddressLow;
    uint32_t Control;
    uint32_t SecondAddress;
    uint32_t AddressHigh;
} MTK_WLAN_COMMAND_DESCRIPTOR;

typedef struct {
    volatile MTK_WLAN_COMMAND_DESCRIPTOR *Entries;
    uint32_t Capacity;
    uint32_t Producer;
    uint32_t Retire;
} MTK_WLAN_COMMAND_QUEUE;

typedef enum {
    MtkWlanCommandSuccess,
    MtkWlanCommandInvalid,
    MtkWlanCommandFull,
    MtkWlanCommandPending,
    MtkWlanCommandBadConsumer
} MTK_WLAN_COMMAND_STATUS;

MTK_WLAN_COMMAND_STATUS MtkWlanCommandRegisters(
    MTK_WLAN_COMMAND_RING_ID Id, MTK_WLAN_COMMAND_REGISTERS *Registers);

/* The owner supplies a zeroed, coherent DMA table while the ring is stopped
 * and serializes calls. Only the WLAN function holding driver ownership
 * should publish a producer or sample a hardware consumer. */
MTK_WLAN_COMMAND_STATUS MtkWlanCommandQueueInit(
    MTK_WLAN_COMMAND_QUEUE *Queue, volatile MTK_WLAN_COMMAND_DESCRIPTOR *Entries,
    uint32_t Capacity);

/* Prepare one descriptor. The caller keeps the DMA mapping until completion,
 * orders the descriptor and payload stores before writing the returned
 * producer to MMIO, and retains the mapping if the doorbell or bus fails. */
MTK_WLAN_COMMAND_STATUS MtkWlanCommandPrepare(
    MTK_WLAN_COMMAND_QUEUE *Queue, uint64_t Address, uint32_t Length,
    uint32_t *Slot, uint32_t *NextProducer);

/* The caller orders the consumer register read before calling this. Neither
 * the hardware index alone nor the DMA done bit alone releases a slot. */
MTK_WLAN_COMMAND_STATUS MtkWlanCommandComplete(
    MTK_WLAN_COMMAND_QUEUE *Queue, uint32_t HardwareConsumer, uint32_t *Slot);

#endif
