// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeDisableRequest.h"
MTK_AFE_DISABLE_RESULT MtkAfeDl1RequestDisable(const MTK_AFE_FORMAT_IO *Io){
 MTK_AFE_DISABLE_RESULT R={0};uint32_t V=0;
 if(!Io||!Io->Context||!Io->Read32||!Io->Write32)return R;
 R.ReadAttempted=1;R.TransportStatus=Io->Read32(Io->Context,0x1b08,&V);
 if(R.TransportStatus){R.Code=MtkDisableReadFailed;return R;}
 R.AliasValue=V;
 /* The capture memifs' agent bits: VUL12_ON (bit 31, microphone) and
  * VUL2_ON (bit 19, FM). Every other bit is still refused. */
 V&=~(UINT32_C(0x80000000)|UINT32_C(0x00080000));
 if(V&~UINT32_C(0x10)){R.Code=MtkDisableAliasUnresolved;return R;}
 if(V==0x10){R.Code=MtkDisableAlreadySetObserved;return R;}
 R.WriteAttempted=1;R.TransportStatus=Io->Write32(Io->Context,0x1b08,0x10);
 R.Code=R.TransportStatus?MtkDisableWriteFailed:MtkDisableWriteReturned;
 return R;
}
