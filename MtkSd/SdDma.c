// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdDma.h"

#define MSDC_GPD_HWO 1U
#define MSDC_GPD_BDP 2U
#define MSDC_BD_EOL 1U
/* Use the 16-bit length field and MT6789 36-bit physical addressing (SUPPORT_64G). */
#define MSDC_BD_MAX_ALIGNED_LENGTH 0xFFFCU
#define MSDC_DESC_NEXT_H4(Addr) ((uint32_t)(((Addr) >> 32) & 0xFU) << 24)
#define MSDC_DESC_PTR_H4(Addr) ((uint32_t)(((Addr) >> 32) & 0xFU) << 28)

static bool
DmaRangeValid(uint64_t Address, uint32_t Length)
{
    return Length != 0 && (Address & 3U) == 0 && (Length & 3U) == 0 &&
           Address <= MTK_SD_DMA_MAX_ADDRESS &&
           (uint64_t)(Length - 1U) <= MTK_SD_DMA_MAX_ADDRESS - Address;
}

static void
WriteDescriptor(volatile uint8_t *Descriptor, uint32_t Flags, uint64_t Next,
                uint64_t Address, uint32_t Length)
{
    uint8_t Raw[MTK_SD_DMA_BD_BYTES];
    uint8_t Sum = 0;
    uint32_t FullFlags = Flags | MSDC_DESC_NEXT_H4(Next) | MSDC_DESC_PTR_H4(Address);
    uint32_t NextLow = (uint32_t)Next;
    uint32_t AddrLow = (uint32_t)Address;
    for (unsigned Index = 0; Index < 4; ++Index) {
        Raw[Index] = (uint8_t)(FullFlags >> (Index * 8));
        Raw[4 + Index] = (uint8_t)(NextLow >> (Index * 8));
        Raw[8 + Index] = (uint8_t)(AddrLow >> (Index * 8));
        Raw[12 + Index] = (uint8_t)(Length >> (Index * 8));
    }
    for (unsigned Index = 0; Index < MTK_SD_DMA_BD_BYTES; ++Index) {
        Sum = (uint8_t)(Sum + Raw[Index]);
    }
    Raw[1] = (uint8_t)(0xFFU - Sum);
    for (unsigned Index = 0; Index < 4; ++Index) {
        uint32_t Word = (uint32_t)Raw[Index * 4] |
                        ((uint32_t)Raw[Index * 4 + 1] << 8) |
                        ((uint32_t)Raw[Index * 4 + 2] << 16) |
                        ((uint32_t)Raw[Index * 4 + 3] << 24);
        *(volatile uint32_t *)(Descriptor + Index * 4) = Word;
    }
}

bool
MtkSdBuildDmaChain(
    uint8_t *Table,
    size_t TableBytes,
    uint64_t TableAddress,
    const MTK_SD_DMA_SEGMENT *Segments,
    size_t SegmentCount,
    uint32_t TransferBytes
    )
{
    uint32_t TotalBytes = 0;
    size_t Descriptors = 0;
    const uint32_t GpdBytes = 2U * MTK_SD_DMA_GPD_BYTES;
    if (Table == NULL || Segments == NULL || SegmentCount == 0 ||
        SegmentCount > MTK_SD_DMA_MAX_DESCRIPTORS) {
        return false;
    }

    for (size_t Index = 0; Index < SegmentCount; ++Index) {
        uint32_t Length = Segments[Index].Length;
        if (!DmaRangeValid(Segments[Index].Address, Length) || Length > TransferBytes - TotalBytes) {
            return false;
        }
        TotalBytes += Length;
        Descriptors += (Length - 1U) / MSDC_BD_MAX_ALIGNED_LENGTH + 1U;
        if (Descriptors > MTK_SD_DMA_MAX_DESCRIPTORS) {
            return false;
        }
    }

    uint32_t RequiredBytes = GpdBytes + (uint32_t)Descriptors * MTK_SD_DMA_BD_BYTES;
    if (TotalBytes != TransferBytes || TableBytes < RequiredBytes ||
        !DmaRangeValid(TableAddress, RequiredBytes)) {
        return false;
    }

    for (size_t Index = 0; Index < SegmentCount; ++Index) {
        uint64_t Address = Segments[Index].Address;
        uint64_t End = Address + Segments[Index].Length;
        if (Address < TableAddress + RequiredBytes && TableAddress < End) {
            return false;
        }
    }

    uint32_t Offset = GpdBytes;
    for (size_t Index = 0; Index < SegmentCount; ++Index) {
        uint64_t Address = Segments[Index].Address;
        uint32_t Remaining = Segments[Index].Length;
        while (Remaining != 0) {
            uint32_t Length = Remaining > MSDC_BD_MAX_ALIGNED_LENGTH ?
                MSDC_BD_MAX_ALIGNED_LENGTH : Remaining;
            uint32_t Next = Offset + MTK_SD_DMA_BD_BYTES;
            bool Last = Next == RequiredBytes;
            WriteDescriptor(Table + Offset, Last ? MSDC_BD_EOL : 0,
                            Last ? 0ULL : (TableAddress + Next),
                            Address, Length);
            Offset = Next;
            Address += Length;
            Remaining -= Length;
        }
    }

    /*
     * The controller walks one general descriptor and stops at the second
     * descriptor, which is entirely zero so ownership remains with software.
     * Keep descriptor writes aligned and volatile because the table lives in
     * Device memory on Windows ARM64.
     */
    volatile uint8_t *DeviceTable = Table;
    for (unsigned Index = MTK_SD_DMA_BD_BYTES; Index < GpdBytes; Index += 4) {
        *(volatile uint32_t *)(DeviceTable + Index) = 0;
    }
    WriteDescriptor(DeviceTable, MSDC_GPD_HWO | MSDC_GPD_BDP,
                    TableAddress + MTK_SD_DMA_GPD_BYTES,
                    TableAddress + GpdBytes, 0);
    return true;
}

#define MSDC_CFG 0x000U
#define MSDC_INT 0x00CU
#define MSDC_DMA_ADDRESS_HIGH 0x08CU
#define MSDC_DMA_ADDRESS 0x090U
#define MSDC_DMA_CONTROL 0x098U
#define MSDC_DMA_CONFIG 0x09CU
#define MSDC_CFG_MODE (1U << 0)
#define MSDC_CFG_RESET (1U << 2)
#define MSDC_CFG_PIO (1U << 3)
#define MSDC_DMA_ACTIVE (1U << 0)
#define MSDC_DMA_CHECKSUM_ENABLE (1U << 1)
#define MSDC_DMA_START (1U << 0)
#define MSDC_DMA_STOP (1U << 1)
#define MSDC_DMA_COMMAND_BITS 7U
#define MSDC_DMA_DESCRIPTOR_MODE (1U << 8)
#define MSDC_DMA_BURST_MASK (7U << 12)
#define MSDC_DMA_BURST_64_BYTES (6U << 12)

MTK_SD_DMA_RESULT
MtkSdArmDma(
    MTK_SD_DMA *Transfer,
    const MTK_SD_DMA_IO *Io,
    uint8_t *Table,
    size_t TableBytes,
    uint64_t TableAddress,
    const MTK_SD_DMA_SEGMENT *Segments,
    size_t SegmentCount,
    uint32_t TransferBytes
    )
{
    if (Transfer == NULL || Io == NULL || Io->Read32 == NULL ||
        Io->Write32 == NULL || Io->Fence == NULL) {
        return MtkSdDmaInvalid;
    }
    if (Transfer->Phase != MtkSdDmaIdle) {
        return MtkSdDmaUnavailable;
    }

    uint32_t Config = Io->Read32(Io->Context, MSDC_CFG);
    uint32_t DmaConfig = Io->Read32(Io->Context, MSDC_DMA_CONFIG);
    uint32_t Control = Io->Read32(Io->Context, MSDC_DMA_CONTROL);
    if ((Config & (MSDC_CFG_MODE | MSDC_CFG_RESET)) != MSDC_CFG_MODE ||
        (DmaConfig & MSDC_DMA_ACTIVE) != 0 || (Control & MSDC_DMA_STOP) != 0) {
        return MtkSdDmaUnavailable;
    }
    if (!MtkSdBuildDmaChain(Table, TableBytes, TableAddress, Segments, SegmentCount, TransferBytes)) {
        return MtkSdDmaInvalid;
    }

    Transfer->Io = *Io;
    Transfer->Phase = MtkSdDmaArmed;
    Transfer->Result = MtkSdDmaPending;
    Io->Write32(Io->Context, MSDC_INT, MTK_SD_DMA_IRQ_MASK);
    Io->Write32(Io->Context, MSDC_CFG, Config & ~MSDC_CFG_PIO);
    Io->Write32(Io->Context, MSDC_DMA_CONFIG, DmaConfig | MSDC_DMA_CHECKSUM_ENABLE);
    Control &= ~(MSDC_DMA_COMMAND_BITS | MSDC_DMA_BURST_MASK);
    Control |= MSDC_DMA_DESCRIPTOR_MODE | MSDC_DMA_BURST_64_BYTES;
    Io->Write32(Io->Context, MSDC_DMA_CONTROL, Control);
    uint32_t AddressHigh = Io->Read32(Io->Context, MSDC_DMA_ADDRESS_HIGH);
    Io->Write32(Io->Context, MSDC_DMA_ADDRESS_HIGH,
                (AddressHigh & ~0xFU) | (uint32_t)((TableAddress >> 32) & 0xFU));
    Io->Write32(Io->Context, MSDC_DMA_ADDRESS, (uint32_t)TableAddress);
    return MtkSdDmaReady;
}

MTK_SD_DMA_RESULT
MtkSdStartDma(MTK_SD_DMA *Transfer)
{
    if (Transfer == NULL || Transfer->Phase != MtkSdDmaArmed) {
        return MtkSdDmaInvalid;
    }
    const MTK_SD_DMA_IO *Io = &Transfer->Io;
    uint32_t Control = Io->Read32(Io->Context, MSDC_DMA_CONTROL);
    if (Control == UINT32_MAX || (Control & MSDC_DMA_COMMAND_BITS) != 0) {
        return MtkSdDmaUnavailable;
    }
    Io->Fence(Io->Context);
    Transfer->Phase = MtkSdDmaRunning;
    Io->Write32(Io->Context, MSDC_DMA_CONTROL, (Control & ~MSDC_DMA_COMMAND_BITS) | MSDC_DMA_START);
    return MtkSdDmaPending;
}

static MTK_SD_DMA_RESULT
DmaResult(uint32_t Events, MTK_SD_DMA_STOP Stop)
{
    if (Stop == MtkSdDmaMediaRemoved) {
        return MtkSdDmaRemoved;
    }
    if (Stop == MtkSdDmaCancel) {
        return MtkSdDmaCanceled;
    }
    if ((Events & (MTK_SD_DMA_IRQ_BD_CHECKSUM | MTK_SD_DMA_IRQ_GPD_CHECKSUM |
                   MTK_SD_DMA_IRQ_PROTECT)) != 0) {
        return MtkSdDmaHardwareError;
    }
    if ((Events & MTK_SD_DMA_IRQ_CRC) != 0) {
        return MtkSdDmaCrcError;
    }
    if (Stop == MtkSdDmaDeadline || (Events & MTK_SD_DMA_IRQ_TIMEOUT) != 0) {
        return MtkSdDmaTimeout;
    }
    return (Events & MTK_SD_DMA_IRQ_COMPLETE) != 0 ? MtkSdDmaComplete : MtkSdDmaPending;
}

MTK_SD_DMA_RESULT
MtkSdUpdateDma(MTK_SD_DMA *Transfer, uint32_t CapturedEvents, MTK_SD_DMA_STOP Stop)
{
    if (Transfer == NULL || (unsigned)Stop > MtkSdDmaDeadline) {
        return MtkSdDmaInvalid;
    }
    if (Transfer->Phase == MtkSdDmaIdle) {
        return MtkSdDmaReady;
    }
    const MTK_SD_DMA_IO *Io = &Transfer->Io;
    uint32_t Events = Io->Read32(Io->Context, MSDC_INT);
    if (Transfer->Phase == MtkSdDmaArmed && Events == UINT32_MAX) {
        Transfer->Phase = MtkSdDmaIdle;
        return MtkSdDmaUnavailable;
    }
    Events = (Events | CapturedEvents) & MTK_SD_DMA_IRQ_MASK;
    MTK_SD_DMA_RESULT Result = DmaResult(Events, Stop);
    if (Transfer->Phase == MtkSdDmaArmed && Stop == MtkSdDmaKeepRunning &&
        (Result == MtkSdDmaPending || Result == MtkSdDmaComplete)) {
        return MtkSdDmaPending;
    }
    if (Events != 0) {
        Io->Write32(Io->Context, MSDC_INT, Events);
    }
    if (Transfer->Phase == MtkSdDmaArmed) {
        Transfer->Phase = MtkSdDmaIdle;
        return Result;
    }
    if (Transfer->Phase == MtkSdDmaRunning) {
        if (Result == MtkSdDmaPending) {
            return Result;
        }
        uint32_t Control = Io->Read32(Io->Context, MSDC_DMA_CONTROL);
        Transfer->Phase = MtkSdDmaDraining;
        Transfer->Result = Result;
        Io->Write32(Io->Context, MSDC_DMA_CONTROL, (Control & ~MSDC_DMA_COMMAND_BITS) | MSDC_DMA_STOP);
    }

    bool Stopped = (Io->Read32(Io->Context, MSDC_DMA_CONTROL) & MSDC_DMA_STOP) == 0 &&
                   (Io->Read32(Io->Context, MSDC_DMA_CONFIG) & MSDC_DMA_ACTIVE) == 0;
    if (Stopped) {
        /* The engine can raise its final error while accepting STOP. */
        uint32_t FinalEvents = Io->Read32(Io->Context, MSDC_INT) & MTK_SD_DMA_IRQ_MASK;
        if (FinalEvents != 0) {
            Io->Write32(Io->Context, MSDC_INT, FinalEvents);
            Result = DmaResult(Events | FinalEvents, Stop);
        }
    }
    if (Result == MtkSdDmaRemoved ||
        (Result == MtkSdDmaCanceled && Transfer->Result != MtkSdDmaRemoved) ||
        (Transfer->Result == MtkSdDmaComplete &&
         Result != MtkSdDmaPending && Result != MtkSdDmaComplete)) {
        Transfer->Result = Result;
    }
    if (!Stopped) {
        return MtkSdDmaPending;
    }
    Io->Fence(Io->Context);
    Transfer->Phase = MtkSdDmaIdle;
    return Transfer->Result;
}

#define MSDC_INT_DATA_DONE (1U << 12)
#define MSDC_INT_DATA_TIMEOUT (1U << 14)
#define MSDC_INT_DATA_CRC (1U << 15)

MTK_SD_DMA_RESULT
MtkSdServiceFifo(MTK_SD_FIFO *Fifo, const MTK_SD_DMA_IO *Io)
{
    uint32_t Events, Status, Bytes;

    if (Fifo == NULL || Io == NULL || Fifo->Buffer == NULL || Fifo->Bytes == 0 ||
        (Fifo->Bytes & 3U) != 0 || Fifo->Offset > Fifo->Bytes || (Fifo->Offset & 3U) != 0) {
        return MtkSdDmaInvalid;
    }
    Events = Io->Read32(Io->Context, MSDC_INT);
    Status = Io->Read32(Io->Context, MTK_SD_FIFO_STATUS);
    if (Events == UINT32_MAX || Status == UINT32_MAX) {
        return MtkSdDmaUnavailable;
    }
    if ((Events & (MSDC_INT_DATA_TIMEOUT | MSDC_INT_DATA_CRC)) != 0) {
        Io->Write32(Io->Context, MSDC_INT, Events & (MSDC_INT_DATA_DONE | MSDC_INT_DATA_TIMEOUT | MSDC_INT_DATA_CRC));
        return (Events & MSDC_INT_DATA_CRC) != 0 ? MtkSdDmaCrcError : MtkSdDmaTimeout;
    }
    if (Fifo->Write) {
        Bytes = (Status >> 16) & 0xffU;
        Bytes = Bytes >= MTK_SD_FIFO_BYTES ? 0 : MTK_SD_FIFO_BYTES - Bytes;
        for (; Bytes >= 4U && Fifo->Offset < Fifo->Bytes; Bytes -= 4U, Fifo->Offset += 4U) {
            const uint8_t *Data = Fifo->Buffer + Fifo->Offset;
            Io->Write32(Io->Context, MTK_SD_FIFO_TX, (uint32_t)Data[0] | ((uint32_t)Data[1] << 8) |
                                                     ((uint32_t)Data[2] << 16) | ((uint32_t)Data[3] << 24));
        }
    } else {
        Bytes = Status & 0xffU;
        if (Bytes > MTK_SD_FIFO_BYTES || Bytes > Fifo->Bytes - Fifo->Offset) {
            return MtkSdDmaHardwareError;
        }
        for (Bytes &= ~3U; Bytes != 0; Bytes -= 4U, Fifo->Offset += 4U) {
            const uint32_t Word = Io->Read32(Io->Context, MTK_SD_FIFO_RX);
            uint8_t *Data = Fifo->Buffer + Fifo->Offset;
            Data[0] = (uint8_t)Word;
            Data[1] = (uint8_t)(Word >> 8);
            Data[2] = (uint8_t)(Word >> 16);
            Data[3] = (uint8_t)(Word >> 24);
        }
    }
    if ((Events & MSDC_INT_DATA_DONE) != 0) {
        Io->Write32(Io->Context, MSDC_INT, MSDC_INT_DATA_DONE);
        Fifo->Complete = true;
    }
    if (!Fifo->Complete) {
        return MtkSdDmaPending;
    }
    if (Fifo->Offset == Fifo->Bytes) {
        return MtkSdDmaComplete;
    }
    return ++Fifo->DrainPolls >= MTK_SD_FIFO_DRAIN_POLLS ? MtkSdDmaHardwareError : MtkSdDmaPending;
}
