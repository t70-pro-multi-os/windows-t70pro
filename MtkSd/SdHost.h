// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SD_HOST_H
#define MTK_SD_HOST_H

#include "SdDma.h"

#define MTK_SD_SOURCE_HZ 26000000U
#define MTK_SD_MAX_SOURCE_HZ 200000000U
#define MTK_SD_INITIAL_HZ 400000U
#define MTK_SD_MAX_HZ 50000000U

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
/* As MtkSdResetHost; *Step names the failed step (0 on success). */
bool MtkSdResetHostStep(const MTK_SD_HOST_IO *Io, uint32_t *Step);
bool MtkSdSetCardClockWithSource(const MTK_SD_HOST_IO *Io, uint32_t SourceHz, uint32_t RequestedHz, uint32_t *ActualHz);
bool MtkSdSetCardClock(const MTK_SD_HOST_IO *Io, uint32_t RequestedHz, uint32_t *ActualHz);
bool MtkSdSetBusWidth(const MTK_SD_HOST_IO *Io, uint32_t Width);

/* With board power and HCLK retained, stop and restore the card clock.
 * These functions use MMIO only and require an idle command and DMA engine. */
bool MtkSdSaveHostState(const MTK_SD_HOST_IO *Io, bool ClockRunning, MTK_SD_HOST_STATE *State);
bool MtkSdRestoreHostState(const MTK_SD_HOST_IO *Io, const MTK_SD_HOST_STATE *State);

#endif
