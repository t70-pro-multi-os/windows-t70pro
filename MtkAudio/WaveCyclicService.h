// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_WAVECYCLIC_SERVICE_H
#define MTK_WAVECYCLIC_SERVICE_H
#include <portcls.h>
struct MTK_WAVECYCLIC_SERVICE {
 IPortWaveCyclic *Port;
 PSERVICEGROUP Group;
 volatile LONG Gate;
 bool Attempted;
 // Diagnostic counters: Notify submitted to PortCls, accepted while paused.
 volatile LONG Submitted,Suppressed;
};
/* Stable zeroed nonpaged storage, all lifetime operations PASSIVE and serialized.
 * Acquire creates the actual PortCls service group, retaining the explicit port.
 * The same Group must be returned with the matching real stream (independent
 * AddRef for that output), not a synthetic group for unrelated IRQs.
 * NotifyConfirmed is ISR-safe: caller has already identified an OWNED real DMA
 * progress interrupt. Device-specific acknowledge ordering is the ISR's
 * responsibility (MT6789 stock notifies before clearing). No register
 * status, ack, elapsed periods, timer, or DMA position is inferred here.
 * This file is NOT an ISR and must not be called from a periodic mock timer.
 * Gate prevents Close racing an active Notify. Caller keeps owner storage alive
 * until ISR disconnected and all contenders drained; gate is not image rundown.
 * Close seals admission, then requires exact successful confirmation that the
 * ISR and all exported Group users are detached, waits for the group's DPC and
 * releases Group and Port. It retains references on failed/in-progress proof.
 * Never call Close in ISR.
 * NotifyConfirmed true means submission OR intentional paused suppression, not
 * completion of queued service. False denotes closing/invalid/overflow state.
 * Pause stops new submissions and waits by retry for already-entered Notify
 * calls only. A service DPC already queued may still run until Close.
 * Resume reopens this software admission only; the caller separately establishes
 * actual hardware/service readiness before invoking it. Pause/Resume/Close are
 * PASSIVE lifecycle operations serialized by the integrating owner. */
NTSTATUS MtkWaveCyclicServiceAcquire(MTK_WAVECYCLIC_SERVICE *,IPortWaveCyclic *);
bool MtkWaveCyclicServiceNotifyConfirmed(MTK_WAVECYCLIC_SERVICE *);
NTSTATUS MtkWaveCyclicServicePause(MTK_WAVECYCLIC_SERVICE *);
NTSTATUS MtkWaveCyclicServiceResume(MTK_WAVECYCLIC_SERVICE *);
NTSTATUS MtkWaveCyclicServiceClose(MTK_WAVECYCLIC_SERVICE *,NTSTATUS (*ConfirmDetached)(void *),void *);
#endif
