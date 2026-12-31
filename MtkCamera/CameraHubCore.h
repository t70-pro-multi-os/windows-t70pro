/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_HUB_CORE_H
#define MTK_CAMERA_HUB_CORE_H

#include <stdint.h>
#include "CameraSoc.h"
#include "CameraSensor.h"
#include "CameraMainPower.h"

/* A capture engine and its sensor slots, clocks and IMGO ring.
 * A paired native hub gives CAM A the rear and auxiliary slots and CAM B
 * the front slot. The caller serializes control calls across both engines.
 *
 * Control calls (Probe, Start, Stop, SetExposure, Flash, Quiesce) are
 * serialised by the caller at PASSIVE_LEVEL. Event, Acquire and Release may
 * run concurrently with them at up to DISPATCH_LEVEL; the core takes the
 * ring lock (Io.Lock/Unlock) around every ring access itself.
 *
 * Buffer ownership follows ordered CAMSV interrupt snapshots. A submitted
 * buffer stays Armed until an observed start establishes that its address
 * could have latched; it stays unavailable until a matching completion is
 * observed. Invalid, inconsistent or out-of-order evidence quarantines all
 * possibly DMA-owned buffers until Stop has fenced the device. CAMSV drops a
 * frame that starts with no buffer queued. A clean completed frame is Ready
 * until the client takes it, and a taken frame remains the client's until
 * release, including across Stop. Only the newest clean completed frame stays
 * Ready. */

/* Two 200 ms intervals as in the stock waitBufReady path. */
#define MTK_HUB_FRAME_WAIT_US 400000u
#define MTK_HUB_BUFFERS_MAX 6u
#define MTK_HUB_BUFFERS_MIN 4u
#define MTK_HUB_NO_BUFFER 0xFFu
#define MTK_HUB_EXPOSURE_DELAY 2u   /* frames from a sensor write to the first frame it applies to */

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
    /* Before the CPU reads what the device wrote to a frame buffer: the
     * device DMA is not coherent. */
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
    MtkHubNoSignal,      /* no CSI-2 packets on the slot's port */
    MtkHubNoFrame,       /* packets arrive but no frame reached memory */
    MtkHubNoEntries,     /* no new frame */
    MtkHubLineFailed     /* a GPIO line or the clock pin could not be driven */
} MTK_HUB_STATUS;

typedef enum {
    MtkHubBufferFree = 0,
    MtkHubBufferArmed,
    MtkHubBufferActive,
    MtkHubBufferReady,
    MtkHubBufferClient,
    MtkHubBufferPending,
    MtkHubBufferQuarantined
} MTK_HUB_BUFFER_STATE;

typedef struct {
    uint8_t *Va;             /* cached kernel mapping */
    uint32_t Physical;       /* CAMSV physical address below 4 GiB */
    uint64_t Iova;           /* CAM A/B IOMMU bank 2 */
    uint8_t State;           /* MTK_HUB_BUFFER_STATE */
    uint8_t Bad;             /* error or overrun while written */
    uint8_t OwnerSlot;       /* slot that acquired this buffer */
    uint64_t Sequence;       /* frame since Start, from 1 */
    int64_t Time;
    uint32_t Lines, Gain;    /* exposure in effect, gain in Q10 */
} MTK_HUB_BUFFER;

/* One CAMSV status read paired with the FBC value from the same TG
 * epoch. SampleValid is zero when the progress sample could not be trusted. */
typedef struct {
    uint32_t Flags, Fbc;
    uint8_t SampleValid;
    int64_t Time;
} MTK_HUB_DMA_EVENT;

struct _MTK_HUB;
typedef struct {
    struct _MTK_HUB *Hub;
    unsigned Slot;
} MTK_HUB_SLOT_IO;

typedef enum {
    MtkHubStageNone = 0,
    MtkHubStageQuiesce, MtkHubStageProbe, MtkHubStageSocPower, MtkHubStageSensorOpen,
    MtkHubStageExposure, MtkHubStageStreamOn, MtkHubStageRoute, MtkHubStageCapture,
    MtkHubStageFirstFrame, MtkHubStageStreaming, MtkHubStageStop, MtkHubStageFlash
} MTK_HUB_STAGE;

typedef struct _MTK_HUB {
    MTK_HUB_IO Io;
    MTK_CAM_SOC Soc;
    MTK_CAM_MAIN_ISP Main;
    MTK_CAM_MAIN_POWER MainPower;
    MTK_CAM_MAIN_CQ MainQueue;
    MTK_CAM_MAIN_FRAME MainFrame;
    uint8_t MainEnabled;
    uint8_t MainDmaMayWrite;
    struct _MTK_HUB *Peer;
    uint8_t SlotMask;
    MTK_SENSOR Sensor[MTK_SENSOR_SLOTS];
    MTK_HUB_SLOT_IO SlotIo[MTK_SENSOR_SLOTS];
    uint8_t Present[MTK_SENSOR_SLOTS];
    uint8_t ProbeStatus[MTK_SENSOR_SLOTS];   /* MTK_SENSOR_STATUS */
    unsigned SlotCount;      /* two for the original CAMS resource layout */
    int Active;              /* streaming slot or -1 */
    int Streaming;           /* the ring accepts events */
    uint8_t Lines[MtkHubLines];  /* this engine's requests for shared supplies */
    uint8_t ClockOn[MTK_SENSOR_SLOTS];
    /* The stream of the last start: packets seen on the slot's port, a frame
     * reached memory, and how often either was started */
    MTK_CAM_STREAM Stream;
    uint8_t RouteFound[MTK_SENSOR_SLOTS];
    MTK_CAM_ROUTE Route[MTK_SENSOR_SLOTS];
    uint8_t CaptureFound;
    uint8_t RearFourPixels;  /* OV13855 bus mode, reset on probe */
    uint8_t SkipLeader[MTK_SENSOR_SLOTS];  /* measured one-row skew per slot, reset on probe */
    uint16_t RouteTries, CaptureTries; /* packed into the two halves of Diag.Tries */
    /* Ring */
    MTK_HUB_BUFFER Buffer[MTK_HUB_BUFFERS_MAX];
    uint32_t BufferCount, BufferBytes;
    uint8_t ArmedBuffer, ActiveBuffer, ReadyBuffer;
    uint8_t RingSlot;        /* current DMA stream, protected by the ring lock */
    uint64_t Sequence;       /* starts of frame since Start */
    uint64_t LastAcquired;   /* Sequence of the last acquired frame, 0 before the first */
    uint32_t CurLines, CurGain, PendLines, PendGain;
    uint64_t PendFrom;       /* first frame the pending exposure applies to */
    int PendValid;
    /* Counters since Start */
    uint32_t Sofs, Dones, Errors, Overruns, Published, Discarded, Resyncs, NoBuffer, ArmFailures;
    /* Last failure; the registers belong to a start that failed with the
     * SoC path powered */
    uint8_t Stage, FailedStage, FailedStatus, FailedSlot;
    uint8_t RegistersValid;
    /* Newest snapshot first. A failed retry can retain the first
     * attempt in the second half without another registry write. */
    MTK_CAM_REGISTER Registers[2u * MTK_CAM_SNAPSHOT_ENTRIES];
    /* Ordered address accounting. RCNT and WCNT are modulo-256 submission
     * and completion counters. FBC_CNT may lag until SOF, so it is a bound,
     * not the source of buffer identity. */
    uint8_t RingPoisoned, HaveEventTime;
    uint8_t ArmReadPending, ArmReadSeen, PendingBuffer, PendingDoneSeen;
    uint8_t PendingCompleteSeen, FbcOutstanding, LastRead, LastWrite;
    uint8_t ArmReadBefore, ArmReadAfter;
    uint32_t LastQueued;
    int64_t LastEventTime, PendingTime;
} MTK_HUB;

MTK_HUB_STATUS MtkCamHubInitialize(MTK_HUB *H, const MTK_HUB_IO *Io, unsigned SlotCount);
MTK_HUB_STATUS MtkCamHubInitializeMain(MTK_HUB *H, MTK_CAM_MAIN_ENGINE Engine,
    const MTK_CAM_MAIN_IO *RawIo, const MTK_CAM_MAIN_POWER_IO *PowerIo);
/* Link the engines before probing or assigning DMA buffers. They must
 * address the same physical GPIO, clocks and parent CAM power domain. */
MTK_HUB_STATUS MtkCamHubLinkMain(MTK_HUB *A, MTK_HUB *B);
MTK_HUB_STATUS MtkCamHubSetMainBuffers(MTK_HUB *H, uint32_t Count, uint32_t BufferBytes,
    uint8_t *const *Va, const uint64_t *Iova, const MTK_CAM_MAIN_CQ *Queue);
int MtkCamHubProcessMainEvent(MTK_HUB *H, const MTK_CAM_MAIN_PROGRESS *Progress, int64_t Time);
int MtkCamHubRefillMain(MTK_HUB *H);
/* Mode and Acquire report image bytes to AVStream. Only the DMA allocation
 * includes the CAMSV frame header, even when the image ends at a page. */
static inline uint64_t MtkCamHubDmaBytes(uint32_t ImageBytes)
{
    return (uint64_t)ImageBytes + MTK_CAM_FRAME_HEADER_BYTES;
}

/* Detach an idle ring before the owner releases backing memory. */
MTK_HUB_STATUS MtkCamHubClearBuffers(MTK_HUB *H);
/* Frame buffers, BufferBytes each, physically contiguous below 4 GiB. */
MTK_HUB_STATUS MtkCamHubSetBuffers(MTK_HUB *H, uint32_t Count, uint32_t BufferBytes,
    uint8_t *const *Va, const uint32_t *Physical);
/* Quiesce the engine's sensors and release its shared supplies. */
MTK_HUB_STATUS MtkCamHubQuiesce(MTK_HUB *H);
/* Identifies the sensor of each slot in the stock probe order and powers
 * it off again. MtkHubNoSensor if no slot answered. */
MTK_HUB_STATUS MtkCamHubProbe(MTK_HUB *H);
/* Raw stream geometry of a probed slot. */
MTK_HUB_STATUS MtkCamHubMode(const MTK_HUB *H, unsigned Slot, uint32_t *Width, uint32_t *Height,
    uint32_t *Stride, uint32_t *Bytes);
/* Power, sensor, receiver, capture and then the sensor stream, as the stock
 * HAL orders them, and waits for the first frame. Failed starts enter
 * the same cleanup path as Stop. */
MTK_HUB_STATUS MtkCamHubStart(MTK_HUB *H, unsigned Slot);
MTK_HUB_STATUS MtkCamHubStop(MTK_HUB *H);
/* Lines and gain in Q10 for the next frames, clamped by the sensor. */
MTK_HUB_STATUS MtkCamHubSetExposure(MTK_HUB *H, uint32_t Lines, uint32_t GainQ10);
MTK_HUB_STATUS MtkCamHubFlash(MTK_HUB *H, int On);

/* Ordered interrupt path. Process exactly one FIFO snapshot, without reading
 * live registers or queuing another address. Returns nonzero when a clean
 * frame was published. After the caller drains its ordered snapshot FIFO, it
 * calls Refill once at that drain boundary. A nonzero Refill result means the
 * ring is poisoned and the stream must recover through Stop/fence. */
int MtkCamHubProcessEvent(MTK_HUB *H, const MTK_HUB_DMA_EVENT *Event);
int MtkCamHubRefill(MTK_HUB *H);
/* Legacy simulation adapter: samples the live SoC state, processes at most
 * one unambiguous event, then refills. Production must use ProcessEvent with
 * the per-interrupt snapshots and call Refill only after draining them. */
int MtkCamHubEvent(MTK_HUB *H, uint32_t Flags, uint32_t Sofs, uint32_t Dones, int64_t Time);
/* Newest ready frame to the client (invalidated for CPU reads). */
MTK_HUB_STATUS MtkCamHubAcquire(MTK_HUB *H, unsigned Slot, uint32_t *Index, uint32_t *Bytes,
    uint64_t *Sequence, int64_t *Time, uint32_t *Dropped, uint32_t *Lines, uint32_t *Gain);
MTK_HUB_STATUS MtkCamHubRelease(MTK_HUB *H, unsigned Slot, uint32_t Index);
/* Frames held by the client. */
uint32_t MtkCamHubHeld(MTK_HUB *H);

/* CAMTG mux feeding the slot's sensor clock pin (CMMCLKn <- CAMTG n+1). */
unsigned MtkCamHubClockTg(unsigned Slot);

#endif
