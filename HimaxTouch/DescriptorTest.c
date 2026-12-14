// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Host test: parse both HID report descriptors with a small item parser and
 * check that they describe exactly the reports the driver sends: the touch
 * screen (input report 1, feature report 2) and the pen (input report 3). */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <Library/HimaxCore.h>
#include "InputReport.h"
#include "ReportDescriptor.h"

static unsigned Checks;
#define CHECK(X) do { Checks++; if (!(X)) { \
  fprintf(stderr,"%s:%d: %s: check failed: %s\n",__FILE__,__LINE__,Current,#X); exit(1); } } while (0)
static const char *Current="";

#define MAX_FIELDS 256
#define MAX_USAGES 16
enum { MainInput=8, MainOutput=9, MainFeature=11 };
typedef struct {
  unsigned Kind,ReportId,BitOffset,Size,Count,Flags,Collection,Application;
  unsigned Usages[MAX_USAGES],UsageCount;
  long LogicalMin,LogicalMax,PhysicalMin,PhysicalMax;
  unsigned Unit; int UnitExponent;
} FIELD;
typedef struct {
  FIELD Fields[MAX_FIELDS]; unsigned FieldCount;
  unsigned Bits[3][256]; /* [input, output, feature][report id] */
  unsigned ApplicationCount,ApplicationUsages[4],LogicalCollections;
  int ReportIdsUsed;
} LAYOUT;
typedef struct {
  unsigned UsagePage,ReportId,Size,Count,Unit;
  long LogicalMin,LogicalMax,PhysicalMin,PhysicalMax; int UnitExponent;
} GLOBALS;

static long Signed(unsigned long V,unsigned Bytes) {
  if (Bytes==1) return (signed char)V;
  if (Bytes==2) return (short)V;
  if (Bytes==4) return (long)(int)V;
  return 0;
}
static int KindIndex(unsigned Kind) { return Kind==MainInput?0:Kind==MainOutput?1:2; }

/* Short items only (HID 1.11 6.2.2.2); a long item fails the parse. */
static void Parse(const unsigned char *D,unsigned Length,LAYOUT *L) {
  GLOBALS G,Stack[4]; unsigned Sp=0,I=0,Depth=0,Usages[MAX_USAGES],UsageCount=0;
  unsigned UsageMin=0,UsageMax=0,HaveRange=0,Path[8]={0},Application=0;
  memset(&G,0,sizeof(G)); memset(L,0,sizeof(*L));
  while (I<Length) {
    unsigned Prefix=D[I++],Bytes=Prefix&3U,Type=(Prefix>>2)&3U,Tag=Prefix>>4;
    unsigned long V=0; unsigned B;
    CHECK(Prefix!=0xFE);
    if (Bytes==3) Bytes=4;
    CHECK(I+Bytes<=Length);
    for (B=0;B<Bytes;B++) V|=(unsigned long)D[I+B]<<(8*B);
    I+=Bytes;
    if (Type==0) { /* main */
      if (Tag==MainInput || Tag==MainOutput || Tag==MainFeature) {
        FIELD *F; unsigned K,*Cursor;
        CHECK(L->FieldCount<MAX_FIELDS && G.Size && G.Count);
        CHECK(!L->ReportIdsUsed || G.ReportId);
        Cursor=&L->Bits[KindIndex(Tag)][G.ReportId];
        F=&L->Fields[L->FieldCount++]; memset(F,0,sizeof(*F));
        F->Kind=Tag; F->ReportId=G.ReportId; F->BitOffset=*Cursor;
        F->Size=G.Size; F->Count=G.Count; F->Flags=(unsigned)V; F->Collection=Path[Depth];
        F->Application=Application;
        F->LogicalMin=G.LogicalMin; F->LogicalMax=G.LogicalMax;
        F->PhysicalMin=G.PhysicalMin; F->PhysicalMax=G.PhysicalMax;
        F->Unit=G.Unit; F->UnitExponent=G.UnitExponent;
        if (HaveRange) {
          for (K=0;K<G.Count && K<MAX_USAGES;K++)
            F->Usages[F->UsageCount++]=UsageMin+K<=UsageMax?UsageMin+K:UsageMax;
        } else {
          for (K=0;K<UsageCount;K++) F->Usages[F->UsageCount++]=Usages[K];
        }
        *Cursor+=G.Size*G.Count;
      } else if (Tag==10) { /* collection */
        CHECK(Depth+1<8);
        if (V==1) {
          CHECK(Depth==0 && UsageCount==1 && L->ApplicationCount<4);
          L->ApplicationUsages[L->ApplicationCount++]=Usages[0]; Application=L->ApplicationCount;
        }
        else if (V==2) L->LogicalCollections++;
        { unsigned Parent=Path[Depth]; Depth++; Path[Depth]=V==2?L->LogicalCollections:Parent; }
      } else if (Tag==12) { CHECK(Depth>0); Depth--; }
      else CHECK(0);
      UsageCount=0; HaveRange=0;
    } else if (Type==1) { /* global */
      switch (Tag) {
      case 0: G.UsagePage=(unsigned)V; break;
      case 1: G.LogicalMin=Signed(V,Bytes); break;
      case 2: G.LogicalMax=G.LogicalMin<0?Signed(V,Bytes):(long)V; break;
      case 3: G.PhysicalMin=Signed(V,Bytes); break;
      case 4: G.PhysicalMax=G.PhysicalMin<0?Signed(V,Bytes):(long)V; break;
      case 5: G.UnitExponent=(int)(V&8U?(long)V-16:(long)V); break;
      case 6: G.Unit=(unsigned)V; break;
      case 7: G.Size=(unsigned)V; break;
      case 8: CHECK(V && V<256); G.ReportId=(unsigned)V; L->ReportIdsUsed=1; break;
      case 9: G.Count=(unsigned)V; break;
      case 10: CHECK(Sp<4); Stack[Sp++]=G; break;
      case 11: CHECK(Sp>0); G=Stack[--Sp]; break;
      default: CHECK(0);
      }
    } else if (Type==2) { /* local */
      unsigned Usage=Bytes==4?(unsigned)V:(G.UsagePage<<16)|(unsigned)V;
      if (Tag==0) { CHECK(UsageCount<MAX_USAGES); Usages[UsageCount++]=Usage; }
      else if (Tag==1) { UsageMin=Usage; HaveRange=1; }
      else if (Tag==2) { UsageMax=Usage; HaveRange=1; }
      else CHECK(0);
    } else CHECK(0);
  }
  CHECK(Depth==0);
}

/* The field of report ReportId carrying Usage in logical collection
 * Collection (0: outside the finger collections). */
static const FIELD *Find(const LAYOUT *L,unsigned Kind,unsigned ReportId,unsigned Usage,
                         unsigned Collection,unsigned *Bit) {
  unsigned I,K;
  for (I=0;I<L->FieldCount;I++) {
    const FIELD *F=&L->Fields[I];
    if (F->Kind!=Kind || F->ReportId!=ReportId || F->Collection!=Collection || (F->Flags&1U)) continue;
    for (K=0;K<F->UsageCount;K++) if (F->Usages[K]==Usage) {
      *Bit=F->BitOffset+F->Size*(K<F->Count?K:F->Count-1); return F;
    }
  }
  return NULL;
}
static unsigned long Extract(const unsigned char *Report,unsigned Bit,unsigned Size) {
  unsigned long V=0; unsigned I;
  for (I=0;I<Size;I++) {
    unsigned P=Bit+I;
    V|=(unsigned long)((Report[P/8]>>(P%8))&1U)<<I;
  }
  return V;
}

#define USAGE(P,U) (((unsigned)(P)<<16)|(unsigned)(U))
#define DIG(U) USAGE(0x0D,U)
#define GD(U) USAGE(0x01,U)
#define BITS(Member) ((unsigned)offsetof(HM_HID_REPORT,Member)*8U)
#define CONTACT_BITS(I,Member) (BITS(Contacts)+(unsigned)((I)*sizeof(HM_HID_CONTACT)+offsetof(HM_HID_CONTACT,Member))*8U)
#define PEN_BITS(Member) ((unsigned)offsetof(HM_HID_PEN_REPORT,Member)*8U)

typedef struct {
  const FIELD *Count,*Scan,*Id[HM_MAX_CONTACTS],*Tip[HM_MAX_CONTACTS],*Range[HM_MAX_CONTACTS];
  const FIELD *X[HM_MAX_CONTACTS],*Y[HM_MAX_CONTACTS],*Pressure[HM_MAX_CONTACTS];
  unsigned CountBit,ScanBit,IdBit[HM_MAX_CONTACTS],TipBit[HM_MAX_CONTACTS],RangeBit[HM_MAX_CONTACTS];
  unsigned XBit[HM_MAX_CONTACTS],YBit[HM_MAX_CONTACTS],PressureBit[HM_MAX_CONTACTS];
} TOUCH;
typedef struct {
  const FIELD *Tip,*Barrel,*Barrel2,*Range,*X,*Y,*Pressure,*TiltX,*TiltY,*Serial,*Serial2;
  unsigned TipBit,BarrelBit,Barrel2Bit,RangeBit,XBit,YBit,PressureBit,TiltXBit,TiltYBit,SerialBit,Serial2Bit;
} PEN;

/* Pen input report 3 is HM_HID_PEN_REPORT inside the Pen application
 * collection: the mandatory pen usages, the optional ones the controller
 * provides, nothing else; X/Y over the touch screen's physical size. */
static void PenLayout(const LAYOUT *L,HM_ORIENTATION Orientation,PEN *P) {
  static const unsigned Allowed[]={DIG(0x42),DIG(0x44),DIG(0x5a),DIG(0x32),GD(0x30),GD(0x31),
                                   DIG(0x30),DIG(0x3d),DIG(0x3e),DIG(0x5b),DIG(0x6e)};
  unsigned I,K,A,XMax,YMax,Covered[sizeof(HM_HID_PEN_REPORT)*8]={0};
  CHECK(sizeof(HM_HID_PEN_REPORT)==20 && HM_PEN_REPORT_ID==3);
  CHECK(L->Bits[0][3]%8==0 && 1+L->Bits[0][3]/8==sizeof(HM_HID_PEN_REPORT));
  for (I=0;I<L->FieldCount;I++) {
    const FIELD *G=&L->Fields[I];
    unsigned B;
    if (G->ReportId!=3) continue;
    CHECK(G->Kind==MainInput && G->Application==2 && G->Collection==0);
    for (K=0;K<G->UsageCount;K++) {
      for (A=0;A<sizeof(Allowed)/sizeof(Allowed[0]) && Allowed[A]!=G->Usages[K];A++) {}
      CHECK(A<sizeof(Allowed)/sizeof(Allowed[0]));
    }
    for (B=0;B<G->Size*G->Count;B++) { CHECK(G->BitOffset+B+8<sizeof(Covered)/sizeof(Covered[0])); Covered[G->BitOffset+B+8]++; }
  }
  for (I=8;I<sizeof(Covered)/sizeof(Covered[0]);I++) CHECK(Covered[I]==1);
  P->Tip=Find(L,MainInput,3,DIG(0x42),0,&P->TipBit);
  P->Barrel=Find(L,MainInput,3,DIG(0x44),0,&P->BarrelBit);
  P->Barrel2=Find(L,MainInput,3,DIG(0x5a),0,&P->Barrel2Bit);
  P->Range=Find(L,MainInput,3,DIG(0x32),0,&P->RangeBit);
  P->X=Find(L,MainInput,3,GD(0x30),0,&P->XBit);
  P->Y=Find(L,MainInput,3,GD(0x31),0,&P->YBit);
  P->Pressure=Find(L,MainInput,3,DIG(0x30),0,&P->PressureBit);
  P->TiltX=Find(L,MainInput,3,DIG(0x3d),0,&P->TiltXBit);
  P->TiltY=Find(L,MainInput,3,DIG(0x3e),0,&P->TiltYBit);
  P->Serial=Find(L,MainInput,3,DIG(0x5b),0,&P->SerialBit);
  P->Serial2=Find(L,MainInput,3,DIG(0x6e),0,&P->Serial2Bit);
  /* Flag bits in the order of the HM_PEN_* masks. */
  CHECK(P->Tip && P->TipBit+8==PEN_BITS(Flags) && HM_PEN_TIP==1 && P->Tip->Size==1);
  CHECK(P->Barrel && P->BarrelBit+8==PEN_BITS(Flags)+1 && HM_PEN_BARREL==2 && P->Barrel->Size==1);
  CHECK(P->Barrel2 && P->Barrel2Bit+8==PEN_BITS(Flags)+2 && HM_PEN_BARREL2==4 && P->Barrel2->Size==1);
  CHECK(P->Range && P->RangeBit+8==PEN_BITS(Flags)+3 && HM_PEN_IN_RANGE==8 && P->Range->Size==1);
  CHECK(P->X && P->XBit+8==PEN_BITS(X) && P->X->Size==16);
  CHECK(P->Y && P->YBit+8==PEN_BITS(Y) && P->Y->Size==16);
  CHECK(P->Pressure && P->PressureBit+8==PEN_BITS(Pressure) && P->Pressure->Size==16);
  CHECK(P->TiltX && P->TiltXBit+8==PEN_BITS(TiltX) && P->TiltX->Size==16);
  CHECK(P->TiltY && P->TiltYBit+8==PEN_BITS(TiltY) && P->TiltY->Size==16);
  CHECK(P->Serial && P->SerialBit+8==PEN_BITS(Serial) && P->Serial->Size==32);
  CHECK(P->Serial2 && P->Serial2Bit+8==PEN_BITS(Serial2) && P->Serial2->Size==32);
  /* X/Y: absolute with the null state, logical range ten times the finger
   * screen, physical size and unit identical to the finger fields. */
  HmOrientationPenBounds(Orientation,&XMax,&YMax);
  CHECK(XMax==10U*(Orientation==HmOrientationPortrait?HM_RAW_X_MAX:HM_RAW_Y_MAX));
  CHECK(YMax==10U*(Orientation==HmOrientationPortrait?HM_RAW_Y_MAX:HM_RAW_X_MAX));
  CHECK((P->X->Flags&0x42U)==0x42U && (P->Y->Flags&0x42U)==0x42U);
  CHECK(P->X->LogicalMin==0 && P->X->LogicalMax==(long)XMax && P->Y->LogicalMin==0 && P->Y->LogicalMax==(long)YMax);
  CHECK(P->X->Unit==0x11 && P->X->UnitExponent==-2 && P->Y->Unit==0x11 && P->Y->UnitExponent==-2);
  CHECK(P->X->PhysicalMin==0 && P->X->PhysicalMax==(Orientation==HmOrientationPortrait?1885:3016));
  CHECK(P->Y->PhysicalMin==0 && P->Y->PhysicalMax==(Orientation==HmOrientationPortrait?3016:1885));
  /* At least 150 logical units per inch on both axes. */
  CHECK(P->X->LogicalMax*254L>=150L*P->X->PhysicalMax && P->Y->LogicalMax*254L>=150L*P->Y->PhysicalMax);
  CHECK(P->Pressure->Unit==0 && P->Pressure->UnitExponent==0 && P->Pressure->LogicalMin==0 &&
        P->Pressure->LogicalMax==HM_PEN_PRESSURE_MAX && P->Pressure->PhysicalMax==0);
  /* Tilt: degrees (English rotation), two decimals, the controller's range. */
  CHECK(P->TiltX->Unit==0x14 && P->TiltX->UnitExponent==-2 && P->TiltY->Unit==0x14 && P->TiltY->UnitExponent==-2);
  CHECK(P->TiltX->LogicalMin==-100L*HM_PEN_TILT_MAX && P->TiltX->LogicalMax==100L*HM_PEN_TILT_MAX);
  CHECK(P->TiltY->LogicalMin==-100L*HM_PEN_TILT_MAX && P->TiltY->LogicalMax==100L*HM_PEN_TILT_MAX);
  CHECK(P->TiltX->PhysicalMin==P->TiltX->LogicalMin && P->TiltX->PhysicalMax==P->TiltX->LogicalMax);
  CHECK(P->TiltY->PhysicalMin==P->TiltY->LogicalMin && P->TiltY->PhysicalMax==P->TiltY->LogicalMax);
  CHECK(P->Serial->Unit==0 && P->Serial->LogicalMin==-2147483647L-1 && P->Serial->LogicalMax==2147483647L);
  CHECK(P->Serial2->Unit==0 && P->Serial2->LogicalMin==-2147483647L-1 && P->Serial2->LogicalMax==2147483647L);
}

static void Layout(const unsigned char *D,unsigned Length,HM_ORIENTATION Orientation,LAYOUT *L,TOUCH *T) {
  unsigned I,Bit,XMax,YMax,Covered[sizeof(HM_HID_REPORT)*8]={0};
  const FIELD *F;
  Parse(D,Length,L);
  /* Touch Screen application (input report 1, feature report 2), then the
   * Pen application (input report 3). */
  CHECK(L->ApplicationCount==2 && L->ApplicationUsages[0]==DIG(0x04) && L->ApplicationUsages[1]==DIG(0x02));
  CHECK(L->LogicalCollections==HM_MAX_CONTACTS && L->ReportIdsUsed);
  /* Input report 1 is HM_HID_REPORT: 74 bytes with its ID; feature report 2
   * carries one byte after its ID. */
  CHECK(L->Bits[0][1]%8==0 && 1+L->Bits[0][1]/8==sizeof(HM_HID_REPORT) && sizeof(HM_HID_REPORT)==74);
  CHECK(L->Bits[2][2]==8);
  for (I=0;I<256;I++) {
    CHECK(L->Bits[1][I]==0);
    if (I!=1 && I!=3) CHECK(L->Bits[0][I]==0);
    if (I!=2) CHECK(L->Bits[2][I]==0);
  }
  /* Every touch input field is in report 1, every feature field in report 2;
   * report 3 belongs to the pen collection (PenLayout). */
  for (I=0;I<L->FieldCount;I++) {
    const FIELD *G=&L->Fields[I];
    unsigned B;
    if (G->ReportId==3) continue;
    CHECK(G->Application==1);
    CHECK(G->Kind==MainInput?G->ReportId==1:G->Kind==MainFeature&&G->ReportId==2);
    if (G->Kind!=MainInput) continue;
    /* The report ID byte precedes the fields; mark the bits each field covers. */
    for (B=0;B<G->Size*G->Count;B++) { CHECK(G->BitOffset+B+8<sizeof(Covered)/sizeof(Covered[0])); Covered[G->BitOffset+B+8]++; }
  }
  for (I=8;I<sizeof(Covered)/sizeof(Covered[0]);I++) CHECK(Covered[I]==1);
  /* Feature report 2: Contact Count Maximum, one byte, holds HM_MAX_CONTACTS. */
  F=Find(L,MainFeature,2,DIG(0x55),0,&Bit);
  CHECK(F && Bit==0 && F->Size==8 && F->Count==1 && F->LogicalMin==0 && F->LogicalMax>=HM_MAX_CONTACTS);
  {
    unsigned char Feature[2]={0};
    CHECK(HmBuildMaxContactsFeature(Feature,sizeof(Feature)));
    CHECK(Feature[0]==2 && Extract(Feature+1,Bit,F->Size)==HM_MAX_CONTACTS);
  }
  /* Input report 1, positions taken from HM_HID_REPORT. Parsed offsets exclude
   * the report ID byte, which offsetof includes. */
  T->Count=Find(L,MainInput,1,DIG(0x54),0,&T->CountBit);
  CHECK(T->Count && T->CountBit+8==BITS(ContactCount) && T->Count->Size==8);
  CHECK(T->Count->LogicalMin==0 && T->Count->LogicalMax>=HM_MAX_CONTACTS);
  T->Scan=Find(L,MainInput,1,DIG(0x56),0,&T->ScanBit);
  CHECK(T->Scan && T->ScanBit+8==BITS(ScanTime) && T->Scan->Size==16);
  /* Scan Time in 100 us: unit seconds (0x1001), exponent -4. */
  CHECK(T->Scan->Unit==0x1001 && T->Scan->UnitExponent==-4 && T->Scan->LogicalMax==0xffff);
  HmOrientationScreenBounds(Orientation,&XMax,&YMax);
  for (I=0;I<HM_MAX_CONTACTS;I++) {
    unsigned C=I+1;
    T->Id[I]=Find(L,MainInput,1,DIG(0x51),C,&T->IdBit[I]);
    T->Tip[I]=Find(L,MainInput,1,DIG(0x42),C,&T->TipBit[I]);
    T->Range[I]=Find(L,MainInput,1,DIG(0x32),C,&T->RangeBit[I]);
    T->X[I]=Find(L,MainInput,1,GD(0x30),C,&T->XBit[I]);
    T->Y[I]=Find(L,MainInput,1,GD(0x31),C,&T->YBit[I]);
    T->Pressure[I]=Find(L,MainInput,1,DIG(0x30),C,&T->PressureBit[I]);
    CHECK(T->Id[I] && T->IdBit[I]+8==CONTACT_BITS(I,ContactId) && T->Id[I]->Size==8);
    CHECK(T->Id[I]->LogicalMax>=HM_MAX_CONTACTS);
    CHECK(T->Tip[I] && T->TipBit[I]+8==CONTACT_BITS(I,Flags) && T->Tip[I]->Size==1);
    CHECK(T->Range[I] && T->RangeBit[I]+8==CONTACT_BITS(I,Flags)+1 && T->Range[I]->Size==1);
    CHECK(T->X[I] && T->XBit[I]+8==CONTACT_BITS(I,X) && T->X[I]->Size==16);
    CHECK(T->Y[I] && T->YBit[I]+8==CONTACT_BITS(I,Y) && T->Y[I]->Size==16);
    CHECK(T->Pressure[I] && T->PressureBit[I]+8==CONTACT_BITS(I,Pressure) && T->Pressure[I]->Size==8);
    /* Logical range is the screen the builder maps to; physical size in
     * 0.1 mm (cm, exponent -2) of the 301.6 x 188.5 mm panel. */
    CHECK(T->X[I]->LogicalMin==0 && T->X[I]->LogicalMax==(long)XMax);
    CHECK(T->Y[I]->LogicalMin==0 && T->Y[I]->LogicalMax==(long)YMax);
    CHECK(T->X[I]->Unit==0x11 && T->X[I]->UnitExponent==-2 && T->Y[I]->Unit==0x11 && T->Y[I]->UnitExponent==-2);
    CHECK(T->X[I]->PhysicalMax==(Orientation==HmOrientationPortrait?1885:3016));
    CHECK(T->Y[I]->PhysicalMax==(Orientation==HmOrientationPortrait?3016:1885));
    CHECK(T->Pressure[I]->Unit==0 && T->Pressure[I]->LogicalMax==255);
  }
}

static void Expect(HM_ORIENTATION O,const HM_CONTACT *C,unsigned *X,unsigned *Y) {
  switch (O) {
  case HmOrientationPortrait: *X=C->X; *Y=C->Y; break;
  case HmOrientationLandscapeXY: *X=C->Y; *Y=C->X; break;
  case HmOrientationLandscapeXYFlipY: *X=C->Y; *Y=HM_RAW_X_MAX-C->X; break;
  case HmOrientationLandscapeXYFlipX: *X=HM_RAW_Y_MAX-C->Y; *Y=C->X; break;
  default: *X=HM_RAW_Y_MAX-C->Y; *Y=HM_RAW_X_MAX-C->X; break;
  }
}

/* Reports built by HmBuildHidReport read back, through the parsed layout, as
 * the contacts of the frames that produced them. */
static void RoundTrip(const TOUCH *T,HM_ORIENTATION O) {
  HM_HID_STATE State={0},Next; HM_HID_REPORT R; HM_FRAME F; unsigned Step,I,Seen;
  for (Step=0;Step<40;Step++) {
    unsigned Active=0,Lifted=0,ExpectedCount;
    const unsigned char *B=(const unsigned char *)&R;
    memset(&F,0,sizeof(F));
    for (I=0;I<HM_MAX_CONTACTS;I++) {
      HM_CONTACT *C=&F.Contacts[I];
      C->Active=(unsigned char)(Step<30 && ((Step*7+I*3)%5)<3);
      if (Step%10==9) C->Active=0;
      if (!C->Active) continue;
      C->X=(unsigned short)((Step*131+I*97)%(HM_RAW_X_MAX+1));
      C->Y=(unsigned short)((Step*211+I*53)%(HM_RAW_Y_MAX+1));
      if (Step==3 && I==0) { C->X=HM_RAW_X_MAX; C->Y=HM_RAW_Y_MAX; }
      if (Step==4 && I==1) { C->X=0; C->Y=0; }
      C->Pressure=(unsigned char)(Step*13+I);
      F.Count++;
    }
    for (I=0;I<HM_MAX_CONTACTS;I++) {
      if (F.Contacts[I].Active) Active++;
      else if (State.ActiveMask&(1u<<I)) Lifted++;
    }
    CHECK(HmBuildHidReport(&F,O,&State,&R,&Next));
    ExpectedCount=Active+Lifted;
    CHECK(B[0]==1 && Extract(B+1,T->CountBit,8)==ExpectedCount);
    Seen=0;
    for (I=0;I<ExpectedCount;I++) {
      unsigned Id=(unsigned)Extract(B+1,T->IdBit[I],8),Tip=(unsigned)Extract(B+1,T->TipBit[I],1);
      unsigned Range=(unsigned)Extract(B+1,T->RangeBit[I],1),Slot,X,Y;
      CHECK(Id>=1 && Id<=HM_MAX_CONTACTS && !(Seen&(1u<<(Id-1)))); Seen|=1u<<(Id-1);
      Slot=Id-1;
      if (F.Contacts[Slot].Active) {
        Expect(O,&F.Contacts[Slot],&X,&Y);
        CHECK(Tip==1 && Range==1);
        CHECK(Extract(B+1,T->PressureBit[I],8)==F.Contacts[Slot].Pressure);
      } else {
        /* A lift repeats the last reported position with tip and range clear. */
        CHECK(State.ActiveMask&(1u<<Slot));
        X=State.Last[Slot].X; Y=State.Last[Slot].Y;
        CHECK(Tip==0 && Range==0 && Extract(B+1,T->PressureBit[I],8)==0);
      }
      CHECK(Extract(B+1,T->XBit[I],16)==X && Extract(B+1,T->YBit[I],16)==Y);
      CHECK((long)X<=T->X[I]->LogicalMax && (long)Y<=T->Y[I]->LogicalMax);
    }
    State=Next;
  }
}

static void ExpectPen(HM_ORIENTATION O,const HM_PEN *S,unsigned *X,unsigned *Y,long *Tx,long *Ty) {
  unsigned Rx=S->X>10U*HM_RAW_X_MAX?10U*HM_RAW_X_MAX:S->X,Ry=S->Y>10U*HM_RAW_Y_MAX?10U*HM_RAW_Y_MAX:S->Y;
  long A=S->TiltX,B=S->TiltY;
  A=A>60?60:A<-60?-60:A; B=B>60?60:B<-60?-60:B;
  switch (O) {
  case HmOrientationPortrait: *X=Rx; *Y=Ry; *Tx=A; *Ty=B; break;
  case HmOrientationLandscapeXY: *X=Ry; *Y=Rx; *Tx=B; *Ty=A; break;
  case HmOrientationLandscapeXYFlipY: *X=Ry; *Y=10U*HM_RAW_X_MAX-Rx; *Tx=B; *Ty=-A; break;
  case HmOrientationLandscapeXYFlipX: *X=10U*HM_RAW_Y_MAX-Ry; *Y=Rx; *Tx=-B; *Ty=A; break;
  default: *X=10U*HM_RAW_Y_MAX-Ry; *Y=10U*HM_RAW_X_MAX-Rx; *Tx=-B; *Ty=-A; break;
  }
  *Tx*=100; *Ty*=100;
}

/* Pen reports read back through the parsed layout: hover, tip down, lift
 * (last tip position), buttons, tilt clamps, pen leaving range (one report
 * at the last position, then none). */
static void PenRoundTrip(const PEN *P,HM_ORIENTATION O) {
  HM_PEN_STATE State,Next; HM_HID_PEN_REPORT R; HM_PEN S; unsigned Step;
  memset(&State,0,sizeof(State));
  for (Step=0;Step<64;Step++) {
    const unsigned char *B=(const unsigned char *)&R; unsigned X,Y; long Tx,Ty;
    int Built,Gone=(Step%16)>=13;
    memset(&S,0,sizeof(S));
    S.Present=(unsigned char)!Gone;
    S.X=(unsigned short)((Step*1931)%14010U); S.Y=(unsigned short)((Step*3371)%22410U);
    if (Step==5) { S.X=14009; S.Y=22409; }
    if (Step==6) { S.X=0; S.Y=0; }
    S.Pressure=(unsigned short)(Step*397%5000U);
    S.TiltX=(signed char)((int)(Step*37%141U)-70); S.TiltY=(signed char)(70-(int)(Step*53%141U));
    S.Hover=(unsigned char)((Step%4)==0);
    S.Barrel=(unsigned char)((Step%3)==1); S.Barrel2=(unsigned char)((Step%5)==2);
    S.Data[0]=(unsigned char)Step;
    memset(&R,0xa5,sizeof(R));
    Built=HmBuildPenReport(&S,O,&State,&R,&Next);
    if (Gone) {
      CHECK(Built==State.InRange);
      if (Built) {
        CHECK(B[0]==3 && Extract(B+1,P->RangeBit,1)==0 && Extract(B+1,P->TipBit,1)==0);
        CHECK(Extract(B+1,P->BarrelBit,1)==0 && Extract(B+1,P->Barrel2Bit,1)==0);
        CHECK(Extract(B+1,P->XBit,16)==State.X && Extract(B+1,P->YBit,16)==State.Y);
        CHECK(Extract(B+1,P->PressureBit,16)==0 && Extract(B+1,P->TiltXBit,16)==0 && Extract(B+1,P->TiltYBit,16)==0);
      }
      CHECK(!Next.InRange && !Next.Tip);
      State=Next; continue;
    }
    CHECK(Built && B[0]==3);
    ExpectPen(O,&S,&X,&Y,&Tx,&Ty);
    if (State.InRange && State.Tip && S.Hover) { X=State.X; Y=State.Y; }
    CHECK(Extract(B+1,P->RangeBit,1)==1 && Extract(B+1,P->TipBit,1)==(unsigned)!S.Hover);
    CHECK(Extract(B+1,P->BarrelBit,1)==S.Barrel && Extract(B+1,P->Barrel2Bit,1)==S.Barrel2);
    CHECK(Extract(B+1,P->XBit,16)==X && Extract(B+1,P->YBit,16)==Y);
    CHECK((long)X<=P->X->LogicalMax && (long)Y<=P->Y->LogicalMax);
    CHECK(Extract(B+1,P->PressureBit,16)==(S.Hover?0U:(S.Pressure>4095U?4095U:S.Pressure)));
    CHECK((long)(short)Extract(B+1,P->TiltXBit,16)==Tx && (long)(short)Extract(B+1,P->TiltYBit,16)==Ty);
    CHECK(Tx>=P->TiltX->LogicalMin && Tx<=P->TiltX->LogicalMax && Ty>=P->TiltY->LogicalMin && Ty<=P->TiltY->LogicalMax);
    CHECK(Extract(B+1,P->SerialBit,32)==0 && Extract(B+1,P->Serial2Bit,32)==0);
    CHECK(Next.InRange && Next.X==X && Next.Y==Y && Next.BatteryValid && Next.Battery==Step);
    State=Next;
  }
  /* Out of range while already out of range: no report. */
  memset(&S,0,sizeof(S)); memset(&State,0,sizeof(State));
  CHECK(!HmBuildPenReport(&S,O,&State,&R,&Next) && !HmBuildPenReport(NULL,O,&State,&R,&Next));
}

static void Descriptor(const char *Name,const unsigned char *D,unsigned Length,HM_ORIENTATION O) {
  LAYOUT *L=calloc(1,sizeof(LAYOUT)); TOUCH T; PEN P;
  CHECK(L);
  Current=Name; memset(&T,0,sizeof(T)); memset(&P,0,sizeof(P));
  Layout(D,Length,O,L,&T);
  PenLayout(L,O,&P);
  RoundTrip(&T,O);
  PenRoundTrip(&P,O);
  free(L);
}

int main(void) {
  HM_ORIENTATION O;
  Descriptor("portrait descriptor",HmReportDescriptorPortrait,sizeof(HmReportDescriptorPortrait),HmOrientationPortrait);
  for (O=HmOrientationLandscapeXY;O<=HmOrientationLandscapeXYFlipXY;O++)
    Descriptor("landscape descriptor",HmReportDescriptorLandscape,sizeof(HmReportDescriptorLandscape),O);
  printf("HID report descriptors: %u checks passed (Touch Screen collection, input report 1 = HM_HID_REPORT, feature report 2, Pen collection, input report 3 = HM_HID_PEN_REPORT, round trips)\n",Checks);
  return 0;
}
