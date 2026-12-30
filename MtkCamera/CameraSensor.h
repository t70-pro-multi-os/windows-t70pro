/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_SENSOR_H
#define MTK_CAMERA_SENSOR_H

#include <stdint.h>
#include "CameraIsp.h"
#include "Sensors/MtkSensorTables.h"

/* Sensor sequencer for MAIN (rear, I2C8), SUB (front, I2C4) and MAIN2
 * (rear auxiliary, I2C2). Power sequences, register tables, mode
 * timing and exposure/gain encodings follow the stock imgsensor drivers
 * (Sensors/, generated from their sources). Portable C; the caller supplies
 * the I2C transfers, the GPIO lines and the delays. */

#define MTK_SENSOR_SLOT_REAR 0u
#define MTK_SENSOR_SLOT_FRONT 1u
#define MTK_SENSOR_SLOT_AUX_REAR 2u
#define MTK_SENSOR_SLOTS 3u

#define MTK_SENSOR_CSI_RAW10 0x2bu
#define MTK_SENSOR_CANDIDATES 2u
#define MTK_SENSOR_ID_ATTEMPTS 2u

typedef enum {
    MtkSensorPinMclk = 0,
    MtkSensorPinPdn,
    MtkSensorPinRst,
    MtkSensorPinDovdd,
    MtkSensorPinAvdd,
    MtkSensorPinDvdd,
    MtkSensorPinAfvdd,
    MtkSensorPins
} MTK_SENSOR_PIN;

typedef struct {
    uint8_t Pin;      /* MTK_SENSOR_PIN */
    uint8_t High;
    uint8_t DelayMs;  /* after the change; also the power-off delay of the step */
} MTK_SENSOR_POWER_STEP;

typedef enum {
    MtkSensorOk = 0,
    MtkSensorInvalid,
    MtkSensorIoError,
    MtkSensorNotFound,
    MtkSensorState,
    MtkSensorUnsupported
} MTK_SENSOR_STATUS;

typedef enum {
    MtkSensorIdOmni24 = 0,   /* 0x300a..0x300c */
    MtkSensorIdOmni16,       /* 0x300b, 0x300c */
    MtkSensorIdPaged16,     /* page 0x00 via 0xfd, then 0x00, 0x01 */
    MtkSensorIdGalaxyCore16  /* power-on ID registers 0xf0, 0xf1 */
} MTK_SENSOR_ID_KIND;

typedef enum {
    MtkSensorExposureOv13b10 = 0,
    MtkSensorExposureOv13855,
    MtkSensorExposureOv8856,
    MtkSensorExposureOv08d10,
    MtkSensorExposureGc030a,
    MtkSensorExposureUnsupported
} MTK_SENSOR_EXPOSURE_KIND;

typedef struct {
    const char *Name;
    uint32_t Id;
    uint8_t Slot;
    uint8_t IdKind;          /* MTK_SENSOR_ID_KIND */
    uint8_t ExposureKind;    /* MTK_SENSOR_EXPOSURE_KIND */
    uint8_t RegisterBytes;   /* register address width: 1 or 2 */
    uint8_t Addresses[2];    /* 7-bit, probe order */
    uint8_t AddressCount;
    uint8_t Lanes;
    uint8_t Bayer;           /* MTK_ISP_BAYER of the first pixel */
    uint8_t PowerSteps;
    const MTK_SENSOR_POWER_STEP *Power;
    const MTK_SENSOR_TABLE *BeforeId;     /* or NULL */
    const MTK_SENSOR_TABLE *Init;
    const MTK_SENSOR_TABLE *Mode;         /* preview mode */
    const MTK_SENSOR_RMW_TABLE *ModeRmw;  /* or NULL */
    const MTK_SENSOR_TABLE *ModePost;     /* or NULL */
    const MTK_SENSOR_TABLE *StreamOn;
    const MTK_SENSOR_TABLE *StreamOff;
    uint32_t Width, Height;  /* preview mode output */
    uint32_t Pclk, LineLength, FrameLength;
    uint32_t VblankConvert;  /* OV08D10 only */
    uint32_t LaneMbps;
    uint32_t Margin, MinShutter, MaxFrameLength;
    uint32_t MinGain, MaxGain; /* MediaTek units, 64 = 1x, as the stock set_gain() clamps */
    uint32_t Fps10;
    /* Stock ISP tuning (D65): colour matrix in Q10 and white balance gains
     * in Q8 relative to green, from the sensor's NVRAM defaults. */
    int16_t Ccm[9];
    uint16_t D65GainR, D65GainB;
    uint8_t CsiDataType;     /* Zero for a detection-only candidate. */
} MTK_SENSOR_DESC;

typedef struct {
    void *Context;
    /* One I2C transaction with the 7-bit Address on the slot's bus: write
     * WriteLength bytes, then, when ReadLength is nonzero, a repeated-start
     * read. Returns 0 on success. */
    int (*Transfer)(void *Context, uint8_t Address, const uint8_t *Write, uint32_t WriteLength,
        uint8_t *Read, uint32_t ReadLength);
    /* Drives a sensor line or switches the sensor clock (MtkSensorPinMclk).
     * Returns 0 on success. */
    int (*SetPin)(void *Context, MTK_SENSOR_PIN Pin, int High);
    void (*DelayUs)(void *Context, uint32_t Microseconds);
} MTK_SENSOR_IO;

typedef enum {
    MtkSensorStepNone = 0,
    MtkSensorStepPowerOn,
    MtkSensorStepIdentify,
    MtkSensorStepInit,
    MtkSensorStepMode,
    MtkSensorStepModeRmw,
    MtkSensorStepStreamOn,
    MtkSensorStepStreamOff,
    MtkSensorStepExposure,
    MtkSensorStepPowerOff
} MTK_SENSOR_STEP;

typedef struct {
    const MTK_SENSOR_DESC *Desc;
    MTK_SENSOR_IO Io;
    uint8_t Address;
    uint8_t Powered, Opened, Streaming;
    /* A dirty flag means the last bus/GPIO operation may have changed only
     * part of the hardware state. Calls that depend on that state must first
     * complete the relevant cleanup sequence. */
    uint8_t PowerDirty, ConfigDirty, StreamDirty, ExposureDirty;
    uint8_t ProbeCleanupOnly; /* Desc is retained only so failed probe power-off can be retried. */
    uint8_t CleanupPending;
    uint32_t FrameLength;    /* lines, as last written */
    uint32_t Lines;          /* exposure as last written */
    uint32_t Gain;           /* MediaTek units as last written */
    /* A failed exposure write retains the requested, normalized values here
     * so the next stream start can replay the full stock commit sequence. */
    uint32_t PendingFrameLength, PendingLines, PendingGain;
    /* Diagnostics */
    uint8_t Step, FailedStep;
    uint16_t FailedRegister;
    MTK_SENSOR_STATUS FailedStatus;
    uint8_t CleanupStep;
    uint16_t CleanupRegister;
    MTK_SENSOR_STATUS CleanupStatus;
    uint32_t ProbedIds[MTK_SENSOR_CANDIDATES]; /* last ID read per candidate, 0xFFFFFFFF on no answer */
} MTK_SENSOR;

/* Stock probe order of the slot (imgsensor sensor list order filtered by
 * the slot enable list); NULL past the end. */
const MTK_SENSOR_DESC *MtkSensorCandidate(unsigned Slot, unsigned Index);

/* Powers each candidate of the slot in turn with its own sequence, reads
 * its ID at each of its addresses, and powers it off again. On success the
 * sensor is identified (Desc, Address) and off. Capture requires a
 * nonzero Desc->CsiDataType in addition to physical presence. */
MTK_SENSOR_STATUS MtkSensorProbe(MTK_SENSOR *S, const MTK_SENSOR_IO *Io, unsigned Slot);
/* Prepare an already identified sensor (e.g. from an earlier probe). */
MTK_SENSOR_STATUS MtkSensorAttach(MTK_SENSOR *S, const MTK_SENSOR_IO *Io,
    const MTK_SENSOR_DESC *Desc, uint8_t Address);

/* Power sequence, init table, preview mode, then stream off: the sensor is
 * configured and in standby. AUX checks the ID again after power-on.
 * A retry first completes any uncertain power cleanup; detection-only
 * candidates return Unsupported. */
MTK_SENSOR_STATUS MtkSensorOpen(MTK_SENSOR *S);
MTK_SENSOR_STATUS MtkSensorStream(MTK_SENSOR *S, int On);
/* Exposure in lines and analog gain in Q10 (1024 = 1x), clamped and
 * encoded as the stock set_shutter()/set_gain() do. Sensors with frame
 * length control can stretch it; GC030A uses the nominal frame budget. */
MTK_SENSOR_STATUS MtkSensorSetExposure(MTK_SENSOR *S, uint32_t Lines, uint32_t GainQ10);
/* Stream off if needed, then the power sequence backwards. Powered and the
 * other active flags clear only after every power-off GPIO succeeds. Dirty
 * state remains retryable when cleanup fails; returns the first failure. */
MTK_SENSOR_STATUS MtkSensorClose(MTK_SENSOR *S);

/* AE limits of the preview mode; the slow limit lets the frame stretch to
 * half the nominal rate. */
void MtkSensorAeLimits(const MTK_SENSOR_DESC *D, MTK_ISP_AE_LIMITS *Limits);
/* Initial exposure: a quarter of the nominal frame at 1x. */
void MtkSensorInitialExposure(const MTK_SENSOR_DESC *D, uint32_t *Lines, uint32_t *GainQ10);
/* Nominal frame interval of the preview mode in 100 ns units. */
uint64_t MtkSensorFrameInterval(const MTK_SENSOR_DESC *D);
/* Frame interval for a given frame length in lines. */
uint64_t MtkSensorFrameIntervalFor(const MTK_SENSOR_DESC *D, uint32_t FrameLength);

#endif
