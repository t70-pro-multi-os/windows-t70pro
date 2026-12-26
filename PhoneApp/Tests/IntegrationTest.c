/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Use the driver's synthetic modem and MBIM host, plus the actual app logic.
 * No OS modem calls, no serial devices or radio access in this executable. */
#include "../CallLogic.h"
#include "../SmsPdu.h"
#include <wchar.h>
#define Idle PortIdle
#define Answer HostResponse
#define main TransportSuite
#include "../../MtkWwan/Tests/MbimTransportTest.c"
#undef main
#undef Answer
#undef Idle

static void Incoming(void)
{
    Start();
    Discard();
    Modem("+CIREGU: 1,1\r\nRING\r\n+CLIP: \"555\",145\r\n");
    MDM_PHONE_STATUS s = PhoneStatus();
    MDM_PHONE_REQUEST cmd;
    assert(s.State == Ringing && CallRequest(&s, Answer, L"", &cmd));
    Modem("NO CARRIER\r\nRING\r\n+CLIP: \"123\",145\r\n");
    assert(!MbimCorePhoneRequest(&Core, &cmd, ++Now));
    s = PhoneStatus();
    assert(!strcmp(s.Number, "+123") && CallRequest(&s, Answer, L"", &cmd));
    assert(MbimCorePhoneRequest(&Core, &cmd, ++Now));
    Expect("AT+CLCCS", LIST_RING OK);
    Expect("ATA", OK);
    assert(PhoneStatus().State != Talking);
    Expect("AT+CLCCS", LIST_ACTIVE OK);
    s = PhoneStatus();
    assert(s.State == Talking && CallRequest(&s, Hangup, L"", &cmd));
    assert(MbimCorePhoneRequest(&Core, &cmd, ++Now));
    Expect("AT+CLCCS", LIST_ACTIVE OK);
    Expect("AT+CHLD=13", OK);
    Expect("AT+CLCCS", OK);
    assert(PhoneStatus().State == Idle);
    PortIdle();
}

static void ReadKoreanSms(void)
{
    Start();
    Discard();
    Modem("+CMTI: \"SM\",3\r\n");
    const uint8_t *store = Indication(MBIM_CID_SMS_MESSAGE_STORE_STATUS);
    assert(store && Get32(store) == MBIM_SMS_STATUS_FLAG_NEW_MESSAGE);
    uint8_t read[12];
    Put32(read, MBIM_SMS_FORMAT_PDU);
    Put32(read + 4, MBIM_SMS_FLAG_INDEX);
    Put32(read + 8, Get32(store + 4));
    Command(Sms, MBIM_CID_SMS_READ, MBIM_COMMAND_TYPE_QUERY, read, sizeof(read));
    Expect("AT+CMGR=3", "+CMGR: 0,,21\r\n0000039121F300086212100000000006D55C000AAE00\r\n" OK);
    const uint8_t *info = HostResponse(MBIM_STATUS_SUCCESS);
    assert(info && Get32(info + 4) == 1 && PhoneStatus().SmsEvents == 1);
    const uint8_t *record = info + Get32(info + 8);
    const uint8_t *bytes = record + Get32(record + 8);
    uint32_t count = Get32(record + 12);
    assert(count && count <= SMS_MAX_PDU);
    const wchar_t *digits = L"0123456789ABCDEF";
    wchar_t hex[2 * SMS_MAX_PDU + 1] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        hex[i * 2] = digits[bytes[i] >> 4];
        hex[i * 2 + 1] = digits[bytes[i] & 15];
    }
    SMS_PART part = {0};
    assert(SmsPduDecode(hex, count * 2, &part));
    assert(!wcscmp(part.peer, L"+123") && !wcscmp(part.text, L"한 글"));
    PortIdle();
}

int main(void)
{
    Incoming();
    ReadKoreanSms();
    puts("App to modem core: stale calls, answer, release and Korean SMS passed");
    return 0;
}
