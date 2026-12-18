// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_GNSS_LOWER_H
#define MTK_GNSS_LOWER_H
/*
 * Client of the CONN radio channel (MtkConnRadioIo.h,
 * Platforms/Teclast/t70proPkg/Docs/CONN-RADIO-CLIENT-INTERFACE.md) and the
 * MNL_HOST_LOWER implementation on top of it.
 *
 * - Every request goes to the local I/O target opened by file, so the
 *   supplier binds sessions to this driver's own file object.
 * - Every wait is bounded: synchronous requests carry a WDF timeout a
 *   little above the supplier deadline. READ pends at the supplier, so it
 *   is sent in slices of at most GN_LOWER_READ_SLICE_MS; WDF cancels the
 *   slice when its timeout expires, and the read loop stops when the
 *   caller's timeout (capped at GN_LOWER_READ_MAX_MS) passed, when the
 *   target closes or when GnLowerAbortReads was called.
 * - Writes are split at the MaxWrite the supplier reported and retried
 *   with bounded backoff while the supplier reports no STP window.
 * - A CLOSE only names the session this client opened. Do not reuse a
 *   closing handle for I/O. Keep it for retry after an ambiguous result,
 *   and do not send OPEN before the prior session has been resolved.
 *   Confirmed release, stale handle, or terminal loss clears only the
 *   matching session. Closing the target drops all local handles.
 * - Reset: STATUS_CONNECTION_RESET, STATUS_INVALID_HANDLE or, for data
 *   I/O, STATUS_DATA_OVERRUN (an exhausted receive buffer fails the channel
 *   until CLOSE and OPEN), and the RESET_START, RESET_FAIL and STOPPING
 *   events, set
 *   ResetObserved and mark held sessions broken. The channel is usable
 *   again when RESET_END arrives or QUERY_INFO reports READY. Functions is
 *   recorded only from a READY reply. One WAIT_EVENT is kept pending while
 *   the target is open.
 * - L5 is used only when QUERY_INFO offers function 6; a failed OPEN(6)
 *   sets L5OpenFailed. The engine then runs L1, and the provider builds
 *   later engines for L1 only.
 *   Function 6 is the wire value for L5 everywhere in this interface.
 * - Before the first transport attach the supplier reports generation 0,
 *   RESETTING and no functions, and a file opened later is not sent the
 *   RESET_END of that attach: the provider reads QUERY_INFO right after
 *   opening the target and uses events only for later changes.
 */
#include <MtkConnRadioIo.h>
#include "MnlHost.h"

#define GN_LOWER_L1 0U
#define GN_LOWER_L5 1U
#define GN_LOWER_QUERY_TIMEOUT_MS 500U
#define GN_LOWER_MARGIN_MS 1000U
#define GN_LOWER_READ_SLICE_MS 500U
#define GN_LOWER_READ_MIN_MS 10U
#define GN_LOWER_READ_MAX_MS 30000U
#define GN_LOWER_WRITE_MAX_WAIT_MS 10000U
#define GN_LOWER_BACKOFF_MAX_MS 32U
#define GN_LOWER_EVENT_FAILURES_MAX 8U

/* GN_LOWER.ResetPhase */
#define GN_RESET_NONE 0U
#define GN_RESET_STARTED 1U
#define GN_RESET_FAILED 2U
#define GN_RESET_STOPPING 3U

typedef struct {
  MTK_RADIO_HANDLE Handle;     /* Session != 0 while open */
  ULONG MaxWrite, MaxRead;
  BOOLEAN Open, Broken;
} GN_LOWER_FUNCTION;

typedef struct {
  ULONG Queries, QueryFailures, Opens, OpenFailures, Closes, CloseStale, CloseFailures;
  ULONG Writes, WriteChunks, WriteBusy, WriteTimeouts, WriteFailures;
  ULONG Reads, ReadSlices, ReadTimeouts, ReadFailures;
  ULONG ConnectionResets, InvalidHandles, Events, EventGaps, EventFailures;
  ULONG McuCommands, McuFailures, Other;
  LONG LastWmtStatus;
  NTSTATUS LastStatus;
  ULONG LastIoctl, Overruns;
  ULONGLONG BytesWritten[2], BytesRead[2];
} GN_LOWER_STATS;
C_ASSERT(sizeof(GN_LOWER_STATS)==144);

typedef VOID GN_LOWER_NOTIFY(PVOID Context);

typedef struct {
  WDFDEVICE Device;
  WDFIOTARGET Target;
  WDFSPINLOCK Lock;
  WDFREQUEST EventRequest;
  WDFMEMORY EventIn, EventOut;
  ULONG EventInSize;
  MTK_RADIO_EVENT EventBuffer;
  BOOLEAN TargetOpen, Closing, EventArmed, WatcherDead, AbortReads, ResetObserved, L5OpenFailed;
  ULONG State, Functions, MaxWrite, MaxRead, ResetPhase, EventFailuresInRow, LastEvent;
  ULONGLONG Generation, EventSequence;
  MTK_RADIO_INFO Info;
  GN_LOWER_FUNCTION Fn[2];
  GN_LOWER_STATS Stats;
  GN_LOWER_NOTIFY *Notify;
  PVOID NotifyContext;
} GN_LOWER;

/* Snapshot for decisions and the diagnostic record. */
typedef struct {
  ULONG State, Functions, ResetPhase, MaxWrite, MaxRead, Flags, LastEvent;
  ULONG Session[2];
  ULONGLONG Generation, EventSequence;
} GN_LOWER_VIEW;
#define GN_LOWER_TARGET_OPEN 0x01U
#define GN_LOWER_L1_OPEN 0x02U
#define GN_LOWER_L5_OPEN 0x04U
#define GN_LOWER_RESET_OBSERVED 0x08U
#define GN_LOWER_EVENT_ARMED 0x10U
#define GN_LOWER_WATCHER_DEAD 0x20U
#define GN_LOWER_L5_OFFERED 0x40U
#define GN_LOWER_L5_OPEN_FAILED 0x80U
#define GN_LOWER_ABORT_READS 0x100U

NTSTATUS GnLowerCreate(GN_LOWER *L,WDFDEVICE Device,GN_LOWER_NOTIFY *Notify,PVOID Context);
NTSTATUS GnLowerOpenTarget(GN_LOWER *L);
VOID GnLowerCloseTarget(GN_LOWER *L);
/* QUERY_INFO; validates and records state, functions, limits, generation. */
NTSTATUS GnLowerQuery(GN_LOWER *L,MTK_RADIO_INFO *Info);
/* Closes every function this client holds (recovery and shutdown). */
VOID GnLowerCloseAll(GN_LOWER *L);
VOID GnLowerAbortReads(GN_LOWER *L,BOOLEAN Abort);
/* TRUE when READY and no reset/stop is in progress. */
BOOLEAN GnLowerUsable(GN_LOWER *L);
/* Re-arms WAIT_EVENT when none is pending on an open target. */
VOID GnLowerRevive(GN_LOWER *L);
/* TRUE while a WAIT_EVENT is pending. */
BOOLEAN GnLowerWatching(GN_LOWER *L);
/* Returns and clears ResetObserved. */
BOOLEAN GnLowerTakeReset(GN_LOWER *L);
VOID GnLowerClearL5Failure(GN_LOWER *L);
VOID GnLowerView(GN_LOWER *L,GN_LOWER_VIEW *View);
/* TRIGGER_ASSERT on an open session; STATUS_INVALID_DEVICE_STATE when none is open. */
NTSTATUS GnLowerTriggerAssert(GN_LOWER *L);
VOID GnLowerFill(GN_LOWER *L,MNL_HOST_LOWER *Lower);
#endif
