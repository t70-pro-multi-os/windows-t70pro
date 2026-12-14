// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <string.h>
#include "Nmea.h"

#define GN_EPOCH_GGA 1U
#define GN_EPOCH_RMC 2U
#define GN_EPOCH_GSA 4U
#define GN_EPOCH_GSV 8U
#define GN_EPOCH_VTG 16U
#define GN_EPOCH_ACC 32U

#define GN_F_POS 1U
#define GN_F_HDOP 2U
#define GN_F_MSL 4U
#define GN_F_GEOID 8U
#define GN_F_VALID 16U
#define GN_F_SPEED 32U
#define GN_F_COURSE 64U
#define GN_F_DATE 128U
#define GN_F_PDOP 256U
#define GN_F_VDOP 512U

#define GN_DAY_MS UINT32_C(86400000)

typedef struct { const char *P; uint32_t N; } GN_FIELD;

static int GnDigit(char C) { return C>='0' && C<='9'; }
static int GnHexDigit(char C) {
  if (C>='0' && C<='9') return C-'0';
  if (C>='A' && C<='F') return C-'A'+10;
  if (C>='a' && C<='f') return C-'a'+10;
  return -1;
}
/* Decimal with at most one point and up to 18 significant digits; extra
 * fraction digits are ignored, extra integer digits are refused. */
static int GnNumber(GN_FIELD F,int Signed,double *Out) {
  uint32_t I=0,Digits=0,Dot=0,Scale=0,Negative=0; uint64_t Mantissa=0; double V,Power=1.0;
  if (!F.N) return 0;
  if (Signed && (F.P[0]=='-' || F.P[0]=='+')) { Negative=F.P[0]=='-'; I=1; }
  for (;I<F.N;I++) {
    char C=F.P[I];
    if (C=='.') { if (Dot) return 0; Dot=1; continue; }
    if (!GnDigit(C)) return 0;
    if (Digits>=18) { if (!Dot) return 0; continue; }
    Mantissa=Mantissa*10U+(uint64_t)(C-'0'); Digits++; if (Dot) Scale++;
  }
  if (!Digits) return 0;
  while (Scale--) Power*=10.0;
  V=(double)Mantissa/Power;
  *Out=Negative?-V:V;
  return 1;
}
static int GnUnsigned(GN_FIELD F,uint32_t Max,uint32_t *Out) {
  uint32_t I,V=0;
  if (!F.N || F.N>9) return 0;
  for (I=0;I<F.N;I++) { if (!GnDigit(F.P[I])) return 0; V=V*10U+(uint32_t)(F.P[I]-'0'); }
  if (V>Max) return 0;
  *Out=V; return 1;
}
static uint32_t GnTwo(const char *P) { return (uint32_t)(P[0]-'0')*10U+(uint32_t)(P[1]-'0'); }
static int GnTime(GN_FIELD F,uint32_t *TodMs,uint32_t *Leap) {
  uint32_t I,H,M,S,Ms=0,Scale=100;
  if (F.N<6 || F.N==7 || (F.N>6 && F.P[6]!='.')) return 0;
  for (I=0;I<6;I++) if (!GnDigit(F.P[I])) return 0;
  for (I=7;I<F.N;I++) {
    if (!GnDigit(F.P[I])) return 0;
    if (Scale) { Ms+=(uint32_t)(F.P[I]-'0')*Scale; Scale/=10U; }
  }
  H=GnTwo(F.P); M=GnTwo(F.P+2); S=GnTwo(F.P+4);
  if (H>23 || M>59 || S>60 || (S==60 && (H!=23 || M!=59))) return 0;
  *Leap=S==60;
  *TodMs=((H*60U+M)*60U+S)*1000U+Ms;
  return 1;
}
/* Days since 1970-01-01 of a proleptic Gregorian date. */
static int64_t GnCivilDays(int64_t Y,uint32_t M,uint32_t D) {
  int64_t Era; uint32_t Yoe,Doy,Doe;
  Y-=M<=2;
  Era=(Y>=0?Y:Y-399)/400;
  Yoe=(uint32_t)(Y-Era*400);
  Doy=(153U*(M>2?M-3U:M+9U)+2U)/5U+D-1U;
  Doe=Yoe*365U+Yoe/4U-Yoe/100U+Doy;
  return Era*146097+(int64_t)Doe-719468;
}
static int GnDate(GN_FIELD F,int64_t *Day) {
  static const uint8_t Days[12]={31,28,31,30,31,30,31,31,30,31,30,31};
  uint32_t I,D,M,Y,Leap;
  if (F.N!=6) return 0;
  for (I=0;I<6;I++) if (!GnDigit(F.P[I])) return 0;
  D=GnTwo(F.P); M=GnTwo(F.P+2); Y=2000U+GnTwo(F.P+4);
  Leap=(Y%4U==0 && Y%100U!=0) || Y%400U==0;
  if (!M || M>12 || !D || D>Days[M-1]+(M==2U && Leap?1U:0U)) return 0;
  *Day=GnCivilDays(Y,M,D);
  return 1;
}
/* ddmm.mmmm / dddmm.mmmm with a one-letter hemisphere. */
static int GnCoordinate(GN_FIELD V,GN_FIELD H,uint32_t Longitude,double *Out) {
  uint32_t Whole=Longitude?5U:4U,Limit=Longitude?180U:90U,I,Degrees=0,Negative;
  GN_FIELD M; double Minutes;
  if (H.N!=1) return 0;
  if (Longitude) { if (H.P[0]!='E' && H.P[0]!='W') return 0; Negative=H.P[0]=='W'; }
  else { if (H.P[0]!='N' && H.P[0]!='S') return 0; Negative=H.P[0]=='S'; }
  if (V.N<Whole || (V.N>Whole && V.P[Whole]!='.') || V.N==Whole+1U) return 0;
  for (I=0;I<Whole;I++) if (!GnDigit(V.P[I])) return 0;
  for (I=0;I<Whole-2U;I++) Degrees=Degrees*10U+(uint32_t)(V.P[I]-'0');
  M.P=V.P+Whole-2U; M.N=V.N-(Whole-2U);
  if (!GnNumber(M,0,&Minutes) || Minutes>=60.0) return 0;
  if (Degrees>Limit || (Degrees==Limit && Minutes>0.0)) return 0;
  *Out=(double)Degrees+Minutes/60.0;
  if (Negative) *Out=-*Out;
  return 1;
}
static int GnOptionalNumber(GN_FIELD F,int Signed,double *Out,uint32_t *Flags,uint32_t Bit) {
  if (!F.N) return 1;
  if (!GnNumber(F,Signed,Out)) return 0;
  *Flags|=Bit; return 1;
}

int GnNmeaSatelliteKey(uint32_t Talker,uint32_t SystemId,uint32_t Prn,uint16_t *Constellation,uint16_t *Svid) {
  uint32_t System=SystemId,C=0,S=0;
  if (!System) {
    switch (Talker) {
      case GN_TALKER_GP:System=1;break; case GN_TALKER_GL:System=2;break;
      case GN_TALKER_GA:System=3;break; case GN_TALKER_BD:System=4;break;
      case GN_TALKER_GQ:System=5;break; case GN_TALKER_GI:System=6;break;
      default:System=0;break;
    }
  }
  switch (System) {
    case 0: /* GN without a system id: NMEA 2.3/MediaTek extended ranges */
      if (Prn>=1 && Prn<=32) { C=GN_CONST_GPS; S=Prn; }
      else if (Prn>=33 && Prn<=64) { C=GN_CONST_SBAS; S=Prn+87U; }
      else if (Prn>=65 && Prn<=96) { C=GN_CONST_GLONASS; S=Prn-64U; }
      else if (Prn>=120 && Prn<=158) { C=GN_CONST_SBAS; S=Prn; }
      else if (Prn>=193 && Prn<=200) { C=GN_CONST_QZSS; S=Prn; }
      else if (Prn>=201 && Prn<=263) { C=GN_CONST_BEIDOU; S=Prn-200U; }
      else if (Prn>=301 && Prn<=336) { C=GN_CONST_GALILEO; S=Prn-300U; }
      else if (Prn>=401 && Prn<=414) { C=GN_CONST_IRNSS; S=Prn-400U; }
      break;
    case 1:
      if (Prn>=1 && Prn<=32) { C=GN_CONST_GPS; S=Prn; }
      else if (Prn>=33 && Prn<=64) { C=GN_CONST_SBAS; S=Prn+87U; }
      else if (Prn>=65 && Prn<=96) { C=GN_CONST_GLONASS; S=Prn-64U; }
      else if (Prn>=120 && Prn<=158) { C=GN_CONST_SBAS; S=Prn; }
      else if (Prn>=193 && Prn<=202) { C=GN_CONST_QZSS; S=Prn; }
      break;
    case 2:
      if (Prn>=65 && Prn<=96) { C=GN_CONST_GLONASS; S=Prn-64U; }
      else if (Prn>=1 && Prn<=32) { C=GN_CONST_GLONASS; S=Prn; }
      break;
    case 3:
      if (Prn>=1 && Prn<=36) { C=GN_CONST_GALILEO; S=Prn; }
      else if (Prn>=301 && Prn<=336) { C=GN_CONST_GALILEO; S=Prn-300U; }
      break;
    case 4:
      if (Prn>=1 && Prn<=63) { C=GN_CONST_BEIDOU; S=Prn; }
      else if (Prn>=201 && Prn<=263) { C=GN_CONST_BEIDOU; S=Prn-200U; }
      break;
    case 5:
      if (Prn>=1 && Prn<=10) { C=GN_CONST_QZSS; S=Prn+192U; }
      else if (Prn>=193 && Prn<=202) { C=GN_CONST_QZSS; S=Prn; }
      break;
    case 6:
      if (Prn>=1 && Prn<=14) { C=GN_CONST_IRNSS; S=Prn; }
      break;
    default:break;
  }
  if (!C || !S) return 0;
  *Constellation=(uint16_t)C; *Svid=(uint16_t)S;
  return 1;
}

void GnNmeaInit(GN_NMEA *N) {
  memset(N,0,sizeof(*N));
  N->Initialized=1;
}
void GnNmeaReset(GN_NMEA *N,uint64_t Tag) {
  N->Collecting=0; N->HaveFix=0; N->Tag=Tag; N->LastArrivalMs=0;
  memset(&N->Epoch,0,sizeof(N->Epoch));
  memset(&N->Fix,0,sizeof(N->Fix));
}

static GN_SATELLITE *GnFindSatellite(GN_FIX *F,uint16_t C,uint16_t S) {
  uint32_t I;
  for (I=0;I<F->SatelliteCount;I++)
    if (F->Satellites[I].Constellation==C && F->Satellites[I].Svid==S) return &F->Satellites[I];
  return NULL;
}
static void GnFinish(GN_NMEA *N) {
  GN_NMEA_EPOCH *E=&N->Epoch; GN_FIX *F=&N->Fix; uint32_t I,Position=0,Inferred=0;
  int64_t Day=0; double Latitude=0,Longitude=0;
  N->Collecting=0; N->Epochs++;
  if ((E->Have&GN_EPOCH_GGA) && E->Quality && (E->GgaFlags&GN_F_POS)) { Latitude=E->GgaLat; Longitude=E->GgaLon; Position=2; }
  else if ((E->Have&GN_EPOCH_RMC) && (E->RmcFlags&GN_F_VALID) && (E->RmcFlags&GN_F_POS)) { Latitude=E->RmcLat; Longitude=E->RmcLon; Position=1; }
  if (E->HaveTod) {
    if (E->RmcFlags&GN_F_DATE) Day=E->RmcDay;
    else if (N->HaveDate) {
      Day=N->LastDay; Inferred=1;
      if (E->TodMs<N->LastTodMs && N->LastTodMs-E->TodMs>GN_DAY_MS/2U) Day++;
    } else {
      if (Position) N->NoDate++;
      Position=0;
    }
    if (N->HaveDate || (E->RmcFlags&GN_F_DATE)) { N->LastDay=Day; N->LastTodMs=E->TodMs; N->HaveDate=1; }
  } else Position=0;
  if (!Position || Day*(int64_t)GN_DAY_MS+(int64_t)E->TodMs<GN_NMEA_MIN_UTC_MS) { N->NoFix++; return; }
  if (N->HaveFix) N->Replaced++;
  memset(F,0,sizeof(*F));
  F->Flags=GN_FIX_POSITION|GN_FIX_UTC|(Inferred?GN_FIX_DATE_INFERRED:0U)|(E->Leap?GN_FIX_LEAP_SECOND:0U)|(Position==2?GN_FIX_FROM_GGA:0U);
  F->Tag=N->Tag; F->Sequence=++N->Sequence; F->ArrivalMs=N->LastArrivalMs;
  F->UtcMs=Day*(int64_t)GN_DAY_MS+(int64_t)E->TodMs;
  F->Latitude=Latitude; F->Longitude=Longitude;
  F->Quality=E->Quality; F->SatellitesUsed=E->Used; F->FixMode=E->FixMode;
  if ((E->Have&GN_EPOCH_GGA) && E->Quality && (E->GgaFlags&GN_F_MSL)) {
    F->AltitudeMsl=E->GgaMsl; F->Flags|=GN_FIX_MSL;
    if (E->GgaFlags&GN_F_GEOID) { F->AltitudeEllipsoid=E->GgaMsl+E->GgaGeoid; F->Flags|=GN_FIX_ELLIPSOID; }
  }
  if (E->FixMode==2) { F->Flags&=~(GN_FIX_MSL|GN_FIX_ELLIPSOID); F->Flags|=GN_FIX_2D; F->AltitudeMsl=F->AltitudeEllipsoid=0; }
  if ((E->RmcFlags&GN_F_VALID) && (E->RmcFlags&GN_F_SPEED)) { F->Speed=E->RmcSpeedKnots*(1852.0/3600.0); F->Flags|=GN_FIX_SPEED; }
  else if (E->VtgFlags&GN_F_SPEED) { F->Speed=E->VtgSpeedKmh/3.6; F->Flags|=GN_FIX_SPEED; }
  if ((E->RmcFlags&GN_F_VALID) && (E->RmcFlags&GN_F_COURSE)) { F->Heading=E->RmcCourse; F->Flags|=GN_FIX_HEADING; }
  else if (E->VtgFlags&GN_F_COURSE) { F->Heading=E->VtgCourse; F->Flags|=GN_FIX_HEADING; }
  if ((F->Flags&GN_FIX_HEADING) && F->Heading>=360.0) F->Heading-=360.0;
  if (E->GsaFlags&GN_F_HDOP) { F->Hdop=E->Hdop; F->Flags|=GN_FIX_HDOP; }
  else if ((E->GgaFlags&GN_F_HDOP) && E->Quality) { F->Hdop=E->GgaHdop; F->Flags|=GN_FIX_HDOP; }
  if (E->GsaFlags&GN_F_PDOP) { F->Pdop=E->Pdop; F->Flags|=GN_FIX_PDOP; }
  if (E->GsaFlags&GN_F_VDOP) { F->Vdop=E->Vdop; F->Flags|=GN_FIX_VDOP; }
  if (E->AccuracyCount) { F->Accuracy68=E->Accuracy[0]; F->Flags|=GN_FIX_ACCURACY68; }
  for (I=1;I<4 && I<E->AccuracyCount;I++) F->AccuracyOther[I-1]=E->Accuracy[I];
  for (I=0;I<E->GroupCount;I++)
    if (E->Group[I].Bad || E->Group[I].Next<=E->Group[I].Total) N->GsvDropped++;
  for (I=0;I<E->SatCount;I++) {
    const GN_SATELLITE *S=&E->Sat[I]; uint32_t G=E->SatGroup[I]; GN_SATELLITE *O;
    if (E->Group[G].Bad || E->Group[G].Next<=E->Group[G].Total) continue;
    O=GnFindSatellite(F,S->Constellation,S->Svid);
    if (!O) {
      if (F->SatelliteCount>=GN_NMEA_MAX_SATELLITES) continue;
      O=&F->Satellites[F->SatelliteCount++]; *O=*S; continue;
    }
    if ((S->Flags&GN_SAT_CN0) && (!(O->Flags&GN_SAT_CN0) || S->Cn0>O->Cn0)) {
      uint32_t Used=O->Flags&GN_SAT_USED; *O=*S; O->Flags|=Used;
    }
  }
  for (I=0;I<E->UsedCount;I++) {
    GN_SATELLITE *O=GnFindSatellite(F,E->UsedC[I],E->UsedS[I]);
    if (O) O->Flags|=GN_SAT_USED;
  }
  if (F->SatelliteCount) F->Flags|=GN_FIX_SATELLITES;
  N->HaveFix=1; N->Fixes++;
}
static void GnBoundary(GN_NMEA *N,uint64_t Now,int Timed,uint32_t Tod,uint32_t Leap) {
  if (N->Collecting && Now-N->LastArrivalMs>GN_NMEA_EPOCH_GAP_MS) GnFinish(N);
  if (N->Collecting && Timed && N->Epoch.HaveTod && N->Epoch.TodMs!=Tod) GnFinish(N);
  if (!N->Collecting) { memset(&N->Epoch,0,sizeof(N->Epoch)); N->Collecting=1; }
  if (Timed && !N->Epoch.HaveTod) { N->Epoch.HaveTod=1; N->Epoch.TodMs=Tod; N->Epoch.Leap=Leap; }
  N->LastArrivalMs=Now;
}
void GnNmeaTick(GN_NMEA *N,uint64_t NowMs) {
  if (N->Collecting && NowMs-N->LastArrivalMs>GN_NMEA_EPOCH_GAP_MS) GnFinish(N);
}
int GnNmeaTake(GN_NMEA *N,GN_FIX *Fix) {
  if (!N->HaveFix) return 0;
  memcpy(Fix,&N->Fix,sizeof(*Fix));
  N->HaveFix=0;
  return 1;
}

static GN_NMEA_RESULT GnGga(GN_NMEA *N,const GN_FIELD *F,uint32_t Count,uint64_t Now) {
  uint32_t Quality,Used=0,Tod=0,Leap=0,Flags=0,Timed=0; double Lat=0,Lon=0,Hdop=0,Msl=0,Geoid=0;
  if (Count<7 || !GnUnsigned(F[6],8,&Quality)) return GnNmeaMalformed;
  if (F[1].N) { if (!GnTime(F[1],&Tod,&Leap)) return GnNmeaMalformed; Timed=1; }
  if (Quality) {
    if (!Timed || Count<10) return GnNmeaMalformed;
    if (!GnCoordinate(F[2],F[3],0,&Lat) || !GnCoordinate(F[4],F[5],1,&Lon)) return GnNmeaMalformed;
    Flags|=GN_F_POS;
    if (F[7].N && !GnUnsigned(F[7],99,&Used)) return GnNmeaMalformed;
    if (!GnOptionalNumber(F[8],0,&Hdop,&Flags,GN_F_HDOP)) return GnNmeaMalformed;
    if (Count>10 && F[9].N) {
      if (F[10].N!=1 || F[10].P[0]!='M' || !GnNumber(F[9],1,&Msl)) return GnNmeaMalformed;
      Flags|=GN_F_MSL;
    }
    if (Count>12 && F[11].N) {
      if (F[12].N!=1 || F[12].P[0]!='M' || !GnNumber(F[11],1,&Geoid)) return GnNmeaMalformed;
      Flags|=GN_F_GEOID;
    }
    if ((Flags&GN_F_HDOP) && Hdop<=0.0) Flags&=~GN_F_HDOP;
  }
  GnBoundary(N,Now,Timed,Tod,Leap);
  N->Epoch.Have|=GN_EPOCH_GGA;
  N->Epoch.Quality=Quality; N->Epoch.Used=Used; N->Epoch.GgaFlags=Flags;
  N->Epoch.GgaLat=Lat; N->Epoch.GgaLon=Lon; N->Epoch.GgaHdop=Hdop; N->Epoch.GgaMsl=Msl; N->Epoch.GgaGeoid=Geoid;
  return GnNmeaAccepted;
}
static GN_NMEA_RESULT GnRmc(GN_NMEA *N,const GN_FIELD *F,uint32_t Count,uint64_t Now) {
  uint32_t Tod=0,Leap=0,Flags=0,Timed=0; double Lat=0,Lon=0,Speed=0,Course=0; int64_t Day=0;
  if (Count<7 || F[2].N!=1 || (F[2].P[0]!='A' && F[2].P[0]!='V')) return GnNmeaMalformed;
  if (F[2].P[0]=='A') Flags|=GN_F_VALID;
  if (Count>12 && F[12].N) {
    if (F[12].N!=1 || F[12].P[0]<'A' || F[12].P[0]>'Z') return GnNmeaMalformed;
    if (F[12].P[0]=='N') Flags&=~GN_F_VALID;
  }
  if (F[1].N) { if (!GnTime(F[1],&Tod,&Leap)) return GnNmeaMalformed; Timed=1; }
  if (Flags&GN_F_VALID) {
    if (!Timed) return GnNmeaMalformed;
    if (!GnCoordinate(F[3],F[4],0,&Lat) || !GnCoordinate(F[5],F[6],1,&Lon)) return GnNmeaMalformed;
    Flags|=GN_F_POS;
    if (Count>7 && !GnOptionalNumber(F[7],0,&Speed,&Flags,GN_F_SPEED)) return GnNmeaMalformed;
    if (Count>8 && !GnOptionalNumber(F[8],0,&Course,&Flags,GN_F_COURSE)) return GnNmeaMalformed;
    if ((Flags&GN_F_COURSE) && Course>360.0) return GnNmeaMalformed;
  }
  if (Count>9 && F[9].N) {
    if (!GnDate(F[9],&Day)) return GnNmeaMalformed;
    if (Timed) Flags|=GN_F_DATE;
  }
  GnBoundary(N,Now,Timed,Tod,Leap);
  N->Epoch.Have|=GN_EPOCH_RMC;
  N->Epoch.RmcFlags=Flags; N->Epoch.RmcLat=Lat; N->Epoch.RmcLon=Lon;
  N->Epoch.RmcSpeedKnots=Speed; N->Epoch.RmcCourse=Course; N->Epoch.RmcDay=Day;
  return GnNmeaAccepted;
}
static GN_NMEA_RESULT GnGsa(GN_NMEA *N,uint32_t Talker,const GN_FIELD *F,uint32_t Count,uint64_t Now) {
  uint32_t Mode=0,System=0,Flags=0,I,Prn; double Pdop=0,Hdop=0,Vdop=0;
  uint16_t C[12],S[12]; uint32_t Used=0;
  if (Count<18 || F[1].N!=1 || (F[1].P[0]!='A' && F[1].P[0]!='M')) return GnNmeaMalformed;
  if (!GnUnsigned(F[2],3,&Mode) || !Mode) return GnNmeaMalformed;
  if (Count>18 && F[18].N && (!GnUnsigned(F[18],15,&System) || !System)) return GnNmeaMalformed;
  for (I=3;I<15;I++) {
    if (!F[I].N) continue;
    if (!GnUnsigned(F[I],999,&Prn)) return GnNmeaMalformed;
    if (GnNmeaSatelliteKey(Talker,System,Prn,&C[Used],&S[Used])) Used++;
  }
  if (!GnOptionalNumber(F[15],0,&Pdop,&Flags,GN_F_PDOP) || !GnOptionalNumber(F[16],0,&Hdop,&Flags,GN_F_HDOP) ||
      !GnOptionalNumber(F[17],0,&Vdop,&Flags,GN_F_VDOP)) return GnNmeaMalformed;
  if (Mode<2) Flags=0;
  if (Pdop<=0.0) Flags&=~GN_F_PDOP;
  if (Hdop<=0.0) Flags&=~GN_F_HDOP;
  if (Vdop<=0.0) Flags&=~GN_F_VDOP;
  GnBoundary(N,Now,0,0,0);
  N->Epoch.Have|=GN_EPOCH_GSA;
  if (Mode>N->Epoch.FixMode) N->Epoch.FixMode=Mode;
  if (!(N->Epoch.GsaFlags&(GN_F_PDOP|GN_F_HDOP|GN_F_VDOP)) && Flags) {
    N->Epoch.GsaFlags=Flags; N->Epoch.Pdop=Pdop; N->Epoch.Hdop=Hdop; N->Epoch.Vdop=Vdop;
  }
  for (I=0;I<Used && N->Epoch.UsedCount<GN_NMEA_MAX_SATELLITES;I++) {
    N->Epoch.UsedC[N->Epoch.UsedCount]=C[I]; N->Epoch.UsedS[N->Epoch.UsedCount++]=S[I];
  }
  return GnNmeaAccepted;
}
static GN_NMEA_RESULT GnGsv(GN_NMEA *N,uint32_t Talker,const GN_FIELD *F,uint32_t Count,uint64_t Now) {
  GN_NMEA_EPOCH *E=&N->Epoch; GN_SATELLITE Sat[4]; uint32_t Total,Number,InView,Groups,Rest,Signal=0,I,Key,G,Have=0;
  if (Count<4 || !GnUnsigned(F[1],9,&Total) || !Total || !GnUnsigned(F[2],Total,&Number) || !Number ||
      !GnUnsigned(F[3],99,&InView)) return GnNmeaMalformed;
  Groups=(Count-4U)/4U; Rest=(Count-4U)%4U;
  if (Groups>4 || Rest>1) return GnNmeaMalformed;
  if (Rest==1) { if (F[Count-1].N!=1 || GnHexDigit(F[Count-1].P[0])<0) return GnNmeaMalformed; Signal=(uint32_t)GnHexDigit(F[Count-1].P[0]); }
  for (I=0;I<Groups;I++) {
    const GN_FIELD *Q=&F[4+4*I]; uint32_t Prn,Value; double D; GN_SATELLITE *S=&Sat[Have];
    if (!Q[0].N) { if (Q[1].N || Q[2].N || Q[3].N) return GnNmeaMalformed; continue; }
    if (!GnUnsigned(Q[0],999,&Prn)) return GnNmeaMalformed;
    memset(S,0,sizeof(*S));
    if (Q[1].N) { if (!GnNumber(Q[1],1,&D) || D<-90.0 || D>90.0) return GnNmeaMalformed; S->Elevation=D; S->Flags|=GN_SAT_ELEVATION; }
    if (Q[2].N) { if (!GnUnsigned(Q[2],360,&Value)) return GnNmeaMalformed; S->Azimuth=(double)(Value%360U); S->Flags|=GN_SAT_AZIMUTH; }
    if (Q[3].N) { if (!GnUnsigned(Q[3],99,&Value)) return GnNmeaMalformed; S->Cn0=(double)Value; S->Flags|=GN_SAT_CN0; }
    if (GnNmeaSatelliteKey(Talker,0,Prn,&S->Constellation,&S->Svid)) Have++;
  }
  GnBoundary(N,Now,0,0,0);
  E->Have|=GN_EPOCH_GSV;
  Key=(Talker<<8)|Signal;
  for (G=E->GroupCount;G>0 && E->Group[G-1].Key!=Key;G--) {}
  if (Number==1) {
    if (E->GroupCount>=16) return GnNmeaAccepted;
    G=E->GroupCount++; E->Group[G].Key=Key; E->Group[G].Total=Total; E->Group[G].Next=2; E->Group[G].Bad=0;
  } else if (G && E->Group[G-1].Total==Total && E->Group[G-1].Next==Number && !E->Group[G-1].Bad) {
    G--; E->Group[G].Next++;
  } else {
    if (G) E->Group[G-1].Bad=1;
    return GnNmeaAccepted;
  }
  for (I=0;I<Have && E->SatCount<GN_NMEA_MAX_SATELLITES;I++) { E->Sat[E->SatCount]=Sat[I]; E->SatGroup[E->SatCount++]=(uint8_t)G; }
  return GnNmeaAccepted;
}
static GN_NMEA_RESULT GnVtg(GN_NMEA *N,const GN_FIELD *F,uint32_t Count,uint64_t Now) {
  uint32_t Flags=0; double Course=0,Knots=0,Kmh=0;
  if (Count<9) return GnNmeaMalformed;
  if (!GnOptionalNumber(F[1],0,&Course,&Flags,GN_F_COURSE) || !GnOptionalNumber(F[5],0,&Knots,&Flags,GN_F_VALID) ||
      !GnOptionalNumber(F[7],0,&Kmh,&Flags,GN_F_SPEED)) return GnNmeaMalformed;
  if ((Flags&GN_F_COURSE) && Course>360.0) return GnNmeaMalformed;
  if (Count>9 && F[9].N) {
    if (F[9].N!=1 || F[9].P[0]<'A' || F[9].P[0]>'Z') return GnNmeaMalformed;
    if (F[9].P[0]=='N') Flags=0;
  }
  if ((Flags&GN_F_VALID) && !(Flags&GN_F_SPEED)) { Kmh=Knots*1.852; Flags|=GN_F_SPEED; }
  GnBoundary(N,Now,0,0,0);
  N->Epoch.Have|=GN_EPOCH_VTG;
  N->Epoch.VtgFlags=Flags; N->Epoch.VtgCourse=Course; N->Epoch.VtgSpeedKmh=Kmh;
  return GnNmeaAccepted;
}
static GN_NMEA_RESULT GnAccuracy(GN_NMEA *N,const GN_FIELD *F,uint32_t Count,uint64_t Now) {
  double V[4]={0}; uint32_t I,Have=0;
  if (Count<2) return GnNmeaMalformed;
  for (I=1;I<Count && I<=4;I++) {
    if (!F[I].N) break;
    if (!GnNumber(F[I],0,&V[I-1])) return GnNmeaMalformed;
    Have=I;
  }
  GnBoundary(N,Now,0,0,0);
  N->Epoch.Have|=GN_EPOCH_ACC;
  N->Epoch.AccuracyCount=Have;
  for (I=0;I<4;I++) N->Epoch.Accuracy[I]=V[I];
  return GnNmeaAccepted;
}

static int GnType(GN_FIELD A,const char *Name,uint32_t Length) {
  uint32_t I;
  if (A.N!=Length+2U) return 0;
  for (I=0;I<Length;I++) if (A.P[I+2]!=Name[I]) return 0;
  return 1;
}
GN_NMEA_RESULT GnNmeaSentence(GN_NMEA *N,const char *P,uint32_t Length,uint64_t NowMs) {
  GN_FIELD F[GN_NMEA_FIELDS]; uint32_t I,End,Count=0,At=1,Talker; uint8_t Xor=0; GN_NMEA_RESULT R;
  N->Sentences++;
  if (!P) Length=0;
  while (Length && (P[Length-1]=='\r' || P[Length-1]=='\n')) Length--;
  if (Length<7 || Length>GN_NMEA_MAX || P[0]!='$') { N->Malformed++; return GnNmeaMalformed; }
  End=Length;
  for (I=1;I<Length;I++) if (P[I]=='*') { End=I; break; }
  for (I=1;I<End;I++) {
    if (P[I]<32 || P[I]>126 || P[I]=='$') { N->Malformed++; return GnNmeaMalformed; }
    Xor^=(uint8_t)P[I];
  }
  if (End<Length) {
    int A,B;
    if (End+3U!=Length || (A=GnHexDigit(P[End+1]))<0 || (B=GnHexDigit(P[End+2]))<0) { N->Malformed++; return GnNmeaMalformed; }
    if ((uint32_t)(A*16+B)!=Xor) { N->Checksum++; return GnNmeaChecksum; }
  } else N->Unchecked++;
  for (I=1;I<=End;I++) if (I==End || P[I]==',') {
    if (Count==GN_NMEA_FIELDS) { N->Malformed++; return GnNmeaMalformed; }
    F[Count].P=P+At; F[Count++].N=I-At; At=I+1U;
  }
  if (F[0].N<5 || F[0].P[0]=='P') { N->Ignored++; return GnNmeaIgnored; }
  switch ((F[0].P[0]<<8)|F[0].P[1]) {
    case ('G'<<8)|'P':Talker=GN_TALKER_GP;break; case ('G'<<8)|'L':Talker=GN_TALKER_GL;break;
    case ('G'<<8)|'A':Talker=GN_TALKER_GA;break; case ('B'<<8)|'D':case ('G'<<8)|'B':Talker=GN_TALKER_BD;break;
    case ('G'<<8)|'Q':case ('Q'<<8)|'Z':Talker=GN_TALKER_GQ;break; case ('G'<<8)|'I':Talker=GN_TALKER_GI;break;
    case ('G'<<8)|'N':Talker=GN_TALKER_GN;break;
    default:N->Ignored++;return GnNmeaIgnored;
  }
#define GN_IS(Name) GnType(F[0],Name,sizeof(Name)-1U)
  if (GN_IS("GGA")) R=GnGga(N,F,Count,NowMs);
  else if (GN_IS("RMC")) R=GnRmc(N,F,Count,NowMs);
  else if (GN_IS("GSA")) R=GnGsa(N,Talker,F,Count,NowMs);
  else if (GN_IS("GSV")) R=GnGsv(N,Talker,F,Count,NowMs);
  else if (GN_IS("VTG")) R=GnVtg(N,F,Count,NowMs);
  else if (GN_IS("ACCURACY")) R=GnAccuracy(N,F,Count,NowMs);
  else { N->Ignored++; return GnNmeaIgnored; }
#undef GN_IS
  if (R==GnNmeaAccepted) N->Accepted++;
  else N->Malformed++;
  return R;
}
