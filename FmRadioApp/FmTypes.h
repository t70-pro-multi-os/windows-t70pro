// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef FM_TYPES_H
#define FM_TYPES_H
/*
 * Types shared by the portable FM radio logic, the Windows app and the
 * tests. The app includes <windows.h>; the host tests and the ARM64 test
 * image define FM_PORTABLE and get the few Windows types MtkFmIo.h needs
 * from here, with the same sizes (ULONG is 32 bits on every target).
 */
#include <stddef.h>
#include <stdint.h>

#ifdef FM_PORTABLE
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef char CHAR;
typedef unsigned char UCHAR;
typedef uint64_t ULONGLONG;
typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t Data4[8];
} FM_GUID;
#define DEFINE_GUID(n, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
    static const FM_GUID n __attribute__((unused)) = {l, w1, w2, {b1, b2, b3, b4, b5, b6, b7, b8}}
#define CTL_CODE(t, f, m, a) (((t) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define FILE_DEVICE_UNKNOWN 0x22
#define METHOD_BUFFERED 0
#define FILE_READ_DATA 1
#define FILE_WRITE_DATA 2
#define FM_CASSERT_JOIN2(a, b) a##b
#define FM_CASSERT_JOIN(a, b) FM_CASSERT_JOIN2(a, b)
#define C_ASSERT(e) typedef char FM_CASSERT_JOIN(FmCAssert, __LINE__)[(e) ? 1 : -1]
#else
#include <windows.h>
#include <winioctl.h>
#endif

#include "MtkFmIo.h"

/* One UTF-16 code unit: WCHAR in the app, char16_t in the tests. */
typedef uint16_t FmChar;

#endif
