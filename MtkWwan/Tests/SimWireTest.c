/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Transport + AT engines + phone control on the same synthetic byte stream. */
#define main MuxSuite
#include "SimMuxTest.c"
#undef main
#include "../MbimCore.h"
#include "../MbimProtocol.h"

static MBIM_CORE Lines[2];
static MBIM_ROUTES Routes;
static bool CommandOut(void *context, const uint8_t *bytes, size_t n) {
    MBIM_CORE *line = context;
    return SimMuxWrite(&Mux, line->Slot, bytes, n);
}
static void CommandIn(void *context, unsigned slot, const uint8_t *p, size_t n) {
    assert(context == &Port && slot < 2);
    MbimCoreAtReceive(&Lines[slot], p, n, ++Now);
}
static void NoticeIn(void *context, unsigned slot, const uint8_t *p, size_t n) {
    assert(context == &Port && slot < 2);
    MbimLineUrc(&Lines[slot], p, n, ++Now);
}
static void LinkChanged(void *context, unsigned slot, bool online) {
    assert(context == &Port && slot < 2);
    MbimLineSetTransport(&Lines[slot], online, Now);
}
static void SendPeer(unsigned address, const char *text) {
    Peer(address, 0xef, text, strlen(text));
}
int main(void) {
    Connect();
    Mux.Receive = CommandIn;
    Mux.Urc = NoticeIn;
    Mux.LinkChanged = LinkChanged;
    for (unsigned i = 0; i < 2; ++i) {
        MBIM_CORE_IO io = {.Context = &Lines[i], .AtWrite = CommandOut};
        MbimCoreInitialize(&Lines[i], NULL, &io);
        /* DualCoreTest covers the full initialization and subscriber queries. */
        Lines[i].ModemState = MbimModemReady;
        Lines[i].InitDone = Lines[i].SwRadioOn = Lines[i].DesiredRadioOn = true;
        Lines[i].ReadyState = MBIM_SUBSCRIBER_READY_INITIALIZED;
        Lines[i].Cpin = 1; /* synthetic CpinReady, same condition as CPIN: READY */
        Lines[i].Imsi[0] = (char)('1' + i);
        Lines[i].SmsReady = true;
    }
    MbimLinesInitialize(&Routes, &Lines[0], &Lines[1], 17);
    Routes.Available = 2;
    Routes.DualRadio = true;
    SendPeer(9, "+CM");
    SendPeer(29, "+CRI");
    SendPeer(9, "TI: \"SM\",3\r\n");
    SendPeer(29, "NG: VOICE\r\n");
    SIM_STATUS event;
    MbimLinesStatus(&Routes, &event);
    assert(event.Lines[0].SmsIndex == 4 && !event.Lines[1].SmsIndex);
    assert(!event.Lines[0].Phone.State && event.Lines[1].Phone.State == MDM_PHONE_STATE_RINGING);

    SIM_CALL answer = {.Target = {1,event.Lines[1].Generation},
                       .Request = {1, MDM_PHONE_ACTION_ANSWER, event.Lines[1].Phone.Sequence, {0}}};
    assert(MbimLineCall(&Routes, &answer, ++Now));
    Out(35, 0xef, "AT+CLCCS\r", 9);
    SIM_SMS_REQUEST read = {.Target = {0,event.Lines[0].Generation}, .Action = SIM_SMS_INDEX, .Index = 4};
    SIM_SMS_REPLY result;
    assert(MbimLineSms(&Lines[0], 77, &read, &result, ++Now));
    assert(result.State == SIM_SMS_WAITING);
    Out(15, 0xef, "AT+CMGR=3\r", 10);
    SendPeer(13, "+CMGR: 0,,");
    SendPeer(33, "+CLCCS: 3,1,0,0,0,1,5,0\r\nO");
    SendPeer(29, "+CMTI: \"SM\",8\r\n");
    SendPeer(13, "11\r\n000100038121F300000141\r\nOK\r\n");
    read.Action = SIM_SMS_FETCH;
    read.Ticket = result.Ticket;
    read.Index = 0;
    assert(MbimLineSms(&Lines[0], 77, &read, &result, ++Now));
    assert(result.State == SIM_SMS_DONE && result.Count == 1 && result.Index == 4 && result.Bytes == 11);
    /* A new event changed the line sequence while the user request waited. */
    SendPeer(33, "K\r\n");
    Quiet();
    MbimLinesStatus(&Routes, &event);
    assert(event.Lines[1].SmsIndex == 9 && event.Lines[0].SmsIndex == 4);
    assert(event.Lines[1].Phone.Result && !event.Lines[1].Phone.Pending);
    answer.Request.Sequence = event.Lines[1].Phone.Sequence;
    assert(MbimLineCall(&Routes, &answer, ++Now));
    Out(35, 0xef, "AT+CLCCS\r", 9);
    SendPeer(33, "+CLCCS: 3,1,0,0,0,1,5,0\r\nOK\r\n");
    Out(35, 0xef, "ATA\r", 4);
    SendPeer(33, "OK\r\n");
    Out(35, 0xef, "AT+CLCCS\r", 9);
    SendPeer(33, "+CLCCS: 3,1,1,1,\"m=audio\",0,6,0\r\nOK\r\n");
    assert(Lines[1].Phone.State == MDM_PHONE_STATE_ACTIVE && !Lines[0].Phone.State);
    SendPeer(29, "NO CARRIER\r\n");
    assert(!Lines[1].Phone.State);
    Quiet();

    Peer(33, 0x53, NULL, 0);
    Out(33, 0x73, NULL, 0);
    Peer(29, 0x53, NULL, 0);
    Out(29, 0x73, NULL, 0);
    assert(Lines[1].TransportDown && Lines[0].ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED);
    assert(Lines[0].LastSmsIndex == 4 && !SimMuxFailed(&Mux));

    Expire(500);
    Expect(Sabm[3], 6);
    Expect(Sabm[4], 6);
    Feed(Ua[3], 6);
    MbimCoreTick(&Lines[1], Now);
    assert(Lines[1].TransportDown);
    Quiet();
    Feed(Ua[4], 6);
    MbimCoreTick(&Lines[1], Now);
    Out(35, 0xef, "AT+CPIN?\r", 9);
    SendPeer(33, "+CME ERROR: 10\r\n");
    assert(Lines[1].ReadyState == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
    assert(Lines[0].LastSmsIndex == 4 && Lines[0].ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED);
    Quiet();
    puts("CMUX to DSDS: simultaneous SIM1 SMS read and SIM2 ringing, stale action and answer passed");
    return 0;
}
