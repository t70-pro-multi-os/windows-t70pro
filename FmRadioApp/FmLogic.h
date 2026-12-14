// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef FM_LOGIC_H
#define FM_LOGIC_H
/*
 * Portable logic of the FM radio app: no Windows calls, no C library.
 * The same code runs in the app, in the host tests and in the ARM64 test
 * image. Frequencies are in kHz; text is UTF-16 (FmChar), NUL terminated.
 */
#include "FmTypes.h"

/* ---- small helpers ---- */
void FmZero(void *p, size_t n);
void FmCopy(void *d, const void *s, size_t n);
size_t FmStrLen(const FmChar *s);
int FmStrEq(const FmChar *a, const FmChar *b);
int FmStrEqNoCase(const FmChar *a, const FmChar *b); /* ASCII letters only */
size_t FmStrCopy(FmChar *d, size_t cap, const FmChar *s);
size_t FmAsciiCopy(FmChar *d, size_t cap, const char *s);
size_t FmFormatUInt(FmChar *d, size_t cap, uint32_t v);

/* ---- band and channel raster ----
 * Channels are MinKHz + n * SpacingKHz. The default band is the stock
 * app's: 87.5 to 108.0 MHz in 100 kHz steps, starting at 100.0 MHz;
 * 50 kHz steps only when the receiver reports MTK_FM_CAP_SPACING_50.
 * A 200 kHz raster from 87.5 MHz gives the odd channels (88.1, 89.1 ...). */
#define FM_DEFAULT_MIN_KHZ 87500u
#define FM_DEFAULT_MAX_KHZ 108000u
#define FM_DEFAULT_SPACING_KHZ 100u
#define FM_DEFAULT_FREQUENCY_KHZ 100000u

typedef struct {
    uint32_t MinKHz;
    uint32_t MaxKHz;
    uint32_t SpacingKHz;
} FmBand;

/* Default band clamped to the receiver limits (0 = unknown) and aligned to
 * the raster. Spacing 50 falls back to 100 when unsupported; spacing other
 * than 50/100/200 falls back to 100. */
void FmBandMake(FmBand *band, uint32_t hwMinKHz, uint32_t hwMaxKHz, uint32_t spacingKHz, int spacing50);
uint32_t FmBandSnap(const FmBand *band, uint32_t kHz);        /* nearest channel, clamped */
int FmBandIsChannel(const FmBand *band, uint32_t kHz);
uint32_t FmBandStep(const FmBand *band, uint32_t kHz, int up); /* wraps at the edges */
uint32_t FmBandChannels(const FmBand *band);

/* "99.9", "87.55": one decimal, more only when the frequency needs it. */
size_t FmFormatMHz(FmChar *out, size_t cap, uint32_t kHz);

enum {
    FM_PARSE_OK = 0,
    FM_PARSE_EMPTY,
    FM_PARSE_INVALID,
    FM_PARSE_OUT_OF_BAND
};
/* Direct entry: "99.9", "99,9", "99.9 MHz", "999" (tenths of MHz), "99900"
 * (kHz) or "100" (MHz). The result is snapped to the raster. */
int FmParseFrequency(const FmChar *text, const FmBand *band, uint32_t *kHz);

/* 0..4 bars from the receiver RSSI in dBm. */
uint32_t FmSignalBars(int32_t rssiDbm);

/* ---- text ---- */
/* RDS bytes (IEC 62106 basic character table) to UTF-16. Stops at NUL, at
 * 0x0D (end of radio text) or after maxBytes; line breaks become spaces,
 * other control codes are dropped, spaces are trimmed and collapsed. */
size_t FmRdsToText(FmChar *out, size_t cap, const char *bytes, size_t maxBytes);
/* A user-given name: control characters removed, spaces trimmed and
 * collapsed, cut to cap - 1 units without splitting a surrogate pair. */
size_t FmCleanName(FmChar *out, size_t cap, const FmChar *in);
size_t FmUtf8ToUtf16(FmChar *out, size_t cap, const char *s, size_t n);
size_t FmUtf16ToUtf8(char *out, size_t cap, const FmChar *s);

/* ---- stations ---- */
#define FM_STATIONS_MAX 128u
#define FM_NAME_CHARS 33u
#define FM_PS_CHARS 9u
#define FM_STATION_FAVORITE 0x1u

typedef struct {
    uint32_t FrequencyKHz;
    uint32_t Flags;
    FmChar Name[FM_NAME_CHARS]; /* user-given name, may be empty */
    FmChar Ps[FM_PS_CHARS];     /* last RDS program service name seen */
} FmStation;

typedef struct {
    uint32_t Count;
    FmStation Items[FM_STATIONS_MAX]; /* sorted by frequency, no duplicates */
} FmStationList;

int FmStationsFind(const FmStationList *list, uint32_t kHz);
int FmStationsAdd(FmStationList *list, uint32_t kHz);           /* index; -1 when full */
int FmStationsSetFavorite(FmStationList *list, uint32_t kHz, int on);
int FmStationsIsFavorite(const FmStationList *list, uint32_t kHz);
int FmStationsRename(FmStationList *list, uint32_t kHz, const FmChar *name);
int FmStationsRemove(FmStationList *list, uint32_t kHz);
int FmStationsSetPs(FmStationList *list, uint32_t kHz, const FmChar *ps); /* 1 when changed */
/* A scan replaces the found stations: favorites and named stations stay,
 * other stations not found again go, found channels in the band are added. */
void FmStationsApplyScan(FmStationList *list, const FmBand *band, const ULONG *found, uint32_t count);
const FmChar *FmStationLabel(const FmStation *station); /* name, else PS, else "" */

/* ---- settings file ----
 * UTF-8 text, one item per line; unknown lines are ignored so older and
 * newer versions read each other's files:
 *   FmRadio 1
 *   frequency 99900
 *   volume 60
 *   mono 0
 *   spacing 100
 *   deemphasis 75
 *   favorites-only 0
 *   output <endpoint id or empty for the default device>
 *   station <kHz> <flags>\t<name>\t<ps>
 */
#define FM_ENDPOINT_ID_CHARS 256u
#define FM_SETTINGS_MAX_BYTES 65536u

typedef struct {
    uint32_t FrequencyKHz;
    uint32_t VolumePercent;
    uint32_t Mono;
    uint32_t SpacingKHz;
    uint32_t DeemphasisUs; /* 75 (Korea, the Americas) or 50 (elsewhere) */
    uint32_t FavoritesOnly;
    FmChar OutputId[FM_ENDPOINT_ID_CHARS];
} FmSettings;

void FmSettingsDefault(FmSettings *settings);
size_t FmSettingsSave(char *out, size_t cap, const FmSettings *settings, const FmStationList *list);
int FmSettingsLoad(const char *data, size_t length, FmSettings *settings, FmStationList *list);

/* ---- audio ring between the capture and render streams ----
 * Frames are opaque (FrameBytes each). Reading starts once Target frames
 * are queued (and again after an underrun). Above High the oldest frames
 * are dropped down to Target, which bounds the delay when the two device
 * clocks drift apart. */
typedef struct {
    uint8_t *Buffer;
    uint32_t FrameBytes;
    uint32_t Capacity;
    uint32_t Read;
    uint32_t Count;
    uint32_t Target;
    uint32_t High;
    uint32_t Priming;
    uint64_t Dropped;
    uint64_t Underruns;
} FmRing;

int FmRingInit(FmRing *ring, void *storage, uint32_t storageBytes, uint32_t frameBytes,
               uint32_t targetFrames, uint32_t highFrames);
void FmRingReset(FmRing *ring);
uint32_t FmRingWrite(FmRing *ring, const void *frames, uint32_t count); /* NULL = silence; returns dropped */
uint32_t FmRingRead(FmRing *ring, void *out, uint32_t count);          /* frames copied */

/* ---- audio endpoints ---- */
#define FM_FLOW_RENDER 0u
#define FM_FLOW_CAPTURE 1u
#define FM_STATE_ACTIVE 0x1u
#define FM_STATE_DISABLED 0x2u
#define FM_STATE_NOTPRESENT 0x4u
#define FM_STATE_UNPLUGGED 0x8u
#define FM_FORM_HEADPHONES 3u
#define FM_FORM_HEADSET 5u
#define FM_JACKS_MAX 4u
#define FM_NAME_MAX 128u
#define FM_ADAPTER_CHARS 200u

typedef struct {
    uint32_t ConnectionType; /* EPcxConnectionType */
    uint32_t PortConnection; /* EPxcPortConnection */
    uint32_t IsConnected;
} FmJack;

typedef struct {
    uint32_t Flow;
    uint32_t State;
    uint32_t FormFactor;
    uint32_t HasJackSubType;
    uint8_t JackSubType[16];       /* GUID bytes as stored in memory */
    uint32_t JackInfoValid;
    uint32_t JackCount;
    FmJack Jacks[FM_JACKS_MAX];
    FmChar Id[FM_ENDPOINT_ID_CHARS];
    FmChar Name[FM_NAME_MAX];      /* endpoint name (PKEY_Device_DeviceDesc) */
    FmChar Adapter[FM_ADAPTER_CHARS]; /* device instance of the audio adapter, '#' separated */
} FmEndpointInfo;

extern const uint8_t FmGuidKsNodeFmRx[16];
extern const uint8_t FmGuidKsNodeLineConnector[16];
extern const uint8_t FmGuidKsNodeHeadphones[16];
extern const uint8_t FmGuidKsNodeHeadset[16];

/* The FM capture endpoint (MtkAudio, Windows/MtkAudio/FM-AUDIO-PATH.md):
 * a capture endpoint whose PKEY_AudioEndpoint_JackSubType is
 * KSNODETYPE_FM_RX. Only if Windows creates none: the capture endpoint of
 * the MtkAudio adapter (ACPI\HANA6793) whose JackSubType is
 * KSNODETYPE_LINE_CONNECTOR; MtkAudio has no other line input. The name is
 * never used: it is localizable and the user can rename it.
 * FmEndpointFmMatch: 2 FM_RX, 1 the line-input fallback, 0 neither. */
#define FM_AUDIO_ADAPTER_PREFIX "ACPI#HANA6793#"
enum { FM_ENDPOINT_FOUND = 0, FM_ENDPOINT_INACTIVE, FM_ENDPOINT_NONE };
int FmEndpointFmMatch(const FmEndpointInfo *ep);
/* Index of the active FM capture endpoint or -1. *status is
 * FM_ENDPOINT_INACTIVE when the only match is disabled or unplugged. When
 * several match equally, the lowest endpoint ID wins. */
int FmSelectFmEndpoint(const FmEndpointInfo *eps, uint32_t count, int *status);

enum { FM_ANTENNA_PRESENT = 0, FM_ANTENNA_ABSENT, FM_ANTENNA_UNKNOWN };
/* Adapter instance ("ACPI#HANA6793#1") from IConnector::GetDeviceIdConnectedTo. */
size_t FmAdapterFromConnectedId(FmChar *out, size_t cap, const FmChar *connectedId);
int FmAdapterIsWired(const FmChar *adapter);
int FmEndpointIsHeadphoneKind(const FmEndpointInfo *ep);
int FmEndpointHeadphoneConnected(const FmEndpointInfo *ep);
int FmHeadsetState(const FmEndpointInfo *eps, uint32_t count, int fmIndex);

#endif
