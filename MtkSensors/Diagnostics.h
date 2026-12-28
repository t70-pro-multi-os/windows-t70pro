/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SENSORS_DIAGNOSTICS_H
#define MTK_SENSORS_DIAGNOSTICS_H

#include <stddef.h>
#include <stdint.h>

/*
 * Passive record of the sensor hub driver, REG_BINARY "MtkSensorsDiag" under
 * the device's Device Parameters\MtkSensors key. It is written on every stage
 * change and when a counter reaches a power of two; records made while a
 * registry write waits are merged. It never changes driver behaviour.
 * Platforms/Teclast/t70proPkg/Tools/decode-sensors-diag.py decodes it. Little
 * endian, fixed offsets; a new layout gets a new version.
 */
#define MTK_SENSORS_DIAG_MAGIC 0x44534E53U /* "SNSD" */
#define MTK_SENSORS_DIAG_VERSION 6U

typedef enum {
    MtkSnsStageNone = 0,
    MtkSnsStageResources = 1,  /* resources validated and mapped */
    MtkSnsStageInterrupt = 2,  /* interrupt object created */
    MtkSnsStageReady = 3,      /* hub answered READY */
    MtkSnsStageShare = 4,      /* six rings initialised and shared */
    MtkSnsStageTimeSync = 5,
    MtkSnsStageList = 6,       /* sensor list read */
    MtkSnsStageConfig = 7,     /* calibration restored */
    MtkSnsStageSensors = 8,    /* SensorsCx sensors created */
    MtkSnsStageD0 = 9,         /* running in D0 */
    MtkSnsStageDx = 10,        /* left D0 */
    MtkSnsStageReleased = 11,
} MTK_SNS_STAGE;

typedef struct {
    uint32_t Magic;              /* 0x00 */
    uint16_t Version;            /* 0x04 */
    uint16_t Bytes;              /* 0x06 */
    uint32_t Writes;             /* 0x08 records since start */
    uint32_t Stage;              /* 0x0C MTK_SNS_STAGE reached */
    int32_t StageStatus;         /* 0x10 NTSTATUS of the current stage */
    uint32_t FailedStage;        /* 0x14 first stage that failed */
    int32_t FailedStatus;        /* 0x18 */
    uint32_t ListMask[3];        /* 0x1C hub types 0..95 in the sensor list */
    uint32_t CreatedMask;        /* 0x28 Windows sensors created (MTK_WIN_SENSOR bits) */
    uint32_t StartedMask;        /* 0x2C */
    uint32_t EnabledMask;        /* 0x30 Windows sensors enabled on the hub */
    uint32_t Interrupts;         /* 0x34 */
    uint32_t Acks;               /* 0x38 accepted control acknowledgements */
    uint32_t AckTimeouts;        /* 0x3C */
    uint32_t Refused;            /* 0x40 negative firmware status */
    uint32_t Notifies;           /* 0x44 */
    uint32_t DataNotifies;       /* 0x48 DATA, FULL and both SUPER variants */
    uint32_t Items;              /* 0x4C data-ring items read */
    uint32_t ItemsSkipped;       /* 0x50 undecodable or unknown */
    uint32_t RingCorrupt;        /* 0x54 impossible write position */
    uint32_t OtherDropped;       /* 0x58 super/debug/foreign notifications */
    uint32_t Reports;            /* 0x5C samples handed to SensorsCx */
    int32_t LastFirmwareStatus;  /* 0x60 last nonzero int8 status */
    uint32_t LastCommand;        /* 0x64 hub type << 8 | command of the last control */
    uint32_t ReadyWaitMs;        /* 0x68 READY notify to READY reply */
    uint32_t D0Entries;          /* 0x6C */
    uint32_t D0Exits;            /* 0x70 */
    uint32_t ListCount;          /* 0x74 accepted list entries */
    uint64_t DataPhys;           /* 0x78 */
    uint32_t DataBytes;          /* 0x80 */
    uint32_t AuxBytes;           /* 0x84 */
    uint64_t AuxPhys;            /* 0x88 */
    uint32_t Readies;            /* 0x90 READY notifications after start-up */
    uint32_t CalibrationSaves;   /* 0x94 CalNN values stored */
    uint32_t LastNotify;         /* 0x98 hub type << 8 | command of the last notify */
    uint32_t TickMs;             /* 0x9C low 32 bits of GetTickCount64 at the write */
    uint32_t RequestedWakeMask;  /* 0xA0 */
    uint32_t ArmedWakeMask;      /* 0xA4 */
    int32_t WakeArmStatus;       /* 0xA8 */
    uint32_t WakeSignals;        /* 0xAC WDF wake callbacks */
    uint32_t AwakeTransactions;  /* 0xB0 acquired SCP awake votes */
    int32_t AwakeAcquireStatus;  /* 0xB4 transport from SPM0 */
    int32_t AwakeReleaseStatus;  /* 0xB8 */
    uint32_t AwakeErrors;        /* 0xBC failed open, acquire or release */
    int32_t AwakeOpenStatus;     /* 0xC0 SPM interface lookup/open status */
    uint32_t AwakeAcquireRequests; /* 0xC4 acquire IOCTLs issued */
    uint32_t ReadyTxCount;       /* 0xC8 READY interrupts sent to the SCP */
    int32_t ReadyTxStatus;       /* 0xCC result of the last attempt to send READY */
    uint32_t ReadyTxHeader;      /* 0xD0 first outgoing word read back before trigger */
    uint32_t ReadyTxSet;         /* 0xD4 outgoing pending register just after trigger */
    uint32_t ReadyWaitTxSet;     /* 0xD8 outgoing pending register after waiting */
    uint32_t ReadyWaitRxSet;     /* 0xDC incoming pending register after waiting */
    uint32_t ListRequests;       /* 0xE0 requests attempted, including timeouts */
    uint32_t ListReplies;        /* 0xE4 structurally valid list replies */
    /* Indexed by wire type. The legacy masks above keep the original kind order. */
    uint32_t ZeroGainMask[3];    /* 0xE8 types seen with missing scale */
    uint32_t CreatedByType[3];   /* 0xF4 SensorsCx objects, including vendor reports */
    uint32_t ReportedByType[3];  /* 0x100 types handed to SensorsCx */
    uint32_t RegistrationFailed[3]; /* 0x10C unresolved per-sensor failures */
    int32_t LastRegistrationStatus; /* 0x118 last registration error */
    uint32_t LastRegistrationType;  /* 0x11C hub type for that error */
} MTK_SENSORS_DIAG;

#define MTK_SENSORS_DIAG_BYTES 0x120U

typedef char MtkSensorsDiagSize[sizeof(MTK_SENSORS_DIAG) == MTK_SENSORS_DIAG_BYTES ? 1 : -1];
typedef char MtkSensorsDiagStage[offsetof(MTK_SENSORS_DIAG, Stage) == 0x0C ? 1 : -1];
typedef char MtkSensorsDiagList[offsetof(MTK_SENSORS_DIAG, ListMask) == 0x1C ? 1 : -1];
typedef char MtkSensorsDiagReports[offsetof(MTK_SENSORS_DIAG, Reports) == 0x5C ? 1 : -1];
typedef char MtkSensorsDiagData[offsetof(MTK_SENSORS_DIAG, DataPhys) == 0x78 ? 1 : -1];
typedef char MtkSensorsDiagAux[offsetof(MTK_SENSORS_DIAG, AuxPhys) == 0x88 ? 1 : -1];
typedef char MtkSensorsDiagTick[offsetof(MTK_SENSORS_DIAG, TickMs) == 0x9C ? 1 : -1];
typedef char MtkSensorsDiagCatalog[offsetof(MTK_SENSORS_DIAG, ListRequests) == 0xE0 ? 1 : -1];
typedef char MtkSensorsDiagWake[offsetof(MTK_SENSORS_DIAG, RequestedWakeMask) == 0xA0 ? 1 : -1];

#endif
