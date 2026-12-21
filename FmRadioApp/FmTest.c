// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Tests of the portable FM radio logic and controller against the fake
 * MtkFm device. Built twice: natively on the build host (with address and
 * undefined-behaviour checks) and as an ARM64 Windows image that
 * Windows/test-request.py runs under emulation. The result is the line of
 * the first failed check, or 0.
 */
#include "FmFake.h"

#ifdef FM_TEST_HOST
#include <stdio.h>
#endif

#ifdef FM_TEST_PE
__declspec(dllexport) volatile uint32_t FmRadioAppAssertionCount;
#define FM_ASSERTIONS FmRadioAppAssertionCount
#else
static uint32_t FmAssertionsRun;
#define FM_ASSERTIONS FmAssertionsRun
#endif
static uint32_t FmFirstFailure;

#ifdef FM_TEST_HOST
#define FM_REPORT(line) fprintf(stderr, "FmTest.c:%d: check failed\n", line)
#else
#define FM_REPORT(line) ((void)0)
#endif

#define CHECK(c)                                   \
    do {                                           \
        FM_ASSERTIONS++;                           \
        if (!(c)) {                                \
            FM_REPORT(__LINE__);                   \
            if (!FmFirstFailure)                   \
                FmFirstFailure = __LINE__;         \
        }                                          \
    } while (0)

static int Eq(const FmChar *a, const FmChar *b)
{
    return FmStrEq(a, b);
}

static int Bytes(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    size_t i;
    for (i = 0; i < n; i++)
        if (x[i] != y[i])
            return 0;
    return 1;
}

/* ---------------- band, format, parse ---------------- */

static void TestBand(void)
{
    FmBand b;
    FmBandMake(&b, 0, 0, 100, 0);
    CHECK(b.MinKHz == 87500 && b.MaxKHz == 108000 && b.SpacingKHz == 100);
    CHECK(FmBandChannels(&b) == 206);
    CHECK(FmBandSnap(&b, 99940) == 99900 && FmBandSnap(&b, 99950) == 100000);
    CHECK(FmBandSnap(&b, 50000) == 87500 && FmBandSnap(&b, 120000) == 108000);
    CHECK(FmBandIsChannel(&b, 99900) && !FmBandIsChannel(&b, 99950) && !FmBandIsChannel(&b, 87400));
    CHECK(FmBandStep(&b, 99900, 1) == 100000 && FmBandStep(&b, 99900, 0) == 99800);
    CHECK(FmBandStep(&b, 108000, 1) == 87500 && FmBandStep(&b, 87500, 0) == 108000);
    CHECK(FmBandStep(&b, 99950, 1) == 100000 && FmBandStep(&b, 99950, 0) == 99900);
    CHECK(FmBandStep(&b, 50000, 1) == 87500 && FmBandStep(&b, 50000, 0) == 108000);

    FmBandMake(&b, 0, 0, 50, 0); /* 50 kHz unsupported: 100 */
    CHECK(b.SpacingKHz == 100);
    FmBandMake(&b, 0, 0, 50, 1);
    CHECK(b.SpacingKHz == 50 && FmBandChannels(&b) == 411 && FmBandSnap(&b, 99960) == 99950);
    FmBandMake(&b, 0, 0, 30, 1);
    CHECK(b.SpacingKHz == 100);

    /* 200 kHz from 87.5 MHz: the odd channels used in Korea. */
    FmBandMake(&b, 0, 0, 200, 0);
    CHECK(b.MinKHz == 87500 && b.MaxKHz == 107900);
    CHECK(FmBandIsChannel(&b, 88100) && FmBandIsChannel(&b, 107700) && !FmBandIsChannel(&b, 88000));

    /* Receiver limits. */
    FmBandMake(&b, 76000, 95000, 100, 0);
    CHECK(b.MinKHz == 87500 && b.MaxKHz == 95000);
    FmBandMake(&b, 88050, 107950, 100, 0);
    CHECK(b.MinKHz == 88100 && b.MaxKHz == 107900);
    FmBandMake(&b, 64000, 76000, 100, 0); /* no overlap: the receiver's range */
    CHECK(b.MinKHz == 64000 && b.MaxKHz == 76000);
    FmBandMake(&b, 108000, 87500, 100, 0); /* nonsense limits are ignored */
    CHECK(b.MinKHz == 87500 && b.MaxKHz == 108000);
}

static void TestFormat(void)
{
    FmChar t[16];
    CHECK(FmFormatMHz(t, 16, 99900) == 4 && Eq(t, u"99.9"));
    CHECK(FmFormatMHz(t, 16, 100000) == 5 && Eq(t, u"100.0"));
    CHECK(FmFormatMHz(t, 16, 87550) == 5 && Eq(t, u"87.55"));
    CHECK(FmFormatMHz(t, 16, 87505) == 6 && Eq(t, u"87.505"));
    CHECK(FmFormatMHz(t, 4, 99900) == 0);
    CHECK(FmFormatUInt(t, 16, 0) == 1 && Eq(t, u"0"));
    CHECK(FmFormatUInt(t, 16, 4294967295u) == 10 && Eq(t, u"4294967295"));
}

static void TestParse(void)
{
    FmBand b, b50;
    uint32_t k = 0;
    FmBandMake(&b, 0, 0, 100, 0);
    FmBandMake(&b50, 0, 0, 50, 1);
    CHECK(FmParseFrequency(u"99.9", &b, &k) == FM_PARSE_OK && k == 99900);
    CHECK(FmParseFrequency(u" 99,9 MHz ", &b, &k) == FM_PARSE_OK && k == 99900);
    CHECK(FmParseFrequency(u"89.1mhz", &b, &k) == FM_PARSE_OK && k == 89100);
    CHECK(FmParseFrequency(u"999", &b, &k) == FM_PARSE_OK && k == 99900);
    CHECK(FmParseFrequency(u"99900", &b, &k) == FM_PARSE_OK && k == 99900);
    CHECK(FmParseFrequency(u"100", &b, &k) == FM_PARSE_OK && k == 100000);
    CHECK(FmParseFrequency(u"88", &b, &k) == FM_PARSE_OK && k == 88000);
    CHECK(FmParseFrequency(u"107.95", &b, &k) == FM_PARSE_OK && k == 108000);
    CHECK(FmParseFrequency(u"87.55", &b50, &k) == FM_PARSE_OK && k == 87550);
    CHECK(FmParseFrequency(u"\uFF19\uFF19\uFF0E\uFF19", &b, &k) == FM_PARSE_OK && k == 99900);
    CHECK(FmParseFrequency(u"", &b, &k) == FM_PARSE_EMPTY);
    CHECK(FmParseFrequency(u"   ", &b, &k) == FM_PARSE_EMPTY);
    CHECK(FmParseFrequency(u"abc", &b, &k) == FM_PARSE_INVALID);
    CHECK(FmParseFrequency(u".", &b, &k) == FM_PARSE_INVALID);
    CHECK(FmParseFrequency(u"99.9999", &b, &k) == FM_PARSE_INVALID);
    CHECK(FmParseFrequency(u"99.9 kHz", &b, &k) == FM_PARSE_INVALID);
    CHECK(FmParseFrequency(u"1234567", &b, &k) == FM_PARSE_INVALID);
    CHECK(FmParseFrequency(u"120", &b, &k) == FM_PARSE_OUT_OF_BAND);
    CHECK(FmParseFrequency(u"80.0", &b, &k) == FM_PARSE_OUT_OF_BAND);
    CHECK(FmParseFrequency(u"5000.1", &b, &k) == FM_PARSE_OUT_OF_BAND);
    CHECK(FmSignalBars(-50) == 4 && FmSignalBars(-65) == 4 && FmSignalBars(-70) == 3 && FmSignalBars(-85) == 2 &&
          FmSignalBars(-95) == 1 && FmSignalBars(-96) == 0);
}

/* ---------------- text ---------------- */

static void TestText(void)
{
    FmChar t[70], tiny[4];
    char u8[64];
    static const char rt[] = "  Now:\x0D trailing";
    static const char ctl[] = "A\x01" "B\x0A\x0A" "C\x7F" "D\x1F";
    static const char high[] = "\x91\x24\x5E\x60\x7E\xA9\xFF";

    CHECK(FmRdsToText(t, 70, "KBS COOL", 8) == 8 && Eq(t, u"KBS COOL"));
    CHECK(FmRdsToText(t, 70, " MBC  FM ", 9) == 6 && Eq(t, u"MBC FM"));
    CHECK(FmRdsToText(t, 70, rt, sizeof rt) == 4 && Eq(t, u"Now:"));
    CHECK(FmRdsToText(t, 70, ctl, sizeof ctl) == 5 && Eq(t, u"AB CD"));
    CHECK(FmRdsToText(t, 70, high, sizeof high) == 6 && Eq(t, u"\u00E4\u00A4\u2015\u2016\u203E\u20AC"));
    CHECK(FmRdsToText(t, 70, "ABCDEFGHIJ", 4) == 4 && Eq(t, u"ABCD"));
    CHECK(FmRdsToText(tiny, 4, "ABCDEF", 6) == 3 && Eq(tiny, u"ABC"));
    CHECK(FmRdsToText(tiny, 4, "AB CD", 5) == 2 && Eq(tiny, u"AB"));
    CHECK(FmRdsToText(t, 70, "", 1) == 0 && t[0] == 0);
    CHECK(FmRdsToText(t, 0, "A", 1) == 0);

    CHECK(FmCleanName(t, 70, u"\t KBS\n\n \u3000Cool\u00A0FM  ") == 11 && Eq(t, u"KBS Cool FM"));
    CHECK(FmCleanName(t, 70, u"A\x01" u"B\x85" u"C\xFEFF") == 3 && Eq(t, u"ABC"));
    CHECK(FmCleanName(t, 70, u"x\xD83D\xDE00y") == 4 && t[1] == 0xD83D && t[2] == 0xDE00);
    CHECK(FmCleanName(t, 70, u"x\xD83Dy\xDE00z") == 3 && Eq(t, u"xyz"));
    CHECK(FmCleanName(tiny, 4, u"ab\xD83D\xDE00") == 2 && Eq(tiny, u"ab"));
    CHECK(FmCleanName(tiny, 4, u"a\xD83D\xDE00") == 3 && tiny[1] == 0xD83D);

    CHECK(FmUtf16ToUtf8(u8, sizeof u8, u"FM \uB77C\uB514\uC624") == 12);
    CHECK(Bytes(u8, "FM \xEB\x9D\xBC\xEB\x94\x94\xEC\x98\xA4", 13));
    CHECK(FmUtf8ToUtf16(t, 70, u8, 12) == 6 && Eq(t, u"FM \uB77C\uB514\uC624"));
    CHECK(FmUtf8ToUtf16(t, 70, "\xF0\x9F\x98\x80", 4) == 2 && t[0] == 0xD83D && t[1] == 0xDE00);
    CHECK(FmUtf16ToUtf8(u8, sizeof u8, u"\xD83D\xDE00") == 4 && Bytes(u8, "\xF0\x9F\x98\x80", 4));
    CHECK(FmUtf8ToUtf16(t, 70, "a\xC0\xAF" "b\xED\xA0\x80" "c\xE2\x82", 10) == 7);
    CHECK(t[0] == 'a' && t[1] == 0xFFFD && t[2] == 0xFFFD && t[3] == 'b' && t[4] == 0xFFFD);
    CHECK(t[5] == 'c' && t[6] == 0xFFFD);
    CHECK(FmUtf16ToUtf8(u8, sizeof u8, u"\xDC00") == 3 && Bytes(u8, "\xEF\xBF\xBD", 3));
    CHECK(FmUtf16ToUtf8(u8, 3, u"\uB77C") == 0 && u8[0] == 0);
    CHECK(FmUtf8ToUtf16(tiny, 2, "AB", 2) == 1 && Eq(tiny, u"A"));
}

/* ---------------- stations and settings ---------------- */

static FmStationList Stations, Loaded;
static FmSettings Settings, LoadedSettings;
static char Saved[FM_SETTINGS_MAX_BYTES];

static void TestStations(void)
{
    FmBand b;
    static const ULONG found[] = {91900, 89100, 107700, 120000, 99950};
    uint32_t i;

    FmZero(&Stations, sizeof Stations);
    CHECK(FmStationsAdd(&Stations, 95900) == 0);
    CHECK(FmStationsAdd(&Stations, 89100) == 0);
    CHECK(FmStationsAdd(&Stations, 107700) == 2);
    CHECK(FmStationsAdd(&Stations, 95900) == 1 && Stations.Count == 3);
    CHECK(FmStationsSetFavorite(&Stations, 93100, 1) == 1 && Stations.Count == 4);
    CHECK(FmStationsIsFavorite(&Stations, 93100) && !FmStationsIsFavorite(&Stations, 95900));
    CHECK(FmStationsSetFavorite(&Stations, 93100, 0) == 1 && !FmStationsIsFavorite(&Stations, 93100));
    CHECK(FmStationsSetFavorite(&Stations, 88000, 0) == -1 && Stations.Count == 4);
    CHECK(FmStationsRename(&Stations, 95900, u"  Classic\tFM ") == 2 && Eq(Stations.Items[2].Name, u"Classic FM"));
    CHECK(FmStationsRename(&Stations, 88000, u"x") == -1);
    CHECK(FmStationsSetPs(&Stations, 89100, u"KBS 1FM") == 1);
    CHECK(FmStationsSetPs(&Stations, 89100, u"KBS 1FM") == 0);
    CHECK(FmStationsSetPs(&Stations, 89100, u"") == 0 && Eq(Stations.Items[0].Ps, u"KBS 1FM"));
    CHECK(FmStationsSetPs(&Stations, 88000, u"X") == 0);
    CHECK(Eq(FmStationLabel(&Stations.Items[0]), u"KBS 1FM") && Eq(FmStationLabel(&Stations.Items[2]), u"Classic FM"));
    CHECK(FmStationLabel(&Stations.Items[1])[0] == 0);
    for (i = 1; i < Stations.Count; i++)
        CHECK(Stations.Items[i - 1].FrequencyKHz < Stations.Items[i].FrequencyKHz);

    /* Scan: favorites and named stations stay, the rest is replaced. */
    FmStationsSetFavorite(&Stations, 103500, 1);
    FmBandMake(&b, 0, 0, 100, 0);
    FmStationsApplyScan(&Stations, &b, found, 5);
    CHECK(Stations.Count == 6);
    CHECK(Stations.Items[0].FrequencyKHz == 89100 && Stations.Items[0].Ps[0] == 0);
    CHECK(Stations.Items[1].FrequencyKHz == 91900 && Stations.Items[2].FrequencyKHz == 95900);
    CHECK(Eq(Stations.Items[2].Name, u"Classic FM"));
    CHECK(Stations.Items[3].FrequencyKHz == 100000); /* off-raster result snapped */
    CHECK(Stations.Items[4].FrequencyKHz == 103500 && (Stations.Items[4].Flags & FM_STATION_FAVORITE));
    CHECK(Stations.Items[5].FrequencyKHz == 107700);
    CHECK(FmStationsFind(&Stations, 93100) < 0);

    CHECK(FmStationsRemove(&Stations, 95900) == 1 && Stations.Count == 5 && FmStationsFind(&Stations, 95900) < 0);
    CHECK(FmStationsRemove(&Stations, 95900) == 0);

    FmZero(&Stations, sizeof Stations);
    for (i = 0; i < FM_STATIONS_MAX; i++)
        CHECK(FmStationsAdd(&Stations, 87500 + 100 * i) == (int)i);
    CHECK(FmStationsAdd(&Stations, 200000) == -1 && FmStationsSetFavorite(&Stations, 1, 1) == -1);
    CHECK(FmStationsAdd(&Stations, 87500) == 0);
    FmStationsApplyScan(&Stations, &b, found, 5); /* nothing kept, three added */
    CHECK(Stations.Count == 4);
}

static void TestSettings(void)
{
    static const char legacy[] =
        "\xEF\xBB\xBF" "FmRadio 7\r\n"
        "frequency 89100\r\n"
        "volume 101\r\n"
        "mono 1\r\n"
        "spacing 30\r\n"
        "deemphasis 60\r\n"
        "future-key whatever\r\n"
        "station 91900 1\r\n"
        "station 91900 0\tSecond\tPS\r\n"
        "station 300000 1\tbad\t\r\n"
        "station x 1\r\n"
        "station 95900\r\n"
        "frequency 1\r\n"
        "frequency 99900x\r\n";
    size_t n;
    FmSettingsDefault(&Settings);
    FmZero(&Stations, sizeof Stations);
    Settings.FrequencyKHz = 91900;
    Settings.VolumePercent = 35;
    Settings.Mono = 1;
    Settings.SpacingKHz = 200;
    CHECK(Settings.DeemphasisUs == 75);
    Settings.DeemphasisUs = 50;
    Settings.FavoritesOnly = 1;
    FmStrCopy(Settings.OutputId, FM_ENDPOINT_ID_CHARS, u"{0.0.0.00000000}.{8a1f-\uD55C}");
    FmStationsSetFavorite(&Stations, 89100, 1);
    FmStationsRename(&Stations, 89100, u"KBS \uCFE8FM");
    FmStationsAdd(&Stations, 107700);
    FmStationsSetPs(&Stations, 107700, u"TBS eFM");
    n = FmSettingsSave(Saved, sizeof Saved, &Settings, &Stations);
    CHECK(n > 0 && Saved[n] == 0);
    CHECK(Bytes(Saved, "FmRadio 1\nfrequency 91900\nvolume 35\nmono 1\nspacing 200\ndeemphasis 50\nfavorites-only 1\n",
                84));
    CHECK(FmSettingsLoad(Saved, n, &LoadedSettings, &Loaded) == 1);
    CHECK(LoadedSettings.FrequencyKHz == 91900 && LoadedSettings.VolumePercent == 35 && LoadedSettings.Mono == 1);
    CHECK(LoadedSettings.SpacingKHz == 200 && LoadedSettings.FavoritesOnly == 1 && LoadedSettings.DeemphasisUs == 50);
    CHECK(Eq(LoadedSettings.OutputId, Settings.OutputId));
    CHECK(Loaded.Count == 2 && Loaded.Items[0].FrequencyKHz == 89100 && Loaded.Items[0].Flags == FM_STATION_FAVORITE);
    CHECK(Eq(Loaded.Items[0].Name, u"KBS \uCFE8FM") && Loaded.Items[0].Ps[0] == 0);
    CHECK(Loaded.Items[1].Flags == 0 && Loaded.Items[1].Name[0] == 0 && Eq(Loaded.Items[1].Ps, u"TBS eFM"));
    CHECK(FmSettingsSave(Saved, 40, &Settings, &Stations) == 0);

    CHECK(FmSettingsLoad(legacy, sizeof legacy - 1, &LoadedSettings, &Loaded) == 1);
    CHECK(LoadedSettings.FrequencyKHz == 89100 && LoadedSettings.VolumePercent == 60);
    CHECK(LoadedSettings.Mono == 1 && LoadedSettings.SpacingKHz == 100 && LoadedSettings.DeemphasisUs == 75);
    CHECK(Loaded.Count == 2 && Loaded.Items[0].FrequencyKHz == 91900 && Loaded.Items[0].Flags == FM_STATION_FAVORITE);
    CHECK(Eq(Loaded.Items[0].Name, u"Second") && Eq(Loaded.Items[0].Ps, u"PS"));
    CHECK(Loaded.Items[1].FrequencyKHz == 95900);

    CHECK(FmSettingsLoad("frequency 89100\n", 16, &LoadedSettings, &Loaded) == 0);
    CHECK(LoadedSettings.FrequencyKHz == FM_DEFAULT_FREQUENCY_KHZ && Loaded.Count == 0);
    CHECK(FmSettingsLoad("FmRadio x\n", 10, &LoadedSettings, &Loaded) == 0);
    CHECK(FmSettingsLoad("", 0, &LoadedSettings, &Loaded) == 0);
    CHECK(FmSettingsLoad(Saved, FM_SETTINGS_MAX_BYTES + 1, &LoadedSettings, &Loaded) == 0);
}

/* ---------------- ring ---------------- */

static uint8_t RingStore[64];

static void TestRing(void)
{
    FmRing r;
    uint8_t in[40], out[40];
    uint32_t i;
    for (i = 0; i < sizeof in; i++)
        in[i] = (uint8_t)(i + 1);
    CHECK(!FmRingInit(&r, RingStore, sizeof RingStore, 4, 0, 4));
    CHECK(!FmRingInit(&r, RingStore, sizeof RingStore, 4, 5, 4));
    CHECK(!FmRingInit(&r, RingStore, sizeof RingStore, 4, 4, 17));
    CHECK(!FmRingInit(&r, RingStore, 3, 4, 1, 1));
    CHECK(FmRingInit(&r, RingStore, sizeof RingStore, 4, 4, 12) && r.Capacity == 16);

    /* Priming: nothing until Target frames are queued. */
    CHECK(FmRingWrite(&r, in, 3) == 0 && FmRingRead(&r, out, 2) == 0);
    CHECK(FmRingWrite(&r, in + 12, 1) == 0 && r.Count == 4);
    CHECK(FmRingRead(&r, out, 2) == 2 && Bytes(out, in, 8) && r.Count == 2);
    /* Underrun: two frames, then priming again. */
    CHECK(FmRingRead(&r, out, 3) == 2 && Bytes(out, in + 8, 4) && Bytes(out + 4, in + 12, 4));
    CHECK(r.Underruns == 1 && r.Priming == 1 && FmRingRead(&r, out, 1) == 0);

    /* Above High: drop the oldest down to Target. */
    CHECK(FmRingWrite(&r, in, 10) == 0 && r.Count == 10);
    CHECK(FmRingWrite(&r, in, 3) == 9 && r.Count == 4);
    CHECK(FmRingRead(&r, out, 4) == 4 && Bytes(out, in + 4 * 9, 4) && Bytes(out + 4, in, 12));

    /* Wrap-around keeps the frame order. */
    FmRingReset(&r);
    CHECK(r.Count == 0 && r.Priming == 1);
    for (i = 0; i < 5; i++) {
        uint8_t got[24];
        CHECK(FmRingWrite(&r, in + 4 * i, 6) == 0);
        CHECK(FmRingRead(&r, got, 6) == 6 && Bytes(got, in + 4 * i, 24));
    }
    /* Silence and an oversized write. */
    FmRingReset(&r);
    CHECK(FmRingWrite(&r, 0, 4) == 0 && FmRingRead(&r, out, 4) == 4);
    CHECK(out[0] == 0 && out[15] == 0);
    CHECK(FmRingWrite(&r, in, 10) == 0);
    CHECK(FmRingWrite(&r, 0, 20) == 20 + 10 - 4 && r.Count == 4);
    CHECK(r.Dropped == 9 + 26);
}

/* ---------------- endpoints and headset ---------------- */

static FmEndpointInfo Eps[8];

static void Ep(FmEndpointInfo *e, uint32_t flow, uint32_t state, const uint8_t *subtype, uint32_t form,
               const FmChar *id, const FmChar *adapter)
{
    FmZero(e, sizeof *e);
    e->Flow = flow;
    e->State = state;
    e->FormFactor = form;
    if (subtype) {
        e->HasJackSubType = 1;
        FmCopy(e->JackSubType, subtype, 16);
    }
    FmStrCopy(e->Id, FM_ENDPOINT_ID_CHARS, id);
    FmStrCopy(e->Adapter, FM_ADAPTER_CHARS, adapter);
}

static void Jack(FmEndpointInfo *e, uint32_t type, uint32_t port, uint32_t connected)
{
    e->JackInfoValid = 1;
    e->Jacks[e->JackCount].ConnectionType = type;
    e->Jacks[e->JackCount].PortConnection = port;
    e->Jacks[e->JackCount].IsConnected = connected;
    e->JackCount++;
}

static void TestEndpoints(void)
{
    static const uint8_t mic[16] = {0xE1, 0x1B, 0xF2, 0xDF, 0x0F, 0xF7, 0xD0, 0x11,
                                    0xB9, 0x17, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96};
    FmChar a[FM_ADAPTER_CHARS];
    int status = -1, fm;

    CHECK(FmAdapterFromConnectedId(a, FM_ADAPTER_CHARS,
              u"{2}.\\\\?\\acpi#hana6793#1#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\mtktopologyfm") == 15);
    CHECK(Eq(a, u"acpi#hana6793#1"));
    CHECK(FmAdapterFromConnectedId(a, FM_ADAPTER_CHARS, u"{2}.\\\\?\\BTHENUM#{0000110b}_VID&0001#7&1#{6994ad04}\\x") == 31);
    CHECK(Eq(a, u"BTHENUM#{0000110b}_VID&0001#7&1") && !FmAdapterIsWired(a));
    CHECK(FmAdapterFromConnectedId(a, FM_ADAPTER_CHARS, u"\\\\?\\ROOT#MEDIA#0000") == 15 && Eq(a, u"ROOT#MEDIA#0000"));
    CHECK(FmAdapterFromConnectedId(a, FM_ADAPTER_CHARS, u"no device path") == 0 && a[0] == 0);
    CHECK(FmAdapterFromConnectedId(a, 4, u"\\\\?\\ACPI#X#1#{1}") == 0);
    CHECK(FmAdapterIsWired(u"ACPI#HANA6793#1") && FmAdapterIsWired(u"") && !FmAdapterIsWired(u"usb#vid_1234"));
    CHECK(!FmAdapterIsWired(u"SWD#MMDEVAPI#x") && !FmAdapterIsWired(u"BTHHFENUM#x"));

    /* The FM_RX endpoint; never the name. */
    Ep(&Eps[0], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, mic, 4, u"{0.0.1}.{c}", u"ACPI#HANA6793#1");
    Ep(&Eps[1], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, FmGuidKsNodeFmRx, 10, u"{0.0.1}.{f}", u"ACPI#HANA6793#1");
    Ep(&Eps[2], FM_FLOW_RENDER, FM_STATE_ACTIVE, FmGuidKsNodeFmRx, 1, u"{0.0.0}.{a}", u"ACPI#HANA6793#1");
    Ep(&Eps[3], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, 0, 10, u"{0.0.1}.{0}", u"ACPI#HANA6793#1");
    FmStrCopy(Eps[3].Name, FM_NAME_MAX, u"FM \uB77C\uB514\uC624");
    CHECK(FmEndpointFmMatch(&Eps[1]) == 2 && FmEndpointFmMatch(&Eps[2]) == 0 && FmEndpointFmMatch(&Eps[3]) == 0);
    CHECK(FmSelectFmEndpoint(Eps, 4, &status) == 1 && status == FM_ENDPOINT_FOUND);
    /* Disabled in the sound settings: reported, not used. */
    Eps[1].State = FM_STATE_DISABLED;
    CHECK(FmSelectFmEndpoint(Eps, 4, &status) == -1 && status == FM_ENDPOINT_INACTIVE);
    Eps[1].State = FM_STATE_NOTPRESENT;
    CHECK(FmSelectFmEndpoint(Eps, 4, &status) == -1 && status == FM_ENDPOINT_NONE);
    /* Line-input fallback only on the MtkAudio adapter; FM_RX wins over it. */
    Ep(&Eps[4], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, FmGuidKsNodeLineConnector, 2, u"{0.0.1}.{l}", u"USB#VID_1#2");
    CHECK(FmSelectFmEndpoint(Eps, 5, &status) == -1 && status == FM_ENDPOINT_NONE);
    Ep(&Eps[4], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, FmGuidKsNodeLineConnector, 2, u"{0.0.1}.{l}", u"acpi#hana6793#1");
    CHECK(FmSelectFmEndpoint(Eps, 5, &status) == 4 && status == FM_ENDPOINT_FOUND);
    Ep(&Eps[4], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, FmGuidKsNodeLineConnector, 2, u"{0.0.1}.{l}", u"acpi#hana67ad#0");
    CHECK(FmSelectFmEndpoint(Eps, 5, &status) == 4 && status == FM_ENDPOINT_FOUND);
    Eps[1].State = FM_STATE_ACTIVE;
    CHECK(FmSelectFmEndpoint(Eps, 5, &status) == 1);
    /* Two equal matches: the lowest ID, whatever the order. */
    Ep(&Eps[5], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, FmGuidKsNodeFmRx, 10, u"{0.0.1}.{b}", u"ACPI#HANA6793#1");
    CHECK(FmSelectFmEndpoint(Eps, 6, &status) == 5);
    CHECK(FmSelectFmEndpoint(Eps, 0, &status) == -1 && status == FM_ENDPOINT_NONE);

    /* Headset: wired headphone kind, connected jack, not the FM endpoint. */
    Ep(&Eps[0], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, FmGuidKsNodeFmRx, 10, u"{fm}", u"ACPI#HANA6793#1");
    Jack(&Eps[0], 0, 1, 1); /* integrated, always connected */
    Ep(&Eps[1], FM_FLOW_RENDER, FM_STATE_ACTIVE, 0, 1, u"{spk}", u"ACPI#HANA6793#1");
    fm = 0;
    CHECK(FmHeadsetState(Eps, 2, fm) == FM_ANTENNA_UNKNOWN);
    Ep(&Eps[2], FM_FLOW_RENDER, FM_STATE_UNPLUGGED, 0, FM_FORM_HEADPHONES, u"{hp}", u"ACPI#HANA6793#1");
    CHECK(FmHeadsetState(Eps, 3, fm) == FM_ANTENNA_ABSENT);
    Eps[2].State = FM_STATE_ACTIVE;
    CHECK(FmHeadsetState(Eps, 3, fm) == FM_ANTENNA_PRESENT);
    Jack(&Eps[2], 1, 0, 0); /* 3.5 mm jack reported empty */
    CHECK(FmHeadsetState(Eps, 3, fm) == FM_ANTENNA_ABSENT);
    Eps[2].Jacks[0].IsConnected = 1;
    CHECK(FmHeadsetState(Eps, 3, fm) == FM_ANTENNA_PRESENT);
    Eps[2].Jacks[0].PortConnection = 1; /* integrated device: not a plug */
    CHECK(FmHeadsetState(Eps, 3, fm) == FM_ANTENNA_ABSENT);
    Eps[2].Jacks[0].PortConnection = 2;
    Eps[2].Jacks[0].ConnectionType = 5; /* optical */
    CHECK(FmHeadsetState(Eps, 3, fm) == FM_ANTENNA_ABSENT);
    Eps[2].Jacks[0].ConnectionType = 11;
    CHECK(FmHeadsetState(Eps, 3, fm) == FM_ANTENNA_PRESENT);
    /* Bluetooth and USB headphones never count. */
    Ep(&Eps[2], FM_FLOW_RENDER, FM_STATE_ACTIVE, FmGuidKsNodeHeadphones, FM_FORM_HEADPHONES, u"{bt}",
       u"BTHENUM#{0000110b}#1");
    Ep(&Eps[3], FM_FLOW_CAPTURE, FM_STATE_ACTIVE, FmGuidKsNodeHeadset, FM_FORM_HEADSET, u"{usb}", u"USB#VID_1#2");
    CHECK(FmHeadsetState(Eps, 4, fm) == FM_ANTENNA_UNKNOWN);
    /* A headset microphone by jack subtype alone; a disabled one does not count. */
    Ep(&Eps[4], FM_FLOW_CAPTURE, FM_STATE_DISABLED, FmGuidKsNodeHeadset, 10, u"{hs}", u"ACPI#HANA6793#1");
    CHECK(FmHeadsetState(Eps, 5, fm) == FM_ANTENNA_UNKNOWN);
    Eps[4].State = FM_STATE_ACTIVE;
    CHECK(FmEndpointIsHeadphoneKind(&Eps[4]) && FmHeadsetState(Eps, 5, fm) == FM_ANTENNA_PRESENT);
    /* The FM endpoint itself is excluded even when it looks like one. */
    Eps[0].FormFactor = FM_FORM_HEADSET;
    CHECK(FmHeadsetState(Eps, 1, 0) == FM_ANTENNA_UNKNOWN && FmHeadsetState(Eps, 1, -1) == FM_ANTENNA_ABSENT);
}

/* ---------------- controller against the fake device ---------------- */

static FmCore Core;
static FmFake Fake;
static FmCommand Cmd;
static FmCommandResult Res;
static FmCommand Extra;
static uint32_t Now;

/* The app's I/O thread reports a request it cancelled. */
static void Cancelled(uint32_t type)
{
    FmZero(&Res, sizeof Res);
    Res.Type = type;
    Res.Epoch = Core.Epoch;
    Res.Result = FM_RES_CANCELLED;
    Res.Win32Error = 995;
}

/* Runs requests until the controller is idle, as the app's I/O thread
 * would, and checks the audio order on the way: capture only runs while
 * the receiver is on, and never across a POWER request. */
static uint32_t Pump(void)
{
    uint32_t i, issued = 0;
    for (i = 0; i < 64; i++) {
        if (FmCoreAudioShouldRun(&Core) && !Fake.OffUnderneath)
            CHECK(Fake.Powered);
        if (!FmCoreNextCommand(&Core, &Cmd))
            break;
        if (Cmd.Type == FM_CMD_POWER_ON || Cmd.Type == FM_CMD_POWER_OFF)
            CHECK(!FmCoreAudioShouldRun(&Core));
        CHECK(Cmd.Epoch == Core.Epoch && Core.InFlight == Cmd.Type);
        CHECK(!FmCoreNextCommand(&Core, &Extra)); /* one request at a time */
        FmFakeExecute(&Fake, &Cmd, &Res);
        Now += 10;
        FmCoreCommandDone(&Core, &Res, Now);
        issued++;
    }
    CHECK(i < 64);
    CHECK(Fake.Violations == 0);
    return issued;
}

static void Event(uint32_t type)
{
    MTK_FM_EVENT e;
    FmFakeEvent(&Fake, type, &e);
    FmCoreEvent(&Core, &e, Now);
}

static void Start(int antenna, int startOn)
{
    FmFakeInit(&Fake);
    FmFakeAddStation(&Fake, 89100);
    FmFakeAddStation(&Fake, 91900);
    FmFakeAddStation(&Fake, 95900);
    FmFakeAddStation(&Fake, 107700);
    Now = 1000;
    FmCoreInit(&Core, 99900, 100, 0, startOn);
    FmCoreSetAntenna(&Core, antenna);
}

static void TestCoreStartup(void)
{
    uint32_t changes;
    Start(FM_ANTENNA_PRESENT, 1);
    CHECK(!FmCoreNextCommand(&Core, &Cmd)); /* no device yet */
    CHECK(!FmCoreAudioShouldRun(&Core));
    FmCoreDeviceOpened(&Core);
    Pump();
    CHECK(Fake.Calls[FM_CMD_GET_INFO] == 1 && Fake.Calls[FM_CMD_POWER_ON] == 1);
    CHECK(Fake.Powered && Fake.FrequencyKHz == 99900 && Fake.MinKHz == 87500 && Fake.MaxKHz == 108000);
    CHECK(Fake.SpacingKHz == 100 && Fake.PowerFlags == MTK_FM_POWER_RDS);
    CHECK(Fake.Calls[FM_CMD_SET_AUDIO] == 1 && Fake.Volume == 15 && Fake.Mute == 0);
    CHECK(Fake.Calls[FM_CMD_GET_STATUS] == 1 && Core.HaveStatus && Core.Status.RssiDbm == -105);
    CHECK(Fake.Generation == 1 && Core.Generation == 1 && Core.HaveGeneration);
    CHECK(Core.Powered && FmCoreAudioShouldRun(&Core) && Core.Message == FM_MSG_NONE);
    changes = FmCoreTakeChanges(&Core);
    CHECK((changes & FM_CHANGED_POWER) && (changes & FM_CHANGED_UI));
    CHECK(FmCoreTakeChanges(&Core) == 0);

    /* Steps while busy collapse into one TUNE. */
    FmCoreUserStep(&Core, 1);
    FmCoreUserStep(&Core, 1);
    FmCoreUserStep(&Core, 1);
    CHECK(Core.FrequencyKHz == 100200);
    Pump();
    CHECK(Fake.Calls[FM_CMD_TUNE] == 1 && Fake.FrequencyKHz == 100200 && Core.FrequencyKHz == 100200);

    /* Seek up to 107.7, again wraps to 89.1. */
    FmCoreUserSeek(&Core, 1);
    CHECK(FmCoreBusy(&Core));
    Pump();
    CHECK(Fake.FrequencyKHz == 107700 && Core.FrequencyKHz == 107700 && Core.Message == FM_MSG_NONE);
    CHECK(Core.Status.RssiDbm == -60 && Core.Status.Stereo && !FmCoreBusy(&Core));
    FmCoreUserSeek(&Core, 1);
    Pump();
    CHECK(Core.FrequencyKHz == 89100);
    FmCoreUserSeek(&Core, 0);
    Pump();
    CHECK(Core.FrequencyKHz == 107700);

    /* RDS event, then a tune clears the text. */
    Fake.Rds.Flags = MTK_FM_RDS_PS | MTK_FM_RDS_RT | MTK_FM_RDS_PI;
    FmCopy(Fake.Rds.Ps, "TBS eFM ", 9);
    FmCopy(Fake.Rds.Rt, "Morning\x0D", 9);
    Event(MTK_FM_EVENT_RDS);
    Pump();
    CHECK(Eq(Core.Ps, u"TBS eFM") && Eq(Core.Rt, u"Morning"));
    CHECK(FmCoreTakeChanges(&Core) & FM_CHANGED_RDS);
    Fake.Rds.Flags = MTK_FM_RDS_PI; /* PS no longer valid */
    Event(MTK_FM_EVENT_RDS);
    Pump();
    CHECK(Core.Ps[0] == 0 && Core.Rt[0] == 0);
    Fake.Rds.Flags = MTK_FM_RDS_PS;
    Event(MTK_FM_EVENT_RDS);
    Pump();
    CHECK(Eq(Core.Ps, u"TBS eFM"));
    FmCoreUserTune(&Core, 95900);
    CHECK(Core.Ps[0] == 0);
    Pump();
    CHECK(Fake.FrequencyKHz == 95900);

    /* Mute and mono: receiver at full level, flags passed through. */
    FmCoreUserAudio(&Core, 1, 1);
    Pump();
    CHECK(Fake.Mute == 1 && Fake.Mono == 1 && Fake.Volume == 15);
    FmCoreUserAudio(&Core, 1, 1);
    CHECK(!FmCoreNextCommand(&Core, &Cmd));
    FmCoreUserAudio(&Core, 0, 0);
    Pump();
    CHECK(Fake.Mute == 0 && Fake.Mono == 0);

    /* Status polling every two seconds. */
    {
        uint32_t before = Fake.Calls[FM_CMD_GET_STATUS];
        FmCoreTick(&Core, Now + 100);
        CHECK(!FmCoreNextCommand(&Core, &Cmd));
        Now += FM_STATUS_POLL_MS;
        FmCoreTick(&Core, Now);
        Pump();
        CHECK(Fake.Calls[FM_CMD_GET_STATUS] == before + 1);
    }

    /* Signal and tuned events read the status; a gap in the sequence
     * reads RDS too. */
    {
        uint32_t s = Fake.Calls[FM_CMD_GET_STATUS], r = Fake.Calls[FM_CMD_GET_RDS];
        MTK_FM_EVENT e;
        Event(MTK_FM_EVENT_SIGNAL);
        Pump();
        CHECK(Fake.Calls[FM_CMD_GET_STATUS] == s + 1 && Fake.Calls[FM_CMD_GET_RDS] == r);
        Fake.FrequencyKHz = 91900; /* the driver moved (alternative frequency) */
        Event(MTK_FM_EVENT_TUNED);
        Pump();
        CHECK(Core.FrequencyKHz == 91900 && (FmCoreTakeChanges(&Core) & FM_CHANGED_FREQUENCY));
        Fake.Sequence += 3;
        FmFakeEvent(&Fake, 99, &e); /* unknown type, after a gap */
        FmCoreEvent(&Core, &e, Now);
        Pump();
        CHECK(Fake.Calls[FM_CMD_GET_RDS] == r + 1);
    }

    /* Off, and on again at the same frequency. */
    FmCoreUserPower(&Core, -1);
    CHECK(!FmCoreAudioShouldRun(&Core));
    Pump();
    CHECK(!Fake.Powered && !Core.Powered && Core.Message == FM_MSG_OFF);
    FmCoreUserStep(&Core, 0); /* while off: display only */
    CHECK(!FmCoreNextCommand(&Core, &Cmd) && Core.FrequencyKHz == 91800);
    FmCoreUserPower(&Core, -1);
    Pump();
    CHECK(Fake.Powered && Fake.FrequencyKHz == 91800 && Fake.Calls[FM_CMD_POWER_ON] == 2);
    /* A station tap while off switches on at that station. */
    FmCoreUserPower(&Core, 0);
    Pump();
    FmCoreUserPlay(&Core, 89100);
    Pump();
    CHECK(Fake.Powered && Fake.FrequencyKHz == 89100 && Fake.Calls[FM_CMD_TUNE] == 2);
}

static void TestCoreScanSeekCancel(void)
{
    uint32_t tunes;
    Start(FM_ANTENNA_PRESENT, 1);
    FmCoreDeviceOpened(&Core);
    Pump();
    /* Scan from 99.9: the whole band upwards, ascending result, and the
     * receiver stays on 99.9 (no tune afterwards). */
    tunes = Fake.Calls[FM_CMD_TUNE];
    FmCoreUserScan(&Core);
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_SCAN);
    CHECK(Cmd.InBytes == sizeof(MTK_FM_SEEK_PARAM) && Cmd.OutBytes == sizeof(MTK_FM_SCAN_RESULT));
    CHECK(Cmd.In.Seek.Size == sizeof(MTK_FM_SEEK_PARAM) && Cmd.In.Seek.Up == 0 && Cmd.In.Seek.Wrap == 0);
    CHECK(Cmd.In.Seek.TimeoutMs == FM_SCAN_TIMEOUT_MS && Cmd.TimeoutMs > Cmd.In.Seek.TimeoutMs);
    FmFakeExecute(&Fake, &Cmd, &Res);
    FmCoreCommandDone(&Core, &Res, Now);
    Pump();
    CHECK(Fake.Calls[FM_CMD_TUNE] == tunes);
    CHECK(Core.ScanCount == 4 && Core.ScanFound[0] == 89100 && Core.ScanFound[3] == 107700);
    CHECK(Core.Message == FM_MSG_SCAN_DONE && Core.MessageArg == 4);
    CHECK(FmCoreTakeChanges(&Core) & FM_CHANGED_SCAN);
    CHECK(Fake.FrequencyKHz == 99900 && Core.FrequencyKHz == 99900);

    /* Ascending even when the stations were found out of order. */
    Fake.Stations[Fake.StationCount++] = 88100;
    FmCoreUserScan(&Core);
    Pump();
    CHECK(Core.ScanCount == 5 && Core.ScanFound[0] == 88100 && Core.ScanFound[1] == 89100);
    Fake.StationCount--;

    /* An empty band is a success with no station; a seek that finds
     * nothing fails with ERROR_NOT_FOUND on the start frequency. */
    Fake.StationCount = 0;
    FmCoreUserScan(&Core);
    Pump();
    CHECK(Core.ScanCount == 0 && Core.Message == FM_MSG_SCAN_NONE && Fake.FrequencyKHz == 99900);
    FmCoreUserSeek(&Core, 0);
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_SEEK);
    CHECK(Cmd.In.Seek.TimeoutMs == FM_SEEK_TIMEOUT_MS && Cmd.TimeoutMs > Cmd.In.Seek.TimeoutMs);
    FmFakeExecute(&Fake, &Cmd, &Res);
    CHECK(Res.Win32Error == 1168 && Res.Result == FM_RES_NOT_FOUND && Fake.FrequencyKHz == 99900);
    FmCoreCommandDone(&Core, &Res, Now);
    Pump();
    CHECK(Core.Message == FM_MSG_SEEK_NONE && Core.FrequencyKHz == 99900 && Core.Powered);
    /* Its budget ran out: the same, the receiver still on the start. */
    FmFakeAddStation(&Fake, 95900);
    Fake.FailType = FM_CMD_SEEK;
    Fake.FailError = 121; /* ERROR_SEM_TIMEOUT: STATUS_IO_TIMEOUT */
    FmCoreUserSeek(&Core, 1);
    Pump();
    CHECK(Core.Message == FM_MSG_SEEK_NONE && Core.FrequencyKHz == 99900 && Core.Powered);
    /* The only station is the start: found again after a full turn. */
    FmCoreUserTune(&Core, 95900);
    Pump();
    FmCoreUserSeek(&Core, 1);
    Pump();
    CHECK(Core.FrequencyKHz == 95900 && Core.Message == FM_MSG_SEEK_NONE);

    /* A tune while seeking cancels the seek and wins. */
    FmCoreUserSeek(&Core, 1);
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_SEEK);
    CHECK(Cmd.In.Seek.Up == 1 && Cmd.In.Seek.Wrap == 1 && Cmd.TimeoutMs >= 10000);
    CHECK(!FmCoreTakeCancel(&Core));
    FmCoreUserTune(&Core, 91900);
    CHECK(FmCoreTakeCancel(&Core) && !FmCoreTakeCancel(&Core));
    CHECK(!FmCoreNextCommand(&Core, &Cmd)); /* one request at a time */
    Cancelled(FM_CMD_SEEK);
    FmCoreCommandDone(&Core, &Res, Now);
    CHECK(Core.Message == FM_MSG_NONE);
    tunes = Fake.Calls[FM_CMD_TUNE];
    Pump();
    CHECK(Fake.Calls[FM_CMD_TUNE] == tunes + 1 && Fake.FrequencyKHz == 91900);

    /* The user cancels a scan: said so; the receiver never left. */
    FmCoreUserScan(&Core);
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_SCAN && Core.Message == FM_MSG_SCANNING);
    FmCoreUserCancel(&Core);
    CHECK(FmCoreTakeCancel(&Core));
    Cancelled(FM_CMD_SCAN);
    FmCoreCommandDone(&Core, &Res, Now);
    CHECK(Core.Message == FM_MSG_CANCELLED && Core.UserOp == FM_OP_NONE);
    tunes = Fake.Calls[FM_CMD_TUNE];
    Pump();
    CHECK(Fake.FrequencyKHz == 91900 && Core.FrequencyKHz == 91900 && Fake.Calls[FM_CMD_TUNE] == tunes);
    /* The 50 kHz raster has twice the channels and twice the budget. */
    Fake.Info.Capabilities |= MTK_FM_CAP_SPACING_50;
    Core.Info.Capabilities |= MTK_FM_CAP_SPACING_50;
    FmCoreUserSpacing(&Core, 50);
    Pump();
    FmCoreUserScan(&Core);
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_SCAN);
    CHECK(Cmd.In.Seek.TimeoutMs == 2 * FM_SCAN_TIMEOUT_MS && Cmd.In.Seek.TimeoutMs <= 120000);
    FmFakeExecute(&Fake, &Cmd, &Res);
    FmCoreCommandDone(&Core, &Res, Now);
    FmCoreUserSpacing(&Core, 100);
    Pump();
    CHECK(Fake.SpacingKHz == 100 && Fake.FrequencyKHz == 91900);

    /* Switching off during a scan cancels it, then powers down. */
    FmCoreUserScan(&Core);
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_SCAN);
    FmCoreUserPower(&Core, 0);
    CHECK(FmCoreTakeCancel(&Core) && !FmCoreAudioShouldRun(&Core));
    Cancelled(FM_CMD_SCAN);
    FmCoreCommandDone(&Core, &Res, Now);
    Pump();
    CHECK(!Fake.Powered && Core.UserOp == FM_OP_NONE);

    /* A scan request while off switches on first. */
    FmCoreUserScan(&Core);
    Pump();
    CHECK(Fake.Powered && Core.Message == FM_MSG_SCAN_DONE);

    /* Timeouts and failures. */
    Fake.FailType = FM_CMD_SCAN;
    Fake.FailError = 995;
    Fake.FailDeadline = 1;
    FmCoreUserScan(&Core);
    Pump();
    CHECK(Core.Message == FM_MSG_SCAN_FAILED && Fake.FrequencyKHz == 91900);
    Fake.FailType = FM_CMD_TUNE;
    Fake.FailError = 31;
    FmCoreUserTune(&Core, 89100);
    Pump();
    CHECK(Core.Message == FM_MSG_TUNE_FAILED && Core.FrequencyKHz == 91900); /* status corrects the display */

    /* Results from a stale request are ignored. */
    Res.Type = FM_CMD_GET_STATUS;
    Res.Epoch = Core.Epoch - 1;
    Res.Result = FM_RES_OK;
    CHECK(!FmCoreNextCommand(&Core, &Cmd));
    FmCoreCommandDone(&Core, &Res, Now);
    CHECK(Core.InFlight == FM_CMD_NONE);
}

static void TestCoreAntenna(void)
{
    /* No headset at start: the prompt, and plugging in starts the radio. */
    Start(FM_ANTENNA_ABSENT, 1);
    FmCoreDeviceOpened(&Core);
    Pump();
    CHECK(Fake.Calls[FM_CMD_GET_INFO] == 1 && Fake.Calls[FM_CMD_POWER_ON] == 0);
    CHECK(Core.Message == FM_MSG_NEED_ANTENNA && !Core.WantOn && Core.AutoOffAntenna);
    FmCoreUserPower(&Core, 1);
    CHECK(Core.Message == FM_MSG_NEED_ANTENNA && !Core.WantOn);
    FmCoreUserSeek(&Core, 1);
    CHECK(Pump() == 0);
    FmCoreSetAntenna(&Core, FM_ANTENNA_PRESENT);
    Pump();
    CHECK(Fake.Powered && Core.Message == FM_MSG_NONE);

    /* Unplugged while playing: off, then on again when plugged back. */
    FmCoreSetAntenna(&Core, FM_ANTENNA_ABSENT);
    CHECK(!FmCoreAudioShouldRun(&Core) && Core.Message == FM_MSG_ANTENNA_REMOVED);
    Pump();
    CHECK(!Fake.Powered);
    FmCoreSetAntenna(&Core, FM_ANTENNA_PRESENT);
    Pump();
    CHECK(Fake.Powered && Fake.FrequencyKHz == 99900);

    /* Switched off by the user: plugging in does not switch on. */
    FmCoreUserPower(&Core, 0);
    Pump();
    FmCoreSetAntenna(&Core, FM_ANTENNA_ABSENT);
    FmCoreSetAntenna(&Core, FM_ANTENNA_PRESENT);
    CHECK(Pump() == 0 && !Fake.Powered);

    /* Unknown (no headphone endpoint yet): plays, with a hint. */
    Start(FM_ANTENNA_UNKNOWN, 1);
    FmCoreDeviceOpened(&Core);
    Pump();
    CHECK(Fake.Powered && Core.Message == FM_MSG_ANTENNA_UNKNOWN);

    /* A receiver with a short antenna plays without the headset. */
    Start(FM_ANTENNA_ABSENT, 1);
    Fake.Info.Capabilities |= MTK_FM_CAP_SHORT_ANTENNA;
    FmCoreDeviceOpened(&Core);
    Pump();
    CHECK(Fake.Powered && Core.Message == FM_MSG_SHORT_ANTENNA);
    FmCoreSetAntenna(&Core, FM_ANTENNA_PRESENT);
    FmCoreSetAntenna(&Core, FM_ANTENNA_ABSENT);
    CHECK(Core.WantOn && Pump() == 0 && Fake.Powered);

    /* Not started automatically when asked so. */
    Start(FM_ANTENNA_PRESENT, 0);
    FmCoreDeviceOpened(&Core);
    Pump();
    CHECK(!Fake.Powered && Fake.Calls[FM_CMD_GET_INFO] == 1);
}

static void TestCoreDriverEvents(void)
{
    MTK_FM_EVENT e;
    uint32_t i;
    Start(FM_ANTENNA_PRESENT, 1);
    FmCoreDeviceOpened(&Core);
    Pump();
    FmCoreUserTune(&Core, 95900);
    Pump();

    /* CONN reset: the event has the status read, which finds the receiver
     * off; powered up again at the same station, three times. */
    for (i = 1; i <= FM_RESET_RETRIES; i++) {
        Now += 100;
        FmFakeReset(&Fake, &e);
        FmCoreEvent(&Core, &e, Now);
        CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_GET_STATUS);
        FmFakeExecute(&Fake, &Cmd, &Res);
        FmCoreCommandDone(&Core, &Res, Now);
        CHECK(!Core.Powered && !FmCoreAudioShouldRun(&Core) && Core.Message == FM_MSG_RESET_RETRY);
        Pump();
        CHECK(Fake.Powered && Fake.FrequencyKHz == 95900 && Fake.Calls[FM_CMD_POWER_ON] == 1 + i);
        CHECK(Fake.Calls[FM_CMD_POWER_OFF] == 0 && FmCoreAudioShouldRun(&Core) && Core.ResetRetries == i);
        CHECK(Fake.Generation == 1 + i && Core.Generation == Fake.Generation);
    }
    FmFakeReset(&Fake, &e);
    FmCoreEvent(&Core, &e, Now);
    CHECK(Pump() == 1 && !Fake.Powered);
    CHECK(Core.Message == FM_MSG_RESET_GAVE_UP && !Core.WantOn && !Core.Powered);

    /* After a minute of stable reception the retries start over. */
    FmCoreUserPower(&Core, 1);
    Pump();
    Now += FM_RESET_STABLE_MS;
    for (i = 0; i < FM_RESET_RETRIES + 1; i++) {
        FmFakeReset(&Fake, &e);
        FmCoreEvent(&Core, &e, Now);
        Pump();
        CHECK(Core.ResetRetries == (i < FM_RESET_RETRIES ? i + 1 : FM_RESET_RETRIES));
        CHECK(i < FM_RESET_RETRIES ? Fake.Powered : Core.Message == FM_MSG_RESET_GAVE_UP);
    }
    FmCoreUserPower(&Core, 1);
    Pump();
    CHECK(Fake.Powered);

    /* Status says off without an event: handled like a reset. */
    {
        uint32_t on = Fake.Calls[FM_CMD_POWER_ON];
        Fake.Powered = 0;
        Fake.OffUnderneath = 1;
        Now += FM_RESET_STABLE_MS;
        FmCoreTick(&Core, Now);
        CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_GET_STATUS);
        FmFakeExecute(&Fake, &Cmd, &Res);
        FmCoreCommandDone(&Core, &Res, Now);
        CHECK(!Core.Powered && Core.Message == FM_MSG_RESET_RETRY && Core.ResetRetries == 1);
        Pump();
        CHECK(Fake.Powered && Fake.Calls[FM_CMD_POWER_ON] == on + 1 && Core.Message == FM_MSG_NONE);
    }

    /* One reset seen twice: the request in flight fails with
     * STATUS_CONNECTION_RESET, and the event comes once the receiver is up
     * again. One retry, and the late event changes nothing. */
    {
        uint32_t on = Fake.Calls[FM_CMD_POWER_ON], retries = Core.ResetRetries;
        FmCoreUserTune(&Core, 89100);
        CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_TUNE);
        FmFakeReset(&Fake, &e);
        FmZero(&Res, sizeof Res);
        Res.Type = FM_CMD_TUNE;
        Res.Epoch = Core.Epoch;
        Res.Win32Error = 64; /* ERROR_NETNAME_DELETED */
        Res.Result = FmResultFromWin32(64, 0);
        FmCoreCommandDone(&Core, &Res, Now);
        CHECK(!Core.Powered && Core.Message == FM_MSG_RESET_RETRY && Core.ResetRetries == retries + 1);
        Pump();
        CHECK(Fake.Powered && Fake.FrequencyKHz == 89100 && Fake.Calls[FM_CMD_POWER_ON] == on + 1);
        FmCoreEvent(&Core, &e, Now);
        Pump();
        CHECK(Core.Powered && Core.ResetRetries == retries + 1 && Fake.Calls[FM_CMD_POWER_ON] == on + 1);
        CHECK(Core.Message == FM_MSG_NONE);
    }

    /* The event lost: the next request finds the receiver off
     * (STATUS_INVALID_DEVICE_STATE), handled like a reset. */
    {
        uint32_t on = Fake.Calls[FM_CMD_POWER_ON];
        Now += FM_RESET_STABLE_MS;
        Fake.Powered = 0;
        Fake.OffUnderneath = 1;
        FmCoreUserTune(&Core, 91900);
        CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_TUNE);
        FmFakeExecute(&Fake, &Cmd, &Res);
        CHECK(Res.Win32Error == 22 && Res.Result == FM_RES_NOT_POWERED);
        FmCoreCommandDone(&Core, &Res, Now);
        CHECK(!Core.Powered && Core.Message == FM_MSG_RESET_RETRY && Core.ResetRetries == 1);
        Pump();
        CHECK(Fake.Powered && Fake.FrequencyKHz == 91900 && Fake.Calls[FM_CMD_POWER_ON] == on + 1);
    }

    /* A reset during power-up: power up again, but not forever, however
     * long ago the last power-up was. */
    {
        uint32_t on = Fake.Calls[FM_CMD_POWER_ON];
        FmCoreUserPower(&Core, 0);
        Pump();
        Now += 10 * FM_RESET_STABLE_MS;
        FmCoreUserPower(&Core, 1);
        for (i = 0; i <= FM_RESET_RETRIES; i++) {
            Fake.FailType = FM_CMD_POWER_ON;
            Fake.FailError = 64;
            CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_POWER_ON);
            FmFakeExecute(&Fake, &Cmd, &Res);
            Now += 10 * FM_RESET_STABLE_MS;
            FmCoreCommandDone(&Core, &Res, Now);
            CHECK(!Core.Powered && !Fake.Powered);
        }
        CHECK(Core.Message == FM_MSG_RESET_GAVE_UP && !Core.WantOn && Pump() == 0);
        CHECK(Fake.Calls[FM_CMD_POWER_ON] == on + 1 + FM_RESET_RETRIES);
        Fake.FailType = FM_CMD_NONE;
        FmCoreUserPower(&Core, 1);
        Pump();
        CHECK(Fake.Powered && Core.Message == FM_MSG_NONE);
    }

    /* A restart seen only through the generation: audio settings again. */
    {
        uint32_t a = Fake.Calls[FM_CMD_SET_AUDIO];
        Fake.Generation += 5; /* as if powered off and on by someone else */
        Event(MTK_FM_EVENT_SIGNAL);
        Pump();
        CHECK(Fake.Calls[FM_CMD_SET_AUDIO] == a + 1);
    }

    /* Stopped by the driver: off, no retry. */
    Fake.Powered = 0;
    Event(MTK_FM_EVENT_STOPPED);
    CHECK(Core.Message == FM_MSG_STOPPED && !Core.WantOn && !FmCoreAudioShouldRun(&Core));
    CHECK(Pump() == 0);
    /* Stopped after our own power-down: no message. */
    FmCoreUserPower(&Core, 1);
    Pump();
    FmCoreUserPower(&Core, 0);
    Pump();
    Event(MTK_FM_EVENT_STOPPED);
    CHECK(Core.Message == FM_MSG_OFF);
}

static void TestCoreDevice(void)
{
    MTK_FM_EVENT e;
    Start(FM_ANTENNA_PRESENT, 1);
    FmCoreDeviceOpenFailed(&Core, FM_OPEN_BUSY);
    CHECK(Core.Message == FM_MSG_DEVICE_BUSY && !FmCoreNextCommand(&Core, &Cmd));
    FmCoreDeviceOpenFailed(&Core, FM_OPEN_DENIED);
    FmCoreUserPower(&Core, 0);
    FmCoreUserPower(&Core, 1);
    CHECK(Core.Message == FM_MSG_DEVICE_DENIED && !FmCoreNextCommand(&Core, &Cmd));
    FmCoreDeviceOpenFailed(&Core, FM_OPEN_ABSENT);
    CHECK(Core.Message == FM_MSG_NO_DEVICE);
    FmCoreDeviceOpened(&Core);
    Pump();
    CHECK(Fake.Powered && Core.Message == FM_MSG_NONE);

    /* Removed while seeking: the old completion is dropped, the radio comes
     * back on at the same frequency with the device. */
    FmCoreUserSeek(&Core, 1);
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_SEEK);
    FmFakeExecute(&Fake, &Cmd, &Res);
    FmCoreDeviceGone(&Core);
    CHECK(Core.Message == FM_MSG_DEVICE_GONE && Core.WantOn && !FmCoreAudioShouldRun(&Core));
    FmCoreCommandDone(&Core, &Res, Now);
    CHECK(Core.FrequencyKHz == 99900 && !FmCoreNextCommand(&Core, &Cmd));
    FmFakeEvent(&Fake, MTK_FM_EVENT_RDS, &e);
    FmCoreEvent(&Core, &e, Now);
    CHECK(!Core.RdsDirty);
    FmFakeInit(&Fake); /* a new device starts off */
    FmFakeAddStation(&Fake, 89100);
    FmCoreDeviceOpened(&Core);
    CHECK(Core.Message == FM_MSG_NONE);
    Pump();
    CHECK(Fake.Powered && Fake.FrequencyKHz == 99900);

    /* Version mismatch: nothing else is sent. */
    Start(FM_ANTENNA_PRESENT, 1);
    Fake.Info.Version = 2;
    FmCoreDeviceOpened(&Core);
    Pump();
    CHECK(Core.Broken && Core.Message == FM_MSG_DEVICE_VERSION && Fake.Calls[FM_CMD_POWER_ON] == 0);

    /* GET_INFO failing three times: given up. */
    Start(FM_ANTENNA_PRESENT, 1);
    FmCoreDeviceOpened(&Core);
    Fake.FailType = FM_CMD_GET_INFO;
    Fake.FailError = 31;
    Pump();
    CHECK(Core.HaveInfo && Fake.Calls[FM_CMD_GET_INFO] == 2);
    Start(FM_ANTENNA_PRESENT, 1);
    FmCoreDeviceOpened(&Core);
    {
        uint32_t i;
        for (i = 0; i < FM_INFO_ATTEMPTS; i++) {
            CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_GET_INFO);
            Fake.FailType = FM_CMD_GET_INFO;
            Fake.FailError = 1460;
            FmFakeExecute(&Fake, &Cmd, &Res);
            FmCoreCommandDone(&Core, &Res, Now);
        }
    }
    CHECK(Core.Broken && Core.Message == FM_MSG_DEVICE_ERROR && !FmCoreNextCommand(&Core, &Cmd));

    /* Power-up refused: off, no power-down sent. Timed out: powered down. */
    Start(FM_ANTENNA_PRESENT, 1);
    FmCoreDeviceOpened(&Core);
    Fake.FailType = FM_CMD_POWER_ON;
    Fake.FailError = 31;
    Pump();
    CHECK(Core.Message == FM_MSG_POWER_FAILED && !Core.WantOn && !Core.Powered);
    CHECK(Fake.Calls[FM_CMD_POWER_OFF] == 0);
    FmCoreUserPower(&Core, 1);
    Fake.FailType = FM_CMD_POWER_ON;
    Fake.FailError = 995;
    Fake.FailDeadline = 1;
    CHECK(FmCoreNextCommand(&Core, &Cmd) && Cmd.Type == FM_CMD_POWER_ON);
    FmFakeExecute(&Fake, &Cmd, &Res);
    Fake.Powered = 1; /* it did power up, late */
    FmCoreCommandDone(&Core, &Res, Now);
    CHECK(Res.Result == FM_RES_TIMEOUT && Core.Message == FM_MSG_POWER_FAILED);
    Pump();
    CHECK(Fake.Calls[FM_CMD_POWER_OFF] == 1 && !Fake.Powered && !Core.Powered);

    /* 50 kHz raster when the receiver supports it: power-cycled. */
    Start(FM_ANTENNA_PRESENT, 1);
    Fake.Info.Capabilities |= MTK_FM_CAP_SPACING_50;
    FmCoreDeviceOpened(&Core);
    Pump();
    FmCoreUserSpacing(&Core, 50);
    CHECK(!FmCoreAudioShouldRun(&Core));
    Pump();
    CHECK(Fake.SpacingKHz == 50 && Fake.Powered && Fake.Calls[FM_CMD_POWER_OFF] == 1 && Fake.FrequencyKHz == 99900);
    FmCoreUserTune(&Core, 99950);
    Pump();
    CHECK(Fake.FrequencyKHz == 99950);
    FmCoreUserSpacing(&Core, 200); /* raster 87.5 + n*0.2 */
    Pump();
    CHECK(Fake.SpacingKHz == 200 && Fake.FrequencyKHz == 99900);
    FmCoreUserPower(&Core, 0);
    Pump();
    FmCoreUserSpacing(&Core, 100); /* while off: no power-up */
    CHECK(Pump() == 0 && !Fake.Powered);

    /* De-emphasis is a power-up flag: set while off, restart while on. */
    FmCoreUserDeemphasis(&Core, 1);
    CHECK(Pump() == 0 && !Fake.Powered);
    FmCoreUserPower(&Core, 1);
    Pump();
    CHECK(Fake.PowerFlags == (MTK_FM_POWER_RDS | MTK_FM_POWER_DEEMPHASIS_75));
    {
        uint32_t on = Fake.Calls[FM_CMD_POWER_ON], off = Fake.Calls[FM_CMD_POWER_OFF];
        FmCoreUserDeemphasis(&Core, 1); /* unchanged: nothing */
        CHECK(Pump() == 0);
        FmCoreUserDeemphasis(&Core, 0);
        Pump();
        CHECK(Fake.Powered && Fake.PowerFlags == MTK_FM_POWER_RDS && Fake.FrequencyKHz == 99900);
        CHECK(Fake.Calls[FM_CMD_POWER_ON] == on + 1 && Fake.Calls[FM_CMD_POWER_OFF] == off + 1);
    }
}

static void TestWin32Results(void)
{
    CHECK(FmResultFromWin32(0, 0) == FM_RES_OK);
    CHECK(FmResultFromWin32(995, 0) == FM_RES_CANCELLED && FmResultFromWin32(995, 1) == FM_RES_TIMEOUT);
    CHECK(FmResultFromWin32(1460, 0) == FM_RES_TIMEOUT && FmResultFromWin32(121, 0) == FM_RES_TIMEOUT);
    CHECK(FmResultFromWin32(1168, 0) == FM_RES_NOT_FOUND);
    CHECK(FmResultFromWin32(1167, 0) == FM_RES_GONE && FmResultFromWin32(1617, 0) == FM_RES_GONE);
    CHECK(FmResultFromWin32(22, 0) == FM_RES_NOT_POWERED && FmResultFromWin32(2, 0) == FM_RES_GONE);
    CHECK(FmResultFromWin32(64, 0) == FM_RES_RESET && FmResultFromWin32(6, 0) == FM_RES_GONE);
    CHECK(FmResultFromWin32(32, 0) == FM_RES_BUSY && FmResultFromWin32(170, 0) == FM_RES_BUSY);
    CHECK(FmResultFromWin32(31, 0) == FM_RES_FAILED && FmResultFromWin32(87, 0) == FM_RES_FAILED);
}

static void TestHeader(void)
{
    /* The contract the app is built against. */
    CHECK(MTK_FM_IO_VERSION == 1);
    CHECK(sizeof(MTK_FM_INFO) == 32 && sizeof(MTK_FM_POWER_PARAM) == 32 && sizeof(MTK_FM_STATUS) == 40);
    CHECK(sizeof(MTK_FM_SCAN_RESULT) == 264 && sizeof(MTK_FM_RDS) == 92 && sizeof(MTK_FM_EVENT) == 16);
    CHECK(IOCTL_MTK_FM_GET_INFO == 0x00226C00u && IOCTL_MTK_FM_POWER == 0x0022EC04u);
    CHECK(IOCTL_MTK_FM_WAIT_EVENT == ((0x22u << 16) | (1u << 14) | ((0xB00u + 8) << 2)));
    CHECK(IOCTL_MTK_FM_SET_AUDIO == ((0x22u << 16) | (2u << 14) | ((0xB00u + 6) << 2)));
    CHECK(IOCTL_MTK_FM_GET_AF == ((0x22u << 16) | (1u << 14) | ((0xB00u + 9) << 2)));
    CHECK(sizeof(MTK_FM_AF) == 108 && MTK_FM_AF_MAX == 25 && sizeof(MTK_FM_SEEK_PARAM) == 16);
    CHECK(MTK_FM_POWER_DEEMPHASIS_75 == 0x4 && MTK_FM_CAP_AF == 0x40 && MTK_FM_RDS_AF == 0x10);
}

static uint32_t RunAll(void)
{
    TestHeader();
    TestBand();
    TestFormat();
    TestParse();
    TestText();
    TestStations();
    TestSettings();
    TestRing();
    TestEndpoints();
    TestWin32Results();
    TestCoreStartup();
    TestCoreScanSeekCancel();
    TestCoreAntenna();
    TestCoreDriverEvents();
    TestCoreDevice();
    if (!FmFirstFailure && FM_ASSERTIONS < 400)
        FmFirstFailure = 1; /* the checks did not all run */
    return FmFirstFailure;
}

#ifdef FM_TEST_HOST
int main(void)
{
    uint32_t r = RunAll();
    printf("FM radio logic: %u checks, %s\n", (unsigned)FM_ASSERTIONS, r ? "FAILED" : "passed");
    return r ? 1 : 0;
}
#endif

#ifdef FM_TEST_PE
uint64_t TestMain(void)
{
    return RunAll();
}
#endif
