// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioInspect.h"
MTK_AUDIO_INSPECT_RESULT MtkAudioInspect(const MTK_AFE_PREPARED *Dl1,
 const void *Acf,size_t Bytes,const MTK_AW_PROBE_ENDPOINT *First,
 const MTK_AW_PROBE_ENDPOINT *Second,uint16_t Profile,MTK_AUDIO_INSPECTION *Out){
 MTK_AUDIO_INSPECT_RESULT R={0};MTK_AUDIO_INSPECTION S={0};
 if(!Out||!MtkAfeDl1PreparedValid(Dl1))return R;
 S.Dl1Values=*Dl1;R.AmplifiersStarted=1;
 R.Amplifiers=Aw88261InspectPair(Acf,Bytes,First,Second,Profile,&S.Amplifiers);
 if(R.Amplifiers.Code!=AwInspectObserved){R.Code=MtkAudioInspectAmplifiersFailed;return R;}
 *Out=S;R.Code=MtkAudioInspectCollected;return R;
}
