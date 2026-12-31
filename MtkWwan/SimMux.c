/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TS 27.010 basic option over CCCI UART2. See SIM-MUX.md for the stock
 * service arguments, RIL pipes and the boundary between raw and framed I/O. */
#include "SimMux.h"
#include "SimIo.h"
#include <string.h>

#define FLAG 0xf9U
#define EA 0x01U
#define CR 0x02U
#define PF 0x10U
#define SABM 0x2fU
#define UA 0x63U
#define DM 0x0fU
#define DISC 0x43U
#define UI 0x03U
#define UIH 0xefU

/* Multiplexer control message types with the command bit cleared. */
#define MCC_NSC 0x11U
#define MCC_TEST 0x21U
#define MCC_FCOFF 0x61U
#define MCC_FCON 0xa1U
#define MCC_CLD 0xc1U
#define MCC_MSC 0xe1U

#define EIND_MS 10000U
#define FIRST_PROBE_MS 1500U
#define AT_MS 5000U
#define SETTLE_MS 1000U
#define T1_MS 500U
#define REOPEN_LOCAL_RETRY_MS 50U
#define REOPEN_LOCAL_MAX_MS 1000U
#define N2 8U
#define FRAME_MS 1000U
#define UART_BYTES 1024U /* MdmControlSendAt */
_Static_assert(SIM_MUX_N1 == 512U, "match the negotiated AT+CMUX frame size");

enum {
    MuxStopped, MuxWaitEind, MuxProbe, MuxEchoOff, MuxEnter, MuxSettle,
    MuxOpening, MuxDual, MuxRaw, MuxFailed
};

/* DSDS table at 0x180e0. Open the control channel, then an event and
 * command pipe per slot. The RIL channel numbers themselves are not DLCIs. */
static const uint8_t Channels[] = {0, 2, 3, 7, 8};
#define CHANNELS (sizeof(Channels) / sizeof(Channels[0]))
_Static_assert(CHANNELS == 1U + 2U * SIM_COUNT, "one pair per SIM");
_Static_assert(sizeof(((SIM_MUX *)0)->Reopen) == (CHANNELS - 1U) * sizeof(SIM_MUX_REOPEN),
               "one recovery timer per non-control channel");

static uint64_t After(uint64_t now, unsigned ms)
{
    return now >= UINT64_MAX - ms ? UINT64_MAX - 1U : now + ms;
}

unsigned SimMuxSlots(const SIM_MUX *m)
{
    if (!m) return 0;
    return m->Phase == MuxDual ? SIM_COUNT : (m->Phase == MuxRaw ? 1U : 0U);
}

bool SimMuxFailed(const SIM_MUX *m)
{
    return m && m->Phase == MuxFailed;
}

void SimMuxGetDiag(const SIM_MUX *m, SIM_MUX_DIAG *out)
{
    if (!out) return;
    if (!m) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = m->Diag;
    out->Phase = (uint32_t)m->Phase;
    out->Opened = (uint32_t)m->Opened;
    out->Attempts = (uint32_t)m->Attempts;
    out->ReadySeen = m->ReadySeen ? 1U : 0U;
}

static void RecordRawByte(SIM_MUX *m, uint8_t b)
{
    if (m->Phase >= MuxDual) return;
    if (m->Diag.RawBytes < SIM_MUX_RAW_TAIL_BYTES) {
        m->Diag.RawTail[m->Diag.RawBytes] = b;
    } else {
        memmove(m->Diag.RawTail, m->Diag.RawTail + 1U, SIM_MUX_RAW_TAIL_BYTES - 1U);
        m->Diag.RawTail[SIM_MUX_RAW_TAIL_BYTES - 1U] = b;
    }
    ++m->Diag.RawBytes;
}

uint64_t SimMuxDeadline(const SIM_MUX *m)
{
    if (!m || m->Phase == MuxStopped) return UINT64_MAX;
    uint64_t due = m->Due < m->FrameDue ? m->Due : m->FrameDue;
    if (m->Phase == MuxDual) {
        for (unsigned i = 0; i < CHANNELS - 1U; ++i) {
            const SIM_MUX_REOPEN *pipe = &m->Reopen[i];
            if (pipe->Due && pipe->Due < due && (!m->FlowOff || pipe->AckPending))
                due = pipe->Due;
        }
    }
    return due;
}

static bool SlotOnline(const SIM_MUX *m, unsigned slot)
{
    return !m->Reopen[slot * 2U].Due && !m->Reopen[slot * 2U + 1U].Due;
}

static void ClearRx(SIM_MUX *m, bool flag)
{
    memset(m->Rx, 0, m->Used);
    m->Used = m->Need = 0;
    m->InFrame = flag;
    m->Overflow = false;
    m->FrameDue = UINT64_MAX;
}

static void Finish(SIM_MUX *m, unsigned phase, uint32_t reason)
{
    if (phase == MuxFailed && !m->Diag.FailReason)
        m->Diag.FailReason = reason;
    m->Phase = phase;
    m->Due = m->FrameDue = UINT64_MAX;
    /* A completed frame can still be borrowed by Receive or Urc.
     * FrameByte clears it immediately after the callback returns. */
    if (!m->Need || m->Used != m->Need) ClearRx(m, false);
}

/* 27.010 5.2.1.6, reflected x^8 + x^2 + x + 1. UIH protects the
 * address, control and length. UI also protects the information field. */
static uint8_t Fcs(const uint8_t *p, size_t n)
{
    unsigned v = 0xffU;
    while (n--) {
        v ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            v = (v >> 1) ^ ((v & 1U) ? 0xe0U : 0U);
    }
    return (uint8_t)(v ^ 0xffU);
}

/* Tx and Rx must not alias. A received frame can synchronously cause
 * either AT engine to write its next command. */
static bool Frame(SIM_MUX *m, unsigned dlci, bool command, uint8_t control,
                  const uint8_t *data, size_t bytes)
{
    uint8_t *p = m->Tx;
    size_t i = 0;
    if (bytes > SIM_MUX_N1) return false;
    p[i++] = FLAG;
    p[i++] = (uint8_t)((dlci << 2) | EA | (command ? CR : 0U));
    p[i++] = control;
    p[i++] = (uint8_t)((bytes << 1) | (bytes < 128U ? EA : 0U));
    if (bytes >= 128U) p[i++] = (uint8_t)(bytes >> 7);
    uint8_t check = Fcs(p + 1, i - 1);
    if (bytes) {
        memcpy(p + i, data, bytes);
        i += bytes;
    }
    p[i++] = check; /* all outgoing data frames are UIH */
    p[i++] = FLAG;
    bool sent = m->Write(m->Context, p, i);
    if (sent) ++m->Diag.TxFrames;
    memset(p, 0, i);
    return sent;
}

bool SimMuxWrite(SIM_MUX *m, unsigned slot, const uint8_t *data, size_t length)
{
    if (!data || !length || slot >= SimMuxSlots(m)) return false;
    if (m->Phase == MuxRaw)
        return length <= UART_BYTES && m->Write(m->Context, data, length);
    unsigned dlci = Channels[2U + 2U * slot];
    if (!SlotOnline(m, slot) || m->FlowOff || (m->Paused & (1U << slot))) return false;

    size_t sent = 0;
    while (sent < length) {
        size_t n = length - sent;
        if (n > SIM_MUX_N1) n = SIM_MUX_N1;
        if (!Frame(m, dlci, true, UIH, data + sent, n)) {
            /* A prefix on the modem must never be completed with the
             * next AT command. No retry of user data. */
            if (sent) Finish(m, MuxFailed, SimMuxFailWriteSplit);
            return false;
        }
        sent += n;
    }
    return true;
}

static void OpenNext(SIM_MUX *m, uint64_t now)
{
    ++m->Attempts;
    if (!m->FlowOff && Frame(m, Channels[m->Opened], true, SABM | PF, NULL, 0))
        m->Posted = true;
    m->Due = After(now, T1_MS);
}

/* Delay the next SABM until the end of the current receive buffer. An
 * unsolicited UA already in this buffer cannot acknowledge a future send. */
static void Advance(SIM_MUX *m)
{
    m->Attempts = 0;
    m->Posted = false;
    m->Phase = m->Opened == CHANNELS ? MuxDual : MuxOpening;
    m->Due = UINT64_MAX;
}

static void WaitForReady(SIM_MUX *m, uint64_t now)
{
    m->EarlyProbe = false;
    m->Phase = MuxWaitEind;
    m->Due = now < m->ReadyDeadline ? m->ReadyDeadline : now;
}

/* No CMUX command is repeated. Before it was queued, the original port
 * can still perform its own synchronization. After it was queued, only
 * a definitive rejection before any acceptance allows raw fallback. */
static void SendRaw(SIM_MUX *m, unsigned phase, uint64_t now)
{
    static const uint8_t probe[] = "AT\r";
    static const uint8_t echo[] = "ATE0\r";
    static const uint8_t enter[] = "AT+CMUX=0,0,5,512\r";
    const uint8_t *p = probe;
    size_t n = sizeof(probe) - 1U;
    if (phase == MuxEchoOff) {
        p = echo;
        n = sizeof(echo) - 1U;
    } else if (phase == MuxEnter) {
        p = enter;
        n = sizeof(enter) - 1U;
    } else if (!m->EarlyProbe) {
        ++m->Attempts;
    }
    m->Phase = phase;
    m->Due = After(now, AT_MS);
    ClearRx(m, false);
    if (!m->Write(m->Context, p, n)) {
        if (m->EarlyProbe) WaitForReady(m, now);
        else Finish(m, MuxRaw, SimMuxFailNone);
    }
}

void SimMuxStart(SIM_MUX *m, uint64_t now)
{
    if (!m) return;
    /* Preserve the caller's context and callbacks. */
    size_t state = offsetof(SIM_MUX, Due);
    memset((uint8_t *)m + state, 0, sizeof(*m) - state);
    m->Phase = MuxWaitEind;
    m->FrameDue = UINT64_MAX;
    m->ReadyDeadline = After(now, EIND_MS);
    m->Due = After(now, FIRST_PROBE_MS);
    if (!m->Write || !m->Receive) Finish(m, MuxFailed, SimMuxFailCallbacks);
}

static void TrimRange(const SIM_MUX *m, size_t *start, size_t *len)
{
    size_t s = 0, e = m->Used;
    while (s < e && (m->Rx[s] == ' ' || m->Rx[s] == '\t')) ++s;
    while (e > s && (m->Rx[e - 1U] == ' ' || m->Rx[e - 1U] == '\t')) --e;
    *start = s;
    *len = e - s;
}

static bool Match(const SIM_MUX *m, const char *text)
{
    size_t s = 0, len = 0, i = 0;
    TrimRange(m, &s, &len);
    while (i < len && *text && m->Rx[s + i] == (uint8_t)*text) {
        ++i;
        ++text;
    }
    return i == len && !*text;
}

static bool StartsWith(const SIM_MUX *m, const char *prefix)
{
    size_t s = 0, len = 0, i = 0;
    TrimRange(m, &s, &len);
    while (prefix[i]) {
        if (i >= len || m->Rx[s + i] != (uint8_t)prefix[i]) return false;
        ++i;
    }
    return len > i;
}

static bool EndsWith(const SIM_MUX *m, const char *suffix)
{
    size_t slen = strlen(suffix);
    if (m->Used < slen) return false;
    return memcmp(m->Rx + (m->Used - slen), suffix, slen) == 0;
}

static void RawLine(SIM_MUX *m, uint64_t now)
{
    if (Match(m, "+CMUX: READY") || Match(m, "+CMUX:READY")) {
        if (m->Phase == MuxSettle) {
            Advance(m);
        } else if (m->Phase == MuxEnter) {
            m->ReadySeen = true;
        } else {
            Finish(m, MuxFailed, SimMuxFailUnexpectedReady);
        }
    } else if (Match(m, "+EIND: 128") || Match(m, "+EIND:128")) {
        if (m->Phase == MuxWaitEind) {
            SendRaw(m, MuxProbe, now);
        } else if (m->EarlyProbe) {
            /* Let the probe already on the wire finish. READY permits a
             * regular probe sooner if the early AT gets no final result. */
            m->ReadyDeadline = now;
        }
    } else if (m->Phase != MuxWaitEind && Match(m, "OK")) {
        switch (m->Phase) {
        case MuxProbe:
            m->EarlyProbe = false;
            SendRaw(m, MuxEchoOff, now);
            break;
        case MuxEchoOff:
            SendRaw(m, MuxEnter, now);
            break;
        case MuxEnter:
            /* chatCmux waits one second on older modems without READY. */
            if (m->ReadySeen) {
                Advance(m);
            } else {
                m->Phase = MuxSettle;
                m->Due = After(now, SETTLE_MS);
            }
            break;
        }
    } else if (m->Phase != MuxWaitEind &&
               (Match(m, "ERROR") || StartsWith(m, "+CME ERROR:"))) {
        if (m->EarlyProbe)
            WaitForReady(m, now);
        else if (m->Phase == MuxProbe && m->Attempts < 2U)
            SendRaw(m, MuxProbe, now);
        else if (m->ReadySeen || m->Phase == MuxSettle)
            Finish(m, MuxFailed, SimMuxFailErrorAfterCommit);
        else
            Finish(m, MuxRaw, SimMuxFailNone);
    }
}

static void RawByte(SIM_MUX *m, uint8_t b, uint64_t now)
{
    RecordRawByte(m, b);
    if (b == '\0') return;
    if (b == '\r' || b == '\n') {
        if (m->Used && !m->Overflow) RawLine(m, now);
        ClearRx(m, false);
    } else if (b == FLAG && (m->Phase == MuxSettle || m->Phase == MuxEnter)) {
        /* The peer is already framing after AT+CMUX. */
        ClearRx(m, true);
        Advance(m);
    } else if (b == FLAG) {
        /* Binary traffic here makes a subsequent ASCII ERROR ambiguous. */
        Finish(m, MuxFailed, SimMuxFailFlagBeforeCommit);
    } else if (b == '\t') {
        if (m->Used == sizeof(m->Rx)) m->Overflow = true;
        else if (!m->Overflow) m->Rx[m->Used++] = ' ';
    } else if (b < ' ' || b > '~' || m->Used == sizeof(m->Rx)) {
        m->Overflow = true;
    } else if (!m->Overflow) {
        m->Rx[m->Used++] = b;
        /* MT6789 modems emit "+CMUX: READYOK" with no CR/LF before switching
         * directly into 27.010 framing (stock gsm0710muxd chatCmux scans raw
         * substrings without waiting for line terminators). */
        if (m->Phase == MuxEnter || m->Phase == MuxSettle) {
            if (EndsWith(m, "+CMUX: READY") || EndsWith(m, "+CMUX:READY")) {
                if (m->Phase == MuxSettle) {
                    ClearRx(m, false);
                    Advance(m);
                } else {
                    m->ReadySeen = true;
                    ClearRx(m, false);
                }
            } else if (m->Phase == MuxEnter && Match(m, "OK")) {
                ClearRx(m, false);
                if (m->ReadySeen) {
                    Advance(m);
                } else {
                    m->Phase = MuxSettle;
                    m->Due = After(now, SETTLE_MS);
                }
            }
        }
    }
}

static unsigned Pipe(unsigned dlci)
{
    for (unsigned i = 0; i < CHANNELS; ++i)
        if (dlci == Channels[i]) return i;
    return CHANNELS;
}

/* 27.010 5.4.6. The outer UIH has the initiator's C/R bit. The inner
 * response has its own command bit cleared. Do not answer responses. */
static void Control(SIM_MUX *m, uint8_t *p, size_t n, unsigned pf)
{
    while (n >= 2U && (p[0] & EA)) {
        unsigned type = p[0] & ~CR;
        size_t header = 2;
        size_t bytes = p[1] >> 1;
        if (!(p[1] & EA)) {
            /* MCC lengths, unlike frame lengths, repeat EA per octet. */
            if (n < 3U || !(p[2] & EA)) return;
            bytes |= (size_t)(p[2] >> 1) << 7;
            ++header;
        }
        if (bytes > n - header) return;
        size_t total = header + bytes;
        if (p[0] & CR) {
            uint8_t *value = p + header;
            uint8_t unsupported[] = {MCC_NSC, 3, p[0]};
            const uint8_t *reply = p;
            size_t length = total;
            uint8_t ctrl = UIH;
            switch (type) {
            case MCC_MSC: {
                if ((bytes != 2U && bytes != 3U) || !(value[0] & EA)) return;
                unsigned index = Pipe(value[0] >> 2);
                if (index && index < CHANNELS && !(index & 1U)) {
                    unsigned mask = 1U << ((index - 1U) / 2U);
                    if (value[1] & 2U) m->Paused |= mask;
                    else m->Paused &= ~mask;
                }
                /* gsm0710muxd reflects P/F on an MSC reply. */
                ctrl |= (uint8_t)pf;
                break;
            }
            case MCC_FCOFF:
            case MCC_FCON:
                if (bytes) return;
                m->FlowOff = type == MCC_FCOFF;
                break;
            case MCC_CLD:
                if (bytes) return;
                break;
            case MCC_TEST:
                break; /* echo the complete test pattern */
            default:
                reply = unsupported;
                length = sizeof(unsupported);
                break;
            }
            p[0] = (uint8_t)type;
            if (!Frame(m, 0, true, ctrl, reply, length)) {
                Finish(m, MuxFailed, SimMuxFailControlWrite);
                return;
            }
            if (type == MCC_CLD) {
                Finish(m, MuxFailed, SimMuxFailControlCld);
                return;
            }
        }
        p += total;
        n -= total;
    }
}

/* TS 27.010: only DISC on DLCI 0 closes the multiplexer. A slot may
 * lose either or both of its pipes. Reopen only those pipes, keeping
 * the sibling slot's framing, traffic and flow control intact. */
static void SlotControl(SIM_MUX *m, unsigned index, unsigned control, uint64_t now)
{
    const unsigned slot = (index - 1U) / 2U;
    const unsigned dlci = Channels[index];
    SIM_MUX_REOPEN *pipe = &m->Reopen[index - 1U];
    if (control == DISC || control == DM) {
        const bool online = SlotOnline(m, slot);
        if (control == DISC) {
            const bool accept = !pipe->Due || pipe->AckPending;
            const bool sent = Frame(m, dlci, false, (accept ? UA : DM) | PF, NULL, 0);
            pipe->AckPending = accept && !sent;
        }
        pipe->Posted = false;
        if (!pipe->Due) pipe->Due = After(now, T1_MS);
        if (online && m->LinkChanged) m->LinkChanged(m->Context, slot, false);
        return;
    }
    if (control == SABM) {
        if (!Frame(m, dlci, false, UA | PF, NULL, 0)) return;
    } else if (control == UA && pipe->Posted) {
        ++m->Diag.UaSeen;
    } else {
        return;
    }
    if (!pipe->Due) return;
    memset(pipe, 0, sizeof(*pipe));
    if (!(index & 1U)) m->Paused &= ~(1U << slot);
    if (SlotOnline(m, slot) && m->LinkChanged) m->LinkChanged(m->Context, slot, true);
}

static void RetryLocalWrite(SIM_MUX_REOPEN *pipe, uint64_t now)
{
    const unsigned delay = REOPEN_LOCAL_RETRY_MS << pipe->LocalRetries;
    if (delay < REOPEN_LOCAL_MAX_MS) ++pipe->LocalRetries;
    pipe->Due = After(now, delay < REOPEN_LOCAL_MAX_MS ? delay : REOPEN_LOCAL_MAX_MS);
}

static void ReopenPipes(SIM_MUX *m, uint64_t now)
{
    for (unsigned index = 1; index < CHANNELS; ++index) {
        SIM_MUX_REOPEN *pipe = &m->Reopen[index - 1U];
        if (!pipe->Due || pipe->Due == UINT64_MAX || pipe->Due > now) continue;
        if (pipe->Attempts > N2) {
            pipe->Due = UINT64_MAX;
            continue;
        }
        /* A local write refusal means no frame reached the peer. Retry it
         * with bounded spacing without spending a peer T1/N2 attempt. */
        if (pipe->AckPending) {
            if (!Frame(m, Channels[index], false, UA | PF, NULL, 0)) {
                RetryLocalWrite(pipe, now);
                continue;
            }
            pipe->AckPending = false;
            pipe->LocalRetries = 0;
        }
        /* FCON arrives on the control pipe and wakes the modem worker. */
        if (m->FlowOff) continue;
        if (!Frame(m, Channels[index], true, SABM | PF, NULL, 0)) {
            RetryLocalWrite(pipe, now);
            continue;
        }
        pipe->LocalRetries = 0;
        ++pipe->Attempts;
        pipe->Posted = true;
        pipe->Due = After(now, T1_MS);
    }
}

static void Dispatch(SIM_MUX *m, uint8_t *p, size_t bytes, uint64_t now)
{
    unsigned dlci = m->Rx[0] >> 2;
    unsigned index = Pipe(dlci);
    bool response = (m->Rx[0] & CR) != 0;
    unsigned pf = m->Rx[1] & PF;
    unsigned control = m->Rx[1] & ~PF;
    bool opened = index < m->Opened;
    bool next = m->Phase == MuxOpening && index == m->Opened;
    ++m->Diag.RxFrames;
    if (m->Phase == MuxOpening || control != UIH) {
        m->Diag.LastRxAddr = m->Rx[0];
        m->Diag.LastRxCtrl = m->Rx[1];
        m->Diag.LastRxLen = (uint32_t)bytes;
    }
    if (control == UIH || control == UI) {
        if (!opened || !bytes) return;
        if (!dlci) {
            Control(m, p, bytes, pf);
        } else if (m->Phase == MuxDual) {
            unsigned slot = (index - 1U) / 2U;
            if (!SlotOnline(m, slot)) return;
            if ((index & 1U) && m->Urc) m->Urc(m->Context, slot, p, bytes);
            else m->Receive(m->Context, slot, p, bytes);
        }
        return;
    }
    if (bytes) return;
    if (m->Phase == MuxDual && opened && index != 0) {
        if (control == UA || control == DM || (!response && pf))
            SlotControl(m, index, control, now);
        return;
    }
    /* Stock gsm0710muxd (0xd870, 0xeab8, 0xec6c) matches UA on DLCI only
     * without requiring C/R or P/F; MT6789 modems can clear C/R on UA. */
    if (control == UA && next && m->Posted) {
        ++m->Diag.UaSeen;
        ++m->Opened;
        Advance(m);
    } else if (control == DM && (opened || next)) {
        Finish(m, MuxFailed, SimMuxFailDm);
    } else if ((control == DISC || control == SABM) && !response && pf) {
        /* A peer request never substitutes for the UA to our own SABM. */
        bool accept = opened || (next && control == SABM);
        if (!Frame(m, dlci, false, (accept ? UA : DM) | PF, NULL, 0))
            Finish(m, MuxFailed, SimMuxFailControlWrite);
        else if (control == DISC && (opened || next))
            Finish(m, MuxFailed, SimMuxFailDisc);
    }
}

static void FrameByte(SIM_MUX *m, uint8_t b, uint64_t now)
{
    if (!m->InFrame || !m->Used) {
        if (b == FLAG) {
            m->InFrame = true; /* fill flags or a shared frame boundary */
            return;
        }
        if (!m->InFrame) return;
        m->FrameDue = After(now, FRAME_MS);
    }
    if (m->Used == sizeof(m->Rx)) {
        ClearRx(m, b == FLAG);
        return;
    }
    m->Rx[m->Used++] = b; /* address through closing flag, at most N1 + 6 */
    if (m->Used == 1U) {
        if (!(b & EA) || (b >> 2) > 61U) ClearRx(m, false);
        return;
    }
    if (m->Used == 2U) {
        unsigned ctrl = b & ~PF;
        if (ctrl != UIH && ctrl != UI && ctrl != SABM && ctrl != UA &&
            ctrl != DISC && ctrl != DM)
            ClearRx(m, b == FLAG);
        return;
    }
    size_t header = (m->Rx[2] & EA) ? 3U : 4U;
    if (m->Used == header) {
        size_t bytes = m->Rx[2] >> 1;
        if (header == 4U) bytes |= (size_t)b << 7;
        if (bytes > SIM_MUX_N1 || (header == 4U && !b)) {
            ClearRx(m, false);
            return;
        }
        m->Need = header + bytes + 2U;
    }
    /* In basic mode even 0xf9 is ordinary data before the closing offset. */
    if (m->Used != m->Need) return;
    size_t protectedBytes = (m->Rx[1] & ~PF) == UIH ? header : m->Need - 2U;
    if (b == FLAG && Fcs(m->Rx, protectedBytes) == m->Rx[m->Need - 2U])
        Dispatch(m, m->Rx + header, m->Need - header - 2U, now);
    ClearRx(m, b == FLAG);
}

void SimMuxFeed(SIM_MUX *m, const uint8_t *data, size_t length, uint64_t now)
{
    if (!m || !data || !length || m->Phase == MuxStopped) return;
    if (m->Phase == MuxEnter && now >= m->Due) {
        if (m->ReadySeen) {
            ClearRx(m, false);
            Advance(m);
            OpenNext(m, now);
        } else {
            Finish(m, MuxFailed, SimMuxFailEnterTimeout);
            return;
        }
    }
    if (m->FrameDue != UINT64_MAX && now >= m->FrameDue) ClearRx(m, false);
    while (length && m->Phase != MuxStopped && m->Phase != MuxFailed) {
        if (m->Phase == MuxRaw) {
            if (m->SkipLf && *data == '\n') {
                ++data;
                --length;
            }
            m->SkipLf = false;
            if (length) m->Receive(m->Context, 0, data, length);
            return;
        }
        uint8_t b = *data++;
        --length;
        if (m->Phase == MuxOpening || m->Phase == MuxDual) {
            if (m->Phase == MuxOpening) RecordRawByte(m, b);
            FrameByte(m, b, now);
        } else {
            unsigned phase = m->Phase, attempts = m->Attempts;
            RawByte(m, b, now);
            if (m->Phase == MuxRaw) m->SkipLf = b == '\r';
            /* Pre-existing bytes cannot be the final result of a command
             * that we just posted. READY and OK can still arrive together. */
            if (m->Phase >= MuxProbe && m->Phase <= MuxEnter &&
                (phase != m->Phase || attempts != m->Attempts))
                return;
        }
    }
    if (m->Phase == MuxOpening && !m->Attempts) OpenNext(m, now);
}

void SimMuxTick(SIM_MUX *m, uint64_t now)
{
    if (!m || m->Phase == MuxStopped) return;
    if (m->FrameDue != UINT64_MAX && now >= m->FrameDue) ClearRx(m, false);
    if (m->Phase == MuxDual) {
        ReopenPipes(m, now);
        return;
    }
    if (m->Due == UINT64_MAX || now < m->Due) return;
    switch (m->Phase) {
    case MuxWaitEind:
        /* HS2 has completed. A single AT can establish readiness before
         * EIND arrives without spending either regular probe attempt. */
        m->EarlyProbe = now < m->ReadyDeadline;
        SendRaw(m, MuxProbe, now);
        break;
    case MuxProbe:
        if (m->EarlyProbe) WaitForReady(m, now);
        else if (m->Attempts < 2U) SendRaw(m, MuxProbe, now);
        else Finish(m, MuxRaw, SimMuxFailNone);
        break;
    case MuxEchoOff:
        Finish(m, MuxRaw, SimMuxFailNone);
        break;
    case MuxEnter:
        /* If +CMUX: READY already arrived, proceed to SABM framing. */
        if (m->ReadySeen) {
            ClearRx(m, false);
            Advance(m);
            OpenNext(m, now);
        } else {
            Finish(m, MuxFailed, SimMuxFailEnterTimeout);
        }
        break;
    case MuxSettle:
        ClearRx(m, false);
        Advance(m);
        OpenNext(m, now);
        break;
    case MuxOpening:
        if (m->Attempts <= N2) {
            ClearRx(m, false);
            OpenNext(m, now);
        } else {
            Finish(m, MuxFailed, SimMuxFailOpenTimeout);
        }
        break;
    }
}
