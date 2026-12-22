/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Register access, driver/firmware own, WFDMA bring-up and teardown, and the
 * TX/RX descriptor rings in the caller's DMA region.
 *
 * Sequences follow the stock gen4m AXI path: halSetDriverOwn/halSetFWOwn and
 * asicLowPowerOwn* (hal_pdma.c, cmm_asic_connac.c), asicPcieDmaShdlInit,
 * halWpdmaInitRing -> asicPdmaConfig(FALSE/TRUE) -> halWpdmaInitTxRing /
 * halWpdmaInitRxRing, kalDevPortRead/kalDevPortWrite (kal_pdma.c) and
 * halWpdmaProcessCmdDmaDone.
 *
 * The DMA region may be mapped as device memory, so the core touches it only
 * with naturally aligned 32-bit accesses (no memcpy/memset into it).
 */
#include "WlanInternal.h"

#define DRIVER_OWN_TIMEOUT_US   2000000U   /* LP_OWN_BACK_TOTAL_DELAY_MS */
#define DRIVER_OWN_POLL_US      1000U
#define DMA_IDLE_US             100000U    /* asicWpdmaWaitIdle(100, 1000) */
#define DMA_IDLE_POLL_US        1000U
#define SLP_PROT_ROUNDS         20000U     /* asicEnableSlpProt */
#define SLP_PROT_ENABLE         0x1U
#define SLP_PROT_READY          (1U << 16)
#define DUMMY_MAGIC             0x13U      /* PDMA_DUMMY_MAGIC_NUM */
#define RX_DONE_POLL_US         10U        /* DMA_DONE_WAITING_TIME */
#define RX_DONE_POLLS           4U         /* what a DPC may stall */
#define RX_DONE_LIMIT_US        3000000U   /* HIF_RX_DMA_DONE_MAX_FAIL_CNT times one second */

uint32_t WlanRead(MTK_WLAN_CORE *Core, uint32_t Offset)
{
    return Core->Platform.Read32(Core->Platform.Context, Offset);
}

void WlanWrite(MTK_WLAN_CORE *Core, uint32_t Offset, uint32_t Value)
{
    Core->Platform.Write32(Core->Platform.Context, Offset, Value);
}

void WlanBarrier(MTK_WLAN_CORE *Core)
{
    Core->Platform.Barrier(Core->Platform.Context);
}

uint64_t WlanNow(MTK_WLAN_CORE *Core)
{
    return Core->Platform.NowUs(Core->Platform.Context);
}

void WlanStall(MTK_WLAN_CORE *Core, uint32_t Microseconds)
{
    Core->Platform.StallUs(Core->Platform.Context, Microseconds);
}

static volatile uint32_t *DmaWord(MTK_WLAN_CORE *Core, uint32_t Offset)
{
    return (volatile uint32_t *)(Core->Dma.Va + Offset);
}

uint32_t WlanDmaGet32(MTK_WLAN_CORE *Core, uint32_t Offset)
{
    return *DmaWord(Core, Offset);
}

void WlanDmaPut32(MTK_WLAN_CORE *Core, uint32_t Offset, uint32_t Value)
{
    *DmaWord(Core, Offset) = Value;
}

void WlanDmaWrite(MTK_WLAN_CORE *Core, uint32_t Offset, const uint8_t *Source, uint32_t Bytes)
{
    for (uint32_t Index = 0; Index < Bytes; Index += 4) {
        uint32_t Word = 0;
        for (uint32_t Byte = 0; Byte < 4 && Index + Byte < Bytes; ++Byte)
            Word |= (uint32_t)Source[Index + Byte] << (8 * Byte);
        *DmaWord(Core, Offset + Index) = Word;
    }
}

void WlanDmaRead(MTK_WLAN_CORE *Core, uint32_t Offset, uint8_t *Target, uint32_t Bytes)
{
    for (uint32_t Index = 0; Index < Bytes; Index += 4) {
        const uint32_t Word = *DmaWord(Core, Offset + Index);
        for (uint32_t Byte = 0; Byte < 4 && Index + Byte < Bytes; ++Byte)
            Target[Index + Byte] = (uint8_t)(Word >> (8 * Byte));
    }
}

static uint32_t Align(uint32_t Value, uint32_t Alignment)
{
    return (Value + Alignment - 1) & ~(Alignment - 1);
}

/* Carves the rings out of the DMA region; returns the bytes needed. */
uint32_t WlanLayout(MTK_WLAN_CORE *Core)
{
    static const struct {
        uint32_t Count, BufBytes, Register, Extension;
        bool Tx;
    } Shapes[WlanRingCount] = {
        /* Stock indexes BASE_PTR_EXT by its software ring number
         * (include/nic/hal.h: data 0, cmd 6, fwdl 7; rx 0, 1). The region
         * lies below 4 GiB, so they are 0. */
        [WlanRingTxData] = {WLAN_TX_DATA_COUNT, 0, WLAN_REG_TX_RING(WLAN_HW_TX_DATA0),
                            WLAN_REG_TX_EXT(0), true},
        [WlanRingTxFwdl] = {WLAN_FWDL_COUNT, WLAN_FWDL_BYTES, WLAN_REG_TX_RING(WLAN_HW_TX_FWDL),
                            WLAN_REG_TX_EXT(7), true},
        [WlanRingTxCmd] = {WLAN_CMD_COUNT, WLAN_CMD_RING_BYTES, WLAN_REG_TX_RING(WLAN_HW_TX_CMD),
                           WLAN_REG_TX_EXT(6), true},
        [WlanRingRxData] = {WLAN_RX_DATA_COUNT, WLAN_RX_BYTES, WLAN_REG_RX_RING(WLAN_HW_RX_DATA),
                            WLAN_REG_RX_EXT(0), false},
        [WlanRingRxEvent] = {WLAN_RX_EVENT_COUNT, WLAN_RX_BYTES, WLAN_REG_RX_RING(WLAN_HW_RX_EVENT),
                             WLAN_REG_RX_EXT(1), false},
    };
    uint32_t Offset = 0;
    for (unsigned Id = 0; Id < WlanRingCount; ++Id) {
        WLAN_RING *Ring = Core ? &Core->Rings[Id] : NULL;
        Offset = Align(Offset, 256);
        if (Ring) {
            Ring->DescOffset = Offset;
            Ring->Count = Shapes[Id].Count;
            Ring->BufBytes = Shapes[Id].BufBytes;
            Ring->Register = Shapes[Id].Register;
            Ring->Extension = Shapes[Id].Extension;
            Ring->Tx = Shapes[Id].Tx;
        }
        Offset += Shapes[Id].Count * WLAN_DESC_BYTES;
    }
    for (unsigned Id = 0; Id < WlanRingCount; ++Id) {
        if (Shapes[Id].BufBytes == 0)
            continue;
        Offset = Align(Offset, 4096);
        if (Core)
            Core->Rings[Id].BufOffset = Offset;
        Offset += Shapes[Id].Count * Shapes[Id].BufBytes;
    }
    Offset = Align(Offset, 4096);
    if (Core)
        Core->TokenOffset = Offset;
    Offset += WLAN_TOKENS * WLAN_TOKEN_BYTES;
    return Align(Offset, 4096);
}

uint64_t WlanBus(MTK_WLAN_CORE *Core, uint32_t Offset)
{
    return Core->Dma.Bus + Offset;
}

/* ---- Own control ------------------------------------------------------- */

bool WlanIsDriverOwn(MTK_WLAN_CORE *Core)
{
    /* asicLowPowerOwnRead: driver own while SET_OWN reads back clear. */
    return (WlanRead(Core, WLAN_REG_LPCTL) & WLAN_LPCTL_SET_OWN) == 0;
}

MTK_WLAN_STATUS WlanDriverOwn(MTK_WLAN_CORE *Core)
{
    /* halSetDriverOwn on AXI: write CLR_OWN, then poll the own bit. */
    const uint64_t Deadline = WlanNow(Core) + DRIVER_OWN_TIMEOUT_US;
    WlanWrite(Core, WLAN_REG_LPCTL, WLAN_LPCTL_CLR_OWN);
    for (;;) {
        const uint32_t Value = WlanRead(Core, WLAN_REG_LPCTL);
        if (Value == UINT32_MAX)
            return MtkWlanDeviceError;
        if ((Value & WLAN_LPCTL_SET_OWN) == 0) {
            Core->DriverOwn = true;
            return MtkWlanOk;
        }
        if (WlanNow(Core) >= Deadline)
            return MtkWlanTimeout;
        WlanStall(Core, DRIVER_OWN_POLL_US);
    }
}

void WlanFirmwareOwn(MTK_WLAN_CORE *Core)
{
    /* halSetFWOwn: sleep magic in the dummy CR, then SET_OWN. */
    if (Core->DriverOwn)
        WlanWrite(Core, WLAN_REG_DUMMY_CR, DUMMY_MAGIC);
    WlanWrite(Core, WLAN_REG_LPCTL, WLAN_LPCTL_SET_OWN);
    Core->DriverOwn = false;
}

/* ---- WFDMA ------------------------------------------------------------- */

static void DmaShdlInit(MTK_WLAN_CORE *Core)
{
    /* asicPcieDmaShdlInit with data rings 0 and 1 (group 0 and group 1). */
    uint32_t Value = WlanRead(Core, WLAN_REG_SHDL_PKT_MAX);
    Value &= ~(0xfffU | (0xfffU << 16));
    Value |= 0x1U | (0x18U << 16);
    WlanWrite(Core, WLAN_REG_SHDL_PKT_MAX, Value);
    /* Refill disabled for groups 2..15 (bits 18..31). */
    WlanWrite(Core, WLAN_REG_SHDL_REFILL, 0xfffc0000U);
    (void)WlanRead(Core, WLAN_REG_SHDL_STATUS);
    WlanWrite(Core, WLAN_REG_SHDL_GROUP(0), 0x3U | (0xfffU << 16));
    WlanWrite(Core, WLAN_REG_SHDL_GROUP(1), 0x3U | (0xfffU << 16));
    WlanWrite(Core, WLAN_REG_SHDL_GROUP(2), 0);
    WlanWrite(Core, WLAN_REG_SHDL_Q_MAP0, 0x11110000U);
    for (unsigned Group = 3; Group <= 14; ++Group)
        WlanWrite(Core, WLAN_REG_SHDL_GROUP(Group), 0);
}

static uint32_t InterruptBits(void)
{
    /* asicPdmaIntMaskConfig: rx 0/1, tx done of rings 3, 15, 0, 1. */
    return WLAN_INT_RX_DONE(0) | WLAN_INT_RX_DONE(1) |
           WLAN_INT_TX_DONE(WLAN_HW_TX_FWDL) | WLAN_INT_TX_DONE(WLAN_HW_TX_CMD) |
           WLAN_INT_TX_DONE(WLAN_HW_TX_DATA0) | WLAN_INT_TX_DONE(WLAN_HW_TX_DATA1) |
           WLAN_INT_MCU2HOST_SW;
}

static void WaitDmaIdle(MTK_WLAN_CORE *Core)
{
    const uint64_t Deadline = WlanNow(Core) + DMA_IDLE_US;
    while ((WlanRead(Core, WLAN_REG_GLO_CFG) & (WLAN_GLO_TX_DMA_BUSY | WLAN_GLO_RX_DMA_BUSY)) &&
           WlanNow(Core) < Deadline)
        WlanStall(Core, DMA_IDLE_POLL_US);
}

/* asicEnableSlpProt, halDefaultHifRst, asicDisableSlpProt: stock pulses the
 * reset without READY, too, and then has the chip reset. */
static bool HifReset(MTK_WLAN_CORE *Core)
{
    uint32_t Protect = WlanRead(Core, WLAN_REG_SLP_PROT);
    if (Protect == UINT32_MAX)
        return false;
    WlanWrite(Core, WLAN_REG_SLP_PROT, Protect | SLP_PROT_ENABLE);
    for (uint32_t Round = 0; Round < SLP_PROT_ROUNDS; ++Round) {
        Protect = WlanRead(Core, WLAN_REG_SLP_PROT);
        if (Protect & SLP_PROT_READY)
            break;
        WlanStall(Core, 1);
    }
    if (Protect == UINT32_MAX)
        return false;
    WlanWrite(Core, WLAN_REG_HIF_RST, 0x20);
    WlanWrite(Core, WLAN_REG_HIF_RST, 0x30);
    WlanWrite(Core, WLAN_REG_SLP_PROT, WlanRead(Core, WLAN_REG_SLP_PROT) & ~SLP_PROT_ENABLE);
    return (Protect & SLP_PROT_READY) != 0;
}

/* asicPdmaConfig(FALSE, TRUE): stock goes on when the idle poll fails; the
 * index and HIF resets are what stops a stuck engine. */
bool WlanDmaDisable(MTK_WLAN_CORE *Core)
{
    WlanWrite(Core, WLAN_REG_INT_MSK, WlanRead(Core, WLAN_REG_INT_MSK) & ~(InterruptBits() |
              WLAN_INT_COHERENT_DLY | (0xffffU << 4)));
    WlanWrite(Core, WLAN_REG_GLO_CFG, WlanRead(Core, WLAN_REG_GLO_CFG) &
              ~(WLAN_GLO_TX_DMA_EN | WLAN_GLO_RX_DMA_EN));
    WlanWrite(Core, WLAN_REG_PAUSE_TX_Q, 0);
    WlanWrite(Core, WLAN_REG_MCU2HOST_SW_ENA, WLAN_SW_INT_ERROR_MASK);
    WlanWrite(Core, WLAN_REG_APSRC_ACK, WlanRead(Core, WLAN_REG_APSRC_ACK) | (1U << 4));
    WaitDmaIdle(Core);
    WlanWrite(Core, WLAN_REG_RST_PTR, UINT32_MAX);
    if (!HifReset(Core)) {
        Core->ResetRequested = true;
        return false;
    }
    Core->DmaRunning = false;
    return true;
}

static void InitTxRing(MTK_WLAN_CORE *Core, WLAN_RING *Ring)
{
    for (uint32_t Slot = 0; Slot < Ring->Count; ++Slot) {
        const uint32_t Desc = Ring->DescOffset + Slot * WLAN_DESC_BYTES;
        WlanDmaPut32(Core, Desc, 0);
        WlanDmaPut32(Core, Desc + 4, 0);
        WlanDmaPut32(Core, Desc + 8, 0);
        WlanDmaPut32(Core, Desc + 12, 0);
    }
    Ring->Cpu = 0;
    Ring->Retire = 0;
    WlanBarrier(Core);
    WlanWrite(Core, Ring->Register + WLAN_RING_BASE, (uint32_t)WlanBus(Core, Ring->DescOffset));
    WlanWrite(Core, Ring->Register + WLAN_RING_CIDX, 0);
    WlanWrite(Core, Ring->Register + WLAN_RING_CNT, Ring->Count);
    WlanWrite(Core, Ring->Extension, (uint32_t)(WlanBus(Core, Ring->DescOffset) >> 32) & 0xfU);
}

static void ArmRxSlot(MTK_WLAN_CORE *Core, WLAN_RING *Ring, uint32_t Slot)
{
    const uint32_t Desc = Ring->DescOffset + Slot * WLAN_DESC_BYTES;
    const uint64_t Bus = WlanBus(Core, Ring->BufOffset + Slot * Ring->BufBytes);
    WlanDmaPut32(Core, Desc, (uint32_t)Bus);
    WlanDmaPut32(Core, Desc + 8, (uint32_t)(Bus >> 32) & 0xfU);
    WlanDmaPut32(Core, Desc + 12, 0);
    WlanDmaPut32(Core, Desc + 4, Ring->BufBytes << WLAN_DESC_LEN0_SHIFT);
}

static void InitRxRing(MTK_WLAN_CORE *Core, WLAN_RING *Ring)
{
    for (uint32_t Slot = 0; Slot < Ring->Count; ++Slot)
        ArmRxSlot(Core, Ring, Slot);
    Ring->Cpu = Ring->Count - 1;
    Ring->Retire = 0;
    Ring->LateUs = 0;
    WlanBarrier(Core);
    WlanWrite(Core, Ring->Register + WLAN_RING_BASE, (uint32_t)WlanBus(Core, Ring->DescOffset));
    WlanWrite(Core, Ring->Register + WLAN_RING_CNT, Ring->Count);
    WlanWrite(Core, Ring->Register + WLAN_RING_CIDX, Ring->Cpu);
    WlanWrite(Core, Ring->Extension, (uint32_t)(WlanBus(Core, Ring->DescOffset) >> 32) & 0xfU);
}

/* halHifSwInfoInit: DMASHDL, rings, then asicPdmaConfig(TRUE). */
MTK_WLAN_STATUS WlanDmaInit(MTK_WLAN_CORE *Core)
{
    WlanWrite(Core, WLAN_REG_HIF_ON_IRQ_ENA, 0x1);   /* asicCapInit */
    DmaShdlInit(Core);
    if (!WlanDmaDisable(Core))
        return MtkWlanDeviceError;
    for (unsigned Id = 0; Id < WlanRingCount; ++Id) {
        if (Core->Rings[Id].Tx)
            InitTxRing(Core, &Core->Rings[Id]);
        else
            InitRxRing(Core, &Core->Rings[Id]);
    }
    WlanWrite(Core, WLAN_REG_INT_MSK, (WlanRead(Core, WLAN_REG_INT_MSK) &
              ~WLAN_INT_COHERENT_DLY) | InterruptBits());
    uint32_t Glo = WlanRead(Core, WLAN_REG_GLO_CFG);
    Glo &= ~(WLAN_GLO_BT_SIZE_MASK | WLAN_GLO_MULTI_DMA_MASK);
    Glo |= WLAN_GLO_TX_DMA_EN | WLAN_GLO_RX_DMA_EN | WLAN_GLO_BT_SIZE_3 |
           WLAN_GLO_ADDR_EXT_EN | WLAN_GLO_TX_WB_DDONE | WLAN_GLO_MULTI_DMA_2 |
           WLAN_GLO_FIFO_LE | WLAN_GLO_CLK_GATE_DIS;
    WlanWrite(Core, WLAN_REG_GLO_CFG, Glo);
    WlanWrite(Core, WLAN_REG_PAUSE_TX_Q, 0);
    WlanWrite(Core, WLAN_REG_MCU2HOST_SW_ENA, WLAN_SW_INT_ERROR_MASK);
    WlanWrite(Core, WLAN_REG_APSRC_ACK, WlanRead(Core, WLAN_REG_APSRC_ACK) | (1U << 4));
    WlanWrite(Core, WLAN_REG_PAUSE_TX_Q, 0);
    WlanWrite(Core, WLAN_REG_PAUSE_RX_Q_TH10, 2U | (2U << 16));
    WlanWrite(Core, WLAN_REG_PAUSE_RX_Q_TH32, 2U | (2U << 16));
    WlanWrite(Core, WLAN_REG_DUMMY_CR, DUMMY_MAGIC);
    Core->DmaRunning = true;
    return MtkWlanOk;
}

/* GSIV 441 follows WPDMA_INT_STA & WPDMA_INT_MSK. The CONN owner's ISR clears
 * the mask (stock mtk_axi_interrupt disables the line instead); the service
 * sets it again once the sources are handled (stock halEnableInterrupt). */
void WlanArmInterrupt(MTK_WLAN_CORE *Core, bool Armed)
{
    WlanWrite(Core, WLAN_REG_INT_MSK, Armed ? InterruptBits() : 0);
}

void WlanFirmwareDownloadMode(MTK_WLAN_CORE *Core, bool Enable)
{
    /* asicEnableFWDownload: bypass the DMA scheduler for TX ring 3. */
    uint32_t Glo = WlanRead(Core, WLAN_REG_GLO_CFG);
    Glo = Enable ? (Glo | WLAN_GLO_FWDL_BYPASS) : (Glo & ~WLAN_GLO_FWDL_BYPASS);
    WlanWrite(Core, WLAN_REG_GLO_CFG, Glo);
}

/* ---- TX rings ----------------------------------------------------------- */

static uint32_t Next(const WLAN_RING *Ring, uint32_t Index)
{
    return Index + 1 == Ring->Count ? 0 : Index + 1;
}

static uint32_t Distance(const WLAN_RING *Ring, uint32_t From, uint32_t To)
{
    return To >= From ? To - From : Ring->Count - From + To;
}

uint32_t WlanTxFree(const WLAN_RING *Ring)
{
    return Ring->Count - 1 - Distance(Ring, Ring->Retire, Ring->Cpu);
}

/* Consumes descriptors the DMA engine finished (halWpdmaProcessCmdDmaDone:
 * hardware index and DMA done bit must both agree). A DIDX outside the
 * posted window is a device error. */
MTK_WLAN_STATUS WlanTxReclaim(MTK_WLAN_CORE *Core, WLAN_RING *Ring)
{
    const uint32_t Didx = WlanRead(Core, Ring->Register + WLAN_RING_DIDX);
    if (Didx >= Ring->Count ||
        Distance(Ring, Ring->Retire, Didx) > Distance(Ring, Ring->Retire, Ring->Cpu))
        return MtkWlanDeviceError;
    WlanBarrier(Core);
    while (Ring->Retire != Didx) {
        const uint32_t Desc = Ring->DescOffset + Ring->Retire * WLAN_DESC_BYTES;
        if ((WlanDmaGet32(Core, Desc + 4) & WLAN_DESC_DMA_DONE) == 0)
            break;
        Ring->Retire = Next(Ring, Ring->Retire);
    }
    return MtkWlanOk;
}

/* Posts one segment that already lies in the DMA region. */
MTK_WLAN_STATUS WlanTxPostBus(MTK_WLAN_CORE *Core, WLAN_RING *Ring, uint64_t Bus, uint32_t Bytes)
{
    if (Bytes == 0 || Bytes > WLAN_DESC_LEN_MASK)
        return MtkWlanInvalid;
    if (WlanTxFree(Ring) == 0) {
        const MTK_WLAN_STATUS Status = WlanTxReclaim(Core, Ring);
        if (Status != MtkWlanOk)
            return Status;
        if (WlanTxFree(Ring) == 0)
            return MtkWlanBusy;
    }
    const uint32_t Desc = Ring->DescOffset + Ring->Cpu * WLAN_DESC_BYTES;
    WlanDmaPut32(Core, Desc, (uint32_t)Bus);
    WlanDmaPut32(Core, Desc + 8, 0);
    WlanDmaPut32(Core, Desc + 12, (uint32_t)(Bus >> 32) & 0xfU);
    WlanDmaPut32(Core, Desc + 4, (Bytes << WLAN_DESC_LEN0_SHIFT) | WLAN_DESC_LAST0);
    Ring->Cpu = Next(Ring, Ring->Cpu);
    WlanBarrier(Core);
    WlanWrite(Core, Ring->Register + WLAN_RING_CIDX, Ring->Cpu);
    return MtkWlanOk;
}

/* Copies a frame into the next slot buffer of a command/download ring and
 * posts it (kalDevPortWrite/halWpdmaWriteCmd); lengths are padded to 4. */
MTK_WLAN_STATUS WlanTxPostCopy(MTK_WLAN_CORE *Core, WLAN_RING *Ring, const uint8_t *Frame, uint32_t Bytes)
{
    const uint32_t Padded = (Bytes + 3U) & ~3U;
    if (Bytes == 0 || Padded > Ring->BufBytes)
        return MtkWlanInvalid;
    if (WlanTxFree(Ring) == 0) {
        const MTK_WLAN_STATUS Status = WlanTxReclaim(Core, Ring);
        if (Status != MtkWlanOk)
            return Status;
        if (WlanTxFree(Ring) == 0)
            return MtkWlanBusy;
    }
    const uint32_t Buffer = Ring->BufOffset + Ring->Cpu * Ring->BufBytes;
    WlanDmaWrite(Core, Buffer, Frame, Bytes);
    return WlanTxPostBus(Core, Ring, WlanBus(Core, Buffer), Padded);
}

/* ---- RX rings ----------------------------------------------------------- */

/* Takes the next completed RX descriptor. Returns MtkWlanOk with *Bytes and
 * *Buffer set, MtkWlanPending when nothing is ready, MtkWlanDeviceError for an
 * out-of-range hardware index. The DONE bit may follow the index late
 * (kalWaitRxDmaDone): then the tick looks again, until stock gives up, too
 * (RST_WFDMA_RX_TIMEOUT). Segmented or oversized packets are dropped
 * (kalDevPortRead), returning *Bytes = 0. */
MTK_WLAN_STATUS WlanRxTake(MTK_WLAN_CORE *Core, WLAN_RING *Ring, uint32_t *Buffer, uint32_t *Bytes)
{
    const uint32_t Didx = WlanRead(Core, Ring->Register + WLAN_RING_DIDX);
    if (Didx >= Ring->Count)
        return MtkWlanDeviceError;
    const uint32_t Slot = Next(Ring, Ring->Cpu);
    if (Slot == Didx)
        return MtkWlanPending;
    WlanBarrier(Core);
    const uint32_t Desc = Ring->DescOffset + Slot * WLAN_DESC_BYTES;
    uint32_t Control = WlanDmaGet32(Core, Desc + 4);
    for (unsigned Poll = 0; !(Control & WLAN_DESC_DMA_DONE) && Poll < RX_DONE_POLLS; ++Poll) {
        WlanStall(Core, RX_DONE_POLL_US);
        Control = WlanDmaGet32(Core, Desc + 4);
    }
    if (!(Control & WLAN_DESC_DMA_DONE)) {
        const uint64_t Now = WlanNow(Core);
        if (!Ring->LateUs)
            Ring->LateUs = Now;
        return Now - Ring->LateUs < RX_DONE_LIMIT_US ? MtkWlanPending : MtkWlanDeviceError;
    }
    Ring->LateUs = 0;
    WlanBarrier(Core);          /* the packet is read only after DMA_DONE */
    const uint32_t Length = (Control >> WLAN_DESC_LEN0_SHIFT) & WLAN_DESC_LEN_MASK;
    *Buffer = Ring->BufOffset + Slot * Ring->BufBytes;
    *Bytes = 0;
    if ((Control & WLAN_DESC_LAST0) == 0 || Core->RxSegmented[Ring == &Core->Rings[WlanRingRxData] ? 0 : 1]) {
        Core->RxSegmented[Ring == &Core->Rings[WlanRingRxData] ? 0 : 1] = (Control & WLAN_DESC_LAST0) == 0;
        ++Core->Stats.RxDropped;
    } else if (Length == 0 || Length > Ring->BufBytes) {
        ++Core->Stats.RxDropped;
    } else {
        *Bytes = Length;
    }
    Core->RxSlot = Slot;
    return MtkWlanOk;
}

/* Returns the slot taken by WlanRxTake to the hardware. */
void WlanRxRelease(MTK_WLAN_CORE *Core, WLAN_RING *Ring)
{
    const uint32_t Slot = Core->RxSlot;
    ArmRxSlot(Core, Ring, Slot);
    Ring->Cpu = Slot;
    WlanBarrier(Core);
    WlanWrite(Core, Ring->Register + WLAN_RING_CIDX, Slot);
}
