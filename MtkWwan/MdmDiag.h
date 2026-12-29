/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_DIAG_H
#define MTK_MDM_DIAG_H
#include <stdint.h>

/* Persisted under Device Parameters (PLUGPLAY_REGKEY_DEVICE). Never renumber. */
typedef enum {
    MdmDiagStageNone = 0,
    MdmDiagStagePrepareResources = 1,
    MdmDiagStagePrepareHandoff = 2,
    MdmDiagStagePreparePowerBind = 3,
    MdmDiagStagePrepareFs = 4,
    MdmDiagStagePrepareData = 5,
    MdmDiagStageBootPrmWait = 6,
    MdmDiagStageBootHif = 7,
    MdmDiagStageBootPower = 8,
    MdmDiagStageBootWaitHs1 = 9,
    MdmDiagStageBootWaitHs2 = 10,
    MdmDiagStageReady = 11,
    MdmDiagStageServiceFault = 12,
    MdmDiagStagePreparePowerPdo = 13,
    MdmDiagStageStartDeviceBusy = 14,
    MdmDiagStageBootImport = 15 /* the NVRAM copy and md1drdi, or the wait for the disk */
} MDM_DIAG_STAGE;

typedef enum {
    MdmDiagSubNone = 0,
    MdmDiagSubHifAcquire = 1,
    MdmDiagSubHifStartPlatform = 2,
    MdmDiagSubHifCcifClocks = 3,
    MdmDiagSubHifCcifReset = 4,
    MdmDiagSubHifDpmaifClocks = 5,
    MdmDiagSubHifDpmaifReset = 6, /* MtkMdm <= 0.1.5.24 only: stock resets at the stop */
    MdmDiagSubHifDpmaifWakeup = 7,
    MdmDiagSubHifSramReset = 8,
    MdmDiagSubHifStartData = 9,
    MdmDiagSubHifRelease = 10,
    MdmDiagSubPowerSmemPlan = 11,
    MdmDiagSubPowerCcifInit = 12,
    MdmDiagSubPowerDbm = 13,
    MdmDiagSubPowerAcquire = 14,
    MdmDiagSubPowerOn = 15,
    MdmDiagSubPowerLetGo = 16,
    MdmDiagSubPowerRelease = 17,
    MdmDiagSubHifSmemPlan = 18,
    MdmDiagSubHifCcifInit = 19,
    MdmDiagSubPowerStartPlatform = 20,
    MdmDiagSubServiceDataFailed = 21,
    MdmDiagSubServiceControlFault = 22,
    MdmDiagSubPowerBootRails = 23,
    MdmDiagSubServiceMuxFailed = 24
} MDM_DIAG_SUBSTEP;

typedef enum {
    MdmDiagSmemNone = 0,
    MdmDiagSmemNormal = 1,
    MdmDiagSmemException = 2,
    MdmDiagSmemPlan = 3, /* MtkMdm <= 0.1.5.14 clear plan only */
    MdmDiagSmemSpan = 4, /* MtkMdm <= 0.1.5.14 clear plan only */
    MdmDiagSmemCcb = 5
} MDM_DIAG_SMEM_REASON;

typedef struct {
    uint32_t Stage;
    uint32_t Status;
    uint32_t Substep;
    uint32_t PrmStatus;
    uint64_t PrmEfiStatus;
    uint32_t PrmCompleted;
    uint32_t PrmRequest;
    uint32_t PrmArgument;
    uint32_t AcquireStatus;
    uint32_t PowerReleaseCount;
    uint32_t PowerReleaseStatus;
    uint32_t FirstPowerReleaseFailureStatus;
    uint32_t BootResult;
    uint32_t RuntimeStatus;
    uint32_t RuntimeBuildStatus; /* MTK_MD_RT_STATUS; ~0 = no memory region or seed */
    uint32_t BootState;
    uint32_t BootDetail;
    uint32_t PowerStep;
    uint32_t PowerStatus;
    uint32_t LastValue;
    uint32_t BromResult;
    uint32_t BootStatus0;       /* before the first power-off */
    uint32_t BootStatus1;
    uint32_t ColdOffStep;
    uint32_t ReleaseStatus0;    /* right after the boot slave enable */
    uint32_t ReleaseStatus1;
    uint32_t SmemReason;
    uint32_t SmemRegion;
    uint64_t SmemBase;
    uint32_t SmemBytes;
    uint32_t BootRailsStatus;
    uint32_t Hs1Bytes;
    uint32_t Hs1TimeDetail;     /* ms from the release to handshake 1 */
    uint32_t WaitTimeDetail;    /* ms from the release to handshake 2 or failure */
    uint32_t ExceptionChannels;
    uint32_t ForceAssertReason; /* MD_FORCE_ASSERT_TYPE this driver raised */
    uint32_t SequenceGapDetail; /* channel << 16 | last good number */
    uint32_t RingErrorStatus;   /* queue << 16 | MTK_CCIF_HIF_STATUS */
    uint32_t SystemMessageDetail; /* the last one without a handler */
    uint32_t NvImportStatus;    /* MdmDiskImportNvram */
    uint32_t NvImportCount;
    uint64_t FsRequestFlags;    /* bit = op - 0x1001 */
    uint32_t FsRequestCount;
    uint32_t FsRejectedCount;
    uint32_t FsLastRequest;
    uint32_t FsFailedRequest;
    uint32_t FsFailedStatus;
    uint32_t RpcRequestFlags;   /* bit = op - 0x4001 */
    uint32_t RpcLastRequest;
    uint32_t RpcRefusedRequest;
    uint32_t DrdiStatus;        /* 1 = copied, ~0 = refused */
    uint32_t DrdiLoadStatus;    /* MdmDiskLoadDrdi */
    uint32_t BootNotifyPending; /* unnotified CCIF queues at the end of startup */
    uint32_t BootNotifyDeferred;
    uint32_t BootNotifyKicks;
    uint32_t DataAllocationStage;
    uint32_t DataAllocationIndex;
    uint32_t DataAllocationBytes;
    uint32_t BootLastReplyMs;
    uint32_t DrdiLoadMs;       /* storage calls before modem release */
    uint32_t BootFsServiceMs;  /* handling file requests while waiting for HS2 */
} MDM_DIAG;

static inline uint32_t MdmDiagStageFromBootState(uint32_t BootState)
{
    switch (BootState) {
    case 2: return MdmDiagStageBootHif;      /* MtkMdBootHifStart */
    case 3: return MdmDiagStageBootPower;    /* MtkMdBootPowerStart */
    case 4: return MdmDiagStageBootWaitHs1;  /* MtkMdBootWaitHs1 */
    case 5: return MdmDiagStageBootWaitHs2;  /* MtkMdBootWaitHs2 */
    case 6: return MdmDiagStageReady;        /* MtkMdBootReady */
    default: return MdmDiagStageNone;
    }
}
#endif
