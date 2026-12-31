/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WWAN_SIM_MUX_H
#define MTK_WWAN_SIM_MUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SIM_MUX_N1 512U
#define SIM_MUX_FRAME_BYTES (SIM_MUX_N1 + 7U)
#define SIM_MUX_RAW_TAIL_BYTES 32U

enum {
    SimMuxFailNone = 0,
    SimMuxFailCallbacks = 1,
    SimMuxFailWriteSplit = 2,
    SimMuxFailUnexpectedReady = 3,
    SimMuxFailErrorAfterCommit = 4,
    SimMuxFailFlagBeforeCommit = 5,
    SimMuxFailControlWrite = 6,
    SimMuxFailControlCld = 7,
    SimMuxFailDm = 8,
    SimMuxFailDisc = 9,
    SimMuxFailEnterTimeout = 10,
    SimMuxFailOpenTimeout = 11
};

/* Transport-only CMUX negotiation snapshot (boot handshake bytes only; never
 * populated after MuxDual or MuxRaw starts). */
typedef struct {
    uint32_t Phase;
    uint32_t Opened;
    uint32_t Attempts;
    uint32_t ReadySeen;
    uint32_t FailReason;
    uint32_t RxFrames;
    uint32_t TxFrames;
    uint32_t UaSeen;
    uint32_t LastRxAddr;
    uint32_t LastRxCtrl;
    uint32_t LastRxLen;
    uint32_t RawBytes;
    uint8_t RawTail[SIM_MUX_RAW_TAIL_BYTES];
} SIM_MUX_DIAG;

/* Runtime recovery for the four non-control DLCIs. Due is zero while
 * connected and UINT64_MAX when waiting for the peer after N2 retries. */
typedef struct {
    uint64_t Due;
    unsigned Attempts, LocalRetries;
    bool Posted, AckPending;
} SIM_MUX_REOPEN;

/* One per UART2, serialized by ControlLock. Set all callbacks (or NULL for
 * Urc or LinkChanged) before Start. Only receive callbacks may reenter the mux.
 * Write must copy the entire buffer before returning true, or enqueue
 * nothing and return false. Receive and Urc may call SimMuxWrite immediately.
 * Callback buffers are borrowed only for the duration of the call. */
typedef struct {
    void *Context;
    bool (*Write)(void *, const uint8_t *, size_t);
    void (*Receive)(void *, unsigned slot, const uint8_t *, size_t);
    void (*Urc)(void *, unsigned slot, const uint8_t *, size_t); /* optional */
    void (*LinkChanged)(void *, unsigned slot, bool online); /* optional, observe only */

    /* Private transport state. No dynamic buffers or process-wide state. */
    uint64_t Due, FrameDue, ReadyDeadline;
    SIM_MUX_REOPEN Reopen[4]; /* event and command per slot, in Channels order */
    unsigned Phase, Opened, Attempts, Paused;
    bool ReadySeen, Posted, FlowOff, InFrame, Overflow, SkipLf, EarlyProbe;
    size_t Used, Need;
    SIM_MUX_DIAG Diag;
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
void SimMuxGetDiag(const SIM_MUX *m, SIM_MUX_DIAG *out);

#endif
