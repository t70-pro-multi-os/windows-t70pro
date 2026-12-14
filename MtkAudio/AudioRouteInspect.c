// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioRouteInspect.h"
MTK_AUDIO_ROUTE_RESULT MtkAudioInspectWithRoute(const MTK_AFE_PREPARED *Dl1,
 const void *Acf,size_t Bytes,const MTK_AW_PROBE_ENDPOINT *First,
 const MTK_AW_PROBE_ENDPOINT *Second,uint16_t Profile,
 const MTK_AFE_ROUTE_READER *Route,MTK_AUDIO_ROUTE_INSPECTION *Out) {
 MTK_AUDIO_ROUTE_RESULT R={0};MTK_AUDIO_ROUTE_INSPECTION S={0};
 if(!Out || !Route || !Route->Read32 || !Route->Context || !First || !Second ||
    !First->Io.Context || !Second->Io.Context ||
    Route->Context==First->Io.Context || Route->Context==Second->Io.Context)
   return R;
 R.AudioStarted=1;
 R.Audio=MtkAudioInspect(Dl1,Acf,Bytes,First,Second,Profile,&S.Audio);
 if(R.Audio.Code!=MtkAudioInspectCollected){R.Code=MtkAudioRouteAudioFailed;return R;}
 R.RouteStarted=1;R.Route=MtkAfeObserveDl1I2s3(Route,&S.Route);
 if(R.Route.Code!=MtkAfeRouteObserved){R.Code=MtkAudioRouteReadFailed;return R;}
 *Out=S;R.Code=MtkAudioRouteCollected;return R;
}
