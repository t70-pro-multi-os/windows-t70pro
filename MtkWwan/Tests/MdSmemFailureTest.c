/* SPDX-License-Identifier: GPL-2.0-only */
#include "../MdSmem.h"

static MTK_MD_SMEM_LAYOUT Layout;

int TestMain(void)
{
    MTK_MD_SMEM_RANGE Ranges[2], Failure;
    uint32_t Count;
    MTK_MD_SMEM_REGION *A = &Layout.NcRegions[0];
    MTK_MD_SMEM_REGION *B = &Layout.CRegions[0];
    A->Id = 17;
    A->ApPhys = UINT64_C(0x140000000);
    A->Size = 4096;
    if (MtkMdSmemClearPlanWithFailure(&Layout, 1, Ranges, 2, &Count, &Failure) != MtkMdSmemUnmapped ||
        Count || Failure.Id != A->Id || Failure.ApPhys != A->ApPhys || Failure.Bytes != A->Size)
        return 1;
    A->Mapped = 1;
    A->ApAccess = A->ApPhys;
    B->Id = 31;
    B->ApAccess = UINT64_C(0x240000000);
    B->Size = 8192;
    B->Mapped = 1;
    if (MtkMdSmemClearPlanWithFailure(&Layout, 1, Ranges, 1, &Count, &Failure) != MtkMdSmemTooSmall ||
        Count != 1 || Failure.Id != B->Id || Failure.ApPhys != B->ApAccess || Failure.Bytes != B->Size)
        return 2;
    if (MtkMdSmemClearPlanWithFailure(&Layout, 1, Ranges, 2, &Count, &Failure) != MtkMdSmemOk ||
        Count != 2 || Failure.Id != UINT32_MAX || Failure.ApPhys || Failure.Bytes ||
        Ranges[0].Id != A->Id || Ranges[1].Id != B->Id)
        return 3;
    if (MtkMdSmemClearPlanWithFailure(0, 1, Ranges, 2, &Count, &Failure) != MtkMdSmemInvalid ||
        Failure.Id != UINT32_MAX || Failure.ApPhys || Failure.Bytes)
        return 4;
    if (MtkMdSmemClearPlan(&Layout, 1, Ranges, 1, &Count) != MtkMdSmemTooSmall || Count != 1)
        return 5;
    return 0;
}
#ifdef MD_SMEM_FAILURE_HOST_TEST
int main(void) { return TestMain(); }
#endif
