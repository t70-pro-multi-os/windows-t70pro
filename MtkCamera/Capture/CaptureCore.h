/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAPTURE_CORE_H
#define MTK_CAPTURE_CORE_H

#include "CameraIsp.h"

/* Portable core of the camera capture driver (MtkCamera.sys): the format
 * list derived from the sensor's streaming mode, crop and scale geometry,
 * frame pacing and timestamps, the AE/AWB loop, the still trigger with its
 * flash and torch state machine, and the hub client lifetime (open, start,
 * stop, close, removal, suspend). It has no kernel dependencies: the driver
 * reaches the camera hub and the AVStream queues through MTK_CAPTURE_OPS.
 *
 * Nothing here locks. The driver serialises every call on one engine,
 * including MtkCaptureProcess on its worker thread, at PASSIVE_LEVEL. */

#define MTK_CAPTURE_PIN_VIDEO 0u
#define MTK_CAPTURE_PIN_STILL 1u
#define MTK_CAPTURE_PINS 2u

#define MTK_CAPTURE_MAX_SIZES 8u
/* Quads sampled per frame for AE and AWB statistics. */
#define MTK_CAPTURE_STATS_BUDGET 4096u
/* A pin may run at the sensor rate or slower, down to this many times the
 * sensor frame interval; slower rates drop frames evenly. */
#define MTK_CAPTURE_SLOWEST_DIVIDER 4u
/* Auto flash fires when the scene needs at least this analog gain (Q10)
 * at the longest exposure of the nominal frame. */
#define MTK_CAPTURE_AUTO_FLASH_GAIN 4096u
/* Frames after the one that turned the LED on that may still have rows
 * exposed before it lit: the one being read out and the next. */
#define MTK_CAPTURE_FLASH_RISE_FRAMES 2u

typedef enum {
    MtkCaptureOk = 0,
    MtkCaptureEmpty,        /* no new frame, no queued buffer */
    MtkCaptureBusy,         /* the hub slot or the SoC block is in use */
    MtkCaptureNoDevice,     /* no hub, or no sensor in the slot */
    MtkCaptureInvalid,
    MtkCaptureUnsupported,
    MtkCaptureWrongState,
    MtkCaptureFailed,
    MtkCaptureNotReady     /* the open hub is still resuming */
} MTK_CAPTURE_STATUS;

/* Same order and values as KSSTATE. */
typedef enum {
    MtkCaptureStop = 0,
    MtkCaptureAcquire = 1,
    MtkCapturePause = 2,
    MtkCaptureRun = 3
} MTK_CAPTURE_PIN_STATE;

typedef enum {
    MtkCaptureFlashOff = 0,
    MtkCaptureFlashOn = 1,
    MtkCaptureFlashAuto = 2
} MTK_CAPTURE_FLASH_MODE;

/* Streaming mode of the slot as the hub reports it. */
typedef struct {
    uint32_t Width, Height;          /* raw frame, pixels */
    uint32_t Stride, Bytes;          /* raw DMA layout */
    MTK_ISP_RAW_LAYOUT Layout;
    MTK_ISP_BAYER Order;
    uint16_t BlackLevel, WhiteLevel; /* 10-bit */
    uint32_t FrameInterval;          /* 100 ns */
    MTK_ISP_AE_LIMITS Ae;
    uint32_t InitialLines, InitialGain;
    int16_t Ccm[9];                  /* Q10, D65 */
    uint16_t AwbGainR, AwbGainB;     /* Q8, D65 */
    uint32_t HasFlash;
    uint32_t FlashMaxMs;
    uint32_t SensorId;              /* choose corrections by module, never by camera index */
    MTK_ISP_ROTATION Rotation;      /* correction applied by the software ISP */
} MTK_CAPTURE_SENSOR;

/* One corrected output size and the centred raw crop that feeds it. */
typedef struct {
    uint32_t Width, Height;
    uint32_t CropX, CropY, CropWidth, CropHeight;
    uint32_t Wide;                   /* 16:9, else 4:3 */
} MTK_CAPTURE_SIZE;

/* Memory layout of one output frame in a capture buffer. */
typedef struct {
    MTK_ISP_PIXEL_FORMAT Format;
    uint32_t Width, Height;          /* image */
    uint32_t Stride;                 /* bytes per row of plane 0 (and of the NV12 CbCr plane) */
    uint32_t Plane1Offset;           /* NV12 CbCr plane; 0 for YUY2 */
    uint32_t Bytes;                  /* whole frame */
} MTK_CAPTURE_LAYOUT;

typedef struct {
    const uint8_t *Data;
    uint32_t Bytes;
    uint32_t Index;                  /* hub frame index for Release */
    uint64_t Sequence;               /* hub frame counter since Start */
    int64_t Time;                    /* end of frame, 100 ns, QPC epoch */
    uint32_t Lines, Gain;            /* exposure the hub reports for this frame */
    uint32_t Dropped;                /* hub frames never acquired since the previous acquire */
} MTK_CAPTURE_FRAME;

typedef struct {
    uint8_t *Data;
    uint32_t Bytes;
    void *Token;                     /* the driver's stream pointer */
} MTK_CAPTURE_BUFFER;

#define MTK_CAPTURE_SAMPLE_FLASH 1u  /* exposed under the flash LED */

typedef struct {
    uint32_t Bytes;                  /* 0: buffer returned empty */
    int64_t Time;                    /* start of frame, 100 ns, QPC epoch */
    uint64_t Duration;               /* 100 ns */
    uint64_t PictureNumber;          /* frames presented to the pin since Run, delivered or dropped */
    uint64_t DropCount;
    uint32_t Flags;
} MTK_CAPTURE_SAMPLE;

#define MTK_CAPTURE_RAW_LUMA_DIAG_MAGIC 0x31444C4Du /* MLD1 */
#define MTK_CAPTURE_RAW_LUMA_DIAG_VERSION 2u
#define MTK_CAPTURE_RAW_LUMA_DIAG_MIN_RECORDS 3u
#define MTK_CAPTURE_RAW_LUMA_DIAG_MAX_RECORDS 6u
#define MTK_CAPTURE_RAW_LUMA_DIAG_FRAME_STEP 4u

/* Numeric-only snapshot of one converted front frame. The signed
 * coefficient pairs describe 20- and 10-position RAW and luma components. */
typedef struct {
    uint64_t Sequence;
    int64_t Time;
    uint32_t SensorId;
    uint32_t RawWidth, RawHeight, RawStride, RawLayout, BayerOrder;
    uint32_t BlackLevel, WhiteLevel, ExposureLines, AnalogGain, FrameInterval;
    uint32_t CropX, CropY, CropWidth, CropHeight;
    uint32_t OutputWidth, OutputHeight, OutputStride, OutputFormat, OutputPlane1Offset;
    int32_t RawCosQ8, RawSinQ8, LumaCosQ8, LumaSinQ8;
    uint32_t RawSamples, LumaSamples, RowBiasApplied, Reserved;
    int32_t Raw10CosQ8, Raw10SinQ8, Luma10CosQ8, Luma10SinQ8;
} MTK_CAPTURE_RAW_LUMA_DIAG_RECORD;

typedef struct {
    uint32_t Magic, Version, Size, Count;
    MTK_CAPTURE_RAW_LUMA_DIAG_RECORD Record[MTK_CAPTURE_RAW_LUMA_DIAG_MAX_RECORDS];
} MTK_CAPTURE_RAW_LUMA_DIAG_REPORT;

/* Hub client and buffer queue callbacks, all at PASSIVE_LEVEL. */
typedef struct {
    MTK_CAPTURE_STATUS (*Open)(void *Context);
    MTK_CAPTURE_STATUS (*Start)(void *Context);
    MTK_CAPTURE_STATUS (*Acquire)(void *Context, MTK_CAPTURE_FRAME *Frame);
    void (*Release)(void *Context, uint32_t Index);
    MTK_CAPTURE_STATUS (*SetExposure)(void *Context, uint32_t Lines, uint32_t Gain);
    MTK_CAPTURE_STATUS (*SetFlash)(void *Context, uint8_t On, uint32_t TimeoutMs);
    void (*Stop)(void *Context);
    void (*Close)(void *Context);
    /* Oldest queued buffer of a running pin; MtkCaptureEmpty if none. */
    MTK_CAPTURE_STATUS (*GetBuffer)(void *Context, uint32_t Pin, MTK_CAPTURE_BUFFER *Buffer);
    void (*Complete)(void *Context, uint32_t Pin, MTK_CAPTURE_BUFFER *Buffer, const MTK_CAPTURE_SAMPLE *Sample);
    /* Optional opt-in callback; called only for records 3 through 6. */
    void (*RawLumaDiagnostic)(void *Context, const MTK_CAPTURE_RAW_LUMA_DIAG_REPORT *Report);
} MTK_CAPTURE_OPS;

typedef struct {
    uint64_t Interval;               /* output, 100 ns */
    int64_t Next;
    uint8_t Primed;
} MTK_CAPTURE_PACER;

typedef struct {
    MTK_CAPTURE_PIN_STATE State;
    uint8_t Configured;
    uint8_t ColourValid;
    uint16_t PlanGainR, PlanGainB;   /* colour the plan holds */
    uint32_t SizeIndex;
    MTK_CAPTURE_LAYOUT Layout;
    uint64_t Interval;
    MTK_CAPTURE_PACER Pacer;
    uint64_t Delivered, Dropped;
    MTK_ISP_PLAN Plan;
} MTK_CAPTURE_PIN;

typedef enum {
    MtkCaptureStillIdle = 0,
    MtkCaptureStillWaiting,          /* trigger latched, next frame with a buffer */
    MtkCaptureStillFlash             /* LED on, waiting for a lit, exposed frame */
} MTK_CAPTURE_STILL_STATE;

typedef struct {
    uint64_t Frames;                 /* acquired */
    uint64_t AcquireErrors;
    uint64_t BadFrames;              /* rejected by the ISP (short or malformed) */
    uint64_t ExposureErrors;
    uint64_t FlashErrors;
    uint64_t ConvertErrors;
    uint64_t ShortBuffers;
    uint64_t Stills, FlashStills, LateFlashStills;
    uint64_t StartErrors;
} MTK_CAPTURE_COUNTERS;

typedef struct {
    MTK_CAPTURE_SENSOR Sensor;
    int32_t Roll;                 /* explicit clockwise client roll, in degrees */
    MTK_CAPTURE_SIZE Sizes[MTK_CAPTURE_MAX_SIZES];
    uint32_t SizeCount;
    const MTK_CAPTURE_OPS *Ops;
    void *Context;

    uint8_t Open, Started, Removed, Suspended, StartDeferred;
    MTK_ISP_AE Ae;
    MTK_ISP_AWB Awb;
    MTK_ISP_STATS Stats;
    MTK_CAPTURE_PIN Pins[MTK_CAPTURE_PINS];

    MTK_CAPTURE_FLASH_MODE FlashMode;
    uint8_t Torch;
    MTK_CAPTURE_STILL_STATE Still;
    uint8_t StillNoFlash;            /* the flash attempt for this trigger is over */
    uint8_t StillHold;               /* frames to let exposure recover before an unlit still */
    uint64_t FlashFirst, FlashLast;  /* hub sequences fully exposed under the LED */
    uint32_t SavedLines, SavedGain;
    uint16_t SavedAwbR, SavedAwbB;

    MTK_CAPTURE_COUNTERS Counters;
    MTK_ISP_PLAN StatsPlan;
    MTK_ISP_SCRATCH Scratch;
    uint8_t RawLumaDiagnosticEnabled;
    uint32_t RawLumaDiagnosticFramesSeen;
    MTK_CAPTURE_RAW_LUMA_DIAG_REPORT RawLumaDiagnostic;
} MTK_CAPTURE_ENGINE;

MTK_CAPTURE_STATUS MtkCaptureSensorCheck(const MTK_CAPTURE_SENSOR *Sensor);
/* Output sizes in descending area: full 4:3, 1920x1080 when the 16:9 crop
 * holds it, 1280x960, 1280x720, 640x480, 640x360; never upscaled. */
uint32_t MtkCaptureSizes(const MTK_CAPTURE_SENSOR *Sensor, MTK_CAPTURE_SIZE *Sizes, uint32_t Capacity);
/* StrideWidth is biWidth in pixels (>= Width) or 0 for Width. Rows of
 * plane 0 start on 4-byte boundaries, as for DirectShow and KS video. */
MTK_CAPTURE_STATUS MtkCaptureLayout(MTK_ISP_PIXEL_FORMAT Format, uint32_t Width, uint32_t Height,
    uint32_t StrideWidth, MTK_CAPTURE_LAYOUT *Layout);
/* biSizeImage of the default layout (stride from the width). */
uint32_t MtkCaptureImageBytes(MTK_ISP_PIXEL_FORMAT Format, uint32_t Width, uint32_t Height);
int MtkCaptureIntervalValid(const MTK_CAPTURE_SENSOR *Sensor, uint64_t Interval);

int64_t MtkCaptureQpcTo100ns(int64_t Qpc, int64_t Frequency);
/* A frame stamped Time (QPC epoch) shown on a clock that reads ClockNow
 * while the QPC epoch reads Now. */
int64_t MtkCaptureClockTime(int64_t ClockNow, int64_t Now, int64_t Time);
void MtkCapturePacerReset(MTK_CAPTURE_PACER *Pacer, uint64_t Interval);
int MtkCapturePacerTake(MTK_CAPTURE_PACER *Pacer, int64_t Time, uint64_t SourceInterval);

MTK_CAPTURE_STATUS MtkCaptureInitialize(MTK_CAPTURE_ENGINE *Engine, const MTK_CAPTURE_SENSOR *Sensor,
    const MTK_CAPTURE_OPS *Ops, void *Context);
/* Enabled only for an OV08D10 engine with a numerical diagnostic callback. */
void MtkCaptureEnableRawLumaDiagnostic(MTK_CAPTURE_ENGINE *Engine, uint8_t Enable);
/* Only while the pin is stopped. Interval 0 picks the sensor rate. */
MTK_CAPTURE_STATUS MtkCaptureSetFormat(MTK_CAPTURE_ENGINE *Engine, uint32_t Pin, MTK_ISP_PIXEL_FORMAT Format,
    uint32_t Width, uint32_t Height, uint32_t StrideWidth, uint64_t Interval);
/* Leaving Stop requests a stream. A hub not yet in D0 defers the
 * start to its ready signal; other failures leave the old state. The last pin
 * to Stop stops the stream and clears any deferred start. */
MTK_CAPTURE_STATUS MtkCaptureSetState(MTK_CAPTURE_ENGINE *Engine, uint32_t Pin, MTK_CAPTURE_PIN_STATE State);
/* Client roll composes with the installed camera angle. Connected media
 * keeps its dimensions and stride when the angle changes. */
MTK_CAPTURE_STATUS MtkCaptureSetRoll(MTK_CAPTURE_ENGINE *Engine, int32_t Degrees);
int MtkCaptureActive(const MTK_CAPTURE_ENGINE *Engine);
/* Last filter closed: close the hub client and reset flash and torch. */
void MtkCaptureRelease(MTK_CAPTURE_ENGINE *Engine);
/* The hub is going away: stop and close the client; pins keep their state
 * but receive nothing until MtkCaptureAttach. */
void MtkCaptureDetach(MTK_CAPTURE_ENGINE *Engine);
void MtkCaptureAttach(MTK_CAPTURE_ENGINE *Engine);
void MtkCaptureSuspend(MTK_CAPTURE_ENGINE *Engine);
void MtkCaptureResume(MTK_CAPTURE_ENGINE *Engine);
/* The hub's ready signal: run a deferred start or consume the newest frame. */
void MtkCaptureProcess(MTK_CAPTURE_ENGINE *Engine);
/* Latch one still; it is served on the still pin while it runs. */
MTK_CAPTURE_STATUS MtkCaptureTrigger(MTK_CAPTURE_ENGINE *Engine);
MTK_CAPTURE_STATUS MtkCaptureSetFlashMode(MTK_CAPTURE_ENGINE *Engine, MTK_CAPTURE_FLASH_MODE Mode);
MTK_CAPTURE_STATUS MtkCaptureSetTorch(MTK_CAPTURE_ENGINE *Engine, uint8_t On);
/* The current exposure asks for flash in auto mode. */
int MtkCaptureDark(const MTK_CAPTURE_ENGINE *Engine);

#endif
