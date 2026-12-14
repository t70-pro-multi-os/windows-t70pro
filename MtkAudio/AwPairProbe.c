// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwPairProbe.h"
#include "AwBoard.h"
MTK_AW_PAIR_RESULT Aw88261PairProbe(const MTK_AW_PROBE_ENDPOINT *First,
                                     const MTK_AW_PROBE_ENDPOINT *Second,
                                     MTK_AW_PAIR_SNAPSHOT *Snapshot) {
  MTK_AW_PAIR_RESULT R={AwPairInvalid,2,{AwProbeInvalid,0}};
  MTK_AW_PAIR_SNAPSHOT S={0};
  if(!First || !Second || !Snapshot || First->Channel!=0 || Second->Channel!=1 ||
     !AwBoardTupleValid(First->Base,First->Address,First->Channel) ||
     !AwBoardTupleValid(Second->Base,Second->Address,Second->Channel) ||
     !First->Io.Read || !Second->Io.Read || !First->Io.Context || !Second->Io.Context ||
     First->Io.Context==Second->Io.Context)return R;
  const MTK_AW_PROBE_ENDPOINT *Endpoints[2]={First,Second};
  for(unsigned I=0;I<2;I++) {
    const MTK_AW_PROBE_ENDPOINT *E=Endpoints[I];
    R.Endpoint=Aw88261Probe(E->Base,E->Address,E->Channel,&E->Io,&S.Channels[I]);
    if(R.Endpoint.Code!=AwProbeRead){R.Code=AwPairEndpointFailed;R.FailedChannel=I;return R;}
  }
  *Snapshot=S;R.Code=AwPairRead;return R;
}
