// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SD_HOST_H
#define MTK_SD_HOST_H

#include "SdDma.h"

#define MTK_SD_SOURCE_HZ 26000000U
#define MTK_SD_MAX_SOURCE_HZ 200000000U
#define MTK_SD_INITIAL_HZ 400000U
/* Stock max-frequency (/soc/mmc@11240000). SDR104 allows 208 MHz. */
#define MTK_SD_MAX_HZ 200000000U
/* Up to here msdc_set_mclk samples with the reset defaults, above it with the
 * tuned delays (mtk-mmc.c:1326-1350). */
#define MTK_SD_TUNED_HZ 52000000U
/* mmc core mmc_set_data_timeout (drivers/mmc/core/core.c:692-715): an SD
 * card's data timeout is at most 3 s for a write and 100 ms for a read, and
 * SDHC and SDXC cards always use these values. */
#define MTK_SD_WRITE_TIMEOUT_NS 3000000000ULL
#define MTK_SD_READ_TIMEOUT_NS 100000000ULL

typedef struct {
    const MTK_SD_DMA_IO *Registers;
    void *Context;
    bool (*SetSourceClock)(void *Context, bool Enabled);
    bool (*ConfigurePadSampling)(void *Context);
    void (*DelayMicroseconds)(void *Context, uint32_t Microseconds);
    /* EMMC_TOP, the block with the sampling delays; NULL: not reachable. */
    void (*WriteTop)(void *Context, uint32_t Offset, uint32_t Value);
} MTK_SD_HOST_IO;

/*
 * The caller serializes commands, IRQs and clock changes and owns the card
 * power. HCLK and the source must be available for reset; reset stops DMA
 * as Linux does. Reset starts the controller in one-bit mode with no card clock
 * or interrupts.
 */
bool MtkSdResetHost(const MTK_SD_HOST_IO *Io);
/* msdc_reset_hw: stops DMA, resets the core and the FIFO and acknowledges
 * the pending interrupts. Clock, bus width, timing and pad setup survive it.
 * False when a bit did not clear in time or MSDC1 does not answer. */
bool MtkSdResetHw(const MTK_SD_HOST_IO *Io);
typedef struct {
    uint32_t Step;
    uint64_t DeadlineUs;
} MTK_SD_RESET;

typedef enum {
    MtkSdResetPending,
    MtkSdResetComplete,
    MtkSdResetFailed
} MTK_SD_RESET_RESULT;

/* Advance a zero-initialized reset without stalling. Call again with the
 * same state after a pending result. *FailedStep is zero unless it failed. */
MTK_SD_RESET_RESULT MtkSdAdvanceReset(const MTK_SD_HOST_IO *Io, MTK_SD_RESET *Reset,
                                     uint64_t NowUs, uint32_t *FailedStep);
/* As MtkSdResetHost; *Step names the failed step (0 on success). */
bool MtkSdResetHostStep(const MTK_SD_HOST_IO *Io, uint32_t *Step);
bool MtkSdSetCardClockWithSource(const MTK_SD_HOST_IO *Io, uint32_t SourceHz, uint32_t RequestedHz, uint32_t *ActualHz);
bool MtkSdSetCardClock(const MTK_SD_HOST_IO *Io, uint32_t RequestedHz, uint32_t *ActualHz);
bool MtkSdSetBusWidth(const MTK_SD_HOST_IO *Io, uint32_t Width);
/* msdc_set_timeout: the data timeout of the data request about to be issued,
 * for the card clock (CardHz) it will run at. */
typedef struct {
    uint64_t Nanoseconds, Clocks, Units;
    uint32_t CardHz;
} MTK_SD_TIMEOUT_CACHE;
bool MtkSdApplyTimeout(const MTK_SD_HOST_IO *Io, uint32_t CardHz, uint64_t Nanoseconds,
                  uint64_t Clocks, MTK_SD_TIMEOUT_CACHE *Cache);
bool MtkSdSetDataTimeout(const MTK_SD_HOST_IO *Io, uint32_t CardHz, uint64_t Nanoseconds, uint64_t Clocks);

/* Sample command and data at Delay (0 to 63) on the rising or falling clock
 * edge. Rising with delay 0 is the reset default. The clocks must be open. */
#define MTK_SD_DELAYS 64U
void MtkSdSetSampling(const MTK_SD_HOST_IO *Io, bool Falling, uint32_t Delay);

/* get_best_delay: the longest run of delays that passed (bit n: delay n), the
 * first one of equal runs, and the delay to use in it. Length 0: none passed. */
typedef struct {
    uint32_t Start;
    uint32_t Length;
    uint32_t Delay;
} MTK_SD_WINDOW;
MTK_SD_WINDOW MtkSdBestWindow(uint64_t Pass);
/* msdc_tune_together: wide enough that the falling edge is not tried. */
bool MtkSdWindowIsWide(const MTK_SD_WINDOW *Window);

#endif
