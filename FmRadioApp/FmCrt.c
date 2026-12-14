// SPDX-License-Identifier: BSD-2-Clause-Patent
/* The few C library symbols the compiler may call on its own; the app and
 * the test image link no C runtime. Built with -ffreestanding so these
 * loops are not turned back into calls to themselves. */
#include <stddef.h>

int _fltused = 0;

void *memset(void *d, int c, size_t n)
{
    unsigned char *p = (unsigned char *)d;
    while (n--)
        *p++ = (unsigned char)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *p = (unsigned char *)d;
    const unsigned char *q = (const unsigned char *)s;
    while (n--)
        *p++ = *q++;
    return d;
}

void *memmove(void *d, const void *s, size_t n)
{
    unsigned char *p = (unsigned char *)d;
    const unsigned char *q = (const unsigned char *)s;
    if (p < q) {
        while (n--)
            *p++ = *q++;
    } else if (p > q) {
        p += n;
        q += n;
        while (n--)
            *--p = *--q;
    }
    return d;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;
    for (; n; n--, p++, q++)
        if (*p != *q)
            return *p < *q ? -1 : 1;
    return 0;
}

size_t strlen(const char *s)
{
    const char *p = s;
    while (*p)
        p++;
    return (size_t)(p - s);
}

size_t wcslen(const unsigned short *s)
{
    const unsigned short *p = s;
    while (*p)
        p++;
    return (size_t)(p - s);
}
