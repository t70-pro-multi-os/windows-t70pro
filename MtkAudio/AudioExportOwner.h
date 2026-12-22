// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_EXPORT_OWNER_H
#define MTK_AUDIO_EXPORT_OWNER_H
#include <portcls.h>

/* Stable zeroed nonpaged storage. Each exported stream and DMA channel retains
 * Parent until its final Release. The stream also retains the exported DMA
 * channel. Gate counts live wrapper objects. Copy counters track admitted CopyTo.
 */
struct MTK_AUDIO_EXPORT_OWNER {
 volatile LONG Gate,WorkGate,CopyCalls,CopyBytes;
};
/* PASSIVE_LEVEL. Borrow the stream and channel and return owned output
 * references on success. Inputs, outputs and owner storage must be disjoint
 * and stay valid through the call. The caller serializes Wrap and Recycle.
 */
NTSTATUS MtkAudioExportWrap(MTK_AUDIO_EXPORT_OWNER *,PUNKNOWN Parent,
 PMINIPORTWAVECYCLICSTREAM,PDMACHANNEL,PMINIPORTWAVECYCLICSTREAM *,PDMACHANNEL *);
/* Permanently close creation and device-facing calls. Retry at PASSIVE_LEVEL
 * if an admitted call is still running. Buffer getters retain their COM
 * lifetime and describe the allocation until the final exported Release.
 */
NTSTATUS MtkAudioExportQuiesce(MTK_AUDIO_EXPORT_OWNER *);
/* Reclaim a stream after both exported objects finish their final Release. */
NTSTATUS MtkAudioExportRecycle(MTK_AUDIO_EXPORT_OWNER *);
/* Quiesce and confirm the exported objects have drained before freeing storage. */
NTSTATUS MtkAudioExportDrain(MTK_AUDIO_EXPORT_OWNER *);
#endif
