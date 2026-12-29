// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdHost.h"

#define MSDC_CFG 0x000U
#define MSDC_IOCON 0x004U
#define MSDC_INT 0x00cU
#define MSDC_INTEN 0x010U
#define MSDC_FIFOCS 0x014U
#define SDC_CFG 0x030U
#define SDC_STS 0x03cU
#define SDC_ADV_CFG0 0x064U
#define MSDC_DMA_CTRL 0x098U
#define MSDC_PATCH_BIT0 0x0b0U
#define MSDC_PATCH_BIT1 0x0b4U
#define MSDC_PATCH_BIT2 0x0b8U
#define EMMC50_CFG0 0x208U
#define EMMC50_CFG2 0x21cU
#define SDC_FIFO_CFG 0x228U

#define MSDC_CFG_MODE 1U
#define MSDC_CFG_CARD_CLOCK (1U << 1)
#define MSDC_CFG_RESET (1U << 2)
#define MSDC_CFG_PIO (1U << 3)
#define MSDC_CFG_CLOCK_STABLE (1U << 7)
#define MSDC_CFG_CLOCK_MASK (0x7fffU << 8)
/* MSDC_CFG_CKMOD_EXTRA (mtk-mmc.h:167): the clock mode with mt6789's 12-bit divider. */
#define MSDC_CFG_CKMOD_SHIFT 20U
#define MSDC_CFG_CKMOD_MASK 3U
#define MSDC_FIFO_CLEAR (1U << 31)
#define SDC_CFG_WIDTH_MASK (3U << 16)
#define SDC_CFG_SDIO (1U << 19)
#define SDC_CFG_SDIO_IRQ (1U << 20)
#define SDC_CFG_TIMEOUT_MASK (0xffU << 24)
#define SDC_CFG_INSWKUP (1U << 1)
#define SDC_CFG_WRDTOC_MASK (0x1fffU << 2)
#define SDC_STS_NOT_WAIT_ACK (1U << 30)
#define SDC_DAT1_IRQ_TRIGGER (1U << 19)
#define MSDC_DMA_CTRL_STOP (1U << 1)
#define MSDC_PB1_STOP_DLY_MASK (0xfU << 8)
#define MSDC_PB1_SINGLE_BURST (1U << 16)
#define MSDC_PB1_BUSY_CHECK (1U << 7)
#define MSDC_PB2_SUPPORT_64G (1U << 1)
#define MSDC_PB2_RESPWAIT_MASK (3U << 2)
#define MSDC_PB2_CFGRESP (1U << 15)
#define MSDC_PB2_POP_EN_CNT_MASK (0xfU << 20)
#define MSDC_PB2_CFGCRCSTS (1U << 28)
#define EMMC50_CFG_CFCSTS_SEL (1U << 4)
#define EMMC50_CFG2_AXI_SET_LEN_MASK (0xfU << 24)
#define SDC_FIFO_CFG_VALIDSEL (3U << 24)
/* msdc_ungate_clock polls MSDC_CFG_CKSTB every microsecond for at most 20 ms
 * (mtk-mmc.c:1051-1052); msdc_set_mclk waits for the same bit without a
 * limit (mtk-mmc.c:1308). */
#define MTK_SD_CLOCK_STABLE_US 20000U
/* msdc_reset_hw polls its self-clearing bits without a limit
 * (mtk-mmc.c:834-844). The limit is the one Microsoft's sdhc sample puts on
 * its host reset: the bit is read up to 99 times, 1 ms apart, and the reset
 * then fails with STATUS_IO_TIMEOUT (sdhc.c:1139-1153). */
#define MTK_SD_RESET_READS 99U
#define MTK_SD_RESET_READ_US 1000U
/* The edges a tuned mode samples on (mtk-mmc.c:3233-3249): command response,
 * read data and the card's CRC status of a write. */
#define MSDC_IOCON_RSPL (1U << 1)
#define MSDC_PB0_RD_DAT_SEL (1U << 3)
#define MSDC_PB2_CFGCRCSTSEDGE (1U << 25)
/* EMMC_TOP (mtk-mmc.h:367-380), its own register block. */
#define EMMC_TOP_CONTROL 0x000U
#define EMMC_TOP_CMD 0x004U
#define TOP_DAT_DELAY2_SEL (1U << 12)
#define TOP_DAT_DELAY_SEL (1U << 13)
#define TOP_RX_ENH (1U << 15)
#define TOP_CMD_DELAY2_SEL (1U << 10)
#define TOP_CMD_DELAY_SEL (1U << 11)

static bool
ValidRegisters(const MTK_SD_DMA_IO *Registers)
{
    return Registers != NULL && Registers->Read32 != NULL &&
           Registers->Write32 != NULL && Registers->Fence != NULL;
}

/* Reads Register up to Reads times, DelayUs apart, until the masked bits
 * equal Value (readl_poll_timeout with a read count). */
static bool
WaitRegister(const MTK_SD_HOST_IO *Io, uint32_t Register, uint32_t Mask, uint32_t Value,
             unsigned Reads, uint32_t DelayUs)
{
    const MTK_SD_DMA_IO *Host = Io->Registers;

    while (Reads-- != 0) {
        if ((Host->Read32(Host->Context, Register) & Mask) == Value) {
            return true;
        }
        Io->DelayMicroseconds(Io->Context, DelayUs);
    }
    return false;
}

/* sdr_set_bits, sdr_clr_bits and sdr_set_field (mtk-mmc.c:798-821): read,
 * change the field, write. Nothing is read back. */
static void
UpdateBits(const MTK_SD_DMA_IO *Host, uint32_t Register, uint32_t Mask, uint32_t Value)
{
    Host->Write32(Host->Context, Register, (Host->Read32(Host->Context, Register) & ~Mask) | Value);
}

/*
 * msdc_reset_hw (mtk-mmc.c): stop DMA, reset the controller, stop DMA
 * again, clear the FIFO, then acknowledge pending interrupts.
 * An unfinished step is polled again without rewriting its command bit.
 */
MTK_SD_RESET_RESULT
MtkSdAdvanceReset(const MTK_SD_HOST_IO *Io, MTK_SD_RESET *Reset, uint64_t NowUs,
                  uint32_t *FailedStep)
{
    static const struct {
        uint32_t Register;
        uint32_t Bit;
    } Steps[] = {
        { MSDC_DMA_CTRL, MSDC_DMA_CTRL_STOP },
        { MSDC_CFG, MSDC_CFG_RESET },
        { MSDC_DMA_CTRL, MSDC_DMA_CTRL_STOP },
        { MSDC_FIFOCS, MSDC_FIFO_CLEAR },
    };
    const MTK_SD_DMA_IO *Host = Io->Registers;
    unsigned Index = Reset->Step == 0 ? 0 : Reset->Step - 1;
    uint32_t Value;

    *FailedStep = 0;
    for (; Index < sizeof(Steps) / sizeof(Steps[0]); ++Index) {
        const uint32_t Register = Steps[Index].Register;
        const uint32_t Bit = Steps[Index].Bit;

        Value = Host->Read32(Host->Context, Register);
        if (Value == UINT32_MAX) {
            break;
        }
        if (Reset->Step == 0) {
            Host->Write32(Host->Context, Register, Value | Bit);
            Host->Fence(Host->Context);
            Reset->Step = Index + 1;
            Reset->DeadlineUs = NowUs + MTK_SD_RESET_READS * MTK_SD_RESET_READ_US;
            Value = Host->Read32(Host->Context, Register);
            if (Value == UINT32_MAX) {
                break;
            }
        }
        if ((Value & Bit) != 0) {
            if (NowUs < Reset->DeadlineUs) {
                return MtkSdResetPending;
            }
            /* A STOP that never clears does not keep the core from its
             * reset; mainline msdc_reset_hw issues that reset without a
             * STOP (mtk-sd.c:675-689). The STOP after it must clear. */
            if (Index != 0) {
                break;
            }
        }
        Reset->Step = 0;
    }

    Reset->Step = 0;
    if (Index == sizeof(Steps) / sizeof(Steps[0])) {
        Value = Host->Read32(Host->Context, MSDC_INT);
        if (Value != UINT32_MAX) {
            Host->Write32(Host->Context, MSDC_INT, Value);
            return MtkSdResetComplete;
        }
    }
    *FailedStep = Index + 3;
    return MtkSdResetFailed;
}

/* The bus operation and dump path can drive the same reset synchronously. */
static bool
ResetHw(const MTK_SD_HOST_IO *Io, uint32_t *Step)
{
    MTK_SD_RESET Reset = {0};
    MTK_SD_RESET_RESULT Result;
    uint64_t NowUs = 0;

    while ((Result = MtkSdAdvanceReset(Io, &Reset, NowUs, Step)) == MtkSdResetPending) {
        Io->DelayMicroseconds(Io->Context, MTK_SD_RESET_READ_US);
        NowUs += MTK_SD_RESET_READ_US;
    }
    return Result == MtkSdResetComplete;
}

bool
MtkSdResetHw(const MTK_SD_HOST_IO *Io)
{
    uint32_t Step;

    return Io != NULL && ValidRegisters(Io->Registers) && Io->DelayMicroseconds != NULL &&
           ResetHw(Io, &Step);
}

/*
 * MediaTek mtk-mmc.c msdc_init_hw with the mt6789 compatible data
 * (async_fifo, data_tune, busy_check, stop_clk_set 3/8, enhance_rx,
 * support_64g, no SPM handshake) and external card detect. Registers are
 * written as Linux writes them and are not verified by reading back.
 * *Step is 0 on success, else the step that failed.
 */
bool
MtkSdResetHostStep(const MTK_SD_HOST_IO *Io, uint32_t *Step)
{
    const MTK_SD_DMA_IO *Host;
    uint32_t Value;
    uint32_t Patch1;

#define MTK_SD_FAIL(N) do { if (Step != NULL) { *Step = (N); } return false; } while (0)
    if (Step != NULL) {
        *Step = 0;
    }
    if (Io == NULL || !ValidRegisters(Io->Registers) || Io->ConfigurePadSampling == NULL ||
        Io->DelayMicroseconds == NULL) {
        MTK_SD_FAIL(1);
    }
    Host = Io->Registers;

    /* MMC/SD mode, PIO until a DMA request, card clock off; then reset. */
    Value = Host->Read32(Host->Context, MSDC_CFG);
    if (Value == UINT32_MAX) {
        MTK_SD_FAIL(2);
    }
    Host->Write32(Host->Context, MSDC_INTEN, 0);
    Host->Write32(Host->Context, MSDC_CFG, (Value | MSDC_CFG_MODE | MSDC_CFG_PIO) & ~MSDC_CFG_CARD_CLOCK);
    if (!ResetHw(Io, &Value)) {
        MTK_SD_FAIL(Value);
    }

    /* Disable and clear all interrupts (mtk-mmc.c:2499-2502). */
    Host->Write32(Host->Context, MSDC_INTEN, 0);
    Host->Write32(Host->Context, MSDC_INT, Host->Read32(Host->Context, MSDC_INT));

    Host->Write32(Host->Context, MSDC_IOCON, 0);
    /* 0x403c0046 with MSDC_CKGEN_MSDC_DLY_SEL = 1. */
    Host->Write32(Host->Context, MSDC_PATCH_BIT0, 0x403c0446U);
    /* 0xfffe4089, single burst for a low-speed AXI setting, STOP_DLY 3,
     * busy check off. */
    Patch1 = 0xfffe4089U;
    if ((Host->Read32(Host->Context, EMMC50_CFG2) & EMMC50_CFG2_AXI_SET_LEN_MASK) == 0) {
        Patch1 |= MSDC_PB1_SINGLE_BURST;
    }
    Patch1 = (Patch1 & ~(MSDC_PB1_STOP_DLY_MASK | MSDC_PB1_BUSY_CHECK)) | (3U << 8);
    Host->Write32(Host->Context, MSDC_PATCH_BIT1, Patch1);
    UpdateBits(Host, EMMC50_CFG0, EMMC50_CFG_CFCSTS_SEL, EMMC50_CFG_CFCSTS_SEL);
    UpdateBits(Host, MSDC_PATCH_BIT2,
               MSDC_PB2_POP_EN_CNT_MASK | MSDC_PB2_RESPWAIT_MASK | MSDC_PB2_CFGRESP |
               MSDC_PB2_CFGCRCSTS | MSDC_PB2_CFGCRCSTSEDGE | MSDC_PB2_SUPPORT_64G,
               (8U << 20) | (3U << 2) | MSDC_PB2_CFGCRCSTS | MSDC_PB2_SUPPORT_64G);
    UpdateBits(Host, SDC_FIFO_CFG, SDC_FIFO_CFG_VALIDSEL, 0);
    /* EMMC_TOP enhanced RX and data/command RX delay select. */
    if (!Io->ConfigurePadSampling(Io->Context)) {
        MTK_SD_FAIL(10);
    }
    /* SDIO mode without SDIO detect interrupt, external card detect, default
     * data timeout 3 and write/busy timeout 100, one-bit bus. */
    UpdateBits(Host, SDC_CFG,
               SDC_CFG_WIDTH_MASK | SDC_CFG_SDIO | SDC_CFG_SDIO_IRQ | SDC_CFG_TIMEOUT_MASK |
               SDC_CFG_WRDTOC_MASK | SDC_CFG_INSWKUP,
               SDC_CFG_SDIO | (3U << 24) | (100U << 2));
    UpdateBits(Host, SDC_ADV_CFG0, SDC_DAT1_IRQ_TRIGGER, SDC_DAT1_IRQ_TRIGGER);
    /* No SPM-MSDC handshake on mt6789: DMA must not wait for its ack. */
    UpdateBits(Host, SDC_STS, SDC_STS_NOT_WAIT_ACK, SDC_STS_NOT_WAIT_ACK);
    Host->Fence(Host->Context);
#undef MTK_SD_FAIL
    return true;
}

bool
MtkSdResetHost(const MTK_SD_HOST_IO *Io)
{
    return MtkSdResetHostStep(Io, NULL);
}

#define MSDC_CFG_CKMOD_NO_DIV (1U << 20)

/*
 * msdc_set_mclk (mtk-mmc.c:1219-1363) for the modes this slot uses (no DDR,
 * no HS400). The registers are written as sdr_set_field and sdr_clr_bits
 * write them, without reading them back.
 */
bool
MtkSdSetCardClockWithSource(const MTK_SD_HOST_IO *Io, uint32_t SourceHz,
                            uint32_t RequestedHz, uint32_t *ActualHz)
{
    const MTK_SD_DMA_IO *Host;
    uint32_t Mode = 0;
    uint32_t Divider;
    uint32_t Frequency;
    uint32_t Enabled;
    bool Stable;

    if (Io == NULL || !ValidRegisters(Io->Registers) || Io->SetSourceClock == NULL ||
        Io->DelayMicroseconds == NULL || ActualHz == NULL ||
        SourceHz == 0 || SourceHz > MTK_SD_MAX_SOURCE_HZ || RequestedHz > MTK_SD_MAX_HZ) {
        return false;
    }
    Host = Io->Registers;

    /* hz 0 (mtk-mmc.c:1230-1236): only the card clock stops. The source
     * keeps running, which the crash dump and hibernation path needs: it
     * programs MSDC1 without ACPI, so it can change the divider but cannot
     * open a gated source again. */
    if (RequestedHz == 0) {
        UpdateBits(Host, MSDC_CFG, MSDC_CFG_CARD_CLOCK, 0);
        *ActualHz = 0;
        return true;
    }
    /* Mode and divider (mtk-mmc.c:1276-1290). */
    if (RequestedHz >= SourceHz) {
        Mode = MSDC_CFG_CKMOD_NO_DIV;
        Divider = 0;
        Frequency = SourceHz;
    } else if (RequestedHz >= SourceHz / 2U) {
        Divider = 0;
        Frequency = SourceHz / 2U;
    } else {
        uint64_t Scale = 4ULL * (uint64_t)RequestedHz;
        uint64_t Div64 = ((uint64_t)SourceHz + Scale - 1ULL) / Scale;
        if (Div64 == 0 || Div64 > 0xfffU) {
            return false;
        }
        Divider = (uint32_t)Div64;
        Frequency = SourceHz / (4U * Divider);
    }

    /* No MSDC1 interrupt while the clock changes (mtk-mmc.c:1240-1241). */
    Enabled = Host->Read32(Host->Context, MSDC_INTEN);
    Host->Write32(Host->Context, MSDC_INTEN, 0);
    /* Card clock off (1291), source gated (1293, msdc_prepare_set_mclk gates
     * source_cg), HS400 clock mode off with the new mode and divider
     * (1245-1246, 1301-1303), source open again (1305), then the wait for
     * MSDC_CFG_CKSTB (1308). */
    UpdateBits(Host, MSDC_CFG, MSDC_CFG_CARD_CLOCK, 0);
    Stable = Io->SetSourceClock(Io->Context, false);
    if (Stable) {
        UpdateBits(Host, MSDC_CFG, MSDC_CFG_CLOCK_MASK, Mode | (Divider << 8));
        Stable = Io->SetSourceClock(Io->Context, true) &&
                 WaitRegister(Io, MSDC_CFG, MSDC_CFG_CLOCK_STABLE, MSDC_CFG_CLOCK_STABLE,
                              MTK_SD_CLOCK_STABLE_US, 1);
    }
    if (Stable) {
        /* Mainline mtk-sd.c sets MSDC_CFG_CKPDN here (964: the clock runs
         * freely, 1726-1727); the stock driver leaves it clear. */
        UpdateBits(Host, MSDC_CFG, MSDC_CFG_CARD_CLOCK, MSDC_CFG_CARD_CLOCK);
    }
    /* msdc_set_mclk sets the data timeout again here because the clock
     * changed (mtk-mmc.c:1318-1319). This driver computes it for every data
     * request from the clock then running (MtkSdSetDataTimeout), so a clock
     * change leaves the field alone. Then the interrupts come back (1320). */
    Host->Write32(Host->Context, MSDC_INTEN, Enabled);
    if (!Stable) {
        return false;
    }
    *ActualHz = Frequency;
    return true;
}

/*
 * msdc_timeout_cal and msdc_set_timeout (mtk-mmc.c:966-1006). SDC_CFG_DTOC
 * counts units of 2^20 card clock cycles and holds the unit count less one;
 * a DDR clock mode (CKMOD 2 or 3) takes twice the units. Like sdr_set_field,
 * the field is written without reading it back.
 */
bool
MtkSdSetDataTimeout(const MTK_SD_HOST_IO *Io, uint32_t CardHz, uint64_t Nanoseconds, uint64_t Clocks)
{
    return MtkSdApplyTimeout(Io, CardHz, Nanoseconds, Clocks, NULL);
}

bool
MtkSdApplyTimeout(const MTK_SD_HOST_IO *Io, uint32_t CardHz, uint64_t Nanoseconds,
                  uint64_t Clocks, MTK_SD_TIMEOUT_CACHE *Cache)
{
    const MTK_SD_DMA_IO *Host;
    uint64_t Timeout = 0;

    if (Io == NULL || !ValidRegisters(Io->Registers) || CardHz > MTK_SD_MAX_SOURCE_HZ) {
        return false;
    }
    Host = Io->Registers;
    if (CardHz != 0) {
        const uint32_t Config = Host->Read32(Host->Context, MSDC_CFG);
        /* Cache arithmetic only. CKMOD and DTOC can change across reset or tuning. */
        if (Cache && Cache->CardHz == CardHz && Cache->Nanoseconds == Nanoseconds && Cache->Clocks == Clocks) {
            Timeout = Cache->Units;
        } else {
            const uint64_t ClockNs = 1000000000ULL / CardHz;
            Timeout = (Nanoseconds + ClockNs - 1U) / ClockNs + Clocks;
            Timeout = (Timeout + (1U << 20) - 1U) >> 20;
            if (Cache) {
                *Cache = (MTK_SD_TIMEOUT_CACHE){Nanoseconds, Clocks, Timeout, CardHz};
            }
        }
        if (((Config >> MSDC_CFG_CKMOD_SHIFT) & MSDC_CFG_CKMOD_MASK) >= 2U) {
            Timeout *= 2U;
        }
        Timeout = Timeout > 1U ? Timeout - 1U : 0;
    }
    const uint32_t Current = Host->Read32(Host->Context, SDC_CFG);
    const uint32_t Field = (uint32_t)(Timeout > 255U ? 255U : Timeout) << 24;
    if ((Current & SDC_CFG_TIMEOUT_MASK) != Field) {
        Host->Write32(Host->Context, SDC_CFG, (Current & ~SDC_CFG_TIMEOUT_MASK) | Field);
    }
    return true;
}

bool
MtkSdSetCardClock(const MTK_SD_HOST_IO *Io, uint32_t RequestedHz, uint32_t *ActualHz)
{
    return MtkSdSetCardClockWithSource(Io, MTK_SD_SOURCE_HZ, RequestedHz, ActualHz);
}

/* msdc_set_buswidth (mtk-mmc.c:2186-2207): the width field of SDC_CFG is
 * written with no wait before it and no read after it. */
bool
MtkSdSetBusWidth(const MTK_SD_HOST_IO *Io, uint32_t Width)
{
    if (Io == NULL || !ValidRegisters(Io->Registers) || (Width != 1U && Width != 4U)) {
        return false;
    }
    UpdateBits(Io->Registers, SDC_CFG, SDC_CFG_WIDTH_MASK, Width == 4U ? (1U << 16) : 0);
    return true;
}

/*
 * msdc_tune_together's edge selection for a host with async_fifo
 * (mtk-mmc.c:3233-3249) and msdc_set_cmd_delay, msdc_set_data_delay
 * (2890-2936). EMMC_TOP is written whole, as SDTC writes it: enhanced RX, one
 * delay cell of 32 steps and a second one behind it for the upper half.
 */
void
MtkSdSetSampling(const MTK_SD_HOST_IO *Io, bool Falling, uint32_t Delay)
{
    const MTK_SD_DMA_IO *Host = Io->Registers;

    UpdateBits(Host, MSDC_IOCON, MSDC_IOCON_RSPL, Falling ? MSDC_IOCON_RSPL : 0);
    UpdateBits(Host, MSDC_PATCH_BIT0, MSDC_PB0_RD_DAT_SEL, Falling ? MSDC_PB0_RD_DAT_SEL : 0);
    UpdateBits(Host, MSDC_PATCH_BIT2, MSDC_PB2_CFGCRCSTSEDGE, Falling ? MSDC_PB2_CFGCRCSTSEDGE : 0);
    if (Io->WriteTop != NULL) {
        const uint32_t First = Delay < 32U ? Delay : 31U;
        const uint32_t Second = Delay < 32U ? 0 : Delay - 32U;

        Io->WriteTop(Io->Context, EMMC_TOP_CONTROL,
                     TOP_RX_ENH | TOP_DAT_DELAY_SEL | (First << 7) |
                     (Delay < 32U ? 0 : TOP_DAT_DELAY2_SEL | (Second << 2)));
        Io->WriteTop(Io->Context, EMMC_TOP_CMD,
                     TOP_CMD_DELAY_SEL | (First << 5) | (Delay < 32U ? 0 : TOP_CMD_DELAY2_SEL | Second));
    }
}

/* get_best_delay (mtk-mmc.c:2850-2888) with full_scan 0. */
MTK_SD_WINDOW
MtkSdBestWindow(uint64_t Pass)
{
    MTK_SD_WINDOW Best = {0};
    uint32_t Start = 0;

    while (Start < MTK_SD_DELAYS) {
        uint32_t Length = 0;

        while (Start + Length < MTK_SD_DELAYS && ((Pass >> (Start + Length)) & 1U) != 0) {
            Length++;
        }
        if (Best.Length < Length) {
            Best.Start = Start;
            Best.Length = Length;
        }
        if (Length >= 12U && Best.Start < 4U) {
            break;
        }
        Start += Length != 0 ? Length : 1U;
    }
    Best.Delay = Best.Start == 0 ? Best.Length / 3U : Best.Start + Best.Length / 2U;
    return Best;
}

bool
MtkSdWindowIsWide(const MTK_SD_WINDOW *Window)
{
    return Window->Length >= 12U || (Window->Start == 0 && Window->Length >= 4U);
}
