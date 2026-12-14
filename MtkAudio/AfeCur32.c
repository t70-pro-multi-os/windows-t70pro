// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeCur32.h"
#include <ntddk.h>
int32_t MtkAfeDl1ReadCur32(const MTK_AFE_PREPARED *P,const MTK_AFE_FORMAT_IO *I,MTK_AFE_POSITION *Out){
 uint32_t Low,High;MTK_AFE_POSITION Position;
 if(!Out||!I||!I->Context||!I->Read32||!MtkAfeDl1PreparedValid(P)||
    P->Geometry.EndInclusive>UINT32_MAX)return STATUS_INVALID_PARAMETER;
 int32_t S=I->Read32(I->Context,0x5c,&Low);if(S)return S<0?S:STATUS_DEVICE_NOT_READY;
 S=I->Read32(I->Context,0x58,&High);if(S)return S<0?S:STATUS_DEVICE_NOT_READY;
 if(High||!MtkAfeDl1NormalizedPosition(P,Low,&Position))return STATUS_DEVICE_DATA_ERROR;
 *Out=Position;return STATUS_SUCCESS;
}
