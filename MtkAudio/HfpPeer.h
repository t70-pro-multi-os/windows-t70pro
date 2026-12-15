// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_HFP_PEER_H
#define MTK_HFP_PEER_H

#include <ntddk.h>

struct MTK_HFP_PEER_CONNECTION_WATCH;
using MTK_HFP_PEER_CONNECTION_CALLBACK = VOID (*)(PVOID Context, NTSTATUS Status, BOOLEAN Connected);

// Zero-initialize before use. Serialize all calls and borrowed field access
// at PASSIVE_LEVEL. Keep this object alive until Close returns.
struct MTK_HFP_PEER {
    PDEVICE_OBJECT DeviceObject; // valid under FileObject's reference
    PFILE_OBJECT FileObject;
    GUID InputPinCategory;
    GUID OutputPinCategory;
    GUID ContainerId;
    UNICODE_STRING FriendlyName; // owned, NUL-terminated, borrowed until Close
    BOOLEAN OpenStream;         // includes an open awaiting rollback
    MTK_HFP_PEER_CONNECTION_WATCH *ConnectionWatch; // private; owned until Stop or Close
};

NTSTATUS MtkHfpPeerOpen(MTK_HFP_PEER *Peer, PCUNICODE_STRING Link);
// Query before arming a watch or after draining it. A pending watch is busy.
NTSTATUS MtkHfpPeerGetConnected(MTK_HFP_PEER *Peer, BOOLEAN *Connected);

// Request the service-level transition. Its result arrives via connection status.
NTSTATUS MtkHfpPeerRequestConnection(MTK_HFP_PEER *Peer, BOOLEAN Connect);

// STATUS_SUCCESS means submitted, including an inline completion or error.
// Failed submission invokes no callback. The callback runs once at
// IRQL <= DISPATCH_LEVEL; Connected is valid only on STATUS_SUCCESS.
// The callback and its context must be resident. It may publish a result
// and signal an event. The PASSIVE worker calls Stop before rearming.
// Stop can deliver the cancellation completion and waits for the callback
// to finish. Keep the adapter, driver and callback context alive through Stop.
NTSTATUS MtkHfpPeerStartConnectionWatch(MTK_HFP_PEER *Peer,
                                       MTK_HFP_PEER_CONNECTION_CALLBACK Callback, PVOID Context);
VOID MtkHfpPeerStopConnectionWatch(MTK_HFP_PEER *Peer);
NTSTATUS MtkHfpPeerStreamOpen(MTK_HFP_PEER *Peer);
NTSTATUS MtkHfpPeerStreamClose(MTK_HFP_PEER *Peer);
VOID MtkHfpPeerClose(MTK_HFP_PEER *Peer);

#endif
