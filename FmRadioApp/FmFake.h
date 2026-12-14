// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef FM_FAKE_H
#define FM_FAKE_H
/*
 * A fake MtkFm device for the tests: it answers FmCommand requests the way
 * MtkFmIo.h describes the driver (exact lengths, searches that restore the
 * start frequency, scans that leave it, Generation per power-up), checks
 * every request against the header (IOCTL code, buffer sizes, Size fields,
 * band and raster, search budgets, power state) and counts protocol
 * violations instead of failing silently.
 */
#include "FmCore.h"

#define FM_FAKE_STATIONS_MAX 16u

typedef struct {
    MTK_FM_INFO Info;
    uint32_t Powered;
    uint32_t FrequencyKHz;
    uint32_t MinKHz;
    uint32_t MaxKHz;
    uint32_t SpacingKHz;
    uint32_t PowerFlags;
    uint32_t Mute;
    uint32_t Volume;
    uint32_t Mono;
    uint32_t StationCount;
    uint32_t Stations[FM_FAKE_STATIONS_MAX];
    ULONGLONG Generation;
    ULONGLONG Sequence;
    MTK_FM_RDS Rds;
    uint32_t OffUnderneath;  /* the test switched the receiver off: requests that
                                need it get STATUS_INVALID_DEVICE_STATE, not a violation */
    uint32_t Calls[FM_CMD_COUNT];
    uint32_t FailType;       /* the next request of this type fails ... */
    uint32_t FailError;      /* ... with this Win32 error */
    uint32_t FailDeadline;   /* ... after the app's deadline cancelled it */
    uint32_t Violations;
    uint32_t LastViolationType;
} FmFake;

void FmFakeInit(FmFake *fake);
void FmFakeAddStation(FmFake *fake, uint32_t kHz);
void FmFakeExecute(FmFake *fake, const FmCommand *command, FmCommandResult *result);
void FmFakeEvent(FmFake *fake, uint32_t type, MTK_FM_EVENT *event);
void FmFakeReset(FmFake *fake, MTK_FM_EVENT *event); /* CONN reset: receiver off */

#endif
