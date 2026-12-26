/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CallLogic.h"
#include <string.h>

/* Strip visual separators. Reject service codes, embedded punctuation,
 * extensions and any overlong number instead of dialing a prefix. */
bool CallNumber(const wchar_t *text, char out[32])
{
    unsigned n = 0;
    memset(out, 0, 32);
    for (; *text; ++text) {
        wchar_t c = *text;
        if (c == ' ' || c == '-' || c == '(' || c == ')')
            continue;
        if (n >= 31 || !((c >= '0' && c <= '9') || (c == '+' && !n))) {
            memset(out, 0, 32);
            return false;
        }
        out[n++] = (char)c;
    }
    return n > (unsigned)(out[0] == '+');
}

bool CallAvailable(const MDM_PHONE_STATUS *s, unsigned action)
{
    if (s->Version != MDM_PHONE_VERSION || s->Pending || s->State > Ending)
        return false;
    switch (action) {
    case Dial: return s->State == Idle && s->Ims == MDM_PHONE_IMS_REGISTERED;
    case Answer: return s->State == Ringing;
    case Hangup: return s->State == Ringing || s->State == Dialing || s->State == Talking;
    case Refresh: return true;
    default: return false;
    }
}

bool CallRequest(const MDM_PHONE_STATUS *s, unsigned action, const wchar_t *number, MDM_PHONE_REQUEST *r)
{
    memset(r, 0, sizeof(*r));
    if (!CallAvailable(s, action) || (action == Dial && !CallNumber(number, r->Number)))
        return false;
    r->Version = s->Version;
    r->Action = action;
    r->Sequence = s->Sequence;
    return true;
}
