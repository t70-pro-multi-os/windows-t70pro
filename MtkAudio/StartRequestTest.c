// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeStartRequest.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define C(X) do{if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);exit(1);}}while(0)
/* DL1 start next to running capture memifs: the AFE_AGENT_ON_SET readback
 * may carry VUL12_ON (bit 31, microphone) and VUL2_ON (bit 19, FM). Those
 * bits are not DL1's to replay; any other bit is still refused. */
static uint32_t Reg[0x2000/4],Trace[16],Count;
static int Ctx;
static int32_t Read32(void *X,uint32_t O,uint32_t *V){C(X==&Ctx&&Count<16);Trace[Count++]=O;*V=Reg[O/4];return 0;}
static int32_t Write32(void *X,uint32_t O,uint32_t V){C(X==&Ctx&&Count<16);Trace[Count++]=0x80000000u|O;Reg[O/4]=V;return 0;}
int main(void){
  MTK_AFE_PREPARED P;MTK_AFE_FORMAT_IO Io={&Ctx,Read32,Write32};
  C(MtkAfeDl1Prepare(48000,MtkAfeS16Le,2,0x40000000,7680,3840,&P));
  static const uint32_t Seen[]={0,0x10,0x80000000u,0x80000010u,0x1,0x80000001u,0x40000000u,0x20,
    0x80000u,0x80010u,0x80080000u,0x80080010u,0x80001u,0x100000u,0x40000u,0x180000u,0x80080020u};
  for(unsigned I=0;I<sizeof Seen/sizeof Seen[0];I++){
    memset(Reg,0,sizeof Reg);Count=0;Reg[0x1b04/4]=Seen[I];
    MTK_AFE_START_RESULT R=MtkAfeDl1RequestStart(&P,&Io);
    uint32_t Own=Seen[I]&~0x80080000u;
    C(R.Valid);
    if(Own&~0x10u){C(!R.Completed&&R.Stage==0&&Count==1);continue;}
    C(R.Completed&&!R.Status&&Reg[0x3a0/4]==1&&Reg[0x300/4]==960);
    if(Own==0x10)C(Trace[1]==0x1b00);
    else C(Trace[1]==(0x80000000u|0x1b04)&&Reg[0x1b04/4]==0x10);
  }
  puts("StartRequestTest passed");return 0;
}
