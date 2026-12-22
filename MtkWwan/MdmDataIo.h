/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_DATA_IO_H
#define MTK_MDM_DATA_IO_H

#include "MdmData.h"

#define ADD_BUSY 0x80000000U

static int DpmaifRead32(void *Context, uint8_t Region, uint32_t Offset, uint32_t *Value)
{
    MDM_DATA *D = Context;
    if (Region >= RTL_NUMBER_OF(D->Registers) || !D->Registers[Region] ||
        Offset >= PAGE_SIZE || (Offset & 3U))
        return 0;
    *Value = READ_REGISTER_ULONG(D->Registers[Region] + Offset / sizeof(ULONG));
    return *Value != MAXULONG;
}

static int DpmaifWrite32(void *Context, uint8_t Region, uint32_t Offset, uint32_t Value)
{
    MDM_DATA *D = Context;
    if (Region >= RTL_NUMBER_OF(D->Registers) || !D->Registers[Region] ||
        Offset >= PAGE_SIZE || (Offset & 3U))
        return 0;
    WRITE_REGISTER_ULONG(D->Registers[Region] + Offset / sizeof(ULONG), Value);
    return 1;
}

/* Linux dpmaif v1 polls each BAT/PIT handshake up to 1,600,000 reads.
 * DpmaifHwCore already applies that limit per operation; do not add a much
 * shorter aggregate 100,000-read cancellation across the whole start plan. */
static int PollStep(void *Context)
{
    (void)Context;
    return 1;
}

/* ccci_drv_dl_add_bat_cnt, _add_frg_bat_cnt and _add_pit_remain_cnt: the
 * request and fragment BAT share one register, so each count waits until the
 * previous one is taken. Too long for DISPATCH_LEVEL (a DPC has 100 us). */
static BOOLEAN AddCount(MDM_DATA *D, uint32_t Offset, uint32_t Count)
{
    uint32_t Value;
    for (uint32_t Poll = 0; Poll < MTK_DPMAIF_HW_POLL_LIMIT; ++Poll) {
        if (!DpmaifRead32(D, MtkDpmaifHwRegionPdUl, Offset, &Value))
            return FALSE;
        if (!(Value & ADD_BUSY))
            return DpmaifWrite32(D, MtkDpmaifHwRegionPdUl, Offset, ADD_BUSY | Count) != 0;
    }
    return FALSE;
}

#endif
