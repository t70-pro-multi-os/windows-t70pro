// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <Library/HimaxCore.h>
#include "InputReport.h"

int HmOrientationValid(HM_ORIENTATION Orientation) {
  return Orientation>=HmOrientationPortrait &&
         Orientation<=HmOrientationLandscapeXYFlipXY;
}

void HmOrientationScreenBounds(HM_ORIENTATION Orientation,
                               unsigned *XMax,unsigned *YMax) {
  if (Orientation==HmOrientationPortrait) {
    *XMax=HM_RAW_X_MAX; *YMax=HM_RAW_Y_MAX;
  } else {
    *XMax=HM_SCREEN_X_MAX; *YMax=HM_SCREEN_Y_MAX;
  }
}

static void HmOrientPoint(HM_ORIENTATION Orientation,const HM_CONTACT *Contact,
                          unsigned *X,unsigned *Y) {
  switch (Orientation) {
  case HmOrientationPortrait: *X=Contact->X; *Y=Contact->Y; return;
  case HmOrientationLandscapeXYFlipY: *X=Contact->Y; *Y=HM_RAW_X_MAX-Contact->X; return;
  case HmOrientationLandscapeXYFlipX: *X=HM_RAW_Y_MAX-Contact->Y; *Y=Contact->X; return;
  case HmOrientationLandscapeXYFlipXY:
    *X=HM_RAW_Y_MAX-Contact->Y; *Y=HM_RAW_X_MAX-Contact->X; return;
  default: *X=Contact->Y; *Y=Contact->X; return;
  }
}

int HmBuildHidReport(const HM_FRAME *Frame,HM_ORIENTATION Orientation,
                     const HM_HID_STATE *Previous,
                     HM_HID_REPORT *Report,HM_HID_STATE *Next) {
  HM_HID_REPORT R={0}; HM_HID_STATE N; unsigned I,Active=0,Reported=0;
  unsigned XMax,YMax;
  if (!Frame || !Previous || !Report || !Next || Frame->Count>HM_MAX_CONTACTS ||
      !HmOrientationValid(Orientation) ||
      (Previous->ActiveMask&~((1u<<HM_MAX_CONTACTS)-1u))) return 0;
  HmOrientationScreenBounds(Orientation,&XMax,&YMax);
  N=*Previous; N.ActiveMask=0; R.ReportId=1;
  for (I=0;I<HM_MAX_CONTACTS;I++) {
    const HM_CONTACT *C=&Frame->Contacts[I];
    const HM_HID_CONTACT *Old=&Previous->Last[I];
    int WasActive=(Previous->ActiveMask&(1u<<I))!=0;
    if (WasActive && (Old->ContactId!=I+1 || Old->Flags!=3 ||
                      Old->X>XMax || Old->Y>YMax)) return 0;
    if (C->Active) {
      HM_HID_CONTACT *H;
      unsigned X,Y;
      if (C->X>HM_RAW_X_MAX || C->Y>HM_RAW_Y_MAX || Reported>=HM_MAX_CONTACTS)
        return 0;
      HmOrientPoint(Orientation,C,&X,&Y);
      H=&R.Contacts[Reported++]; H->ContactId=(unsigned char)(I+1); H->Flags=3;
      H->X=(unsigned short)X; H->Y=(unsigned short)Y; H->Pressure=C->Pressure;
      N.Last[I]=*H; N.ActiveMask|=(unsigned short)(1u<<I); Active++;
    } else if (WasActive) {
      HM_HID_CONTACT *H=&R.Contacts[Reported++];
      H->ContactId=(unsigned char)(I+1); H->Flags=0;
      H->X=Old->X; H->Y=Old->Y; H->Pressure=0;
      N.Last[I]=*H;
    }
  }
  if (Active!=Frame->Count) return 0;
  R.ContactCount=(unsigned char)Reported;
  *Report=R; *Next=N; return 1;
}

void HmOrientationPenBounds(HM_ORIENTATION Orientation,
                            unsigned *XMax,unsigned *YMax) {
  HmOrientationScreenBounds(Orientation,XMax,YMax);
  *XMax*=HM_PEN_RATIO; *YMax*=HM_PEN_RATIO;
}

static short HmPenTilt(int Degrees) {
  if (Degrees>HM_PEN_TILT_MAX) Degrees=HM_PEN_TILT_MAX;
  if (Degrees<-HM_PEN_TILT_MAX) Degrees=-HM_PEN_TILT_MAX;
  return (short)(Degrees*100);
}

/* The pen frame is the finger frame at ten times the resolution; the stock
 * range check admits up to (max+1)*10-1, clamped here to the panel edge.
 * Tilt follows the axes: a swapped axis takes the other tilt, a flipped axis
 * negates it. */
static void HmOrientPen(HM_ORIENTATION Orientation,const HM_PEN *Pen,
                        unsigned *X,unsigned *Y,int *TiltX,int *TiltY) {
  unsigned RawX=Pen->X>HM_PEN_RAW_X_MAX?HM_PEN_RAW_X_MAX:Pen->X;
  unsigned RawY=Pen->Y>HM_PEN_RAW_Y_MAX?HM_PEN_RAW_Y_MAX:Pen->Y;
  int Tx=Pen->TiltX,Ty=Pen->TiltY;
  switch (Orientation) {
  case HmOrientationPortrait: *X=RawX; *Y=RawY; *TiltX=Tx; *TiltY=Ty; return;
  case HmOrientationLandscapeXYFlipY:
    *X=RawY; *Y=HM_PEN_RAW_X_MAX-RawX; *TiltX=Ty; *TiltY=-Tx; return;
  case HmOrientationLandscapeXYFlipX:
    *X=HM_PEN_RAW_Y_MAX-RawY; *Y=RawX; *TiltX=-Ty; *TiltY=Tx; return;
  case HmOrientationLandscapeXYFlipXY:
    *X=HM_PEN_RAW_Y_MAX-RawY; *Y=HM_PEN_RAW_X_MAX-RawX; *TiltX=-Ty; *TiltY=-Tx; return;
  default: *X=RawY; *Y=RawX; *TiltX=Ty; *TiltY=Tx; return;
  }
}

/* Stock keeps the battery byte from frames without the ID flag and collects
 * the four ID parts, checking the hash when the last part arrives. */
static void HmPenIdentity(const HM_PEN *Pen,HM_PEN_STATE *N) {
  unsigned long long Id;
  if (!Pen->IdFrame) { N->Battery=Pen->Data[0]; N->BatteryValid=1; return; }
  if (Pen->IdPart>3) return;
  N->Id[Pen->IdPart*2]=Pen->Data[0]; N->Id[Pen->IdPart*2+1]=Pen->Data[1];
  N->IdParts|=(unsigned char)(1u<<Pen->IdPart);
  if (Pen->IdPart!=3 || N->IdParts!=0x0f) return;
  N->IdParts=0;
  /* A failed check keeps the identity already reported for this pen. */
  if (HmPenIdCheck(N->Id,&Id)) {
    N->Serial=(unsigned int)Id; N->Serial2=(unsigned int)(Id>>32); N->IdMatches++;
  } else N->IdMismatches++;
}

int HmBuildPenReport(const HM_PEN *Sample,HM_ORIENTATION Orientation,
                     const HM_PEN_STATE *Previous,
                     HM_HID_PEN_REPORT *Report,HM_PEN_STATE *Next) {
  HM_HID_PEN_REPORT R={0}; HM_PEN_STATE N;
  unsigned X,Y; int TiltX,TiltY;
  if (!Previous || !Report || !Next || !HmOrientationValid(Orientation)) return 0;
  N=*Previous; R.ReportId=HM_PEN_REPORT_ID;
  if (!Sample || !Sample->Present) {
    /* Out of range: one report at the last position, then nothing. A new
     * pen starts with an unknown ID. */
    if (!Previous->InRange) { *Next=N; return 0; }
    R.X=Previous->X; R.Y=Previous->Y;
    R.Serial=Previous->Serial; R.Serial2=Previous->Serial2;
    N.InRange=0; N.Tip=0; N.IdParts=0; N.Serial=N.Serial2=0;
    N.BatteryValid=0; N.Battery=0;
    *Report=R; *Next=N; return 1;
  }
  HmPenIdentity(Sample,&N);
  HmOrientPen(Orientation,Sample,&X,&Y,&TiltX,&TiltY);
  N.InRange=1; N.Tip=(unsigned char)!Sample->Hover;
  R.Flags=HM_PEN_IN_RANGE;
  if (N.Tip) R.Flags|=HM_PEN_TIP;
  if (Sample->Barrel) R.Flags|=HM_PEN_BARREL;
  if (Sample->Barrel2) R.Flags|=HM_PEN_BARREL2;
  if (Previous->InRange && Previous->Tip && !N.Tip) {
    X=Previous->X; Y=Previous->Y;
  }
  R.X=(unsigned short)X; R.Y=(unsigned short)Y;
  R.Pressure=(unsigned short)(N.Tip?(Sample->Pressure>HM_PEN_PRESSURE_MAX?
                                     HM_PEN_PRESSURE_MAX:Sample->Pressure):0);
  R.TiltX=HmPenTilt(TiltX); R.TiltY=HmPenTilt(TiltY);
  R.Serial=N.Serial; R.Serial2=N.Serial2;
  N.X=R.X; N.Y=R.Y;
  *Report=R; *Next=N; return 1;
}

int HmBuildMaxContactsFeature(unsigned char *Buffer,unsigned Length) {
  if (!Buffer || Length<2) return 0;
  Buffer[0]=2; Buffer[1]=HM_MAX_CONTACTS; return 1;
}
