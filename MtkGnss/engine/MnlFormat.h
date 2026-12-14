// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MNL_FORMAT_H
#define MNL_FORMAT_H
/*
 * printf and scanf family for code compiled for AAPCS64 (bionic).
 *
 * The variable arguments are always read from an explicit AAPCS64 va_list
 * structure, never from the host compiler's va_list: on Windows ARM64 the
 * host convention passes floating-point variadic arguments in integer
 * registers and uses a plain char pointer as va_list, while libmnl places
 * them as AAPCS64 requires. The code is freestanding (no C runtime calls).
 */
#include <stddef.h>
#include <stdint.h>

/* AAPCS64 va_list (procedure call standard, 7.1.4). */
typedef struct {
    void *Stack;     /* next stacked argument */
    void *GrTop;     /* end of the general register save area */
    void *VrTop;     /* end of the FP/SIMD register save area */
    int32_t GrOffs;  /* negative offset from GrTop of the next x register */
    int32_t VrOffs;  /* negative offset from VrTop of the next q register */
} MNL_VA_LIST;

/* Formats into Buffer (at most Size bytes including the terminator) and
 * returns the length the full output would have, like vsnprintf. */
int MnlFormatV(char *Buffer, size_t Size, const char *Format, MNL_VA_LIST *Args);

/* sscanf: returns the number of assigned items, or -1 when the input ended
 * before the first conversion. */
int MnlScanV(const char *Input, const char *Format, MNL_VA_LIST *Args);

/* Correctly rounded decimal or hexadecimal string to double (strtod). */
double MnlStrToD(const char *Text, const char **End);
float MnlStrToF(const char *Text, const char **End);
/* strtol/strtoul with bionic LP64 semantics; *Overflow is set on range error. */
int64_t MnlStrToL(const char *Text, const char **End, int Base, int *Overflow);
uint64_t MnlStrToUL(const char *Text, const char **End, int Base, int *Overflow);

#endif
