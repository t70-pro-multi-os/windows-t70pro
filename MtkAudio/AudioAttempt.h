// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_ATTEMPT_H
#define MTK_AUDIO_ATTEMPT_H
/* Attempt markers of the speaker (MtkStartAttempt), the microphone
 * (MtkCaptureAttempt) and the FM capture (MtkFmCaptureAttempt): REG_DWORD
 * 0x100 | stage under the device's Device Parameters key, written before each
 * start stage and before the first playback or capture of a boot, deleted
 * when that attempt returns. A marker found by the next start names the stage
 * of an attempt that never returned (bugcheck, hang, hard reset).
 *
 * Markers are evidence only: every start goes ahead. The stock driver keeps
 * no memory of an earlier boot (mt6789_afe_pcm_dev_probe, mt6789-afe-pcm.c),
 * and a bugcheck caused elsewhere leaves the same marker. The bugchecks that
 * made builds up to 0.3.3.17 refuse a start after two markers had their
 * causes in this driver and those are removed: a wrapper returned in place of
 * PortCls's service group, the service DPC of a freed group, a stream
 * released while its pin was reopened, and SetState of a closing pin racing a
 * power notification (README, PortCls service group, DPC and device mutex).
 * A refusal protected nothing and left the tablet without sound until a
 * driver update.
 *
 * Registry use (MSDN): IoOpenDeviceRegistryKey needs a system thread at
 * PASSIVE_LEVEL; ZwFlushKey returns when the whole hive is on disk (31 to
 * 66 s were seen on this tablet's SD card) and a flush "blocks modifications
 * to all keys" of the hive meanwhile (RegFlushKey). PortCls calls the
 * adapter's start and stop with its device mutex held (PnpStartDevice,
 * portcls.sys 10.0.26100: AcquireDevice around the call) and SetState and
 * the power callbacks likewise. So no path of this driver writes or flushes
 * the registry: markers, records and MtkRenderDiag are noted in memory
 * (MTK_AUDIO_NOTES, at or below DISPATCH_LEVEL, any lock held) and one
 * system thread per device key, holding no lock, writes what was noted.
 * The registry's lazy writer persists the records by default. Setting
 * MtkAudioBootDiagnostics (Device Parameters REG_DWORD 1) flushes batches
 * with marker/build/retry changes, failed stage records or cleanup status.
 * Successful stages and routine snapshots always use the lazy writer.
 * A bugcheck before the writes reach storage can leave
 * earlier registry state (the minidump names the place). A hang leaves its
 * current marker, while a reset before a successful end marker is durable can
 * make the next start report an interrupted attempt.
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
/* The notes of one device key: the values this driver keeps there, as they
 * will read once the writer thread has written them. Acquire (device start:
 * a system thread at PASSIVE_LEVEL) returns the notes a thread is still
 * writing for this PDO, or reads the three owners' values, keeps one handle
 * of the key and starts the thread for the FDO's driver object. Null without
 * the key, the memory or the thread: every call below then does nothing.
 * Release (at or below DISPATCH_LEVEL) waits for nothing; the thread ends
 * after the last release once pending notes are written; recovery and
 * failure batches are flushed by that thread when boot diagnostics are enabled. */
typedef struct MTK_AUDIO_NOTES MTK_AUDIO_NOTES;
void MtkAudioNotesInitialize(void); /* DriverEntry */
MTK_AUDIO_NOTES *MtkAudioNotesAcquire(PDEVICE_OBJECT Fdo,PDEVICE_OBJECT Pdo);
void MtkAudioNotesRelease(MTK_AUDIO_NOTES *Notes);
BOOLEAN MtkAudioBootDiagnostics(const MTK_AUDIO_NOTES *Notes);
/* All of these: at or below DISPATCH_LEVEL, any lock held, no registry call.
 * Open decides from the owner's marker, retry count and build as noted and
 * notes the new count and build. Without notes: Clean. */
void MtkAudioAttemptOpen(MTK_AUDIO_NOTES *Notes,ULONG Owner,MTK_AUDIO_ATTEMPT *Out);
/* Marker = 0x100 | (Stage & 0xff). */
void MtkAudioAttemptMark(MTK_AUDIO_NOTES *Notes,ULONG Owner,ULONG Stage);
/* Deletes the marker. */
void MtkAudioAttemptClear(MTK_AUDIO_NOTES *Notes,ULONG Owner);
#ifdef __cplusplus
}
#endif
#endif
