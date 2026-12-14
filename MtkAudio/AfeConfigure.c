// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeConfigure.h"
MTK_AFE_CONFIG_RESULT MtkAfeDl1Configure(const MTK_AFE_PREPARED *Prepared,
                                        const MTK_AFE_FORMAT_IO *Io) {
  MTK_AFE_CONFIG_RESULT R={0};
  if(!Io || !Io->Read32 || !Io->Write32 || !MtkAfeDl1PreparedValid(Prepared))return R;
  const MTK_AFE_ADDRESS_IO AddressIo={Io->Context,Io->Write32};
  R.AddressStarted=1;
  R.Address=MtkAfeDl1SetAddress(Prepared,&AddressIo);
  if(R.Address.Code!=MtkAfeAddressConfigured){R.Code=MtkAfeConfigAddressFailed;return R;}
  R.FormatStarted=1;
  R.Format=MtkAfeDl1UpdateFormat(Prepared->Rate,Prepared->SampleFormat,Prepared->Channels,Io);
  R.Code=R.Format.Code==MtkAfeFieldsUpdated?MtkAfeConfigCallbacksCompleted:MtkAfeConfigFormatFailed;
  return R;
}
