// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_CAPTURE_H
#define MTK_AUDIO_CAPTURE_H
#include "AfeDl1Interrupt.h"
extern "C" {
#include "AfeFormatUpdate.h"
#include "AudioCodecPower.h"
#include "CaptureKernel.h"
#include "CaptureUplink.h"
}
/* Built-in microphone endpoint beside the speaker path: MtkTopologyMic
 * (microphone -> bridge) physically connected to MtkWaveIn (VUL12 capture).
 *
 * Open runs after a successful speaker start and never fails it: a refused
 * MTKAIF pin check, an unsupported codec or a port failure keeps the
 * microphone unpublished. If PRM is inaccessible before the first module
 * lock, Open publishes the filters and leaves the complete lease check to
 * RUN. MtkCaptureLocation distinguishes this case.
 *
 * Power follows the stock DAPM order and lives only while a stream runs:
 * PAUSE->RUN takes the PMIC audio lease, powers the uplink (codec supplies,
 * ADC, PGA, mic bias, AFE ADDA UL), programs VUL12, attaches the stream's
 * service to the AFE ISR, enables the memif, waits 300 us and starts IRQ13.
 * RUN->PAUSE, pin close during RUN, adapter D3, Quiesce and surprise removal
 * run the reverse: VUL12/IRQ13 off and detached under the interrupt lock,
 * uplink down, lease released.
 *
 * The speaker board owns the AFE mapping, power and interrupt; this object
 * borrows them through the platform callbacks and must be quiesced before
 * that board closes and closed after it. Every AFE access is one
 * transaction under the board's interrupt lock (Execute); positions are read
 * through the nonblocking observer (Observe). The DMA ring is kept from the
 * first stream until Close, when the AFE is off. */
struct MTK_AUDIO_CAPTURE_PLATFORM {
 PDEVICE_OBJECT Device;
 MTK_AUDIO_NOTES *Notes;             // records and markers; null: none kept
 MTK_AFE_FORMAT_IO Afe;
 void *Irq;
 NTSTATUS (*Execute)(void *,NTSTATUS (*)(void *),void *);
 NTSTATUS (*Observe)(void *,NTSTATUS (*)(void *),void *);
 MTK_AFE_DL1_INTERRUPT *Interrupt;   // live ISR context (CaptureService)
 NTSTATUS (*Access)(void *);         // board started, powered and verified
 void *AccessContext;
 MTK_AUDIO_CODEC_POWER *CodecPower=nullptr;
 NTSTATUS (*SelectInput)(void *, MTK_CAPTURE_INPUT *)=nullptr; /* at RUN, before power-up */
 MTK_CAPTURE_CODEC **ProbeCleanup=nullptr; // durable slot; Start/Stop serialized at PASSIVE
 bool WithJack=false;                // publish the shared built-in/headset connector list
};
/* Hostless capture uses the same exclusive MtkCodecCapture role as VUL12.
 * Owned under the adapter output mutex. Never takes the capture pin mutex. */
struct MtkSpeechMic {
 MTK_CAPTURE_CODEC *Codec=nullptr;
 MTK_CAPTURE_INPUT Input=MtkCaptureInputBuiltIn;
 bool Powered=false;
 NTSTATUS Power(const MTK_AUDIO_CAPTURE_PLATFORM &,bool Enable,bool AccessAfe);
};
class MtkAudioCapture;
/* PASSIVE. On success *Out holds the caller's reference. On failure *Out is
 * NULL unless a partial registration could not be withdrawn; then *Out must
 * still be quiesced and closed like a published one. */
NTSTATUS MtkAudioCaptureOpen(MtkAudioCapture **Out,PIRP Irp,PUNKNOWN Parent,PRESOURCELIST Resources,
 const MTK_AUDIO_CAPTURE_PLATFORM &Platform);
/* Adapter leaves D0: a running stream is stopped and powered down before the
 * speaker path closes AFE access. Its next RUN starts it again. */
void MtkAudioCaptureSuspend(MtkAudioCapture *);
/* Before the speaker board closes: no new stream or RUN, a running stream is
 * stopped, both subdevices and the physical connection are withdrawn.
 * Failure keeps everything for a retry. */
NTSTATUS MtkAudioCaptureQuiesce(MtkAudioCapture *);
/* After the speaker board closed (IRQ disconnected, AFE off): streams that
 * could not be proven stopped are released, miniports and ports are closed,
 * and on success the caller's reference is consumed. */
NTSTATUS MtkAudioCaptureClose(MtkAudioCapture *);
/* Surprise removal: no further register access; the uplink is powered down
 * through the PMIC lease only. */
void MtkAudioCaptureSeal(MtkAudioCapture *);
/* Update the published microphone jack. The adapter stops notifications before Quiesce. */
void MtkAudioCaptureJackConnected(MtkAudioCapture *,bool);
/* Anything that still needs Quiesce/Close (registration, stream, lease). */
bool MtkAudioCaptureActive(MtkAudioCapture *);
#endif
