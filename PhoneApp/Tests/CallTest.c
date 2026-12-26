/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../CallLogic.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    MDM_PHONE_REQUEST req;
    MDM_PHONE_STATUS s = {.Version = 1, .Sequence = 45};
    char number[32];
    assert(CallNumber(L" +1 (555) 010-0 ", number) && !strcmp(number, "+15550100"));
    assert(!CallNumber(L" ", number) && !CallNumber(L"+", number));
    assert(!CallNumber(L"12345678901234567890123456789012", number) && !number[0]);
    assert(!CallNumber(L"555\n", number) && !CallNumber(L"01+23", number));
    assert(!CallNumber(L"123;AT", number) && !CallNumber(L"*123#", number));
    assert(!CallRequest(&s, Answer, L"", &req));
    assert(!CallRequest(&s, Hangup, L"", &req));
    assert(!CallAvailable(&s, Dial));
    s.Ims = MDM_PHONE_IMS_REGISTERED;
    assert(CallRequest(&s, Dial, L"555-0100", &req) && !strcmp(req.Number, "5550100"));
    assert(req.Sequence == 45 && req.Version == 1 && req.Action == Dial);
    s.State = Ringing;
    assert(!CallRequest(&s, Dial, L"5550100", &req));
    assert(CallRequest(&s, Answer, L"ignored", &req) && !req.Number[0]);
    assert(CallRequest(&s, Hangup, L"", &req));
    s.Pending = Answer;
    assert(!CallRequest(&s, Answer, L"", &req) && !req.Action);
    s.Pending = 0;
    s.State = Talking;
    assert(!CallAvailable(&s, Dial) && !CallAvailable(&s, Answer) && CallAvailable(&s, Hangup));
    s.State = Ending;
    assert(!CallAvailable(&s, Hangup) && CallAvailable(&s, Refresh));
    s.Version = 2;
    assert(!CallAvailable(&s, Refresh));
    puts("Call state, sequence, input and command checks passed");
}
