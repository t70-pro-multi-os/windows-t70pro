// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwTxUpdate.h"
MTK_AW_TX_UPDATE_RESULT Aw88261UpdateTx(const MTK_AW_TX_IO *Io,unsigned Enabled,
                                         uint16_t *AppliedRegister) {
  MTK_AW_TX_UPDATE_RESULT Result={AwTxInvalid,0};uint16_t Existing,Updated;
  if(!Io || !Io->Read || !Io->Write || !AppliedRegister || Enabled>1)return Result;
  Result.TransportStatus=Io->Read(Io->Context,MTK_AW88261_TX_REGISTER,&Existing);
  if(Result.TransportStatus!=0){Result.Code=AwTxReadFailed;return Result;}
  Aw88261ComposeTxField(Existing,Enabled,&Updated);
  Result.TransportStatus=Io->Write(Io->Context,MTK_AW88261_TX_REGISTER,Updated);
  if(Result.TransportStatus!=0){Result.Code=AwTxWriteFailed;return Result;}
  *AppliedRegister=Updated;Result.Code=AwTxUpdated;return Result;
}
