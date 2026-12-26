/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WWAN_SIM_MUX_H
#define MTK_WWAN_SIM_MUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SIM_MUX_N1 512U
#define SIM_MUX_FRAME_BYTES (SIM_MUX_N1 + 7U)

/* One per UART2, serialized by ControlLock. Set all callbacks (or NULL for
 * Urc) before Start. Only the receiver callbacks may reenter the mux.
 * Write must copy the entire buffer before returning true, or enqueue
 * nothing and return false. Receive and Urc may call SimMuxWrite immediately.
 * Callback buffers are borrowed only for the duration of the call. */
typedef struct {
    void *Context;
    bool (*Write)(void *, const uint8_t *, size_t);
    void (*Receive)(void *, unsigned slot, const uint8_t *, size_t);
    void (*Urc)(void *, unsigned slot, const uint8_t *, size_t); /* optional */

    /* Private transport state. No dynamic buffers or process-wide state. */
    uint64_t Due, FrameDue;
    unsigned Phase, Opened, Attempts, Paused;
    bool ReadySeen, Posted, FlowOff, InFrame, Overflow, SkipLf;
    size_t Used, Need;
    uint8_t Rx[SIM_MUX_FRAME_BYTES];
    uint8_t Tx[SIM_MUX_FRAME_BYTES];
} SIM_MUX;

/* Start exactly once after a fresh modem boot, never as in-band recovery.
 * Feed accepts just the UART2 payload. All times are absolute milliseconds. */
void SimMuxStart(SIM_MUX *m, uint64_t now);
void SimMuxFeed(SIM_MUX *m, const uint8_t *data, size_t length, uint64_t now);
void SimMuxTick(SIM_MUX *m, uint64_t now);
bool SimMuxWrite(SIM_MUX *m, unsigned slot, const uint8_t *data, size_t length);
uint64_t SimMuxDeadline(const SIM_MUX *m); /* UINT64_MAX when idle */
unsigned SimMuxSlots(const SIM_MUX *m); /* 0 unavailable, 1 raw SIM1, 2 multiplexed */
bool SimMuxFailed(const SIM_MUX *m); /* stop the session, do not try raw AT */

#endif
