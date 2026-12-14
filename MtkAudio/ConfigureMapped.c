// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ConfigureMapped.h"
MTK_MAPPED_CONFIG_RESULT MtkAfeConfigureMapped(MTK_AFE_MAPPING_OWNER *Owner,
                                             const MTK_AFE_PREPARED *Prepared){
 MTK_MAPPED_CONFIG_RESULT R={0};
 if(!Owner || !MtkAfeDl1PreparedValid(Prepared))return R;
 R.BeginAttempted=1;R.BeginStatus=MtkAfeMappingBegin(Owner);
 if(!NT_SUCCESS(R.BeginStatus)){R.Code=MtkMappedConfigBeginFailed;return R;}
 MTK_AFE_FORMAT_IO Io={&Owner->Mapping,MtkAfeMappedRead32,MtkAfeMappedWrite32};
 R.ConfigureStarted=1;R.Configure=MtkAfeDl1Configure(Prepared,&Io);
 R.EndAttempted=1;R.EndStatus=MtkAfeMappingEnd(Owner);
 if(!NT_SUCCESS(R.EndStatus)){R.Code=MtkMappedConfigEndFailed;return R;}
 R.LeaseEnded=1;
 R.Code=R.Configure.Code==MtkAfeConfigCallbacksCompleted?
        MtkMappedConfigCallbacksCompleted:MtkMappedConfigConfigureFailed;
 return R;
}
