/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "FileName.h"
#include <uchar.h>
#ifdef MTK_MTP_TEST_PE
#define assert(condition) ((condition) ? (void)0 : __builtin_trap())
#define main TestMain
#else
#include <assert.h>
#endif

#define VALID(text) assert(T70MtpFileNameValid(u##text, sizeof(u##text) / sizeof(char16_t) - 1))
#define INVALID(text) assert(!T70MtpFileNameValid(u##text, sizeof(u##text) / sizeof(char16_t) - 1))

int main(void)
{
    VALID("사진 2026.png");
    VALID("emoji \U0001f4f7.jpg");
    VALID(".hidden");
    VALID("device-aux.txt");
    VALID("invoice 1.pdf");
    INVALID("");
    INVALID(".");
    INVALID("..");
    INVALID("../file.jpg");
    INVALID("relative\\file.jpg");
    INVALID("name.txt:hidden");
    INVALID("NUL");
    INVALID("LPT3.txt");
    INVALID("cOm\u00b2.txt");
    INVALID("aux .txt");
    INVALID("CONOUT$");
    INVALID("x\"y");
    INVALID("whitespace ");
    INVALID("trailing.");
    INVALID("x\0y");
    INVALID(".~T70MTP-42.part");

    const uint16_t incompletePair[] = {0xd800, 'a'};
    const uint16_t loneLow[] = {0xdc00};
    assert(!T70MtpFileNameValid(incompletePair, 2));
    assert(!T70MtpFileNameValid(loneLow, 1));

    uint16_t maxName[T70_MTP_NAME_UNITS + 1];
    for (size_t i = 0; i <= T70_MTP_NAME_UNITS; ++i) maxName[i] = 'a';
    assert(T70MtpFileNameValid(maxName, T70_MTP_NAME_UNITS));
    assert(!T70MtpFileNameValid(maxName, T70_MTP_NAME_UNITS + 1));
    return 0;
}
