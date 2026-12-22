/* SPDX-License-Identifier: GPL-2.0-only */
#include "MdmPlatform.h"

#define GPIO_INPUT UINT64_C(0x10005200) /* pinctrl-mt6789.c: +0x10 for each 32 pins */

static const struct {
    uint32_t Page;
    ULONG Access;
} Windows[] = {
    {0x1001a000, PAGE_READONLY},  /* security_ao: boot ROM result */
    {0x1020e000, PAGE_READWRITE}, /* MD boot status and its selector */
    {0x10219000, PAGE_READWRITE}, /* EMI_CEN: MD MPU violation */
    {0x20000000, PAGE_READWRITE}, /* MD boot slave enable */
    {0x10005000, PAGE_READONLY},  /* GPIO */
    {0x10001000, PAGE_READWRITE}, /* INFRACFG_AO: 0xC10 only, the lease has the rest */
    {0x1024d000, PAGE_READWRITE}, /* md_ccif4 */
    {0x1025d000, PAGE_READWRITE}, /* md_ccif5 */
};
C_ASSERT(RTL_NUMBER_OF(Windows) == RTL_FIELD_SIZE(MDM_PLATFORM, Pages) / sizeof(uint8_t *));

NTSTATUS MdmPlatformMap(MDM_PLATFORM *P)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Windows); ++Index) {
        PHYSICAL_ADDRESS Page = {.QuadPart = Windows[Index].Page};
        P->Pages[Index] = MmMapIoSpaceEx(Page, PAGE_SIZE, Windows[Index].Access | PAGE_NOCACHE);
        if (!P->Pages[Index])
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

void MdmPlatformUnmap(MDM_PLATFORM *P)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Windows); ++Index) {
        if (P->Pages[Index])
            MmUnmapIoSpace(P->Pages[Index], PAGE_SIZE);
        P->Pages[Index] = NULL;
    }
}

static volatile ULONG *Register(const MDM_PLATFORM *P, uint64_t Address)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Windows); ++Index)
        if ((Address & ~(uint64_t)(PAGE_SIZE - 1)) == Windows[Index].Page && P->Pages[Index])
            return (volatile ULONG *)(P->Pages[Index] + (Address & (PAGE_SIZE - 1)));
    return NULL;
}

int MdmPlatformRead(const MDM_PLATFORM *P, uint64_t Address, uint32_t *Value)
{
    volatile ULONG *At = Register(P, Address);
    if (!At)
        return -1;
    *Value = READ_REGISTER_ULONG(At);
    return 0;
}

int MdmPlatformWrite(const MDM_PLATFORM *P, uint64_t Address, uint32_t Value)
{
    volatile ULONG *At = Register(P, Address);
    if (!At)
        return -1;
    WRITE_REGISTER_ULONG(At, Value);
    return 0;
}

uint32_t MdmPlatformGpioInput(const MDM_PLATFORM *P, uint32_t Pin)
{
    uint32_t Value = 0;
    (void)MdmPlatformRead(P, GPIO_INPUT + Pin / 32U * 0x10U, &Value);
    return (Value >> (Pin % 32U)) & 1U;
}
