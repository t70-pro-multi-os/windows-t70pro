/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CONN_RADIO_CHANNELS_H
#define MTK_CONN_RADIO_CHANNELS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <Library/MtkStpCore.h>

#define MTK_CONN_RADIO_FM 1U
#define MTK_CONN_RADIO_GPS 2U
#define MTK_CONN_RADIO_GPS_L5 6U
#define MTK_CONN_RADIO_COUNT 3U
#define MTK_CONN_RADIO_RX_BYTES 16384U

typedef enum {
    MtkRadioOk,
    MtkRadioPending,
    MtkRadioBusy,
    MtkRadioSharingViolation,
    MtkRadioInvalid,
    MtkRadioInvalidHandle,
    MtkRadioNotReady,
    MtkRadioReset,
    MtkRadioOverrun,
    MtkRadioRejected,
    MtkRadioExhausted
} MTK_RADIO_RESULT;

typedef struct {
    uint32_t Function, Session;
    uint64_t Generation;
} MTK_CONN_RADIO_HANDLE;

typedef enum { MtkRadioFunctionOn, MtkRadioFunctionOff, MtkRadioData } MTK_RADIO_OPERATION;

typedef struct {
    uint64_t Ticket;
    unsigned Function;
    MTK_RADIO_OPERATION Operation;
    const uint8_t *Data;
    size_t Bytes;
} MTK_RADIO_TX_VIEW;

typedef enum { MtkRadioFree, MtkRadioOpening, MtkRadioOpen, MtkRadioClosing } MTK_RADIO_PHASE;
typedef enum { MtkRadioIdle, MtkRadioQueued, MtkRadioPosted, MtkRadioDone } MTK_RADIO_JOB_STATE;

typedef struct {
    const void *File;
    MTK_CONN_RADIO_HANDLE Handle;
    MTK_RADIO_PHASE Phase;
    MTK_RADIO_JOB_STATE Job;
    MTK_RADIO_OPERATION Operation;
    uint64_t Ticket;
    MTK_RADIO_RESULT Result;
    size_t RxRead, RxCount;
    bool Overrun;
    size_t TxBytes;
    uint8_t Rx[MTK_CONN_RADIO_RX_BYTES];
    uint8_t Tx[MTK_STP_TX_MAX];
} MTK_RADIO_CHANNEL;

typedef struct {
    uint64_t Generation, LastTicket, ControlTicket;
    uint32_t LastSession, Supported;
    unsigned NextLane;
    bool Online, NeedsReset;
    MTK_RADIO_CHANNEL Lanes[MTK_CONN_RADIO_COUNT];
} MTK_CONN_RADIO_CHANNELS;

/* Zero-initialize once per parent. Serialize every call with the CONN owner
 * lock. The caller prepares per-function board power/pins before opening
 * and retains them until firmware-off or a proven hardware stop. */
MTK_RADIO_RESULT MtkRadioStart(MTK_CONN_RADIO_CHANNELS *Bus, uint32_t Supported);
void MtkRadioStop(MTK_CONN_RADIO_CHANNELS *Bus);

MTK_RADIO_RESULT MtkRadioBeginOpen(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                  unsigned Function, MTK_CONN_RADIO_HANDLE *Handle,
                                  uint64_t *Ticket);
MTK_RADIO_RESULT MtkRadioBeginClose(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                   const MTK_CONN_RADIO_HANDLE *Handle, uint64_t *Ticket);
MTK_RADIO_RESULT MtkRadioBeginWrite(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                   const MTK_CONN_RADIO_HANDLE *Handle,
                                   const void *Data, size_t Bytes, uint64_t *Ticket);
MTK_RADIO_RESULT MtkRadioGetResult(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                  const MTK_CONN_RADIO_HANDLE *Handle, uint64_t Ticket);
/* A queued operation can be withdrawn. For a posted WMT operation the
 * controller state is uncertain: stop the radio epoch and wait for recovery. */
MTK_RADIO_RESULT MtkRadioCancel(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                               const MTK_CONN_RADIO_HANDLE *Handle, uint64_t Ticket);

/* These calls run under the same lock as the owning BTIF Access callback.
 * The view is borrowed until that callback returns. Post only after the
 * full-mode link accepts it. Data completion means accepted by STP. */
bool MtkRadioNextTx(MTK_CONN_RADIO_CHANNELS *Bus, MTK_RADIO_TX_VIEW *View);
bool MtkRadioTxPosted(MTK_CONN_RADIO_CHANNELS *Bus, uint64_t Ticket);
bool MtkRadioControlReply(MTK_CONN_RADIO_CHANNELS *Bus, uint64_t Ticket, bool Accepted);
void MtkRadioReceive(MTK_CONN_RADIO_CHANNELS *Bus, unsigned Function,
                     const uint8_t *Data, size_t Bytes);
MTK_RADIO_RESULT MtkRadioSessionStatus(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                      const MTK_CONN_RADIO_HANDLE *Handle);
MTK_RADIO_RESULT MtkRadioReadReady(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                  const MTK_CONN_RADIO_HANDLE *Handle);
MTK_RADIO_RESULT MtkRadioRead(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                             const MTK_CONN_RADIO_HANDLE *Handle,
                             void *Output, size_t Capacity, size_t *Bytes);

#endif
