// SPDX-License-Identifier: BSD-2-Clause-Patent
/* memmove for the compiler-generated copies of the engine. The DLL has no
 * vcruntime import library; MtkGnss/Runtime.c supplies memcpy and memset
 * the same way. */
#include <stddef.h>
__declspec(dllimport) void __stdcall RtlMoveMemory(void *, const void *, size_t);

void *memmove(void *To, const void *From, size_t Bytes)
{
    RtlMoveMemory(To, From, Bytes);
    return To;
}
