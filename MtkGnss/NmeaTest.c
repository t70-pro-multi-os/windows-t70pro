// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Fixtures for Nmea.c. DriverTest.c includes this file for the emulated
 * Windows ARM64 run; build.py also compiles it natively with address and
 * undefined-behaviour sanitizers (GN_NMEA_MUTATE adds a mutation sweep).
 * The includer defines CHECK and includes Nmea.c first.
 */
#define NT_EPOCH_DAY INT64_C(20616)        /* RMC date 120626 */
#define NT_EPOCH_UTC INT64_C(1781267719000) /* RMC date 120626, time 123519.00 */
#define NT_NEW_YEAR INT64_C(1798761600000)  /* RMC date 010127, time 000000.00 */

static GN_NMEA NtN;
static GN_FIX NtFix;
static char NtLine[320];
static uint64_t NtNow;

static uint32_t NtLength(const char *S) { uint32_t N=0; while (S[N]) N++; return N; }
/* "$" Body "*hh" with the matching checksum. */
static const char *NtSentence(const char *Body) {
  static const char Hex[]="0123456789ABCDEF"; uint32_t I; uint8_t X=0;
  NtLine[0]='$';
  for (I=0;Body[I] && I<300U;I++) { NtLine[1+I]=Body[I]; X^=(uint8_t)Body[I]; }
  NtLine[1+I]='*'; NtLine[2+I]=Hex[X>>4]; NtLine[3+I]=Hex[X&15U]; NtLine[4+I]=0;
  return NtLine;
}
static GN_NMEA_RESULT NtFeed(const char *Body) { const char *S=NtSentence(Body); return GnNmeaSentence(&NtN,S,NtLength(S),NtNow); }
static GN_NMEA_RESULT NtRaw(const char *S) { return GnNmeaSentence(&NtN,S,NtLength(S),NtNow); }
static int NtNear(double A,double B,double Tolerance) { double D=A-B; return D<=Tolerance && D>=-Tolerance; }
static const GN_SATELLITE *NtSat(const GN_FIX *F,uint16_t C,uint16_t S) {
  uint32_t I;
  for (I=0;I<F->SatelliteCount;I++) if (F->Satellites[I].Constellation==C && F->Satellites[I].Svid==S) return &F->Satellites[I];
  return NULL;
}
static int NtTake(void) { NtNow+=300; GnNmeaTick(&NtN,NtNow); return GnNmeaTake(&NtN,&NtFix); }
static void NtFresh(void) { GnNmeaInit(&NtN); GnNmeaReset(&NtN,7); NtNow=1000; }

/* One complete epoch as the stock engine prints it. */
static void NtEpoch(void) {
  CHECK(NtFeed("GNGGA,123519.00,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNRMC,123519.00,A,4807.0380,N,01131.0000,E,022.4,084.4,120626,003.1,W,A")==GnNmeaAccepted);
  CHECK(NtFeed("GNGSA,A,3,04,05,09,12,,,,,,,,,2.5,1.3,2.1,1")==GnNmeaAccepted);
  CHECK(NtFeed("GPGSV,2,1,05,04,45,120,40,05,30,200,35,09,10,045,20,12,60,300,45")==GnNmeaAccepted);
  CHECK(NtFeed("GPGSV,2,2,05,25,05,010,")==GnNmeaAccepted);
  CHECK(NtFeed("GLGSV,1,1,01,65,20,100,30")==GnNmeaAccepted);
  CHECK(NtFeed("GNACCURACY,3.0,1.5,2.5,4.0")==GnNmeaAccepted);
}

static void NtFullEpochTest(void) {
  const GN_SATELLITE *S;
  NtFresh(); NtEpoch();
  CHECK(!GnNmeaTake(&NtN,&NtFix));      /* the epoch is still open */
  NtNow+=200; GnNmeaTick(&NtN,NtNow); CHECK(!GnNmeaTake(&NtN,&NtFix));
  CHECK(NtTake());
  CHECK(NtFix.Tag==7 && NtFix.Sequence==1 && NtFix.ArrivalMs==1000 && NtFix.UtcMs==NT_EPOCH_UTC);
  CHECK((NtFix.Flags&(GN_FIX_POSITION|GN_FIX_UTC|GN_FIX_MSL|GN_FIX_ELLIPSOID|GN_FIX_SPEED|GN_FIX_HEADING|GN_FIX_HDOP|
                      GN_FIX_PDOP|GN_FIX_VDOP|GN_FIX_ACCURACY68|GN_FIX_SATELLITES|GN_FIX_FROM_GGA))==
        (GN_FIX_POSITION|GN_FIX_UTC|GN_FIX_MSL|GN_FIX_ELLIPSOID|GN_FIX_SPEED|GN_FIX_HEADING|GN_FIX_HDOP|
         GN_FIX_PDOP|GN_FIX_VDOP|GN_FIX_ACCURACY68|GN_FIX_SATELLITES|GN_FIX_FROM_GGA));
  CHECK(!(NtFix.Flags&(GN_FIX_DATE_INFERRED|GN_FIX_2D|GN_FIX_LEAP_SECOND)));
  CHECK(NtNear(NtFix.Latitude,48.0+7.038/60.0,1e-9) && NtNear(NtFix.Longitude,11.0+31.0/60.0,1e-9));
  CHECK(NtNear(NtFix.AltitudeMsl,545.4,1e-9) && NtNear(NtFix.AltitudeEllipsoid,592.3,1e-9));
  CHECK(NtNear(NtFix.Speed,22.4*1852.0/3600.0,1e-9) && NtNear(NtFix.Heading,84.4,1e-9));
  /* GSA DOPs win over the GGA HDOP. */
  CHECK(NtNear(NtFix.Hdop,1.3,1e-9) && NtNear(NtFix.Pdop,2.5,1e-9) && NtNear(NtFix.Vdop,2.1,1e-9));
  CHECK(NtNear(NtFix.Accuracy68,3.0,1e-9) && NtNear(NtFix.AccuracyOther[0],1.5,1e-9) && NtNear(NtFix.AccuracyOther[2],4.0,1e-9));
  CHECK(NtFix.Quality==1 && NtFix.FixMode==3 && NtFix.SatellitesUsed==8 && NtFix.SatelliteCount==6);
  S=NtSat(&NtFix,GN_CONST_GPS,4);
  CHECK(S && S->Flags==(GN_SAT_ELEVATION|GN_SAT_AZIMUTH|GN_SAT_CN0|GN_SAT_USED) && NtNear(S->Elevation,45,0) && NtNear(S->Azimuth,120,0) && NtNear(S->Cn0,40,0));
  S=NtSat(&NtFix,GN_CONST_GPS,12); CHECK(S && (S->Flags&GN_SAT_USED) && NtNear(S->Cn0,45,0));
  S=NtSat(&NtFix,GN_CONST_GPS,25); CHECK(S && S->Flags==(GN_SAT_ELEVATION|GN_SAT_AZIMUTH));
  S=NtSat(&NtFix,GN_CONST_GLONASS,1); CHECK(S && !(S->Flags&GN_SAT_USED) && NtNear(S->Cn0,30,0));
  CHECK(NtN.Epochs==1 && NtN.Fixes==1 && NtN.Accepted==7 && !NtN.Malformed && !NtN.Checksum && !NtN.GsvDropped);
  CHECK(!GnNmeaTake(&NtN,&NtFix));      /* taken once */
}

static void NtHemisphereTest(void) {
  NtFresh();
  CHECK(NtFeed("GNGGA,021500,3352.1280,S,15112.5600,W,2,10,0.7,-12.5,M,-20.0,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNRMC,021500,A,3352.1280,S,15112.5600,W,,,120626,,,D")==GnNmeaAccepted);
  CHECK(NtTake());
  CHECK(NtNear(NtFix.Latitude,-(33.0+52.128/60.0),1e-9) && NtNear(NtFix.Longitude,-(151.0+12.56/60.0),1e-9));
  CHECK(NtNear(NtFix.AltitudeMsl,-12.5,1e-9) && NtNear(NtFix.AltitudeEllipsoid,-32.5,1e-9));
  CHECK(!(NtFix.Flags&(GN_FIX_SPEED|GN_FIX_HEADING|GN_FIX_ACCURACY68|GN_FIX_SATELLITES)));
  CHECK(NtNear(NtFix.Hdop,0.7,1e-9) && NtFix.Quality==2);
  CHECK(NtFix.UtcMs==NT_EPOCH_DAY*86400000+(2*3600+15*60)*1000);
  /* Limits: 90 and 180 degrees exactly, nothing beyond. */
  CHECK(NtFeed("GNGGA,021501,9000.0000,N,18000.0000,E,1,04,1.0,0,M,0,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNGGA,021502,9000.0001,N,18000.0000,E,1,04,1.0,0,M,0,M,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGGA,021502,8959.9999,N,18000.0001,W,1,04,1.0,0,M,0,M,,")==GnNmeaMalformed);
}

static void NtInvalidTest(void) {
  static char Long[300]; uint32_t I,Before;
  NtFresh();
  CHECK(NtRaw("GNGGA,1*00")==GnNmeaMalformed);                        /* no '$' */
  CHECK(NtRaw("$GNGG")==GnNmeaMalformed);                              /* too short */
  for (I=0;I<270;I++) Long[I]='A';
  Long[0]='$'; Long[270]=0;
  CHECK(NtRaw(Long)==GnNmeaMalformed);                                 /* longer than 255 */
  CHECK(NtRaw("$GNGGA,12\x01" "3519,,,,,0*00")==GnNmeaMalformed);      /* control character */
  CHECK(NtRaw("$GNGGA,123519,,,,,0*4")==GnNmeaMalformed);              /* one checksum digit */
  CHECK(NtRaw("$GNGGA,123519,,,,,0*4G")==GnNmeaMalformed);
  CHECK(NtRaw("$GNGGA,123519,$,,,,0")==GnNmeaMalformed);               /* second '$' */
  /* Checksum mismatch: counted apart from malformed input. */
  NtSentence("GNGGA,123519.00,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,");
  I=NtLength(NtLine); NtLine[I-1]=NtLine[I-1]=='0'?'1':'0';
  Before=NtN.Malformed;
  CHECK(NtRaw(NtLine)==GnNmeaChecksum && NtN.Checksum==1 && NtN.Malformed==Before);
  /* A sentence without a checksum is accepted and counted. */
  CHECK(NtRaw("$GNACCURACY,5.0\r\n")==GnNmeaAccepted && NtN.Unchecked==1);
  /* Field values. */
  CHECK(NtFeed("GNGGA,123519,4860.0000,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed); /* 60 minutes */
  CHECK(NtFeed("GNGGA,123519,8960.0000,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed); /* engine placeholder */
  CHECK(NtFeed("GNGGA,123519,4807.0380,X,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGGA,123519,4807.03.0,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGGA,123519,807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGGA,123519,4807.0380,N,01131.0000,E,1,08,0.9,545.4,F,46.9,M,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGGA,126019,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed); /* minute 60 */
  CHECK(NtFeed("GNGGA,123560,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed); /* leap second off 23:59 */
  CHECK(NtFeed("GNGGA,1235,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGGA,123519.,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGGA,123519,4807.0380,N,01131.0000,E,9,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed); /* quality 9 */
  CHECK(NtFeed("GNGGA,,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaMalformed);     /* position without time */
  CHECK(NtFeed("GNRMC,123519,X,4807.0380,N,01131.0000,E,,,120626,,,A")==GnNmeaMalformed);
  CHECK(NtFeed("GNRMC,123519,A,4807.0380,N,01131.0000,E,,361.0,120626,,,A")==GnNmeaMalformed);   /* course */
  CHECK(NtFeed("GNRMC,123519,V,,,,,,,310226,,,N")==GnNmeaMalformed);                              /* 31 February */
  CHECK(NtFeed("GNRMC,123519,V,,,,,,,290227,,,N")==GnNmeaMalformed);                              /* 2027 is not leap */
  CHECK(NtFeed("GNRMC,123519,V,,,,,,,290228,,,N")==GnNmeaAccepted);
  CHECK(NtFeed("GNGSA,A,0,,,,,,,,,,,,,,,")==GnNmeaMalformed);
  CHECK(NtFeed("GNGSA,A,3,04")==GnNmeaMalformed);                                                 /* short */
  CHECK(NtFeed("GPGSV,2,3,05,04,45,120,40")==GnNmeaMalformed);                                    /* part 3 of 2 */
  CHECK(NtFeed("GPGSV,1,1,01,04,91,120,40")==GnNmeaMalformed);                                    /* elevation */
  CHECK(NtFeed("GPGSV,1,1,01,04,45,361,40")==GnNmeaMalformed);                                    /* azimuth */
  CHECK(NtFeed("GPGSV,1,1,01,04,45,120,40,1,2")==GnNmeaMalformed);                                /* stray fields */
  CHECK(NtFeed("GNACCURACY,abc")==GnNmeaMalformed && NtFeed("GNACCURACY")==GnNmeaMalformed);
  CHECK(NtFeed("GNVTG,054.7,T,034.4,M,005.5,N")==GnNmeaMalformed);
  /* Nothing above produced a fix. */
  CHECK(!NtTake());
  /* Ignored: proprietary, unknown talker, unknown sentence. */
  Before=NtN.Ignored;
  CHECK(NtFeed("PMTK010,001")==GnNmeaIgnored && NtFeed("XXGGA,123519,,,,,0")==GnNmeaIgnored && NtFeed("GPZDA,123519,12,06,2026,,")==GnNmeaIgnored);
  CHECK(NtN.Ignored==Before+3);
}

/* No valid position: void RMC, GGA quality 0 or a 2D fix. */
static void NtNoFixTest(void) {
  NtFresh();
  CHECK(NtFeed("GNGGA,101010,,,,,0,00,99.9,,,,,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNRMC,101010,V,,,,,,,120626,,,N")==GnNmeaAccepted);
  CHECK(NtFeed("GNGSA,A,1,,,,,,,,,,,,,99.9,99.9,99.9,1")==GnNmeaAccepted);
  CHECK(!NtTake() && NtN.NoFix==1 && NtN.Epochs==1);
  /* RMC 'A' but mode indicator 'N' is not a position. */
  CHECK(NtFeed("GNRMC,101011,A,4807.0380,N,01131.0000,E,0.0,,120626,,,N")==GnNmeaAccepted);
  CHECK(!NtTake() && NtN.NoFix==2);
  /* RMC only: a position without altitude. */
  CHECK(NtFeed("GNRMC,101012,A,4807.0380,N,01131.0000,E,0.0,,120626,,,A")==GnNmeaAccepted);
  CHECK(NtTake() && !(NtFix.Flags&(GN_FIX_FROM_GGA|GN_FIX_MSL)) && (NtFix.Flags&GN_FIX_SPEED) && !(NtFix.Flags&GN_FIX_HEADING));
  /* 2D: altitudes dropped. */
  CHECK(NtFeed("GNGGA,101013,4807.0380,N,01131.0000,E,1,03,2.0,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNGSA,A,2,04,05,09,,,,,,,,,,3.0,2.0,0.0,1")==GnNmeaAccepted);
  CHECK(NtTake() && (NtFix.Flags&GN_FIX_2D) && !(NtFix.Flags&(GN_FIX_MSL|GN_FIX_ELLIPSOID|GN_FIX_VDOP)) && NtFix.FixMode==2);
  CHECK(NtFix.Flags&GN_FIX_DATE_INFERRED);
  /* Engine time before 2020 is not a fix. */
  CHECK(NtFeed("GNRMC,101014,A,4807.0380,N,01131.0000,E,0.0,,060119,,,A")==GnNmeaAccepted);
  CHECK(!NtTake());
}

static void NtPartialTest(void) {
  NtFresh();
  CHECK(NtFeed("GNGGA,123519,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNRMC,123519,A,4807.0380,N,01131.0000,E,,,120626,,,A")==GnNmeaAccepted);
  CHECK(NtFeed("GPGSV,3,1,09,04,45,120,40,05,30,200,35,09,10,045,20,12,60,300,45")==GnNmeaAccepted);
  CHECK(NtFeed("GPGSV,3,2,09,13,45,120,40,14,30,200,35,15,10,045,20,16,60,300,45")==GnNmeaAccepted);
  /* part 3 never arrives; a second group arrives out of order */
  CHECK(NtFeed("GLGSV,2,2,05,70,20,100,30")==GnNmeaAccepted);
  CHECK(NtFeed("GAGSV,1,1,01,01,20,100,33,7")==GnNmeaAccepted);
  CHECK(NtTake());
  CHECK(NtN.GsvDropped==1 && NtFix.SatelliteCount==1 && NtSat(&NtFix,GN_CONST_GALILEO,1));
  /* GGA and RMC of one epoch alone, split by a time change: two epochs. */
  CHECK(NtFeed("GNGGA,123520,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNGGA,123521,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(GnNmeaTake(&NtN,&NtFix) && NtFix.UtcMs==NT_EPOCH_UTC+1000 && (NtFix.Flags&GN_FIX_DATE_INFERRED));
  CHECK(NtTake() && NtFix.UtcMs==NT_EPOCH_UTC+2000);
  /* Reset drops the open epoch and the unread fix, keeps the date. */
  CHECK(NtFeed("GNGGA,123522,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  GnNmeaReset(&NtN,9);
  CHECK(!NtTake());
  CHECK(NtFeed("GNGGA,123523,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtTake() && NtFix.Tag==9 && NtFix.UtcMs==NT_EPOCH_UTC+4000);
}

static void NtRolloverTest(void) {
  NtFresh();
  CHECK(NtFeed("GNGGA,235959,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNRMC,235959,A,4807.0380,N,01131.0000,E,,,311226,,,A")==GnNmeaAccepted);
  CHECK(NtTake() && NtFix.UtcMs==NT_NEW_YEAR-1000 && !(NtFix.Flags&GN_FIX_DATE_INFERRED));
  /* GGA only after midnight: the remembered date moves to the next day. */
  CHECK(NtFeed("GNGGA,000000.50,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtTake() && NtFix.UtcMs==NT_NEW_YEAR+500 && (NtFix.Flags&GN_FIX_DATE_INFERRED));
  CHECK(NtFeed("GNGGA,000001,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtTake() && NtFix.UtcMs==NT_NEW_YEAR+1000);
  /* Leap second 23:59:60. */
  CHECK(NtFeed("GNRMC,235960,A,4807.0380,N,01131.0000,E,,,311226,,,A")==GnNmeaAccepted);
  CHECK(NtTake() && (NtFix.Flags&GN_FIX_LEAP_SECOND) && NtFix.UtcMs==NT_NEW_YEAR);
  /* Without any RMC date there is no fix. */
  NtFresh();
  CHECK(NtFeed("GNGGA,000001,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(!NtTake() && NtN.NoDate==1 && NtN.NoFix==1);
}

static void NtSpeedTest(void) {
  NtFresh();
  CHECK(NtFeed("GNRMC,101010,V,,,,,,,120626,,,N")==GnNmeaAccepted); (void)NtTake();
  CHECK(NtFeed("GNGGA,101011,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNVTG,054.7,T,034.4,M,005.5,N,010.2,K,A")==GnNmeaAccepted);
  CHECK(NtTake() && NtNear(NtFix.Speed,10.2/3.6,1e-9) && NtNear(NtFix.Heading,54.7,1e-9));
  CHECK(NtFeed("GNGGA,101012,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNVTG,360.0,T,,M,005.5,N,,K,A")==GnNmeaAccepted);
  CHECK(NtTake() && NtNear(NtFix.Speed,5.5*1.852/3.6,1e-9) && NtNear(NtFix.Heading,0.0,0));
  CHECK(NtFeed("GNGGA,101013,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNVTG,054.7,T,034.4,M,005.5,N,010.2,K,N")==GnNmeaAccepted);
  CHECK(NtTake() && !(NtFix.Flags&(GN_FIX_SPEED|GN_FIX_HEADING)));
}

static void NtSatelliteTest(void) {
  static const struct { uint32_t Talker,System,Prn; uint16_t C,S; } Cases[]={
    {GN_TALKER_GP,0,5,GN_CONST_GPS,5},{GN_TALKER_GP,0,40,GN_CONST_SBAS,127},{GN_TALKER_GP,0,195,GN_CONST_QZSS,195},
    {GN_TALKER_GL,0,65,GN_CONST_GLONASS,1},{GN_TALKER_GL,0,7,GN_CONST_GLONASS,7},{GN_TALKER_GA,0,301,GN_CONST_GALILEO,1},
    {GN_TALKER_GA,0,36,GN_CONST_GALILEO,36},{GN_TALKER_BD,0,201,GN_CONST_BEIDOU,1},{GN_TALKER_BD,0,63,GN_CONST_BEIDOU,63},
    {GN_TALKER_GQ,0,3,GN_CONST_QZSS,195},{GN_TALKER_GI,0,14,GN_CONST_IRNSS,14},{GN_TALKER_GN,0,70,GN_CONST_GLONASS,6},
    {GN_TALKER_GN,0,40,GN_CONST_SBAS,127},{GN_TALKER_GN,0,240,GN_CONST_BEIDOU,40},{GN_TALKER_GN,0,410,GN_CONST_IRNSS,10},
    {GN_TALKER_GN,3,12,GN_CONST_GALILEO,12},{GN_TALKER_GN,4,12,GN_CONST_BEIDOU,12},{GN_TALKER_GN,5,1,GN_CONST_QZSS,193}};
  static const struct { uint32_t Talker,System,Prn; } Rejected[]={
    {GN_TALKER_GN,0,0},{GN_TALKER_GN,0,500},{GN_TALKER_GL,0,40},{GN_TALKER_GA,0,37},{GN_TALKER_GI,0,15},{GN_TALKER_GN,9,1}};
  uint32_t I; uint16_t C,S;
  for (I=0;I<sizeof(Cases)/sizeof(Cases[0]);I++)
    CHECK(GnNmeaSatelliteKey(Cases[I].Talker,Cases[I].System,Cases[I].Prn,&C,&S) && C==Cases[I].C && S==Cases[I].S);
  for (I=0;I<sizeof(Rejected)/sizeof(Rejected[0]);I++)
    CHECK(!GnNmeaSatelliteKey(Rejected[I].Talker,Rejected[I].System,Rejected[I].Prn,&C,&S));
  /* One satellite on two signals (NMEA 4.10 signal id): strongest C/N0,
   * used flag from GSA; GN GSA without a system id uses the GN ranges. */
  NtFresh();
  CHECK(NtFeed("GNGGA,123519,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,")==GnNmeaAccepted);
  CHECK(NtFeed("GNRMC,123519,A,4807.0380,N,01131.0000,E,,,120626,,,A")==GnNmeaAccepted);
  CHECK(NtFeed("GPGSV,1,1,01,04,45,120,40,1")==GnNmeaAccepted);
  CHECK(NtFeed("GPGSV,1,1,01,04,45,120,44,8")==GnNmeaAccepted);
  CHECK(NtFeed("GLGSV,1,1,01,70,20,100,30")==GnNmeaAccepted);
  CHECK(NtFeed("GNGSA,A,3,04,70,,,,,,,,,,,2.0,1.0,1.5")==GnNmeaAccepted);
  CHECK(NtTake() && NtFix.SatelliteCount==2);
  CHECK(NtSat(&NtFix,GN_CONST_GPS,4) && NtNear(NtSat(&NtFix,GN_CONST_GPS,4)->Cn0,44,0) && (NtSat(&NtFix,GN_CONST_GPS,4)->Flags&GN_SAT_USED));
  CHECK(NtSat(&NtFix,GN_CONST_GLONASS,6) && (NtSat(&NtFix,GN_CONST_GLONASS,6)->Flags&GN_SAT_USED));
}

#ifdef GN_NMEA_MUTATE
/* Every fixture with each byte replaced by a few values: no fault, and the
 * assembler keeps running. Native sanitizer run only. */
static void NtMutateTest(void) {
  static const char *Bodies[]={
    "GNGGA,123519.00,4807.0380,N,01131.0000,E,1,08,0.9,545.4,M,46.9,M,,",
    "GNRMC,123519.00,A,4807.0380,N,01131.0000,E,022.4,084.4,120626,003.1,W,A",
    "GNGSA,A,3,04,05,09,12,,,,,,,,,2.5,1.3,2.1,1",
    "GPGSV,2,1,05,04,45,120,40,05,30,200,35,09,10,045,20,12,60,300,45",
    "GPGSV,1,1,01,04,45,120,44,8","GNVTG,054.7,T,034.4,M,005.5,N,010.2,K,A","GNACCURACY,3.0,1.5,2.5,4.0"};
  static const char Values[]={0,',','.','*','$','-','9','0','A','N',(char)0xff};
  static char Copy[320]; uint32_t B,I,V,L;
  NtFresh();
  for (B=0;B<sizeof(Bodies)/sizeof(Bodies[0]);B++) {
    NtSentence(Bodies[B]); L=NtLength(NtLine);
    for (I=0;I<L;I++) for (V=0;V<sizeof(Values);V++) {
      uint32_t K; for (K=0;K<=L;K++) Copy[K]=NtLine[K];
      Copy[I]=Values[V];
      (void)GnNmeaSentence(&NtN,Copy,L,NtNow); NtNow+=97;
      GnNmeaTick(&NtN,NtNow); (void)GnNmeaTake(&NtN,&NtFix);
    }
  }
  CHECK(NtN.Sentences>1000);
}
#endif

static void NmeaTests(void) {
  NtFullEpochTest();
  NtHemisphereTest();
  NtInvalidTest();
  NtNoFixTest();
  NtPartialTest();
  NtRolloverTest();
  NtSpeedTest();
  NtSatelliteTest();
#ifdef GN_NMEA_MUTATE
  NtMutateTest();
#endif
}
