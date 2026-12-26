// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SmsPdu.h"
#include <string.h>
#include <wchar.h>

// 3GPP TS 23.038 default alphabet. ESC introduces an extension septet.
static const wchar_t alphabet[] =
    L"@£$¥èéùìòÇ\nØø\rÅå"
    L"Δ_ΦΓΛΩΠΨΣΘΞ\x1b" L"ÆæßÉ"
    L" !\"#¤%&'()*+,-./"
    L"0123456789:;<=>?"
    L"¡ABCDEFGHIJKLMNO"
    L"PQRSTUVWXYZÄÖÑÜ§"
    L"¿abcdefghijklmno"
    L"pqrstuvwxyzäöñüà";

static const struct {
    uint8_t code;
    wchar_t ch;
} extension[] = {
    {10, L'\f'}, {20, L'^'}, {40, L'{'}, {41, L'}'}, {47, L'\\'},
    {60, L'['}, {61, L'~'}, {62, L']'}, {64, L'|'}, {101, L'€'}
};

static void wipe(void *data, size_t length)
{
    volatile uint8_t *p = data;
    while (length--) *p++ = 0;
}

static int ucs2(uint32_t ch)
{
    return ch <= 0xfffd && (ch < 0xd800 || ch > 0xdfff);
}

static unsigned gsmCode(wchar_t ch, uint8_t *code)
{
    for (unsigned i = 0; i < 128; ++i) {
        if (alphabet[i] == ch && i != 27) {
            *code = (uint8_t)i;
            return 1;
        }
    }
    for (unsigned i = 0; i < sizeof(extension) / sizeof(extension[0]); ++i) {
        if (extension[i].ch == ch) {
            *code = extension[i].code;
            return 2;
        }
    }
    return 0;
}

// Each offset counts septets from the start of TP-UD, including header fill.
static void putSeptet(uint8_t *bytes, unsigned offset, uint8_t value)
{
    unsigned bit = offset * 7, shift = bit % 8;
    bytes[bit / 8] |= (uint8_t)(value << shift);
    if (shift > 1) bytes[bit / 8 + 1] |= (uint8_t)(value >> (8 - shift));
}

static unsigned address(const wchar_t *number, uint8_t *da)
{
    unsigned digits = 0;
    da[1] = 0x81;
    if (*number == L'+') {
        da[1] = 0x91;
        ++number;
    }
    for (; *number; ++number) {
        if ((*number == L'-' || *number == L' ') && digits &&
            number[1] >= L'0' && number[1] <= L'9') continue;
        if (*number < L'0' || *number > L'9' || digits == 20) return 0;
        uint8_t v = (uint8_t)(*number - L'0');
        uint8_t *b = da + 2 + digits / 2;
        if (digits & 1) *b = (uint8_t)((*b & 15) | (v << 4));
        else *b = (uint8_t)(0xf0 | v);
        ++digits;
    }
    da[0] = (uint8_t)digits;
    return digits ? 2 + (digits + 1) / 2 : 0;
}

unsigned SmsPduEncode(const wchar_t *number, const wchar_t *text, uint8_t reference,
                      SMS_SUBMIT *out)
{
    static const wchar_t hex[] = L"0123456789ABCDEF";
    uint8_t bytes[SMS_MAX_PDU] = {0}, code;
    unsigned count = 0, chars = 0, septets = 0, gsm = 1;
    if (!number || !text || !*text || !out) return 0;
    // Empty SMSC selects the network default. TP-MR and TP-PID are zero.
    unsigned da = address(number, bytes + 3);
    if (!da) goto invalid;
    for (; text[chars]; ++chars) {
        if (chars == SMS_MAX_TEXT || !ucs2(text[chars])) goto invalid;
        unsigned width = gsmCode(text[chars], &code);
        if (!width) gsm = 0;
        septets += width;
    }
    unsigned multi = gsm ? septets > 160 : chars > 70;
    bytes[1] = (uint8_t)(multi ? 0x41 : 0x01); // SMS-SUBMIT, no validity period
    bytes[4 + da] = (uint8_t)(gsm ? 0 : 8);
    uint8_t *ud = bytes + 6 + da;
    while (*text) {
        if (count == SMS_MAX_PARTS) goto invalid;
        unsigned used = 0;
        memset(ud, 0, 140);
        if (multi) {
            // UDHL, IEI=00, IEDL, reference, total (filled below), sequence.
            ud[0] = 5;
            ud[2] = 3;
            ud[3] = reference;
            ud[5] = (uint8_t)(count + 1);
            used = gsm ? 7 : 6;
        }
        while (*text) {
            if (gsm) {
                unsigned width = gsmCode(*text, &code);
                if (used + width > 160) break; // Never split an ESC pair.
                if (width == 2) putSeptet(ud, used++, 27);
                putSeptet(ud, used++, code);
            } else {
                if (used + 2 > 140) break;
                ud[used++] = (uint8_t)(*text >> 8);
                ud[used++] = (uint8_t)*text;
            }
            ++text;
        }
        ud[-1] = (uint8_t)used;
        unsigned n = 6 + da + (gsm ? (used * 7 + 7) / 8 : used);
        SMS_SUBMIT *part = &out[count++];
        for (unsigned i = 0; i < n; ++i) {
            part->hex[2 * i] = hex[bytes[i] >> 4];
            part->hex[2 * i + 1] = hex[bytes[i] & 15];
        }
        part->hex[2 * n] = 0;
        part->tpduBytes = (uint8_t)(n - 1); // Exclude the empty SMSC length.
    }
    if (multi) {
        for (unsigned i = 0; i < count; ++i) {
            unsigned offset = (6 + da + 4) * 2;
            out[i].hex[offset] = hex[count >> 4];
            out[i].hex[offset + 1] = hex[count & 15];
        }
    }
    wipe(bytes, sizeof(bytes));
    return count;
invalid:
    wipe(bytes, sizeof(bytes));
    wipe(out, count * sizeof(*out));
    return 0;
}

static int nibble(wchar_t ch)
{
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
    if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
    return -1;
}

// A received message always occupies one UI line. Remove direction overrides
// as well as controls which could make the message look like a second entry.
static wchar_t printable(unsigned ch)
{
    if (ch < 32 || (ch >= 0x7f && ch <= 0x9f) || ch == 0x061c ||
        ch == 0x200e || ch == 0x200f || (ch >= 0x2028 && ch <= 0x202e) ||
        (ch >= 0x2066 && ch <= 0x2069)) return L' ';
    return (wchar_t)ch;
}

static int unpack(const uint8_t *data, unsigned start, unsigned end, wchar_t *out)
{
    int escape = 0;
    for (unsigned i = start; i < end; ++i) {
        unsigned bit = i * 7, shift = bit % 8;
        unsigned code = data[bit / 8] >> shift;
        if (shift > 1) code |= (unsigned)data[bit / 8 + 1] << (8 - shift);
        code &= 127;
        if (escape) {
            wchar_t ch = 0xfffd;
            for (unsigned j = 0; j < sizeof(extension) / sizeof(extension[0]); ++j)
                if (extension[j].code == code) ch = extension[j].ch;
            *out++ = printable(ch);
            escape = 0;
        } else if (code == 27) {
            escape = 1;
        } else {
            *out++ = printable(alphabet[code]);
        }
    }
    *out = 0;
    return !escape;
}

static int peerAddress(const uint8_t *data, SMS_PART *out)
{
    unsigned length = data[0], ton = (data[1] >> 4) & 7;
    wchar_t *p = out->peer;
    data += 2;
    if (ton == 5) {
        // TP-OA length is in useful semi-octets even for alphanumeric senders.
        unsigned septets = length * 4 / 7;
        out->alpha = 1;
        return septets && unpack(data, 0, septets, p);
    }
    if (ton == 1) *p++ = L'+';
    for (unsigned i = 0; i < length; ++i) {
        unsigned digit = (data[i / 2] >> (4 * (i & 1))) & 15;
        if (digit == 15) return 0;
        *p++ = L"0123456789*#abc"[digit];
    }
    *p = 0;
    return 1;
}

static int header(const uint8_t *ud, unsigned length, SMS_PART *out)
{
    for (unsigned pos = 1; pos < length;) {
        if (length - pos < 2) return 0;
        unsigned id = ud[pos++], size = ud[pos++];
        if (length - pos < size) return 0;
        if (id == 0 || id == 8) {
            if (out->refBytes || size != (id == 0 ? 3u : 4u)) return 0;
            out->refBytes = (uint8_t)(size - 2);
            out->reference = (uint16_t)(size == 3 ? ud[pos] :
                                       (ud[pos] << 8) | ud[pos + 1]);
            out->total = ud[pos + size - 2];
            out->part = ud[pos + size - 1];
            if (!out->part || out->part > out->total) return 0;
        }
        // Port-directed data and national language tables are not plain
        // messages in the default alphabet.
        if (id == 4 || id == 5 || id == 0x24 || id == 0x25) return 0;
        pos += size;
    }
    return 1;
}

static int decode(const uint8_t *p, size_t size, SMS_PART *out)
{
    const uint8_t *end = p + size;
    if (size < 2 || *p > 11 || (size_t)*p + 2 > size) return 0;
    p += *p + 1;
    uint8_t first = *p++;
    if ((first & 3) > 1) return 0; // No status reports or commands.
    out->submit = first & 1;
    out->part = out->total = 1;
    if (out->submit) {
        if (p == end) return 0;
        ++p; // TP-MR
    }
    if (end - p < 2 || !*p || *p > 20 || !(p[1] & 0x80)) return 0;
    unsigned addressBytes = 2 + (*p + 1) / 2;
    if ((size_t)(end - p) < addressBytes + 3 || !peerAddress(p, out)) return 0;
    p += addressBytes;
    ++p; // TP-PID
    uint8_t dcs = out->dcs = *p++;
    int gsm;
    if (dcs < 0x80) {
        if ((dcs & 0x20) || (dcs & 4)) return 0; // compressed, 8-bit or reserved
        gsm = !(dcs & 8);
    } else if (dcs >= 0xc0 && dcs < 0xf0) {
        gsm = dcs < 0xe0; // message waiting
    } else if (dcs >= 0xf0 && dcs <= 0xf3) {
        gsm = 1;
    } else return 0;

    static const unsigned validity[] = {0, 7, 1, 7};
    unsigned skip = out->submit ? validity[(first >> 3) & 3] : 7;
    if ((size_t)(end - p) <= skip) return 0;
    p += skip; // TP-VP or TP-SCTS
    unsigned udl = *p++;
    unsigned bytes = gsm ? (udl * 7 + 7) / 8 : udl;
    if (bytes > 140 || (size_t)(end - p) != bytes) return 0;
    unsigned head = 0;
    if (first & 0x40) {
        if (!bytes) return 0;
        head = 1 + p[0];
        if (head > bytes || !header(p, head, out)) return 0;
    }
    if (gsm) {
        unsigned start = (head * 8 + 6) / 7;
        return start <= udl && unpack(p, start, udl, out->text);
    }
    if ((bytes - head) & 1) return 0;
    for (unsigned i = head; i < bytes; i += 2) {
        unsigned ch = ((unsigned)p[i] << 8) | p[i + 1];
        if (!ucs2(ch)) return 0;
        out->text[(i - head) / 2] = printable(ch);
    }
    return 1;
}

int SmsPduDecodeBytes(const uint8_t *bytes, size_t count, SMS_PART *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (bytes && count <= SMS_MAX_PDU && decode(bytes, count, out)) return 1;
    wipe(out, sizeof(*out));
    return 0;
}

unsigned SmsPduToBytes(const SMS_SUBMIT *part, uint8_t *bytes)
{
    if (!part || !bytes || !part->tpduBytes || part->tpduBytes >= SMS_MAX_PDU) return 0;
    unsigned n = 1u + part->tpduBytes;
    for (unsigned i = 0; i < n; ++i) {
        int a = nibble(part->hex[2 * i]), b = nibble(part->hex[2 * i + 1]);
        if (a < 0 || b < 0) return 0;
        bytes[i] = (uint8_t)(16 * a + b);
    }
    return !bytes[0] && !part->hex[n * 2] ? n : 0;
}

int SmsPduDecode(const wchar_t *hex, size_t chars, SMS_PART *out)
{
    uint8_t bytes[SMS_MAX_PDU];
    int ok = 0;
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!hex || (chars & 1) || chars > 2 * SMS_MAX_PDU) return 0;
    for (size_t i = 0; i < chars; i += 2) {
        int a = nibble(hex[i]), b = nibble(hex[i + 1]);
        if (a < 0 || b < 0) goto done;
        bytes[i / 2] = (uint8_t)(16 * a + b);
    }
    ok = decode(bytes, chars / 2, out);
done:
    wipe(bytes, sizeof(bytes));
    if (!ok) wipe(out, sizeof(*out));
    return ok;
}

static int sameGroup(const SMS_PART *a, const SMS_PART *b)
{
    return a->total == b->total && a->reference == b->reference &&
           a->refBytes == b->refBytes && a->dcs == b->dcs &&
           a->submit == b->submit && a->draft == b->draft &&
           a->alpha == b->alpha && a->flash == b->flash && !wcscmp(a->peer, b->peer);
}

int SmsPduJoin(SMS_INBOX *inbox, const SMS_PART *part, uint64_t now, wchar_t *out)
{
    return SmsPduJoinIndexed(inbox, part, now, out, NULL, NULL);
}

int SmsPduJoinIndexed(SMS_INBOX *inbox, const SMS_PART *part, uint64_t now, wchar_t *out,
                      uint32_t *firstIndex, int *incoming)
{
    SMS_PART *order[SMS_MAX_PARTS] = {0}, *slot = NULL;
    if (firstIndex) *firstIndex = part->index;
    if (!part->part || part->part > part->total) return -1;
    if (part->total == 1) {
        memcpy(out, part->text, sizeof(part->text));
        return 1;
    }
    for (unsigned i = 0; i < SMS_MAX_PARTS; ++i) {
        SMS_PART *p = &inbox->parts[i];
        if (p->part && now - inbox->arrived[i] > 30 * 60 * 1000)
            wipe(p, sizeof(*p));
        if (!p->part) {
            if (!slot) slot = p;
        } else if (sameGroup(p, part)) {
            order[p->part - 1] = p;
        }
    }
    SMS_PART *previous = order[part->part - 1];
    if (previous) {
        if (!wcscmp(previous->text, part->text)) {
            if (incoming && *incoming) previous->incoming = 1;
            return 0;
        }
        // A reused reference with conflicting payload is ambiguous.
        for (unsigned i = 0; i < part->total; ++i)
            if (order[i]) wipe(order[i], sizeof(*slot));
        return -1;
    }
    if (!slot) return -1;
    *slot = *part;
    slot->incoming = incoming && *incoming;
    inbox->arrived[slot - inbox->parts] = now;
    order[part->part - 1] = slot;
    for (unsigned i = 0; i < part->total; ++i)
        if (!order[i]) return 0;

    if (firstIndex) *firstIndex = order[0]->index;
    size_t used = 0;
    int ok = 1;
    for (unsigned i = 0; i < part->total; ++i) {
        if (incoming && order[i]->incoming) *incoming = 1;
        size_t len = wcslen(order[i]->text);
        if (len > SMS_MAX_TEXT - used) ok = -1;
        else if (ok > 0) {
            memcpy(out + used, order[i]->text, len * sizeof(*out));
            used += len;
        }
        wipe(order[i], sizeof(*slot));
    }
    out[used] = 0;
    return ok;
}
