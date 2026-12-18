// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CAPTURE_KERNEL_H
#define MTK_CAPTURE_KERNEL_H
/* Kernel C services of the microphone path, callable from the C++ capture
 * owner (no PRM or WDF header here). All functions require PASSIVE_LEVEL and
 * serialization by the capture owner. */
#include "CapturePins.h"
#include "AudioCodecPower.h"
#include "AudioAttempt.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Capture stages, recorded as MtkCaptureStage next to the speaker's
 * MtkStartStage values, and used as the MtkCaptureAttempt marker. */
typedef enum {
  MtkCaptureStageReady=0x20,      /* endpoint published; value MTK_AUDIO_ATTEMPT_FOUND */
  MtkCaptureStagePins=0x21,       /* location (code << 24) | (pin << 12) | offset */
  MtkCaptureStageCodec=0x22,      /* PMIC audio lease */
  MtkCaptureStagePorts=0x23,      /* PortCls ports, subdevices, connection */
  MtkCaptureStageUplink=0x24,     /* power-up: location AFE/PMIC | address, value */
  MtkCaptureStageMemif=0x25,      /* VUL12 buffer, memif or IRQ13: offset, value */
  MtkCaptureStageStop=0x26,       /* stop or power-down: as Uplink/Memif */
  MtkCaptureStageRun=0x27,        /* marker only: first capture of this boot */
  MtkCaptureStageInterrupted=0x28 /* marker left behind: value = marker,
                                     location MTK_AUDIO_ATTEMPT_LOCATION;
                                     status 0 opened, else deferred */
} MTK_CAPTURE_STAGE;
/* MtkCaptureLocation. Ready with location zero passed the startup probe.
 * A deferred endpoint must acquire the codec normally on every RUN. */
enum {
  MtkCaptureCodecProbeOpen=1,
  MtkCaptureCodecProbeClose=2,
  MtkCaptureCodecRunOpen=3,
  MtkCaptureReadyPrmDeferred=4
};
#ifndef STATUS_PRM_INTERFACE_INACCESSIBLE
#define STATUS_PRM_INTERFACE_INACCESSIBLE ((NTSTATUS)0xC0EE020DL)
#endif
/* Maps the GPIO page PAGE_READONLY|PAGE_NOCACHE, runs MtkCapturePinsCheck
 * and unmaps. Success only for Ready. */
NTSTATUS MtkCapturePinsVerify(MTK_CAPTURE_PINS_RESULT *Result);
NTSTATUS MtkPlaybackPinsVerify(MTK_CAPTURE_PINS_RESULT *Result);
/* REG_DWORD MtkCaptureStage/Status/Location/Value and MtkCaptureTime
 * (system clock, seconds since 1970) under Device Parameters, flushed, plus
 * DbgPrintEx. Best effort. */
void MtkCaptureRecord(PDEVICE_OBJECT Pdo,ULONG Stage,NTSTATUS Status,ULONG Location,ULONG Value);
/* REG_DWORD MtkCaptureAttempt = 0x100 | stage, flushed, while a capture
 * open or the first capture of a boot runs; deleted when it returns. Begin
 * applies the bounded retry policy of AudioAttempt.h to a value left by a
 * bugcheck or hang; a deferred open (STATUS_DEVICE_NOT_READY) leaves only
 * the microphone off for that start, the speaker starts as usual. */
NTSTATUS MtkCaptureAttemptBegin(PDEVICE_OBJECT Pdo,MTK_AUDIO_ATTEMPT *Attempt);
void MtkCaptureAttemptStage(PDEVICE_OBJECT Pdo,ULONG Stage);
void MtkCaptureAttemptEnd(PDEVICE_OBJECT Pdo);
/* Waits at least the given time without spinning. */
void MtkCaptureSleep(void *Context,uint32_t Microseconds);
/* The PMIC audio lease (Windows/MtkSpm/PmicLease.c) behind an opaque handle. Open returns
 * STATUS_PRM_INTERFACE_INACCESSIBLE only before acquiring the module lock.
 * A v12 owner can return a retained handle on failed activation so the
 * caller can finish rollback. A null owner selects the legacy probe path.
 * Close can return an error with a live handle. On success it releases
 * the lease and frees the handle; on failure the handle stays valid and
 * owned by the caller (a lost job keeps the lease pinned). Update/Read match
 * MTK_CAPTURE_UPLINK_IO with the handle as context. */
typedef struct _MTK_CAPTURE_CODEC MTK_CAPTURE_CODEC;
NTSTATUS MtkCaptureCodecOpen(MTK_AUDIO_CODEC_POWER *Power,MTK_CAPTURE_CODEC **Codec);
BOOLEAN MtkCaptureCodecShared(const MTK_CAPTURE_CODEC *Codec);
NTSTATUS MtkCaptureCodecClose(MTK_CAPTURE_CODEC *Codec);
/* PASSIVE, caller serializes the slot. Close already bounds contention
 * retries and refuses to touch a pin after an ambiguous accepted job. */
static inline NTSTATUS MtkCaptureCodecReap(MTK_CAPTURE_CODEC **Slot){
  if(!*Slot)return STATUS_SUCCESS;
  NTSTATUS S=MtkCaptureCodecClose(*Slot);
  if(S==STATUS_SUCCESS)*Slot=NULL;
  return S;
}
int32_t MtkCaptureCodecUpdate(void *Codec,uint32_t Address,uint32_t Mask,uint32_t Value);
int32_t MtkCaptureCodecRead(void *Codec,uint32_t Address,uint32_t *Value);
#ifdef __cplusplus
}
#endif
#endif
