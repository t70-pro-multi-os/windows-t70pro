// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <string.h>
#include "InputReport.h"

static HM_PEN Pen(unsigned short X,unsigned short Y,unsigned short W,int Tx,int Ty,int Hover) {
  HM_PEN P; memset(&P,0,sizeof(P));
  P.Present=1; P.X=X; P.Y=Y; P.Pressure=W; P.TiltX=(signed char)Tx; P.TiltY=(signed char)Ty;
  P.Hover=(unsigned char)Hover; P.Data[0]=87; /* battery byte of a frame without the ID flag */
  return P;
}
static HM_PEN IdPart(unsigned Part,unsigned char A,unsigned char B) {
  HM_PEN P=Pen(100,200,0,0,0,1); P.IdFrame=1; P.IdPart=(unsigned char)Part; P.Data[0]=A; P.Data[1]=B;
  return P;
}
static void TestPen(void) {
  HM_PEN_STATE S,N; HM_HID_PEN_REPORT R,Before; HM_PEN P;
  static const unsigned char Id[8]={0x67,0x45,0x23,0x01,0xef,0xcd,0xab,0x0a};
  unsigned I;
  memset(&S,0,sizeof(S));
  /* Hover, portrait: in range only, no pressure, battery byte kept. */
  P=Pen(7000,11200,900,-12,33,1);
  assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N));
  assert(R.ReportId==3 && R.Flags==HM_PEN_IN_RANGE && R.X==7000 && R.Y==11200 && R.Pressure==0);
  assert(R.TiltX==-1200 && R.TiltY==3300 && R.Serial==0 && R.Serial2==0);
  assert(N.InRange && !N.Tip && N.BatteryValid && N.Battery==87);
  S=N;
  /* Tip down with the barrel button; pressure clamps at 4095. */
  P=Pen(7010,11210,5000,0,0,0); P.Barrel=1;
  assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N));
  assert(R.Flags==(HM_PEN_IN_RANGE|HM_PEN_TIP|HM_PEN_BARREL) && R.Pressure==4095 && R.X==7010);
  S=N;
  P=Pen(7020,11220,300,0,0,0); P.Barrel2=1;
  assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N));
  assert(R.Flags==(HM_PEN_IN_RANGE|HM_PEN_TIP|HM_PEN_BARREL2) && R.Pressure==300 && R.X==7020 && R.Y==11220);
  S=N;
  /* Tip up: the first hover report repeats the last tip-down position. */
  P=Pen(7100,11300,300,0,0,1);
  assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N));
  assert(R.Flags==HM_PEN_IN_RANGE && R.X==7020 && R.Y==11220 && R.Pressure==0 && !N.Tip);
  S=N;
  assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N) && R.X==7100 && R.Y==11300);
  S=N;
  /* Pen ID: four parts, the last checks the hash. A 56-bit ID splits into
   * the two serial number fields. */
  for (I=0;I<4;I++) {
    P=IdPart(I,Id[I*2],Id[I*2+1]);
    assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N));
    assert(R.Flags==HM_PEN_IN_RANGE && R.X==100 && R.Y==200);
    S=N;
  }
  assert(R.Serial==0x01234567u && R.Serial2==0x00abcdefu && S.IdMatches==1 && !S.IdParts);
  assert(S.BatteryValid && S.Battery==87);
  /* A corrupt ID cycle keeps the reported ID. */
  for (I=0;I<4;I++) {
    P=IdPart(I,Id[I*2],(unsigned char)(Id[I*2+1]^(I==3)));
    assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N)); S=N;
  }
  assert(R.Serial==0x01234567u && R.Serial2==0x00abcdefu && S.IdMismatches==1);
  /* The last part alone does not complete an ID. */
  P=IdPart(3,0,0x03); assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N)); S=N;
  assert(S.IdMismatches==1 && S.IdMatches==1 && S.IdParts==0x08);
  /* An ID part number above 3 is ignored. */
  P=IdPart(9,1,2); assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N)); assert(N.IdParts==S.IdParts); S=N;
  /* Leaving range: one report at the last position with every bit clear,
   * still naming the pen; the ID is forgotten. Then nothing. */
  P=Pen(0xffff,0xffff,0,0,0,0); P.Present=0;
  assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N));
  assert(R.ReportId==3 && R.Flags==0 && R.X==100 && R.Y==200 && R.Pressure==0 && !R.TiltX && !R.TiltY);
  assert(!N.BatteryValid && !N.Battery);
  assert(R.Serial==0x01234567u && !N.InRange && !N.Tip && !N.Serial && !N.Serial2 && !N.IdParts);
  S=N; memset(&R,0xa5,sizeof(R)); Before=R;
  assert(!HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N) && !memcmp(&R,&Before,sizeof(R)));
  assert(!HmBuildPenReport(NULL,HmOrientationPortrait,&S,&R,&N));
  /* Leaving with the tip down (stop or fault) also clears the tip. */
  P=Pen(10,20,50,0,0,0); assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N)); S=N;
  assert(HmBuildPenReport(NULL,HmOrientationPortrait,&S,&R,&N) && R.Flags==0 && R.X==10 && R.Y==20 && !N.InRange);
  S=N;
  /* Orientation: axes like the fingers at ten times the resolution, tilt
   * swapped and negated with the axes; the stock in-range limit 14009/22409
   * clamps to the panel edge and tilt to +-60 degrees. */
  P=Pen(14009,22409,0,70,-70,1);
  assert(HmBuildPenReport(&P,HmOrientationPortrait,&S,&R,&N) && R.X==14000 && R.Y==22400 && R.TiltX==6000 && R.TiltY==-6000);
  P=Pen(1000,2000,0,10,-20,1);
  assert(HmBuildPenReport(&P,HmOrientationLandscapeXY,&S,&R,&N) && R.X==2000 && R.Y==1000 && R.TiltX==-2000 && R.TiltY==1000);
  assert(HmBuildPenReport(&P,HmOrientationLandscapeXYFlipY,&S,&R,&N) && R.X==2000 && R.Y==13000 && R.TiltX==-2000 && R.TiltY==-1000);
  assert(HmBuildPenReport(&P,HmOrientationLandscapeXYFlipX,&S,&R,&N) && R.X==20400 && R.Y==1000 && R.TiltX==2000 && R.TiltY==1000);
  assert(HmBuildPenReport(&P,HmOrientationLandscapeXYFlipXY,&S,&R,&N) && R.X==20400 && R.Y==13000 && R.TiltX==2000 && R.TiltY==-1000);
  { unsigned XMax,YMax;
    HmOrientationPenBounds(HmOrientationLandscapeXY,&XMax,&YMax); assert(XMax==22400 && YMax==14000);
    HmOrientationPenBounds(HmOrientationPortrait,&XMax,&YMax); assert(XMax==14000 && YMax==22400); }
  assert(!HmBuildPenReport(&P,(HM_ORIENTATION)5,&S,&R,&N));
  assert(!HmBuildPenReport(&P,HmOrientationPortrait,NULL,&R,&N));
}

int main(void) {
  HM_FRAME F={0}; HM_HID_REPORT R,Before; HM_HID_STATE State={0},Next={0},BeforeState;
  unsigned char Feature[2]={0},ShortFeature[1]={0xa5};
  F.Count=2; F.Contacts[0]=(HM_CONTACT){1400,2240,255,1};
  F.Contacts[7]=(HM_CONTACT){1,2,80,1};
  assert(HmBuildHidReport(&F,HmOrientationPortrait,&State,&R,&Next));
  assert(R.ReportId==1 && R.ContactCount==2 && Next.ActiveMask==0x81);
  assert(R.Contacts[0].ContactId==1 && R.Contacts[1].ContactId==8);
  assert(R.Contacts[0].Flags==3 && R.Contacts[0].X==1400 && R.Contacts[0].Y==2240 && R.Contacts[0].Pressure==255);
  assert(R.Contacts[1].Flags==3 && R.Contacts[1].X==1 && R.Contacts[1].Y==2 && R.Contacts[1].Pressure==80);
  assert(R.Contacts[2].Flags==0 && R.Contacts[9].Flags==0);
  State=Next;

  memset(&F,0,sizeof(F)); F.Count=1; F.Contacts[7]=(HM_CONTACT){2,3,20,1};
  assert(HmBuildHidReport(&F,HmOrientationPortrait,&State,&R,&Next));
  assert(R.ReportId==1 && R.ContactCount==2 && Next.ActiveMask==0x80);
  assert(R.Contacts[0].ContactId==1 && R.Contacts[0].Flags==0);
  assert(R.Contacts[0].X==1400 && R.Contacts[0].Y==2240 && R.Contacts[0].Pressure==0);
  assert(R.Contacts[1].ContactId==8 && R.Contacts[1].Flags==3);
  State=Next;

  memset(&F,0,sizeof(F));
  assert(HmBuildHidReport(&F,HmOrientationPortrait,&State,&R,&Next));
  assert(R.ContactCount==1 && Next.ActiveMask==0);
  assert(R.Contacts[0].ContactId==8 && R.Contacts[0].Flags==0);
  assert(R.Contacts[0].X==2 && R.Contacts[0].Y==3 && R.Contacts[0].Pressure==0);
  State=Next;
  assert(HmBuildHidReport(&F,HmOrientationPortrait,&State,&R,&Next) && R.ContactCount==0);

  memset(&R,0xA5,sizeof(R)); Before=R; BeforeState=State; Next=State;
  F.Count=1; F.Contacts[0]=(HM_CONTACT){1401,0,1,1};
  assert(!HmBuildHidReport(&F,HmOrientationPortrait,&State,&R,&Next));
  assert(memcmp(&R,&Before,sizeof(R))==0 && memcmp(&Next,&State,sizeof(State))==0);
  F.Contacts[0]=(HM_CONTACT){0,0,1,0};
  assert(!HmBuildHidReport(&F,HmOrientationPortrait,&State,&R,&Next));
  assert(memcmp(&R,&Before,sizeof(R))==0 && memcmp(&Next,&State,sizeof(State))==0);
  assert(!HmBuildHidReport(NULL,HmOrientationPortrait,&State,&R,&Next));
  assert(memcmp(&State,&BeforeState,sizeof(State))==0);
  assert(HmBuildMaxContactsFeature(Feature,sizeof(Feature)) && Feature[0]==2 && Feature[1]==10);
  assert(!HmBuildMaxContactsFeature(ShortFeature,sizeof(ShortFeature)) && ShortFeature[0]==0xa5);
  /* Landscape transforms map the raw portrait frame onto the 2240x1400 screen. */
  F.Count=1; F.Contacts[0]=(HM_CONTACT){1399,2239,9,1};
  assert(HmBuildHidReport(&F,HmOrientationLandscapeXY,&State,&R,&Next));
  assert(R.Contacts[0].X==2239 && R.Contacts[0].Y==1399);
  F.Contacts[0]=(HM_CONTACT){1400,2240,9,1};
  assert(HmBuildHidReport(&F,HmOrientationLandscapeXYFlipXY,&State,&R,&Next));
  assert(R.Contacts[0].X==0 && R.Contacts[0].Y==0);
  F.Contacts[0]=(HM_CONTACT){0,0,1,1};
  assert(HmBuildHidReport(&F,HmOrientationLandscapeXYFlipY,&State,&R,&Next));
  assert(R.Contacts[0].X==0 && R.Contacts[0].Y==1400);
  assert(!HmBuildHidReport(&F,(HM_ORIENTATION)5,&State,&R,&Next));
  TestPen();
  return 0;

}
