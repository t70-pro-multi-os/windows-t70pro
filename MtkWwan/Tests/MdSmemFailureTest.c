/* SPDX-License-Identifier: GPL-2.0-only */
#include "../MdSmem.h"

static MTK_MD_SMEM_LAYOUT Layout;

static uint32_t Get32(const uint8_t *P)
{
    return P[0] | (uint32_t)P[1] << 8 | (uint32_t)P[2] << 16 | (uint32_t)P[3] << 24;
}

static uint64_t Get64(const uint8_t *P) { return Get32(P) | (uint64_t)Get32(P + 4) << 32; }

/* MtkMdSmemDescribe: header, NC entries before C, the hashed flag only
 * on the entry an id resolves to, and entries left out when full. */
static int DescribeTest(void)
{
    static MTK_MD_SMEM_LAYOUT L;
    uint8_t Out[MTK_MD_SMEM_DESCRIBE_HEADER + 3U * MTK_MD_SMEM_DESCRIBE_ENTRY];
    L.FromLkTables = 1;
    L.NcCount = 2;
    L.CCount = 2;
    L.Nc[0] = (MTK_MD_SMEM_ENTRY){.ApPhys = UINT64_C(0x8E000000), .Id = MTK_SMEM_USER_RAW_DFD,
                                  .ApOffset = 0, .Size = 0x800000, .Flags = MTK_SMEM_ATTR_NO_MAP,
                                  .MdOffset = 0x10000000};
    L.Nc[1] = (MTK_MD_SMEM_ENTRY){.ApPhys = UINT64_C(0x8E800000), .Id = 1, .ApOffset = 0x800000,
                                  .Size = 0x1000, .MdOffset = 0x10800000, .ApAccess = 1, .Mapped = 1};
    L.C[0] = (MTK_MD_SMEM_ENTRY){.ApPhys = UINT64_C(0x1F0000000), .Id = MTK_SMEM_USER_RAW_DFD};
    L.C[1] = (MTK_MD_SMEM_ENTRY){.ApPhys = UINT64_C(0x1F0001000), .Id = 2};
    L.HashTable[MTK_SMEM_USER_RAW_DFD] = 1; /* HASH_NC */
    L.HashIndex[MTK_SMEM_USER_RAW_DFD] = 0;
    L.HashTable[1] = 1;
    L.HashIndex[1] = 1;
    L.HashTable[2] = 2; /* HASH_C */
    L.HashIndex[2] = 1;
    L.NcTotal.ApPhys = UINT64_C(0x8E000000);
    L.NcTotal.Size = 0x801000;
    L.ResvSmemAddr = UINT64_C(0x8E000000);
    L.ResvSmemSize = 0x2000000;
    if (MtkMdSmemDescribe(&L, Out, MTK_MD_SMEM_DESCRIBE_HEADER - 1U) != 0U ||
        MtkMdSmemDescribe(0, Out, sizeof(Out)) != 0U)
        return 10;
    if (MtkMdSmemDescribe(&L, Out, sizeof(Out)) != sizeof(Out))
        return 11;
    if (Out[0] != 1 || Out[1] != 1 || Out[2] != 2 || Out[3] != 2 || Out[4] != 3 ||
        Get64(Out + 8) != UINT64_C(0x8E000000) || Get32(Out + 16) != 0x801000 ||
        Get32(Out + 20) != 0x2000000 || Get64(Out + 24) != UINT64_C(0x8E000000))
        return 12;
    const uint8_t *E = Out + MTK_MD_SMEM_DESCRIBE_HEADER;
    if (E[0] != 0 || E[1] != 0 || E[2] != 0 || E[3] != 1 || Get32(E + 4) != MTK_SMEM_USER_RAW_DFD ||
        Get32(E + 8) != MTK_SMEM_ATTR_NO_MAP || Get32(E + 12) != 0x800000 || Get32(E + 16) != 0 ||
        Get32(E + 20) != 0x10000000 || Get64(E + 24) != UINT64_C(0x8E000000))
        return 13;
    E += MTK_MD_SMEM_DESCRIBE_ENTRY;
    if (E[1] != 1 || E[2] != 1 || E[3] != 1 || Get32(E + 16) != 0x800000)
        return 14;
    E += MTK_MD_SMEM_DESCRIBE_ENTRY; /* C[0]: same id as NC[0], not the hashed one */
    if (E[0] != 1 || E[1] != 0 || E[3] != 0 || Get32(E + 4) != MTK_SMEM_USER_RAW_DFD ||
        Get64(E + 24) != UINT64_C(0x1F0000000))
        return 15;
    return 0;
}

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
    return DescribeTest();
}
#ifdef MD_SMEM_FAILURE_HOST_TEST
int main(void) { return TestMain(); }
#endif
