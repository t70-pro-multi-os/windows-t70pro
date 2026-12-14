// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_GNSS_NMEA_H
#define MTK_GNSS_NMEA_H
/*
 * NMEA output of the stock MNL engine, assembled into one fix per epoch.
 *
 * libmnl prints (strings in the stock image): $xxGGA, $xxRMC, $xxGSA,
 * $xxGSV, $xxVTG and $xxACCURACY for the talkers GP, GL, GA, BD and GN,
 * plus $PMTK proprietary sentences that this module ignores. The
 * ACCURACY sentence carries four numbers; the first is the horizontal
 * accuracy that stock mnld hands to Android as Location accuracy, which
 * Android defines at 68 percent confidence. The other three are kept but
 * not published, because their order is not established from the stock
 * strings alone. libmnl prints the placeholder 8960.0000,N for "no
 * position"; 60 minutes is rejected as an invalid coordinate.
 *
 * Epochs: sentences of one epoch arrive in one burst. A new epoch starts
 * when a GGA or RMC carries a different UTC time of day than the epoch
 * being collected, or when GN_NMEA_EPOCH_GAP_MS passed since the last
 * sentence. A finished epoch becomes a fix only when it has a valid
 * position and an absolute UTC time. RMC supplies the date; an epoch
 * without RMC takes the date of the last RMC and moves to the next day
 * when its time of day wrapped (more than 12 hours earlier). Two-digit
 * RMC years are 2000..2099.
 *
 * Satellites: (Android constellation << 16) | SVID, as the provider
 * publishes them. GSV groups that are incomplete at the end of an epoch
 * are dropped, like stock mnld does. One satellite reported on several
 * signals (NMEA 4.10 signal id) is coalesced: strongest C/N0 wins and
 * used-in-fix is ORed. GSA PRNs mark satellites used.
 *
 * Not thread-safe: the owner serializes every call. No allocation, I/O,
 * CRT or OS call.
 */
#include <stdint.h>

#define GN_NMEA_MAX 255U            /* one sentence without CR LF */
#define GN_NMEA_FIELDS 40U
#define GN_NMEA_EPOCH_GAP_MS 250U
#define GN_NMEA_MAX_SATELLITES 64U  /* GNSS_MAXSATELLITE */
#define GN_NMEA_MIN_UTC_MS INT64_C(1577836800000) /* engine time before the year 2020 is not a fix */

/* Android GnssConstellationType values. */
#define GN_CONST_GPS 1U
#define GN_CONST_SBAS 2U
#define GN_CONST_GLONASS 3U
#define GN_CONST_QZSS 4U
#define GN_CONST_BEIDOU 5U
#define GN_CONST_GALILEO 6U
#define GN_CONST_IRNSS 7U

/* GN_FIX.Flags */
#define GN_FIX_POSITION 0x0001U
#define GN_FIX_UTC 0x0002U
#define GN_FIX_MSL 0x0004U
#define GN_FIX_ELLIPSOID 0x0008U
#define GN_FIX_SPEED 0x0010U
#define GN_FIX_HEADING 0x0020U
#define GN_FIX_HDOP 0x0040U
#define GN_FIX_PDOP 0x0080U
#define GN_FIX_VDOP 0x0100U
#define GN_FIX_ACCURACY68 0x0200U
#define GN_FIX_SATELLITES 0x0400U
#define GN_FIX_DATE_INFERRED 0x0800U
#define GN_FIX_2D 0x1000U
#define GN_FIX_FROM_GGA 0x2000U
#define GN_FIX_LEAP_SECOND 0x4000U

/* GN_SATELLITE.Flags */
#define GN_SAT_ELEVATION 0x1U
#define GN_SAT_AZIMUTH 0x2U
#define GN_SAT_CN0 0x4U
#define GN_SAT_USED 0x8U

typedef struct {
  uint16_t Constellation, Svid;
  uint32_t Flags;
  double Elevation, Azimuth, Cn0;
} GN_SATELLITE;

typedef struct {
  uint32_t Flags, SatelliteCount;
  uint64_t Tag;         /* owner value at GnNmeaReset */
  uint64_t Sequence;    /* strictly increasing per produced fix */
  uint64_t ArrivalMs;   /* owner clock when the epoch finished */
  int64_t UtcMs;        /* milliseconds since 1970-01-01 UTC */
  double Latitude, Longitude, AltitudeMsl, AltitudeEllipsoid;
  double Speed;         /* metres per second */
  double Heading;       /* degrees from true north, [0, 360) */
  double Hdop, Pdop, Vdop;
  double Accuracy68;    /* metres, 68 percent (ACCURACY field 1) */
  double AccuracyOther[3];
  uint32_t Quality, FixMode, SatellitesUsed, Reserved;
  GN_SATELLITE Satellites[GN_NMEA_MAX_SATELLITES];
} GN_FIX;

typedef enum {
  GnNmeaAccepted = 0,
  GnNmeaIgnored,        /* well formed but not a sentence this module uses */
  GnNmeaChecksum,
  GnNmeaMalformed
} GN_NMEA_RESULT;

typedef struct {
  uint32_t Have;        /* GN_EPOCH_* */
  uint32_t TodMs, HaveTod, Leap;
  /* GGA */
  double GgaLat, GgaLon, GgaHdop, GgaMsl, GgaGeoid;
  uint32_t GgaFlags, Quality, Used;
  /* RMC */
  double RmcLat, RmcLon, RmcSpeedKnots, RmcCourse;
  uint32_t RmcFlags;
  int64_t RmcDay;
  /* GSA */
  double Pdop, Hdop, Vdop;
  uint32_t GsaFlags, FixMode, UsedCount;
  uint16_t UsedC[GN_NMEA_MAX_SATELLITES], UsedS[GN_NMEA_MAX_SATELLITES];
  /* GSV */
  uint32_t SatCount, GroupCount;
  GN_SATELLITE Sat[GN_NMEA_MAX_SATELLITES];
  uint8_t SatGroup[GN_NMEA_MAX_SATELLITES];
  struct { uint32_t Key, Total, Next, Bad; } Group[16];
  /* VTG */
  double VtgCourse, VtgSpeedKmh;
  uint32_t VtgFlags;
  /* ACCURACY */
  double Accuracy[4];
  uint32_t AccuracyCount;
} GN_NMEA_EPOCH;

typedef struct {
  uint32_t Initialized, Collecting, HaveDate, HaveFix;
  uint64_t Tag, Sequence, LastArrivalMs;
  int64_t LastDay;
  uint32_t LastTodMs;
  GN_NMEA_EPOCH Epoch;
  GN_FIX Fix;           /* latest finished fix, valid while HaveFix */
  /* counters for the diagnostic record */
  uint32_t Sentences, Accepted, Ignored, Checksum, Malformed, Unchecked;
  uint32_t Epochs, Fixes, NoFix, NoDate, Replaced, GsvDropped;
} GN_NMEA;

void GnNmeaInit(GN_NMEA *N);
/* Forget the partial epoch and any unread fix; new fixes carry Tag.
 * Counters and the date memory survive. */
void GnNmeaReset(GN_NMEA *N, uint64_t Tag);
/* One sentence as libmnl emitted it: '$', fields, optional '*hh'.
 * Trailing CR/LF is tolerated. A present checksum must match. */
GN_NMEA_RESULT GnNmeaSentence(GN_NMEA *N, const char *Sentence, uint32_t Length, uint64_t NowMs);
/* Finish the collected epoch when GN_NMEA_EPOCH_GAP_MS passed. */
void GnNmeaTick(GN_NMEA *N, uint64_t NowMs);
/* Move the latest fix out; returns 0 when none is waiting. */
int GnNmeaTake(GN_NMEA *N, GN_FIX *Fix);
/* Exposed for tests: NMEA PRN to (constellation, SVID). */
int GnNmeaSatelliteKey(uint32_t Talker, uint32_t SystemId, uint32_t Prn, uint16_t *Constellation, uint16_t *Svid);
/* Talker codes used by GnNmeaSatelliteKey. */
#define GN_TALKER_GP 1U
#define GN_TALKER_GL 2U
#define GN_TALKER_GA 3U
#define GN_TALKER_BD 4U
#define GN_TALKER_GQ 5U
#define GN_TALKER_GI 6U
#define GN_TALKER_GN 7U
#endif
