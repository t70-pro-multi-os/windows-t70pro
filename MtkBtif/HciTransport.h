// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_BT_HCI_TRANSPORT_H
#define MTK_BT_HCI_TRANSPORT_H

#include <ntddk.h>
#include <bthxddi.h>
#include <Library/MtkBtifCore.h>
#include <Library/MtkStpFull.h>

#define MTK_BT_STP_CHANNEL 0U
#define MTK_BT_MAX_ACL_BYTES (MTK_STP_TX_MAX-1U)
#define MTK_BT_QUEUE_BYTES 16384U  // MTKSTP_BUFFER_SIZE, stp_core.h:106

// A ring of whole HCI packets, each without its H4 byte.
typedef struct {
    ULONG Head, Bytes, Count;
    UCHAR Data[MTK_BT_QUEUE_BYTES];
} MTK_BT_HCI_QUEUE;

typedef struct {
    MTK_STP_FULL_LINK *Link;
    MTK_BTIF_CORE *Btif;
    ULONG Epoch;
    ULONGLONG NowMs;
    BOOLEAN Faulted;
    USHORT Used, Expected;
    UCHAR Receive[MTK_STP_TX_MAX], Transmit[MTK_STP_TX_MAX];
    MTK_BT_HCI_QUEUE Events, Acl;
} MTK_BT_HCI_TRANSPORT;

// The transport owner starts with zero-initialized storage and serializes all
// calls with STP. Open binds the post-WMT full-mode stream and a running BTIF
// owner. The caller refreshes NowMs from a monotonic clock before each transmit
// and full-link service. Close discards local packets and revokes the epoch.
NTSTATUS MtkBtHciOpen(MTK_BT_HCI_TRANSPORT *Hci, MTK_STP_FULL_LINK *Link,
                          MTK_BTIF_CORE *Btif, PULONG Epoch);
NTSTATUS MtkBtHciClose(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch);

// Split/coalesced H4 bytes arrive in validated channel-zero STP frames. As in
// stock, the link never waits for a reader: a packet is dropped when its queue
// has no room (stp_process_packet, stp_core.c:1364-1418, has sent the ACK by
// then), here as a whole, so that the H4 stream stays in step.
NTSTATUS MtkBtHciReceive(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch,
                        const MTK_STP_FRAME *Frame);

// BT_open and BT_close empty the queue (mtk_wcn_stp_register_event_cb,
// stp_exp.c:226): a new reader gets nothing of the one before it.
VOID MtkBtHciFlush(MTK_BT_HCI_TRANSPORT *Hci);

// Buffers must be kernel-accessible and must not alias transport state.
// The caller owns WDF request lifetime, cancellation and power admission.
// Empty/short reads preserve the queue. The IOCTL counts exclude the H4 byte.
// A write ends when STP took its frame. STATUS_DEVICE_BUSY accepts nothing:
// the frame before it still waits for its ACK, or the FIFO is full.
NTSTATUS MtkBtHciRead(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch, UCHAR Type,
                     PBTHX_HCI_READ_WRITE_CONTEXT Output, SIZE_T OutputBytes,
                     SIZE_T *Returned);
NTSTATUS MtkBtHciWrite(MTK_BT_HCI_TRANSPORT *Hci, ULONG Epoch,
                      const BTHX_HCI_READ_WRITE_CONTEXT *Input, SIZE_T InputBytes,
                      PULONG Written);

// Answer the BTHX requests that need no session: the version and the
// capabilities. STATUS_PENDING is a well-formed HCI read or write, which waits
// for the session in its queue: MSDN lists no transport error for either.
NTSTATUS MtkBtBthxRequest(ULONG Code, const void *Input, SIZE_T InputBytes,
                         void *Output, SIZE_T OutputBytes, SIZE_T *Returned);

#endif
