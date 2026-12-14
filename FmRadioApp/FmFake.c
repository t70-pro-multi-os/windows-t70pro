// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FmFake.h"

void FmFakeInit(FmFake *fake)
{
    FmZero(fake, sizeof *fake);
    fake->Info.Size = sizeof(MTK_FM_INFO);
    fake->Info.Version = MTK_FM_IO_VERSION;
    fake->Info.Capabilities = MTK_FM_CAP_RDS | MTK_FM_CAP_STEREO | MTK_FM_CAP_SEEK | MTK_FM_CAP_SCAN;
    fake->Info.ChipId = 0x6631;
    fake->Info.BandMinKHz = 87500;
    fake->Info.BandMaxKHz = 108000;
    fake->Info.MaxVolume = 15;
}

void FmFakeAddStation(FmFake *fake, uint32_t kHz)
{
    if (fake->StationCount < FM_FAKE_STATIONS_MAX)
        fake->Stations[fake->StationCount++] = kHz;
}

static int FmFakeIsStation(const FmFake *fake, uint32_t kHz)
{
    uint32_t i;
    for (i = 0; i < fake->StationCount; i++)
        if (fake->Stations[i] == kHz)
            return 1;
    return 0;
}

static void FmFakeViolation(FmFake *fake, const FmCommand *c, FmCommandResult *r, uint32_t error)
{
    fake->Violations++;
    fake->LastViolationType = c->Type;
    r->Win32Error = error;
    r->Result = FmResultFromWin32(error, 0);
    r->Bytes = 0;
}

static int FmFakeInBand(const FmFake *fake, uint32_t kHz)
{
    return kHz >= fake->MinKHz && kHz <= fake->MaxKHz && (kHz - fake->MinKHz) % fake->SpacingKHz == 0;
}

static void FmFakeStatus(const FmFake *fake, MTK_FM_STATUS *s)
{
    int station = fake->Powered && FmFakeIsStation(fake, fake->FrequencyKHz);
    FmZero(s, sizeof *s);
    s->Size = sizeof *s;
    s->Powered = fake->Powered;
    s->FrequencyKHz = fake->FrequencyKHz;
    s->RssiDbm = station ? -60 : -105;
    s->Stereo = station && !fake->Mono;
    s->Muted = fake->Mute;
    s->Volume = fake->Volume;
    s->RdsSync = station;
    s->Generation = fake->Generation;
}

void FmFakeExecute(FmFake *fake, const FmCommand *c, FmCommandResult *r)
{
    static const uint32_t ioctls[FM_CMD_COUNT] = {
        0, IOCTL_MTK_FM_GET_INFO, IOCTL_MTK_FM_POWER, IOCTL_MTK_FM_POWER, IOCTL_MTK_FM_TUNE, IOCTL_MTK_FM_SEEK,
        IOCTL_MTK_FM_SCAN, IOCTL_MTK_FM_GET_STATUS, IOCTL_MTK_FM_SET_AUDIO, IOCTL_MTK_FM_GET_RDS};
    static const uint32_t inBytes[FM_CMD_COUNT] = {
        0, 0, sizeof(MTK_FM_POWER_PARAM), sizeof(MTK_FM_POWER_PARAM), sizeof(MTK_FM_TUNE_PARAM),
        sizeof(MTK_FM_SEEK_PARAM), sizeof(MTK_FM_SEEK_PARAM), 0, sizeof(MTK_FM_AUDIO_PARAM), 0};
    static const uint32_t outBytes[FM_CMD_COUNT] = {
        0, sizeof(MTK_FM_INFO), 0, 0, 0, sizeof(MTK_FM_STATUS), sizeof(MTK_FM_SCAN_RESULT), sizeof(MTK_FM_STATUS), 0,
        sizeof(MTK_FM_RDS)};

    FmZero(r, sizeof *r);
    r->Type = c->Type;
    r->Epoch = c->Epoch;
    if (c->Type == FM_CMD_NONE || c->Type >= FM_CMD_COUNT || c->Ioctl != ioctls[c->Type] || !c->TimeoutMs) {
        FmFakeViolation(fake, c, r, 87); /* ERROR_INVALID_PARAMETER */
        return;
    }
    /* Exact lengths: a short output is STATUS_BUFFER_TOO_SMALL, any other
     * mismatch STATUS_INVALID_PARAMETER. */
    if (c->OutBytes < outBytes[c->Type] && c->InBytes == inBytes[c->Type]) {
        FmFakeViolation(fake, c, r, 122); /* ERROR_INSUFFICIENT_BUFFER */
        return;
    }
    if (c->InBytes != inBytes[c->Type] || c->OutBytes != outBytes[c->Type]) {
        FmFakeViolation(fake, c, r, 87);
        return;
    }
    fake->Calls[c->Type]++;
    if (!fake->Powered && c->Type != FM_CMD_GET_INFO && c->Type != FM_CMD_POWER_ON && c->Type != FM_CMD_POWER_OFF &&
        c->Type != FM_CMD_GET_STATUS) {
        if (fake->OffUnderneath) {
            r->Win32Error = 22; /* ERROR_BAD_COMMAND: STATUS_INVALID_DEVICE_STATE */
            r->Result = FmResultFromWin32(22, 0);
        } else {
            FmFakeViolation(fake, c, r, 22);
        }
        return;
    }
    if (fake->FailType == c->Type) {
        fake->FailType = FM_CMD_NONE;
        r->Win32Error = fake->FailError;
        r->Result = FmResultFromWin32(fake->FailError, (int)fake->FailDeadline);
        fake->FailDeadline = 0;
        return;
    }
    switch (c->Type) {
    case FM_CMD_GET_INFO:
        r->Out.Info = fake->Info;
        r->Bytes = sizeof(MTK_FM_INFO);
        break;
    case FM_CMD_POWER_ON: {
        const MTK_FM_POWER_PARAM *p = &c->In.Power;
        int spacingOk = p->SpacingKHz == 100 || p->SpacingKHz == 200 ||
                        (p->SpacingKHz == 50 && (fake->Info.Capabilities & MTK_FM_CAP_SPACING_50));
        if (p->Size != sizeof *p || p->On != 1 || fake->Powered || !spacingOk || p->BandMinKHz >= p->BandMaxKHz ||
            p->BandMinKHz < fake->Info.BandMinKHz || p->BandMaxKHz > fake->Info.BandMaxKHz ||
            (p->Flags & ~(MTK_FM_POWER_RDS | MTK_FM_POWER_MONO | MTK_FM_POWER_DEEMPHASIS_75))) {
            FmFakeViolation(fake, c, r, 87);
            return;
        }
        fake->MinKHz = p->BandMinKHz;
        fake->MaxKHz = p->BandMaxKHz;
        fake->SpacingKHz = p->SpacingKHz;
        if (!FmFakeInBand(fake, p->FrequencyKHz)) {
            FmFakeViolation(fake, c, r, 87);
            return;
        }
        fake->Powered = 1;
        fake->OffUnderneath = 0;
        fake->Generation++;
        fake->FrequencyKHz = p->FrequencyKHz;
        fake->PowerFlags = p->Flags;
        fake->Mono = (p->Flags & MTK_FM_POWER_MONO) != 0;
        break;
    }
    case FM_CMD_POWER_OFF:
        if (c->In.Power.Size != sizeof(MTK_FM_POWER_PARAM) || c->In.Power.On != 0 || !fake->Powered) {
            FmFakeViolation(fake, c, r, 87);
            return;
        }
        fake->Powered = 0;
        break;
    case FM_CMD_TUNE:
        if (c->In.Tune.Size != sizeof(MTK_FM_TUNE_PARAM) || !FmFakeInBand(fake, c->In.Tune.FrequencyKHz)) {
            FmFakeViolation(fake, c, r, 87);
            return;
        }
        fake->FrequencyKHz = c->In.Tune.FrequencyKHz;
        break;
    case FM_CMD_SEEK: {
        uint32_t f = fake->FrequencyKHz, i, channels;
        if (c->In.Seek.Size != sizeof(MTK_FM_SEEK_PARAM) || c->In.Seek.Up > 1 || c->In.Seek.Wrap > 1 ||
            c->In.Seek.TimeoutMs > 60000 || c->TimeoutMs <= (c->In.Seek.TimeoutMs ? c->In.Seek.TimeoutMs : 10000)) {
            FmFakeViolation(fake, c, r, 87);
            return;
        }
        /* Every other channel, then the start again (a wrapped search may
         * come back to the only station). */
        channels = (fake->MaxKHz - fake->MinKHz) / fake->SpacingKHz + 1;
        for (i = 0; i < channels; i++) {
            if (c->In.Seek.Up)
                f = f + fake->SpacingKHz > fake->MaxKHz ? (c->In.Seek.Wrap ? fake->MinKHz : f) : f + fake->SpacingKHz;
            else
                f = f < fake->MinKHz + fake->SpacingKHz ? (c->In.Seek.Wrap ? fake->MaxKHz : f) : f - fake->SpacingKHz;
            if (FmFakeIsStation(fake, f)) {
                fake->FrequencyKHz = f;
                FmFakeStatus(fake, &r->Out.Status);
                r->Bytes = sizeof(MTK_FM_STATUS);
                r->Result = FM_RES_OK;
                return;
            }
        }
        /* Nothing found: back on the start frequency, and a failure. */
        r->Win32Error = 1168; /* ERROR_NOT_FOUND */
        r->Result = FmResultFromWin32(1168, 0);
        return;
    }
    case FM_CMD_SCAN: {
        uint32_t i, j, n = 0;
        if (c->In.Seek.Size != sizeof(MTK_FM_SEEK_PARAM) || c->In.Seek.Up || c->In.Seek.Wrap ||
            c->In.Seek.TimeoutMs > 120000 || c->TimeoutMs <= (c->In.Seek.TimeoutMs ? c->In.Seek.TimeoutMs : 30000)) {
            FmFakeViolation(fake, c, r, 87);
            return;
        }
        /* Ascending, at most MTK_FM_SCAN_MAX; the frequency does not change. */
        r->Out.Scan.Size = sizeof(MTK_FM_SCAN_RESULT);
        for (i = 0; i < fake->StationCount; i++) {
            uint32_t k = fake->Stations[i];
            if (!FmFakeInBand(fake, k) || n == MTK_FM_SCAN_MAX)
                continue;
            for (j = n; j > 0 && r->Out.Scan.FrequencyKHz[j - 1] > k; j--)
                r->Out.Scan.FrequencyKHz[j] = r->Out.Scan.FrequencyKHz[j - 1];
            r->Out.Scan.FrequencyKHz[j] = k;
            n++;
        }
        r->Out.Scan.Count = n;
        r->Bytes = sizeof(MTK_FM_SCAN_RESULT);
        break;
    }
    case FM_CMD_GET_STATUS:
        FmFakeStatus(fake, &r->Out.Status);
        r->Bytes = sizeof(MTK_FM_STATUS);
        break;
    case FM_CMD_SET_AUDIO:
        if (c->In.Audio.Size != sizeof(MTK_FM_AUDIO_PARAM) || c->In.Audio.Volume > fake->Info.MaxVolume ||
            c->In.Audio.Mute > 1 || c->In.Audio.Mono > 1) {
            FmFakeViolation(fake, c, r, 87);
            return;
        }
        fake->Mute = c->In.Audio.Mute;
        fake->Volume = c->In.Audio.Volume;
        fake->Mono = c->In.Audio.Mono;
        break;
    case FM_CMD_GET_RDS:
        r->Out.Rds = fake->Rds;
        r->Out.Rds.Size = sizeof(MTK_FM_RDS);
        r->Bytes = sizeof(MTK_FM_RDS);
        break;
    default:
        break;
    }
    r->Result = FM_RES_OK;
}

void FmFakeEvent(FmFake *fake, uint32_t type, MTK_FM_EVENT *event)
{
    FmZero(event, sizeof *event);
    event->Size = sizeof *event;
    event->Type = type;
    event->Sequence = ++fake->Sequence;
}

void FmFakeReset(FmFake *fake, MTK_FM_EVENT *event)
{
    fake->Powered = 0;
    fake->OffUnderneath = 1;
    FmFakeEvent(fake, MTK_FM_EVENT_RESET, event);
}
