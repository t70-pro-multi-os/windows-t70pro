// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_FM_RECORD_H
#define MTK_FM_RECORD_H
/* Records of the FM capture endpoint, beside the microphone's MtkCapture*
 * values under Device Parameters. Include after the kernel headers. */
#include "AudioAttempt.h"
#ifdef __cplusplus
extern "C" {
#endif
/* FM capture stages, recorded as MtkFmCaptureStage and used as the
 * MtkFmCaptureAttempt marker. Location of a register step is the AFE
 * offset; Value is the value read or written there. */
typedef enum {
  MtkFmCaptureStageReady=0x30,      /* endpoint published; value MTK_AUDIO_ATTEMPT_FOUND */
  MtkFmCaptureStagePorts=0x31,      /* PortCls ports, subdevices, connection: location = step */
  MtkFmCaptureStageClock=0x32,      /* ASRC clock gate (AUDIO_TOP_CON1 bit 12) */
  MtkFmCaptureStageMemif=0x33,      /* VUL2 ring and format; location = ring, value = base on a bad ring */
  MtkFmCaptureStageConnsys=0x34,    /* CONNSYS I2S and ASRC configuration */
  MtkFmCaptureStageRoute=0x35,      /* UL3 interconnect */
  MtkFmCaptureStageIrq=0x36,        /* IRQ14 routing, VUL2_ON, IRQ14 start */
  MtkFmCaptureStageTrigger=0x37,    /* CONNSYS I2S and ASRC enable */
  MtkFmCaptureStageStop=0x38,       /* stop or rollback */
  MtkFmCaptureStageRun=0x39,        /* marker only: first FM capture of this boot */
  MtkFmCaptureStageInterrupted=0x3a /* marker left behind, recorded only: value = marker,
                                       location MTK_AUDIO_ATTEMPT_LOCATION */
} MTK_FM_CAPTURE_STAGE;
/* Notes (AudioAttempt.h; at or below DISPATCH_LEVEL, no registry call here):
 * REG_DWORD MtkFmCaptureStage/Status/Location/Value, plus DbgPrintEx when
 * written. Key: the notes thread's writer (FmRecord.c). */
void MtkFmCaptureRecord(MTK_AUDIO_NOTES *Notes,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value);
void MtkFmCaptureRecordKey(void *Key,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value,ULONG Time);
/* REG_DWORD MtkFmCaptureAttempt = 0x100 | stage, noted while an FM open or
 * the first FM capture of a boot runs; deleted when it returns. Begin
 * reports a value left by a bugcheck or hang (AudioAttempt.h). */
void MtkFmCaptureAttemptBegin(MTK_AUDIO_NOTES *Notes,MTK_AUDIO_ATTEMPT *Attempt);
void MtkFmCaptureAttemptStage(MTK_AUDIO_NOTES *Notes,ULONG Stage);
void MtkFmCaptureAttemptEnd(MTK_AUDIO_NOTES *Notes);
#ifdef __cplusplus
}
#endif
#endif
