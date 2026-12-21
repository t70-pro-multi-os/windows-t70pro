// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FmLogic.h"

/* ---- small helpers ---- */

void FmZero(void *p, size_t n)
{
    volatile uint8_t *d = (volatile uint8_t *)p;
    while (n--)
        *d++ = 0;
}

void FmCopy(void *d, const void *s, size_t n)
{
    uint8_t *dd = (uint8_t *)d;
    const uint8_t *ss = (const uint8_t *)s;
    if (dd == ss || !n)
        return;
    if (dd < ss) {
        while (n--)
            *dd++ = *ss++;
    } else {
        while (n--)
            dd[n] = ss[n];
    }
}

size_t FmStrLen(const FmChar *s)
{
    size_t n = 0;
    if (s)
        while (s[n])
            n++;
    return n;
}

int FmStrEq(const FmChar *a, const FmChar *b)
{
    size_t i = 0;
    for (;; i++) {
        if (a[i] != b[i])
            return 0;
        if (!a[i])
            return 1;
    }
}

static FmChar FmLowerAscii(FmChar c)
{
    return (c >= 'A' && c <= 'Z') ? (FmChar)(c + 32) : c;
}

int FmStrEqNoCase(const FmChar *a, const FmChar *b)
{
    size_t i = 0;
    for (;; i++) {
        if (FmLowerAscii(a[i]) != FmLowerAscii(b[i]))
            return 0;
        if (!a[i])
            return 1;
    }
}

static int FmStrCmp(const FmChar *a, const FmChar *b)
{
    size_t i = 0;
    for (;; i++) {
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
        if (!a[i])
            return 0;
    }
}

size_t FmStrCopy(FmChar *d, size_t cap, const FmChar *s)
{
    size_t n = 0;
    if (!cap)
        return 0;
    while (s && s[n] && n + 1 < cap) {
        d[n] = s[n];
        n++;
    }
    /* never end on half of a surrogate pair */
    if (n && d[n - 1] >= 0xD800 && d[n - 1] <= 0xDBFF && s[n])
        n--;
    d[n] = 0;
    return n;
}

size_t FmAsciiCopy(FmChar *d, size_t cap, const char *s)
{
    size_t n = 0;
    if (!cap)
        return 0;
    while (s[n] && n + 1 < cap) {
        d[n] = (FmChar)(uint8_t)s[n];
        n++;
    }
    d[n] = 0;
    return n;
}

size_t FmFormatUInt(FmChar *d, size_t cap, uint32_t v)
{
    FmChar t[11];
    size_t n = 0, i;
    do {
        t[n++] = (FmChar)('0' + v % 10);
        v /= 10;
    } while (v);
    if (n + 1 > cap) {
        if (cap)
            d[0] = 0;
        return 0;
    }
    for (i = 0; i < n; i++)
        d[i] = t[n - 1 - i];
    d[n] = 0;
    return n;
}

/* ---- band ---- */

void FmBandMake(FmBand *band, uint32_t hwMinKHz, uint32_t hwMaxKHz, uint32_t spacingKHz, int spacing50)
{
    uint32_t lo = FM_DEFAULT_MIN_KHZ, hi = FM_DEFAULT_MAX_KHZ;
    const uint32_t anchor = FM_DEFAULT_MIN_KHZ;
    uint32_t sp = spacingKHz;

    if (sp != 50 && sp != 100 && sp != 200)
        sp = FM_DEFAULT_SPACING_KHZ;
    if (sp == 50 && !spacing50)
        sp = FM_DEFAULT_SPACING_KHZ;
    if (hwMinKHz && hwMaxKHz && hwMinKHz < hwMaxKHz) {
        if (hwMinKHz > lo)
            lo = hwMinKHz;
        if (hwMaxKHz < hi)
            hi = hwMaxKHz;
        if (lo >= hi) {
            /* No overlap with the default band: the receiver's own range. */
            lo = hwMinKHz;
            hi = hwMaxKHz;
        }
    }
    /* Raster anchored at 87.5 MHz; the band edge moves inwards onto it. */
    if (lo > anchor)
        lo = anchor + ((lo - anchor + sp - 1) / sp) * sp;
    else if (lo < anchor)
        lo = anchor - ((anchor - lo) / sp) * sp;
    if (hi < lo)
        hi = lo;
    hi = lo + ((hi - lo) / sp) * sp;
    band->MinKHz = lo;
    band->MaxKHz = hi;
    band->SpacingKHz = sp;
}

uint32_t FmBandSnap(const FmBand *band, uint32_t kHz)
{
    uint32_t n, f;
    if (kHz <= band->MinKHz)
        return band->MinKHz;
    if (kHz >= band->MaxKHz)
        return band->MaxKHz;
    n = (kHz - band->MinKHz + band->SpacingKHz / 2) / band->SpacingKHz;
    f = band->MinKHz + n * band->SpacingKHz;
    return f > band->MaxKHz ? band->MaxKHz : f;
}

int FmBandIsChannel(const FmBand *band, uint32_t kHz)
{
    return kHz >= band->MinKHz && kHz <= band->MaxKHz && (kHz - band->MinKHz) % band->SpacingKHz == 0;
}

uint32_t FmBandStep(const FmBand *band, uint32_t kHz, int up)
{
    uint32_t base;
    if (kHz < band->MinKHz || kHz > band->MaxKHz)
        return up ? band->MinKHz : band->MaxKHz;
    base = band->MinKHz + ((kHz - band->MinKHz) / band->SpacingKHz) * band->SpacingKHz;
    if (up)
        return base + band->SpacingKHz > band->MaxKHz ? band->MinKHz : base + band->SpacingKHz;
    if (base < kHz)
        return base;
    return base == band->MinKHz ? band->MaxKHz : base - band->SpacingKHz;
}

uint32_t FmBandChannels(const FmBand *band)
{
    return (band->MaxKHz - band->MinKHz) / band->SpacingKHz + 1;
}

size_t FmFormatMHz(FmChar *out, size_t cap, uint32_t kHz)
{
    FmChar t[16];
    size_t n = FmFormatUInt(t, sizeof t / sizeof t[0], kHz / 1000);
    uint32_t frac = kHz % 1000, digits = 3, div = 100, i;

    if (frac % 100 == 0)
        digits = 1;
    else if (frac % 10 == 0)
        digits = 2;
    t[n++] = '.';
    for (i = 0; i < digits; i++) {
        t[n++] = (FmChar)('0' + (frac / div) % 10);
        div /= 10;
    }
    t[n] = 0;
    return FmStrCopy(out, cap, t) == n ? n : 0;
}

static int FmDigit(FmChar c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 0xFF10 && c <= 0xFF19) /* full-width digits */
        return c - 0xFF10;
    return -1;
}

static int FmIsSpace(FmChar c)
{
    return c == ' ' || c == '\t' || c == 0xA0 || c == 0x3000;
}

int FmParseFrequency(const FmChar *text, const FmBand *band, uint32_t *kHz)
{
    size_t i = 0;
    uint32_t whole = 0, frac = 0, wholeDigits = 0, fracDigits = 0, value = 0;
    int separator = 0, unit = 0, d;

    while (FmIsSpace(text[i]))
        i++;
    if (!text[i])
        return FM_PARSE_EMPTY;
    while ((d = FmDigit(text[i])) >= 0) {
        if (++wholeDigits > 6)
            return FM_PARSE_INVALID;
        whole = whole * 10 + (uint32_t)d;
        i++;
    }
    if (text[i] == '.' || text[i] == ',' || text[i] == 0xFF0E) {
        separator = 1;
        i++;
        while ((d = FmDigit(text[i])) >= 0) {
            if (++fracDigits > 3)
                return FM_PARSE_INVALID;
            frac = frac * 10 + (uint32_t)d;
            i++;
        }
    }
    if (!wholeDigits && !fracDigits)
        return FM_PARSE_INVALID;
    while (FmIsSpace(text[i]))
        i++;
    if (FmLowerAscii(text[i]) == 'm' && FmLowerAscii(text[i + 1]) == 'h' && FmLowerAscii(text[i + 2]) == 'z') {
        unit = 1;
        i += 3;
        while (FmIsSpace(text[i]))
            i++;
    }
    if (text[i])
        return FM_PARSE_INVALID;

    if (separator || unit) {
        while (fracDigits < 3) {
            frac *= 10;
            fracDigits++;
        }
        if (whole > 1000)
            return FM_PARSE_OUT_OF_BAND;
        value = whole * 1000 + frac;
    } else {
        /* A plain number: MHz, tenths of a MHz or kHz, whichever is in band. */
        uint32_t candidates[3], c;
        candidates[0] = whole <= 1000 ? whole * 1000 : 0;
        candidates[1] = whole <= 10000 ? whole * 100 : 0;
        candidates[2] = whole;
        for (c = 0; c < 3; c++) {
            if (candidates[c] >= band->MinKHz && candidates[c] <= band->MaxKHz) {
                value = candidates[c];
                break;
            }
        }
        if (c == 3)
            return FM_PARSE_OUT_OF_BAND;
    }
    if (value < band->MinKHz || value > band->MaxKHz)
        return FM_PARSE_OUT_OF_BAND;
    *kHz = FmBandSnap(band, value);
    return FM_PARSE_OK;
}

uint32_t FmSignalBars(int32_t rssiDbm)
{
    if (rssiDbm >= -65)
        return 4;
    if (rssiDbm >= -75)
        return 3;
    if (rssiDbm >= -85)
        return 2;
    if (rssiDbm >= -95)
        return 1;
    return 0;
}

/* ---- text ---- */

/* IEC 62106 basic character table, codes 0x80..0xFF (0 = unused). */
static const uint16_t FmRdsHigh[128] = {
    0x00E1, 0x00E0, 0x00E9, 0x00E8, 0x00ED, 0x00EC, 0x00F3, 0x00F2,
    0x00FA, 0x00F9, 0x00D1, 0x00C7, 0x015E, 0x00DF, 0x00A1, 0x0132,
    0x00E2, 0x00E4, 0x00EA, 0x00EB, 0x00EE, 0x00EF, 0x00F4, 0x00F6,
    0x00FB, 0x00FC, 0x00F1, 0x00E7, 0x015F, 0x011F, 0x0131, 0x0133,
    0x00AA, 0x03B1, 0x00A9, 0x2030, 0x011E, 0x011B, 0x0148, 0x0151,
    0x03C0, 0x20AC, 0x00A3, 0x0024, 0x2190, 0x2191, 0x2192, 0x2193,
    0x00BA, 0x00B9, 0x00B2, 0x00B3, 0x00B1, 0x0130, 0x0144, 0x0171,
    0x00B5, 0x00BF, 0x00F7, 0x00B0, 0x00BC, 0x00BD, 0x00BE, 0x00A7,
    0x00C1, 0x00C0, 0x00C9, 0x00C8, 0x00CD, 0x00CC, 0x00D3, 0x00D2,
    0x00DA, 0x00D9, 0x0158, 0x010C, 0x0160, 0x017D, 0x0110, 0x013F,
    0x00C2, 0x00C4, 0x00CA, 0x00CB, 0x00CE, 0x00CF, 0x00D4, 0x00D6,
    0x00DB, 0x00DC, 0x0159, 0x010D, 0x0161, 0x017E, 0x0111, 0x0140,
    0x00C3, 0x00C5, 0x00C6, 0x0152, 0x0177, 0x00DD, 0x00D5, 0x00D8,
    0x00DE, 0x014A, 0x0154, 0x0106, 0x015A, 0x0179, 0x0166, 0x00F0,
    0x00E3, 0x00E5, 0x00E6, 0x0153, 0x0175, 0x00FD, 0x00F5, 0x00F8,
    0x00FE, 0x014B, 0x0155, 0x0107, 0x015B, 0x017A, 0x0167, 0x0000,
};

size_t FmRdsToText(FmChar *out, size_t cap, const char *bytes, size_t maxBytes)
{
    size_t i, n = 0;
    int space = 0;
    if (!cap)
        return 0;
    for (i = 0; i < maxBytes; i++) {
        uint8_t c = (uint8_t)bytes[i];
        FmChar u;
        if (c == 0 || c == 0x0D)
            break;
        if (c == ' ' || c == 0x0A || c == 0x0B || c == 0x09) {
            space = n != 0;
            continue;
        }
        if (c < 0x20 || c == 0x7F)
            continue;
        if (c >= 0x80)
            u = FmRdsHigh[c - 0x80];
        else if (c == 0x24)
            u = 0x00A4;
        else if (c == 0x5E)
            u = 0x2015;
        else if (c == 0x60)
            u = 0x2016;
        else if (c == 0x7E)
            u = 0x203E;
        else
            u = c;
        if (!u)
            continue;
        if (n + 1 + (space ? 1 : 0) >= cap)
            break;
        if (space)
            out[n++] = ' ';
        space = 0;
        out[n++] = u;
    }
    out[n] = 0;
    return n;
}

size_t FmCleanName(FmChar *out, size_t cap, const FmChar *in)
{
    size_t i, n = 0;
    int space = 0;
    if (!cap)
        return 0;
    for (i = 0; in && in[i]; i++) {
        FmChar c = in[i], c2 = 0;
        int units = 1;
        if (FmIsSpace(c) || c == 0x0A || c == 0x0D || c == 0x2028 || c == 0x2029) {
            space = n != 0;
            continue;
        }
        if (c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0xFEFF)
            continue;
        if (c >= 0xDC00 && c <= 0xDFFF)
            continue; /* lone low surrogate */
        if (c >= 0xD800 && c <= 0xDBFF) {
            c2 = in[i + 1];
            if (!(c2 >= 0xDC00 && c2 <= 0xDFFF))
                continue; /* lone high surrogate */
            units = 2;
        }
        if (n + (size_t)units + (space ? 1 : 0) + 1 > cap)
            break;
        if (space)
            out[n++] = ' ';
        space = 0;
        out[n++] = c;
        if (units == 2) {
            out[n++] = c2;
            i++;
        }
    }
    out[n] = 0;
    return n;
}

size_t FmUtf8ToUtf16(FmChar *out, size_t cap, const char *s, size_t n)
{
    size_t i = 0, o = 0;
    if (!cap)
        return 0;
    while (i < n && s[i]) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp = 0xFFFD, need = 0, min = 0, k;
        if (c < 0x80) {
            cp = c;
        } else if (c >= 0xC2 && c <= 0xDF) {
            need = 1, min = 0x80, cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2, min = 0x800, cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3, min = 0x10000, cp = c & 0x07;
        }
        i++;
        if (need) {
            for (k = 0; k < need; k++) {
                uint8_t t = i < n ? (uint8_t)s[i] : 0;
                if ((t & 0xC0) != 0x80)
                    break;
                cp = (cp << 6) | (t & 0x3F);
                i++;
            }
            if (k != need || cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                cp = 0xFFFD;
        } else if (c >= 0x80) {
            cp = 0xFFFD;
        }
        if (cp >= 0x10000) {
            if (o + 3 > cap)
                break;
            cp -= 0x10000;
            out[o++] = (FmChar)(0xD800 + (cp >> 10));
            out[o++] = (FmChar)(0xDC00 + (cp & 0x3FF));
        } else {
            if (o + 2 > cap)
                break;
            out[o++] = (FmChar)cp;
        }
    }
    out[o] = 0;
    return o;
}

size_t FmUtf16ToUtf8(char *out, size_t cap, const FmChar *s)
{
    size_t i = 0, o = 0;
    if (!cap)
        return 0;
    while (s[i]) {
        uint32_t cp = s[i++], len;
        if (cp >= 0xD800 && cp <= 0xDBFF && s[i] >= 0xDC00 && s[i] <= 0xDFFF)
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i++] - 0xDC00);
        else if (cp >= 0xD800 && cp <= 0xDFFF)
            cp = 0xFFFD;
        len = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (o + len + 1 > cap)
            break;
        if (len == 1) {
            out[o++] = (char)cp;
        } else if (len == 2) {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (len == 3) {
            out[o++] = (char)(0xE0 | (cp >> 12));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char)(0xF0 | (cp >> 18));
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[o] = 0;
    return o;
}

/* ---- stations ---- */

int FmStationsFind(const FmStationList *list, uint32_t kHz)
{
    uint32_t i;
    for (i = 0; i < list->Count; i++)
        if (list->Items[i].FrequencyKHz == kHz)
            return (int)i;
    return -1;
}

int FmStationsAdd(FmStationList *list, uint32_t kHz)
{
    uint32_t i;
    int found = FmStationsFind(list, kHz);
    if (found >= 0)
        return found;
    if (list->Count >= FM_STATIONS_MAX)
        return -1;
    for (i = 0; i < list->Count && list->Items[i].FrequencyKHz < kHz; i++)
        ;
    FmCopy(&list->Items[i + 1], &list->Items[i], (list->Count - i) * sizeof list->Items[0]);
    FmZero(&list->Items[i], sizeof list->Items[0]);
    list->Items[i].FrequencyKHz = kHz;
    list->Count++;
    return (int)i;
}

int FmStationsSetFavorite(FmStationList *list, uint32_t kHz, int on)
{
    int i = on ? FmStationsAdd(list, kHz) : FmStationsFind(list, kHz);
    if (i < 0)
        return -1;
    if (on)
        list->Items[i].Flags |= FM_STATION_FAVORITE;
    else
        list->Items[i].Flags &= ~FM_STATION_FAVORITE;
    return i;
}

int FmStationsIsFavorite(const FmStationList *list, uint32_t kHz)
{
    int i = FmStationsFind(list, kHz);
    return i >= 0 && (list->Items[i].Flags & FM_STATION_FAVORITE) != 0;
}

int FmStationsRename(FmStationList *list, uint32_t kHz, const FmChar *name)
{
    int i = FmStationsFind(list, kHz);
    if (i < 0)
        return -1;
    FmCleanName(list->Items[i].Name, FM_NAME_CHARS, name);
    return i;
}

int FmStationsRemove(FmStationList *list, uint32_t kHz)
{
    int i = FmStationsFind(list, kHz);
    if (i < 0)
        return 0;
    FmCopy(&list->Items[i], &list->Items[i + 1], (list->Count - (uint32_t)i - 1) * sizeof list->Items[0]);
    list->Count--;
    FmZero(&list->Items[list->Count], sizeof list->Items[0]);
    return 1;
}

int FmStationsSetPs(FmStationList *list, uint32_t kHz, const FmChar *ps)
{
    FmChar clean[FM_PS_CHARS];
    int i = FmStationsFind(list, kHz);
    if (i < 0)
        return 0;
    FmCleanName(clean, FM_PS_CHARS, ps);
    if (!clean[0] || FmStrEq(clean, list->Items[i].Ps))
        return 0;
    FmStrCopy(list->Items[i].Ps, FM_PS_CHARS, clean);
    return 1;
}

void FmStationsApplyScan(FmStationList *list, const FmBand *band, const ULONG *found, uint32_t count)
{
    uint32_t i, w = 0;
    for (i = 0; i < list->Count; i++) {
        const FmStation *s = &list->Items[i];
        if ((s->Flags & FM_STATION_FAVORITE) || s->Name[0]) {
            if (w != i)
                FmCopy(&list->Items[w], s, sizeof *s);
            w++;
        }
    }
    for (i = w; i < list->Count; i++)
        FmZero(&list->Items[i], sizeof list->Items[0]);
    list->Count = w;
    for (i = 0; i < count; i++) {
        uint32_t f = found[i];
        if (f < band->MinKHz || f > band->MaxKHz)
            continue;
        if (FmStationsAdd(list, FmBandSnap(band, f)) < 0)
            break;
    }
}

const FmChar *FmStationLabel(const FmStation *station)
{
    return station->Name[0] ? station->Name : station->Ps;
}

/* ---- settings file ---- */

void FmSettingsDefault(FmSettings *settings)
{
    FmZero(settings, sizeof *settings);
    settings->FrequencyKHz = FM_DEFAULT_FREQUENCY_KHZ;
    settings->VolumePercent = 60;
    settings->SpacingKHz = FM_DEFAULT_SPACING_KHZ;
    settings->DeemphasisUs = 75;
}

typedef struct {
    char *Out;
    size_t Cap;
    size_t Len;
    int Overflow;
} FmWriter;

static void FmPut(FmWriter *w, const char *s, size_t n)
{
    if (w->Overflow || w->Len + n + 1 > w->Cap) {
        w->Overflow = 1;
        return;
    }
    FmCopy(w->Out + w->Len, s, n);
    w->Len += n;
    w->Out[w->Len] = 0;
}

static void FmPutStr(FmWriter *w, const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    FmPut(w, s, n);
}

static void FmPutUInt(FmWriter *w, uint32_t v)
{
    char t[11];
    size_t n = 0, i;
    char r[11];
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    for (i = 0; i < n; i++)
        r[i] = t[n - 1 - i];
    FmPut(w, r, n);
}

static void FmPutText(FmWriter *w, const FmChar *s)
{
    char t[4 * FM_ENDPOINT_ID_CHARS];
    FmChar clean[FM_ENDPOINT_ID_CHARS];
    FmCleanName(clean, FM_ENDPOINT_ID_CHARS, s); /* no tabs or line breaks */
    FmPut(w, t, FmUtf16ToUtf8(t, sizeof t, clean));
}

static void FmPutKey(FmWriter *w, const char *key, uint32_t v)
{
    FmPutStr(w, key);
    FmPutStr(w, " ");
    FmPutUInt(w, v);
    FmPutStr(w, "\n");
}

size_t FmSettingsSave(char *out, size_t cap, const FmSettings *settings, const FmStationList *list)
{
    FmWriter w;
    uint32_t i;
    w.Out = out;
    w.Cap = cap;
    w.Len = 0;
    w.Overflow = 0;
    if (cap)
        out[0] = 0;
    FmPutStr(&w, "FmRadio 1\n");
    FmPutKey(&w, "frequency", settings->FrequencyKHz);
    FmPutKey(&w, "volume", settings->VolumePercent);
    FmPutKey(&w, "mono", settings->Mono ? 1 : 0);
    FmPutKey(&w, "spacing", settings->SpacingKHz);
    FmPutKey(&w, "deemphasis", settings->DeemphasisUs == 50 ? 50 : 75);
    FmPutKey(&w, "favorites-only", settings->FavoritesOnly ? 1 : 0);
    FmPutStr(&w, "output ");
    FmPutText(&w, settings->OutputId);
    FmPutStr(&w, "\n");
    for (i = 0; i < list->Count; i++) {
        const FmStation *s = &list->Items[i];
        FmPutStr(&w, "station ");
        FmPutUInt(&w, s->FrequencyKHz);
        FmPutStr(&w, " ");
        FmPutUInt(&w, s->Flags & FM_STATION_FAVORITE);
        FmPutStr(&w, "\t");
        FmPutText(&w, s->Name);
        FmPutStr(&w, "\t");
        FmPutText(&w, s->Ps);
        FmPutStr(&w, "\n");
    }
    return w.Overflow ? 0 : w.Len;
}

static int FmParseUInt(const char *s, size_t n, size_t *pos, uint32_t *value)
{
    size_t i = *pos, digits = 0;
    uint64_t v = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (uint32_t)(s[i] - '0');
        if (++digits > 10 || v > 0xFFFFFFFFu)
            return 0;
        i++;
    }
    if (!digits)
        return 0;
    *pos = i;
    *value = (uint32_t)v;
    return 1;
}

static int FmKeyIs(const char *line, size_t keyLen, const char *key)
{
    size_t i;
    for (i = 0; i < keyLen; i++)
        if (!key[i] || key[i] != line[i])
            return 0;
    return key[keyLen] == 0;
}

static int FmFrequencyPlausible(uint32_t kHz)
{
    return kHz >= 64000 && kHz <= 108000;
}

static void FmLoadStation(FmStationList *list, const char *v, size_t n)
{
    size_t pos = 0, nameStart, nameEnd, psStart;
    uint32_t kHz, flags;
    FmChar text[FM_ENDPOINT_ID_CHARS];
    int i;

    if (!FmParseUInt(v, n, &pos, &kHz) || !FmFrequencyPlausible(kHz))
        return;
    flags = 0;
    if (pos < n) {
        if (v[pos] != ' ')
            return;
        pos++;
        if (!FmParseUInt(v, n, &pos, &flags))
            return;
    }
    i = FmStationsAdd(list, kHz);
    if (i < 0)
        return;
    list->Items[i].Flags |= flags & FM_STATION_FAVORITE;
    if (pos >= n || v[pos] != '\t')
        return;
    nameStart = ++pos;
    while (pos < n && v[pos] != '\t')
        pos++;
    nameEnd = pos;
    if (!list->Items[i].Name[0]) {
        FmUtf8ToUtf16(text, FM_ENDPOINT_ID_CHARS, v + nameStart, nameEnd - nameStart);
        FmCleanName(list->Items[i].Name, FM_NAME_CHARS, text);
    }
    if (pos < n && v[pos] == '\t' && !list->Items[i].Ps[0]) {
        psStart = pos + 1;
        FmUtf8ToUtf16(text, FM_ENDPOINT_ID_CHARS, v + psStart, n - psStart);
        FmCleanName(list->Items[i].Ps, FM_PS_CHARS, text);
    }
}

int FmSettingsLoad(const char *data, size_t length, FmSettings *settings, FmStationList *list)
{
    size_t pos = 0, lineNo = 0;
    FmSettingsDefault(settings);
    FmZero(list, sizeof *list);
    if (length > FM_SETTINGS_MAX_BYTES)
        return 0;
    if (length >= 3 && (uint8_t)data[0] == 0xEF && (uint8_t)data[1] == 0xBB && (uint8_t)data[2] == 0xBF)
        pos = 3;
    while (pos < length) {
        size_t start = pos, end, keyLen = 0, vpos;
        uint32_t value;
        const char *line;
        while (pos < length && data[pos] != '\n')
            pos++;
        end = pos;
        if (pos < length)
            pos++;
        if (end > start && data[end - 1] == '\r')
            end--;
        line = data + start;
        while (start + keyLen < end && line[keyLen] != ' ')
            keyLen++;
        vpos = keyLen + 1;
        if (lineNo++ == 0) {
            size_t p = vpos;
            if (!FmKeyIs(line, keyLen, "FmRadio") || keyLen >= end - start ||
                !FmParseUInt(line, end - start, &p, &value) || value < 1)
                return 0;
            continue;
        }
        if (keyLen >= end - start)
            continue;
        if (FmKeyIs(line, keyLen, "station")) {
            FmLoadStation(list, line + vpos, end - start - vpos);
            continue;
        }
        if (FmKeyIs(line, keyLen, "output")) {
            FmChar text[FM_ENDPOINT_ID_CHARS];
            FmUtf8ToUtf16(text, FM_ENDPOINT_ID_CHARS, line + vpos, end - start - vpos);
            FmCleanName(settings->OutputId, FM_ENDPOINT_ID_CHARS, text);
            continue;
        }
        {
            size_t p = vpos;
            if (!FmParseUInt(line, end - start, &p, &value) || p != end - start)
                continue;
        }
        if (FmKeyIs(line, keyLen, "frequency") && FmFrequencyPlausible(value))
            settings->FrequencyKHz = value;
        else if (FmKeyIs(line, keyLen, "volume") && value <= 100)
            settings->VolumePercent = value;
        else if (FmKeyIs(line, keyLen, "mono") && value <= 1)
            settings->Mono = value;
        else if (FmKeyIs(line, keyLen, "spacing") && (value == 50 || value == 100 || value == 200))
            settings->SpacingKHz = value;
        else if (FmKeyIs(line, keyLen, "deemphasis") && (value == 50 || value == 75))
            settings->DeemphasisUs = value;
        else if (FmKeyIs(line, keyLen, "favorites-only") && value <= 1)
            settings->FavoritesOnly = value;
    }
    return lineNo > 0;
}

/* ---- ring ---- */

int FmRingInit(FmRing *ring, void *storage, uint32_t storageBytes, uint32_t frameBytes,
               uint32_t targetFrames, uint32_t highFrames)
{
    FmZero(ring, sizeof *ring);
    if (!storage || !frameBytes || storageBytes / frameBytes == 0)
        return 0;
    ring->Buffer = (uint8_t *)storage;
    ring->FrameBytes = frameBytes;
    ring->Capacity = storageBytes / frameBytes;
    if (!targetFrames || targetFrames > highFrames || highFrames > ring->Capacity)
        return 0;
    ring->Target = targetFrames;
    ring->High = highFrames;
    ring->Priming = 1;
    return 1;
}

void FmRingReset(FmRing *ring)
{
    ring->Read = 0;
    ring->Count = 0;
    ring->Priming = 1;
}

static void FmRingDrop(FmRing *ring, uint32_t frames)
{
    ring->Read = (ring->Read + frames) % ring->Capacity;
    ring->Count -= frames;
    ring->Dropped += frames;
}

uint32_t FmRingWrite(FmRing *ring, const void *frames, uint32_t count)
{
    uint32_t dropped = 0, at, first;
    const uint8_t *src = (const uint8_t *)frames;
    if (!ring->Capacity)
        return count;
    if (count > ring->Capacity) {
        uint32_t skip = count - ring->Capacity;
        if (src)
            src += (size_t)skip * ring->FrameBytes;
        ring->Dropped += skip;
        dropped += skip;
        count = ring->Capacity;
    }
    if (ring->Count + count > ring->Capacity) {
        uint32_t d = ring->Count + count - ring->Capacity;
        FmRingDrop(ring, d);
        dropped += d;
    }
    at = (ring->Read + ring->Count) % ring->Capacity;
    first = ring->Capacity - at < count ? ring->Capacity - at : count;
    if (src) {
        FmCopy(ring->Buffer + (size_t)at * ring->FrameBytes, src, (size_t)first * ring->FrameBytes);
        FmCopy(ring->Buffer, src + (size_t)first * ring->FrameBytes, (size_t)(count - first) * ring->FrameBytes);
    } else {
        FmZero(ring->Buffer + (size_t)at * ring->FrameBytes, (size_t)first * ring->FrameBytes);
        FmZero(ring->Buffer, (size_t)(count - first) * ring->FrameBytes);
    }
    ring->Count += count;
    if (ring->Count > ring->High) {
        uint32_t d = ring->Count - ring->Target;
        FmRingDrop(ring, d);
        dropped += d;
    }
    return dropped;
}

uint32_t FmRingRead(FmRing *ring, void *out, uint32_t count)
{
    uint32_t n, first;
    uint8_t *dst = (uint8_t *)out;
    if (!ring->Capacity || !count)
        return 0;
    if (ring->Priming) {
        if (ring->Count < ring->Target)
            return 0;
        ring->Priming = 0;
    }
    n = count < ring->Count ? count : ring->Count;
    first = ring->Capacity - ring->Read < n ? ring->Capacity - ring->Read : n;
    FmCopy(dst, ring->Buffer + (size_t)ring->Read * ring->FrameBytes, (size_t)first * ring->FrameBytes);
    FmCopy(dst + (size_t)first * ring->FrameBytes, ring->Buffer, (size_t)(n - first) * ring->FrameBytes);
    ring->Read = (ring->Read + n) % ring->Capacity;
    ring->Count -= n;
    if (n < count) {
        ring->Underruns++;
        ring->Priming = 1;
    }
    return n;
}

/* ---- endpoints ---- */

/* GUIDs as stored in memory (Data1..Data3 little endian). */
const uint8_t FmGuidKsNodeFmRx[16] = {  /* 834A733C-F485-41C0-A62B-513025014E40 */
    0x3C, 0x73, 0x4A, 0x83, 0x85, 0xF4, 0xC0, 0x41, 0xA6, 0x2B, 0x51, 0x30, 0x25, 0x01, 0x4E, 0x40};
const uint8_t FmGuidKsNodeLineConnector[16] = { /* DFF21FE3-F70F-11D0-B917-00A0C9223196 */
    0xE3, 0x1F, 0xF2, 0xDF, 0x0F, 0xF7, 0xD0, 0x11, 0xB9, 0x17, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96};
const uint8_t FmGuidKsNodeHeadphones[16] = { /* DFF21CE2-F70F-11D0-B917-00A0C9223196 */
    0xE2, 0x1C, 0xF2, 0xDF, 0x0F, 0xF7, 0xD0, 0x11, 0xB9, 0x17, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96};
const uint8_t FmGuidKsNodeHeadset[16] = { /* DFF21DE2-F70F-11D0-B917-00A0C9223196 */
    0xE2, 0x1D, 0xF2, 0xDF, 0x0F, 0xF7, 0xD0, 0x11, 0xB9, 0x17, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96};

static int FmGuidEq(const uint8_t *a, const uint8_t *b)
{
    int i;
    for (i = 0; i < 16; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int FmStartsNoCase(const FmChar *s, const char *prefix);

int FmEndpointFmMatch(const FmEndpointInfo *ep)
{
    if (ep->Flow != FM_FLOW_CAPTURE || !ep->HasJackSubType)
        return 0;
    if (FmGuidEq(ep->JackSubType, FmGuidKsNodeFmRx))
        return 2;
    if (FmGuidEq(ep->JackSubType, FmGuidKsNodeLineConnector) &&
        (FmStartsNoCase(ep->Adapter, "ACPI#HANA67AD#") ||
         FmStartsNoCase(ep->Adapter, "ACPI#HANA6793#")))
        return 1;
    return 0;
}

int FmSelectFmEndpoint(const FmEndpointInfo *eps, uint32_t count, int *status)
{
    uint32_t i;
    int best = 0, pick = -1, inactive = 0;
    for (i = 0; i < count; i++) {
        int m = FmEndpointFmMatch(&eps[i]);
        if (!m)
            continue;
        if (eps[i].State != FM_STATE_ACTIVE) {
            if (!(eps[i].State & FM_STATE_NOTPRESENT))
                inactive = 1;
            continue;
        }
        if (m > best || (m == best && FmStrCmp(eps[i].Id, eps[pick].Id) < 0)) {
            best = m;
            pick = (int)i;
        }
    }
    if (status)
        *status = pick >= 0 ? FM_ENDPOINT_FOUND : inactive ? FM_ENDPOINT_INACTIVE : FM_ENDPOINT_NONE;
    return pick;
}

size_t FmAdapterFromConnectedId(FmChar *out, size_t cap, const FmChar *connectedId)
{
    size_t i, start = 0, end, n = 0;
    int found = 0;
    if (!cap)
        return 0;
    out[0] = 0;
    for (i = 0; connectedId && connectedId[i]; i++) {
        if (connectedId[i] == '\\' && connectedId[i + 1] == '\\' && connectedId[i + 2] == '?' &&
            connectedId[i + 3] == '\\') {
            start = i + 4;
            found = 1;
            break;
        }
    }
    if (!found)
        return 0;
    /* \\?\<instance, '\' written as '#'>#{interface class}\<reference>:
     * the instance may itself hold "#{" (Bluetooth), so cut at the last one
     * before the reference. */
    for (end = start; connectedId[end] && connectedId[end] != '\\'; end++)
        ;
    for (i = end; i > start + 1; i--) {
        if (connectedId[i - 2] == '#' && connectedId[i - 1] == '{') {
            end = i - 2;
            break;
        }
    }
    if (end == start || end - start + 1 > cap)
        return 0;
    for (i = start; i < end; i++)
        out[n++] = connectedId[i];
    out[n] = 0;
    return n;
}

static int FmStartsNoCase(const FmChar *s, const char *prefix)
{
    size_t i;
    for (i = 0; prefix[i]; i++)
        if (FmLowerAscii(s[i]) != FmLowerAscii((FmChar)(uint8_t)prefix[i]))
            return 0;
    return 1;
}

int FmAdapterIsWired(const FmChar *adapter)
{
    /* The antenna is the headset wire on the tablet's own codec, so audio
     * behind Bluetooth, USB, HID or software device enumerators never
     * counts. An adapter that could not be read counts as wired. */
    static const char *const notWired[] = {"BTH", "USB", "HID", "SWD"};
    size_t i;
    if (!adapter || !adapter[0])
        return 1;
    for (i = 0; i < sizeof notWired / sizeof notWired[0]; i++)
        if (FmStartsNoCase(adapter, notWired[i]))
            return 0;
    return 1;
}

int FmEndpointIsHeadphoneKind(const FmEndpointInfo *ep)
{
    if (ep->FormFactor == FM_FORM_HEADPHONES || ep->FormFactor == FM_FORM_HEADSET)
        return 1;
    return ep->HasJackSubType &&
           (FmGuidEq(ep->JackSubType, FmGuidKsNodeHeadphones) || FmGuidEq(ep->JackSubType, FmGuidKsNodeHeadset));
}

int FmEndpointHeadphoneConnected(const FmEndpointInfo *ep)
{
    uint32_t i;
    if (ep->State != FM_STATE_ACTIVE)
        return 0;
    if (!ep->JackInfoValid || !ep->JackCount)
        return 1;
    for (i = 0; i < ep->JackCount && i < FM_JACKS_MAX; i++) {
        const FmJack *j = &ep->Jacks[i];
        int portIsJack = j->PortConnection == 0 /* jack */ || j->PortConnection == 2 /* both */;
        int analog = j->ConnectionType == 0 || j->ConnectionType == 1 || j->ConnectionType == 2 ||
                     j->ConnectionType == 7 || j->ConnectionType == 11;
        if (j->IsConnected && portIsJack && analog)
            return 1;
    }
    return 0;
}

int FmHeadsetState(const FmEndpointInfo *eps, uint32_t count, int fmIndex)
{
    uint32_t i;
    int considered = 0;
    for (i = 0; i < count; i++) {
        const FmEndpointInfo *ep = &eps[i];
        if ((int)i == fmIndex || !(ep->State & (FM_STATE_ACTIVE | FM_STATE_UNPLUGGED)))
            continue;
        if (!FmEndpointIsHeadphoneKind(ep) || !FmAdapterIsWired(ep->Adapter))
            continue;
        considered = 1;
        if (FmEndpointHeadphoneConnected(ep))
            return FM_ANTENNA_PRESENT;
    }
    return considered ? FM_ANTENNA_ABSENT : FM_ANTENNA_UNKNOWN;
}
