/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "FileName.h"

static uint16_t lowerAscii(uint16_t c)
{
    return c >= 'A' && c <= 'Z' ? (uint16_t)(c + 'a' - 'A') : c;
}

static bool matchesAscii(const uint16_t *name, size_t length, const char *literal)
{
    size_t i = 0;
    while (i < length && literal[i]) {
        if (lowerAscii(name[i]) != (unsigned char)literal[i]) return false;
        ++i;
    }
    return i == length && !literal[i];
}

static bool reservedDeviceName(const uint16_t *name, size_t length)
{
    size_t stem = 0;
    while (stem < length && name[stem] != '.') ++stem;
    while (stem && name[stem - 1] == ' ') --stem;
    if (matchesAscii(name, stem, "con") || matchesAscii(name, stem, "prn") ||
        matchesAscii(name, stem, "aux") || matchesAscii(name, stem, "nul") ||
        matchesAscii(name, stem, "conin$") || matchesAscii(name, stem, "conout$")) return true;
    if (stem != 4 || !(matchesAscii(name, 3, "com") || matchesAscii(name, 3, "lpt")))
        return false;
    uint16_t digit = name[3];
    return (digit >= '1' && digit <= '9') || digit == 0x00b9 || digit == 0x00b2 || digit == 0x00b3;
}

bool T70MtpFileNameValid(const uint16_t *name, size_t length)
{
    if (!name || !length || length > T70_MTP_NAME_UNITS ||
        name[length - 1] == ' ' || name[length - 1] == '.') return false;
    if (length >= sizeof(T70_MTP_TEMP_PREFIX) - 1 &&
        matchesAscii(name, sizeof(T70_MTP_TEMP_PREFIX) - 1, T70_MTP_TEMP_PREFIX))
        return false;

    for (size_t i = 0; i < length; ++i) {
        uint16_t c = name[i];
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') return false;
        if (c >= 0xd800 && c <= 0xdbff) {
            if (++i == length || name[i] < 0xdc00 || name[i] > 0xdfff) return false;
        } else if (c >= 0xdc00 && c <= 0xdfff) {
            return false;
        }
    }
    return !reservedDeviceName(name, length);
}
