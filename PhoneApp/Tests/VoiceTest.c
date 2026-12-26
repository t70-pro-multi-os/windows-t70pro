/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Wire the actual controller to the actual modem session. Substitute only
 * the OS calls, CCIF peer and the physical audio endpoints. */
#include "../SpeechClient.h"
#include "../../MtkWwan/MdmVoice.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>

static bool frames;
static const uint8_t on[16] = {255,255,255,255, 0,0,0x20,0xaf, 4,0,0,128};
static const uint8_t off[16] = {255,255,255,255, 0,0,0x21,0xaf, 4,0,1,128};
static struct {
    MDM_VOICE modem;
    MDM_PHONE_STATUS phone;
    SPEECH_CLIENT client;
    uint64_t now;
    uint32_t call, route;
    unsigned opens, closes, starts, stops, sends, posts, checks, fault;
    bool mic, speaker, mute, busy, missing, noReply, badRate;
} t;

static VOICE_WRITE sendFrame(void *user, uint8_t *p, uint32_t n)
{
    assert(user == &t);
    ++t.sends;
    if (t.busy) return VoiceNoSpace;
    assert(p[8] == 5 && !p[9] && !p[10] && !p[11]);
    if (n == 150) {
        const uint8_t header[22] = {0,0,0,0, 150,0,0,0, 5,0,0,0, 134,0,0x20,0x2f, 0xa2,0xa2,25,0,128,0};
        assert(!memcmp(p, header, 22));
        uint8_t expected[128] = {0};
        expected[2] = 3;
        expected[10] = t.route == VOICE_WIRED ? 6 : 0;
        expected[18] = 2;
        expected[84] = 2;
        assert(!memcmp(p + 22, expected, sizeof(expected)));
    } else {
        const uint8_t stop[16] = {255,255,255,255, 0,0,0x21,0x2f, 5};
        assert(n == sizeof(stop) && !memcmp(p, stop, sizeof(stop)));
    }
    if (frames) assert(fwrite(p, 1, n, stdout) == n);
    ++t.posts;
    return VoicePosted;
}

static bool openWave(void *user)
{
    assert(user == &t && t.opens == t.closes);
    if (t.missing) return false;
    ++t.opens;
    return true;
}

static void closeWave(void *user)
{
    assert(user == &t && t.opens == t.closes + 1);
    ++t.closes;
    t.speaker = t.mic = t.mute = false;
}

static bool modem(void *user, const VOICE_REQUEST *q, VOICE_REPLY *r)
{
    assert(user == &t);
    if (t.noReply) return false;
    bool ok = MdmVoiceRequest(&t.modem, t.call, t.phone.Sequence, 42, q, r, t.now);
    if (ok && t.badRate && r->Phase == VOICE_ACCEPTED) r->Rate = 16000;
    return ok;
}

static bool audio(void *user, const MTK_SPEECH_REQUEST *r)
{
    assert(user == &t && t.opens == t.closes + 1 && r->Version == 1);
    if (r->Action == t.fault) return false;
    if (r->Action == MTK_SPEECH_PROBE) {
        assert(!t.mic && !r->PcmRate && r->Flags == (t.route == VOICE_SPEAKER ? 2U : 0U));
    } else if (r->Action == MTK_SPEECH_START) {
        assert(!t.mic && r->PcmRate == 48000 && t.modem.Step == VoiceRunning);
        assert(r->Flags == (t.route == VOICE_SPEAKER ? 3U : 1U));
        ++t.starts;
        t.speaker = t.route == VOICE_SPEAKER;
        t.mic = true;
    } else {
        assert((t.mic || r->Action == MTK_SPEECH_STOP) && !r->Flags && !r->PcmRate);
        switch (r->Action) {
        case MTK_SPEECH_STOP: ++t.stops; t.mic = t.speaker = false; break;
        case MTK_SPEECH_CHECK: ++t.checks; break;
        case MTK_SPEECH_MUTE: t.mute = true; break;
        case MTK_SPEECH_UNMUTE: t.mute = false; break;
        default: assert(false);
        }
    }
    return true;
}

static const SPEECH_PORT io = {&t, openWave, modem, audio, closeWave};
static void tick(void) { MdmVoiceService(&t.modem, t.call, t.now, sendFrame, &t); }
static void run(LINK_COMMAND c)
{
    SpeechClientStep(&t.client, &io, &t.phone, c, t.phone.Sequence, t.now);
    tick();
}
static void rx(const uint8_t *p)
{
    MdmVoiceReceive(&t.modem, p, 16, t.now);
}
static void init(uint32_t route)
{
    memset(&t, 0, sizeof(t));
    t.phone = (MDM_PHONE_STATUS){.Version=1, .State=MDM_PHONE_STATE_ACTIVE, .Sequence=35};
    t.call = 5; t.now = 100; t.route = route;
    assert(MdmVoiceDeadline(&t.modem) == UINT64_MAX);
}
static void start(uint32_t route)
{
    init(route);
    run(route == VOICE_WIRED ? LinkWired : LinkSpeaker);
    assert(t.modem.Step == VoiceWaitOn && t.client.View.Phase == AudioWaiting && !t.mic);
}
static void disconnected(void)
{
    assert(!t.mic && !t.speaker && t.opens == t.closes && t.client.View.Phase == AudioOff);
}

int main(int argc, char **argv)
{
    frames = argc == 2 && !strcmp(argv[1], "--frames");
    for (unsigned route = 1; route <= 2; ++route) {
        start(route);
        uint8_t packet[32] = {0};
        memcpy(packet, on, 16);
        for (unsigned n = 0; n < 16; ++n)
            MdmVoiceReceive(&t.modem, packet, n, t.now);
        packet[8] = 5; rx(packet);
        packet[8] = 4; packet[6] = 0x2b; rx(packet);
        packet[6] = 0x20; packet[0] = 0; rx(packet);
        assert(t.modem.Step == VoiceWaitOn);
        run(LinkPoll);
        assert(!t.starts && !t.mic && t.posts == 1);
        VOICE_REQUEST q = {1, VOICE_KEEP, 0, route, t.client.Lease};
        VOICE_REPLY r;
        assert(!MdmVoiceRequest(&t.modem, t.call, 35, 43, &q, &r, t.now));
        ++q.Lease;
        assert(!MdmVoiceRequest(&t.modem, t.call, 35, 42, &q, &r, t.now));
        t.now += 20; rx(on); run(LinkPoll);
        assert(t.client.View.Phase == AudioLive && t.mic && t.speaker == (route == 2));
        t.now += 1000; run(LinkMute);
        assert(t.mute && t.client.View.Phase == AudioMuted);
        t.phone.Sequence++; /* unrelated SMS notification */
        t.now += 1200; run(LinkUnmute);
        assert(!t.mute && t.starts == 1 && t.checks == 3);
        ++t.call; /* call index reused before the UI polled */
        run(LinkPoll);
        disconnected();
        assert(t.posts == 2 && t.stops == 1 && t.modem.Step == VoiceWaitOff);
        rx(on); assert(t.modem.Step == VoiceWaitOff);
        rx(off); assert(t.modem.Step == VoiceIdle);
    }
    if (frames) return 0;
    init(1);
    SpeechClientStep(&t.client, &io, &t.phone, LinkWired, 34, t.now);
    assert(!t.opens && !t.posts && t.client.View.Error == LinkStale);
    t.phone.State = MDM_PHONE_STATE_RINGING; run(LinkSpeaker);
    assert(!t.opens && !t.posts);
    init(1); t.missing = true; run(LinkWired); disconnected(); assert(!t.posts);
    init(1); t.fault = MTK_SPEECH_PROBE; run(LinkWired); disconnected(); assert(!t.posts);
    init(1); t.busy = true; run(LinkWired);
    assert(t.sends == 1 && t.posts == 0 && MdmVoiceDeadline(&t.modem) == 110);
    t.now = 109; tick(); assert(t.sends == 1);
    t.now = 110; t.busy = false; tick();
    assert(t.posts == 1 && t.modem.Step == VoiceWaitOn);
    t.now += 3000; rx(on); run(LinkPoll);
    disconnected(); assert(!t.starts && t.posts == 2);
    t.now += 3000; tick(); assert(t.modem.Step == VoiceQuarantined);
    run(LinkWired); disconnected(); assert(t.posts == 2);
    MdmVoiceReset(&t.modem); assert(t.modem.Step == VoiceIdle);
    start(1); rx(off); run(LinkPoll); disconnected(); assert(!t.starts);
    start(1); rx(on); t.badRate = true; run(LinkPoll); disconnected(); assert(!t.starts);
    start(2); run(LinkStop); rx(on); run(LinkPoll); disconnected(); assert(!t.starts);
    start(2); rx(on); run(LinkPoll); t.now += 4500; tick();
    assert(t.modem.Step == VoiceWaitOff && t.modem.Failure == VOICE_EXPIRED);
    run(LinkPoll); disconnected();
    for (unsigned fault = 1; fault <= 5; ++fault) {
        start(1); rx(on); t.fault = fault;
        run(LinkPoll);
        if (fault == 3 || fault == 4) run(LinkMute);
        if (fault == 4) run(LinkUnmute);
        if (fault == 5) run(LinkStop);
        disconnected();
        assert(t.posts == 2 && t.modem.Step == VoiceWaitOff);
        if (fault == MTK_SPEECH_START) assert(t.stops == 1);
    }
    start(1);
    uint8_t payload[26] = {0,0,0,0, 26,0,0,0, 4,0,0,128, 10,0,0x20,0xaf, 0x34,0x12};
    payload[20] = 1; MdmVoiceReceive(&t.modem, payload, 26, t.now);
    assert(t.modem.Step == VoiceWaitOn);
    payload[20] = 0; MdmVoiceReceive(&t.modem, payload, 26, t.now);
    run(LinkPoll); assert(t.mic);
    t.noReply = true; run(LinkPoll); disconnected();
    start(2); rx(on); run(LinkPoll); assert(t.mic && t.speaker);
    t.phone.Pending = MDM_PHONE_ACTION_HANGUP;
    run(LinkPoll); disconnected(); assert(t.posts == 2);
    puts("Speech controller: both routes, framing, ACK order, leases, mute, failure and disconnect passed");
    return 0;
}
