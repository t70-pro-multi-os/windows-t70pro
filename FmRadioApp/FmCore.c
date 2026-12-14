// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FmCore.h"

uint32_t FmResultFromWin32(uint32_t error, int deadlinePassed)
{
    switch (error) {
    case 0:
        return FM_RES_OK;
    case 995: /* ERROR_OPERATION_ABORTED */
        return deadlinePassed ? FM_RES_TIMEOUT : FM_RES_CANCELLED;
    case 121:  /* ERROR_SEM_TIMEOUT */
    case 258:  /* WAIT_TIMEOUT */
    case 1460: /* ERROR_TIMEOUT */
        return FM_RES_TIMEOUT;
    case 1168: /* ERROR_NOT_FOUND */
        return FM_RES_NOT_FOUND;
    case 2:    /* ERROR_FILE_NOT_FOUND */
    case 3:    /* ERROR_PATH_NOT_FOUND */
    case 6:    /* ERROR_INVALID_HANDLE */
    case 55:   /* ERROR_DEV_NOT_EXIST */
    case 433:  /* ERROR_NO_SUCH_DEVICE */
    case 1167: /* ERROR_DEVICE_NOT_CONNECTED */
    case 1617: /* ERROR_DEVICE_REMOVED */
        return FM_RES_GONE;
    case 32:   /* ERROR_SHARING_VIOLATION */
    case 170:  /* ERROR_BUSY */
        return FM_RES_BUSY;
    case 22:   /* ERROR_BAD_COMMAND: STATUS_INVALID_DEVICE_STATE */
        return FM_RES_NOT_POWERED;
    case 64:   /* ERROR_NETNAME_DELETED: STATUS_CONNECTION_RESET */
        return FM_RES_RESET;
    default:
        return FM_RES_FAILED;
    }
}

static void FmSay(FmCore *core, uint32_t message, uint32_t arg)
{
    core->Message = message;
    core->MessageArg = arg;
    core->Changed |= FM_CHANGED_MESSAGE | FM_CHANGED_UI;
}

static void FmClearRds(FmCore *core)
{
    if (core->Ps[0] || core->Rt[0] || core->RdsFlags)
        core->Changed |= FM_CHANGED_RDS | FM_CHANGED_UI;
    core->Ps[0] = 0;
    core->Rt[0] = 0;
    core->RdsFlags = 0;
    core->RdsDirty = 0;
}

static void FmClearReceiver(FmCore *core)
{
    FmClearRds(core);
    FmZero(&core->Status, sizeof core->Status);
    core->HaveStatus = 0;
    core->HaveGeneration = 0;
    core->StatusDirty = 0;
    core->AudioDirty = 0;
    core->Changed |= FM_CHANGED_UI;
}

static int FmShortAntenna(const FmCore *core)
{
    return core->HaveInfo && (core->Info.Capabilities & MTK_FM_CAP_SHORT_ANTENNA) != 0;
}

int FmCoreAntennaOk(const FmCore *core)
{
    return core->Antenna != FM_ANTENNA_ABSENT || FmShortAntenna(core);
}

static int FmSeekOrScanInFlight(const FmCore *core)
{
    return core->InFlight == FM_CMD_SEEK || core->InFlight == FM_CMD_SCAN;
}

int FmCoreBusy(const FmCore *core)
{
    return FmSeekOrScanInFlight(core) || core->UserOp == FM_OP_SEEK || core->UserOp == FM_OP_SCAN;
}

int FmCoreAudioShouldRun(const FmCore *core)
{
    return core->DeviceOpen && core->Powered && core->WantOn == 1 && core->InFlight != FM_CMD_POWER_OFF &&
           core->InFlight != FM_CMD_POWER_ON;
}

static void FmCancelSeekScan(FmCore *core)
{
    if (FmSeekOrScanInFlight(core))
        core->CancelWanted = 1;
}

void FmCoreInit(FmCore *core, uint32_t frequencyKHz, uint32_t spacingKHz, uint32_t mono, int startOn)
{
    FmZero(core, sizeof *core);
    core->SpacingKHz = spacingKHz;
    FmBandMake(&core->Band, 0, 0, spacingKHz, 0);
    core->FrequencyKHz = FmBandSnap(&core->Band, frequencyKHz);
    core->Mono = mono ? 1 : 0;
    core->Antenna = FM_ANTENNA_UNKNOWN;
    /* The stock app starts playing when it opens. */
    core->WantOn = startOn ? 1 : 0;
    core->Changed = FM_CHANGED_UI;
}

void FmCoreDeviceOpened(FmCore *core)
{
    core->DeviceOpen = 1;
    core->Epoch++;
    core->HaveInfo = 0;
    core->InfoFailures = 0;
    core->Broken = 0;
    core->Powered = 0; /* a new handle starts with the receiver off */
    core->InFlight = FM_CMD_NONE;
    core->CancelWanted = 0;
    core->CancelSent = 0;
    core->HaveSequence = 0;
    if (core->UserOp != FM_OP_TUNE)
        core->UserOp = FM_OP_NONE;
    FmClearReceiver(core);
    if (core->Message == FM_MSG_NO_DEVICE || core->Message == FM_MSG_DEVICE_GONE ||
        core->Message == FM_MSG_DEVICE_BUSY || core->Message == FM_MSG_DEVICE_DENIED)
        FmSay(core, FM_MSG_NONE, 0);
}

void FmCoreDeviceOpenFailed(FmCore *core, int why)
{
    core->DeviceOpen = 0;
    FmSay(core, why == FM_OPEN_BUSY ? FM_MSG_DEVICE_BUSY : why == FM_OPEN_DENIED ? FM_MSG_DEVICE_DENIED : FM_MSG_NO_DEVICE,
          0);
}

void FmCoreDeviceGone(FmCore *core)
{
    int wasOpen = core->DeviceOpen != 0;
    core->DeviceOpen = 0;
    core->Epoch++; /* completions from the old handle are ignored */
    core->Powered = 0;
    core->HaveInfo = 0;
    core->InFlight = FM_CMD_NONE;
    core->CancelWanted = 0;
    core->CancelSent = 0;
    if (core->UserOp != FM_OP_TUNE)
        core->UserOp = FM_OP_NONE;
    FmClearReceiver(core);
    core->Changed |= FM_CHANGED_POWER;
    /* WantOn stays: the radio comes back on when the device returns. */
    FmSay(core, wasOpen ? FM_MSG_DEVICE_GONE : FM_MSG_NO_DEVICE, 0);
}

void FmCoreSetAntenna(FmCore *core, int antenna)
{
    if (core->Antenna == antenna)
        return;
    core->Antenna = antenna;
    core->Changed |= FM_CHANGED_UI;
    if (antenna == FM_ANTENNA_ABSENT && !FmShortAntenna(core)) {
        if (core->WantOn) {
            /* Without the headset wire there is no antenna: switch off,
             * and on again when it is plugged back in. */
            core->WantOn = 0;
            core->AutoOffAntenna = 1;
            core->UserOp = core->UserOp == FM_OP_TUNE ? FM_OP_TUNE : FM_OP_NONE;
            FmCancelSeekScan(core);
            FmSay(core, core->Powered ? FM_MSG_ANTENNA_REMOVED : FM_MSG_NEED_ANTENNA, 0);
        }
        return;
    }
    if (antenna != FM_ANTENNA_ABSENT && core->AutoOffAntenna) {
        core->AutoOffAntenna = 0;
        core->WantOn = 1;
        FmSay(core, FM_MSG_NONE, 0);
    }
}

void FmCoreUserPower(FmCore *core, int on)
{
    if (on < 0)
        on = !(core->WantOn || core->AutoOffAntenna);
    if (!on) {
        core->WantOn = 0;
        core->AutoOffAntenna = 0;
        if (core->UserOp != FM_OP_TUNE)
            core->UserOp = FM_OP_NONE;
        FmCancelSeekScan(core);
        core->Changed |= FM_CHANGED_UI;
        return;
    }
    if (!FmCoreAntennaOk(core)) {
        /* Plugging the headset in starts the radio, as in the stock app. */
        core->AutoOffAntenna = 1;
        FmSay(core, FM_MSG_NEED_ANTENNA, 0);
        return;
    }
    core->AutoOffAntenna = 0;
    if (!core->WantOn) {
        core->WantOn = 1;
        core->ResetRetries = 0;
    }
    core->Changed |= FM_CHANGED_UI;
    if (!core->DeviceOpen)
        FmSay(core, core->Message == FM_MSG_DEVICE_BUSY || core->Message == FM_MSG_DEVICE_DENIED ? core->Message
                                                                                                 : FM_MSG_NO_DEVICE,
              0);
}

void FmCoreUserTune(FmCore *core, uint32_t kHz)
{
    uint32_t k = FmBandSnap(&core->Band, kHz);
    if (k != core->FrequencyKHz) {
        core->FrequencyKHz = k;
        FmClearRds(core);
        core->Changed |= FM_CHANGED_FREQUENCY | FM_CHANGED_UI;
    }
    if (core->WantOn) {
        core->UserOp = FM_OP_TUNE;
        core->UserOpKHz = k;
        FmCancelSeekScan(core);
    }
}

void FmCoreUserPlay(FmCore *core, uint32_t kHz)
{
    FmCoreUserPower(core, 1);
    FmCoreUserTune(core, kHz);
}

void FmCoreUserStep(FmCore *core, int up)
{
    FmCoreUserTune(core, FmBandStep(&core->Band, core->FrequencyKHz, up));
}

void FmCoreUserSeek(FmCore *core, int up)
{
    if (!core->WantOn)
        FmCoreUserPower(core, 1);
    if (!core->WantOn)
        return;
    core->UserOp = FM_OP_SEEK;
    core->UserOpUp = up ? 1 : 0;
    FmCancelSeekScan(core);
    core->Changed |= FM_CHANGED_UI;
}

void FmCoreUserScan(FmCore *core)
{
    if (!core->WantOn)
        FmCoreUserPower(core, 1);
    if (!core->WantOn)
        return;
    core->UserOp = FM_OP_SCAN;
    FmCancelSeekScan(core);
    core->Changed |= FM_CHANGED_UI;
}

void FmCoreUserCancel(FmCore *core)
{
    if (core->UserOp == FM_OP_SEEK || core->UserOp == FM_OP_SCAN)
        core->UserOp = FM_OP_NONE;
    FmCancelSeekScan(core);
    core->Changed |= FM_CHANGED_UI;
}

void FmCoreUserAudio(FmCore *core, uint32_t mute, uint32_t mono)
{
    mute = mute ? 1 : 0;
    mono = mono ? 1 : 0;
    if (mute == core->Mute && mono == core->Mono)
        return;
    core->Mute = mute;
    core->Mono = mono;
    if (core->Powered)
        core->AudioDirty = 1;
    core->Changed |= FM_CHANGED_UI;
}

/* Raster and de-emphasis are power-up parameters: restart the receiver. */
static void FmRestartReceiver(FmCore *core)
{
    if (!core->Powered || !core->WantOn)
        return;
    FmCancelSeekScan(core);
    core->UserOp = FM_OP_TUNE;
    core->UserOpKHz = core->FrequencyKHz;
    core->AutoOffAntenna = 0;
    core->WantOn = 2; /* off, then on again */
}

void FmCoreUserSpacing(FmCore *core, uint32_t spacingKHz)
{
    core->SpacingKHz = spacingKHz;
    FmBandMake(&core->Band, core->HaveInfo ? core->Info.BandMinKHz : 0, core->HaveInfo ? core->Info.BandMaxKHz : 0,
               spacingKHz, core->HaveInfo && (core->Info.Capabilities & MTK_FM_CAP_SPACING_50));
    core->FrequencyKHz = FmBandSnap(&core->Band, core->FrequencyKHz);
    core->Changed |= FM_CHANGED_FREQUENCY | FM_CHANGED_UI;
    FmRestartReceiver(core);
}

void FmCoreUserDeemphasis(FmCore *core, uint32_t us75)
{
    us75 = us75 ? 1 : 0;
    if (us75 == core->Deemphasis75)
        return;
    core->Deemphasis75 = us75;
    core->Changed |= FM_CHANGED_UI;
    FmRestartReceiver(core);
}

static void FmBuild(FmCommand *c, uint32_t type, uint32_t ioctl, uint32_t timeoutMs, uint32_t inBytes, uint32_t outBytes)
{
    FmZero(c, sizeof *c);
    c->Type = type;
    c->Ioctl = ioctl;
    c->TimeoutMs = timeoutMs;
    c->InBytes = inBytes;
    c->OutBytes = outBytes;
}

int FmCoreNextCommand(FmCore *core, FmCommand *c)
{
    if (core->InFlight || !core->DeviceOpen || core->Broken)
        return 0;
    if (!core->HaveInfo) {
        FmBuild(c, FM_CMD_GET_INFO, IOCTL_MTK_FM_GET_INFO, 2000, 0, sizeof(MTK_FM_INFO));
    } else if (core->Powered && (!core->WantOn || core->WantOn == 2)) {
        FmBuild(c, FM_CMD_POWER_OFF, IOCTL_MTK_FM_POWER, 3000, sizeof(MTK_FM_POWER_PARAM), 0);
        c->In.Power.Size = sizeof(MTK_FM_POWER_PARAM);
        c->In.Power.On = 0;
        if (core->WantOn == 2)
            core->WantOn = 1;
    } else if (!core->Powered && core->WantOn) {
        uint32_t k = core->FrequencyKHz;
        if (core->WantOn == 2)
            core->WantOn = 1;
        if (!FmCoreAntennaOk(core)) {
            core->WantOn = 0;
            core->AutoOffAntenna = 1;
            FmSay(core, FM_MSG_NEED_ANTENNA, 0);
            return 0;
        }
        if (core->UserOp == FM_OP_TUNE) {
            k = core->UserOpKHz;
            core->UserOp = FM_OP_NONE;
        }
        k = FmBandSnap(&core->Band, k);
        core->FrequencyKHz = k;
        FmBuild(c, FM_CMD_POWER_ON, IOCTL_MTK_FM_POWER, 8000, sizeof(MTK_FM_POWER_PARAM), 0);
        c->In.Power.Size = sizeof(MTK_FM_POWER_PARAM);
        c->In.Power.On = 1;
        c->In.Power.BandMinKHz = core->Band.MinKHz;
        c->In.Power.BandMaxKHz = core->Band.MaxKHz;
        c->In.Power.SpacingKHz = core->Band.SpacingKHz;
        c->In.Power.FrequencyKHz = k;
        c->In.Power.Flags = ((core->Info.Capabilities & MTK_FM_CAP_RDS) ? MTK_FM_POWER_RDS : 0) |
                            (core->Mono ? MTK_FM_POWER_MONO : 0) |
                            (core->Deemphasis75 ? MTK_FM_POWER_DEEMPHASIS_75 : 0);
        core->InFlightKHz = k;
        if (core->Message != FM_MSG_RESET_RETRY)
            FmSay(core, FM_MSG_POWERING_ON, 0);
    } else if (!core->Powered) {
        return 0;
    } else if (core->AudioDirty) {
        FmBuild(c, FM_CMD_SET_AUDIO, IOCTL_MTK_FM_SET_AUDIO, 2000, sizeof(MTK_FM_AUDIO_PARAM), 0);
        c->In.Audio.Size = sizeof(MTK_FM_AUDIO_PARAM);
        c->In.Audio.Mute = core->Mute;
        /* Full receiver level; the app sets the listening volume on its
         * own output stream. */
        c->In.Audio.Volume = core->Info.MaxVolume;
        c->In.Audio.Mono = core->Mono;
        core->AudioDirty = 0;
    } else if (core->UserOp == FM_OP_TUNE) {
        FmBuild(c, FM_CMD_TUNE, IOCTL_MTK_FM_TUNE, 3000, sizeof(MTK_FM_TUNE_PARAM), 0);
        c->In.Tune.Size = sizeof(MTK_FM_TUNE_PARAM);
        c->In.Tune.FrequencyKHz = core->UserOpKHz;
        core->InFlightKHz = core->UserOpKHz;
        core->UserOp = FM_OP_NONE;
    } else if (core->UserOp == FM_OP_SEEK) {
        FmBuild(c, FM_CMD_SEEK, IOCTL_MTK_FM_SEEK, FM_SEEK_TIMEOUT_MS + FM_SEARCH_MARGIN_MS,
                sizeof(MTK_FM_SEEK_PARAM), sizeof(MTK_FM_STATUS));
        c->In.Seek.Size = sizeof(MTK_FM_SEEK_PARAM);
        c->In.Seek.Up = core->UserOpUp;
        c->In.Seek.Wrap = 1;
        c->In.Seek.TimeoutMs = FM_SEEK_TIMEOUT_MS;
        core->InFlightKHz = core->FrequencyKHz;
        core->UserOp = FM_OP_NONE;
        FmSay(core, FM_MSG_SEEKING, 0);
    } else if (core->UserOp == FM_OP_SCAN) {
        /* The whole band, from the bottom; the receiver stays where it is.
         * The 50 kHz raster has twice the channels. */
        uint32_t budget = core->Band.SpacingKHz == 50 ? 2 * FM_SCAN_TIMEOUT_MS : FM_SCAN_TIMEOUT_MS;
        FmBuild(c, FM_CMD_SCAN, IOCTL_MTK_FM_SCAN, budget + FM_SEARCH_MARGIN_MS, sizeof(MTK_FM_SEEK_PARAM),
                sizeof(MTK_FM_SCAN_RESULT));
        c->In.Seek.Size = sizeof(MTK_FM_SEEK_PARAM);
        c->In.Seek.Up = 0;
        c->In.Seek.Wrap = 0;
        c->In.Seek.TimeoutMs = budget;
        core->UserOp = FM_OP_NONE;
        FmSay(core, FM_MSG_SCANNING, 0);
    } else if (core->StatusDirty) {
        FmBuild(c, FM_CMD_GET_STATUS, IOCTL_MTK_FM_GET_STATUS, 2000, 0, sizeof(MTK_FM_STATUS));
        core->StatusDirty = 0;
    } else if (core->RdsDirty) {
        FmBuild(c, FM_CMD_GET_RDS, IOCTL_MTK_FM_GET_RDS, 2000, 0, sizeof(MTK_FM_RDS));
        core->RdsDirty = 0;
    } else {
        return 0;
    }
    c->Epoch = core->Epoch;
    core->InFlight = c->Type;
    core->CancelWanted = 0;
    core->CancelSent = 0;
    core->Changed |= FM_CHANGED_UI;
    return 1;
}

int FmCoreTakeCancel(FmCore *core)
{
    if (!core->InFlight || !core->CancelWanted || core->CancelSent)
        return 0;
    core->CancelSent = 1;
    return 1;
}

/* Powers the receiver up again after it went off underneath, a bounded
 * number of times; the count starts again once a power-up has lasted. */
static void FmPowerAgain(FmCore *core)
{
    if (!core->WantOn)
        return;
    if (core->ResetRetries >= FM_RESET_RETRIES) {
        core->WantOn = 0;
        FmSay(core, FM_MSG_RESET_GAVE_UP, 0);
        return;
    }
    core->ResetRetries++;
    FmSay(core, FM_MSG_RESET_RETRY, 0);
}

/* The receiver went off without being asked (CONN reset, a request finding
 * it off, or status saying so). Once per power-up. */
static void FmReceiverLost(FmCore *core, uint32_t nowMs)
{
    if (!core->Powered)
        return;
    if ((uint32_t)(nowMs - core->PowerOnAtMs) >= FM_RESET_STABLE_MS)
        core->ResetRetries = 0;
    core->Powered = 0;
    FmClearReceiver(core);
    core->Changed |= FM_CHANGED_POWER;
    if (core->UserOp != FM_OP_TUNE)
        core->UserOp = FM_OP_NONE;
    FmPowerAgain(core);
}

static void FmApplyStatus(FmCore *core, const MTK_FM_STATUS *s, uint32_t nowMs)
{
    core->Status = *s;
    core->HaveStatus = 1;
    core->LastStatusMs = nowMs;
    core->Changed |= FM_CHANGED_UI;
    if (core->HaveGeneration && s->Generation != core->Generation) {
        /* The receiver restarted underneath: apply the audio settings again. */
        core->AudioDirty = 1;
        core->RdsDirty = 1;
    }
    core->Generation = s->Generation;
    core->HaveGeneration = 1;
    if (core->UserOp != FM_OP_TUNE && s->FrequencyKHz >= core->Band.MinKHz && s->FrequencyKHz <= core->Band.MaxKHz &&
        s->FrequencyKHz != core->FrequencyKHz) {
        core->FrequencyKHz = s->FrequencyKHz;
        FmClearRds(core);
        core->Changed |= FM_CHANGED_FREQUENCY;
    }
}

static void FmApplyRds(FmCore *core, const MTK_FM_RDS *r)
{
    FmChar ps[FM_PS_CHARS], rt[65];
    ps[0] = 0;
    rt[0] = 0;
    if (r->Flags & MTK_FM_RDS_PS)
        FmRdsToText(ps, FM_PS_CHARS, r->Ps, sizeof r->Ps);
    if (r->Flags & MTK_FM_RDS_RT)
        FmRdsToText(rt, sizeof rt / sizeof rt[0], r->Rt, sizeof r->Rt);
    if (!FmStrEq(ps, core->Ps) || !FmStrEq(rt, core->Rt) || r->Flags != core->RdsFlags) {
        FmStrCopy(core->Ps, FM_PS_CHARS, ps);
        FmStrCopy(core->Rt, sizeof core->Rt / sizeof core->Rt[0], rt);
        core->RdsFlags = r->Flags;
        core->Changed |= FM_CHANGED_RDS | FM_CHANGED_UI;
    }
}

static int FmOutputOk(const FmCommandResult *r, uint32_t bytes)
{
    return r->Result == FM_RES_OK && r->Bytes >= bytes;
}

void FmCoreCommandDone(FmCore *core, const FmCommandResult *r, uint32_t nowMs)
{
    uint32_t type;
    int replaced;
    if (r->Epoch != core->Epoch || !core->InFlight || r->Type != core->InFlight)
        return;
    type = core->InFlight;
    core->InFlight = FM_CMD_NONE;
    core->CancelWanted = 0;
    core->CancelSent = 0;
    core->Changed |= FM_CHANGED_UI;
    replaced = core->UserOp != FM_OP_NONE || !core->WantOn;

    if ((r->Result == FM_RES_NOT_POWERED || r->Result == FM_RES_RESET) && type != FM_CMD_POWER_ON &&
        type != FM_CMD_POWER_OFF) {
        FmReceiverLost(core, nowMs);
        return;
    }

    switch (type) {
    case FM_CMD_GET_INFO:
        if (FmOutputOk(r, sizeof(MTK_FM_INFO)) && r->Out.Info.Size >= sizeof(MTK_FM_INFO)) {
            if (r->Out.Info.Version != MTK_FM_IO_VERSION) {
                core->Broken = 1;
                FmSay(core, FM_MSG_DEVICE_VERSION, 0);
                break;
            }
            core->Info = r->Out.Info;
            core->HaveInfo = 1;
            FmBandMake(&core->Band, core->Info.BandMinKHz, core->Info.BandMaxKHz, core->SpacingKHz,
                       (core->Info.Capabilities & MTK_FM_CAP_SPACING_50) != 0);
            core->FrequencyKHz = FmBandSnap(&core->Band, core->FrequencyKHz);
            core->Changed |= FM_CHANGED_FREQUENCY;
            if (core->Antenna == FM_ANTENNA_ABSENT && FmShortAntenna(core) && core->AutoOffAntenna) {
                core->AutoOffAntenna = 0;
                core->WantOn = 1;
            }
            break;
        }
        if (++core->InfoFailures >= FM_INFO_ATTEMPTS) {
            core->Broken = 1;
            FmSay(core, FM_MSG_DEVICE_ERROR, 0);
        }
        break;

    case FM_CMD_POWER_ON:
        if (r->Result == FM_RES_OK) {
            core->Powered = 1;
            core->PowerOnAtMs = nowMs;
            core->AudioDirty = 1;
            core->StatusDirty = 1;
            core->HaveGeneration = 0;
            FmClearRds(core);
            core->Changed |= FM_CHANGED_POWER;
            if (!core->WantOn)
                break; /* switched off meanwhile: the next request powers down */
            if (core->Antenna == FM_ANTENNA_UNKNOWN)
                FmSay(core, FM_MSG_ANTENNA_UNKNOWN, 0);
            else if (core->Antenna == FM_ANTENNA_ABSENT)
                FmSay(core, FM_MSG_SHORT_ANTENNA, 0);
            else
                FmSay(core, FM_MSG_NONE, 0);
            break;
        }
        if (r->Result == FM_RES_RESET) {
            /* CONN restarted during power-up: the receiver is off; again. */
            FmPowerAgain(core);
            break;
        }
        /* A request that timed out or was cancelled leaves the receiver
         * state unknown: power it down. */
        core->Powered = r->Result == FM_RES_TIMEOUT || r->Result == FM_RES_CANCELLED;
        core->WantOn = 0;
        FmSay(core, FM_MSG_POWER_FAILED, 0);
        break;

    case FM_CMD_POWER_OFF:
        core->Powered = 0;
        FmClearReceiver(core);
        core->Changed |= FM_CHANGED_POWER;
        if (!core->WantOn && (core->Message == FM_MSG_NONE || core->Message == FM_MSG_POWERING_ON ||
                              core->Message == FM_MSG_ANTENNA_UNKNOWN || core->Message == FM_MSG_SHORT_ANTENNA))
            FmSay(core, FM_MSG_OFF, 0);
        break;

    case FM_CMD_TUNE:
        if (r->Result == FM_RES_OK) {
            if (core->UserOp != FM_OP_TUNE && core->FrequencyKHz != core->InFlightKHz) {
                core->FrequencyKHz = core->InFlightKHz;
                FmClearRds(core);
                core->Changed |= FM_CHANGED_FREQUENCY;
            }
        } else if (core->Powered && r->Result != FM_RES_CANCELLED) {
            FmSay(core, FM_MSG_TUNE_FAILED, 0);
        }
        core->StatusDirty = 1;
        break;

    case FM_CMD_SEEK:
        if (FmOutputOk(r, sizeof(MTK_FM_STATUS))) {
            uint32_t found = r->Out.Status.FrequencyKHz;
            FmApplyStatus(core, &r->Out.Status, nowMs);
            FmSay(core, found == core->InFlightKHz ? FM_MSG_SEEK_NONE : FM_MSG_NONE, 0);
            break;
        }
        core->StatusDirty = 1;
        if (!core->Powered)
            break;
        if (r->Result == FM_RES_CANCELLED)
            FmSay(core, replaced ? FM_MSG_NONE : FM_MSG_CANCELLED, 0);
        else
            FmSay(core, FM_MSG_SEEK_NONE, 0);
        break;

    case FM_CMD_SCAN:
        if (FmOutputOk(r, sizeof(MTK_FM_SCAN_RESULT))) {
            uint32_t n = r->Out.Scan.Count, i;
            if (n > MTK_FM_SCAN_MAX)
                n = MTK_FM_SCAN_MAX;
            core->ScanCount = n;
            for (i = 0; i < n; i++)
                core->ScanFound[i] = r->Out.Scan.FrequencyKHz[i];
            core->Changed |= FM_CHANGED_SCAN;
            FmSay(core, n ? FM_MSG_SCAN_DONE : FM_MSG_SCAN_NONE, n);
        } else if (core->Powered) {
            if (r->Result == FM_RES_CANCELLED)
                FmSay(core, replaced ? FM_MSG_NONE : FM_MSG_CANCELLED, 0);
            else
                FmSay(core, FM_MSG_SCAN_FAILED, 0);
        }
        /* The scan left the receiver on its frequency, success or not. */
        core->StatusDirty = 1;
        break;

    case FM_CMD_GET_STATUS:
        if (FmOutputOk(r, sizeof(MTK_FM_STATUS))) {
            if (!r->Out.Status.Powered && core->Powered) {
                FmReceiverLost(core, nowMs);
                break;
            }
            FmApplyStatus(core, &r->Out.Status, nowMs);
        } else {
            core->LastStatusMs = nowMs;
        }
        break;

    case FM_CMD_GET_RDS:
        if (FmOutputOk(r, sizeof(MTK_FM_RDS)))
            FmApplyRds(core, &r->Out.Rds);
        break;

    default:
        break;
    }
}

void FmCoreEvent(FmCore *core, const MTK_FM_EVENT *event, uint32_t nowMs)
{
    if (!core->DeviceOpen)
        return;
    if (core->HaveSequence && event->Sequence > core->LastSequence + 1 && core->Powered) {
        /* Events were merged: read everything again. */
        core->StatusDirty = 1;
        core->RdsDirty = 1;
    }
    core->LastSequence = event->Sequence;
    core->HaveSequence = 1;
    switch (event->Type) {
    case MTK_FM_EVENT_TUNED:
        if (core->Powered) {
            FmClearRds(core);
            core->StatusDirty = 1;
        }
        break;
    case MTK_FM_EVENT_RDS:
        if (core->Powered)
            core->RdsDirty = 1;
        break;
    case MTK_FM_EVENT_SIGNAL:
        if (core->Powered)
            core->StatusDirty = 1;
        break;
    case MTK_FM_EVENT_RESET:
        /* One reset also fails the request in flight, and its event may
         * come after the receiver is up again: the status decides. */
        if (core->Powered)
            core->StatusDirty = 1;
        break;
    case MTK_FM_EVENT_STOPPED:
        core->Powered = 0;
        FmClearReceiver(core);
        core->Changed |= FM_CHANGED_POWER;
        if (core->UserOp != FM_OP_TUNE)
            core->UserOp = FM_OP_NONE;
        if (core->WantOn) {
            core->WantOn = 0;
            FmSay(core, FM_MSG_STOPPED, 0);
        }
        break;
    default:
        break;
    }
}

void FmCoreTick(FmCore *core, uint32_t nowMs)
{
    if (core->Powered && !core->StatusDirty && (uint32_t)(nowMs - core->LastStatusMs) >= FM_STATUS_POLL_MS)
        core->StatusDirty = 1;
}

uint32_t FmCoreTakeChanges(FmCore *core)
{
    uint32_t c = core->Changed;
    core->Changed = 0;
    return c;
}
