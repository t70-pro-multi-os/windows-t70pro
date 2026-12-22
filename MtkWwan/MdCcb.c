/* SPDX-License-Identifier: GPL-2.0-only */
#include "MdCcb.h"
#include "MdSmem.h"

#define CCB_END_GUARD 0xEEFF0011U

typedef struct {
    uint32_t UserId, DownPage, UpPage, DownBytes, UpBytes;
} CCB_CONFIG;

#define CCB_UNUSED {MTK_SMEM_USER_CCB_DHL, 128U, 128U, 128U, 128U}

/* ccb_configs_table_2M, in order: the index of a row is the index of its block. */
static const CCB_CONFIG CcbConfigs[] = {
    {MTK_SMEM_USER_CCB_DHL, 1024U, 1024U, 32U * 1024U, 32U * 1024U},
    {MTK_SMEM_USER_CCB_DHL, 20U * 1024U, 128U, 6U * 20U * 1024U, 128U},
    {MTK_SMEM_USER_CCB_DHL, 512U, 1024U, 72U * 512U, 32U * 1024U},
    {MTK_SMEM_USER_CCB_DHL, 512U, 128U, 64U * 512U, 128U},
    {MTK_SMEM_USER_CCB_DHL, 512U, 128U, 64U * 512U, 128U},
    {MTK_SMEM_USER_CCB_DHL, 512U, 128U, 256U * 512U, 128U},
    CCB_UNUSED, CCB_UNUSED, CCB_UNUSED, CCB_UNUSED, CCB_UNUSED, CCB_UNUSED,
    CCB_UNUSED, CCB_UNUSED, CCB_UNUSED, CCB_UNUSED, CCB_UNUSED,
    {MTK_SMEM_USER_CCB_DHL, 128U, 128U, 5U * 128U, 128U},
    {MTK_SMEM_USER_CCB_MD_MONITOR, 512U, 1024U, 32U * 512U, 16U * 1024U},
    {MTK_SMEM_USER_CCB_META, 65U * 1024U, 65U * 1024U, 8U * 65U * 1024U, 8U * 65U * 1024U},
};
_Static_assert(sizeof(CcbConfigs) / sizeof(CcbConfigs[0]) == MTK_MD_CCB_BUFFERS, "ccb_configs_table_2M has 20 rows");

uint32_t MtkMdCcbUserBytes(uint32_t UserId)
{
    uint32_t Sum = 0;
    for (uint32_t Index = 0; Index < MTK_MD_CCB_BUFFERS; ++Index)
        if (CcbConfigs[Index].UserId == UserId)
            Sum += CcbConfigs[Index].DownBytes + CcbConfigs[Index].UpBytes;
    return (Sum + 0xFFFU) & ~0xFFFU;
}

int MtkMdCcbWriteControl(void *Control, uint32_t Bytes)
{
    volatile uint32_t *Block = Control;
    if (!Block || Bytes < MTK_MD_CCB_CONTROL_BYTES)
        return -1;
    for (uint32_t Index = 0; Index < MTK_MD_CCB_BUFFERS; ++Index, Block += MTK_MD_CCB_BLOCK_BYTES / 4U) {
        const CCB_CONFIG *Config = &CcbConfigs[Index];
        for (uint32_t Word = 0; Word < MTK_MD_CCB_BLOCK_BYTES / 4U; ++Word)
            Block[Word] = 0;
        Block[5] = Config->DownPage;
        Block[6] = Config->DownBytes;
        Block[7] = CCB_END_GUARD;
        Block[13] = Config->UpPage;
        Block[14] = Config->UpBytes;
        Block[15] = CCB_END_GUARD;
    }
    return 0;
}
