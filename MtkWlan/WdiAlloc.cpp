/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>

#define WLAN_TLV_TAG 'vTlW'

void *__cdecl operator new(size_t Size, ULONG_PTR Context)
{
    UNREFERENCED_PARAMETER(Context);
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, WLAN_TLV_TAG);
}

void __cdecl operator delete(void *Pointer)
{
    if (Pointer)
        ExFreePoolWithTag(Pointer, WLAN_TLV_TAG);
}
