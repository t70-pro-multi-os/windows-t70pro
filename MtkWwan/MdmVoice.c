/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdmVoice.h"
#include <string.h>

/* Stock SpeechMessengerNormal, port_dev_write, ccci_aud. All values
 * are little endian. CCIF fills in the per-channel sequence/assert. */
#define SPH_ON  0x2f20U
#define SPH_OFF 0x2f21U
#define ACK_ON  0xaf20U
#define ACK_OFF 0xaf21U
#define QUEUE_MS 250U
#define ACK_MS 3000U
#define LEASE_MS 4500U

static uint32_t Read16(const uint8_t *p) { return p[0] | ((uint32_t)p[1] << 8); }
static void Put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint32_t Encode(uint8_t *p, bool start, uint32_t route)
{
    memset(p, 0, MD_VOICE_ON_BYTES);
    Put16(p + 8, MD_VOICE_TX);
    if (!start) {
        memset(p, 0xff, 4);
        Put16(p + 6, SPH_OFF);
        return MD_VOICE_OFF_BYTES;
    }
    Put16(p + 4, MD_VOICE_ON_BYTES);
    Put16(p + 12, 134); /* inline payload and six bytes of speech header */
    Put16(p + 14, SPH_ON);
    Put16(p + 16, 0xa2a2);
    Put16(p + 18, 0x19);
    Put16(p + 20, 128);
    /* Normal MD1 call, non-Bluetooth, no AP DSP, no shared tuning
     * tables, no SmartPA echo-reference stream. Never copy Android
     * pointers or calibration into a request. See VOICE.md. */
    uint8_t *info = p + 22;
    info[2] = 3; /* sph_sample_rate_value_to_enum(48000) */
    Put16(info + 10, route == VOICE_WIRED ? 6 : 0);
    /* 0x0d stays zero for normal calls. Only scenario 2 copies the loopback delay. */
    Put16(info + 0x12, 2); /* speechEnhancementMaskWrapper(0), no optional features */
    info[0x54] = 2; /* two physical amplifiers */
    return MD_VOICE_ON_BYTES;
}

void MdmVoiceReset(MDM_VOICE *v)
{
    uint64_t lease = v->Lease;
    memset(v, 0, sizeof(*v));
    v->Lease = lease;
}

static void End(MDM_VOICE *v, uint32_t reason, uint64_t now)
{
    if (v->Step == VoiceIdle || v->Step >= VoicePostOff) return;
    if (!v->Failure) v->Failure = reason;
    v->Expires = 0;
    if (v->Step == VoicePostOn) {
        /* A full queue never consumed the frame. */
        v->Step = VoiceIdle;
        v->Due = v->RetryAt = 0;
    } else {
        v->Step = VoicePostOff;
        v->RetryAt = now;
        v->Due = now + QUEUE_MS;
    }
}

static void Check(MDM_VOICE *v, uint32_t call, uint64_t now)
{
    if (v->Step == VoiceIdle || v->Step == VoiceQuarantined) return;
    if (v->Step < VoicePostOff) {
        if (!call || v->Call != call) End(v, VOICE_LOST_CALL, now);
        else if (now >= v->Expires) End(v, VOICE_EXPIRED, now);
        else if (v->Step != VoiceRunning && now >= v->Due) End(v, VOICE_TIMED_OUT, now);
    } else if (now >= v->Due) {
        /* No transaction number in the mailbox. A missing stop ACK must
         * never allow a late ON response to authorize a different call. */
        v->Step = VoiceQuarantined;
        v->Failure = VOICE_UNCERTAIN;
    }
}

bool MdmVoiceRequest(MDM_VOICE *v, uint32_t call, uint32_t sequence, uint32_t owner,
                     const VOICE_REQUEST *r, VOICE_REPLY *reply, uint64_t now)
{
    if (!owner || r->Version != VOICE_VERSION) return false;
    Check(v, call, now);
    if (r->Action == VOICE_BEGIN) {
        if (!call || r->Sequence != sequence || r->Lease || v->Step != VoiceIdle ||
            (r->Route != VOICE_WIRED && r->Route != VOICE_SPEAKER)) return false;
        MdmVoiceReset(v);
        v->Call = call;
        v->Owner = owner;
        v->Route = r->Route;
        v->Lease = v->Lease < now ? now : v->Lease + 1U;
        if (!v->Lease) ++v->Lease;
        v->Step = VoicePostOn;
        v->Due = now + QUEUE_MS;
        v->RetryAt = now;
        v->Expires = now + LEASE_MS;
    } else {
        if (!r->Lease || r->Lease != v->Lease || owner != v->Owner ||
            r->Route != v->Route || r->Sequence) return false;
        if (r->Action == VOICE_END) End(v, 0, now);
        else if (r->Action == VOICE_KEEP) {
            if (v->Step > VoiceIdle && v->Step < VoicePostOff) v->Expires = now + LEASE_MS;
        } else return false;
    }
    memset(reply, 0, sizeof(*reply));
    reply->Version = VOICE_VERSION;
    reply->Lease = v->Lease;
    reply->Route = v->Route;
    reply->Failure = v->Failure;
    if (v->Failure) reply->Phase = VOICE_FAILED;
    else if (v->Step == VoiceRunning) {
        reply->Phase = VOICE_ACCEPTED;
        reply->Rate = VOICE_RATE;
    } else if (v->Step == VoiceIdle) reply->Phase = VOICE_CLOSED;
    else reply->Phase = v->Step >= VoicePostOff ? VOICE_STOPPING : VOICE_STARTING;
    return true;
}

void MdmVoiceService(MDM_VOICE *v, uint32_t call, uint64_t now, VOICE_TRANSMIT send, void *context)
{
    Check(v, call, now);
    if ((v->Step != VoicePostOn && v->Step != VoicePostOff) || now < v->RetryAt) return;
    bool start = v->Step == VoicePostOn;
    uint8_t packet[MD_VOICE_ON_BYTES];
    uint32_t bytes = Encode(packet, start, v->Route);
    VOICE_WRITE result = send(context, packet, bytes);
    if (result == VoiceNoSpace) {
        v->RetryAt = now + 10U;
    } else if (result != VoicePosted) {
        if (start) End(v, VOICE_TRANSPORT, now);
        else {
            v->Failure = VOICE_UNCERTAIN;
            v->Step = VoiceQuarantined;
        }
    } else {
        v->Step = start ? VoiceWaitOn : VoiceWaitOff;
        v->Due = now + ACK_MS;
        v->RetryAt = 0;
    }
}

uint64_t MdmVoiceDeadline(const MDM_VOICE *v)
{
    if (v->Step == VoiceIdle || v->Step == VoiceQuarantined) return UINT64_MAX;
    uint64_t next = v->Step == VoiceRunning ? v->Expires : v->Due;
    if ((v->Step == VoicePostOn || v->Step == VoicePostOff) && v->RetryAt < next) next = v->RetryAt;
    if (v->Expires && v->Expires < next) next = v->Expires;
    return next;
}

void MdmVoiceReceive(MDM_VOICE *v, const uint8_t *p, uint32_t bytes, uint64_t now)
{
    /* Stock ccciMessageToSpeechMessage has distinct mailbox and inline
     * decoders. Never promote a transmit echo to a modem acknowledgement.
     * ACK identity is the speech message ID, not the CCIF sequence. */
    if (!p || bytes < 16U || Read16(p + 8) != MD_VOICE_RX) return;
    uint32_t id;
    if (bytes == 16U && Read16(p) == 0xffffU && Read16(p + 2) == 0xffffU) {
        id = Read16(p + 6);
    } else {
        if (bytes < 26U || Read16(p) || Read16(p + 2) || Read16(p + 6) ||
            Read16(p + 4) != bytes || Read16(p + 16) != 0x1234U ||
            Read16(p + 20) >= 0xd67U || Read16(p + 20) + 26U != bytes) return;
        id = Read16(p + 14);
    }
    if (id == ACK_ON && v->Step == VoiceWaitOn) {
        Check(v, v->Call, now);
        if (v->Step != VoiceWaitOn) return;
        v->Step = VoiceRunning;
        v->Due = 0;
    } else if (id == ACK_OFF) {
        if (v->Step == VoiceWaitOff) {
            v->Step = VoiceIdle;
            v->Due = v->RetryAt = v->Expires = 0;
        } else if (v->Step == VoiceWaitOn || v->Step == VoiceRunning) {
            End(v, VOICE_REJECTED, now);
        }
    }
}
