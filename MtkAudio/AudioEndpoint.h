// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_ENDPOINT_H
#define MTK_AUDIO_ENDPOINT_H
#include "WaveCyclicPortOwner.h"
#include "MtkTopologyMiniport.h"
/* Stable zeroed owner, PASSIVE and serialized with startup/removal/NewStream.
 * Wave/Parent/device remain alive until Close succeeds. Only call Open after
 * real platform admission; this metadata does not prove hardware readiness.
 * Withdraw first stops external discovery, NOT existing streams/DMA/IRQ.
 * Close may run only after the board's actual stream/IRQ rundown succeeds. */
struct MTK_AUDIO_ENDPOINT {
 PDEVICE_OBJECT Device;
 MTK_WAVECYCLIC_PORT_OWNER *Wave;
 MtkTopologyMiniport *Miniport;
 PPORT Port;
 PUNREGISTERSUBDEVICE Unregister;
 PUNREGISTERPHYSICALCONNECTION Unlink;
 bool Attempted,Registered,Connected,Closing;
 NTSTATUS CleanupStatus;
};
NTSTATUS MtkAudioEndpointOpen(MTK_AUDIO_ENDPOINT *,PDEVICE_OBJECT,PIRP,PUNKNOWN,
 PRESOURCELIST,MTK_WAVECYCLIC_PORT_OWNER *);
NTSTATUS MtkAudioEndpointOpenWithJack(MTK_AUDIO_ENDPOINT *,PDEVICE_OBJECT,PIRP,PUNKNOWN,
 PRESOURCELIST,MTK_WAVECYCLIC_PORT_OWNER *);
NTSTATUS MtkAudioEndpointOpenWithVolume(MTK_AUDIO_ENDPOINT *,PDEVICE_OBJECT,PIRP,PUNKNOWN,
 PRESOURCELIST,MTK_WAVECYCLIC_PORT_OWNER *,const MTK_TOPOLOGY_VOLUME_BINDING *);
// Internal common startup path; creator is synchronous and transfers one COM ref
// only on exact success. No endpoint is published before miniport creation.
typedef NTSTATUS (*MTK_TOPOLOGY_CREATOR)(PUNKNOWN,const void *,MtkTopologyMiniport **);
NTSTATUS MtkAudioEndpointOpenUsing(MTK_AUDIO_ENDPOINT *,PDEVICE_OBJECT,PIRP,PUNKNOWN,
 PRESOURCELIST,MTK_WAVECYCLIC_PORT_OWNER *,MTK_TOPOLOGY_CREATOR,const void *);
NTSTATUS MtkAudioEndpointWithdraw(MTK_AUDIO_ENDPOINT *);
NTSTATUS MtkAudioEndpointClose(MTK_AUDIO_ENDPOINT *);
#endif
