// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_CYCLIC_START_H
#define MTK_AUDIO_CYCLIC_START_H
#include <portcls.h>
#include "HfpAudio.h"
#include "SpeechIo.h"
/* Called from the actual PortCls StartDevice. Start succeeds only after the
 * stock audio MTCMOS/clock/APLL2/pinmux state is verified read-only (owned by
 * other devices), both AW88261 amplifiers are identified (and configured from
 * aw882xx_acf.bin when it is staged; without it they stay powered down and
 * playback is silent), the AFE is clocked/enabled and GSIV 266 is connected.
 * Any failure fails Start (Code 10) after releasing what was acquired, and
 * records the failing stage under the device's Device Parameters key. */
struct MTK_AUDIO_CYCLIC_DEVICE {
 void *Runtime=nullptr; // owns the initial Runtime reference until Release
 NTSTATUS CleanupStatus=STATUS_SUCCESS;
 bool Removing=false;
 bool SurpriseRemoved=false;
 MTK_HFP_ADAPTER *Hfp=nullptr;
 bool PmicAttached=false;
 bool SpeechPublished=false; // protected by the driver's control gate
};
// PASSIVE, serialized against FDO withdrawal by the driver. Null request ends
// the route on cleanup of the owning file. File is only used for comparison.
NTSTATUS MtkAudioCyclicSpeech(MTK_AUDIO_CYCLIC_DEVICE *,void *File,const MTK_SPEECH_REQUEST *);
void MtkAudioCyclicStopSpeech(MTK_AUDIO_CYCLIC_DEVICE *);
// Slot belongs to the real PortCls FDO extension. PnP/Start lifecycle calls are
// serialized by the adapter dispatch path; no copying, external writes or use
// after forwarding REMOVE.
NTSTATUS MtkAudioCyclicStart(MTK_AUDIO_CYCLIC_DEVICE *,PDEVICE_OBJECT,PIRP,PRESOURCELIST);
NTSTATUS MtkAudioCyclicRelease(MTK_AUDIO_CYCLIC_DEVICE *);
// Queries preserve active state on veto so CANCEL can resume unchanged.
NTSTATUS MtkAudioCyclicQueryRelease(MTK_AUDIO_CYCLIC_DEVICE *);
// No-MMIO surprise path; IRQ removal is not proof of DMA quiescence.
NTSTATUS MtkAudioCyclicSurpriseRemove(MTK_AUDIO_CYCLIC_DEVICE *);
// Final/surprise removal of the CURRENT unpublished, pre-MMIO runtime only.
// Never force-releases an IRQ/mapping/stream owner. Not an active-DMA remover.
NTSTATUS MtkAudioCyclicRemoveUnpublished(MTK_AUDIO_CYCLIC_DEVICE *);
// Normal final removal may execute stock STOP; surprise must never do so.
NTSTATUS MtkAudioCyclicRemove(MTK_AUDIO_CYCLIC_DEVICE *);

// Final REMOVE only, after Remove's normal cleanup attempt. Transfers retained
// runtime to a pre-created OS-pinned thread, or quarantine if hardware/rundown is
// unproved. Success means ownership transfer, NOT completed device cleanup.
// Token consumes the former slot reference. Always call ForwardReturned exactly
// once after PcDispatchIrp returns (including PENDING); it is NOT an IRP completion
// fence. Worker uses no IRP, extension or registration API, only proven CPU state.
NTSTATUS MtkAudioCyclicRetire(MTK_AUDIO_CYCLIC_DEVICE *,void **Token);
void MtkAudioCyclicForwardReturned(void *Token);
#endif
