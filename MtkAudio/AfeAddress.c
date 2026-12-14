// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeAddress.h"
MTK_AFE_ADDRESS_RESULT MtkAfeDl1SetAddress(const MTK_AFE_PREPARED *Prepared,
                                         const MTK_AFE_ADDRESS_IO *Io) {
  MTK_AFE_ADDRESS_RESULT R={MtkAfeAddressInvalid,0,0,0,0};
  if(!Io || !Io->Write32 || !MtkAfeDl1PreparedValid(Prepared))return R;
  const uint32_t Offsets[]={0x54,0x64,0x50,0x60};
  const uint32_t Values[]={Prepared->Geometry.BaseLow,Prepared->Geometry.EndLow,
                           Prepared->Geometry.BaseHigh,Prepared->Geometry.EndHigh};
  for(unsigned I=0;I<4;I++) {
    R.WritesAttempted++;
    R.TransportStatus=Io->Write32(Io->Context,Offsets[I],Values[I]);
    if(R.TransportStatus){R.Code=MtkAfeAddressWriteFailed;R.FailedOffset=Offsets[I];return R;}
    R.WritesCompleted++;
  }
  R.Code=MtkAfeAddressConfigured;return R;
}
