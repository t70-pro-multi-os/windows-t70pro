// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_EXPORT_OWNER_H
#define MTK_AUDIO_EXPORT_OWNER_H
#include <portcls.h>

/* Stable zeroed nonpaged storage. Each exported stream retains Parent until
 * its final Release. Gate counts live exported streams, WorkGate their calls
 * in progress. An exported stream forwards SetFormat, SetNotificationFreq and
 * SetState at PASSIVE_LEVEL only and one at a time (its own mutex, held
 * through the forwarded call): PortCls does not serialize a closing pin's
 * SetState with a power notification's. The DMA channel and the service group
 * are PortCls's own objects and are returned from NewStream as they are.
 */
struct MTK_AUDIO_EXPORT_OWNER {
 volatile LONG Gate,WorkGate;
};
/* PASSIVE_LEVEL. Borrow the stream and return an owned output reference on
 * success. Input, output and owner storage must be disjoint and stay valid
 * through the call. The caller serializes Wrap and Recycle.
 */
NTSTATUS MtkAudioExportWrap(MTK_AUDIO_EXPORT_OWNER *,PUNKNOWN Parent,
 PMINIPORTWAVECYCLICSTREAM,PMINIPORTWAVECYCLICSTREAM *);
/* Permanently close creation and device-facing calls. Retry at PASSIVE_LEVEL
 * if an admitted call is still running.
 */
NTSTATUS MtkAudioExportQuiesce(MTK_AUDIO_EXPORT_OWNER *);
/* Reclaim a stream after the final Release of its exported object. */
NTSTATUS MtkAudioExportRecycle(MTK_AUDIO_EXPORT_OWNER *);
/* Quiesce and confirm the exported stream has drained before freeing storage. */
NTSTATUS MtkAudioExportDrain(MTK_AUDIO_EXPORT_OWNER *);
#endif
