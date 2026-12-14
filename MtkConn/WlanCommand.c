/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WlanCommand.h"

/* The stock SOC2_1X1 ring selection is in soc2_1x1.c. mt66xx_reg.h
 * describes ring control offsets and hif_pdma.h defines TXD_STRUCT. The
 * AXI command transmit path uses one segment (halWpdmaWriteCmd). */
#define TX_RING_BASE UINT32_C(0x4300)
#define TX_RING_EXT_BASE UINT32_C(0x4500)
#define TX_RING_STRIDE UINT32_C(0x10)
#define TX_MAX_SLOTS 1024U
#define TX_MAX_SEGMENT UINT32_C(0x3fff)
#define TX_LAST_SEGMENT (UINT32_C(1) << 30)
#define TX_DMA_DONE (UINT32_C(1) << 31)
#define WLAN_DMA_LIMIT (UINT64_C(1) << 36)

_Static_assert(sizeof(MTK_WLAN_COMMAND_DESCRIPTOR) == 16, "AXI WPDMA descriptor stride");

MTK_WLAN_COMMAND_STATUS MtkWlanCommandRegisters(
    MTK_WLAN_COMMAND_RING_ID Id, MTK_WLAN_COMMAND_REGISTERS *Registers)
{
    if (!Registers || (Id != MtkWlanFirmwareDownloadRing && Id != MtkWlanCommandRing))
        return MtkWlanCommandInvalid;
    const uint32_t Base = TX_RING_BASE + (uint32_t)Id * TX_RING_STRIDE;
    *Registers = (MTK_WLAN_COMMAND_REGISTERS){
        Base, Base + 4, Base + 8, Base + 12, TX_RING_EXT_BASE + (uint32_t)Id * 4
    };
    return MtkWlanCommandSuccess;
}

static int ValidTable(const volatile MTK_WLAN_COMMAND_DESCRIPTOR *Entries, uint32_t Capacity)
{
    return Entries && ((uintptr_t)Entries & 3U) == 0 && Capacity >= 2 && Capacity <= TX_MAX_SLOTS;
}

MTK_WLAN_COMMAND_STATUS MtkWlanCommandQueueInit(
    MTK_WLAN_COMMAND_QUEUE *Queue, volatile MTK_WLAN_COMMAND_DESCRIPTOR *Entries,
    uint32_t Capacity)
{
    if (!Queue || !ValidTable(Entries, Capacity))
        return MtkWlanCommandInvalid;
    *Queue = (MTK_WLAN_COMMAND_QUEUE){Entries, Capacity, 0, 0};
    return MtkWlanCommandSuccess;
}

static int ValidQueue(const MTK_WLAN_COMMAND_QUEUE *Queue)
{
    return Queue && ValidTable(Queue->Entries, Queue->Capacity) &&
           Queue->Producer < Queue->Capacity && Queue->Retire < Queue->Capacity;
}

static uint32_t Advance(uint32_t Index, uint32_t Capacity)
{
    return Index + 1 == Capacity ? 0 : Index + 1;
}

static uint32_t Distance(uint32_t Start, uint32_t End, uint32_t Capacity)
{
    return End >= Start ? End - Start : Capacity - Start + End;
}

MTK_WLAN_COMMAND_STATUS MtkWlanCommandPrepare(
    MTK_WLAN_COMMAND_QUEUE *Queue, uint64_t Address, uint32_t Length,
    uint32_t *Slot, uint32_t *NextProducer)
{
    if (!Slot || !NextProducer || Slot == NextProducer || !ValidQueue(Queue) ||
        Length == 0 || Length > TX_MAX_SEGMENT || Address >= WLAN_DMA_LIMIT ||
        Length > WLAN_DMA_LIMIT - Address)
        return MtkWlanCommandInvalid;

    const uint32_t Index = Queue->Producer;
    const uint32_t Next = Advance(Index, Queue->Capacity);
    if (Next == Queue->Retire)
        return MtkWlanCommandFull;

    volatile MTK_WLAN_COMMAND_DESCRIPTOR *Entry = &Queue->Entries[Index];
    Entry->AddressLow = (uint32_t)Address;
    Entry->SecondAddress = 0;
    Entry->AddressHigh = (uint32_t)(Address >> 32);
    Entry->Control = (Length << 16) | TX_LAST_SEGMENT;
    Queue->Producer = Next;
    *Slot = Index;
    *NextProducer = Next;
    return MtkWlanCommandSuccess;
}

MTK_WLAN_COMMAND_STATUS MtkWlanCommandComplete(
    MTK_WLAN_COMMAND_QUEUE *Queue, uint32_t HardwareConsumer, uint32_t *Slot)
{
    if (!Slot || !ValidQueue(Queue))
        return MtkWlanCommandInvalid;
    if (HardwareConsumer >= Queue->Capacity ||
        Distance(Queue->Retire, HardwareConsumer, Queue->Capacity) >
        Distance(Queue->Retire, Queue->Producer, Queue->Capacity))
        return MtkWlanCommandBadConsumer;
    const uint32_t Index = Queue->Retire;
    if (Index == HardwareConsumer || (Queue->Entries[Index].Control & TX_DMA_DONE) == 0)
        return MtkWlanCommandPending;

    Queue->Retire = Advance(Index, Queue->Capacity);
    *Slot = Index;
    return MtkWlanCommandSuccess;
}
