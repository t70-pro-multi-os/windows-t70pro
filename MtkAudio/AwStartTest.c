// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwStart.h"
#include "AwRegisters.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned Checks;
#define C(X) do{Checks++;assert(X);}while(0)
/* Synthetic single-register bins in the stock layout (no vendor data). */
static void Put32(uint8_t *P,uint32_t V){P[0]=(uint8_t)V;P[1]=(uint8_t)(V>>8);P[2]=(uint8_t)(V>>16);P[3]=(uint8_t)(V>>24);}
static size_t MakeBin(uint8_t *B,const uint16_t (*Rec)[2],uint32_t N,int Upper){
  size_t Bytes=64+4*(size_t)N;uint32_t Sum=0;memset(B,0,Bytes);
  Put32(B+4,0x01000000u);Put32(B+12,1);Put32(B+16,(uint32_t)Bytes-60);
  memcpy(B+24,Upper?"AW88261":"aw88261",8);Put32(B+32,2);Put32(B+36,2);Put32(B+60,N);
  for(uint32_t I=0;I<N;I++){uint8_t *P=B+64+4*I;P[0]=(uint8_t)Rec[I][0];P[1]=(uint8_t)(Rec[I][0]>>8);P[2]=(uint8_t)Rec[I][1];P[3]=(uint8_t)(Rec[I][1]>>8);}
  for(size_t I=4;I<Bytes;I++)Sum+=B[I];Put32(B,Sum);return Bytes;
}
/* Fake amplifier: register file, SYSST behaviour and transport faults. */
static uint16_t Chip[256];
static unsigned Ops,FailAt,PllAfter,SysstReads,Delays,DelayTotal;
static int32_t FailStatus;static uint16_t SysstBits;
static uint16_t WrReg[128],WrVal[128];static unsigned WrCount;
static uint32_t DelayLog[64];
static unsigned ResetChip,IdLate,FailEvery;
static int32_t Rd(void *Ctx,uint16_t R,uint16_t *V){
  C(Ctx==(void *)Chip&&R<256&&V);
  if(++Ops==FailAt)return FailStatus;
  if(FailEvery&&Ops>1)return FailStatus;
  if(R==0x00&&ResetChip){if(IdLate){IdLate--;*V=0;return 0;}*V=Chip[0];return 0;}
  if(R==0x01){SysstReads++;*V=SysstReads>PllAfter?SysstBits:(uint16_t)(SysstBits&~0x11u);return 0;}
  *V=Chip[R];return 0;
}
static int32_t Wr(void *Ctx,uint16_t R,uint16_t V){
  C(Ctx==(void *)Chip&&R<256);
  if(++Ops==FailAt)return FailStatus;
  if(WrCount<128){WrReg[WrCount]=R;WrVal[WrCount]=V;}WrCount++;
  if(R==0x00&&V==0x55aau&&ResetChip){memset(Chip,0,sizeof Chip);Chip[0x00]=0x2113u;Chip[0x04]=0x4003u;return 0;}
  Chip[R]=V;return 0;
}
static void Dl(void *Ctx,uint32_t Us){C(Ctx==(void *)Chip);if(Delays<64)DelayLog[Delays]=Us;Delays++;DelayTotal+=Us;}
static const MTK_AW_START_IO Io={Chip,Rd,Wr,Dl};
static void Reset(void){memset(Chip,0,sizeof Chip);Ops=FailAt=PllAfter=SysstReads=Delays=DelayTotal=WrCount=0;SysstBits=0x0311u;ResetChip=IdLate=FailEvery=0;}
int main(void){
  /* Stock special records: exhaustive transform of 0x04 and 0x08, skip 0x50. */
  for(uint32_t V=0;V<0x10000;V++){
    uint16_t W=0;
    C(Aw88261ProfileRecord(0x04,(uint16_t)V,&W)&&W==(uint16_t)((V&0xbefcu)|0x4103u));
    C((W&0x4103u)==0x4103u&&(W&0xbefcu)==(V&0xbefcu));
    C(Aw88261ProfileRecord(0x08,(uint16_t)V,&W)&&W==(uint16_t)(V&0xffbfu));
    W=0x1234;C(!Aw88261ProfileRecord(0x50,(uint16_t)V,&W)&&W==0x1234);
    C(Aw88261ProfileRecord(0x05,(uint16_t)V,&W)&&W==V);
    C(Aw88261ProfileRecord(0x14,(uint16_t)V,&W)&&W==V);
  }
  for(uint32_t R=0;R<256;R++)if(R!=0x04&&R!=0x08&&R!=0x50){uint16_t W;C(Aw88261ProfileRecord((uint16_t)R,0xa5c3,&W)&&W==0xa5c3);}
  C(!Aw88261ProfileRecord(0x06,1,NULL));
  /* Ordered application; duplicates kept; amplifier left powered down/muted. */
  static const uint16_t Rec[][2]={{0x04,0x0000},{0x05,0x0018},{0x06,0x04e8},{0x07,0x0010},{0x08,0x0076},
    {0x50,0x7777},{0x14,0x0abc},{0x13,0x2102},{0x04,0xffff},{0x08,0x0040}};
  uint8_t Bin[256];size_t Bytes=MakeBin(Bin,Rec,10,0);uint32_t N;
  C(AwRegisterBinValidate(Bin,Bytes,&N)&&N==10);
  Reset();MTK_AW_START_RESULT R=Aw88261ApplyProfile(&Io,Bin,Bytes);
  C(R.Code==AwStartDone&&R.Records==10&&R.Written==9&&R.Skipped==1&&WrCount==9&&!Delays);
  static const uint16_t ExpReg[]={0x04,0x05,0x06,0x07,0x08,0x14,0x13,0x04,0x08};
  static const uint16_t ExpVal[]={0x4103,0x0018,0x04e8,0x0010,0x0036,0x0abc,0x2102,0xffff,0x0000};
  for(unsigned I=0;I<9;I++)C(WrReg[I]==ExpReg[I]&&WrVal[I]==ExpVal[I]);
  C(Chip[0x50]==0&&(Chip[0x04]&0x4103u)==0x4103u&&!(Chip[0x08]&0x40u));
  Bytes=MakeBin(Bin,Rec,10,1);Reset();C(Aw88261ApplyProfile(&Io,Bin,Bytes).Code==AwStartDone);
  /* Write failure k stops at k with its status. */
  for(unsigned K=1;K<=9;K++){
    Reset();FailAt=K;FailStatus=(int32_t)(0xc0000100u+K);R=Aw88261ApplyProfile(&Io,Bin,Bytes);
    C(R.Code==AwStartIoFailed&&R.Status==FailStatus&&R.Written==K-1&&WrCount==K-1&&R.Register==ExpReg[K-1]);
  }
  /* Malformed input causes no I/O. */
  for(size_t Cut=0;Cut<Bytes;Cut++){Reset();R=Aw88261ApplyProfile(&Io,Bin,Cut);C(R.Code==AwStartBadProfile&&!Ops);}
  for(size_t At=0;At<Bytes;At++){Bin[At]^=0x10;Reset();R=Aw88261ApplyProfile(&Io,Bin,Bytes);
    C(R.Code==AwStartBadProfile&&!Ops);Bin[At]^=0x10;}
  {static const uint16_t Wide[][2]={{0x05,1},{0x100,2}};uint8_t W[128];size_t L=MakeBin(W,Wide,2,0);
   Reset();R=Aw88261ApplyProfile(&Io,W,L);C(R.Code==AwStartBadProfile&&R.Register==0x100&&WrCount==1);}
  Reset();C(Aw88261ApplyProfile(&Io,NULL,Bytes).Code==AwStartInvalid&&!Ops);
  {MTK_AW_START_IO Bad={Chip,Rd,Wr,NULL};C(Aw88261ApplyProfile(&Bad,Bin,Bytes).Code==AwStartInvalid);}
  /* PowerUp: pwd off, 2 ms, PLL, amppd off, 1 ms, SYSST, uls_hmute off, mute off. */
  for(unsigned Lock=0;Lock<5;Lock++){
    Reset();Chip[0x04]=0x4103u|0x0a00u;PllAfter=Lock;R=Aw88261PowerUp(&Io);
    C(R.Code==AwStartDone&&Chip[0x04]==0x0a00u&&WrCount==4);
    C(WrVal[0]==(0x4102u|0x0a00u)&&WrVal[1]==(0x4100u|0x0a00u)&&WrVal[2]==(0x0100u|0x0a00u)&&WrVal[3]==0x0a00u);
    C(Delays==2+Lock&&DelayLog[0]==2000&&DelayLog[Delays-1]==1000);
    for(unsigned I=1;I<=Lock;I++)C(DelayLog[I]==2000);
  }
  /* PLL never locks: 5 reads, 4 waits, then mute/amppd/pwd back on. */
  Reset();Chip[0x04]=0x4103u;PllAfter=100;R=Aw88261PowerUp(&Io);
  C(R.Code==AwStartPllUnlocked&&SysstReads==5&&Delays==5&&R.Value==(0x0311u&~0x11u));
  C(Chip[0x04]==0x4103u&&WrCount==4&&WrVal[0]==0x4102u&&WrVal[1]==0x4102u&&WrVal[2]==0x4102u&&WrVal[3]==0x4103u);
  /* SYSST lacks BSTS: stops before unmute; 0x0211 without SWS is accepted. */
  Reset();Chip[0x04]=0x4103u;SysstBits=0x0011u;R=Aw88261PowerUp(&Io);
  C(R.Code==AwStartStatusBad&&(Chip[0x04]&0x0103u)==0x0103u&&(Chip[0x04]&0x4000u));
  Reset();Chip[0x04]=0x4103u;SysstBits=0x0211u;C(Aw88261PowerUp(&Io).Code==AwStartDone&&Chip[0x04]==0);
  C(DelayTotal==3000);
  /* Worst-case bounded wait: 2 ms + 4x2 ms + 1 ms + 4x2 ms. */
  Reset();Chip[0x04]=0x4103u;PllAfter=4;SysstBits=0x0011u;R=Aw88261PowerUp(&Io);
  C(R.Code==AwStartStatusBad&&DelayTotal==19000);
  /* Transport failure at each PowerUp operation: exact status, then power down. */
  for(unsigned At=1;At<=10;At++){
    Reset();Chip[0x04]=0x4103u;FailAt=At;FailStatus=(int32_t)(0xc0000200u+At);
    R=Aw88261PowerUp(&Io);
    C(R.Code==AwStartIoFailed&&R.Status==FailStatus);
    C((Chip[0x04]&0x0103u)==0x0103u);   /* power-down retried after the failure */
  }
  /* PowerDown sets mute, amppd, pwd in that order and continues past faults. */
  Reset();Chip[0x04]=0x0a00u;R=Aw88261PowerDown(&Io);
  C(R.Code==AwStartDone&&WrCount==3&&WrVal[0]==0x0b00u&&WrVal[1]==0x0b02u&&WrVal[2]==0x0b03u);
  for(unsigned At=1;At<=6;At++){
    Reset();FailAt=At;FailStatus=(int32_t)(0xc0000300u+At);R=Aw88261PowerDown(&Io);
    C(R.Code==AwStartIoFailed&&R.Status==FailStatus&&WrCount==2);
  }
  C(Aw88261PowerUp(NULL).Code==AwStartInvalid&&Aw88261PowerDown(NULL).Code==AwStartInvalid);
  /* Soft reset: 0x55aa to 0x00, 2 ms, ID read back (at most 5 reads, 1 ms
   * apart). The fake chip clears its registers on the write; IdLate makes the
   * ID register read 0 for that many reads, as during the reset. */
  for(unsigned Late=0;Late<5;Late++){
    Reset();Chip[0x04]=0x0a00u;Chip[0x06]=0x1234u;Chip[0x50]=0x7777u;ResetChip=1;IdLate=Late;
    R=Aw88261SoftReset(&Io);
    C(R.Code==AwStartDone&&R.Value==0x2113u&&R.Written==1&&WrCount==1&&WrReg[0]==0&&WrVal[0]==0x55aau);
    C(Delays==1+Late&&DelayLog[0]==2000&&DelayTotal==2000+1000*Late);
    C(Chip[0x04]==0x4003u&&!Chip[0x06]&&!Chip[0x50]);
  }
  /* ID never returns: five reads, four 1 ms waits, last value reported. */
  Reset();ResetChip=1;IdLate=5;R=Aw88261SoftReset(&Io);
  C(R.Code==AwStartResetFailed&&R.Value==0&&Delays==5&&DelayTotal==6000&&!R.Status);
  /* A chip that ignores the reset keeps 0x55aa in the ID register. */
  Reset();R=Aw88261SoftReset(&Io);C(R.Code==AwStartResetFailed&&R.Value==0x55aau);
  /* Transport failure on the write: no wait, exact status. */
  Reset();ResetChip=1;FailAt=1;FailStatus=(int32_t)0xc0000401u;R=Aw88261SoftReset(&Io);
  C(R.Code==AwStartIoFailed&&R.Status==FailStatus&&!WrCount&&!Delays&&R.Register==0);
  /* Read failures while the chip resets are retried; persistent ones reported. */
  Reset();ResetChip=1;FailAt=2;FailStatus=(int32_t)0xc0000402u;R=Aw88261SoftReset(&Io);
  C(R.Code==AwStartDone&&Delays==2);
  Reset();ResetChip=1;FailEvery=1;FailStatus=(int32_t)0xc0000403u;R=Aw88261SoftReset(&Io);
  C(R.Code==AwStartIoFailed&&R.Status==FailStatus&&Delays==5);
  C(Aw88261SoftReset(NULL).Code==AwStartInvalid);
  printf("AW88261 profile/power sequences: %u checks\n",Checks);
  return 0;
}
