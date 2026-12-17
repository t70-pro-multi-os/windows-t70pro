// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CAPTURE_PMIC_H
#define MTK_CAPTURE_PMIC_H
#include <ntddk.h>
#include <prminterface.h>
/* Client of the firmware PMIC broker's v6 audio lease (PRM handler
 * MTK_PMIC_PRM_HANDLER_GUID, Silicon/MediaTek/MediaTekPkg Include/Library/
 * MtkPmicBroker.h). This build may include only this directory and the WDK,
 * so the request ABI is repeated here; the host test checks it field by
 * field against the firmware header and runs this client against the
 * firmware broker itself. Same job protocol as the CONN rail client
 * (Windows/MtkBtif/ConnPmic.c): Begin, Step until Done, Ack. */
#define MTK_CAPTURE_PMIC_GUID {0x9f58ca73,0x6bc4,0x45b8,{0xb6,0x9c,0xf3,0x3c,0x62,0x61,0xd0,0x81}}
#define MTK_CAPTURE_PMIC_VERSION 6u
#define MTK_CAPTURE_PMIC_CAP_AUDIO (1u << 5)
#define MTK_HEADPHONE_PMIC_VERSION 11u
#define MTK_HEADPHONE_PMIC_CAP_AUDIO (1u << 10)
#define MTK_DUPLEX_PMIC_VERSION 12u
#define MTK_DUPLEX_PMIC_CAP_AUDIO (1u << 11)
enum {
  MtkCapturePmicOpQuery=0,MtkCapturePmicOpStep=3,MtkCapturePmicOpAck=4,
  MtkCapturePmicOpAcquire=19,MtkCapturePmicOpRelease=20,
  MtkCapturePmicOpRead=21,MtkCapturePmicOpWrite=22
};
enum {MtkCapturePmicIdle=0,MtkCapturePmicPending,MtkCapturePmicDone,MtkCapturePmicFault};
enum {
  MtkCapturePmicSuccess=0,MtkCapturePmicInProgress,MtkCapturePmicInvalid,MtkCapturePmicBusy,
  MtkCapturePmicWrongState,MtkCapturePmicIoError,MtkCapturePmicTimeout,
  MtkCapturePmicStaleGeneration,MtkCapturePmicExhausted
};
typedef struct {
  ULONG Size;
  USHORT Version,Operation;
  ULONG Flags,State;
  ULONGLONG Generation;
  ULONG Result,Address,Value,Reserved0;
  ULONGLONG Reserved[3];
} MTK_CAPTURE_PMIC_REQUEST;
typedef struct {
  PRM_INTERFACE Interface;
  ULONGLONG Lease;
  USHORT Version;
  BOOLEAN ModuleLocked;
  BOOLEAN Uncertain;   /* a job was accepted but its outcome is unknown */
} MTK_CAPTURE_PMIC;
/* PASSIVE_LEVEL, serialized by the capture owner; zero-initialized context.
 * The firmware lease spans codec ownership; pin the OS PRM module only across
 * each complete job so CONN, BAT0 and UFS can share the module between calls.
 * An uncertain job or ambiguous unlock keeps the lease and module pinned. */
NTSTATUS MtkCapturePmicAcquire(MTK_CAPTURE_PMIC *Pmic);
/* Same transaction protocol with the headphone-only allowlist. */
NTSTATUS MtkHeadphonePmicAcquire(MTK_CAPTURE_PMIC *Pmic);
NTSTATUS MtkDuplexPmicAcquire(MTK_CAPTURE_PMIC *Pmic);
NTSTATUS MtkCapturePmicRelease(MTK_CAPTURE_PMIC *Pmic);
NTSTATUS MtkCapturePmicRead(MTK_CAPTURE_PMIC *Pmic,ULONG Address,ULONG *Value);
/* regmap_update_bits on one codec register: Mask and Data are 16-bit,
 * Data within Mask. The broker rejects fields outside the audio allowlist. */
NTSTATUS MtkCapturePmicUpdate(MTK_CAPTURE_PMIC *Pmic,ULONG Address,ULONG Mask,ULONG Data);
#endif
