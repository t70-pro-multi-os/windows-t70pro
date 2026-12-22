/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_SPM_MD_DIRECT_H
#define MTK_SPM_MD_DIRECT_H
#include "../MtkWwan/MdRuntime.h"

/* eccci/port/port_smem.c:get_smem_phy_start_addr returns base_ap_view_phy
 * even for NO_MAP. A nonzero size enables the MT6789 remap at 0x39c.
 * Check the offset in the cached table independently: MdSmem.CheckTable
 * checks ApPhys against the calculated offset only on CPU-mapped entries. */
static inline uint64_t MtkSpmDirectRegion(const MTK_MD_SMEM_LAYOUT *Layout)
{
    const MTK_MD_SMEM_REGION *R = MtkMdSmemFind(Layout, MTK_SMEM_USER_RAW_MD_CONSYS);
    if (!R || !R->Present || !R->Size || !R->ApPhys || (R->ApPhys & 0xffffU) ||
        R->ApPhys >= MTK_SMEM_AP_LIMIT || R->Size > MTK_SMEM_AP_LIMIT - R->ApPhys ||
        R->ApPhys < Layout->CsmemAddr || R->Size > Layout->CsmemSize ||
        R->ApPhys - Layout->CsmemAddr > Layout->CsmemSize - R->Size ||
        R->MdView < Layout->CTotal.MdView || R->ApPhys < Layout->CTotal.ApPhys ||
        R->Size > Layout->CTotal.Size || R->MdView - Layout->CTotal.MdView > Layout->CTotal.Size - R->Size ||
        R->ApPhys - Layout->CTotal.ApPhys != R->MdView - Layout->CTotal.MdView)
        return 0;
    return R->ApPhys;
}
#endif
