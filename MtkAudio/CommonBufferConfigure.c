// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CommonBufferConfigure.h"
MTK_BUFFER_CONFIG_RESULT MtkAfeConfigureCommonBufferMapped(
 MTK_AFE_COMMON_BUFFER *B,MTK_AFE_MAPPING_OWNER *M){
 MTK_BUFFER_CONFIG_RESULT R={0};uintptr_t X=(uintptr_t)B,Y=(uintptr_t)M;
 if(!B||!M||sizeof(*B)>UINTPTR_MAX-X||sizeof(*M)>UINTPTR_MAX-Y||
    (X<Y+sizeof(*M)&&Y<X+sizeof(*B)))return R;
 if(!B->Adapter||!B->Free||!B->VirtualAddress||!B->Length||B->ActiveUses||
    !MtkAfeDl1PreparedValid(&B->Prepared)||
    B->Prepared.DmaBase!=(uint64_t)B->LogicalAddress.QuadPart||
    B->Prepared.BufferBytes!=B->Length)return R;
 R.BufferBeginAttempted=1;R.BufferBeginStatus=MtkAfeCommonBufferBegin(B);
 if(!NT_SUCCESS(R.BufferBeginStatus)){R.Code=MtkBufferConfigBeginFailed;return R;}
 R.BufferLeaseHeld=1;R.MappedCalled=1;
 R.Mapped=MtkAfeConfigureMapped(M,&B->Prepared);
 if(R.Mapped.ConfigureStarted){R.Code=MtkBufferConfigLeaseRetained;return R;}
 R.Code=MtkBufferConfigNotStarted;R.BufferEndAttempted=1;
 R.BufferEndStatus=MtkAfeCommonBufferEnd(B);
 if(NT_SUCCESS(R.BufferEndStatus))R.BufferLeaseHeld=0;
 return R;
}
