// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_ATTEMPT_H
#define MTK_AUDIO_ATTEMPT_H
/* Attempt markers of the speaker (MtkStartAttempt) and the microphone
 * (MtkCaptureAttempt): REG_DWORD 0x100 | stage under the device's Device
 * Parameters key, written and flushed before each start stage and before the
 * first playback or capture of a boot, deleted when that attempt returns. A
 * marker found by the next start names the stage of an attempt that never
 * returned (bugcheck, hang, hard reset).
 *
 * A marker is a bounded retry budget, never a permanent latch:
 *  - left by another build (or by a driver without the build value): the
 *    new build starts with a fresh budget;
 *  - left by this build: the start is retried MTK_AUDIO_ATTEMPT_RETRIES
 *    times in a row;
 *  - this build interrupted again after its retries: one start is refused
 *    (STATUS_DEVICE_NOT_READY) and the marker is cleared, so the next start
 *    (the next boot, or disable/enable of the device) begins a fresh budget.
 * A start that finds no marker resets the count.
 *
 * Values beside each marker (speaker / microphone):
 *   MtkStartRetry / MtkCaptureRetry: consecutive interrupted attempts of
 *     this build before the current one (deleted when 0);
 *   MtkStartBuild / MtkCaptureBuild: MTK_AUDIO_DRIVER_BUILD (DriverVer of
 *     MtkAudio.inf, one byte per field) of the driver that started last,
 *     written before its first marker. */
#ifdef __cplusplus
extern "C" {
#endif
#define MTK_AUDIO_ATTEMPT_RETRIES 1u
typedef enum {
  MtkAudioAttemptClean=0,      /* no marker: start */
  MtkAudioAttemptRetried=1,    /* marker of this build, budget left: start */
  MtkAudioAttemptOtherBuild=2, /* marker of another build: start, fresh budget */
  MtkAudioAttemptDeferred=3    /* budget used up: this start refused, marker cleared */
} MTK_AUDIO_ATTEMPT_RESULT;
typedef enum {MtkAudioAttemptSpeaker=0,MtkAudioAttemptMicrophone=1,MtkAudioAttemptOwners=2} MTK_AUDIO_ATTEMPT_OWNER;
typedef struct {
  ULONG Result;   /* MTK_AUDIO_ATTEMPT_RESULT */
  ULONG Previous; /* marker found, 0 none, MAXULONG unreadable */
  ULONG Retry;    /* interrupted attempts of this build in a row, at most 0xff */
} MTK_AUDIO_ATTEMPT;
/* Location of the Interrupted record (MtkStartStage 14, MtkCaptureStage
 * 0x28) written when a marker was found; its value is Previous. */
#define MTK_AUDIO_ATTEMPT_LOCATION(A) (((A).Result<<8)|(A).Retry)
/* Previous in the upper half of the value of the next Started/Ready record,
 * so a start that recovered from a marker stays visible after it succeeded. */
#define MTK_AUDIO_ATTEMPT_FOUND(A) (((A).Previous&0xffffu)<<16)
/* The policy alone: Marker, Retry and MarkerBuild as found (0 when absent;
 * Marker MAXULONG when present but unreadable), Build of this driver. */
void MtkAudioAttemptDecide(ULONG Marker,ULONG Retry,ULONG MarkerBuild,ULONG Build,MTK_AUDIO_ATTEMPT *Out);
/* Reads the owner's marker, retry count and build, decides, and stores the
 * new count and build (flushed when changed). STATUS_SUCCESS: start;
 * STATUS_DEVICE_NOT_READY: deferred. Without a device key: Clean, success.
 * PASSIVE only. */
NTSTATUS MtkAudioAttemptOpen(PDEVICE_OBJECT Pdo,ULONG Owner,MTK_AUDIO_ATTEMPT *Out);
/* Marker = 0x100 | (Stage & 0xff), flushed. Best effort, PASSIVE only. */
void MtkAudioAttemptMark(PDEVICE_OBJECT Pdo,ULONG Owner,ULONG Stage);
/* Deletes the marker (flushed when it existed). Best effort, PASSIVE only. */
void MtkAudioAttemptClear(PDEVICE_OBJECT Pdo,ULONG Owner);
#ifdef __cplusplus
}
#endif
#endif
