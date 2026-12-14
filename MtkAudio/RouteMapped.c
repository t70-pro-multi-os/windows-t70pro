// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "RouteMapped.h"
MTK_MAPPED_ROUTE_RESULT MtkAfeObserveMappedRoute(MTK_AFE_MAPPING_OWNER *Owner,
                                               MTK_AFE_ROUTE_OBSERVATION *Out){
 MTK_MAPPED_ROUTE_RESULT R={0};MTK_AFE_ROUTE_OBSERVATION S={0};
 uintptr_t P=(uintptr_t)Out,O=(uintptr_t)Owner;
 if(!Owner || !Out || (P&3) || P>UINTPTR_MAX-sizeof(*Out) ||
    O>UINTPTR_MAX-sizeof(*Owner) ||
    (P<O+sizeof(*Owner) && O<P+sizeof(*Out)))return R;
 uintptr_t B=(uintptr_t)Owner->Mapping.VirtualBase;size_t N=Owner->Mapping.Length;
 if(N>UINTPTR_MAX-B || (P<B+N && B<P+sizeof(*Out)))return R;
 R.BeginAttempted=1;R.BeginStatus=MtkAfeMappingBegin(Owner);
 if(!NT_SUCCESS(R.BeginStatus)){R.Code=MtkMappedRouteBeginFailed;return R;}
 const MTK_AFE_ROUTE_READER Io={&Owner->Mapping,MtkAfeMappedRead32};
 R.ReadStarted=1;R.Route=MtkAfeObserveDl1I2s3(&Io,&S);
 R.EndAttempted=1;R.EndStatus=MtkAfeMappingEnd(Owner);
 if(!NT_SUCCESS(R.EndStatus)){R.Code=MtkMappedRouteEndFailed;return R;}
 R.LeaseEnded=1;
 if(R.Route.Code!=MtkAfeRouteObserved){R.Code=MtkMappedRouteReadFailed;return R;}
 *Out=S;R.Code=MtkMappedRouteObserved;return R;
}
