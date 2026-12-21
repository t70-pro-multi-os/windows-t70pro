// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SD_HOST_H
#define MTK_SD_HOST_H

#include "SdDma.h"

#define MTK_SD_SOURCE_HZ 26000000U
#define MTK_SD_MAX_SOURCE_HZ 200000000U
#define MTK_SD_INITIAL_HZ 400000U
#define MTK_SD_MAX_HZ 50000000U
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
} MTK_SD_HOST_IO;

typedef struct {
    uint32_t Config;
    uint32_t Timing[7];
} MTK_SD_HOST_STATE;

/*
 * The caller serializes commands, IRQs and clock changes and owns the card
 * power. HCLK and the source must be available for reset; reset stops DMA
 * as Linux does. Reset starts the controller in one-bit mode with no card clock
 * or interrupts. Clock changes use the board's isolated 26 MHz source.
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
bool MtkSdSetDataTimeout(const MTK_SD_HOST_IO *Io, uint32_t CardHz, uint64_t Nanoseconds, uint64_t Clocks);

/* With board power and HCLK retained, stop and restore the card clock.
 * These functions use MMIO only and require an idle command and DMA engine. */
bool MtkSdSaveHostState(const MTK_SD_HOST_IO *Io, bool ClockRunning, MTK_SD_HOST_STATE *State);
bool MtkSdRestoreHostState(const MTK_SD_HOST_IO *Io, const MTK_SD_HOST_STATE *State);

#endif
