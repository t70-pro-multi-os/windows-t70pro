// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WaveRtMiniport.h"
#include "PcmIntersection.h"
NTSTATUS MtkWaveRtMiniport::DataRangeIntersection(ULONG Pin,PKSDATARANGE Client,
 PKSDATARANGE Matching,ULONG Capacity,void *Output,PULONG Length){
 return MtkPcmIntersection(Ranges,this,sizeof(*this),ResourceInitializationSucceeded(),
  Pin,Client,Matching,Capacity,Output,Length);
}
