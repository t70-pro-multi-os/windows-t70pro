// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeRouteObserve.h"
MTK_AFE_ROUTE_RESULT MtkAfeObserveDl1I2s3(const MTK_AFE_ROUTE_READER *Io,
                                        MTK_AFE_ROUTE_OBSERVATION *Observation) {
  MTK_AFE_ROUTE_RESULT R={MtkAfeRouteInvalid,0,0,2};
  MTK_AFE_ROUTE_OBSERVATION S={0};
  if(!Io || !Io->Read32 || !Observation)return R;
  R.ReadsAttempted=1;
  R.TransportStatus=Io->Read32(Io->Context,0x20,&S.Conn0);
  if(R.TransportStatus!=0){R.Code=MtkAfeRouteReadFailed;R.FailedRead=0;return R;}
  R.ReadsAttempted=2;
  R.TransportStatus=Io->Read32(Io->Context,0x24,&S.Conn1);
  if(R.TransportStatus!=0){R.Code=MtkAfeRouteReadFailed;R.FailedRead=1;return R;}
  S.Dl1Channel1Selected=(S.Conn0>>5)&1u;
  S.Dl1Channel2Selected=(S.Conn1>>6)&1u;
  *Observation=S;R.Code=MtkAfeRouteObserved;return R;
}
