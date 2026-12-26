/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../Mobile.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void LayoutChecks(void)
{
    unsigned cases = 0;
    for (int w = 320; w <= 488; w += 7) {
        for (int h = 540; h <= 860; h += 10) {
            for (int i = 0; i < 20; ++i) {
                MobileView v = {.page = i < 10 ? (enum Page)(i / 2) : Call,
                    .empty = (i & 1) != 0, .viewing = i == 7, .unread = true,
                    .pending = i == 14, .confirm = i == 15,
                    .bubbleWidth = (w - 320) * 4, .bubbleHeight = (h - 540) * 3, .outgoing = w % 2 == 0,
                    .audio = i >= 16 ? (LINK_PHASE)(i - 16) : AudioOff,
                    .state = i < 10 ? Ringing : i >= 16 ? Talking : (unsigned)(i - 10) % 4 + 1};
                Screen s = {.w = w, .h = h};
                Layout(&s, &v);
                assert(s.count > 0 && s.count <= 64);
                for (int j = 0; j < s.count; ++j) {
                    const Part *p = &s.items[j];
                    assert(p->w > 0 && p->h > 0 && p->x >= 0 && p->y >= 0);
                    assert(p->x + p->w <= w && p->y + p->h <= h);
                    if (p->id == 0) continue;
                    assert(FindPart(&s, p->id) == p);
                    assert(p->w >= 40 && p->h >= 40);
                    assert(Hit(&s, p->x + p->w / 2, p->y + p->h / 2) == p->id);
                    for (int k = 0; k < j; ++k) {
                        const Part *q = &s.items[k];
                        assert(!q->id || q->x + q->w <= p->x || p->x + p->w <= q->x ||
                               q->y + q->h <= p->y || p->y + p->h <= q->y);
                    }
                }
                if (v.confirm) {
                    assert(FindPart(&s, ConfirmYes) && FindPart(&s, ConfirmNo));
                    assert(!FindPart(&s, AnswerButton) && !FindPart(&s, DialButton));
                } else if (v.page == Keypad) {
                    for (int k = 0; k < 12; ++k) assert(FindPart(&s, Digit + k));
                } else if (v.page == Call) {
                    assert((FindPart(&s, AnswerButton) != NULL) == (v.state == Ringing && !v.pending));
                    assert(!FindPart(&s, DialButton));
                    if (v.state == Talking && !v.pending) {
                        assert(FindPart(&s, EndButton));
                        if (v.audio == AudioOff) assert(FindPart(&s, UseSpeaker) && FindPart(&s, UseWired));
                        else assert(FindPart(&s, DisconnectAudio) && !FindPart(&s, UseSpeaker));
                        assert(!!FindPart(&s, MuteMic) == (v.audio == AudioLive));
                        assert(!!FindPart(&s, UnmuteMic) == (v.audio == AudioMuted));
                    } else assert(!FindPart(&s, UseSpeaker) && !FindPart(&s, UseWired));
                }
                ++cases;
            }
        }
    }
    printf("Mobile layout and touch targets passed: %u states and sizes\n", cases);
}

int main(void)
{
    LayoutChecks();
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
    puts("Call UI: state, sequence, input and command checks passed");
}
