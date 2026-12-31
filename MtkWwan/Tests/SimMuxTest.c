/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Offline UART2 peer. No serial port, files, modem or system clock. */
#include "../SimMux.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static SIM_MUX Mux;
static uint64_t Now;
static struct {
    uint8_t Wire[4096];
    size_t Written;
    unsigned Posts, Reject;
    uint8_t Rx[2][2][1024]; /* [slot][event] */
    size_t Count[2][2];
    bool Reply;
} Port;

/* Header checks from the table at 0x6dcb in gsm0710muxd. */
static const uint8_t Sabm[][6] = {
    {0xf9, 0x03, 0x3f, 1, 0x1c, 0xf9},
    {0xf9, 0x0b, 0x3f, 1, 0x59, 0xf9},
    {0xf9, 0x0f, 0x3f, 1, 0x9b, 0xf9},
    {0xf9, 0x1f, 0x3f, 1, 0x11, 0xf9},
    {0xf9, 0x23, 0x3f, 1, 0xc9, 0xf9}
};
static const uint8_t Ua[][6] = {
    {0xf9, 0x03, 0x73, 1, 0xd7, 0xf9},
    {0xf9, 0x0b, 0x73, 1, 0x92, 0xf9},
    {0xf9, 0x0f, 0x73, 1, 0x50, 0xf9},
    {0xf9, 0x1f, 0x73, 1, 0xda, 0xf9},
    {0xf9, 0x23, 0x73, 1, 0x02, 0xf9}
};

static bool Write(void *context, const uint8_t *p, size_t n)
{
    assert(context == &Port && p && n && n <= 1024);
    if (++Port.Posts == Port.Reject) return false;
    assert(Port.Written + n <= sizeof(Port.Wire));
    memcpy(Port.Wire + Port.Written, p, n);
    Port.Written += n;
    return true;
}

static void Deliver(void *context, unsigned slot, const uint8_t *p, size_t n, unsigned event)
{
    assert(context == &Port && p && n && slot < SimMuxSlots(&Mux));
    size_t *used = &Port.Count[slot][event];
    assert(*used + n <= sizeof(Port.Rx[slot][event]));
    if (Port.Reply) assert(SimMuxWrite(&Mux, 1U - slot, p, n));
    /* The incoming buffer must survive a nested write. */
    memcpy(Port.Rx[slot][event] + *used, p, n);
    *used += n;
}

static void Receive(void *context, unsigned slot, const uint8_t *p, size_t n)
{
    Deliver(context, slot, p, n, 0);
}

static void Urc(void *context, unsigned slot, const uint8_t *p, size_t n)
{
    Deliver(context, slot, p, n, 1);
}

static void Expect(const void *p, size_t n)
{
    assert(n <= Port.Written && !memcmp(Port.Wire, p, n));
    Port.Written -= n;
    memmove(Port.Wire, Port.Wire + n, Port.Written);
}

static void ExpectText(const char *text)
{
    Expect(text, strlen(text));
    assert(Port.Written == 0);
}

static void Received(unsigned slot, unsigned event, const void *p, size_t n)
{
    assert(Port.Count[slot][event] == n && !memcmp(Port.Rx[slot][event], p, n));
    Port.Count[slot][event] = 0;
}

static void Quiet(void)
{
    assert(!Port.Written);
    for (unsigned i = 0; i < 2; ++i) assert(!Port.Count[i][0] && !Port.Count[i][1]);
}

static void Feed(const void *p, size_t n) { SimMuxFeed(&Mux, p, n, Now); }
static void Text(const char *p) { Feed(p, strlen(p)); }

static void Expire(unsigned delay)
{
    uint64_t due = SimMuxDeadline(&Mux);
    assert(due == Now + delay);
    SimMuxTick(&Mux, due - 1);
    assert(SimMuxDeadline(&Mux) == due);
    Now = due;
    SimMuxTick(&Mux, Now);
}

/* Independent MSB-first computation with the bits of each octet reversed. */
static uint8_t Check(const uint8_t *p, size_t bytes)
{
    unsigned crc = 0xff;
    for (size_t i = 0; i < bytes; ++i) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            unsigned feedback = (crc >> 7) ^ ((p[i] >> bit) & 1U);
            crc = ((crc << 1) & 255U) ^ (feedback ? 7U : 0U);
        }
    }
    unsigned out = 0;
    for (unsigned i = 0; i < 8; ++i) out = (out << 1) | ((crc >> i) & 1U);
    return (uint8_t)~out;
}

static size_t Packet(uint8_t *out, unsigned addr, unsigned ctrl, const void *p, size_t n)
{
    assert(n <= 512);
    out[0] = 0xf9;
    out[1] = (uint8_t)addr;
    out[2] = (uint8_t)ctrl;
    size_t pos = 4;
    out[3] = (uint8_t)(n * 2U + (n <= 127U));
    if (n > 127) out[pos++] = (uint8_t)(n / 128U);
    if (n) memcpy(out + pos, p, n);
    out[pos + n] = Check(out + 1, pos - 1 + ((ctrl & 0xefU) == 3U ? n : 0U));
    out[pos + n + 1] = 0xf9;
    return pos + n + 2;
}

static void Peer(unsigned addr, unsigned ctrl, const void *p, size_t n)
{
    uint8_t frame[519];
    size_t len = Packet(frame, addr, ctrl, p, n);
    Feed(frame, len);
}

static void Out(unsigned addr, unsigned ctrl, const void *p, size_t n)
{
    uint8_t frame[519];
    size_t len = Packet(frame, addr, ctrl, p, n);
    Expect(frame, len);
}

static void Boot(void)
{
    memset(&Port, 0, sizeof(Port));
    Now = UINT64_C(0x100000010);
    Mux.Context = &Port;
    Mux.Write = Write;
    Mux.Receive = Receive;
    Mux.Urc = Urc;
    SimMuxStart(&Mux, Now);
    assert(Mux.Context == &Port && Mux.Write == Write && Mux.Receive == Receive && Mux.Urc == Urc);
    assert(!SimMuxSlots(&Mux) && !SimMuxFailed(&Mux));
    assert(!SimMuxWrite(&Mux, 0, (const uint8_t *)"x", 1));
    Quiet();
}

static void Enter(void)
{
    Boot();
    Text("+EIND: 1280\r\n+EIND: 12");
    Quiet();
    Text("8\r\n");
    ExpectText("AT\r");
    Text("AT\r\nNOT OK\r\nO");
    Quiet();
    Text("K\r\n");
    ExpectText("ATE0\r");
    Text("ATE0\r\nOK\r\nERROR\r\n"); /* stale tail predates CMUX */
    assert(!SimMuxSlots(&Mux));
    ExpectText("AT+CMUX=0,0,5,512\r");
}

static void OpenAll(void)
{
    for (unsigned i = 0; i < 5; ++i) {
        assert(!SimMuxSlots(&Mux) && !SimMuxFailed(&Mux));
        Expect(Sabm[i], 6);
        Quiet();
        for (unsigned j = 0; j < 6; ++j) Feed(&Ua[i][j], 1);
    }
    assert(SimMuxSlots(&Mux) == 2 && !SimMuxFailed(&Mux));
    assert(SimMuxDeadline(&Mux) == UINT64_MAX);
    Quiet();
}

static void Connect(void)
{
    Enter();
    Text("+CMUX: RE");
    Quiet();
    Text("ADY\r\nOK\r\n");
    OpenAll();
}

static void Failed(void)
{
    assert(SimMuxFailed(&Mux) && !SimMuxSlots(&Mux));
    assert(SimMuxDeadline(&Mux) == UINT64_MAX);
    SimMuxTick(&Mux, Now + 60000);
    Text("ERROR\r\nOK\r\n+EIND: 128\r\n");
    Feed(Ua[0], 6);
    assert(!SimMuxWrite(&Mux, 0, (const uint8_t *)"AT\r", 3));
    assert(!SimMuxWrite(&Mux, 1, (const uint8_t *)"AT\r", 3));
    Quiet();
}

static void CheckEarlyProbe(void)
{
    Boot();
    Expire(1500);
    ExpectText("AT\r");
    Text("OK\r\n");
    ExpectText("ATE0\r");
    Text("OK\r\n");
    ExpectText("AT+CMUX=0,0,5,512\r");
    Text("+CMUX: READY\r\nOK\r\n");
    OpenAll();

    Boot();
    Expire(1500);
    ExpectText("AT\r");
    Text("ERROR\r\n");
    assert(!SimMuxSlots(&Mux));
    Quiet();
    Expire(8500);
    ExpectText("AT\r");
    Quiet();

    Boot();
    Expire(1500);
    ExpectText("AT\r");
    Text("+EIND: 128\r\n");
    Quiet();
    Expire(5000);
    Quiet();
    SimMuxTick(&Mux, Now);
    ExpectText("AT\r");
    Quiet();

    Boot();
    Port.Reject = Port.Posts + 1;
    Expire(1500);
    assert(!SimMuxSlots(&Mux));
    Quiet();
    Expire(8500);
    ExpectText("AT\r");
    Quiet();
}

static void CheckRaw(void)
{
    Boot();
    Expire(1500);
    ExpectText("AT\r");
    Expire(5000);
    Quiet();
    Expire(3500);
    ExpectText("AT\r");
    Expire(5000);
    ExpectText("AT\r");
    Expire(5000);
    assert(SimMuxSlots(&Mux) == 1 && !SimMuxFailed(&Mux));
    Enter();
    Text("ERROR\r");
    assert(SimMuxSlots(&Mux) == 1 && SimMuxDeadline(&Mux) == UINT64_MAX);
    Text("\nRING\r\n");
    Received(0, 0, "RING\r\n", 6);
    uint8_t tooLong[1025] = {0};
    assert(!SimMuxWrite(&Mux, 0, tooLong, sizeof(tooLong)));
    assert(!SimMuxWrite(&Mux, 1, (const uint8_t *)"AT\r", 3));
    assert(SimMuxWrite(&Mux, 0, (const uint8_t *)"AT\r", 3));
    ExpectText("AT\r");
    Quiet();
    Enter();
    Text("+CME ERROR: 4\r\n");
    assert(SimMuxSlots(&Mux) == 1 && !SimMuxFailed(&Mux));
    Quiet();
    Boot();
    Text("+EIND:128\r\n");
    ExpectText("AT\r");
    Text("OK\r\n");
    ExpectText("ATE0\r");
    Port.Reject = Port.Posts + 1;
    Text("OK\r\n"); /* CMUX not queued */
    assert(SimMuxSlots(&Mux) == 1 && !SimMuxFailed(&Mux));
    Quiet();
    Enter();
    Text("+CMUX: READY\r\nERROR\r\n");
    Failed();
    Enter();
    Expire(5000);
    Failed();
    Enter();
    Text("+CMUX: READY\r\n");
    Expire(5000); /* READY without OK still enters framing */
    OpenAll();
    Enter();
    Text("OK\r\nERROR\r\n");
    Failed();
    {
        SIM_MUX_DIAG diag;
        SimMuxGetDiag(&Mux, &diag);
        assert(diag.FailReason == SimMuxFailErrorAfterCommit && diag.RawBytes > 0);
    }
    Enter();
    Now += 5001;
    Text("ERROR\r\n");
    Failed();
    Enter();
    Text("OK\r\n");
    Quiet();
    Expire(1000); /* old modem */
    OpenAll();
    Enter();
    Text("OK\r\n+CMUX: READY\r\n");
    OpenAll();
    /* Framing flag arriving directly during MuxEnter starts framing cleanly. */
    Enter();
    Feed(Ua[0], 1);
    Expect(Sabm[0], 6);
    Feed(Ua[0], 6);
    for (unsigned i = 1; i < 5; ++i) {
        Expect(Sabm[i], 6);
        Feed(Ua[i], 6);
    }
    assert(SimMuxSlots(&Mux) == 2 && !SimMuxFailed(&Mux));
    /* Stray NUL and spaces around OK / +EIND: 128 do not break raw lines. */
    Boot();
    Feed("\0 +EIND: 128 \r\n", 15);
    ExpectText("AT\r");
    Feed("\0  OK \r\n", 8);
    ExpectText("ATE0\r");
    Text("OK\r\n");
    ExpectText("AT+CMUX=0,0,5,512\r");
    Text(" +CMUX: READY \r\n OK \r\n");
    OpenAll();
    /* Exact MT6789 real-hardware capture: "+CMUX: READYOK" with no CR/LF. */
    Boot();
    Text("+EIND: 128\r\n");
    ExpectText("AT\r");
    Text("AT\r\r\nOK\r\n");
    ExpectText("ATE0\r");
    Text("ATE0\r\r\nOK\r\n");
    ExpectText("AT+CMUX=0,0,5,512\r");
    Text("+CMUX: READYOK");
    OpenAll();
}

static void CheckEstablish(void)
{
    Enter();
    Text("+CMUX: READY\r\nOK\r\n");
    Expect(Sabm[0], 6);
    uint8_t badUa[6];
    memcpy(badUa, Ua[0], sizeof(badUa));
    badUa[4] ^= 1;
    Feed(badUa, sizeof(badUa));
    Feed(Ua[1], 6); /* out of order */
    Peer(3, 0x73, "x", 1); /* UA with data */
    Quiet();
    Expire(500);
    Expect(Sabm[0], 6);
    /* MT6789 modems may clear C/R or P/F on UA (matching gsm0710muxd). */
    Peer(1, 0x73, NULL, 0); /* DLCI 0 UA with C/R=0 */
    Expect(Sabm[1], 6);
    Peer(0x0b, 0x63, NULL, 0); /* DLCI 2 UA with P/F=0 */
    Expect(Sabm[2], 6);
    Feed(Ua[2], 6);
    Expect(Sabm[3], 6);
    Peer(0x0d, 0xef, "OK", 2);
    Feed(Ua[3], 6);
    Expect(Sabm[4], 6);
    for (unsigned i = 0; i < 8; ++i) {
        assert(!SimMuxSlots(&Mux));
        Expire(500);
        Expect(Sabm[4], 6);
    }
    Expire(500);
    Failed(); /* lost final channel after SIM1 opened, never raw */
    {
        SIM_MUX_DIAG diag;
        SimMuxGetDiag(&Mux, &diag);
        assert(diag.FailReason == SimMuxFailOpenTimeout && diag.Opened == 4 && diag.UaSeen == 4);
    }
    Enter();
    Port.Reject = Port.Posts + 1;
    Text("+CMUX: READY\r\nOK\r\n");
    Feed(Ua[0], 6); /* cannot acknowledge an unsent request */
    Quiet();
    Expire(500);
    Expect(Sabm[0], 6);
    Peer(3, 0x1f, NULL, 0);
    Failed();
    {
        SIM_MUX_DIAG diag;
        SimMuxGetDiag(&Mux, &diag);
        assert(diag.FailReason == SimMuxFailDm);
    }
}

static void CheckStreams(void)
{
    static const uint8_t tx0[] = {0xf9, 0x0f, 0xef, 7, 'A', 'T', '\r', 0x96, 0xf9};
    static const uint8_t tx1[] = {0xf9, 0x23, 0xef, 7, 'A', 'T', '\r', 0xc4, 0xf9};
    Connect();
    assert(!SimMuxWrite(&Mux, 2, (const uint8_t *)"x", 1));
    assert(!SimMuxWrite(&Mux, 0, NULL, 1));
    assert(!SimMuxWrite(&Mux, 0, (const uint8_t *)"", 0));
    assert(SimMuxWrite(&Mux, 0, (const uint8_t *)"AT\r", 3));
    assert(SimMuxWrite(&Mux, 1, (const uint8_t *)"AT\r", 3));
    Expect(tx0, sizeof(tx0));
    Expect(tx1, sizeof(tx1));

    uint8_t burst[256];
    size_t n = Packet(burst, 13, 0xef, "O", 1);
    n += Packet(burst + n, 9, 0xef, "RI", 2);
    n += Packet(burst + n, 29, 0xef, "+CRING: VOICE\r", 14);
    n += Packet(burst + n, 33, 0xef, "ERROR\r", 6);
    n += Packet(burst + n, 9, 0xef, "NG\r", 3);
    --n; /* shared closing/opening flag */
    n += Packet(burst + n, 13, 0xef, "K\r", 2);
    Feed(burst, n);
    Received(0, 0, "OK\r", 3);
    Received(0, 1, "RING\r", 5);
    Received(1, 0, "ERROR\r", 6);
    Received(1, 1, "+CRING: VOICE\r", 14);
    Quiet();

    Port.Reply = true;
    Peer(33, 0xef, "abc", 3);
    Received(1, 0, "abc", 3);
    Out(15, 0xef, "abc", 3);
    Peer(9, 0xef, "def", 3);
    Received(0, 1, "def", 3);
    Out(35, 0xef, "def", 3);
    Port.Reply = false;
    Mux.Urc = NULL;
    Peer(29, 0xef, "abc", 3);
    Received(1, 0, "abc", 3);
    Quiet();
}

static void CheckLengths(void)
{
    uint8_t data[1031], frame[519];
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)(249U + i);
    Connect();
    for (size_t n = 1; n <= 512; ++n) {
        size_t len = Packet(frame, 13, 0xef, data, n);
        size_t cut = (n * 37U) % len;
        Feed(frame, cut);
        Feed(frame + cut, len - cut);
        Received(0, 0, data, n);
        assert(SimMuxWrite(&Mux, 1, data, n));
        Out(35, 0xef, data, n);
        Quiet();
    }
    size_t len = Packet(frame, 29, 0xef, data, 512);
    for (size_t cut = 1; cut < len; ++cut) {
        Feed(frame, cut);
        Quiet();
        Feed(frame + cut, len - cut);
        Received(1, 1, data, 512);
    }
    assert(SimMuxWrite(&Mux, 0, data, sizeof(data)));
    Out(15, 0xef, data, 512);
    Out(15, 0xef, data + 512, 512);
    Out(15, 0xef, data + 1024, 7);
    Quiet();
    Port.Reject = Port.Posts + 1;
    assert(!SimMuxWrite(&Mux, 1, data, 3));
    assert(SimMuxSlots(&Mux) == 2); /* no data reached the peer */
    Port.Reject = Port.Posts + 2;
    assert(!SimMuxWrite(&Mux, 1, data, 513));
    Out(35, 0xef, data, 512);
    Failed(); /* the modem may have a prefix */
}

static void CheckDamage(void)
{
    uint8_t frame[519];
    Connect();
    size_t len = Packet(frame, 13, 0xef, "abcd", 4);
    frame[len - 2] ^= 0x80;
    Feed(frame, len); /* FCS */
    frame[len - 2] ^= 0x80;
    frame[len - 1] = 0;
    Feed(frame, len); /* missing close */
    static const uint8_t bad[] = {
        0xf9, 13, 0xef, 2, 4, /* 513, exceeds negotiated N1 */
        0xf9, 13, 0xef, 4, 0, /* noncanonical length */
        0xf9, 12, 0xef, 1, 0, 0xf9 /* extended address */
    };
    Feed(bad, sizeof(bad));
    Peer(5, 0xef, "other", 5); /* cmd4 */
    Peer(177, 0xef, "other", 5); /* shared network URC */
    Peer(13, 0xef, NULL, 0);
    Quiet();
    len = Packet(frame, 13, 0x03, "abcd", 4);
    frame[4] ^= 1; /* UI protects the payload */
    Feed(frame, len);
    Quiet();
    frame[4] ^= 1;
    Feed(frame, len);
    Received(0, 0, "abcd", 4);
    len = Packet(frame, 13, 0xef, "abcd", 4);
    Feed(frame, len - 2);
    Expire(1000);
    assert(SimMuxDeadline(&Mux) == UINT64_MAX);
    Feed(frame + len - 2, 2);
    Quiet();
    Text("ERROR\r\n");
    Feed(frame, 5);
    Now += 1001; /* expire a partial frame on receive, before the next tick */
    Peer(33, 0xef, "ok", 2);
    Received(1, 0, "ok", 2);
    assert(SimMuxSlots(&Mux) == 2);
    Quiet();
}

static void CheckControl(void)
{
    Connect();
    /* A test command with 128 value bytes uses two MCC length octets. */
    uint8_t test[131] = {0x23, 0, 3};
    test[44] = 0xf9;
    Peer(1, 0xef, test, sizeof(test));
    test[0] = 0x21;
    Out(3, 0xef, test, sizeof(test));
    Peer(1, 0xef, test, sizeof(test)); /* no response loop */
    Peer(1, 0xef, "\xe3\x05\x23", 3); /* short */
    Quiet();
    Peer(1, 0xff, "\xe3\x05\x23\x8f", 4); /* MSC flow stop on DLCI 8 */
    Out(3, 0xff, "\xe1\x05\x23\x8f", 4);
    assert(!SimMuxWrite(&Mux, 1, test, 3));
    assert(SimMuxWrite(&Mux, 0, test, 3));
    Out(15, 0xef, test, 3);
    Peer(1, 0xef, "\x63\x01\xe3\x05\x23\x8d", 6); /* global stop, release DLCI 8 */
    Out(3, 0xef, "\x61\x01", 2);
    Out(3, 0xef, "\xe1\x05\x23\x8d", 4);
    assert(!SimMuxWrite(&Mux, 0, test, 3));
    assert(!SimMuxWrite(&Mux, 1, test, 3));
    Peer(1, 0xef, "\xa3\x01", 2);
    Out(3, 0xef, "\xa1\x01", 2);
    assert(SimMuxWrite(&Mux, 1, test, 3));
    Out(35, 0xef, test, 3);
    Peer(1, 0xef, "\x43\x01", 2); /* unsupported power saving command */
    Out(3, 0xef, "\x11\x03\x43", 3);
    Peer(5, 0x3f, NULL, 0);
    Out(5, 0x1f, NULL, 0); /* refuse unopened channel */
    Peer(9, 0x3f, NULL, 0);
    Out(9, 0x73, NULL, 0);
    Quiet();
    Peer(1, 0x53, NULL, 0); /* control DLCI disconnect closes the multiplexer */
    Out(1, 0x73, NULL, 0);
    Failed();
    Connect();
    Port.Reject = Port.Posts + 1;
    Peer(1, 0xef, "\x23\x01", 2); /* cannot enqueue a control reply */
    Failed();
    Connect();
    Peer(1, 0xef, "\xc3\x01", 2);
    Out(3, 0xef, "\xc1\x01", 2);
    Failed();
}

static void CheckSlotReconnect(void)
{
    Connect();
    Peer(33, 0x53, NULL, 0); /* DISC on SIM 2's command pipe */
    Out(33, 0x73, NULL, 0);
    assert(!SimMuxFailed(&Mux) && SimMuxSlots(&Mux) == 2);
    assert(!SimMuxWrite(&Mux, 1, (const uint8_t *)"AT\r", 3));
    assert(SimMuxWrite(&Mux, 0, (const uint8_t *)"AT\r", 3));
    Out(15, 0xef, "AT\r", 3);
    Peer(13, 0xef, "OK\r", 3);
    Received(0, 0, "OK\r", 3);
    Peer(33, 0xef, "stale", 5);
    Feed(Ua[4], 6); /* unsolicited UA before the first reopen request */
    Quiet();
    Expire(500);
    Expect(Sabm[4], 6);
    Feed(Ua[4], 6);
    assert(SimMuxWrite(&Mux, 1, (const uint8_t *)"AT\r", 3));
    Out(35, 0xef, "AT\r", 3);
    assert(SimMuxDeadline(&Mux) == UINT64_MAX);

    Peer(11, 0x1f, NULL, 0); /* DM on SIM 1's event pipe */
    for (unsigned attempt = 0; attempt < 9; ++attempt) {
        Expire(500);
        Expect(Sabm[1], 6);
        Peer(11, 0x1f, NULL, 0);
    }
    Expire(500);
    assert(!SimMuxFailed(&Mux) && SimMuxDeadline(&Mux) == UINT64_MAX);
    Peer(29, 0xef, "live", 4);
    Received(1, 1, "live", 4);
    Peer(9, 0x3f, NULL, 0); /* the peer opens the pipe when ready */
    Out(9, 0x73, NULL, 0);
    Peer(9, 0xef, "new", 3);
    Received(0, 1, "new", 3);
    Quiet();
}

static void CheckSlotReconnectLocalPressure(void)
{
    /* FCOFF must pause peer retries. After FCON, reopen starts again. */
    Connect();
    Peer(33, 0x53, NULL, 0); /* SIM2 command DLCI DISC */
    Out(33, 0x73, NULL, 0);
    Peer(1, 0xef, "\x63\x01", 2); /* MCC FCOFF */
    Out(3, 0xef, "\x61\x01", 2);
    SimMuxTick(&Mux, Now += 500U);
    const unsigned Pipe2Command = 3U;
    assert(Mux.FlowOff && Mux.Reopen[Pipe2Command].Attempts == 0);
    assert(SimMuxDeadline(&Mux) == UINT64_MAX && !Port.Written);
    SimMuxTick(&Mux, Now += 5000U);
    assert(Mux.Reopen[Pipe2Command].Attempts == 0 && !Port.Written);
    Peer(1, 0xef, "\xa3\x01", 2); /* MCC FCON */
    Out(3, 0xef, "\xa1\x01", 2);
    SimMuxTick(&Mux, Now);
    Expect(Sabm[4], 6);
    assert(Mux.Reopen[Pipe2Command].Attempts == 1 && Mux.Reopen[Pipe2Command].Posted);
    Feed(Ua[4], 6);
    assert(SimMuxSlots(&Mux) == 2 && SimMuxDeadline(&Mux) == UINT64_MAX);
    Quiet();

    /* A rejected local write did not transmit SABM and must not consume N2. */
    Connect();
    Peer(33, 0x53, NULL, 0);
    Out(33, 0x73, NULL, 0);
    Port.Reject = Port.Posts + 1U;
    Expire(500);
    assert(!Port.Written && Mux.Reopen[Pipe2Command].Attempts == 0);
    assert(SimMuxDeadline(&Mux) == Now + 50U && !SimMuxFailed(&Mux));
    Port.Reject = 0;
    Expire(50);
    Expect(Sabm[4], 6);
    assert(Mux.Reopen[Pipe2Command].Attempts == 1 && Mux.Reopen[Pipe2Command].Posted);
    Feed(Ua[4], 6);
    assert(SimMuxSlots(&Mux) == 2 && SimMuxDeadline(&Mux) == UINT64_MAX);
    Quiet();
}

int main(void)
{
    assert(!SimMuxSlots(&Mux) && SimMuxDeadline(&Mux) == UINT64_MAX);
    CheckEarlyProbe();
    CheckRaw();
    CheckEstablish();
    CheckStreams();
    CheckLengths();
    CheckDamage();
    CheckControl();
    CheckSlotReconnect();
    CheckSlotReconnectLocalPressure();
    puts("SimMux: raw fallback, channel setup, dual streams, framing, flow control and faults passed");
    return 0;
}
