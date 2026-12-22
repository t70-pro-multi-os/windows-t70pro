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
    MdmDiagStageStartDeviceBusy = 14
} MDM_DIAG_STAGE;

typedef enum {
    MdmDiagSubNone = 0,
    MdmDiagSubHifAcquire = 1,
    MdmDiagSubHifStartPlatform = 2,
    MdmDiagSubHifCcifClocks = 3,
    MdmDiagSubHifCcifReset = 4,
    MdmDiagSubHifDpmaifClocks = 5,
    MdmDiagSubHifDpmaifReset = 6,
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
    MdmDiagSubPowerBootRails = 23
} MDM_DIAG_SUBSTEP;

typedef enum {
    MdmDiagSmemNone = 0,
    MdmDiagSmemNormal = 1,
    MdmDiagSmemException = 2,
    MdmDiagSmemPlan = 3, /* MtkMdm <= 0.1.5.14 clear plan only */
    MdmDiagSmemSpan = 4  /* MtkMdm <= 0.1.5.14 clear plan only */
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
    uint32_t BootState;
    uint32_t BootDetail;
    uint32_t PowerStep;
    uint32_t PowerStatus;
    uint32_t LastValue;
    uint32_t BromResult;
    uint32_t BootStatus0;
    uint32_t SmemReason;
    uint32_t SmemPlanResult;
    uint32_t SmemIndex;
    uint32_t SmemRegion;
    uint64_t SmemBase;
    uint32_t SmemBytes;
    uint32_t BootRailsStatus;
    uint32_t Hs1Bytes;
    uint32_t ExceptionChannels;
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
