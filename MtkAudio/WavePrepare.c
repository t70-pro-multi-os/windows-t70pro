// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WavePrepare.h"
#include <string.h>
static uint16_t U16(const uint8_t *P){return (uint16_t)((uint16_t)P[0]|((uint16_t)P[1]<<8));}
static uint32_t U32(const uint8_t *P){return (uint32_t)U16(P)|((uint32_t)U16(P+2)<<16);}
MTK_WAVE_PREPARE_RESULT MtkWaveExtensiblePrepare(const void *Descriptor,size_t Bytes,
 uint64_t DmaBase,uint64_t BufferBytes,uint64_t PeriodBytes,MTK_AFE_PREPARED *Out){
 static const uint8_t PcmGuid[16]={1,0,0,0,0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71};
 if(!Descriptor || !Out || Bytes!=40)return MtkWaveInvalid;
 const uint8_t *B=Descriptor;
 if(U16(B)!=0xfffe || U16(B+16)!=22 || memcmp(B+24,PcmGuid,16))return MtkWaveInvalid;
 uint32_t Channels=U16(B+2),Rate=U32(B+4),Mask=U32(B+20);
 uint32_t Container=U16(B+14),Valid=U16(B+18),Format;
 if((Channels!=1 || Mask!=4) && (Channels!=2 || Mask!=3))return MtkWaveInvalid;
 if(Container==16 && Valid==16)Format=MtkAfeS16Le;
 else if(Container==32 && Valid==24)Format=MtkAfeS24Le32;
 else return MtkWaveInvalid;
 uint32_t Align=Channels*(Container/8);
 uint64_t ByteRate=(uint64_t)Rate*Align;
 if(U16(B+12)!=Align || ByteRate>UINT32_MAX || U32(B+8)!=ByteRate)return MtkWaveInvalid;
 MTK_AFE_PREPARED Prepared;
 if(!MtkAfeDl1Prepare(Rate,Format,Channels,DmaBase,BufferBytes,PeriodBytes,&Prepared))return MtkWaveInvalid;
 if(Format==MtkAfeS24Le32)return MtkWaveNeeds24BitNormalization;
 *Out=Prepared;return MtkWavePrepared;
}
