// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../SmsPdu.h"
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static SMS_SUBMIT wire[SMS_MAX_PARTS];
static SMS_INBOX box;
static wchar_t joined[SMS_MAX_TEXT + 1];
static wchar_t body[SMS_MAX_TEXT + 2];
static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) return __LINE__; } while (0)
#define DECODE(hex) SmsPduDecode((hex), wcslen(hex), &part)

static int run(void)
{
    SMS_PART part, other;
    uint8_t raw[SMS_MAX_PDU];
    // Synthetic DELIVER. Alphanumeric originator, then nonempty SMSC,
    // international odd-length numeric sender, UCS-2 and a line break.
    CHECK(DECODE(L"000009D0C8329BFD0600006212100000000005C8329BFD06"));
    CHECK(!wcscmp(part.peer, L"Hello") && !wcscmp(part.text, L"Hello") && part.alpha);
    CHECK(DECODE(L"02912100039121F300086212100000000006D55C000AAE00"));
    CHECK(!wcscmp(part.peer, L"+123") && !wcscmp(part.text, L"한 글"));
    CHECK(!part.submit && part.total == 1);
    CHECK(DECODE(L"0000038121F300F1621210000000000141"));
    CHECK(!wcscmp(part.peer, L"123") && !wcscmp(part.text, L"A"));
    CHECK(DECODE(L"0000038121F300E06212100000000004202EAE00"));
    CHECK(!wcscmp(part.text, L" 글"));

    CHECK(SmsPduEncode(L"+1-23", L"한글", 1, wire) == 1);
    CHECK(!wcscmp(wire[0].hex, L"000100039121F3000804D55CAE00"));
    CHECK(wire[0].tpduBytes == 13);
    CHECK(SmsPduToBytes(wire, raw) == 14 && !raw[0] && raw[1] == 1);
    CHECK(SmsPduDecodeBytes(raw, 14, &part) && part.submit && !wcscmp(part.text, L"한글"));
    for (size_t n = 0; n < 14; ++n) CHECK(!SmsPduDecodeBytes(raw, n, &part));
    CHECK(!SmsPduDecodeBytes(NULL, 14, &part));
    CHECK(!SmsPduDecodeBytes(raw, SMS_MAX_PDU + 1, &part));
    wire[0].hex[0] = L'F';
    CHECK(!SmsPduToBytes(wire, raw));
    wire[0].hex[0] = L'X';
    CHECK(!SmsPduToBytes(wire, raw));
    wire[0].tpduBytes = SMS_MAX_PDU;
    CHECK(!SmsPduToBytes(wire, raw));
    CHECK(SmsPduEncode(L"12 34", L"Hello", 1, wire) == 1);
    CHECK(!wcscmp(wire[0].hex, L"00010004812143000005C8329BFD06"));
    CHECK(DECODE(L"001100048121430000AA05C8329BFD06"));
    CHECK(part.submit && !wcscmp(part.text, L"Hello") && !wcscmp(part.peer, L"1234"));
    const wchar_t *extended = L"@£¥ÄñæΓΣΔ^{}\\[~]|€";
    CHECK(SmsPduEncode(L"1", extended, 3, wire) == 1);
    CHECK(DECODE(wire[0].hex) && !part.dcs && !wcscmp(extended, part.text));

    // 8-bit concatenation reference and a single septet after one fill bit.
    CHECK(DECODE(L"0040038121F30000621210000000000805000334020284"));
    CHECK(!wcscmp(part.text, L"B") && part.part == 2 && part.reference == 0x34);
    CHECK(!SmsPduJoin(&box, &part, 0, joined));
    CHECK(!SmsPduJoin(&box, &part, 1, joined));
    CHECK(DECODE(L"0040038121F3000062121000000000090608040034020143"));
    CHECK(part.refBytes == 2 && !wcscmp(part.text, L"C"));
    CHECK(!SmsPduJoin(&box, &part, 2, joined));
    CHECK(DECODE(L"0040038121F30000621210000000000805000334020182"));
    CHECK(SmsPduJoin(&box, &part, 3, joined) == 1 && !wcscmp(joined, L"AB"));
    CHECK(DECODE(L"0040038121F3000062121000000000090608040034020244"));
    CHECK(SmsPduJoin(&box, &part, 4, joined) == 1 && !wcscmp(joined, L"CD"));
    CHECK(DECODE(L"0040038121F30008621210000000000906080412340201D55C"));
    CHECK(part.reference == 0x1234 && !wcscmp(part.text, L"한"));
    CHECK(!SmsPduJoin(&box, &part, 5, joined));
    other = part;
    other.part = 2;
    other.peer[0] = L'2';
    CHECK(!SmsPduJoin(&box, &other, 6, joined)); // distinct sender
    other.peer[0] = part.peer[0];
    CHECK(!SmsPduJoin(&box, &other, 1800010, joined)); // stale part 1
    other.text[0] = L'글';
    CHECK(SmsPduJoin(&box, &other, 1800011, joined) == -1);
    memset(&box, 0, sizeof(box));
    CHECK(DECODE(L"0040038121F30000621210000000000805000334020182"));
    int fresh = 1;
    uint32_t firstIndex = 0;
    part.index = 12;
    CHECK(!SmsPduJoinIndexed(&box, &part, 1, joined, &firstIndex, &fresh));
    CHECK(DECODE(L"0040038121F30000621210000000000805000334020284"));
    part.index = 23;
    fresh = 0;
    CHECK(SmsPduJoinIndexed(&box, &part, 2, joined, &firstIndex, &fresh) == 1);
    CHECK(fresh && firstIndex == 12 && !wcscmp(joined, L"AB"));

    for (unsigned width = 0; width < 3; ++width) {
        unsigned single = width == 0 ? 160 : width == 1 ? 80 : 70;
        unsigned split = width == 0 ? 153 : width == 1 ? 76 : 67;
        for (unsigned len = 1; len <= 500; ++len) {
            body[len - 1] = L"X^한"[width];
            body[len] = 0;
            unsigned n = SmsPduEncode(L"+123", body, 0x81, wire);
            CHECK(n == (len <= single ? 1 : (len + split - 1) / split));
            for (unsigned i = n; i > 0; --i) {
                CHECK((wire[i - 1].tpduBytes + 1u) * 2 == wcslen(wire[i - 1].hex));
                CHECK(DECODE(wire[i - 1].hex) && part.total == n && part.part == i);
                unsigned bytes = SmsPduToBytes(&wire[i - 1], raw);
                CHECK(bytes == wire[i - 1].tpduBytes + 1u && bytes <= sizeof(raw));
                CHECK(SmsPduDecodeBytes(raw, bytes, &other));
                CHECK(!wcscmp(part.peer, other.peer) && !wcscmp(part.text, other.text) &&
                      part.part == other.part && part.total == other.total &&
                      part.reference == other.reference && part.submit == other.submit);
                CHECK(part.submit && part.dcs == (width == 2 ? 8 : 0));
                CHECK(!wcscmp(part.peer, L"+123"));
                CHECK(SmsPduJoin(&box, &part, len, joined) == (i == 1));
            }
            CHECK(!wcscmp(joined, body));
        }
    }
    for (unsigned i = 0; i <= SMS_MAX_TEXT; ++i) body[i] = L'A';
    CHECK(!SmsPduEncode(L"12", body, 0, wire));
    body[SMS_MAX_TEXT] = 0;
    CHECK(SmsPduEncode(L"12", body, 0, wire) == 255);
    for (int i = 254; i >= 0; --i) {
        CHECK(DECODE(wire[i].hex));
        CHECK(SmsPduJoin(&box, &part, 0, joined) == (i == 0));
    }
    CHECK(!wcscmp(joined, body));
    body[152] = L'^';
    body[161] = 0;
    CHECK(SmsPduEncode(L"12", body, 0, wire) == 2);
    CHECK(DECODE(wire[0].hex) && wcslen(part.text) == 152);
    CHECK(DECODE(wire[1].hex) && part.text[0] == L'^');
    for (size_t i = 0; i < wcslen(wire[0].hex); ++i)
        CHECK(!SmsPduDecode(wire[0].hex, i, &part));

    CHECK(!SmsPduEncode(NULL, L"A", 0, wire));
    CHECK(!SmsPduEncode(L"123", NULL, 0, wire));
    CHECK(!SmsPduEncode(L"123", L"", 0, wire));
    CHECK(!SmsPduEncode(L"+", L"a", 0, wire));
    CHECK(!SmsPduEncode(L"12#3", L"a", 0, wire));
    CHECK(!SmsPduEncode(L"111111111111111111111", L"a", 0, wire));
    CHECK(!SmsPduEncode(L"1", L"\xd800\xdc00", 0, wire));
    CHECK(!DECODE(L""));
    CHECK(!DECODE(L"0x"));
    CHECK(!DECODE(L"000"));
    CHECK(!DECODE(L"0000038121F30004621210000000000141")); // 8-bit payload
    CHECK(!DECODE(L"0000038121F30020621210000000000141")); // compression
    CHECK(!DECODE(L"0000038121F30008621210000000000141")); // odd UCS-2
    CHECK(!DECODE(L"0000038121F300086212100000000002D800")); // surrogate
    CHECK(!DECODE(L"0000038121F3000062121000000000011B")); // trailing ESC
    CHECK(!DECODE(L"0040038121F30000621210000000000805000334020082"));
    CHECK(!DECODE(L"0040038121F30000621210000000000805000334020382"));
    CHECK(!DECODE(L"0040038121F30000621210000000000805000434020182"));
    CHECK(!DECODE(L"0040038121F300006212100000000008FF000334020182"));
    return 0;
}

int main(void)
{
    int line = run();
    if (line) fprintf(stderr, "Failed at SmsPduTest.c line %d\n", line);
    else printf("SMS PDU tests passed, %u checks\n", checks);
    return line != 0;
}
