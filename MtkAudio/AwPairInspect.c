// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwPairInspect.h"
#include "AwBoard.h"
MTK_AW_INSPECT_RESULT Aw88261InspectPair(const void *Acf,size_t Bytes,
 const MTK_AW_PROBE_ENDPOINT *First,const MTK_AW_PROBE_ENDPOINT *Second,
 uint16_t Profile,MTK_AW_PAIR_INSPECTION *Inspection) {
 MTK_AW_INSPECT_RESULT R={0};MTK_AW_PAIR_INSPECTION S={0};
 if(!First||!Second||!Inspection||First->Channel!=0||Second->Channel!=1||
    !AwBoardTupleValid(First->Base,First->Address,0)||
    !AwBoardTupleValid(Second->Base,Second->Address,1)||
    !First->Io.Read||!Second->Io.Read||!First->Io.Context||!Second->Io.Context||
    First->Io.Context==Second->Io.Context)return R;
 if(!AwPairProfileView(Acf,Bytes,First->Base,First->Address,Second->Address,
                          Profile,&S.Profiles)){R.Code=AwInspectProfileFailed;return R;}
 R.ProbeStarted=1;R.Probe=Aw88261PairProbe(First,Second,&S.Observations);
 if(R.Probe.Code!=AwPairRead){R.Code=AwInspectProbeFailed;return R;}
 *Inspection=S;R.Code=AwInspectObserved;return R;
}
