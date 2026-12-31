/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CaptureCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Checks;
#define CHECK(x) do { ++Checks; if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

/* ------------------------------------------------------------------ */
/* Emulated camera hub: raw MIPI10 BGGR frames of a flat or patterned  */
/* scene whose level follows the programmed exposure two frames late,  */
/* a flash LED with a timeout, and a call log.                         */

#define LOG_MAX 4096
#define QUEUE_MAX 16
#define SAMPLE_MAX 512

typedef enum { SceneFlat = 0, SceneRamp, SceneSplit } SCENE_KIND;

typedef struct {
    MTK_CAPTURE_BUFFER Buffer;
    MTK_CAPTURE_SAMPLE Sample;
    uint64_t Sequence;           /* hub frame converted into it */
    double Lit;                  /* LED share of that frame's exposure */
} DONE;

typedef struct {
    MTK_CAPTURE_SENSOR Sensor;
    SCENE_KIND Scene;
    uint32_t Radiance[3];        /* per channel, linear */
    uint32_t FlashRadiance;      /* added to every channel when fully lit */
    /* state */
    int Open, Started, Opens, Starts, Stops, Closes;
    int Held;
    uint64_t Sequence;
    int64_t Time;
    uint32_t Lines, Gain;                        /* in effect for the next frame */
    uint32_t Pending[2][2];                      /* requests one and two frames out */
    int PendingCount[2];
    int Led;
    uint64_t LedOnAfter, LedOffAfter;            /* sequence produced when the LED changed */
    int64_t LedOnTime;
    uint32_t LedTimeout;                         /* ms, 0 torch */
    uint32_t LastFlashTimeout;
    int FlashOns, FlashOffs, TorchOns;
    double FrameLit;                             /* LED share of the current frame */
    uint32_t FrameLines, FrameGain;
    uint8_t *Frame;
    size_t FrameBytes;
    int FrameReady;
    uint32_t Dropped;
    int ExposureCalls;
    uint64_t LastExposureSequence;
    int ExposureTooSoon;
    /* failure injection */
    MTK_CAPTURE_STATUS OpenStatus, StartStatus, AcquireStatus, ExposureStatus, FlashStatus, TorchStatus;
    int ShortFrame;
    /* call log */
    char Log[LOG_MAX][24];
    int LogCount;
    /* buffers */
    MTK_CAPTURE_BUFFER Queue[MTK_CAPTURE_PINS][QUEUE_MAX];
    int QueueCount[MTK_CAPTURE_PINS];
    DONE Done[MTK_CAPTURE_PINS][SAMPLE_MAX];
    int DoneCount[MTK_CAPTURE_PINS];
    int Violations;
    uint32_t DiagnosticWrites, DiagnosticCountLog[4];
    MTK_CAPTURE_RAW_LUMA_DIAG_REPORT DiagnosticReport;
} HUB;

static void Log(HUB *H, const char *Text)
{
    if (H->LogCount < LOG_MAX) {
        snprintf(H->Log[H->LogCount], sizeof(H->Log[0]), "%s", Text);
        H->LogCount++;
    }
}

static int LogIndex(const HUB *H, const char *Text, int From)
{
    for (int I = From; I < H->LogCount; ++I)
        if (!strcmp(H->Log[I], Text)) return I;
    return -1;
}

static int LogCountOf(const HUB *H, const char *Text)
{
    int N = 0;
    for (int I = 0; I < H->LogCount; ++I) N += !strcmp(H->Log[I], Text);
    return N;
}

static MTK_CAPTURE_STATUS HubOpen(void *C)
{
    HUB *H = C;
    Log(H, "open");
    if (H->Open) H->Violations++;
    if (H->OpenStatus != MtkCaptureOk) return H->OpenStatus;
    H->Open = 1;
    H->Opens++;
    return MtkCaptureOk;
}

static MTK_CAPTURE_STATUS HubStart(void *C)
{
    HUB *H = C;
    Log(H, "start");
    if (!H->Open || H->Started) H->Violations++;
    if (H->StartStatus != MtkCaptureOk) return H->StartStatus;
    H->Started = 1;
    H->Starts++;
    H->PendingCount[0] = H->PendingCount[1] = 0;
    return MtkCaptureOk;
}

static void HubStop(void *C)
{
    HUB *H = C;
    Log(H, "stop");
    if (!H->Started) H->Violations++;
    H->Started = 0;
    H->Stops++;
    H->Led = 0;
    H->FrameReady = 0;
}

static void HubClose(void *C)
{
    HUB *H = C;
    Log(H, "close");
    if (!H->Open || H->Held) H->Violations++;
    H->Started = 0;
    H->Open = 0;
    H->Closes++;
    H->Led = 0;
}

static MTK_CAPTURE_STATUS HubAcquire(void *C, MTK_CAPTURE_FRAME *F)
{
    HUB *H = C;
    if (!H->Started) H->Violations++;
    if (H->AcquireStatus != MtkCaptureOk) return H->AcquireStatus;
    if (!H->FrameReady) return MtkCaptureEmpty;
    if (H->Held) H->Violations++;
    H->FrameReady = 0;
    H->Held = 1;
    F->Data = H->Frame;
    F->Bytes = H->ShortFrame ? (uint32_t)(H->FrameBytes / 2u) : (uint32_t)H->FrameBytes;
    F->Index = 7;
    F->Sequence = H->Sequence;
    F->Time = H->Time;
    F->Lines = H->FrameLines;
    F->Gain = H->FrameGain;
    F->Dropped = H->Dropped;
    H->Dropped = 0;
    return MtkCaptureOk;
}

static void HubRelease(void *C, uint32_t Index)
{
    HUB *H = C;
    if (!H->Held || Index != 7) H->Violations++;
    H->Held = 0;
}

static MTK_CAPTURE_STATUS HubExposure(void *C, uint32_t Lines, uint32_t Gain)
{
    HUB *H = C;
    Log(H, "exposure");
    if (!H->Started) H->Violations++;
    if (H->ExposureStatus != MtkCaptureOk) return H->ExposureStatus;
    /* The settle time the AE assumes: no new request before the previous
     * one has shown in a frame, except right after Start or a flash. */
    if (H->ExposureCalls && H->Sequence && H->Sequence < H->LastExposureSequence + 2u &&
        H->Sequence != H->LastExposureSequence)
        H->ExposureTooSoon++;
    H->ExposureCalls++;
    H->LastExposureSequence = H->Sequence;
    H->Pending[1][0] = Lines;
    H->Pending[1][1] = Gain;
    H->PendingCount[1] = 1;
    return MtkCaptureOk;
}

static MTK_CAPTURE_STATUS HubFlash(void *C, uint8_t On, uint32_t TimeoutMs)
{
    HUB *H = C;
    Log(H, On ? (TimeoutMs ? "flash" : "torch") : "led-off");
    if (!H->Started) H->Violations++;
    if (!H->Sensor.HasFlash) return MtkCaptureUnsupported;
    if (On && !TimeoutMs && H->TorchStatus != MtkCaptureOk) return H->TorchStatus;
    if (H->FlashStatus != MtkCaptureOk) return H->FlashStatus;
    if (TimeoutMs > H->Sensor.FlashMaxMs) H->Violations++;
    if (On) {
        if (!H->Led) {
            H->LedOnAfter = H->Sequence;
            H->LedOnTime = H->Time;
        }
        H->Led = 1;
        H->LedTimeout = TimeoutMs;
        if (TimeoutMs) {
            H->FlashOns++;
            H->LastFlashTimeout = TimeoutMs;
        } else {
            H->TorchOns++;
        }
    } else {
        if (H->Led) H->LedOffAfter = H->Sequence;
        H->Led = 0;
        H->FlashOffs++;
    }
    return MtkCaptureOk;
}

static MTK_CAPTURE_STATUS HubGetBuffer(void *C, uint32_t Pin, MTK_CAPTURE_BUFFER *B)
{
    HUB *H = C;
    if (!H->QueueCount[Pin]) return MtkCaptureEmpty;
    *B = H->Queue[Pin][0];
    memmove(&H->Queue[Pin][0], &H->Queue[Pin][1], sizeof(H->Queue[Pin][0]) * (size_t)(QUEUE_MAX - 1));
    H->QueueCount[Pin]--;
    return MtkCaptureOk;
}

static void HubComplete(void *C, uint32_t Pin, MTK_CAPTURE_BUFFER *B, const MTK_CAPTURE_SAMPLE *S)
{
    HUB *H = C;
    if (H->DoneCount[Pin] >= SAMPLE_MAX) {
        free(B->Data);
        return;
    }
    DONE *D = &H->Done[Pin][H->DoneCount[Pin]++];
    D->Buffer = *B;
    D->Sample = *S;
    D->Sequence = H->Sequence;
    D->Lit = H->FrameLit;
}

static void HubRawLumaDiagnostic(void *C, const MTK_CAPTURE_RAW_LUMA_DIAG_REPORT *Report)
{
    HUB *H = C;
    if (H->DiagnosticWrites < 4u)
        H->DiagnosticCountLog[H->DiagnosticWrites] = Report->Count;
    H->DiagnosticWrites++;
    H->DiagnosticReport = *Report;
}

static const MTK_CAPTURE_OPS Ops = {
    HubOpen, HubStart, HubAcquire, HubRelease, HubExposure, HubFlash, HubStop, HubClose,
    HubGetBuffer, HubComplete, HubRawLumaDiagnostic
};

static void PutSample(uint8_t *Row, uint32_t X, uint32_t V, MTK_ISP_RAW_LAYOUT Layout)
{
    if (Layout == MtkIspRawPacked10) {
        uint32_t Bit = X * 10u;
        Row[Bit >> 3] |= (uint8_t)(V << (Bit & 7u));
        Row[(Bit >> 3) + 1u] |= (uint8_t)(V >> (8u - (Bit & 7u)));
        return;
    }
    Row[(X / 4u) * 5u + (X & 3u)] = (uint8_t)(V >> 2);
    Row[(X / 4u) * 5u + 4u] |= (uint8_t)((V & 3u) << ((X & 3u) * 2u));
}

/* BGGR: (0,0) blue, (1,1) red. Channel 0 R, 1 G, 2 B. */
static uint32_t BggrChannel(uint32_t X, uint32_t Y)
{
    if (!(X & 1u) && !(Y & 1u)) return 2;
    if ((X & 1u) && (Y & 1u)) return 0;
    return 1;
}

static uint32_t SceneRadiance(const HUB *H, uint32_t X, uint32_t Y, uint32_t Channel)
{
    switch (H->Scene) {
    case SceneRamp:
        return (X * 7u + Y * 3u + Channel * 101u) % 500u + 20u;
    case SceneSplit:
        /* Left half red, right half blue. */
        if (X < H->Sensor.Width / 2u) return Channel == 0 ? 400u : 40u;
        return Channel == 2 ? 400u : 40u;
    default:
        return H->Radiance[Channel];
    }
}

/* Produce the next raw frame. Exposure requests land two frames after the
 * frame during which they were made; the LED lights frames fully from the
 * third after it was switched on, partly the two before, and not after
 * its timeout. */
static void Produce(HUB *H)
{
    if (!H->Started) return;
    if (H->FrameReady) H->Dropped++;   /* the previous frame was never acquired */
    H->Sequence++;
    H->Time += H->Sensor.FrameInterval;
    if (H->PendingCount[0]) {
        H->Lines = H->Pending[0][0];
        H->Gain = H->Pending[0][1];
    }
    H->Pending[0][0] = H->Pending[1][0];
    H->Pending[0][1] = H->Pending[1][1];
    H->PendingCount[0] = H->PendingCount[1];
    H->PendingCount[1] = 0;
    if (H->Led && H->LedTimeout &&
        H->Time > H->LedOnTime + (int64_t)H->LedTimeout * 10000) {
        H->Led = 0;
        H->LedOffAfter = H->Sequence - 1u;
    }
    double Lit = 0.0;
    if (H->Led) {
        uint64_t Since = H->Sequence - H->LedOnAfter;
        Lit = Since >= 3u ? 1.0 : Since >= 1u ? 0.5 : 0.0;
    } else if (H->LedOffAfter && H->Sequence == H->LedOffAfter + 1u && H->LedOffAfter > H->LedOnAfter) {
        Lit = 0.5;
    }
    H->FrameLit = Lit;
    H->FrameLines = H->Lines;
    H->FrameGain = H->Gain;
    const MTK_CAPTURE_SENSOR *S = &H->Sensor;
    CHECK(S->Layout == MtkIspRawMipi10 || S->Layout == MtkIspRawPacked10);
    memset(H->Frame, 0, H->FrameBytes);
    uint64_t Scale = (uint64_t)H->Lines * H->Gain;
    for (uint32_t Y = 0; Y < S->Height; ++Y) {
        uint8_t *Row = H->Frame + (size_t)S->Stride * Y;
        for (uint32_t X = 0; X < S->Width; ++X) {
            uint32_t C = BggrChannel(X, Y);
            double Radiance = SceneRadiance(H, X, Y, C) + H->FlashRadiance * Lit;
            /* 1x gain and 256 lines bring radiance 1 to one code. */
            uint64_t V = (uint64_t)(Radiance * (double)Scale / (1024.0 * 256.0)) + S->BlackLevel;
            if (V > 1023u) V = 1023u;
            PutSample(Row, X, (uint32_t)V, S->Layout);
        }
    }
    H->FrameReady = 1;
}

static void QueueBuffer(HUB *H, uint32_t Pin, uint8_t *Data, uint32_t Bytes, void *Token)
{
    CHECK(H->QueueCount[Pin] < QUEUE_MAX);
    MTK_CAPTURE_BUFFER *B = &H->Queue[Pin][H->QueueCount[Pin]++];
    B->Data = Data;
    B->Bytes = Bytes;
    B->Token = Token;
}

static void Queue(HUB *H, uint32_t Pin, uint32_t Bytes, int Count)
{
    for (int I = 0; I < Count; ++I) {
        uint8_t *Data = malloc(Bytes);
        CHECK(Data);
        memset(Data, 0xA5, Bytes);
        QueueBuffer(H, Pin, Data, Bytes, NULL);
    }
}

static void FreeHub(HUB *H)
{
    for (uint32_t P = 0; P < MTK_CAPTURE_PINS; ++P) {
        for (int I = 0; I < H->QueueCount[P]; ++I) free(H->Queue[P][I].Data);
        for (int I = 0; I < H->DoneCount[P]; ++I) free(H->Done[P][I].Buffer.Data);
    }
    free(H->Frame);
    free(H);
}

/* Stock-like mode descriptions. */
static MTK_CAPTURE_SENSOR MakeSensor(uint32_t Width, uint32_t Height, uint32_t HasFlash, uint32_t FlashMaxMs)
{
    MTK_CAPTURE_SENSOR S;
    memset(&S, 0, sizeof(S));
    S.Width = Width;
    S.Height = Height;
    S.Stride = (MtkIspRawRowBytes(MtkIspRawMipi10, Width) + 15u) & ~15u;
    S.Bytes = S.Stride * Height;
    S.Layout = MtkIspRawMipi10;
    S.Order = MtkIspBayerBggr;
    S.BlackLevel = 64;
    S.WhiteLevel = 1023;
    S.FrameInterval = 333333;
    S.Ae.MinLines = 4;
    S.Ae.MaxLines = 1000;
    S.Ae.MaxLinesSlow = 2000;
    S.Ae.MinGain = 1024;
    S.Ae.MaxGain = 15872;
    S.Ae.SettleFrames = 2;
    S.InitialLines = 250;
    S.InitialGain = 1024;
    static const int16_t Ccm[9] = {1450, -310, -116, -220, 1388, -144, -28, -402, 1454};
    memcpy(S.Ccm, Ccm, sizeof(Ccm));
    S.AwbGainR = 511;
    S.AwbGainB = 344;
    S.HasFlash = HasFlash;
    S.FlashMaxMs = FlashMaxMs;
    return S;
}

static HUB *NewHub(const MTK_CAPTURE_SENSOR *Sensor)
{
    HUB *H = calloc(1, sizeof(*H));
    CHECK(H);
    H->Sensor = *Sensor;
    H->FrameBytes = Sensor->Bytes;
    H->Frame = malloc(H->FrameBytes);
    CHECK(H->Frame);
    H->Lines = Sensor->InitialLines;
    H->Gain = Sensor->InitialGain;
    H->Radiance[0] = H->Radiance[1] = H->Radiance[2] = 100;
    return H;
}

static MTK_CAPTURE_ENGINE *NewEngine(HUB *H)
{
    MTK_CAPTURE_ENGINE *E = calloc(1, sizeof(*E));
    CHECK(E);
    CHECK(MtkCaptureInitialize(E, &H->Sensor, &Ops, H) == MtkCaptureOk);
    return E;
}

static void Step(HUB *H, MTK_CAPTURE_ENGINE *E)
{
    Produce(H);
    MtkCaptureProcess(E);
    CHECK(!H->Held);
}

static uint32_t MeanLuma(const DONE *D, const MTK_CAPTURE_LAYOUT *L)
{
    uint64_t Sum = 0;
    for (uint32_t Y = 0; Y < L->Height; ++Y)
        for (uint32_t X = 0; X < L->Width; ++X)
            Sum += L->Format == MtkIspNv12 ? D->Buffer.Data[(size_t)Y * L->Stride + X]
                                           : D->Buffer.Data[(size_t)Y * L->Stride + X * 2u];
    return (uint32_t)(Sum / ((uint64_t)L->Width * L->Height));
}

/* ------------------------------------------------------------------ */

static void ExpectSize(const MTK_CAPTURE_SIZE *S, uint32_t W, uint32_t H, uint32_t CropW, uint32_t CropH,
    uint32_t RawW, uint32_t RawH)
{
    CHECK(S->Width == W && S->Height == H);
    CHECK(S->CropWidth == CropW && S->CropHeight == CropH);
    CHECK(S->CropX == (((RawW - CropW) / 2u) & ~1u) && S->CropY == (((RawH - CropH) / 2u) & ~1u));
    CHECK(!(S->CropX & 1u) && !(S->CropY & 1u) && !(S->CropWidth & 1u) && !(S->CropHeight & 1u));
    CHECK(S->CropX + S->CropWidth <= RawW && S->CropY + S->CropHeight <= RawH);
    CHECK((W <= CropW && H <= CropH) || (H <= CropW && W <= CropH));
}

static void TestSizes(void)
{
    MTK_CAPTURE_SIZE Sizes[MTK_CAPTURE_MAX_SIZES];
    /* Rear OV13B10 binned mode. */
    MTK_CAPTURE_SENSOR S = MakeSensor(2104, 1560, 1, 600);
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 6);
    ExpectSize(&Sizes[0], 2080, 1560, 2080, 1560, 2104, 1560);
    ExpectSize(&Sizes[1], 1920, 1080, 2104, 1182, 2104, 1560);
    ExpectSize(&Sizes[2], 1280, 960, 2080, 1560, 2104, 1560);
    ExpectSize(&Sizes[3], 1280, 720, 2104, 1182, 2104, 1560);
    ExpectSize(&Sizes[4], 640, 480, 2080, 1560, 2104, 1560);
    ExpectSize(&Sizes[5], 640, 360, 2104, 1182, 2104, 1560);
    CHECK(Sizes[1].Wide && !Sizes[0].Wide && !Sizes[2].Wide);
    /* Rear OV13855 binned mode: full 4:3 a multiple of 8, read 1:1. */
    S = MakeSensor(2112, 1568, 1, 600);
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 6);
    ExpectSize(&Sizes[0], 2088, 1566, 2088, 1566, 2112, 1568);
    CHECK(Sizes[0].Width % 8u == 0 && Sizes[0].Width * 3u == Sizes[0].Height * 4u);
    ExpectSize(&Sizes[1], 1920, 1080, 2112, 1188, 2112, 1568);
    /* Front OV8856 / OV08D10: 16:9 crop too small for 1080p. */
    S = MakeSensor(1632, 1224, 0, 0);
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 5);
    ExpectSize(&Sizes[0], 1632, 1224, 1632, 1224, 1632, 1224);
    ExpectSize(&Sizes[1], 1280, 960, 1632, 1224, 1632, 1224);
    ExpectSize(&Sizes[2], 1280, 720, 1632, 918, 1632, 1224);
    ExpectSize(&Sizes[3], 640, 480, 1632, 1224, 1632, 1224);
    ExpectSize(&Sizes[4], 640, 360, 1632, 918, 1632, 1224);
    /* The ISP publishes the corrected landscape sizes for rotated sensors. */
    S.Rotation = MtkIspRotationCounterClockwise90;
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 4);
    ExpectSize(&Sizes[0], 1216, 912, 912, 1216, 1632, 1224);
    ExpectSize(&Sizes[1], 640, 480, 918, 1224, 1632, 1224);
    ExpectSize(&Sizes[2], 640, 360, 688, 1224, 1632, 1224);
    ExpectSize(&Sizes[3], 1216, 684, 684, 1216, 1632, 1224);
    CHECK(!Sizes[0].Wide && Sizes[3].Wide);
    MTK_CAPTURE_SIZE Cropped[MTK_CAPTURE_MAX_SIZES];
    MTK_CAPTURE_SENSOR FrontWindow = MakeSensor(1536, 1224, 0, 0);
    FrontWindow.Rotation = S.Rotation;
    CHECK(MtkCaptureSizes(&FrontWindow, Cropped, MTK_CAPTURE_MAX_SIZES) == 4);
    for (unsigned I = 0; I < 4; ++I) {
        CHECK(Cropped[I].Width == Sizes[I].Width && Cropped[I].Height == Sizes[I].Height);
        CHECK(Cropped[I].CropX + 48u == Sizes[I].CropX && Cropped[I].CropY == Sizes[I].CropY);
        CHECK(Cropped[I].CropWidth == Sizes[I].CropWidth && Cropped[I].CropHeight == Sizes[I].CropHeight);
    }
    S.Rotation = MtkIspRotationClockwise90;
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 4);
    CHECK(Sizes[0].Width == 1216u && Sizes[0].Height == 912u);
    /* Both OV13855 CAMSV windows preserve the public formats and sensor crop. */
    for (uint32_t Width = 1280; Width <= 1536; Width += 256) {
        const uint32_t CamSvSensorX = (2112u - Width) / 2u;
        S = MakeSensor(Width, 1568, 1, 600);
        S.Rotation = MtkIspRotationClockwise90;
        CHECK(S.Stride == Width * 10u / 8u && S.Bytes == S.Stride * 1568u);
        CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 5);
        ExpectSize(&Sizes[0], 1568, 1176, 1176, 1568, Width, 1568);
        ExpectSize(&Sizes[1], 1280, 960, 1176, 1568, Width, 1568);
        ExpectSize(&Sizes[2], 1280, 720, 882, 1568, Width, 1568);
        CHECK(CamSvSensorX + Sizes[0].CropX == 468u);
        CHECK(CamSvSensorX + Sizes[1].CropX == 468u);
        CHECK(CamSvSensorX + Sizes[2].CropX == 614u);
        CHECK(Sizes[3].CropWidth == 1176u && Sizes[3].CropHeight == 1568u);
        CHECK(Sizes[4].Width == 640u && Sizes[4].Height == 360u && Sizes[4].Wide &&
              Sizes[4].CropWidth == 882u && Sizes[4].CropHeight == 1568u);
    }
    /* GC030A: the hub supplies VGA in CAMSV's packed RAW10 layout. */
    S = MakeSensor(640, 480, 0, 0);
    S.Layout = MtkIspRawPacked10;
    CHECK(S.Stride == 800 && S.Bytes == 384000);
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 2);
    ExpectSize(&Sizes[0], 640, 480, 640, 480, 640, 480);
    ExpectSize(&Sizes[1], 640, 360, 640, 360, 640, 480);
    /* A physical ID without a usable streaming mode has no output sizes. */
    S.Width = S.Height = S.Stride = S.Bytes = 0;
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 0);
    /* Capacity is honoured. */
    S = MakeSensor(2104, 1560, 1, 600);
    S.Rotation = (MTK_ISP_ROTATION)(MtkIspRotation180 + 1u);
    CHECK(MtkCaptureSensorCheck(&S) == MtkCaptureInvalid);
    S.Rotation = MtkIspRotationNone;
    CHECK(MtkCaptureSizes(&S, Sizes, 2) == 2);
    /* Malformed modes. */
    S.Stride = 10;
    CHECK(MtkCaptureSizes(&S, Sizes, MTK_CAPTURE_MAX_SIZES) == 0);
    S = MakeSensor(2104, 1560, 1, 600);
    S.Bytes = S.Stride * 1000u;
    CHECK(MtkCaptureSensorCheck(&S) == MtkCaptureInvalid);
    S = MakeSensor(2104, 1560, 1, 600);
    S.WhiteLevel = 100;
    CHECK(MtkCaptureSensorCheck(&S) == MtkCaptureInvalid);
    S = MakeSensor(2104, 1560, 1, 600);
    S.Ae.MaxLines = 1;
    CHECK(MtkCaptureSensorCheck(&S) == MtkCaptureInvalid);
    S = MakeSensor(2105, 1560, 1, 600);
    CHECK(MtkCaptureSensorCheck(&S) == MtkCaptureInvalid);
    CHECK(MtkCaptureSensorCheck(NULL) == MtkCaptureInvalid);
}

static void TestLayout(void)
{
    MTK_CAPTURE_LAYOUT L;
    CHECK(MtkCaptureLayout(MtkIspNv12, 1920, 1080, 0, &L) == MtkCaptureOk);
    CHECK(L.Stride == 1920 && L.Plane1Offset == 1920u * 1080u && L.Bytes == 1920u * 1080u * 3u / 2u);
    CHECK(MtkCaptureImageBytes(MtkIspNv12, 1920, 1080) == 3110400u);
    CHECK(MtkCaptureLayout(MtkIspYuy2, 640, 480, 0, &L) == MtkCaptureOk);
    CHECK(L.Stride == 1280 && L.Plane1Offset == 0 && L.Bytes == 1280u * 480u);
    /* biWidth wider than the image gives the stride; rows stay 4-byte aligned. */
    CHECK(MtkCaptureLayout(MtkIspNv12, 1280, 720, 1344, &L) == MtkCaptureOk);
    CHECK(L.Stride == 1344 && L.Plane1Offset == 1344u * 720u && L.Bytes == 1344u * 1080u);
    CHECK(MtkCaptureLayout(MtkIspNv12, 1216, 912, 0, &L) == MtkCaptureOk &&
          L.Stride == 1216 && L.Plane1Offset == 1216u * 912u);
    CHECK(MtkCaptureLayout(MtkIspYuy2, 640, 360, 0, &L) == MtkCaptureOk &&
          L.Stride == 1280 && L.Bytes == 1280u * 360u);
    CHECK(MtkCaptureLayout(MtkIspNv12, 2090, 1568, 0, &L) == MtkCaptureOk);
    CHECK(L.Stride == 2092);
    CHECK(MtkCaptureLayout(MtkIspYuy2, 1282, 720, 0, &L) == MtkCaptureOk && L.Stride == 2564);
    CHECK(MtkCaptureLayout(MtkIspNv12, 1280, 720, 1000, &L) == MtkCaptureInvalid);
    CHECK(MtkCaptureLayout(MtkIspNv12, 1279, 720, 0, &L) == MtkCaptureInvalid);
    CHECK(MtkCaptureLayout(MtkIspNv12, 1280, 721, 0, &L) == MtkCaptureInvalid);
    CHECK(MtkCaptureLayout((MTK_ISP_PIXEL_FORMAT)7, 1280, 720, 0, &L) == MtkCaptureInvalid);
    CHECK(MtkCaptureLayout(MtkIspNv12, 0, 720, 0, &L) == MtkCaptureInvalid);
    CHECK(MtkCaptureLayout(MtkIspNv12, 8000, 720, 0, &L) == MtkCaptureInvalid);
    CHECK(MtkCaptureImageBytes(MtkIspNv12, 3, 3) == 0);
    MTK_CAPTURE_SENSOR S = MakeSensor(640, 480, 0, 0);
    CHECK(MtkCaptureIntervalValid(&S, 333333));
    CHECK(MtkCaptureIntervalValid(&S, 333334));
    CHECK(MtkCaptureIntervalValid(&S, 333100));
    CHECK(MtkCaptureIntervalValid(&S, 666666));
    CHECK(MtkCaptureIntervalValid(&S, 1333332));
    CHECK(!MtkCaptureIntervalValid(&S, 166666));
    CHECK(!MtkCaptureIntervalValid(&S, 1333333));
}

static void RecycleVideoBuffer(HUB *H)
{
    if (!H->DoneCount[MTK_CAPTURE_PIN_VIDEO]) return;
    DONE *D = &H->Done[MTK_CAPTURE_PIN_VIDEO][--H->DoneCount[MTK_CAPTURE_PIN_VIDEO]];
    CHECK(H->QueueCount[MTK_CAPTURE_PIN_VIDEO] < QUEUE_MAX);
    H->Queue[MTK_CAPTURE_PIN_VIDEO][H->QueueCount[MTK_CAPTURE_PIN_VIDEO]++] = D->Buffer;
}

static void TestRawLumaDiagnostic(void)
{
    MTK_CAPTURE_SENSOR S = MakeSensor(64, 80, 0, 0);
    S.SensorId = 0x5608u; /* OV08D10 */
    S.Rotation = MtkIspRotationCounterClockwise90;

    /* The normal path has a callback available but does no diagnostic work. */
    HUB *H = NewHub(&S);
    MTK_CAPTURE_ENGINE *E = NewEngine(H);
    CHECK(MtkCaptureSetFormat(E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 64, 36, 0, 0) == MtkCaptureOk);
    Queue(H, MTK_CAPTURE_PIN_VIDEO, E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Bytes, 1);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    for (unsigned I = 0; I < 4; ++I) {
        Step(H, E);
        RecycleVideoBuffer(H);
    }
    CHECK(H->DiagnosticWrites == 0 && E->RawLumaDiagnostic.Count == 0);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureRelease(E);
    CHECK(!H->Violations);
    free(E);
    FreeHub(H);

    /* Opt-in samples every fourth valid frame and persists only the bounded
     * numerical report after sample three. */
    H = NewHub(&S);
    E = NewEngine(H);
    MtkCaptureEnableRawLumaDiagnostic(E, 1);
    CHECK(E->RawLumaDiagnosticEnabled);
    CHECK(MtkCaptureSetFormat(E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 64, 36, 0, 0) == MtkCaptureOk);
    Queue(H, MTK_CAPTURE_PIN_VIDEO, E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Bytes, 1);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    for (unsigned I = 0; I < 24; ++I) {
        Step(H, E);
        RecycleVideoBuffer(H);
    }
    CHECK(H->DiagnosticWrites == 4 && E->RawLumaDiagnostic.Count == 6);
    CHECK(H->DiagnosticCountLog[0] == 3 && H->DiagnosticCountLog[1] == 4 &&
          H->DiagnosticCountLog[2] == 5 && H->DiagnosticCountLog[3] == 6);
    CHECK(H->DiagnosticReport.Magic == MTK_CAPTURE_RAW_LUMA_DIAG_MAGIC &&
          H->DiagnosticReport.Version == MTK_CAPTURE_RAW_LUMA_DIAG_VERSION &&
          H->DiagnosticReport.Size == sizeof(H->DiagnosticReport) &&
          sizeof(MTK_CAPTURE_RAW_LUMA_DIAG_RECORD) == 144u &&
          sizeof(MTK_CAPTURE_RAW_LUMA_DIAG_REPORT) == 880u);
    CHECK(H->DiagnosticReport.Record[0].Sequence == 4 && H->DiagnosticReport.Record[5].Sequence == 24);
    CHECK(H->DiagnosticReport.Record[0].RawWidth == 64 && H->DiagnosticReport.Record[0].RawStride == S.Stride &&
          H->DiagnosticReport.Record[0].RawLayout == (uint32_t)S.Layout &&
          H->DiagnosticReport.Record[5].ExposureLines == H->FrameLines &&
          H->DiagnosticReport.Record[5].AnalogGain == H->FrameGain);
    CHECK(H->DiagnosticReport.Record[0].OutputWidth == 64 && H->DiagnosticReport.Record[0].OutputHeight == 36 &&
          H->DiagnosticReport.Record[0].OutputFormat == MtkIspNv12 &&
          H->DiagnosticReport.Record[0].OutputPlane1Offset == E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Plane1Offset);
    CHECK(H->DiagnosticReport.Record[0].RawSamples == 60 && H->DiagnosticReport.Record[0].LumaSamples == 60);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureRelease(E);
    CHECK(!H->Violations);
    free(E);
    FreeHub(H);
}

static void TestTime(void)
{
    CHECK(MtkCaptureQpcTo100ns(19200000, 19200000) == 10000000);
    CHECK(MtkCaptureQpcTo100ns(3 * 19200000LL + 9600000, 19200000) == 35000000);
    CHECK(MtkCaptureQpcTo100ns(1, 10000000) == 1);
    CHECK(MtkCaptureQpcTo100ns(0, 10000000) == 0);
    CHECK(MtkCaptureQpcTo100ns(5, 0) == 0);
    /* No overflow near the top of the counter. */
    int64_t Big = (int64_t)1 << 62;
    CHECK(MtkCaptureQpcTo100ns(Big, 24000000) == (int64_t)((uint64_t)Big / 24000000u * 10000000u +
                                                          (uint64_t)Big % 24000000u * 10000000u / 24000000u));
    CHECK(MtkCaptureQpcTo100ns(Big, 24000000) > 0);
    CHECK(MtkCaptureClockTime(5000000, 9000000, 8000000) == 4000000);
    CHECK(MtkCaptureClockTime(5000000, 8000000, 9000000) == 5000000);
    CHECK(MtkCaptureClockTime(100, 9000000, 1000) == 0);

    MTK_CAPTURE_PACER P;
    MtkCapturePacerReset(&P, 333333);
    for (int I = 0; I < 10; ++I) CHECK(MtkCapturePacerTake(&P, I * 333333LL, 333333));
    MtkCapturePacerReset(&P, 666666);
    int Taken = 0;
    for (int I = 0; I < 30; ++I) Taken += MtkCapturePacerTake(&P, I * 333333LL + (I % 3) * 2000, 333333);
    CHECK(Taken == 15);
    MtkCapturePacerReset(&P, 1333332);
    Taken = 0;
    for (int I = 0; I < 40; ++I) Taken += MtkCapturePacerTake(&P, I * 333333LL, 333333);
    CHECK(Taken == 10);
    /* After a long gap the schedule restarts instead of bursting. */
    MtkCapturePacerReset(&P, 666666);
    CHECK(MtkCapturePacerTake(&P, 0, 333333));
    CHECK(MtkCapturePacerTake(&P, 10000000, 333333));
    CHECK(!MtkCapturePacerTake(&P, 10333333, 333333));
    CHECK(MtkCapturePacerTake(&P, 10666666, 333333));
}

/* Converted output equals a direct ISP conversion with the same geometry,
 * colour and stride, and the stride padding is left alone. */
static void TestConversion(uint32_t RawW, uint32_t RawH, MTK_ISP_PIXEL_FORMAT Format, uint32_t W, uint32_t H,
    uint32_t StrideWidth)
{
    MTK_CAPTURE_SENSOR S = MakeSensor(RawW, RawH, 0, 0);
    HUB *Hub = NewHub(&S);
    Hub->Scene = SceneRamp;
    MTK_CAPTURE_ENGINE *E = NewEngine(Hub);
    CHECK(MtkCaptureSetFormat(E, MTK_CAPTURE_PIN_VIDEO, Format, W, H, StrideWidth, 0) == MtkCaptureOk);
    const MTK_CAPTURE_LAYOUT *L = &E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout;
    Queue(Hub, MTK_CAPTURE_PIN_VIDEO, L->Bytes, 2);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCapturePause) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    Step(Hub, E);
    CHECK(Hub->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 1);
    const DONE *D = &Hub->Done[MTK_CAPTURE_PIN_VIDEO][0];
    CHECK(D->Sample.Bytes == L->Bytes);
    CHECK(D->Sample.Time == Hub->Time - (int64_t)S.FrameInterval);
    CHECK(D->Sample.Duration == S.FrameInterval);
    CHECK(D->Sample.PictureNumber == 1 && D->Sample.DropCount == 0);

    const MTK_CAPTURE_SIZE *Size = &E->Sizes[E->Pins[MTK_CAPTURE_PIN_VIDEO].SizeIndex];
    MTK_ISP_GEOMETRY G;
    memset(&G, 0, sizeof(G));
    G.CropX = Size->CropX;
    G.CropY = Size->CropY;
    G.CropWidth = Size->CropWidth;
    G.CropHeight = Size->CropHeight;
    G.OutputWidth = W;
    G.OutputHeight = H;
    G.Format = Format;
    G.Bt709 = H >= 720u;
    G.BlackLevel = S.BlackLevel;
    G.WhiteLevel = S.WhiteLevel;
    MTK_ISP_COLOUR C;
    C.GainR = E->Pins[MTK_CAPTURE_PIN_VIDEO].PlanGainR;
    C.GainG = 256;
    C.GainB = E->Pins[MTK_CAPTURE_PIN_VIDEO].PlanGainB;
    memcpy(C.Ccm, S.Ccm, sizeof(C.Ccm));
    C.DigitalGain = 256;
    MTK_ISP_PLAN *Plan = calloc(1, sizeof(*Plan));
    MTK_ISP_SCRATCH *Scratch = calloc(1, sizeof(*Scratch));
    uint8_t *Expected = malloc(L->Bytes);
    CHECK(Plan && Scratch && Expected);
    memset(Expected, 0xA5, L->Bytes);
    CHECK(MtkIspPlan(Plan, &G, &C, S.Width, S.Height) == MtkIspOk);
    MTK_ISP_RAW_FRAME Raw = {Hub->Frame, (uint32_t)Hub->FrameBytes, S.Width, S.Height, S.Stride, S.Layout, S.Order, NULL};
    MTK_ISP_OUTPUT O;
    O.Plane0 = Expected;
    O.Stride0 = L->Stride;
    O.Plane1 = Format == MtkIspNv12 ? Expected + L->Plane1Offset : NULL;
    O.Stride1 = Format == MtkIspNv12 ? L->Stride : 0;
    O.Bytes0 = Format == MtkIspNv12 ? L->Plane1Offset : L->Bytes;
    O.Bytes1 = Format == MtkIspNv12 ? L->Bytes - L->Plane1Offset : 0;
    CHECK(MtkIspConvert(Plan, &Raw, &O, 0, H, Scratch) == MtkIspOk);
    uint32_t RowBytes = Format == MtkIspNv12 ? W : W * 2u;
    uint32_t Rows = Format == MtkIspNv12 ? H * 3u / 2u : H;
    for (uint32_t Y = 0; Y < Rows; ++Y) {
        const uint8_t *Actual = D->Buffer.Data + (size_t)Y * L->Stride;
        const uint8_t *Direct = Expected + (size_t)Y * L->Stride;
        CHECK(!memcmp(Actual, Direct, RowBytes));
        for (uint32_t X = RowBytes; X < L->Stride; ++X) {
            uint8_t Neutral = Format == MtkIspNv12 ? (Y < H ? 16u : 128u) :
                ((X & 1u) ? 128u : 16u);
            CHECK(Actual[X] == Neutral);
        }
    }
    /* Image bytes were written (the ramp is not uniform). */
    int Varied = 0;
    for (uint32_t X = 1; X < W && !Varied; ++X) Varied = D->Buffer.Data[X] != D->Buffer.Data[0];
    CHECK(Varied);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureRelease(E);
    CHECK(!Hub->Violations);
    free(Plan);
    free(Scratch);
    free(Expected);
    free(E);
    FreeHub(Hub);
}

/* The 16:9 crop keeps the scene's left/right layout and colour. */
static void TestCropColour(void)
{
    MTK_CAPTURE_SENSOR S = MakeSensor(640, 480, 0, 0);
    S.AwbGainR = 256;
    S.AwbGainB = 256;
    static const int16_t Identity[9] = {1024, 0, 0, 0, 1024, 0, 0, 0, 1024};
    memcpy(S.Ccm, Identity, sizeof(Identity));
    HUB *Hub = NewHub(&S);
    Hub->Scene = SceneSplit;
    MTK_CAPTURE_ENGINE *E = NewEngine(Hub);
    CHECK(MtkCaptureSetFormat(E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 360, 0, 0) == MtkCaptureOk);
    const MTK_CAPTURE_LAYOUT *L = &E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout;
    Queue(Hub, MTK_CAPTURE_PIN_VIDEO, L->Bytes, 1);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    E->Awb.MinGain = E->Awb.MaxGain = 256;   /* hold white balance for this check */
    Step(Hub, E);
    CHECK(Hub->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 1);
    const uint8_t *Uv = Hub->Done[MTK_CAPTURE_PIN_VIDEO][0].Buffer.Data + L->Plane1Offset;
    uint32_t Row = (L->Height / 4u) * L->Stride;
    uint8_t LeftCb = Uv[Row + 40], LeftCr = Uv[Row + 41];
    uint8_t RightCb = Uv[Row + L->Width - 40], RightCr = Uv[Row + L->Width - 39];
    CHECK(LeftCr > 150 && LeftCb < 128);
    CHECK(RightCb > 150 && RightCr < 128);
    MtkCaptureRelease(E);
    free(E);
    FreeHub(Hub);
}

/* AE converges from the initial exposure for dim, bright and very dark
 * scenes, waits for each request to show, and AWB neutralises grey. */
static void TestAe(void)
{
    static const uint32_t Levels[] = {100, 3000, 1};
    for (unsigned K = 0; K < 3; ++K) {
        MTK_CAPTURE_SENSOR S = MakeSensor(640, 480, 0, 0);
        HUB *Hub = NewHub(&S);
        Hub->Radiance[0] = Hub->Radiance[1] = Hub->Radiance[2] = Levels[K];
        MTK_CAPTURE_ENGINE *E = NewEngine(Hub);
        CHECK(MtkCaptureSetFormat(E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 480, 0, 0) == MtkCaptureOk);
        CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
        int Converged = -1;
        for (int I = 0; I < 60 && Converged < 0; ++I) {
            Step(Hub, E);
            if (E->Ae.Converged && E->Awb.Converged && Hub->FrameLines == E->Ae.Lines &&
                Hub->FrameGain == E->Ae.Gain)
                Converged = I;
        }
        CHECK(Converged >= 0);
        CHECK(!Hub->ExposureTooSoon);
        uint64_t Mean = E->Stats.WeightedLuma / E->Stats.Weight;
        uint32_t Target = E->Ae.Target;
        if (K == 2) {
            /* Too dark for the limits: longest slow exposure at full gain. */
            CHECK(E->Ae.Lines == S.Ae.MaxLinesSlow && E->Ae.Gain == S.Ae.MaxGain);
            CHECK(MtkCaptureDark(E));
        } else {
            CHECK(Mean * 100u >= Target * 85u && Mean * 100u <= Target * 115u);
        }
        if (K == 0) CHECK(E->Ae.Lines > S.InitialLines && !MtkCaptureDark(E));
        if (K == 1) CHECK(E->Ae.Lines < S.InitialLines && E->Ae.Gain < 2u * S.Ae.MinGain);
        /* Grey stays grey once the gains converge. */
        Queue(Hub, MTK_CAPTURE_PIN_VIDEO, E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Bytes, 1);
        Step(Hub, E);
        CHECK(Hub->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 1);
        const uint8_t *Uv = Hub->Done[MTK_CAPTURE_PIN_VIDEO][0].Buffer.Data +
                            E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Plane1Offset;
        CHECK(Uv[1000] >= 124 && Uv[1000] <= 132 && Uv[1001] >= 124 && Uv[1001] <= 132);
        CHECK(E->Awb.GainR >= 240 && E->Awb.GainR <= 272 && E->Awb.GainB >= 240 && E->Awb.GainB <= 272);
        CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
        MtkCaptureRelease(E);
        CHECK(!Hub->Violations);
        free(E);
        FreeHub(Hub);
    }
}

typedef struct {
    HUB *Hub;
    MTK_CAPTURE_ENGINE *E;
    uint32_t VideoBytes, StillBytes;
} RIG;

static RIG Rig(uint32_t HasFlash, uint32_t FlashMaxMs, uint32_t Radiance, uint32_t FlashRadiance)
{
    RIG R;
    MTK_CAPTURE_SENSOR S = MakeSensor(640, 480, HasFlash, FlashMaxMs);
    R.Hub = NewHub(&S);
    R.Hub->Radiance[0] = R.Hub->Radiance[1] = R.Hub->Radiance[2] = Radiance;
    R.Hub->FlashRadiance = FlashRadiance;
    R.E = NewEngine(R.Hub);
    CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 360, 0, 0) == MtkCaptureOk);
    CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_STILL, MtkIspYuy2, 640, 480, 0, 0) == MtkCaptureOk);
    R.VideoBytes = R.E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Bytes;
    R.StillBytes = R.E->Pins[MTK_CAPTURE_PIN_STILL].Layout.Bytes;
    return R;
}

static void RigRun(RIG *R)
{
    for (uint32_t P = 0; P < MTK_CAPTURE_PINS; ++P) {
        CHECK(MtkCaptureSetState(R->E, P, MtkCaptureAcquire) == MtkCaptureOk);
        CHECK(MtkCaptureSetState(R->E, P, MtkCapturePause) == MtkCaptureOk);
        CHECK(MtkCaptureSetState(R->E, P, MtkCaptureRun) == MtkCaptureOk);
    }
}

static void Settle(RIG *R, int Frames)
{
    for (int I = 0; I < Frames; ++I) Step(R->Hub, R->E);
}

static void RigFree(RIG *R)
{
    for (uint32_t P = 0; P < MTK_CAPTURE_PINS; ++P)
        CHECK(MtkCaptureSetState(R->E, P, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureRelease(R->E);
    CHECK(!R->Hub->Violations);
    CHECK(!R->Hub->Led);
    free(R->E);
    FreeHub(R->Hub);
}

/* Flash ON in a dark scene: the LED pulse is bounded by FlashMaxMs, the
 * still comes from a frame fully exposed under it once AE settles, the LED
 * goes off right after, and exposure returns to the pre-flash setting. */
static void TestFlashOn(void)
{
    RIG R = Rig(1, 800, 3, 250);
    RigRun(&R);
    Settle(&R, 40);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOn) == MtkCaptureOk);
    uint32_t Lines = R.E->Ae.Lines, Gain = R.E->Ae.Gain;
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    int Before = R.Hub->FlashOns;
    uint64_t Armed = 0;
    for (int I = 0; I < 40 && !R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL]; ++I) {
        Step(R.Hub, R.E);
        if (!Armed && R.Hub->FlashOns > Before) Armed = R.Hub->Sequence;
    }
    CHECK(Armed);
    CHECK(R.Hub->FlashOns == Before + 1);
    CHECK(R.Hub->LastFlashTimeout == 800);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1);
    const DONE *D = &R.Hub->Done[MTK_CAPTURE_PIN_STILL][0];
    CHECK(D->Lit == 1.0);
    CHECK(D->Sample.Flags & MTK_CAPTURE_SAMPLE_FLASH);
    CHECK(D->Sample.Bytes == R.StillBytes);
    CHECK(D->Sequence >= Armed + 3u);
    /* Fully lit frame inside the pulse, metered by AE (not blown out). */
    uint32_t Luma = MeanLuma(D, &R.E->Pins[MTK_CAPTURE_PIN_STILL].Layout);
    CHECK(Luma > 70 && Luma < 190);
    /* LED off in the same step, after at most the pulse length. */
    CHECK(!R.Hub->Led && R.Hub->LedOffAfter == D->Sequence);
    CHECK((D->Sequence - Armed) * 333333u <= 800u * 10000u);
    CHECK(R.E->Ae.Lines == Lines && R.E->Ae.Gain == Gain);
    CHECK(R.E->Still == MtkCaptureStillIdle);
    CHECK(R.E->Counters.Stills == 1 && R.E->Counters.FlashStills == 1 && !R.E->Counters.LateFlashStills);
    /* Preview kept flowing while the flash ran (it had no buffers). */
    CHECK(R.E->Pins[MTK_CAPTURE_PIN_VIDEO].Dropped > 0);
    /* A second still in the same light flashes again. */
    Settle(&R, 10);
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Settle(&R, 30);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 2 && R.Hub->FlashOns == Before + 2);
    RigFree(&R);
}

static void TestFlashAuto(void)
{
    /* Bright: no flash, the next frame is the still. */
    RIG R = Rig(1, 800, 400, 250);
    RigRun(&R);
    Settle(&R, 30);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashAuto) == MtkCaptureOk);
    CHECK(!MtkCaptureDark(R.E));
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    uint64_t Triggered = R.Hub->Sequence;
    Step(R.Hub, R.E);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1 && R.Hub->Done[MTK_CAPTURE_PIN_STILL][0].Sequence == Triggered + 1u);
    CHECK(!(R.Hub->Done[MTK_CAPTURE_PIN_STILL][0].Sample.Flags & MTK_CAPTURE_SAMPLE_FLASH));
    CHECK(!R.Hub->FlashOns && !LogCountOf(R.Hub, "flash"));
    RigFree(&R);

    /* Dark: flash. */
    R = Rig(1, 800, 3, 250);
    RigRun(&R);
    Settle(&R, 40);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashAuto) == MtkCaptureOk);
    CHECK(MtkCaptureDark(R.E));
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Settle(&R, 30);
    CHECK(R.Hub->FlashOns == 1 && R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1);
    CHECK(R.Hub->Done[MTK_CAPTURE_PIN_STILL][0].Lit == 1.0);
    RigFree(&R);

    /* Off in the dark: no LED. */
    R = Rig(1, 800, 3, 250);
    RigRun(&R);
    Settle(&R, 40);
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Settle(&R, 2);
    CHECK(!R.Hub->FlashOns && R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1);
    RigFree(&R);
}

static void TestFlashLimits(void)
{
    /* A pulse too short to hold a fully lit frame is not used. */
    RIG R = Rig(1, 100, 3, 250);
    RigRun(&R);
    Settle(&R, 40);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOn) == MtkCaptureOk);
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Step(R.Hub, R.E);
    CHECK(!R.Hub->FlashOns && R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1);
    RigFree(&R);

    /* The hub refuses the pulse: unlit still, error counted. */
    R = Rig(1, 800, 3, 250);
    RigRun(&R);
    Settle(&R, 40);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOn) == MtkCaptureOk);
    R.Hub->FlashStatus = MtkCaptureFailed;
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Step(R.Hub, R.E);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1 && R.E->Counters.FlashErrors == 1);
    CHECK(!(R.Hub->Done[MTK_CAPTURE_PIN_STILL][0].Sample.Flags & MTK_CAPTURE_SAMPLE_FLASH));
    R.Hub->FlashStatus = MtkCaptureOk;
    RigFree(&R);

    /* No still buffer during the pulse: LED off at the window's end, the
     * still is taken unlit after exposure recovers. */
    R = Rig(1, 800, 3, 250);
    RigRun(&R);
    Settle(&R, 40);
    uint32_t Lines = R.E->Ae.Lines, Gain = R.E->Ae.Gain;
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOn) == MtkCaptureOk);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Settle(&R, 30);
    CHECK(R.Hub->FlashOns == 1 && !R.Hub->Led && R.E->Counters.LateFlashStills == 1);
    CHECK(R.E->Ae.Lines == Lines || R.E->Ae.Converged);
    CHECK(R.E->Still == MtkCaptureStillWaiting && R.E->StillNoFlash);
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    Step(R.Hub, R.E);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1 && R.Hub->FlashOns == 1);
    CHECK(R.Hub->Done[MTK_CAPTURE_PIN_STILL][0].Lit == 0.0);
    RigFree(&R);

    /* The still pin leaves Run mid-flash: LED off, exposure restored. */
    R = Rig(1, 800, 3, 250);
    RigRun(&R);
    Settle(&R, 40);
    Lines = R.E->Ae.Lines;
    Gain = R.E->Ae.Gain;
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOn) == MtkCaptureOk);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Settle(&R, 2);
    CHECK(R.Hub->Led && R.E->Still == MtkCaptureStillFlash);
    CHECK(MtkCaptureSetState(R.E, MTK_CAPTURE_PIN_STILL, MtkCapturePause) == MtkCaptureOk);
    CHECK(!R.Hub->Led && R.E->Still == MtkCaptureStillIdle);
    CHECK(R.E->Ae.Lines == Lines && R.E->Ae.Gain == Gain);
    /* Stopping both pins mid-flash turns the LED off before the hub stops. */
    CHECK(MtkCaptureSetState(R.E, MTK_CAPTURE_PIN_STILL, MtkCaptureRun) == MtkCaptureOk);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Settle(&R, 2);
    CHECK(R.Hub->Led);
    int Mark = R.Hub->LogCount;
    CHECK(MtkCaptureSetState(R.E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(R.E, MTK_CAPTURE_PIN_STILL, MtkCaptureStop) == MtkCaptureOk);
    CHECK(LogIndex(R.Hub, "led-off", Mark) >= 0 && LogIndex(R.Hub, "led-off", Mark) < LogIndex(R.Hub, "stop", Mark));
    CHECK(!R.Hub->Led && R.E->Ae.Lines == Lines && R.E->Ae.Gain == Gain && !R.E->Started);
    RigFree(&R);
}

static void TestTorch(void)
{
    RIG R = Rig(1, 800, 3, 250);
    /* Requested before streaming: applied at Start. */
    CHECK(MtkCaptureSetTorch(R.E, 1) == MtkCaptureOk);
    CHECK(!R.Hub->TorchOns);
    RigRun(&R);
    CHECK(R.Hub->TorchOns == 1 && R.Hub->Led);
    CHECK(LogIndex(R.Hub, "torch", 0) > LogIndex(R.Hub, "start", 0));
    Settle(&R, 30);
    /* With the torch lit a flash still does not pulse. */
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOn) == MtkCaptureOk);
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Step(R.Hub, R.E);
    CHECK(!R.Hub->FlashOns && R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1 && R.Hub->Led);
    /* Off while streaming. */
    CHECK(MtkCaptureSetTorch(R.E, 0) == MtkCaptureOk);
    CHECK(!R.Hub->Led);
    CHECK(MtkCaptureSetTorch(R.E, 1) == MtkCaptureOk && R.Hub->Led);
    /* Stop turns it off (hub); the next start lights it again. */
    for (uint32_t P = 0; P < MTK_CAPTURE_PINS; ++P) CHECK(MtkCaptureSetState(R.E, P, MtkCaptureStop) == MtkCaptureOk);
    CHECK(!R.Hub->Led);
    RigRun(&R);
    CHECK(R.Hub->Led && R.Hub->TorchOns == 3);
    /* A flash still while torch is toggled on mid-pulse leaves it lit. */
    CHECK(MtkCaptureSetTorch(R.E, 0) == MtkCaptureOk);
    Settle(&R, 20);
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Settle(&R, 2);
    CHECK(R.E->Still == MtkCaptureStillFlash);
    CHECK(MtkCaptureSetTorch(R.E, 1) == MtkCaptureOk);
    Settle(&R, 30);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 2 && R.Hub->Led && R.E->Torch);
    /* Closing resets flash and torch for the next client. */
    for (uint32_t P = 0; P < MTK_CAPTURE_PINS; ++P) CHECK(MtkCaptureSetState(R.E, P, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureRelease(R.E);
    CHECK(!R.E->Torch && R.E->FlashMode == MtkCaptureFlashOff && !R.Hub->Led);
    RigFree(&R);

    /* The hub refuses torch: reported, state unchanged. */
    R = Rig(1, 800, 3, 250);
    RigRun(&R);
    R.Hub->TorchStatus = MtkCaptureUnsupported;
    CHECK(MtkCaptureSetTorch(R.E, 1) == MtkCaptureUnsupported && !R.E->Torch);
    R.Hub->TorchStatus = MtkCaptureOk;
    RigFree(&R);

    /* No flash on the slot. */
    R = Rig(0, 0, 100, 0);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOn) == MtkCaptureUnsupported);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashAuto) == MtkCaptureUnsupported);
    CHECK(MtkCaptureSetFlashMode(R.E, MtkCaptureFlashOff) == MtkCaptureOk);
    CHECK(MtkCaptureSetFlashMode(R.E, (MTK_CAPTURE_FLASH_MODE)9) == MtkCaptureInvalid);
    CHECK(MtkCaptureSetTorch(R.E, 1) == MtkCaptureUnsupported);
    RigRun(&R);
    Settle(&R, 5);
    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Step(R.Hub, R.E);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1 && !LogCountOf(R.Hub, "flash"));
    RigFree(&R);
}

/* Open/Start on the first pin to leave Stop, Stop on the last pin to
 * reach it, Close only when the filter closes; never a frame held across
 * Close and never an Acquire outside Start..Stop. */
static void TestLifecycle(void)
{
    RIG R = Rig(1, 800, 100, 0);
    HUB *H = R.Hub;
    MTK_CAPTURE_ENGINE *E = R.E;
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(H->Opens == 1 && H->Starts == 1);
    CHECK(LogIndex(H, "open", 0) == 0 && LogIndex(H, "start", 0) == 1 && LogIndex(H, "exposure", 0) == 2);
    CHECK(MtkCaptureSetFormat(E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 480, 0, 0) == MtkCaptureWrongState);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCapturePause) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_STILL, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(H->Opens == 1 && H->Starts == 1);
    Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 3);
    Settle(&R, 5);
    CHECK(H->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 3);
    for (int I = 0; I < 3; ++I) {
        CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][I].Sample.PictureNumber == (uint64_t)I + 1u);
        CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][I].Sample.DropCount == 0);
    }
    /* Out of buffers: drops are counted and reported on the next sample. */
    Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 1);
    Step(H, E);
    CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][3].Sample.PictureNumber == 6 &&
          H->Done[MTK_CAPTURE_PIN_VIDEO][3].Sample.DropCount == 2);
    /* Frames the hub finished but nobody acquired count as dropped too. */
    Produce(H);
    Produce(H);
    Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 1);
    MtkCaptureProcess(E);
    CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][4].Sample.DropCount == 3);
    /* Timestamps advance by the frame interval and are frame starts. */
    CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][1].Sample.Time - H->Done[MTK_CAPTURE_PIN_VIDEO][0].Sample.Time == 333333);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    CHECK(H->Stops == 0);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_STILL, MtkCaptureStop) == MtkCaptureOk);
    CHECK(H->Stops == 1 && H->Closes == 0 && !H->Held);
    /* Nothing is acquired while stopped. */
    Produce(H);
    MtkCaptureProcess(E);
    CHECK(!H->Violations);
    /* Restart reuses the open client. */
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    CHECK(H->Opens == 1 && H->Starts == 2);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureRelease(E);
    CHECK(H->Closes == 1 && H->Stops == 2);
    int Last = H->LogCount;
    MtkCaptureRelease(E);
    CHECK(H->LogCount == Last);
    /* Unconfigured pins cannot leave Stop; bad arguments are refused. */
    MTK_CAPTURE_ENGINE *Fresh = NewEngine(H);
    CHECK(MtkCaptureSetState(Fresh, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureWrongState);
    CHECK(MtkCaptureTrigger(Fresh) == MtkCaptureWrongState);
    CHECK(MtkCaptureSetState(Fresh, 2, MtkCaptureAcquire) == MtkCaptureInvalid);
    CHECK(MtkCaptureSetState(Fresh, 0, (MTK_CAPTURE_PIN_STATE)4) == MtkCaptureInvalid);
    CHECK(MtkCaptureSetFormat(Fresh, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 1280, 720, 0, 0) == MtkCaptureInvalid);
    CHECK(MtkCaptureSetFormat(Fresh, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 480, 0, 100000) == MtkCaptureInvalid);
    CHECK(MtkCaptureSetFormat(Fresh, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 480, 600, 0) == MtkCaptureInvalid);
    CHECK(MtkCaptureInitialize(Fresh, &H->Sensor, NULL, H) == MtkCaptureInvalid);
    MTK_CAPTURE_OPS Missing = Ops;
    Missing.Complete = NULL;
    CHECK(MtkCaptureInitialize(Fresh, &H->Sensor, &Missing, H) == MtkCaptureInvalid);
    free(Fresh);
    CHECK(!H->Violations);
    free(E);
    FreeHub(H);

    /* A slower pin rate drops every other frame evenly. */
    R = Rig(0, 0, 100, 0);
    CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 360, 0, 666666) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(R.E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    Queue(R.Hub, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 10);
    Settle(&R, 20);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 10);
    for (int I = 1; I < 10; ++I) {
        CHECK(R.Hub->Done[MTK_CAPTURE_PIN_VIDEO][I].Sample.Time - R.Hub->Done[MTK_CAPTURE_PIN_VIDEO][I - 1].Sample.Time == 666666);
        CHECK(R.Hub->Done[MTK_CAPTURE_PIN_VIDEO][I].Sample.Duration == 666666);
        CHECK(R.Hub->Done[MTK_CAPTURE_PIN_VIDEO][I].Sample.DropCount == 0);
    }
    RigFree(&R);
}

static void TestShortStillRetry(void)
{
    RIG R = Rig(0, 0, 100, 0);
    RigRun(&R);
    Settle(&R, 4);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);

    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes - 1u, 1);
    Step(R.Hub, R.E);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1);
    CHECK(R.Hub->Done[MTK_CAPTURE_PIN_STILL][0].Sample.Bytes == 0);
    CHECK(R.E->Counters.ShortBuffers == 1 && R.E->Counters.Stills == 0);
    CHECK(R.E->Pins[MTK_CAPTURE_PIN_STILL].Delivered == 0);
    CHECK(R.E->Still == MtkCaptureStillWaiting);

    Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
    Step(R.Hub, R.E);
    CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == 2);
    CHECK(R.Hub->Done[MTK_CAPTURE_PIN_STILL][1].Sample.Bytes == R.StillBytes);
    CHECK(R.E->Counters.Stills == 1 && R.E->Pins[MTK_CAPTURE_PIN_STILL].Delivered == 1);
    CHECK(R.E->Still == MtkCaptureStillIdle);
    RigFree(&R);
}

static void TestOverlapFallback(void)
{
    RIG R = Rig(0, 0, 400, 0);
    HUB *H = R.Hub;
    CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 360, 644, 0) == MtkCaptureOk);
    CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_STILL, MtkIspNv12, 640, 360, 644, 0) == MtkCaptureOk);
    R.VideoBytes = R.E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Bytes;
    R.StillBytes = R.E->Pins[MTK_CAPTURE_PIN_STILL].Layout.Bytes;
    CHECK(R.VideoBytes == R.StillBytes);
    H->Scene = SceneRamp;
    RigRun(&R);

    uint8_t *Shared = malloc(R.VideoBytes);
    CHECK(Shared);
    memset(Shared, 0xA5, R.VideoBytes);
    QueueBuffer(H, MTK_CAPTURE_PIN_VIDEO, Shared, R.VideoBytes, NULL);
    QueueBuffer(H, MTK_CAPTURE_PIN_STILL, Shared, R.StillBytes, NULL);
    CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
    Step(H, R.E);

    CHECK(H->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 1 && H->DoneCount[MTK_CAPTURE_PIN_STILL] == 1);
    CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][0].Sample.Bytes == R.VideoBytes);
    CHECK(H->Done[MTK_CAPTURE_PIN_STILL][0].Sample.Bytes == R.StillBytes);
    CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][0].Buffer.Data ==
          H->Done[MTK_CAPTURE_PIN_STILL][0].Buffer.Data);
    int Varied = 0;
    for (uint32_t X = 1; X < 640u && !Varied; ++X) Varied = Shared[X] != Shared[0];
    CHECK(Varied);
    for (uint32_t Y = 0; Y < 540u; ++Y) {
        uint8_t Padding = Y < 360u ? 16u : 128u;
        for (uint32_t X = 640; X < 644u; ++X)
            CHECK(Shared[(size_t)Y * 644u + X] == Padding);
    }
    CHECK(R.E->Counters.Stills == 1 && R.E->Still == MtkCaptureStillIdle);

    /* Both AVStream clones intentionally alias one allocation in this case. */
    H->Done[MTK_CAPTURE_PIN_STILL][0].Buffer.Data = NULL;
    RigFree(&R);

    /* An incompatible overlapping still clone must remain empty and leave
     * the held video payload byte-for-byte intact. A later distinct clone
     * satisfies the still request. */
    RIG Overlap = Rig(0, 0, 400, 0);
    HUB *OverlapHub = Overlap.Hub;
    CHECK(MtkCaptureSetFormat(Overlap.E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 360, 644, 0) == MtkCaptureOk);
    CHECK(MtkCaptureSetFormat(Overlap.E, MTK_CAPTURE_PIN_STILL, MtkIspNv12, 640, 360, 0, 0) == MtkCaptureOk);
    Overlap.VideoBytes = Overlap.E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Bytes;
    Overlap.StillBytes = Overlap.E->Pins[MTK_CAPTURE_PIN_STILL].Layout.Bytes;
    CHECK(Overlap.StillBytes < Overlap.VideoBytes);
    OverlapHub->Scene = SceneRamp;
    RigRun(&Overlap);

    uint8_t *OverlapShared = malloc(Overlap.VideoBytes);
    CHECK(OverlapShared);
    memset(OverlapShared, 0xA5, Overlap.VideoBytes);
    QueueBuffer(OverlapHub, MTK_CAPTURE_PIN_VIDEO, OverlapShared, Overlap.VideoBytes, NULL);
    QueueBuffer(OverlapHub, MTK_CAPTURE_PIN_STILL, OverlapShared, Overlap.StillBytes, NULL);
    CHECK(MtkCaptureTrigger(Overlap.E) == MtkCaptureOk);
    Step(OverlapHub, Overlap.E);
    CHECK(OverlapHub->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 1 &&
          OverlapHub->Done[MTK_CAPTURE_PIN_VIDEO][0].Sample.Bytes == Overlap.VideoBytes);
    CHECK(OverlapHub->DoneCount[MTK_CAPTURE_PIN_STILL] == 1 &&
          OverlapHub->Done[MTK_CAPTURE_PIN_STILL][0].Sample.Bytes == 0);
    CHECK(Overlap.E->Counters.Stills == 0 && Overlap.E->Still == MtkCaptureStillWaiting);

    const MTK_CAPTURE_LAYOUT *Layout = &Overlap.E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout;
    uint8_t *Expected = malloc(Overlap.VideoBytes);
    MTK_ISP_SCRATCH *Scratch = calloc(1, sizeof(*Scratch));
    CHECK(Expected && Scratch);
    memset(Expected, 0xA5, Overlap.VideoBytes);
    MTK_ISP_RAW_FRAME Raw = {
        OverlapHub->Frame, (uint32_t)OverlapHub->FrameBytes,
        Overlap.E->Sensor.Width, Overlap.E->Sensor.Height, Overlap.E->Sensor.Stride,
        Overlap.E->Sensor.Layout, Overlap.E->Sensor.Order, NULL
    };
    MTK_ISP_OUTPUT Output = {
        Expected, Layout->Stride,
        Layout->Format == MtkIspNv12 ? Expected + Layout->Plane1Offset : NULL,
        Layout->Format == MtkIspNv12 ? Layout->Stride : 0u,
        Layout->Format == MtkIspNv12 ? Layout->Plane1Offset : Layout->Bytes,
        Layout->Format == MtkIspNv12 ? Layout->Bytes - Layout->Plane1Offset : 0u
    };
    CHECK(MtkIspConvert(&Overlap.E->Pins[MTK_CAPTURE_PIN_VIDEO].Plan, &Raw, &Output,
                        0, Layout->Height, Scratch) == MtkIspOk);
    for (uint32_t Y = 0; Y < 540u; ++Y) {
        const uint8_t *Actual = OverlapShared + (size_t)Y * Layout->Stride;
        const uint8_t *Direct = Expected + (size_t)Y * Layout->Stride;
        CHECK(!memcmp(Actual, Direct, 640u));
        uint8_t Padding = Y < 360u ? 16u : 128u;
        for (uint32_t X = 640; X < Layout->Stride; ++X) CHECK(Actual[X] == Padding);
    }

    uint8_t *Snapshot = malloc(Overlap.VideoBytes);
    CHECK(Snapshot);
    memcpy(Snapshot, OverlapShared, Overlap.VideoBytes);
    Queue(OverlapHub, MTK_CAPTURE_PIN_STILL, Overlap.StillBytes, 1);
    Step(OverlapHub, Overlap.E);
    CHECK(OverlapHub->DoneCount[MTK_CAPTURE_PIN_STILL] == 2 &&
          OverlapHub->Done[MTK_CAPTURE_PIN_STILL][1].Sample.Bytes == Overlap.StillBytes);
    CHECK(Overlap.E->Counters.Stills == 1 && Overlap.E->Still == MtkCaptureStillIdle);
    CHECK(!memcmp(OverlapShared, Snapshot, Overlap.VideoBytes));
    free(Snapshot);
    free(Scratch);
    free(Expected);
    OverlapHub->Done[MTK_CAPTURE_PIN_STILL][0].Buffer.Data = NULL;
    RigFree(&Overlap);
}

static void TestHubErrors(void)
{
    /* Busy slot: the transition fails, nothing else happens, retry works. */
    RIG R = Rig(1, 800, 100, 0);
    HUB *H = R.Hub;
    MTK_CAPTURE_ENGINE *E = R.E;
    H->OpenStatus = MtkCaptureBusy;
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureBusy);
    CHECK(E->Pins[MTK_CAPTURE_PIN_VIDEO].State == MtkCaptureStop && !E->Open && !H->Starts);
    H->OpenStatus = MtkCaptureOk;
    /* Start refused (the other slot streams): client stays open. */
    H->StartStatus = MtkCaptureBusy;
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureBusy);
    CHECK(E->Open && !E->Started && E->Pins[MTK_CAPTURE_PIN_VIDEO].State == MtkCaptureStop);
    CHECK(E->Counters.StartErrors == 1);
    H->StartStatus = MtkCaptureOk;
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    CHECK(H->Opens == 1 && H->Starts == 1);
    /* Acquire failures are counted and deliver nothing. */
    Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 2);
    H->AcquireStatus = MtkCaptureFailed;
    Settle(&R, 3);
    CHECK(E->Counters.AcquireErrors == 3 && !H->DoneCount[MTK_CAPTURE_PIN_VIDEO]);
    H->AcquireStatus = MtkCaptureOk;
    /* A short frame is released untouched. */
    H->ShortFrame = 1;
    Step(H, E);
    CHECK(E->Counters.BadFrames == 1 && !H->DoneCount[MTK_CAPTURE_PIN_VIDEO] && !H->Held);
    H->ShortFrame = 0;
    /* Exposure writes failing do not stop the stream. */
    H->ExposureStatus = MtkCaptureFailed;
    Settle(&R, 8);
    CHECK(E->Counters.ExposureErrors > 0 && H->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 2);
    H->ExposureStatus = MtkCaptureOk;
    /* A buffer too small for the format comes back empty. */
    Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes - 1u, 1);
    Step(H, E);
    CHECK(H->Done[MTK_CAPTURE_PIN_VIDEO][2].Sample.Bytes == 0 && E->Counters.ShortBuffers == 1);
    CHECK(E->Pins[MTK_CAPTURE_PIN_VIDEO].Delivered == 2);
    /* A failed conversion also returns its acquired clone empty and does not
     * advance the successful delivery count. */
    uint32_t SourceColumns = E->Pins[MTK_CAPTURE_PIN_VIDEO].Plan.SourceColumns;
    uint64_t ConvertErrors = E->Counters.ConvertErrors;
    E->Pins[MTK_CAPTURE_PIN_VIDEO].Plan.SourceColumns = 0;
    Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 1);
    Step(H, E);
    CHECK(H->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 4 &&
          H->Done[MTK_CAPTURE_PIN_VIDEO][3].Sample.Bytes == 0);
    CHECK(E->Counters.ConvertErrors == ConvertErrors + 1 &&
          E->Pins[MTK_CAPTURE_PIN_VIDEO].Delivered == 2);
    E->Pins[MTK_CAPTURE_PIN_VIDEO].Plan.SourceColumns = SourceColumns;
    /* An empty hub (no new frame) is a no-op. */
    MtkCaptureProcess(E);
    CHECK(E->Counters.AcquireErrors == 3);

    /* Surprise removal mid-stream: Stop then Close; pins keep their state
     * but cannot start until the hub returns. */
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_STILL, MtkCaptureAcquire) == MtkCaptureOk);
    int Mark = H->LogCount;
    MtkCaptureDetach(E);
    CHECK(LogIndex(H, "stop", Mark) == Mark && LogIndex(H, "close", Mark) == Mark + 1);
    CHECK(!E->Open && !E->Started && E->Removed && !H->Held);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_STILL, MtkCaptureStop) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_STILL, MtkCaptureAcquire) == MtkCaptureNoDevice);
    Produce(H);
    MtkCaptureProcess(E);
    MtkCaptureAttach(E);
    CHECK(E->Open && E->Started && H->Opens == 2 && H->Starts == 2);
    Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 1);
    int Done = H->DoneCount[MTK_CAPTURE_PIN_VIDEO];
    Step(H, E);
    CHECK(H->DoneCount[MTK_CAPTURE_PIN_VIDEO] == Done + 1);
    /* Attach with nothing active does not open. */
    MtkCaptureDetach(E);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureAttach(E);
    CHECK(!E->Open && H->Opens == 2);

    /* Device power down while streaming and back. */
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
    CHECK(H->Starts == 3);
    MtkCaptureSuspend(E);
    CHECK(!E->Started && E->Open && H->Stops == 3);
    Produce(H);
    MtkCaptureProcess(E);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_STILL, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(!E->Started);
    MtkCaptureResume(E);
    CHECK(E->Started && H->Starts == 4);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_STILL, MtkCaptureStop) == MtkCaptureOk);
    RigFree(&R);
}

static void TestResumeBeforeHub(void)
{
    for (unsigned RunFirst = 0; RunFirst < 2; ++RunFirst) {
        RIG R = Rig(0, 0, 100, 0);
        HUB *H = R.Hub;
        MTK_CAPTURE_ENGINE *E = R.E;
        CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
        CHECK(H->Starts == 1);
        CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCapturePause) == MtkCaptureOk);
        MtkCaptureSuspend(E);
        CHECK(!E->Started && E->Open && H->Stops == 1);

        /* AVStream can restore RUN before restoring the capture device's D0. */
        if (RunFirst)
            CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
        CHECK(!E->Started && H->Starts == 1);
        H->StartStatus = MtkCaptureNotReady;
        MtkCaptureResume(E);
        if (!RunFirst)
            CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureRun) == MtkCaptureOk);
        CHECK(E->StartDeferred && !E->Started && H->Starts == 1);
        MtkCaptureProcess(E);
        CHECK(E->StartDeferred && !E->Started && !E->Counters.StartErrors);

        /* The hub now reaches D0 and signals its open client. */
        H->StartStatus = MtkCaptureOk;
        MtkCaptureProcess(E);
        CHECK(E->Started && !E->StartDeferred && H->Starts == 2);
        Queue(H, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 1);
        Step(H, E);
        CHECK(H->DoneCount[MTK_CAPTURE_PIN_VIDEO] == 1);

        /* A final STOP cancels recovery before the hub becomes available. */
        MtkCaptureSuspend(E);
        H->StartStatus = MtkCaptureNotReady;
        MtkCaptureResume(E);
        CHECK(E->StartDeferred && !E->Started);
        CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
        H->StartStatus = MtkCaptureOk;
        MtkCaptureProcess(E);
        CHECK(!E->StartDeferred && !E->Started && H->Starts == 2);
        RigFree(&R);
    }

    /* An initial ACQUIRE can also be deferred. A terminal error ends the
     * automatic restart, leaving the ordinary STOP/ACQUIRE path available. */
    RIG R = Rig(0, 0, 100, 0);
    HUB *H = R.Hub;
    MTK_CAPTURE_ENGINE *E = R.E;
    H->StartStatus = MtkCaptureNotReady;
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(E->StartDeferred && E->Pins[MTK_CAPTURE_PIN_VIDEO].State == MtkCaptureAcquire);
    H->StartStatus = MtkCaptureBusy;
    MtkCaptureProcess(E);
    CHECK(!E->StartDeferred && !E->Started && E->Counters.StartErrors == 1);
    H->StartStatus = MtkCaptureOk;
    MtkCaptureProcess(E);
    CHECK(!H->Starts);
    /* The hub cannot signal a client it did not open. */
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    MtkCaptureRelease(E);
    H->OpenStatus = MtkCaptureNotReady;
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureNotReady);
    CHECK(!E->StartDeferred && E->Pins[MTK_CAPTURE_PIN_VIDEO].State == MtkCaptureStop);
    H->OpenStatus = MtkCaptureOk;
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureStop) == MtkCaptureOk);
    CHECK(MtkCaptureSetState(E, MTK_CAPTURE_PIN_VIDEO, MtkCaptureAcquire) == MtkCaptureOk);
    CHECK(H->Starts == 1);
    RigFree(&R);
}

/* Quantify correction on both RAW windows without hiding the pitch
 * problem; the test supplies the proper row spacing for each window. */
static void TestFrontRows(uint32_t W, uint32_t Stride, uint32_t Period)
{
    const uint32_t H = 1224, RowBytes = W * 10u / 8u;
    const uint32_t OutW = 1216, OutH = 684, YBytes = OutW * OutH;
    static const int8_t Ripple20[10] = {6, 4, 0, -4, -6, -6, -4, 0, 4, 6};
    static const int8_t Ripple10[5] = {6, 2, -5, -5, 2};
    const int8_t *Ripple = Period == 10u ? Ripple10 : Ripple20;
    MTK_ISP_ROW_BIAS Bias;
    uint8_t *Input = calloc(Stride, H);
    uint8_t *Pixels = malloc(YBytes + YBytes / 2u);
    MTK_ISP_SCRATCH *Scratch = calloc(1, sizeof(*Scratch));
    MTK_ISP_PLAN *Plan = calloc(1, sizeof(*Plan));
    CHECK(Input && Pixels && Scratch && Plan);
    MTK_ISP_RAW_FRAME Raw = {Input, Stride * H, W, H, Stride,
                             MtkIspRawPacked10, MtkIspBayerBggr, NULL};
    MTK_ISP_OUTPUT Output = {Pixels, OutW, Pixels + YBytes, OutW, YBytes, YBytes / 2u};
    const MTK_ISP_COLOUR Colour = {491, 256, 350, {2416,-658,-734,-582,2300,-694,-264,-722,2010}, 256};
    MTK_ISP_GEOMETRY G = {0};
    G.CropX = (W - OutH) / 2u; G.CropY = 4; G.CropWidth = OutH; G.CropHeight = OutW;
    G.OutputWidth = OutW; G.OutputHeight = OutH;
    G.Rotation = MtkIspRotationCounterClockwise90; G.Format = MtkIspNv12;
    G.BlackLevel = 64; G.WhiteLevel = 1023;
    CHECK(MtkIspPlan(Plan, &G, &Colour, W, H) == MtkIspOk);
    for (unsigned Scene = 0; Scene < 5; ++Scene) {
        memset(Input, 0, Stride * H);
        for (uint32_t Y = 0; Y < H; ++Y) {
            uint8_t *Row = Input + Stride * Y;
            for (uint32_t X = 0; X < W; ++X) {
                static const int32_t Dark[3] = {17, 32, 23};
                int32_t V = 64 + Dark[BggrChannel(X, Y)];
                if (Scene == 1) V += (int32_t)(Y / 24u);
                if (Scene == 2 && X < W / 2 && Y < H / 2) V += Ripple[(Y / 2) % (Period / 2u)];
                if (Scene == 3) V += 460 + Ripple[(Y / 2) % (Period / 2u)];
                if (Scene == 4) V += Ripple[(Y / 2) % (Period / 2u)];
                PutSample(Row, X, (uint32_t)V, Raw.Layout);
            }
            memset(Row + RowBytes, 0xcc, Stride - RowBytes);
        }
        const int Active = MtkIspMeasureRowBias(&Raw, 64, &Bias);
        CHECK(Active == (Scene == 4));
    }
    int Spread[2] = {0};
    for (unsigned Correct = 0; Correct < 2; ++Correct) {
        Raw.Bias = Correct ? &Bias : NULL;
        CHECK(MtkIspConvert(Plan, &Raw, &Output, 0, OutH, Scratch) == MtkIspOk);
        uint32_t Low = 255, High = 0;
        for (uint32_t X = 8; X < OutW - 8; ++X) {
            uint32_t Luma = Pixels[OutW * (OutH / 2) + X];
            if (Luma < Low) Low = Luma;
            if (Luma > High) High = Luma;
        }
        Spread[Correct] = (int)(High - Low);
    }
    if (Spread[0] < 8 || Spread[1] > 1)
        fprintf(stderr, "OV08D10 %u-row luma spread: %d before, %d after\n", Period, Spread[0], Spread[1]);
    CHECK(Spread[0] >= 8 && Spread[1] <= 1);
    printf("OV08D10 %u-row synthetic luma range before %d after %d\n", Period, Spread[0], Spread[1]);
    if (Stride > RowBytes) CHECK(Input[RowBytes] == 0xcc && Input[Stride * H - 1] == 0xcc);
    Raw.Bias = NULL;
    Raw.Bytes--;
    CHECK(!MtkIspMeasureRowBias(&Raw, 64, &Bias));
    Raw.Bytes++; Raw.Stride = RowBytes - 1u;
    CHECK(!MtkIspMeasureRowBias(&Raw, 64, &Bias));
    Raw.Stride = Stride; Raw.Width = 1280;
    CHECK(!MtkIspMeasureRowBias(&Raw, 64, &Bias));
    free(Plan); free(Scratch); free(Pixels); free(Input);
}

static void TestLiveRoll(uint32_t Width, uint32_t Height, uint32_t Stride, MTK_ISP_ROTATION Mount)
{
    static const struct {
        int32_t Degrees;
        MTK_ISP_ROTATION Front, Rear;
    } Turn[] = {
        {0, MtkIspRotationCounterClockwise90, MtkIspRotationClockwise90},
        {90, MtkIspRotationNone, MtkIspRotation180},
        {180, MtkIspRotationClockwise90, MtkIspRotationCounterClockwise90},
        {-90, MtkIspRotation180, MtkIspRotationNone},
        {0, MtkIspRotationCounterClockwise90, MtkIspRotationClockwise90}
    };
    MTK_CAPTURE_SENSOR S = MakeSensor(Width, Height, 0, 0);
    S.Rotation = Mount;
    S.Layout = MtkIspRawPacked10;
    S.Stride = Stride;
    S.Bytes = Stride * Height;
    RIG R = {0};
    R.Hub = NewHub(&S);
    R.Hub->Scene = SceneRamp;
    R.E = NewEngine(R.Hub);
    CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_VIDEO, MtkIspNv12, 640, 480, 0, 0) == MtkCaptureOk);
    CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_STILL, MtkIspYuy2, 640, 480, 0, 0) == MtkCaptureOk);
    R.VideoBytes = R.E->Pins[MTK_CAPTURE_PIN_VIDEO].Layout.Bytes;
    R.StillBytes = R.E->Pins[MTK_CAPTURE_PIN_STILL].Layout.Bytes;
    RigRun(&R);
    for (unsigned I = 0; I < sizeof(Turn) / sizeof(Turn[0]); ++I) {
        CHECK(MtkCaptureSetRoll(R.E, Turn[I].Degrees) == MtkCaptureOk && R.E->Roll == Turn[I].Degrees);
        CHECK(MtkCaptureSetRoll(R.E, 45) == MtkCaptureInvalid && R.E->Roll == Turn[I].Degrees);
        for (unsigned P = 0; P < MTK_CAPTURE_PINS; ++P) {
            const MTK_ISP_GEOMETRY *G = &R.E->Pins[P].Plan.Geometry;
            const int Swap = MtkIspRotationSwapsAxes(G->Rotation);
            MTK_ISP_ROTATION Expected = Mount == MtkIspRotationCounterClockwise90 ? Turn[I].Front : Turn[I].Rear;
            CHECK(G->Rotation == Expected && G->OutputWidth == 640u && G->OutputHeight == 480u);
            const int Wide = (int)(Swap ? G->CropHeight : G->CropWidth);
            const int High = (int)(Swap ? G->CropWidth : G->CropHeight);
            CHECK(abs(Wide * 3 - High * 4) < 8);
            CHECK(!((G->CropX | G->CropY | G->CropWidth | G->CropHeight) & 1u));
            CHECK(G->CropX + G->CropWidth <= Width && G->CropY + G->CropHeight <= Height);
            CHECK(R.E->Pins[P].State == MtkCaptureRun);
        }
        Queue(R.Hub, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 1);
        Queue(R.Hub, MTK_CAPTURE_PIN_STILL, R.StillBytes, 1);
        CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
        Step(R.Hub, R.E);
        CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_VIDEO] == (int)I + 1);
        CHECK(R.Hub->DoneCount[MTK_CAPTURE_PIN_STILL] == (int)I + 1);
        CHECK(R.Hub->Done[MTK_CAPTURE_PIN_VIDEO][I].Sample.Bytes == R.VideoBytes);
        CHECK(R.Hub->Done[MTK_CAPTURE_PIN_STILL][I].Sample.Bytes == R.StillBytes);
    }
    RigFree(&R);
}

int main(void)
{
    TestLiveRoll(1632, 1224, 2048, MtkIspRotationCounterClockwise90);
    TestLiveRoll(2112, 1568, 2688, MtkIspRotationClockwise90);
    TestLiveRoll(1536, 1568, 1920, MtkIspRotationClockwise90);
    TestFrontRows(1632u, 2048u, 20u);
    TestFrontRows(1536u, 1920u, 20u);
    TestFrontRows(1536u, 1920u, 10u);
    {
        RIG R = Rig(0, 0, 400, 0);
        CHECK(MtkCaptureSetFormat(R.E, MTK_CAPTURE_PIN_STILL, MtkIspNv12, 640, 360, 644, 0) == MtkCaptureOk);
        RigRun(&R);
        Settle(&R, 30);
        Queue(R.Hub, MTK_CAPTURE_PIN_VIDEO, R.VideoBytes, 1);
        Queue(R.Hub, MTK_CAPTURE_PIN_STILL, 644 * 540, 1);
        CHECK(MtkCaptureTrigger(R.E) == MtkCaptureOk);
        Step(R.Hub, R.E);
        CHECK(R.Hub->DoneCount[0] == 1 && R.Hub->DoneCount[1] == 1);
        for (unsigned Y = 0; Y < 540; ++Y) {
            uint8_t *D = R.Hub->Done[MTK_CAPTURE_PIN_STILL][0].Buffer.Data + Y * 644;
            CHECK(!memcmp(D, R.Hub->Done[MTK_CAPTURE_PIN_VIDEO][0].Buffer.Data + Y * 640, 640));
            uint8_t Padding = Y < 360u ? 16u : 128u;
            for (unsigned X = 640; X < 644; ++X) CHECK(D[X] == Padding);
        }
        RigFree(&R);
    }
    TestSizes();
    TestLayout();
    TestRawLumaDiagnostic();
    TestTime();
    TestConversion(2104, 1560, MtkIspNv12, 1280, 720, 1344);
    TestConversion(2104, 1560, MtkIspYuy2, 640, 480, 0);
    TestConversion(1632, 1224, MtkIspNv12, 1632, 1224, 0);
    TestConversion(2112, 1568, MtkIspYuy2, 1920, 1080, 1936);
    TestCropColour();
    TestAe();
    TestFlashOn();
    TestFlashAuto();
    TestFlashLimits();
    TestTorch();
    TestLifecycle();
    TestShortStillRetry();
    TestOverlapFallback();
    TestHubErrors();
    TestResumeBeforeHub();
    printf("CaptureCoreTest: %u checks passed\n", Checks);
    return 0;
}
