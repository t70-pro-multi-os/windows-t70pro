/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef T70_NET_TX_H
#define T70_NET_TX_H
#include <netadaptercx.h>
#include <net/virtualaddress.h>

/* Both T70 adapters copy the packet before returning its buffers. NetAdapterCx
 * "Net ring element management" forbids using the fragment fields of an
 * ignored Tx packet. The framework owns Tx metadata, including Ignore. */
static inline ULONG T70CopyTxPacket(const NET_PACKET *Packet, const NET_RING *Fragments,
                                    const NET_EXTENSION *Va, UCHAR *Frame, ULONG Capacity)
{
    if (Packet->Ignore)
        return 0;
    ULONG Bytes = 0;
    UINT32 Index = Packet->FragmentIndex;
    for (UINT16 N = 0; N < Packet->FragmentCount; ++N) {
        const NET_FRAGMENT *F = NetRingGetFragmentAtIndex(Fragments, Index);
        const NET_FRAGMENT_VIRTUAL_ADDRESS *Address = NetExtensionGetFragmentVirtualAddress(Va, Index);
        if (!Address->VirtualAddress || F->Offset > F->Capacity || F->ValidLength > F->Capacity - F->Offset ||
            F->ValidLength > Capacity - Bytes)
            return 0;
        RtlCopyMemory(Frame + Bytes, (const UCHAR *)Address->VirtualAddress + F->Offset, F->ValidLength);
        Bytes += (ULONG)F->ValidLength;
        Index = NetRingIncrementIndex(Fragments, Index);
    }
    return Bytes;
}

/* A blocked sender keeps both cursors unchanged. Ignored packets consume
 * just the packet slot, even when the next real packet cannot be sent. */
static inline void T70ReturnTxPacket(NET_RING *Packets, NET_RING *Fragments, const NET_PACKET *Packet)
{
    if (!Packet->Ignore && Packet->FragmentCount) {
        UINT32 End = NetRingAdvanceIndex(Fragments, Packet->FragmentIndex, Packet->FragmentCount);
        Fragments->NextIndex = Fragments->BeginIndex = End;
    }
    Packets->NextIndex = Packets->BeginIndex = NetRingIncrementIndex(Packets, Packets->NextIndex);
}
#endif
