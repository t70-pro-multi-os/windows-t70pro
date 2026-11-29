// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_AUDIO_HARDWARE_H
#define T70_AUDIO_HARDWARE_H
/* Kernel C services used by the PortCls runtime. Deliberately free of WDF
 * headers so that C++ translation units do not include wdf.h. All functions
 * require PASSIVE_LEVEL and external serialization by the device runtime. */
#include "AudioPlatform.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct _T70_AUDIO_AMPLIFIERS T70_AUDIO_AMPLIFIERS;
/* Start/run stage recorded for diagnosis (registry + debugger). */
typedef enum {
  T70AudioStageStarted=0,T70AudioStageResources=1,T70AudioStagePlatform=2,
  T70AudioStageAmpOpen=3,T70AudioStageAmpIdentify=4,T70AudioStageFirmware=5,
  T70AudioStageAmpProfile=6,T70AudioStageAfePower=7,T70AudioStageSpeaker=8,
  T70AudioStageAmpPower=9,T70AudioStageBoard=10,T70AudioStageEndpoint=11,
  /* Adapter D0 after a low-power state (Fast Startup/hibernate resume): the
   * read-only platform check, or the AFE power-on that follows it, failed.
   * Recorded by the next stream attempt, never from the power path. */
  T70AudioStageResumePlatform=12,T70AudioStageResumeAfePower=13
} T70_AUDIO_STAGE;
typedef struct {
  NTSTATUS Status;
  ULONG Stage;     /* T70_AUDIO_STAGE */
  ULONG Channel;   /* DT sound-channel 0/1, or 2 when not channel specific */
  ULONG Detail;    /* (register << 16) | value, or AW start code */
} T70_AUDIO_AMP_RESULT;
/* Maps SPM/INFRACFG_AO/TOPCKGEN/APMIXEDSYS/GPIO pages PAGE_READONLY|NOCACHE,
 * runs T70AudioPlatformCheck and unmaps. Success only for Ready. */
NTSTATUS T70AudioPlatformVerify(T70_AUDIO_PLATFORM_RESULT *Result);
/* Profile state in Detail of a successful Open/PowerUp and in the Value of
 * the final T70AudioStageStarted record. */
#define T70_AUDIO_AMP_PROFILE_APPLIED 0u
#define T70_AUDIO_AMP_PROFILE_ABSENT 1u
/* Or'ed into the Started record value when PortCls refused the adapter power
 * interface (location = that status): audio then stays silent after a power
 * loss until the device restarts. */
#define T70_AUDIO_START_NO_POWER_RESTORE 0x100u
/* Creates the framework parent, opens both Resource Hub I2C targets (sound
 * channel 0 = 0x34, 1 = 0x35 on I2C1) and verifies AW88261 IDs. When the
 * optional aw882xx_acf.bin is in the driver package directory, applies its
 * register profile 0 to both amplifiers; otherwise (file absent) applies the
 * stock stop sequence instead and no profile. Either way both amplifiers are
 * left powered down and muted. A present but invalid file fails. Failure
 * releases everything it created. */
NTSTATUS T70AudioAmplifiersOpen(PDEVICE_OBJECT Fdo,PDEVICE_OBJECT Pdo,
  const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel0,const CM_PARTIAL_RESOURCE_DESCRIPTOR *Channel1,
  T70_AUDIO_AMPLIFIERS **Out,T70_AUDIO_AMP_RESULT *Result);
/* TRUE when Open applied register profile 0 from aw882xx_acf.bin. */
BOOLEAN T70AudioAmplifiersProfiled(const T70_AUDIO_AMPLIFIERS *);
/* Both amplifiers; I2S3 clocks must already run. Failure leaves both down.
 * Without a profile this succeeds with no I/O and both stay down (silent). */
NTSTATUS T70AudioAmplifiersPowerUp(T70_AUDIO_AMPLIFIERS *,T70_AUDIO_AMP_RESULT *Result);
NTSTATUS T70AudioAmplifiersPowerDown(T70_AUDIO_AMPLIFIERS *);
/* Re-establishes the Open-time state after the amplifiers may have lost power
 * (adapter D0 after Fast Startup/hibernate): register profile 0 again from the
 * aw882xx_acf.bin copy retained since Open, or, without a profile, the stock
 * stop sequence. No file access. Both amplifiers are left powered down and
 * muted; on failure both get the stop sequence and the result names the
 * channel. Requires the amplifiers to be down (not between PowerUp and
 * PowerDown). */
NTSTATUS T70AudioAmplifiersRestore(T70_AUDIO_AMPLIFIERS *,T70_AUDIO_AMP_RESULT *Result);
/* Powers down if needed, closes targets and deletes the framework parent. */
void T70AudioAmplifiersClose(T70_AUDIO_AMPLIFIERS *);
/* Best effort: DbgPrintEx plus REG_DWORD values T70StartStage/Status/
 * Location/Value under the device's "Device Parameters" key. */
void T70AudioRecordStart(PDEVICE_OBJECT Pdo,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value);
#ifdef __cplusplus
}
#endif
#endif
