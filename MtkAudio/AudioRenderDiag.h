// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_AUDIO_RENDER_DIAG_H
#define MTK_AUDIO_RENDER_DIAG_H
/* Render-path diagnostic record: REG_BINARY "MtkRenderDiag" under the
 * device's Device Parameters key, rewritten whole at each write. Version 2,
 * little-endian, naturally aligned with no padding; the offsets below are
 * checked at compile time and mirrored by
 * Platforms/Teclast/t70proPkg/Tools/decode-audio-diag.py.
 *
 * Written only at PASSIVE_LEVEL and flushed: at the end of a successful
 * Start (reason 1), after PAUSE->RUN (2, with the amplifier state read just
 * after the start), by the timer while running (3: every 2 s until 20 s after
 * RUN, then every 30 s), after leaving RUN and on reaching STOP (4), when the
 * device is stopped or a start failed (5), after a failed NewStream (6), and
 * when a stream whose pin PortCls closed has been stopped and released (7;
 * once per distinct failure while that is retried), after the FM capture
 * reached RUN, stopped or failed to start (8), and while it runs on its own
 * schedule from its RUN, the same as reason 3 (9).
 * The Run/Timer/Stop/NewStream/Release/Fm writes come from the runtime's worker thread,
 * never from the SetState or NewStream call itself. Reads are bounded (fixed
 * register lists, no polling); no register is written.
 * The AW88261 SYSINT register (0x02) clears on read: each amplifier snapshot
 * shows the events since the previous read.
 *
 * Header (0x000): Magic "MRDG", Version, Size, Sequence (per write since
 *   Start), Reason, Flags, MsSinceRun (ms since the last RUN, 0xffffffff when
 *   not running), MsSinceBoot (KeQueryInterruptTime at the write).
 * Counters (0x020..0x07f, since Start, modulo 2^32): NewStream calls and
 *   failures with the last status; SetState per target state (STOP, ACQUIRE,
 *   PAUSE, RUN) and failures; RUNs reached; DL1 ISR calls, DL1 (IRQ0) events,
 *   unclaimed calls; notifications submitted to PortCls and suppressed while
 *   paused; two reserved; GetPosition calls, failures and the last position;
 *   two reserved; Silence calls/bytes; the ISR's last error. The reserved
 *   ones counted calls through this driver's former service sink (up to
 *   0.3.3.16) and DMA channel (up to 0.3.3.17) proxies; PortCls uses its own
 *   objects now and they stay zero.
 * Stream (0x080..0x0b3): last created format and DL1 plan, notification
 *   interval, KSSTATE, last transition (from | to << 8) and its status.
 * Last error (0x0b4..0x0c3): Where (0x1nn start/stream stage nn as in
 *   MtkStartStage, 0x200 SetState with location from / value to, 0x300
 *   NewStream with location format size, 0x400 stream release with location
 *   the KSSTATE the stream was left in), status, location, value.
 * Platform (0x0c4..0x0d3): MtkAudioPlatformVerify status, code, (region << 16)
 *   | offset, value; at Start the start-time check, later a fresh read-only
 *   check (Start/Run/Timer/Stop writes from the worker thread).
 * Start (0x0d4..0x0df): AFE path-reset writes (0 = I2S3 path found off) and
 *   status, amplifier profile state (0 applied, 1 absent).
 * Amplifier open results (0x0e0, two entries), AFE snapshots found at Start
 *   before any AFE write (0x110), just after RUN (0x1a8) and latest (0x240),
 *   amplifier snapshots found at Open before the soft reset (0x2d8), after
 *   RUN (0x338) and latest (0x398), DMA ring contents (0x3f8), start time and
 *   starts since the driver image loaded (0x408), streams released after
 *   PortCls closed their pin (0x410), and (0x414) the KSSTATE the last of them
 *   was left in (bits 0-7) with the failed release attempts (bits 8-31,
 *   saturating). 0x410/0x414 were reserved (zero) before release existed.
 * Version 2 appends the FM receive path (FmCapture): its section (0x418),
 *   the FM AFE registers just after its RUN (0x458) and latest (0x4f0): while
 *   it runs, the runtime's last timer read (FM_CUR read again LaterUs later),
 *   once it stopped, the read just before the stop; not taken (zero) while
 *   it runs before its first timer write. Version 1 records end at 0x418. */
#include <stdint.h>
#include <stddef.h>
#define MTK_RENDER_DIAG_MAGIC 0x4744524du /* "MRDG" */
#define MTK_RENDER_DIAG_VERSION 2u
#define MTK_RENDER_DIAG_AFE_REGISTERS 32u
#define MTK_RENDER_DIAG_AMP_REGISTERS 16u
#define MTK_RENDER_DIAG_AFE_CUR 13u          /* index of DL1_CUR (0x05c) */
#define MTK_RENDER_DIAG_FM_CUR 7u            /* index of VUL2_CUR (0x21c) in the FM list */
#define MTK_RENDER_DIAG_NO_TIME 0xffffffffu
typedef enum {
  MtkRenderDiagStart=1,MtkRenderDiagRun=2,MtkRenderDiagTimer=3,
  MtkRenderDiagStop=4,MtkRenderDiagClose=5,MtkRenderDiagNewStream=6,
  MtkRenderDiagRelease=7,MtkRenderDiagFm=8,MtkRenderDiagFmTimer=9
} MTK_RENDER_DIAG_REASON;
#define MTK_RENDER_DIAG_RUNNING 0x01u          /* RUN reached, not yet paused */
#define MTK_RENDER_DIAG_PROFILED 0x02u         /* ACF profile 0 applied */
#define MTK_RENDER_DIAG_SPEAKER_ON 0x04u       /* I2S3 and amplifiers powered */
#define MTK_RENDER_DIAG_PLATFORM_LOST 0x08u    /* streams refused after a Dx */
#define MTK_RENDER_DIAG_RESTORE_PENDING 0x10u  /* next RUN re-applies profile */
#define MTK_RENDER_DIAG_IRQ_FAULTED 0x20u
#define MTK_RENDER_DIAG_POWER_REGISTERED 0x40u
#define MTK_RENDER_DIAG_AMP_RETAINED 0x80u     /* soft reset changed an amplifier configuration register */
#define MTK_RENDER_DIAG_I2S3_RETAINED 0x100u   /* I2S3 path found on at Start and switched off */
#define MTK_RENDER_DIAG_WHERE_STAGE 0x100u
#define MTK_RENDER_DIAG_WHERE_SET_STATE 0x200u
#define MTK_RENDER_DIAG_WHERE_NEW_STREAM 0x300u
#define MTK_RENDER_DIAG_WHERE_RELEASE 0x400u
/* Value[i] is the register at MtkRenderDiagAfeOffsets[i]. */
typedef struct {
  uint32_t Status;    /* NTSTATUS: 0 every register read; else the first failure or refusal */
  uint32_t Ms;        /* ms since the last RUN (NO_TIME when not running) */
  uint32_t Valid;     /* bit i: Value[i] was read */
  uint32_t LaterCur;  /* DL1_CUR (FM: VUL2_CUR) read again after a 2 ms wait */
  uint32_t LaterUs;   /* microseconds that really passed (clock ticks); 0: not taken */
  uint32_t Reserved;
  uint32_t Value[MTK_RENDER_DIAG_AFE_REGISTERS];
} MTK_RENDER_DIAG_AFE;
/* Value[i] is the register at MtkRenderDiagAmpRegisters[i]. Reset (found
 * snapshot only, else 0): bit i set when register i read differently just
 * after the soft reset, i.e. state an earlier session left behind. */
typedef struct {
  uint32_t Status,Ms,Valid,Reset;
  uint16_t Value[MTK_RENDER_DIAG_AMP_REGISTERS];
} MTK_RENDER_DIAG_AMP;
/* Configuration registers among them (SYSINTM .. DBGCTRL, indices 3-10). */
#define MTK_RENDER_DIAG_AMP_CONFIG_MASK 0x07f8u
/* AW start codes (MTK_AW_START_CODE) and results kept from Open/PowerUp. */
typedef struct {
  uint16_t ChipId,ResetCode,ResetValue,ProfileCode;
  uint16_t ProfileWritten,ProfileSkipped,PowerCode,PowerRegister;
  uint16_t PowerValue,PowerUps;        /* last SYSST/register value; successful power-ups */
  uint32_t PowerStatus;                /* transport status of the last power-up failure */
} MTK_RENDER_DIAG_AMP_INFO;
typedef struct {
  uint32_t Peak;      /* largest |sample| of the S16 ring */
  uint32_t NonZero;   /* nonzero 16-bit samples */
  uint32_t Bytes;     /* ring bytes scanned (0: not scanned) */
  uint32_t Ms;        /* ms since RUN when scanned */
} MTK_RENDER_DIAG_BUFFER;
/* FM receive path (version 2). Flags: */
#define MTK_RENDER_DIAG_FM_OPENED 0x01u        /* the runtime opened the FM endpoint (OpenStatus) */
#define MTK_RENDER_DIAG_FM_PUBLISHED 0x02u     /* both subdevices and their connection registered */
#define MTK_RENDER_DIAG_FM_RUNNING 0x04u       /* VUL2 and IRQ14 started, not yet stopped */
#define MTK_RENDER_DIAG_FM_CLOCK_CLEARED 0x08u /* the FM path cleared the ASRC clock gate; restored at stop */
#define MTK_RENDER_DIAG_FM_PINNED 0x10u        /* a stop could not prove VUL2 stopped: stream kept */
#define MTK_RENDER_DIAG_FM_REFUSED 0x20u       /* PortCls refused an IRQ14 notification: IRQ14 off */
#define MTK_RENDER_DIAG_FM_SEALED 0x40u        /* quiesced, closed or removed: no new stream */
typedef struct {
  uint32_t Flags;
  uint32_t OpenStatus;       /* MtkFmCaptureOpen (OPENED) */
  uint32_t MsSinceRun;       /* NO_TIME when not running */
  uint32_t Runs,Stops,StartFailures,StopFailures;
  uint32_t Irq14;            /* ISR IRQ14 events since Start */
  uint32_t PositionCalls,LastPosition;
  uint32_t RingBytes,PeriodBytes;  /* of the last started stream */
  uint32_t ErrorStage;       /* MtkFmCaptureStage* (0x32..0x38), 0 none */
  uint32_t ErrorStatus,ErrorLocation,ErrorValue;
} MTK_RENDER_DIAG_FM;
typedef struct {
  uint32_t Magic,Version,Size,Sequence,Reason,Flags,MsSinceRun,MsSinceBoot;
  uint32_t StreamCreates,StreamCreateFailures,LastCreateStatus,SetState[4],SetStateFailures,Runs;
  uint32_t IsrCalls,IsrDl1,IsrUnclaimed,NotifySubmitted,NotifySuppressed;
  uint32_t ReservedService[2];  /* former sink proxy counters, retain record offsets */
  uint32_t PositionCalls,PositionFailures,LastPosition;
  uint32_t ReservedCopy[2];     /* former DMA channel proxy counters, likewise */
  uint32_t SilenceCalls,SilenceBytes,IrqLastError;
  uint32_t Rate,Channels,Bits,FormatSize,AllocatedBytes,RingBytes,PeriodBytes,PeriodFrames;
  uint32_t DmaBase,NotificationMs,State,LastTransition,LastTransitionStatus;
  uint32_t ErrorWhere,ErrorStatus,ErrorLocation,ErrorValue;
  uint32_t PlatformStatus,PlatformCode,PlatformLocation,PlatformValue;
  uint32_t AfeResetWrites,AfeResetStatus,AmpProfileState;
  MTK_RENDER_DIAG_AMP_INFO Amp[2];
  MTK_RENDER_DIAG_AFE AfeFound,AfeRun,AfeLatest;
  MTK_RENDER_DIAG_AMP AmpFound[2],AmpRun[2],AmpLatest[2];
  MTK_RENDER_DIAG_BUFFER Buffer;
  uint32_t StartMsSinceBoot,StartsSinceLoad,StreamReleases,ReleaseState;
  MTK_RENDER_DIAG_FM Fm;
  MTK_RENDER_DIAG_AFE FmRun,FmLatest;
} MTK_RENDER_DIAG_RECORD;
#ifdef __cplusplus
#define MTK_RENDER_DIAG_ASSERT(X,M) static_assert(X,M)
#else
#define MTK_RENDER_DIAG_ASSERT(X,M) _Static_assert(X,M)
#endif
MTK_RENDER_DIAG_ASSERT(sizeof(MTK_RENDER_DIAG_AFE)==152,"AFE snapshot");
MTK_RENDER_DIAG_ASSERT(sizeof(MTK_RENDER_DIAG_AMP)==48,"amplifier snapshot");
MTK_RENDER_DIAG_ASSERT(sizeof(MTK_RENDER_DIAG_AMP_INFO)==24,"amplifier info");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,StreamCreates)==0x020,"counters");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,IsrCalls)==0x044,"isr");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,PositionCalls)==0x060,"position");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,Rate)==0x080,"stream");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,ErrorWhere)==0x0b4,"error");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,PlatformStatus)==0x0c4,"platform");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,AfeResetWrites)==0x0d4,"start");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,Amp)==0x0e0,"amp info");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,AfeFound)==0x110,"afe found");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,AfeRun)==0x1a8,"afe run");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,AfeLatest)==0x240,"afe latest");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,AmpFound)==0x2d8,"amp found");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,AmpRun)==0x338,"amp run");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,AmpLatest)==0x398,"amp latest");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,Buffer)==0x3f8,"buffer");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,StreamReleases)==0x410,"releases");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,StartMsSinceBoot)==0x408,"start time");
MTK_RENDER_DIAG_ASSERT(sizeof(MTK_RENDER_DIAG_FM)==0x40,"FM section");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,Fm)==0x418,"fm");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,FmRun)==0x458,"fm run");
MTK_RENDER_DIAG_ASSERT(offsetof(MTK_RENDER_DIAG_RECORD,FmLatest)==0x4f0,"fm latest");
MTK_RENDER_DIAG_ASSERT(sizeof(MTK_RENDER_DIAG_RECORD)==0x588,"record size");
#ifdef __cplusplus
extern "C" {
#endif
extern const uint16_t MtkRenderDiagAfeOffsets[MTK_RENDER_DIAG_AFE_REGISTERS];
extern const uint16_t MtkRenderDiagAmpRegisters[MTK_RENDER_DIAG_AMP_REGISTERS];
extern const uint16_t MtkRenderDiagFmOffsets[MTK_RENDER_DIAG_AFE_REGISTERS];
/* Reads every listed AFE register through Read (first failure stops; Valid
 * names what was read). No writes. */
void MtkRenderDiagReadAfe(void *Context,int32_t (*Read)(void *,uint32_t,uint32_t *),MTK_RENDER_DIAG_AFE *Out);
/* The same over MtkRenderDiagFmOffsets. */
void MtkRenderDiagReadFm(void *Context,int32_t (*Read)(void *,uint32_t,uint32_t *),MTK_RENDER_DIAG_AFE *Out);
/* Reads every listed AW88261 register (first failure stops). SYSINT clears. */
void MtkRenderDiagReadAmp(void *Context,int32_t (*Read)(void *,uint16_t,uint16_t *),MTK_RENDER_DIAG_AMP *Out);
/* Next timer write after Ms since RUN: 2 s steps until 20 s, then 30 s steps. */
uint32_t MtkRenderDiagNextDue(uint32_t Ms);
/* Peak/nonzero statistics of an S16 ring copied out in 64-byte pieces with
 * Copy (device-memory safe copy supplied by the caller). */
void MtkRenderDiagScan(void (*Copy)(void *,const volatile void *,uint32_t),const volatile void *Ring,
                       uint32_t Bytes,MTK_RENDER_DIAG_BUFFER *Out);
#ifdef __cplusplus
}
#endif
#endif
