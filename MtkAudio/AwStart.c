// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwStart.h"
#include "AwRegisters.h"
#define SYSCTRL 0x04u
#define SYSST 0x01u
static uint16_t U16(const uint8_t *P){return (uint16_t)(P[0]|((uint16_t)P[1]<<8));}
static int Valid(const MTK_AW_START_IO *Io){return Io&&Io->Read&&Io->Write&&Io->Delay;}
int Aw88261ProfileRecord(uint16_t Register,uint16_t Value,uint16_t *Write){
  if(!Write)return 0;
  if(Register==0x50)return 0;
  if(Register==SYSCTRL)Value=(uint16_t)((Value&0xbefcu)|0x4103u);
  else if(Register==0x08)Value=(uint16_t)(Value&0xffbfu);
  *Write=Value;return 1;
}
MTK_AW_START_RESULT Aw88261SoftReset(const MTK_AW_START_IO *Io){
  MTK_AW_START_RESULT R={AwStartInvalid,0,0,0,0,0,0};
  if(!Valid(Io))return R;
  R.Register=0x00;R.Value=0x55aau;
  R.Status=Io->Write(Io->Context,0x00,0x55aau);
  if(R.Status){R.Code=AwStartIoFailed;return R;}
  R.Written=1;
  Io->Delay(Io->Context,2000);
  for(unsigned Try=0;;Try++){
    uint16_t Id=0;
    R.Status=Io->Read(Io->Context,0x00,&Id);
    if(!R.Status){R.Value=Id;if(Id==0x2113u){R.Code=AwStartDone;return R;}}
    if(Try==4){R.Code=R.Status?AwStartIoFailed:AwStartResetFailed;return R;}
    Io->Delay(Io->Context,1000);
  }
}
MTK_AW_START_RESULT Aw88261ApplyProfile(const MTK_AW_START_IO *Io,const void *Bin,size_t Bytes){
  MTK_AW_START_RESULT R={AwStartInvalid,0,0,0,0,0,0};uint32_t N;
  if(!Valid(Io)||!Bin)return R;
  if(!AwRegisterBinValidate(Bin,Bytes,&N)){R.Code=AwStartBadProfile;return R;}
  const uint8_t *P=(const uint8_t *)Bin+64;
  for(uint32_t I=0;I<N;I++,P+=4){
    uint16_t Address=U16(P),Value;R.Records++;
    if(Address>0xff){R.Code=AwStartBadProfile;R.Register=Address;return R;}
    if(!Aw88261ProfileRecord(Address,U16(P+2),&Value)){R.Skipped++;continue;}
    R.Register=Address;R.Value=Value;
    R.Status=Io->Write(Io->Context,Address,Value);
    if(R.Status){R.Code=AwStartIoFailed;return R;}
    R.Written++;
  }
  R.Code=AwStartDone;return R;
}
/* Stock aw882xx_i2c_write_bits: set mask bits are preserved. */
static int Bits(const MTK_AW_START_IO *Io,MTK_AW_START_RESULT *R,uint16_t Preserve,uint16_t Value){
  uint16_t Old=0;R->Register=SYSCTRL;
  R->Status=Io->Read(Io->Context,SYSCTRL,&Old);
  if(!R->Status)R->Status=Io->Write(Io->Context,SYSCTRL,(uint16_t)((Old&Preserve)|(Value&~Preserve)));
  if(R->Status){R->Code=AwStartIoFailed;return 0;}
  R->Written++;return 1;
}
static int Poll(const MTK_AW_START_IO *Io,MTK_AW_START_RESULT *R,uint16_t Need,MTK_AW_START_CODE Fail){
  for(unsigned Try=0;;Try++){
    uint16_t Status=0;R->Register=SYSST;
    R->Status=Io->Read(Io->Context,SYSST,&Status);
    if(R->Status){R->Code=AwStartIoFailed;return 0;}
    R->Value=Status;
    if((uint16_t)(Need&~Status)==0)return 1;
    if(Try==4){R->Code=Fail;return 0;}
    Io->Delay(Io->Context,2000);
  }
}
MTK_AW_START_RESULT Aw88261PowerDown(const MTK_AW_START_IO *Io){
  MTK_AW_START_RESULT R={AwStartInvalid,0,0,0,0,0,0};
  if(!Valid(Io))return R;
  R.Code=AwStartDone;
  static const uint16_t Preserve[]={0xfeffu,0xfffdu,0xfffeu},Set[]={0x0100u,0x0002u,0x0001u};
  int32_t FirstStatus=0;
  for(unsigned I=0;I<3;I++)
    if(!Bits(Io,&R,Preserve[I],Set[I])&&!FirstStatus)FirstStatus=R.Status;
  if(FirstStatus){R.Code=AwStartIoFailed;R.Status=FirstStatus;}
  else R.Status=0;
  return R;
}
MTK_AW_START_RESULT Aw88261PowerUp(const MTK_AW_START_IO *Io){
  MTK_AW_START_RESULT R={AwStartInvalid,0,0,0,0,0,0};
  if(!Valid(Io))return R;
  R.Code=AwStartDone;
  if(!Bits(Io,&R,0xfffeu,0))goto Fail;                 /* pwd off */
  Io->Delay(Io->Context,2000);
  if(!Poll(Io,&R,0x0011u,AwStartPllUnlocked))goto Fail;
  if(!Bits(Io,&R,0xfffdu,0))goto Fail;                 /* amppd off */
  Io->Delay(Io->Context,1000);
  if(!Poll(Io,&R,0x0211u,AwStartStatusBad))goto Fail;
  if(!Bits(Io,&R,0xbfffu,0))goto Fail;                 /* uls_hmute off */
  if(!Bits(Io,&R,0xfeffu,0))goto Fail;                 /* mute off */
  return R;
Fail:
  (void)Aw88261PowerDown(Io);
  return R;
}
