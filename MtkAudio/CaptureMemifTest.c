// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "CaptureMemif.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(X) do{if(!(X)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X);exit(1);}}while(0)
/* AFE model: AFE_AGENT_ON (0x1b00) changed only through AFE_AGENT_ON_SET
 * (0x1b04) / AFE_AGENT_ON_CLR (0x1b08); AFE_IRQ_MCU_CLR (0x3a8) clears the
 * IRQ status (0x3ac) bits written as one. */
static uint32_t Reg[0x2000/4],Trace[64],Count,Calls,FailAt,StickyOn,IgnoreEnable;
static int Ctx;
static int32_t Read32(void *C,uint32_t O,uint32_t *V){
  CHECK(C==&Ctx&&O<0x2000&&!(O&3));
  CHECK(Count<64);Trace[Count++]=O;
  if(++Calls==FailAt)return -5;
  *V=Reg[O/4];return 0;
}
static int32_t Write32(void *C,uint32_t O,uint32_t V){
  CHECK(C==&Ctx&&O<0x2000&&!(O&3)&&O!=0x1b00);
  CHECK(Count<64);Trace[Count++]=0x80000000u|O;
  if(++Calls==FailAt)return -6;
  if(O==0x1b04){CHECK(V==MTK_CAPTURE_VUL12_ON);if(!IgnoreEnable)Reg[0x1b00/4]|=V;}
  else if(O==0x1b08){CHECK(V==MTK_CAPTURE_VUL12_ON);if(!StickyOn)Reg[0x1b00/4]&=~V;}
  else if(O==0x3a8){CHECK(V==MTK_CAPTURE_IRQ13);Reg[0x3ac/4]&=~V;}
  else Reg[O/4]=V;
  return 0;
}
static const MTK_AFE_FORMAT_IO Io={&Ctx,Read32,Write32};
static void Reset(void){
  memset(Reg,0,sizeof Reg);Count=Calls=FailAt=StickyOn=IgnoreEnable=0;
  Reg[0x1b00/4]=0x10;              /* DL1 running */
  Reg[0x010/4]=1;                  /* AFE_ON */
  Reg[0x3a0/4]=1;Reg[0x3b4/4]=1;   /* IRQ0 on, routed to AP */
  Reg[0x3d4/4]=0x2000;             /* IRQ13 owned by SCP after reset */
  Reg[0x2e8/4]=0x00500000;Reg[0x608/4]=0x12345;Reg[0x3ac/4]=0x2001;
}
static void Same(const uint32_t *E,unsigned N){
  CHECK(Count==N);for(unsigned I=0;I<N;I++)CHECK(Trace[I]==E[I]);
}
#define W(O) (0x80000000u|(O))
int main(void){
  Reset();
  MTK_CAPTURE_MEMIF_RESULT R=MtkCaptureMemifEnable(&Io);
  CHECK(R.Completed&&!R.Status);
  {static const uint32_t E[]={0x3d4,W(0x3d4),0x3b4,W(0x3b4),0x3b4,W(0x1b04),0x1b00};Same(E,7);}
  CHECK(Reg[0x1b00/4]==0x80000010&&Reg[0x010/4]==1&&Reg[0x3d4/4]==0&&Reg[0x3b4/4]==0x2001);
  Count=0;
  R=MtkCaptureMemifStartIrq(&Io,480);
  CHECK(R.Completed);
  {static const uint32_t E[]={0x608,W(0x608),0x2e8,W(0x2e8),0x3a0,W(0x3a0)};Same(E,6);}
  CHECK(Reg[0x608/4]==480&&Reg[0x2e8/4]==0x00A00000&&Reg[0x3a0/4]==0x2001);
  /* Unchanged fields are not rewritten. */
  Count=0;R=MtkCaptureMemifStartIrq(&Io,480);
  {static const uint32_t E[]={0x608,0x2e8,0x3a0};CHECK(R.Completed);Same(E,3);}
  Count=0;
  R=MtkCaptureMemifStop(&Io);
  CHECK(R.Completed);
  {static const uint32_t E[]={W(0x1b08),0x3a0,W(0x3a0),W(0x3a8),0x1b00};Same(E,5);}
  /* Only the capture bits: DL1, AFE_ON and IRQ0 stay as they were. */
  CHECK(Reg[0x1b00/4]==0x10&&Reg[0x010/4]==1&&Reg[0x3a0/4]==1&&Reg[0x3ac/4]==1&&Reg[0x3b4/4]==0x2001);
  /* Repeating Stop is harmless. */
  Count=0;R=MtkCaptureMemifStop(&Io);CHECK(R.Completed&&Count==4);
  /* The 0x3ffff count field keeps the upper bits; out-of-range periods do no I/O. */
  Reset();Reg[0x608/4]=0xFFFC0000u;Count=0;
  CHECK(MtkCaptureMemifStartIrq(&Io,0x3ffff).Completed&&Reg[0x608/4]==0xFFFFFFFFu);
  Count=0;
  CHECK(!MtkCaptureMemifStartIrq(&Io,0).Completed&&!Count);
  CHECK(!MtkCaptureMemifStartIrq(&Io,0x40000).Completed&&!Count);
  /* Readback checks. */
  Reset();IgnoreEnable=1;R=MtkCaptureMemifEnable(&Io);
  CHECK(!R.Completed&&R.Offset==0x1b00&&R.Status&&R.Value==0x10);
  Reset();Reg[0x1b00/4]|=MTK_CAPTURE_VUL12_ON;StickyOn=1;R=MtkCaptureMemifStop(&Io);
  CHECK(!R.Completed&&R.Offset==0x1b00&&(R.Value&MTK_CAPTURE_VUL12_ON));
  /* Transport failures stop at the access and name it. */
  for(unsigned F=1;F<=7;F++){
    Reset();FailAt=F;R=MtkCaptureMemifEnable(&Io);
    CHECK(!R.Completed&&Calls==F&&R.Status==((Trace[F-1]&0x80000000u)?-6:-5));
    CHECK(R.Offset==(Trace[F-1]&0x7fffffffu));
  }
  for(unsigned F=1;F<=6;F++){
    Reset();FailAt=F;R=MtkCaptureMemifStartIrq(&Io,480);
    CHECK(!R.Completed&&Calls==F&&R.Offset==(Trace[F-1]&0x7fffffffu));
  }
  for(unsigned F=1;F<=5;F++){
    Reset();Reg[0x1b00/4]|=MTK_CAPTURE_VUL12_ON;Reg[0x3a0/4]|=0x2000;
    FailAt=F;R=MtkCaptureMemifStop(&Io);
    CHECK(!R.Completed&&Calls==F&&R.Offset==(Trace[F-1]&0x7fffffffu));
  }
  MTK_AFE_FORMAT_IO Bad=Io;Bad.Write32=NULL;Reset();
  CHECK(!MtkCaptureMemifEnable(&Bad).Completed&&!MtkCaptureMemifStop(NULL).Completed&&!Count);
  puts("CaptureMemifTest passed");
  return 0;
}
