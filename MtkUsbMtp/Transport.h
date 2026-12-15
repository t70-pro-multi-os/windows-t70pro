/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <windows.h>
#include <usbfnbase.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MTK_USBFN_PORT MTK_USBFN_PORT;

/*
 * All status returns are Win32 error codes. Open uses the service's USBFN
 * InterfaceGUID and requires one present instance. StopEvent is a caller-owned
 * manual-reset event. Signal it to stop, join I/O callers, then Close.
 */
DWORD MtkMtpTransportOpen(const GUID *InterfaceGuid, HANDLE StopEvent,
                          MTK_USBFN_PORT **Transport);
DWORD MtkMtpTransportActivate(MTK_USBFN_PORT *Transport);
void MtkMtpTransportClose(MTK_USBFN_PORT *Transport);

/*
 * One bus-event caller owns EP0 and handles each SETUP before waiting again.
 * Bulk and interrupt transfers may run on other threads after Configured.
 * On reset, detach, or unconfigure, discard old protocol state.
 * On bus teardown or handle removal, stop and close the port before reopening.
 * A stop or per-call cancel returns ERROR_OPERATION_ABORTED.
 */
DWORD MtkMtpTransportWaitEvent(MTK_USBFN_PORT *Transport, USBFN_NOTIFICATION *Notification);

/* One outstanding operation per endpoint. A successful read can be short
 * or zero. A write succeeds only after the entire buffer completes. AppendZlp
 * terminates a nonempty, packet-aligned write at the active bus speed. A
 * zero-length write itself sends one ZLP. CancelEvent is optional and borrowed
 * for the call. The controller can disconnect to retire a canceled transfer. */
DWORD MtkMtpTransportReadBulk(MTK_USBFN_PORT *Transport, void *Buffer,
                              DWORD Capacity, DWORD *Actual, HANDLE CancelEvent);
DWORD MtkMtpTransportWriteBulk(MTK_USBFN_PORT *Transport, const void *Buffer,
                               DWORD Length, BOOL AppendZlp, HANDLE CancelEvent);
DWORD MtkMtpTransportWriteInterrupt(MTK_USBFN_PORT *Transport, const void *Buffer,
                                    DWORD Length, HANDLE CancelEvent);

/* Data-stage operations use the last class/interface SETUP returned by
 * WaitEvent. Complete a successful class request with ControlStatus, or
 * reject it with ControlStall. */
DWORD MtkMtpTransportControlIn(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup,
                               const void *Buffer, USHORT Length);
DWORD MtkMtpTransportControlOut(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup,
                                void *Buffer, USHORT Capacity, USHORT *Actual);
DWORD MtkMtpTransportControlStatus(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup);
DWORD MtkMtpTransportControlStall(MTK_USBFN_PORT *Transport, const USB_DEFAULT_PIPE_SETUP_PACKET *Setup);

#ifdef __cplusplus
}
#endif
