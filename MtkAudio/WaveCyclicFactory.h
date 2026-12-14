// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_WAVECYCLIC_FACTORY_H
#define MTK_WAVECYCLIC_FACTORY_H
#include "WaveCyclicBoard.h"
#include "WaveCyclicStream.h"
struct MTK_WAVECYCLIC_STREAM_CONTRACT {
 void *Context;
 NTSTATUS (*Access)(void *),(*Remove)(void *),(*Prepare)(void *),(*Ready)(void *),(*Stopped)(void *);
 NTSTATUS (*DrainExports)(void *);
 // Optional real export owner: borrowed internal interfaces -> independently
 // retained public interfaces. Failure leaves no live output references.
 NTSTATUS (*Publish)(void *,PMINIPORTWAVECYCLICSTREAM,PDMACHANNEL,PSERVICEGROUP,
  PMINIPORTWAVECYCLICSTREAM *,PDMACHANNEL *,PSERVICEGROUP *)=nullptr;
 // Optional for legacy/test providers; production supplies actual shared sink
 // admission. These do not cancel queued DPCs. Resume requires valid buffers
 // for any late callback, and neither callback proves hardware pause position.
 NTSTATUS (*PauseCallbacks)(void *)=nullptr;
 NTSTATUS (*ResumeCallbacks)(void *)=nullptr;
 // Optional diagnostics, neither can change a result: a SetState observer
 // bound to every created stream (MtkWaveCyclicStream::BindObserver), and a
 // PASSIVE notification at the end of every NewStream with its status.
 void (*Observe)(void *,KSSTATE,KSSTATE,NTSTATUS)=nullptr;
 void (*Created)(void *,NTSTATUS)=nullptr;
 // Optional with Publish, required for MtkWaveCyclicFactoryReclaim: ends the
 // publication once its consumer released every exported object (Publish's
 // MtkAudioExportRecycle). STATUS_DEVICE_BUSY while any is still held.
 NTSTATUS (*RecycleExports)(void *)=nullptr;
 // Optional, PASSIVE, cannot change a result: inside every Reclaim that found
 // the consumer gone, once before the stream is stopped and its buffer freed
 // (STATUS_PENDING; drop every pointer into the stream and its buffer here)
 // and once with the result. KSSTATE is the state the consumer left it in.
 void (*Released)(void *,KSSTATE,NTSTATUS)=nullptr;
};
struct MTK_WAVECYCLIC_FACTORY {
 MTK_WAVECYCLIC_BOARD *Board;
 MTK_WAVECYCLIC_STREAM_CONTRACT Contract;
 MTK_WAVECYCLIC_BUFFER Buffer;
 MtkWaveCyclicStream *Stream;
 IPortWaveCyclic *Port;
 bool Initialized,Closing,Published;
 NTSTATUS CleanupStatus;
 // Decoded format of the stream being created/owned (zero when none). Set
 // before the contract's Access runs so the platform can refuse a rate its
 // backend cannot clock; cleared when the stream is released.
 ULONG Rate,Channels;
 // Diagnostics: NewStream calls, failures and the last status, the last
 // requested format (size, bits), and stream counters summed over every
 // stream created since the factory storage was zeroed.
 volatile LONG Creates,CreateFailures,LastCreateStatus;
 ULONG FormatSize,Bits;
 MTK_WAVECYCLIC_STREAM_COUNTERS StreamCounters;
 // Reclaim: streams released after their consumer closed them, failed
 // attempts after the consumer was gone, the last result, and the KSSTATE
 // the last released stream was left in.
 volatile LONG Releases,ReleaseFailures,LastReleaseStatus;
 ULONG ReleaseState;
};
/* Stable zeroed nonpaged storage owned by Board.Parent. Set Board and Contract
 * before BoardOpen; pass Provider to BoardOpen. Remove is platform CPU/queued
 * user rundown AFTER this factory executes stock normal STOP; it need not poll
 * an undocumented idle bit. Prepare/Stopped must still supply actual Windows
 * pause/resume position policy, not just acknowledge that STOP returned.
 * No implicit power/cache/idle
 * providers. All lifetime/stream methods externally serialized, no reentry.
 * Initialize installs Quiesce as the pre-IRQ-close hook: stock STOP and actual
 * CPU/service rundown complete BEFORE IRQ teardown. It does not wait for export
 * references or free the channel/Port. The integrating owner MUST call final
 * Close from its post-IRQ DetachStreams path before unmapping/releasing storage.
 * Owner must retain this storage through all exported COM references. DrainExports is
 * real PortCls/client rundown, not a refcount guess. Failure keeps ownership and
 * blocks another stream; retry Close explicitly. One stream at a time: NewStream
 * is refused while the published stream's consumer still holds any exported
 * object, and first reclaims a published stream it no longer holds.
 * The SAME IRQ-owned service group is returned, never a detached synthetic one.
 * Create failures publish no outputs, including cleanup failures; retained
 * unpublished stream is reachable here until Close succeeds. Successfully
 * cleaned unpublished creation failures keep the initialized factory usable for
 * a later explicit NewStream; they do not tear down the device port. No automatic
 * endpoint registration, clock/route setup, or fabricated resource supply. */
MTK_WAVECYCLIC_MINIPORT_PROVIDER MtkWaveCyclicFactoryProvider(MTK_WAVECYCLIC_FACTORY *);
/* Permanent admission close. Successful Quiesce leaves Stream/Buffer/Port and
 * Published ownership intact; repeated calls do not repeat a completed STOP.
 * Final Close remains retryable until exported references have drained. */
NTSTATUS MtkWaveCyclicFactoryQuiesce(MTK_WAVECYCLIC_FACTORY *);
NTSTATUS MtkWaveCyclicFactoryClose(MTK_WAVECYCLIC_FACTORY *);
/* PASSIVE, serialized by the owner with NewStream, Quiesce and Close. When
 * the published stream's consumer has released every exported object (PortCls
 * closed the pin), in whatever state it left the stream: ends the publication
 * (RecycleExports), executes the stream's Close (stock DL1 STOP and provider
 * Remove, as at device stop), closes notification submission and callbacks,
 * then releases the stream and its DMA channel/buffer so the next NewStream
 * can create a new one. Success when nothing is published; STATUS_DEVICE_BUSY,
 * with no change, while the consumer still holds an object; NOT_READY after
 * Quiesce/Close began or without RecycleExports. Any other failure keeps the
 * stream, its buffer and the publication for a later retry (Reclaim, the next
 * NewStream, or device stop) and refuses new streams meanwhile. */
NTSTATUS MtkWaveCyclicFactoryReclaim(MTK_WAVECYCLIC_FACTORY *);
#endif
