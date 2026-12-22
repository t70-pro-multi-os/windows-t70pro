// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_ATTEMPT_H
#define MTK_AUDIO_ATTEMPT_H
/* Attempt markers of the speaker (MtkStartAttempt), the microphone
 * (MtkCaptureAttempt) and the FM capture (MtkFmCaptureAttempt): REG_DWORD
 * 0x100 | stage under the device's Device Parameters key, written and flushed
 * before each start stage and before the first playback or capture of a boot,
 * deleted when that attempt returns. A marker found by the next start names
 * the stage of an attempt that never returned (bugcheck, hang, hard reset).
 *
 * Markers are evidence only: every start goes ahead. The stock driver keeps
 * no memory of an earlier boot (mt6789_afe_pcm_dev_probe, mt6789-afe-pcm.c),
 * and a bugcheck caused elsewhere leaves the same marker.
 *
 * Values beside each marker (speaker / microphone / FM):
 *   MtkStartRetry / MtkCaptureRetry / MtkFmCaptureRetry: consecutive
 *     interrupted attempts of this build before the current one (deleted
 *     when 0);
 *   MtkStartBuild / MtkCaptureBuild / MtkFmCaptureBuild:
 *     MTK_AUDIO_DRIVER_BUILD (DriverVer of MtkAudio.inf, one byte per field)
 *     of the driver that started last, written before its first marker. */
#ifdef __cplusplus
extern "C" {
#endif
typedef enum {
  MtkAudioAttemptClean=0,      /* no marker */
  MtkAudioAttemptRetried=1,    /* marker of this build */
  MtkAudioAttemptOtherBuild=2  /* marker of another build */
  /* 3 in records of builds up to 0.3.3.17: that start was refused */
} MTK_AUDIO_ATTEMPT_RESULT;
typedef enum {
  MtkAudioAttemptSpeaker=0,MtkAudioAttemptMicrophone=1,MtkAudioAttemptFm=2,MtkAudioAttemptOwners=3
} MTK_AUDIO_ATTEMPT_OWNER;
typedef struct {
  ULONG Result;   /* MTK_AUDIO_ATTEMPT_RESULT */
  ULONG Previous; /* marker found, 0 none, MAXULONG unreadable */
  ULONG Retry;    /* interrupted attempts of this build in a row, at most 0xff */
} MTK_AUDIO_ATTEMPT;
/* Location of the Interrupted record (MtkStartStage 14, MtkCaptureStage
 * 0x28, MtkFmCaptureStage 0x3a) written when a marker was found; its value is
 * Previous. */
#define MTK_AUDIO_ATTEMPT_LOCATION(A) (((A).Result<<8)|(A).Retry)
/* Previous in the upper half of the value of the next Started/Ready record,
 * so a start that found a marker stays visible after it succeeded. */
#define MTK_AUDIO_ATTEMPT_FOUND(A) (((A).Previous&0xffffu)<<16)
/* Marker, Retry and MarkerBuild as found (0 when absent; Marker MAXULONG
 * when present but unreadable), Build of this driver. */
void MtkAudioAttemptDecide(ULONG Marker,ULONG Retry,ULONG MarkerBuild,ULONG Build,MTK_AUDIO_ATTEMPT *Out);
/* Reads the owner's marker, retry count and build and stores the new count
 * and build (flushed when changed). Without a device key: Clean. PASSIVE only. */
void MtkAudioAttemptOpen(PDEVICE_OBJECT Pdo,ULONG Owner,MTK_AUDIO_ATTEMPT *Out);
/* Marker = 0x100 | (Stage & 0xff), flushed. Best effort, PASSIVE only. */
void MtkAudioAttemptMark(PDEVICE_OBJECT Pdo,ULONG Owner,ULONG Stage);
/* Deletes the marker (flushed when it existed). Best effort, PASSIVE only. */
void MtkAudioAttemptClear(PDEVICE_OBJECT Pdo,ULONG Owner);
#ifdef __cplusplus
}
#endif
#endif
