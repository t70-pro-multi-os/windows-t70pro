// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_FM_CAPTURE_H
#define MTK_FM_CAPTURE_H
#include "AudioCapture.h"
#include "AudioRenderDiag.h"
/* FM receive endpoint beside the speaker and the microphone: MtkTopologyFm
 * (FM receiver, KSNODETYPE_FM_RX -> bridge) physically connected to
 * MtkWaveFm (VUL2 capture, 48 kHz stereo S16, the same capture miniport as
 * the microphone).
 *
 * Open runs after the microphone's open and never fails the speaker or the
 * microphone: a port failure is recorded (MtkFmCapture* under Device
 * Parameters) and the FM endpoint is simply not published. A left-over
 * MtkFmCaptureAttempt marker is recorded only.
 *
 * The AFE path lives only while a stream runs (FmPath.h): PAUSE->RUN clears
 * the ASRC clock gate if needed, programs VUL2, CONNSYS I2S, the ASRC and
 * the UL3 interconnect, attaches the stream's service to the AFE ISR
 * (IRQ14) together with the memif enable, waits 300 us, starts IRQ14 and
 * enables CONNSYS I2S and the ASRC. RUN->PAUSE, pin close during RUN,
 * adapter D3, Quiesce and surprise removal run the reverse. No PMIC, codec
 * or GPIO is touched: the receiver is the I2S master on the internal
 * connsys pad, and its power belongs to MtkFm.
 *
 * Same platform contract as the microphone (MTK_AUDIO_CAPTURE_PLATFORM, with
 * Interrupt->FmService instead of CaptureService). Lock order: the PortCls
 * device mutex is outermost (KS requests hold it around NewStream and
 * SetState), so subdevices are never withdrawn under this owner's mutex.
 * That mutex is a peer of the microphone's, never nested with it or with the
 * speaker runtime's StreamLock or diagnostic locks; under it only the AFE
 * interrupt executor (Execute/Observe) and spin locks (this owner's
 * diagnostic lock, and whatever Changed takes) are taken, all as leaves.
 * The speaker runtime calls in only outside its own locks, except
 * MtkFmCaptureDescribe, which takes only this owner's diagnostic spin lock
 * (a leaf below every other lock) and so may be called under any of them. */
class MtkFmCapture;
/* PASSIVE. On success *Out holds the caller's reference. On failure *Out is
 * NULL unless a partial registration could not be withdrawn; then *Out must
 * still be quiesced and closed like a published one.
 * Changed (optional) is called with Platform.AccessContext after a RUN, a
 * stop and a failed start, under this owner's mutex: it may only use
 * interlocked operations, spin locks and events (a request to write the
 * diagnostic record). Parent's reference keeps its target valid. */
NTSTATUS MtkFmCaptureOpen(MtkFmCapture **Out,PIRP Irp,PUNKNOWN Parent,PRESOURCELIST Resources,
 const MTK_AUDIO_CAPTURE_PLATFORM &Platform,void (*Changed)(void *)=nullptr);
/* Adapter leaves D0: a running stream is stopped before the speaker path
 * closes AFE access. Its next RUN starts it again. */
void MtkFmCaptureSuspend(MtkFmCapture *);
/* Before the speaker board closes: no new stream or RUN, a running stream is
 * stopped, both subdevices and the physical connection are withdrawn.
 * Failure keeps everything for a retry. */
NTSTATUS MtkFmCaptureQuiesce(MtkFmCapture *);
/* After the speaker board closed (IRQ disconnected, AFE off): streams that
 * could not be proven stopped are released, miniports and ports are closed,
 * and on success the caller's reference is consumed. */
NTSTATUS MtkFmCaptureClose(MtkFmCapture *);
/* Surprise removal: no further register access. */
void MtkFmCaptureSeal(MtkFmCapture *);
/* Anything that still needs Quiesce/Close (registration or stream). */
bool MtkFmCaptureActive(MtkFmCapture *);
/* IRQL <= DISPATCH_LEVEL, until Close succeeds: the FM section (all but
 * OPENED, REFUSED, OpenStatus and Irq14, which belong to the caller) and,
 * when not NULL, the AFE snapshots taken just after the last RUN and just
 * before the last stop (zero while running). Memory only. */
void MtkFmCaptureDescribe(MtkFmCapture *,MTK_RENDER_DIAG_FM *Out,MTK_RENDER_DIAG_AFE *Run,MTK_RENDER_DIAG_AFE *Stopped);
#endif
