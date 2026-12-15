/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_HFP_TOPOLOGY_H
#define MTK_HFP_TOPOLOGY_H

#include <portcls.h>

/* The peer remains referenced until the topology miniport is destroyed. */
typedef struct _MTK_HFP_TOPOLOGY_CONFIG {
    BOOLEAN Capture;
    GUID PinCategory;
    GUID ContainerId;
    PVOID Context;
    VOID (*Reference)(PVOID Context);
    VOID (*Dereference)(PVOID Context);
    BOOLEAN (*IsConnected)(PVOID Context);
    NTSTATUS (*RequestConnection)(PVOID Context, BOOLEAN Connect);
} MTK_HFP_TOPOLOGY_CONFIG, *PMTK_HFP_TOPOLOGY_CONFIG;

NTSTATUS MtkHfpCreateTopology(const MTK_HFP_TOPOLOGY_CONFIG *Config,
                              PMINIPORTTOPOLOGY *Miniport);

/* Release the PortCls event interface before unregistering the miniport. */
NTSTATUS MtkHfpTopologyClose(PMINIPORTTOPOLOGY Miniport);

/* Call from the peer owner PASSIVE worker after IsConnected changes. */
VOID MtkHfpTopologyConnectionChanged(PMINIPORTTOPOLOGY Miniport);

#endif
