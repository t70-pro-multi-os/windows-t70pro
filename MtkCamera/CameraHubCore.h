/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_HUB_CORE_H
#define MTK_CAMERA_HUB_CORE_H

#include <stdint.h>
#include "CameraSoc.h"
#include "CameraSensor.h"

/* Portable core of the camera hub: one SoC capture path shared by the
 * rear, front and auxiliary slots, their sensors, supplies and sensor
 * clocks, the flash LED and a ring of raw frame buffers fed by CAMSV IMGO.
 *
 * Control calls (Probe, Start, Stop, SetExposure, Flash, Quiesce) are
 * serialised by the caller at PASSIVE_LEVEL. Event, Acquire and Release may
 * run concurrently with them at up to DISPATCH_LEVEL; the core takes the
 * ring lock (Io.Lock/Unlock) around every ring access itself.
 *
 * Buffer ownership follows the CAMSV double-buffered DMA address: the
 * address written now is latched at the next start of frame. The buffer
 * programmed in the shadow is Armed, the one latched at the last start of
 * frame is Active, a finished frame is Ready until the client takes it, and
 * a taken frame is the client's until it is released. Only the newest
 * finished frame stays Ready. */

#define MTK_HUB_BUFFERS_MAX 6u
#define MTK_HUB_BUFFERS_MIN 4u
#define MTK_HUB_ROUTES_MAX 6u
#define MTK_HUB_NO_BUFFER 0xFFu
#define MTK_HUB_EXPOSURE_DELAY 2u   /* frames from a sensor write to the first frame it applies to */
#define MTK_HUB_SENTINEL 0xA5u

typedef enum {
    MtkHubLineAvdd = 0,      /* supplies shared by both slots */
    MtkHubLineDvdd,
    MtkHubLineDovdd,
    MtkHubLineAfvdd,
    MtkHubLineRearPdn,
    MtkHubLineRearRst,
    MtkHubLineFrontPdn,
    MtkHubLineFrontRst,
    MtkHubLineFlash,
    MtkHubLineAuxPdn,
    MtkHubLineAuxRst,
    MtkHubLineAuxAvdd,
    MtkHubLineAuxDvdd,
    MtkHubLines
} MTK_HUB_LINE;

typedef struct {
    void *Context;
    MTK_CAM_SOC_IO Soc;          /* camera MMIO and the CAM power lease */
    /* One I2C transaction on the slot's bus (see MTK_SENSOR_IO). */
    int (*Transfer)(void *Context, unsigned Slot, uint8_t Address, const uint8_t *Write, uint32_t WriteLength,
        uint8_t *Read, uint32_t ReadLength);
    int (*SetLine)(void *Context, MTK_HUB_LINE Line, int High);
    /* Mux (On) or release the slot's sensor clock pin. */
    int (*ClockPin)(void *Context, unsigned Slot, int On);
    void (*DelayUs)(void *Context, uint32_t Microseconds);
    /* Waits up to TimeoutUs for the next published frame; returns 0 when
     * MtkCamHubEvent published one in the meantime. */
    int (*WaitFrame)(void *Context, uint32_t TimeoutUs);
    /* Cache maintenance of a frame buffer mapping: the device DMA is not
     * coherent. Clean (and invalidate) after the CPU wrote it, invalidate
     * before the CPU reads what the device wrote. */
    void (*CacheClean)(void *Context, void *Address, uint32_t Bytes);
    void (*CacheInvalidate)(void *Context, void *Address, uint32_t Bytes);
    /* The ring lock: a spin lock, usable at DISPATCH_LEVEL. */
    void (*Lock)(void *Context);
    void (*Unlock)(void *Context);
    /* Optional: each control stage as it begins (MTK_HUB_STAGE), from the
     * control path only, outside the ring lock. */
    void (*Marker)(void *Context, unsigned Stage);
} MTK_HUB_IO;

typedef enum {
    MtkHubOk = 0,
    MtkHubInvalid,       /* bad argument or call in the wrong state */
    MtkHubBusy,          /* another slot streams, or too few free buffers */
    MtkHubNoSensor,      /* no supported sensor answered in the slot */
    MtkHubSensorFailed,  /* sensor I2C or line failure, see Sensor[].Failed* */
    MtkHubSocFailed,     /* SoC power or programming failure, see Soc.Failed* */
    MtkHubNoSignal,      /* no CSI-2 packets on any candidate port */
    MtkHubNoFrame,       /* packets arrive but no frame reached memory */
    MtkHubNoEntries,     /* no new frame */
    MtkHubLineFailed     /* a GPIO line or the clock pin could not be driven */
} MTK_HUB_STATUS;

typedef enum {
    MtkHubBufferFree = 0,
    MtkHubBufferArmed,
    MtkHubBufferActive,
    MtkHubBufferReady,
    MtkHubBufferClient
} MTK_HUB_BUFFER_STATE;

typedef struct {
    uint8_t *Va;             /* cached kernel mapping */
    uint32_t Physical;       /* below 4 GiB, 16-byte aligned */
    uint8_t State;           /* MTK_HUB_BUFFER_STATE */
    uint8_t Bad;             /* error or overrun while written, or written twice */
    uint8_t OwnerSlot;       /* slot that acquired this buffer */
    uint64_t Sequence;
    int64_t Time;
    uint32_t Lines, Gain;    /* exposure in effect, gain in Q10 */
} MTK_HUB_BUFFER;

struct _MTK_HUB;
typedef struct {
    struct _MTK_HUB *Hub;
    unsigned Slot;
} MTK_HUB_SLOT_IO;

typedef enum {
    MtkHubStageNone = 0,
    MtkHubStageQuiesce, MtkHubStageProbe, MtkHubStageSocPower, MtkHubStageSensorOpen,
    MtkHubStageExposure, MtkHubStageStreamOn, MtkHubStageRoute, MtkHubStageCapture,
    MtkHubStageCalibrate, MtkHubStageStreaming, MtkHubStageStop, MtkHubStageFlash
} MTK_HUB_STAGE;

typedef struct _MTK_HUB {
    MTK_HUB_IO Io;
    MTK_CAM_SOC Soc;
    MTK_SENSOR Sensor[MTK_SENSOR_SLOTS];
    MTK_HUB_SLOT_IO SlotIo[MTK_SENSOR_SLOTS];
    uint8_t Present[MTK_SENSOR_SLOTS];
    uint8_t ProbeStatus[MTK_SENSOR_SLOTS];   /* MTK_SENSOR_STATUS */
    unsigned SlotCount;      /* two for the original CAMS resource layout */
    int Active;              /* streaming slot or -1 */
    int Streaming;           /* the ring accepts events */
    uint8_t Lines[MtkHubLines];
    uint8_t ClockOn[MTK_SENSOR_SLOTS];
    /* Stream and the calibration found on first use */
    MTK_CAM_STREAM Stream;
    uint8_t RouteFound[MTK_SENSOR_SLOTS];
    MTK_CAM_ROUTE Route[MTK_SENSOR_SLOTS];
    uint8_t CaptureFound, CamMux, Layout;
    uint8_t RouteTries, CaptureTries;
    /* Ring */
    MTK_HUB_BUFFER Buffer[MTK_HUB_BUFFERS_MAX];
    uint32_t BufferCount, BufferBytes;
    uint8_t ArmedBuffer, ActiveBuffer, ReadyBuffer;
    uint8_t RingSlot;        /* current DMA stream, protected by the ring lock */
    uint64_t Sequence;       /* starts of frame since Start */
    uint32_t Dropped;        /* finished frames lost since the last acquire */
    uint32_t CurLines, CurGain, PendLines, PendGain;
    uint64_t PendFrom;       /* first frame the pending exposure applies to */
    int PendValid;
    /* Counters since Start */
    uint32_t Sofs, Dones, Errors, Overruns, Published, Discarded, Resyncs, NoBuffer, ArmFailures;
    /* Last failure */
    uint8_t Stage, FailedStage, FailedStatus, FailedSlot;
} MTK_HUB;

MTK_HUB_STATUS MtkCamHubInitialize(MTK_HUB *H, const MTK_HUB_IO *Io, unsigned SlotCount);
/* Frame buffers, BufferBytes each, physically contiguous below 4 GiB. */
MTK_HUB_STATUS MtkCamHubSetBuffers(MTK_HUB *H, uint32_t Count, uint32_t BufferBytes,
    uint8_t *const *Va, const uint32_t *Physical);
/* Drives every line low (sensors in reset, supplies and flash off). */
MTK_HUB_STATUS MtkCamHubQuiesce(MTK_HUB *H);
/* Identifies the sensor of each slot in the stock probe order and powers
 * it off again. MtkHubNoSensor if no slot answered. */
MTK_HUB_STATUS MtkCamHubProbe(MTK_HUB *H);
/* Raw stream geometry of a probed slot. */
MTK_HUB_STATUS MtkCamHubMode(const MTK_HUB *H, unsigned Slot, uint32_t *Width, uint32_t *Height,
    uint32_t *Stride, uint32_t *Bytes);
/* Capacity needed for a raw frame and the alternate CAMSV DMA layout. */
MTK_HUB_STATUS MtkCamHubBufferBytes(const MTK_HUB *H, unsigned Slot, uint32_t *Bytes);
/* Power, sensor, receiver and capture; finds the CSI port and the CAMSV
 * feed on first use and checks that a frame reaches memory. On failure
 * everything is off again. */
MTK_HUB_STATUS MtkCamHubStart(MTK_HUB *H, unsigned Slot);
MTK_HUB_STATUS MtkCamHubStop(MTK_HUB *H);
/* Lines and gain in Q10 for the next frames, clamped by the sensor. */
MTK_HUB_STATUS MtkCamHubSetExposure(MTK_HUB *H, uint32_t Lines, uint32_t GainQ10);
MTK_HUB_STATUS MtkCamHubFlash(MTK_HUB *H, int On);

/* Interrupt path: the ISR reads MtkCamSocInterrupt(&H->Soc) and counts the
 * SOF and DONE interrupts; the DPC passes the counts it took and, in Flags,
 * whether MTK_CAM_IRQ_ERROR or MTK_CAM_IRQ_OVERRUN came with them. Sofs and
 * Dones alone decide the starts and ends handled: the SOF and DONE bits of
 * Flags are ignored. Returns nonzero when a frame was published. */
int MtkCamHubEvent(MTK_HUB *H, uint32_t Flags, uint32_t Sofs, uint32_t Dones, int64_t Time);
/* Newest ready frame to the client (invalidated for CPU reads). */
MTK_HUB_STATUS MtkCamHubAcquire(MTK_HUB *H, unsigned Slot, uint32_t *Index, uint32_t *Bytes,
    uint64_t *Sequence, int64_t *Time, uint32_t *Dropped, uint32_t *Lines, uint32_t *Gain);
MTK_HUB_STATUS MtkCamHubRelease(MTK_HUB *H, unsigned Slot, uint32_t Index);
/* Frames held by the client. */
uint32_t MtkCamHubHeld(MTK_HUB *H);

/* Candidate CSI routes of a slot for a sensor with Lanes lanes: the stock
 * HAL port first (rear CSI1, front CSI0). */
unsigned MtkCamHubRoutes(unsigned Slot, unsigned Lanes, MTK_CAM_ROUTE *Routes, unsigned Max);
/* CAMTG mux feeding the slot's sensor clock pin (CMMCLKn <- CAMTG n+1). */
unsigned MtkCamHubClockTg(unsigned Slot);
/* CAMSV2 feeds tried in order. */
extern const uint8_t MtkCamHubCamMuxOrder[10];

#endif
