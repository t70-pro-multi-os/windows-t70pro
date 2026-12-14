/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_FM_DIAGNOSTICS_H
#define MTK_FM_DIAGNOSTICS_H

#include <stddef.h>
#include <stdint.h>

/*
 * MtkFm diagnostic record.
 *
 * The driver keeps these values in the ServiceName subkey of the device's
 * hardware key (Enum\<bus>\MT6789_FM\<instance>\Device Parameters\MtkFm):
 *
 *   Attempt  REG_DWORD   0x100 | stage, written and flushed before a stage
 *                        that talks to the supplier or the receiver
 *   Stage    REG_DWORD   the last stage that finished
 *   Status   REG_DWORD   its NTSTATUS
 *   Detail   REG_DWORD   a stage-specific value (see below)
 *   Diag     REG_BINARY  MTK_FM_DIAG
 *
 * Attempt & 0xFF differing from Stage means the driver stopped inside the
 * attempted stage. Platforms/Teclast/t70proPkg/Tools/decode-fm-diag.py
 * decodes all of it.
 *
 * Detail:
 *   Query          AdieId << 16 | State << 8 | Functions & 0xFF
 *   Target         0
 *   Open, Close    the session number
 *   Reset          IOCTL function number (0xA00 + n) that failed
 *   receiver       FM_STATUS << 24 | last opcode << 16 | frequency (10 kHz)
 */

#define MTK_FM_DIAG_MAGIC 0x47444D46U     /* "FMDG" */
#define MTK_FM_DIAG_VERSION 1U

/* Stages 1..11 are the protocol core stages (FM_STAGE in FmCore.h). */
enum {
    FmDiagNone = 0,
    FmDiagClock = 1,
    FmDiagRom = 2,
    FmDiagPatch = 3,
    FmDiagCoeff = 4,
    FmDiagDigital = 5,
    FmDiagAudio = 6,
    FmDiagReady = 7,
    FmDiagTune = 8,
    FmDiagSearch = 9,
    FmDiagRds = 10,
    FmDiagPowerDown = 11,
    FmDiagAdd = 0x10,        /* device add */
    FmDiagTarget = 0x11,     /* open the local I/O target by file */
    FmDiagQuery = 0x12,      /* wait for QUERY_INFO READY with the FM function */
    FmDiagOpen = 0x13,       /* OPEN of the FM function */
    FmDiagClose = 0x14,      /* CLOSE of the session */
    FmDiagReset = 0x15       /* the session was lost to a CONN reset */
};

/* MTK_FM_DIAG.Flags */
#define MTK_FM_DIAG_POWERED 0x1U
#define MTK_FM_DIAG_MUTED 0x2U
#define MTK_FM_DIAG_MONO 0x4U
#define MTK_FM_DIAG_RDS 0x8U
#define MTK_FM_DIAG_HOPPED 0x10U
#define MTK_FM_DIAG_DEEMPHASIS_75 0x20U
#define MTK_FM_DIAG_SESSION 0x40U
#define MTK_FM_DIAG_TARGET 0x80U
#define MTK_FM_DIAG_STARTED 0x100U
#define MTK_FM_DIAG_OWNER 0x200U

typedef struct {
    uint32_t Magic;              /* 0x00 */
    uint32_t Version;            /* 0x04 */
    uint32_t Size;               /* 0x08 */
    uint32_t Writes;             /* 0x0C */
    uint32_t TickMs;             /* 0x10 low 32 bits of the tick count at the write */
    uint32_t Attempt;            /* 0x14 */
    uint32_t Stage;              /* 0x18 */
    uint32_t Status;             /* 0x1C */
    uint32_t Detail;             /* 0x20 */
    uint32_t FailedStage;        /* 0x24 first failure since the device was added */
    uint32_t FailedStatus;       /* 0x28 */
    uint32_t FailedDetail;       /* 0x2C */
    /* last QUERY_INFO */
    uint32_t State;              /* 0x30 */
    uint32_t Functions;          /* 0x34 */
    uint32_t InfoFlags;          /* 0x38 */
    uint32_t ChipId;             /* 0x3C */
    uint32_t AdieId;             /* 0x40 */
    uint32_t MaxWrite;           /* 0x44 of the current or last session */
    uint64_t RadioGeneration;    /* 0x48 */
    /* receiver */
    uint32_t RomVersion;         /* 0x50 */
    uint32_t PatchVersion;       /* 0x54 vN of the files used */
    uint32_t PatchBytes;         /* 0x58 */
    uint32_t CoeffBytes;         /* 0x5C */
    uint32_t ReceiverId;         /* 0x60 register 0x62 */
    uint32_t TopId;              /* 0x64 MT6631 top 0x024 */
    uint32_t ConnHwId;           /* 0x68 */
    uint32_t FrequencyKHz;       /* 0x6C */
    uint32_t Clock[11];          /* 0x70 clock-on snapshot, FM-PROTOCOL.md 4.1 */
    uint32_t Flags;              /* 0x9C MTK_FM_DIAG_* */
    /* counters */
    uint32_t PowerUps;           /* 0xA0 */
    uint32_t PowerFailures;      /* 0xA4 */
    uint32_t PowerDowns;         /* 0xA8 */
    uint32_t Resets;             /* 0xAC */
    uint32_t Opens;              /* 0xB0 */
    uint32_t Closes;             /* 0xB4 */
    uint32_t LowerFailures;      /* 0xB8 */
    uint32_t LastLowerFunction;  /* 0xBC IOCTL function number of the last failure */
    uint32_t LastLowerStatus;    /* 0xC0 */
    uint32_t WriteRetries;       /* 0xC4 WRITE repeated after STATUS_DEVICE_BUSY */
    uint32_t ReadyWaitMs;        /* 0xC8 last wait for READY */
    uint32_t Tunes;              /* 0xCC */
    uint32_t Seeks;              /* 0xD0 */
    uint32_t Scans;              /* 0xD4 */
    uint32_t Commands;           /* 0xD8 receiver commands of the session */
    uint32_t Timeouts;           /* 0xDC */
    uint32_t Malformed;          /* 0xE0 */
    uint32_t Oversize;           /* 0xE4 */
    uint32_t JunkBytes;          /* 0xE8 */
    uint32_t LastOpcode;         /* 0xEC */
    uint32_t LastCoreStatus;     /* 0xF0 FM_STATUS of the last failing step */
    uint32_t RdsGroups;          /* 0xF4 */
    uint32_t RdsBadBlocks;       /* 0xF8 */
    uint32_t EventsDropped;      /* 0xFC */
} MTK_FM_DIAG;

#define MTK_FM_DIAG_BYTES 0x100U
typedef char MtkFmDiagSize[sizeof(MTK_FM_DIAG) == MTK_FM_DIAG_BYTES ? 1 : -1];
typedef char MtkFmDiagGeneration[offsetof(MTK_FM_DIAG, RadioGeneration) == 0x48 ? 1 : -1];
typedef char MtkFmDiagClock[offsetof(MTK_FM_DIAG, Clock) == 0x70 ? 1 : -1];
typedef char MtkFmDiagCounters[offsetof(MTK_FM_DIAG, PowerUps) == 0xA0 ? 1 : -1];

#endif
