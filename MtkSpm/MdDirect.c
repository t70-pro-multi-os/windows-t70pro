/* SPDX-License-Identifier: GPL-2.0-only */
/* Resolve the stock MT6789 CONN->MD direct path before either radio starts.
 * Use only firmware-reserved metadata, never map the MD or CONN data. */
#include <ntddk.h>
#include <Library/MtkCcciRuntimeHandoff.h>
#include "MdDirect.h"

#define DIRECT_TAG 'dMkM'
#define BOOT_PAGE UINT64_C(0x43f7f000)
#define BOOT_MAGIC UINT64_C(0x0000000148303754)

/* A reserved range in MemoryMapLib must not have become ordinary Windows
 * RAM. The CCCI validator has already checked the ranges for overflow. */
static BOOLEAN Reserved(const PHYSICAL_MEMORY_RANGE *Ranges, uint64_t Base, uint64_t Bytes)
{
    if (Base < UINT64_C(0x40000000) || !Bytes)
        return FALSE;
    for (; Ranges->NumberOfBytes.QuadPart; ++Ranges)
        if (MtkCcciRangesOverlap(Base, Bytes, (uint64_t)Ranges->BaseAddress.QuadPart,
                                 (uint64_t)Ranges->NumberOfBytes.QuadPart))
            return FALSE;
    return TRUE;
}

static BOOLEAN Metadata(MTK_CCCI_MEMORY_HANDOFF *Image, MTK_CCCI_RUNTIME_HANDOFF *Runtime)
{
    /* t70proPkg MemoryMapLib retains one boot page for the firmware records.
     * Use the same cache attribute as WCN0 and the modem. */
    PHYSICAL_ADDRESS Address = {.QuadPart = BOOT_PAGE};
    volatile UCHAR *Page = MmMapIoSpaceEx(Address, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    if (!Page)
        return FALSE;
    uint64_t Magic, State;
    READ_REGISTER_BUFFER_UCHAR(Page, (PUCHAR)&Magic, sizeof(Magic));
    READ_REGISTER_BUFFER_UCHAR(Page + (T70_CCCI_MEMORY_MAP_STATE_ADDRESS - BOOT_PAGE),
                               (PUCHAR)&State, sizeof(State));
    READ_REGISTER_BUFFER_UCHAR(Page + (MTK_CCCI_MEMORY_HANDOFF_ADDRESS - BOOT_PAGE),
                               (PUCHAR)Image, sizeof(*Image));
    READ_REGISTER_BUFFER_UCHAR(Page + (MTK_CCCI_RUNTIME_ADDRESS - BOOT_PAGE),
                               (PUCHAR)Runtime, sizeof(*Runtime));
    MmUnmapIoSpace((PVOID)Page, PAGE_SIZE);
    return Magic == BOOT_MAGIC && State == T70_CCCI_MEMORY_MAP_STATE_VALID &&
           MtkCcciRuntimeHandoffIsValid(Runtime, Image) && Image->ModemBytes <= UINT32_MAX &&
           Runtime->CachedBytes != 0;
}

ULONGLONG MtkSpmMdDirectBase(void)
{
    MTK_CCCI_MEMORY_HANDOFF Image;
    MTK_CCCI_RUNTIME_HANDOFF H;
    PPHYSICAL_MEMORY_RANGE Ranges = MmGetPhysicalMemoryRanges();
    if (!Ranges)
        return 0;
    BOOLEAN Valid = Reserved(Ranges, BOOT_PAGE, PAGE_SIZE) && Metadata(&Image, &H) &&
                    Reserved(Ranges, H.TagsBase, 0x10000U) && Reserved(Ranges, H.CachedBase, H.CachedBytes);
    ExFreePool(Ranges);
    if (!Valid)
        return 0;

    /* Match MdmControl.ParseHandoff, including the tag mapping attribute.
     * The snapshot and the decoder's tables do not fit on a kernel stack. */
    PHYSICAL_ADDRESS Address = {.QuadPart = (LONGLONG)H.TagsBase};
    volatile UCHAR *Source = MmMapIoSpaceEx(Address, H.TagsBytes, PAGE_READONLY | PAGE_WRITECOMBINE);
    if (!Source)
        return 0;
    typedef struct {
        MTK_LK_TAGS View;
        MTK_MD_SMEM_LAYOUT Layout;
        UCHAR Tags[1];
    } WORK;
    const SIZE_T Bytes = sizeof(WORK) + H.TagsBytes;
    WORK *Work = ExAllocatePool2(POOL_FLAG_NON_PAGED, Bytes, DIRECT_TAG);
    if (Work)
        READ_REGISTER_BUFFER_UCHAR(Source, Work->Tags, H.TagsBytes);
    MmUnmapIoSpace((PVOID)Source, H.TagsBytes);
    if (!Work)
        return 0;
    const MTK_MD_SMEM_PARAMS Params = {6295, 6789, Image.ModemBase,
                                       (uint32_t)Image.ModemBytes, MTK_SMEM_CCB_CTRL_2M};
    ULONGLONG Base = 0;
    if (MtkLkTagsInit(&Work->View, Work->Tags, H.TagsBytes, H.TagVersion, H.TagCount) == MtkLkTagsOk &&
        MtkMdSmemInit(&Work->Layout, &Work->View, &Params) == MtkMdSmemOk &&
        MtkMdRuntimeLkModemReady(&Work->Layout, Image.Flags) == MtkMdRtOk &&
        Work->Layout.ResvSmemAddr == H.SharedBase && Work->Layout.ResvSmemSize == H.SharedBytes &&
        Work->Layout.CsmemAddr == H.CachedBase && Work->Layout.CsmemSize == H.CachedBytes)
        Base = MtkSpmDirectRegion(&Work->Layout);
    RtlSecureZeroMemory(Work, Bytes);
    ExFreePoolWithTag(Work, DIRECT_TAG);
    return Base;
}
