// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_HARDWARE_H
#define MTK_AUDIO_HARDWARE_H
/* Kernel C services used by the PortCls runtime. Deliberately free of WDF
 * headers so that C++ translation units do not include wdf.h. All functions
 * require PASSIVE_LEVEL and external serialization by the device runtime. */
#include "AudioPlatform.h"
#include "AudioRenderDiag.h"
#include "AudioAttempt.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct _MTK_AUDIO_AMPLIFIERS MTK_AUDIO_AMPLIFIERS;
/* Start/run stage recorded for diagnosis (registry + debugger). */
typedef enum {
  MtkAudioStageStarted=0,MtkAudioStageResources=1,MtkAudioStagePlatform=2,
  MtkAudioStageAmpOpen=3,MtkAudioStageAmpIdentify=4,MtkAudioStageFirmware=5,
  MtkAudioStageAmpProfile=6,MtkAudioStageAfePower=7,MtkAudioStageSpeaker=8,
  MtkAudioStageAmpPower=9,MtkAudioStageBoard=10,MtkAudioStageEndpoint=11,
  /* Adapter D0 after a low-power state (Fast Startup/hibernate resume): the
   * read-only platform check, or the AFE power-on that follows it, failed.
   * Recorded by the next stream attempt, never from the power path. */
  MtkAudioStageResumePlatform=12,MtkAudioStageResumeAfePower=13,
  /* An earlier start or first playback never returned: value = the attempt
   * marker it left (0x100 | stage), location MTK_AUDIO_ATTEMPT_LOCATION.
   * This start went ahead (status 0). */
  MtkAudioStageInterrupted=14
} MTK_AUDIO_STAGE;
/* Locations of start refusals outside the hardware stages. Resources (1),
 * found by StartDevice; value = the count found, or the raw vector: */
#define MTK_AUDIO_RESOURCE_MEMORY 0x10u
#define MTK_AUDIO_RESOURCE_INTERRUPT 0x11u
#define MTK_AUDIO_RESOURCE_INTERRUPT_SHAPE 0x12u
/* Board (10) before the board opens (location 0: the board open failed): */
#define MTK_AUDIO_BOARD_REMOVING 1u /* start after remove began */
#define MTK_AUDIO_BOARD_RETAINED 2u /* earlier runtime not released (status = why) */
#define MTK_AUDIO_BOARD_RUNTIME 3u  /* runtime or its worker thread not created */
/* Speaker (8) location: 0 I2S3 enable, 1 DL1 restore, 2 I2S3 stop. */
#define MTK_AUDIO_SPEAKER_STOP 2u
typedef struct {
  NTSTATUS Status;
  ULONG Stage;     /* MTK_AUDIO_STAGE */
  ULONG Channel;   /* DT sound-channel 0/1, or 2 when not channel specific */
  ULONG Detail;    /* (register << 16) | value, or AW start code */
} MTK_AUDIO_AMP_RESULT;
/* Maps SPM/INFRACFG_AO/TOPCKGEN/APMIXEDSYS/GPIO pages PAGE_READONLY|NOCACHE,
 * runs MtkAudioPlatformCheck and unmaps. Success only for Ready. */
NTSTATUS MtkAudioPlatformVerify(MTK_AUDIO_PLATFORM_RESULT *Result);
/* Profile state in Detail of a successful Open/PowerUp and in the Value of
 * the final MtkAudioStageStarted record. */
#define MTK_AUDIO_AMP_PROFILE_APPLIED 0u
#define MTK_AUDIO_AMP_PROFILE_ABSENT 1u
/* Or'ed into the Started record value when PortCls refused the adapter power
 * interface (location = that status): audio then stays silent after a power
 * loss until the device restarts. */
#define MTK_AUDIO_START_NO_POWER_RESTORE 0x100u
#define MTK_AUDIO_START_CAPTURE_ONLY 0x200u /* AFE0 without amplifier connections */
/* Creates the framework parent, opens both Resource Hub I2C targets (sound
 * channel 0 = 0x34, 1 = 0x35 on I2C1), verifies AW88261 IDs and soft-resets
 * both (0x55aa to register 0x00, ID read back; failure = stage AmpIdentify,
 * detail (AW start code << 24) | (register << 16) | value), so any state left
 * by an earlier session is discarded. When the
 * optional aw882xx_acf.bin is in the driver package directory, applies its
 * register profile 0 to both amplifiers; otherwise (file absent) applies the
 * stock stop sequence instead and no profile. Either way both amplifiers are
 * left powered down and muted. A present but invalid file fails. Failure
 * releases everything it created. */
NTSTATUS MtkAudioAmplifiersOpen(PDEVICE_OBJECT Fdo,PDEVICE_OBJECT Pdo,
  const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel0,const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel1,
  BOOLEAN BootDiagnostics,MTK_AUDIO_AMPLIFIERS **Out,MTK_AUDIO_AMP_RESULT *Result);
/* TRUE when Open applied register profile 0 from aw882xx_acf.bin. */
void *MtkAudioAmplifiersFrameworkDevice(MTK_AUDIO_AMPLIFIERS *);
BOOLEAN MtkAudioAmplifiersProfiled(const MTK_AUDIO_AMPLIFIERS *);
/* Both amplifiers; I2S3 clocks must already run. Failure leaves both down.
 * Without a profile this succeeds with no I/O and both stay down (silent). */
NTSTATUS MtkAudioAmplifiersPowerUp(MTK_AUDIO_AMPLIFIERS *,MTK_AUDIO_AMP_RESULT *Result);
NTSTATUS MtkAudioAmplifiersPowerDown(MTK_AUDIO_AMPLIFIERS *);
/* Re-establishes the Open-time state after the amplifiers may have lost power
 * (adapter D0 after Fast Startup/hibernate): soft reset, then register profile 0 again from the
 * aw882xx_acf.bin copy retained since Open, or, without a profile, the stock
 * stop sequence. No file access. Both amplifiers are left powered down and
 * muted; on failure both get the stop sequence and the result names the
 * channel. Requires the amplifiers to be down (not between PowerUp and
 * PowerDown). */
NTSTATUS MtkAudioAmplifiersRestore(MTK_AUDIO_AMPLIFIERS *,MTK_AUDIO_AMP_RESULT *Result);
/* Powers down if needed, closes targets and deletes the framework parent. */
void MtkAudioAmplifiersClose(MTK_AUDIO_AMPLIFIERS *);
/* Notes (AudioAttempt.h; at or below DISPATCH_LEVEL, no registry call here):
 * REG_DWORD values MtkStartStage/Status/Location/Value and MtkStartTime
 * (system clock, seconds since 1970, when noted) under the device's "Device
 * Parameters" key, plus DbgPrintEx when written. */
void MtkAudioRecordStart(MTK_AUDIO_NOTES *Notes,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value);
/* Failed-start cleanup results, separate from the original stage record. */
void MtkAudioRecordStartCleanup(MTK_AUDIO_NOTES *Notes,NTSTATUS Original,NTSTATUS Cleanup);
/* The notes thread's writers of the two (AudioDiagnostic.c). */
void MtkAudioRecordStartKey(void *Key,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value,ULONG Time);
void MtkAudioRecordStartCleanupKey(void *Key,NTSTATUS Original,NTSTATUS Cleanup);
/* Debugger only: no registry I/O on a PortCls power callback. */
enum {
    MtkAudioPowerTraceHeadphoneOff, MtkAudioPowerTraceSeal,
    MtkAudioPowerTraceResumeSkipped, MtkAudioPowerTraceResumePlatform,
    MtkAudioPowerTraceResumeAfe, MtkAudioPowerTraceResumeReady
};
void MtkAudioTracePower(ULONG Previous,ULONG Next,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value);
/* REG_BINARY MtkRenderDiag (AudioRenderDiag.h) under Device Parameters: one
 * whole MTK_RENDER_DIAG_RECORD, noted; the latest noted is the one written. */
void MtkAudioRecordRender(MTK_AUDIO_NOTES *Notes,const void *Record,ULONG Bytes);
void MtkAudioRecordRenderKey(void *Key,const void *Record,ULONG Bytes);
/* Open-time results and the register state each amplifier had before the
 * soft reset (both arrays of two). */
void MtkAudioAmplifiersDescribe(const MTK_AUDIO_AMPLIFIERS *,MTK_RENDER_DIAG_AMP_INFO *Info,MTK_RENDER_DIAG_AMP *Found);
/* Reads the diagnostic register list of one amplifier under its lease.
 * PASSIVE; the caller serializes it with every other amplifier call. */
NTSTATUS MtkAudioAmplifiersObserve(MTK_AUDIO_AMPLIFIERS *,unsigned Channel,MTK_RENDER_DIAG_AMP *Out);
/* Attempt marker MtkStartAttempt = 0x100 | stage (AudioAttempt.h): noted
 * before each start stage and before the first playback of a boot, deleted
 * when that attempt returns. Begin reports a marker left behind
 * (Attempt->Previous). Without notes it is skipped. */
void MtkAudioAttemptBegin(MTK_AUDIO_NOTES *Notes,MTK_AUDIO_ATTEMPT *Attempt);
void MtkAudioAttemptStage(MTK_AUDIO_NOTES *Notes,ULONG Stage);
void MtkAudioAttemptEnd(MTK_AUDIO_NOTES *Notes);
#ifdef __cplusplus
}
#endif
#endif
