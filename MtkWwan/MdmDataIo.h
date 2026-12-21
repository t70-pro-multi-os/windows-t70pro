/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_DATA_IO_H
#define MTK_MDM_DATA_IO_H

#include "MdmData.h"

/* Offsets relative to the PD window (DOORBELL/DRB consumer). */
#define PD_DRB_ADD 0x0b0U
#define PD_DRB_CONSUMER 0x060U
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

static BOOLEAN Doorbell(MDM_DATA *D, uint32_t Offset, uint32_t Count, uint32_t Select)
{
    uint32_t Value;
    if (!DpmaifRead32(D, MtkDpmaifHwRegionPdUl, Offset, &Value) || (Value & ADD_BUSY))
        return FALSE;
    KeMemoryBarrier();
    return DpmaifWrite32(D, MtkDpmaifHwRegionPdUl, Offset, ADD_BUSY | Select | Count) != 0;
}

static BOOLEAN ReclaimTx(MDM_DATA *D, BOOLEAN *Advanced)
{
    uint32_t Raw;
    if (!DpmaifRead32(D, MtkDpmaifHwRegionPdUl, PD_DRB_CONSUMER, &Raw))
        return FALSE;
    /* HW counts 32-bit words. Reclaim completed packet pairs only. */
    uint32_t ReadAt = (Raw & 0xffffU) / 2U & ~1U;
    if (ReadAt >= MTK_DPMAIF_V1_DRB_ENTRIES)
        return FALSE;
    const uint32_t Mask = MTK_DPMAIF_V1_DRB_ENTRIES - 1;
    if (((ReadAt - D->TxRead) & Mask) > ((D->TxWrite - D->TxRead) & Mask))
        return FALSE;
    *Advanced = ReadAt != D->TxRead;
    D->TxRead = ReadAt;
    return TRUE;
}

#endif
