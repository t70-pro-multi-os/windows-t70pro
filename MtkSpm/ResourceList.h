/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_RESOURCE_LIST_H
#define MTK_SPM_RESOURCE_LIST_H
/* Shared by the SoC power owner, the MFG owner, the board filter and the
   miniport START paths. Resources are validated by content: the CM list
   Version/Revision fields and extra descriptors of other types do not decide
   acceptance. A walk across every full descriptor returns the partial
   descriptors in OS order. Device-specific data may only end a full
   descriptor, as the CM layout requires. */
#define MALI_RESOURCE_MAX_FULL 8u
#define MALI_RESOURCE_MAX_PARTIAL 32u
static ULONG MaliResourceFlatten(const CM_RESOURCE_LIST *List,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR **Out,ULONG Capacity) {
    if(!List || !Out || !Capacity || ((uintptr_t)List&3u) ||
       !List->Count || List->Count>MALI_RESOURCE_MAX_FULL)return 0;
    const CM_FULL_RESOURCE_DESCRIPTOR *Full=&List->List[0];
    ULONG Total=0;
    for(ULONG F=0;F<List->Count;F++) {
        const CM_PARTIAL_RESOURCE_LIST *Part=&Full->PartialResourceList;
        if(Part->Count>MALI_RESOURCE_MAX_PARTIAL || Part->Count>Capacity-Total)return 0;
        const UCHAR *Next=(const UCHAR *)&Part->PartialDescriptors[0];
        for(ULONG I=0;I<Part->Count;I++) {
            const CM_PARTIAL_RESOURCE_DESCRIPTOR *D=(const CM_PARTIAL_RESOURCE_DESCRIPTOR *)Next;
            Out[Total++]=D;Next=(const UCHAR *)(D+1);
            if(D->Type==CmResourceTypeDeviceSpecific) {
                if(I+1!=Part->Count || D->u.DeviceSpecificData.DataSize>0x10000u)return 0;
                Next+=D->u.DeviceSpecificData.DataSize;
            }
        }
        Full=(const CM_FULL_RESOURCE_DESCRIPTOR *)Next;
    }
    return Total;
}
#endif
