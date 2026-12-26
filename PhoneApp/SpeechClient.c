/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SpeechClient.h"

static bool Control(const SPEECH_PORT *io, uint32_t command, uint32_t route)
{
    MTK_SPEECH_REQUEST r = {MTK_SPEECH_VERSION, command, 0, 0};
    if (command == MTK_SPEECH_START || command == MTK_SPEECH_PROBE) {
        if (route == VOICE_SPEAKER) r.Flags |= MTK_SPEECH_SPEAKER;
        if (command == MTK_SPEECH_START) {
            r.Flags |= MTK_SPEECH_MD1_PCM2_READY;
            r.PcmRate = VOICE_RATE;
        }
    }
    return io->Audio(io->Context, &r);
}

static bool Exchange(SPEECH_CLIENT *s, const SPEECH_PORT *io, uint32_t action,
                     uint32_t sequence, VOICE_REPLY *reply)
{
    VOICE_REQUEST r = {VOICE_VERSION, action, sequence, s->View.Route, s->Lease};
    *reply = (VOICE_REPLY){0};
    if (!io->Modem(io->Context, &r, reply) || reply->Version != VOICE_VERSION ||
        !reply->Lease || reply->Reserved || reply->Route != r.Route ||
        (r.Lease && r.Lease != reply->Lease)) return false;
    s->Lease = reply->Lease;
    return true;
}

static void Release(SPEECH_CLIENT *s, const SPEECH_PORT *io, LINK_ERROR error)
{
    /* Disconnect the physical microphone first. File cleanup is also a
     * release path, including when STOP itself fails during device removal. */
    if (s->Open) {
        if (s->Started && !Control(io, MTK_SPEECH_STOP, 0)) error = LinkRelease;
        io->Close(io->Context);
    }
    if (s->Lease) {
        VOICE_REPLY reply;
        if (!Exchange(s, io, VOICE_END, 0, &reply) && !error) error = LinkRelease;
    }
    *s = (SPEECH_CLIENT){0};
    s->View.Error = error;
}

void SpeechClientStep(SPEECH_CLIENT *s, const SPEECH_PORT *io,
                      const MDM_PHONE_STATUS *phone, LINK_COMMAND command,
                      uint32_t sequence, uint64_t now)
{
    if (command == LinkStop || !phone || phone->Version != MDM_PHONE_VERSION ||
        phone->State != MDM_PHONE_STATE_ACTIVE || phone->Pending == MDM_PHONE_ACTION_HANGUP) {
        if (s->Open || s->Lease || command != LinkPoll || !phone || phone->State != MDM_PHONE_STATE_ACTIVE)
            Release(s, io, LinkOk);
        return;
    }
    if (s->View.Phase == AudioOff) {
        if (command != LinkWired && command != LinkSpeaker) return;
        if (phone->Pending || phone->Sequence != sequence) {
            s->View.Error = LinkStale;
            return;
        }
        s->View.Route = command == LinkWired ? VOICE_WIRED : VOICE_SPEAKER;
        s->Open = io->Open(io->Context);
        if (!s->Open || !Control(io, MTK_SPEECH_PROBE, s->View.Route)) {
            Release(s, io, LinkNoOutput);
            return;
        }
        VOICE_REPLY reply;
        if (!Exchange(s, io, VOICE_BEGIN, sequence, &reply) ||
            reply.Phase != VOICE_STARTING || reply.Failure || reply.Rate) {
            Release(s, io, LinkNoModem);
            return;
        }
        s->View.Phase = AudioWaiting;
        s->View.Error = LinkOk;
        s->WaitUntil = now + 4000U;
        return;
    }
    VOICE_REPLY reply;
    if (!Exchange(s, io, VOICE_KEEP, 0, &reply)) {
        Release(s, io, LinkLost);
        return;
    }
    if ((s->View.Phase == AudioWaiting && now >= s->WaitUntil) ||
        reply.Failure == VOICE_TIMED_OUT || reply.Failure == VOICE_EXPIRED) {
        Release(s, io, LinkTimeout);
        return;
    }
    if (reply.Phase == VOICE_STARTING && !reply.Failure && !reply.Rate &&
        s->View.Phase == AudioWaiting) return;
    if (reply.Phase != VOICE_ACCEPTED || reply.Failure || reply.Rate != VOICE_RATE) {
        Release(s, io, reply.Failure == VOICE_LOST_CALL ? LinkLost : LinkUnsupported);
        return;
    }
    if (s->View.Phase == AudioWaiting) {
        /* This is the only production path that asserts MD1_PCM2_READY.
         * The lease covers the route, a fresh call list and the paired ACK
         * to our 48 kHz request. No fallback to the public speaker. */
        /* START can fail after partial hardware setup. The same file must
         * issue STOP even when the completion status is an error. */
        s->Started = true;
        if (!Control(io, MTK_SPEECH_START, s->View.Route)) {
            Release(s, io, LinkNoAudio);
            return;
        }
        s->View.Phase = AudioLive;
    }
    if (!Control(io, MTK_SPEECH_CHECK, 0)) {
        Release(s, io, LinkNoAudio);
        return;
    }
    if (command == LinkMute || command == LinkUnmute) {
        if (!Control(io, command == LinkMute ? MTK_SPEECH_MUTE : MTK_SPEECH_UNMUTE, 0)) {
            Release(s, io, LinkNoAudio);
            return;
        }
        s->View.Phase = command == LinkMute ? AudioMuted : AudioLive;
    }
}
