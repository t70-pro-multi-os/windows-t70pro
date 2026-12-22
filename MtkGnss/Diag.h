// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_GNSS_DIAG_H
#define MTK_GNSS_DIAG_H
/*
 * Flushed diagnostic record, under the device's hardware key subkey that
 * UMDF opens for writing (PLUGPLAY_REGKEY_DEVICE | WDF_REGKEY_DEVICE_SUBKEY):
 *   HKLM\SYSTEM\CurrentControlSet\Enum\<instance>\Device Parameters\MtkGnss
 *
 *   Attempt     REG_DWORD  GN_ATTEMPT_MARK|stage, written and flushed before
 *                          each risky stage; the bare stage once it returned
 *   Stage       REG_DWORD  last stage that finished
 *   Status      REG_DWORD  its NTSTATUS
 *   Detail      REG_DWORD  its MNL_E_* result or GN_DETAIL_* value
 *   Diag        REG_BINARY GN_DIAG
 *   PoisonCount REG_DWORD  engine hosts lost in a row; cleared by a clean stop
 *
 * Read from the same key:
 *   EnableL5    REG_DWORD  1: build the engine for L1+L5 when the supplier
 *                          offers function 6 (default 0: L1 only, as stock)
 *
 * Platforms/Teclast/t70proPkg/Tools/decode-gnss-diag.py decodes it. Keep the
 * two in step; the layout is fixed by the C_ASSERTs below.
 */
#include <stdint.h>
#include "Lower.h"
#include "MnlHost.h"

#define GN_DIAG_MAGIC 0x44534E47u   /* "GNSD" */
#define GN_DIAG_VERSION 1u
#define GN_ATTEMPT_MARK 0x100u

#define GN_STAGE_LOWER_OPEN 1u
#define GN_STAGE_LOWER_QUERY 2u
#define GN_STAGE_IMAGE_LOAD 3u
#define GN_STAGE_ENGINE_CREATE 4u
#define GN_STAGE_ENGINE_START 5u
#define GN_STAGE_ENGINE_STOP 6u
#define GN_STAGE_ENGINE_DESTROY 7u
#define GN_STAGE_RESET_RECOVERY 8u
#define GN_STAGE_D0_EXIT 9u
#define GN_STAGE_INJECT 10u
#define GN_STAGE_DELETE_AIDING 11u

/* Detail values that are not MNL_E_* results. */
#define GN_DETAIL_NONE 0
#define GN_DETAIL_NO_GPS_FUNCTION 1
#define GN_DETAIL_LOWER_NOT_READY 2
#define GN_DETAIL_ENGINE_LOCK 3
#define GN_DETAIL_ENGINE_ABSENT 4
#define GN_DETAIL_L1_ONLY 5          /* OPEN(6) failed: L1 until ResetEngine */
#define GN_DETAIL_ASSERT 6
#define GN_DETAIL_RESET_NEEDED 7
#define GN_DETAIL_LOWER_RESET 8
#define GN_DETAIL_CONN_ASSERT 9      /* the engine asked for a CONN assert */
#define GN_DETAIL_ENGINE_RESTART 10  /* the engine asked to be restarted */
#define GN_DETAIL_ENGINE_SILENT 11   /* no epoch for GN_ENGINE_SILENCE_MS */

/* GN_DIAG.EngineState */
#define GN_ENGINE_NONE 0u
#define GN_ENGINE_IDLE 1u
#define GN_ENGINE_RUNNING 2u
#define GN_ENGINE_FAILED 3u
#define GN_ENGINE_POISONED 4u

/* GN_DIAG.Flags */
#define GN_DIAG_DYNAMIC_CODE_PROHIBITED 0x1u
#define GN_DIAG_MITIGATION_UNKNOWN 0x2u
#define GN_DIAG_HOST_L5 0x4u
#define GN_DIAG_L5_DISABLED 0x8u
#define GN_DIAG_FAULTED 0x10u
#define GN_DIAG_ENABLED 0x20u
#define GN_DIAG_SESSION 0x40u
#define GN_DIAG_FINAL 0x80u
#define GN_DIAG_AGNSS_PLATFORM 0x100u
#define GN_DIAG_COLD_NEXT 0x200u
#define GN_DIAG_IMAGE 0x400u
#define GN_DIAG_READY 0x800u
#define GN_DIAG_L5_ENABLED 0x1000u
#define GN_DIAG_L5_RUNNING 0x2000u

#pragma pack(push, 8)
typedef struct {
  uint32_t Magic, Version, Size, Sequence;
  uint32_t Stage, Status;
  int32_t Detail;
  uint32_t Flags;
  uint32_t EngineState, StartType, PoisonCount, LastEvent;
  uint32_t LastEventDetail, Starts, StartFailures, Stops;
  uint32_t Recoveries, Sessions, Fixes, FinalFixes;
  uint32_t InjectTime, InjectPosition, AgnssRequests, DeleteAiding;
  uint32_t NmeaSentences, NmeaAccepted, NmeaChecksum, NmeaMalformed;
  uint32_t NmeaIgnored, NmeaEpochs, NmeaNoFix, NmeaNoDate;
  uint32_t NmeaGsvDropped, ImageBytes, SessionStatus, Reserved0;
  /* Lower channel: GN_LOWER_VIEW */
  uint32_t LowerState, Functions, ResetPhase, MaxWrite;
  uint32_t MaxRead, LowerFlags, LowerLastEvent, Reserved1;
  uint32_t Session[2];
  uint64_t Generation, EventSequence;
  uint32_t ChipId, AdieId, IcHwVersion, IcFwVersion;
  GN_LOWER_STATS Lower;
  MNL_HOST_DIAG Host;
} GN_DIAG;
#pragma pack(pop)
C_ASSERT(sizeof(MNL_HOST_DIAG) == 128);
C_ASSERT(FIELD_OFFSET(GN_DIAG, LowerState) == 144);
C_ASSERT(FIELD_OFFSET(GN_DIAG, Generation) == 184);
C_ASSERT(FIELD_OFFSET(GN_DIAG, Lower) == 216);
C_ASSERT(FIELD_OFFSET(GN_DIAG, Host) == 360);
C_ASSERT(sizeof(GN_DIAG) == 488);
#endif
