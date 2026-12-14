// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "FormatMappedObserve.h"
MTK_FORMAT_OBSERVE_RESULT MtkAfeObserveMappedFormat(MTK_AFE_MAPPING_OWNER *Owner,
 const MTK_AFE_PREPARED *Expected,MTK_AFE_FORMAT_OBSERVATION *Out)
{
 MTK_FORMAT_OBSERVE_RESULT R={0};MTK_AFE_FORMAT_OBSERVATION S={0};
 const void *P[4]={Owner,Expected,Out,NULL};
 size_t N[4]={sizeof(*Owner),sizeof(*Expected),sizeof(*Out),0};
 uintptr_t A[4],E[4];unsigned I,J;
 if(!Owner || !Expected || !Out ||
    (uintptr_t)Owner%_Alignof(MTK_AFE_MAPPING_OWNER) ||
    (uintptr_t)Expected%_Alignof(MTK_AFE_PREPARED) ||
    (uintptr_t)Out%_Alignof(MTK_AFE_FORMAT_OBSERVATION))return R;
 /* Owner must be valid resident memory before its mapping can be inspected. */
 if((uintptr_t)Owner>UINTPTR_MAX-sizeof(*Owner))return R;
 P[3]=(const void *)Owner->Mapping.VirtualBase;N[3]=Owner->Mapping.Length;
 for(I=0;I<4;I++){
   A[I]=(uintptr_t)P[I];if(N[I]>UINTPTR_MAX-A[I])return R;E[I]=A[I]+N[I];
   for(J=0;J<I;J++)
     if(N[I] && N[J] && A[I]<E[J] && A[J]<E[I])return R;
 }
 if(!MtkAfeDl1PreparedValid(Expected))return R;
 R.BeginAttempted=1;R.BeginStatus=MtkAfeMappingBegin(Owner);
 if(!NT_SUCCESS(R.BeginStatus)){R.Code=MtkFormatObserveBeginFailed;return R;}
 R.ReadAttempted=1;R.ReadStatus=MtkAfeMappedRead32(&Owner->Mapping,0x4c,&S.Raw);
 R.EndAttempted=1;R.EndStatus=MtkAfeMappingEnd(Owner);
 if(!NT_SUCCESS(R.EndStatus)){R.Code=MtkFormatObserveEndFailed;return R;}
 R.LeaseEnded=1;
 if(R.ReadStatus){R.Code=MtkFormatObserveReadFailed;return R;}
 S.Mono=(S.Raw>>8)&1;S.RateCode=(S.Raw>>24)&15;
 S.HdMode=S.Raw&3;S.AlignmentCode=(S.Raw>>4)&1;
 if(S.Mono==Expected->Format.Mono)S.MatchMask|=MtkFormatMatchMono;
 if(S.RateCode==Expected->Format.RateCode)S.MatchMask|=MtkFormatMatchRate;
 if(S.HdMode==Expected->Format.HdMode)S.MatchMask|=MtkFormatMatchHd;
 if(S.AlignmentCode==Expected->Format.AlignmentCode)S.MatchMask|=MtkFormatMatchAlignment;
 *Out=S;R.Code=MtkFormatObserved;return R;
}
