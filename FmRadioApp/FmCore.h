// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef FM_CORE_H
#define FM_CORE_H
/*
 * The radio controller: turns user actions, MtkFm events, antenna changes
 * and request completions into one MtkFm request at a time. It makes no
 * Windows call; the app runs each request on its I/O thread with the
 * request's time limit and hands the completion back.
 *
 * Request shapes used against MtkFmIo.h (version 1); lengths are exact:
 *   GET_INFO   out MTK_FM_INFO
 *   POWER      in MTK_FM_POWER_PARAM, no output
 *   TUNE       in MTK_FM_TUNE_PARAM, no output
 *   SEEK       in MTK_FM_SEEK_PARAM, out MTK_FM_STATUS (the station found;
 *              no station is ERROR_NOT_FOUND, the start frequency restored)
 *   SCAN       in MTK_FM_SEEK_PARAM (Up 0, Wrap 0), out MTK_FM_SCAN_RESULT;
 *              the frequency does not change
 *   GET_STATUS out MTK_FM_STATUS
 *   SET_AUDIO  in MTK_FM_AUDIO_PARAM, no output
 *   GET_RDS    out MTK_FM_RDS
 *   WAIT_EVENT out MTK_FM_EVENT (kept pending by the I/O thread)
 * GET_AF is not used: a list of other frequencies of the station helps
 * only a receiver that follows it, which MtkFm does not do.
 */
#include "FmLogic.h"

enum {
    FM_CMD_NONE = 0,
    FM_CMD_GET_INFO,
    FM_CMD_POWER_ON,
    FM_CMD_POWER_OFF,
    FM_CMD_TUNE,
    FM_CMD_SEEK,
    FM_CMD_SCAN,
    FM_CMD_GET_STATUS,
    FM_CMD_SET_AUDIO,
    FM_CMD_GET_RDS,
    FM_CMD_COUNT
};

enum {
    FM_RES_OK = 0,
    FM_RES_CANCELLED,
    FM_RES_TIMEOUT,
    FM_RES_NOT_FOUND,
    FM_RES_GONE,
    FM_RES_BUSY,
    FM_RES_NOT_POWERED, /* STATUS_INVALID_DEVICE_STATE: the receiver is off */
    FM_RES_RESET,       /* STATUS_CONNECTION_RESET: CONN restarted, receiver off */
    FM_RES_FAILED
};

/* Status line texts; the app's string table holds them at 1000 + value. */
enum {
    FM_MSG_NONE = 0,
    FM_MSG_NO_DEVICE,
    FM_MSG_DEVICE_BUSY,
    FM_MSG_DEVICE_GONE,
    FM_MSG_DEVICE_VERSION,
    FM_MSG_DEVICE_ERROR,
    FM_MSG_NEED_ANTENNA,
    FM_MSG_ANTENNA_UNKNOWN,
    FM_MSG_ANTENNA_REMOVED,
    FM_MSG_POWERING_ON,
    FM_MSG_OFF,
    FM_MSG_POWER_FAILED,
    FM_MSG_TUNE_FAILED,
    FM_MSG_SEEKING,
    FM_MSG_SEEK_NONE,
    FM_MSG_SCANNING,
    FM_MSG_SCAN_DONE,       /* argument: stations found */
    FM_MSG_SCAN_NONE,
    FM_MSG_SCAN_FAILED,
    FM_MSG_CANCELLED,
    FM_MSG_RESET_RETRY,
    FM_MSG_RESET_GAVE_UP,
    FM_MSG_STOPPED,
    FM_MSG_SHORT_ANTENNA,
    FM_MSG_DEVICE_DENIED,
    FM_MSG_CORE_COUNT
};

#define FM_CHANGED_UI 0x1u
#define FM_CHANGED_SCAN 0x2u
#define FM_CHANGED_RDS 0x4u
#define FM_CHANGED_MESSAGE 0x8u
#define FM_CHANGED_POWER 0x10u
#define FM_CHANGED_FREQUENCY 0x20u

#define FM_RESET_RETRIES 3u
#define FM_RESET_STABLE_MS 60000u
#define FM_STATUS_POLL_MS 2000u
#define FM_INFO_ATTEMPTS 3u
/* Search budgets passed to MtkFm (its defaults; at most 60 s and 120 s) and
 * the margin the I/O thread adds before it cancels the request itself. */
#define FM_SEEK_TIMEOUT_MS 10000u
#define FM_SCAN_TIMEOUT_MS 30000u
#define FM_SEARCH_MARGIN_MS 3000u

typedef struct {
    uint32_t Type;
    uint32_t Epoch;
    uint32_t Ioctl;
    uint32_t TimeoutMs;
    uint32_t InBytes;
    uint32_t OutBytes;
    union {
        MTK_FM_POWER_PARAM Power;
        MTK_FM_TUNE_PARAM Tune;
        MTK_FM_SEEK_PARAM Seek;
        MTK_FM_AUDIO_PARAM Audio;
    } In;
} FmCommand;

typedef struct {
    uint32_t Type;
    uint32_t Epoch;
    uint32_t Result;     /* FM_RES_* */
    uint32_t Win32Error;
    uint32_t Bytes;      /* output bytes returned */
    union {
        MTK_FM_INFO Info;
        MTK_FM_STATUS Status;
        MTK_FM_SCAN_RESULT Scan;
        MTK_FM_RDS Rds;
    } Out;
} FmCommandResult;

enum { FM_OP_NONE = 0, FM_OP_TUNE, FM_OP_SEEK, FM_OP_SCAN };

typedef struct {
    /* device */
    uint32_t DeviceOpen;
    uint32_t Epoch;
    uint32_t HaveInfo;
    uint32_t InfoFailures;
    uint32_t Broken;
    MTK_FM_INFO Info;
    FmBand Band;
    uint32_t SpacingKHz;
    /* radio */
    uint32_t Powered;
    uint32_t WantOn;
    uint32_t AutoOffAntenna;
    int Antenna;
    uint32_t FrequencyKHz;
    uint32_t Mute;
    uint32_t Mono;
    uint32_t Deemphasis75; /* 75 us (Korea, Americas) instead of 50 us */
    /* the next user operation and the request in flight */
    uint32_t UserOp;
    uint32_t UserOpKHz;
    uint32_t UserOpUp;
    uint32_t InFlight;
    uint32_t InFlightKHz;
    uint32_t CancelWanted;
    uint32_t CancelSent;
    uint32_t AudioDirty;
    uint32_t StatusDirty;
    uint32_t RdsDirty;
    /* receiver state */
    MTK_FM_STATUS Status;
    uint32_t HaveStatus;
    ULONGLONG Generation;
    uint32_t HaveGeneration;
    FmChar Ps[FM_PS_CHARS];
    FmChar Rt[65];
    uint32_t RdsFlags;
    ULONGLONG LastSequence;
    uint32_t HaveSequence;
    uint32_t ResetRetries;
    uint32_t PowerOnAtMs;
    uint32_t LastStatusMs;
    /* scan result for the station list (FM_CHANGED_SCAN) */
    uint32_t ScanCount;
    ULONG ScanFound[MTK_FM_SCAN_MAX];
    /* status line */
    uint32_t Message;
    uint32_t MessageArg;
    uint32_t Changed;
} FmCore;

uint32_t FmResultFromWin32(uint32_t error, int deadlinePassed);

void FmCoreInit(FmCore *core, uint32_t frequencyKHz, uint32_t spacingKHz, uint32_t mono, int startOn);
void FmCoreDeviceOpened(FmCore *core);
/* Why the device did not open: not there, held by another app (it will
 * be retried), or not allowed for this user. */
enum { FM_OPEN_ABSENT = 0, FM_OPEN_BUSY, FM_OPEN_DENIED };
void FmCoreDeviceOpenFailed(FmCore *core, int why);
void FmCoreDeviceGone(FmCore *core);
void FmCoreSetAntenna(FmCore *core, int antenna);
int FmCoreAntennaOk(const FmCore *core);

void FmCoreUserPower(FmCore *core, int on); /* 1 on, 0 off, -1 toggle */
void FmCoreUserTune(FmCore *core, uint32_t kHz);
void FmCoreUserPlay(FmCore *core, uint32_t kHz); /* tune, and switch on */
void FmCoreUserStep(FmCore *core, int up);
void FmCoreUserSeek(FmCore *core, int up);
void FmCoreUserScan(FmCore *core);
void FmCoreUserCancel(FmCore *core);
void FmCoreUserAudio(FmCore *core, uint32_t mute, uint32_t mono);
void FmCoreUserSpacing(FmCore *core, uint32_t spacingKHz);
void FmCoreUserDeemphasis(FmCore *core, uint32_t us75);

int FmCoreNextCommand(FmCore *core, FmCommand *command);
int FmCoreTakeCancel(FmCore *core);
void FmCoreCommandDone(FmCore *core, const FmCommandResult *result, uint32_t nowMs);
void FmCoreEvent(FmCore *core, const MTK_FM_EVENT *event, uint32_t nowMs);
void FmCoreTick(FmCore *core, uint32_t nowMs);
uint32_t FmCoreTakeChanges(FmCore *core);
int FmCoreBusy(const FmCore *core); /* seek or scan running */
/* Whether the FM capture stream may run. MtkAudio's order: capture starts
 * after POWER (On=1) succeeded and stops before POWER (On=0) or before the
 * MtkFm handle closes. The app stops capture whenever this is 0, and
 * before it sends a POWER request or closes the handle. */
int FmCoreAudioShouldRun(const FmCore *core);

#endif
